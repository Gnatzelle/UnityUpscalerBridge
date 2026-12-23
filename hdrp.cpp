// hdrp.cpp: HDRP DLSS / FSR2 / STP / TAA capture points, FSR 1 -> TAAU, TND fallback and jitter fix.
#include "bridge.h"

// Replaces UpscalerContext.Execute in DLSSContext's vtable only, so every call here is HDRP's DLSS pass.
void HookedExecute(void* self, void* cmd, uint8_t* params, const MethodInfo* method)
{
    if (!g_disabled)
    {
        auto native = [&](size_t off) { return TextureRef(*reinterpret_cast<void**>(params + off + g_game.texture)); };
        Frame& f = g_frames[g_frameIndex++ % 16];
        f = {}; // the slot is reused: nothing from an earlier frame carries over
        f.color = native(g_game.color);
        f.depth = native(g_game.depth);
        f.mv = native(g_game.mv);
        f.exposure = native(g_game.exposure);
        f.output = native(g_game.output);
        if (f.color && f.depth && f.mv && f.output)
        {
            memcpy(&f.init, static_cast<uint8_t*>(self) + g_game.initData, sizeof f.init);
            memcpy(&f.exec, static_cast<uint8_t*>(self) + g_game.execData, sizeof f.exec);
            f.key = self;
            f.source = "TND DLSSContext"; // no camera here: near/far stay 0
            IssueNgxEvent(cmd, &f);
            return; // NGX replaces TND's FSR3 pass for this frame
        }
    }
    g_game.origExecute(self, cmd, params, method);
}

// TND path; `absent` is set when the game does not ship the TND framework at all.
bool ResolveTnd(bool& absent)
{
    void* upscalerContext = FindClass("TND.Upscaling.Framework", "UpscalerContext");
    if (!upscalerContext)
        return absent = true, Log("TND framework not present, TND path off"), false;
    void* dispatchParams = FindClass("TND.Upscaling.Framework", "UpscalerDispatchParams");
    void* textureRef = FindClass("TND.Upscaling.Framework", "TextureRef");
    void* dlssContext = FindClass("UnityEngine.Rendering.HighDefinition.NVIDIA", "DLSSContext");
    if (!dispatchParams || !textureRef || !dlssContext)
        return false;

    g_game.execute = il2cpp.methodFromName(upscalerContext, "Execute", 2);
    bool ok = g_game.execute != nullptr;
    g_game.initData = FieldOffset(dlssContext, "_initData", false, ok);
    g_game.execData = FieldOffset(dlssContext, "_executeData", false, ok);
    g_game.color = FieldOffset(dispatchParams, "inputColor", true, ok);
    g_game.depth = FieldOffset(dispatchParams, "inputDepth", true, ok);
    g_game.mv = FieldOffset(dispatchParams, "inputMotionVectors", true, ok);
    g_game.exposure = FieldOffset(dispatchParams, "inputExposure", true, ok);
    g_game.output = FieldOffset(dispatchParams, "outputColor", true, ok);
    g_game.texture = FieldOffset(textureRef, "_texture", true, ok);
    if (!ok)
    { // permanent: stop polling and never hook with half-resolved offsets
        g_game.execute = nullptr;
        return absent = true, Log("TND types found but a method/field is missing (framework changed?), TND path off"),
               false;
    }
    Log("resolved: DLSSContext init +0x%zX exec +0x%zX, dispatch color +0x%zX depth +0x%zX mv +0x%zX "
        "exposure +0x%zX output +0x%zX, TextureRef._texture +0x%zX",
        g_game.initData, g_game.execData, g_game.color, g_game.depth, g_game.mv, g_game.exposure, g_game.output,
        g_game.texture);
    return true;
}

