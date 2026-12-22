// kuro.cpp: Kuro Games' own URP (Punishing: Gray Raven, Unity 2022.3). It has TAA, jitter and a motion-vector pass, but
// CameraData and RenderingData are classes, fields are renamed and TemporalAA.ExecutePass takes five parameters. The
// methods are hooked with whatever parameters the build declares: each one's role is read from its type.
// On PC the game draws with LegacyForwardRenderer, which has no TAA (its HaruLegacyPostProcessPass offers FXAA). There
// the bridge brings its own, as on URP 10-13 (urp10.cpp): the camera is jittered while URP sets it up, the upscaler runs
// right before that pass on the camera's colour and depth buffer, camera motion rebuilt from depth.
#include <algorithm>
#include <cmath>
#include <iterator>
#include "unity.h"

namespace
{
constexpr int kSlots = 8; // integer / pointer arguments forwarded, the trailing MethodInfo* included
constexpr int kModeTaa = 3, kOverlay = 1;
using Generic = void* (*) (void*, void*, void*, void*, void*, void*, void*, void*);

struct Arg
{
    int slot = -1;      // -1: the method has none
    bool byref = false; // a reference to an object reference (ref / in / out of a class)
    void* operator()(void* const* a) const
    {
        void* v = slot >= 0 ? a[slot] : nullptr;
        return v && byref ? *static_cast<void**>(v) : v;
    }
};

struct Site // a hooked method
{
    Generic orig;
    Arg self, context, cmd, camera, additional, cd, rd, pass, handle[3], texture;
    bool hooked;
};

struct
{
    Site taa, enabled, update, init, motion, render, legacyPass, execute;
    // CameraData / RenderingData
    bool cdClass, rdClass;
    size_t camera, desc, w, h, msaa, jitter, hdr, mode, post, renderer, history, reset, type, scale, useMv, rdCd;
    size_t allow; // UniversalAdditionalCameraData.allowTAA
    size_t rt;    // RTHandle.m_RT
    size_t color; // MotionVectorRenderPass.m_Color
    size_t proj, rdCmd;         // CameraData.m_ProjectionMatrix; RenderingData.commandBuffer
    void *legacy, *legacyPost;  // LegacyForwardRenderer, HaruLegacyPostProcessPass
    size_t postSource;          // an RTHandle field of that pass named like a source, for the log and as a last resort
    Managed colorHandle;        // ScriptableRenderer.cameraColorTargetHandle
    Managed setProj, setNonJittered, resetProj, pixelW, pixelH;
    const MethodInfo *executeCmd, *setTarget; // ScriptableRenderContext.ExecuteCommandBuffer; CommandBuffer.SetRenderTarget
    void* origEnd;              // PreHook trampoline
    bool ownTaa;                // all of it there
    Managed target, mask, cameraType, ortho, frameCount;
    bool globals; // Shader.PropertyToID / GetGlobalTexture
    // main thread
    void *view, *best;
    int bestScore, viewFrame;
    bool viewLegacy, bestLegacy; // drawn by LegacyForwardRenderer
    uint8_t* lastCd;           // of the view camera, for an ExecutePass without camera data
    void* motionHandle;        // the motion pass's target when it last ran, and that frame
    int motionFrame;
    uint8_t* allowed;          // the camera component whose allowTAA Force TAA turned on
    unsigned forced;           // frames TAA was forced since a TAA pass last ran
    ULONGLONG forcedSince;
    void* gaveUp;              // a camera no TAA pass followed for: jitter without TAA would only shake the image
    void* ownMv;               // stands in for motion vectors the frame lacks; the rebuild fills it
    uintptr_t ownMvHandle;
    uint32_t mvW, mvH;
    void* lastForced;
    // The bridge's own TAA: the camera jittered this frame
    void* held;
    float own[16], shiftX, shiftY; // its own projection; the jitter in clip space
    bool ran;
    unsigned index, pending;       // jitter phase; frames jittered since the upscaler last ran
    ULONGLONG pendingSince;
    void *in, *out, *mix, *cmd; // mix: the upscaled colour with the scene's alpha
    uintptr_t inHandle, outHandle, mixHandle, cmdHandle;
    uint32_t texW, texH;
} k;

// Optional il2cpp exports, for signatures
struct
{
    bool (*isByref)(const void* type);
    uint32_t (*methodFlags)(const MethodInfo* m, uint32_t* iflags);
    void* (*fields)(void* klass, void** iter);
    const char* (*fieldName)(void* field);
    size_t (*classCount)(void* image);
    void* (*classAt)(void* image, size_t index);
    void* (*imageOf)(void* klass);
} api;

template <typename T> T& At(void* object, size_t offset) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(object) + offset); }

const char* TypeName(const void* type)
{
    void* klass = type ? il2cpp.classFromType(type) : nullptr;
    return klass ? il2cpp.classGetName(klass) : "?";
}
bool ByRef(const void* type) { return type && api.isByref && api.isByref(type); }
bool ValueType(void* klass) { return klass && il2cpp.classIsValueType && il2cpp.classIsValueType(klass); }

void Signature(const MethodInfo* m, char* out, size_t size)
{
    uint32_t flags = 0;
    bool isStatic = api.methodFlags && (api.methodFlags(m, &flags) & 0x10);
    int n = snprintf(out, size, "%s%s %s(", isStatic ? "static " : "", TypeName(il2cpp.methodGetReturnType(m)),
                     il2cpp.methodGetName(m));
    for (uint32_t i = 0; i < il2cpp.methodGetParamCount(m) && n > 0 && static_cast<size_t>(n) < size; i++)
        n += snprintf(out + n, size - n, "%s%s%s", i ? ", " : "", ByRef(il2cpp.methodGetParam(m, i)) ? "ref " : "",
                      TypeName(il2cpp.methodGetParam(m, i)));
    if (n > 0 && static_cast<size_t>(n) < size)
        snprintf(out + n, size - n, ")");
}

