// hudless.cpp: the frame without UI for OptiScaler's frame generation (NGX parameter "Opti.Hudless").
//
// Unity draws overlay UI after the render pipeline, straight onto the backbuffer, so just before that the
// backbuffer holds the UI-free frame; we copy it into a texture of ours.
// How it works: docs/DESIGN.md, "Hudless capture points".
#include "bridge.h"
#include <dxgi1_4.h>
#include "srgbencode_cs.h" // kSrgbEncodeCs: srgbencode.hlsl, compiled by build.bat

namespace
{

constexpr int kSlots = 3;
struct Slot
{
    IUnknown* texture; // ID3D11Texture2D / ID3D12Resource, ours
    unsigned frame;    // render frame of its last capture
    bool flipped;      // upside down: copied from a render texture (D3D: Unity renders into those flipped)
};
Slot g_slots[kSlots]; // render thread
struct Retired
{
    IUnknown* texture;
    UINT64 after; // D3D12: frame fence value; D3D11: render frame
} g_retired[8];

std::atomic<unsigned> g_mainFrame;   // main thread: frames started with the option on
std::atomic<unsigned> g_renderFrame; // render thread: the frame its commands belong to
std::atomic<unsigned> g_captures;
std::atomic<const char*> g_problem; // last reason a capture was skipped (string literal)
char g_lastDesc[64];                // status: what the last capture copied

using ForwardFn = void (*)(void*, void*, void*, void*, void*, void*); // any static call of up to 6 arguments
ForwardFn g_origRenderLoop, g_origBeginCamera;
Managed g_uiBySrp; // SupportedRenderingFeatures.IsUIOverlayRenderedBySRP(ref bool)

struct
{
    Managed active, hdr; // SupportedRenderingFeatures.get_active, HDROutputSettings.GetActive(int display)
    size_t field;        // its <rendersUIOverlay>k__BackingField
    void* taken;         // main thread: the features object we switched off (restored with the option)
} g_ui;

void Skip(const char* why)
{
    static std::atomic<const char*> logged[16]; // each reason once: two reasons can alternate every frame
    g_problem = why;
    for (auto& l : logged)
    {
        const char* seen = l.load();
        if (seen == why)
            return;
        if (!seen && l.compare_exchange_strong(seen, why))
            return Log("Hudless: %s", why);
    }
}

void Retire(IUnknown* texture, UINT64 after)
{
    if (!texture)
        return;
    UINT64 done = g_d3d12 ? D3D12Completed() : g_renderFrame.load();
    for (Retired& r : g_retired)
        if (r.texture && r.after <= done)
            r.texture->Release(), r.texture = nullptr;
    for (Retired& r : g_retired)
        if (!r.texture)
            return void(r = { texture, after });
    texture->Release(); // shortcut: 8 resizes inside the GPU's latency is not expected; released unsafely
}

// The screen as Unity sees it: Display.main's colour buffer (main thread), resolved on the render thread.
// D3D12: the swap chain's current buffer first; Unity's view can lag a frame behind it (HF2: the previous frame's
// buffer, UI included). D3D11: Unity's view first; it renders into one texture of its own while the swap chain's
// buffer 0 (HF2 under OptiScaler) is another, holding the frame already presented, UI included.
struct
{
    Managed main,
        buffers; // Display.get_main, Display.GetRenderingBuffersImpl(IntPtr, out RenderBuffer, out RenderBuffer)
    size_t nativeDisplay;
    std::atomic<void*> proxy; // RenderBuffer.m_BufferPtr of the screen's colour
} g_screen;

void UpdateScreenBuffer()
{
    if (!g_screen.main.found() || !g_screen.buffers.found())
        return;
    auto* display = CallManaged<uint8_t*>(g_screen.main);
    if (!display)
        return;
    struct
    {
        int32_t id;
        void* ptr;
    } color {}, depth {};
    CallManaged<void>(g_screen.buffers, *reinterpret_cast<void**>(display + g_screen.nativeDisplay), &color, &depth);
    g_screen.proxy = color.ptr;
}

template <typename T> T* UnityScreen()
{
    auto* resource = static_cast<IUnknown*>(ResolveRenderBuffer(g_screen.proxy));
    T* texture = nullptr;
    if (resource)
        resource->QueryInterface(IID_PPV_ARGS(&texture));
    return texture;
}

// D3D12: the swap chain's current buffer through Unity's IUnityGraphicsD3D12v7/v6::GetSwapChain.
ID3D12Resource* D3D12Backbuffer()
{
    IUnityInterfaces* in = g_unityInterfaces;
    if (!in)
        return nullptr;
    auto v7 = static_cast<void* const*>(in->Get(0x4624B0DA41B64AACull, 0x915AABCB9BC3F0D3ull));
    auto v6 =
        v7 ? nullptr : static_cast<void* const*>(in->Get(0xA396DCE58CAC4D78ull, 0xAFDD9B281F20B840ull));
    auto getSwapChain = reinterpret_cast<IDXGISwapChain*(__stdcall*) ()>(v7 ? v7[1] : v6 ? v6[1] : nullptr);
    IDXGISwapChain* chain = getSwapChain ? getSwapChain() : nullptr;
    IDXGISwapChain3* chain3 = nullptr;
    if (!chain || FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain3))))
        return nullptr;
    ID3D12Resource* buffer = nullptr;
    chain3->GetBuffer(chain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer));
    chain3->Release();
    return buffer;
}

