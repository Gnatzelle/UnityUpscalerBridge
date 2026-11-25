// postprocessing.cpp: Post Processing Stack v1 / v2 TAA (built-in pipeline), Force TAA, global-texture lookup.
#include "bridge.h"

// --- Post Processing Stack v2 (built-in pipeline): TemporalAntialiasing.Render(PostProcessRenderContext) ---
// PPv2 hands TAA its textures as RenderTargetIdentifiers, often temporary-RT ids with no Texture object behind them,
// and Unity's camera motion vectors are not reachable from scripts at all. So PPv2's own TAA draw runs and the render
// thread reads what it used: our command buffer binds the source first (captured), then right after PPv2's draw a
// plugin event reads the still-bound destination and shader inputs (motion vectors, depth), and NGX overwrites the
// destination. A frame missing a texture keeps PPv2's result. Only configured global names (PpMotionVectors / PpDepth,
// for games whose TAA inputs are not the camera's own) are looked up on the main thread: GetNativeTexturePtr waits for
// Unity's render thread (R.E.P.O.: ~180 us per call, ~1 ms per frame), the bound inputs cost nothing.
// D3D12 has no bound-state query, so there PPv2's TAA still runs and then, in its own command buffer, its source,
// Unity's camera motion vectors and depth, and its result are blitted into textures of ours; NGX reads those and
// overwrites our copy of the result, which is blitted back to PPv2's destination (a skipped frame leaves PPv2's).
// Unity's camera motion vectors and depth only (PpMotionVectors / PpDepth names are D3D11 only).
// CameraMotionVectors for PPv1 / PPv2 TAA: camera motion rebuilt from depth, as built-in TAA (Subnautica). Main thread:
// the matrices captured while the camera is jittered (PPv1: after its SetProjectionMatrix; PPv2: while it records its
// TAA), and last frame's.
static struct {
    const MethodInfo *getProj, *getNonJittered, *getView;  // Camera.projectionMatrix / nonJittered / worldToCameraMatrix
    Mat4 proj, projJittered, view, prevProj, prevView;
    void *captured, *prevCamera;  // the camera this frame's matrices are for (until its frame is filled), last frame's
} g_ppMv;
static void PpCaptureMatrices(void* camera);  // after ToMat below
static void PpFillRebuild(Frame& f, void* camera, const char* label, bool always = false);
static void ResolvePpMatrices();

constexpr int kCaptureEvent = 0x48463250;  // + 0: source bound by us, + 1: after PPv2's TAA draw
using SetRtFn = void (*)(void* cmd, const void* rt, const MethodInfo* method);
// CommandBuffer.SetRenderTargetSingle_Internal(rt, colorLoad, colorStore, depthLoad, depthStore), what SetRenderTarget(rt)
// calls with Load / Store (0 / 0); used when the overload itself was stripped (Outward).
using SetRtSingleFn = void (*)(void* cmd, const void* rt, int colorLoad, int colorStore, int depthLoad, int depthStore,
                               const MethodInfo* method);

static struct {
    void (*orig)(uint8_t* self, uint8_t* ctx, const MethodInfo* method);
    const MethodInfo *setRt, *whiteTexture;               // CommandBuffer.SetRenderTarget(rt), Texture2D.whiteTexture
    const MethodInfo* setRtSingle;                        // CommandBuffer.SetRenderTargetSingle_Internal, if setRt is stripped
    const MethodInfo* propertyToId;                       // Shader.PropertyToID(string)
    void* propertyToIdIcall;
    const MethodInfo* getGlobal;                          // Shader.GetGlobalTexture(int)
    void* getGlobalIcall;  // its native binding, when IL2CPP stripped the managed method
    const MethodInfo* depthBufferPtr;                     // RenderTexture.GetNativeDepthBufferPtr()
    int mvId, depthId;
    bool mvNamed, depthNamed;  // configured names differing from Unity's
    void* whiteIcall;
    size_t cmd, source, width, height, camera, format;  // PostProcessRenderContext (destination is read bound)
    size_t destination;                                 // PostProcessRenderContext, D3D12 only (kNoField: no D3D12)
    bool copy;                                          // D3D12: the copy route (textures of ours)
    size_t jitter, reset;                                             // TemporalAntialiasing
    int32_t rtiSize;
    bool apiChecked;
    ID3D11DeviceContext* context;  // set once on the main thread, used on the render thread
} g_pp;

static void __stdcall OnCaptureEvent(int eventId, void* data) {
    Frame& f = *static_cast<Frame*>(data);
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    g_pp.context->OMGetRenderTargets(1, &rtv, &dsv);
    auto resource = [](ID3D11View* view) -> void* {
        if (!view) return nullptr;
        ID3D11Resource* r = nullptr;
        view->GetResource(&r);
        r->Release();  // Unity keeps the texture alive for the frame
        view->Release();
        return r;
    };
    void* color = resource(rtv);
    resource(dsv);
    if (eventId == kCaptureEvent) {  // before PPv2's TAA: its source bound by us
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
    for (ID3D11ShaderResourceView* view : srv) {
        void* r = resource(view);
        D3D11_TEXTURE2D_DESC d;
        if (!Dx11Desc(r, d) || d.Width < f.init.inW || d.Height < f.init.inH) continue;
        bool twoChannel = (d.Format >= DXGI_FORMAT_R16G16_TYPELESS && d.Format <= DXGI_FORMAT_R16G16_SINT) ||
                          (d.Format >= DXGI_FORMAT_R32G32_TYPELESS && d.Format <= DXGI_FORMAT_R32G32_SINT);
        if (!f.depth && (d.BindFlags & D3D11_BIND_DEPTH_STENCIL)) f.depth = r;
        else if (!f.mv && twoChannel) f.mv = r;
    }
    static const void* described[8];  // render thread: the first 8 cameras' textures, once each
    auto* slot = std::find(std::begin(described), std::end(described), f.key);
    if (slot == std::end(described) && (slot = std::find(std::begin(described), std::end(described), nullptr)) != std::end(described)) {
        *slot = f.key;
        Log("PPv2 camera %p (%ux%u):", f.key, f.init.inW, f.init.inH);
        LogFrameTextures(f);
    }
}

// Shared by PPv1 and PPv2: Shader.PropertyToID / GetGlobalTexture(int) and RenderTexture.GetNativeDepthBufferPtr. Install thread, metadata only; true when globals can be looked up.
bool ResolveGlobalTextureApi() {
    static bool done, ok;
    if (done) return ok;
    done = true;
    void* shader = FindClass("UnityEngine", "Shader");
    g_pp.propertyToId = shader ? il2cpp.methodFromName(shader, "PropertyToID", 1) : nullptr;
    if (!g_pp.propertyToId && il2cpp.resolveIcall) g_pp.propertyToIdIcall = il2cpp.resolveIcall("UnityEngine.Shader::PropertyToID");
    void* renderTexture = FindClass("UnityEngine", "RenderTexture");
    g_pp.depthBufferPtr = renderTexture ? il2cpp.methodFromName(renderTexture, "GetNativeDepthBufferPtr", 0) : nullptr;
    if (g_pp.depthBufferPtr && IsStub(g_pp.depthBufferPtr)) g_pp.depthBufferPtr = nullptr;
    void* int32 = FindClass("System", "Int32");
    void* iter = nullptr;
    while (const MethodInfo* m = shader ? il2cpp.classGetMethods(shader, &iter) : nullptr)  // GetGlobalTexture(int), not (string)
        if (!strcmp(il2cpp.methodGetName(m), "GetGlobalTexture") && il2cpp.methodGetParamCount(m) == 1 &&
            il2cpp.classFromType(il2cpp.methodGetParam(m, 0)) == int32 && !IsStub(m))
            g_pp.getGlobal = m;
    // Unity 2019.4 IL2CPP builds strip GetGlobalTexture(int) when the game never calls it (Life is Strange: Before the
    // Storm Remastered); the engine still registers its binding, which returns the Texture object.
    if (!g_pp.getGlobal && il2cpp.resolveIcall) g_pp.getGlobalIcall = il2cpp.resolveIcall("UnityEngine.Shader::GetGlobalTextureImpl");
    return ok = (g_pp.propertyToId || g_pp.propertyToIdIcall) && il2cpp.stringNew;
}

// The configured motion-vector / depth names as shader property ids; main thread, once.
// Shader.PropertyToID(name); main thread, after ResolveGlobalTextureApi.
int ShaderPropertyId(const char* name) {
    void* text = il2cpp.stringNew(name);
    return g_pp.propertyToId ? reinterpret_cast<int (*)(void*, const MethodInfo*)>(Code(g_pp.propertyToId))(text, g_pp.propertyToId)
                             : reinterpret_cast<int (*)(void*)>(g_pp.propertyToIdIcall)(text);
}

static void EnsureGlobalIds() {
    static bool done;
    if (done) return;
    done = true;
    g_pp.mvId = ShaderPropertyId(g_opt.ppMotionVectors);
    g_pp.depthId = ShaderPropertyId(g_opt.ppDepth);
    g_pp.mvNamed = strcmp(g_opt.ppMotionVectors, "_CameraMotionVectorsTexture") != 0;
    g_pp.depthNamed = strcmp(g_opt.ppDepth, "_CameraDepthTexture") != 0;
    Log("motion vectors from %s, depth from %s (global textures; PPv2 reads Unity's own from its bound TAA inputs)",
        g_opt.ppMotionVectors, g_opt.ppDepth);
}

static bool HasGlobalTexture() { return g_pp.getGlobal || g_pp.getGlobalIcall; }

// The texture object currently set globally under `id` (null if none).
static void* GlobalTexture(int id) {
    if (g_pp.getGlobal) return reinterpret_cast<void* (*)(int, const MethodInfo*)>(Code(g_pp.getGlobal))(id, g_pp.getGlobal);
    return g_pp.getGlobalIcall ? reinterpret_cast<void* (*)(int)>(g_pp.getGlobalIcall)(id) : nullptr;
}

// Native resource of the texture currently set globally under `id` (null if none or not a Texture object).
void* GlobalNative(int id) {
    void* texture = GlobalTexture(id);
    return texture ? NativeTexture(texture) : nullptr;
}

void* NativeDepthBuffer(void* renderTexture) {
    return g_pp.depthBufferPtr ? reinterpret_cast<void* (*)(void*, const MethodInfo*)>(Code(g_pp.depthBufferPtr))(
                                     renderTexture, g_pp.depthBufferPtr)
                               : nullptr;
}

// The depth texture set globally under `id`. A global naming a RenderTexture whose colour is not depth-like (The Long
// Dark's _MergedDepthTexture: an RGBA16F motion-vector target) stands for that target's depth buffer.
static void* GlobalDepthNative(int id) {
    void* texture = GlobalTexture(id);
    void* native = texture ? NativeTexture(texture) : nullptr;
    static void* renderTexture = FindClass("UnityEngine", "RenderTexture");  // main thread
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // D3D11 or D3D12 (PPv1 runs on both)
    ID3D12Resource* d3d12 = nullptr;
    if (D3D11_TEXTURE2D_DESC d; Dx11Desc(native, d)) format = d.Format;
    else if (native && SUCCEEDED(static_cast<IUnknown*>(native)->QueryInterface(IID_PPV_ARGS(&d3d12))))
        format = d3d12->GetDesc().Format, d3d12->Release();
    if (!native || !g_pp.depthBufferPtr || ObjectClass(texture) != renderTexture || format == DXGI_FORMAT_UNKNOWN ||
        DepthLikeFormat(format))
        return native;
    void* depth = NativeDepthBuffer(texture);
    return depth ? depth : native;
}

// Size and HDR-ness of a native D3D11 or D3D12 texture.
bool TextureSize(void* native, uint32_t& w, uint32_t& h, bool& hdr) {
    auto unknown = static_cast<IUnknown*>(native);
    ID3D11Texture2D* t11 = nullptr;
    ID3D12Resource* t12 = nullptr;
    DXGI_FORMAT format;
    if (!unknown) return false;
    if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&t11)))) {
        D3D11_TEXTURE2D_DESC d;
        t11->GetDesc(&d);
        t11->Release();
        w = d.Width, h = d.Height, format = d.Format;
    } else if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&t12)))) {
        D3D12_RESOURCE_DESC d = t12->GetDesc();
        t12->Release();
        w = static_cast<uint32_t>(d.Width), h = d.Height, format = d.Format;
    } else {
        return false;
    }
    hdr = (format >= DXGI_FORMAT_R32G32B32A32_TYPELESS && format <= DXGI_FORMAT_R32G32B32A32_SINT) ||
          (format >= DXGI_FORMAT_R16G16B16A16_TYPELESS && format <= DXGI_FORMAT_R16G16B16A16_SINT) ||
          format == DXGI_FORMAT_R11G11B10_FLOAT;
    return true;
}

// --- Textures of ours, filled by blits in the engine's command buffer (PPv2 on D3D12, built-in Force TAA) ---
// Where the bridge cannot read what the engine has bound, it copies the engine's targets into RenderTextures of its own
// and hands NGX those as render-buffer references, which resolve on D3D11, D3D12 and Vulkan alike.
static struct {
    void *rtClass, *cbClass;
    const MethodInfo *rtCtor, *rtRandomWrite, *rtCreate, *destroy, *blitIds, *blitTexture, *blitTextureScaled, *copyIds, *rtiFromType, *rtiFromTexture;
    const MethodInfo* setHideFlags;  // Object.hideFlags: optional, keeps our textures through UnloadUnusedAssets
    void *blitIcall, *copyIcall;     // engine bindings behind Blit(RTI, RTI) / CopyTexture(RTI, RTI), IL2CPP stripped them
    int32_t rtiSize;
    bool ok;
} g_rt;
constexpr int kCameraTarget = 2, kDepth = 3, kMotionVectors = 15;  // BuiltinRenderTextureType
constexpr int kArgbHalf = 2, kRgHalf = 13, kRFloat = 14;           // RenderTextureFormat

// A method by name whose parameters are exactly these classes (overloads).
static const MethodInfo* MethodWithParams(void* klass, const char* name, std::initializer_list<void*> params) {
    void* iter = nullptr;
    while (const MethodInfo* m = klass ? il2cpp.classGetMethods(klass, &iter) : nullptr) {
        if (strcmp(il2cpp.methodGetName(m), name) != 0 || il2cpp.methodGetParamCount(m) != params.size()) continue;
        uint32_t i = 0;
        bool all = true;
        for (void* p : params) all = all && il2cpp.classFromType(il2cpp.methodGetParam(m, i++)) == p;
        if (all && !IsStub(m)) return m;
    }
    return nullptr;
}

