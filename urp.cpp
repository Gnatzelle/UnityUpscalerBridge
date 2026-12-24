// urp.cpp: URP (Unity 6 render graph or Compatibility Mode, URP 14-16): STP upscaling and TAA routed to NGX, Force TAA
// for URP games without TAA, TAA on stacked cameras, and stacked UI kept at output resolution while TAA upscales.
#include "bridge.h"

using StpRecordFn = void (*)(void*, void*, uint8_t*, void*, void*, void*, void*, void*, const MethodInfo*);
using TaaRecordFn = void (*)(void*, void*, uint8_t*, void*, void*, void*, void*, const MethodInfo*);
using PassFn = void (*)(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method);

// What both passes read off UniversalCameraData and the render graph.
static struct
{
    size_t camera, desc, descW, descH, pixelW, pixelH, jitter, hdr, taaSettings, resetFrames; // UniversalCameraData
    const MethodInfo* toRt; // TextureHandle -> RenderTexture
    int32_t handleSize;
} g_urp;

static void* HandleNative(const uint8_t* handle) { return TextureHandleRef(handle, g_urp.toRt, g_urp.handleSize); }

// Main thread: a URP TAA pass the bridge saw run (stacked-camera TAA checks that one follows), and the last TAA upscale
// handed to NGX (UrpOverlayUi switches the UI only while upscaling runs).
static ULONGLONG g_taaPassStart; // first stacked-camera TAA grant not yet followed by a TAA pass; 0 = none pending
static unsigned g_taaPassGrants; // grants since then
static ULONGLONG g_lastUpscaleTick;
static void NoteTaaPass() { g_taaPassStart = 0, g_taaPassGrants = 0; }
static void NoteUpscale() { g_lastUpscaleTick = GetTickCount64(); }

static bool D3D11Renderer();
static int UrpRenderer();

// QualitySettings.activeColorSpace for the log (Gamma 0, Linear 1). Main thread.
static const char* ColorSpaceName()
{
    Managed m = FindManaged("UnityEngine", "QualitySettings", "get_activeColorSpace", 0,
                            "UnityEngine.QualitySettings::get_activeColorSpace");
    int space = m.found() ? CallManaged<int>(m) : -1;
    return space == 0 ? "Gamma" : space == 1 ? "Linear" : "unknown";
}

// Camera.cameraType, by method or (stripped IL2CPP) icall. Main thread.
static int CameraTypeOf(void* camera)
{
    static const Managed getter =
        FindManaged("UnityEngine", "Camera", "get_cameraType", 0, "UnityEngine.Camera::get_cameraType");
    return camera ? CallManaged<int>(getter, camera) : 0;
}

// The view: the last camera drawing to the screen that ran TAA through the bridge. Main thread.
static struct
{
    uint32_t w, h;
    ULONGLONG tick;
} g_view;

static bool DrawsIntoTexture(void* camera)
{
    static const Managed target =
        FindManaged("UnityEngine", "Camera", "get_targetTexture", 0, "UnityEngine.Camera::get_targetTexture");
    return camera && CallManaged<void*>(target, camera);
}

// A display inside the scene, which Force TAA leaves alone: an orthographic camera drawing into a texture, or one
// drawing into a small texture while the view runs TAA (Nuclear Option: 'screenCam', and its targeting camera, whose
// upscaler stalled the game for 0.5 s each time it opened and 1 s when it was freed).
static bool InSceneDisplay(void* camera)
{
    if (!DrawsIntoTexture(camera))
        return false;
    static const Managed orthographic =
        FindManaged("UnityEngine", "Camera", "get_orthographic", 0, "UnityEngine.Camera::get_orthographic");
    static const Managed width =
        FindManaged("UnityEngine", "Camera", "get_pixelWidth", 0, "UnityEngine.Camera::get_pixelWidth");
    static const Managed height =
        FindManaged("UnityEngine", "Camera", "get_pixelHeight", 0, "UnityEngine.Camera::get_pixelHeight");
    if (CallManaged<bool>(orthographic, camera))
        return true;
    uint32_t w = CallManaged<int>(width, camera), h = CallManaged<int>(height, camera);
    if (!g_view.tick || !SmallBesideView(w, h, g_view.w, g_view.h, GetTickCount64() - g_view.tick))
        return false;
    static void* told[8]; // main thread
    for (void*& t : told)
        if (t == camera)
            break;
        else if (!t)
        {
            t = camera;
            char name[64];
            Log("URP Force TAA: camera %p '%s' draws a %ux%u screen inside the scene, left alone", camera,
                CameraName(camera, name), w, h);
            break;
        }
    return true;
}

// The pipeline asset's render scale and upscale filter (UniversalRenderPipelineAsset.m_RenderScale /
// m_UpscalingFilter), swapped in while URP sizes a camera. How it works: docs/DESIGN.md, "URP asset swap".
static struct
{
    const MethodInfo* getAsset; // UniversalRenderPipeline.asset
    size_t scale, filter;
    size_t msaa; // UniversalRenderPipelineAsset.m_MSAA (sample count), optional
    bool ok;
} g_asset;

// Runs `f` when the scope ends, also while an IL2CPP exception (a C++ throw) unwinds through the hook.
template <typename F> struct OnExit
{
    F f;
    ~OnExit() { f(); }
};
template <typename F> OnExit(F) -> OnExit<F>;
constexpr int kAssetFilterFsr = 3, kAssetFilterStp = 4, kScalingUpscale = 1;

struct AssetSwap
{
    uint8_t* asset = nullptr;
    float scale = 1.0f;
    int filter = 0;
};

// `explicitOutput`: the caller's upscaling path also works without D3D11's bound-target query, on D3D12 / Vulkan (URP
// 14-16; URP 17 when the FSR pass's attachment is found). `dropsMsaa`: Force TAA turns the camera's MSAA off.
static AssetSwap SwapAsset(void* camera, bool taa, bool explicitOutput, bool dropsMsaa)
{
    AssetSwap swap;
    int r = UrpRenderer();
    bool api = r == kRendererD3D11 || (explicitOutput && (r == kRendererD3D12 || r == kRendererVulkan));
    if (!g_asset.ok || !g_opt.taa || g_disabled || !camera || !api)
        return swap;
    uint8_t* asset = reinterpret_cast<uint8_t* (*) (const MethodInfo*)>(Code(g_asset.getAsset))(g_asset.getAsset);
    if (!asset)
        return swap;
    float own = *reinterpret_cast<float*>(asset + g_asset.scale);
    int filter = *reinterpret_cast<int*>(asset + g_asset.filter);
    bool stp = filter == kAssetFilterStp, slider = g_opt.urpRenderScale < 0.99f;
    // TAA cannot run with MSAA (the pipeline's, on cameras that allow it): such a camera keeps its size, unless Force
    // TAA turns its MSAA off.
    static const Managed allowMsaa =
        FindManaged("UnityEngine", "Camera", "get_allowMSAA", 0, "UnityEngine.Camera::get_allowMSAA");
    if (taa && !dropsMsaa && g_asset.msaa != kNoField && *reinterpret_cast<int*>(asset + g_asset.msaa) > 1 &&
        allowMsaa.found() && CallManaged<bool>(allowMsaa, camera))
        taa = false;
    if ((stp ? !slider : !taa) || CameraTypeOf(camera) != kCameraGame)
        return swap;
    // Clamped: a zero or tiny scale would size URP's targets to nothing.
    float scale = ClampRenderScale(slider ? g_opt.urpRenderScale.load() : own);
    if (scale >= 0.99f)
        return swap;
    swap = { asset, own, filter };
    *reinterpret_cast<float*>(asset + g_asset.scale) = scale;
    if (!stp)
        *reinterpret_cast<int*>(asset + g_asset.filter) = kAssetFilterFsr;
    return swap;
}

// NoFinalSharpening: a frame NGX upscales gets fsrSharpness 0 (set where its TAA turns into the copy), so URP's final
// pass takes its plain branch. Its RCAS branch re-encodes to sRGB in Gamma color space projects (it expects EASU's
// linear output there), which turned NGX's already-encoded output whitish; the plain branch shows it as is, and in
// Linear projects both branches read linear. Sharpening is OptiScaler's job then. Frames URP upscales itself keep it.
static void RestoreAsset(const AssetSwap& swap)
{
    if (!swap.asset)
        return;
    *reinterpret_cast<float*>(swap.asset + g_asset.scale) = swap.scale;
    *reinterpret_cast<int*>(swap.asset + g_asset.filter) = swap.filter;
}

static void ResolveAsset()
{
    const char* ns = "UnityEngine.Rendering.Universal";
    void* pipeline = FindClass(ns, "UniversalRenderPipeline");
    void* asset = FindClass(ns, "UniversalRenderPipelineAsset");
    g_asset.getAsset = pipeline ? il2cpp.methodFromName(pipeline, "get_asset", 0) : nullptr;
    bool ok = g_asset.getAsset && !IsStub(g_asset.getAsset); // install thread: no API query here
    g_asset.scale = FieldOffset(asset, "m_RenderScale", false, ok);
    g_asset.filter = FieldOffset(asset, "m_UpscalingFilter", false, ok);
    g_asset.msaa = OptionalOffset(asset, "m_MSAA", false);
    g_asset.ok = ok;
}

static std::atomic<int> g_urpRenderer { -1 }; // set on the main thread, read by the menu too
static int UrpRenderer()
{
    if (g_urpRenderer < 0)
        g_urpRenderer = MainThreadRenderer();
    return g_urpRenderer;
}
static bool D3D11Renderer() { return UrpRenderer() == kRendererD3D11; }
static bool Up17Attachment();
static bool GraphRetype();
// URP 14-16 TAA and Force TAA: D3D11, or D3D12 / Vulkan through ngx.cpp's / ngx_vk.cpp's output twin.
static bool Taa14Renderer()
{
    int r = UrpRenderer();
    return r == kRendererD3D11 || r == kRendererD3D12 || r == kRendererVulkan;
}
// URP 17: the same, D3D12 / Vulkan only with the bridged passes out of native render passes (GraphRetype); an
// upscaling frame there also needs the FSR pass's attachment (else it keeps URP's passes).
static bool TaaRenderer(bool upscale)
{
    int r = UrpRenderer();
    return r == kRendererD3D11 ||
           ((r == kRendererD3D12 || r == kRendererVulkan) && GraphRetype() && (!upscale || Up17Attachment()));
}

// A frame from URP's camera data; `upscale`: output at the camera's pixel size (STP), else at render size (TAA).
static Frame* CameraFrame(const uint8_t* cd, bool upscale, const char* source)
{
    const uint8_t* desc = cd + g_urp.desc;
    uint32_t w = *reinterpret_cast<const uint32_t*>(desc + g_urp.descW),
             h = *reinterpret_cast<const uint32_t*>(desc + g_urp.descH);
    uint32_t ow = upscale ? *reinterpret_cast<const uint32_t*>(cd + g_urp.pixelW) : w;
    uint32_t oh = upscale ? *reinterpret_cast<const uint32_t*>(cd + g_urp.pixelH) : h;
    if (!w || !h || !ow || !oh)
        return nullptr;
    const float* jm = reinterpret_cast<const float*>(cd + g_urp.jitter);
    bool hdr = cd[g_urp.hdr] != 0;
    bool reset = *reinterpret_cast<const int*>(cd + g_urp.taaSettings + g_urp.resetFrames) != 0;
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = {};
    f.key = *reinterpret_cast<void* const*>(cd + g_urp.camera);
    SetCamera(f, const_cast<void*>(f.key));
    if (!DrawsIntoTexture(const_cast<void*>(f.key)))
        g_view = { ow, oh, GetTickCount64() };
    f.source = source;
    f.init = { w, h, ow, oh, QualityFor(w, ow), {}, TaaFlags(hdr), 0 };
    f.exec = { reset ? 1 : 0,
               0.0f,
               -static_cast<float>(w),
               -static_cast<float>(h),
               UrpJitterPixels(jm[12], w),
               UrpJitterPixels(jm[13], h),
               1.0f,
               0,
               0,
               w,
               h,
               0,
               0,
               0 };
    return &f;
}

