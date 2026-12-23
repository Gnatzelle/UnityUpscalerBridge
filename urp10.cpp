// urp10.cpp: URP 10-13 Force TAA (before URP 14 there is no TAA of URP's own).
#include "unity.h"

// --- URP 10-13 Force TAA (Neon White, URP 10): no TAA, jitter or motion vectors of URP's own ---
// How it works: docs/DESIGN.md, "URP 10-13 Force TAA".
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
    void *in, *out, *depth, *mv, *cmd; // mv: URP 12's motion copied in (ObjectMotion)
    uintptr_t inHandle, outHandle, depthHandle, mvHandle, cmdHandle;
    uint32_t texW, texH;
    bool cocoon;      // COCOON's compositor hooked: the upscale runs there, not in URP's post-processing
    void* compositor; // main thread: the camera COCOON's compositor ran for last, the one on screen
    // ObjectMotion (URP 12-13): URP's own motion-vector pass, built for XR and never queued on desktop, queued for
    // the jittered camera after the renderer's Setup; its objects' motion is kept where the rebuild finds it
    void (*origSetup)(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method);
    size_t mvPass, cdSize; // UniversalRenderer.m_MotionVectorPass; CameraData's size (passed by value)
    Managed mvInstance, mvData, mvSetup, enqueue;
    int mvTexId;
    bool objectMotion; // hooked
    // LateDepth (URP 12-13): the renderer's depth buffer, which transparents that write depth are in by the time of
    // post-processing; the depth texture was made before them
    size_t activeDepth, handleId; // UniversalRenderer.m_ActiveCameraDepthAttachment, RenderTargetHandle.id
    bool lateFound;
    int lateId, lateFrame; // main thread: its name id as of this frame's Setup
    void* lateCamera;
    void* late; // it copied into a texture of ours
    uintptr_t lateHandle;
    uint32_t lateW, lateH;
    // main thread: the frame URP's pass was last queued for which camera, and the jitter's NDC offset then and before
    int objFrame;
    void* objCamera;
    double shift[2], prevShift[2];
    bool objPrevOk; // URP's previous matrices are last frame's: its motion spans one frame
} g_u10;

static int CameraTypeU10(void* camera) { return CallManaged<int>(g_u10.type, camera); }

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
    static const Managed depth = FindManaged("UnityEngine", "Camera", "get_depth", 0, "UnityEngine.Camera::get_depth");
    Log("URP 10-13 TAA: camera '%s'%s, %s, depth %.1f, %dx%d, %d layers, near %.2f far %.1f fov %.1f%s, "
        "post-processing %d",
        name, camera == main ? " (MainCamera)" : "",
        CallManaged<void*>(g_u10.target, camera) ? "into a texture" : "to the screen",
        CallManaged<float>(depth, camera), CallManaged<int>(g_u10.pixelW, camera),
        CallManaged<int>(g_u10.pixelH, camera), layers, CallManaged<float>(g_u10.nearClip, camera),
        CallManaged<float>(g_u10.farClip, camera), CallManaged<float>(g_u10.fov, camera),
        CallManaged<bool>(g_u10.ortho, camera) ? " orthographic" : "", additional ? additional[g_u10.addPost] : -1);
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
        if (camera == g_u10.compositor) // COCOON: the camera its compositor draws to the screen
            score += 1 << 20;
        if (score >= g_u10.bestScore) // a tie goes to the camera rendered later: its image is the one left (COCOON)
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
            if (auto* item = reinterpret_cast<uint8_t**>(array + kArrayItems)[i]) each(item);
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
                (Renderer() == kRendererD3D11 || Renderer() == kRendererD3D12) && CameraTypeU10(camera) == kCameraGame;
    if (want)
    {
        void* main = CallManaged<void*>(g_u10.main);
        U10LogCamera(camera, additional, main);
        want = U10IsView(camera, additional, main);
    }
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
        float dx = 2.0f * g_u10.jx / static_cast<float>(g_u10.jw), dy = 2.0f * g_u10.jy / static_cast<float>(g_u10.jh);
        if (CallManaged<bool>(g_u10.ortho, camera)) // as built-in TAA
            jittered[12] -= dx, jittered[13] -= dy; // m03, m13
        else
            jittered[8] += dx, jittered[9] += dy; // m02, m12
        CallManaged<void>(g_u10.setProj, camera, jittered);
        PpCaptureMatrices(camera); // jittered and not, and the view: the rebuild's
        g_u10.camera = camera, g_u10.additional = additional;
    }
    g_u10.origInit(camera, additional, resolve, cd, method);
    if (!want || !cd)
        return;
    if (!cd[g_u10.cdPost] && !g_u10.cocoon) // COCOON upscales in its own compositor, not URP's post-processing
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
    if (Alive(g_u10.in) && Alive(g_u10.out) && Alive(g_u10.depth) && Alive(g_u10.mv) && g_u10.texW == w &&
        g_u10.texH == h)
        return true;
    FreeTexture(g_u10.in, g_u10.inHandle), FreeTexture(g_u10.out, g_u10.outHandle);
    FreeTexture(g_u10.depth, g_u10.depthHandle), FreeTexture(g_u10.mv, g_u10.mvHandle);
    g_u10.in = NewTexture(w, h, kArgbHalf, false, g_u10.inHandle);
    g_u10.out = NewTexture(w, h, kArgbHalf, true, g_u10.outHandle);
    g_u10.depth = NewTexture(w, h, kRFloat, false, g_u10.depthHandle);
    g_u10.mv = NewTexture(w, h, kRgHalf, false, g_u10.mvHandle);
    g_u10.texW = w, g_u10.texH = h;
    bool ok = g_u10.in && g_u10.out && g_u10.depth && g_u10.mv;
    Log("URP 10-13 TAA: %ux%u textures %s", w, h, ok ? "created" : "FAILED");
    return ok;
}