// Metadata only, once; true when every method is there (the log names what is missing).
static bool ResolveRtApi() {
    static bool done;
    if (done) return g_rt.ok;
    done = true;
    void* intClass = FindClass("System", "Int32");
    void* texture = FindClass("UnityEngine", "Texture");
    void* rti = FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    g_rt.rtClass = FindClass("UnityEngine", "RenderTexture");
    g_rt.cbClass = FindClass("UnityEngine.Rendering", "CommandBuffer");
    g_rt.rtCtor = MethodWithParams(g_rt.rtClass, ".ctor", {intClass, intClass, intClass, FindClass("UnityEngine", "RenderTextureFormat"),
                                                           FindClass("UnityEngine", "RenderTextureReadWrite")});
    g_rt.rtRandomWrite = MethodWithParams(g_rt.rtClass, "set_enableRandomWrite", {FindClass("System", "Boolean")});
    g_rt.rtCreate = MethodWithParams(g_rt.rtClass, "Create", {});
    g_rt.destroy = MethodWithParams(FindClass("UnityEngine", "Object"), "Destroy", {FindClass("UnityEngine", "Object")});
    g_rt.setHideFlags = MethodWithParams(FindClass("UnityEngine", "Object"), "set_hideFlags", {FindClass("UnityEngine", "HideFlags")});
    g_rt.blitIds = MethodWithParams(g_rt.cbClass, "Blit", {rti, rti});
    g_rt.blitTexture = MethodWithParams(g_rt.cbClass, "Blit", {texture, rti});
    void* vector2 = FindClass("UnityEngine", "Vector2");
    g_rt.blitTextureScaled = MethodWithParams(g_rt.cbClass, "Blit", {texture, rti, vector2, vector2});
    g_rt.copyIds = MethodWithParams(g_rt.cbClass, "CopyTexture", {rti, rti});
    // IL2CPP stripped the C# wrappers the game never calls (POSTAL: Brain Damaged); the engine keeps the bindings. Their
    // parameters are taken from Unity's C# reference source, read for 2020.3 and 2021.3 (identical there): other versions
    // are not guessed. Unity 6 passes the command buffer's pointer instead and renames them.
    int year = 0, minor = 0, patch = 0;
    bool known = UnityVersion(year, minor, patch) && minor == 3 && (year == 2020 || year == 2021);
    if (known && il2cpp.resolveIcall && !g_rt.blitIds)
        g_rt.blitIcall = il2cpp.resolveIcall("UnityEngine.Rendering.CommandBuffer::Blit_Identifier_Injected");
    if (known && il2cpp.resolveIcall && !g_rt.copyIds)
        g_rt.copyIcall = il2cpp.resolveIcall("UnityEngine.Rendering.CommandBuffer::CopyTexture_Internal");
    if (g_rt.blitIcall || g_rt.copyIcall)
        Log("textures of ours: CommandBuffer %s%s%s through the engine binding (stripped, Unity %d.%d)", g_rt.blitIcall ? "Blit" : "",
            g_rt.blitIcall && g_rt.copyIcall ? " / " : "", g_rt.copyIcall ? "CopyTexture" : "", year, minor);
    g_rt.rtiFromType = MethodWithParams(rti, ".ctor", {FindClass("UnityEngine.Rendering", "BuiltinRenderTextureType")});
    g_rt.rtiFromTexture = MethodWithParams(rti, ".ctor", {texture});
    uint32_t align = 0;
    g_rt.rtiSize = rti && il2cpp.classValueSize ? il2cpp.classValueSize(rti, &align) : 0;
    struct Need { const char* name; bool found; } needs[] = {
        {"RenderTexture(w, h, depth, format, readWrite) / enableRandomWrite / Create", g_rt.rtCtor && g_rt.rtRandomWrite && g_rt.rtCreate},
        {"Object.Destroy", g_rt.destroy != nullptr},
        {"CommandBuffer.Blit / CopyTexture", (g_rt.blitIds || g_rt.blitIcall) && (g_rt.copyIds || g_rt.copyIcall)},
        {"RenderTargetIdentifier constructors", g_rt.rtiFromType && g_rt.rtiFromTexture && g_rt.rtiSize > 0 && g_rt.rtiSize <= 64},
        {"object creation", il2cpp.objectNew && il2cpp.gchandleNew},
    };
    for (const Need& n : needs)
        if (!n.found) return Log("textures of ours unavailable: %s missing (stripped?)", n.name), false;
    return g_rt.ok = true;
}

// A RenderTargetIdentifier (by value: callers pass a pointer to this copy) from a built-in target or a texture.
struct Rti {
    uint8_t bytes[64];
};
static Rti RtiOf(int builtin, void* texture) {
    Rti r{};
    const MethodInfo* ctor = texture ? g_rt.rtiFromTexture : g_rt.rtiFromType;
    if (texture) reinterpret_cast<void (*)(Rti*, void*, const MethodInfo*)>(Code(ctor))(&r, texture, ctor);
    else reinterpret_cast<void (*)(Rti*, int, const MethodInfo*)>(Code(ctor))(&r, builtin, ctor);
    return r;
}
static void Blit(void* cmd, Rti from, Rti to) {
    if (g_rt.blitIds)
        return reinterpret_cast<void (*)(void*, Rti*, Rti*, const MethodInfo*)>(Code(g_rt.blitIds))(cmd, &from, &to, g_rt.blitIds);
    // What Blit(RTI, RTI) passes: no material, pass -1, scale (1, 1), offset (0, 0), Texture2DArray.allSlices (-1), slice 0;
    // the Vector2s go by reference (the _Injected binding)
    float scale[2] = {1.0f, 1.0f}, offset[2] = {0.0f, 0.0f};
    reinterpret_cast<void (*)(void*, Rti*, Rti*, void*, int, float*, float*, int, int)>(g_rt.blitIcall)(
        cmd, &from, &to, nullptr, -1, scale, offset, -1, 0);
}
// Bytes as they are (same size, compatible formats): no sRGB decode / encode on the way.
static void Copy(void* cmd, Rti from, Rti to) {
    if (g_rt.copyIds)
        return reinterpret_cast<void (*)(void*, Rti*, Rti*, const MethodInfo*)>(Code(g_rt.copyIds))(cmd, &from, &to, g_rt.copyIds);
    // What CopyTexture(RTI, RTI) passes: whole source (-1 x 6), whole destination (-1 x 4), mode 0x1
    reinterpret_cast<void (*)(void*, Rti*, int, int, int, int, int, int, Rti*, int, int, int, int, int)>(g_rt.copyIcall)(
        cmd, &from, -1, -1, -1, -1, -1, -1, &to, -1, -1, -1, -1, 0x1);
}
static void BlitTexture(void* cmd, void* texture, Rti to) {
    reinterpret_cast<void (*)(void*, void*, Rti*, const MethodInfo*)>(Code(g_rt.blitTexture))(cmd, texture, &to, g_rt.blitTexture);
}
// Upside down: uv * (1, -1) + (0, 1). Vector2 (8 bytes) goes by value in one register. Without that overload (stripped
// by IL2CPP), as it is.
// Upside down: uv * (1, -1) + (0, 1); a texture source only (from the backbuffer Unity copies and ignores the scale).
// Vector2 (8 bytes) goes by value in one register. Without that overload (stripped by IL2CPP), as it is.
static void BlitTextureFlipped(void* cmd, void* texture, Rti to) {
    if (!g_rt.blitTextureScaled) return BlitTexture(cmd, texture, to);
    auto vec2 = [](float x, float y) { uint64_t v; float xy[2] = {x, y}; memcpy(&v, xy, 8); return v; };
    reinterpret_cast<void (*)(void*, void*, Rti*, uint64_t, uint64_t, const MethodInfo*)>(Code(g_rt.blitTextureScaled))(
        cmd, texture, &to, vec2(1.0f, -1.0f), vec2(0.0f, 1.0f), g_rt.blitTextureScaled);
}

// Whether a UnityEngine.Object's engine object still exists (C#'s `obj != null`). A destroyed one keeps its managed
// wrapper, and its engine bindings throw NullReferenceException, which crashes through a frame of ours.
static bool Alive(void* object) {
    static size_t cachedPtr = OptionalOffset(FindClass("UnityEngine", "Object"), "m_CachedPtr", false);  // metadata only
    return object && (cachedPtr == kNoField || *reinterpret_cast<void**>(static_cast<uint8_t*>(object) + cachedPtr));
}

// A RenderTexture of ours (no depth buffer), kept alive by a GC handle. ARGBHalf has no sRGB variant, so an output in
// it can take random writes. A GC handle is no root for Resources.UnloadUnusedAssets, which destroys a texture only
// our handle holds (KSP runs it on every scene change): DontUnloadUnusedAsset keeps it.
static void* NewTexture(uint32_t w, uint32_t h, int format, bool randomWrite, uintptr_t& handle) {
    void* rt = il2cpp.objectNew(g_rt.rtClass);
    if (!rt) return nullptr;
    constexpr int kLinear = 1;  // RenderTextureReadWrite: no sRGB view, so 8-bit data stays as stored (and takes UAVs)
    constexpr int kDontUnloadUnusedAsset = 32;  // HideFlags
    reinterpret_cast<void (*)(void*, int, int, int, int, int, const MethodInfo*)>(Code(g_rt.rtCtor))(
        rt, static_cast<int>(w), static_cast<int>(h), 0, format, kLinear, g_rt.rtCtor);
    if (g_rt.setHideFlags)
        reinterpret_cast<void (*)(void*, int, const MethodInfo*)>(Code(g_rt.setHideFlags))(rt, kDontUnloadUnusedAsset, g_rt.setHideFlags);
    if (randomWrite) reinterpret_cast<void (*)(void*, bool, const MethodInfo*)>(Code(g_rt.rtRandomWrite))(rt, true, g_rt.rtRandomWrite);
    if (!reinterpret_cast<bool (*)(void*, const MethodInfo*)>(Code(g_rt.rtCreate))(rt, g_rt.rtCreate)) return nullptr;
    handle = il2cpp.gchandleNew(rt, false);
    return rt;
}
static void FreeTexture(void*& rt, uintptr_t& handle) {
    if (Alive(rt)) reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_rt.destroy))(rt, g_rt.destroy);
    if (handle && il2cpp.gchandleFree) il2cpp.gchandleFree(handle);
    rt = nullptr, handle = 0;
}

// PPv2's TAA on D3D11: take the device context off an engine texture, once, on the main thread (D3D12: copy route).
// PPv1/PPv2 read texture sizes and formats through D3D: on Vulkan (a texture pointer is a VkImage*) both step aside.
static int Renderer() {
    static int renderer = -1;  // main thread
    if (renderer < 0) renderer = MainThreadRenderer();
    return renderer;
}
static bool VulkanRenderer() { return Renderer() == kRendererVulkan; }

static bool PpReady() {
    if (g_pp.apiChecked) return g_pp.context != nullptr || g_pp.copy;
    g_pp.apiChecked = true;
    if (VulkanRenderer()) return Log("PPv2 TAA: Vulkan, path off (D3D11 / D3D12 only)"), false;
    if (Renderer() == kRendererD3D12) {
        g_pp.copy = g_pp.destination != kNoField && ResolveRtApi();
        Log("PPv2 TAA: D3D12, %s", g_pp.copy ? "copying source, motion vectors, depth and result into textures of ours"
                                             : "path off (PostProcessRenderContext.destination or texture API missing)");
        return g_pp.copy;
    }
    void* white = g_pp.whiteTexture
                      ? reinterpret_cast<void* (*)(const MethodInfo*)>(Code(g_pp.whiteTexture))(g_pp.whiteTexture)
                      : reinterpret_cast<void* (*)()>(g_pp.whiteIcall)();
    ID3D11Resource* resource = nullptr;
    void* native = NativeTexture(white);
    if (!native || FAILED(static_cast<IUnknown*>(native)->QueryInterface(IID_PPV_ARGS(&resource))))
        return Log("PPv2 TAA: graphics API is not D3D11, path off (run the game with -force-d3d11)"), false;
    ID3D11Device* device = nullptr;
    resource->GetDevice(&device);
    resource->Release();
    device->GetImmediateContext(&g_pp.context);  // kept: the device outlives the game's rendering
    device->Release();
    EnsureGlobalIds();
    Log("PPv2 TAA: D3D11, capturing PPv2's source and destination");
    return true;
}

// D3D12 copy route: per camera (4, the least recently used one reused) the textures NGX reads and writes.
static struct PpCopy {
    const void* camera;
    uint32_t w, h;
    int format;    // the frame's RenderTextureFormat: color and output match it, for CopyTexture
    void* tex[4];  // color, motion vectors, depth, output
    uintptr_t handle[4];
    unsigned lastUse;
} g_ppCopy[4];

static PpCopy* PpCopyTextures(const void* camera, uint32_t w, uint32_t h, int format) {
    static unsigned clock;  // main thread
    PpCopy* t = std::find_if(std::begin(g_ppCopy), std::end(g_ppCopy), [&](const PpCopy& c) { return c.camera == camera; });
    if (t == std::end(g_ppCopy))
        t = std::min_element(std::begin(g_ppCopy), std::end(g_ppCopy), [](const PpCopy& a, const PpCopy& b) { return a.lastUse < b.lastUse; });
    t->lastUse = ++clock;
    if (t->camera == camera && t->w == w && t->h == h && t->format == format) return t;
    // Frames still queued with the old textures find them gone on the render thread and are skipped.
    for (int i = 0; i < 4; i++) FreeTexture(t->tex[i], t->handle[i]);
    const int formats[4] = {format, kRgHalf, kRFloat, format};
    bool ok = true;
    for (int i = 0; i < 4; i++) ok = ok && (t->tex[i] = NewTexture(w, h, formats[i], i == 3, t->handle[i])) != nullptr;
    Log("PPv2 TAA (D3D12) camera %p: %ux%u textures (format %d) %s", camera, w, h, format, ok ? "created" : "FAILED, D3D12 route off");
    if (!ok) {
        for (int i = 0; i < 4; i++) FreeTexture(t->tex[i], t->handle[i]);
        g_pp.copy = false;  // PPv2's own TAA from now on
        *t = {};
        return nullptr;
    }
    t->camera = camera, t->w = w, t->h = h, t->format = format;
    return t;
}

// After PPv2's own TAA (recorded): our copies, NGX on them, the result back over PPv2's destination.
static void QueuePpCopy(void* cmd, const uint8_t* ctx, Frame& f, uint32_t w, uint32_t h, int format) {
    PpCopy* t = PpCopyTextures(f.key, w, h, format);
    if (!t) return;
    Rti source{}, destination{};
    memcpy(source.bytes, ctx + g_pp.source, static_cast<size_t>(g_pp.rtiSize));
    memcpy(destination.bytes, ctx + g_pp.destination, static_cast<size_t>(g_pp.rtiSize));
    Rti out = RtiOf(0, t->tex[3]);
    // Color in and result out as raw copies, as D3D11 hands NGX the game's own textures: a Blit decodes sRGB into
    // linear and the upscaler then works on other values (R.E.P.O. came out darker).
    Copy(cmd, source, RtiOf(0, t->tex[0]));
    Blit(cmd, RtiOf(kMotionVectors, nullptr), RtiOf(0, t->tex[1]));
    Blit(cmd, RtiOf(kDepth, nullptr), RtiOf(0, t->tex[2]));
    Copy(cmd, destination, out);  // PPv2's result: what stays if NGX skips the frame
    f.color = TextureRef(t->tex[0]), f.mv = TextureRef(t->tex[1]), f.depth = TextureRef(t->tex[2]);
    f.output = TextureRef(t->tex[3]);
    if (f.rebuild.on) IssueRebuildEvent(cmd, &f);  // CameraMotionVectors: our copies' motion rebuilt
    IssueNgxEvent(cmd, &f);
    Copy(cmd, out, destination);
}