// The vtable entry {methodPointer, MethodInfo*} for the inherited Execute inside DLSSContext's
// Il2CppClass; it is filled once the class is initialised (first DLSSContext created).
// The scan can run past the class allocation before the vtable is filled, hence SEH.
void** FindVtableSlot(void* dlssContext)
{
    auto words = static_cast<void**>(dlssContext);
    __try
    {
        for (size_t i = 0; i < 0x800 / sizeof(void*); i++)
            if (words[i] == g_game.execute->methodPointer && words[i + 1] == g_game.execute)
                return &words[i];
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return nullptr;
}

// --- HDRP capture points (no TND needed) ---

static struct
{
    size_t jitter, width, height, viewport, reset; // HDCamera: taaJitter, actual size, finalViewport, reset flag
    size_t extra;                                  // HDCamera.m_AdditionalCameraData
    size_t camera;                                 // HDCamera.camera (optional: FSR near/far/FOV)
    size_t useCustom, customQuality;               // HDAdditionalCameraData per-camera DLSS quality (optional)
} g_cam;

// Queues one NGX evaluation on `cmd` (a CommandBuffer). Render size and jitter come from HDCamera and follow
// HDRP's DLSS pass: jitter = -taaJitter.xy (pixels), MV scale = -render size.
static bool QueueNgx(void* cmd, const uint8_t* cam, void* color, void* depth, void* mv, void* output,
                     const float* viewport, bool reset, float preExposure, uint32_t flags, const char* source,
                     void* mask = nullptr)
{
    if (!cmd || !color || !depth || !mv || !output)
        return false;
    const float* jitter = reinterpret_cast<const float*>(cam + g_cam.jitter);
    uint32_t inW = *reinterpret_cast<const uint32_t*>(cam + g_cam.width);
    uint32_t inH = *reinterpret_cast<const uint32_t*>(cam + g_cam.height);
    uint32_t outW = static_cast<uint32_t>(viewport[2]), outH = static_cast<uint32_t>(viewport[3]); // Rect x, y, w, h
    if (!inW || !inH || !outW || !outH)
        return false; // a minimised window: NGX would fail and disable the bridge
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = { color, depth, mv, nullptr, output };
    f.mask = mask;
    f.key = cam;
    f.source = source;
    SetCamera(f, g_cam.camera != kNoField ? *reinterpret_cast<void* const*>(cam + g_cam.camera) : nullptr);
    f.init = { inW, inH, outW, outH, QualityFor(inW, outW), {}, flags, 0 };
    f.exec = { reset ? 1 : 0,
               0.0f,
               -static_cast<float>(inW),
               -static_cast<float>(inH),
               -jitter[0],
               -jitter[1],
               preExposure,
               0,
               0,
               inW,
               inH,
               0,
               0,
               0 };
    IssueNgxEvent(cmd, &f);
    return true;
}

using TaaRecordFn = void* (*) (void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*);
using TaaExecuteFn = void (*)(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method);

static struct
{
    TaaRecordFn origRecord;
    TaaExecuteFn origExecute;
    const MethodInfo* handleToRt; // TextureHandle -> RenderTexture (op_Implicit)
    // Set while recording the pass, read when it executes: HDRP records and executes each camera's graph before the
    // next camera's (as URP), so several cameras per frame work (Sons of the Forest).
    std::atomic<uint8_t*> hdCamera;
    size_t source, destination, mv, depth, reset, viewport; // TemporalAntiAliasingData
    size_t runsTaau;                                        // kNoField: treated as plain TAA
    // TextureHandle is 16 bytes in HDRP 12/17 but 8 in HDRP 14 (Unity 2022): MSVC passes and returns 8-byte structs
    // in registers, so there is no hidden return pointer and DoTemporalAntialiasing's hdCamera moves one slot.
    int32_t handleSize;
    int camSlot;                       // HookedTaaRecord argument slot of hdCamera
    std::atomic<ULONGLONG> lastRecord; // when HDRP last recorded its TAA pass
    GraphCmd cmd;
} g_taa;

// il2cpp methods are free functions: a 16-byte TextureHandle return puts MSVC's hidden return pointer first,
// (ret, this, renderGraph, hdCamera, ...); an 8-byte one comes back in rax, (this, renderGraph, hdCamera, ...).
// 12 slots cover either shape and are all forwarded unchanged.
static void* HookedTaaRecord(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7, void* a8,
                             void* a9, void* a10, void* a11)
{
    void* args[] = { a0, a1, a2, a3 };
    g_taa.hdCamera = static_cast<uint8_t*>(args[g_taa.camSlot]);
    g_taa.lastRecord = GetTickCount64();
    return g_taa.origRecord(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11);
}

// HDRP's TAA pass execute lambda: same inputs DLSS needs; NGX writes `destination` instead of the TAA shader.
static void HookedTaaExecute(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method)
{
    uint8_t* cam = g_taa.hdCamera;
    if (!g_disabled && cam && g_opt.taa)
    {
        auto native = [&](size_t off) { return TextureHandleRef(data + off, g_taa.handleToRt, g_taa.handleSize); };
        void* cmd = GraphCmdOf(ctx, g_taa.cmd);
        // Plain TAA writes at render size and a later filter (FSR1, CAS...) upscales; only TAAU outputs at
        // finalViewport. So DLAA at render size unless TAAU runs.
        float renderRect[4] = { 0.0f, 0.0f, static_cast<float>(*reinterpret_cast<int*>(cam + g_cam.width)),
                                static_cast<float>(*reinterpret_cast<int*>(cam + g_cam.height)) };
        bool taau = g_taa.runsTaau != kNoField && data[g_taa.runsTaau];
        // TAA has no exposure value to pass, hence AutoExposure.
        if (QueueNgx(cmd, cam, native(g_taa.source), native(g_taa.depth), native(g_taa.mv), native(g_taa.destination),
                     taau ? reinterpret_cast<const float*>(data + g_taa.viewport) : renderRect, data[g_taa.reset] != 0,
                     1.0f, kHdrpFlags | kAutoExposure, taau ? "HDRP TAAU pass" : "HDRP TAA pass"))
            return; // NGX replaces HDRP's TAA shader for this frame
    }
    g_taa.origExecute(self, data, ctx, method);
}

// DLSS / FSR2 / STP. DLSSPass.Render and FSR2Pass.Render receive the same resolved textures
// (UpscalerResources.CameraResources); Parameters and CameraResources are passed by pointer (large structs).
using UpscalerRenderFn = void (*)(void* self, uint8_t* params, uint8_t* resources, void* cmd, const MethodInfo* method);
// Static; HDRP 12 passes a settings object first, HDRP 17 only the MethodInfo*. Forwarding both is harmless.
using SetupFeatureFn = bool (*)(void* a0, void* a1);
// (this, enableAutomaticSettings, camera, ..., ref GlobalDynamicResolutionSettings, MethodInfo*): 6 slots on
// HDRP 12, 7 on HDRP 17 (adds `in HDAdditionalCameraData`); the settings slot is found by type at install.
using SetupDrsFn = void (*)(void* self, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6);
using PixelSizeFn = int (*)(void* camera, const MethodInfo* method);
using BeginFrameFn = void (*)(void* self, uint8_t* hdCamera, const MethodInfo* method);
// UnityEngine.NVIDIA.GraphicsDevice.GetOptimalSettings(uint, uint, DLSSQuality, out OptimalDLSSSettingsData)
using OptimalSettingsFn = bool (*)(void* self, uint32_t width, uint32_t height, uint32_t quality, uint8_t* out,
                                   const MethodInfo* method);
using StpFn = void* (*) (void* ret, void* self, void* renderGraph, void* hdCamera, void* color, void* depth, void* mv,
                         void* stencil, const MethodInfo* method);
using DoDlssPassFn = void* (*) (void* ret, void* self, void* renderGraph, void* hdCamera, void* source, void* depth,
                                void* mv, void* biasColorMask, const MethodInfo* method);

// IL2CPP's C++ can inline HDRP's one-line wrappers (DLSSPass.Render -> InternalNVIDIARender, BeginFrame,
// SetupDRSScaling) into their callers: Sons of the Forest's DLSS lambda calls InternalNVIDIARender directly. So each
// is hooked at both levels, [0] the public wrapper and [1] its Internal* body (same arguments).
static struct
{
    UpscalerRenderFn origDlss[2], origFsr2[2];
    SetupFeatureFn origSetupFeature;
    SetupDrsFn origDrs[2];
    StpFn origStp;
    const MethodInfo *doDlssPass, *pixelWidth, *pixelHeight;
    size_t view, source, output, depth, mv;  // CameraResources.resources -> ViewResources (Texture refs)
    size_t biasMask;                         // ViewResources.biasColorMask (HDRP 14+; kNoField before)
    size_t dlssReset, dlssExposure, dlssCam; // DLSSPass.Parameters (reset/exposure: kNoField on HDRP 12)
    size_t drsArg;                           // SetupDRSScaling slot holding the settings pointer
    size_t drsQuality, drsForce, drsPercent; // GlobalDynamicResolutionSettings
    BeginFrameFn origBeginFrame[2];
    OptimalSettingsFn origOptimal;
    size_t optW, optH, optSharp, optMaxW, optMaxH, optMinW, optMinH; // OptimalDLSSSettingsData
    std::atomic<int> camQuality { -1 }; // last camera's own DLSS quality (BeginFrame), -1 = use asset's
    bool dlssHooked;                    // TND's DLSSContext hook is only a fallback without it
    size_t fsr2Cam;                     // FSR2Pass.Parameters.hdCamera
    size_t pipelineDlssPass;            // HDRenderPipeline.m_DLSSPass
} g_up;

static bool QueueResources(void* cmd, const uint8_t* cam, const uint8_t* resources, bool reset, float preExposure,
                           uint32_t flags, const char* source)
{
    const uint8_t* view = resources + g_up.view;
    auto native = [&](size_t off) { return TextureRef(*reinterpret_cast<void* const*>(view + off)); };
    // Pixels of materials marked "exclude from temporal upscalers and anti-aliasing" (null when HDRP made none).
    void* mask = g_opt.reactiveMask && g_up.biasMask != kNoField ? native(g_up.biasMask) : nullptr;
    return QueueNgx(cmd, cam, native(g_up.source), native(g_up.depth), native(g_up.mv), native(g_up.output),
                    reinterpret_cast<const float*>(cam + g_cam.viewport), reset, preExposure, flags, source, mask);
}

// Always bridged, whatever DLSS device HDRP has (NVIDIA module, TND's stand-in, or none when forced): one path
// for every game. HDRP's own Render never runs, so it never creates its DLSS context and HookedSetupDrs sizes.
static bool BridgeDlss(uint8_t* params, uint8_t* resources, void* cmd)
{
    uint8_t* cam = *reinterpret_cast<uint8_t**>(params + g_up.dlssCam);
    bool hasExposure = g_up.dlssExposure != kNoField;
    if (!g_disabled && cam &&
        QueueResources(cmd, cam, resources,
                       (g_up.dlssReset != kNoField ? params[g_up.dlssReset] : cam[g_cam.reset]) != 0,
                       hasExposure ? *reinterpret_cast<float*>(params + g_up.dlssExposure) : 1.0f,
                       hasExposure ? kHdrpFlags : kHdrpFlags | kAutoExposure, "HDRP DLSS pass"))
        return true;
    static bool logged; // main thread
    if (!g_disabled && !logged)
    {
        logged = true;
        const uint8_t* view = resources + g_up.view;
        auto tex = [&](size_t off) { return *reinterpret_cast<void* const*>(view + off); };
        Log("DLSS pass not bridged (HDRP's own runs): hdCamera %p cmd %p, textures src %p/%p out %p/%p "
            "depth %p/%p mv %p/%p (managed/native)",
            cam, cmd, tex(g_up.source), NativeTexture(tex(g_up.source)), tex(g_up.output),
            NativeTexture(tex(g_up.output)), tex(g_up.depth), NativeTexture(tex(g_up.depth)), tex(g_up.mv),
            NativeTexture(tex(g_up.mv)));
    }
    return false;
}

template <int I>
static void HookedDlssRender(void* self, uint8_t* params, uint8_t* resources, void* cmd, const MethodInfo* method)
{
    if (!BridgeDlss(params, resources, cmd))
        g_up.origDlss[I](self, params, resources, cmd, method);
}

// HDRP sizes DLSS from the device's optimal settings, which need the DLSS context its own Render creates;
// with Render bridged that never exists (and without a device there is none), so force the DRS percentage
// NGX's optimal settings give.
template <int I> static void HookedSetupDrs(void* self, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6)
{
    g_up.origDrs[I](self, a1, a2, a3, a4, a5, a6);
    void* args[] = { self, a1, a2, a3, a4, a5, a6 };
    bool automatic = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(a1)) != 0; // bool arrives in the low byte
    auto settings = static_cast<uint8_t*>(args[g_up.drsArg]);
    // Not automatic: HDRP leaves sizing to the game's own scaler, so do the same.
    if (g_disabled || !automatic || !a2 || !settings)
        return;
    // shortcut: XR viewports are ignored, and the camera quality comes from the last BeginFrame (one camera).
    uint32_t outW = static_cast<uint32_t>(reinterpret_cast<PixelSizeFn>(Code(g_up.pixelWidth))(a2, g_up.pixelWidth));
    uint32_t outH = static_cast<uint32_t>(reinterpret_cast<PixelSizeFn>(Code(g_up.pixelHeight))(a2, g_up.pixelHeight));
    int camQuality = g_up.camQuality; // same choice as HDRP's DLSS pass: the camera's own quality if it sets one
    uint32_t quality =
        camQuality >= 0 ? static_cast<uint32_t>(camQuality) : *reinterpret_cast<uint32_t*>(settings + g_up.drsQuality);
    settings[g_up.drsForce] = 1;
    *reinterpret_cast<float*>(settings + g_up.drsPercent) = 100.0f * RenderFraction(outW, outH, quality);
}

