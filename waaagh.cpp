// waaagh.cpp: Owlcat's Waaagh render pipeline (Warhammer 40,000: Rogue Trader), a URP fork: its TAA pass to NGX.
#include "unity.h"

// Waaagh records TAA as a render-graph pass in PostProcessPass.DoTemporalAntialiasing, as HDRP does: the camera is
// noted while the pass is recorded, and when the pass's render function runs NGX writes its destination instead of
// the TAA shader. At the game's own render scale below 100% it also upscales: while post-processing is recorded, the
// passes from TAA on get the full-size colour buffer and target size (Waaagh creates both buffers per camera), TAA's
// input stays the scaled colour, and the final blit no longer upscales with FSR 1.
constexpr int kWaaaghTaa = 3;              // AntialiasingMode.TemporalAntialiasing
constexpr int kScaled = 0, kNonScaled = 1; // CameraRenderTargetType
constexpr int kResolveNone = 0;            // CameraResolveTargetType: None (a scaled overlay follows), else
                                           // NonScaled (into the full-size buffer: overlays follow) or Backbuffer
constexpr int kUpscaling = 1;              // ImageScalingMode.Upscaling
constexpr int kAfterRendering = 1000, kBeforePostProcessing = 550; // RenderPassEvent

struct WaaaghUpscale
{
    bool on;
    uint8_t scaled[16], full[16]; // TextureHandles: the camera's scaled and full-size colour buffers
    uint32_t outW, outH;
};

static struct
{
    void* (*origRecord)(void*, void*, void*, void*, void*, void*);
    void (*origExecute)(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method);
    void (*origPost)(void* self, void* renderingData, const MethodInfo* method);
    void (*origFinalBlit)(void* self, uint8_t* data, void* ctx, const MethodInfo* method);
    size_t blitIn, blitOut; // FinalBlitPass.PassData.InputTexture / OutputTexture
    void (*origExecuteRenderer)(void* self, void* context, void* renderingData, const MethodInfo* method);
    size_t passQueue, passEvent;    // ScriptableRenderer.m_ActiveRenderPassQueue, ScriptableRenderPass's event
    size_t materials, stopNaN;      // TaaPassData.Materials (MaterialLibrary), its .stopNaN (optional)
    const MethodInfo* blitMaterial; // CommandBuffer.Blit(RenderTargetIdentifier, RenderTargetIdentifier, Material)
    void* nanTex;                   // main thread: the render-size texture StopNaN writes for the upscaler
    uintptr_t nanHandle;
    uint32_t nanW, nanH;
    bool nanFailed;
    void (*origCameraVariables)(void* self, void* builder, uint8_t* data, void* renderingData,
                                const MethodInfo* method);
    size_t mipBias; // SetCameraShaderVariablesPassData.GlobalMipBias (Vector4: bias, 2^bias)
    // Hudless: the base camera's image before its overlay cameras draw the UI
    void (*origInvokeSetup)(void* self, void* builder, void* data, void* renderingData, const MethodInfo* method);
    void (*origInvokeRender)(void* self, void* data, uint8_t* ctx, const MethodInfo* method);
    size_t renderType;         // CameraData.RenderType (Base 0, Overlay 1)
    size_t postEnabled;        // CameraData.PostProcessEnabled
    bool captureArmed;         // main thread: recorded for the camera whose graph executes next
    uint8_t captureHandle[16]; // its colour buffer (TextureHandle)
    void* hudTex;              // main thread: the capture in the screen's format, ours
    uintptr_t hudHandle;
    int hudW, hudH;
    const MethodInfo* handleToRt;
    int32_t handleSize;
    size_t source, destination, mv, depth, history; // TaaPassData
    GraphCmd cmd;
    size_t cameraData;               // RenderingData.CameraData (a struct)
    size_t camera, buffer, hdr;      // CameraData.Camera, .CameraBuffer, .IsHdrEnabled
    size_t jitterMatrix, renderSize; // WaaaghCameraBuffer.JitterMatrix, .CameraRenderPixelSize
    // Upscaling: CameraData's antialiasing, target / resolve types, scaling mode, target descriptor size, output
    // viewport size; the renderer's resources and their colour buffers
    size_t aa, targetType, resolveType, scalingMode, descW, descH, viewW, viewH, renderer, resources, color, fullColor;
    bool upscaling, rtApi;
    // main thread: set while post-processing is recorded, copied when TAA is recorded, read when TAA executes
    WaaaghUpscale pending, recordedUpscale;
    void* recordedCamera;
    uint8_t* recordedBuffer;
    bool recordedHdr;
    bool hooked;
} g_wa;