// The graph context's wrapped CommandBuffer: a class (ComputeGraphContext, Unity 6.3) or a struct passed by pointer.
static void* ContextCmd(const uint8_t* ctx, size_t cmdOffset, size_t wrapped)
{
    void* cmd = *reinterpret_cast<void* const*>(ctx + cmdOffset);
    return cmd && wrapped != kNoField ? *reinterpret_cast<void**>(static_cast<uint8_t*>(cmd) + wrapped) : cmd;
}

static bool ResolveContext(void* ctx, size_t& cmd, size_t& wrapped, bool& ok)
{
    bool isStruct = ctx && il2cpp.classIsValueType && il2cpp.classIsValueType(ctx);
    cmd = FieldOffset(ctx, "cmd", isStruct, ok);
    wrapped = OptionalOffset(FieldClass(ctx, "cmd"), "m_WrappedCommandBuffer", false);
    return isStruct;
}

// Lambdas in a class's compiler-generated <>c, told apart by pass-data type; the first match in definition order.
static const MethodInfo* FindPass(void* owner, const char* dataClass)
{
    void* iter = nullptr;
    while (void* nested = il2cpp.classGetNestedTypes(owner, &iter))
    {
        if (strcmp(il2cpp.classGetName(nested), "<>c") != 0)
            continue;
        void* methods = nullptr;
        while (const MethodInfo* m = il2cpp.classGetMethods(nested, &methods))
            if (il2cpp.methodGetParamCount(m) == 2 &&
                !strcmp(il2cpp.classGetName(il2cpp.classFromType(il2cpp.methodGetParam(m, 0))), dataClass))
                return m;
    }
    return nullptr;
}

// --- STP (render scale with the STP filter) ---
// StpUtils.Execute records STP's three compute passes (Setup, Pre-TAA, TAA). Record time keeps the camera's frame;
// Setup's execute reads the native inputs and runs as usual; TAA's execute queues NGX into STP's output (created for
// compute writes) instead of its own dispatch. With the bridge off or a frame incomplete, STP runs unchanged.
// shortcut: one camera in flight between record and execute (URP records and then executes each camera's graph).
static struct
{
    StpRecordFn origRecord;
    PassFn origSetup, origTaa;
    size_t inColor, inDepth, inMotion, output; // STP.SetupData / STP.TaaData
    size_t ctxCmd, wrapped;
    Frame* pending; // main thread
} g_stp;

static void HookedStpRecord(void* renderGraph, void* resources, uint8_t* cd, void* color, void* depth, void* mv,
                            void* dst, void* noise, const MethodInfo* method)
{
    g_stp.pending = !g_disabled && g_opt.stp && cd ? CameraFrame(cd, true, "URP STP") : nullptr;
    g_stp.origRecord(renderGraph, resources, cd, color, depth, mv, dst, noise, method);
}

static void HookedStpSetup(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method)
{
    if (Frame* f = g_stp.pending; f && !g_disabled)
    {
        f->color = HandleNative(data + g_stp.inColor);
        f->depth = HandleNative(data + g_stp.inDepth);
        f->mv = HandleNative(data + g_stp.inMotion);
    }
    g_stp.origSetup(self, data, ctx, method);
}

static void HookedStpTaa(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method)
{
    Frame* f = g_stp.pending;
    g_stp.pending = nullptr;
    if (f && !g_disabled && f->color && f->depth && f->mv)
    {
        void* cmd = ContextCmd(ctx, g_stp.ctxCmd, g_stp.wrapped);
        f->output = HandleNative(data + g_stp.output);
        static bool logged; // main thread
        if (!logged && (logged = true))
            Log("URP STP: %ux%u -> %ux%u, color %p depth %p mv %p output %p", f->init.inW, f->init.inH, f->init.outW,
                f->init.outH, f->color, f->depth, f->mv, f->output);
        if (cmd && f->output)
            return IssueNgxEvent(cmd, f); // NGX replaces STP's final pass
    }
    g_stp.origTaa(self, data, ctx, method);
}

static bool InstallUrpStp()
{
    void* stpUtils = FindClass("UnityEngine.Rendering.Universal", "StpUtils");
    void* stp = FindClass("UnityEngine.Rendering", "STP");
    if (!stpUtils || !stp)
        return false; // URP before Unity 6
    const MethodInfo* record = il2cpp.methodFromName(stpUtils, "Execute", 8);
    const MethodInfo* setup = FindPass(stp, "SetupData");
    const MethodInfo* taa = FindPass(stp, "TaaData");
    bool ok = record && setup && taa && !IsStub(record);
    void* setupData = setup ? il2cpp.classFromType(il2cpp.methodGetParam(setup, 0)) : nullptr;
    void* taaData = taa ? il2cpp.classFromType(il2cpp.methodGetParam(taa, 0)) : nullptr;
    g_stp.inColor = FieldOffset(setupData, "inputColor", false, ok);
    g_stp.inDepth = FieldOffset(setupData, "inputDepth", false, ok);
    g_stp.inMotion = FieldOffset(setupData, "inputMotion", false, ok);
    g_stp.output = FieldOffset(taaData, "output", false, ok);
    bool ctxStruct = ResolveContext(taa ? il2cpp.classFromType(il2cpp.methodGetParam(taa, 1)) : nullptr, g_stp.ctxCmd,
                                    g_stp.wrapped, ok);
    if (!ok)
        return Log("URP STP found but its API changed, URP STP path off"), false;
    // Record first: Setup and TAA read what it stores.
    if (!Hook(record, reinterpret_cast<void*>(&HookedStpRecord), &g_stp.origRecord) ||
        !Hook(setup, reinterpret_cast<void*>(&HookedStpSetup), &g_stp.origSetup) ||
        !Hook(taa, reinterpret_cast<void*>(&HookedStpTaa), &g_stp.origTaa))
        return Log("URP STP path off"), false;
    Log("hooked URP STP (StpUtils.Execute, %s, %s): context %s, cmd +0x%zX/+0x%zX", il2cpp.methodGetName(setup),
        il2cpp.methodGetName(taa), ctxStruct ? "struct" : "class", g_stp.ctxCmd, g_stp.wrapped);
    return true;
}

// --- URP 17 TAA upscaling (render graph; same design as URP 14's below) ---
// TAA becomes a copy, the scaling setup's linear source is kept, and the FSR 1 pass (Fsr1UpscalePostProcessPass, a
// raster pass into the full-size CameraColorUpscaled) runs NGX instead of EASU, into its bound attachment.
static struct
{
    size_t cdScale, cdScaling, cdFilter; // UniversalCameraData: renderScale, imageScalingMode, upscalingFilter
    size_t cdSharpness;                  // UniversalCameraData.fsrSharpness
    PassFn origSetup, origFsr;
    bool
        ready; // hooks requested (Mono installs them when the game first compiles the passes, i.e. after we enable FSR)
    size_t setupSrc, fsrSrc; // the passes' sourceTexture
    // D3D12 / Vulkan (no bound-state query): the FSR pass's color attachment, through the render graph pass its command
    // buffer runs: BaseCommandBuffer.m_ExecutingPass -> RenderGraphPass.colorBufferAccess[0].textureHandle.
    size_t executingPass, colorAccess, accessHandle;
    bool attachment;
    Frame* pending;              // main thread: the TAA pass's frame, finished at the FSR pass
    void* lastSource;            // main thread: the scaling setup's (linear) source
    unsigned setupRuns, fsrRuns; // main thread: for the log when a TAA frame's FSR pass never comes
} g_up17;
constexpr int kCameraFilterFsr = 2; // ImageUpscalingFilter.FSR

static bool Upscale17(const uint8_t* cd)
{
    return g_up17.ready && cd && *reinterpret_cast<const int*>(cd + g_up17.cdScaling) == kScalingUpscale &&
           *reinterpret_cast<const int*>(cd + g_up17.cdFilter) == kCameraFilterFsr &&
           *reinterpret_cast<const float*>(cd + g_up17.cdScale) < 0.99f;
}

static bool Up17Attachment() { return g_up17.attachment && GraphRetype(); }

static void HookedSetupPass(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method)
{
    g_up17.setupRuns++;
    if (g_up17.pending)
        g_up17.lastSource = HandleNative(data + g_up17.setupSrc);
    g_up17.origSetup(self, data, ctx, method);
}

static void HookedFsrPass(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method);
static unsigned OverlaysSeen();
static void ReturnLentPost();

// --- Render graph: the bridged passes out of native render passes (D3D12 / Vulkan) ---
// A flush inside a native render pass removed the D3D12 device (the UI capture once inside URP's UI pass).
// How it works: docs/DESIGN.md, "Render graph retype (D3D12 / Vulkan)".
static struct
{
    void (*orig)(void* graph, const MethodInfo* method);
    size_t passes, type;                 // RenderGraph.m_RenderPasses, RenderGraphPass.type
    size_t items = kNoField, size, data; // List._items / _size, BaseRenderGraphPass.data (from the first graph)
    void *taaData, *fsrData;             // pass-data classes of the passes to retype
    int unsafe, raster;                  // RenderGraphPassType values (Unity 6.0-6.3 have Legacy first)
    bool retype;                         // main thread: the graph being recorded has the bridge's TAA
} g_rg;
static bool GraphRetype() { return g_rg.orig != nullptr; }

static void HookedGraphExecute(uint8_t* graph, const MethodInfo* method)
{
    if (g_rg.retype)
    {
        g_rg.retype = false;
        auto* list = *reinterpret_cast<uint8_t**>(graph + g_rg.passes);
        if (list && g_rg.items == kNoField)
        {
            bool ok = true;
            size_t size = FieldOffset(ObjectClass(list), "_size", false, ok),
                   items = FieldOffset(ObjectClass(list), "_items", false, ok);
            if (ok)
                g_rg.size = size, g_rg.items = items;
        }
        auto* items = list && g_rg.items != kNoField ? *reinterpret_cast<uint8_t**>(list + g_rg.items) : nullptr;
        int n = items ? *reinterpret_cast<int32_t*>(list + g_rg.size) : 0, retyped = 0;
        for (int i = 0; i < n; i++)
        {
            auto* pass = reinterpret_cast<uint8_t**>(items + kArrayData)[i];
            if (pass && g_rg.data == 0)
                g_rg.data = OptionalOffset(ObjectClass(pass), "data", false);
            void* data = pass && g_rg.data != kNoField ? *reinterpret_cast<void**>(pass + g_rg.data) : nullptr;
            void* klass = data ? ObjectClass(data) : nullptr;
            auto* type = pass ? reinterpret_cast<int32_t*>(pass + g_rg.type) : nullptr;
            if (klass && (klass == g_rg.taaData || klass == g_rg.fsrData) && *type == g_rg.raster)
                *type = g_rg.unsafe, retyped++;
        }
        static bool logged; // main thread
        if (!logged && (logged = true))
            Log("URP render graph: %d TAA / FSR pass(es) of %d run outside native render passes%s", retyped, n,
                g_rg.items == kNoField || g_rg.data == kNoField ? " (List or pass data layout unknown)" : "");
    }
    g_rg.orig(graph, method);
    ReturnLentPost(); // LendPost: the borrowing camera's graph has run
}

static void InstallGraphRetype(void* taaData)
{
    const char* ns = "UnityEngine.Rendering.RenderGraphModule";
    void* graph = FindClass(ns, "RenderGraph");
    // Public and called from URP's assembly (the internal Execute it calls first could be inlined into it).
    const MethodInfo* execute = graph ? il2cpp.methodFromName(graph, "EndRecordingAndExecute", 0) : nullptr;
    bool ok = execute && !IsStub(execute) && taaData;
    g_rg.passes = FieldOffset(graph, "m_RenderPasses", false, ok);
    g_rg.type = FieldOffset(FindClass(ns, "RenderGraphPass"), "<type>k__BackingField", false, ok);
    g_rg.taaData = taaData;
    void* passType = FindClass(ns, "RenderGraphPassType");
    int legacy = passType && il2cpp.fieldFromName(passType, "Legacy") ? 1 : 0;
    g_rg.unsafe = legacy, g_rg.raster = 1 + legacy;
    if (!passType || !il2cpp.fieldFromName(passType, "Raster"))
        ok = false;
    if (!ok || !Hook(execute, reinterpret_cast<void*>(&HookedGraphExecute), &g_rg.orig))
        Log("URP render graph: pass types not reachable, URP 17 TAA stays D3D11 only");
}