// LateDepth, main thread: whether this frame's depth buffer can be copied, into a texture made here.
static bool U10LateDepth(void* camera, uint32_t w, uint32_t h)
{
    if (!g_opt.lateDepth || !g_u10.lateFound || Renderer() != kRendererD3D11 || g_u10.lateCamera != camera ||
        g_u10.lateFrame != CallManaged<int>(g_u10.frameCount))
        return false;
    if (!Alive(g_u10.late) || g_u10.lateW != w || g_u10.lateH != h)
    {
        FreeTexture(g_u10.late, g_u10.lateHandle);
        g_u10.late = NewTexture(w, h, kRFloat, false, g_u10.lateHandle);
        g_u10.lateW = w, g_u10.lateH = h;
        Log("late depth: %ux%u texture %s", w, h, g_u10.late ? "created" : "FAILED");
    }
    return g_u10.late != nullptr;
}

static void U10Run(uint64_t context, void* camera, Rti src, Rti depthSrc, uint32_t w, uint32_t h, const char* source);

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
    if (id == -1)
        return;
    Rti src {};
    if (g_u10.srcIsRti)
        memcpy(src.bytes, self + g_u10.source, static_cast<size_t>(g_rt.rtiSize));
    else if (id == -2)
        memcpy(src.bytes, self + g_u10.source + g_u10.srcRtid, static_cast<size_t>(g_rt.rtiSize));
    else
        src = RtiOfId(id);
    U10Run(context, camera, src, RtiOfId(g_u10.depthId), w, h, "URP 10-13 TAA (Force TAA)");
}