// Upscaling for this camera's frame: TAA on, rendering scaled below the output, resolved (not into a scaled overlay).
static bool WantsUpscale(uint8_t* cd)
{
    auto value = [&](size_t off) { return *reinterpret_cast<int*>(cd + off); };
    return !g_disabled && g_opt.taa && value(g_wa.aa) == kWaaaghTaa && value(g_wa.targetType) == kScaled &&
           value(g_wa.scalingMode) == kUpscaling;
}

// ScriptableRenderer.Execute(context, ref RenderingData), before it sorts the queued passes. The highlight passes run
// after post-processing and draw with the camera's depth buffer, which stays at render size: upscaled, they ran
// before post-processing instead (as RogueTrader_DLSS does), into the scaled buffer they match.
static void HookedWaaaghRenderer(void* self, void* context, void* renderingData, const MethodInfo* method)
{
    bool upscale = WantsUpscale(static_cast<uint8_t*>(renderingData) + g_wa.cameraData);
    auto* list = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(self) + g_wa.passQueue);
    static size_t items = kNoField, size = kNoField; // main thread; List<T> layout, read on first use
    if (list && items == kNoField)
        items = OptionalOffset(ObjectClass(list), "_items", false),
        size = OptionalOffset(ObjectClass(list), "_size", false);
    auto* array = list && items != kNoField ? *reinterpret_cast<uint8_t**>(list + items) : nullptr;
    int n = array && size != kNoField ? *reinterpret_cast<int*>(list + size) : 0;
    // Each camera once (main thread): what it is and what it runs, so a report shows what follows the base camera
    static void* seen[8];
    static unsigned seenCount;
    auto* cd = static_cast<uint8_t*>(renderingData) + g_wa.cameraData;
    void* camera = *reinterpret_cast<void**>(cd + g_wa.camera);
    if (camera && seenCount < 8 && std::find(seen, seen + seenCount, camera) == seen + seenCount)
    {
        seen[seenCount++] = camera;
        static const Managed objectName = FindManaged("UnityEngine", "Object", "get_name", 0, nullptr);
        char cameraName[64], passes[1024] = "";
        Ascii(CallManaged<void*>(objectName, camera), cameraName, sizeof cameraName);
        for (int i = 0; i < n && i < 64; i++)
            if (auto* pass = reinterpret_cast<uint8_t**>(array + kArrayItems)[i])
                strcat_s(passes, *passes ? ", " : ""), strcat_s(passes, il2cpp.classGetName(ObjectClass(pass)));
        auto value = [&](size_t off) { return off != kNoField ? *reinterpret_cast<int*>(cd + off) : -1; };
        Log("Waaagh camera '%s': %s, post-processing %d, antialiasing %d, target %s, resolve %d; passes: %s",
            cameraName, value(g_wa.renderType) == 1 ? "overlay" : "base", cd[g_wa.postEnabled], value(g_wa.aa),
            value(g_wa.targetType) == kScaled ? "scaled" : "full size", value(g_wa.resolveType),
            *passes ? passes : "none");
    }
    for (int i = 0; i < n; i++)
    {
        auto* pass = reinterpret_cast<uint8_t**>(array + kArrayItems)[i];
        const char* name = pass ? il2cpp.classGetName(ObjectClass(pass)) : "";
        if (strcmp(name, "HighlighterPass") != 0 && strcmp(name, "OccludedObjectHighlighterPass") != 0)
            continue;
        int& event = *reinterpret_cast<int*>(pass + g_wa.passEvent);
        if (upscale && event == kAfterRendering)
            event = kBeforePostProcessing - 1;
        else if (!upscale && event == kBeforePostProcessing - 1)
            event = kAfterRendering;
    }
    g_wa.origExecuteRenderer(self, context, renderingData, method);
}