// --- Camera motion vectors rebuilt from depth (mvfix.cpp) ---
// Only where URP's own reconstruction breaks down: far plane at least 1e5 times the near plane (shapez 2: 0.4 / 1e6).
// How it works: docs/DESIGN.md, "Camera motion vectors rebuilt from depth (URP 17)".
static struct
{
    size_t persistent;                     // UniversalAdditionalCameraData.m_MotionVectorsPersistentData
    size_t proj, view, prevProj, prevView; // MotionVectorsPersistentData: Matrix4x4[] each, element 0
    bool ok;
    struct Seen
    {
        void *camera, *additional;
    } seen[8]; // main thread: a base camera's additional data, from CreateCameraData
    unsigned next;
} g_mvData;
constexpr float kRebuildDepth = 1e-6f, kRebuildPlaneRatio = 1e5f;

static void RememberAdditional(void* camera, void* additional)
{
    if (!camera || !additional)
        return;
    for (auto& s : g_mvData.seen)
        if (s.camera == camera)
            return void(s.additional = additional);
    g_mvData.seen[g_mvData.next++ % 8] = { camera, additional };
}

// Element 0 of a Matrix4x4[] (fields m00 m10 m20 m30 m01 ...: column by column) as rows and columns.
static bool ReadMatrix(const uint8_t* persistent, size_t field, Mat4 out)
{
    auto* array = *reinterpret_cast<uint8_t* const*>(persistent + field);
    if (!array || *reinterpret_cast<const uintptr_t*>(array + kArrayLength) < 1)
        return false;
    auto* m = reinterpret_cast<const float*>(array + kArrayData);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            out[r][c] = m[c * 4 + r];
    return true;
}

static void FillUrpRebuild(Frame& f, void* camera)
{
    bool all = g_opt.cameraMotionVectors,
         distant = f.nearPlane > 0.0f && f.farPlane >= f.nearPlane * kRebuildPlaneRatio;
    if (!g_mvData.ok || !(all || distant))
        return;
    void* additional = nullptr;
    for (const auto& s : g_mvData.seen)
        if (s.camera == camera)
            additional = s.additional;
    auto* persistent =
        additional ? *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(additional) + g_mvData.persistent) : nullptr;
    Mat4 p, v, pp, pv;
    if (!persistent || !ReadMatrix(persistent, g_mvData.proj, p) || !ReadMatrix(persistent, g_mvData.view, v) ||
        !ReadMatrix(persistent, g_mvData.prevProj, pp) || !ReadMatrix(persistent, g_mvData.prevView, pv) ||
        !FillRebuild(f.rebuild, p, v, pp, pv, all ? 2.0f : kRebuildDepth))
        return;
    MvRebuild& r = f.rebuild;
    r.keepObjects = g_opt.instanceMotionVectors && InstanceMotionAvailable();
    static bool logged; // main thread
    if (!logged && (logged = true))
        Log("motion vector rebuild: camera %p near %.2f far %.0f, %s", camera, f.nearPlane, f.farPlane,
            all ? "every pixel's motion rebuilt from depth and the camera (CameraMotionVectors)"
                : "motion below depth 1e-6 rebuilt from depth and the camera");
}

static void ResolveMotionData()
{
    const char* ns = "UnityEngine.Rendering.Universal";
    bool ok = true;
    g_mvData.persistent =
        FieldOffset(FindClass(ns, "UniversalAdditionalCameraData"), "m_MotionVectorsPersistentData", false, ok);
    void* data = FindClass(ns, "MotionVectorsPersistentData");
    g_mvData.proj = FieldOffset(data, "m_Projection", false, ok);
    g_mvData.view = FieldOffset(data, "m_View", false, ok);
    g_mvData.prevProj = FieldOffset(data, "m_PreviousProjection", false, ok);
    g_mvData.prevView = FieldOffset(data, "m_PreviousView", false, ok);
    g_mvData.ok = ok;
    if (!ok)
        Log("motion vector rebuild: URP's motion data not found, distant motion vectors left as URP makes them");
}

// --- TAA (TemporalAA.Render) ---
// Record keeps the camera's frame; the TAA blit's execute (TemporalAA's first TaaPassData lambda) queues NGX into its
// destination instead; the history copy after it still runs (harmless). The destination is a plain render target:
// D3D12 and Vulkan write it through an output twin.
static struct
{
    TaaRecordFn origRecord;
    PassFn origExecute;
    size_t src, dst, depth, mv; // TemporalAA.TaaPassData
    size_t ctxCmd, wrapped;
    Frame* pending; // main thread
} g_urpTaa;

static void HookedUrpTaaRecord(void* renderGraph, void* material, uint8_t* cd, void* src, void* depth, void* mv,
                               void* dst, const MethodInfo* method)
{
    bool upscale = Upscale17(cd);
    NoteTaaPass();
    g_urpTaa.pending = !g_disabled && g_opt.taa && cd && TaaRenderer(upscale)
                           ? CameraFrame(cd, upscale, upscale ? "URP TAA upscale" : "URP TAA")
                           : nullptr;
    if (g_urpTaa.pending)
        FillUrpRebuild(*g_urpTaa.pending, *reinterpret_cast<void**>(cd + g_urp.camera));
    if (upscale && g_urpTaa.pending)
        *reinterpret_cast<float*>(cd + g_up17.cdSharpness) = 0.0f; // see NoFinalSharpening
    g_rg.retype = g_urpTaa.pending && !D3D11Renderer();
    g_urpTaa.origRecord(renderGraph, material, cd, src, depth, mv, dst, method);
}

static void HookedUrpTaaExecute(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method)
{
    Frame* f = g_urpTaa.pending;
    g_urpTaa.pending = nullptr;
    if (f && !g_disabled)
    {
        f->color = HandleNative(data + g_urpTaa.src);
        f->depth = HandleNative(data + g_urpTaa.depth);
        f->mv = HandleNative(data + g_urpTaa.mv);
        f->output = HandleNative(data + g_urpTaa.dst);
        void* cmd = ContextCmd(ctx, g_urpTaa.ctxCmd, g_urpTaa.wrapped);
        static bool logged; // main thread; render-buffer references show as 0x0 here (resolved on the render thread)
        if (!logged && (logged = true))
            Log("URP TAA: %ux%u", f->init.inW, f->init.inH), LogFrameTextures(*f);
        // Depth and motion vectors into textures of ours while they are current: an upscaling frame reaches NGX only
        // in the stack's last camera, after the render graph has handed these to the overlay cameras.
        if (cmd && f->depth && f->mv)
            IssueRebuildEvent(cmd, f);
        if (cmd && f->color && f->depth && f->mv && f->output &&
            (f->init.outW != f->init.inW || f->init.outH != f->init.inH))
        {
            // Upscaling: TAA becomes a copy; NGX gets the post-processed frame at the FSR pass.
            f->init.flags = 0x2 | 0x8; // low-res motion vectors, inverted depth; LDR input
            f->exec.preExposure = 1.0f;
            static bool unfinishedLogged; // main thread
            if (g_up17.pending && !unfinishedLogged && (unfinishedLogged = true))
                Log("URP TAA upscaling: the last frame's FSR pass never ran (scaling setup pass ran %u times, FSR pass "
                    "%u; "
                    "%u stacked overlay camera(s) seen)",
                    g_up17.setupRuns, g_up17.fsrRuns, OverlaysSeen());
            g_up17.pending = f, g_up17.lastSource = nullptr;
            return IssueCopyEvent(cmd, f->output, f->color);
        }
        if (cmd && f->color && f->depth && f->mv && f->output)
            return IssueNgxEvent(cmd, f); // NGX replaces URP's TAA
    }
    g_urpTaa.origExecute(self, data, ctx, method);
}

static void* FsrAttachment(const uint8_t* ctx)
{
    auto* cmd = *reinterpret_cast<uint8_t* const*>(ctx + g_urpTaa.ctxCmd);
    auto* pass = cmd ? *reinterpret_cast<uint8_t**>(cmd + g_up17.executingPass) : nullptr;
    auto* access = pass ? *reinterpret_cast<uint8_t**>(pass + g_up17.colorAccess) : nullptr;
    if (!access || *reinterpret_cast<uintptr_t*>(access + kArrayLength) == 0)
        return nullptr;
    return HandleNative(access + kArrayData + g_up17.accessHandle);
}

static void HookedFsrPass(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method)
{
    g_up17.fsrRuns++;
    Frame* f = g_up17.pending;
    g_up17.pending = nullptr;
    if (f && !g_disabled)
    {
        f->color = g_up17.lastSource ? g_up17.lastSource : HandleNative(data + g_up17.fsrSrc);
        bool bound = D3D11Renderer();
        f->output = bound ? nullptr : FsrAttachment(ctx), f->boundOutput = bound;
        void* cmd = ContextCmd(ctx, g_urpTaa.ctxCmd, g_urpTaa.wrapped);
        static bool logged; // main thread
        if (D3D11_TEXTURE2D_DESC d; !logged && (logged = true))
        {
            Dx11Desc(f->color, d);
            Log("URP TAA upscaling: %ux%u -> %ux%u, color %p %ux%u format %d (%s), output = the FSR pass's attachment "
                "(%s), %s color space",
                f->init.inW, f->init.inH, f->init.outW, f->init.outH, f->color, d.Width, d.Height, d.Format,
                g_up17.lastSource ? "scaling setup's source" : "FSR input",
                bound       ? "bound"
                : f->output ? "render graph pass"
                            : "MISSING",
                ColorSpaceName());
        }
        if (cmd && f->color && (bound || f->output))
            return NoteUpscale(), IssueNgxEvent(cmd, f);
    }
    g_up17.origFsr(self, data, ctx, method);
}

static void InstallUrp17Upscale(void* cameraData)
{
    const char* ns = "UnityEngine.Rendering.Universal";
    // URP 17.5 (Timberborn): a class per pass; URP 17.3 (PEAK): both lambdas in PostProcessPassRenderGraph.
    void* post = FindClass(ns, "PostProcessPassRenderGraph");
    void* setupPass = FindClass(ns, "ScalingSetupPostProcessPass");
    void* fsrPass = FindClass(ns, "Fsr1UpscalePostProcessPass");
    if (!setupPass)
        setupPass = post;
    if (!fsrPass)
        fsrPass = post;
    const MethodInfo* setup = setupPass ? FindPass(setupPass, "PostProcessingFinalSetupPassData") : nullptr;
    const MethodInfo* fsr = fsrPass ? FindPass(fsrPass, "PostProcessingFinalFSRScalePassData") : nullptr;
    bool ok = setup && fsr && g_asset.ok;
    g_up17.setupSrc = FieldOffset(setup ? il2cpp.classFromType(il2cpp.methodGetParam(setup, 0)) : nullptr,
                                  "sourceTexture", false, ok);
    g_rg.fsrData = fsr ? il2cpp.classFromType(il2cpp.methodGetParam(fsr, 0)) : nullptr;
    g_up17.fsrSrc = FieldOffset(g_rg.fsrData, "sourceTexture", false, ok);
    g_up17.cdScale = FieldOffset(cameraData, "renderScale", false, ok);
    g_up17.cdScaling = FieldOffset(cameraData, "imageScalingMode", false, ok);
    g_up17.cdFilter = FieldOffset(cameraData, "upscalingFilter", false, ok);
    g_up17.cdSharpness = FieldOffset(cameraData, "fsrSharpness", false, ok);
    ok = ok && Hook(setup, reinterpret_cast<void*>(&HookedSetupPass), &g_up17.origSetup) &&
         Hook(fsr, reinterpret_cast<void*>(&HookedFsrPass), &g_up17.origFsr);
    g_up17.ready = ok;
    const char* rg = "UnityEngine.Rendering.RenderGraphModule";
    g_up17.executingPass =
        OptionalOffset(FindClass("UnityEngine.Rendering", "BaseCommandBuffer"), "m_ExecutingPass", false);
    g_up17.colorAccess = OptionalOffset(FindClass(rg, "RenderGraphPass"), "<colorBufferAccess>k__BackingField", false);
    g_up17.accessHandle = OptionalOffset(FindClass(rg, "TextureAccess"), "textureHandle", true);
    g_up17.attachment =
        ok && g_up17.executingPass != kNoField && g_up17.colorAccess != kNoField && g_up17.accessHandle != kNoField;
    Log("URP TAA upscaling: %s",
        !ok                 ? "unavailable"
        : g_up17.attachment ? "available (UrpRenderScale, or the game's own render scale; D3D11 / D3D12 / Vulkan)"
                            : "available (UrpRenderScale, or the game's own render scale; D3D11 only)");
}