// HDRP's DLSSPass keeps per-camera state for its own Render (bridged) and sizing (HookedSetupDrs); left running
// it creates states Render never fills, and HDRP 12.1's cleanup then throws every frame. So skip it, keeping
// only the camera's own DLSS quality for sizing.
template <int I> static void HookedBeginFrame(void* self, uint8_t* hdCamera, const MethodInfo* method)
{
    if (g_disabled)
        return g_up.origBeginFrame[I](self, hdCamera, method); // native DLSS needs its states back
    const uint8_t* camData = hdCamera ? *reinterpret_cast<uint8_t**>(hdCamera + g_cam.extra) : nullptr;
    if (camData && g_cam.useCustom != kNoField && g_cam.customQuality != kNoField)
        g_up.camQuality = camData[g_cam.useCustom] ? *reinterpret_cast<const int*>(camData + g_cam.customQuality) : -1;
}

// Games and HDRP ask Unity's NVIDIA module which DLSS qualities exist and how big to render (LEGO Builder's Journey
// lists only qualities this answers true for). Answer from RenderFraction, the same sizing the bridge uses.
static bool HookedOptimalSettings(void* self, uint32_t width, uint32_t height, uint32_t quality, uint8_t* out,
                                  const MethodInfo* method)
{
    if (g_disabled || !out)
        return g_up.origOptimal(self, width, height, quality, out, method);
    float fraction = RenderFraction(width, height, quality);
    auto put = [&](size_t off, uint32_t v) { *reinterpret_cast<uint32_t*>(out + off) = v; };
    uint32_t renderW = static_cast<uint32_t>(width * fraction + 0.5f),
             renderH = static_cast<uint32_t>(height * fraction + 0.5f);
    put(g_up.optW, renderW);
    put(g_up.optH, renderH);
    *reinterpret_cast<float*>(out + g_up.optSharp) = 0.0f;
    // Dynamic range [render size, output size]: HDRP only trusts optimal settings with max > min.
    put(g_up.optMaxW, width);
    put(g_up.optMaxH, height);
    put(g_up.optMinW, renderW);
    put(g_up.optMinH, renderH);
    return true;
}

