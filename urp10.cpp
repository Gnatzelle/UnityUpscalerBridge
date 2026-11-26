// urp10.cpp: URP 10-13 Force TAA (before URP 14 there is no TAA of URP's own).
#include "unity.h"

// --- URP 10-13 Force TAA (Neon White, URP 10): no TAA, jitter or motion vectors of URP's own ---
// The bridge's own TAA as on the built-in pipeline. InitializeCameraData reads camera.projectionMatrix into the camera
// data, so the main camera is jittered right before it and given back at EndCameraRendering (FOV changes by the game
// keep working); after it, the camera data asks for a depth texture and the game's own AA (FXAA / SMAA) is off. Before
// URP's post-processing (PostProcessPass.Execute), its source and the depth texture are blitted into textures of ours,
// camera motion is rebuilt from depth (objects moving on their own get none), NGX runs, and its result is blitted back,
// so bloom and grading follow as before. Cameras with post-processing only (the hook point); D3D11 / D3D12 (the
// rebuild).
static struct
{
    void (*origInit)(void* camera, uint8_t* additional, bool resolve, uint8_t* cd, const MethodInfo* method);
    void (*origExecute)(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method);
    void* origEnd; // PreHook trampoline
    size_t cdPost, cdDepth, cdAa, cdHdr, cdProj, rdCamera, addPost, source, srcId, srcRtid, ppDesc, descW, descH;
    bool srcIsRti;           // PostProcessPass.m_Source is a RenderTargetIdentifier, not a RenderTargetHandle
    size_t cdRenderer, rdCd; // CameraData.renderer; RenderingData.cameraData
    size_t cdMsaa;           // CameraData.cameraTargetDescriptor.msaaSamples
    uint8_t* additional;     // main thread: the view camera's UniversalAdditionalCameraData, for the pass log
    const MethodInfo *execute, *rtiFromId;
    Managed main, setProj, setNonJittered, reset, pixelW, pixelH, ortho;
    Managed target, mask, name, frameCount, nearClip, farClip, fov, type; // choosing (and logging) the view camera
    void *view, *best; // main thread: the camera reaching the screen (last frame's pick), this frame's candidate
    int bestScore, viewFrame;
    int depthId;
    bool hooked;
    // main thread
    void* camera; // jittered by InitializeCameraData, given back at EndCameraRendering
    float jx, jy; // pixels at the camera's own size (jw x jh)
    uint32_t jw, jh;
    unsigned index;
    bool hdr;
    void *in, *out, *depth, *mvDummy, *cmd;
    uintptr_t inHandle, outHandle, depthHandle, mvHandle, cmdHandle;
    uint32_t texW, texH;
} g_u10;

static int CameraTypeU10(void* camera) { return CallManaged<int>(g_u10.type, camera); } // Game = 1

static Rti RtiOfId(int nameId)
{
    Rti r {};
    reinterpret_cast<void (*)(Rti*, int, const MethodInfo*)>(Code(g_u10.rtiFromId))(&r, nameId, g_u10.rtiFromId);
    return r;
}

static void U10GiveBack()
{ // the camera's own projection again
    if (Alive(g_u10.camera))
        CallManaged<void>(g_u10.reset, g_u10.camera);
    g_u10.camera = nullptr;
}

static void PreU10End(void*, void* camera, void*, void*)
{
    if (camera && camera == g_u10.camera)
        U10GiveBack();
}

// Each game camera URP sets up, once (main thread): what the view camera was chosen from.
static void U10LogCamera(void* camera, uint8_t* additional, void* main)
{
    static void* seen[16];
    static unsigned count;
    for (unsigned i = 0; i < count; i++)
        if (seen[i] == camera)
            return;
    if (count == _countof(seen))
        return;
    seen[count++] = camera;
    char name[64];
    Ascii(CallManaged<void*>(g_u10.name, camera), name, sizeof name);
    int layers = 0;
    for (auto mask = static_cast<uint32_t>(CallManaged<int>(g_u10.mask, camera)); mask; mask &= mask - 1)
        layers++;
    Log("URP 10-13 TAA: camera '%s'%s, %s, %d layers, near %.2f far %.1f fov %.1f%s, post-processing %d", name,
        camera == main ? " (MainCamera)" : "",
        CallManaged<void*>(g_u10.target, camera) ? "into a texture" : "to the screen", layers,
        CallManaged<float>(g_u10.nearClip, camera), CallManaged<float>(g_u10.farClip, camera),
        CallManaged<float>(g_u10.fov, camera), CallManaged<bool>(g_u10.ortho, camera) ? " orthographic" : "",
        additional ? additional[g_u10.addPost] : -1);
}