static bool InstallUrpTaa()
{
    void* taa = FindClass("UnityEngine.Rendering.Universal", "TemporalAA");
    const MethodInfo* record = taa ? il2cpp.methodFromName(taa, "Render", 7) : nullptr;
    const MethodInfo* execute = taa ? FindPass(taa, "TaaPassData") : nullptr;
    if (!record || !execute)
        return false; // URP before the render graph TAA
    bool ok = !IsStub(record);
    void* data = il2cpp.classFromType(il2cpp.methodGetParam(execute, 0));
    g_urpTaa.src = FieldOffset(data, "srcColorTex", false, ok);
    g_urpTaa.dst = FieldOffset(data, "dstTex", false, ok);
    g_urpTaa.depth = FieldOffset(data, "srcDepthTex", false, ok);
    g_urpTaa.mv = FieldOffset(data, "srcMotionVectorTex", false, ok);
    bool ctxStruct =
        ResolveContext(il2cpp.classFromType(il2cpp.methodGetParam(execute, 1)), g_urpTaa.ctxCmd, g_urpTaa.wrapped, ok);
    if (!ok)
        return Log("URP TAA found but its API changed, URP TAA path off"), false;
    InstallGraphRetype(data);
    if (!Hook(record, reinterpret_cast<void*>(&HookedUrpTaaRecord), &g_urpTaa.origRecord) ||
        !Hook(execute, reinterpret_cast<void*>(&HookedUrpTaaExecute), &g_urpTaa.origExecute))
        return Log("URP TAA path off"), false;
    Log("hooked URP TAA (TemporalAA.Render, %s): context %s, cmd +0x%zX/+0x%zX (D3D11 / D3D12 / Vulkan)",
        il2cpp.methodGetName(execute), ctxStruct ? "struct" : "class", g_urpTaa.ctxCmd, g_urpTaa.wrapped);
    return true;
}

// --- Force TAA (the ForceTaa option) ---

// URP's TAA needs its camera motion-vector shader; a build that never used TAA can lack it (Viewfinder): forced TAA
// then throws in PostProcessPass every frame and the image freezes. Main thread; checked once, unknown counts as
// present.
static bool CanForceTaa()
{
    static int present = -1;
    if (present < 0)
    {
        Managed find = FindManaged("UnityEngine", "Shader", "Find", 1, "UnityEngine.Shader::Find");
        void* name =
            il2cpp.stringNew ? il2cpp.stringNew("Hidden/Universal Render Pipeline/CameraMotionVectors") : nullptr;
        present = !find.found() || !name || CallManaged<void*>(find, name) != nullptr;
        if (!present)
            Log("Force TAA: off, this build has no URP camera motion-vector shader (TAA would stop the image)");
    }
    return present != 0;
}
// TAA cannot run with MSAA, so a forced camera also gets one sample (shapez 2 defaults to MSAA 4x and offers no TAA).
// Plain TAA rather than STP: builds that never use STP strip its compute shaders (Timberborn threw in STP.Execute).
// How it works: docs/DESIGN.md, "URP 17 Force TAA".
constexpr int kUrpTaa = 3;
// CreateCameraData(frameData, camera, additionalData) since Unity 6.1; Unity 6.0 (URP 17.0) adds resolveFinalTarget.
using CreateCameraData3Fn = uint8_t* (*) (void* frameData, void* camera, void* additionalData,
                                          const MethodInfo* method);
using CreateCameraData4Fn = uint8_t* (*) (void* frameData, void* camera, void* additionalData, bool resolveFinalTarget,
                                          const MethodInfo* method);
static struct
{
    CreateCameraData3Fn orig3;
    CreateCameraData4Fn orig4;
    size_t type, aa, msaa; // UniversalCameraData
    size_t ownAa, ownPost; // UniversalAdditionalCameraData.m_Antialiasing / m_RenderPostProcessing
    bool fields;           // the offsets above resolved
    bool hooked;           // hook requested (Mono fills the originals only when the game compiles the method)
} g_urpForce;

// Main thread: a base camera without post-processing given post-processing for TAA alone (HookedUpdateVolumeFramework)
static void* g_taaOnlyCamera;

static bool CompatSeen();
static void CompatCameraCreated(void* frameData, uint8_t* cd);
static bool CompatUpscaleReady();

// Force TAA's MSAA rule, shared by URP 17 and 14-16: one sample on a forced camera, logged the first time.
static void DropMsaa(int* samples)
{
    if (*samples <= 1)
        return;
    static bool logged; // main thread
    if (!logged && (logged = true))
        Log("Force TAA: MSAA %dx off on forced cameras (TAA cannot run with MSAA)", *samples);
    *samples = 1;
}

// Around URP's camera setup: the asset swap for TAA upscaling, then Force TAA on the new camera data. `create` runs
// the original. A camera stack's overlay cameras are created with the base camera and its additional data (URP sizes
// the whole stack from the base), so they get the same swap and mode.
template <typename Create>
static uint8_t* CreateCameraDataBody(void* frameData, void* camera, void* additionalData, Create create)
{
    // TAA if the camera runs post-processing (URP's TAA is part of it) and its own mode is TAA or Force TAA switches
    // it. URP 17 runs the render graph's passes, or in Compatibility Mode (render graph off) the URP 14-16 passes;
    // which one this game takes is known once Compatibility Mode's TAA pass has run.
    bool compat = CompatSeen();
    bool ready = compat ? CompatUpscaleReady() : g_up17.ready;
    bool force =
        g_opt.forceTaa && g_opt.taa && !g_disabled && CanForceTaa() && (compat ? Taa14Renderer() : TaaRenderer(false)) &&
        !InSceneDisplay(camera);
    AssetSwap swap;
    if (auto* extra = static_cast<uint8_t*>(additionalData);
        ready && extra && (extra[g_urpForce.ownPost] || camera == g_taaOnlyCamera))
        swap = SwapAsset(camera, force || *reinterpret_cast<int*>(extra + g_urpForce.ownAa) == kUrpTaa,
                         compat || Up17Attachment(), force);
    OnExit restore { [&] { RestoreAsset(swap); } };
    uint8_t* cd = create();
    if (cd && *reinterpret_cast<void**>(cd + g_urp.camera) == camera)
        RememberAdditional(camera, additionalData);
    auto field = [&](size_t offset) { return reinterpret_cast<int*>(cd + offset); };
    if (cd && force && *field(g_urpForce.type) == kCameraGame)
    {
        DropMsaa(field(g_urpForce.msaa));
        *field(g_urpForce.aa) = kUrpTaa;
    }
    if (cd)
        CompatCameraCreated(frameData, cd);
    return cd;
}

static uint8_t* HookedCreateCameraData3(void* frameData, void* camera, void* additionalData, const MethodInfo* method)
{
    return CreateCameraDataBody(frameData, camera, additionalData,
                                [&] { return g_urpForce.orig3(frameData, camera, additionalData, method); });
}

static uint8_t* HookedCreateCameraData4(void* frameData, void* camera, void* additionalData, bool resolveFinalTarget,
                                        const MethodInfo* method)
{
    return CreateCameraDataBody(
        frameData, camera, additionalData,
        [&] { return g_urpForce.orig4(frameData, camera, additionalData, resolveFinalTarget, method); });
}

static void InstallUrpForceTaa(void* cameraData)
{
    const char* ns = "UnityEngine.Rendering.Universal";
    void* pipeline = FindClass(ns, "UniversalRenderPipeline");
    const MethodInfo* create3 = pipeline ? il2cpp.methodFromName(pipeline, "CreateCameraData", 3) : nullptr;
    const MethodInfo* create4 = pipeline && !create3 ? il2cpp.methodFromName(pipeline, "CreateCameraData", 4) : nullptr;
    const MethodInfo* create = create3 ? create3 : create4;
    bool ok = create && !IsStub(create);
    g_urpForce.type = FieldOffset(cameraData, "cameraType", false, ok);
    g_urpForce.aa = FieldOffset(cameraData, "antialiasing", false, ok);
    g_urpForce.msaa = g_urp.desc + FieldOffset(FieldClass(cameraData, "cameraTargetDescriptor"),
                                               "<msaaSamples>k__BackingField", true, ok);
    void* extra = FindClass(ns, "UniversalAdditionalCameraData");
    g_urpForce.ownAa = FieldOffset(extra, "m_Antialiasing", false, ok);
    g_urpForce.ownPost = FieldOffset(extra, "m_RenderPostProcessing", false, ok);
    g_urpForce.fields = ok;
    ok = ok && (create3 ? Hook(create3, reinterpret_cast<void*>(&HookedCreateCameraData3), &g_urpForce.orig3)
                        : Hook(create4, reinterpret_cast<void*>(&HookedCreateCameraData4), &g_urpForce.orig4));
    g_urpForce.hooked = ok;
    Log("URP Force TAA: %s",
        ok ? (create3 ? "available (ForceTaa)" : "available (ForceTaa; Unity 6.0 camera setup)") : "unavailable");
}

// UniversalCameraData (URP 17, a class) and CameraData (URP 14-16, a struct passed by ref) share these field names.
static bool ResolveCameraData(void* cameraData, bool isStruct)
{
    bool ok = true;
    g_urp.camera = FieldOffset(cameraData, "camera", isStruct, ok);
    g_urp.desc = FieldOffset(cameraData, "cameraTargetDescriptor", isStruct, ok);
    void* desc = FieldClass(cameraData, "cameraTargetDescriptor");
    g_urp.descW = FieldOffset(desc, "<width>k__BackingField", true, ok);
    g_urp.descH = FieldOffset(desc, "<height>k__BackingField", true, ok);
    g_urp.pixelW = FieldOffset(cameraData, "pixelWidth", isStruct, ok);
    g_urp.pixelH = FieldOffset(cameraData, "pixelHeight", isStruct, ok);
    g_urp.jitter = FieldOffset(cameraData, "m_JitterMatrix", isStruct, ok);
    g_urp.hdr = FieldOffset(cameraData, "isHdrEnabled", isStruct, ok);
    g_urp.taaSettings = FieldOffset(cameraData, "taaSettings", isStruct, ok);
    g_urp.resetFrames = FieldOffset(FieldClass(cameraData, "taaSettings"), "resetHistoryFrames", true, ok);
    return ok;
}

// --- URP 14-16 TAA (TemporalAA.ExecutePass, no render graph) ---
// ExecutePass(cmd, material, ref CameraData, RTHandle source, RTHandle destination, RenderTexture motionVectors) is
// replaced by NGX writing `destination`; depth is the renderer's depth copy (_CameraDepthTexture, what URP's TAA
// shader samples), else its depth attachment. D3D11 / D3D12 / Vulkan, as URP 17's TAA path.
using Taa14Fn = void (*)(void* cmd, void* material, uint8_t* cd, uint8_t* source, uint8_t* destination, void* mv,
                         const MethodInfo* method);
static struct
{
    Taa14Fn orig;
    size_t rt;                         // RTHandle.m_RT
    size_t renderer;                   // CameraData.renderer
    void* universalRenderer;           // the class whose depth fields are read
    size_t depthCopy, depthAttachment; // UniversalRenderer.m_DepthTexture (optional) / m_CameraDepthAttachment
} g_urp14;

