// ppv2.cpp: Post Processing Stack v2 TAA (built-in pipeline) and its Force TAA.
#include "unity.h"
#include <vector>

// --- Post Processing Stack v2 (built-in pipeline): TemporalAntialiasing.Render(PostProcessRenderContext) ---
// D3D12 takes Unity's camera motion vectors and depth only (PpMotionVectors / PpDepth names are D3D11 only).
// How it works: docs/DESIGN.md, "PPv2 TAA capture".

constexpr int kCaptureEvent = 0x48463250; // + 0: source bound by us, + 1: after PPv2's TAA draw
using SetRtFn = void (*)(void* cmd, const void* rt, const MethodInfo* method);
// CommandBuffer.SetRenderTargetSingle_Internal(rt, colorLoad, colorStore, depthLoad, depthStore), what
// SetRenderTarget(rt) calls with Load / Store (0 / 0); used when the overload itself was stripped (Outward).
using SetRtSingleFn = void (*)(void* cmd, const void* rt, int colorLoad, int colorStore, int depthLoad, int depthStore,
                               const MethodInfo* method);

static struct
{
    void (*orig)(uint8_t* self, uint8_t* ctx, const MethodInfo* method);
    const MethodInfo* setRt;       // CommandBuffer.SetRenderTarget(rt)
    const MethodInfo* setRtSingle; // CommandBuffer.SetRenderTargetSingle_Internal, if setRt is stripped
    Managed white;                 // Texture2D.whiteTexture
    size_t cmd, source, width, height, camera, format; // PostProcessRenderContext (destination is read bound)
    size_t destination;                                // PostProcessRenderContext, D3D12 only (kNoField: no D3D12)
    bool copy;                                         // D3D12: the copy route (textures of ours)
    size_t jitter, reset;                              // TemporalAntialiasing
    void* jitterStatic;                                // <jitter> when the game made it static (GTFO)
    int32_t rtiSize;
    bool apiChecked;
    ID3D11DeviceContext* context; // set once on the main thread, used on the render thread
    std::atomic<bool> noDepthBound; // a TAA draw bound no depth buffer: the global depth offered from then on
} g_pp;

// Render thread: a depth texture of ours, the same value everywhere, for an orthographic camera whose frame has none (a
// 2D scene, Realm of Ink): motion comes from Unity's own vectors, the upscaler only needs a depth to be there.
static ID3D11Texture2D* FlatDepth(UINT w, UINT h)
{
    static ID3D11Texture2D* texture;
    if (D3D11_TEXTURE2D_DESC d; Dx11Desc(texture, d) && d.Width == w && d.Height == h)
        return texture;
    if (texture)
        texture->Release(), texture = nullptr;
    std::vector<float> values(size_t { w } * h, 0.5f);
    D3D11_TEXTURE2D_DESC d { w, h, 1, 1, DXGI_FORMAT_R32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
                             D3D11_BIND_SHADER_RESOURCE };
    D3D11_SUBRESOURCE_DATA init { values.data(), w * UINT { sizeof(float) } };
    ID3D11Device* device = nullptr;
    g_pp.context->GetDevice(&device);
    bool ok = SUCCEEDED(device->CreateTexture2D(&d, &init, &texture));
    device->Release();
    static bool told;
    if (!told && (told = true))
        Log("PPv2 TAA: no depth texture for an orthographic camera, a flat one of ours %s",
            ok ? "in its place" : "FAILED");
    return ok ? texture : texture = nullptr;
}

