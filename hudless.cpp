// hudless.cpp: the frame without UI for OptiScaler's frame generation (NGX parameter "Opti.Hudless").
//
// Unity draws Screen Space - Overlay UI (uGUI, UI Toolkit, OnGUI) after the render pipeline, straight onto the
// backbuffer. Right before that, the backbuffer holds the finished frame without UI; we copy it into a texture of
// ours. Capture points:
//   HDRP / URP: after RenderPipelineManager.DoRenderLoop_Internal returns (every camera submitted). A pipeline
//               that draws the overlay UI itself (SupportedRenderingFeatures.rendersUIOverlay, URP 14+) is told it
//               doesn't while the option is on, so Unity draws it after the loop as before. Set after
//               RenderPipelineManager.BeginCameraRendering: URP claims the UI after beginContextRendering and leaves
//               the flag to beginCameraRendering callbacks (its AdjustUIOverlayOwnership). Not with HDR output:
//               there the pipeline composites the UI in its final blit, and Unity's own drawing would be wrong.
//               (Capturing inside URP's UI pass instead removed the D3D12 device: a flush inside a render pass.)
//               Unity adds its overlay UI to the screen camera's ScriptableRenderContext.Submit, inside the loop
//               (PEAK: HUD in a copy queued after the loop), so the capture is a command buffer of ours executed
//               into the context before each Submit; the last one of the frame wins. After the loop otherwise.
//   Built-in:   the same command buffer attached to Camera.main at CameraEvent.AfterEverything: after its whole
//               image-effect chain (PPv1 is not always the last one: Valheim adds its own), before Unity's overlay UI.
// A capture later in the frame overwrites an earlier one (a camera rendered by script runs before the main
// rendering). Three textures rotate per frame (player loop); the upscaler call, earlier in the same frame, hands
// OptiScaler the one this frame fills, and OptiScaler reads it at the next present. D3D12 leaves it in
// COPY_SOURCE. Vulkan: not yet.
#include "bridge.h"
#include <dxgi1_4.h>
#include "hudless_cs.h"  // kHudlessCs: hudless.hlsl, compiled by build.bat

namespace {

constexpr int kSlots = 3;
struct Slot {
    IUnknown* texture;  // ID3D11Texture2D / ID3D12Resource, ours
    unsigned frame;     // render frame of its last capture
    bool flipped;       // upside down: copied from a render texture (D3D: Unity renders into those flipped)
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
ForwardFn g_origRenderLoop, g_origBeginCamera;
Managed g_uiBySrp;  // SupportedRenderingFeatures.IsUIOverlayRenderedBySRP(ref bool)

struct {
    Managed active, hdr;  // SupportedRenderingFeatures.get_active, HDROutputSettings.GetActive(int display)
    size_t field;         // its <rendersUIOverlay>k__BackingField
    void* taken;          // main thread: the features object we switched off (restored with the option)
} g_ui;

void Skip(const char* why) {
    static std::atomic<const char*> logged[16];  // each reason once: two reasons can alternate every frame
    g_problem = why;
    for (auto& l : logged) {
        const char* seen = l.load();
        if (seen == why) return;
        if (!seen && l.compare_exchange_strong(seen, why)) return Log("Hudless: %s", why);
    }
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

// The screen as Unity sees it: Display.main's colour buffer (main thread), resolved on the render thread.
// D3D12: the swap chain's current buffer first; Unity's view can lag a frame behind it (HF2: the previous frame's
// buffer, UI included). D3D11: Unity's view first; it renders into one texture of its own while the swap chain's
// buffer 0 (HF2 under OptiScaler) is another, holding the frame already presented, UI included.
struct {
    Managed main, buffers;  // Display.get_main, Display.GetRenderingBuffersImpl(IntPtr, out RenderBuffer, out RenderBuffer)
    size_t nativeDisplay;
    std::atomic<void*> proxy;  // RenderBuffer.m_BufferPtr of the screen's colour
} g_screen;

void UpdateScreenBuffer() {
    if (!g_screen.main.found() || !g_screen.buffers.found()) return;
    auto* display = CallManaged<uint8_t*>(g_screen.main);
    if (!display) return;
    struct { int32_t id; void* ptr; } color{}, depth{};
    CallManaged<void>(g_screen.buffers, *reinterpret_cast<void**>(display + g_screen.nativeDisplay), &color, &depth);
    g_screen.proxy = color.ptr;
}

template <typename T>
T* UnityScreen() {
    auto* resource = static_cast<IUnknown*>(ResolveRenderBuffer(g_screen.proxy));
    T* texture = nullptr;
    if (resource) resource->QueryInterface(IID_PPV_ARGS(&texture));
    return texture;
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

// D3D11: buffer 0 of the swap chain (always the current one in D3D11) through IUnityGraphicsD3D11::GetSwapChain,
// slot 5 since Unity 2020; trusted only when it lives in the same module as GetDevice (a shorter table otherwise).
ID3D11Texture2D* D3D11SwapChainBuffer(void* const* api) {
    HMODULE a = nullptr, b = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(api[0]), &a);
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(api[5]), &b);
    if (!a || a != b) return nullptr;
    IDXGISwapChain* chain = reinterpret_cast<IDXGISwapChain*(__stdcall*)()>(api[5])();
    ID3D11Texture2D* buffer = nullptr;
    if (chain) chain->GetBuffer(0, IID_PPV_ARGS(&buffer));
    return buffer;
}

// D3D11 fallback: the backbuffer while it is still bound (the pipeline's final blit), recognised by its DXGI usage.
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
    ID3D12Resource* chain = D3D12Backbuffer();
    ID3D12Resource* back = UnityScreen<ID3D12Resource>();
    static int mismatches;  // render thread
    if (back && chain && back != chain && mismatches++ < 20)
        Log("Hudless: render frame %u: Unity's screen %p is not the swap chain's current buffer %p (copying the latter)",
            g_renderFrame.load(), static_cast<void*>(back), static_cast<void*>(chain));
    if (chain) std::swap(back, chain);  // the swap chain first
    if (chain) chain->Release();
    if (!back) return Skip("no D3D12 screen buffer");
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
        Log("Hudless: %s texture %p created", g_lastDesc, static_cast<void*>(own));
    }
    static bool told;  // render thread
    bool inUnity = D3D12CopyInUnityList(own, back);
    if (!told) told = true, Log("Hudless: D3D12 copy recorded %s", inUnity ? "into Unity's command list" : "in a list of ours (no recording state)");
    bool copied = inUnity || D3D12CopyToOwn(own, back);
    back->Release();
    if (!copied) return Skip("no D3D12 command list free");
    slot.frame = g_renderFrame, slot.flipped = false, g_captures++, g_problem = nullptr;
}

