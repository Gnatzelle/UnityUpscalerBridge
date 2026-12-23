// builtin_taa.cpp: TAA of our own on the built-in pipeline without a post-processing stack (Force TAA), and Kerbal
// Space Program's Scatterer mod alongside it.
#include <string>
#include <unordered_set>
#include "unity.h"

// --- Built-in pipeline without a TAA pass: TAA of our own (ForceTaa) ---
// Both camera callbacks run before the original (PreHook): no frame of ours is on the stack while game callbacks run
// (Mono crash rule).
// How it works: docs/DESIGN.md, "Built-in TAA (Force TAA)".
static struct
{
    void* origPreCull; // PreHook trampolines
    void* origPostRender;
    Managed main, width, height, getDepthMode, setDepthMode, setProjection, setNonJittered, reset, targetTexture,
        allowHdr, allowMsaa, orthographic, msaa, setMsaa;
    Managed name, depth, clearFlags, cullingMask; // what the log says about cameras that are not Camera.main
    Managed frameCount;                           // Time.frameCount: the view camera without Camera.main, per frame
    // Without Camera.main (main thread): the screen camera drawing the most layers last frame is the view.
    void *view, *best;
    int bestLayers, viewFrame;
    const MethodInfo* getProjection; // returns Matrix4x4: hidden return pointer, runtime-specific order
    const MethodInfo* getView;       // Camera.worldToCameraMatrix, the same way; optional (motion rebuilt from depth)
    // main thread: the TAA camera's GPU projection (no jitter) and view, this frame (PreCull) and its last one
    Mat4 camProj, camView, prevProj, prevView;
    Mat4 camProjJittered; // what Unity rendered the depth with
    void* prevCamera;     // whose last frame prevProj / prevView are
    // GroundBodyMotion (Outer Wilds): the player stands on a planet moving through Unity's world, so camera motion is
    // measured in the frame of the body the player is on (Locator.GetPlayerController().GetGroundBody(), in the air the
    // last one), else the moving ground read as motion everywhere (flicker while standing still). Off: world space.
    Managed getPlayerController, getGroundBody, getLastGroundBody, getTransform;
    const MethodInfo* getLocalToWorld; // Transform.localToWorldMatrix
    void *body, *prevBody;             // main thread: this frame's ground body, the one prevView is relative to
    void* mvDummy; // the rebuild's motion input when the game has none (never read: every pixel is rebuilt)
    uintptr_t mvDummyHandle;
    // ObjectMotion without Unity's motion vectors: the moving meshes drawn by the bridge (unity.cpp) into a motion
    // texture of ours, from this frame's matrices as Unity has them (view, projection with and without our jitter,
    // the ground body's)
    void* mvDrawn;
    uintptr_t mvDrawnHandle;
    void* ids; // the movers' numbers per pixel when they go as boxes (unity.cpp, DrawMoverIds)
    uintptr_t idsHandle;
    float viewCols[16], projCols[16], jitteredCols[16], bodyCols[16];
    Managed active;  // RenderTexture.active: the camera's target in OnPostRender (null: backbuffer)
    Managed execute; // Graphics.ExecuteCommandBuffer
    // main thread
    void* camera; // jittered by PreCull, finished by PostRender
    float jitterX, jitterY;
    uint32_t w, h;
    unsigned index, misses;
    void *in, *out, *cmd;
    uintptr_t inHandle, outHandle, cmdHandle;
    uint32_t texW, texH;
    bool hooked;
    void* offCamera;  // main thread: the camera that never got motion vectors / depth (identity only)
    void* missCamera; // main thread: the camera `misses` counts for
    // QualitySettings.antiAliasing (MSAA) is set to 0 while built-in TAA runs, and the game's value put back after.
    // Changed from a MonoBehaviour Update, outside rendering, as the game's own setting changes it.
    bool msaaOffWanted; // the TAA camera was skipped for MSAA
    int savedMsaa;      // the game's value while ours (0) is in place; 0: nothing to restore
    DWORD mainThread;   // the thread the camera hooks run on
} g_bt;

constexpr int kDepthModeDepth = 1, kDepthModeMotionVectors = 4; // Camera.depthTextureMode

// PPv1 does not count: games ship it with TAA they never turn on (Life is Strange: Before the Storm Remastered), and
// its TAA, when on, replaces ours frame by frame (BuiltinTaaOn).
// PPv2 counts once a layer of it renders: games ship it unused (Frontier Hunter). Unwatched, it counts from the start.
static bool BuiltinOnly()
{
    return !g_found.hdrp && !g_found.urp && !g_found.waaagh && (!g_found.ppv2 || Ppv2LayerWatched());
}

static void GetProjection(void* camera, float m[16]) { GetMatrix(g_bt.getProjection, camera, m); }