// SetCameraShaderVariablesPass.Setup, recorded before the scene: Waaagh biases texture sampling by log2(render scale)
// for its spatial FSR 1. Temporal upscalers want one level more (NVIDIA's DLSS and AMD's FSR guides: log2(render /
// display) - 1; RogueTrader_DLSS does the same), so the textures keep their detail through the upscale.
static void HookedWaaaghCameraVariables(void* self, void* builder, uint8_t* data, void* renderingData,
                                        const MethodInfo* method)
{
    g_wa.origCameraVariables(self, builder, data, renderingData, method);
    auto* bias = reinterpret_cast<float*>(data + g_wa.mipBias);
    if (WantsUpscale(static_cast<uint8_t*>(renderingData) + g_wa.cameraData) && bias[0] < 0.0f)
    {
        bias[0] -= 1.0f, bias[1] = exp2f(bias[0]);
        static bool logged; // main thread
        if (!logged && (logged = true))
            Log("Waaagh TAA upscaling: texture mip bias %.2f (the game's FSR 1 bias - 1)", bias[0]);
    }
}

// PostProcessPass.RecordRenderGraph(ref RenderingData): CameraData is the caller's, changed for the passes recorded
// after it this frame (Waaagh sets it up again each frame).
static void HookedWaaaghPost(void* self, void* renderingData, const MethodInfo* method)
{
    auto* cd = static_cast<uint8_t*>(renderingData) + g_wa.cameraData;
    auto value = [&](size_t off) -> int& { return *reinterpret_cast<int*>(cd + off); };
    float outW = *reinterpret_cast<float*>(cd + g_wa.viewW), outH = *reinterpret_cast<float*>(cd + g_wa.viewH);
    auto* renderer = *reinterpret_cast<uint8_t**>(cd + g_wa.renderer);
    auto* res = renderer ? *reinterpret_cast<uint8_t**>(renderer + g_wa.resources) : nullptr;
    WaaaghUpscale& up = g_wa.pending;
    bool wanted = WantsUpscale(cd);
    up.on = wanted && res && value(g_wa.resolveType) != kResolveNone && outW >= 1.0f && outH >= 1.0f;
    static bool toldWhy; // main thread
    if (wanted && !up.on && !toldWhy && (toldWhy = true))
        Log("Waaagh TAA upscaling not run: resolve target %d, output %.0fx%.0f, resources %p", value(g_wa.resolveType),
            outW, outH, res);
    if (up.on)
    {
        auto n = static_cast<size_t>(g_wa.handleSize);
        memcpy(up.scaled, res + g_wa.color, n);
        memcpy(up.full, res + g_wa.fullColor, n);
        memcpy(res + g_wa.color, up.full, n);
        up.outW = static_cast<uint32_t>(outW), up.outH = static_cast<uint32_t>(outH);
        static bool logged; // main thread
        if (!logged && (logged = true))
            Log("Waaagh TAA upscaling: %dx%d -> %ux%u (the game's render scale); post-processing at output size, FSR 1 "
                "final blit off",
                value(g_wa.descW), value(g_wa.descH), up.outW, up.outH);
        value(g_wa.descW) = static_cast<int>(up.outW), value(g_wa.descH) = static_cast<int>(up.outH);
        value(g_wa.targetType) = kNonScaled;
    }
    g_wa.origPost(self, renderingData, method);
}

