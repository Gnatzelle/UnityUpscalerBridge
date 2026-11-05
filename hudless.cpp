// hudless.cpp: the frame without UI for OptiScaler's frame generation (NGX parameter "Opti.Hudless").
//
// Unity draws Screen Space - Overlay UI (uGUI, UI Toolkit, OnGUI) after the render pipeline, straight onto the
// backbuffer. Right before that, the backbuffer holds the finished frame without UI; we copy it into a texture of
// ours. Capture points:
//   HDRP / URP: after RenderPipelineManager.DoRenderLoop_Internal returns (every camera submitted), unless the
//               pipeline draws the overlay UI itself (SupportedRenderingFeatures.rendersUIOverlay).
//   URP 17:     draws the overlay UI itself, in DrawScreenSpaceUIPass.RenderOverlay's uGUI pass onto the backbuffer:
//               captured at the start of that pass, in its command buffer. With HDR output URP draws the UI off
//               screen (RenderOffscreen) and composites it in the final blit: no UI-free backbuffer, not captured.
//   PPv1:       after PostProcessingBehaviour.OnRenderImage when it wrote the backbuffer.
// A capture later in the frame overwrites an earlier one (a camera rendered by script runs before the main
// rendering). Three textures rotate per frame (player loop); the upscaler call, earlier in the same frame, hands
// OptiScaler the one this frame fills, and OptiScaler reads it at the next present. D3D12 leaves it in
// COPY_SOURCE. Vulkan: not yet.
#include "bridge.h"
#include <dxgi1_4.h>

namespace {

constexpr int kSlots = 3;
struct Slot {
    IUnknown* texture;  // ID3D11Texture2D / ID3D12Resource, ours
    unsigned frame;     // render frame of its last capture
};
Slot g_slots[kSlots];  // render thread
struct Retired {
    IUnknown* texture;
    UINT64 after;  // D3D12: frame fence value; D3D11: render frame
} g_retired[8];

std::atomic<unsigned> g_mainFrame;    // main thread: frames started with the option on
std::atomic<unsigned> g_renderFrame;  // render thread: the frame its commands belong to
std::atomic<unsigned> g_captures;
std::atomic<const char*> g_problem;   // last reason a capture was skipped (string literal)
char g_lastDesc[64];                  // status: what the last capture copied

using ForwardFn = void (*)(void*, void*, void*, void*, void*, void*);  // any static call of up to 6 arguments
ForwardFn g_origRenderLoop;
using RenderImageFn = void (*)(void* self, void* source, void* destination, const MethodInfo*);
RenderImageFn g_origRenderImage;
Managed g_uiBySrp;  // SupportedRenderingFeatures.IsUIOverlayRenderedBySRP(ref bool)
using PassFn = void (*)(void* self, void* data, uint8_t* ctx, const MethodInfo* method);
struct {
    PassFn orig;
    size_t ctxCmd, wrapped;
    unsigned frame;  // main thread: g_mainFrame of the last uGUI overlay pass
    bool hooked;
} g_urpUi;

// Logged when the reason changes, not each time it recurs after a good capture (a script-rendered camera can skip
// every frame next to the main one that succeeds).
void Skip(const char* why) {
    static std::atomic<const char*> logged;
    g_problem = why;
    if (logged.exchange(why) != why) Log("UI-free frame: %s", why);
}

void Retire(IUnknown* texture, UINT64 after) {
    if (!texture) return;
    UINT64 done = g_d3d12 ? D3D12Completed() : g_renderFrame.load();
    for (Retired& r : g_retired)
        if (r.texture && r.after <= done) r.texture->Release(), r.texture = nullptr;
    for (Retired& r : g_retired)
        if (!r.texture) return void(r = {texture, after});
    texture->Release();  // shortcut: 8 resizes inside the GPU's latency is not expected; released unsafely
}

// D3D12: the swap chain's current buffer through Unity's IUnityGraphicsD3D12v7/v6::GetSwapChain.
ID3D12Resource* D3D12Backbuffer() {
    IUnityInterfaces* in = g_unityInterfaces;
    if (!in) return nullptr;
    auto v7 = static_cast<void* const*>(in->getInterfaceSplit(0x4624B0DA41B64AACull, 0x915AABCB9BC3F0D3ull));
    auto v6 = v7 ? nullptr : static_cast<void* const*>(in->getInterfaceSplit(0xA396DCE58CAC4D78ull, 0xAFDD9B281F20B840ull));
    auto getSwapChain = reinterpret_cast<IDXGISwapChain* (__stdcall*)()>(v7 ? v7[1] : v6 ? v6[1] : nullptr);
    IDXGISwapChain* chain = getSwapChain ? getSwapChain() : nullptr;
    IDXGISwapChain3* chain3 = nullptr;
    if (!chain || FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain3)))) return nullptr;
    ID3D12Resource* buffer = nullptr;
    chain3->GetBuffer(chain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer));
    chain3->Release();
    return buffer;
}