static void HookedPpTaaRender(uint8_t* self, uint8_t* ctx, const MethodInfo* method) {
    void* cmd = *reinterpret_cast<void**>(ctx + g_pp.cmd);
    if (g_disabled || !g_opt.taa || !cmd || !PpReady()) return g_pp.orig(self, ctx, method);
    uint32_t w = *reinterpret_cast<uint32_t*>(ctx + g_pp.width), h = *reinterpret_cast<uint32_t*>(ctx + g_pp.height);
    // Stock PPv2 builds the matrix from a pixel offset, then keeps it divided by the camera size (UV); forks may
    // keep pixels. Told apart by size: Halton offsets in pixels reach +-0.5*spread, in UV they stay below ~1e-3.
    static float largest;  // main thread
    float jitter[2] = {reinterpret_cast<const float*>(self + g_pp.jitter)[0], reinterpret_cast<const float*>(self + g_pp.jitter)[1]};
    largest = (std::max)(largest, (std::max)(fabsf(jitter[0]), fabsf(jitter[1])));
    if (largest < 0.01f) jitter[0] *= static_cast<float>(w), jitter[1] *= static_cast<float>(h);
    int format = *reinterpret_cast<int*>(ctx + g_pp.format);  // RenderTextureFormat
    bool hdr = format == 2 || format == 9 || format == 11 || format == 22;  // ARGBHalf, DefaultHDR, ARGBFloat, RGB111110Float
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = {};
    f.key = *reinterpret_cast<void**>(ctx + g_pp.camera);
    SetCamera(f, const_cast<void*>(f.key));
    f.source = "PPv2 TAA pass";
    f.optional = true;
    // Auto exposure is for HDR input; on an LDR frame (R.E.P.O.'s 8-bit cameras) it can darken the result.
    f.init = {w, h, w, h, QualityFor(w, w), {}, 0x2 | 0x8 | (hdr ? 0x1u | kAutoExposure : 0u), 0};
    // PPv2 shifts the image by -jitter (pixels) like HDRP, and HDRP hands DLSS -taaJitter. Read before PPv2's Render
    // consumes its reset flag.
    f.exec = {self[g_pp.reset] ? 1 : 0, 0.0f, -static_cast<float>(w), -static_cast<float>(h), -jitter[0], -jitter[1],
              1.0f, 0, 0, w, h, 0, 0, 0};
    // CameraMotionVectors: PPv2 records its TAA while the camera is jittered (OnPreCull set it, OnPostRender resets it).
    if (g_opt.cameraMotionVectors && f.key) PpCaptureMatrices(const_cast<void*>(f.key));
    PpFillRebuild(f, const_cast<void*>(f.key), "PPv2");
    if (g_pp.copy) {
        g_pp.orig(self, ctx, method);  // PPv2's own TAA, kept when NGX cannot run
        // A 4x32-bit float frame (R.E.P.O.'s screen camera) comes back black, as on D3D11: it keeps PPv2's result.
        if (g_pp.copy && format != 11) QueuePpCopy(cmd, ctx, f, w, h, format);  // ARGBFloat
        return;
    }
    // Configured names (games with their own motion vectors, e.g. The Long Dark) on the main thread; a candidate must
    // cover the frame: a screen-sized buffer from another camera would hand NGX flat depth.
    auto covers = [&](void* native) {
        D3D11_TEXTURE2D_DESC d;
        return Dx11Desc(native, d) && d.Width >= w && d.Height >= h;
    };
    const char* mvRoute = "PPv2's TAA inputs";
    const char* depthRoute = "PPv2's TAA inputs";
    if (void* t = g_pp.mvNamed ? GlobalNative(g_pp.mvId) : nullptr; covers(t)) f.mv = t, mvRoute = "global texture";
    if (void* t = g_pp.depthNamed ? GlobalDepthNative(g_pp.depthId) : nullptr; covers(t)) f.depth = t, depthRoute = "global texture";
    struct Route {
        uint32_t w, h;
        const char *mv, *depth;
    };
    static Route seen[8];  // main thread: each camera size / route combination logged once
    static unsigned seenCount;
    bool known = false;
    for (unsigned i = 0; i < seenCount; i++)
        known = known || (seen[i].w == w && seen[i].h == h && seen[i].mv == mvRoute && seen[i].depth == depthRoute);
    if (!known && seenCount < 8) {
        seen[seenCount++] = {w, h, mvRoute, depthRoute};
        Log("PPv2 TAA %ux%u: motion vectors via %s, depth via %s", w, h, mvRoute, depthRoute);
    }
    uint8_t source[64];  // RenderTargetIdentifier copy (callee-owned)
    memcpy(source, ctx + g_pp.source, static_cast<size_t>(g_pp.rtiSize));
    if (g_pp.setRt) reinterpret_cast<SetRtFn>(Code(g_pp.setRt))(cmd, source, g_pp.setRt);
    else reinterpret_cast<SetRtSingleFn>(Code(g_pp.setRtSingle))(cmd, source, 0, 0, 0, 0, g_pp.setRtSingle);
    IssueEvent(cmd, &OnCaptureEvent, kCaptureEvent, &f);
    g_pp.orig(self, ctx, method);  // PPv2's own TAA: kept when NGX cannot run, and it binds every input we need
    IssueEvent(cmd, &OnCaptureEvent, kCaptureEvent + 1, &f);
    if (f.rebuild.on) IssueRebuildEvent(cmd, &f);  // CameraMotionVectors: the inputs just captured, motion rebuilt
    IssueNgxEvent(cmd, &f);  // NGX overwrites PPv2's destination
}

// CommandBuffer.SetRenderTarget overload whose parameters are all RenderTargetIdentifier.
static const MethodInfo* FindSetRenderTarget(void* commandBuffer, void* rti, uint32_t params) {
    void* iter = nullptr;
    while (const MethodInfo* m = il2cpp.classGetMethods(commandBuffer, &iter)) {
        if (strcmp(il2cpp.methodGetName(m), "SetRenderTarget") != 0 || il2cpp.methodGetParamCount(m) != params) continue;
        bool all = true;
        for (uint32_t i = 0; i < params; i++) all = all && il2cpp.classFromType(il2cpp.methodGetParam(m, i)) == rti;
        if (all && !IsStub(m)) return m;
    }
    return nullptr;
}

// Force TAA (opt-in, ForceTaa): a game shipping PPv2 without offering its TAA gets PostProcessLayer.antialiasingMode set
// to TAA before each OnPreCull, where PPv2 decides on jitter and camera motion vectors; the PPv2 TAA hook then hands it
// to NGX. Unticked (or the bridge disabled), the game's own mode comes back.
// Some PPv2 forks (Risk of Rain 2) re-record the layer's command buffers only when a volume changed and replay them
// otherwise. TAA needs them recorded every frame: the jittered projection, PPv2's TAA constants and the frame NGX
// evaluates (jitter, reset) are all set while recording. Such a layer is marked changed before each OnPreCull while its
// mode is TAA, and once when a forced mode is given back, as the game's own setting does through
// DispatchVolumeSettingsChangedEvent.
constexpr int kPpTaa = 3;  // PostProcessLayer.Antialiasing.TemporalAntialiasing
static struct {
    void (*orig)(uint8_t* self, const MethodInfo* method);
    size_t mode;     // PostProcessLayer.antialiasingMode
    size_t camera;   // PostProcessLayer.m_Camera (optional: jittered transparents)
    size_t changed;  // PostProcessLayer.volumeSettingsChanged (optional: forks that cache command buffers)
    struct {
        uint8_t* layer;  // a layer we switched to TAA, and the mode it had (main thread only)
        int original;
        unsigned lastSeen;
    } forced[8];
    unsigned clock;
    ULONGLONG nativeTick;  // main thread: last time a layer ran the game's own TAA (not forced by us)
} g_ppForce;

static void HookedPpLayerPreCull(uint8_t* self, const MethodInfo* method) {
    int* mode = reinterpret_cast<int*>(self + g_ppForce.mode);
    auto* entry = std::find_if(std::begin(g_ppForce.forced), std::end(g_ppForce.forced), [&](auto& e) { return e.layer == self; });
    ULONGLONG now = GetTickCount64();
    if (*mode == kPpTaa && entry == std::end(g_ppForce.forced)) g_ppForce.nativeTick = now;
    // The game runs TAA of its own on a layer: Force TAA leaves the others (its UI camera's) as they are; forced on
    // them, the UI ghosted (Wasteland 3).
    bool native = g_ppForce.nativeTick && now - g_ppForce.nativeTick < 1000;
    static bool told;  // main thread
    if (native && g_opt.forceTaa && !told && (told = true))
        Log("PPv2 Force TAA: the game runs its own TAA, other layers left as they are");
    if (g_opt.forceTaa && !g_disabled && !native) {
        // Not TAA while forced: a layer we have not seen, the game switching it back, or a new layer at a destroyed
        // one's address; its current mode is the one to restore. Destroyed layers are never told apart from live ones,
        // so a full table reuses the entry seen least recently.
        if (*mode != kPpTaa) {
            if (entry == std::end(g_ppForce.forced))
                entry = std::min_element(std::begin(g_ppForce.forced), std::end(g_ppForce.forced),
                                         [](auto& a, auto& b) { return (a.layer ? a.lastSeen + 1 : 0) < (b.layer ? b.lastSeen + 1 : 0); });
            *entry = {self, *mode, 0};
            *mode = kPpTaa;
        }
        if (entry != std::end(g_ppForce.forced)) entry->lastSeen = ++g_ppForce.clock;  // none: the game's own TAA
    } else if (entry != std::end(g_ppForce.forced)) {  // unticked / bridge off: this layer's own mode back
        *mode = entry->original;
        *entry = {};
        if (g_ppForce.changed != kNoField) self[g_ppForce.changed] = 1;
    }
    if (*mode == kPpTaa && !g_disabled && g_ppForce.changed != kNoField) self[g_ppForce.changed] = 1;
    g_ppForce.orig(self, method);
    // OnPreCull just set up PPv2's jitter and told the camera to draw transparents unjittered; when the bridge runs
    // PPv2's TAA (D3D11 context taken, or the D3D12 copy route), they keep the jitter so the upscaler resolves them like the rest of the frame.
    // Elsewhere PPv2's own TAA runs and keeps Unity's choice.
    if (*mode == kPpTaa && g_opt.taa && g_opt.jitterTransparents && !g_disabled && (g_pp.context || g_pp.copy) &&
        g_ppForce.camera != kNoField)
        JitterTransparents(*reinterpret_cast<void**>(self + g_ppForce.camera));
}

static void InstallPpv2ForceTaa() {
    void* layer = FindClass("UnityEngine.Rendering.PostProcessing", "PostProcessLayer");
    const MethodInfo* preCull = layer ? il2cpp.methodFromName(layer, "OnPreCull", 0) : nullptr;
    bool ok = preCull && !IsStub(preCull);
    g_ppForce.mode = FieldOffset(layer, "antialiasingMode", false, ok);
    g_ppForce.camera = OptionalOffset(layer, "m_Camera", false);
    g_ppForce.changed = OptionalOffset(layer, "volumeSettingsChanged", false);
    Log("PPv2 Force TAA: %s%s", ok && Hook(preCull, reinterpret_cast<void*>(&HookedPpLayerPreCull), &g_ppForce.orig)
                                    ? "available (ForceTaa)" : "unavailable",
        g_ppForce.changed != kNoField ? ", layer caches its command buffers: re-recorded each TAA frame" : "");
}

void InstallPpv2Hooks() {
    const char* ns = "UnityEngine.Rendering.PostProcessing";
    void* taa = FindClass(ns, "TemporalAntialiasing");
    void* ctx = FindClass(ns, "PostProcessRenderContext");
    if (!taa || !ctx) return;  // no Post Processing Stack v2
    g_found.ppv2 = true;
    void* commandBuffer = FindClass("UnityEngine.Rendering", "CommandBuffer");
    void* rti = FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    void* texture2d = FindClass("UnityEngine", "Texture2D");
    const MethodInfo* render = il2cpp.methodFromName(taa, "Render", 1);
    bool ok = render && !IsStub(render) && commandBuffer && rti && texture2d && il2cpp.classValueSize;
    uint32_t align = 0;
    g_pp.rtiSize = ok ? il2cpp.classValueSize(rti, &align) : 0;
    g_pp.setRt = ok ? FindSetRenderTarget(commandBuffer, rti, 1) : nullptr;
    if (const MethodInfo* m = ok && !g_pp.setRt ? il2cpp.methodFromName(commandBuffer, "SetRenderTargetSingle_Internal", 5) : nullptr;
        m && m->methodPointer && !IsStub(m) && il2cpp.classFromType(il2cpp.methodGetParam(m, 0)) == rti)
        g_pp.setRtSingle = m;
    g_pp.whiteTexture = ok ? il2cpp.methodFromName(texture2d, "get_whiteTexture", 0) : nullptr;
    if (!ResolveGlobalTextureApi()) ok = false;
    if (!g_pp.whiteTexture && il2cpp.resolveIcall) g_pp.whiteIcall = il2cpp.resolveIcall("UnityEngine.Texture2D::get_whiteTexture");
    g_pp.cmd = FieldOffset(ctx, "<command>k__BackingField", false, ok);
    g_pp.source = FieldOffset(ctx, "<source>k__BackingField", false, ok);
    g_pp.width = FieldOffset(ctx, "<width>k__BackingField", false, ok);
    g_pp.height = FieldOffset(ctx, "<height>k__BackingField", false, ok);
    g_pp.camera = FieldOffset(ctx, "m_Camera", false, ok);
    g_pp.format = FieldOffset(ctx, "<sourceFormat>k__BackingField", false, ok);
    g_pp.destination = OptionalOffset(ctx, "<destination>k__BackingField", false);
    g_pp.jitter = FieldOffset(taa, "<jitter>k__BackingField", false, ok);
    g_pp.reset = FieldOffset(taa, "m_ResetHistory", false, ok);
    if (!ok || (!g_pp.setRt && !g_pp.setRtSingle) || (!g_pp.whiteTexture && !g_pp.whiteIcall) ||
        g_pp.rtiSize <= 0 ||
        g_pp.rtiSize > 64) {
        char missing[256] = "";
        for (auto [klass, name] : {std::pair<void*, const char*>{ctx, "<command>k__BackingField"}, {ctx, "<source>k__BackingField"},
                                   {ctx, "<width>k__BackingField"}, {ctx, "<height>k__BackingField"}, {ctx, "m_Camera"},
                                   {ctx, "<sourceFormat>k__BackingField"}, {taa, "<jitter>k__BackingField"}, {taa, "m_ResetHistory"}})
            if (!il2cpp.fieldFromName(klass, name)) strcat_s(missing, " "), strcat_s(missing, name);
        return Log("PPv2 present but its TAA / CommandBuffer API changed, PPv2 TAA path off (Render %s, "
                   "SetRenderTarget(RenderTargetIdentifier) %s, whiteTexture %s, PropertyToID %s, RenderTargetIdentifier %d "
                   "bytes, missing fields:%s)", !render ? "missing" : IsStub(render) ? "stub" : "ok", g_pp.setRt ? "ok" : g_pp.setRtSingle ? "internal" : "missing",
                   g_pp.whiteTexture || g_pp.whiteIcall ? "ok" : "missing", ResolveGlobalTextureApi() ? "ok" : "missing",
                   g_pp.rtiSize, *missing ? missing : " none");
    }
    if (!Hook(render, reinterpret_cast<void*>(&HookedPpTaaRender), &g_pp.orig)) return Log("PPv2 TAA path off");
    InstallPpv2ForceTaa();
    ResolvePpMatrices();  // CameraMotionVectors
    Log("hooked PPv2 TemporalAntialiasing.Render: context cmd +0x%zX src +0x%zX size +0x%zX/+0x%zX, "
        "jitter +0x%zX, RenderTargetIdentifier %d bytes%s", g_pp.cmd, g_pp.source, g_pp.width, g_pp.height,
        g_pp.jitter, g_pp.rtiSize, g_pp.setRt ? "" : ", SetRenderTarget through SetRenderTargetSingle_Internal");
}

// --- Post Processing Stack v1 (built-in pipeline): TaaComponent.Render(RenderTexture source, RenderTexture destination) ---
// v1 renders in OnRenderImage with real RenderTextures: source, destination and Unity's camera motion vectors and depth
// (which v1's TAA requests from the camera, found by global name as for PPv2) go as render-buffer references (TextureRef),
// sized from the managed RenderTexture, so the main thread never waits for the render thread. v1 records no command buffer: NGX is queued with GL.IssuePluginEvent, whose
// callback only gets an event id, which carries the g_frames slot.