// FinalBlitPass.Render: after the swap its input is its output (the full-size buffer, already post-processed at
// output size) when overlay cameras follow; a blit onto itself would read the texture it writes.
// The base camera's image (16-bit float, gamma-encoded as the final blit reads it) into an 8-bit texture of ours, as
// the screen holds it: OptiScaler compares the Hudless frame with the screen's, and a float copy differed everywhere.
static void CaptureForHudless(void* cmd, void* rt)
{
    static const Managed width =
        FindManaged("UnityEngine", "Texture", "get_width", 0, "UnityEngine.Texture::GetDataWidth");
    static const Managed height =
        FindManaged("UnityEngine", "Texture", "get_height", 0, "UnityEngine.Texture::GetDataHeight");
    static const Managed screenW =
        FindManaged("UnityEngine", "Screen", "get_width", 0, "UnityEngine.Screen::get_width");
    static const Managed screenH =
        FindManaged("UnityEngine", "Screen", "get_height", 0, "UnityEngine.Screen::get_height");
    int w = CallManaged<int>(width, rt), h = CallManaged<int>(height, rt);
    // Screen-sized only: another camera's texture (a portrait) is not the frame
    if (!cmd || !g_wa.rtApi || w <= 0 || h <= 0 || w != CallManaged<int>(screenW) || h != CallManaged<int>(screenH))
        return;
    if (!Alive(g_wa.hudTex) || g_wa.hudW != w || g_wa.hudH != h)
    {
        constexpr int kArgb32 = 0; // RenderTextureFormat; linear, so the gamma-encoded values are stored as they are
        FreeTexture(g_wa.hudTex, g_wa.hudHandle);
        g_wa.hudTex = NewTexture(static_cast<uint32_t>(w), static_cast<uint32_t>(h), kArgb32, false, g_wa.hudHandle);
        g_wa.hudW = w, g_wa.hudH = h;
        Log("Waaagh: Hudless %dx%d 8-bit texture %s", w, h, g_wa.hudTex ? "created" : "FAILED");
    }
    if (!g_wa.hudTex)
        return;
    Blit(cmd, RtiOf(0, rt), RtiOf(0, g_wa.hudTex));
    HudlessCaptureTexture(cmd, TextureRef(g_wa.hudTex));
}

static void HookedWaaaghFinalBlit(void* self, uint8_t* data, void* ctx, const MethodInfo* method)
{
    if (memcmp(data + g_wa.blitIn, data + g_wa.blitOut, static_cast<size_t>(g_wa.handleSize)) != 0)
        g_wa.origFinalBlit(self, data, ctx, method);
    // Hudless: an output that is a texture (not the screen) is the base camera's resolve, which its overlay cameras
    // (the UI) draw onto next
    if (g_opt.hudless)
        if (void* rt = TextureHandleObject(data + g_wa.blitOut, g_wa.handleToRt, g_wa.handleSize))
            CaptureForHudless(GraphCmdOf(static_cast<uint8_t*>(ctx), g_wa.cmd), rt);
}

// InvokeOnRenderObjectCallbackPass, queued right after post-processing for every camera. At full resolution with
// overlay cameras following there is no final blit: the base camera's colour buffer is captured here instead.
static void HookedWaaaghInvokeSetup(void* self, void* builder, void* data, void* renderingData,
                                    const MethodInfo* method)
{
    g_wa.origInvokeSetup(self, builder, data, renderingData, method);
    auto* cd = static_cast<uint8_t*>(renderingData) + g_wa.cameraData;
    auto value = [&](size_t off) { return *reinterpret_cast<int*>(cd + off); };
    auto* renderer = *reinterpret_cast<uint8_t**>(cd + g_wa.renderer);
    auto* res = renderer ? *reinterpret_cast<uint8_t**>(renderer + g_wa.resources) : nullptr;
    constexpr int kBase = 0, kResolveNonScaled = 1, kNoScaling = 0;
    g_wa.captureArmed = g_opt.hudless && res && value(g_wa.renderType) == kBase &&
                        value(g_wa.resolveType) == kResolveNonScaled && value(g_wa.scalingMode) == kNoScaling;
    if (g_wa.captureArmed)
        memcpy(g_wa.captureHandle, res + g_wa.color, static_cast<size_t>(g_wa.handleSize));
}

static void HookedWaaaghInvokeRender(void* self, void* data, uint8_t* ctx, const MethodInfo* method)
{
    g_wa.origInvokeRender(self, data, ctx, method);
    if (g_wa.captureArmed)
    {
        g_wa.captureArmed = false;
        if (void* rt = TextureHandleObject(g_wa.captureHandle, g_wa.handleToRt, g_wa.handleSize))
            CaptureForHudless(GraphCmdOf(ctx, g_wa.cmd), rt);
    }
}