// D3D11: the backbuffer while it is still bound (the pipeline's final blit), recognised by its DXGI usage.
ID3D11Texture2D* D3D11Backbuffer(ID3D11DeviceContext* context) {
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return nullptr;
    ID3D11Resource* resource = nullptr;
    rtv->GetResource(&resource);
    rtv->Release();
    IDXGIResource* dxgi = nullptr;
    DXGI_USAGE usage = 0;
    if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&dxgi)))) dxgi->GetUsage(&usage), dxgi->Release();
    ID3D11Texture2D* texture = nullptr;
    if (usage & DXGI_USAGE_BACK_BUFFER) resource->QueryInterface(IID_PPV_ARGS(&texture));
    if (resource) resource->Release();
    return texture;
}

void CaptureD3D12(Slot& slot) {
    if (!g_d3d12) return Skip("waiting for the first D3D12 upscaler frame");
    ID3D12Resource* back = D3D12Backbuffer();
    if (!back) return Skip("no D3D12 swap chain buffer");
    D3D12_RESOURCE_DESC want = back->GetDesc();
    want.Flags = D3D12_RESOURCE_FLAG_NONE;
    auto own = static_cast<ID3D12Resource*>(slot.texture);
    D3D12_RESOURCE_DESC have = own ? own->GetDesc() : D3D12_RESOURCE_DESC{};
    if (!own || have.Width != want.Width || have.Height != want.Height || have.Format != want.Format) {
        // This frame's upscaler call already handed it to OptiScaler, which reads it at the coming present (maybe
        // on its own queue): kept until the GPU is two frames past this one.
        Retire(slot.texture, D3D12NextFence() + 2), slot.texture = own = nullptr;
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        ID3D12Device* device = nullptr;
        back->GetDevice(IID_PPV_ARGS(&device));
        HRESULT hr = device ? device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &want,
                                                              D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&own))
                            : E_FAIL;
        if (device) device->Release();
        if (FAILED(hr)) return back->Release(), Skip("cannot create the D3D12 texture");
        slot.texture = own;
        sprintf_s(g_lastDesc, "D3D12 %llux%u format %d", want.Width, want.Height, want.Format);
        Log("UI-free frame: %s texture created", g_lastDesc);
    }
    bool copied = D3D12CopyToOwn(own, back);
    back->Release();
    if (!copied) return Skip("no D3D12 command list free");
    slot.frame = g_renderFrame, g_captures++, g_problem = nullptr;
}

void CaptureD3D11(Slot& slot) {
    IUnityInterfaces* in = g_unityInterfaces;
    auto api = in ? static_cast<ID3D11Device* (__stdcall**)()>(in->getInterfaceSplit(0xAAB37EF87A87D748ull, 0xBF76967F07EFB177ull))
                  : nullptr;
    ID3D11Device* device = api ? api[0]() : nullptr;
    if (!device) return Skip("no D3D11 device");
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    ID3D11Texture2D* back = D3D11Backbuffer(context);
    if (!back) return context->Release(), Skip("D3D11 backbuffer not bound after the pipeline");
    D3D11_TEXTURE2D_DESC want;
    back->GetDesc(&want);
    want.BindFlags = D3D11_BIND_SHADER_RESOURCE, want.MiscFlags = 0, want.Usage = D3D11_USAGE_DEFAULT, want.CPUAccessFlags = 0;
    auto own = static_cast<ID3D11Texture2D*>(slot.texture);
    D3D11_TEXTURE2D_DESC have{};
    if (own) own->GetDesc(&have);
    if (!own || have.Width != want.Width || have.Height != want.Height || have.Format != want.Format) {
        Retire(slot.texture, g_renderFrame + 4), slot.texture = own = nullptr;
        if (FAILED(device->CreateTexture2D(&want, nullptr, &own)))
            return back->Release(), context->Release(), Skip("cannot create the D3D11 texture");
        slot.texture = own;
        sprintf_s(g_lastDesc, "D3D11 %ux%u format %d", want.Width, want.Height, want.Format);
        Log("UI-free frame: %s texture created", g_lastDesc);
    }
    context->CopyResource(own, back);
    back->Release();
    context->Release();
    slot.frame = g_renderFrame, g_captures++, g_problem = nullptr;
}

void __stdcall OnCapture(int) {
    if (!g_opt.hudless || g_disabled) return;
    int renderer = UnityRenderer();
    Slot& slot = g_slots[g_renderFrame % kSlots];
    if (renderer == kRendererD3D12) CaptureD3D12(slot);
    else if (renderer == kRendererD3D11) CaptureD3D11(slot);
    else Skip("needs D3D11 or D3D12");
}

void __stdcall OnCaptureInList(int id, void*) { OnCapture(id); }

void __stdcall OnFrameStart(int frame) { g_renderFrame = static_cast<unsigned>(frame); }

void QueueCapture() {
    if (!g_opt.hudless || !FrameLoopReady()) return;
    QueueRenderEvent(&OnCapture, kHudlessEvent);
}