static void* RtHandleNative(const uint8_t* handle)
{
    return handle ? TextureRef(*reinterpret_cast<void* const*>(handle + g_urp14.rt)) : nullptr;
}

// How it works: docs/DESIGN.md, "URP 14-16 TAA upscaling".
using Vec2 = uint64_t; // UnityEngine.Vector2, 8 bytes by value
using BlitFn = void (*)(void* cmd, uint8_t* source, uint8_t* destination, int load, int store, void* material, int pass,
                        const MethodInfo* method);
static struct
{
    size_t cdScale, cdScaling, cdFilter; // CameraData.renderScale / imageScalingMode / upscalingFilter
    size_t cdSharpness;                  // CameraData.fsrSharpness
    bool ready;                          // hooks requested (installed on Mono as the game compiles them)
    void (*origEasu)(void* cmd, Vec2 viewport, Vec2 image, Vec2 output, const MethodInfo* method);
    BlitFn origBlit;
    Frame* pending;      // main thread: the TAA pass's frame, finished at the EASU blit
    bool armed;          // main thread: SetEasuConstants just ran for that frame
    uint8_t* lastSource; // main thread: source of the last blit before it (the scaling setup's linear input)
} g_urpUp;

static void HookedEasuConstants(void* cmd, Vec2 viewport, Vec2 image, Vec2 output, const MethodInfo* method)
{
    g_urpUp.origEasu(cmd, viewport, image, output, method);
    g_urpUp.armed = g_urpUp.pending != nullptr;
}

static void HookedBlitCameraTexture(void* cmd, uint8_t* source, uint8_t* destination, int load, int store,
                                    void* material, int pass, const MethodInfo* method)
{
    if (g_urpUp.armed)
    {
        g_urpUp.armed = false;
        Frame* f = g_urpUp.pending;
        g_urpUp.pending = nullptr;
        f->color = RtHandleNative(g_urpUp.lastSource ? g_urpUp.lastSource : source);
        f->output = RtHandleNative(destination);
        static bool logged; // main thread
        if (!logged && (logged = true))
            Log("URP 14-16 TAA upscaling: %ux%u -> %ux%u, color %p output %p (EASU blit replaced), %s color space",
                f->init.inW, f->init.inH, f->init.outW, f->init.outH, f->color, f->output, ColorSpaceName());
        if (!g_disabled && f->color && f->output)
            return NoteUpscale(), IssueNgxEvent(cmd, f);
    }
    if (g_urpUp.pending)
        g_urpUp.lastSource = source;
    g_urpUp.origBlit(cmd, source, destination, load, store, material, pass, method);
}

// ExecutePass's work for the bridge, shared by URP 14-16 and URP 17's Compatibility Mode: `cd` is the camera data the
// g_urp / g_urp14 / g_urpUp offsets were resolved for (URP 14-16's CameraData struct, URP 17's UniversalCameraData).
// True when NGX (or the upscale's copy) replaces URP's TAA.
static bool BridgeTaaPass(void* cmd, uint8_t* cd, uint8_t* source, uint8_t* destination, void* mv, const char* label)
{
    // URP's own upscale must be FSR 1 for its EASU step to exist (the scale may be the game's own).
    bool upscale = g_urpUp.ready && cd && *reinterpret_cast<int*>(cd + g_urpUp.cdScaling) == kScalingUpscale &&
                   *reinterpret_cast<int*>(cd + g_urpUp.cdFilter) == kCameraFilterFsr &&
                   *reinterpret_cast<float*>(cd + g_urpUp.cdScale) < 0.99f;
    Frame* f = !g_disabled && g_opt.taa && cd && cmd && Taa14Renderer()
                   ? CameraFrame(cd, upscale, upscale ? "URP TAA upscale" : "URP TAA")
                   : nullptr;
    if (!f)
        return false;
    auto* renderer = *reinterpret_cast<uint8_t**>(cd + g_urp14.renderer);
    bool universal = renderer && ObjectClass(renderer) == g_urp14.universalRenderer;
    void* depth = universal && g_urp14.depthCopy != kNoField
                      ? RtHandleNative(*reinterpret_cast<uint8_t**>(renderer + g_urp14.depthCopy))
                      : nullptr;
    if (!depth && universal)
        depth = RtHandleNative(*reinterpret_cast<uint8_t**>(renderer + g_urp14.depthAttachment));
    f->color = RtHandleNative(source);
    f->depth = depth;
    f->mv = TextureRef(mv);
    f->output = RtHandleNative(destination);
    static bool logged; // main thread
    if (!logged && (logged = true))
    {
        Log("%s: %ux%u, depth from %s", label, f->init.inW, f->init.inH,
            !universal ? "no UniversalRenderer"
            : depth    ? "the renderer"
                       : "nowhere (missing)");
        LogFrameTextures(*f);
    }
    if (upscale && f->color && f->depth && f->mv && f->output)
    {
        // TAA becomes a copy; NGX gets the post-processed frame at the final pass's EASU blit. The final pass reads
        // the same camera data unless a camera stack follows (URP 17: CompatCameraCreated), so its sharpening is off
        // for this frame only.
        f->init.flags = 0x2 | 0x8; // low-res motion vectors, inverted depth; LDR input
        f->exec.preExposure = 1.0f;
        *reinterpret_cast<float*>(cd + g_urpUp.cdSharpness) = 0.0f; // see NoFinalSharpening
        g_urpUp.pending = f, g_urpUp.armed = false, g_urpUp.lastSource = nullptr;
        IssueCopyEvent(cmd, f->output, f->color);
        return true;
    }
    if (f->color && f->depth && f->mv && f->output)
        return IssueNgxEvent(cmd, f), true; // NGX replaces URP's TAA
    return false;
}

static void HookedTaa14(void* cmd, void* material, uint8_t* cd, uint8_t* source, uint8_t* destination, void* mv,
                        const MethodInfo* method)
{
    NoteTaaPass();
    if (!BridgeTaaPass(cmd, cd, source, destination, mv, "URP 14-16 TAA"))
        g_urp14.orig(cmd, material, cd, source, destination, mv, method);
}

static void InstallUrp14ForceTaa(void* cameraData);
static void InstallUrpStackTaa(void* cameraData, bool structData);

// Darkest Dungeon II's URP 14 keeps both depth textures in a handle table of its own (no m_DepthTexture either): the
// active attachment is the camera's depth whenever URP renders into a texture of its own.
static size_t DepthAttachmentOffset(void* universalRenderer, bool& ok)
{
    size_t at = OptionalOffset(universalRenderer, "m_CameraDepthAttachment", false);
    return at != kNoField ? at : FieldOffset(universalRenderer, "m_ActiveCameraDepthAttachment", false, ok);
}

static void InstallUrp14Taa(void* cameraData)
{
    const char* ns = "UnityEngine.Rendering.Universal";
    void* taa = FindClass(ns, "TemporalAA");
    const MethodInfo* execute = taa ? il2cpp.methodFromName(taa, "ExecutePass", 6) : nullptr;
    g_found.urp = execute ? 14 : 13;
    if (!execute && InstallKuroTaa(cameraData))
        return void(g_found.urp = 14);
    if (!execute)
    { // the bridge's own TAA instead (urp10.cpp)
        Log("URP before 14: no TAA, jitter or motion vectors of its own");
        return InstallUrp10Taa(cameraData);
    }
    bool ok = !IsStub(execute) && ResolveCameraData(cameraData, true);
    g_urp14.rt = FieldOffset(FindClass("UnityEngine.Rendering", "RTHandle"), "m_RT", false, ok);
    g_urp14.renderer = FieldOffset(cameraData, "renderer", true, ok);
    g_urp14.universalRenderer = FindClass(ns, "UniversalRenderer");
    g_urp14.depthCopy = OptionalOffset(g_urp14.universalRenderer, "m_DepthTexture", false);
    g_urp14.depthAttachment = DepthAttachmentOffset(g_urp14.universalRenderer, ok);
    if (!ok)
        return Log("URP 14-16 TAA found but its API changed, URP TAA path off");
    if (!Hook(execute, reinterpret_cast<void*>(&HookedTaa14), &g_urp14.orig))
        return Log("URP 14-16 TAA path off");
    Log("hooked URP 14-16 TAA (TemporalAA.ExecutePass): CameraData struct, renderer +0x%zX, RTHandle.m_RT +0x%zX "
        "(D3D11 / D3D12 / Vulkan)",
        g_urp14.renderer, g_urp14.rt);
    InstallUrp14ForceTaa(cameraData);
    InstallUrpStackTaa(cameraData, true);
}

// A camera that ends up without post-processing gets the game's mode back (forcing it turned Viewfinder's post-less
// cameras black).
// How it works: docs/DESIGN.md, "URP 14-16 Force TAA".
using CameraInitFn = void (*)(void* camera, uint8_t* additional, bool resolveFinalTarget, uint8_t* cd,
                              const MethodInfo* method);
static struct
{
    CameraInitFn origCamera, origAdditional;
    bool installed;              // both hooks in, offsets resolved
    bool additionalSeen;         // main thread
    size_t aa;                   // UniversalAdditionalCameraData.m_Antialiasing
    size_t post;                 // UniversalAdditionalCameraData.m_RenderPostProcessing
    size_t cdAa, cdPost, cdMsaa; // CameraData: antialiasing, postProcessEnabled, msaa samples
} g_urp14Force;

static void HookedInitCamera(void* camera, uint8_t* additional, bool resolveFinalTarget, uint8_t* cd,
                             const MethodInfo* method)
{
    int* aa = additional ? reinterpret_cast<int*>(additional + g_urp14Force.aa) : nullptr;
    int original = aa ? *aa : 0;
    bool force = aa && g_urp14Force.additionalSeen && g_opt.forceTaa && g_opt.taa && !g_disabled &&
                 original != kUrpTaa && camera && Taa14Renderer() && CameraTypeOf(camera) == kCameraGame &&
                 CanForceTaa() && !InSceneDisplay(camera);
    if (force)
        *aa = kUrpTaa;
    // Upscaling: game cameras that will run TAA (post-processing on, TAA their own or forced) get the render scale and
    // FSR filter (see SwapAsset).
    bool post = additional && (additional[g_urp14Force.post] || camera == g_taaOnlyCamera);
    AssetSwap swap =
        g_urpUp.ready && post ? SwapAsset(camera, force || original == kUrpTaa, true, force) : AssetSwap {};
    OnExit restore { [&]
                     {
                         RestoreAsset(swap);
                         if (force)
                             *aa = original;
                     } };
    g_urp14Force.origCamera(camera, additional, resolveFinalTarget, cd, method);
}

// `isStruct`: URP 14-16's CameraData struct; URP 17's UniversalCameraData class (Compatibility Mode).
static void InstallUrp14Upscale(void* cameraData, bool isStruct)
{
    void* fsr = FindClass("UnityEngine.Rendering", "FSRUtils");
    void* blitter = FindClass("UnityEngine.Rendering", "Blitter");
    const MethodInfo* easu = fsr ? il2cpp.methodFromName(fsr, "SetEasuConstants", 4) : nullptr;
    const MethodInfo* blit =
        nullptr; // BlitCameraTexture(cmd, source, destination, loadAction, storeAction, material, pass)
    void* iter = nullptr;
    void* loadAction = FindClass("UnityEngine.Rendering", "RenderBufferLoadAction");
    while (const MethodInfo* m = blitter ? il2cpp.classGetMethods(blitter, &iter) : nullptr)
        if (!strcmp(il2cpp.methodGetName(m), "BlitCameraTexture") && il2cpp.methodGetParamCount(m) == 7 &&
            il2cpp.classFromType(il2cpp.methodGetParam(m, 3)) == loadAction)
            blit = m;
    bool ok = g_asset.ok && easu && !IsStub(easu) && blit && !IsStub(blit);
    g_urpUp.cdScale = FieldOffset(cameraData, "renderScale", isStruct, ok);
    g_urpUp.cdScaling = FieldOffset(cameraData, "imageScalingMode", isStruct, ok);
    g_urpUp.cdFilter = FieldOffset(cameraData, "upscalingFilter", isStruct, ok);
    g_urpUp.cdSharpness = FieldOffset(cameraData, "fsrSharpness", isStruct, ok);
    ok = ok && Hook(easu, reinterpret_cast<void*>(&HookedEasuConstants), &g_urpUp.origEasu) &&
         Hook(blit, reinterpret_cast<void*>(&HookedBlitCameraTexture), &g_urpUp.origBlit);
    g_urpUp.ready = ok;
    Log("URP %s TAA upscaling: %s", isStruct ? "14-16" : "17 Compatibility Mode",
        ok ? "available (UrpRenderScale)" : "unavailable");
}