// The camera whose image reaches the screen: of the cameras drawing to it, the one that drew the most layers last
// frame, MainCamera breaking a tie. The tag alone picked an off-screen camera in COCOON (near 80, far 125, FOV 20).
static bool U10IsView(void* camera, uint8_t* additional, void* main)
{
    int frame = CallManaged<int>(g_u10.frameCount);
    if (frame != g_u10.viewFrame)
    {
        if (g_u10.best && g_u10.best != g_u10.view)
        {
            static unsigned logged; // main thread
            char name[64];
            Ascii(CallManaged<void*>(g_u10.name, g_u10.best), name, sizeof name);
            if (logged++ < 16)
                Log("URP 10-13 TAA: view camera '%s' (draws to the screen, most layers)", name);
        }
        g_u10.view = g_u10.best, g_u10.best = nullptr, g_u10.bestScore = -1, g_u10.viewFrame = frame;
    }
    if (!CallManaged<void*>(g_u10.target, camera))
    {
        // Layers first; on a tie the camera with post-processing of its own (turning it on for another risks grading
        // twice: POSTAL's MainCamera 'WorldCamera' had none, its 'Camera' had), then MainCamera.
        int score = 0;
        for (auto mask = static_cast<uint32_t>(CallManaged<int>(g_u10.mask, camera)); mask; mask &= mask - 1)
            score += 4;
        if (additional && additional[g_u10.addPost])
            score += 2;
        if (camera == main)
            score++;
        if (score > g_u10.bestScore)
            g_u10.best = camera, g_u10.bestScore = score;
    }
    return g_u10.view ? camera == g_u10.view : false; // the first frame only looks
}

// Whether the camera's renderer has a post-processing pass to run NGX in: URP 10's ForwardRenderer.m_PostProcessPass,
// or URP 12's UniversalRenderer.m_PostProcessPasses (a struct) .m_PostProcessPass. Looked up on the renderer's own
// class (main thread; one renderer class per game in practice, re-resolved if it changes).
static bool U10RendererHasPost(uint8_t* renderer)
{
    static void* klass;
    static size_t direct = kNoField, passes = kNoField, inner = kNoField;
    if (!renderer)
        return false;
    if (ObjectClass(renderer) != klass)
    {
        klass = ObjectClass(renderer);
        direct = OptionalOffset(klass, "m_PostProcessPass", false);
        passes = OptionalOffset(klass, "m_PostProcessPasses", false);
        void* passesClass = passes != kNoField ? FieldClass(klass, "m_PostProcessPasses") : nullptr;
        inner = passesClass ? OptionalOffset(passesClass, "m_PostProcessPass", true) : kNoField;
    }
    if (direct != kNoField)
        return *reinterpret_cast<void**>(renderer + direct) != nullptr;
    if (passes != kNoField && inner != kNoField)
        return *reinterpret_cast<void**>(renderer + passes + inner) != nullptr;
    return false;
}