std::atomic<bool> g_fromBoundTarget;  // built-in: capturing at a UI camera's start
std::atomic<int> g_colorSpace{-1};    // QualitySettings.activeColorSpace: 0 gamma, 1 linear, -1 unknown

// Gamma space: a camera's float target holds gamma-encoded values, read as linear when handed over as float (washed
// out). Converted into `own` (8-bit, the screen's format) through `temp`, the resolved float copy. Render thread.
bool ConvertToScreenFormat(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* src, UINT samples,
                           const D3D11_TEXTURE2D_DESC& floatDesc, ID3D11Texture2D* own) {
    static ID3D11ComputeShader* cs;
    static ID3D11Texture2D* temp;
    static ID3D11ShaderResourceView* tempSrv;
    if (!cs && FAILED(device->CreateComputeShader(kHudlessCs, sizeof(kHudlessCs), nullptr, &cs))) return false;
    D3D11_TEXTURE2D_DESC have{};
    if (temp) temp->GetDesc(&have);
    if (!temp || have.Width != floatDesc.Width || have.Height != floatDesc.Height || have.Format != floatDesc.Format) {
        if (tempSrv) tempSrv->Release(), tempSrv = nullptr;
        if (temp) temp->Release(), temp = nullptr;  // the GPU keeps it alive until queued work using it is done
        if (FAILED(device->CreateTexture2D(&floatDesc, nullptr, &temp))) return false;
        if (FAILED(device->CreateShaderResourceView(temp, nullptr, &tempSrv))) return temp->Release(), temp = nullptr, false;
    }
    ID3D11UnorderedAccessView* uav = nullptr;
    if (FAILED(device->CreateUnorderedAccessView(own, nullptr, &uav))) return false;
    if (samples > 1) ctx->ResolveSubresource(temp, 0, src, 0, floatDesc.Format);
    else ctx->CopyResource(temp, src);
    // Unity's compute state, put back afterwards.
    ID3D11ComputeShader* oldCs = nullptr;
    ID3D11ShaderResourceView* oldSrv = nullptr;
    ID3D11UnorderedAccessView* oldUav = nullptr;
    ctx->CSGetShader(&oldCs, nullptr, nullptr);
    ctx->CSGetShaderResources(0, 1, &oldSrv);
    ctx->CSGetUnorderedAccessViews(0, 1, &oldUav);
    ctx->CSSetShader(cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &tempSrv);
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx->Dispatch((floatDesc.Width + 7) / 8, (floatDesc.Height + 7) / 8, 1);
    ctx->CSSetShader(oldCs, nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &oldSrv);
    ctx->CSSetUnorderedAccessViews(0, 1, &oldUav, nullptr);
    for (IUnknown* u : {static_cast<IUnknown*>(oldCs), static_cast<IUnknown*>(oldSrv), static_cast<IUnknown*>(oldUav),
                        static_cast<IUnknown*>(uav)})
        if (u) u->Release();
    return true;
}