template <int I>
static void HookedFsr2Render(void* self, uint8_t* params, uint8_t* resources, void* cmd, const MethodInfo* method)
{
    uint8_t* cam = *reinterpret_cast<uint8_t**>(params + g_up.fsr2Cam);
    // HDRP's FSR2 pass has no exposure input either (it runs with preExposure 1).
    if (g_disabled || !g_opt.fsr2 || !cam ||
        !QueueResources(cmd, cam, resources, cam[g_cam.reset] != 0, 1.0f, kHdrpFlags | kAutoExposure, "HDRP FSR2 pass"))
        g_up.origFsr2[I](self, params, resources, cmd, method);
}
// HDRP creates m_DLSSPass and DLSSDetected from this (NVIDIA module loaded, version match, "nvidia" vendor,
// IsFeatureAvailable). Forced true: with no device, DLSSPass skips its NVIDIA calls and Render is bridged.
static bool HookedSetupFeature(void* a0, void* a1)
{
    bool native = g_up.origSetupFeature(a0, a1);
    Log("DLSSPass.SetupFeature called: native %s, returning true", native ? "true" : "false");
    return true;
}

// HDRP creates m_DLSSPass once, when it builds its pipeline. If that ran before our SetupFeature hook, Unity's real
// check left it null, while DLSSDetected (asked later, through the hook) says DLSS is available: the camera then
// switches to DLSS (no TAA, no final upscale) with no DLSS pass to run, i.e. a black screen (Sons of the Forest).
// So create it on the first frame instead; BeginPostProcessFrame runs right before HDRP checks m_DLSSPass.
static struct
{
    void (*orig)(uint8_t* self, void* cmd, void* camera, void* hdInstance, const MethodInfo* method);
    const MethodInfo* create; // DLSSPass.Create(HDRenderPipelineGlobalSettings) on HDRP 12/14, Create() on 17
    const MethodInfo* ctor;   // DLSSPass's private constructor, same parameters as Create (optional)
    void* klass;
    size_t dlssPass, globalSettings;
    bool tried;
} g_late;

static void HookedBeginPostProcessFrame(uint8_t* self, void* cmd, void* camera, void* hdInstance,
                                        const MethodInfo* method)
{
    void** slot = reinterpret_cast<void**>(self + g_late.dlssPass);
    if (!*slot && !g_late.tried && !g_disabled)
    {
        g_late.tried = true; // main thread
        void* settings =
            g_late.globalSettings != kNoField ? *reinterpret_cast<void**>(self + g_late.globalSettings) : nullptr;
        void* fn = Code(g_late.create);
        void* pass = g_late.globalSettings != kNoField
                         ? reinterpret_cast<void* (*) (void*, const MethodInfo*)>(fn)(settings, g_late.create)
                         : reinterpret_cast<void* (*) (const MethodInfo*)>(fn)(g_late.create);
        const char* how = pass ? "created now" : "Create returned null";
        // Create can run Unity's real check without our SetupFeature hook (inlined, HDRP 17): on a non-NVIDIA GPU it
        // then returns null, so build the pass as Create does after a passed check.
        if (!pass && !g_late.ctor)
            how = "Create returned null, no DLSSPass constructor found";
        if (!pass && g_late.ctor && (pass = il2cpp.objectNew(g_late.klass)))
        {
            void* ctor = Code(g_late.ctor);
            if (IsStub(g_late.ctor)) // an empty constructor is a bare ret: the zeroed object is already constructed
                ;
            else if (g_late.globalSettings != kNoField)
                reinterpret_cast<void (*)(void*, void*, const MethodInfo*)>(ctor)(pass, settings, g_late.ctor);
            else
                reinterpret_cast<void (*)(void*, const MethodInfo*)>(ctor)(pass, g_late.ctor);
            how = IsStub(g_late.ctor) ? "Create returned null, constructed directly (empty constructor)"
                                      : "Create returned null, constructed directly";
        }
        if (pass)
            il2cpp.wbarrierSetField(self, slot, pass);
        Log("HDRP's DLSSPass was null (pipeline built before our hooks): %s", how);
    }
    g_late.orig(self, cmd, camera, hdInstance, method);
}

// STP's inputs match DLSS's, so record HDRP's DLSS pass instead (output already at final resolution).
static void* HookedStp(void* ret, void* self, void* renderGraph, void* hdCamera, void* color, void* depth, void* mv,
                       void* stencil, const MethodInfo* method)
{
    // Both return a 16-byte TextureHandle: MSVC (il2cpp) passes (ret, this, ...), Mono (this, ret, ...). Arguments
    // are forwarded positionally, so only reading `this` depends on it.
    void* pipeline = g_mono ? ret : self;
    if (!g_disabled && g_opt.stp && *reinterpret_cast<void**>(static_cast<uint8_t*>(pipeline) + g_up.pipelineDlssPass))
    {
        uint8_t noBiasMask[16] = {}; // TextureHandle.nullHandle is all zeros
        auto doDlssPass = reinterpret_cast<DoDlssPassFn>(Code(g_up.doDlssPass));
        return doDlssPass(ret, self, renderGraph, hdCamera, color, depth, mv, noBiasMask, g_up.doDlssPass);
    }
    return g_up.origStp(ret, self, renderGraph, hdCamera, color, depth, mv, stencil, method);
}

const MethodInfo* FindTaaExecute(void* hdrp)
{
    void* iter = nullptr;
    while (void* nested = il2cpp.classGetNestedTypes(hdrp, &iter))
    {
        if (strcmp(il2cpp.classGetName(nested), "<>c") != 0)
            continue; // compiler-generated lambda holder
        void* methods = nullptr;
        while (const MethodInfo* m = il2cpp.classGetMethods(nested, &methods))
            if (!strncmp(il2cpp.methodGetName(m), "<DoTemporalAntialiasing>b__", 27) &&
                il2cpp.methodGetParamCount(m) == 2)
                return m;
    }
    return nullptr;
}