// Items joined into log lines of a readable length.
struct Lines
{
    const char* title;
    char line[900] = "";
    size_t used = 0;
    void Add(const char* item)
    {
        size_t length = strlen(item);
        if (length > 600)
            return;
        if (used + length + 3 > sizeof line)
            Flush();
        if (used)
            memcpy(line + used, "; ", 3), used += 2;
        memcpy(line + used, item, length + 1), used += length;
    }
    void Flush()
    {
        if (used)
            Log("kuro %s: %s", title, line);
        used = 0, line[0] = 0;
    }
};

void DumpClass(void* klass)
{
    if (!klass)
        return;
    char title[96];
    snprintf(title, sizeof title, "%.80s methods", il2cpp.classGetName(klass));
    Lines methods { title };
    void* iter = nullptr;
    while (const MethodInfo* m = il2cpp.classGetMethods(klass, &iter))
    {
        char text[512];
        Signature(m, text, sizeof text);
        methods.Add(text);
    }
    methods.Flush();
    char fieldsTitle[96];
    snprintf(fieldsTitle, sizeof fieldsTitle, "%.80s fields", il2cpp.classGetName(klass));
    Lines fields { fieldsTitle };
    iter = nullptr;
    while (void* f = api.fields && api.fieldName ? api.fields(klass, &iter) : nullptr)
    {
        char text[256];
        snprintf(text, sizeof text, "%s %s@%zu", TypeName(il2cpp.fieldGetType(f)), api.fieldName(f), il2cpp.fieldOffset(f));
        fields.Add(text);
    }
    fields.Flush();
}

// A class of the same assembly, whatever its namespace.
void* ClassNamed(void* sibling, const char* wanted)
{
    void* image = api.imageOf && api.classCount && api.classAt ? api.imageOf(sibling) : nullptr;
    for (size_t i = 0, n = image ? api.classCount(image) : 0; i < n; i++)
        if (void* c = api.classAt(image, i); c && !strcmp(il2cpp.classGetName(c), wanted))
            return c;
    return nullptr;
}

// The roles of a method's parameters. False when one would not survive being forwarded as an integer.
bool Map(const MethodInfo* m, Site& s)
{
    uint32_t implementation = 0;
    bool isStatic = api.methodFlags && (api.methodFlags(m, &implementation) & 0x10);
    int slot = 0, handles = 0;
    void* result = il2cpp.classFromType(il2cpp.methodGetReturnType(m));
    const char* returns = result ? il2cpp.classGetName(result) : "?";
    if (strcmp(returns, "Void") && strcmp(returns, "Boolean"))
        return false; // a large struct's return value would shift the arguments
    if (!isStatic)
        s.self = { slot++, false };
    for (uint32_t i = 0; i < il2cpp.methodGetParamCount(m); i++, slot++)
    {
        const void* type = il2cpp.methodGetParam(m, i);
        const char* name = TypeName(type);
        bool ref = ByRef(type);
        if (slot >= kSlots - 1 || (!ref && slot < 4 && (!strcmp(name, "Single") || !strcmp(name, "Double"))))
            return false;
        Arg arg { slot, ref && !ValueType(il2cpp.classFromType(type)) };
        if (!strcmp(name, "ScriptableRenderContext") && !ref)
            s.context = arg;
        else if (!strcmp(name, "ScriptableRenderPass"))
            s.pass = arg;
        else if (!strcmp(name, "CommandBuffer"))
            s.cmd = arg;
        else if (!strcmp(name, "Camera"))
            s.camera = arg;
        else if (!strcmp(name, "UniversalAdditionalCameraData"))
            s.additional = arg;
        else if (!strcmp(name, "CameraData"))
            s.cd = arg;
        else if (!strcmp(name, "RenderingData"))
            s.rd = arg;
        else if (!strcmp(name, "RTHandle") && handles < 3)
            s.handle[handles++] = arg;
        else if (!strcmp(name, "RenderTexture") || !strcmp(name, "Texture"))
            s.texture = arg;
    }
    return true;
}

uint8_t* CameraDataOf(const Site& s, void* const* a)
{
    if (auto* cd = static_cast<uint8_t*>(s.cd(a)))
        return cd;
    void* rd = s.rd(a);
    if (!rd || k.rdCd == kNoField)
        return nullptr;
    return k.cdClass ? At<uint8_t*>(rd, k.rdCd) : static_cast<uint8_t*>(rd) + k.rdCd;
}

int FrameNow() { return CallManaged<int>(k.frameCount); }
bool Direct3D()
{
    int r = Renderer();
    return r == kRendererD3D11 || r == kRendererD3D12;
}
bool Forcing() { return g_opt.forceTaa && g_opt.taa && !g_disabled && Direct3D(); }
bool Overlay(void* cd) { return k.type != kNoField && At<int>(cd, k.type) == kOverlay; }

// The camera whose image reaches the screen: of the perspective game cameras drawing to it, last frame's with the most
// layers. An overlay drawn on top of it has no TAA of its own.
void Look(void* camera, uint8_t* cd, void* renderer)
{
    int frame = FrameNow();
    if (frame != k.viewFrame)
    {
        static unsigned logged;
        char name[64];
        if (k.best && k.best != k.view && logged++ < 24)
            Log("Kuro URP: view camera '%s'", CameraName(k.best, name));
        k.view = k.best, k.viewLegacy = k.bestLegacy, k.best = nullptr, k.bestScore = -1, k.viewFrame = frame;
    }
    // Without post-processing: the UI's camera, or the background one drawn before the camera that has it
    if (Overlay(cd) || !cd[k.post] || CallManaged<void*>(k.target, camera) || CallManaged<int>(k.cameraType, camera) != kCameraGame ||
        CallManaged<bool>(k.ortho, camera))
        return;
    int score = 0;
    for (auto mask = static_cast<uint32_t>(CallManaged<int>(k.mask, camera)); mask; mask &= mask - 1)
        score++;
    if (score >= k.bestScore)
        k.best = camera, k.bestScore = score, k.bestLegacy = k.legacy && ObjectClass(renderer) == k.legacy;
}

bool Wanted(void* camera) { return camera && camera == k.view && camera != k.gaveUp && Forcing(); }
bool Forced(void* camera) { return !k.viewLegacy && Wanted(camera); }                // the game's own TAA
bool OwnTaa(void* camera) { return k.viewLegacy && k.ownTaa && Wanted(camera); } // the bridge's