// The upscale itself: `src` and `depthSrc` copied into textures of ours, camera motion rebuilt from that depth, NGX,
// its result copied back over `src`; recorded into a command buffer the render context executes now.
static void U10Run(uint64_t context, void* camera, Rti src, Rti depthSrc, uint32_t w, uint32_t h, const char* source)
{
    if (!w || !h || !U10Textures(w, h) || !EnsureCommandBuffer(g_u10.cmd, g_u10.cmdHandle))
        return;
    unsigned slot = g_frameIndex++ % 16;
    Frame& f = g_frames[slot];
    f = { TextureRef(g_u10.in), TextureRef(g_u10.depth), TextureRef(g_u10.mv), nullptr, TextureRef(g_u10.out) };
    f.key = camera;
    SetCamera(f, camera);
    f.source = source;
    f.init = { w, h, w, h, QualityFor(w, w), {}, TaaFlags(g_u10.hdr), 0 };
    // The jitter went in at the camera's size; at a render scale that is the same fraction of a render pixel.
    float jx = g_u10.jx * static_cast<float>(w) / static_cast<float>(g_u10.jw);
    float jy = g_u10.jy * static_cast<float>(h) / static_cast<float>(g_u10.jh);
    f.exec = { 0, 0.0f, -static_cast<float>(w), -static_cast<float>(h), -jx, -jy, 1.0f, 0, 0, w, h, 0, 0, 0 };
    // The rebuild's views, before it makes this frame's the last one's (for the sprites below)
    Mat4 view, prevView;
    memcpy(view, g_ppMv.view, sizeof(Mat4));
    memcpy(prevView, g_ppMv.prevCamera == camera ? g_ppMv.prevView : g_ppMv.view, sizeof(Mat4));
    PpFillRebuild(f, camera, "URP 10-13", true);
    if (!f.rebuild.on)
        return; // no camera matrices this frame: URP's frame as it is
    // URP 12-13: sprites (Between Horizons' characters), which URP's pass draws as whole quads if at all: theirs goes
    // over the rebuilt motion, found by depth. The box shader is perspective only (p2[2], P33: 1 = orthographic).
    if (g_opt.objectMotion && SpriteMoversAvailable() && Renderer() == kRendererD3D11 && f.rebuild.p2[2] == 0.0f)
    {
        MoverCamera sc {};
        GetMatrix(g_ppMv.getView, camera, sc.view);
        f.rebuild.boxes = BoxMovers(camera, sc, view, prevView);
    }
    // URP 12's motion pass ran for this camera this frame: its values carry the jitter's change since last frame
    bool objects = g_u10.objCamera == camera && g_u10.objFrame == CallManaged<int>(g_u10.frameCount) && g_u10.objPrevOk;
    if (objects)
    {
        f.rebuild.keepObjects = true;
        f.rebuild.fix[0] = static_cast<float>(0.5 * (g_u10.shift[0] - g_u10.prevShift[0])); // URP's encoding:
        f.rebuild.fix[1] = static_cast<float>(-0.5 * (g_u10.shift[1] - g_u10.prevShift[1])); // UV units, v down
        f.rebuild.fix[2] = 0.002f;
    }
    void* cmd = g_u10.cmd;
    ClearCommandBuffer(cmd);
    // URP 10-11: moving meshes drawn by the bridge (unity.cpp), unjittered (nothing to take off); exact zeros are real
    // motion. The camera is still jittered here: its projection is the one the frame was rendered with.
    MoverCamera mc {};
    bool draw = !objects && g_opt.objectMotion && MoversAvailable();
    if (draw)
        GetMatrix(g_ppMv.getView, camera, mc.view), GetMatrix(g_ppMv.getProj, camera, mc.proj),
            GetMatrix(g_ppMv.getNonJittered, camera, mc.nonJittered);
    if (draw && DrawMovers(cmd, camera, g_u10.mv, RtiOfId(g_u10.depthId), mc))
        f.rebuild.keepObjects = true, f.rebuild.fix[0] = f.rebuild.fix[1] = f.rebuild.fix[2] = f.rebuild.fix[3] = 0.0f;
    Blit(cmd, src, RtiOf(0, g_u10.in));
    Blit(cmd, depthSrc, RtiOf(0, g_u10.depth));
    if (U10LateDepth(camera, w, h))
        Blit(cmd, RtiOfId(g_u10.lateId), RtiOf(0, g_u10.late)), f.rebuild.late = TextureRef(g_u10.late);
    if (objects)
        Blit(cmd, RtiOfId(g_u10.mvTexId), RtiOf(0, g_u10.mv));
    IssueRebuildEvent(cmd, &f);
    IssueNgxEvent(cmd, &f);
    Blit(cmd, RtiOf(0, g_u10.out), src);
    reinterpret_cast<void (*)(uint64_t*, void*, const MethodInfo*)>(Code(g_u10.execute))(&context, cmd, g_u10.execute);
}