static struct {
    void (*orig)(uint8_t* self, void* source, void* destination, const MethodInfo* method);
    const MethodInfo* issue;  // GL.IssuePluginEvent(IntPtr, int)
    void* issueIcall;
    size_t jitter, reset;  // TaaComponent: jitterVector (UV units), m_ResetHistory
    size_t context, camera;  // TaaComponent.context (PostProcessingContext), its camera; optional
    const MethodInfo *width, *height, *format;  // RenderTexture getters; all three or none
    void (*origSetProjection)(uint8_t* self, void* jitteredFunc, const MethodInfo* method);
    bool bridged;  // main thread: the last TaaComponent.Render went to NGX (else v1's own TAA ran)
    ULONGLONG lastRender;  // main thread: tick v1's TAA last ran (or was forced on)
    bool (*origActive)(uint8_t* self, const MethodInfo* method);  // TaaComponent.active
    size_t interrupted;  // PostProcessingContext.interrupted (debug views); optional
    Managed main;        // Camera.main
} g_pp1;

// TaaComponent.SetProjectionMatrix applies v1's jitter and draws transparents unjittered; while the bridge replaces v1's
// TAA (its previous Render went to NGX), they keep it. Runs before Render, so it follows the last frame's outcome.
static void HookedPp1SetProjection(uint8_t* self, void* jitteredFunc, const MethodInfo* method) {
    g_pp1.origSetProjection(self, jitteredFunc, method);
    uint8_t* context = g_pp1.context != kNoField ? *reinterpret_cast<uint8_t**>(self + g_pp1.context) : nullptr;
    void* camera = context && g_pp1.camera != kNoField ? *reinterpret_cast<void**>(context + g_pp1.camera) : nullptr;
    if (camera && g_pp1.bridged && g_opt.taa && g_opt.jitterTransparents && !g_disabled) JitterTransparents(camera);
    if (camera && g_opt.cameraMotionVectors && g_opt.taa && !g_disabled) PpCaptureMatrices(camera);
}

// Force TAA on PPv1: games ship v1 with its TAA compiled in but never select it (Life is Strange: Before the Storm
// Remastered, where IL2CPP also stripped the Camera / RenderTexture methods the bridge's own built-in TAA needs). v1
// then does all of it from this property: depth + motion vectors requested, the projection jittered, Render called,
// which the bridge sends to NGX. Camera.main only, as the built-in TAA.
static bool HookedPp1TaaActive(uint8_t* self, const MethodInfo* method) {
    if (g_pp1.origActive(self, method)) return true;
    if (!g_opt.forceTaa || !g_opt.taa || g_disabled || g_pp1.context == kNoField || g_pp1.camera == kNoField) return false;
    uint8_t* context = *reinterpret_cast<uint8_t**>(self + g_pp1.context);
    if (!context || (g_pp1.interrupted != kNoField && context[g_pp1.interrupted])) return false;
    void* camera = *reinterpret_cast<void**>(context + g_pp1.camera);
    if (!camera || camera != CallManaged<void*>(g_pp1.main)) return false;
    static bool logged;  // main thread
    if (!logged && (logged = true)) Log("PPv1 TAA forced on for Camera.main (Force TAA)");
    g_pp1.lastRender = GetTickCount64();
    return true;
}

// A PPv1 input: its reference, size and HDR-ness. A RenderTexture answers from managed state; anything else (a
// global left unset can be a Texture2D) through its native texture. `depthGlobal`: a RenderTexture whose colour is not
// depth-like stands for its depth buffer (The Long Dark's _MergedDepthTexture, as GlobalDepthNative).
static void* Pp1Input(void* texture, uint32_t& w, uint32_t& h, bool& hdr, bool depthGlobal = false) {
    static void* renderTexture = FindClass("UnityEngine", "RenderTexture");  // main thread
    if (!texture) return nullptr;
    if (!g_pp1.width || ObjectClass(texture) != renderTexture) {
        if (Renderer() == kRendererVulkan) return nullptr;  // TextureSize reads D3D descriptions: a VkImage* is not one
        void* native = NativeTexture(texture);
        return native && TextureSize(native, w, h, hdr) ? native : nullptr;
    }
    if (!Alive(texture)) return nullptr;  // a global still naming a texture since destroyed, or ours unloaded
    auto get = [&](const MethodInfo* m) { return reinterpret_cast<int (*)(void*, const MethodInfo*)>(Code(m))(texture, m); };
    int format = get(g_pp1.format);
    w = static_cast<uint32_t>(get(g_pp1.width)), h = static_cast<uint32_t>(get(g_pp1.height));
    hdr = HdrRenderTextureFormat(format);
    if (depthGlobal && g_pp.depthBufferPtr && !DepthLikeRenderTextureFormat(format)) {
        // Vulkan: a depth buffer pointer is not a texture IUnityGraphicsVulkan::AccessTexture takes; v1 keeps its TAA.
        if (Renderer() == kRendererVulkan) return nullptr;
        if (void* depth = TextureRef(texture, true)) return depth;  // none: the texture itself, as GlobalDepthNative
    }
    return TextureRef(texture);
}

void __stdcall OnGlEvent(int eventId) {
    Frame* f = &g_frames[(eventId - kGlEvent) & 15];
    if (f->rebuild.on) RebuildInputs(*f);  // f's depth / motion vectors become ours, camera motion rebuilt
    OnRenderEvent(0, f);
}

static void HookedPp1TaaRender(uint8_t* self, void* source, void* destination, const MethodInfo* method) {
    g_pp1.bridged = false;
    g_pp1.lastRender = GetTickCount64();
    // v1's destination is a plain render target, written through an output twin (ngx.cpp, ngx_vk.cpp).
    if (!g_disabled && g_opt.taa && source && destination &&
        (Renderer() == kRendererD3D11 || Renderer() == kRendererD3D12 || Renderer() == kRendererVulkan)) {
        EnsureGlobalIds();
        uint32_t w = 0, h = 0, ow = 0, oh = 0, mw = 0, mh = 0, dw = 0, dh = 0;
        bool hdr = false, unused = false;
        void* color = Pp1Input(source, w, h, hdr);
        void* output = Pp1Input(destination, ow, oh, unused);
        void* mv = Pp1Input(GlobalTexture(g_pp.mvId), mw, mh, unused);
        void* depth = Pp1Input(GlobalTexture(g_pp.depthId), dw, dh, unused, true);
        bool sized = color && output && w && h && ow == w && oh == h;  // NGX writes a w x h output
        bool mvOk = sized && mv && mw >= w && mh >= h;
        bool depthOk = sized && depth && dw >= w && dh >= h;
        static bool logged;  // main thread
        if (sized && !logged && (logged = true))
            Log("PPv1 TAA %ux%u: motion vectors %s (%ux%u), depth %s (%ux%u)", w, h, mvOk ? "found" : "MISSING", mw, mh,
                depthOk ? "found" : "MISSING", dw, dh);
        if (mvOk && depthOk) {
            const float* jitter = reinterpret_cast<const float*>(self + g_pp1.jitter);  // offset / camera size
            unsigned slot = g_frameIndex++ % 16;
            Frame& f = g_frames[slot];
            f = {color, depth, mv, nullptr, output};
            f.key = self;  // one TaaComponent per camera
            uint8_t* context = g_pp1.context != kNoField ? *reinterpret_cast<uint8_t**>(self + g_pp1.context) : nullptr;
            void* camera = context && g_pp1.camera != kNoField ? *reinterpret_cast<void**>(context + g_pp1.camera) : nullptr;
            SetCamera(f, camera);
            PpFillRebuild(f, camera, "PPv1");  // CameraMotionVectors; OnGlEvent rebuilds before NGX
            f.source = "PPv1 TAA pass";
            f.init = {w, h, w, h, QualityFor(w, w), {}, 0x2 | 0x8 | (hdr ? 0x1u | kAutoExposure : 0u), 0};
            // v1 shifts the image by -offset (pixels) like HDRP, and HDRP hands DLSS -taaJitter.
            f.exec = {self[g_pp1.reset] ? 1 : 0, 0.0f, -static_cast<float>(w), -static_cast<float>(h),
                      -jitter[0] * static_cast<float>(w), -jitter[1] * static_cast<float>(h), 1.0f, 0, 0, w, h, 0, 0, 0};
            self[g_pp1.reset] = 0;  // consumed, as v1's own Render does
            g_pp1.bridged = true;
            auto callback = reinterpret_cast<void*>(&OnGlEvent);
            if (g_pp1.issue)
                reinterpret_cast<void (*)(void*, int, const MethodInfo*)>(Code(g_pp1.issue))(callback, kGlEvent + static_cast<int>(slot), g_pp1.issue);
            else
                reinterpret_cast<void (*)(void*, int)>(g_pp1.issueIcall)(callback, kGlEvent + static_cast<int>(slot));
            return;  // NGX writes v1's destination instead of its TAA shader
        }
    }
    g_pp1.orig(self, source, destination, method);
}

void InstallPpv1Hooks() {
    void* taa = FindClass("UnityEngine.PostProcessing", "TaaComponent");
    if (!taa) return;  // no Post Processing Stack v1
    g_found.ppv1 = true;
    const MethodInfo* render = il2cpp.methodFromName(taa, "Render", 2);
    void* gl = FindClass("UnityEngine", "GL");
    g_pp1.issue = gl ? il2cpp.methodFromName(gl, "IssuePluginEvent", 2) : nullptr;
    if (g_pp1.issue && IsStub(g_pp1.issue)) g_pp1.issue = nullptr;
    if (!g_pp1.issue && il2cpp.resolveIcall) g_pp1.issueIcall = il2cpp.resolveIcall("UnityEngine.GL::GLIssuePluginEvent");
    bool ok = render && !IsStub(render) && (g_pp1.issue || g_pp1.issueIcall) && ResolveGlobalTextureApi() && HasGlobalTexture();
    g_pp1.jitter = FieldOffset(taa, "<jitterVector>k__BackingField", false, ok);
    g_pp1.reset = FieldOffset(taa, "m_ResetHistory", false, ok);
    g_pp1.context = OptionalOffset(taa, "context", false);
    g_pp1.camera = g_pp1.context != kNoField ? OptionalOffset(FieldClass(taa, "context"), "camera", false) : kNoField;
    if (void* rt = FindClass("UnityEngine", "RenderTexture")) {
        auto getter = [&](const char* name) -> const MethodInfo* {
            const MethodInfo* m = il2cpp.methodFromName(rt, name, 0);
            return m && !IsStub(m) ? m : nullptr;
        };
        g_pp1.width = getter("get_width"), g_pp1.height = getter("get_height"), g_pp1.format = getter("get_format");
        if (!g_pp1.width || !g_pp1.height || !g_pp1.format) g_pp1.width = g_pp1.height = g_pp1.format = nullptr;
    }
    if (!ok)
        return Log("PPv1 present but its TAA API changed, PPv1 TAA path off (Render %s, IssuePluginEvent %s, global "
                   "textures %s, jitter %s, reset %s)",
                   !render ? "missing" : IsStub(render) ? "stub" : "ok", g_pp1.issue || g_pp1.issueIcall ? "ok" : "missing",
                   HasGlobalTexture() ? "ok" : "missing",
                   il2cpp.fieldFromName(taa, "<jitterVector>k__BackingField") ? "ok" : "missing",
                   il2cpp.fieldFromName(taa, "m_ResetHistory") ? "ok" : "missing");
    if (!Hook(render, reinterpret_cast<void*>(&HookedPp1TaaRender), &g_pp1.orig)) return Log("PPv1 TAA path off");
    g_pp1.main = FindManaged("UnityEngine", "Camera", "get_main", 0, "UnityEngine.Camera::get_main");
    g_pp1.interrupted = g_pp1.context != kNoField ? OptionalOffset(FieldClass(taa, "context"), "interrupted", false) : kNoField;
    const MethodInfo* active = il2cpp.methodFromName(taa, "get_active", 0);
    bool forceable = g_pp1.camera != kNoField && g_pp1.main.found() && active && !IsStub(active) &&
                     Hook(active, reinterpret_cast<void*>(&HookedPp1TaaActive), &g_pp1.origActive);
    const MethodInfo* setProjection = il2cpp.methodFromName(taa, "SetProjectionMatrix", 1);
    if (g_pp1.camera != kNoField && setProjection && !IsStub(setProjection))
        Hook(setProjection, reinterpret_cast<void*>(&HookedPp1SetProjection), &g_pp1.origSetProjection);
    ResolvePpMatrices();  // CameraMotionVectors
    Log("hooked PPv1 TaaComponent.Render: jitter +0x%zX reset +0x%zX, sizes from %s; Force TAA %s", g_pp1.jitter,
        g_pp1.reset, g_pp1.width ? "RenderTexture getters" : "native textures",
        forceable ? "turns v1's TAA on" : "unavailable (TaaComponent.active, its camera or Camera.main missing)");
}

// --- Built-in pipeline without a TAA pass: TAA of our own (ForceTaa) ---
// Games on the built-in pipeline with no post-processing stack (MSAA / FXAA / SMAA only). For Camera.main, rendering
// to the screen without MSAA, Unity's per-camera callbacks (static Camera.FireOnPreCull / FireOnPostRender, called
// for every camera) carry it:
//   before culling: request depth + motion vectors, jitter the projection (Halton, as PPv1/PPv2; the unjittered one
//                   goes to nonJitteredProjectionMatrix, which Unity's motion vectors use), transparents jittered too
//   after rendering (before the game's onPostRender callbacks and image effects): a command buffer copies the
//                   camera's image into a texture of ours, NGX writes a random-write texture of ours, which is copied
//                   back; projection reset.
// Both run before the original (PreHook): no frame of ours is on the stack while game callbacks run (Mono crash rule).
// Textures go as render-buffer references like PPv1's, depth and motion vectors are Unity's camera globals, so
// D3D11, D3D12 and Vulkan all work. Managed methods only (Mono keeps them all; an IL2CPP build that stripped one
// gets the path off, named in the log).
static struct {
    void* origPreCull;  // PreHook trampolines
    void* origPostRender;
    Managed main, width, height, getDepthMode, setDepthMode, setProjection, setNonJittered, reset, targetTexture,
        allowHdr, allowMsaa, orthographic, msaa, setMsaa;
    Managed name, depth, clearFlags, cullingMask;  // what the log says about cameras that are not Camera.main
    Managed frameCount;                            // Time.frameCount: the view camera without Camera.main, per frame
    // Without Camera.main (main thread): the screen camera drawing the most layers last frame is the view.
    void *view, *best;
    int bestLayers, viewFrame;
    const MethodInfo* getProjection;  // returns Matrix4x4: hidden return pointer, runtime-specific order
    const MethodInfo* getView;        // Camera.worldToCameraMatrix, the same way; optional (motion rebuilt from depth)
    // main thread: the TAA camera's GPU projection (no jitter) and view, this frame (PreCull) and its last one
    Mat4 camProj, camView, prevProj, prevView;
    Mat4 camProjJittered;  // what Unity rendered the depth with
    void* prevCamera;  // whose last frame prevProj / prevView are
    // GroundBodyMotion (Outer Wilds): the player stands on a planet moving through Unity's world, so camera motion is
    // measured in the frame of the body the player is on (Locator.GetPlayerController().GetGroundBody(), in the air the
    // last one), else the moving ground read as motion everywhere (flicker while standing still). Off: world space.
    Managed getPlayerController, getGroundBody, getLastGroundBody, getTransform;
    const MethodInfo* getLocalToWorld;  // Transform.localToWorldMatrix
    void *body, *prevBody;              // main thread: this frame's ground body, the one prevView is relative to
    void* mvDummy;     // the rebuild's motion input when the game has none (never read: every pixel is rebuilt)
    uintptr_t mvDummyHandle;
    Managed active;                   // RenderTexture.active: the camera's target in OnPostRender (null: backbuffer)
    const MethodInfo *cbCtor, *cbClear, *execute;  // CommandBuffer() / Clear, Graphics.ExecuteCommandBuffer
    // main thread
    void* camera;  // jittered by PreCull, finished by PostRender
    float jitterX, jitterY;
    uint32_t w, h;
    unsigned index, misses;
    void *in, *out, *cmd;
    uintptr_t inHandle, outHandle, cmdHandle;
    uint32_t texW, texH;
    bool hooked;
    void* offCamera;   // main thread: the camera that never got motion vectors / depth (identity only)
    void* missCamera;  // main thread: the camera `misses` counts for
    // QualitySettings.antiAliasing (MSAA) is set to 0 while built-in TAA runs, and the game's value put back after.
    // Changed from a MonoBehaviour Update, outside rendering, as the game's own setting changes it.
    bool msaaOffWanted;  // the TAA camera was skipped for MSAA
    int savedMsaa;       // the game's value while ours (0) is in place; 0: nothing to restore
    DWORD mainThread;    // the thread the camera hooks run on
} g_bt;