void CaptureD3D11(Slot& slot) {
    IUnityInterfaces* in = g_unityInterfaces;
    auto api = in ? static_cast<ID3D11Device* (__stdcall**)()>(in->getInterfaceSplit(0xAAB37EF87A87D748ull, 0xBF76967F07EFB177ull))
                  : nullptr;
    ID3D11Device* device = api ? api[0]() : nullptr;
    if (!device) return Skip("no D3D11 device");
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    ID3D11Texture2D* chain = D3D11SwapChainBuffer(reinterpret_cast<void* const*>(api));
    ID3D11Texture2D* back = UnityScreen<ID3D11Texture2D>();
    static bool told;  // render thread
    if (back && chain && back != chain && !told)
        told = true, Log("Hudless: D3D11 Unity's screen %p is not the swap chain's buffer %p (copying the former)",
                         static_cast<void*>(back), static_cast<void*>(chain));
    if (back && chain) {
        // Unity renders at the game's resolution and scales into a larger swap chain (a windowed / borderless game
        // below the desktop resolution): no UI-free image of the swap chain's size exists, OptiScaler rejects ours.
        D3D11_TEXTURE2D_DESC b, c;
        back->GetDesc(&b), chain->GetDesc(&c);
        if (b.Width != c.Width || b.Height != c.Height) {
            back->Release(), chain->Release(), context->Release();
            return Skip("the game's resolution differs from the window's (Unity scales the screen): set it to the window's resolution");
        }
    }
    bool flipped = false;
    DXGI_FORMAT screenFormat = DXGI_FORMAT_UNKNOWN;
    if (g_fromBoundTarget && back) {
        // Built-in HDR cameras share one intermediate texture, blitted to the screen only after the last camera: at
        // the UI camera's start the screen still holds the previous frame (UI included), the image is in its target.
        ID3D11RenderTargetView* rtv = nullptr;
        context->OMGetRenderTargets(1, &rtv, nullptr);
        ID3D11Resource* res = nullptr;
        if (rtv) rtv->GetResource(&res), rtv->Release();
        ID3D11Texture2D* bound = nullptr;
        if (res) res->QueryInterface(IID_PPV_ARGS(&bound)), res->Release();
        D3D11_TEXTURE2D_DESC d{}, s{};
        if (bound) bound->GetDesc(&d), back->GetDesc(&s);
        // MSAA (Blue Prince: 4x R16G16B16A16) is resolved into ours below.
        bool use = bound && bound != back && d.Width == s.Width && d.Height == s.Height;
        static bool toldBound;  // render thread
        if (!toldBound && !use)
            toldBound = true, Log("Hudless: bound target not used: %s %ux%u format %d (screen %ux%u)",
                                  !rtv && !res ? "none bound" : bound == back ? "the screen" : "texture", d.Width, d.Height, d.Format, s.Width, s.Height);
        if (use) {
            static bool said;  // render thread
            if (!said) said = true, Log("Hudless: copying the bound target (format %d, %u samples), the screen gets this frame only after the last camera", d.Format, d.SampleDesc.Count);
            back->Release(), back = bound, bound = nullptr, flipped = true, screenFormat = s.Format;
        }
        if (bound) bound->Release();
    }
    if (!back) std::swap(back, chain);  // Unity's screen first
    if (chain) chain->Release();
    if (!back) back = D3D11Backbuffer(context);
    if (!back) return context->Release(), Skip("no D3D11 swap chain, and the backbuffer is not bound after the pipeline");
    D3D11_TEXTURE2D_DESC want;
    back->GetDesc(&want);
    UINT samples = want.SampleDesc.Count;
    want.BindFlags = D3D11_BIND_SHADER_RESOURCE, want.MiscFlags = 0, want.Usage = D3D11_USAGE_DEFAULT, want.CPUAccessFlags = 0;
    if (samples > 1) want.SampleDesc = {1, 0}, want.MipLevels = 1, want.ArraySize = 1;  // resolved, not copied
    // A typeless source (a camera's HDR target) gets its typed twin, so OptiScaler can view ours; CopyResource allows it.
    switch (want.Format) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: want.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: want.Format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: want.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: want.Format = DXGI_FORMAT_R10G10B10A2_UNORM; break;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: want.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; break;
        default: break;
    }
    // shortcut: gamma space into an R8G8B8A8_UNORM screen only (Blue Prince); linear space would need sRGB encoding
    D3D11_TEXTURE2D_DESC floatDesc = want;
    // Unity's screen is typeless (Blue Prince: R8G8B8A8_TYPELESS, the swap chain R8G8B8A8_UNORM)
    bool convert = g_colorSpace == 0 && (screenFormat == DXGI_FORMAT_R8G8B8A8_UNORM || screenFormat == DXGI_FORMAT_R8G8B8A8_TYPELESS) &&
                   (want.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || want.Format == DXGI_FORMAT_R32G32B32A32_FLOAT);
    if (convert) want.Format = DXGI_FORMAT_R8G8B8A8_UNORM, want.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    static bool toldConvert;  // render thread
    if (!toldConvert && flipped && !convert)
        toldConvert = true, Log("Hudless: bound target format %d kept (screen format %d, color space %d)", want.Format, screenFormat, g_colorSpace.load());
    auto own = static_cast<ID3D11Texture2D*>(slot.texture);
    D3D11_TEXTURE2D_DESC have{};
    if (own) own->GetDesc(&have);
    if (!own || have.Width != want.Width || have.Height != want.Height || have.Format != want.Format || have.BindFlags != want.BindFlags) {
        Retire(slot.texture, g_renderFrame + 4), slot.texture = own = nullptr;
        if (FAILED(device->CreateTexture2D(&want, nullptr, &own)))
            return back->Release(), context->Release(), Skip("cannot create the D3D11 texture");
        slot.texture = own;
        sprintf_s(g_lastDesc, "D3D11 %ux%u format %d", want.Width, want.Height, want.Format);
        Log("Hudless: %s texture %p created", g_lastDesc, static_cast<void*>(own));
    }
    if (convert) {
        static bool said;  // render thread
        if (!said) said = true, Log("Hudless: gamma space: float target (format %d) converted to the screen's format %d", floatDesc.Format, want.Format);
        if (!ConvertToScreenFormat(device, context, back, samples, floatDesc, own))
            return back->Release(), context->Release(), Skip("cannot convert the float target to the screen's format");
    } else if (samples > 1) context->ResolveSubresource(own, 0, back, 0, want.Format);
    else context->CopyResource(own, back);
    back->Release();
    context->Release();
    slot.frame = g_renderFrame, slot.flipped = flipped, g_captures++, g_problem = nullptr;
}