// After the renderer's Setup: URP 12's motion-vector pass queued for the jittered camera, as URP queues it when a pass
// asks for motion (UniversalRenderer.Setup). Its Execute sets the camera's MotionVectors depth mode itself.
static void HookedU10Setup(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method)
{
    g_u10.origSetup(self, context, renderingData, method);
    void* camera = renderingData ? *reinterpret_cast<void**>(renderingData + g_u10.rdCamera) : nullptr;
    if (self && camera && camera == g_u10.camera && g_opt.lateDepth && g_u10.lateFound)
    {
        // A name id, or below 1: the camera target's own depth or none, which has no name to be read by
        int id = *reinterpret_cast<int*>(self + g_u10.activeDepth + g_u10.handleId);
        g_u10.lateId = id, g_u10.lateFrame = CallManaged<int>(g_u10.frameCount);
        g_u10.lateCamera = id > 0 ? camera : nullptr;
        static bool toldLate; // main thread
        if (!toldLate && (toldLate = true))
            Log("late depth: the renderer's depth buffer %s (id %d)", id > 0 ? "found" : "has no name, not used", id);
    }
    void* pass = self ? *reinterpret_cast<void**>(self + g_u10.mvPass) : nullptr;
    if (!pass || !camera || camera != g_u10.camera || !g_opt.objectMotion || g_disabled || !g_opt.taa ||
        g_u10.cocoon || camera != g_ppMv.captured)
        return;
    // shortcut: a game whose own pass already asks for motion gets URP's pass twice (same result, drawn twice); none
    // known on desktop
    alignas(16) uint8_t cd[1024];
    if (g_u10.cdSize > sizeof cd)
        return;
    memcpy(cd, renderingData + g_u10.rdCd, g_u10.cdSize); // by value: the callee owns this copy
    void* instance = CallManaged<void*>(g_u10.mvInstance);
    void* data = instance ? CallManaged<void*>(g_u10.mvData, instance, camera, static_cast<void*>(cd)) : nullptr;
    if (!data)
        return;
    CallManaged<void>(g_u10.mvSetup, pass, data);
    CallManaged<void>(g_u10.enqueue, self, pass);
    // The jitter's offset in NDC (GPU projection), as URP's matrices carry it; URP's previous matrices are those of
    // the last time its pass ran for this camera
    int frame = CallManaged<int>(g_u10.frameCount);
    g_u10.objPrevOk = g_u10.objCamera == camera && g_u10.objFrame == frame - 1;
    memcpy(g_u10.prevShift, g_u10.shift, sizeof g_u10.shift);
    int c = g_ppMv.proj[3][3] != 0.0 ? 3 : 2; // where the jitter went in: orthographic or perspective
    for (int r = 0; r < 2; r++)
        g_u10.shift[r] = (g_ppMv.projJittered[r][c] - g_ppMv.proj[r][c]) / g_ppMv.proj[3][c];
    g_u10.objCamera = camera, g_u10.objFrame = frame;
    static bool told; // main thread
    if (!told && (told = true))
        Log("URP 10-13 TAA: URP's motion-vector pass queued, objects' own motion kept (ObjectMotion)");
}

static void HookedU10Execute(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method)
{
    void* camera = renderingData ? *reinterpret_cast<void**>(renderingData + g_u10.rdCamera) : nullptr;
    if (self && camera && camera == g_u10.camera && !g_disabled && g_opt.taa && !g_u10.cocoon)
    {
        U10LogPasses(renderingData + g_u10.rdCd, g_u10.additional);
        U10Upscale(self, context, camera);
    }
    g_u10.origExecute(self, context, renderingData, method);
}

// --- COCOON (Geometric Interactive): its BlitRendererFeature renders the world into buffers of its own and composites
// them to the screen in its AfterRendering pass, so URP's post-processing source never reaches the screen and URP's
// depth texture stays empty. The upscale runs just before that composite instead, on its colour (colorBack) with the
// depth its compositor samples (depthBack), and the composite goes on with the result.
static struct
{
    void (*orig)(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method);
    size_t feature, colorBack, depthBack, samples; // AfterRendering.feature; BlitRendererFeature's fields (identifiers)
    size_t colorBackRt, depthBackRt;               // its RenderTextures behind them
    void *out, *mvDummy;                           // main thread: textures of ours
    uintptr_t outHandle, mvHandle;
    uint32_t texW, texH;
    size_t samplesSetting, samplesWarping;             // its MSAA levels (asset values, read each frame)
    size_t temporaries, rtiType, rtiName, rtiInstance; // useCommandBufferTemporaries; RenderTargetIdentifier's fields
    uint8_t* msaaOff;                                  // main thread: the feature whose MSAA Force TAA turned off
    int savedSamples, savedWarping;
    // ObjectMotion: the moving meshes drawn (unity.cpp) right after URP's opaque pass, into a texture of ours against
    // depthBack (Unity's usual orientation, bottom row first: measured). COCOON's own view-projection, set then (its
    // projection flipped by hand), mirrors our draw and is replaced for it; it, and colorBack / depthBack, are put
    // back after (left replaced, its grass drawn next went missing). Its DepthPrepass keeps what it set.
    void (*origOpaque)(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method);
    size_t passEvent;             // ScriptableRenderPass.renderPassEvent
    const MethodInfo* setTarget;  // CommandBuffer.SetRenderTarget(RenderTargetIdentifier, RenderTargetIdentifier)
    const MethodInfo* setVp;      // CommandBuffer.SetViewProjectionMatrices
    size_t prepass, prepView, prepProj; // BlitRendererFeature.depthPrepass; its view / proj (Matrix4x4)
    uint8_t* lastFeature;         // main thread: its BlitRendererFeature, as the compositor last saw it
    void* motion;                 // main thread: the drawn motion (RG half, the camera's size)
    uintptr_t motionHandle;
    void* motionCamera; // main thread: drawn for this camera in this frame
    int motionFrame;
} g_cocoon;