static float Halton(unsigned i, unsigned base) {
    float f = 1.0f, r = 0.0f;
    for (; i; i /= base) f /= static_cast<float>(base), r += f * static_cast<float>(i % base);
    return r;
}

// PPv1 does not count: games ship it with TAA they never turn on (Life is Strange: Before the Storm Remastered), and
// its TAA, when on, replaces ours frame by frame (BuiltinTaaOn).
static bool BuiltinOnly() { return !g_found.hdrp && !g_found.urp && !g_found.ppv2; }

static void GetMatrix(const MethodInfo* getter, void* camera, float m[16]) {
    void* code = Code(getter);
    if (g_mono) reinterpret_cast<void (*)(void*, float*, const MethodInfo*)>(code)(camera, m, getter);
    else reinterpret_cast<void (*)(float*, void*, const MethodInfo*)>(code)(m, camera, getter);
}
static void GetProjection(void* camera, float m[16]) { GetMatrix(g_bt.getProjection, camera, m); }

// Unity's Matrix4x4 (column by column) as rows and columns; `gpu`: a projection as the GPU gets it on D3D when the
// camera renders into a texture (GL.GetGPUProjectionMatrix(p, true)): Y flipped, Z reversed into [0, 1]. That is the
// space Unity's depth texture holds (bottom row first), which the rebuild shader reads.
static void ToMat(const float m[16], Mat4 out, bool gpu) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[r][c] = m[c * 4 + r];
    if (!gpu) return;
    for (int c = 0; c < 4; c++) out[1][c] = -out[1][c], out[2][c] = -0.5 * out[2][c] + 0.5 * out[3][c];
}

// PPv1 / PPv2 + CameraMotionVectors (main thread), while the camera is jittered: projectionMatrix is jittered,
// nonJitteredProjectionMatrix not; depth is rendered with the jittered one.
static void PpCaptureMatrices(void* camera) {
    if (!g_ppMv.getProj) return;
    float p[16], np[16], v[16];
    GetMatrix(g_ppMv.getProj, camera, p), GetMatrix(g_ppMv.getNonJittered, camera, np), GetMatrix(g_ppMv.getView, camera, v);
    ToMat(np, g_ppMv.proj, true), ToMat(p, g_ppMv.projJittered, true), ToMat(v, g_ppMv.view, false);
    g_ppMv.captured = camera;
}

// As built-in TAA's rebuild: every pixel gets camera motion only (objects moving on their own get none). `always`: the
// path has no motion vectors of its own (URP 10-13), so the option does not decide.
static void PpFillRebuild(Frame& f, void* camera, const char* label, bool always) {
    if (!camera || camera != g_ppMv.captured || !(g_opt.cameraMotionVectors || always) ||
        (Renderer() != kRendererD3D11 && Renderer() != kRendererD3D12)) {
        if (camera != g_ppMv.captured) g_ppMv.prevCamera = nullptr;  // no matrices this frame: the next starts over
        return;
    }
    g_ppMv.captured = nullptr;
    if (g_ppMv.prevCamera != camera)  // a new camera: no motion this frame
        memcpy(g_ppMv.prevProj, g_ppMv.proj, sizeof(Mat4)), memcpy(g_ppMv.prevView, g_ppMv.view, sizeof(Mat4));
    Mat4 prevShifted;  // last frame's projection with this frame's jitter, so the jitter cancels out of the motion
    memcpy(prevShifted, g_ppMv.prevProj, sizeof(Mat4));
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++) prevShifted[r][c] += g_ppMv.projJittered[r][c] - g_ppMv.proj[r][c];
    if (FillRebuild(f.rebuild, g_ppMv.projJittered, g_ppMv.view, prevShifted, g_ppMv.prevView, 2.0f)) {
        static const char* told[2];  // main thread: once per label
        if (told[0] != label && told[1] != label) {
            (told[0] ? told[1] : told[0]) = label;
            Log("%s TAA: camera motion rebuilt from depth%s", label, always ? "" : " (CameraMotionVectors)");
        }
    }
    memcpy(g_ppMv.prevProj, g_ppMv.proj, sizeof(Mat4)), memcpy(g_ppMv.prevView, g_ppMv.view, sizeof(Mat4));
    g_ppMv.prevCamera = camera;
}

// Camera matrix getters, all three or none (install thread; PPv1 and PPv2 both call it).
static void ResolvePpMatrices() {
    void* camera = FindClass("UnityEngine", "Camera");
    if (!camera || g_ppMv.getProj) return;
    auto getter = [&](const char* name) -> const MethodInfo* {
        const MethodInfo* m = il2cpp.methodFromName(camera, name, 0);
        return m && !IsStub(m) ? m : nullptr;
    };
    g_ppMv.getProj = getter("get_projectionMatrix"), g_ppMv.getNonJittered = getter("get_nonJitteredProjectionMatrix");
    g_ppMv.getView = getter("get_worldToCameraMatrix");
    if (!g_ppMv.getProj || !g_ppMv.getNonJittered || !g_ppMv.getView) g_ppMv.getProj = g_ppMv.getNonJittered = g_ppMv.getView = nullptr;
}

static bool EnsureTextures(uint32_t w, uint32_t h) {
    if (Alive(g_bt.in) && Alive(g_bt.out) && g_bt.texW == w && g_bt.texH == h) return true;
    FreeTexture(g_bt.in, g_bt.inHandle), FreeTexture(g_bt.out, g_bt.outHandle);
    g_bt.in = NewTexture(w, h, kArgbHalf, false, g_bt.inHandle);
    g_bt.out = NewTexture(w, h, kArgbHalf, true, g_bt.outHandle);
    g_bt.texW = w, g_bt.texH = h;
    Log("built-in TAA: %ux%u textures %s", w, h, g_bt.in && g_bt.out ? "created" : "FAILED");
    return g_bt.in && g_bt.out;
}

// The command buffer is made on the main thread, the first time a frame needs it (constructors run game code).
static bool EnsureCommandBuffer() {
    if (g_bt.cmd) return true;
    void* cmd = il2cpp.objectNew(g_rt.cbClass);
    if (!cmd) return false;
    reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_bt.cbCtor))(cmd, g_bt.cbCtor);
    g_bt.cmdHandle = il2cpp.gchandleNew(cmd, false);
    g_bt.cmd = cmd;
    return true;
}

// While PPv1's own TAA runs (it jitters the camera itself), ours stays out.
static bool BuiltinTaaOn() {
    return g_bt.hooked && g_opt.forceTaa && g_opt.taa && !g_disabled &&
           (!g_pp1.lastRender || GetTickCount64() - g_pp1.lastRender > 1000);
}

// A managed string's UTF-16 characters (Mono and IL2CPP: length at 0x10, characters at 0x14), ASCII only.
static void Ascii(void* str, char* out, size_t size) {
    size_t n = 0;
    if (str) {
        int32_t length = *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(str) + 0x10);
        auto chars = reinterpret_cast<const char16_t*>(static_cast<uint8_t*>(str) + 0x14);
        for (int32_t i = 0; i < length && n + 1 < size; i++) out[n++] = chars[i] < 0x80 ? static_cast<char>(chars[i]) : '?';
    }
    out[n] = 0;
}

// Each camera rendered without Camera.main, once (main thread): what the view camera was chosen from.
static void LogCamera(void* camera) {
    static void* seen[16];
    static unsigned count;
    for (unsigned i = 0; i < count; i++)
        if (seen[i] == camera) return;
    if (count == _countof(seen)) return;
    seen[count++] = camera;
    char name[64];
    Ascii(g_bt.name.found() ? CallManaged<void*>(g_bt.name, camera) : nullptr, name, sizeof name);
    Log("built-in TAA: seen camera '%s' %dx%d, depth %.1f, clear flags %d, culling mask 0x%X, %s", name,
        CallManaged<int>(g_bt.width, camera), CallManaged<int>(g_bt.height, camera), CallManaged<float>(g_bt.depth, camera),
        CallManaged<int>(g_bt.clearFlags, camera), CallManaged<int>(g_bt.cullingMask, camera),
        CallManaged<void*>(g_bt.targetTexture, camera) ? "into a texture" : "to the screen");
}

// Without Camera.main (ATLYSS tags no camera): the screen camera that drew the most layers last frame. A game's world
// camera draws most of its layers; backgrounds, UI and overlays one or two (ATLYSS gameplay: world 9, background 1,
// UI 1; its 3D main menu: one camera with every layer, the logo overlay 1).
static bool IsViewCamera(void* camera) {
    int frame = CallManaged<int>(g_bt.frameCount);
    if (frame != g_bt.viewFrame) {
        if (g_bt.best != g_bt.view && Alive(g_bt.best)) {  // last frame's: gone after a scene change
            static unsigned logged;
            char name[64];
            Ascii(g_bt.name.found() ? CallManaged<void*>(g_bt.name, g_bt.best) : nullptr, name, sizeof name);
            if (logged++ < 32) Log("built-in TAA: no Camera.main, view camera '%s' (the screen camera drawing the most layers)", name);
        }
        g_bt.view = g_bt.best, g_bt.best = nullptr, g_bt.bestLayers = 0, g_bt.viewFrame = frame;
    }
    LogCamera(camera);
    if (!CallManaged<void*>(g_bt.targetTexture, camera)) {
        int layers = 0;
        for (auto mask = static_cast<uint32_t>(CallManaged<int>(g_bt.cullingMask, camera)); mask; mask &= mask - 1) layers++;
        if (layers > g_bt.bestLayers) g_bt.best = camera, g_bt.bestLayers = layers;
    }
    return camera == g_bt.view;
}

// Whether this is the camera built-in TAA jitters: Camera.main, or without one the view camera (IsViewCamera); why not
// logged once per reason (main thread).
static bool BuiltinTaaCamera(void* camera) {
    static const char* logged[4];
    auto skip = [](const char* why) {
        for (const char*& l : logged) {
            if (l == why) return false;
            if (!l) return l = why, Log("built-in TAA: %s", why), false;
        }
        return false;
    };
    void* main = CallManaged<void*>(g_bt.main);
    if (main ? camera != main : !IsViewCamera(camera)) return false;
    // A menu camera without motion vectors no longer turns it off for the gameplay one (Outer Wilds).
    // shortcut: by address, so a later camera at a dead one's address stays off too; rare enough (Mono, IL2CPP don't move objects)
    if (camera == g_bt.offCamera) return false;
    if (CallManaged<void*>(g_bt.targetTexture, camera)) return skip("its camera renders into a texture, not to the screen");
    if (CallManaged<bool>(g_bt.allowMsaa, camera) && CallManaged<int>(g_bt.msaa) > 1) {
        g_bt.mainThread = GetCurrentThreadId();
        if (g_bt.setMsaa.found()) return g_bt.msaaOffWanted = true, false;
        return skip("its camera has MSAA on (QualitySettings.antiAliasing > 1)");
    }
    return true;
}

static void PreFireOnPreCull(void* camera, void*, void*, void*) {
    if (BuiltinTaaOn() && camera && BuiltinTaaCamera(camera)) {
        uint32_t w = static_cast<uint32_t>(CallManaged<int>(g_bt.width, camera));
        uint32_t h = static_cast<uint32_t>(CallManaged<int>(g_bt.height, camera));
        if (w && h) {
            // A frame whose PostRender never came left our jittered matrix in place: jittering it again would drift.
            // The camera may be gone since (a scene change).
            if (Alive(g_bt.camera)) CallManaged<void>(g_bt.reset, g_bt.camera);
            g_bt.camera = nullptr;
            CallManaged<void>(g_bt.setDepthMode, camera, CallManaged<int>(g_bt.getDepthMode, camera) | 1 | 4);  // Depth | MotionVectors
            float p[16];
            GetProjection(camera, p);
            CallManaged<void>(g_bt.setNonJittered, camera, p);
            if (g_bt.getView) {  // for a motion rebuild: the frame as rendered, before our jitter
                float v[16];
                GetMatrix(g_bt.getView, camera, v);
                ToMat(p, g_bt.camProj, true), ToMat(v, g_bt.camView, false);
                g_bt.body = nullptr;
                void* controller = g_opt.groundBodyMotion && GroundBodyAvailable() ? CallManaged<void*>(g_bt.getPlayerController) : nullptr;
                void* body = Alive(controller) ? CallManaged<void*>(g_bt.getGroundBody, controller) : nullptr;
                // _lastGroundBody is only set on leaving the ground: standing still from the start it is null
                if (!Alive(body) && Alive(controller)) body = CallManaged<void*>(g_bt.getLastGroundBody, controller);
                void* transform = Alive(body) ? CallManaged<void*>(g_bt.getTransform, body) : nullptr;
                if (Alive(transform)) {
                    float b[16];
                    Mat4 bodyToWorld;
                    GetMatrix(g_bt.getLocalToWorld, transform, b);
                    ToMat(b, bodyToWorld, false);
                    MatMul(g_bt.camView, bodyToWorld, g_bt.camView);  // body space -> camera space
                    g_bt.body = body;
                }
            }
            unsigned i = ++g_bt.index % 16 + 1;
            float jx = Halton(i, 2) - 0.5f, jy = Halton(i, 3) - 0.5f;  // pixels
            if (CallManaged<bool>(g_bt.orthographic, camera))
                p[12] -= 2.0f * jx / static_cast<float>(w), p[13] -= 2.0f * jy / static_cast<float>(h);  // m03, m13
            else
                p[8] += 2.0f * jx / static_cast<float>(w), p[9] += 2.0f * jy / static_cast<float>(h);  // m02, m12
            CallManaged<void>(g_bt.setProjection, camera, p);
            if (g_bt.getView) ToMat(p, g_bt.camProjJittered, true);
            if (g_opt.jitterTransparents) JitterTransparents(camera);
            g_bt.camera = camera, g_bt.jitterX = jx, g_bt.jitterY = jy, g_bt.w = w, g_bt.h = h;
        }
    }
}