// (this, ref RenderingData, source, destination): forwarded slot by slot. Upscaling: source and destination are
// TextureHandles passed by pointer to a copy; destination is the full-size buffer (StopNaN ran into a texture of
// the post-processing chain), and source becomes the scaled colour, so the pass declares the read that keeps it.
static void* HookedWaaaghRecord(void* self, void* renderingData, void* a2, void* a3, void* a4, void* a5)
{
    auto* cd = static_cast<uint8_t*>(renderingData) + g_wa.cameraData;
    g_wa.recordedCamera = *reinterpret_cast<void**>(cd + g_wa.camera);
    g_wa.recordedBuffer = *reinterpret_cast<uint8_t**>(cd + g_wa.buffer);
    g_wa.recordedHdr = cd[g_wa.hdr] != 0;
    g_wa.recordedUpscale = g_wa.pending;
    g_wa.pending.on = false;
    if (g_wa.recordedUpscale.on)
    {
        auto n = static_cast<size_t>(g_wa.handleSize);
        bool layout =
            ReadableBytes(a2, n) == n && ReadableBytes(a3, n) == n && !memcmp(a3, g_wa.recordedUpscale.full, n);
        if (layout)
            memcpy(a2, g_wa.recordedUpscale.scaled, n);
        static bool logged; // main thread
        if (!logged && (logged = true))
            Log("Waaagh TAA upscaling: %s", layout
                                                ? "the TAA pass reads the scaled colour"
                                                : "unexpected argument layout, the scaled colour is read undeclared");
    }
    return g_wa.origRecord(self, renderingData, a2, a3, a4, a5);
}

// Upscaling reads the scaled colour, which native TAA gets through post-processing's first pass, "StopNaN and
// SRGBConversion": that pass's material runs on it here, into a render-size texture of ours. Without it the image
// came out washed out. Missing material or texture: the scaled colour as it is.
static void* StopNaNInput(void* cmd, uint8_t* data, const uint8_t* scaled, uint32_t w, uint32_t h)
{
    void* scaledRt = TextureHandleObject(scaled, g_wa.handleToRt, g_wa.handleSize);
    auto* materials = g_wa.stopNaN != kNoField ? *reinterpret_cast<uint8_t**>(data + g_wa.materials) : nullptr;
    void* material = materials ? *reinterpret_cast<void**>(materials + g_wa.stopNaN) : nullptr;
    if (!scaledRt || !material || !g_wa.blitMaterial || !g_wa.rtApi || g_wa.nanFailed)
        return TextureRef(scaledRt);
    if (!Alive(g_wa.nanTex) || g_wa.nanW != w || g_wa.nanH != h)
    {
        FreeTexture(g_wa.nanTex, g_wa.nanHandle);
        g_wa.nanTex = NewTexture(w, h, kArgbHalf, false, g_wa.nanHandle);
        g_wa.nanW = w, g_wa.nanH = h, g_wa.nanFailed = !g_wa.nanTex;
        Log("Waaagh TAA upscaling: %ux%u StopNaN texture %s", w, h,
            g_wa.nanTex ? "created" : "FAILED, colour unfiltered");
        if (!g_wa.nanTex)
            return TextureRef(scaledRt);
    }
    Rti from = RtiOf(0, scaledRt), to = RtiOf(0, g_wa.nanTex);
    reinterpret_cast<void (*)(void*, Rti*, Rti*, void*, const MethodInfo*)>(Code(g_wa.blitMaterial))(
        cmd, &from, &to, material, g_wa.blitMaterial);
    return TextureRef(g_wa.nanTex);
}