// COCOON's buffers are 4x MSAA (asset values, no setting): off while Force TAA runs, as on the other Force TAA
// paths, and put back after. Read when a camera's frame starts: the next frame's buffers follow.
static void CocoonMsaa(uint8_t* feature)
{
    bool want = g_opt.forceTaa && g_opt.taa && !g_disabled;
    int& samples = *reinterpret_cast<int*>(feature + g_cocoon.samplesSetting);
    int& warping = *reinterpret_cast<int*>(feature + g_cocoon.samplesWarping);
    if (want && g_cocoon.msaaOff != feature && (samples > 1 || warping > 1))
    {
        g_cocoon.msaaOff = feature, g_cocoon.savedSamples = samples, g_cocoon.savedWarping = warping;
        Log("COCOON: its MSAA (%dx, %dx warping) off while Force TAA runs", samples, warping);
        samples = warping = 1;
    }
    else if (!want && g_cocoon.msaaOff == feature)
    {
        samples = g_cocoon.savedSamples, warping = g_cocoon.savedWarping;
        g_cocoon.msaaOff = nullptr;
        Log("COCOON: its MSAA back (%dx)", samples);
    }
}

// No Unity copy here: its compositor draws to the target URP bound before it, with URP's flip for that target, and a
// blit would leave another bound (the screen froze; bound again by hand, upside down). Its colour and depth go to NGX
// as they are (the rebuild copies depth on the render thread), the result comes back by a native copy.
static void CocoonRun(uint64_t context, void* camera, uint8_t* feature, uint32_t w, uint32_t h)
{
    void* color = *reinterpret_cast<void**>(feature + g_cocoon.colorBackRt);
    void* depth = *reinterpret_cast<void**>(feature + g_cocoon.depthBackRt);
    if (!w || !h || !Alive(color) || !Alive(depth) || !EnsureCommandBuffer(g_u10.cmd, g_u10.cmdHandle))
        return;
    if (!Alive(g_cocoon.out) || !Alive(g_cocoon.mvDummy) || g_cocoon.texW != w || g_cocoon.texH != h)
    {
        FreeTexture(g_cocoon.out, g_cocoon.outHandle), FreeTexture(g_cocoon.mvDummy, g_cocoon.mvHandle);
        // its colour's format (B10G11R11 float), so the result copies back as it is
        g_cocoon.out = NewTexture(w, h, kRgb111110Float, true, g_cocoon.outHandle);
        g_cocoon.mvDummy = NewTexture(16, 16, kRgHalf, false, g_cocoon.mvHandle); // never read: all rebuilt
        g_cocoon.texW = w, g_cocoon.texH = h;
        Log("COCOON TAA: %ux%u output texture %s", w, h, g_cocoon.out && g_cocoon.mvDummy ? "created" : "FAILED");
    }
    if (!g_cocoon.out || !g_cocoon.mvDummy)
        return;
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = { TextureRef(color), TextureRef(depth, true), TextureRef(g_cocoon.mvDummy), nullptr, TextureRef(g_cocoon.out) };
    f.key = camera;
    SetCamera(f, camera);
    f.source = "COCOON TAA (Force TAA)";
    f.init = { w, h, w, h, QualityFor(w, w), {}, TaaFlags(g_u10.hdr), 0 };
    f.exec = {
        0, 0.0f, -static_cast<float>(w), -static_cast<float>(h), -g_u10.jx, -g_u10.jy, 1.0f, 0, 0, w, h, 0, 0, 0
    };
    PpFillRebuild(f, camera, "COCOON", true);
    if (!f.rebuild.on)
        return; // no camera matrices this frame: its frame as it is
    // ObjectMotion: the moving meshes drawn this frame after the opaque pass, kept over the rebuilt camera motion
    if (g_cocoon.motionCamera == camera && g_cocoon.motionFrame == CallManaged<int>(g_u10.frameCount) &&
        Alive(g_cocoon.motion))
    {
        f.mv = TextureRef(g_cocoon.motion);
        f.rebuild.keepObjects = true;
        f.rebuild.fix[0] = f.rebuild.fix[1] = f.rebuild.fix[2] = f.rebuild.fix[3] = 0.0f;
    }
    void* cmd = g_u10.cmd;
    ClearCommandBuffer(cmd);
    IssueRebuildEvent(cmd, &f);
    IssueNgxEvent(cmd, &f);
    IssueCopyEvent(cmd, TextureRef(color), TextureRef(g_cocoon.out));
    reinterpret_cast<void (*)(uint64_t*, void*, const MethodInfo*)>(Code(g_u10.execute))(&context, cmd, g_u10.execute);
}