void HookedRenderLoop(void* a, void* b, void* c, void* d, void* e, void* f) {
    g_origRenderLoop(a, b, c, d, e, f);
    if (!g_opt.hudless) return;
    bool uiBySrp = false;
    if (g_uiBySrp.found()) CallManaged<void>(g_uiBySrp, &uiBySrp);
    if (!uiBySrp) return QueueCapture();
    if (!g_urpUi.hooked) Skip("the render pipeline draws the overlay UI itself");
    else if (g_urpUi.frame != g_mainFrame) Skip("URP drew no overlay UI onto the screen this frame (HDR output?)");
}

// URP 17: the uGUI / UI Toolkit overlay pass, about to draw onto the backbuffer that holds the finished frame.
void HookedUrpUi(void* self, void* data, uint8_t* ctx, const MethodInfo* method) {
    if (g_opt.hudless && FrameLoopReady() && ctx) {
        g_urpUi.frame = g_mainFrame;
        if (void* cmd = ContextCmd(ctx, g_urpUi.ctxCmd, g_urpUi.wrapped)) IssueEvent(cmd, &OnCaptureInList, kHudlessEvent, nullptr);
    }
    g_urpUi.orig(self, data, ctx, method);
}

void HookedRenderImage(void* self, void* source, void* destination, const MethodInfo* method) {
    g_origRenderImage(self, source, destination, method);
    if (!destination) QueueCapture();  // wrote the backbuffer: the main camera's final image
    else if (g_opt.hudless) Skip("PPv1 renders into a texture, not the backbuffer");
}

}  // namespace

void InstallHudless() {
    void* manager = FindClass("UnityEngine.Rendering", "RenderPipelineManager");
    const MethodInfo* loop = manager ? il2cpp.methodFromName(manager, "DoRenderLoop_Internal", -1) : nullptr;
    g_uiBySrp = FindManaged("UnityEngine.Rendering", "SupportedRenderingFeatures", "IsUIOverlayRenderedBySRP", 1, nullptr);
    bool srp = loop && !IsStub(loop) && Hook(loop, reinterpret_cast<void*>(&HookedRenderLoop), &g_origRenderLoop);
    void* uiPass = FindClass("UnityEngine.Rendering.Universal", "DrawScreenSpaceUIPass");
    const MethodInfo* ui = uiPass ? FindPass(uiPass, "PassData", "RenderOverlay") : nullptr;
    bool ok = ui != nullptr;
    void* ctx = ui ? il2cpp.classFromType(il2cpp.methodGetParam(ui, 1)) : nullptr;
    if (ok) ResolveContext(ctx, g_urpUi.ctxCmd, g_urpUi.wrapped, ok);  // class or struct context alike
    bool urpUi = srp && ok && !IsStub(ui) && Hook(ui, reinterpret_cast<void*>(&HookedUrpUi), &g_urpUi.orig);
    g_urpUi.hooked = urpUi;
    if (uiPass && !urpUi) Log("UI-free frame: URP's overlay UI pass found but not hooked (%s)", !ui ? "no <RenderOverlay> lambda" : !ok ? "unknown graph context" : "hook failed");
    void* behaviour = FindClass("UnityEngine.PostProcessing", "PostProcessingBehaviour");
    const MethodInfo* image = behaviour ? il2cpp.methodFromName(behaviour, "OnRenderImage", 2) : nullptr;
    bool pp1 = image && !IsStub(image) && Hook(image, reinterpret_cast<void*>(&HookedRenderImage), &g_origRenderImage);
    Log("UI-free frame (option Hudless): capture %s%s%s%s", srp ? "after the render pipeline" : "",
        urpUi ? " (URP: before its overlay UI pass)" : "",
        srp && pp1 ? ", " : "", pp1 ? "after PPv1" : srp ? "" : "unavailable (no SRP, no PPv1)");
}

void HudlessFrameStart() {
    if (!g_opt.hudless) return;
    QueueRenderEvent(&OnFrameStart, static_cast<int>(++g_mainFrame & 0x7FFFFFFF));
}

// This frame's texture, only while captures keep coming (the previous frame was captured): a stale one would
// show an old frame in the generated ones.
void* HudlessForEvaluate() {
    unsigned frame = g_renderFrame;
    const Slot& previous = g_slots[(frame + kSlots - 1) % kSlots];
    const Slot& current = g_slots[frame % kSlots];
    return current.texture && previous.texture && previous.frame + 1 == frame ? current.texture : nullptr;
}

const char* HudlessStatus(char* buf, size_t size) {
    const char* problem = g_problem;
    if (!g_opt.hudless) snprintf(buf, size, "UI-free frame: off");
    else if (!FrameLoopReady()) snprintf(buf, size, "UI-free frame: waiting for the frame loop");
    else if (problem) snprintf(buf, size, "UI-free frame: not captured (%s)", problem);
    else snprintf(buf, size, "UI-free frame: %u captures, %s", g_captures.load(), g_lastDesc[0] ? g_lastDesc : "-");
    return buf;
}