// D3D11: buffer 0 of the swap chain (always the current one in D3D11) through IUnityGraphicsD3D11::GetSwapChain,
// slot 5 since Unity 2020; trusted only when it lives in the same module as GetDevice (a shorter table otherwise).
ID3D11Texture2D* D3D11SwapChainBuffer(void* const* api)
{
    HMODULE a = nullptr, b = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(api[0]), &a);
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(api[5]), &b);
    if (!a || a != b)
        return nullptr;
    IDXGISwapChain* chain = reinterpret_cast<IDXGISwapChain*(__stdcall*) ()>(api[5])();
    ID3D11Texture2D* buffer = nullptr;
    if (chain)
        chain->GetBuffer(0, IID_PPV_ARGS(&buffer));
    return buffer;
}

// D3D11 fallback: the backbuffer while it is still bound (the pipeline's final blit), recognised by its DXGI usage.
ID3D11Texture2D* D3D11Backbuffer(ID3D11DeviceContext* context)
{
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv)
        return nullptr;
    ID3D11Resource* resource = nullptr;
    rtv->GetResource(&resource);
    rtv->Release();
    IDXGIResource* dxgi = nullptr;
    DXGI_USAGE usage = 0;
    if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&dxgi))))
        dxgi->GetUsage(&usage), dxgi->Release();
    ID3D11Texture2D* texture = nullptr;
    if (usage & DXGI_USAGE_BACK_BUFFER)
        resource->QueryInterface(IID_PPV_ARGS(&texture));
    if (resource)
        resource->Release();
    return texture;
}

void CaptureD3D12(Slot& slot)
{
    if (!g_d3d12)
        return Skip("waiting for the first D3D12 upscaler frame");
    ID3D12Resource* chain = D3D12Backbuffer();
    ID3D12Resource* back = UnityScreen<ID3D12Resource>();
    static int mismatches; // render thread
    if (back && chain && back != chain && mismatches++ < 20)
        Log("Hudless: render frame %u: Unity's screen %p is not the swap chain's current buffer %p (copying the "
            "latter)",
            g_renderFrame.load(), static_cast<void*>(back), static_cast<void*>(chain));
    if (chain)
        std::swap(back, chain); // the swap chain first
    if (chain)
        chain->Release();
    if (!back)
        return Skip("no D3D12 screen buffer");
    D3D12_RESOURCE_DESC want = back->GetDesc();
    want.Flags = D3D12_RESOURCE_FLAG_NONE;
    auto own = static_cast<ID3D12Resource*>(slot.texture);
    D3D12_RESOURCE_DESC have = own ? own->GetDesc() : D3D12_RESOURCE_DESC {};
    if (!own || have.Width != want.Width || have.Height != want.Height || have.Format != want.Format)
    {
        // This frame's upscaler call already handed it to OptiScaler, which reads it at the coming present (maybe
        // on its own queue): kept until the GPU is two frames past this one.
        Retire(slot.texture, D3D12NextFence() + 2), slot.texture = own = nullptr;
        D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };
        ID3D12Device* device = nullptr;
        back->GetDevice(IID_PPV_ARGS(&device));
        HRESULT hr =
            device ? device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &want,
                                                     D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&own))
                   : E_FAIL;
        if (device)
            device->Release();
        if (FAILED(hr))
            return back->Release(), Skip("cannot create the D3D12 texture");
        slot.texture = own;
        sprintf_s(g_lastDesc, "D3D12 %llux%u format %d", want.Width, want.Height, want.Format);
        Log("Hudless: %s texture %p created", g_lastDesc, static_cast<void*>(own));
    }
    static bool told; // render thread
    bool inUnity = D3D12CopyInUnityList(own, back);
    if (!told)
        told = true, Log("Hudless: D3D12 copy recorded %s",
                         inUnity ? "into Unity's command list" : "in a list of ours (no recording state)");
    bool copied = inUnity || D3D12CopyToOwn(own, back);
    back->Release();
    if (!copied)
        return Skip("no D3D12 command list free");
    slot.frame = g_renderFrame, slot.flipped = false, g_captures++, g_problem = nullptr;
}

std::atomic<bool> g_fromBoundTarget; // built-in: capturing at a UI camera's start
std::atomic<bool> g_linearSpace;     // built-in: QualitySettings.activeColorSpace is linear

// Linear values (a linear-space game's HDR float target) encoded to sRGB into `own`, as Unity's final blit to the
// screen encodes them; false: not done (the caller copies as is). Unity's compute state is put back.
bool EncodeSrgb11(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* src, ID3D11Texture2D* own,
                  UINT w, UINT h)
{
    static ID3D11ComputeShader* cs; // render thread
    static ID3D11Device* csDevice;
    static bool failed;
    if (csDevice != device)
    {
        if (cs)
            cs->Release(), cs = nullptr;
        csDevice = device;
        failed = FAILED(device->CreateComputeShader(kSrgbEncodeCs, sizeof(kSrgbEncodeCs), nullptr, &cs));
        if (failed)
            Log("Hudless: the sRGB encode shader failed to compile on this device, copying as is");
    }
    if (failed)
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv {};
    sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    bool ok = SUCCEEDED(device->CreateShaderResourceView(src, &sv, &srv)) &&
              SUCCEEDED(device->CreateUnorderedAccessView(own, nullptr, &uav));
    if (ok)
    {
        // The source is the render target bound right now: D3D11 hands a shader nothing for it while it stays bound
        ID3D11RenderTargetView* oldRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
        ID3D11DepthStencilView* oldDsv = nullptr;
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, &oldDsv);
        ID3D11ComputeShader* oldCs = nullptr;
        ID3D11ShaderResourceView* oldSrv = nullptr;
        ID3D11UnorderedAccessView* oldUav = nullptr;
        context->CSGetShader(&oldCs, nullptr, nullptr);
        context->CSGetShaderResources(0, 1, &oldSrv);
        context->CSGetUnorderedAccessViews(0, 1, &oldUav);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->CSSetShader(cs, nullptr, 0);
        context->CSSetShaderResources(0, 1, &srv);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        ID3D11ShaderResourceView* noSrv = nullptr;
        context->CSSetShaderResources(0, 1, &noSrv); // unbound before the source goes back to being a target
        context->CSSetShader(oldCs, nullptr, 0);
        context->CSSetUnorderedAccessViews(0, 1, &oldUav, nullptr);
        context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, oldDsv);
        context->CSSetShaderResources(0, 1, &oldSrv);
        for (IUnknown* u : { static_cast<IUnknown*>(oldCs), static_cast<IUnknown*>(oldSrv),
                             static_cast<IUnknown*>(oldUav), static_cast<IUnknown*>(oldDsv) })
            if (u)
                u->Release();
        for (ID3D11RenderTargetView* v : oldRtv)
            if (v)
                v->Release();
    }
    if (srv)
        srv->Release();
    if (uav)
        uav->Release();
    return ok;
}