static void __stdcall OnCaptureEvent(int eventId, void* data)
{
    Frame& f = *static_cast<Frame*>(data);
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    g_pp.context->OMGetRenderTargets(1, &rtv, &dsv);
    auto resource = [](ID3D11View* view) -> void*
    {
        if (!view)
            return nullptr;
        ID3D11Resource* r = nullptr;
        view->GetResource(&r);
        r->Release(); // Unity keeps the texture alive for the frame
        view->Release();
        return r;
    };
    void* color = resource(rtv);
    resource(dsv);
    if (eventId == kCaptureEvent)
    { // before PPv2's TAA: its source bound by us
        f.color = color;
        return;
    }
    // Right after PPv2's TAA draw: its destination is still bound, and so are the textures its shader read. Motion
    // vectors are the two-channel 16/32-bit float one, depth the one created for depth-stencil use; whatever the game
    // names them. Only fills what the main-thread lookups did not find.
    f.output = color;
    // Upscalers write at most 16 bits per channel; a 4x32-bit float target (R.E.P.O.'s screen camera) came back black
    // while NGX reported success. Such frames keep PPv2's own result.
    if (D3D11_TEXTURE2D_DESC od; Dx11Desc(color, od) && od.Format >= DXGI_FORMAT_R32G32B32A32_TYPELESS &&
                                 od.Format <= DXGI_FORMAT_R32G32B32A32_SINT)
        f.output = nullptr;
    ID3D11ShaderResourceView* srv[16] = {};
    g_pp.context->PSGetShaderResources(0, 16, srv);
    void* bound[16];
    for (int i = 0; i < 16; i++)
    {
        void* r = bound[i] = resource(srv[i]);
        D3D11_TEXTURE2D_DESC d;
        if (!Dx11Desc(r, d) || d.Width < f.init.inW || d.Height < f.init.inH)
            continue;
        bool twoChannel = (d.Format >= DXGI_FORMAT_R16G16_TYPELESS && d.Format <= DXGI_FORMAT_R16G16_SINT) ||
                          (d.Format >= DXGI_FORMAT_R32G32_TYPELESS && d.Format <= DXGI_FORMAT_R32G32_SINT);
        if (!f.depth && (d.BindFlags & D3D11_BIND_DEPTH_STENCIL))
            f.depth = r;
        else if (!f.mv && twoChannel)
            f.mv = r;
    }
    if (!f.depth)
        f.depth = f.depthGlobal, g_pp.noDepthBound = true;
    bool flat = !f.depth && f.orthographic && f.mv && (f.depth = FlatDepth(f.init.inW, f.init.inH)) != nullptr;
    static const void* described[8]; // render thread: the first 8 cameras' textures, once each
    auto* slot = std::find(std::begin(described), std::end(described), f.key);
    if (slot == std::end(described) &&
        (slot = std::find(std::begin(described), std::end(described), nullptr)) != std::end(described))
    {
        *slot = f.key;
        Log("PPv2 camera %p (%ux%u):", f.key, f.init.inW, f.init.inH);
        LogFrameTextures(f);
        // No depth among them (GTFO in game, its menu has one): name what the TAA shader does read.
        for (int i = 0; (!f.depth || flat) && i < 16; i++)
            if (D3D11_TEXTURE2D_DESC d; Dx11Desc(bound[i], d))
                Log("  TAA shader input t%d: %ux%u format %d bind 0x%X", i, d.Width, d.Height, d.Format, d.BindFlags);
    }
}

static bool VulkanRenderer() { return Renderer() == kRendererVulkan; }

// PPv2's TAA on D3D11: take the device context off an engine texture, once, on the main thread (D3D12: copy route).
static bool PpReady()
{
    if (g_pp.apiChecked)
        return g_pp.context != nullptr || g_pp.copy;
    g_pp.apiChecked = true;
    if (VulkanRenderer())
        return Log("PPv2 TAA: Vulkan, path off (D3D11 / D3D12 only)"), false;
    if (Renderer() == kRendererD3D12)
    {
        g_pp.copy = g_pp.destination != kNoField && ResolveRtApi();
        Log("PPv2 TAA: D3D12, %s", g_pp.copy
                                       ? "copying source, motion vectors, depth and result into textures of ours"
                                       : "path off (PostProcessRenderContext.destination or texture API missing)");
        return g_pp.copy;
    }
    void* white = CallManaged<void*>(g_pp.white);
    ID3D11Resource* resource = nullptr;
    void* native = NativeTexture(white);
    if (!native || FAILED(static_cast<IUnknown*>(native)->QueryInterface(IID_PPV_ARGS(&resource))))
        return Log("PPv2 TAA: graphics API is not D3D11, path off (run the game with -force-d3d11)"), false;
    ID3D11Device* device = nullptr;
    resource->GetDevice(&device);
    resource->Release();
    device->GetImmediateContext(&g_pp.context); // kept: the device outlives the game's rendering
    device->Release();
    EnsureGlobalIds();
    Log("PPv2 TAA: D3D11, capturing PPv2's source and destination");
    return true;
}