void __stdcall OnCapture(int) {
    if (!g_opt.hudless || g_disabled) return;
    int renderer = UnityRenderer();
    Slot& slot = g_slots[g_renderFrame % kSlots];
    if (renderer == kRendererD3D12) CaptureD3D12(slot);
    else if (renderer == kRendererD3D11) CaptureD3D11(slot);
    else Skip("needs D3D11 or D3D12");
}

std::atomic<void*> g_builtinCamera;  // built-in: the camera whose buffer captures; others keep theirs but skip

void __stdcall OnCaptureInList(int id, void* camera) {
    static void* seen[16];  // render thread: first run of each camera's buffer is logged
    for (auto& s : seen) {
        if (s == camera) break;
        if (!s) {
            s = camera, Log("Hudless: capture buffer ran, camera %p%s", camera, camera == g_builtinCamera.load() ? " (chosen)" : " (not chosen, skipped)");
            break;
        }
    }
    if (camera && camera != g_builtinCamera.load()) return;
    OnCapture(id);
}

// Unity's screen (a render buffer) resolves only once one RenderTexture has calibrated the lookup (ngx.cpp
// FindSurface); built-in paths without one (The Long Dark's PPv2) never do it, so Hudless does, with its own texture.
std::atomic<void*> g_calibrationRef;  // a TextureRef, main thread -> render thread

void CalibrateScreenLookup() {  // main thread
    static bool done;
    if (done) return;
    done = true;
    void* rt = nullptr;
    if (Managed m = FindManaged("UnityEngine", "RenderTexture", "GetTemporary", 2, nullptr); m.found()) rt = CallManaged<void*>(m, 16, 16);
    else if (Managed m3 = FindManaged("UnityEngine", "RenderTexture", "GetTemporary", 3, nullptr); m3.found()) rt = CallManaged<void*>(m3, 16, 16, 0);
    if (!rt) return Log("Hudless: no RenderTexture.GetTemporary to set up the screen lookup");
    g_calibrationRef = TextureRef(rt);  // shortcut: the 16x16 temporary texture is never released (one, for the session)
}