// source: a pipeline's own capture texture (AddRef'd; a render texture, so upside down), else Unity's screen.
void CaptureD3D11(Slot& slot, ID3D11Texture2D* source = nullptr)
{
    IUnityInterfaces* in = g_unityInterfaces;
    auto api = in ? static_cast<ID3D11Device*(__stdcall**) ()>(
                        in->Get(0xAAB37EF87A87D748ull, 0xBF76967F07EFB177ull))
                  : nullptr;
    ID3D11Device* device = api ? api[0]() : nullptr;
    if (!device)
        return source ? source->Release() : 0, Skip("no D3D11 device");
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    ID3D11Texture2D* chain = D3D11SwapChainBuffer(reinterpret_cast<void* const*>(api));
    ID3D11Texture2D* back = source ? source : UnityScreen<ID3D11Texture2D>();
    static bool told; // render thread
    if (!source && back && chain && back != chain && !told)
        told = true, Log("Hudless: D3D11 Unity's screen %p is not the swap chain's buffer %p (copying the former)",
                         static_cast<void*>(back), static_cast<void*>(chain));
    if (back && chain)
    {
        // Unity renders at the game's resolution and scales into a larger swap chain (a windowed / borderless game
        // below the desktop resolution): no UI-free image of the swap chain's size exists, OptiScaler rejects ours.
        D3D11_TEXTURE2D_DESC b, c;
        back->GetDesc(&b), chain->GetDesc(&c);
        if (b.Width != c.Width || b.Height != c.Height)
        {
            back->Release(), chain->Release(), context->Release();
            if (source)
                return; // another camera's texture (a portrait), not the frame
            return Skip("the game's resolution differs from the window's (Unity scales the screen): set it to the "
                        "window's resolution");
        }
    }
    // Without Unity's screen (no screen lookup) the swap chain's buffer stands in, also for the UI camera's start.
    if (!back)
        std::swap(back, chain); // Unity's screen first
    if (chain)
        chain->Release();
    if (!back)
        back = D3D11Backbuffer(context);
    if (!back)
        return context->Release(), Skip("no D3D11 swap chain, and the backbuffer is not bound after the pipeline");
    bool flipped = source != nullptr;
    if (g_fromBoundTarget && back && !source)
    {
        // Built-in HDR cameras share one intermediate texture, blitted to the screen only after the last camera: at
        // the UI camera's start the screen still holds the previous frame (UI included), the image is in its target.
        ID3D11RenderTargetView* rtv = nullptr;
        context->OMGetRenderTargets(1, &rtv, nullptr);
        ID3D11Resource* res = nullptr;
        if (rtv)
            rtv->GetResource(&res), rtv->Release();
        ID3D11Texture2D* bound = nullptr;
        if (res)
            res->QueryInterface(IID_PPV_ARGS(&bound)), res->Release();
        D3D11_TEXTURE2D_DESC d {}, s {};
        if (bound)
            bound->GetDesc(&d), back->GetDesc(&s);
        if (bound && bound != back && d.Width == s.Width && d.Height == s.Height && d.SampleDesc.Count == 1)
        {
            static bool said; // render thread
            if (!said)
                said = true,
                Log("Hudless: copying the UI camera's target (format %d), the screen gets this frame only after it",
                    d.Format);
            back->Release(), back = bound, bound = nullptr, flipped = true;
        }
        static bool rejected; // render thread
        if (!flipped && !rejected && (rejected = true)) // also when the bound target is the screen itself
            Log("Hudless: at the UI camera's start the bound target %p (%ux%u format %d, %u samples) is not taken, "
                "copying the screen %p (%ux%u format %d)",
                static_cast<void*>(bound), d.Width, d.Height, d.Format, d.SampleDesc.Count, static_cast<void*>(back),
                s.Width, s.Height, s.Format);
        if (bound)
            bound->Release();
    }
    D3D11_TEXTURE2D_DESC want;
    back->GetDesc(&want);
    // A linear-space game's HDR float target (the UI camera's start): linear values, encoded to sRGB on the way
    bool encode = flipped && !source && g_linearSpace && g_opt.hudlessSrgb &&
                  (want.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS || want.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    want.BindFlags = D3D11_BIND_SHADER_RESOURCE | (encode ? D3D11_BIND_UNORDERED_ACCESS : 0u), want.MiscFlags = 0,
    want.Usage = D3D11_USAGE_DEFAULT, want.CPUAccessFlags = 0;
    // A typeless source (a camera's HDR target) gets its typed twin, so OptiScaler can view ours; CopyResource allows
    // it.
    switch (want.Format)
    {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        want.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        break;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        want.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        break;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        want.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        break;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        want.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        break;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        want.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        break;
    default:
        break;
    }
    auto own = static_cast<ID3D11Texture2D*>(slot.texture);
    D3D11_TEXTURE2D_DESC have {};
    if (own)
        own->GetDesc(&have);
    if (!own || have.Width != want.Width || have.Height != want.Height || have.Format != want.Format ||
        have.BindFlags != want.BindFlags)
    {
        Retire(slot.texture, g_renderFrame + 4), slot.texture = own = nullptr;
        if (FAILED(device->CreateTexture2D(&want, nullptr, &own)))
            return back->Release(), context->Release(), Skip("cannot create the D3D11 texture");
        slot.texture = own;
        sprintf_s(g_lastDesc, "D3D11 %ux%u format %d", want.Width, want.Height, want.Format);
        Log("Hudless: %s texture %p created", g_lastDesc, static_cast<void*>(own));
    }
    bool encoded = encode && EncodeSrgb11(device, context, back, own, want.Width, want.Height);
    if (!encoded)
        context->CopyResource(own, back);
    static bool toldEncode; // render thread
    if (encode && !toldEncode && (toldEncode = true))
        Log("Hudless: linear colour space, the HDR target %s", encoded ? "encoded to sRGB as Unity's final blit does"
                                                                         : "copied as is (sRGB encode failed)");
    back->Release();
    context->Release();
    slot.frame = g_renderFrame, slot.flipped = flipped, g_captures++, g_problem = nullptr;
}

void __stdcall OnCapture(int)
{
    if (!g_opt.hudless || g_disabled)
        return;
    int renderer = UnityRenderer();
    Slot& slot = g_slots[g_renderFrame % kSlots];
    if (renderer == kRendererD3D12)
        CaptureD3D12(slot);
    else if (renderer == kRendererD3D11)
        CaptureD3D11(slot);
    else
        Skip("needs D3D11 or D3D12");
}

void __stdcall OnCaptureInList(int id, void*) { OnCapture(id); }

void __stdcall OnCaptureTexture(int, void* ref)
{
    if (!g_opt.hudless || g_disabled)
        return;
    auto* native = static_cast<IUnknown*>(ResolveTexture(ref));
    ID3D11Texture2D* source = nullptr;
    if (!native || FAILED(native->QueryInterface(IID_PPV_ARGS(&source))))
        return Skip("the render pipeline's capture texture is not a D3D11 texture");
    CaptureD3D11(g_slots[g_renderFrame % kSlots], source);
}

std::atomic<unsigned> g_ownCaptureFrame; // main thread: the frame a render pipeline queued its own capture in

// Unity's screen (a render buffer) resolves only once one RenderTexture has calibrated the lookup (ngx.cpp
// FindSurface); built-in paths without one (The Long Dark's PPv2) never do it, so Hudless does, with its own texture.
std::atomic<void*> g_calibrationRef; // a TextureRef, main thread -> render thread

void CalibrateScreenLookup()
{ // main thread
    static bool done;
    if (done)
        return;
    done = true;
    void* rt = nullptr;
    if (Managed m = FindManaged("UnityEngine", "RenderTexture", "GetTemporary", 2, nullptr); m.found())
        rt = CallManaged<void*>(m, 16, 16);
    else if (Managed m3 = FindManaged("UnityEngine", "RenderTexture", "GetTemporary", 3, nullptr); m3.found())
        rt = CallManaged<void*>(m3, 16, 16, 0);
    if (!rt)
        return Log("Hudless: no RenderTexture.GetTemporary to set up the screen lookup");
    g_calibrationRef = TextureRef(rt); // shortcut: the 16x16 temporary texture is never released (one, for the session)
}

void __stdcall OnFrameStart(int frame)
{
    g_renderFrame = static_cast<unsigned>(frame);
    if (void* ref = g_calibrationRef.exchange(nullptr))
        ResolveTexture(ref);
}

void QueueCapture()
{
    if (!g_opt.hudless || !FrameLoopReady())
        return;
    QueueRenderEvent(&OnCapture, kHudlessEvent);
}

// Main thread, once the pipeline has claimed the UI for this frame: it reads the flag per camera, Unity's own UI
// drawing after the loop.
void TakeOverlayUi()
{
    if (!g_ui.field || !g_ui.active.found())
        return;
    auto* features = CallManaged<uint8_t*>(g_ui.active);
    if (!features)
        return;
    bool& renders = *reinterpret_cast<bool*>(features + g_ui.field);
    bool take = g_opt.hudless && !(g_ui.hdr.found() && CallManaged<bool>(g_ui.hdr, 0));
    if (take && renders)
        renders = false, g_ui.taken = features;
    else if (!take && g_ui.taken == features)
        renders = true, g_ui.taken = nullptr;
}

// Before the game's beginCameraRendering callbacks, after URP's per-frame reset (AdjustUIOverlayOwnership, which runs
// before the cameras). A pre-hook: managed exceptions from those callbacks must not cross a frame of ours (see
// PreHook).
void PreBeginCamera(void*, void*, void*, void*) { TakeOverlayUi(); }

struct
{
    void* cbClass;
    const MethodInfo *ctor, *execute; // CommandBuffer(), ScriptableRenderContext.ExecuteCommandBuffer(CommandBuffer)
    void* cmd;                        // ours: one capture event, recorded once, executed before each Submit
    void (*orig)(void* self, const MethodInfo* method);
    bool hooked;
    unsigned captures; // main thread: captures executed before a Submit
} g_submit;

// Main thread, the first time a Submit needs it (the constructor runs game code).
bool EnsureCaptureBuffer()
{
    if (g_submit.cmd)
        return true;
    void* cmd = il2cpp.objectNew ? il2cpp.objectNew(g_submit.cbClass) : nullptr;
    if (!cmd)
        return false;
    reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_submit.ctor))(cmd, g_submit.ctor);
    if (il2cpp.gchandleNew)
        il2cpp.gchandleNew(cmd, false); // kept for the process lifetime
    IssueEvent(cmd, &OnCaptureInList, kHudlessEvent, nullptr);
    g_submit.cmd = cmd;
    return true;
}