// D3D12 copy route: per camera (4, the least recently used one reused) the textures NGX reads and writes.
static struct PpCopy
{
    const void* camera;
    uint32_t w, h;
    int format;   // the frame's RenderTextureFormat: color and output match it, for CopyTexture
    void* tex[4]; // color, motion vectors, depth, output
    uintptr_t handle[4];
    unsigned lastUse;
} g_ppCopy[4];

static PpCopy* PpCopyTextures(const void* camera, uint32_t w, uint32_t h, int format)
{
    static unsigned clock; // main thread
    PpCopy* t =
        std::find_if(std::begin(g_ppCopy), std::end(g_ppCopy), [&](const PpCopy& c) { return c.camera == camera; });
    if (t == std::end(g_ppCopy))
        t = std::min_element(std::begin(g_ppCopy), std::end(g_ppCopy),
                             [](const PpCopy& a, const PpCopy& b) { return a.lastUse < b.lastUse; });
    t->lastUse = ++clock;
    if (t->camera == camera && t->w == w && t->h == h && t->format == format)
        return t;
    // Frames still queued with the old textures find them gone on the render thread and are skipped.
    for (int i = 0; i < 4; i++)
        FreeTexture(t->tex[i], t->handle[i]);
    const int formats[4] = { format, kRgHalf, kRFloat, format };
    bool ok = true;
    for (int i = 0; i < 4; i++)
        ok = ok && (t->tex[i] = NewTexture(w, h, formats[i], i == 3, t->handle[i])) != nullptr;
    Log("PPv2 TAA (D3D12) camera %p: %ux%u textures (format %d) %s", camera, w, h, format,
        ok ? "created" : "FAILED, D3D12 route off");
    if (!ok)
    {
        for (int i = 0; i < 4; i++)
            FreeTexture(t->tex[i], t->handle[i]);
        g_pp.copy = false; // PPv2's own TAA from now on
        *t = {};
        return nullptr;
    }
    t->camera = camera, t->w = w, t->h = h, t->format = format;
    return t;
}

// After PPv2's own TAA (recorded): our copies, NGX on them, the result back over PPv2's destination.
static void QueuePpCopy(void* cmd, const uint8_t* ctx, Frame& f, uint32_t w, uint32_t h, int format)
{
    PpCopy* t = PpCopyTextures(f.key, w, h, format);
    if (!t)
        return;
    Rti source {}, destination {};
    memcpy(source.bytes, ctx + g_pp.source, static_cast<size_t>(g_pp.rtiSize));
    memcpy(destination.bytes, ctx + g_pp.destination, static_cast<size_t>(g_pp.rtiSize));
    Rti out = RtiOf(0, t->tex[3]);
    // Color in and result out as raw copies, as D3D11 hands NGX the game's own textures: a Blit decodes sRGB into
    // linear and the upscaler then works on other values (R.E.P.O. came out darker).
    Copy(cmd, source, RtiOf(0, t->tex[0]));
    Blit(cmd, RtiOf(kMotionVectors, nullptr), RtiOf(0, t->tex[1]));
    Blit(cmd, RtiOf(kDepth, nullptr), RtiOf(0, t->tex[2]));
    Copy(cmd, destination, out); // PPv2's result: what stays if NGX skips the frame
    f.color = TextureRef(t->tex[0]), f.mv = TextureRef(t->tex[1]), f.depth = TextureRef(t->tex[2]);
    f.output = TextureRef(t->tex[3]);
    if (f.rebuild.on)
        IssueRebuildEvent(cmd, &f); // CameraMotionVectors: our copies' motion rebuilt
    IssueNgxEvent(cmd, &f);
    Copy(cmd, out, destination);
}