static bool EnsureTextures(uint32_t w, uint32_t h)
{
    if (Alive(g_bt.in) && Alive(g_bt.out) && g_bt.texW == w && g_bt.texH == h)
        return true;
    FreeTexture(g_bt.in, g_bt.inHandle), FreeTexture(g_bt.out, g_bt.outHandle);
    g_bt.in = NewTexture(w, h, kArgbHalf, false, g_bt.inHandle);
    g_bt.out = NewTexture(w, h, kArgbHalf, true, g_bt.outHandle);
    g_bt.texW = w, g_bt.texH = h;
    Log("built-in TAA: %ux%u textures %s", w, h, g_bt.in && g_bt.out ? "created" : "FAILED");
    return g_bt.in && g_bt.out;
}

// While PPv1's own TAA runs (it jitters the camera itself), and once PPv2 is in use (ppv2.cpp), ours stays out.
static bool BuiltinTaaOn()
{
    return g_bt.hooked && g_opt.forceTaa && g_opt.taa && !g_disabled && !Ppv1TaaRecent() && !Ppv2LayerSeen();
}

// Each camera rendered without Camera.main, once (main thread): what the view camera was chosen from.
static void LogCamera(void* camera)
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
    Ascii(g_bt.name.found() ? CallManaged<void*>(g_bt.name, camera) : nullptr, name, sizeof name);
    Log("built-in TAA: seen camera '%s' %dx%d, depth %.1f, clear flags %d, culling mask 0x%X, %s", name,
        CallManaged<int>(g_bt.width, camera), CallManaged<int>(g_bt.height, camera),
        CallManaged<float>(g_bt.depth, camera), CallManaged<int>(g_bt.clearFlags, camera),
        CallManaged<int>(g_bt.cullingMask, camera),
        CallManaged<void*>(g_bt.targetTexture, camera) ? "into a texture" : "to the screen");
}

// Without Camera.main (ATLYSS tags no camera): the screen camera that drew the most layers last frame. A game's world
// camera draws most of its layers; backgrounds, UI and overlays one or two (ATLYSS gameplay: world 9, background 1,
// UI 1; its 3D main menu: one camera with every layer, the logo overlay 1).
static bool IsViewCamera(void* camera)
{
    int frame = CallManaged<int>(g_bt.frameCount);
    if (frame != g_bt.viewFrame)
    {
        if (g_bt.best != g_bt.view && Alive(g_bt.best))
        { // last frame's: gone after a scene change
            static unsigned logged;
            char name[64];
            Ascii(g_bt.name.found() ? CallManaged<void*>(g_bt.name, g_bt.best) : nullptr, name, sizeof name);
            if (logged++ < 32)
                Log("built-in TAA: no Camera.main, view camera '%s' (the screen camera drawing the most layers)", name);
        }
        g_bt.view = g_bt.best, g_bt.best = nullptr, g_bt.bestLayers = 0, g_bt.viewFrame = frame;
    }
    LogCamera(camera);
    if (!CallManaged<void*>(g_bt.targetTexture, camera))
    {
        int layers = 0;
        for (auto mask = static_cast<uint32_t>(CallManaged<int>(g_bt.cullingMask, camera)); mask; mask &= mask - 1)
            layers++;
        if (layers > g_bt.bestLayers)
            g_bt.best = camera, g_bt.bestLayers = layers;
    }
    return camera == g_bt.view;
}

// Whether this is the camera built-in TAA jitters: Camera.main, or without one the view camera (IsViewCamera); why not
// logged once per reason (main thread).
static bool BuiltinTaaCamera(void* camera)
{
    static const char* logged[4];
    auto skip = [](const char* why)
    {
        for (const char*& l : logged)
        {
            if (l == why)
                return false;
            if (!l)
                return l = why, Log("built-in TAA: %s", why), false;
        }
        return false;
    };
    void* main = CallManaged<void*>(g_bt.main);
    if (main ? camera != main : !IsViewCamera(camera))
        return false;
    // A menu camera without motion vectors no longer turns it off for the gameplay one (Outer Wilds).
    // shortcut: by address, so a later camera at a dead one's address stays off too; rare enough (Mono, IL2CPP don't
    // move objects)
    if (camera == g_bt.offCamera)
        return false;
    // Camera.main drawing into a texture is still the view, which the game shows (TUNIC); the copy in and back goes
    // through RenderTexture.active, the texture. Without Camera.main one is a mirror or a minimap.
    if (CallManaged<void*>(g_bt.targetTexture, camera) && !main)
        return skip("its camera renders into a texture, not to the screen");
    if (CallManaged<bool>(g_bt.allowMsaa, camera) && CallManaged<int>(g_bt.msaa) > 1)
    {
        g_bt.mainThread = GetCurrentThreadId();
        if (g_bt.setMsaa.found())
            return g_bt.msaaOffWanted = true, false;
        return skip("its camera has MSAA on (QualitySettings.antiAliasing > 1)");
    }
    return true;
}