static void HookedInitAdditional(void* camera, uint8_t* additional, bool resolveFinalTarget, uint8_t* cd,
                                 const MethodInfo* method)
{
    g_urp14Force.additionalSeen = true;
    // MSAA goes before the call: it computes the jitter, only while IsTemporalAAEnabled, which wants one sample
    // (Neptunia Riders VS Dogoos, MSAA 2x: dropped after it, TAA ran with no jitter).
    int* cdMsaa = cd ? reinterpret_cast<int*>(cd + g_urp14Force.cdMsaa) : nullptr;
    int ownMsaa = cdMsaa ? *cdMsaa : 0;
    if (cd && additional && *reinterpret_cast<int*>(cd + g_urp14Force.cdAa) == kUrpTaa &&
        *reinterpret_cast<int*>(additional + g_urp14Force.aa) != kUrpTaa)
        DropMsaa(cdMsaa);
    // TAA-only post-processing: on during the call, where URP also decides from it whether it needs depth.
    bool taaOnly = cd && additional && camera && camera == g_taaOnlyCamera &&
                   *reinterpret_cast<int*>(cd + g_urp14Force.cdAa) == kUrpTaa;
    uint8_t ownPost = taaOnly ? additional[g_urp14Force.post] : 0;
    if (taaOnly)
        additional[g_urp14Force.post] = 1;
    g_urp14Force.origAdditional(camera, additional, resolveFinalTarget, cd, method);
    if (taaOnly)
        additional[g_urp14Force.post] = ownPost;
    if (!cd || !additional)
        return;
    int* cdAa = reinterpret_cast<int*>(cd + g_urp14Force.cdAa);
    int own = *reinterpret_cast<int*>(additional + g_urp14Force.aa);
    bool forced = *cdAa == kUrpTaa && own != kUrpTaa;
    if (forced && !cd[g_urp14Force.cdPost])
        *cdAa = own, *cdMsaa = ownMsaa; // no post-processing: TAA cannot run, the game's mode back
    else if (forced)
        DropMsaa(cdMsaa); // a URP that sized the target during the call
    static void* seen[8]; // main thread: each new camera once, and what URP made of it
    void** slot = std::find(std::begin(seen), std::end(seen), camera);
    if (camera && slot == std::end(seen))
        slot = std::find(std::begin(seen), std::end(seen), nullptr);
    if (camera && slot != std::end(seen) && *slot != camera && (*slot = camera))
        Log("URP 14-16 camera %p: type %d, own mode %d, forced %d, post-processing %d (camera setting %d), "
            "antialiasing now %d, MSAA %d",
            camera, CameraTypeOf(camera), own, forced, cd[g_urp14Force.cdPost], additional[g_urp14Force.post], *cdAa,
            *reinterpret_cast<int*>(cd + g_urp14Force.cdMsaa));
}

static void InstallUrp14ForceTaa(void* cameraData)
{
    const char* ns = "UnityEngine.Rendering.Universal";
    void* pipeline = FindClass(ns, "UniversalRenderPipeline");
    const MethodInfo* init = pipeline ? il2cpp.methodFromName(pipeline, "InitializeCameraData", 4) : nullptr;
    const MethodInfo* additional =
        pipeline ? il2cpp.methodFromName(pipeline, "InitializeAdditionalCameraData", 4) : nullptr;
    bool ok = init && !IsStub(init) && additional && !IsStub(additional);
    g_urp14Force.cdAa = FieldOffset(cameraData, "antialiasing", true, ok);
    g_urp14Force.cdPost = FieldOffset(cameraData, "postProcessEnabled", true, ok);
    g_urp14Force.cdMsaa = g_urp.desc + FieldOffset(FieldClass(cameraData, "cameraTargetDescriptor"),
                                                   "<msaaSamples>k__BackingField", true, ok);
    void* extra = FindClass(ns, "UniversalAdditionalCameraData");
    g_urp14Force.aa = FieldOffset(extra, "m_Antialiasing", false, ok);
    g_urp14Force.post = FieldOffset(extra, "m_RenderPostProcessing", false, ok);
    ok = ok && Hook(additional, reinterpret_cast<void*>(&HookedInitAdditional), &g_urp14Force.origAdditional) &&
         Hook(init, reinterpret_cast<void*>(&HookedInitCamera), &g_urp14Force.origCamera);
    g_urp14Force.installed = ok;
    Log("URP 14-16 Force TAA: %s", ok ? "available (ForceTaa)" : "unavailable");
    if (ok)
        InstallUrp14Upscale(cameraData, true);
}

// --- URP 17 Compatibility Mode (render graph off) ---
// Compatibility Mode: Unity 6.0's URP without the render graph (Shape of Dreams).
// How it works: docs/DESIGN.md, "URP 17 Compatibility Mode".
static struct
{
    Taa14Fn orig;
    bool installed;
    size_t frameData; // CameraData.frameData
    struct Recent
    {
        void* frameData;
        uint8_t* cd;
    } recent[8]; // main thread
    unsigned next;
    bool seen; // main thread: Compatibility Mode's TAA pass has run, so this game renders without the render graph
} g_compat;

static bool CompatSeen() { return g_compat.seen; }
static bool CompatUpscaleReady() { return g_urpUp.ready; }

static void CompatCameraCreated(void* frameData, uint8_t* cd)
{
    if (!g_compat.installed)
        return;
    auto* slot = std::find_if(std::begin(g_compat.recent), std::end(g_compat.recent),
                              [&](const auto& r) { return r.frameData == frameData; });
    if (slot == std::end(g_compat.recent))
        slot = &g_compat.recent[g_compat.next++ % 8];
    *slot = { frameData, cd };
    // The overlay cameras after an upscaling base camera run URP's final pass with camera data of their own: no RCAS
    // on NGX's output there either (NoFinalSharpening).
    if (g_compat.seen && g_urpUp.pending)
        *reinterpret_cast<float*>(cd + g_urpUp.cdSharpness) = 0.0f;
}

static void HookedTaa17Compat(void* cmd, void* material, uint8_t* cameraData, uint8_t* source, uint8_t* destination,
                              void* mv, const MethodInfo* method)
{
    g_compat.seen = true;
    NoteTaaPass();
    void* frameData = cameraData ? *reinterpret_cast<void**>(cameraData + g_compat.frameData) : nullptr;
    uint8_t* cd = nullptr;
    for (const auto& r : g_compat.recent)
        if (frameData && r.frameData == frameData)
            cd = r.cd;
    if (!cd || !BridgeTaaPass(cmd, cd, source, destination, mv, "URP 17 Compatibility Mode TAA"))
        g_compat.orig(cmd, material, cameraData, source, destination, mv, method);
}

static void InstallUrp17Compat(void* cameraData)
{
    const char* ns = "UnityEngine.Rendering.Universal";
    void* taa = FindClass(ns, "TemporalAA");
    const MethodInfo* execute = taa ? il2cpp.methodFromName(taa, "ExecutePass", 6) : nullptr;
    if (!execute)
        return; // a URP 17 without Compatibility Mode
    // Needs CreateCameraData's hook (Force TAA's) to find the camera data.
    bool ok = !IsStub(execute) && g_urpForce.hooked;
    g_compat.frameData = FieldOffset(FindClass(ns, "CameraData"), "frameData", true, ok);
    g_urp14.rt = FieldOffset(FindClass("UnityEngine.Rendering", "RTHandle"), "m_RT", false, ok);
    g_urp14.renderer = FieldOffset(cameraData, "renderer", false, ok);
    g_urp14.universalRenderer = FindClass(ns, "UniversalRenderer");
    g_urp14.depthCopy = OptionalOffset(g_urp14.universalRenderer, "m_DepthTexture", false);
    g_urp14.depthAttachment = DepthAttachmentOffset(g_urp14.universalRenderer, ok);
    if (!ok || !Hook(execute, reinterpret_cast<void*>(&HookedTaa17Compat), &g_compat.orig))
        return Log("URP 17 Compatibility Mode TAA: unavailable");
    g_compat.installed = true;
    Log("hooked URP 17 Compatibility Mode TAA (TemporalAA.ExecutePass): camera data through CameraData.frameData "
        "+0x%zX "
        "(D3D11 / D3D12 / Vulkan)",
        g_compat.frameData);
    InstallUrp14Upscale(cameraData, false);
}

// --- TAA on stacked cameras, and with dynamic resolution at 100% (UrpStackTaa) ---
// Dynamic resolution only counts while it scales (Shape of Dreams leaves it allowed at 100%).
// A yes that no TAA pass follows within 3 seconds and 300 grants turns this off: IL2CPP could inline the method.
// How it works: docs/DESIGN.md, "Stacked-camera TAA (UrpStackTaa)".
using CameraDataBoolFn = bool (*)(uint8_t* cd, const MethodInfo* method);
using ValidateFn = void* (*) (uint8_t* cd, bool stpRequested, const MethodInfo* method);
using UpdateVolumeFn = void (*)(void* camera, uint8_t* additional, const MethodInfo* method);
constexpr int kRenderTypeBase = 0, kRenderTypeOverlay = 1, kCameraFilterStp = 3;
static struct
{
    CameraDataBoolFn orig;
    ValidateFn origValidate;
    UpdateVolumeFn origVolume;
    size_t volumeMask;     // UniversalAdditionalCameraData.m_VolumeLayerMask
    void* postOverlayBase; // main thread: base camera of the last overlay seen running post-processing
    bool installed;
    std::atomic<bool> broken;
    size_t post, history, renderType, scaling, filter, renderer, aa, msaa; // UniversalCameraData / CameraData (14)
    size_t resolveFinal;   // UniversalCameraData.resolveFinalTarget, optional
    size_t rendererPost;   // UniversalRenderer.m_PostProcess (URP 17.0-17.2) / m_PostProcessPassRenderGraph, optional
    uint8_t* baseRenderer; // main thread: renderer of the last base camera data asked
    uint8_t* lentTo;       // main thread: renderer holding the base renderer's post-processing (LendPost)
    size_t scale;          // UniversalCameraData.renderScale (log)
    void* universalRenderer;
    Managed allowDynamic, widthScale, heightScale;
    void* baseCamera;  // main thread: camera of the last base camera data asked
    void* overlays[8]; // main thread: cameras seen as stacked overlays (compared, never dereferenced)
    unsigned nextOverlay;
} g_stack;

static void RememberOverlay(void* camera)
{
    if (std::find(std::begin(g_stack.overlays), std::end(g_stack.overlays), camera) != std::end(g_stack.overlays))
        return;
    g_stack.overlays[g_stack.nextOverlay++ % 8] = camera;
}