static void HookedPpTaaRender(uint8_t* self, uint8_t* ctx, const MethodInfo* method)
{
    void* cmd = *reinterpret_cast<void**>(ctx + g_pp.cmd);
    if (g_disabled || !g_opt.taa || !cmd || !PpReady())
        return g_pp.orig(self, ctx, method);
    uint32_t w = *reinterpret_cast<uint32_t*>(ctx + g_pp.width), h = *reinterpret_cast<uint32_t*>(ctx + g_pp.height);
    // Stock PPv2 builds the matrix from a pixel offset, then keeps it divided by the camera size (UV); forks may
    // keep pixels. Told apart by size: Halton offsets in pixels reach +-0.5*spread, in UV they stay below ~1e-3.
    static float largest; // main thread
    float jitter[2];
    if (g_pp.jitterStatic)
        il2cpp.fieldStaticGetValue(g_pp.jitterStatic, jitter);
    else
        memcpy(jitter, self + g_pp.jitter, sizeof jitter);
    largest = (std::max)(largest, (std::max)(fabsf(jitter[0]), fabsf(jitter[1])));
    if (largest < 0.01f)
        jitter[0] *= static_cast<float>(w), jitter[1] *= static_cast<float>(h);
    int format = *reinterpret_cast<int*>(ctx + g_pp.format); // RenderTextureFormat
    bool hdr = format == kArgbHalf || format == kDefaultHdr || format == kArgbFloat || format == kRgb111110Float;
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = {};
    f.key = *reinterpret_cast<void**>(ctx + g_pp.camera);
    SetCamera(f, const_cast<void*>(f.key));
    f.source = "PPv2 TAA pass";
    f.optional = true;
    f.init = { w, h, w, h, QualityFor(w, w), {}, TaaFlags(hdr), 0 };
    // PPv2 shifts the image by -jitter (pixels) like HDRP, and HDRP hands DLSS -taaJitter. Read before PPv2's Render
    // consumes its reset flag.
    f.exec = { self[g_pp.reset] ? 1 : 0,
               0.0f,
               -static_cast<float>(w),
               -static_cast<float>(h),
               -jitter[0],
               -jitter[1],
               1.0f,
               0,
               0,
               w,
               h,
               0,
               0,
               0 };
    // CameraMotionVectors: PPv2 records its TAA while the camera is jittered (OnPreCull set it, OnPostRender resets
    // it).
    if ((g_opt.cameraMotionVectors || g_opt.objectMotion) && f.key)
        PpCaptureMatrices(const_cast<void*>(f.key));
    PpFillRebuild(f, const_cast<void*>(f.key), "PPv2");
    if (g_pp.copy)
    {
        g_pp.orig(self, ctx, method); // PPv2's own TAA, kept when NGX cannot run
        // A 4x32-bit float frame (R.E.P.O.'s screen camera) comes back black, as on D3D11: it keeps PPv2's result.
        if (g_pp.copy && format != kArgbFloat)
            QueuePpCopy(cmd, ctx, f, w, h, format);
        return;
    }
    // Configured names (games with their own motion vectors, e.g. The Long Dark) on the main thread; a candidate must
    // cover the frame: a screen-sized buffer from another camera would hand NGX flat depth.
    auto covers = [&](void* native)
    {
        D3D11_TEXTURE2D_DESC d;
        return Dx11Desc(native, d) && d.Width >= w && d.Height >= h;
    };
    const char* mvRoute = "PPv2's TAA inputs";
    const char* depthRoute = "PPv2's TAA inputs";
    if (void* t = g_gt.mvNamed ? GlobalNative(g_gt.mvId) : nullptr; covers(t))
        f.mv = t, mvRoute = "global texture";
    if (void* t = g_gt.depthNamed ? GlobalDepthNative(g_gt.depthId) : nullptr; covers(t))
        f.depth = t, depthRoute = "global texture";
    // GTFO in game binds its _CameraDepthTexture as a 16-bit colour texture, no depth buffer: the global one (its
    // render texture's depth buffer if it has one) for draws without, from the first such frame on.
    if (void* t = !f.depth && g_pp.noDepthBound ? GlobalDepthNative(g_gt.depthId) : nullptr; covers(t))
        f.depthGlobal = t, depthRoute = "PPv2's TAA inputs, else the global depth texture";
    struct Route
    {
        uint32_t w, h;
        const char *mv, *depth;
    };
    static Route seen[8]; // main thread: each camera size / route combination logged once
    static unsigned seenCount;
    bool known = false;
    for (unsigned i = 0; i < seenCount; i++)
        known = known || (seen[i].w == w && seen[i].h == h && seen[i].mv == mvRoute && seen[i].depth == depthRoute);
    if (!known && seenCount < 8)
    {
        seen[seenCount++] = { w, h, mvRoute, depthRoute };
        Log("PPv2 TAA %ux%u: motion vectors via %s, depth via %s", w, h, mvRoute, depthRoute);
    }
    uint8_t source[64]; // RenderTargetIdentifier copy (callee-owned)
    memcpy(source, ctx + g_pp.source, static_cast<size_t>(g_pp.rtiSize));
    if (g_pp.setRt)
        reinterpret_cast<SetRtFn>(Code(g_pp.setRt))(cmd, source, g_pp.setRt);
    else
        reinterpret_cast<SetRtSingleFn>(Code(g_pp.setRtSingle))(cmd, source, 0, 0, 0, 0, g_pp.setRtSingle);
    IssueEvent(cmd, &OnCaptureEvent, kCaptureEvent, &f);
    g_pp.orig(self, ctx, method); // PPv2's own TAA: kept when NGX cannot run, and it binds every input we need
    IssueEvent(cmd, &OnCaptureEvent, kCaptureEvent + 1, &f);
    if (f.rebuild.on)
        IssueRebuildEvent(cmd, &f); // CameraMotionVectors: the inputs just captured, motion rebuilt
    IssueNgxEvent(cmd, &f);         // NGX overwrites PPv2's destination
}