static void PreFireOnPreCull(void* camera, void*, void*, void*)
{
    if (BuiltinTaaOn() && camera && BuiltinTaaCamera(camera))
    {
        uint32_t w = static_cast<uint32_t>(CallManaged<int>(g_bt.width, camera));
        uint32_t h = static_cast<uint32_t>(CallManaged<int>(g_bt.height, camera));
        if (w && h)
        {
            // A frame whose PostRender never came left our jittered matrix in place: jittering it again would drift.
            // The camera may be gone since (a scene change).
            if (Alive(g_bt.camera))
                CallManaged<void>(g_bt.reset, g_bt.camera);
            g_bt.camera = nullptr;
            CallManaged<void>(g_bt.setDepthMode, camera,
                              CallManaged<int>(g_bt.getDepthMode, camera) | kDepthModeDepth | kDepthModeMotionVectors);
            float p[16];
            GetProjection(camera, p);
            // Diagnosis: the projection a camera really uses (a game may set its own matrix while the camera's clip
            // planes and field of view, which the upscaler gets, say otherwise), on first sight and when it changes
            // noticeably (a camera mode: TUNIC's Shift), 20 lines at most. Unity's matrix, column-major.
            static void* lastCamera;
            static float last[16];
            static unsigned toldCount;
            bool changed = camera != lastCamera || fabsf(p[5] - last[5]) > 0.1f * fabsf(last[5]) || p[15] != last[15];
            if (changed && toldCount < 20)
            {
                toldCount++;
                char name[64];
                Ascii(g_bt.name.found() ? CallManaged<void*>(g_bt.name, camera) : nullptr, name, sizeof name);
                if (p[15] == 1.0f) // orthographic: m22 = -2 / (f - n), m23 = -(f + n) / (f - n)
                    Log("built-in TAA: camera '%s' orthographic, size %.2f, near %.3f far %.1f", name, 1.0f / p[5],
                        (p[14] + 1.0f) / p[10], (p[14] - 1.0f) / p[10]);
                else
                    Log("built-in TAA: camera '%s' perspective, near %.3f far %.1f fov %.1f, off-centre %.4f,%.4f",
                        name, p[14] / (p[10] - 1.0f), p[14] / (p[10] + 1.0f), 2.0f * atanf(1.0f / p[5]) * 57.2957795f,
                        p[8], p[9]);
            }
            lastCamera = camera, memcpy(last, p, sizeof last);
            CallManaged<void>(g_bt.setNonJittered, camera, p);
            memcpy(g_bt.projCols, p, sizeof p);
            if (g_bt.getView)
            { // for a motion rebuild: the frame as rendered, before our jitter
                float v[16];
                GetMatrix(g_bt.getView, camera, v);
                memcpy(g_bt.viewCols, v, sizeof v);
                ToMat(p, g_bt.camProj, true), ToMat(v, g_bt.camView, false);
                g_bt.body = nullptr;
                void* controller = g_opt.groundBodyMotion && GroundBodyAvailable()
                                       ? CallManaged<void*>(g_bt.getPlayerController)
                                       : nullptr;
                void* body = Alive(controller) ? CallManaged<void*>(g_bt.getGroundBody, controller) : nullptr;
                // _lastGroundBody is only set on leaving the ground: standing still from the start it is null
                if (!Alive(body) && Alive(controller))
                    body = CallManaged<void*>(g_bt.getLastGroundBody, controller);
                void* transform = Alive(body) ? CallManaged<void*>(g_bt.getTransform, body) : nullptr;
                if (Alive(transform))
                {
                    float b[16];
                    Mat4 bodyToWorld;
                    GetMatrix(g_bt.getLocalToWorld, transform, b);
                    memcpy(g_bt.bodyCols, b, sizeof b);
                    ToMat(b, bodyToWorld, false);
                    MatMul(g_bt.camView, bodyToWorld, g_bt.camView); // body space -> camera space
                    g_bt.body = body;
                }
            }
            unsigned i = ++g_bt.index % 16 + 1;
            float jx = Halton(i, 2) - 0.5f, jy = Halton(i, 3) - 0.5f; // pixels
            if (CallManaged<bool>(g_bt.orthographic, camera))
                p[12] -= 2.0f * jx / static_cast<float>(w), p[13] -= 2.0f * jy / static_cast<float>(h); // m03, m13
            else
                p[8] += 2.0f * jx / static_cast<float>(w), p[9] += 2.0f * jy / static_cast<float>(h); // m02, m12
            CallManaged<void>(g_bt.setProjection, camera, p);
            memcpy(g_bt.jitteredCols, p, sizeof p);
            if (g_bt.getView)
                ToMat(p, g_bt.camProjJittered, true);
            if (g_opt.jitterTransparents)
                JitterTransparents(camera);
            g_bt.camera = camera, g_bt.jitterX = jx, g_bt.jitterY = jy, g_bt.w = w, g_bt.h = h;
        }
    }
}