// A UI camera on a renderer without a post-processing object sent the low-res frame out through the plain final blit
// (Deep Rock Survivor, shapez 2).
// How it works: docs/DESIGN.md, "Lending post-processing to a stack's last camera".
static void LendPost(uint8_t* cd)
{
    if (!g_up17.pending || g_stack.lentTo || g_stack.rendererPost == kNoField || g_stack.resolveFinal == kNoField ||
        !cd[g_stack.resolveFinal] || !Upscale17(cd) || !il2cpp.wbarrierSetField)
        return;
    auto* renderer = *reinterpret_cast<uint8_t**>(cd + g_stack.renderer);
    uint8_t* base = g_stack.baseRenderer;
    if (!renderer || !base || renderer == base || ObjectClass(renderer) != g_stack.universalRenderer ||
        ObjectClass(base) != g_stack.universalRenderer)
        return;
    auto** slot = reinterpret_cast<void**>(renderer + g_stack.rendererPost);
    void* post = *reinterpret_cast<void**>(base + g_stack.rendererPost);
    if (*slot || !post)
        return;
    il2cpp.wbarrierSetField(renderer, slot, post);
    g_stack.lentTo = renderer;
    g_rg.retype = g_rg.retype || !D3D11Renderer(); // the FSR pass, now in this graph, out of native render passes
    *reinterpret_cast<float*>(cd + g_up17.cdSharpness) = 0.0f; // its own data, from the asset; see NoFinalSharpening
    static bool logged;                                        // main thread
    if (!logged && (logged = true))
        Log("URP TAA upscaling: the stack's last camera %p has no post-processing on its renderer, lent the base "
            "camera's "
            "for its final pass",
            *reinterpret_cast<void**>(cd + g_urp.camera));
}

static void ReturnLentPost()
{
    if (!g_stack.lentTo)
        return;
    *reinterpret_cast<void**>(g_stack.lentTo + g_stack.rendererPost) = nullptr;
    g_stack.lentTo = nullptr;
}

static unsigned OverlaysSeen()
{
    return static_cast<unsigned>(std::min<size_t>(g_stack.nextOverlay, std::size(g_stack.overlays)));
}

static bool IsStackOverlay(void* camera)
{
    return camera &&
           std::find(std::begin(g_stack.overlays), std::end(g_stack.overlays), camera) != std::end(g_stack.overlays);
}

static bool HookedIsTemporalAAEnabled(uint8_t* cd, const MethodInfo* method)
{
    bool on = g_stack.orig(cd, method);
    if (!cd)
        return on;
    int type = *reinterpret_cast<int*>(cd + g_stack.renderType);
    void* camera = *reinterpret_cast<void**>(cd + g_urp.camera);
    // An overlay's camera data first carries the base camera (URP sets its own camera after the first setup step).
    if (type == kRenderTypeBase)
    {
        g_stack.baseCamera = camera, g_stack.baseRenderer = *reinterpret_cast<uint8_t**>(cd + g_stack.renderer);
        ReturnLentPost(); // the stack's graphs are done when the next frame starts
        if (camera && camera == g_taaOnlyCamera)
            cd[g_stack.post] = 1; // URP has just copied the camera's own setting (off); kept for the whole frame
    }
    else if (camera && camera != g_stack.baseCamera)
    {
        RememberOverlay(camera);
        LendPost(cd);
        if (cd[g_stack.post])
            g_stack.postOverlayBase = g_stack.baseCamera;
    }
    if (on || type != kRenderTypeBase || !g_opt.urpStackTaa || !g_opt.taa || g_stack.broken)
        return on;
    if (*reinterpret_cast<int*>(cd + g_stack.aa) != kUrpTaa || !cd[g_stack.post] ||
        !*reinterpret_cast<void**>(cd + g_stack.history) || *reinterpret_cast<int*>(cd + g_stack.msaa) > 1)
        return false;
    if (*reinterpret_cast<int*>(cd + g_stack.scaling) == kScalingUpscale &&
        *reinterpret_cast<int*>(cd + g_stack.filter) == kCameraFilterStp)
        return false;
    auto* renderer = *reinterpret_cast<uint8_t**>(cd + g_stack.renderer);
    if (!renderer || ObjectClass(renderer) != g_stack.universalRenderer)
        return false; // motion vectors: UniversalRenderer
    if (camera && CallManaged<bool>(g_stack.allowDynamic, camera))
    {
        float w = g_stack.widthScale.found() ? CallManaged<float>(g_stack.widthScale) : 1.0f;
        float h = g_stack.heightScale.found() ? CallManaged<float>(g_stack.heightScale) : 1.0f;
        if (w < 0.999f || h < 0.999f)
        {
            static bool logged; // main thread
            if (!logged && (logged = true))
                Log("URP stacked-camera TAA: camera %p's dynamic resolution is scaling (%.2f x %.2f), TAA stays off "
                    "while it "
                    "does; turn the game's dynamic resolution off",
                    camera, w, h);
            return false;
        }
    }
    ULONGLONG now = GetTickCount64();
    if (!g_taaPassStart)
        g_taaPassStart = now;
    else if (++g_taaPassGrants > 300 && now - g_taaPassStart > 3000)
    {
        g_stack.broken = true;
        Log("URP stacked-camera TAA: off, no TAA pass followed for 3 s (IsTemporalAAEnabled inlined into its "
            "callers?)");
        return false;
    }
    static bool logged; // main thread
    if (!logged && (logged = true))
        Log("URP stacked-camera TAA: allowed on camera %p (URP turned it off: overlay cameras stacked on it, or "
            "dynamic "
            "resolution allowed at 100%%)",
            camera);
    return true;
}

// With two or more overlays URP freed the base camera's TAA history every frame (shapez 2).
// How it works: docs/DESIGN.md, "Overlay cameras and the base camera's TAA history".
static void (*g_origUpdateHistory)(void* renderer, uint8_t* cd, const MethodInfo* method);

static void HookedUpdateCameraHistory(void* renderer, uint8_t* cd, const MethodInfo* method)
{
    // Each camera of a stack once (main thread): which one runs URP's final pass, where TAA upscaling's FSR pass is.
    static void* seen[8];
    void* camera = cd ? *reinterpret_cast<void**>(cd + g_urp.camera) : nullptr;
    void** slot = std::find(std::begin(seen), std::end(seen), camera);
    if (camera && slot == std::end(seen))
        slot = std::find(std::begin(seen), std::end(seen), nullptr);
    if (camera && renderer && slot != std::end(seen) && *slot != camera && (*slot = camera))
    {
        auto* r = static_cast<uint8_t*>(renderer);
        char name[64];
        Log("URP camera %p '%s': %s, final target %d, scaling %d, filter %d, render scale %.2f, post-processing %d, "
            "renderer %s%s",
            camera, CameraName(camera, name),
            *reinterpret_cast<int*>(cd + g_stack.renderType) == kRenderTypeOverlay ? "overlay" : "base",
            g_stack.resolveFinal != kNoField ? cd[g_stack.resolveFinal] : -1,
            *reinterpret_cast<int*>(cd + g_stack.scaling), *reinterpret_cast<int*>(cd + g_stack.filter),
            g_stack.scale != kNoField ? *reinterpret_cast<float*>(cd + g_stack.scale) : 0.0f, cd[g_stack.post],
            il2cpp.classGetName(ObjectClass(renderer)),
            g_stack.rendererPost == kNoField                      ? ""
            : *reinterpret_cast<void**>(r + g_stack.rendererPost) ? " with post-processing passes"
                                                                  : " WITHOUT post-processing passes");
    }
    if (g_opt.urpStackTaa && !g_stack.broken && cd &&
        *reinterpret_cast<int*>(cd + g_stack.renderType) == kRenderTypeOverlay)
        return;
    g_origUpdateHistory(renderer, cd, method);
}

// Overlay cameras inherit the base camera's antialiasing, so with TAA on the base camera URP warns every 60 frames that
// the overlay cannot run it. The overlay never needs TAA: the base camera's covers what is under it.
static void* HookedValidateAndWarn(uint8_t* cd, bool stpRequested, const MethodInfo* method)
{
    if (g_opt.urpStackTaa && cd && *reinterpret_cast<int*>(cd + g_stack.renderType) == kRenderTypeOverlay)
        return nullptr;
    return g_stack.origValidate(cd, stpRequested, method);
}

// Force TAA: a base camera with post-processing off under an overlay that runs it (Nuclear Option's
// 'postProcessingRenderer' on 'Main Camera') has no TAA pass. It gets post-processing for TAA alone: no volume reaches
// it (layer mask 0 while URP updates its volumes, so the overlay's effects are not applied twice), and
// HookedIsTemporalAAEnabled turns its post-processing on. How it works: docs/DESIGN.md, "TAA-only post-processing".
static void HookedUpdateVolumeFramework(void* camera, uint8_t* additional, const MethodInfo* method)
{
    bool urp14 = g_urp14Force.installed;
    size_t ownPost = urp14 ? g_urp14Force.post : g_urpForce.ownPost;
    bool taaOnly = camera && additional && camera == g_stack.postOverlayBase && (urp14 || g_urpForce.fields) &&
                   !additional[ownPost] && g_opt.forceTaa && g_opt.taa && g_opt.urpStackTaa && !g_disabled &&
                   !g_stack.broken && CanForceTaa() && !CompatSeen() && (urp14 ? Taa14Renderer() : TaaRenderer(false));
    if (taaOnly && g_taaOnlyCamera != camera)
    {
        char name[64];
        Log("URP Force TAA: camera '%s' has no post-processing of its own under an overlay that has it: "
            "post-processing for TAA alone, no volumes",
            CameraName(camera, name));
    }
    if (taaOnly)
        g_taaOnlyCamera = camera;
    else if (camera == g_taaOnlyCamera)
        g_taaOnlyCamera = nullptr;
    int* mask = taaOnly ? reinterpret_cast<int*>(additional + g_stack.volumeMask) : nullptr;
    int own = mask ? *mask : 0;
    if (mask)
        *mask = 0;
    g_stack.origVolume(camera, additional, method);
    if (mask)
        *mask = own;
}

// `structData`: URP 14-16's CameraData struct (Darkest Dungeon II: overlay cameras stacked in fights)
static void InstallUrpStackTaa(void* cameraData, bool structData)
{
    const char* ns = "UnityEngine.Rendering.Universal";
    const MethodInfo* enabled = il2cpp.methodFromName(cameraData, "IsTemporalAAEnabled", 0);
    bool ok = enabled && !IsStub(enabled);
    g_stack.post = FieldOffset(cameraData, "postProcessEnabled", structData, ok);
    g_stack.history = OptionalOffset(cameraData, "taaHistory", structData);
    if (g_stack.history == kNoField) // URP 14-16
        g_stack.history = FieldOffset(cameraData, "taaPersistentData", structData, ok);
    g_stack.renderType = FieldOffset(cameraData, "renderType", structData, ok);
    g_stack.scaling = FieldOffset(cameraData, "imageScalingMode", structData, ok);
    g_stack.filter = FieldOffset(cameraData, "upscalingFilter", structData, ok);
    g_stack.renderer = FieldOffset(cameraData, "renderer", structData, ok);
    g_stack.aa = FieldOffset(cameraData, "antialiasing", structData, ok);
    g_stack.msaa = g_urp.desc + FieldOffset(FieldClass(cameraData, "cameraTargetDescriptor"),
                                            "<msaaSamples>k__BackingField", true, ok);
    g_stack.resolveFinal = OptionalOffset(cameraData, "resolveFinalTarget", structData);
    g_stack.universalRenderer = FindClass(ns, "UniversalRenderer");
    g_stack.rendererPost =
        g_stack.universalRenderer ? OptionalOffset(g_stack.universalRenderer, "m_PostProcess", false) : kNoField;
    if (g_stack.rendererPost == kNoField && g_stack.universalRenderer) // URP 17.3+ (shapez 2)
        g_stack.rendererPost = OptionalOffset(g_stack.universalRenderer, "m_PostProcessPassRenderGraph", false);
    g_stack.allowDynamic = FindManaged("UnityEngine", "Camera", "get_allowDynamicResolution", 0,
                                       "UnityEngine.Camera::get_allowDynamicResolution");
    g_stack.widthScale = FindManaged("UnityEngine", "ScalableBufferManager", "get_widthScaleFactor", 0,
                                     "UnityEngine.ScalableBufferManager::get_widthScaleFactor");
    g_stack.heightScale = FindManaged("UnityEngine", "ScalableBufferManager", "get_heightScaleFactor", 0,
                                      "UnityEngine.ScalableBufferManager::get_heightScaleFactor");
    ok = ok && g_stack.universalRenderer &&
         Hook(enabled, reinterpret_cast<void*>(&HookedIsTemporalAAEnabled), &g_stack.orig);
    g_stack.installed = ok;
    Log("URP stacked-camera TAA: %s", ok ? "available (UrpStackTaa)" : "unavailable");
    void* taa = FindClass(ns, "TemporalAA");
    const MethodInfo* validate = ok && taa ? il2cpp.methodFromName(taa, "ValidateAndWarn", 2) : nullptr;
    if (validate && !IsStub(validate))
        Hook(validate, reinterpret_cast<void*>(&HookedValidateAndWarn), &g_stack.origValidate);
    void* renderer = g_stack.universalRenderer;
    g_stack.scale = OptionalOffset(cameraData, "renderScale", structData);
    const MethodInfo* history = ok && renderer ? il2cpp.methodFromName(renderer, "UpdateCameraHistory", 1) : nullptr;
    if (history && !IsStub(history) &&
        Hook(history, reinterpret_cast<void*>(&HookedUpdateCameraHistory), &g_origUpdateHistory))
        Log("URP stacked-camera TAA: overlay cameras leave the base camera's history alone (UpdateCameraHistory)");
    void* pipeline = FindClass(ns, "UniversalRenderPipeline");
    void* extra = FindClass(ns, "UniversalAdditionalCameraData");
    const MethodInfo* volume =
        ok && (!structData || g_urp14Force.installed) && pipeline && extra
            ? il2cpp.methodFromName(pipeline, "UpdateVolumeFramework", 2)
            : nullptr;
    bool volumeOk = volume && !IsStub(volume);
    g_stack.volumeMask = volumeOk ? FieldOffset(extra, "m_VolumeLayerMask", false, volumeOk) : kNoField;
    if (volumeOk &&
        Hook(volume, reinterpret_cast<void*>(&HookedUpdateVolumeFramework), &g_stack.origVolume))
        Log("URP stacked-camera TAA: a base camera without post-processing under an overlay with it gets "
            "post-processing for TAA alone with Force TAA (UpdateVolumeFramework)");
}