// The camera's own projection again; one the game had set by hand is set again as it was.
void GiveBack()
{
    if (Alive(k.held))
    {
        float now[16];
        CallManaged<void>(k.resetProj, k.held);
        GetMatrix(g_ppMv.getProj, k.held, now);
        for (int i = 0; i < 16; i++)
            if (std::fabs(now[i] - k.own[i]) > 1e-4f * (1.0f + std::fabs(k.own[i])))
            {
                CallManaged<void>(k.setProj, k.held, k.own);
                break;
            }
    }
    k.held = nullptr;
}

void PreEnd(void*, void* camera, void*, void*)
{
    if (camera && camera == k.held)
        GiveBack();
}

void Jitter(void* camera)
{
    ULONGLONG now = GetTickCount64();
    if (!k.pending++)
        k.pendingSince = now;
    else if (k.pending > 60 && now - k.pendingSince > 2000)
    { // jitter without the upscaler only shakes the image
        char name[64];
        Log("Kuro URP: '%s' jittered but the upscaler had no frame of it for 2 s, left alone", CameraName(camera, name));
        k.gaveUp = camera, k.pending = 0;
        return;
    }
    int w = CallManaged<int>(k.pixelW, camera), h = CallManaged<int>(k.pixelH, camera);
    if (w <= 0 || h <= 0)
        return;
    GetMatrix(g_ppMv.getProj, camera, k.own);
    CallManaged<void>(k.setNonJittered, camera, k.own);
    unsigned i = ++k.index % 16 + 1;
    k.shiftX = 2.0f * (Halton(i, 2) - 0.5f) / static_cast<float>(w);
    k.shiftY = 2.0f * (Halton(i, 3) - 0.5f) / static_cast<float>(h);
    float jittered[16];
    memcpy(jittered, k.own, sizeof jittered);
    jittered[8] += k.shiftX, jittered[9] += k.shiftY; // m02, m12
    CallManaged<void>(k.setProj, camera, jittered);
    PpCaptureMatrices(camera);
    k.held = camera, k.ran = false;
}

// The jittered camera's data as the upscale needs it: the jitter in its projection, no FXAA, one sample.
void Prepare(uint8_t* cd)
{
    float* proj = &At<float>(cd, k.proj);
    bool taken = std::fabs(proj[8] - k.own[8] - k.shiftX) < 1e-6f && std::fabs(proj[9] - k.own[9] - k.shiftY) < 1e-6f;
    bool plain = std::fabs(proj[8] - k.own[8]) < 1e-6f && std::fabs(proj[9] - k.own[9]) < 1e-6f;
    static int told = -1;
    if (int state = taken ? 0 : plain ? 1 : 2; state != told)
        told = state, Log("Kuro URP: the jittered projection %s", state == 0   ? "reached the camera data"
                                                                 : state == 1 ? "was missing from the camera data, added"
                                                                              : "differs from the camera data's own");
    if (!taken && plain)
        proj[8] += k.shiftX, proj[9] += k.shiftY;
    At<int>(cd, k.mode) = 0;
}

// TAA in the camera's data. `sized`: its targets are not made yet, so MSAA (TAA needs one sample) can still go.
void Force(uint8_t* cd, bool sized)
{
    if (sized && At<int>(cd, k.msaa) > 1)
    {
        static bool told;
        if (!told && (told = true))
            Log("Kuro URP: MSAA %dx off while Force TAA runs", At<int>(cd, k.msaa));
        At<int>(cd, k.msaa) = 1;
    }
    if (At<int>(cd, k.msaa) > 1)
        return;
    At<int>(cd, k.mode) = kModeTaa;
    if (k.useMv != kNoField)
        At<bool>(cd, k.useMv) = true;
    if (k.scale != kNoField && !(At<float>(cd, k.scale) > 0.0f))
        At<float>(cd, k.scale) = 1.0f;
}

void Allow(uint8_t* additional, bool on)
{
    if (k.allow == kNoField)
        return;
    if (on && additional && !additional[k.allow])
        additional[k.allow] = 1, k.allowed = additional;
    else if (!on && additional && additional == k.allowed)
        additional[k.allow] = 0, k.allowed = nullptr;
}

// Once per frame that TAA is forced: when no TAA pass follows for 3 seconds, the camera is left alone.
void CountForced(void* camera)
{
    static int last;
    int frame = FrameNow();
    if (frame == last)
        return;
    last = frame;
    if (camera != k.lastForced)
        k.lastForced = camera, k.forced = 0;
    ULONGLONG now = GetTickCount64();
    if (!k.forced++)
        k.forcedSince = now;
    else if (k.forced > 100 && now - k.forcedSince > 3000)
    {
        static unsigned logged;
        char name[64];
        if (logged++ < 24)
            Log("Kuro URP: TAA forced on '%s' but no TAA pass followed for 3 s, left alone", CameraName(camera, name));
        k.gaveUp = camera, k.forced = 0;
    }
}