void __stdcall OnFrameStart(int frame) {
    g_renderFrame = static_cast<unsigned>(frame);
    if (void* ref = g_calibrationRef.exchange(nullptr)) ResolveTexture(ref);
}

void QueueCapture() {
    if (!g_opt.hudless || !FrameLoopReady()) return;
    QueueRenderEvent(&OnCapture, kHudlessEvent);
}

// Main thread, once the pipeline has claimed the UI for this frame: it reads the flag per camera, Unity's own UI
// drawing after the loop.
void TakeOverlayUi() {
    if (!g_ui.field || !g_ui.active.found()) return;
    auto* features = CallManaged<uint8_t*>(g_ui.active);
    if (!features) return;
    bool& renders = *reinterpret_cast<bool*>(features + g_ui.field);
    bool take = g_opt.hudless && !(g_ui.hdr.found() && CallManaged<bool>(g_ui.hdr, 0));
    if (take && renders) renders = false, g_ui.taken = features;
    else if (!take && g_ui.taken == features) renders = true, g_ui.taken = nullptr;
}

// Before the game's beginCameraRendering callbacks, after URP's per-frame reset (AdjustUIOverlayOwnership, which runs
// before the cameras). A pre-hook: managed exceptions from those callbacks must not cross a frame of ours (see PreHook).
void PreBeginCamera(void*, void*, void*, void*) { TakeOverlayUi(); }

struct {
    void* cbClass;
    const MethodInfo *ctor, *execute;  // CommandBuffer(), ScriptableRenderContext.ExecuteCommandBuffer(CommandBuffer)
    void* cmd;                         // ours: one capture event, recorded once, executed before each Submit
    void (*orig)(void* self, const MethodInfo* method);
    bool hooked;
    unsigned captures;  // main thread: captures executed before a Submit
} g_submit;

// Main thread (the constructor runs game code). camera: null for the SRP buffer, else the built-in camera it goes on.
void* NewCaptureBuffer(void* camera) {
    void* cmd = il2cpp.objectNew ? il2cpp.objectNew(g_submit.cbClass) : nullptr;
    if (!cmd) return nullptr;
    reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_submit.ctor))(cmd, g_submit.ctor);
    if (il2cpp.gchandleNew) il2cpp.gchandleNew(cmd, false);  // kept for the process lifetime
    IssueEvent(cmd, &OnCaptureInList, kHudlessEvent, camera);
    return cmd;
}

// Main thread, the first time a Submit needs it.
bool EnsureCaptureBuffer() { return g_submit.cmd || (g_submit.cmd = NewCaptureBuffer(nullptr)); }

// ScriptableRenderContext.Submit: self is the context struct (by reference, as for any struct method).
void HookedSubmit(void* self, const MethodInfo* method) {
    bool uiBySrp = false;  // the pipeline draws the UI (HDR output): no UI-free backbuffer
    if (g_opt.hudless && g_uiBySrp.found()) CallManaged<void>(g_uiBySrp, &uiBySrp);
    if (g_opt.hudless && !uiBySrp && FrameLoopReady() && EnsureCaptureBuffer()) {
        UpdateScreenBuffer();
        reinterpret_cast<void (*)(void*, void*, const MethodInfo*)>(Code(g_submit.execute))(self, g_submit.cmd, g_submit.execute);
        g_submit.captures++;
    }
    g_submit.orig(self, method);
}

std::atomic<bool> g_srpSeen;  // a render pipeline ran a loop: no built-in camera capture

bool UiBySrp() {
    bool uiBySrp = false;
    if (g_uiBySrp.found()) CallManaged<void>(g_uiBySrp, &uiBySrp);
    if (uiBySrp) Skip("the render pipeline draws the overlay UI itself (HDR output, or the UI could not be moved)");
    return uiBySrp;
}

// With the Submit hook (Mono always): only marks the frame as a render pipeline's, before the loop (a pre-hook, the
// loop runs game callbacks). The flag it checks is the one the last frame left, as after the loop.
void PreRenderLoop(void*, void*, void*, void*) {
    g_srpSeen = true;
    if (g_opt.hudless) UiBySrp();
}

