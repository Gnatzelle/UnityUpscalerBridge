// ppv1.cpp: Post Processing Stack v1 TAA (built-in pipeline) and its Force TAA.
#include "unity.h"

// --- Post Processing Stack v1 (built-in pipeline): TaaComponent.Render(RenderTexture source, RenderTexture
// destination) --- v1 renders in OnRenderImage with real RenderTextures: source, destination and Unity's camera motion
// vectors and depth (which v1's TAA requests from the camera, found by global name as for PPv2) go as render-buffer
// references (TextureRef), sized from the managed RenderTexture, so the main thread never waits for the render thread.
// v1 records no command buffer: NGX is queued with GL.IssuePluginEvent, whose callback only gets an event id, which
// carries the g_frames slot.

static struct
{
    void (*orig)(uint8_t* self, void* source, void* destination, const MethodInfo* method);
    Managed issue;          // GL.IssuePluginEvent(IntPtr, int)
    size_t jitter, reset;   // TaaComponent: jitterVector (UV units), m_ResetHistory
    size_t context, camera; // TaaComponent.context (PostProcessingContext), its camera; optional
    void (*origSetProjection)(uint8_t* self, void* jitteredFunc, const MethodInfo* method);
    bool bridged;         // main thread: the last TaaComponent.Render went to NGX (else v1's own TAA ran)
    ULONGLONG lastRender; // main thread: tick v1's TAA last ran (or was forced on)
    bool (*origActive)(uint8_t* self, const MethodInfo* method); // TaaComponent.active
    size_t interrupted; // PostProcessingContext.interrupted (debug views); optional
    Managed main;       // Camera.main
} g_pp1;

// TaaComponent.SetProjectionMatrix applies v1's jitter and draws transparents unjittered; while the bridge replaces
// v1's TAA (its previous Render went to NGX), they keep it. Runs before Render, so it follows the last frame's outcome.
static void HookedPp1SetProjection(uint8_t* self, void* jitteredFunc, const MethodInfo* method)
{
    g_pp1.origSetProjection(self, jitteredFunc, method);
    uint8_t* context = g_pp1.context != kNoField ? *reinterpret_cast<uint8_t**>(self + g_pp1.context) : nullptr;
    void* camera = context && g_pp1.camera != kNoField ? *reinterpret_cast<void**>(context + g_pp1.camera) : nullptr;
    if (camera && g_pp1.bridged && g_opt.taa && g_opt.jitterTransparents && !g_disabled)
        JitterTransparents(camera);
    if (camera && g_opt.cameraMotionVectors && g_opt.taa && !g_disabled)
        PpCaptureMatrices(camera);
}

// Force TAA on PPv1: games ship v1 with its TAA compiled in but never select it (Life is Strange: Before the Storm
// Remastered, where IL2CPP also stripped the Camera / RenderTexture methods the bridge's own built-in TAA needs). v1
// then does all of it from this property: depth + motion vectors requested, the projection jittered, Render called,
// which the bridge sends to NGX. Camera.main only, as the built-in TAA.
static bool HookedPp1TaaActive(uint8_t* self, const MethodInfo* method)
{
    if (g_pp1.origActive(self, method))
        return true;
    if (!g_opt.forceTaa || !g_opt.taa || g_disabled || g_pp1.context == kNoField || g_pp1.camera == kNoField)
        return false;
    uint8_t* context = *reinterpret_cast<uint8_t**>(self + g_pp1.context);
    if (!context || (g_pp1.interrupted != kNoField && context[g_pp1.interrupted]))
        return false;
    void* camera = *reinterpret_cast<void**>(context + g_pp1.camera);
    if (!camera || camera != CallManaged<void*>(g_pp1.main))
        return false;
    static bool logged; // main thread
    if (!logged && (logged = true))
        Log("PPv1 TAA forced on for Camera.main (Force TAA)");
    g_pp1.lastRender = GetTickCount64();
    return true;
}