void SetupHook(const Site& s, void* const* a, Generic orig)
{
    auto* cd = static_cast<uint8_t*>(s.cd(a));
    auto* additional = static_cast<uint8_t*>(s.additional(a));
    void* camera = s.camera(a);
    if (!camera && cd)
        camera = At<void*>(cd, k.camera);
    bool force = Forced(camera), own = &s == &k.init && OwnTaa(camera);
    if (&s == &k.init && k.held)
        GiveBack(); // its EndCameraRendering never came
    if (own)
        Jitter(camera), own = k.held == camera;
    if (force || !g_opt.forceTaa)
        Allow(additional, force);
    if (!g_opt.forceTaa)
        k.gaveUp = nullptr, k.forced = k.pending = 0; // ticking Force TAA again tries again
    if (force && cd && At<void*>(cd, k.camera) == camera && !Overlay(cd))
        Force(cd, true);
    orig(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
    cd = static_cast<uint8_t*>(s.cd(a)); // an `out` object exists only now
    if (!cd || !camera || At<void*>(cd, k.camera) != camera)
        return;
    if (own)
    {
        if (At<int>(cd, k.msaa) > 1)
            Log("Kuro URP: MSAA %dx off while Force TAA runs", At<int>(cd, k.msaa)), At<int>(cd, k.msaa) = 1;
        At<int>(cd, k.mode) = 0;
    }
    if (force && !Overlay(cd))
        Force(cd, true), CountForced(camera);
}

void* HookedInit(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    void* a[] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    return SetupHook(k.init, a, k.init.orig), nullptr;
}
void* HookedUpdate(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    void* a[] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    return SetupHook(k.update, a, k.update.orig), nullptr;
}

// What decides TAA per camera, each time it changes: the log is all a remote report has.
void LogState(void* camera, uint8_t* cd, bool own, bool on)
{
    struct Seen
    {
        void* camera;
        int state;
    };
    static Seen seen[24];
    static unsigned lines;
    int state = 1 | own << 1 | on << 2 | (cd[k.post] != 0) << 3 | (At<int>(cd, k.mode) & 7) << 4 |
                (At<void*>(cd, k.history) != nullptr) << 7 | (camera == k.view) << 8 | (At<int>(cd, k.msaa) & 15) << 9;
    auto* slot = std::find_if(std::begin(seen), std::end(seen), [&](const Seen& s) { return s.camera == camera || !s.camera; });
    if (slot == std::end(seen) || (slot->camera == camera && slot->state == state) || lines >= 80)
        return;
    *slot = { camera, state }, lines++;
    char name[64];
    Log("Kuro URP: '%s'%s%s %dx%d MSAA %d, mode %d, post-processing %d, TAA history %d: the game's TAA %d, now %d",
        CameraName(camera, name), camera == k.view ? " (view)" : "", Overlay(cd) ? " (overlay)" : "", At<int>(cd, k.w),
        At<int>(cd, k.h), At<int>(cd, k.msaa), At<int>(cd, k.mode), cd[k.post], At<void*>(cd, k.history) != nullptr, own,
        on);
}

void* HookedEnabled(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    void* a[] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    auto* cd = static_cast<uint8_t*>(k.enabled.self(a));
    void* camera = cd ? At<void*>(cd, k.camera) : nullptr;
    bool force = camera && Forced(camera) && !Overlay(cd);
    if (force)
        Force(cd, false);
    bool own = reinterpret_cast<uintptr_t>(k.enabled.orig(a0, a1, a2, a3, a4, a5, a6, a7)) & 0xFF, on = own;
    if (!camera)
        return reinterpret_cast<void*>(uintptr_t { on });
    // Off for a reason that does not matter here (overlay cameras stacked on it): what the pass needs is there
    if (force && !own)
        on = At<int>(cd, k.mode) == kModeTaa && cd[k.post] && At<void*>(cd, k.history) && At<int>(cd, k.msaa) <= 1;
    if (camera == k.view && !Overlay(cd))
        k.lastCd = cd;
    LogState(camera, cd, own, on);
    return reinterpret_cast<void*>(uintptr_t { on });
}

void* TextureOf(void* handle)
{
    void* rt = handle ? At<void*>(handle, k.rt) : nullptr;
    return Alive(rt) ? rt : nullptr;
}

void* HookedMotion(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    void* a[] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    if (void* self = k.motion.self(a))
        k.motionHandle = At<void*>(self, k.color), k.motionFrame = FrameNow();
    return k.motion.orig(a0, a1, a2, a3, a4, a5, a6, a7);
}

// A camera's renderer: the depth texture it makes for shaders, else the depth buffer it draws with.
void* DepthOf(void* renderer, const char*& from)
{
    static void* klass;
    static size_t offsets[3];
    static const char* const names[] = { "m_DepthTexture", "m_ActiveCameraDepthAttachment", "m_CameraDepthAttachment" };
    static void* handleClass = FindClass("UnityEngine.Rendering", "RTHandle");
    if (renderer && ObjectClass(renderer) != klass)
    {
        klass = ObjectClass(renderer);
        for (int i = 0; i < 3; i++)
            offsets[i] = FieldClass(klass, names[i]) == handleClass ? OptionalOffset(klass, names[i], false) : kNoField;
    }
    for (int i = 0; renderer && i < 3; i++)
        if (void* rt = offsets[i] != kNoField ? TextureOf(At<void*>(renderer, offsets[i])) : nullptr)
            return from = names[i], rt;
    from = "_CameraDepthTexture";
    static int id = k.globals ? ShaderPropertyId("_CameraDepthTexture") : 0; // main thread
    void* global = HasGlobalTexture() && id ? GlobalTexture(id) : nullptr;
    return Alive(global) ? global : (from = "nowhere", nullptr);
}

void* MotionOf(const Site& s, void* const* a, const char*& from)
{
    if (void* t = s.texture(a); Alive(t))
        return from = "TAA's texture", t;
    if (void* t = TextureOf(s.handle[2](a)))
        return from = "TAA's third target", t;
    if (void* t = k.motionFrame == FrameNow() ? TextureOf(k.motionHandle) : nullptr)
        return from = "the motion-vector pass", t;
    return from = "nowhere", nullptr;
}

bool Bridge(const Site& s, void* const* a)
{
    k.forced = 0; // a TAA pass runs
    uint8_t* cd = CameraDataOf(s, a);
    if (!cd)
        cd = k.lastCd;
    void *cmd = s.cmd(a), *color = TextureOf(s.handle[0](a)), *output = TextureOf(s.handle[1](a));
    void* camera = cd ? At<void*>(cd, k.camera) : nullptr;
    const char *depthFrom = "nowhere", *mvFrom = "nowhere";
    void* depth = cd ? DepthOf(At<void*>(cd, k.renderer), depthFrom) : nullptr;
    void* mv = MotionOf(s, a, mvFrom);
    uint32_t w = cd ? At<uint32_t>(cd, k.w) : 0, h = cd ? At<uint32_t>(cd, k.h) : 0;
    bool usable = g_opt.taa && !g_disabled && Direct3D() && cmd && camera && color && output && depth && w && h;
    float* jitter = cd ? &At<float>(cd, k.jitter) : nullptr;
    static unsigned logged;
    bool log = logged < 3 && (!usable || logged == 0 || logged == 2) && ++logged;
    if (log)
    {
        char name[64];
        Log("Kuro URP TAA on '%s' %ux%u: command buffer %d, colour %d, output %d, depth from %s, motion vectors from %s, "
            "jitter matrix %.6f %.6f, HDR %d: %s",
            camera ? CameraName(camera, name) : "?", w, h, cmd != nullptr, color != nullptr, output != nullptr, depthFrom,
            mvFrom, jitter ? jitter[12] : 0.0f, jitter ? jitter[13] : 0.0f, cd ? cd[k.hdr] : -1,
            usable ? "to the upscaler" : "left to the game");
    }
    if (!usable)
        return false;
    bool rebuild = !mv;
    if (rebuild)
    { // camera motion from depth, as on URP 10-13
        if (!Alive(k.ownMv) || k.mvW != w || k.mvH != h)
        {
            FreeTexture(k.ownMv, k.ownMvHandle);
            k.ownMv = g_rt.ok ? NewTexture(w, h, kRgHalf, false, k.ownMvHandle) : nullptr, k.mvW = w, k.mvH = h;
        }
        mv = k.ownMv;
    }
    if (!mv)
        return false;
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = { TextureRef(color), TextureRef(depth), TextureRef(mv), nullptr, TextureRef(output) };
    f.key = camera;
    SetCamera(f, camera);
    f.source = "Kuro URP TAA";
    f.init = { w, h, w, h, QualityFor(w, w), {}, TaaFlags(cd[k.hdr] != 0), 0 };
    int reset = k.reset != kNoField && At<int>(cd, k.reset) != 0;
    f.exec = { reset, 0.0f, -static_cast<float>(w), -static_cast<float>(h), UrpJitterPixels(jitter[12], w),
               UrpJitterPixels(jitter[13], h), 1.0f, 0, 0, w, h, 0, 0, 0 };
    if (log)
        LogFrameTextures(f);
    if (!f.color || !f.depth || !f.mv || !f.output)
        return false;
    if (rebuild)
    {
        PpCaptureMatrices(camera);
        PpFillRebuild(f, camera, "Kuro URP", true);
        if (!f.rebuild.on)
            return false;
        IssueRebuildEvent(cmd, &f);
    }
    IssueNgxEvent(cmd, &f);
    return true;
}

// --- The bridge's own TAA (LegacyForwardRenderer) ---
struct TextureInfo
{
    void* rt;
    uint32_t w, h;
    int format;
    bool depthLike;
};
// Native descriptions, read once per texture: GetNativeTexturePtr waits for the render thread.
const TextureInfo& Describe(void* rt)
{
    static TextureInfo known[16];
    static unsigned next;
    for (const TextureInfo& t : known)
        if (t.rt == rt)
            return t;
    TextureInfo& t = known[next++ % 16];
    t = { rt };
    if (D3D11_TEXTURE2D_DESC d {}; Dx11Desc(NativeTexture(rt), d))
        t.w = d.Width, t.h = d.Height, t.format = d.Format, t.depthLike = DepthLikeFormat(d.Format);
    return t;
}

void* FieldTexture(void* object, const char* name)
{ // a renderer's RTHandle field
    size_t at = object ? OptionalOffset(ObjectClass(object), name, false) : kNoField;
    return at != kNoField ? TextureOf(At<void*>(object, at)) : nullptr;
}

bool OwnUpscale(uint64_t context, void* rd, uint8_t* cd, void* pass)
{
    void* camera = k.held;
    void* renderer = At<void*>(cd, k.renderer);
    static size_t defaultColor = OptionalOffset(ObjectClass(cd), "CameraDefaulColorAttachment", false);
    static size_t defaultDepth = OptionalOffset(ObjectClass(cd), "CameraDefaulDepthAttachment", false);
    struct Candidate
    {
        const char* name;
        void* rt;
    };
    Candidate colors[] = {
        { "cameraColorTargetHandle", k.colorHandle.found() ? TextureOf(CallManaged<void*>(k.colorHandle, renderer)) : nullptr },
        { "m_ActiveCameraColorAttachment", FieldTexture(renderer, "m_ActiveCameraColorAttachment") },
        { "the pass's source",
          pass && k.postSource != kNoField && ObjectClass(pass) == k.legacyPost ? TextureOf(At<void*>(pass, k.postSource))
                                                                                : nullptr },
        { "CameraDefaulColorAttachment", defaultColor != kNoField ? TextureOf(At<void*>(cd, defaultColor)) : nullptr },
    };
    Candidate depths[] = {
        { "m_ActiveCameraDepthAttachment", FieldTexture(renderer, "m_ActiveCameraDepthAttachment") },
        { "CameraDefaulDepthAttachment", defaultDepth != kNoField ? TextureOf(At<void*>(cd, defaultDepth)) : nullptr },
    };
    auto first = [](const Candidate& c) { return c.rt != nullptr; };
    auto* color = std::find_if(std::begin(colors), std::end(colors), first);
    auto* depth = std::find_if(std::begin(depths), std::end(depths), first);
    bool haveColor = color != std::end(colors), haveDepth = depth != std::end(depths);
    TextureInfo ci = haveColor ? Describe(color->rt) : TextureInfo {};
    // No depth attachment of its own: the colour texture's depth buffer
    void* depthRt = haveDepth ? depth->rt : haveColor ? color->rt : nullptr;
    TextureInfo di = depthRt ? Describe(depthRt) : TextureInfo {};
    uint32_t w = ci.w, h = ci.h;
    bool usable = haveColor && depthRt && w && h && !ci.depthLike && di.w == w && di.h == h;
    static void* told[8]; // each camera once
    static unsigned count;
    bool log = count < std::size(told) && std::find(told, told + count, camera) == told + count;
    if (log)
    {
        told[count++] = camera;
        char name[64];
        Log("Kuro URP own TAA on '%s': camera data %dx%d, HDR %d, colour from %s %ux%u format %d, depth from %s %ux%u format "
            "%d%s: %s",
            CameraName(camera, name), At<int>(cd, k.w), At<int>(cd, k.h), cd[k.hdr], haveColor ? color->name : "nowhere",
            ci.w, ci.h, ci.format, haveDepth ? depth->name : "the colour texture's own buffer", di.w, di.h, di.format,
            di.depthLike ? "" : " (its depth buffer)", usable ? "to the upscaler" : "not usable");
        for (auto* list : { colors, depths })
            for (size_t i = 0; i < (list == colors ? std::size(colors) : std::size(depths)); i++)
                Log("  candidate %s: %p", list[i].name, list[i].rt);
    }
    if (!usable || !EnsureCommandBuffer(k.cmd, k.cmdHandle))
        return false;
    if (!Alive(k.in) || !Alive(k.out) || !Alive(k.mix) || !Alive(k.ownMv) || k.texW != w || k.texH != h)
    {
        FreeTexture(k.in, k.inHandle), FreeTexture(k.out, k.outHandle);
        FreeTexture(k.mix, k.mixHandle), FreeTexture(k.ownMv, k.ownMvHandle);
        k.in = NewTexture(w, h, kArgbHalf, false, k.inHandle);
        k.out = NewTexture(w, h, kArgbHalf, true, k.outHandle);
        k.mix = NewTexture(w, h, kArgbHalf, true, k.mixHandle);
        k.ownMv = NewTexture(w, h, kRgHalf, false, k.ownMvHandle);
        k.texW = k.mvW = w, k.texH = k.mvH = h;
        if (!k.in || !k.out || !k.mix || !k.ownMv)
            return Log("Kuro URP own TAA: %ux%u textures FAILED", w, h), false;
    }
    Frame& f = g_frames[g_frameIndex++ % 16];
    f = { TextureRef(k.in), TextureRef(depthRt, !di.depthLike), TextureRef(k.ownMv), nullptr, TextureRef(k.out) };
    f.key = camera;
    SetCamera(f, camera);
    f.source = "Kuro URP (Force TAA)";
    f.init = { w, h, w, h, QualityFor(w, w), {}, TaaFlags(cd[k.hdr] != 0), 0 };
    // The projection's m02 moves the image the other way (w = -z): as urp10.cpp
    f.exec = { 0, 0.0f, -static_cast<float>(w), -static_cast<float>(h), -UrpJitterPixels(k.shiftX, w),
               -UrpJitterPixels(k.shiftY, h), 1.0f, 0, 0, w, h, 0, 0, 0 };
    PpFillRebuild(f, camera, "Kuro URP", true);
    if (!f.color || !f.depth || !f.mv || !f.output || !f.rebuild.on)
    {
        static bool toldInput;
        if (!toldInput && (toldInput = true))
            Log("Kuro URP own TAA: colour %d, depth %d, motion %d, output %d, camera matrices %d: frame left alone",
                f.color != nullptr, f.depth != nullptr, f.mv != nullptr, f.output != nullptr, f.rebuild.on);
        return false;
    }
    auto run = [&](void* cmd)
    { reinterpret_cast<void (*)(uint64_t*, void*, const MethodInfo*)>(Code(k.executeCmd))(&context, cmd, k.executeCmd); };
    // What URP recorded but has not handed over yet comes first
    if (void* shared = k.rdCmd != kNoField ? At<void*>(rd, k.rdCmd) : nullptr)
        run(shared), ClearCommandBuffer(shared);
    ClearCommandBuffer(k.cmd);
    // The game's alpha is a mask its bloom reads (whole characters glowed with the upscaler's): put back on D3D11. The
    // result starts as the scene, so a frame the events cannot process stays the game's.
    bool alpha = Renderer() == kRendererD3D11;
    if (alpha)
        Blit(k.cmd, RtiOf(0, color->rt), RtiOf(0, k.out)), Blit(k.cmd, RtiOf(0, color->rt), RtiOf(0, k.mix));
    Blit(k.cmd, RtiOf(0, color->rt), RtiOf(0, k.in));
    IssueRebuildEvent(k.cmd, &f);
    IssueNgxEvent(k.cmd, &f);
    if (alpha)
        IssueAlphaEvent(k.cmd, f.color, f.output, TextureRef(k.mix));
    Blit(k.cmd, RtiOf(0, alpha ? k.mix : k.out), RtiOf(0, color->rt));
    if (k.setTarget)
    { // the camera's targets again, as URP bound them for the pass
        Rti c = RtiOf(0, color->rt), d = RtiOf(0, depthRt);
        CallManaged<void>(Managed { k.setTarget, nullptr }, k.cmd, &c, &d);
    }
    run(k.cmd);
    return true;
}

// Right before the legacy post-processing pass of the jittered camera, once a frame.
void BeforePost(const Site& s, void* const* a, void* pass)
{
    void* rd = s.rd(a);
    uint8_t* cd = rd ? CameraDataOf(s, a) : nullptr;
    if (!cd || !k.held || k.ran || At<void*>(cd, k.camera) != k.held || s.context.slot < 0 || g_disabled || !g_opt.taa)
        return;
    k.ran = true;
    if (OwnUpscale(reinterpret_cast<uint64_t>(a[s.context.slot]), rd, cd, pass))
        k.pending = 0;
}

void* HookedPost(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    void* a[] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    BeforePost(k.legacyPass, a, k.legacyPass.self(a));
    return k.legacyPass.orig(a0, a1, a2, a3, a4, a5, a6, a7);
}

// ScriptableRenderer.ExecuteRenderPass, when the pass's own Execute could not be hooked.
void* HookedExecutePass(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    void* a[] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    if (void* pass = k.execute.pass(a); pass && ObjectClass(pass) == k.legacyPost)
        BeforePost(k.execute, a, pass);
    return k.execute.orig(a0, a1, a2, a3, a4, a5, a6, a7);
}

void* HookedTaa(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    void* a[] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    if (Bridge(k.taa, a))
        return nullptr;
    return k.taa.orig(a0, a1, a2, a3, a4, a5, a6, a7);
}

// ScriptableRenderer.Execute: each camera's renderer and passes, once before TAA is forced on it and once after.
void* HookedRender(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    void* a[] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    static void* seen[48];
    static unsigned count;
    uint8_t* cd = CameraDataOf(k.render, a);
    void *renderer = k.render.self(a), *camera = cd ? At<void*>(cd, k.camera) : nullptr;
    if (camera && renderer)
        Look(camera, cd, renderer);
    if (camera && camera == k.held)
        Prepare(cd);
    void* key = camera ? static_cast<uint8_t*>(camera) + (At<int>(cd, k.mode) == kModeTaa) : nullptr;
    if (renderer && key && count < std::size(seen) && std::find(seen, seen + count, key) == seen + count)
    {
        seen[count++] = key;
        char name[64], title[128];
        snprintf(title, sizeof title, "'%s' on %s, mode %d, passes", CameraName(camera, name),
                 il2cpp.classGetName(ObjectClass(renderer)), At<int>(cd, k.mode));
        Lines passes { title };
        static size_t queue = OptionalOffset(FindClass("UnityEngine.Rendering.Universal", "ScriptableRenderer"),
                                             "m_ActiveRenderPassQueue", false);
        void* list = queue != kNoField ? At<void*>(renderer, queue) : nullptr;
        size_t items = list ? OptionalOffset(ObjectClass(list), "_items", false) : kNoField;
        size_t size = list ? OptionalOffset(ObjectClass(list), "_size", false) : kNoField;
        void* array = items != kNoField && size != kNoField ? At<void*>(list, items) : nullptr;
        for (int i = 0; array && i < At<int>(list, size) && i < 96; i++)
            if (void* pass = At<void*>(array, kArrayItems + i * sizeof(void*)))
                passes.Add(il2cpp.classGetName(ObjectClass(pass)));
        passes.Flush();
    }
    return k.render.orig(a0, a1, a2, a3, a4, a5, a6, a7);
}

bool HookSite(void* klass, const char* name, int params, Site& s, Generic detour)
{
    const MethodInfo* m = klass ? il2cpp.methodFromName(klass, name, params) : nullptr;
    char text[512] = "missing";
    if (m)
        Signature(m, text, sizeof text);
    bool usable = m && !IsStub(m) && Map(m, s);
    s.hooked = usable && Hook(m, reinterpret_cast<void*>(detour), &s.orig);
    Log("Kuro URP: %s: %s%s", name, text, s.hooked ? "" : m && IsStub(m) ? " (empty in this build)" : " NOT HOOKED");
    return s.hooked;
}

void InstallOwnTaa(void* cameraData, void* renderingData, void* renderer, void* handle)
{
    auto camera = [](const char* name, int params) { return FindManaged("UnityEngine", "Camera", name, params, nullptr); };
    k.proj = OptionalOffset(cameraData, "m_ProjectionMatrix", false);
    k.rdCmd = OptionalOffset(renderingData, "commandBuffer", !k.rdClass);
    k.colorHandle = FindManaged("UnityEngine.Rendering.Universal", "ScriptableRenderer", "get_cameraColorTargetHandle", 0, nullptr);
    k.setProj = camera("set_projectionMatrix", 1), k.setNonJittered = camera("set_nonJitteredProjectionMatrix", 1);
    k.resetProj = camera("ResetProjectionMatrix", 0);
    k.pixelW = camera("get_pixelWidth", 0), k.pixelH = camera("get_pixelHeight", 0);
    k.executeCmd = MethodWithParams(FindClass("UnityEngine.Rendering", "ScriptableRenderContext"), "ExecuteCommandBuffer",
                                    { g_rt.cbClass });
    void* rti = FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    k.setTarget = MethodWithParams(g_rt.cbClass, "SetRenderTarget", { rti, rti }); // optional
    k.postSource = kNoField;
    void* iter = nullptr;
    while (void* f = k.legacyPost && api.fields && api.fieldName ? api.fields(k.legacyPost, &iter) : nullptr)
        if (k.postSource == kNoField && strstr(api.fieldName(f), "ource") &&
            il2cpp.classFromType(il2cpp.fieldGetType(f)) == handle)
            k.postSource = il2cpp.fieldOffset(f);
    struct Need
    {
        const char* name;
        bool found;
    } needs[] = {
        { "LegacyForwardRenderer / HaruLegacyPostProcessPass", k.legacy && k.legacyPost },
        { "CameraData.m_ProjectionMatrix", k.proj != kNoField },
        { "RenderingData.cameraData", k.rdCd != kNoField },
        { "Camera projection setters, pixel size",
          k.setProj.found() && k.setNonJittered.found() && k.resetProj.found() && k.pixelW.found() && k.pixelH.found() },
        { "Camera matrix getters", g_ppMv.getProj != nullptr },
        { "ScriptableRenderContext.ExecuteCommandBuffer", k.executeCmd != nullptr },
        { "CommandBuffer() / Clear", g_rt.cbCtor && g_rt.cbClear },
        { "textures of ours", g_rt.ok },
    };
    char missing[512] = "";
    for (const Need& n : needs)
        if (!n.found)
            strcat_s(missing, *missing ? "; " : ""), strcat_s(missing, n.name);
    if (*missing)
        return Log("Kuro URP own TAA: unavailable, missing: %s", missing);
    void* manager = FindClass("UnityEngine.Rendering", "RenderPipelineManager");
    const MethodInfo* end = manager ? il2cpp.methodFromName(manager, "EndCameraRendering", 2) : nullptr;
    bool ends = end && !IsStub(end) && PreHook(end, &PreEnd, &k.origEnd);
    bool before = HookSite(k.legacyPost, "Execute", 2, k.legacyPass, &HookedPost) && k.legacyPass.rd.slot >= 0 &&
                  k.legacyPass.context.slot >= 0;
    if (!before)
        before = HookSite(renderer, "ExecuteRenderPass", 3, k.execute, &HookedExecutePass) && k.execute.rd.slot >= 0 &&
                 k.execute.context.slot >= 0 && k.execute.pass.slot >= 0;
    k.ownTaa = before && ends;
    Log("Kuro URP own TAA: %s (post-processing pass %d, EndCameraRendering %d, SetRenderTarget %d)",
        k.ownTaa ? "available for LegacyForwardRenderer" : "unavailable", before, ends, k.setTarget != nullptr);
}
} // namespace