// The context's cmd: a field on HDRP 12/14 (RenderGraphContext class) and Unity 6.3 (UnsafeGraphContext).
// Unity 6.0's RenderGraphContext is an 8-byte struct wrapping InternalRenderGraphContext*, passed by value, so
// the argument is that pointer and cmd is its field.
bool ResolveGraphCmd(void* ctxClass, GraphCmd& out)
{
    bool ok = true;
    void* cmdOwner = ctxClass;
    out.cmd = OptionalOffset(ctxClass, "cmd", false);
    uint32_t ctxAlign = 0;
    if (out.cmd == kNoField && il2cpp.classValueSize && il2cpp.classValueSize(ctxClass, &ctxAlign) == 8)
    {
        cmdOwner = FieldClass(ctxClass, "wrappedContext");
        out.cmd = FieldOffset(cmdOwner, "cmd", false, ok);
    }
    // m_WrappedCommandBuffer on HDRP 17; already a CommandBuffer on HDRP 12
    out.wrapped = OptionalOffset(FieldClass(cmdOwner, "cmd"), "m_WrappedCommandBuffer", false);
    return ok && out.cmd != kNoField;
}

void* GraphCmdOf(const uint8_t* ctx, const GraphCmd& g)
{
    void* cmd = *reinterpret_cast<void* const*>(ctx + g.cmd);
    if (cmd && g.wrapped != kNoField)
        cmd = *reinterpret_cast<void**>(static_cast<uint8_t*>(cmd) + g.wrapped);
    return cmd;
}

const MethodInfo* FindHandleToRenderTexture(void* textureHandle)
{
    void* renderTexture = FindClass("UnityEngine", "RenderTexture");
    void* iter = nullptr;
    while (const MethodInfo* m = il2cpp.classGetMethods(textureHandle, &iter))
        if (!strcmp(il2cpp.methodGetName(m), "op_Implicit") && il2cpp.methodGetParamCount(m) == 1 &&
            il2cpp.classFromType(il2cpp.methodGetReturnType(m)) == renderTexture)
            return m;
    return nullptr;
}

// Hooks `name` and its Internal* body `internalName` (see g_up); counts the hooks that took.
template <typename Fn>
static int HookWrapperAndInternal(void* klass, const char* name, const char* internalName, int params, void* detour0,
                                  void* detour1, Fn* originals)
{
    int n = 0;
    const MethodInfo* outer = il2cpp.methodFromName(klass, name, params);
    const MethodInfo* inner = il2cpp.methodFromName(klass, internalName, params);
    if (outer && !IsStub(outer) && Hook(outer, detour0, &originals[0]))
        n++;
    if (inner && !IsStub(inner) && Hook(inner, detour1, &originals[1]))
        n++;
    return n;
}

static bool ResolveCamera(void* hdCamera)
{
    bool ok = true;
    g_cam.jitter = FieldOffset(hdCamera, "taaJitter", false, ok);
    g_cam.width = FieldOffset(hdCamera, "<actualWidth>k__BackingField", false, ok);
    g_cam.height = FieldOffset(hdCamera, "<actualHeight>k__BackingField", false, ok);
    g_cam.viewport = FieldOffset(hdCamera, "finalViewport", false, ok);
    g_cam.reset = FieldOffset(hdCamera, "resetPostProcessingHistory", false, ok);
    g_cam.extra = FieldOffset(hdCamera, "m_AdditionalCameraData", false, ok);
    g_cam.camera = OptionalOffset(hdCamera, "camera", false);
    void* camData = FieldClass(hdCamera, "m_AdditionalCameraData");
    g_cam.useCustom = OptionalOffset(camData, "deepLearningSuperSamplingUseCustomQualitySettings", false);
    g_cam.customQuality = OptionalOffset(camData, "deepLearningSuperSamplingQuality", false);
    return ok;
}

static bool InstallDrsHook(void* dlssPass)
{
    const char *name = "SetupDRSScaling", *internalName = "InternalNVIDIASetupDRSScaling";
    const MethodInfo* drs = il2cpp.methodFromName(dlssPass, name, -1);
    if (!drs)
    { // HDRP 12.1's names
        name = "SetupAutomaticDRSScaling", internalName = "InternalNVIDIASetupAutomaticDRSScaling";
        drs = il2cpp.methodFromName(dlssPass, name, -1);
    }
    void* camera = FindClass("UnityEngine", "Camera");
    if (!drs || IsStub(drs) || !camera)
        return false;
    uint32_t count = il2cpp.methodGetParamCount(drs);
    void* settings = nullptr;
    for (uint32_t i = 0; i < count; i++)
    { // slot 0 is `this`
        void* klass = il2cpp.classFromType(il2cpp.methodGetParam(drs, i));
        if (klass && !strcmp(il2cpp.classGetName(klass), "GlobalDynamicResolutionSettings"))
            settings = klass, g_up.drsArg = i + 1;
    }
    if (!settings || count > 5)
        return false; // HookedSetupDrs forwards this + 5 params + MethodInfo*
    bool ok = true;
    g_up.drsQuality = FieldOffset(settings, "DLSSPerfQualitySetting", true, ok);
    g_up.drsForce = FieldOffset(settings, "forceResolution", true, ok);
    g_up.drsPercent = FieldOffset(settings, "forcedPercentage", true, ok);
    g_up.pixelWidth = il2cpp.methodFromName(camera, "get_pixelWidth", 0);
    g_up.pixelHeight = il2cpp.methodFromName(camera, "get_pixelHeight", 0);
    return ok && g_up.pixelWidth && g_up.pixelHeight &&
           HookWrapperAndInternal(dlssPass, name, internalName, -1, reinterpret_cast<void*>(&HookedSetupDrs<0>),
                                  reinterpret_cast<void*>(&HookedSetupDrs<1>), g_up.origDrs) > 0;
}

static bool InstallLateDlssPass(void* hdrp, void* dlssPass)
{
    const MethodInfo* begin = il2cpp.methodFromName(hdrp, "BeginPostProcessFrame", 3);
    g_late.create = il2cpp.methodFromName(dlssPass, "Create", -1);
    if (!begin || !g_late.create || IsStub(begin) || !il2cpp.wbarrierSetField)
        return false;
    bool ok = true;
    g_late.dlssPass = FieldOffset(hdrp, "m_DLSSPass", false, ok);
    g_late.globalSettings =
        il2cpp.methodGetParamCount(g_late.create) == 1 ? FieldOffset(hdrp, "m_GlobalSettings", false, ok) : kNoField;
    g_late.klass = dlssPass;
    g_late.ctor = il2cpp.methodFromName(dlssPass, ".ctor", static_cast<int>(il2cpp.methodGetParamCount(g_late.create)));
    if (g_late.ctor && (!g_late.ctor->methodPointer || !il2cpp.objectNew))
        g_late.ctor = nullptr;
    return ok && Hook(begin, reinterpret_cast<void*>(&HookedBeginPostProcessFrame), &g_late.orig);
}