// CommandBuffer.SetRenderTarget overload whose parameters are all RenderTargetIdentifier.
static const MethodInfo* FindSetRenderTarget(void* commandBuffer, void* rti, uint32_t params)
{
    void* iter = nullptr;
    while (const MethodInfo* m = il2cpp.classGetMethods(commandBuffer, &iter))
    {
        if (strcmp(il2cpp.methodGetName(m), "SetRenderTarget") != 0 || il2cpp.methodGetParamCount(m) != params)
            continue;
        bool all = true;
        for (uint32_t i = 0; i < params; i++)
            all = all && il2cpp.classFromType(il2cpp.methodGetParam(m, i)) == rti;
        if (all && !IsStub(m))
            return m;
    }
    return nullptr;
}

// Some PPv2 forks (Risk of Rain 2) re-record the layer's command buffers only when a volume changed; TAA needs them
// recorded every frame.
// How it works: docs/DESIGN.md, "PPv2 Force TAA".
constexpr int kPpTaa = 3; // PostProcessLayer.Antialiasing.TemporalAntialiasing
static struct
{
    void (*orig)(uint8_t* self, const MethodInfo* method);
    size_t mode;    // PostProcessLayer.antialiasingMode
    size_t camera;  // PostProcessLayer.m_Camera (optional: jittered transparents)
    size_t changed; // PostProcessLayer.volumeSettingsChanged (optional: forks that cache command buffers)
    struct
    {
        uint8_t* layer; // a layer we switched to TAA, and the mode it had (main thread only)
        int original;
        unsigned lastSeen;
    } forced[8];
    unsigned clock;
    ULONGLONG nativeTick; // main thread: last time a layer ran the game's own TAA (not forced by us)
    bool watched;         // the hook is in, or (Mono) waits for the game to compile the method
    bool seen;            // main thread: a layer has rendered
} g_ppForce;