// ObjectMotion's motion texture (RG half, the camera's size); false if it cannot be made.
static bool EnsureDrawnMotion(uint32_t w, uint32_t h)
{
    static uint32_t madeW, madeH; // main thread
    if (Alive(g_bt.mvDrawn) && madeW == w && madeH == h)
        return true;
    FreeTexture(g_bt.mvDrawn, g_bt.mvDrawnHandle);
    g_bt.mvDrawn = NewTexture(w, h, kRgHalf, false, g_bt.mvDrawnHandle);
    madeW = w, madeH = h;
    Log("built-in TAA: %ux%u object motion texture %s", w, h, g_bt.mvDrawn ? "created" : "FAILED");
    return g_bt.mvDrawn != nullptr;
}

// The movers' number texture (ARGB half, the number in alpha; the camera's size); false if it cannot be made.
static bool EnsureIds(uint32_t w, uint32_t h)
{
    static uint32_t madeW, madeH; // main thread
    if (Alive(g_bt.ids) && madeW == w && madeH == h)
        return true;
    FreeTexture(g_bt.ids, g_bt.idsHandle);
    g_bt.ids = NewTexture(w, h, kArgbHalf, false, g_bt.idsHandle);
    madeW = w, madeH = h;
    Log("built-in TAA: %ux%u object number texture %s", w, h, g_bt.ids ? "created" : "FAILED");
    return g_bt.ids != nullptr;
}