// Unity's NVIDIA module (absent from builds without it, e.g. stripped or never referenced).
static bool InstallOptimalSettingsHook()
{
    void* device = FindClass("UnityEngine.NVIDIA", "GraphicsDevice");
    const MethodInfo* m = device ? il2cpp.methodFromName(device, "GetOptimalSettings", 4) : nullptr;
    if (!m || IsStub(m))
        return false;
    void* data = il2cpp.classFromType(il2cpp.methodGetParam(m, 3)); // out OptimalDLSSSettingsData
    bool ok = data != nullptr;
    g_up.optW = FieldOffset(data, "m_OutRenderWidth", true, ok);
    g_up.optH = FieldOffset(data, "m_OutRenderHeight", true, ok);
    g_up.optSharp = FieldOffset(data, "m_Sharpness", true, ok);
    g_up.optMaxW = FieldOffset(data, "m_MaxWidth", true, ok);
    g_up.optMaxH = FieldOffset(data, "m_MaxHeight", true, ok);
    g_up.optMinW = FieldOffset(data, "m_MinWidth", true, ok);
    g_up.optMinH = FieldOffset(data, "m_MinHeight", true, ok);
    return ok && Hook(m, reinterpret_cast<void*>(&HookedOptimalSettings), &g_up.origOptimal);
}

static void InstallUpscalerHooks(void* hdrp, const char* ns)
{
    void* dlssPass = FindClass(ns, "DLSSPass");
    void* fsr2Pass = FindClass(ns, "FSR2Pass");
    const MethodInfo* dlssRender = dlssPass ? il2cpp.methodFromName(dlssPass, "Render", 3) : nullptr;
    const MethodInfo* fsr2Render = fsr2Pass ? il2cpp.methodFromName(fsr2Pass, "Render", 3) : nullptr;
    if (dlssRender && IsStub(dlssRender))
        dlssRender = nullptr;
    if (fsr2Render && IsStub(fsr2Render))
        fsr2Render = nullptr;
    const MethodInfo* anyRender = dlssRender ? dlssRender : fsr2Render;
    if (!anyRender)
        return Log("DLSSPass/FSR2Pass compiled out of this build, DLSS/FSR2/STP paths off");

    void* resources = il2cpp.classFromType(il2cpp.methodGetParam(anyRender, 1));
    void* view = FieldClass(resources, "resources");
    bool ok = true;
    g_up.view = FieldOffset(resources, "resources", true, ok);
    g_up.source = FieldOffset(view, "source", true, ok);
    g_up.output = FieldOffset(view, "output", true, ok);
    g_up.depth = FieldOffset(view, "depth", true, ok);
    g_up.mv = FieldOffset(view, "motionVectors", true, ok);
    g_up.biasMask = OptionalOffset(view, "biasColorMask", true);
    if (!ok)
        return Log("UpscalerResources changed, DLSS/FSR2/STP paths off");

    bool dlss = false, forced = false, sized = false, frames = false, optimal = false, stp = false, fsr2 = false;
    if (dlssRender)
    {
        void* params = il2cpp.classFromType(il2cpp.methodGetParam(dlssRender, 0));
        g_up.dlssReset = OptionalOffset(params, "resetHistory", true); // HDRP 12 has neither
        g_up.dlssExposure = OptionalOffset(params, "preExposure", true);
        g_up.dlssCam = FieldOffset(params, "hdCamera", true, ok);
        dlss = g_up.dlssHooked =
            ok && HookWrapperAndInternal(dlssPass, "Render", "InternalNVIDIARender", 3,
                                         reinterpret_cast<void*>(&HookedDlssRender<0>),
                                         reinterpret_cast<void*>(&HookedDlssRender<1>), g_up.origDlss) > 0;
    }
    if (dlss)
    {                                     // these lean on the bridged DLSSPass.Render, so only with it
        sized = InstallDrsHook(dlssPass); // without it forced DLSS runs at whatever scale the game sets
        frames = HookWrapperAndInternal(dlssPass, "BeginFrame", "InternalNVIDIABeginFrame", 1,
                                        reinterpret_cast<void*>(&HookedBeginFrame<0>),
                                        reinterpret_cast<void*>(&HookedBeginFrame<1>), g_up.origBeginFrame) > 0;
        optimal = InstallOptimalSettingsHook();
        const MethodInfo* setup = il2cpp.methodFromName(dlssPass, "SetupFeature", -1);
        forced = setup && !IsStub(setup) &&
                 Hook(setup, reinterpret_cast<void*>(&HookedSetupFeature), &g_up.origSetupFeature);
        if (forced && !InstallLateDlssPass(hdrp, dlssPass))
            Log("late DLSSPass creation unavailable: DLSS stays off if HDRP built its pipeline before our hooks");
        const MethodInfo* doStp = il2cpp.methodFromName(hdrp, "DoStpPasses", 6);
        g_up.doDlssPass = il2cpp.methodFromName(hdrp, "DoDLSSPass", 6);
        g_up.pipelineDlssPass = FieldOffset(hdrp, "m_DLSSPass", false, ok);
        stp = ok && doStp && g_up.doDlssPass && !IsStub(doStp) &&
              Hook(doStp, reinterpret_cast<void*>(&HookedStp), &g_up.origStp);
    }
    if (fsr2Render)
    {
        bool fok = true;
        g_up.fsr2Cam = FieldOffset(il2cpp.classFromType(il2cpp.methodGetParam(fsr2Render, 0)), "hdCamera", true, fok);
        fsr2 = fok && HookWrapperAndInternal(fsr2Pass, "Render", "InternalAMDRender", 3,
                                             reinterpret_cast<void*>(&HookedFsr2Render<0>),
                                             reinterpret_cast<void*>(&HookedFsr2Render<1>), g_up.origFsr2) > 0;
    }
    Log("HDRP upscalers: DLSSPass.Render %s, DLSS availability %s, DLSS sizing %s, BeginFrame %s, "
        "NVIDIA GetOptimalSettings %s, STP %s, FSR2Pass.Render %s "
        "(resources +0x%zX: src +0x%zX out +0x%zX depth +0x%zX mv +0x%zX)",
        dlss ? "hooked" : "off", forced ? "forced" : "native", sized ? "hooked" : "off", frames ? "skipped" : "native",
        optimal ? "answered" : "native", stp ? "-> DLSS pass" : "off",
        fsr2         ? "hooked"
        : fsr2Render ? "off"
                     : "compiled out",
        g_up.view, g_up.source, g_up.output, g_up.depth, g_up.mv);
}

