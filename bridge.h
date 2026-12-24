// UnityUpscalerBridge: routes Unity's own temporal AA and upscaling passes to NGX (the DLSS API), which OptiScaler
// turns into FSR / XeSS / DLSS. Pipelines: HDRP 12-17, URP 14-17 TAA and STP, Post Processing v1 / v2 TAA
// (built-in); URP TAA can also upscale (UrpRenderScale). APIs: D3D11, D3D12, Vulkan (TAA paths without a UAV output:
// D3D11 only).
//
// How it works: docs/DESIGN.md, "What the plugin does and how each API evaluates NGX".
//
// bridge.h: what the modules share. main.cpp (install thread, logging, DllMain), runtime.cpp (IL2CPP / Mono name
// resolution and hooking), ngx.cpp (NGX and the D3D11/D3D12 evaluation), textures.cpp (native textures,
// render-buffer references), ngx_vk.cpp (Vulkan), hdrp.cpp (HDRP and TND),
// ppv2.cpp / ppv1.cpp (Post Processing Stack v2 / v1), builtin_taa.cpp (built-in pipeline Force TAA), urp10.cpp (URP
// 10-13 Force TAA), unity.h / unity.cpp (their shared managed helpers), urp.cpp (URP STP, TAA, Force TAA, TAA
// upscaling, Compatibility Mode, stacked cameras), waaagh.cpp (Owlcat's pipeline: Rogue Trader), scs.cpp (Sad Cat
// Studios' pipeline: REPLACED), optiscaler.cpp (options, per-game defaults, menu tab, OptiPatcher exports), reflex.cpp
// (Reflex, player loop steps), hudless.cpp (frame without UI), mvfix.cpp / mvrebuild.hlsl (camera motion rebuilt from depth), instancemv.cpp (instanced draw
// motion), pure.h (conversion rules, checked by selftest.cpp).
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <psapi.h>
#include "MinHook.h"
#include "optiscaler_plugin.h"
#include "version.h"
#include "pure.h" // conversion rules checked by selftest.cpp
#include <algorithm>
#include <intrin.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string>
#include <type_traits>
#include <utility>

// UnityEngine.NVIDIA.DLSSCommandInitializationData / DLSSCommandExecutionData
struct DLSSInit
{
    uint32_t inW, inH, outW, outH, quality, presets[5], flags, slot;
};
struct DLSSExec
{
    int32_t reset;
    float sharpness, mvScaleX, mvScaleY, jitterX, jitterY, preExposure;
    uint32_t subX, subY, subW, subH, invertX, invertY, slot;
};
static_assert(sizeof(DLSSInit) == 0x30 && sizeof(DLSSExec) == 0x38, "Unity struct layout");

// NGX parameter interface, declared exactly as nvsdk_ngx_params.h so MSVC builds the same vtable.
struct NVSDK_NGX_Parameter
{
    virtual void Set(const char*, unsigned long long) = 0;
    virtual void Set(const char*, float) = 0;
    virtual void Set(const char*, double) = 0;
    virtual void Set(const char*, unsigned int) = 0;
    virtual void Set(const char*, int) = 0;
    virtual void Set(const char*, ID3D11Resource*) = 0;
    virtual void Set(const char*, struct ID3D12Resource*) = 0;
    virtual void Set(const char*, void*) = 0;
    virtual int Get(const char*, unsigned long long*) const = 0;
    virtual int Get(const char*, float*) const = 0;
    virtual int Get(const char*, double*) const = 0;
    virtual int Get(const char*, unsigned int*) const = 0;
    virtual int Get(const char*, int*) const = 0;
    virtual int Get(const char*, ID3D11Resource**) const = 0;
    virtual int Get(const char*, struct ID3D12Resource**) const = 0;
    virtual int Get(const char*, void**) const = 0;
    virtual void Reset() = 0;
};
struct NVSDK_NGX_Handle;
// Init_Ext: D3D11 and D3D12 share the shape; version 4th, optional info 5th (plain Init swaps them).
using NgxInitExt = int(__cdecl*)(unsigned long long, const wchar_t*, void* device, unsigned int, const void*);
// Vulkan needs Ext2 to pass Unity's loader callbacks; version precedes the optional info pointer.
using NgxVkInitExt2 = int(__cdecl*)(unsigned long long, const wchar_t*, void*, void*, void*, void*, void*,
                                  unsigned int, const void*);