static void HookedCocoonAfterRendering(uint8_t* self, uint64_t context, uint8_t* renderingData,
                                       const MethodInfo* method)
{
    void* camera = renderingData ? *reinterpret_cast<void**>(renderingData + g_u10.rdCamera) : nullptr;
    auto* feature = self ? *reinterpret_cast<uint8_t**>(self + g_cocoon.feature) : nullptr;
    if (camera && feature)
    {
        g_u10.compositor = camera, g_cocoon.lastFeature = feature;
        CocoonMsaa(feature);
        static void* seen[8]; // main thread: each compositing camera once, what the view camera is chosen from
        static unsigned seenCount;
        int samples = *reinterpret_cast<int*>(feature + g_cocoon.samples);
        if (seenCount < 8 && std::find(seen, seen + seenCount, camera) == seen + seenCount)
        {
            seen[seenCount++] = camera;
            char name[64];
            Ascii(CallManaged<void*>(g_u10.name, camera), name, sizeof name);
            Log("COCOON: camera '%s' composites its buffers (MSAA %dx)%s", name, samples,
                camera == g_u10.camera ? ", the jittered view camera" : "");
            auto rti = [&](size_t at, const char* what)
            {
                const uint8_t* r = feature + at;
                Log("COCOON:   %s: type %d, name id %d, instance id %d", what,
                    *reinterpret_cast<const int*>(r + g_cocoon.rtiType),
                    *reinterpret_cast<const int*>(r + g_cocoon.rtiName),
                    *reinterpret_cast<const int*>(r + g_cocoon.rtiInstance));
            };
            Log("COCOON:   command-buffer temporaries %d", feature[g_cocoon.temporaries]);
            rti(g_cocoon.colorBack, "colorBack"), rti(g_cocoon.depthBack, "depthBack");
        }
        if (camera == g_u10.camera && !g_disabled && g_opt.taa)
        {
            static bool toldMsaa; // main thread
            if (samples > 1)
            {
                if (!toldMsaa && (toldMsaa = true))
                    Log("COCOON: frame with MSAA %dx skipped (MSAA goes off from the next frame)", samples);
            }
            else
                CocoonRun(context, camera, feature, g_u10.jw, g_u10.jh);
        }
    }
    g_cocoon.orig(self, context, renderingData, method);
}

// After URP's opaque DrawObjectsPass (main thread): the moving meshes drawn into our motion texture against depthBack
// (see g_cocoon). URP tracks colorBack / depthBack as bound and COCOON's view-projection is set: both are put back.
static void HookedCocoonOpaque(uint8_t* self, uint64_t context, uint8_t* renderingData, const MethodInfo* method)
{
    g_cocoon.origOpaque(self, context, renderingData, method);
    void* camera = renderingData ? *reinterpret_cast<void**>(renderingData + g_u10.rdCamera) : nullptr;
    constexpr int kAfterOpaques = 300; // RenderPassEvent.AfterRenderingOpaques: the transparent pass comes later
    uint8_t* feature = g_cocoon.lastFeature;
    void* depth = feature ? *reinterpret_cast<void**>(feature + g_cocoon.depthBackRt) : nullptr;
    auto* prepass = feature ? *reinterpret_cast<uint8_t**>(feature + g_cocoon.prepass) : nullptr;
    uint32_t w = g_u10.jw, h = g_u10.jh;
    if (!self || *reinterpret_cast<int*>(self + g_cocoon.passEvent) >= kAfterOpaques || !camera ||
        camera != g_u10.camera || !Alive(depth) || !prepass || !w || !h || !g_opt.objectMotion || !g_opt.taa ||
        g_disabled || !MoversAvailable() || !EnsureCommandBuffer(g_u10.cmd, g_u10.cmdHandle))
        return;
    if (!Alive(g_cocoon.motion))
    {
        FreeTexture(g_cocoon.motion, g_cocoon.motionHandle);
        g_cocoon.motion = NewTexture(w, h, kRgHalf, false, g_cocoon.motionHandle);
        Log("COCOON: %ux%u object motion texture %s", w, h, g_cocoon.motion ? "created" : "FAILED");
    }
    MoverCamera mc {};
    GetMatrix(g_ppMv.getView, camera, mc.view), GetMatrix(g_ppMv.getProj, camera, mc.proj); // still jittered
    GetMatrix(g_ppMv.getNonJittered, camera, mc.nonJittered);
    void* cmd = g_u10.cmd;
    ClearCommandBuffer(cmd);
    if (!g_cocoon.motion || !DrawMovers(cmd, camera, g_cocoon.motion, RtiOf(0, depth), mc))
        return;
    Rti color {}, depthId {};
    memcpy(color.bytes, feature + g_cocoon.colorBack, static_cast<size_t>(g_rt.rtiSize));
    memcpy(depthId.bytes, feature + g_cocoon.depthBack, static_cast<size_t>(g_rt.rtiSize));
    CallManaged<void>(Managed { g_cocoon.setTarget, nullptr }, cmd, &color, &depthId);
    float view[16], proj[16]; // what FrameSetup set this frame, as its DepthPrepass keeps it
    memcpy(view, prepass + g_cocoon.prepView, sizeof view), memcpy(proj, prepass + g_cocoon.prepProj, sizeof proj);
    CallManaged<void>(Managed { g_cocoon.setVp, nullptr }, cmd, view, proj);
    reinterpret_cast<void (*)(uint64_t*, void*, const MethodInfo*)>(Code(g_u10.execute))(&context, cmd, g_u10.execute);
    g_cocoon.motionCamera = camera, g_cocoon.motionFrame = CallManaged<int>(g_u10.frameCount);
    static bool told; // main thread
    if (!told && (told = true))
        Log("COCOON: object motion drawn after the opaque pass, its targets and view-projection put back");
}