static bool InstallTaaHooks(void* hdrp)
{
    // HDRP 12+: HDRenderPipeline.DoTemporalAntialiasing(renderGraph, hdCamera, 7 more). HDRP 10: in PostProcessSystem,
    // (renderGraph, hdCamera, depth, mv, depthMips, source), next to a static 11-parameter overload that draws.
    void* owner = hdrp;
    const MethodInfo* record = il2cpp.methodFromName(hdrp, "DoTemporalAntialiasing", 9);
    if (!record && (owner = FindClass("UnityEngine.Rendering.HighDefinition", "PostProcessSystem")))
        record = il2cpp.methodFromName(owner, "DoTemporalAntialiasing", 6);
    const MethodInfo* execute = record ? FindTaaExecute(owner) : nullptr;
    if (!execute)
        return Log("HDRP TAA pass not found or changed signature, TAA path off"), false;

    void* dataClass = il2cpp.classFromType(il2cpp.methodGetParam(execute, 0));
    void* ctxClass = il2cpp.classFromType(il2cpp.methodGetParam(execute, 1));
    bool ok = true;
    g_taa.source = FieldOffset(dataClass, "source", false, ok);
    g_taa.destination = FieldOffset(dataClass, "destination", false, ok);
    g_taa.mv = FieldOffset(dataClass, "motionVecTexture", false, ok);
    g_taa.depth = FieldOffset(dataClass, "depthBuffer", false, ok);
    g_taa.reset = OptionalOffset(dataClass, "resetPostProcessingHistory", false);
    if (g_taa.reset == kNoField) // HDRP 10: in data.parameters (TemporalAntiAliasingParameters, a struct)
        g_taa.reset = FieldOffset(dataClass, "parameters", false, ok) +
                      FieldOffset(FieldClass(dataClass, "parameters"), "resetPostProcessingHistory", true, ok);
    g_taa.runsTaau = OptionalOffset(dataClass, "runsTAAU", false); // HDRP 10 has no TAAU
    g_taa.viewport = g_taa.runsTaau != kNoField ? FieldOffset(dataClass, "finalViewport", false, ok) : kNoField;
    if (!ResolveGraphCmd(ctxClass, g_taa.cmd))
        ok = false;
    void* textureHandle = FieldClass(dataClass, "source");
    g_taa.handleToRt = textureHandle ? FindHandleToRenderTexture(textureHandle) : nullptr;
    uint32_t align = 0;
    g_taa.handleSize = textureHandle && il2cpp.classValueSize ? il2cpp.classValueSize(textureHandle, &align) : 0;
    if (!ok || !g_taa.handleToRt || (g_taa.handleSize != 8 && g_taa.handleSize != 16))
        return Log("HDRP TAA types changed (field/method missing, TextureHandle size %d), TAA path off",
                   g_taa.handleSize),
               false;
    g_taa.camSlot = g_taa.handleSize > 8 ? 3 : 2;

    // Record first: the execute hook reads the camera it stores.
    if (!Hook(record, reinterpret_cast<void*>(&HookedTaaRecord), &g_taa.origRecord) ||
        !Hook(execute, reinterpret_cast<void*>(&HookedTaaExecute), &g_taa.origExecute))
        return Log("TAA path off"), false;
    Log("hooked HDRP TAA (%s, TextureHandle %d bytes): data src +0x%zX dst +0x%zX mv +0x%zX depth +0x%zX reset +0x%zX "
        "viewport +0x%zX, cmd +0x%zX/+0x%zX, HDCamera jitter +0x%zX size +0x%zX/+0x%zX viewport +0x%zX",
        il2cpp.methodGetName(execute), g_taa.handleSize, g_taa.source, g_taa.destination, g_taa.mv, g_taa.depth,
        g_taa.reset, g_taa.viewport, g_taa.cmd.cmd, g_taa.cmd.wrapped, g_cam.jitter, g_cam.width, g_cam.height,
        g_cam.viewport);
    return true;
}

// --- Force TAA ---
// How it works: docs/DESIGN.md, "HDRP Force TAA".
static struct
{
    void (*orig)(uint8_t* self, const MethodInfo* method); // HDCamera.UpdateAntialiasing
    size_t mode;                                           // HDAdditionalCameraData.antialiasing
    size_t bits;                                           // HDCamera.frameSettings.bitDatas (128 bits)
    Managed cameraType, targetTexture;
} g_force;

static void HookedUpdateAntialiasing(uint8_t* self, const MethodInfo* method)
{
    constexpr int kTaa = 2, kGameCamera = 1; // AntialiasingMode, CameraType
    auto* data = *reinterpret_cast<uint8_t**>(self + g_cam.extra);
    void* camera = *reinterpret_cast<void**>(self + g_cam.camera);
    int* mode = data ? reinterpret_cast<int*>(data + g_force.mode) : nullptr;
    if (!g_opt.forceTaa || !g_opt.taa || g_disabled || !mode || !camera || *mode == kTaa)
        return g_force.orig(self, method);
    // FrameSettingsField, the same in HDRP 10-17. Jitter without the TAA pass shakes, TAA without motion vectors
    // smears.
    auto* bits = reinterpret_cast<const uint64_t*>(self + g_force.bits);
    auto enabled = [&](int field) { return (bits[field / 64] >> (field % 64) & 1) != 0; };
    const char* skip = CallManaged<int>(g_force.cameraType, camera) != kGameCamera ? "not a game camera"
                       : CallManaged<void*>(g_force.targetTexture, camera)         ? "draws into a texture"
                       : !enabled(15)                                              ? "post-processing off"
                       : !enabled(91)                                              ? "anti-aliasing off in its settings"
                       : !enabled(10) ? "motion vectors off in its settings"
                                      : nullptr;
    static struct
    {
        void* camera;
        const char* skip;
    } told[16]; // main thread
    for (auto& t : told)
        if (t.camera == camera && t.skip == skip)
            break;
        else if (!t.camera)
        {
            t = { camera, skip };
            char name[64];
            Log("HDRP Force TAA: camera %p '%s', own mode %d: %s", camera, CameraName(camera, name), *mode,
                skip ? skip : "TAA on");
            break;
        }
    if (skip)
        return g_force.orig(self, method);
    int own = *mode; // the game's setting stays as it was
    *mode = kTaa;
    g_force.orig(self, method);
    *mode = own;
}