// --- Stacked UI at output resolution (UrpOverlayUi) ---
// A canvas whose camera does not map world units to screen pixels is left alone (shapez 2's HUD camera lost its whole
// HUD). How it works: docs/DESIGN.md, "Stacked UI at output resolution (UrpOverlayUi)".
static struct
{
    size_t canvas; // CanvasScaler.m_Canvas
    Managed isRoot, getMode, setMode, getCamera, getOrder, setOrder, getLayer, layerValue;
    Managed orthographic, orthographicSize, pixelHeight; // the UI camera's
    void* origHandle;
    bool installed;
    struct Entry
    {
        void* canvas;
        uintptr_t handle;
        int order;
    } entries[64]; // main thread
} g_ui;
constexpr int kCanvasOverlay = 0, kCanvasCamera = 1;

static void PreCanvasScalerHandle(void* scaler, void*, void*, void*)
{
    void* canvas = scaler ? *reinterpret_cast<void**>(static_cast<uint8_t*>(scaler) + g_ui.canvas) : nullptr;
    if (!canvas)
        return;
    bool want = g_opt.urpOverlayUi && !g_disabled && g_lastUpscaleTick && GetTickCount64() - g_lastUpscaleTick < 1000;
    auto* e = std::find_if(std::begin(g_ui.entries), std::end(g_ui.entries),
                           [&](const auto& x) { return x.canvas == canvas; });
    if (e != std::end(g_ui.entries))
    {
        int mode = CallManaged<int>(g_ui.getMode, canvas);
        if (want && mode == kCanvasOverlay)
            return;
        if (mode == kCanvasOverlay)
            CallManaged<void>(g_ui.setMode, canvas, kCanvasCamera);
        CallManaged<void>(g_ui.setOrder, canvas, e->order);
        il2cpp.gchandleFree(e->handle);
        *e = {};
        if (!want)
            return; // else the game put it back in camera mode itself: switched again below
    }
    void* camera =
        want && CallManaged<bool>(g_ui.isRoot, canvas) && CallManaged<int>(g_ui.getMode, canvas) == kCanvasCamera
            ? CallManaged<void*>(g_ui.getCamera, canvas)
            : nullptr;
    if (!IsStackOverlay(camera))
        return;
    bool ortho = CallManaged<bool>(g_ui.orthographic, camera);
    float size = CallManaged<float>(g_ui.orthographicSize, camera),
          half = 0.5f * static_cast<float>(CallManaged<int>(g_ui.pixelHeight, camera));
    if (!ortho || fabsf(size - half) > 0.02f * half)
    {
        static void* refused[8]; // main thread: each canvas logged once
        if (std::find(std::begin(refused), std::end(refused), canvas) == std::end(refused))
        {
            if (auto* r = std::find(std::begin(refused), std::end(refused), nullptr); r != std::end(refused))
                *r = canvas;
            Log("URP stacked UI: canvas %p left at render scale: its camera does not map world units to pixels "
                "(orthographic "
                "%d, size %.2f for %.0f px half height), as Screen Space - Overlay it would lose its layout",
                canvas, ortho, size, half);
        }
        return;
    }
    auto* slot =
        std::find_if(std::begin(g_ui.entries), std::end(g_ui.entries), [](const auto& x) { return !x.canvas; });
    if (slot == std::end(g_ui.entries))
        return;
    int order = CallManaged<int>(g_ui.getOrder, canvas);
    int layer = CallManaged<int>(g_ui.layerValue, CallManaged<int>(g_ui.getLayer, canvas));
    *slot = { canvas, il2cpp.gchandleNew(canvas, false), order };
    CallManaged<void>(g_ui.setMode, canvas, kCanvasOverlay);
    CallManaged<void>(g_ui.setOrder, canvas, std::clamp(layer * 1000 + order, -32768, 32767));
    static int logged; // main thread
    if (logged < 8 && ++logged)
        Log("URP stacked UI: canvas %p (order %d, sorting layer value %d) drawn at output size as Screen Space - "
            "Overlay",
            canvas, order, layer);
}

static void InstallUrpOverlayUi()
{
    void* scaler = FindClass("UnityEngine.UI", "CanvasScaler");
    const MethodInfo* handle = scaler ? il2cpp.methodFromName(scaler, "Handle", 0) : nullptr;
    if (!handle)
        return; // no uGUI in this game
    bool ok = !IsStub(handle) && g_stack.installed && il2cpp.gchandleNew && il2cpp.gchandleFree;
    g_ui.canvas = FieldOffset(scaler, "m_Canvas", false, ok);
    // C# wrappers only: Unity 6's engine bindings behind them take the native object, not the managed one.
    auto canvasCall = [](const char* name, int params)
    { return FindManaged("UnityEngine", "Canvas", name, params, nullptr); };
    g_ui.isRoot = canvasCall("get_isRootCanvas", 0);
    g_ui.getMode = canvasCall("get_renderMode", 0);
    g_ui.setMode = canvasCall("set_renderMode", 1);
    g_ui.getCamera = canvasCall("get_worldCamera", 0);
    g_ui.getOrder = canvasCall("get_sortingOrder", 0);
    g_ui.setOrder = canvasCall("set_sortingOrder", 1);
    g_ui.getLayer = canvasCall("get_sortingLayerID", 0);
    g_ui.layerValue = FindManaged("UnityEngine", "SortingLayer", "GetLayerValueFromID", 1, nullptr);
    g_ui.orthographic =
        FindManaged("UnityEngine", "Camera", "get_orthographic", 0, "UnityEngine.Camera::get_orthographic");
    g_ui.orthographicSize =
        FindManaged("UnityEngine", "Camera", "get_orthographicSize", 0, "UnityEngine.Camera::get_orthographicSize");
    g_ui.pixelHeight =
        FindManaged("UnityEngine", "Camera", "get_pixelHeight", 0, "UnityEngine.Camera::get_pixelHeight");
    for (const Managed* m :
         { &g_ui.isRoot, &g_ui.getMode, &g_ui.setMode, &g_ui.getCamera, &g_ui.getOrder, &g_ui.setOrder, &g_ui.getLayer,
           &g_ui.layerValue, &g_ui.orthographic, &g_ui.orthographicSize, &g_ui.pixelHeight })
        ok = ok && m->found();
    ok = ok && PreHook(handle, &PreCanvasScalerHandle, &g_ui.origHandle);
    g_ui.installed = ok;
    Log("URP stacked UI at output size: %s", ok ? "available (UrpOverlayUi)" : "unavailable");
}

void InstallUrpHooks()
{
    const char* ns = "UnityEngine.Rendering.Universal";
    void* cameraData = FindClass(ns, "UniversalCameraData");
    void* textureHandle = FindClass("UnityEngine.Rendering.RenderGraphModule", "TextureHandle");
    if (!cameraData || !textureHandle || !il2cpp.classValueSize)
    { // no URP render graph (Unity 6)
        if (!FindClass(ns, "UniversalRenderPipeline"))
        {
            // LWRP (Unity 2018-2019, URP's predecessor): no TAA, jitter or motion vectors, as URP before 14.
            if (FindClass("UnityEngine.Experimental.Rendering.LightweightPipeline", "LightweightRenderPipeline") ||
                FindClass("UnityEngine.Rendering.LWRP", "LightweightRenderPipeline"))
                return g_found.urp = 13, Log("LWRP found: no TAA, jitter or motion vectors to bridge, URP paths off");
            return Log("URP not present, URP paths off");
        }
        g_found.urp = 1;
        void* oldCameraData = FindClass(ns, "CameraData");
        if (!oldCameraData)
            return Log("URP found but without CameraData, URP paths off");
        ResolveAsset();
        return InstallUrp14Taa(oldCameraData);
    }
    g_found.urp = 17;
    bool ok = ResolveCameraData(cameraData, false);
    g_urp.toRt = FindHandleToRenderTexture(textureHandle);
    uint32_t align = 0;
    g_urp.handleSize = il2cpp.classValueSize(textureHandle, &align);
    if (!ok || !g_urp.toRt || (g_urp.handleSize != 8 && g_urp.handleSize != 16))
        return Log("URP found but its camera data / TextureHandle changed (%d bytes), URP paths off", g_urp.handleSize);
    InstallUrpStp();
    ResolveAsset();
    bool graph = InstallUrpTaa();
    if (graph)
        ResolveMotionData(), InstallInstanceMotion();
    void* taa = FindClass(ns, "TemporalAA");
    bool compat = taa && il2cpp.methodFromName(taa, "ExecutePass", 6); // Unity 6.0: Compatibility Mode's TAA pass
    if (graph || compat)
        InstallUrpForceTaa(cameraData);
    if (graph)
        InstallUrp17Upscale(cameraData);
    if (compat)
        InstallUrp17Compat(cameraData);
    if (graph || g_compat.installed)
        InstallUrpStackTaa(cameraData, false), InstallUrpOverlayUi();
}

bool UrpStpHooked() { return g_stp.origRecord != nullptr; }
bool Urp17TaaHooked() { return g_urpTaa.origRecord != nullptr; }
bool UrpTaaHooked() { return g_urpTaa.origRecord != nullptr || g_urp14.orig != nullptr || g_compat.orig != nullptr || KuroTaaHooked(); }
bool UrpStackTaaAvailable() { return g_stack.installed && !g_stack.broken; }
bool UrpOverlayUiAvailable() { return g_ui.installed; }
// TAA upscaling: URP 14-16 on D3D11 / D3D12 / Vulkan, URP 17 on D3D11 (D3D12 / Vulkan with the FSR pass's
// attachment). The same renderer the gates use (SystemInfo under Wine), as the main thread found it; unknown until URP
// has set up a camera.
bool UrpUpscaleAvailable()
{
    int renderer = g_urpRenderer;
    bool d3d11 = renderer == kRendererD3D11;
    bool other = renderer == kRendererD3D12 || renderer == kRendererVulkan;
    return (g_urpUp.ready && (d3d11 || other)) || (g_up17.ready && (d3d11 || (other && Up17Attachment())));
}
bool UrpForceTaaAvailable() { return g_urpForce.hooked || g_urp14Force.origCamera != nullptr || KuroForceTaaAvailable(); }