// The screen as it is at this point of the context's commands.
void ExecuteCapture(void* context)
{
    UpdateScreenBuffer();
    reinterpret_cast<void (*)(void*, void*, const MethodInfo*)>(Code(g_submit.execute))(context, g_submit.cmd,
                                                                                        g_submit.execute);
    g_submit.captures++;
}

// ScriptableRenderContext.Submit: self is the context struct (by reference, as for any struct method).
void HookedSubmit(void* self, const MethodInfo* method)
{
    bool uiBySrp = false; // the pipeline draws the UI (HDR output): no UI-free backbuffer
    if (g_opt.hudless && g_uiBySrp.found())
        CallManaged<void>(g_uiBySrp, &uiBySrp);
    // A capture the pipeline queued this frame comes before the UI: the screen at a later Submit has it
    if (g_opt.hudless && !uiBySrp && FrameLoopReady() && g_ownCaptureFrame != g_mainFrame && EnsureCaptureBuffer())
        ExecuteCapture(self);
    g_submit.orig(self, method);
}

std::atomic<bool> g_srpSeen; // a render pipeline ran a loop: no built-in camera capture
char g_srpName[96];          // main thread: the pipeline asset's class, logged once (Rogue Trader: Owlcat's own)

// The first argument of DoRenderLoop_Internal is the active RenderPipelineAsset: its class names the pipeline.
void NoteRenderLoop(void* asset)
{
    if (!g_srpSeen.exchange(true) && asset)
    {
        strncpy_s(g_srpName, il2cpp.classGetName(ObjectClass(asset)), _TRUNCATE);
        Log("render pipeline running: %s", g_srpName);
    }
}

