// scs.cpp: Sad Cat Studios' render pipeline (REPLACED): its TAA pass to NGX, at native resolution (DLAA).
#include "unity.h"

// ScsRenderPipeline's TAA is a compute pass: PostProcessStage.EncodeAntiAliasing records TaaPass.Encode when TAA is on
// and last frame's result exists (else it copies the colour), then executes the command buffer. The game's pass is
// recorded as usual and NGX writes over its output, so a frame NGX cannot do keeps the game's own result.
// The game has no motion vectors: its TAA reprojects from depth and the camera's matrices, as the rebuild here does
// (objects moving on their own get camera motion only, as in the game; ObjectMotion gives them theirs, D3D11).
static struct
{
    void (*origStage)(void* self, void* ctx, void* cmd, void* frame, uint8_t* frp, const MethodInfo* method);
    void (*origEncode)(void* self, void* cmd, void* antiAliasing, uint8_t* color, uint8_t* depth, uint8_t* history,
                       uint8_t* output, const MethodInfo* method);
    size_t camera, size, view, proj, nonJittered; // FrameRenderingParams (a struct, passed by reference)
    size_t texture;                               // RenderTextureResource.texture (a struct, passed by pointer)
    // main thread
    uint8_t* frp;     // set while the stage records
    void* prevCamera; // whose last frame prevProj / prevView are
    Mat4 prevProj, prevView;
    bool encoded; // the TAA pass was recorded this frame
    bool hooked;
    void* ids; // ObjectMotion: the moving meshes' numbers per pixel
    uintptr_t idsHandle;
    uint32_t idsW, idsH;
    // Hudless (main thread): the present pass (scene and UI to the screen), and the UI pipeline it was last seen with
    void (*origUi)(void* self, void* ctx, void* cameras, void* coreParams, void* globals, void* result, int msaa,
                   const MethodInfo* method);
    void (*origPresent)(void* self, void** ctx, void* result, void* coreParams, const MethodInfo* method);
    const MethodInfo* present;
    void *ui, *uiOfPresent, *presentPass;
} g_scs;

static const float* MatrixAt(const uint8_t* frp, size_t off) { return reinterpret_cast<const float*>(frp + off); }

// ObjectMotion (before the rebuild event): the meshes and sprites that moved since last frame, their motion written over
// the rebuilt one. Always as boxes, also where Unity's motion shader is in the build: the characters are sprites, which
// that shader would draw with their cut-out surround. Meshes are numbered, sprites found by their plane (unity.cpp).
static void ScsObjectMotion(Frame& f, void* cmd, void* camera, const uint8_t* depth, const Mat4 view,
                            const Mat4 prevView)
{
    if (!g_opt.objectMotion || !MoversAvailable() || Renderer() != kRendererD3D11)
        return;
    const uint8_t* frp = g_scs.frp;
    MoverCamera mc {};
    memcpy(mc.view, MatrixAt(frp, g_scs.view), sizeof mc.view);
    GlProjection(MatrixAt(frp, g_scs.proj), mc.proj), GlProjection(MatrixAt(frp, g_scs.nonJittered), mc.nonJittered);
    f.rebuild.boxes = BoxMovers(camera, mc, view, prevView);
    if (!f.rebuild.boxes || !f.rebuild.boxes->count)
        return;
    uint32_t w = f.init.inW, h = f.init.inH;
    if (!Alive(g_scs.ids) || g_scs.idsW != w || g_scs.idsH != h)
    {
        FreeTexture(g_scs.ids, g_scs.idsHandle);
        g_scs.ids = NewTexture(w, h, kArgbHalf, false, g_scs.idsHandle);
        g_scs.idsW = w, g_scs.idsH = h;
        Log("SCS TAA: %ux%u object number texture %s", w, h, g_scs.ids ? "created" : "FAILED");
    }
    void* depthTexture = *reinterpret_cast<void* const*>(depth + g_scs.texture);
    if (Alive(depthTexture) && DrawMoverIds(cmd, g_scs.ids, RtiOf(0, depthTexture), mc))
        f.rebuild.boxIds = TextureRef(g_scs.ids);
}