// What the view camera draws, once: its stacked cameras and its renderer's passes in order (COCOON: our write never
// reached the screen; something later replaces the image). Main thread, at the PostProcessPass hook.
static void U10LogPasses(uint8_t* cd, uint8_t* additional)
{
    static bool done;
    if (done || !cd)
        return;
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
    bool stack = list(additional, "m_Cameras",
                      [](uint8_t* camera)
                      {
                          char name[64];
                          Ascii(CallManaged<void*>(g_u10.name, camera), name, sizeof name);
                          strcat_s(line, *line ? ", " : ""), strcat_s(line, name);
                      });
    Log("URP 10-13 TAA: view camera's stack: %s", !stack ? "?" : *line ? line : "none");
    line[0] = 0;
    auto* renderer = *reinterpret_cast<uint8_t**>(cd + g_u10.cdRenderer);
    static size_t eventOff;
    eventOff = kNoField;
    bool passes = list(renderer, "m_ActiveRenderPassQueue",
                       [](uint8_t* pass)
                       {
                           if (eventOff == kNoField)
                               eventOff = OptionalOffset(ObjectClass(pass), "<renderPassEvent>k__BackingField", false);
                           char item[96];
                           sprintf_s(item, "%s%s(%d)", *line ? ", " : "", il2cpp.classGetName(ObjectClass(pass)),
                                     eventOff != kNoField ? *reinterpret_cast<int*>(pass + eventOff) : -1);
                           strcat_s(line, item);
                       });
    Log("URP 10-13 TAA: view camera's renderer %s, passes: %s",
        renderer ? il2cpp.classGetName(ObjectClass(renderer)) : "?",
        !passes ? "?"
        : *line ? line
                : "none");
}

static void HookedU10Init(void* camera, uint8_t* additional, bool resolve, uint8_t* cd, const MethodInfo* method)
{
    if (g_u10.camera)
        U10GiveBack(); // an EndCameraRendering that never came
    bool want = camera && additional && g_opt.forceTaa && g_opt.taa && !g_disabled &&
                (Renderer() == kRendererD3D11 || Renderer() == kRendererD3D12) && CameraTypeU10(camera) == 1 /* Game */;
    // Why the view camera is left alone, once each: the log is all a remote report has
    auto skip = [&](int why, const char* text)
    {
        static bool told[3]; // main thread
        if (!told[why] && (told[why] = true))
            Log("URP 10-13 TAA: %s", text);
        want = false;
    };
    if (want)
    {
        void* main = CallManaged<void*>(g_u10.main);
        U10LogCamera(camera, additional, main);
        want = U10IsView(camera, additional, main);
    }
    // The rebuild reconstructs positions through a perspective projection: an orthographic camera (2D games) is left
    // alone
    if (want && CallManaged<bool>(g_u10.ortho, camera))
        skip(1, "the view camera is orthographic (2D), not supported");
    float p[16] = {};
    if (want)
    {
        g_u10.jw = static_cast<uint32_t>(CallManaged<int>(g_u10.pixelW, camera));
        g_u10.jh = static_cast<uint32_t>(CallManaged<int>(g_u10.pixelH, camera));
        want = g_u10.jw && g_u10.jh;
    }
    if (want)
    {
        GetMatrix(g_ppMv.getProj, camera, p);
        CallManaged<void>(g_u10.setNonJittered, camera, p);
        unsigned i = ++g_u10.index % 16 + 1;
        g_u10.jx = Halton(i, 2) - 0.5f, g_u10.jy = Halton(i, 3) - 0.5f;
        float jittered[16];
        memcpy(jittered, p, sizeof p);
        jittered[8] += 2.0f * g_u10.jx / static_cast<float>(g_u10.jw); // m02, m12
        jittered[9] += 2.0f * g_u10.jy / static_cast<float>(g_u10.jh);
        CallManaged<void>(g_u10.setProj, camera, jittered);
        PpCaptureMatrices(camera); // jittered and not, and the view: the rebuild's
        g_u10.camera = camera, g_u10.additional = additional;
    }
    g_u10.origInit(camera, additional, resolve, cd, method);
    if (!want || !cd)
        return;
    if (!cd[g_u10.cdPost])
    {
        // No post-processing on the camera (COCOON): PostProcessPass, where NGX runs, would never execute. Turned on
        // when the renderer has the pass; with no effects of the game's own in its volumes it changes little.
        bool pass = U10RendererHasPost(*reinterpret_cast<uint8_t**>(cd + g_u10.cdRenderer));
        static bool told; // main thread
        if (!told && (told = true))
            Log("URP 10-13 TAA: the main camera has no post-processing; %s",
                pass ? "turned on for it, NGX runs in its pass"
                     : "its renderer has no post-processing pass, not supported");
        if (!pass)
        {
            memcpy(cd + g_u10.cdProj, p, sizeof p); // the camera data took the jittered one
            return U10GiveBack();
        }
        cd[g_u10.cdPost] = 1;
    }
    cd[g_u10.cdDepth] = 1; // _CameraDepthTexture, for the rebuild
    // TAA with MSAA still on: the edges were already smoothed and NGX added little (COCOON?). One sample, as Force TAA
    // does elsewhere; the camera target is sized from this descriptor in the renderer's Setup, after this call.
    int* msaa = reinterpret_cast<int*>(cd + g_u10.cdMsaa);
    static bool toldMsaa; // main thread
    if (!toldMsaa && (toldMsaa = true))
        Log("URP 10-13 TAA: view camera MSAA %dx%s", *msaa, *msaa > 1 ? ", turned off (TAA instead)" : "");
    if (*msaa > 1)
        *msaa = 1;
    *reinterpret_cast<int*>(cd + g_u10.cdAa) = 0; // AntialiasingMode.None: NGX instead
    g_u10.hdr = cd[g_u10.cdHdr];
}