bool UiBySrp()
{
    bool uiBySrp = false;
    if (g_uiBySrp.found())
        CallManaged<void>(g_uiBySrp, &uiBySrp);
    if (uiBySrp)
        Skip("the render pipeline draws the overlay UI itself (HDR output, or the UI could not be moved)");
    return uiBySrp;
}

// With the Submit hook (Mono always): only marks the frame as a render pipeline's, before the loop (a pre-hook, the
// loop runs game callbacks). The flag it checks is the one the last frame left, as after the loop.
void PreRenderLoop(void* asset, void*, void*, void*)
{
    NoteRenderLoop(asset);
    if (g_opt.hudless)
        UiBySrp();
}

// IL2CPP: the capture right after the loop when no hooked Submit captured inside it (IL2CPP inlined the Submit
// wrapper into the pipeline: Sons of the Forest, HDRP 14). IL2CPP exceptions are C++ ones, which unwind through this
// frame normally.
// shortcut: one game Submit still reaching our hook (a script's own) turns the fallback off for that frame.
void HookedRenderLoop(void* a, void* b, void* c, void* d, void* e, void* f)
{
    unsigned before = g_submit.captures;
    g_origRenderLoop(a, b, c, d, e, f);
    NoteRenderLoop(a);
    if (!g_opt.hudless || UiBySrp() || g_submit.captures != before)
        return;
    static bool told; // main thread
    if (!told && g_submit.hooked)
        told = true, Log("Hudless: no hooked Submit ran in the render loop (inlined), capturing after the loop");
    UpdateScreenBuffer(), QueueCapture();
}

// How it works: docs/DESIGN.md, "Hudless built-in camera choice".
// shortcut: a camera that loses the role keeps its buffer; its capture comes earlier in the frame and the chosen
// one's later capture wins, unless it renders after it.
struct
{
    Managed main, target, all, depth, mask,
        name;              // Camera.get_main / targetTexture / allCameras / depth / cullingMask, Object.get_name
    Managed count, getAll; // Camera.allCamerasCount / GetAllCamerasImpl(Camera[]): when IL2CPP stripped allCameras
    void* cameraClass;
    Managed findObjects, renderMode, worldCamera, sortingOrder, isRoot; // canvases, logged to see where UI draws
    void* canvasType;                                                   // System.Type of UnityEngine.Canvas
    const MethodInfo* add; // Camera.AddCommandBuffer(CameraEvent, CommandBuffer)
    void* scene; // main thread: the scene camera last seen (identity only; IL2CPP and Unity's Mono don't move objects)
    struct Given
    {
        void* camera;
        int event;
    } given[16], chosen; // main thread: buffers added, so none twice
    bool usable;
} g_builtin;
constexpr int kBeforeForwardOpaque = 10, kAfterEverything = 20; // CameraEvent
constexpr int kUiLayer = 1 << 5;                                // Unity's built-in "UI" layer

} // namespace

const char* CameraName(void* camera, char (&text)[64])
{
    strcpy_s(text, "?");
    if (auto* s = CallManaged<uint8_t*>(g_builtin.name, camera))
    {
        int len = (std::min)(*reinterpret_cast<int*>(s + kStringLength), 63);
        for (int k = 0; k < len; ++k)
            text[k] = static_cast<char>(reinterpret_cast<wchar_t*>(s + kStringChars)[k]);
        text[len] = 0;
    }
    return text;
}