static void QueueScsTaa(void* cmd, const uint8_t* color, const uint8_t* depth, const uint8_t* output)
{
    const uint8_t* frp = g_scs.frp;
    void* camera = *reinterpret_cast<void* const*>(frp + g_scs.camera);
    const int* size = reinterpret_cast<const int*>(frp + g_scs.size);
    const float *jittered = MatrixAt(frp, g_scs.proj), *plain = MatrixAt(frp, g_scs.nonJittered);
    if (!cmd || !camera || size[0] <= 0 || size[1] <= 0)
        return;
    if (plain[15] != 0.0f)
    { // the rebuild divides by view depth
        static bool told; // main thread
        if (!told && (told = true))
            Log("SCS TAA: orthographic camera, the game's own TAA kept");
        return;
    }
    auto w = static_cast<uint32_t>(size[0]), h = static_cast<uint32_t>(size[1]);
    auto ref = [](const uint8_t* resource)
    { return TextureRef(*reinterpret_cast<void* const*>(resource + g_scs.texture)); };
    // No motion vectors yet: the rebuild event sets them. Without it the frame is incomplete and skipped (optional).
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = { ref(color), ref(depth), nullptr, nullptr, ref(output) };
    if (!f.color || !f.depth || !f.output)
        return;
    f.key = camera;
    SetCamera(f, camera);
    f.source = "SCS TAA pass";
    f.optional = true;
    f.init = { w, h, w, h, QualityFor(w, w), {}, TaaFlags(true), 0 };
    f.exec = { 0,
               0.0f,
               -static_cast<float>(w),
               -static_cast<float>(h),
               GpuJitterPixels(jittered, plain, 0, w),
               GpuJitterPixels(jittered, plain, 1, h),
               1.0f,
               0,
               0,
               w,
               h,
               0,
               0,
               0 };
    // Already GPU projections. Depth was rendered jittered: last frame's projection gets this frame's jitter too, so it
    // cancels out of the motion (as built-in TAA).
    Mat4 proj, projJittered, view, prevProj, prevView;
    ToMat(plain, proj, false), ToMat(jittered, projJittered, false), ToMat(MatrixAt(frp, g_scs.view), view, false);
    bool known = g_scs.prevCamera == camera; // a new camera: no motion this frame
    memcpy(prevProj, known ? g_scs.prevProj : proj, sizeof(Mat4));
    memcpy(prevView, known ? g_scs.prevView : view, sizeof(Mat4));
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++)
            prevProj[r][c] += projJittered[r][c] - proj[r][c];
    if (!FillRebuild(f.rebuild, projJittered, view, prevProj, prevView, 2.0f))
        return;
    ScsObjectMotion(f, cmd, camera, depth, view, prevView);
    IssueRebuildEvent(cmd, &f);
    IssueNgxEvent(cmd, &f);
    static bool logged; // main thread
    if (!logged && (logged = true))
        Log("SCS TAA: first frame %ux%u, jitter %.3f,%.3f px, camera motion rebuilt from depth", w, h, f.exec.jitterX,
            f.exec.jitterY);
}

static void HookedScsEncode(void* self, void* cmd, void* antiAliasing, uint8_t* color, uint8_t* depth, uint8_t* history,
                            uint8_t* output, const MethodInfo* method)
{
    g_scs.origEncode(self, cmd, antiAliasing, color, depth, history, output, method);
    g_scs.encoded = true;
    if (g_scs.frp && !g_disabled && g_opt.taa)
        QueueScsTaa(cmd, color, depth, output);
}

static void HookedScsStage(void* self, void* ctx, void* cmd, void* frame, uint8_t* frp, const MethodInfo* method)
{
    g_scs.frp = frp, g_scs.encoded = false;
    g_scs.origStage(self, ctx, cmd, frame, frp, method);
    g_scs.frp = nullptr;
    // Every frame, also those without TAA, so the next one's motion is over one frame
    ToMat(MatrixAt(frp, g_scs.nonJittered), g_scs.prevProj, false);
    ToMat(MatrixAt(frp, g_scs.view), g_scs.prevView, false);
    g_scs.prevCamera = *reinterpret_cast<void**>(frp + g_scs.camera);
    static unsigned without; // main thread
    if (g_scs.encoded)
        without = 0;
    else if (++without == 120)
        Log("SCS TAA: the game has not run its TAA for 120 frames (off in this scene's volume settings?)");
}