static void PreFireOnPostRender(void* camera, void*, void*, void*)
{
    if (!camera || camera != g_bt.camera)
        return;
    g_bt.camera = nullptr;
    CallManaged<void>(g_bt.reset, camera); // its own projection again (PPv2 does the same)
    if (!BuiltinTaaOn() || !EnsureCommandBuffer(g_bt.cmd, g_bt.cmdHandle) || !EnsureTextures(g_bt.w, g_bt.h))
        return;
    EnsureGlobalIds();
    uint32_t w = 0, h = 0, ow = 0, oh = 0, mw = 0, mh = 0, dw = 0, dh = 0;
    bool unused = false;
    void* color = TextureInput(g_bt.in, w, h, unused);
    void* output = TextureInput(g_bt.out, ow, oh, unused);
    void* mv = TextureInput(GlobalTexture(g_gt.mvId), mw, mh, unused);
    void* depth = TextureInput(GlobalTexture(g_gt.depthId), dw, dh, unused, true);
    // A game whose cameras never get Unity's motion vectors (Outer Wilds, Unity 2019.4: the global stays on a destroyed
    // texture) gets camera motion rebuilt from depth (mvfix.cpp, as URP's CameraMotionVectors): objects moving on
    // their own get none. D3D11 / D3D12.
    bool rebuild = !mv && depth && g_bt.getView && (Renderer() == kRendererD3D11 || Renderer() == kRendererD3D12);
    if (rebuild && !Alive(g_bt.mvDummy))
    {
        FreeTexture(g_bt.mvDummy, g_bt.mvDummyHandle);
        g_bt.mvDummy = NewTexture(16, 16, kRgHalf, false, g_bt.mvDummyHandle);
    }
    if (rebuild && g_bt.mvDummy)
        mv = TextureRef(g_bt.mvDummy), mw = w, mh = h;
    bool ok = color && output && mv && depth && mw >= w && mh >= h && dw >= w && dh >= h;
    static bool logged; // main thread
    if (!logged && (logged = true))
        Log("built-in TAA %ux%u: motion vectors %s (%ux%u), depth %s (%ux%u)", w, h, mv ? "found" : "MISSING", mw, mh,
            depth ? "found" : "MISSING", dw, dh);
    if (!ok)
    {
        // The first frame after requesting them has none yet; a camera that never gets them stops being jittered.
        if (camera != g_bt.missCamera)
            g_bt.missCamera = camera, g_bt.misses = 0;
        if (++g_bt.misses == 60)
        {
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
    f = { color, depth, mv, nullptr, output };
    f.key = camera;
    SetCamera(f, camera);
    f.source = "Built-in TAA (Force TAA)";
    f.init = { w, h, w, h, QualityFor(w, w), {}, TaaFlags(hdr), 0 };
    // As PPv1: the image is shifted by -offset (pixels), NGX gets -offset.
    f.exec = {
        0, 0.0f, -static_cast<float>(w), -static_cast<float>(h), -g_bt.jitterX, -g_bt.jitterY, 1.0f, 0, 0, w, h, 0, 0, 0
    };
    if (g_bt.prevCamera != camera || g_bt.prevBody != g_bt.body) // a new camera or ground body: no motion this frame
        memcpy(g_bt.prevProj, g_bt.camProj, sizeof(Mat4)), memcpy(g_bt.prevView, g_bt.camView, sizeof(Mat4));
    // Depth was rendered jittered: positions come back through the jittered projection, and last frame's projection
    // gets this frame's jitter too, so it cancels out of the motion (else a still camera got the jitter as motion).
    Mat4 prevShifted;
    memcpy(prevShifted, g_bt.prevProj, sizeof(Mat4));
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++)
            prevShifted[r][c] += g_bt.camProjJittered[r][c] - g_bt.camProj[r][c];
    if (rebuild && FillRebuild(f.rebuild, g_bt.camProjJittered, g_bt.camView, prevShifted, g_bt.prevView, 2.0f))
    {
        static bool told, toldBody; // main thread
        if (!told && (told = true))
            Log("built-in TAA: no motion vectors from Unity, camera motion rebuilt from depth");
        if (g_bt.body && !toldBody && (toldBody = true))
            Log("built-in TAA: rebuilt motion relative to the player's ground body (GroundBodyMotion)");
    }
    // ObjectMotion: the meshes that moved since last frame, relative to the ground body as the rebuild is (unity.cpp).
    // Drawn with Unity's motion shader where the build has it (below, in the command buffer); else as boxes over the
    // rebuilt motion (D3D11), from the rebuild's views, before last frame's is replaced here.
    MoverCamera mc {};
    bool objects = f.rebuild.on && g_opt.objectMotion && MoversAvailable();
    if (objects)
    {
        memcpy(mc.view, g_bt.viewCols, sizeof mc.view), memcpy(mc.proj, g_bt.jitteredCols, sizeof mc.proj);
        memcpy(mc.nonJittered, g_bt.projCols, sizeof mc.nonJittered);
        if ((mc.body = g_bt.body) != nullptr)
            memcpy(mc.bodyToWorld, g_bt.bodyCols, sizeof mc.bodyToWorld);
    }
    bool draw = objects && MoversCanDraw();
    if (objects && !draw && Renderer() == kRendererD3D11)
        f.rebuild.boxes = BoxMovers(camera, mc, g_bt.camView, g_bt.prevView);
    memcpy(g_bt.prevProj, g_bt.camProj, sizeof(Mat4)), memcpy(g_bt.prevView, g_bt.camView, sizeof(Mat4)),
        g_bt.prevCamera = camera;
    g_bt.prevBody = g_bt.body;
    void* cmd = g_bt.cmd;
    // The camera's target as it is now: an intermediate texture (image effects) or the backbuffer.
    void* active = CallManaged<void*>(g_bt.active);
    Rti target = RtiOf(kCameraTarget, active), in = RtiOf(0, g_bt.in);
    ClearCommandBuffer(cmd);
    // From the backbuffer, Unity's blit keeps its rows as they are, top first, where a texture of Unity's (depth,
    // motion vectors) holds the image bottom first; the blit back to the backbuffer turns it over. So the copy in is
    // flipped, through the output texture (NGX overwrites it), as a blit from the backbuffer ignores scale and offset:
    // colour then lines up with depth and motion vectors (ATLYSS: the menu and character screen cameras draw to the
    // screen, the gameplay camera into a texture).
    if (active)
        Blit(cmd, target, in);
    else
        Blit(cmd, target, RtiOf(0, g_bt.out)), BlitTextureFlipped(cmd, g_bt.out, in);
    // ObjectMotion drawn: kept over the rebuilt camera motion, nothing taken off (unjittered)
    if (draw && EnsureDrawnMotion(w, h))
    {
        void* depthTexture = GlobalTexture(g_gt.depthId);
        if (Alive(depthTexture) && DrawMovers(cmd, camera, g_bt.mvDrawn, RtiOf(0, depthTexture), mc))
        {
            f.mv = TextureRef(g_bt.mvDrawn);
            f.rebuild.keepObjects = true;
            f.rebuild.fix[0] = f.rebuild.fix[1] = f.rebuild.fix[2] = f.rebuild.fix[3] = 0.0f;
        }
    }
    // ObjectMotion as boxes: each numbered mover's own pixels, for the box pass to give it alone its motion
    if (f.rebuild.boxes && f.rebuild.boxes->count && EnsureIds(w, h))
    {
        void* depthTexture = GlobalTexture(g_gt.depthId);
        if (Alive(depthTexture) && DrawMoverIds(cmd, g_bt.ids, RtiOf(0, depthTexture), mc))
            f.rebuild.boxIds = TextureRef(g_bt.ids);
    }
    if (f.rebuild.on)
        IssueRebuildEvent(cmd, &f); // f's depth / motion vectors become ours, rebuilt
    IssueNgxEvent(cmd, &f);
    target = RtiOf(kCameraTarget, active);
    BlitTexture(cmd, g_bt.out, target);
    CallManaged<void>(g_bt.execute, cmd);
}

// From runtime_invoke on every managed invoke: applies or undoes the MSAA change from an Update message.
void BuiltinTaaOnMainThread(const MethodInfo* invoked)
{
    if (!g_bt.msaaOffWanted && !g_bt.savedMsaa)
        return;
    if (GetCurrentThreadId() != g_bt.mainThread)
        return;
    const char* n = InvokedMethodName(invoked);
    if (!n || strcmp(n, "Update"))
        return;
    bool on = BuiltinTaaOn();
    if (g_bt.msaaOffWanted && on)
    {
        int msaa = CallManaged<int>(g_bt.msaa);
        if (msaa > 1)
        {
            if (!g_bt.savedMsaa)
                Log("built-in TAA: MSAA off while it runs (QualitySettings.antiAliasing %d -> 0)", msaa);
            g_bt.savedMsaa = msaa; // the game's latest value, when it sets its own again
            CallManaged<void>(g_bt.setMsaa, 0);
        }
    }
    else if (g_bt.savedMsaa && !on && CallManaged<int>(g_bt.msaa) == 0)
    {
        Log("built-in TAA: off, MSAA back (QualitySettings.antiAliasing %d)", g_bt.savedMsaa);
        CallManaged<void>(g_bt.setMsaa, g_bt.savedMsaa);
        g_bt.savedMsaa = 0;
    }
    else if (g_bt.savedMsaa && !on)
    {
        g_bt.savedMsaa = 0; // the game changed it meanwhile: its value stays
    }
    g_bt.msaaOffWanted = false;
}

static void InstallScatterer();
static void InstallCtaa();

void InstallBuiltinTaa()
{
    if (!BuiltinOnly())
        return; // HDRP / URP / PPv2 (when its layer cannot be watched) have their own TAA paths
    void* camera = FindClass("UnityEngine", "Camera");
    // With its engine binding: IL2CPP strips the wrappers a game never calls (TUNIC, Prodeus)
    auto cam = [&](const char* name, int params)
    {
        std::string icall = std::string("UnityEngine.Camera::") + name;
        return FindManaged("UnityEngine", "Camera", name, params, icall.c_str());
    };
    g_bt.main = cam("get_main", 0), g_bt.width = cam("get_pixelWidth", 0), g_bt.height = cam("get_pixelHeight", 0);
    g_bt.getDepthMode = cam("get_depthTextureMode", 0), g_bt.setDepthMode = cam("set_depthTextureMode", 1);
    g_bt.setProjection = FindManaged("UnityEngine", "Camera", "set_projectionMatrix", 1,
                                     "UnityEngine.Camera::set_projectionMatrix_Injected");
    g_bt.setNonJittered = FindManaged("UnityEngine", "Camera", "set_nonJitteredProjectionMatrix", 1,
                                      "UnityEngine.Camera::set_nonJitteredProjectionMatrix_Injected");
    g_bt.reset =
        FindManaged("UnityEngine", "Camera", "ResetProjectionMatrix", 0, "UnityEngine.Camera::ResetProjectionMatrix");
    g_bt.targetTexture = cam("get_targetTexture", 0);
    g_bt.allowHdr = cam("get_allowHDR", 0), g_bt.allowMsaa = cam("get_allowMSAA", 0);
    g_bt.orthographic = cam("get_orthographic", 0);
    g_bt.getProjection = cam("get_projectionMatrix", 0).method;
    g_bt.getView = cam("get_worldToCameraMatrix", 0).method;
    g_bt.getPlayerController = FindManaged("", "Locator", "GetPlayerController", 0, nullptr); // Outer Wilds only
    g_bt.getGroundBody = FindManaged("", "PlayerCharacterController", "GetGroundBody", 0, nullptr);
    g_bt.getLastGroundBody = FindManaged("", "PlayerCharacterController", "GetLastGroundBody", 0, nullptr);
    if (!g_bt.getGroundBody.found())
        g_bt.getLastGroundBody = {};
    g_bt.getTransform =
        FindManaged("UnityEngine", "Component", "get_transform", 0, "UnityEngine.Component::get_transform");
    void* transformClass = FindClass("UnityEngine", "Transform");
    g_bt.getLocalToWorld =
        transformClass ? il2cpp.methodFromName(transformClass, "get_localToWorldMatrix", 0) : nullptr;
    if (!g_bt.getPlayerController.found() || !g_bt.getTransform.found() || !g_bt.getLocalToWorld)
        g_bt.getLastGroundBody = {};
    g_bt.depth = cam("get_depth", 0), g_bt.clearFlags = cam("get_clearFlags", 0),
    g_bt.cullingMask = cam("get_cullingMask", 0);
    g_bt.frameCount = FindManaged("UnityEngine", "Time", "get_frameCount", 0, "UnityEngine.Time::get_frameCount");
    if (void* object = FindClass("UnityEngine", "Object"))
    {
        const MethodInfo* name = il2cpp.methodFromName(object, "get_name", 0);
        g_bt.name = { name && !IsStub(name) ? name : nullptr, nullptr };
    }
    g_bt.msaa = FindManaged("UnityEngine", "QualitySettings", "get_antiAliasing", 0,
                            "UnityEngine.QualitySettings::get_antiAliasing");
    g_bt.setMsaa = FindManaged("UnityEngine", "QualitySettings", "set_antiAliasing", 1,
                               "UnityEngine.QualitySettings::set_antiAliasing");
    const MethodInfo* preCull = camera ? il2cpp.methodFromName(camera, "FireOnPreCull", 1) : nullptr;
    const MethodInfo* postRender = camera ? il2cpp.methodFromName(camera, "FireOnPostRender", 1) : nullptr;

    bool rtApi = ResolveRtApi();
    const MethodInfo* active = g_rt.rtClass ? il2cpp.methodFromName(g_rt.rtClass, "get_active", 0) : nullptr;
    g_bt.active = { active && !IsStub(active) ? active : nullptr, nullptr };
    const MethodInfo* execute =
        MethodWithParams(FindClass("UnityEngine", "Graphics"), "ExecuteCommandBuffer", { g_rt.cbClass });
    g_bt.execute = { execute, !execute && il2cpp.resolveIcall
                                  ? il2cpp.resolveIcall("UnityEngine.Graphics::ExecuteCommandBuffer")
                                  : nullptr };

    struct Need
    {
        const char* name;
        bool found;
    } needs[] = {
        { "Camera.main", g_bt.main.found() },
        { "Camera.cullingMask, Time.frameCount (a view camera without Camera.main)",
          g_bt.cullingMask.found() && g_bt.frameCount.found() },
        { "Camera.pixelWidth/Height", g_bt.width.found() && g_bt.height.found() },
        { "Camera.depthTextureMode", g_bt.getDepthMode.found() && g_bt.setDepthMode.found() },
        { "Camera.projectionMatrix getter", g_bt.getProjection != nullptr },
        { "Camera.projectionMatrix setter", g_bt.setProjection.found() },
        { "Camera.nonJitteredProjectionMatrix setter", g_bt.setNonJittered.found() },
        { "Camera.ResetProjectionMatrix", g_bt.reset.found() },
        { "Camera.targetTexture", g_bt.targetTexture.found() },
        { "Camera.allowHDR", g_bt.allowHdr.found() },
        { "Camera.allowMSAA", g_bt.allowMsaa.found() },
        { "Camera.orthographic", g_bt.orthographic.found() },
        { "QualitySettings.antiAliasing", g_bt.msaa.found() },
        { "Camera.FireOnPreCull/FireOnPostRender", preCull && postRender && !IsStub(preCull) && !IsStub(postRender) },
        { "textures of ours (see above)", rtApi },
        { "CommandBuffer.Blit(Texture, RenderTargetIdentifier)", g_rt.blitTexture || g_rt.blitTextureIcall },
        { "RenderTexture.active", g_bt.active.found() },
        { "CommandBuffer() / Clear", g_rt.cbCtor && g_rt.cbClear },
        { "Graphics.ExecuteCommandBuffer", g_bt.execute.found() },
        { "global textures", ResolveGlobalTextureApi() && HasGlobalTexture() },
        { "RenderTexture getters",
          FindClass("UnityEngine", "RenderTexture") && il2cpp.methodFromName(g_rt.rtClass, "get_width", 0) },
    };
    // Every missing piece in one line: a remote log should not need another round to find the next one
    char missing[1024] = "";
    for (const Need& n : needs)
        if (!n.found)
            strcat_s(missing, *missing ? "; " : ""), strcat_s(missing, n.name);
    if (*missing)
        return Log("built-in TAA unavailable, missing (stripped?): %s", missing);
    // RenderTexture size getters (TextureInput), unless PPv1 resolved them
    if (!g_rt.getWidth)
    {
        auto getter = [&](const char* name)
        {
            const MethodInfo* m = il2cpp.methodFromName(g_rt.rtClass, name, 0);
            return m && !IsStub(m) ? m : nullptr;
        };
        g_rt.getWidth = getter("get_width"), g_rt.getHeight = getter("get_height"),
        g_rt.getFormat = getter("get_format");
        if (!g_rt.getWidth || !g_rt.getHeight || !g_rt.getFormat) // stripped (Prodeus): native sizes, D3D11 / D3D12
            g_rt.getWidth = g_rt.getHeight = g_rt.getFormat = nullptr, Log("built-in TAA: sizes from native textures");
    }
    g_bt.hooked = PreHook(preCull, &PreFireOnPreCull, &g_bt.origPreCull) &&
                  PreHook(postRender, &PreFireOnPostRender, &g_bt.origPostRender);
    Log("built-in TAA (%s): %s",
        g_found.ppv2   ? "alongside PPv2, until a layer of it renders"
        : g_found.ppv1 ? "alongside PPv1, while its TAA is off"
                       : "no post-processing stack",
        g_bt.hooked ? "available (ForceTaa)" : "hooks failed");
    if (g_bt.hooked)
        InstallScatterer(), InstallCtaa(), InstallMovers(); // ObjectMotion where Unity draws no motion vectors (Outer Wilds)
}

bool BuiltinTaaHooked() { return g_bt.hooked; }
bool GroundBodyAvailable() { return g_bt.getLastGroundBody.found(); }

// --- Livenda's CTAA (Frontier Hunter): off on the camera built-in Force TAA runs on ---
// It jitters the camera and blends frames in OnRenderImage, after ours. With CTAA_Enabled false both only pass through;
// the game switches the component's own `enabled`, not this. How it works: docs/DESIGN.md, "CTAA". Main thread.
static struct
{
    size_t enabled; // CTAA_PC.CTAA_Enabled
    void* origPreCull;
    std::unordered_set<void*> off; // the components turned off, compared only (they may be gone)
} g_ctaa;

static void PreCtaaPreCull(void* self, void*, void*, void*)
{
    if (!self)
        return;
    // Only once ours ran on this camera: others (Frontier Hunter's character screen) keep CTAA.
    // shortcut: Camera.main only; a CTAA game that tags no camera would need the view camera here too
    void* camera = BuiltinTaaOn() ? CallManaged<void*>(g_bt.main) : nullptr;
    bool ours = camera && camera == g_bt.prevCamera && camera != g_bt.offCamera &&
                CallManaged<void*>(g_bt.getTransform, self) == CallManaged<void*>(g_bt.getTransform, camera);
    uint8_t& enabled = static_cast<uint8_t*>(self)[g_ctaa.enabled];
    if (ours && enabled)
    {
        static bool told;
        if (!told && (told = true))
            Log("CTAA: the game's own TAA off on the camera Force TAA runs on");
        enabled = 0, g_ctaa.off.insert(self);
    }
    else if (!ours && g_ctaa.off.erase(self))
        enabled = 1;
}

static void InstallCtaa()
{
    void* ctaa = FindClass("", "CTAA_PC");
    if (!ctaa)
        return;
    bool ok = g_bt.getTransform.found();
    g_ctaa.enabled = FieldOffset(ctaa, "CTAA_Enabled", false, ok);
    const MethodInfo* preCull = il2cpp.methodFromName(ctaa, "OnPreCull", 0);
    ok = ok && preCull && !IsStub(preCull) && PreHook(preCull, &PreCtaaPreCull, &g_ctaa.origPreCull);
    Log("CTAA found: %s", ok ? "goes off on the camera Force TAA runs on"
                             : "its API changed, turn the game's TAA off in its settings");
}

// --- Kerbal Space Program's Scatterer mod: its own TAA and SMAA off while built-in Force TAA runs ---
// Under ours Scatterer's own TAA / SMAA would jitter, blur (two temporal resolves) and keep old sky motion vectors.
// How it works: docs/DESIGN.md, "Scatterer mod". Main thread.
static struct
{
    size_t settings, taa, smaa; // Scatterer.mainSettings; MainSettingsReadWrite's two bools
    void *origInit, *origSave;  // PreHook trampolines
    uint8_t* object;            // the settings object changed for this scene
    bool taaWas, smaaWas;       // its values before
    bool found, hooked, active;
    bool handled; // an Init ran while Force TAA ran (both off from then on)
} g_scatterer;

static void PreScattererInit(void* self, void*, void*, void*)
{
    if (!self || !BuiltinTaaOn())
        return;
    g_scatterer.handled = true;
    uint8_t* s = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(self) + g_scatterer.settings);
    if (!s || (!s[g_scatterer.taa] && !s[g_scatterer.smaa]))
        return;
    if (s != g_scatterer.object || !g_scatterer.active)
        g_scatterer.taaWas = s[g_scatterer.taa] != 0, g_scatterer.smaaWas = s[g_scatterer.smaa] != 0;
    Log("Scatterer: its TAA (%s) and SMAA (%s) off for this scene, Force TAA runs (its settings file unchanged)",
        s[g_scatterer.taa] ? "was on" : "off", s[g_scatterer.smaa] ? "was on" : "off");
    s[g_scatterer.taa] = s[g_scatterer.smaa] = 0;
    g_scatterer.object = s, g_scatterer.active = true;
}