// TemporalAA.ExecutePass with other parameters than Unity's, on a CameraData that is a class.
bool InstallKuroTaa(void* cameraData)
{
    const char* ns = "UnityEngine.Rendering.Universal";
    void* taa = FindClass(ns, "TemporalAA");
    if (g_mono || !taa || !il2cpp.methodFromName(taa, "ExecutePass", 5) || ValueType(cameraData))
        return false;
    HMODULE ga = GetModuleHandleW(L"GameAssembly.dll");
    auto get = [&](auto& fn, const char* name)
    { fn = ga ? reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(ga, name)) : nullptr; };
    get(api.isByref, "il2cpp_type_is_byref"), get(api.methodFlags, "il2cpp_method_get_flags");
    get(api.fields, "il2cpp_class_get_fields"), get(api.fieldName, "il2cpp_field_get_name");
    get(api.classCount, "il2cpp_image_get_class_count"), get(api.classAt, "il2cpp_image_get_class");
    get(api.imageOf, "il2cpp_class_get_image");
    void* pipeline = FindClass(ns, "UniversalRenderPipeline");
    void* renderingData = FindClass(ns, "RenderingData");
    void* additional = FindClass(ns, "UniversalAdditionalCameraData");
    void* motion = FindClass(ns, "MotionVectorRenderPass");
    void* renderer = FindClass(ns, "ScriptableRenderer");
    void* handle = FindClass("UnityEngine.Rendering", "RTHandle");
    k.legacy = ClassNamed(cameraData, "LegacyForwardRenderer");
    k.legacyPost = ClassNamed(cameraData, "HaruLegacyPostProcessPass");
    for (void* c : { k.legacyPost, k.legacy, ClassNamed(cameraData, "HaruRendererBase"), renderer,
                     ClassNamed(cameraData, "ScriptableRenderPass"), ClassNamed(cameraData, "Postprocessing_LegacyFxaaPass"),
                     ClassNamed(cameraData, "Quality_AntiAliasingSetting"), motion })
        DumpClass(c);

    k.cdClass = true, k.rdClass = !ValueType(renderingData);
    bool ok = true;
    auto need = [&](void* klass, const char* name, bool value) -> size_t
    {
        bool found = true;
        size_t at = FieldOffset(klass, name, value, found);
        if (!found)
            ok = false, Log("Kuro URP: field %s missing", name);
        return at;
    };
    void* desc = FindClass("UnityEngine", "RenderTextureDescriptor");
    k.camera = need(cameraData, "camera", false), k.desc = need(cameraData, "cameraTargetDescriptor", false);
    k.w = k.desc + need(desc, "<width>k__BackingField", true), k.h = k.desc + need(desc, "<height>k__BackingField", true);
    k.msaa = k.desc + need(desc, "<msaaSamples>k__BackingField", true);
    k.jitter = need(cameraData, "m_JitterMatrix", false), k.hdr = need(cameraData, "isHdrEnabled", false);
    k.mode = need(cameraData, "antialiasingMode", false), k.post = need(cameraData, "postProcessEnabled", false);
    k.renderer = need(cameraData, "renderer", false), k.history = need(cameraData, "taaPersistentData", false);
    k.rt = need(handle, "m_RT", false);
    k.reset = OptionalOffset(cameraData, "taaResetHistoryFrames", false);
    k.type = OptionalOffset(cameraData, "rendererType", false);
    k.scale = OptionalOffset(cameraData, "taaJitterScale", false);
    k.useMv = OptionalOffset(cameraData, "taaUseMotionVector", false);
    k.rdCd = OptionalOffset(renderingData, "cameraData", !k.rdClass);
    k.allow = OptionalOffset(additional, "allowTAA", false);
    k.color = FieldClass(motion, "m_Color") == handle ? OptionalOffset(motion, "m_Color", false) : kNoField;
    k.target = FindManaged("UnityEngine", "Camera", "get_targetTexture", 0, "UnityEngine.Camera::get_targetTexture");
    k.mask = FindManaged("UnityEngine", "Camera", "get_cullingMask", 0, "UnityEngine.Camera::get_cullingMask");
    k.cameraType = FindManaged("UnityEngine", "Camera", "get_cameraType", 0, "UnityEngine.Camera::get_cameraType");
    k.ortho = FindManaged("UnityEngine", "Camera", "get_orthographic", 0, "UnityEngine.Camera::get_orthographic");
    k.frameCount = FindManaged("UnityEngine", "Time", "get_frameCount", 0, "UnityEngine.Time::get_frameCount");
    bool getters = k.target.found() && k.mask.found() && k.cameraType.found() && k.ortho.found() && k.frameCount.found();
    ResolvePpMatrices();
    ResolveRtApi();
    k.globals = ResolveGlobalTextureApi();
    if (!ok || !getters)
        return Log("Kuro URP TAA: unavailable (camera getters %d)", getters), false;
    InstallOwnTaa(cameraData, renderingData, renderer, handle);
    if (!HookSite(taa, "ExecutePass", 5, k.taa, &HookedTaa))
        return Log("Kuro URP TAA: unavailable"), false;
    if (k.taa.cmd.slot < 0 || k.taa.handle[1].slot < 0)
        Log("Kuro URP TAA: no command buffer or targets among its parameters, the game's TAA stays");
    if (k.color != kNoField)
        HookSite(motion, "Execute", 2, k.motion, &HookedMotion);
    HookSite(renderer, "Execute", 2, k.render, &HookedRender);
    HookSite(pipeline, "InitializeAdditionalCameraData", 4, k.init, &HookedInit);
    HookSite(pipeline, "UpdateTemporalAAData", 3, k.update, &HookedUpdate);
    HookSite(cameraData, "IsTemporalAAEnabled", 0, k.enabled, &HookedEnabled);
    if (k.ownTaa && !(k.ownTaa = k.init.hooked && k.render.hooked))
        Log("Kuro URP own TAA: unavailable, the camera's setup or rendering could not be hooked");
    Log("Kuro URP TAA: hooked, Force TAA %s", KuroForceTaaAvailable() ? "available" : "unavailable");
    return true;
}

bool KuroTaaHooked() { return k.taa.hooked; }
bool KuroForceTaaAvailable() { return k.enabled.hooked && (k.init.hooked || k.update.hooked); }