namespace
{

// Each root canvas once: how it draws (overlay after all cameras; camera / world space inside a camera's pass).
void LogCanvases()
{
    static const char* const kModes[] = { "screen space overlay", "screen space camera", "world space" };
    auto* array = g_builtin.canvasType ? CallManaged<uint8_t*>(g_builtin.findObjects, g_builtin.canvasType, 0, 0)
                                       : nullptr; // FindObjectsInactive.Exclude, FindObjectsSortMode.None
    static bool told; // main thread
    if (!array)
    {
        if (!told)
            told = true, Log("Hudless: canvases cannot be listed (FindObjectsByType or Canvas's System.Type missing)");
        return;
    }
    size_t count = *reinterpret_cast<size_t*>(array + kArrayLength);
    static void* seen[32]; // main thread
    static unsigned seenCount;
    for (size_t i = 0; i < count && seenCount < 32; ++i)
    {
        void* c = reinterpret_cast<void**>(array + kArrayItems)[i];
        if (!c || std::find(seen, seen + seenCount, c) != seen + seenCount ||
            (g_builtin.isRoot.found() && !CallManaged<bool>(g_builtin.isRoot, c)))
            continue;
        seen[seenCount++] = c;
        int mode = g_builtin.renderMode.found() ? CallManaged<int>(g_builtin.renderMode, c) : -1;
        void* camera = CallManaged<void*>(g_builtin.worldCamera, c);
        char name[64], cameraName[64];
        Log("Hudless: canvas '%s' %s%s%s%s, sorting order %d", CameraName(c, name),
            mode >= 0 && mode < 3 ? kModes[mode] : "render mode ?", camera ? ", camera '" : "",
            camera ? CameraName(camera, cameraName) : "", camera ? "'" : "", CallManaged<int>(g_builtin.sortingOrder, c));
    }
}

void AttachCapture()
{
    void* main = CallManaged<void*>(g_builtin.main);
    if (main && CallManaged<void*>(g_builtin.target, main))
        return Skip("the main camera renders into a texture, not the screen");
    static unsigned frames;
    if (frames++ % 60 && g_builtin.chosen.camera && main == g_builtin.scene)
        return; // allCameras allocates: not every frame
    void* scene = main;
    float sceneDepth = main && g_builtin.depth.found() ? CallManaged<float>(g_builtin.depth, main) : 0.0f;
    struct
    {
        void* camera;
        float depth;
    } ui[16], others[16]; // UI-only cameras; the other screen cameras
    int uis = 0, otherCount = 0;
    LogCanvases();
    auto* array = CallManaged<uint8_t*>(g_builtin.all); // enabled cameras
    size_t count = array ? *reinterpret_cast<size_t*>(array + kArrayLength) : 0;
    if (!array && g_builtin.getAll.found() && il2cpp.arrayNew)
    {
        int n = CallManaged<int>(g_builtin.count);
        // The managed array lives on this stack only; both runtimes scan native stacks conservatively.
        if (n > 0 && (array = static_cast<uint8_t*>(il2cpp.arrayNew(g_builtin.cameraClass, n))))
            count = (std::min)(static_cast<size_t>((std::max)(CallManaged<int>(g_builtin.getAll, array), 0)),
                               static_cast<size_t>(n));
    }
    if (array)
    {
        for (size_t i = 0; i < count; ++i)
        {
            void* c = reinterpret_cast<void**>(array + kArrayItems)[i];
            static void* seen[16]; // main thread: each camera logged once, what the choice is made from
            static unsigned seenCount;
            if (c && seenCount < 16 && std::find(seen, seen + seenCount, c) == seen + seenCount)
            {
                seen[seenCount++] = c;
                char cameraName[64];
                char textureName[64];
                void* texture = CallManaged<void*>(g_builtin.target, c);
                Log("Hudless: camera '%s' depth %.1f culling mask 0x%X, %s%s%s%s", CameraName(c, cameraName),
                    CallManaged<float>(g_builtin.depth, c), CallManaged<int>(g_builtin.mask, c),
                    texture ? "into texture '" : "to the screen", texture ? CameraName(texture, textureName) : "",
                    texture ? "'" : "", c == main ? " (Camera.main)" : "");
            }
            if (!c || CallManaged<void*>(g_builtin.target, c))
                continue;
            float depth = CallManaged<float>(g_builtin.depth, c);
            int mask = CallManaged<int>(g_builtin.mask, c);
            if (mask == kUiLayer)
            {
                if (uis < 16)
                    ui[uis++] = { c, depth };
            }
            // A camera drawing after the main one without the UI layer is still the scene (a first-person weapon
            // camera with image effects of its own: Turbo Overkill); one that also draws UI is not.
            else if ((!main || !(mask & kUiLayer)) && otherCount < 16)
                others[otherCount++] = { c, depth };
        }
    }
    // ... unless it draws after a UI camera: an overlay of its own (Subnautica's ImguiCamera, depth 4, after its UI
    // camera at 2; captured after it, the frame held the UI)
    float firstUi = 1e30f;
    for (int i = 0; i < uis; ++i)
        if (!main || ui[i].depth > sceneDepth)
            firstUi = (std::min)(firstUi, ui[i].depth);
    for (int i = 0; i < otherCount; ++i)
        if (others[i].depth < firstUi && (!scene || others[i].depth > sceneDepth))
            scene = others[i].camera, sceneDepth = others[i].depth;
    g_builtin.scene = main;
    if (!scene)
        return Skip("no main camera, and no other camera draws to the screen");
    decltype(g_builtin.chosen) pick { scene, kAfterEverything };
    float uiDepth = 0.0f;
    for (int i = 0; i < uis; ++i)
        if (ui[i].depth > sceneDepth && (pick.event != kBeforeForwardOpaque || ui[i].depth < uiDepth))
            pick = { ui[i].camera, kBeforeForwardOpaque }, uiDepth = ui[i].depth;
    if (pick.camera == g_builtin.chosen.camera && pick.event == g_builtin.chosen.event)
        return;
    g_builtin.chosen = pick;
    g_fromBoundTarget = pick.event == kBeforeForwardOpaque;
    static Managed space = FindManaged("UnityEngine", "QualitySettings", "get_activeColorSpace", 0,
                                       "UnityEngine.QualitySettings::get_activeColorSpace");
    g_linearSpace = space.found() && CallManaged<int>(space) == 1;
    Log("Hudless: color space %s", !space.found() ? "?" : g_linearSpace ? "linear" : "gamma");
    char name[64], sceneName[64];
    if (pick.event == kBeforeForwardOpaque)
        Log("Hudless: capture at the start of UI camera %s, after scene camera %s%s", CameraName(pick.camera, name),
            CameraName(scene, sceneName), main ? "" : " (no Camera.main)");
    else
        Log("Hudless: capture after camera %s's image effects (%s)", CameraName(scene, name),
            scene == main ? "the main camera"
            : main        ? "the last scene camera after the main one, without the UI layer"
                          : "no Camera.main: the last screen camera that is not UI-only");
    for (auto& g : g_builtin.given)
        if (g.camera == pick.camera && g.event == pick.event)
            return;
    if (!EnsureCaptureBuffer())
        return Skip("cannot make the capture command buffer");
    reinterpret_cast<void (*)(void*, int, void*, const MethodInfo*)>(Code(g_builtin.add))(pick.camera, pick.event,
                                                                                          g_submit.cmd, g_builtin.add);
    for (auto& g : g_builtin.given)
        if (!g.camera)
            return void(g = pick);
}

} // namespace