static void InstallCocoon()
{
    void* blit = FindClass("", "BlitRendererFeature");
    void* after = nullptr;
    void* iter = nullptr;
    while (void* nested = blit ? il2cpp.classGetNestedTypes(blit, &iter) : nullptr)
        if (!strcmp(il2cpp.classGetName(nested), "AfterRendering"))
            after = nested;
    const MethodInfo* execute = after ? il2cpp.methodFromName(after, "Execute", 2) : nullptr;
    if (!execute)
        return; // not COCOON
    bool ok = !IsStub(execute);
    g_cocoon.feature = FieldOffset(after, "feature", false, ok);
    g_cocoon.colorBack = FieldOffset(blit, "colorBackId", false, ok);
    g_cocoon.depthBack = FieldOffset(blit, "depthBackId", false, ok); // the depth its compositor samples
    g_cocoon.colorBackRt = FieldOffset(blit, "colorBack", false, ok);
    g_cocoon.depthBackRt = FieldOffset(blit, "depthBack", false, ok);
    ResolveGlobalTextureApi(); // RenderTexture.GetNativeDepthBufferPtr: its depth when render buffers cannot be read
    g_cocoon.samples = FieldOffset(blit, "samplesNow", false, ok);
    g_cocoon.samplesSetting = FieldOffset(blit, "samples", false, ok);
    g_cocoon.samplesWarping = FieldOffset(blit, "samplesWarping", false, ok);
    bool diag = true; // the log's view of its buffers only
    void* rtiClass = FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    g_cocoon.temporaries = FieldOffset(blit, "useCommandBufferTemporaries", false, diag);
    g_cocoon.rtiType = FieldOffset(rtiClass, "m_Type", true, diag);
    g_cocoon.rtiName = FieldOffset(rtiClass, "m_NameID", true, diag);
    g_cocoon.rtiInstance = FieldOffset(rtiClass, "m_InstanceID", true, diag);
    g_u10.cocoon = ok && Hook(execute, reinterpret_cast<void*>(&HookedCocoonAfterRendering), &g_cocoon.orig);
    Log("COCOON: %s", g_u10.cocoon ? "upscaling in its compositor (BlitRendererFeature.AfterRendering), its own depth"
                                   : "its compositor changed, URP 10-13 path as is");
    // ObjectMotion (optional): URP's opaque pass, after which the moving meshes are drawn
    void* drawObjects = FindClass("UnityEngine.Rendering.Universal.Internal", "DrawObjectsPass");
    const MethodInfo* opaque = drawObjects ? il2cpp.methodFromName(drawObjects, "Execute", 2) : nullptr;
    bool motion = g_u10.cocoon && opaque && !IsStub(opaque);
    g_cocoon.passEvent = motion ? FieldOffset(FindClass("UnityEngine.Rendering.Universal", "ScriptableRenderPass"),
                                              "<renderPassEvent>k__BackingField", false, motion)
                                : 0;
    g_cocoon.setTarget = motion ? MethodWithParams(g_rt.cbClass, "SetRenderTarget", { rtiClass, rtiClass }) : nullptr;
    void* matrix = FindClass("UnityEngine", "Matrix4x4");
    g_cocoon.setVp = motion ? MethodWithParams(g_rt.cbClass, "SetViewProjectionMatrices", { matrix, matrix }) : nullptr;
    void* prepassClass = nullptr;
    iter = nullptr;
    while (void* nested = motion ? il2cpp.classGetNestedTypes(blit, &iter) : nullptr)
        if (!strcmp(il2cpp.classGetName(nested), "DepthPrepass"))
            prepassClass = nested;
    motion = motion && prepassClass && g_cocoon.setVp;
    if (motion)
    {
        g_cocoon.prepass = FieldOffset(blit, "depthPrepass", false, motion);
        g_cocoon.prepView = FieldOffset(prepassClass, "view", false, motion);
        g_cocoon.prepProj = FieldOffset(prepassClass, "proj", false, motion);
    }
    motion = motion && g_cocoon.setTarget &&
             Hook(opaque, reinterpret_cast<void*>(&HookedCocoonOpaque), &g_cocoon.origOpaque);
    Log("COCOON object motion: %s", motion ? "available (ObjectMotion, drawn after the opaque pass)" : "unavailable");
}