static bool QueueWaaaghTaa(uint8_t* data, uint8_t* ctx)
{
    uint8_t* buffer = g_wa.recordedBuffer;
    void* cmd = GraphCmdOf(ctx, g_wa.cmd);
    if (!buffer || !cmd)
        return false;
    const int* size = reinterpret_cast<const int*>(buffer + g_wa.renderSize);
    if (size[0] <= 0 || size[1] <= 0)
        return false;
    auto w = static_cast<uint32_t>(size[0]), h = static_cast<uint32_t>(size[1]);
    const WaaaghUpscale& up = g_wa.recordedUpscale;
    uint32_t ow = up.on ? up.outW : w, oh = up.on ? up.outH : h;
    auto ref = [&](size_t off) { return TextureHandleRef(data + off, g_wa.handleToRt, g_wa.handleSize); };
    void* output = ref(g_wa.destination);
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = { up.on ? StopNaNInput(cmd, data, up.scaled, w, h) : ref(g_wa.source), ref(g_wa.depth), ref(g_wa.mv), nullptr,
          output };
    if (!f.color || !f.depth || !f.mv || !f.output)
        return false;
    // Translated in clip space as URP's jitter matrix: the same conversion to pixels
    const float* jm = reinterpret_cast<const float*>(buffer + g_wa.jitterMatrix);
    f.key = g_wa.recordedCamera;
    SetCamera(f, g_wa.recordedCamera);
    f.source = up.on ? "Waaagh TAA upscaling" : "Waaagh TAA pass";
    f.init = { w, h, ow, oh, QualityFor(w, ow), {}, TaaFlags(g_wa.recordedHdr), 0 };
    f.exec = { 0,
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
    IssueNgxEvent(cmd, &f);
    // Waaagh's TAA also leaves its result in the history buffer, which its screen-space reflections read; it stays at
    // render size, so an upscaled result goes in scaled down
    if (!up.on)
    {
        if (void* history = ref(g_wa.history))
            IssueCopyEvent(cmd, history, output);
    }
    else if (g_wa.rtApi)
    {
        void* outRt = TextureHandleObject(data + g_wa.destination, g_wa.handleToRt, g_wa.handleSize);
        void* historyRt = TextureHandleObject(data + g_wa.history, g_wa.handleToRt, g_wa.handleSize);
        if (outRt && historyRt)
            Blit(cmd, RtiOf(0, outRt), RtiOf(0, historyRt));
    }
    return true;
}

static void HookedWaaaghTaa(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method)
{
    if (!g_disabled && g_opt.taa && QueueWaaaghTaa(data, ctx))
        return; // NGX replaces Waaagh's TAA shader for this frame
    g_wa.origExecute(self, data, ctx, method);
}

// The fields upscaling changes; false (logged) leaves the native-resolution path alone.
static bool ResolveUpscaling(void* cameraData, const MethodInfo* finalBlitRender)
{
    bool ok = true;
    const char* ns = "Owlcat.Runtime.Visual.Waaagh";
    g_wa.aa = FieldOffset(cameraData, "Antialiasing", true, ok);
    g_wa.targetType = FieldOffset(cameraData, "CameraRenderTargetBufferType", true, ok);
    g_wa.resolveType = FieldOffset(cameraData, "CameraResolveTargetBufferType", true, ok);
    g_wa.scalingMode = FieldOffset(cameraData, "ScalingMode", true, ok);
    void* desc = FindClass("UnityEngine", "RenderTextureDescriptor");
    size_t descAt = FieldOffset(cameraData, "CameraTargetDescriptor", true, ok);
    g_wa.descW = descAt + FieldOffset(desc, "<width>k__BackingField", true, ok);
    g_wa.descH = descAt + FieldOffset(desc, "<height>k__BackingField", true, ok);
    void* rect = FindClass("UnityEngine", "Rect");
    size_t viewAt = FieldOffset(cameraData, "FinalTargetViewport", true, ok);
    g_wa.viewW = viewAt + FieldOffset(rect, "m_Width", true, ok);
    g_wa.viewH = viewAt + FieldOffset(rect, "m_Height", true, ok);
    g_wa.renderer = FieldOffset(cameraData, "Renderer", true, ok);
    g_wa.postEnabled = FieldOffset(cameraData, "PostProcessEnabled", true, ok);
    g_wa.resources = FieldOffset(FindClass(ns, "ScriptableRenderer"), "m_Resources", false, ok);
    void* resources = FindClass(ns, "RenderGraphResources");
    g_wa.color = FieldOffset(resources, "CameraColorBuffer", false, ok);
    g_wa.fullColor = FieldOffset(resources, "m_CameraNonScaledColorBuffer", false, ok);
    void* blitData = finalBlitRender ? il2cpp.classFromType(il2cpp.methodGetParam(finalBlitRender, 0)) : nullptr;
    g_wa.blitIn = FieldOffset(blitData, "InputTexture", false, ok);
    g_wa.blitOut = FieldOffset(blitData, "OutputTexture", false, ok);
    g_wa.passQueue = FieldOffset(FindClass(ns, "ScriptableRenderer"), "m_ActiveRenderPassQueue", false, ok);
    g_wa.passEvent = FieldOffset(FindClass("Owlcat.Runtime.Visual.Waaagh.Passes", "ScriptableRenderPass"),
                                 "<RenderPassEvent>k__BackingField", false, ok);
    if (!ok)
        Log("Waaagh TAA upscaling unavailable: camera data / resources changed, native resolution only");
    return ok;
}

void InstallWaaaghHooks()
{
    void* pass = FindClass("Owlcat.Runtime.Visual.Waaagh.Passes.PostProcess", "PostProcessPass");
    if (!pass)
        return; // not Owlcat's pipeline
    g_found.waaagh = true;
    const MethodInfo* record = il2cpp.methodFromName(pass, "DoTemporalAntialiasing", 3);
    const MethodInfo* execute = record ? FindTaaExecute(pass) : nullptr;
    if (!execute)
        return Log("Waaagh pipeline found but its TAA pass is not (DoTemporalAntialiasing changed?), TAA path off");
    void* dataClass = il2cpp.classFromType(il2cpp.methodGetParam(execute, 0));
    void* ctxClass = il2cpp.classFromType(il2cpp.methodGetParam(execute, 1));
    void* cameraData = FindClass("Owlcat.Runtime.Visual.Waaagh", "CameraData");
    void* cameraBuffer = FindClass("Owlcat.Runtime.Visual.Waaagh", "WaaaghCameraBuffer");
    bool ok = ResolveGraphCmd(ctxClass, g_wa.cmd);
    g_wa.source = FieldOffset(dataClass, "Source", false, ok);
    g_wa.destination = FieldOffset(dataClass, "Destination", false, ok);
    g_wa.mv = FieldOffset(dataClass, "VelocityBuffer", false, ok);
    g_wa.depth = FieldOffset(dataClass, "CameraDepthRT", false, ok);
    g_wa.history = FieldOffset(dataClass, "CurrentFrameHistory", false, ok);
    g_wa.cameraData = FieldOffset(FindClass("Owlcat.Runtime.Visual.Waaagh", "RenderingData"), "CameraData", true, ok);
    g_wa.camera = FieldOffset(cameraData, "Camera", true, ok);
    g_wa.buffer = FieldOffset(cameraData, "CameraBuffer", true, ok);
    g_wa.hdr = FieldOffset(cameraData, "IsHdrEnabled", true, ok);
    g_wa.jitterMatrix = FieldOffset(cameraBuffer, "JitterMatrix", false, ok);
    g_wa.renderSize = FieldOffset(cameraBuffer, "CameraRenderPixelSize", false, ok);
    void* textureHandle = FieldClass(dataClass, "Source");
    g_wa.handleToRt = textureHandle ? FindHandleToRenderTexture(textureHandle) : nullptr;
    uint32_t align = 0;
    g_wa.handleSize = textureHandle && il2cpp.classValueSize ? il2cpp.classValueSize(textureHandle, &align) : 0;
    if (!ok || !g_wa.handleToRt || (g_wa.handleSize != 8 && g_wa.handleSize != 16))
        return Log("Waaagh TAA types changed (field/method missing, TextureHandle %d bytes), TAA path off",
                   g_wa.handleSize);
    // Record first: the execute hook reads the camera data it stores.
    g_wa.hooked = Hook(record, reinterpret_cast<void*>(&HookedWaaaghRecord), &g_wa.origRecord) &&
                  Hook(execute, reinterpret_cast<void*>(&HookedWaaaghTaa), &g_wa.origExecute);
    const MethodInfo* post = il2cpp.methodFromName(pass, "RecordRenderGraph", 1);
    g_wa.rtApi = ResolveRtApi(); // the history blit; logs what is missing
    g_wa.materials = OptionalOffset(dataClass, "Materials", false);
    g_wa.stopNaN =
        g_wa.materials != kNoField ? OptionalOffset(FieldClass(dataClass, "Materials"), "stopNaN", false) : kNoField;
    g_wa.blitMaterial = MethodWithParams(g_rt.cbClass, "Blit",
                                         { FindClass("UnityEngine.Rendering", "RenderTargetIdentifier"),
                                           FindClass("UnityEngine.Rendering", "RenderTargetIdentifier"),
                                           FindClass("UnityEngine", "Material") });
    void* finalBlit = FindClass("Owlcat.Runtime.Visual.Waaagh.Passes", "FinalBlitPass");
    const MethodInfo* blitRender = finalBlit ? il2cpp.methodFromName(finalBlit, "Render", 2) : nullptr;
    void* rendererClass = FindClass("Owlcat.Runtime.Visual.Waaagh", "ScriptableRenderer");
    const MethodInfo* rendererExecute = rendererClass ? il2cpp.methodFromName(rendererClass, "Execute", 2) : nullptr;
    // The final-blit guard first: without it, upscaling under overlay cameras would blit a texture onto itself
    g_wa.upscaling = g_wa.hooked && post && blitRender && ResolveUpscaling(cameraData, blitRender) &&
                     Hook(blitRender, reinterpret_cast<void*>(&HookedWaaaghFinalBlit), &g_wa.origFinalBlit) &&
                     rendererExecute &&
                     Hook(rendererExecute, reinterpret_cast<void*>(&HookedWaaaghRenderer), &g_wa.origExecuteRenderer) &&
                     Hook(post, reinterpret_cast<void*>(&HookedWaaaghPost), &g_wa.origPost);
    // Hudless before the overlay cameras: optional
    void* invoke = FindClass("Owlcat.Runtime.Visual.Waaagh.Passes", "InvokeOnRenderObjectCallbackPass");
    const MethodInfo* invokeSetup = invoke ? il2cpp.methodFromName(invoke, "Setup", 3) : nullptr;
    const MethodInfo* invokeRender = invoke ? il2cpp.methodFromName(invoke, "Render", 2) : nullptr;
    g_wa.renderType = OptionalOffset(cameraData, "RenderType", true);
    bool hudless = g_wa.upscaling && invokeSetup && invokeRender && g_wa.renderType != kNoField &&
                   Hook(invokeRender, reinterpret_cast<void*>(&HookedWaaaghInvokeRender), &g_wa.origInvokeRender) &&
                   Hook(invokeSetup, reinterpret_cast<void*>(&HookedWaaaghInvokeSetup), &g_wa.origInvokeSetup);
    Log("Waaagh: Hudless %s", hudless ? "captures the base camera before its overlay cameras (UI), D3D11"
                                      : "not available before the overlay cameras (the frame with UI)");
    // The mip bias: optional, upscaling works without it
    void* variablesPass = FindClass("Owlcat.Runtime.Visual.Waaagh.Passes.Base", "SetCameraShaderVariablesPass");
    const MethodInfo* variablesSetup = variablesPass ? il2cpp.methodFromName(variablesPass, "Setup", 3) : nullptr;
    void* variablesData = variablesSetup ? il2cpp.classFromType(il2cpp.methodGetParam(variablesSetup, 1)) : nullptr;
    g_wa.mipBias = variablesData ? OptionalOffset(variablesData, "GlobalMipBias", false) : kNoField;
    bool mipBias =
        g_wa.upscaling && g_wa.mipBias != kNoField &&
        Hook(variablesSetup, reinterpret_cast<void*>(&HookedWaaaghCameraVariables), &g_wa.origCameraVariables);
    Log("Waaagh TAA (%s, TextureHandle %d bytes): %s, upscaling at the game's render scale %s (StopNaN step %s, mip "
        "bias %s); data src +0x%zX dst "
        "+0x%zX mv +0x%zX depth +0x%zX history +0x%zX, cmd +0x%zX/+0x%zX, camera data +0x%zX buffer +0x%zX jitter "
        "+0x%zX size +0x%zX",
        il2cpp.methodGetName(execute), g_wa.handleSize, g_wa.hooked ? "hooked" : "hooks failed",
        g_wa.upscaling ? "available" : "off",
        g_wa.stopNaN != kNoField && g_wa.blitMaterial && g_wa.rtApi ? "on" : "missing", mipBias ? "on" : "missing",
        g_wa.source, g_wa.destination, g_wa.mv, g_wa.depth, g_wa.history, g_wa.cmd.cmd, g_wa.cmd.wrapped,
        g_wa.cameraData, g_wa.buffer, g_wa.jitterMatrix, g_wa.renderSize);
}

bool WaaaghTaaHooked() { return g_wa.hooked; }