// IL2CPP: the capture right after the loop when no hooked Submit captured inside it (IL2CPP inlined the Submit
// wrapper into the pipeline: Sons of the Forest, HDRP 14). IL2CPP exceptions are C++ ones, which unwind through this
// frame normally.
// shortcut: one game Submit still reaching our hook (a script's own) turns the fallback off for that frame.
void HookedRenderLoop(void* a, void* b, void* c, void* d, void* e, void* f) {
    unsigned before = g_submit.captures;
    g_origRenderLoop(a, b, c, d, e, f);
    g_srpSeen = true;
    if (!g_opt.hudless || UiBySrp() || g_submit.captures != before) return;
    static bool told;  // main thread
    if (!told && g_submit.hooked) told = true, Log("Hudless: no hooked Submit ran in the render loop (inlined), capturing after the loop");
    UpdateScreenBuffer(), QueueCapture();
}

// Built-in pipeline: the capture buffer goes on a camera once (Unity keeps it with the camera):
//   the scene camera: Camera.main, or without it the screen camera drawn last that is not UI-only (The Long Dark
//   in-game: CameraGlobalRT draws its padded texture to the screen, an NGUI camera on the UI layer draws on top);
//   when a UI-only screen camera draws after the scene camera, the start of that camera (The Long Dark: the scene
//   camera reaches the screen only after its AfterEverything, which still holds the last frame, UI included);
//   otherwise the end of the scene camera, after its image effects.
// A camera that loses the role keeps its buffer (each camera has its own), whose capture then skips itself.
struct {
    Managed main, target, all, depth, mask, name;  // Camera.get_main / targetTexture / allCameras / depth / cullingMask, Object.get_name
    const MethodInfo* add;  // Camera.AddCommandBuffer(CameraEvent, CommandBuffer)
    void* scene;            // main thread: the scene camera last seen (identity only; IL2CPP and Unity's Mono don't move objects)
    struct Given { void* camera; int event; } given[16], chosen;  // main thread: buffers added, so none twice
    bool usable;
} g_builtin;
constexpr int kBeforeForwardOpaque = 10, kAfterEverything = 20;  // CameraEvent
constexpr int kUiLayer = 1 << 5;                                  // Unity's built-in "UI" layer

const char* CameraName(void* camera, char (&text)[64]) {
    strcpy_s(text, "?");
    if (auto* s = CallManaged<uint8_t*>(g_builtin.name, camera)) {  // managed string: length +0x10, UTF-16 +0x14
        int len = (std::min)(*reinterpret_cast<int*>(s + 0x10), 63);
        for (int k = 0; k < len; ++k) text[k] = static_cast<char>(reinterpret_cast<wchar_t*>(s + 0x14)[k]);
        text[len] = 0;
    }
    return text;
}