// shortcut: a build whose compiler inlined UpdateAntialiasing into HDCamera.Update (IL2CPP) never reaches the hook;
// then Update itself needs one.
static void InstallForceTaa(void* hdCamera)
{
    const MethodInfo* update = il2cpp.methodFromName(hdCamera, "UpdateAntialiasing", 0);
    g_force.cameraType =
        FindManaged("UnityEngine", "Camera", "get_cameraType", 0, "UnityEngine.Camera::get_cameraType");
    g_force.targetTexture =
        FindManaged("UnityEngine", "Camera", "get_targetTexture", 0, "UnityEngine.Camera::get_targetTexture");
    bool ok = update && !IsStub(update) && g_cam.camera != kNoField && g_force.cameraType.found() &&
              g_force.targetTexture.found();
    g_force.mode = FieldOffset(FieldClass(hdCamera, "m_AdditionalCameraData"), "antialiasing", false, ok);
    const char* settings = "<frameSettings>k__BackingField";
    g_force.bits =
        FieldOffset(hdCamera, settings, false, ok) + FieldOffset(FieldClass(hdCamera, settings), "bitDatas", true, ok);
    ok = ok && Hook(update, reinterpret_cast<void*>(&HookedUpdateAntialiasing), &g_force.orig);
    Log("HDRP Force TAA: %s", ok ? "available (ForceTaa)" : "unavailable");
}

// TND's FreezeJitterPass (an HDRP custom pass) sets HDCamera.taaFrameIndex to 0x5400 every frame, whose Halton
// jitter is ~0 (pixel centre). TND enables it unless its active plugin is a temporal upscaler
// (enabled = !activePlugin?.IsTemporalUpscaler), i.e. also in plain TAA and in the DLSS mode the bridge now runs.
// That leaves the bridged DLSS/DLAA without jitter (no anti-aliasing), so the pass is skipped; HDRP then jitters
// exactly when its TAA or an upscaler needs it, and TND's own temporal modes never enabled it anyway.
static void (*g_origFreezeJitter)(void*, void*, void*, const MethodInfo*);
static void HookedFreezeJitter(void* self, void* cullingParameters, void* hdCamera, const MethodInfo* method)
{
    if (g_disabled)
        g_origFreezeJitter(self, cullingParameters, hdCamera, method);
}

static void InstallTndJitterFix()
{
    void* pass = FindClass("TND.Upscaling.Framework.HDRP", "FreezeJitterPass");
    if (!pass)
        return;
    const MethodInfo* m = il2cpp.methodFromName(pass, "AggregateCullingParameters", 2);
    bool hooked = m && !IsStub(m) && Hook(m, reinterpret_cast<void*>(&HookedFreezeJitter), &g_origFreezeJitter);
    Log("TND FreezeJitterPass: %s", hooked ? "skipped (HDRP jitter restored)" : "NOT hooked, jitter may stay frozen");
}

// HDRP's FSR 1 (DynamicResUpscaleFilter.EdgeAdaptiveScalingUpres) is a spatial upscale after post-processing.
// Switching the filter to TAAU makes HDRP's TAA the upscaler (post runs at output size, FSR 1 is skipped) and the TAA
// hook turns TAAU into an NGX upscale. ProcessSettings (SRP core, every frame) is where the filter is picked, so this
// covers any HDRP game using HDRP's FSR 1. Opt-in: HDRP 12.1's own TAAU was broken in LEGO Builder's Journey.
constexpr uint8_t kFilterFsr1 = 4, kFilterTaau = 5; // DynamicResUpscaleFilter is a byte enum
static struct
{
    void (*orig)(uint8_t* self, void* settings, const MethodInfo* method);
    size_t filter; // DynamicResolutionHandler.<filter>k__BackingField
} g_fsr1;

static void HookedProcessSettings(uint8_t* self, void* settings, const MethodInfo* method)
{
    g_fsr1.orig(self, settings, method);
    // TAAU only upscales when the camera runs TAA: only while HDRP keeps recording its TAA pass.
    uint8_t* filter = self + g_fsr1.filter;
    if (!g_disabled && g_opt.fsr1Taau && *filter == kFilterFsr1 && GetTickCount64() - g_taa.lastRecord < 1000)
        *filter = kFilterTaau;
}

static bool InstallFsr1Swap()
{
    void* handler = FindClass("UnityEngine.Rendering", "DynamicResolutionHandler");
    const MethodInfo* process = handler ? il2cpp.methodFromName(handler, "ProcessSettings", 1) : nullptr;
    bool ok = process && !IsStub(process);
    g_fsr1.filter = FieldOffset(handler, "<filter>k__BackingField", false, ok);
    return ok && Hook(process, reinterpret_cast<void*>(&HookedProcessSettings), &g_fsr1.orig);
}

void InstallHdrpHooks()
{
    const char* ns = "UnityEngine.Rendering.HighDefinition";
    void* hdrp = FindClass(ns, "HDRenderPipeline");
    if (!hdrp)
        return Log("HDRP not present, HDRP paths off");
    g_found.hdrp = true;
    void* hdCamera = FindClass(ns, "HDCamera");
    if (!ResolveCamera(hdCamera))
        return Log("HDCamera changed (field missing), HDRP paths off");
    InstallUpscalerHooks(hdrp, ns); // first: DLSSPass.SetupFeature runs when HDRP builds its pipeline
    if (InstallTaaHooks(hdrp))
    { // HDRP 10 has neither FSR 1 nor TAAU
        Log("FSR 1 -> TAAU swap: %s",
            g_taa.runsTaau != kNoField && InstallFsr1Swap() ? "available (Fsr1ToTaau)" : "unavailable");
        InstallForceTaa(hdCamera);
    }
    InstallTndJitterFix();
}

bool HdrpDlssHooked() { return g_up.dlssHooked; }
bool HdrpMaskAvailable() { return g_up.biasMask != kNoField && (g_up.dlssHooked || HdrpFsr2Hooked()); }
bool HdrpFsr2Hooked() { return g_up.origFsr2[0] || g_up.origFsr2[1]; }
bool HdrpStpHooked() { return g_up.origStp != nullptr; }
bool HdrpTaaHooked() { return g_taa.origExecute != nullptr; }
bool HdrpForceTaaAvailable() { return g_force.orig != nullptr; }
bool Fsr1SwapAvailable() { return g_fsr1.orig != nullptr; }