// ScsRenderPipeline.Render: the scene into the result texture, UIRenderPipeline.Render draws the UI over it, then
// PresentToCameraRTPass.Encode puts it on the screen (letterboxed). For Hudless the game's present pass runs once more
// before the UI, the screen is copied, and the real present draws over it.
static void HookedScsUi(void* self, void* ctx, void* cameras, void* coreParams, void* globals, void* result, int msaa,
                        const MethodInfo* method)
{
    // The present pass is known from the last frame; the same UI pipeline object means the same render pipeline
    if (g_scs.presentPass && g_scs.uiOfPresent == self && HudlessScreenWanted())
    {
        g_scs.origPresent(g_scs.presentPass, &ctx, result, coreParams, g_scs.present);
        HudlessCaptureScreen(&ctx);
    }
    g_scs.ui = self;
    g_scs.origUi(self, ctx, cameras, coreParams, globals, result, msaa, method);
}

static void HookedScsPresent(void* self, void** ctx, void* result, void* coreParams, const MethodInfo* method)
{
    g_scs.presentPass = self, g_scs.uiOfPresent = g_scs.ui;
    g_scs.origPresent(self, ctx, result, coreParams, method);
}

static void InstallScsHudless(const char* ns)
{
    void* ui = FindClass(ns, "UIRenderPipeline");
    void* present = FindClass(ns, "PresentToCameraRTPass");
    const MethodInfo* render = ui ? il2cpp.methodFromName(ui, "Render", 6) : nullptr;
    g_scs.present = present ? il2cpp.methodFromName(present, "Encode", 3) : nullptr;
    // The context goes by value to the UI, by reference to the present pass: one pointer
    void* context = FindClass("UnityEngine.Rendering", "ScriptableRenderContext");
    uint32_t align = 0;
    bool ok = render && g_scs.present && context && il2cpp.classValueSize &&
              il2cpp.classValueSize(context, &align) == sizeof(void*) &&
              Hook(g_scs.present, reinterpret_cast<void*>(&HookedScsPresent), &g_scs.origPresent) &&
              Hook(render, reinterpret_cast<void*>(&HookedScsUi), &g_scs.origUi);
    Log("SCS Hudless: %s", ok ? "the scene is presented once more before the UI is drawn, and copied"
                              : "UI or present pass changed, the frame with UI");
}

void InstallScsHooks()
{
    const char* ns = "SadCatStudios.Rendering";
    void* pass = FindClass(ns, "TaaPass");
    if (!pass)
        return; // not their pipeline
    InstallScsHudless(ns);
    void* stage = FindClass(ns, "PostProcessStage");
    void* params = FindClass(ns, "FrameRenderingParams");
    void* resource = FindClass(ns, "RenderTextureResource");
    const MethodInfo* encode = il2cpp.methodFromName(pass, "Encode", 6);
    const MethodInfo* encodeStage = stage ? il2cpp.methodFromName(stage, "EncodeAntiAliasing", 4) : nullptr;
    bool ok = encode && encodeStage && il2cpp.classIsValueType && params && il2cpp.classIsValueType(params) &&
              resource && il2cpp.classIsValueType(resource);
    g_scs.camera = FieldOffset(params, "camera", true, ok);
    g_scs.size = FieldOffset(params, "renderTargetSize", true, ok);
    g_scs.view = FieldOffset(params, "viewMatrix", true, ok);
    g_scs.proj = FieldOffset(params, "projectionMatrix", true, ok);
    g_scs.nonJittered = FieldOffset(params, "nonJitteredProjectionMatrix", true, ok);
    g_scs.texture = FieldOffset(resource, "texture", true, ok);
    if (!ok)
        return Log("SCS pipeline found but its TAA pass changed (method, field or struct), TAA path off");
    InstallMovers(), MoversWithSprites();
    // Encode first: it does nothing of ours until the stage's hook gives it the frame's parameters.
    g_scs.hooked = Hook(encode, reinterpret_cast<void*>(&HookedScsEncode), &g_scs.origEncode) &&
                   Hook(encodeStage, reinterpret_cast<void*>(&HookedScsStage), &g_scs.origStage);
    Log("SCS TAA: %s; camera +0x%zX size +0x%zX view +0x%zX projection +0x%zX, without jitter +0x%zX",
        g_scs.hooked ? "hooked" : "hooks failed", g_scs.camera, g_scs.size, g_scs.view, g_scs.proj, g_scs.nonJittered);
}

bool ScsTaaHooked() { return g_scs.hooked; }