void __stdcall OnGlEvent(int eventId)
{
    Frame* f = &g_frames[(eventId - kGlEvent) & 15];
    if (f->rebuild.on)
        RebuildInputs(*f); // f's depth / motion vectors become ours, camera motion rebuilt
    OnRenderEvent(0, f);
}

static void HookedPp1TaaRender(uint8_t* self, void* source, void* destination, const MethodInfo* method)
{
    g_pp1.bridged = false;
    g_pp1.lastRender = GetTickCount64();
    // v1's destination is a plain render target, written through an output twin (ngx.cpp, ngx_vk.cpp).
    if (!g_disabled && g_opt.taa && source && destination &&
        (Renderer() == kRendererD3D11 || Renderer() == kRendererD3D12 || Renderer() == kRendererVulkan))
    {
        EnsureGlobalIds();
        uint32_t w = 0, h = 0, ow = 0, oh = 0, mw = 0, mh = 0, dw = 0, dh = 0;
        bool hdr = false, unused = false;
        void* color = TextureInput(source, w, h, hdr);
        void* output = TextureInput(destination, ow, oh, unused);
        void* mv = TextureInput(GlobalTexture(g_gt.mvId), mw, mh, unused);
        void* depth = TextureInput(GlobalTexture(g_gt.depthId), dw, dh, unused, true);
        bool sized = color && output && w && h && ow == w && oh == h; // NGX writes a w x h output
        bool mvOk = sized && mv && mw >= w && mh >= h;
        bool depthOk = sized && depth && dw >= w && dh >= h;
        static bool logged; // main thread
        if (sized && !logged && (logged = true))
            Log("PPv1 TAA %ux%u: motion vectors %s (%ux%u), depth %s (%ux%u)", w, h, mvOk ? "found" : "MISSING", mw, mh,
                depthOk ? "found" : "MISSING", dw, dh);
        if (mvOk && depthOk)
        {
            const float* jitter = reinterpret_cast<const float*>(self + g_pp1.jitter); // offset / camera size
            unsigned slot = g_frameIndex++ % 16;
            Frame& f = g_frames[slot];
            f = { color, depth, mv, nullptr, output };
            f.key = self; // one TaaComponent per camera
            uint8_t* context = g_pp1.context != kNoField ? *reinterpret_cast<uint8_t**>(self + g_pp1.context) : nullptr;
            void* camera =
                context && g_pp1.camera != kNoField ? *reinterpret_cast<void**>(context + g_pp1.camera) : nullptr;
            SetCamera(f, camera);
            PpFillRebuild(f, camera, "PPv1"); // CameraMotionVectors; OnGlEvent rebuilds before NGX
            f.source = "PPv1 TAA pass";
            f.init = { w, h, w, h, QualityFor(w, w), {}, 0x2 | 0x8 | (hdr ? 0x1u | kAutoExposure : 0u), 0 };
            // v1 shifts the image by -offset (pixels) like HDRP, and HDRP hands DLSS -taaJitter.
            f.exec = { self[g_pp1.reset] ? 1 : 0,
                       0.0f,
                       -static_cast<float>(w),
                       -static_cast<float>(h),
                       -jitter[0] * static_cast<float>(w),
                       -jitter[1] * static_cast<float>(h),
                       1.0f,
                       0,
                       0,
                       w,
                       h,
                       0,
                       0,
                       0 };
            self[g_pp1.reset] = 0; // consumed, as v1's own Render does
            g_pp1.bridged = true;
            auto callback = reinterpret_cast<void*>(&OnGlEvent);
            CallManaged<void>(g_pp1.issue, callback, kGlEvent + static_cast<int>(slot));
            return; // NGX writes v1's destination instead of its TAA shader
        }
    }
    g_pp1.orig(self, source, destination, method);
}