// target = ID3D11DeviceContext* / ID3D12GraphicsCommandList*.
using NgxAllocParams = int(__cdecl*)(NVSDK_NGX_Parameter**);
using NgxCreate = int(__cdecl*)(void* target, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using NgxEvaluate = int(__cdecl*)(void* target, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
using NgxRelease = int(__cdecl*)(NVSDK_NGX_Handle*);
using NgxOptimalSettings = int(__cdecl*)(NVSDK_NGX_Parameter*); // capability "DLSSOptimalSettingsCallback"

// il2cpp: a MethodInfo starts with its native method pointer; managed calls take MethodInfo* last.
struct MethodInfo
{
    void* methodPointer;
};
void* Code(const MethodInfo* m); // callable code (Mono: compiled on first use)

// A C# method, or (when IL2CPP stripped the wrapper) the engine binding behind it; neither when the build lacks both.
struct Managed
{
    const MethodInfo* method;
    void* icall;
    bool found() const { return method || icall; }
};
Managed FindManaged(const char* ns, const char* klass, const char* name, int params,
                    const char* icallName); // runtime.cpp
// Calls it: a C# method takes the MethodInfo* last, the binding does not. R() when there is neither.
template <typename R, typename... A> R CallManaged(const Managed& m, A... args)
{
    if (m.method)
        return reinterpret_cast<R (*)(A..., const MethodInfo*)>(Code(m.method))(args..., m.method);
    if (m.icall)
        return reinterpret_cast<R (*)(A...)>(m.icall)(args...);
    return R();
}
using ExecuteFn = void (*)(void* self, void* cmd, uint8_t* params, const MethodInfo* method);
using IssueEventFn = void (*)(void* cmd, void* callback, int eventId, void* data, const MethodInfo* method);
using NativePtrFn = void* (*) (void* texture, const MethodInfo* method);

struct GameApi
{
    ExecuteFn origExecute;
    const MethodInfo* execute;
    const MethodInfo* issueEvent; // C# wrappers, null when IL2CPP stripped them;
    const MethodInfo* nativePtr;  // then the engine bindings below are called directly
    void* issueIcall;             // CommandBuffer::IssuePluginEventAndDataInternal(this, callback, id, data), or
                                  // ..._Injected(m_Ptr, ...)
    bool issueInjected;
    size_t cmdPtr;        // CommandBuffer.m_Ptr
    void* nativePtrIcall; // Texture::GetNativeTexturePtr(this), or ..._Injected(m_CachedPtr)
    bool nativePtrInjected;
    size_t cachedPtr;                                   // UnityEngine.Object.m_CachedPtr
    size_t initData, execData;                          // DLSSContext field offsets
    size_t color, depth, mv, exposure, output, texture; // UpscalerDispatchParams / TextureRef offsets
};
extern GameApi g_game;

// Unity native plugin API (IUnityInterface.h / IUnityGraphicsD3D12.h). Unity 5 has only the first two entries
// (the split pair came later; called on Unity 5.5, Motorsport Manager, it ran into the heap), so look up through
// getInterface, which every version has.
struct UnityInterfaceGUID
{
    unsigned long long high, low;
};
struct IUnityInterfaces
{
    void*(__stdcall* getInterface)(UnityInterfaceGUID guid);
    void* registerInterface;
    void* getInterfaceSplit; // Unity 2017+
    void* registerInterfaceSplit;
    void* Get(unsigned long long high, unsigned long long low) { return getInterface({ high, low }); }
};
struct UnityD3D12ResourceState
{
    ID3D12Resource* resource;
    D3D12_RESOURCE_STATES expected; // Unity transitions to this before our list runs
    D3D12_RESOURCE_STATES current;  // and records this as the state afterwards
};
struct IUnityGraphicsD3D12v2
{
    ID3D12Device*(__stdcall* getDevice)();
    ID3D12Fence*(__stdcall* getFrameFence)();
    UINT64(__stdcall* getNextFrameFenceValue)();
    UINT64(__stdcall* executeCommandList)(ID3D12GraphicsCommandList*, int stateCount, UnityD3D12ResourceState*);
};
constexpr unsigned long long kD3D12v2High = 0xEC39D2F18446C745ull, kD3D12v2Low = 0xB1A2626641D6B11Full;

extern std::atomic<IUnityInterfaces*> g_unityInterfaces;
using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
extern GetProcAddressFn g_origGetProcAddress; // set once our GetProcAddress hook is in
extern IUnityGraphicsD3D12v2* g_d3d12;        // set before any hook on D3D12, null on D3D11
DWORD FirstThread();                          // reflex.cpp: the process's primary thread, Unity's main thread

// Camera motion rebuilt from depth (mvfix.cpp / mvrebuild.hlsl), in the shader's constant layout.
// ObjectMotion as boxes (unity.cpp -> mvfix.cpp, boxmotion.hlsl): per moving object 8 rows of 4 floats, current view
// -> its own space (rows 0-2), current view -> previous view (rows 0-2), its box's min and max there.
constexpr unsigned kMaxBoxes = 128;
struct BoxMotion
{
    unsigned count;
    float rows[kMaxBoxes * 8][4];
};
struct MvRebuild
{
    float p0[4], p1[4]; // current GPU projection: P00 P02 P11 P12, P22 P23 P32 threshold
    float p2[4];        // P03 P13 P33 (orthographic; 0 in perspective), unused
    float m[12];        // current view -> previous view, rows 0-2
    float q[12];        // previous GPU projection, rows 0, 1, 3
    bool on;            // rebuild where depth < threshold (else a plain copy)
    bool keepObjects;   // keep URP's value where it differs from camera motion by a plausible object motion
    const BoxMotion* boxes; // optional, D3D11: objects' motion written over the rebuilt motion where their boxes are
    void* late; // optional, D3D11: the depth after the transparents (R32 float), taken where it is nearer (LateDepth)
    void* boxIds;           // optional with boxes: the objects' numbers per pixel in alpha (row index + 1, ARGB half)
    float fix[4]; // taken off URP's value (x, y: URP 12's jitter), tolerance per pixel of camera motion (z), w: 1 = an
                  // exact zero is missing motion (Unity's own: Subnautica's ocean floor), rebuilt
};

struct Frame
{
    void *color, *depth, *mv, *exposure, *output; // ID3D11Resource* or ID3D12Resource*
    DLSSInit init;
    DLSSExec exec;
    const void* key;    // which camera (HDCamera, or TND's DLSSContext): each gets its own feature and history
    const char* source; // pass that fed it, for the OptiScaler menu tab
    bool optional;      // the game's own pass already ran (PPv2): a frame missing a texture just keeps its result
    float nearPlane, farPlane, fovY; // the Unity camera's, for OptiScaler's FSR depth handling; 0 = unknown (TND)
    bool boundOutput;  // D3D11: output is the render target bound when the event runs (a render graph raster pass's)
    void* mask;        // optional: HDRP's DLSS bias colour mask (OptiScaler's reactive mask for FSR / XeSS)
    void* depthGlobal; // PPv2: the global depth, taken when its TAA draw binds no depth buffer
    bool orthographic; // the camera is (SetCamera)
    MvRebuild rebuild; // URP 17: set at record time, used by the rebuild event (mvfix.cpp)
};

// One NGX feature per camera: games render several HDRP cameras per frame (Sons of the Forest: the DLSS camera plus
// a TAA one), and a single shared feature was recreated on every switch.
struct Feature
{
    const void* key;
    DLSSInit init;
    NVSDK_NGX_Handle* handle;
    unsigned evaluations, lastUse;
    const char* source; // last evaluation's, shown in the OptiScaler tab
    DLSSExec last;
    bool mask; // last evaluation had a reactive / bias mask (menu tab)
    ULONGLONG lastTick;
    LARGE_INTEGER lastQpc;          // previous evaluation, for FrameTimeDeltaInMsec and the history-gap reset
    float lastJitterX, lastJitterY; // jitter health: a camera whose jitter never moves gets no sub-pixel detail
    unsigned frozenJitter;
};

// Per-pass switches ([Plugin.UnityUpscalerBridge] in OptiScaler.ini, live from the menu tab). Only passes whose own
// HDRP implementation still works when we step aside: HDRP's DLSS has no device/contexts once bridged, so it stays on.
struct Options
{
    std::atomic<bool> taa { true }, fsr2 { true }, stp { true };
    std::atomic<bool> fsr1Taau { false }; // opt-in: HDRP's FSR 1 upscale replaced by TAAU (NGX upscale)
    std::atomic<bool> limitRenderScale { true }; // Kuro's URP: no supersampling (a scale above 1) under the upscaler
    std::atomic<bool> forceTaa { false }; // opt-in: PPv2 games that do not offer TAA get it (then bridged to NGX)
    std::atomic<bool> jitterTransparents { true }; // PPv1/PPv2: transparents drawn jittered too, so NGX resolves them
    std::atomic<float> urpRenderScale { 1.0f };    // URP TAA games: below 1, render smaller and NGX upscales (TAAU)
    std::atomic<bool> urpStackTaa { true }; // URP 14+: TAA under stacked overlays
    std::atomic<bool> urpOverlayUi { false }; // URP TAA upscaling: stacked UI cameras' canvases drawn at output size
    std::atomic<bool> cameraMotionVectors { false };   // URP 17: every pixel's motion rebuilt from depth and the camera
    std::atomic<bool> instanceMotionVectors { false }; // instanced draws get previous matrices, URP draws their motion
    std::atomic<bool> objectMotion { false }; // camera motion rebuilt, objects' kept (URP 12-13's pass, PPv1 / PPv2)
    std::atomic<bool> groundBodyMotion {
        false
    }; // built-in TAA's rebuilt motion relative to the player's ground body (Outer Wilds)
    std::atomic<bool> lateDepth { false }; // URP 12-13: transparents that write depth get motion at their own depth
    std::atomic<bool> log { true };           // UnityUpscalerBridge.log and its copy in OptiScaler's log
    std::atomic<bool> reflex { false };       // Reflex markers + sleep from Unity's player loop (D3D11 / D3D12)
    std::atomic<bool> reactiveMask { false }; // opt-in: HDRP's DLSS bias colour mask handed on as the reactive mask
    std::atomic<bool> hudless { false };      // frame without UI for OptiScaler's frame generation ("Opti.Hudless")
    std::atomic<bool> hudlessSrgb { true };   // Hudless, built-in linear HDR target: encoded to sRGB as Unity's blit
    // PPv1/PPv2: global names of the camera motion vectors and depth (PpMotionVectors, PpDepth)
    char ppMotionVectors[64] = "_CameraMotionVectorsTexture", ppDepth[64] = "_CameraDepthTexture";
};
extern Options g_opt;

struct NgxState
{
    NgxCreate create;
    NgxEvaluate evaluate;
    NgxRelease release;
    ID3D11DeviceContext* context; // D3D11 only
    NVSDK_NGX_Parameter* params;
    Feature features[8]; // render thread only; one per bridged camera, the least recently used one replaced
    unsigned useClock;
    NgxOptimalSettings optimal;
    std::atomic<NVSDK_NGX_Parameter*> caps; // published by the render thread, queried by the main thread only
};
extern NgxState g_ngx;

// il2cpp_* exports, or the Mono backend's adapters with the same shapes (runtime.cpp).
struct RuntimeApi
{
    void* (*threadAttach)(void*);
    void (*threadDetach)(void*);
    void* (*domainGet)();
    void** (*domainGetAssemblies)(void*, size_t*);
    void* (*assemblyGetImage)(void*);
    void* (*classFromName)(void*, const char*, const char*);
    const MethodInfo* (*methodFromName)(void*, const char*, int);
    void* (*fieldFromName)(void*, const char*);
    size_t (*fieldOffset)(void*);
    const void* (*fieldGetType)(void*);
    void* (*classFromType)(const void*);
    const char* (*classGetName)(void*);
    void* (*classGetNestedTypes)(void*, void**);
    const MethodInfo* (*classGetMethods)(void*, void**);
    const char* (*methodGetName)(const MethodInfo*);
    uint32_t (*methodGetParamCount)(const MethodInfo*);
    const void* (*methodGetParam)(const MethodInfo*, uint32_t);
    const void* (*methodGetReturnType)(const MethodInfo*);
    void* (*resolveIcall)(const char*);          // optional: engine bindings behind stripped C# wrappers
    int32_t (*classValueSize)(void*, uint32_t*); // optional
    void (*wbarrierSetField)(void* obj, void** field, void* value); // optional: store a reference into a managed object
    void* (*stringNew)(const char*);                                // optional: managed string (Shader.PropertyToID)
    bool (*classIsValueType)(void*);                                // optional
    void* (*arrayNew)(void* elementClass, size_t length);           // optional: managed array (Reflex player loop)
    void* (*objectNew)(void* klass);                                // optional: managed object, constructor not run
    uint32_t (*fieldGetFlags)(void*);                               // optional, IL2CPP only
    void (*fieldStaticGetValue)(void* field, void* value);          // optional, IL2CPP only
    uintptr_t (*gchandleNew)(void* object, bool pinned);            // optional: keeps an object of ours alive
    void (*gchandleFree)(uintptr_t handle);                         // optional
    void* (*typeObject)(void* klass);                               // optional: a class's System.Type (Hudless log)
};
constexpr size_t kArrayLength = 0x18, kArrayData = 0x20; // Il2CppArray / MonoArray (64-bit): max_length, elements
extern RuntimeApi il2cpp;
extern bool g_mono;                                 // Mono runtime (else IL2CPP)
const char* InvokedMethodName(const MethodInfo* m); // a method as runtime_invoke gets it (raw MonoMethod* on Mono)

// The bridge's off switch: for good after Disable, for a few seconds after Pause (then it reads as on again). Read as a
// bool everywhere; the game runs its own passes while it is set.
struct DisabledFlag
{
    std::atomic<bool> off { false };
    std::atomic<ULONGLONG> until { 0 }; // Pause: GetTickCount64() deadline; 0 = for good
    operator bool() const
    {
        if (!off)
            return false;
        ULONGLONG u = until;
        return u == 0 || GetTickCount64() < u;
    }
};
extern DisabledFlag g_disabled; // main.cpp

// What the install thread found, for the one-line compatibility summary (log and menu tab).
struct Found
{
    std::atomic<const char*> stop { nullptr }; // install ended early: why (string literal)
    std::atomic<bool> done { false };          // every pipeline looked up
    std::atomic<bool> hdrp { false }, ppv1 { false }, ppv2 { false }, waaagh { false };
    std::atomic<int> urp { 0 }; // 0 none, 1 found (layout not known), 13 before 14, 14 (14-16), 17
};
extern Found g_found;                              // main.cpp
const char* CompatSummary(char* buf, size_t size); // optiscaler.cpp: one line: compatible or not, and why

// reflex.cpp: NVIDIA Reflex markers and sleep (nvapi64.dll: the driver, or OptiScaler's low-latency layer).
void InstallReflex();                               // install thread, attached: resolves the player loop API and nvapi
void ReflexOnMainThread(const MethodInfo* invoked); // from runtime_invoke: puts the steps into the player loop once
const char* ReflexStatus(char* buf, size_t size);
bool FrameLoopReady();                                         // our steps run in the player loop
void QueueRenderEvent(void(__stdcall* callback)(int), int id); // main thread: GL.IssuePluginEvent

// hudless.cpp: the frame without UI (after the render pipeline / PPv1's final blit, before Unity draws the overlay UI),
// copied each frame into a texture of ours, handed to OptiScaler's frame generation as NGX parameter "Opti.Hudless".
void InstallHudless();    // install thread, attached
void HudlessFrameStart(); // main thread, first step of the frame
void* HudlessForEvaluate(
    bool* flipped); // render thread: this frame's texture (D3D11/D3D12 resource), or null; flipped: upside down
const char* HudlessStatus(char* buf, size_t size);
const char* CameraName(void* object, char (&text)[64]); // main thread: Object.name, "?" if unknown
void HudlessCaptureTexture(void* cmd, void* textureRef); // a pipeline's UI-free image, in cmd's order (D3D11)
bool HudlessScreenWanted();               // main thread: a pipeline may show its UI-free image and capture it
void HudlessCaptureScreen(void* context); // the screen as it is now in this ScriptableRenderContext's order
const char* SrpRunning(); // the running scriptable pipeline asset's class, null if none ran

// main.cpp, optiscaler.cpp, ngx.cpp: shared state
void LogCompatSummary();          // optiscaler.cpp: logs CompatSummary when it changed
extern const char* g_disabledWhy; // string literal
extern int g_disabledResult;
extern wchar_t g_logPath[MAX_PATH];
extern const OptiPluginApi* g_opti; // set when OptiScaler has the plugin API
extern OptiPlugin* g_optiPlugin;
extern std::atomic<bool> g_optionsLoaded; // from the plugin API or the OptiScaler.ini fallback
// shortcut: a ring of 16 frames read by the render thread a frame or two later; more than ~8 bridged cameras per frame
// would reuse a slot before it is read. Grow it if a game renders that many.
extern Frame g_frames[16];
extern unsigned g_frameIndex;

constexpr int kRendererD3D11 = 2, kRendererD3D12 = 18, kRendererVulkan = 21; // UnityGfxRenderer
constexpr int kNgxEvent = 0x48463244;        // plugin event id of the NGX evaluation ("HF2D")
constexpr int kHudlessEvent = kNgxEvent + 2; // capture: configured like NGX (flush recorded work, sync workers)
constexpr int kGlEvent = 0x48463260;         // PPv1: + g_frames slot (GL.IssuePluginEvent carries no data pointer)
constexpr size_t kNoField = ~size_t { 0 };   // optional field absent in this HDRP version
// Unity DLSSFeatureFlags (pure.h maps them to NGX's)
constexpr uint32_t kFlagHdr = 0x1, kFlagMvLowRes = 0x2, kFlagDepthInverted = 0x8, kAutoExposure = 0x20;
// As HDRP's DLSS pass sets them; AutoExposure is added for passes that have no exposure value to hand over.
constexpr uint32_t kHdrpFlags = kFlagHdr | kFlagMvLowRes | kFlagDepthInverted;
// Our TAA paths: auto exposure only for HDR input, on an LDR frame it can darken the result (R.E.P.O.'s 8-bit cameras).
constexpr uint32_t TaaFlags(bool hdr)
{
    return kFlagMvLowRes | kFlagDepthInverted | (hdr ? kFlagHdr | kAutoExposure : 0u);
}
constexpr int kCameraGame = 1; // Camera.cameraType
// Managed object layout (Mono and IL2CPP, x64)
constexpr size_t kStringLength = 0x10, kStringChars = 0x14, kArrayItems = 0x20;

// main.cpp
void Log(const char* fmt, ...);
void Disable(const char* why, int result);
void Pause(const char* why, int result, unsigned ms); // off for `ms`, unless already off for good
// ngx.cpp
void SetCamera(Frame& f, void* camera); // main thread: near/far/FOV from a UnityEngine.Camera
void JitterTransparents(void* camera);  // main thread: Camera.useJitteredProjectionMatrixForTransparentRendering
void IssueCopyEvent(void* cmd, void* dst, void* src); // D3D11 / D3D12 CopyResource on the render thread, in cmd's order
int RenderThreadApi(void* native);                    // render thread: 11, 12, 1 (Vulkan), -1 unusable
int D3D12OpenList(ID3D12GraphicsCommandList** list);  // render thread: slot, or -1
void D3D12SubmitList(int slot, UnityD3D12ResourceState* states, int count);
bool D3D12CopyToOwn(ID3D12Resource* own, ID3D12Resource* src);       // render thread; own stays in COPY_SOURCE
bool D3D12CopyInUnityList(ID3D12Resource* own, ID3D12Resource* src); // render thread, configured event only
UINT64 D3D12Submitted();                                             // our last ExecuteCommandList's frame fence value
UINT64 D3D12NextFence();                                             // the value the frame being recorded signals
UINT64 D3D12Completed();
int UnityRenderer();      // UnityGfxRenderer, -1 without Unity's plugin interfaces
int MainThreadRenderer(); // main thread: UnityRenderer(), else SystemInfo.graphicsDeviceType
float RenderFraction(uint32_t outW, uint32_t outH, uint32_t quality);
void IssueEvent(void* cmd, void(__stdcall* callback)(int, void*), int eventId, void* data);
void IssueNgxEvent(void* cmd, Frame* frame);
void __stdcall OnRenderEvent(int, void* data);
// textures.cpp
void* NativeTexture(void* texture); // main thread; waits for Unity's render thread
// Main thread, for a Frame or copy event: a RenderTexture as a tagged reference to its render buffers (no wait),
// anything else (or on Vulkan / without Unity's plugin interfaces) its native texture. Resolved on the render thread.
void* TextureRef(void* texture, bool depthBuffer = false); // depthBuffer: the RenderTexture's depth buffer only
struct RenderBuffers
{
    void *color, *depth; // UnityRenderBuffer handles
    void* check;         // GetNativeTexturePtr's answer for the first textures, compared on the render thread
};
const RenderBuffers* RenderBuffersOf(const void* ref); // null unless `ref` is a render-buffer reference
void* ResolveTexture(void* ref); // render thread: the GPU resource (null if a render buffer has none)
void* ResolveRenderBuffer(
    void* proxy); // render thread: Unity's resource behind its own render buffer (null if unknown)
// A render-graph TextureHandle (by value in pass data) -> TextureRef, through TextureHandle -> RenderTexture.
void* TextureHandleRef(const uint8_t* handle, const MethodInfo* toRenderTexture, int32_t handleSize);
void* TextureHandleObject(const uint8_t* handle, const MethodInfo* toRenderTexture,
                          int32_t handleSize);    // RenderTexture
size_t ReadableBytes(const void* p, size_t want); // committed, readable bytes from p (at most want), touching none
bool Dx11Desc(void* resource, D3D11_TEXTURE2D_DESC& desc); // false (desc zeroed) unless a D3D11 2D texture
void LogFrameTextures(const Frame& f);                     // the frame's four textures, one log line each
// instancemv.cpp
void InstallInstanceMotion();
bool InstanceMotionAvailable();
// mvfix.cpp
using Mat4 = double[4][4];                         // rows and columns
void MatMul(const Mat4 a, const Mat4 b, Mat4 out); // out = a b (out may be a or b)
bool Invert(const Mat4 m, Mat4 out);               // false if singular
// The shader's constants from a camera's GPU projection (no jitter) and view, this frame and last; false if singular.
bool FillRebuild(MvRebuild& r, const Mat4 proj, const Mat4 view, const Mat4 prevProj, const Mat4 prevView,
                 float threshold);
void IssueRebuildEvent(void* cmd, Frame* f); // f's depth / motion vectors into textures of ours, camera motion rebuilt
bool RebuildInputs(Frame& f);                // the same, on the render thread now (PPv1's GL event)
bool IsRebuiltInput(const void* native);
// ngx_vk.cpp
extern bool g_vulkan;
bool VulkanAttach(IUnityInterfaces* interfaces);
void VulkanNgxDevice(void** instance, void** physicalDevice, void** device, void** gipa, void** gdpa);
unsigned long long VulkanSubmitted();
unsigned long long VulkanCompleted();
void* VulkanBegin();
bool VulkanResources(void* cmd, const Frame& f, Frame& out);
void VulkanFinish(void* cmd, bool evaluated);      // after NGX: copies an output twin into the game's texture
void VulkanCopy(void* dstNative, void* srcNative); // render thread, in a copy event
// runtime.cpp
void* FindClass(const char* ns, const char* name);
size_t FieldOffset(void* klass, const char* name, bool valueType, bool& ok);
size_t OptionalOffset(void* klass, const char* name, bool valueType);
void* FieldClass(void* klass, const char* name);
bool UnityVersion(int& year, int& minor, int& patch); // UnityPlayer.dll's file version
void* ObjectClass(void* object);
bool IsStub(const MethodInfo* m);
bool Hook(const MethodInfo* m, void* detour, void* original);
bool PreHook(const MethodInfo* m, void (*pre)(void*, void*, void*, void*),
             void** original); // runs pre, then the method; no frame of ours left
bool LoadIl2cppExports(HMODULE ga);
bool LoadMonoExports(HMODULE m);
void MonoHooksQueued();
bool ResolveCommon();
// hdrp.cpp
void HookedExecute(void* self, void* cmd, uint8_t* params, const MethodInfo* method);
bool ResolveTnd(bool& absent);
void** FindVtableSlot(void* dlssContext);
void InstallHdrpHooks();
bool HdrpDlssHooked();
bool HdrpMaskAvailable(); // HDRP 14+ upscaler passes carry a bias colour mask
bool HdrpFsr2Hooked();
bool HdrpStpHooked();
bool HdrpTaaHooked();
bool HdrpForceTaaAvailable();
bool Fsr1SwapAvailable();
const MethodInfo* FindHandleToRenderTexture(void* textureHandle);
const MethodInfo* FindTaaExecute(void* owner); // its <>c lambda <DoTemporalAntialiasing>b__* (pass data, context)
struct GraphCmd
{
    size_t cmd, wrapped; // a render-graph context's CommandBuffer: field, and the wrapped one inside (kNoField: none)
};
bool ResolveGraphCmd(void* contextClass, GraphCmd& out); // install thread
void* GraphCmdOf(const uint8_t* context, const GraphCmd& g);
// waaagh.cpp
void InstallWaaaghHooks();
bool WaaaghTaaHooked();
// scs.cpp
void InstallScsHooks();
bool ScsTaaHooked();
// unity.cpp (the rest of its helpers: unity.h)
bool ResolveGlobalTextureApi();         // install thread: Shader.PropertyToID / GetGlobalTexture available
int ShaderPropertyId(const char* name); // main thread
void* GlobalNative(int id);             // native texture set globally under `id`, or null (main thread)
bool TextureSize(void* native, uint32_t& w, uint32_t& h, bool& hdr); // D3D11 / D3D12 textures
void* NativeDepthBuffer(void* renderTexture);            // main thread; RenderTexture.GetNativeDepthBufferPtr
void Ascii(void* managedString, char* out, size_t size); // '?' for anything not ASCII
// ppv2.cpp
void InstallPpv2Hooks();
bool Ppv2Hooked();
bool Ppv2RebuildAvailable(); // PPv2 TAA with CameraMotionVectors (camera matrices found)
bool ForceTaaAvailable();
bool Ppv2LayerWatched(); // PostProcessLayer.OnPreCull is hooked, or will be as Mono compiles it
bool Ppv2LayerSeen();    // main thread: a PPv2 layer has rendered (built-in TAA stays out from then on)
// ppv1.cpp
void InstallPpv1Hooks();
bool Ppv1Hooked();
bool Ppv1RebuildAvailable(); // PPv1 TAA with CameraMotionVectors (camera matrices found, SetProjectionMatrix hooked)
bool Ppv1Forceable();        // Force TAA can turn v1's own TAA on
bool Ppv1TaaRecent();        // main thread: v1's own TAA ran within the last second (built-in TAA stays out)
// urp10.cpp
void InstallUrp10Taa(void* cameraData); // URP 10-13 Force TAA: jitter, depth rebuild, NGX before post-processing
bool Urp10TaaHooked();
bool Urp10LateDepthAvailable();    // URP 12-13: the renderer's own depth buffer can be found (LateDepth)
bool RestoreAlpha11(ID3D11Resource* scene, ID3D11Resource* upscaled, ID3D11Resource* result); // alpha.cpp
void IssueAlphaEvent(void* cmd, void* scene, void* upscaled, void* result);
bool InstallKuroTaa(void* cameraData); // kuro.cpp: Kuro Games' own URP (Punishing: Gray Raven)
bool KuroTaaHooked();
bool KuroForceTaaAvailable();
bool KuroRenderScaleAvailable(); // LimitRenderScale
bool Urp10ObjectMotionAvailable(); // URP 12-13: URP's motion-vector pass can be queued (ObjectMotion)
// builtin_taa.cpp
void InstallBuiltinTaa(); // built-in pipeline, no post-processing stack in use: TAA of our own (ForceTaa)
bool BuiltinTaaHooked();
bool GroundBodyAvailable();  // the game has the ground body API built-in TAA's motion rebuild can follow (Outer Wilds)
const char* ScattererNote(); // KSP's Scatterer mod: its TAA / SMAA state for the menu, null without it
void BuiltinTaaOnMainThread(const MethodInfo* invoked); // from runtime_invoke: Force TAA's MSAA change
// urp.cpp
void InstallUrpHooks();
bool UrpStpHooked();
bool UrpTaaHooked();
bool Urp17TaaHooked(); // URP 17's render-graph TAA (the motion vector options)
bool UrpForceTaaAvailable();
bool UrpUpscaleAvailable();
bool UrpStackTaaAvailable();
bool UrpOverlayUiAvailable();
// optiscaler.cpp
void LoadOptions();
void ApplyGameDefaults(); // DllMain: per-exe defaults (kGames in optiscaler.cpp)