// A render pipeline's own capture point (Owlcat's: the base camera's image before its overlay cameras draw the UI),
// in cmd's order; the Submit captures later in the frame step aside. D3D11 only (the screen capture elsewhere).
void HudlessCaptureTexture(void* cmd, void* textureRef)
{
    if (!g_opt.hudless || !FrameLoopReady() || !cmd || !textureRef || UnityRenderer() != kRendererD3D11)
        return;
    IssueEvent(cmd, &OnCaptureTexture, kHudlessEvent, textureRef);
    g_ownCaptureFrame = g_mainFrame.load();
}

// The same for a pipeline that puts its UI-free image on the screen itself for a moment (REPLACED): asked first, then
// captured in the context's order. Once a render loop ran: everything InstallHudless resolves is there by then.
bool HudlessScreenWanted()
{
    return g_opt.hudless && !g_disabled && g_srpSeen && FrameLoopReady() && g_submit.ctor && g_submit.execute &&
           EnsureCaptureBuffer();
}
void HudlessCaptureScreen(void* context)
{
    ExecuteCapture(context);
    g_ownCaptureFrame = g_mainFrame.load();
}

void InstallHudless()
{
    void* manager = FindClass("UnityEngine.Rendering", "RenderPipelineManager");
    const MethodInfo* loop = manager ? il2cpp.methodFromName(manager, "DoRenderLoop_Internal", -1) : nullptr;
    g_uiBySrp =
        FindManaged("UnityEngine.Rendering", "SupportedRenderingFeatures", "IsUIOverlayRenderedBySRP", 1, nullptr);
    void* context = FindClass("UnityEngine.Rendering", "ScriptableRenderContext");
    const MethodInfo* submit = context ? il2cpp.methodFromName(context, "Submit", 0) : nullptr;
    g_submit.cbClass = FindClass("UnityEngine.Rendering", "CommandBuffer");
    g_submit.ctor = g_submit.cbClass ? il2cpp.methodFromName(g_submit.cbClass, ".ctor", 0) : nullptr;
    g_submit.execute = context ? il2cpp.methodFromName(context, "ExecuteCommandBuffer", 1) : nullptr;
    // shortcut: IL2CPP may inline Submit (a two-line wrapper) into URP; then only the after-loop capture runs
    g_submit.hooked = submit && g_submit.ctor && g_submit.execute && il2cpp.objectNew &&
                      (g_game.issueEvent || g_game.issueIcall) && !IsStub(submit) &&
                      Hook(submit, reinterpret_cast<void*>(&HookedSubmit), &g_submit.orig);
    g_screen.main = FindManaged("UnityEngine", "Display", "get_main", 0, nullptr);
    g_screen.buffers = FindManaged("UnityEngine", "Display", "GetRenderingBuffersImpl", 3,
                                   "UnityEngine.Display::GetRenderingBuffersImpl");
    bool displayOk = true;
    g_screen.nativeDisplay = FieldOffset(FindClass("UnityEngine", "Display"), "nativeDisplay", false, displayOk);
    if (!displayOk)
        g_screen.main = {};
    g_ui.active = FindManaged("UnityEngine.Rendering", "SupportedRenderingFeatures", "get_active", 0, nullptr);
    g_ui.hdr =
        FindManaged("UnityEngine", "HDROutputSettings", "GetActive", 1, "UnityEngine.HDROutputSettings::GetActive");
    bool fieldOk = true;
    size_t field = FieldOffset(FindClass("UnityEngine.Rendering", "SupportedRenderingFeatures"),
                               "<rendersUIOverlay>k__BackingField", false, fieldOk);
    g_ui.field = fieldOk ? field : 0; // 0: an object header, never the field
    bool srp = loop && !IsStub(loop) &&
               (g_submit.hooked && g_mono ? PreHook(loop, &PreRenderLoop, reinterpret_cast<void**>(&g_origRenderLoop))
                                          : Hook(loop, reinterpret_cast<void*>(&HookedRenderLoop), &g_origRenderLoop));
    const MethodInfo* begin = manager ? il2cpp.methodFromName(manager, "BeginCameraRendering", 2) : nullptr;
    bool takeUi =
        srp && begin && !IsStub(begin) && PreHook(begin, &PreBeginCamera, reinterpret_cast<void**>(&g_origBeginCamera));
    void* cameraClass = FindClass("UnityEngine", "Camera");
    g_builtin.main = FindManaged("UnityEngine", "Camera", "get_main", 0, "UnityEngine.Camera::get_main");
    g_builtin.target = FindManaged("UnityEngine", "Camera", "get_targetTexture", 0, nullptr);
    g_builtin.all = FindManaged("UnityEngine", "Camera", "get_allCameras", 0, nullptr);
    g_builtin.count =
        FindManaged("UnityEngine", "Camera", "get_allCamerasCount", 0, "UnityEngine.Camera::get_allCamerasCount");
    g_builtin.getAll =
        FindManaged("UnityEngine", "Camera", "GetAllCamerasImpl", 1, "UnityEngine.Camera::GetAllCamerasImpl");
    g_builtin.cameraClass = cameraClass;
    g_builtin.findObjects =
        FindManaged("UnityEngine", "Object", "FindObjectsByType", 3, "UnityEngine.Object::FindObjectsByType");
    void* canvasClass = FindClass("UnityEngine", "Canvas");
    g_builtin.canvasType = canvasClass && il2cpp.typeObject ? il2cpp.typeObject(canvasClass) : nullptr;
    g_builtin.renderMode = FindManaged("UnityEngine", "Canvas", "get_renderMode", 0, nullptr);
    g_builtin.worldCamera = FindManaged("UnityEngine", "Canvas", "get_worldCamera", 0, nullptr);
    g_builtin.sortingOrder = FindManaged("UnityEngine", "Canvas", "get_sortingOrder", 0, nullptr);
    g_builtin.isRoot = FindManaged("UnityEngine", "Canvas", "get_isRootCanvas", 0, nullptr);
    g_builtin.depth = FindManaged("UnityEngine", "Camera", "get_depth", 0, nullptr);
    g_builtin.mask = FindManaged("UnityEngine", "Camera", "get_cullingMask", 0, nullptr);
    g_builtin.name = FindManaged("UnityEngine", "Object", "get_name", 0, nullptr);
    g_builtin.add = cameraClass ? il2cpp.methodFromName(cameraClass, "AddCommandBuffer", 2) : nullptr;
    g_builtin.usable = g_builtin.main.found() && g_builtin.target.found() && g_builtin.add && !IsStub(g_builtin.add) &&
                       g_submit.ctor && il2cpp.objectNew && (g_game.issueEvent || g_game.issueIcall);
    Log("Hudless: capture %s; built-in pipeline: %s",
        srp ? (g_submit.hooked ? "before each ScriptableRenderContext.Submit" : "after the render pipeline")
            : "unavailable for render pipelines",
        g_builtin.usable ? "after the main camera's image effects" : "unavailable");
    if (srp)
        Log("Hudless: a pipeline's own overlay UI %s",
            takeUi && g_ui.field && g_ui.active.found()
                ? "is moved after the render loop while the option is on"
                : "cannot be moved (BeginCameraRendering or SupportedRenderingFeatures missing)");
}