void InstallPpv1Hooks()
{
    void* taa = FindClass("UnityEngine.PostProcessing", "TaaComponent");
    if (!taa)
        return; // no Post Processing Stack v1
    g_found.ppv1 = true;
    const MethodInfo* render = il2cpp.methodFromName(taa, "Render", 2);
    g_pp1.issue = FindManaged("UnityEngine", "GL", "IssuePluginEvent", 2, "UnityEngine.GL::GLIssuePluginEvent");
    bool ok = render && !IsStub(render) && g_pp1.issue.found() && ResolveGlobalTextureApi() && HasGlobalTexture();
    g_pp1.jitter = FieldOffset(taa, "<jitterVector>k__BackingField", false, ok);
    g_pp1.reset = FieldOffset(taa, "m_ResetHistory", false, ok);
    g_pp1.context = OptionalOffset(taa, "context", false);
    g_pp1.camera = g_pp1.context != kNoField ? OptionalOffset(FieldClass(taa, "context"), "camera", false) : kNoField;
    if (void* rt = FindClass("UnityEngine", "RenderTexture"))
    {
        auto getter = [&](const char* name) -> const MethodInfo*
        {
            const MethodInfo* m = il2cpp.methodFromName(rt, name, 0);
            return m && !IsStub(m) ? m : nullptr;
        };
        g_rt.getWidth = getter("get_width"), g_rt.getHeight = getter("get_height"),
        g_rt.getFormat = getter("get_format");
        if (!g_rt.getWidth || !g_rt.getHeight || !g_rt.getFormat)
            g_rt.getWidth = g_rt.getHeight = g_rt.getFormat = nullptr;
    }
    if (!ok)
        return Log("PPv1 present but its TAA API changed, PPv1 TAA path off (Render %s, IssuePluginEvent %s, global "
                   "textures %s, jitter %s, reset %s)",
                   !render          ? "missing"
                   : IsStub(render) ? "stub"
                                    : "ok",
                   g_pp1.issue.found() ? "ok" : "missing", HasGlobalTexture() ? "ok" : "missing",
                   il2cpp.fieldFromName(taa, "<jitterVector>k__BackingField") ? "ok" : "missing",
                   il2cpp.fieldFromName(taa, "m_ResetHistory") ? "ok" : "missing");
    if (!Hook(render, reinterpret_cast<void*>(&HookedPp1TaaRender), &g_pp1.orig))
        return Log("PPv1 TAA path off");
    g_pp1.main = FindManaged("UnityEngine", "Camera", "get_main", 0, "UnityEngine.Camera::get_main");
    g_pp1.interrupted =
        g_pp1.context != kNoField ? OptionalOffset(FieldClass(taa, "context"), "interrupted", false) : kNoField;
    const MethodInfo* active = il2cpp.methodFromName(taa, "get_active", 0);
    bool forceable = g_pp1.camera != kNoField && g_pp1.main.found() && active && !IsStub(active) &&
                     Hook(active, reinterpret_cast<void*>(&HookedPp1TaaActive), &g_pp1.origActive);
    const MethodInfo* setProjection = il2cpp.methodFromName(taa, "SetProjectionMatrix", 1);
    if (g_pp1.camera != kNoField && setProjection && !IsStub(setProjection))
        Hook(setProjection, reinterpret_cast<void*>(&HookedPp1SetProjection), &g_pp1.origSetProjection);
    ResolvePpMatrices(); // CameraMotionVectors
    Log("hooked PPv1 TaaComponent.Render: jitter +0x%zX reset +0x%zX, sizes from %s; Force TAA %s", g_pp1.jitter,
        g_pp1.reset, g_rt.getWidth ? "RenderTexture getters" : "native textures",
        forceable ? "turns v1's TAA on" : "unavailable (TaaComponent.active, its camera or Camera.main missing)");
}

bool Ppv1Hooked() { return g_pp1.orig != nullptr; }
bool Ppv1RebuildAvailable() { return g_pp1.orig && g_pp1.origSetProjection && g_ppMv.getProj; }
bool Ppv1Forceable() { return g_pp1.origActive != nullptr; }
// v1's own TAA ran (or was forced on) within the last second: built-in TAA stays out.
bool Ppv1TaaRecent() { return g_pp1.lastRender && GetTickCount64() - g_pp1.lastRender <= 1000; }