static void PreFireOnPostRender(void* camera, void*, void*, void*) {
    if (!camera || camera != g_bt.camera) return;
    g_bt.camera = nullptr;
    CallManaged<void>(g_bt.reset, camera);  // its own projection again (PPv2 does the same)
    if (!BuiltinTaaOn() || !EnsureCommandBuffer() || !EnsureTextures(g_bt.w, g_bt.h)) return;
    EnsureGlobalIds();
    uint32_t w = 0, h = 0, ow = 0, oh = 0, mw = 0, mh = 0, dw = 0, dh = 0;
    bool unused = false;
    void* color = Pp1Input(g_bt.in, w, h, unused);
    void* output = Pp1Input(g_bt.out, ow, oh, unused);
    void* mv = Pp1Input(GlobalTexture(g_pp.mvId), mw, mh, unused);
    void* depth = Pp1Input(GlobalTexture(g_pp.depthId), dw, dh, unused, true);
    // A game whose cameras never get Unity's motion vectors (Outer Wilds, Unity 2019.4: the global stays on a destroyed
    // texture) gets camera motion rebuilt from depth (mvfix.cpp, as URP's CameraMotionVectors): objects moving on
    // their own get none. D3D11 / D3D12.
    bool rebuild = !mv && depth && g_bt.getView && (Renderer() == kRendererD3D11 || Renderer() == kRendererD3D12);
    if (rebuild && !Alive(g_bt.mvDummy)) {
        FreeTexture(g_bt.mvDummy, g_bt.mvDummyHandle);
        g_bt.mvDummy = NewTexture(16, 16, kRgHalf, false, g_bt.mvDummyHandle);
    }
    if (rebuild && g_bt.mvDummy) mv = TextureRef(g_bt.mvDummy), mw = w, mh = h;
    bool ok = color && output && mv && depth && mw >= w && mh >= h && dw >= w && dh >= h;
    static bool logged;  // main thread
    if (!logged && (logged = true))
        Log("built-in TAA %ux%u: motion vectors %s (%ux%u), depth %s (%ux%u)", w, h, mv ? "found" : "MISSING", mw, mh,
            depth ? "found" : "MISSING", dw, dh);
    if (!ok) {
        // The first frame after requesting them has none yet; a camera that never gets them stops being jittered.
        if (camera != g_bt.missCamera) g_bt.missCamera = camera, g_bt.misses = 0;
        if (++g_bt.misses == 60) {
            char name[64];
            Ascii(g_bt.name.found() ? CallManaged<void*>(g_bt.name, camera) : nullptr, name, sizeof name);
            g_bt.offCamera = camera;
            Log("built-in TAA off for camera '%s': no motion vectors / depth for 60 frames (depthTextureMode %d)", name,
                CallManaged<int>(g_bt.getDepthMode, camera));
        }
        return;
    }
    g_bt.misses = 0;
    bool hdr = CallManaged<bool>(g_bt.allowHdr, camera);
    unsigned slot = g_frameIndex++ % 16;
    Frame& f = g_frames[slot];
    f = {color, depth, mv, nullptr, output};
    f.key = camera;
    SetCamera(f, camera);
    f.source = "Built-in TAA (Force TAA)";
    f.init = {w, h, w, h, QualityFor(w, w), {}, 0x2 | 0x8 | (hdr ? 0x1u | kAutoExposure : 0u), 0};
    // As PPv1: the image is shifted by -offset (pixels), NGX gets -offset.
    f.exec = {0, 0.0f, -static_cast<float>(w), -static_cast<float>(h), -g_bt.jitterX, -g_bt.jitterY, 1.0f, 0, 0, w, h,
              0, 0, 0};
    if (g_bt.prevCamera != camera || g_bt.prevBody != g_bt.body)  // a new camera or ground body: no motion this frame
        memcpy(g_bt.prevProj, g_bt.camProj, sizeof(Mat4)), memcpy(g_bt.prevView, g_bt.camView, sizeof(Mat4));
    // Depth was rendered jittered: positions come back through the jittered projection, and last frame's projection
    // gets this frame's jitter too, so it cancels out of the motion (else a still camera got the jitter as motion).
    Mat4 prevShifted;
    memcpy(prevShifted, g_bt.prevProj, sizeof(Mat4));
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++) prevShifted[r][c] += g_bt.camProjJittered[r][c] - g_bt.camProj[r][c];
    if (rebuild && FillRebuild(f.rebuild, g_bt.camProjJittered, g_bt.camView, prevShifted, g_bt.prevView, 2.0f)) {
        static bool told, toldBody;  // main thread
        if (!told && (told = true)) Log("built-in TAA: no motion vectors from Unity, camera motion rebuilt from depth");
        if (g_bt.body && !toldBody && (toldBody = true)) Log("built-in TAA: rebuilt motion relative to the player's ground body (GroundBodyMotion)");
    }
    memcpy(g_bt.prevProj, g_bt.camProj, sizeof(Mat4)), memcpy(g_bt.prevView, g_bt.camView, sizeof(Mat4)), g_bt.prevCamera = camera;
    g_bt.prevBody = g_bt.body;
    void* cmd = g_bt.cmd;
    // The camera's target as it is now: an intermediate texture (image effects) or the backbuffer.
    void* active = CallManaged<void*>(g_bt.active);
    Rti target = RtiOf(kCameraTarget, active), in = RtiOf(0, g_bt.in);
    reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_bt.cbClear))(cmd, g_bt.cbClear);
    // From the backbuffer, Unity's blit keeps its rows as they are, top first, where a texture of Unity's (depth, motion
    // vectors) holds the image bottom first; the blit back to the backbuffer turns it over. So the copy in is flipped,
    // through the output texture (NGX overwrites it), as a blit from the backbuffer ignores scale and offset: colour then
    // lines up with depth and motion vectors (ATLYSS: the menu and character screen cameras draw to the screen, the
    // gameplay camera into a texture).
    if (active) Blit(cmd, target, in);
    else Blit(cmd, target, RtiOf(0, g_bt.out)), BlitTextureFlipped(cmd, g_bt.out, in);
    if (f.rebuild.on) IssueRebuildEvent(cmd, &f);  // f's depth / motion vectors become ours, rebuilt
    IssueNgxEvent(cmd, &f);
    target = RtiOf(kCameraTarget, active);
    BlitTexture(cmd, g_bt.out, target);
    reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_bt.execute))(cmd, g_bt.execute);
}

// From runtime_invoke on every managed invoke: applies or undoes the MSAA change from an Update message.
void BuiltinTaaOnMainThread(const MethodInfo* invoked) {
    if (!g_bt.msaaOffWanted && !g_bt.savedMsaa) return;
    if (GetCurrentThreadId() != g_bt.mainThread) return;
    const char* n = InvokedMethodName(invoked);
    if (!n || strcmp(n, "Update")) return;
    bool on = BuiltinTaaOn();
    if (g_bt.msaaOffWanted && on) {
        int msaa = CallManaged<int>(g_bt.msaa);
        if (msaa > 1) {
            if (!g_bt.savedMsaa) Log("built-in TAA: MSAA off while it runs (QualitySettings.antiAliasing %d -> 0)", msaa);
            g_bt.savedMsaa = msaa;  // the game's latest value, when it sets its own again
            CallManaged<void>(g_bt.setMsaa, 0);
        }
    } else if (g_bt.savedMsaa && !on && CallManaged<int>(g_bt.msaa) == 0) {
        Log("built-in TAA: off, MSAA back (QualitySettings.antiAliasing %d)", g_bt.savedMsaa);
        CallManaged<void>(g_bt.setMsaa, g_bt.savedMsaa);
        g_bt.savedMsaa = 0;
    } else if (g_bt.savedMsaa && !on) {
        g_bt.savedMsaa = 0;  // the game changed it meanwhile: its value stays
    }
    g_bt.msaaOffWanted = false;
}

static void InstallScatterer();

void InstallBuiltinTaa() {
    if (!BuiltinOnly()) return;  // HDRP / URP / PPv2 have their own TAA paths
    void* camera = FindClass("UnityEngine", "Camera");
    auto cam = [&](const char* name, int params) {
        const MethodInfo* m = camera ? il2cpp.methodFromName(camera, name, params) : nullptr;
        return Managed{m && !IsStub(m) ? m : nullptr, nullptr};
    };
    g_bt.main = cam("get_main", 0), g_bt.width = cam("get_pixelWidth", 0), g_bt.height = cam("get_pixelHeight", 0);
    g_bt.getDepthMode = cam("get_depthTextureMode", 0), g_bt.setDepthMode = cam("set_depthTextureMode", 1);
    g_bt.setProjection = cam("set_projectionMatrix", 1), g_bt.setNonJittered = cam("set_nonJitteredProjectionMatrix", 1);
    g_bt.reset = cam("ResetProjectionMatrix", 0), g_bt.targetTexture = cam("get_targetTexture", 0);
    g_bt.allowHdr = cam("get_allowHDR", 0), g_bt.allowMsaa = cam("get_allowMSAA", 0);
    g_bt.orthographic = cam("get_orthographic", 0);
    g_bt.getProjection = cam("get_projectionMatrix", 0).method;
    g_bt.getView = cam("get_worldToCameraMatrix", 0).method;
    g_bt.getPlayerController = FindManaged("", "Locator", "GetPlayerController", 0, nullptr);  // Outer Wilds only
    g_bt.getGroundBody = FindManaged("", "PlayerCharacterController", "GetGroundBody", 0, nullptr);
    g_bt.getLastGroundBody = FindManaged("", "PlayerCharacterController", "GetLastGroundBody", 0, nullptr);
    if (!g_bt.getGroundBody.found()) g_bt.getLastGroundBody = {};
    g_bt.getTransform = FindManaged("UnityEngine", "Component", "get_transform", 0, "UnityEngine.Component::get_transform");
    void* transformClass = FindClass("UnityEngine", "Transform");
    g_bt.getLocalToWorld = transformClass ? il2cpp.methodFromName(transformClass, "get_localToWorldMatrix", 0) : nullptr;
    if (!g_bt.getPlayerController.found() || !g_bt.getTransform.found() || !g_bt.getLocalToWorld) g_bt.getLastGroundBody = {};
    g_bt.depth = cam("get_depth", 0), g_bt.clearFlags = cam("get_clearFlags", 0), g_bt.cullingMask = cam("get_cullingMask", 0);
    g_bt.frameCount = FindManaged("UnityEngine", "Time", "get_frameCount", 0, "UnityEngine.Time::get_frameCount");
    if (void* object = FindClass("UnityEngine", "Object")) {
        const MethodInfo* name = il2cpp.methodFromName(object, "get_name", 0);
        g_bt.name = {name && !IsStub(name) ? name : nullptr, nullptr};
    }
    void* quality = FindClass("UnityEngine", "QualitySettings");
    const MethodInfo* aa = quality ? il2cpp.methodFromName(quality, "get_antiAliasing", 0) : nullptr;
    g_bt.msaa = {aa && !IsStub(aa) ? aa : nullptr, nullptr};
    const MethodInfo* setAa = quality ? il2cpp.methodFromName(quality, "set_antiAliasing", 1) : nullptr;
    g_bt.setMsaa = {setAa && !IsStub(setAa) ? setAa : nullptr, nullptr};
    const MethodInfo* preCull = camera ? il2cpp.methodFromName(camera, "FireOnPreCull", 1) : nullptr;
    const MethodInfo* postRender = camera ? il2cpp.methodFromName(camera, "FireOnPostRender", 1) : nullptr;

    bool rtApi = ResolveRtApi();
    const MethodInfo* active = g_rt.rtClass ? il2cpp.methodFromName(g_rt.rtClass, "get_active", 0) : nullptr;
    g_bt.active = {active && !IsStub(active) ? active : nullptr, nullptr};
    g_bt.cbCtor = MethodWithParams(g_rt.cbClass, ".ctor", {});
    g_bt.cbClear = MethodWithParams(g_rt.cbClass, "Clear", {});
    g_bt.execute = MethodWithParams(FindClass("UnityEngine", "Graphics"), "ExecuteCommandBuffer", {g_rt.cbClass});

    struct Need { const char* name; bool found; } needs[] = {
        {"Camera.main", g_bt.main.found()},
        {"Camera.cullingMask, Time.frameCount (a view camera without Camera.main)", g_bt.cullingMask.found() && g_bt.frameCount.found()},
        {"Camera.pixelWidth/Height", g_bt.width.found() && g_bt.height.found()},
        {"Camera.depthTextureMode", g_bt.getDepthMode.found() && g_bt.setDepthMode.found()},
        {"Camera.projectionMatrix", g_bt.getProjection && g_bt.setProjection.found() && g_bt.setNonJittered.found() && g_bt.reset.found()},
        {"Camera.targetTexture/allowHDR/allowMSAA/orthographic", g_bt.targetTexture.found() && g_bt.allowHdr.found() &&
                                                                 g_bt.allowMsaa.found() && g_bt.orthographic.found()},
        {"QualitySettings.antiAliasing", g_bt.msaa.found()},
        {"Camera.FireOnPreCull/FireOnPostRender", preCull && postRender && !IsStub(preCull) && !IsStub(postRender)},
        {"textures of ours (see above)", rtApi},
        {"CommandBuffer.Blit(Texture, RenderTargetIdentifier)", g_rt.blitTexture != nullptr},  // no engine-binding fallback
        {"RenderTexture.active", g_bt.active.found()},
        {"CommandBuffer() / Clear", g_bt.cbCtor && g_bt.cbClear},
        {"Graphics.ExecuteCommandBuffer", g_bt.execute != nullptr},
        {"global textures", ResolveGlobalTextureApi() && HasGlobalTexture()},
        {"RenderTexture getters", FindClass("UnityEngine", "RenderTexture") && il2cpp.methodFromName(g_rt.rtClass, "get_width", 0)},
    };
    for (const Need& n : needs)
        if (!n.found) return Log("built-in TAA unavailable: %s missing (stripped?)", n.name);
    // PPv1's RenderTexture size getters, which Pp1Input reads
    if (!g_pp1.width) {
        auto getter = [&](const char* name) { return il2cpp.methodFromName(g_rt.rtClass, name, 0); };
        g_pp1.width = getter("get_width"), g_pp1.height = getter("get_height"), g_pp1.format = getter("get_format");
        if (!g_pp1.width || !g_pp1.height || !g_pp1.format) return Log("built-in TAA unavailable: RenderTexture getters missing");
    }
    g_bt.hooked = PreHook(preCull, &PreFireOnPreCull, &g_bt.origPreCull) &&
                  PreHook(postRender, &PreFireOnPostRender, &g_bt.origPostRender);
    Log("built-in TAA (%s): %s", g_found.ppv1 ? "alongside PPv1, while its TAA is off" : "no post-processing stack",
        g_bt.hooked ? "available (ForceTaa)" : "hooks failed");
    if (g_bt.hooked) InstallScatterer();
}

bool BuiltinTaaHooked() { return g_bt.hooked; }
bool GroundBodyAvailable() { return g_bt.getLastGroundBody.found(); }

// --- Kerbal Space Program's Scatterer mod: its own TAA and SMAA off while built-in Force TAA runs ---
// Scatterer ships a TAA of its own (PPv2's, jittering the same camera) and SMAA. Under ours the image jitters (the
// upscaler is told only our offset), blurs (two temporal resolves), and Scatterer's motion-vector shader keeps old
// vectors in the sky. Scatterer.Init sets both up from its MainSettingsReadWrite in every scene: they are turned off
// in memory just before it. On each scene change Scatterer writes its settings file when those values differ from the
// file (saveMainSettingsIfChanged); just before that the file's values go back, so the file stays as the user left it.
// Main thread.
static struct {
    size_t settings, taa, smaa;  // Scatterer.mainSettings; MainSettingsReadWrite's two bools
    void *origInit, *origSave;   // PreHook trampolines
    uint8_t* object;             // the settings object changed for this scene
    bool taaWas, smaaWas;        // its values before
    bool found, hooked, active;
    bool handled;                // an Init ran while Force TAA ran (both off from then on)
} g_scatterer;