static void HookedPpLayerPreCull(uint8_t* self, const MethodInfo* method)
{
    g_ppForce.seen = true;
    int* mode = reinterpret_cast<int*>(self + g_ppForce.mode);
    auto* entry = std::find_if(std::begin(g_ppForce.forced), std::end(g_ppForce.forced),
                               [&](auto& e) { return e.layer == self; });
    ULONGLONG now = GetTickCount64();
    if (*mode == kPpTaa && entry == std::end(g_ppForce.forced))
        g_ppForce.nativeTick = now;
    // The game runs TAA of its own on a layer: Force TAA leaves the others (its UI camera's) as they are; forced on
    // them, the UI ghosted (Wasteland 3).
    bool native = g_ppForce.nativeTick && now - g_ppForce.nativeTick < 1000;
    static bool told; // main thread
    if (native && g_opt.forceTaa && !told && (told = true))
        Log("PPv2 Force TAA: the game runs its own TAA, other layers left as they are");
    if (g_opt.forceTaa && !g_disabled && !native)
    {
        // Not TAA while forced: a layer we have not seen, the game switching it back, or a new layer at a destroyed
        // one's address; its current mode is the one to restore. Destroyed layers are never told apart from live ones,
        // so a full table reuses the entry seen least recently.
        if (*mode != kPpTaa)
        {
            if (entry == std::end(g_ppForce.forced))
                entry = std::min_element(std::begin(g_ppForce.forced), std::end(g_ppForce.forced), [](auto& a, auto& b)
                                         { return (a.layer ? a.lastSeen + 1 : 0) < (b.layer ? b.lastSeen + 1 : 0); });
            *entry = { self, *mode, 0 };
            *mode = kPpTaa;
        }
        if (entry != std::end(g_ppForce.forced))
            entry->lastSeen = ++g_ppForce.clock; // none: the game's own TAA
    }
    else if (entry != std::end(g_ppForce.forced))
    { // unticked / bridge off: this layer's own mode back
        *mode = entry->original;
        *entry = {};
        if (g_ppForce.changed != kNoField)
            self[g_ppForce.changed] = 1;
    }
    if (*mode == kPpTaa && !g_disabled && g_ppForce.changed != kNoField)
        self[g_ppForce.changed] = 1;
    g_ppForce.orig(self, method);
    // OnPreCull just set up PPv2's jitter and told the camera to draw transparents unjittered; when the bridge runs
    // PPv2's TAA (D3D11 context taken, or the D3D12 copy route), they keep the jitter so the upscaler resolves them
    // like the rest of the frame. Elsewhere PPv2's own TAA runs and keeps Unity's choice.
    if (*mode == kPpTaa && g_opt.taa && g_opt.jitterTransparents && !g_disabled && (g_pp.context || g_pp.copy) &&
        g_ppForce.camera != kNoField)
        JitterTransparents(*reinterpret_cast<void**>(self + g_ppForce.camera));
}

static void InstallPpv2ForceTaa()
{
    void* layer = FindClass("UnityEngine.Rendering.PostProcessing", "PostProcessLayer");
    const MethodInfo* preCull = layer ? il2cpp.methodFromName(layer, "OnPreCull", 0) : nullptr;
    bool ok = preCull && !IsStub(preCull);
    g_ppForce.mode = FieldOffset(layer, "antialiasingMode", false, ok);
    g_ppForce.camera = OptionalOffset(layer, "m_Camera", false);
    g_ppForce.changed = OptionalOffset(layer, "volumeSettingsChanged", false);
    g_ppForce.watched = ok && Hook(preCull, reinterpret_cast<void*>(&HookedPpLayerPreCull), &g_ppForce.orig);
    Log("PPv2 Force TAA: %s%s", g_ppForce.watched ? "available (ForceTaa)" : "unavailable",
        g_ppForce.changed != kNoField ? ", layer caches its command buffers: re-recorded each TAA frame" : "");
}