static bool U10Textures(uint32_t w, uint32_t h)
{
    if (Alive(g_u10.in) && Alive(g_u10.out) && Alive(g_u10.depth) && Alive(g_u10.mvDummy) && g_u10.texW == w &&
        g_u10.texH == h)
        return true;
    FreeTexture(g_u10.in, g_u10.inHandle), FreeTexture(g_u10.out, g_u10.outHandle);
    FreeTexture(g_u10.depth, g_u10.depthHandle), FreeTexture(g_u10.mvDummy, g_u10.mvHandle);
    g_u10.in = NewTexture(w, h, kArgbHalf, false, g_u10.inHandle);
    g_u10.out = NewTexture(w, h, kArgbHalf, true, g_u10.outHandle);
    g_u10.depth = NewTexture(w, h, kRFloat, false, g_u10.depthHandle);
    g_u10.mvDummy = NewTexture(16, 16, kRgHalf, false, g_u10.mvHandle); // never read: every pixel is rebuilt
    g_u10.texW = w, g_u10.texH = h;
    bool ok = g_u10.in && g_u10.out && g_u10.depth && g_u10.mvDummy;
    Log("URP 10-13 TAA: %ux%u textures %s", w, h, ok ? "created" : "FAILED");
    return ok;
}

static void U10Upscale(uint8_t* self, uint64_t context, void* camera)
{
    uint32_t w = *reinterpret_cast<uint32_t*>(self + g_u10.ppDesc + g_u10.descW);
    uint32_t h = *reinterpret_cast<uint32_t*>(self + g_u10.ppDesc + g_u10.descH);
    // URP 10's m_Source is a RenderTargetHandle (id -1: the camera target, -2: by identifier, else a name id); a
    // RenderTargetIdentifier itself in later URP 12 builds, whose first field is its type (CameraTarget = 2).
    constexpr int kTargetCamera = 2;
    int id = g_u10.srcIsRti ? (*reinterpret_cast<int*>(self + g_u10.source) == kTargetCamera ? -1 : -2)
                            : *reinterpret_cast<int*>(self + g_u10.source + g_u10.srcId);
    static bool logged; // main thread
    if (!logged && (logged = true))
        Log("URP 10-13 TAA %ux%u (camera %ux%u): post-processing source (%s) %s", w, h, g_u10.jw, g_u10.jh,
            g_u10.srcIsRti ? "RenderTargetIdentifier" : "RenderTargetHandle",
            id == -1   ? "is the camera target: not supported"
            : id == -2 ? "by identifier"
                       : "by name");
    if (id == -1 || !w || !h || !U10Textures(w, h))
        return;
    Rti src {};
    if (g_u10.srcIsRti)
        memcpy(src.bytes, self + g_u10.source, static_cast<size_t>(g_rt.rtiSize));
    else if (id == -2)
        memcpy(src.bytes, self + g_u10.source + g_u10.srcRtid, static_cast<size_t>(g_rt.rtiSize));
    else
        src = RtiOfId(id);
    if (!EnsureCommandBuffer(g_u10.cmd, g_u10.cmdHandle))
        return;
    unsigned slot = g_frameIndex++ % 16;
    Frame& f = g_frames[slot];
    f = { TextureRef(g_u10.in), TextureRef(g_u10.depth), TextureRef(g_u10.mvDummy), nullptr, TextureRef(g_u10.out) };
    f.key = camera;
    SetCamera(f, camera);
    f.source = "URP 10-13 TAA (Force TAA)";
    f.init = { w, h, w, h, QualityFor(w, w), {}, 0x2 | 0x8 | (g_u10.hdr ? 0x1u | kAutoExposure : 0u), 0 };
    // The jitter went in at the camera's size; at a render scale that is the same fraction of a render pixel.
    float jx = g_u10.jx * static_cast<float>(w) / static_cast<float>(g_u10.jw);
    float jy = g_u10.jy * static_cast<float>(h) / static_cast<float>(g_u10.jh);
    f.exec = { 0, 0.0f, -static_cast<float>(w), -static_cast<float>(h), -jx, -jy, 1.0f, 0, 0, w, h, 0, 0, 0 };
    PpFillRebuild(f, camera, "URP 10-13", true);
    if (!f.rebuild.on)
        return; // no camera matrices this frame: URP's frame as it is
    void* cmd = g_u10.cmd;
    ClearCommandBuffer(cmd);
    Blit(cmd, src, RtiOf(0, g_u10.in));
    Blit(cmd, RtiOfId(g_u10.depthId), RtiOf(0, g_u10.depth));
    IssueRebuildEvent(cmd, &f);
    IssueNgxEvent(cmd, &f);
    Blit(cmd, RtiOf(0, g_u10.out), src);
    reinterpret_cast<void (*)(uint64_t*, void*, const MethodInfo*)>(Code(g_u10.execute))(&context, cmd, g_u10.execute);
}

