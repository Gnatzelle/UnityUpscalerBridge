// waaagh.cpp: Owlcat's Waaagh render pipeline (Warhammer 40,000: Rogue Trader), a URP fork: its TAA pass to NGX.
#include "bridge.h"

// Waaagh records TAA as a render-graph pass in PostProcessPass.DoTemporalAntialiasing, as HDRP does: the camera is
// noted while the pass is recorded, and when the pass's render function runs NGX writes its destination instead of
// the TAA shader. Native resolution (the game's own render scale stays as it is).
static struct
{
    void* (*origRecord)(void*, void*, void*, void*, void*, void*);
    void (*origExecute)(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method);
    const MethodInfo* handleToRt;
    int32_t handleSize;
    size_t source, destination, mv, depth, history; // TaaPassData
    GraphCmd cmd;
    size_t cameraData;               // RenderingData.CameraData (a struct)
    size_t camera, buffer, hdr;      // CameraData.Camera, .CameraBuffer, .IsHdrEnabled
    size_t jitterMatrix, renderSize; // WaaaghCameraBuffer.JitterMatrix, .CameraRenderPixelSize
    // main thread: copied from the camera data when the pass is recorded (RenderingData is the caller's local)
    void* recordedCamera;
    uint8_t* recordedBuffer;
    bool recordedHdr;
    bool hooked;
} g_wa;

// (this, ref RenderingData, source, destination): forwarded slot by slot; only RenderingData is read.
static void* HookedWaaaghRecord(void* self, void* renderingData, void* a2, void* a3, void* a4, void* a5)
{
    auto* cd = static_cast<uint8_t*>(renderingData) + g_wa.cameraData;
    g_wa.recordedCamera = *reinterpret_cast<void**>(cd + g_wa.camera);
    g_wa.recordedBuffer = *reinterpret_cast<uint8_t**>(cd + g_wa.buffer);
    g_wa.recordedHdr = cd[g_wa.hdr] != 0;
    return g_wa.origRecord(self, renderingData, a2, a3, a4, a5);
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
    auto ref = [&](size_t off) { return TextureHandleRef(data + off, g_wa.handleToRt, g_wa.handleSize); };
    void* output = ref(g_wa.destination);
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = { ref(g_wa.source), ref(g_wa.depth), ref(g_wa.mv), nullptr, output };
    if (!f.color || !f.depth || !f.mv || !f.output)
        return false;
    // Translated in clip space as URP's jitter matrix: the same conversion to pixels
    const float* jm = reinterpret_cast<const float*>(buffer + g_wa.jitterMatrix);
    f.key = g_wa.recordedCamera;
    SetCamera(f, g_wa.recordedCamera);
    f.source = "Waaagh TAA pass";
    f.init = { w, h, w, h, QualityFor(w, w), {}, TaaFlags(g_wa.recordedHdr), 0 };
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
    // Waaagh's TAA also leaves its result in the history buffer, which its screen-space reflections read
    if (void* history = ref(g_wa.history))
        IssueCopyEvent(cmd, history, output);
    return true;
}

static void HookedWaaaghTaa(void* self, uint8_t* data, uint8_t* ctx, const MethodInfo* method)
{
    if (!g_disabled && g_opt.taa && QueueWaaaghTaa(data, ctx))
        return; // NGX replaces Waaagh's TAA shader for this frame
    g_wa.origExecute(self, data, ctx, method);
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
    Log("Waaagh TAA (%s, TextureHandle %d bytes): %s; data src +0x%zX dst +0x%zX mv +0x%zX depth +0x%zX history "
        "+0x%zX, cmd +0x%zX/+0x%zX, camera data +0x%zX buffer +0x%zX jitter +0x%zX size +0x%zX",
        il2cpp.methodGetName(execute), g_wa.handleSize, g_wa.hooked ? "hooked" : "hooks failed", g_wa.source,
        g_wa.destination, g_wa.mv, g_wa.depth, g_wa.history, g_wa.cmd.cmd, g_wa.cmd.wrapped, g_wa.cameraData,
        g_wa.buffer, g_wa.jitterMatrix, g_wa.renderSize);
}

bool WaaaghTaaHooked() { return g_wa.hooked; }