void InstallPpv2Hooks()
{
    const char* ns = "UnityEngine.Rendering.PostProcessing";
    void* taa = FindClass(ns, "TemporalAntialiasing");
    void* ctx = FindClass(ns, "PostProcessRenderContext");
    if (!taa || !ctx)
        return; // no Post Processing Stack v2
    g_found.ppv2 = true;
    void* commandBuffer = FindClass("UnityEngine.Rendering", "CommandBuffer");
    void* rti = FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    void* texture2d = FindClass("UnityEngine", "Texture2D");
    const MethodInfo* render = il2cpp.methodFromName(taa, "Render", 1);
    bool ok = render && !IsStub(render) && commandBuffer && rti && texture2d && il2cpp.classValueSize;
    uint32_t align = 0;
    g_pp.rtiSize = ok ? il2cpp.classValueSize(rti, &align) : 0;
    g_pp.setRt = ok ? FindSetRenderTarget(commandBuffer, rti, 1) : nullptr;
    if (const MethodInfo* m =
            ok && !g_pp.setRt ? il2cpp.methodFromName(commandBuffer, "SetRenderTargetSingle_Internal", 5) : nullptr;
        m && !IsStub(m) && il2cpp.classFromType(il2cpp.methodGetParam(m, 0)) == rti)
        g_pp.setRtSingle = m;
    g_pp.white =
        FindManaged("UnityEngine", "Texture2D", "get_whiteTexture", 0, "UnityEngine.Texture2D::get_whiteTexture");
    if (!ResolveGlobalTextureApi())
        ok = false;
    g_pp.cmd = FieldOffset(ctx, "<command>k__BackingField", false, ok);
    g_pp.source = FieldOffset(ctx, "<source>k__BackingField", false, ok);
    g_pp.width = FieldOffset(ctx, "<width>k__BackingField", false, ok);
    g_pp.height = FieldOffset(ctx, "<height>k__BackingField", false, ok);
    g_pp.camera = FieldOffset(ctx, "m_Camera", false, ok);
    g_pp.format = FieldOffset(ctx, "<sourceFormat>k__BackingField", false, ok);
    g_pp.destination = OptionalOffset(ctx, "<destination>k__BackingField", false);
    g_pp.jitter = FieldOffset(taa, "<jitter>k__BackingField", false, ok);
    // GTFO's PPv2 made it static: its "offset" is then into the class's statics, and reading the object there gave
    // the class pointer as jitter (stuck, -9e25).
    if (void* fj = taa ? il2cpp.fieldFromName(taa, "<jitter>k__BackingField") : nullptr;
        fj && il2cpp.fieldGetFlags && il2cpp.fieldStaticGetValue && (il2cpp.fieldGetFlags(fj) & 0x10 /* static */))
        g_pp.jitterStatic = fj;
    g_pp.reset = FieldOffset(taa, "m_ResetHistory", false, ok);
    if (!ok || (!g_pp.setRt && !g_pp.setRtSingle) || !g_pp.white.found() || g_pp.rtiSize <= 0 || g_pp.rtiSize > 64)
    {
        char missing[256] = "";
        for (auto [klass, name] : { std::pair<void*, const char*> { ctx, "<command>k__BackingField" },
                                    { ctx, "<source>k__BackingField" },
                                    { ctx, "<width>k__BackingField" },
                                    { ctx, "<height>k__BackingField" },
                                    { ctx, "m_Camera" },
                                    { ctx, "<sourceFormat>k__BackingField" },
                                    { taa, "<jitter>k__BackingField" },
                                    { taa, "m_ResetHistory" } })
            if (!il2cpp.fieldFromName(klass, name))
                strcat_s(missing, " "), strcat_s(missing, name);
        return Log(
            "PPv2 present but its TAA / CommandBuffer API changed, PPv2 TAA path off (Render %s, "
            "SetRenderTarget(RenderTargetIdentifier) %s, whiteTexture %s, PropertyToID %s, RenderTargetIdentifier %d "
            "bytes, missing fields:%s)",
            !render          ? "missing"
            : IsStub(render) ? "stub"
                             : "ok",
            g_pp.setRt         ? "ok"
            : g_pp.setRtSingle ? "internal"
                               : "missing",
            g_pp.white.found() ? "ok" : "missing", ResolveGlobalTextureApi() ? "ok" : "missing", g_pp.rtiSize,
            *missing ? missing : " none");
    }
    if (!Hook(render, reinterpret_cast<void*>(&HookedPpTaaRender), &g_pp.orig))
        return Log("PPv2 TAA path off");
    InstallPpv2ForceTaa();
    ResolvePpMatrices(); // CameraMotionVectors
    Log("hooked PPv2 TemporalAntialiasing.Render: context cmd +0x%zX src +0x%zX size +0x%zX/+0x%zX, "
        "jitter +0x%zX%s, RenderTargetIdentifier %d bytes%s",
        g_pp.cmd, g_pp.source, g_pp.width, g_pp.height, g_pp.jitter, g_pp.jitterStatic ? " (static)" : "", g_pp.rtiSize,
        g_pp.setRt ? "" : ", SetRenderTarget through SetRenderTargetSingle_Internal");
}

bool Ppv2Hooked() { return g_pp.orig != nullptr; }
bool Ppv2RebuildAvailable() { return g_pp.orig && g_ppMv.getProj; }
bool ForceTaaAvailable() { return g_ppForce.orig != nullptr; }
bool Ppv2LayerWatched() { return g_ppForce.watched; }
bool Ppv2LayerSeen() { return g_ppForce.seen; }