void HudlessFrameStart()
{
    if (!g_opt.hudless)
        return;
    QueueRenderEvent(&OnFrameStart, static_cast<int>(++g_mainFrame & 0x7FFFFFFF));
    // Built-in: once frames have run without a render pipeline loop (an SRP ignores camera command buffers anyway)
    if (g_builtin.usable && !g_srpSeen && g_mainFrame > 2)
        CalibrateScreenLookup(), AttachCapture(), UpdateScreenBuffer();
}

// This frame's texture, only while captures keep coming (the previous frame was captured): a stale one would
// show an old frame in the generated ones.
void* HudlessForEvaluate(bool* flipped)
{
    unsigned frame = g_renderFrame;
    const Slot& previous = g_slots[(frame + kSlots - 1) % kSlots];
    const Slot& current = g_slots[frame % kSlots];
    *flipped = current.flipped;
    if (current.texture && previous.texture && previous.frame + 1 == frame)
        return current.texture;
    if (g_captures)
        Skip("no capture in the previous frame (the camera holding the capture did not render?)");
    return nullptr;
}

// The render pipeline asset's class once a scriptable pipeline ran a loop ("" if unknown), else null.
const char* SrpRunning() { return g_srpSeen ? g_srpName : nullptr; }

const char* HudlessStatus(char* buf, size_t size)
{
    const char* problem = g_problem;
    if (!g_opt.hudless)
        snprintf(buf, size, "Hudless: off");
    else if (!FrameLoopReady())
        snprintf(buf, size, "Hudless: waiting for the frame loop");
    else if (problem)
        snprintf(buf, size, "Hudless: not captured (%s)", problem);
    else
        snprintf(buf, size, "Hudless: %u captures, %s", g_captures.load(), g_lastDesc[0] ? g_lastDesc : "-");
    return buf;
}