static void PreScattererInit(void* self, void*, void*, void*) {
    if (!self || !BuiltinTaaOn()) return;
    g_scatterer.handled = true;
    uint8_t* s = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(self) + g_scatterer.settings);
    if (!s || (!s[g_scatterer.taa] && !s[g_scatterer.smaa])) return;
    if (s != g_scatterer.object || !g_scatterer.active)
        g_scatterer.taaWas = s[g_scatterer.taa] != 0, g_scatterer.smaaWas = s[g_scatterer.smaa] != 0;
    Log("Scatterer: its TAA (%s) and SMAA (%s) off for this scene, Force TAA runs (its settings file unchanged)",
        s[g_scatterer.taa] ? "was on" : "off", s[g_scatterer.smaa] ? "was on" : "off");
    s[g_scatterer.taa] = s[g_scatterer.smaa] = 0;
    g_scatterer.object = s, g_scatterer.active = true;
}

// The values the file had, unless Scatterer's own menu turned one on meanwhile (the user's choice then stands).
static void PreScattererSave(void* self, void*, void*, void*) {
    uint8_t* s = static_cast<uint8_t*>(self);
    if (!g_scatterer.active || s != g_scatterer.object) return;
    if (!s[g_scatterer.taa]) s[g_scatterer.taa] = g_scatterer.taaWas;
    if (!s[g_scatterer.smaa]) s[g_scatterer.smaa] = g_scatterer.smaaWas;
    g_scatterer.active = false;
}

static void InstallScatterer() {
    void* scatterer = FindClass("Scatterer", "Scatterer");
    void* settings = FindClass("Scatterer", "MainSettingsReadWrite");
    if (!scatterer || !settings) return;
    g_scatterer.found = true;
    bool ok = true;
    g_scatterer.settings = FieldOffset(scatterer, "mainSettings", false, ok);
    g_scatterer.taa = FieldOffset(settings, "useTemporalAntiAliasing", false, ok);
    g_scatterer.smaa = FieldOffset(settings, "useSubpixelMorphologicalAntialiasing", false, ok);
    const MethodInfo* init = il2cpp.methodFromName(scatterer, "Init", 0);
    const MethodInfo* save = il2cpp.methodFromName(settings, "saveMainSettingsIfChanged", 0);
    // Both or neither: without the save hook Scatterer would write its file.
    g_scatterer.hooked = ok && init && save && PreHook(save, &PreScattererSave, &g_scatterer.origSave) &&
                         PreHook(init, &PreScattererInit, &g_scatterer.origInit);
    Log("Scatterer found: %s", g_scatterer.hooked ? "its TAA and SMAA go off while Force TAA runs"
                                                  : "its settings API changed, turn its TAA and SMAA off in its menu");
}

// The menu's line on Scatterer; null without it.
const char* ScattererNote() {
    if (!g_scatterer.found) return nullptr;
    if (!g_scatterer.hooked) return "Scatterer: turn its TAA and SMAA off in its menu (the bridge could not)";
    if (!g_opt.forceTaa) return "Scatterer: its TAA and SMAA as set in its menu (Force TAA is off)";
    return g_scatterer.handled ? "Scatterer: its TAA and SMAA are off while Force TAA runs (its settings file unchanged)"
                               : "Scatterer: its TAA and SMAA go off from the next scene while Force TAA runs";
}

bool Ppv2Hooked() { return g_pp.orig != nullptr; }
bool Ppv1Hooked() { return g_pp1.orig != nullptr; }
bool Ppv1RebuildAvailable() { return g_pp1.orig && g_pp1.origSetProjection && g_ppMv.getProj; }
bool Ppv2RebuildAvailable() { return g_pp.orig && g_ppMv.getProj; }
bool Ppv1Forceable() { return g_pp1.origActive != nullptr; }
bool ForceTaaAvailable() { return g_ppForce.orig != nullptr; }

// --- URP 10-13 Force TAA (Neon White, URP 10): no TAA, jitter or motion vectors of URP's own ---
// The bridge's own TAA as on the built-in pipeline. InitializeCameraData reads camera.projectionMatrix into the camera
// data, so the main camera is jittered right before it and given back at EndCameraRendering (FOV changes by the game
// keep working); after it, the camera data asks for a depth texture and the game's own AA (FXAA / SMAA) is off. Before
// URP's post-processing (PostProcessPass.Execute), its source and the depth texture are blitted into textures of ours,
// camera motion is rebuilt from depth (objects moving on their own get none), NGX runs, and its result is blitted back,
// so bloom and grading follow as before. Cameras with post-processing only (the hook point); D3D11 / D3D12 (the rebuild).
static struct {
    void (*origInit)(void* camera, uint8_t* additional, bool resolve, uint8_t* cd, const MethodInfo* method);
    void (*origExecute)(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method);
    void* origEnd;  // PreHook trampoline
    size_t cdPost, cdDepth, cdAa, cdHdr, cdProj, rdCamera, addPost, source, srcId, srcRtid, ppDesc, descW, descH;
    bool srcIsRti;  // PostProcessPass.m_Source is a RenderTargetIdentifier, not a RenderTargetHandle
    size_t cdRenderer, rdCd;  // CameraData.renderer; RenderingData.cameraData
    size_t cdMsaa;               // CameraData.cameraTargetDescriptor.msaaSamples
    uint8_t* additional;  // main thread: the view camera's UniversalAdditionalCameraData, for the pass log
    const MethodInfo *execute, *rtiFromId;
    Managed main, setProj, setNonJittered, reset, pixelW, pixelH, ortho;
    Managed target, mask, name, frameCount, nearClip, farClip, fov, type;  // choosing (and logging) the view camera
    void *view, *best;  // main thread: the camera reaching the screen (last frame's pick), this frame's candidate
    int bestScore, viewFrame;
    int depthId;
    bool hooked;
    // main thread
    void* camera;  // jittered by InitializeCameraData, given back at EndCameraRendering
    float jx, jy;  // pixels at the camera's own size (jw x jh)
    uint32_t jw, jh;
    unsigned index;
    bool hdr;
    void *in, *out, *depth, *mvDummy, *cmd;
    uintptr_t inHandle, outHandle, depthHandle, mvHandle, cmdHandle;
    uint32_t texW, texH;
} g_u10;

static int CameraTypeU10(void* camera) { return CallManaged<int>(g_u10.type, camera); }  // Game = 1

static Rti RtiOfId(int nameId) {
    Rti r{};
    reinterpret_cast<void (*)(Rti*, int, const MethodInfo*)>(Code(g_u10.rtiFromId))(&r, nameId, g_u10.rtiFromId);
    return r;
}

static void U10GiveBack() {  // the camera's own projection again
    if (Alive(g_u10.camera)) CallManaged<void>(g_u10.reset, g_u10.camera);
    g_u10.camera = nullptr;
}

static void PreU10End(void*, void* camera, void*, void*) {
    if (camera && camera == g_u10.camera) U10GiveBack();
}

// Each game camera URP sets up, once (main thread): what the view camera was chosen from.
static void U10LogCamera(void* camera, uint8_t* additional, void* main) {
    static void* seen[16];
    static unsigned count;
    for (unsigned i = 0; i < count; i++)
        if (seen[i] == camera) return;
    if (count == _countof(seen)) return;
    seen[count++] = camera;
    char name[64];
    Ascii(CallManaged<void*>(g_u10.name, camera), name, sizeof name);
    int layers = 0;
    for (auto mask = static_cast<uint32_t>(CallManaged<int>(g_u10.mask, camera)); mask; mask &= mask - 1) layers++;
    Log("URP 10-13 TAA: camera '%s'%s, %s, %d layers, near %.2f far %.1f fov %.1f%s, post-processing %d", name,
        camera == main ? " (MainCamera)" : "", CallManaged<void*>(g_u10.target, camera) ? "into a texture" : "to the screen",
        layers, CallManaged<float>(g_u10.nearClip, camera), CallManaged<float>(g_u10.farClip, camera),
        CallManaged<float>(g_u10.fov, camera), CallManaged<bool>(g_u10.ortho, camera) ? " orthographic" : "",
        additional ? additional[g_u10.addPost] : -1);
}

// The camera whose image reaches the screen: of the cameras drawing to it, the one that drew the most layers last
// frame, MainCamera breaking a tie. The tag alone picked an off-screen camera in COCOON (near 80, far 125, FOV 20).
static bool U10IsView(void* camera, uint8_t* additional, void* main) {
    int frame = CallManaged<int>(g_u10.frameCount);
    if (frame != g_u10.viewFrame) {
        if (g_u10.best && g_u10.best != g_u10.view) {
            static unsigned logged;  // main thread
            char name[64];
            Ascii(CallManaged<void*>(g_u10.name, g_u10.best), name, sizeof name);
            if (logged++ < 16) Log("URP 10-13 TAA: view camera '%s' (draws to the screen, most layers)", name);
        }
        g_u10.view = g_u10.best, g_u10.best = nullptr, g_u10.bestScore = -1, g_u10.viewFrame = frame;
    }
    if (!CallManaged<void*>(g_u10.target, camera)) {
        // Layers first; on a tie the camera with post-processing of its own (turning it on for another risks grading
        // twice: POSTAL's MainCamera 'WorldCamera' had none, its 'Camera' had), then MainCamera.
        int score = 0;
        for (auto mask = static_cast<uint32_t>(CallManaged<int>(g_u10.mask, camera)); mask; mask &= mask - 1) score += 4;
        if (additional && additional[g_u10.addPost]) score += 2;
        if (camera == main) score++;
        if (score > g_u10.bestScore) g_u10.best = camera, g_u10.bestScore = score;
    }
    return g_u10.view ? camera == g_u10.view : false;  // the first frame only looks
}

// Whether the camera's renderer has a post-processing pass to run NGX in: URP 10's ForwardRenderer.m_PostProcessPass,
// or URP 12's UniversalRenderer.m_PostProcessPasses (a struct) .m_PostProcessPass. Looked up on the renderer's own
// class (main thread; one renderer class per game in practice, re-resolved if it changes).
static bool U10RendererHasPost(uint8_t* renderer) {
    static void* klass;
    static size_t direct = kNoField, passes = kNoField, inner = kNoField;
    if (!renderer) return false;
    if (ObjectClass(renderer) != klass) {
        klass = ObjectClass(renderer);
        direct = OptionalOffset(klass, "m_PostProcessPass", false);
        passes = OptionalOffset(klass, "m_PostProcessPasses", false);
        void* passesClass = passes != kNoField ? FieldClass(klass, "m_PostProcessPasses") : nullptr;
        inner = passesClass ? OptionalOffset(passesClass, "m_PostProcessPass", true) : kNoField;
    }
    if (direct != kNoField) return *reinterpret_cast<void**>(renderer + direct) != nullptr;
    if (passes != kNoField && inner != kNoField) return *reinterpret_cast<void**>(renderer + passes + inner) != nullptr;
    return false;
}

// What the view camera draws, once: its stacked cameras and its renderer's passes in order (COCOON: our write never
// reached the screen; something later replaces the image). Main thread, at the PostProcessPass hook.
static void U10LogPasses(uint8_t* cd, uint8_t* additional) {
    static bool done;
    if (done || !cd) return;
    done = true;
    auto list = [](uint8_t* object, const char* field, void (*each)(uint8_t*)) -> bool {  // a List<T>'s items
        size_t off = object ? OptionalOffset(ObjectClass(object), field, false) : kNoField;
        auto* l = off != kNoField ? *reinterpret_cast<uint8_t**>(object + off) : nullptr;
        size_t items = l ? OptionalOffset(ObjectClass(l), "_items", false) : kNoField;
        size_t size = l ? OptionalOffset(ObjectClass(l), "_size", false) : kNoField;
        if (items == kNoField || size == kNoField) return false;
        auto* array = *reinterpret_cast<uint8_t**>(l + items);
        int n = *reinterpret_cast<int*>(l + size);
        for (int i = 0; array && i < n && i < 64; i++)
            if (auto* item = reinterpret_cast<uint8_t**>(array + 0x20)[i]) each(item);  // managed array data at +0x20
        return true;
    };
    static char line[2048];
    line[0] = 0;
    bool stack = list(additional, "m_Cameras", [](uint8_t* camera) {
        char name[64];
        Ascii(CallManaged<void*>(g_u10.name, camera), name, sizeof name);
        strcat_s(line, *line ? ", " : ""), strcat_s(line, name);
    });
    Log("URP 10-13 TAA: view camera's stack: %s", !stack ? "?" : *line ? line : "none");
    line[0] = 0;
    auto* renderer = *reinterpret_cast<uint8_t**>(cd + g_u10.cdRenderer);
    static size_t eventOff;
    eventOff = kNoField;
    bool passes = list(renderer, "m_ActiveRenderPassQueue", [](uint8_t* pass) {
        if (eventOff == kNoField) eventOff = OptionalOffset(ObjectClass(pass), "<renderPassEvent>k__BackingField", false);
        char item[96];
        sprintf_s(item, "%s%s(%d)", *line ? ", " : "", il2cpp.classGetName(ObjectClass(pass)),
                  eventOff != kNoField ? *reinterpret_cast<int*>(pass + eventOff) : -1);
        strcat_s(line, item);
    });
    Log("URP 10-13 TAA: view camera's renderer %s, passes: %s", renderer ? il2cpp.classGetName(ObjectClass(renderer)) : "?",
        !passes ? "?" : *line ? line : "none");
}

static void HookedU10Init(void* camera, uint8_t* additional, bool resolve, uint8_t* cd, const MethodInfo* method) {
    if (g_u10.camera) U10GiveBack();  // an EndCameraRendering that never came
    bool want = camera && additional && g_opt.forceTaa && g_opt.taa && !g_disabled &&
                (Renderer() == kRendererD3D11 || Renderer() == kRendererD3D12) && CameraTypeU10(camera) == 1 /* Game */;
    // Why the view camera is left alone, once each: the log is all a remote report has
    auto skip = [&](int why, const char* text) {
        static bool told[3];  // main thread
        if (!told[why] && (told[why] = true)) Log("URP 10-13 TAA: %s", text);
        want = false;
    };
    if (want) {
        void* main = CallManaged<void*>(g_u10.main);
        U10LogCamera(camera, additional, main);
        want = U10IsView(camera, additional, main);
    }
    // The rebuild reconstructs positions through a perspective projection: an orthographic camera (2D games) is left alone
    if (want && CallManaged<bool>(g_u10.ortho, camera)) skip(1, "the view camera is orthographic (2D), not supported");
    float p[16] = {};
    if (want) {
        g_u10.jw = static_cast<uint32_t>(CallManaged<int>(g_u10.pixelW, camera));
        g_u10.jh = static_cast<uint32_t>(CallManaged<int>(g_u10.pixelH, camera));
        want = g_u10.jw && g_u10.jh;
    }
    if (want) {
        GetMatrix(g_ppMv.getProj, camera, p);
        CallManaged<void>(g_u10.setNonJittered, camera, p);
        unsigned i = ++g_u10.index % 16 + 1;
        g_u10.jx = Halton(i, 2) - 0.5f, g_u10.jy = Halton(i, 3) - 0.5f;
        float jittered[16];
        memcpy(jittered, p, sizeof p);
        jittered[8] += 2.0f * g_u10.jx / static_cast<float>(g_u10.jw);  // m02, m12
        jittered[9] += 2.0f * g_u10.jy / static_cast<float>(g_u10.jh);
        CallManaged<void>(g_u10.setProj, camera, jittered);
        PpCaptureMatrices(camera);  // jittered and not, and the view: the rebuild's
        g_u10.camera = camera, g_u10.additional = additional;
    }
    g_u10.origInit(camera, additional, resolve, cd, method);
    if (!want || !cd) return;
    if (!cd[g_u10.cdPost]) {
        // No post-processing on the camera (COCOON): PostProcessPass, where NGX runs, would never execute. Turned on
        // when the renderer has the pass; with no effects of the game's own in its volumes it changes little.
        bool pass = U10RendererHasPost(*reinterpret_cast<uint8_t**>(cd + g_u10.cdRenderer));
        static bool told;  // main thread
        if (!told && (told = true))
            Log("URP 10-13 TAA: the main camera has no post-processing; %s", pass ? "turned on for it, NGX runs in its pass"
                                                                               : "its renderer has no post-processing pass, not supported");
        if (!pass) {
            memcpy(cd + g_u10.cdProj, p, sizeof p);  // the camera data took the jittered one
            return U10GiveBack();
        }
        cd[g_u10.cdPost] = 1;
    }
    cd[g_u10.cdDepth] = 1;                         // _CameraDepthTexture, for the rebuild
    // TAA with MSAA still on: the edges were already smoothed and NGX added little (COCOON?). One sample, as Force TAA
    // does elsewhere; the camera target is sized from this descriptor in the renderer's Setup, after this call.
    int* msaa = reinterpret_cast<int*>(cd + g_u10.cdMsaa);
    static bool toldMsaa;  // main thread
    if (!toldMsaa && (toldMsaa = true)) Log("URP 10-13 TAA: view camera MSAA %dx%s", *msaa, *msaa > 1 ? ", turned off (TAA instead)" : "");
    if (*msaa > 1) *msaa = 1;
    *reinterpret_cast<int*>(cd + g_u10.cdAa) = 0;  // AntialiasingMode.None: NGX instead
    g_u10.hdr = cd[g_u10.cdHdr];
}