void AttachCapture() {
    void* main = CallManaged<void*>(g_builtin.main);
    if (main && CallManaged<void*>(g_builtin.target, main)) return Skip("the main camera renders into a texture, not the screen");
    static unsigned frames;
    if (frames++ % 60 && g_builtin.chosen.camera && main == g_builtin.scene) return;  // allCameras allocates: not every frame
    void* scene = main;
    float sceneDepth = main && g_builtin.depth.found() ? CallManaged<float>(g_builtin.depth, main) : 0.0f;
    struct { void* camera; float depth; } ui[16];
    int uis = 0, otherCount = 0;
    float others[16];         // screen cameras other than the scene one (UI-only ones included; they count only after it)
    char cameras[512] = "";  // logged when the pick changes
    if (auto* array = CallManaged<uint8_t*>(g_builtin.all)) {      // enabled cameras
        size_t count = *reinterpret_cast<size_t*>(array + 0x18);  // managed array: length +0x18, elements +0x20
        for (size_t i = 0; i < count; ++i) {
            void* c = reinterpret_cast<void**>(array + 0x20)[i];
            if (!c) continue;
            char cn[64];
            size_t used = strlen(cameras);
            sprintf_s(cameras + used, sizeof(cameras) - used, " %s(depth %.1f, mask 0x%X%s)", CameraName(c, cn),
                      CallManaged<float>(g_builtin.depth, c), CallManaged<int>(g_builtin.mask, c),
                      CallManaged<void*>(g_builtin.target, c) ? ", to texture" : "");
            if (CallManaged<void*>(g_builtin.target, c)) continue;
            float depth = CallManaged<float>(g_builtin.depth, c);
            if (CallManaged<int>(g_builtin.mask, c) == kUiLayer) {
                if (uis < 16) ui[uis++] = {c, depth};
            } else if (!main && (!scene || depth > sceneDepth)) {
                scene = c, sceneDepth = depth;
            }
            if (c != scene) others[otherCount < 16 ? otherCount++ : 15] = depth;
        }
    }
    bool later = false;  // a non-UI-only screen camera after the scene one (Blue Prince: DRAFT CAM, UI OVERLAY CAM, ...)
    for (int i = 0; i < otherCount; ++i) later |= others[i] > sceneDepth;
    g_builtin.scene = main;
    if (!scene) return Skip("no main camera, and no other camera draws to the screen");
    decltype(g_builtin.chosen) pick{scene, kAfterEverything};
    float uiDepth = 0.0f;
    for (int i = 0; i < uis; ++i)
        if (ui[i].depth > sceneDepth && (pick.event != kBeforeForwardOpaque || ui[i].depth < uiDepth))
            pick = {ui[i].camera, kBeforeForwardOpaque}, uiDepth = ui[i].depth;
    // Built-in cameras after the scene one share its intermediate texture, which reaches the screen only after the
    // last camera: the screen still holds the previous frame, UI included, the image is in the bound target.
    bool fromBound = pick.event == kBeforeForwardOpaque || later;
    if (pick.camera == g_builtin.chosen.camera && pick.event == g_builtin.chosen.event && fromBound == g_fromBoundTarget) return;
    g_builtin.chosen = pick;
    g_builtinCamera = pick.camera;
    g_fromBoundTarget = fromBound;
    Log("Hudless: cameras:%s%s", cameras, pick.event == kAfterEverything && later ? " (later cameras: copying the bound target)" : "");
    static Managed space = FindManaged("UnityEngine", "QualitySettings", "get_activeColorSpace", 0, "UnityEngine.QualitySettings::get_activeColorSpace");
    g_colorSpace = space.found() ? CallManaged<int>(space) : -1;
    Log("Hudless: color space %s", g_colorSpace < 0 ? "?" : g_colorSpace == 1 ? "linear" : "gamma");
    char name[64], sceneName[64];
    if (pick.event == kBeforeForwardOpaque)
        Log("Hudless: capture at the start of UI camera %s, after scene camera %s%s", CameraName(pick.camera, name),
            CameraName(scene, sceneName), main ? "" : " (no Camera.main)");
    else
        Log("Hudless: capture after camera %s (%p)'s image effects (%s)", CameraName(scene, name), pick.camera,
            main ? "the main camera" : "no Camera.main: the last screen camera that is not UI-only");
    for (auto& g : g_builtin.given)
        if (g.camera == pick.camera && g.event == pick.event) return;
    void* cmd = NewCaptureBuffer(pick.camera);  // its own buffer: only the chosen camera's capture runs
    if (!cmd) return Skip("cannot make the capture command buffer");
    reinterpret_cast<void (*)(void*, int, void*, const MethodInfo*)>(Code(g_builtin.add))(pick.camera, pick.event, cmd, g_builtin.add);
    for (auto& g : g_builtin.given)
        if (!g.camera) return void(g = pick);
}

}  // namespace