static void HookedU10Execute(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method)
{
    void* camera = renderingData ? *reinterpret_cast<void**>(renderingData + g_u10.rdCamera) : nullptr;
    if (self && camera && camera == g_u10.camera && !g_disabled && g_opt.taa)
    {
        U10LogPasses(renderingData + g_u10.rdCd, g_u10.additional);
        U10Upscale(self, context, camera);
    }
    g_u10.origExecute(self, context, renderingData, method);
}

void InstallUrp10Taa(void* cameraData)
{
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
    bool textures = ResolveRtApi(); // logs what of it is missing
    g_u10.cdPost = FieldOffset(cameraData, "postProcessEnabled", true, ok);
    g_u10.cdDepth = FieldOffset(cameraData, "requiresDepthTexture", true, ok);
    g_u10.cdAa = FieldOffset(cameraData, "antialiasing", true, ok);
    g_u10.cdHdr = FieldOffset(cameraData, "isHdrEnabled", true, ok);
    g_u10.cdProj = FieldOffset(cameraData, "m_ProjectionMatrix", true, ok);
    g_u10.cdMsaa =
        FieldOffset(cameraData, "cameraTargetDescriptor", true, ok) +
        FieldOffset(FindClass("UnityEngine", "RenderTextureDescriptor"), "<msaaSamples>k__BackingField", true, ok);
    g_u10.rdCamera = FieldOffset(renderingData, "cameraData", true, ok) + FieldOffset(cameraData, "camera", true, ok);
    g_u10.addPost = FieldOffset(FindClass(ns, "UniversalAdditionalCameraData"), "m_RenderPostProcessing", false, ok);
    g_u10.source = FieldOffset(post, "m_Source", false, ok);
    g_u10.ppDesc = FieldOffset(post, "m_Descriptor", false, ok);
    g_u10.cdRenderer = FieldOffset(cameraData, "renderer", true, ok);
    g_u10.rdCd = FieldOffset(renderingData, "cameraData", true, ok);
    g_u10.srcIsRti = FieldClass(post, "m_Source") == FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    if (!g_u10.srcIsRti)
    {
        g_u10.srcId = FieldOffset(handle, "<id>k__BackingField", true, ok);
        g_u10.srcRtid = FieldOffset(handle, "<rtid>k__BackingField", true, ok);
    }
    g_u10.descW = FieldOffset(descriptor, "<width>k__BackingField", true, ok);
    g_u10.descH = FieldOffset(descriptor, "<height>k__BackingField", true, ok);
    g_u10.rtiFromId = MethodWithParams(FindClass("UnityEngine.Rendering", "RenderTargetIdentifier"), ".ctor",
                                       { FindClass("System", "Int32") });
    g_u10.execute = MethodWithParams(FindClass("UnityEngine.Rendering", "ScriptableRenderContext"),
                                     "ExecuteCommandBuffer", { g_rt.cbClass });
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
    g_u10.target =
        FindManaged("UnityEngine", "Camera", "get_targetTexture", 0, "UnityEngine.Camera::get_targetTexture");
    g_u10.mask = FindManaged("UnityEngine", "Camera", "get_cullingMask", 0, "UnityEngine.Camera::get_cullingMask");
    g_u10.nearClip =
        FindManaged("UnityEngine", "Camera", "get_nearClipPlane", 0, "UnityEngine.Camera::get_nearClipPlane");
    g_u10.farClip = FindManaged("UnityEngine", "Camera", "get_farClipPlane", 0, "UnityEngine.Camera::get_farClipPlane");
    g_u10.fov = FindManaged("UnityEngine", "Camera", "get_fieldOfView", 0, "UnityEngine.Camera::get_fieldOfView");
    g_u10.type = FindManaged("UnityEngine", "Camera", "get_cameraType", 0, "UnityEngine.Camera::get_cameraType");
    g_u10.name = FindManaged("UnityEngine", "Object", "get_name", 0, nullptr);
    g_u10.frameCount = FindManaged("UnityEngine", "Time", "get_frameCount", 0, "UnityEngine.Time::get_frameCount");
    // IL2CPP strips C# wrappers the game never calls (URP itself never sets a camera's projection): named in the log
    struct Need
    {
        const char* name;
        bool found;
    } needs[] = {
        { "InitializeCameraData / PostProcessPass.Execute / EndCameraRendering, camera data fields", ok },
        { "RenderTargetIdentifier(int)", g_u10.rtiFromId != nullptr },
        { "ScriptableRenderContext.ExecuteCommandBuffer", g_u10.execute != nullptr },
        { "CommandBuffer() / Clear", g_rt.cbCtor && g_rt.cbClear },
        { "Camera.main / pixelWidth / pixelHeight / orthographic",
          g_u10.main.found() && g_u10.pixelW.found() && g_u10.pixelH.found() && g_u10.ortho.found() },
        { "Camera.targetTexture / cullingMask / clip planes / fieldOfView / cameraType, Object.name, Time.frameCount",
          g_u10.target.found() && g_u10.mask.found() && g_u10.nearClip.found() && g_u10.farClip.found() &&
              g_u10.fov.found() && g_u10.type.found() && g_u10.name.found() && g_u10.frameCount.found() },
        { "Camera.projectionMatrix / nonJitteredProjectionMatrix setters, ResetProjectionMatrix",
          g_u10.setProj.found() && g_u10.setNonJittered.found() && g_u10.reset.found() },
        { "Camera.projectionMatrix / worldToCameraMatrix getters", g_ppMv.getProj != nullptr },
        { "Shader.PropertyToID", g_u10.depthId != 0 },
        { "textures of ours (CommandBuffer.Blit / CopyTexture, RenderTexture; see above)", textures },
    };
    // Every missing piece in one line: a remote log should not need another round to find the next one
    char missing[1024] = "";
    for (const Need& n : needs)
        if (!n.found)
            strcat_s(missing, *missing ? "; " : ""), strcat_s(missing, n.name);
    if (*missing)
        return Log("URP 10-13 Force TAA unavailable, missing (stripped?): %s", missing);
    g_u10.hooked = Hook(init, reinterpret_cast<void*>(&HookedU10Init), &g_u10.origInit) &&
                   Hook(execute, reinterpret_cast<void*>(&HookedU10Execute), &g_u10.origExecute) &&
                   PreHook(end, &PreU10End, &g_u10.origEnd);
    Log("URP 10-13 Force TAA: %s",
        g_u10.hooked ? "available (ForceTaa; camera motion rebuilt from depth, D3D11 / D3D12)" : "hooks failed");
}

bool Urp10TaaHooked() { return g_u10.hooked; }