static bool U10Textures(uint32_t w, uint32_t h) {
    if (Alive(g_u10.in) && Alive(g_u10.out) && Alive(g_u10.depth) && Alive(g_u10.mvDummy) && g_u10.texW == w && g_u10.texH == h)
        return true;
    FreeTexture(g_u10.in, g_u10.inHandle), FreeTexture(g_u10.out, g_u10.outHandle);
    FreeTexture(g_u10.depth, g_u10.depthHandle), FreeTexture(g_u10.mvDummy, g_u10.mvHandle);
    g_u10.in = NewTexture(w, h, kArgbHalf, false, g_u10.inHandle);
    g_u10.out = NewTexture(w, h, kArgbHalf, true, g_u10.outHandle);
    g_u10.depth = NewTexture(w, h, kRFloat, false, g_u10.depthHandle);
    g_u10.mvDummy = NewTexture(16, 16, kRgHalf, false, g_u10.mvHandle);  // never read: every pixel is rebuilt
    g_u10.texW = w, g_u10.texH = h;
    bool ok = g_u10.in && g_u10.out && g_u10.depth && g_u10.mvDummy;
    Log("URP 10-13 TAA: %ux%u textures %s", w, h, ok ? "created" : "FAILED");
    return ok;
}

static void U10Upscale(uint8_t* self, uint64_t context, void* camera) {
    uint32_t w = *reinterpret_cast<uint32_t*>(self + g_u10.ppDesc + g_u10.descW);
    uint32_t h = *reinterpret_cast<uint32_t*>(self + g_u10.ppDesc + g_u10.descH);
    // URP 10's m_Source is a RenderTargetHandle (id -1: the camera target, -2: by identifier, else a name id); a
    // RenderTargetIdentifier itself in later URP 12 builds, whose first field is its type (CameraTarget = 2).
    constexpr int kTargetCamera = 2;
    int id = g_u10.srcIsRti ? (*reinterpret_cast<int*>(self + g_u10.source) == kTargetCamera ? -1 : -2)
                            : *reinterpret_cast<int*>(self + g_u10.source + g_u10.srcId);
    static bool logged;  // main thread
    if (!logged && (logged = true))
        Log("URP 10-13 TAA %ux%u (camera %ux%u): post-processing source (%s) %s", w, h, g_u10.jw, g_u10.jh,
            g_u10.srcIsRti ? "RenderTargetIdentifier" : "RenderTargetHandle",
            id == -1 ? "is the camera target: not supported" : id == -2 ? "by identifier" : "by name");
    if (id == -1 || !w || !h || !U10Textures(w, h)) return;
    Rti src{};
    if (g_u10.srcIsRti) memcpy(src.bytes, self + g_u10.source, static_cast<size_t>(g_rt.rtiSize));
    else if (id == -2) memcpy(src.bytes, self + g_u10.source + g_u10.srcRtid, static_cast<size_t>(g_rt.rtiSize));
    else src = RtiOfId(id);
    if (!g_u10.cmd) {
        void* cmd = il2cpp.objectNew(g_rt.cbClass);
        if (!cmd) return;
        reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_bt.cbCtor))(cmd, g_bt.cbCtor);
        g_u10.cmdHandle = il2cpp.gchandleNew(cmd, false);
        g_u10.cmd = cmd;
    }
    unsigned slot = g_frameIndex++ % 16;
    Frame& f = g_frames[slot];
    f = {TextureRef(g_u10.in), TextureRef(g_u10.depth), TextureRef(g_u10.mvDummy), nullptr, TextureRef(g_u10.out)};
    f.key = camera;
    SetCamera(f, camera);
    f.source = "URP 10-13 TAA (Force TAA)";
    f.init = {w, h, w, h, QualityFor(w, w), {}, 0x2 | 0x8 | (g_u10.hdr ? 0x1u | kAutoExposure : 0u), 0};
    // The jitter went in at the camera's size; at a render scale that is the same fraction of a render pixel.
    float jx = g_u10.jx * static_cast<float>(w) / static_cast<float>(g_u10.jw);
    float jy = g_u10.jy * static_cast<float>(h) / static_cast<float>(g_u10.jh);
    f.exec = {0, 0.0f, -static_cast<float>(w), -static_cast<float>(h), -jx, -jy, 1.0f, 0, 0, w, h, 0, 0, 0};
    PpFillRebuild(f, camera, "URP 10-13", true);
    if (!f.rebuild.on) return;  // no camera matrices this frame: URP's frame as it is
    void* cmd = g_u10.cmd;
    reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_bt.cbClear))(cmd, g_bt.cbClear);
    Blit(cmd, src, RtiOf(0, g_u10.in));
    Blit(cmd, RtiOfId(g_u10.depthId), RtiOf(0, g_u10.depth));
    IssueRebuildEvent(cmd, &f);
    IssueNgxEvent(cmd, &f);
    Blit(cmd, RtiOf(0, g_u10.out), src);
    reinterpret_cast<void (*)(uint64_t*, void*, const MethodInfo*)>(Code(g_u10.execute))(&context, cmd, g_u10.execute);
}

static void HookedU10Execute(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method) {
    void* camera = renderingData ? *reinterpret_cast<void**>(renderingData + g_u10.rdCamera) : nullptr;
    if (self && camera && camera == g_u10.camera && !g_disabled && g_opt.taa) {
        U10LogPasses(renderingData + g_u10.rdCd, g_u10.additional);
        U10Upscale(self, context, camera);
    }
    g_u10.origExecute(self, context, renderingData, method);
}

void InstallUrp10Taa(void* cameraData) {
    const char* ns = "UnityEngine.Rendering.Universal";
    void* pipeline = FindClass(ns, "UniversalRenderPipeline");
    void* post = FindClass("UnityEngine.Rendering.Universal.Internal", "PostProcessPass");
    void* handle = FindClass(ns, "RenderTargetHandle");
    void* renderingData = FindClass(ns, "RenderingData");
    void* descriptor = FindClass("UnityEngine", "RenderTextureDescriptor");
    void* manager = FindClass("UnityEngine.Rendering", "RenderPipelineManager");
    const MethodInfo* init = pipeline ? il2cpp.methodFromName(pipeline, "InitializeCameraData", 4) : nullptr;
    const MethodInfo* execute = post ? il2cpp.methodFromName(post, "Execute", 2) : nullptr;
    const MethodInfo* end = manager ? il2cpp.methodFromName(manager, "EndCameraRendering", 2) : nullptr;
    bool ok = init && execute && end && !IsStub(init) && !IsStub(execute) && !IsStub(end);
    bool textures = ResolveRtApi();  // logs what of it is missing
    g_u10.cdPost = FieldOffset(cameraData, "postProcessEnabled", true, ok);
    g_u10.cdDepth = FieldOffset(cameraData, "requiresDepthTexture", true, ok);
    g_u10.cdAa = FieldOffset(cameraData, "antialiasing", true, ok);
    g_u10.cdHdr = FieldOffset(cameraData, "isHdrEnabled", true, ok);
    g_u10.cdProj = FieldOffset(cameraData, "m_ProjectionMatrix", true, ok);
    g_u10.cdMsaa = FieldOffset(cameraData, "cameraTargetDescriptor", true, ok) +
                   FieldOffset(FindClass("UnityEngine", "RenderTextureDescriptor"), "<msaaSamples>k__BackingField", true, ok);
    g_u10.rdCamera = FieldOffset(renderingData, "cameraData", true, ok) + FieldOffset(cameraData, "camera", true, ok);
    g_u10.addPost = FieldOffset(FindClass(ns, "UniversalAdditionalCameraData"), "m_RenderPostProcessing", false, ok);
    g_u10.source = FieldOffset(post, "m_Source", false, ok);
    g_u10.ppDesc = FieldOffset(post, "m_Descriptor", false, ok);
    g_u10.cdRenderer = FieldOffset(cameraData, "renderer", true, ok);
    g_u10.rdCd = FieldOffset(renderingData, "cameraData", true, ok);
    g_u10.srcIsRti = FieldClass(post, "m_Source") == FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    if (!g_u10.srcIsRti) {
        g_u10.srcId = FieldOffset(handle, "<id>k__BackingField", true, ok);
        g_u10.srcRtid = FieldOffset(handle, "<rtid>k__BackingField", true, ok);
    }
    g_u10.descW = FieldOffset(descriptor, "<width>k__BackingField", true, ok);
    g_u10.descH = FieldOffset(descriptor, "<height>k__BackingField", true, ok);
    g_u10.rtiFromId = MethodWithParams(FindClass("UnityEngine.Rendering", "RenderTargetIdentifier"), ".ctor", {FindClass("System", "Int32")});
    g_u10.execute = MethodWithParams(FindClass("UnityEngine.Rendering", "ScriptableRenderContext"), "ExecuteCommandBuffer", {g_rt.cbClass});
    g_bt.cbCtor = MethodWithParams(g_rt.cbClass, ".ctor", {});
    g_bt.cbClear = MethodWithParams(g_rt.cbClass, "Clear", {});
    g_u10.main = FindManaged("UnityEngine", "Camera", "get_main", 0, "UnityEngine.Camera::get_main");
    g_u10.setProj = FindManaged("UnityEngine", "Camera", "set_projectionMatrix", 1, nullptr);
    g_u10.setNonJittered = FindManaged("UnityEngine", "Camera", "set_nonJitteredProjectionMatrix", 1, nullptr);
    g_u10.reset = FindManaged("UnityEngine", "Camera", "ResetProjectionMatrix", 0, nullptr);
    g_u10.pixelW = FindManaged("UnityEngine", "Camera", "get_pixelWidth", 0, nullptr);
    g_u10.pixelH = FindManaged("UnityEngine", "Camera", "get_pixelHeight", 0, nullptr);
    ResolvePpMatrices();
    Managed toId = FindManaged("UnityEngine", "Shader", "PropertyToID", 1, nullptr);
    void* name = il2cpp.stringNew ? il2cpp.stringNew("_CameraDepthTexture") : nullptr;
    g_u10.depthId = toId.found() && name ? CallManaged<int>(toId, name) : 0;
    g_u10.ortho = FindManaged("UnityEngine", "Camera", "get_orthographic", 0, "UnityEngine.Camera::get_orthographic");
    g_u10.target = FindManaged("UnityEngine", "Camera", "get_targetTexture", 0, "UnityEngine.Camera::get_targetTexture");
    g_u10.mask = FindManaged("UnityEngine", "Camera", "get_cullingMask", 0, "UnityEngine.Camera::get_cullingMask");
    g_u10.nearClip = FindManaged("UnityEngine", "Camera", "get_nearClipPlane", 0, "UnityEngine.Camera::get_nearClipPlane");
    g_u10.farClip = FindManaged("UnityEngine", "Camera", "get_farClipPlane", 0, "UnityEngine.Camera::get_farClipPlane");
    g_u10.fov = FindManaged("UnityEngine", "Camera", "get_fieldOfView", 0, "UnityEngine.Camera::get_fieldOfView");
    g_u10.type = FindManaged("UnityEngine", "Camera", "get_cameraType", 0, "UnityEngine.Camera::get_cameraType");
    g_u10.name = FindManaged("UnityEngine", "Object", "get_name", 0, nullptr);
    g_u10.frameCount = FindManaged("UnityEngine", "Time", "get_frameCount", 0, "UnityEngine.Time::get_frameCount");
    // IL2CPP strips C# wrappers the game never calls (URP itself never sets a camera's projection): named in the log
    struct Need { const char* name; bool found; } needs[] = {
        {"InitializeCameraData / PostProcessPass.Execute / EndCameraRendering, camera data fields", ok},
        {"RenderTargetIdentifier(int)", g_u10.rtiFromId != nullptr},
        {"ScriptableRenderContext.ExecuteCommandBuffer", g_u10.execute != nullptr},
        {"CommandBuffer() / Clear", g_bt.cbCtor && g_bt.cbClear},
        {"Camera.main / pixelWidth / pixelHeight / orthographic", g_u10.main.found() && g_u10.pixelW.found() &&
                                                                  g_u10.pixelH.found() && g_u10.ortho.found()},
        {"Camera.targetTexture / cullingMask / clip planes / fieldOfView / cameraType, Object.name, Time.frameCount",
         g_u10.target.found() && g_u10.mask.found() && g_u10.nearClip.found() && g_u10.farClip.found() && g_u10.fov.found() &&
             g_u10.type.found() && g_u10.name.found() && g_u10.frameCount.found()},
        {"Camera.projectionMatrix / nonJitteredProjectionMatrix setters, ResetProjectionMatrix",
         g_u10.setProj.found() && g_u10.setNonJittered.found() && g_u10.reset.found()},
        {"Camera.projectionMatrix / worldToCameraMatrix getters", g_ppMv.getProj != nullptr},
        {"Shader.PropertyToID", g_u10.depthId != 0},
        {"textures of ours (CommandBuffer.Blit / CopyTexture, RenderTexture; see above)", textures},
    };
    // Every missing piece in one line: a remote log should not need another round to find the next one
    char missing[1024] = "";
    for (const Need& n : needs)
        if (!n.found) strcat_s(missing, *missing ? "; " : ""), strcat_s(missing, n.name);
    if (*missing) return Log("URP 10-13 Force TAA unavailable, missing (stripped?): %s", missing);
    g_u10.hooked = Hook(init, reinterpret_cast<void*>(&HookedU10Init), &g_u10.origInit) &&
                   Hook(execute, reinterpret_cast<void*>(&HookedU10Execute), &g_u10.origExecute) &&
                   PreHook(end, &PreU10End, &g_u10.origEnd);
    Log("URP 10-13 Force TAA: %s", g_u10.hooked ? "available (ForceTaa; camera motion rebuilt from depth, D3D11 / D3D12)" : "hooks failed");
}

bool Urp10TaaHooked() { return g_u10.hooked; }