void InstallHudless() {
    void* manager = FindClass("UnityEngine.Rendering", "RenderPipelineManager");
    const MethodInfo* loop = manager ? il2cpp.methodFromName(manager, "DoRenderLoop_Internal", -1) : nullptr;
    g_uiBySrp = FindManaged("UnityEngine.Rendering", "SupportedRenderingFeatures", "IsUIOverlayRenderedBySRP", 1, nullptr);
    void* context = FindClass("UnityEngine.Rendering", "ScriptableRenderContext");
    const MethodInfo* submit = context ? il2cpp.methodFromName(context, "Submit", 0) : nullptr;
    g_submit.cbClass = FindClass("UnityEngine.Rendering", "CommandBuffer");
    g_submit.ctor = g_submit.cbClass ? il2cpp.methodFromName(g_submit.cbClass, ".ctor", 0) : nullptr;
    g_submit.execute = context ? il2cpp.methodFromName(context, "ExecuteCommandBuffer", 1) : nullptr;
    // shortcut: IL2CPP may inline Submit (a two-line wrapper) into URP; then only the after-loop capture runs
    g_submit.hooked = submit && g_submit.ctor && g_submit.execute && il2cpp.objectNew && (g_game.issueEvent || g_game.issueIcall) &&
                      !IsStub(submit) && Hook(submit, reinterpret_cast<void*>(&HookedSubmit), &g_submit.orig);
    g_screen.main = FindManaged("UnityEngine", "Display", "get_main", 0, nullptr);
    g_screen.buffers = FindManaged("UnityEngine", "Display", "GetRenderingBuffersImpl", 3, "UnityEngine.Display::GetRenderingBuffersImpl");
    bool displayOk = true;
    g_screen.nativeDisplay = FieldOffset(FindClass("UnityEngine", "Display"), "nativeDisplay", false, displayOk);
    if (!displayOk) g_screen.main = {};
    g_ui.active = FindManaged("UnityEngine.Rendering", "SupportedRenderingFeatures", "get_active", 0, nullptr);
    g_ui.hdr = FindManaged("UnityEngine", "HDROutputSettings", "GetActive", 1, "UnityEngine.HDROutputSettings::GetActive");
    bool fieldOk = true;
    size_t field = FieldOffset(FindClass("UnityEngine.Rendering", "SupportedRenderingFeatures"), "<rendersUIOverlay>k__BackingField", false, fieldOk);
    g_ui.field = fieldOk ? field : 0;  // 0: an object header, never the field
    bool srp = loop && !IsStub(loop) &&
               (g_submit.hooked && g_mono ? PreHook(loop, &PreRenderLoop, reinterpret_cast<void**>(&g_origRenderLoop))
                                : Hook(loop, reinterpret_cast<void*>(&HookedRenderLoop), &g_origRenderLoop));
    const MethodInfo* begin = manager ? il2cpp.methodFromName(manager, "BeginCameraRendering", 2) : nullptr;
    bool takeUi = srp && begin && !IsStub(begin) && PreHook(begin, &PreBeginCamera, reinterpret_cast<void**>(&g_origBeginCamera));
    void* cameraClass = FindClass("UnityEngine", "Camera");
    g_builtin.main = FindManaged("UnityEngine", "Camera", "get_main", 0, "UnityEngine.Camera::get_main");
    g_builtin.target = FindManaged("UnityEngine", "Camera", "get_targetTexture", 0, nullptr);
    g_builtin.all = FindManaged("UnityEngine", "Camera", "get_allCameras", 0, nullptr);
    g_builtin.depth = FindManaged("UnityEngine", "Camera", "get_depth", 0, nullptr);
    g_builtin.mask = FindManaged("UnityEngine", "Camera", "get_cullingMask", 0, nullptr);
    g_builtin.name = FindManaged("UnityEngine", "Object", "get_name", 0, nullptr);
    g_builtin.add = cameraClass ? il2cpp.methodFromName(cameraClass, "AddCommandBuffer", 2) : nullptr;
    g_builtin.usable = g_builtin.main.found() && g_builtin.target.found() && g_builtin.add && !IsStub(g_builtin.add) &&
                       g_submit.ctor && il2cpp.objectNew && (g_game.issueEvent || g_game.issueIcall);
    Log("Hudless: capture %s; built-in pipeline: %s",
        srp ? (g_submit.hooked ? "before each ScriptableRenderContext.Submit" : "after the render pipeline") : "unavailable for render pipelines",
        g_builtin.usable ? "after the main camera's image effects" : "unavailable");
    if (srp) Log("Hudless: a pipeline's own overlay UI %s", takeUi && g_ui.field && g_ui.active.found() ? "is moved after the render loop while the option is on" : "cannot be moved (BeginCameraRendering or SupportedRenderingFeatures missing)");
}

void HudlessFrameStart() {
    if (!g_opt.hudless) return;
    QueueRenderEvent(&OnFrameStart, static_cast<int>(++g_mainFrame & 0x7FFFFFFF));
    // Built-in: once frames have run without a render pipeline loop (an SRP ignores camera command buffers anyway)
    if (g_builtin.usable && !g_srpSeen && g_mainFrame > 2) CalibrateScreenLookup(), AttachCapture(), UpdateScreenBuffer();
}

// This frame's texture, only while captures keep coming (the previous frame was captured): a stale one would
// show an old frame in the generated ones.
void* HudlessForEvaluate(bool* flipped) {
    unsigned frame = g_renderFrame;
    const Slot& previous = g_slots[(frame + kSlots - 1) % kSlots];
    const Slot& current = g_slots[frame % kSlots];
    *flipped = current.flipped;
    if (current.texture && previous.texture && previous.frame + 1 == frame) return current.texture;
    if (g_captures) Skip("no capture in the previous frame (the camera holding the capture did not render?)");
    return nullptr;
}

const char* HudlessStatus(char* buf, size_t size) {
    const char* problem = g_problem;
    if (!g_opt.hudless) snprintf(buf, size, "Hudless: off");
    else if (!FrameLoopReady()) snprintf(buf, size, "Hudless: waiting for the frame loop");
    else if (problem) snprintf(buf, size, "Hudless: not captured (%s)", problem);
    else snprintf(buf, size, "Hudless: %u captures, %s", g_captures.load(), g_lastDesc[0] ? g_lastDesc : "-");
    return buf;
}