// URP 12-13's motion-vector pass (absent in URP 10-11): what queueing it takes, all of it or nothing.
static void InstallObjectMotion()
{
    const char* internal = "UnityEngine.Rendering.Universal.Internal";
    void* renderer = FindClass("UnityEngine.Rendering.Universal", "UniversalRenderer");
    void* pass = FindClass(internal, "MotionVectorRenderPass");
    void* rendering = FindClass(internal, "MotionVectorRendering");
    void* scriptable = FindClass("UnityEngine.Rendering.Universal", "ScriptableRenderer");
    void* cameraData = FindClass("UnityEngine.Rendering.Universal", "CameraData");
    if (!renderer || !pass || !rendering)
        return InstallMovers(); // URP 10-11: no motion pass of URP's own (unity.cpp)
    auto method = [](void* klass, const char* name, int params) -> Managed
    {
        const MethodInfo* m = klass ? il2cpp.methodFromName(klass, name, params) : nullptr;
        return { m && !IsStub(m) ? m : nullptr, nullptr };
    };
    const MethodInfo* setup = il2cpp.methodFromName(renderer, "Setup", 2);
    g_u10.mvInstance = method(rendering, "get_instance", 0);
    g_u10.mvData = method(rendering, "GetMotionDataForCamera", 2);
    g_u10.mvSetup = method(pass, "Setup", 1);
    g_u10.enqueue = method(scriptable, "EnqueuePass", 1);
    uint32_t align = 0;
    g_u10.cdSize =
        cameraData && il2cpp.classValueSize ? static_cast<size_t>(il2cpp.classValueSize(cameraData, &align)) : 0;
    bool ok = setup && !IsStub(setup) && g_u10.mvInstance.found() && g_u10.mvData.found() && g_u10.mvSetup.found() &&
              g_u10.enqueue.found() && g_u10.cdSize && g_u10.cdSize <= 1024;
    g_u10.mvPass = FieldOffset(renderer, "m_MotionVectorPass", false, ok);
    Managed toId = FindManaged("UnityEngine", "Shader", "PropertyToID", 1, nullptr);
    void* name = il2cpp.stringNew ? il2cpp.stringNew("_MotionVectorTexture") : nullptr;
    g_u10.mvTexId = toId.found() && name ? CallManaged<int>(toId, name) : 0;
    ok = ok && g_u10.mvTexId != 0;
    g_u10.objectMotion = ok && Hook(setup, reinterpret_cast<void*>(&HookedU10Setup), &g_u10.origSetup);
    Log("URP 12-13 object motion: %s", g_u10.objectMotion ? "available (ObjectMotion; URP's motion-vector pass)"
                                       : "unavailable (URP's motion-vector pass or its setup missing, stripped?)");
    void* handle = FindClass("UnityEngine.Rendering.Universal", "RenderTargetHandle");
    bool late = g_u10.objectMotion && handle && FieldClass(renderer, "m_ActiveCameraDepthAttachment") == handle;
    if (late)
        g_u10.activeDepth = FieldOffset(renderer, "m_ActiveCameraDepthAttachment", false, late),
        g_u10.handleId = FieldOffset(handle, "<id>k__BackingField", true, late);
    g_u10.lateFound = late;
    Log("URP 12-13 late depth: %s", late ? "available (LateDepth, D3D11)" : "unavailable");
    if (g_u10.objectMotion)
        InstallMovers(true); // sprites, which URP's pass draws as whole quads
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
    if (g_u10.hooked)
        InstallCocoon(), InstallObjectMotion();
    Log("URP 10-13 Force TAA: %s",
        g_u10.hooked ? "available (ForceTaa; camera motion rebuilt from depth, D3D11 / D3D12)" : "hooks failed");
}

bool Urp10TaaHooked() { return g_u10.hooked; }
bool Urp10LateDepthAvailable() { return g_u10.lateFound; }
bool Urp10ObjectMotionAvailable() { return g_u10.objectMotion || MoversAvailable(); }