// The values the file had, unless Scatterer's own menu turned one on meanwhile (the user's choice then stands).
static void PreScattererSave(void* self, void*, void*, void*)
{
    uint8_t* s = static_cast<uint8_t*>(self);
    if (!g_scatterer.active || s != g_scatterer.object)
        return;
    if (!s[g_scatterer.taa])
        s[g_scatterer.taa] = g_scatterer.taaWas;
    if (!s[g_scatterer.smaa])
        s[g_scatterer.smaa] = g_scatterer.smaaWas;
    g_scatterer.active = false;
}

static void InstallScatterer()
{
    void* scatterer = FindClass("Scatterer", "Scatterer");
    void* settings = FindClass("Scatterer", "MainSettingsReadWrite");
    if (!scatterer || !settings)
        return;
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
const char* ScattererNote()
{
    if (!g_scatterer.found)
        return nullptr;
    if (!g_scatterer.hooked)
        return "Scatterer: turn its TAA and SMAA off in its menu (the bridge could not)";
    if (!g_opt.forceTaa)
        return "Scatterer: its TAA and SMAA as set in its menu (Force TAA is off)";
    return g_scatterer.handled
               ? "Scatterer: its TAA and SMAA are off while Force TAA runs (its settings file unchanged)"
               : "Scatterer: its TAA and SMAA go off from the next scene while Force TAA runs";
}
