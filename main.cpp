// main.cpp: install thread (runtime gate, Unity plugin-interface capture), logging, DllMain.
#include "bridge.h"
#include <share.h>

DisabledFlag g_disabled;
const char* g_disabledWhy;
int g_disabledResult;
wchar_t g_logPath[MAX_PATH];
std::atomic<IUnityInterfaces*> g_unityInterfaces;
GetProcAddressFn g_origGetProcAddress;

// Main, render, install and menu threads all log: one writer at a time, and the file opened shared (an exclusive open
// failing under another thread's lost that line).
static SRWLOCK g_logLock = SRWLOCK_INIT;
void Log(const char* fmt, ...)
{
    if (!g_opt.log)
        return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char text[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof text, fmt, a);
    va_end(a);
    AcquireSRWLockExclusive(&g_logLock);
    if (FILE* f = _wfsopen(g_logPath, L"a", _SH_DENYNO))
    {
        fprintf(f, "[%02d:%02d:%02d.%03d] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, text);
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_logLock);
    if (g_opti)
        g_opti->Log(g_optiPlugin, OptiLog_Info, text);
}

void Disable(const char* why, int result)
{
    Log("disabled (%s, result 0x%08X), game falls back to its own passes", why, result);
    g_disabledWhy = why;
    g_disabledResult = result;
    g_disabled.until = 0;
    g_disabled.off = true;
}

void Pause(const char* why, int result, unsigned ms)
{
    if (g_disabled.off && g_disabled.until == 0)
        return; // already off for good
    // HDRP's DLSSPass.BeginFrame runs again while off and creates per-camera state the bridged Render never fills
    // (hdrp.cpp): switching back on afterwards is not safe there.
    if (HdrpDlssHooked())
        return Disable(why, result);
    Log("paused for %u ms (%s, result 0x%08X), game runs its own passes meanwhile", ms, why, result);
    g_disabledWhy = why;
    g_disabledResult = result;
    g_disabled.until = GetTickCount64() + ms;
    g_disabled.off = true;
}

// Unity invokes managed code (Awake, Update, ...) through this export only after il2cpp_init has finished;
// earlier il2cpp calls from another thread race the init (il2cpp_domain_get crashed right after corlib was set).
using RuntimeInvokeFn = void* (*) (const MethodInfo*, void*, void**, void**);
static RuntimeInvokeFn g_origRuntimeInvoke;
// How runtime_invoke is watched: Unity's GetProcAddress lookup of it answered with ours (when our hook is in before
// Unity looks it up), else an inline hook on its code. The lookup needs no trampoline: MinHook needs free memory
// within 1 GB of the code it hooks, and some launches have none near Mono's module (shapez 2: MH_ERROR_MEMORY_ALLOC
// at startup).
enum : int
{
    kInvokeUnknown,
    kInvokeLookup,
    kInvokeInline
};
static std::atomic<int> g_invokeRoute { kInvokeUnknown }; // decided once; inline leaves later lookups alone
static std::atomic<bool> g_runtimeReady { false };
// First MonoBehaviour Update invoke (GetTickCount64): the player loop runs, so Unity is rendering frames and a
// scriptable render pipeline has been created, its assembly loaded (Mono loads assemblies as they are first used).
static std::atomic<ULONGLONG> g_firstUpdate;

// It stays hooked: Unity calls it on the main thread every frame (MonoBehaviour messages), the one place a plugin
// reaches the main thread without game-specific hooks (Reflex sets the player loop from there).
static void* HookedRuntimeInvoke(const MethodInfo* method, void* obj, void** params, void** exc)
{
    if (!g_runtimeReady.load(std::memory_order_relaxed))
        g_runtimeReady = true;
    else
        ReflexOnMainThread(method), BuiltinTaaOnMainThread(method);
    if (!g_firstUpdate.load(std::memory_order_relaxed))
        if (const char* n = InvokedMethodName(method); n && !strcmp(n, "Update"))
            g_firstUpdate = GetTickCount64();
    return g_origRuntimeInvoke(method, obj, params, exc);
}

// Unity hands IUnityInterfaces only to native plugins, through their UnityPluginLoad export, which it looks up
// with GetProcAddress: wrap what it gets back and keep the pointer (the same object for every plugin).
using PluginLoadFn = void(__stdcall*)(IUnityInterfaces*);
static PluginLoadFn g_pluginLoads[8];
static std::atomic<int> g_pluginLoadCount;

template <int N> static void __stdcall CapturePluginLoad(IUnityInterfaces* interfaces)
{
    if (!g_unityInterfaces.exchange(interfaces))
        Log("captured IUnityInterfaces %p from UnityPluginLoad", interfaces);
    g_pluginLoads[N](interfaces);
}
static const PluginLoadFn kCaptures[] = { &CapturePluginLoad<0>, &CapturePluginLoad<1>, &CapturePluginLoad<2>,
                                          &CapturePluginLoad<3>, &CapturePluginLoad<4>, &CapturePluginLoad<5>,
                                          &CapturePluginLoad<6>, &CapturePluginLoad<7> };

// Unity asks every native plugin it loads for UnityPluginLoad (steam_api64, EOS, Burst...). One without it gets this
// entry point instead, so Unity hands us IUnityInterfaces even when no plugin of the game exports UnityPluginLoad.
// Main thread only: a DllImport resolved on a managed worker thread goes through the same loader, which then reads
// the gfx device from thread-local storage, null off the main thread, and dereferences it (Unity 2019.4, Life is
// Strange: Before the Storm Remastered).
static DWORD g_unityMainThread;
static void __stdcall AnswerPluginLoad(IUnityInterfaces* interfaces)
{
    if (!g_unityInterfaces.exchange(interfaces))
        Log("captured IUnityInterfaces %p (Unity loading a plugin)", interfaces);
}

// kernel32's GetProcAddress is a stub jumping to kernelbase's GetProcAddressForCaller (so does kernelbase's own
// GetProcAddress): hooking GetProcAddress alone never saw Unity's lookups, which go through kernel32.
// Wine has no GetProcAddressForCaller; its kernel32 goes to kernelbase's GetProcAddress, hooked instead. That one takes
// two arguments: the third is an unused register there (x64), passed through.
using GetProcAddressForCallerFn = FARPROC(WINAPI*)(HMODULE, LPCSTR, void*);
static GetProcAddressForCallerFn g_origForCaller;
static FARPROC WINAPI OriginalGetProcAddress(HMODULE module, LPCSTR name)
{
    return g_origForCaller(module, name, _ReturnAddress());
}

static FARPROC WINAPI HookedGetProcAddress(HMODULE module, LPCSTR name, void* caller)
{
    FARPROC proc = g_origForCaller(module, name, caller);
    if (IS_INTRESOURCE(name))
        return proc;
    if (proc && (!strcmp(name, "mono_runtime_invoke") || !strcmp(name, "il2cpp_runtime_invoke")))
    {
        int route = kInvokeUnknown;
        if (g_invokeRoute.compare_exchange_strong(route, kInvokeLookup))
            g_origRuntimeInvoke = reinterpret_cast<RuntimeInvokeFn>(proc);
        else if (route == kInvokeInline)
            return proc;
        return reinterpret_cast<FARPROC>(&HookedRuntimeInvoke);
    }
    if (strcmp(name, "UnityPluginLoad") != 0)
        return proc;
    if (!proc)
        return g_unityInterfaces || GetCurrentThreadId() != g_unityMainThread
                   ? nullptr
                   : reinterpret_cast<FARPROC>(&AnswerPluginLoad);
    int n = g_pluginLoadCount++;
    if (n >= 8)
        return proc;
    g_pluginLoads[n] = reinterpret_cast<PluginLoadFn>(proc);
    return reinterpret_cast<FARPROC>(kCaptures[n]);
}

Found g_found;

// Each early return names why for the compatibility summary.
static DWORD Stop(const char* why) { return g_found.stop = why, 0; }

static DWORD Install()
{
    // First, before Unity loads its native plugins.
    MH_STATUS s = MH_Initialize();
    g_unityMainThread = FirstThread();
    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    const char* lookup = "GetProcAddressForCaller";
    void* gpa = reinterpret_cast<void*>(GetProcAddress(kernelbase, lookup));
    if (!gpa)
        gpa = reinterpret_cast<void*>(GetProcAddress(kernelbase, lookup = "GetProcAddress"));
    if (s == MH_OK && gpa &&
        (MH_CreateHook(gpa, reinterpret_cast<void*>(&HookedGetProcAddress),
                       reinterpret_cast<void**>(&g_origForCaller)) != MH_OK ||
         MH_EnableHook(gpa) != MH_OK))
        Log("cannot hook %s, Unity's plugin interfaces only from plugins loaded before us", lookup);
    else if (s == MH_OK && gpa)
        g_origGetProcAddress = &OriginalGetProcAddress; // lookups of our own that must not be answered by the hook

    // IL2CPP builds load GameAssembly.dll, Mono builds MonoBleedingEdge's runtime; the same API either way.
    HMODULE runtime = nullptr;
    for (int i = 0; i < 1200; i++, Sleep(50))
    {
        if ((runtime = GetModuleHandleW(L"GameAssembly.dll")) != nullptr)
            break;
        if ((runtime = GetModuleHandleW(L"mono-2.0-bdwgc.dll")) != nullptr)
        {
            g_mono = true;
            break;
        }
        // Unity 5, and 2017-2018 games built for the old .NET 3.5 runtime (Cities Skylines, Motorsport Manager)
        if (GetModuleHandleW(L"mono.dll"))
        {
            int year = 0, minor = 0, patch = 0;
            UnityVersion(year, minor, patch);
            return Log("old Mono runtime (mono.dll), Unity %d.%d.%d: not supported", year, minor, patch),
                   Stop("this game's Unity is too old, Unity 2019 or newer is needed");
        }
    }
    if (!runtime)
        return Log("neither GameAssembly.dll (IL2CPP) nor mono-2.0-bdwgc.dll (Mono) loaded"),
               Stop("not a Unity IL2CPP or Mono game");
    if (!(g_mono ? LoadMonoExports(runtime) : LoadIl2cppExports(runtime)))
        return Log("%s exports missing", g_mono ? "Mono" : "il2cpp"),
               Stop("the scripting runtime's exports are missing");
    int year = 0, minor = 0, patch = 0;
    if (UnityVersion(year, minor, patch))
        Log("scripting backend: %s, Unity %d.%d.%d", g_mono ? "Mono" : "IL2CPP", year, minor, patch);
    else
        Log("scripting backend: %s, Unity version unknown", g_mono ? "Mono" : "IL2CPP");
    if (g_origGetProcAddress)
        Log("Unity's lookups watched through %s", lookup);

    // Touch nothing until Unity starts invoking managed code (runtime init done), then register this thread
    // with the runtime/GC; an unattached caller aborts with "Collecting from unknown thread".
    // Unity looks it up right after loading the runtime; give that a moment before hooking the code itself.
    for (int i = 0; i < 40 && g_invokeRoute == kInvokeUnknown; i++)
        Sleep(50);
    int route = kInvokeUnknown;
    if (!g_invokeRoute.compare_exchange_strong(route, kInvokeInline))
    {
        Log("runtime_invoke: Unity's lookup answered with ours (no inline hook)");
    }
    else
    {
        const char* export_ = g_mono ? "mono_runtime_invoke" : "il2cpp_runtime_invoke";
        void* invoke = reinterpret_cast<void*>(g_origForCaller ? OriginalGetProcAddress(runtime, export_)
                                                               : GetProcAddress(runtime, export_));
        // Before and after: a game that checks its own code can die right here (Lost in Random, issue #3).
        Log("runtime_invoke: Unity's lookup not seen, hooking its code at %p", invoke);
        if (s == MH_OK)
            s = invoke ? MH_CreateHook(invoke, reinterpret_cast<void*>(&HookedRuntimeInvoke),
                                       reinterpret_cast<void**>(&g_origRuntimeInvoke))
                       : MH_ERROR_FUNCTION_NOT_FOUND;
        if (s == MH_OK)
            s = MH_EnableHook(invoke);
        if (s != MH_OK)
            return Log("cannot watch runtime_invoke (%s), not hooking", MH_StatusToString(s)),
                   Stop("hooking failed (see log)");
        Log("runtime_invoke: inline hook in");
    }
    for (int i = 0; i < 2400 && !g_runtimeReady; i++)
        Sleep(50);
    if (!g_runtimeReady)
        return Log("runtime never started invoking managed code, not hooking"),
               Stop("the game's scripts never started");
    LoadOptions(); // OptiScaler builds that never call PatchResult
    void* thread = il2cpp.threadAttach(il2cpp.domainGet());

    // No engine calls from here (e.g. SystemInfo.graphicsDeviceType): managed code can start before Unity's
    // graphics device is up (Unity 2021.2 crashed in that icall). The API is read off the first frame's textures.

    // HDRP paths hook as soon as types resolve; DLSSContext's vtable (TND path) is only filled once HDRP
    // first creates one (entering gameplay), so that keeps polling unless the game has no TND.
    // shortcut: the TND fallback swaps an il2cpp vtable slot; Mono would need a hook on Execute instead.
    bool hdrpTried = false, tndOff = g_mono;
    void** slot = nullptr;
    // Mono: Unity's first managed call can come before its core module is loaded (Nuclear Option, some launches).
    for (int i = 0; g_mono && i < 1200 &&
                    !(FindClass("UnityEngine.Rendering", "CommandBuffer") && FindClass("UnityEngine", "Texture"));
         i++)
        Sleep(50);
    if (!ResolveCommon())
    { // metadata is complete once il2cpp runs, so a miss here is final
        il2cpp.threadDetach(thread);
        return Log("Unity plugin-event / native-texture API unavailable, not hooking"),
               Stop("Unity's plugin-event / native-texture API is missing");
    }
    InstallReflex();
    for (int i = 0; i < 6000 && !(hdrpTried && (slot || tndOff)); i++, Sleep(100))
    {
        // Mono loads assemblies as they are first used: wait for a render pipeline to show up. Without one, at least
        // 30 s and until frames have run for 3 s (shapez 2 preloads shaders for over 30 s before its first frame, and
        // URP loads only then), at most 3 minutes.
        ULONGLONG update = g_firstUpdate;
        bool rendering = update && GetTickCount64() - update > 3000;
        if (!hdrpTried && (!g_mono || (i >= 300 && rendering) || i >= 1800 ||
                           FindClass("UnityEngine.Rendering.HighDefinition", "HDRenderPipeline") ||
                           FindClass("UnityEngine.Rendering.Universal", "UniversalRenderPipeline") ||
                           FindClass("Owlcat.Runtime.Visual.Waaagh", "WaaaghPipeline")))
        {
            InstallHdrpHooks(), InstallUrpHooks(), InstallPpv2Hooks(), InstallPpv1Hooks(), InstallWaaaghHooks(),
                InstallScsHooks();
            hdrpTried = true;
            InstallHudless();    // Mono: needs the pipeline assemblies loaded (URP UI pass, PPv1)
            InstallBuiltinTaa(); // after the others: only when none of their pipelines is there
            g_found.done = true;
            if (HdrpDlssHooked())
                tndOff = true, Log("TND path not needed: HDRP's DLSS pass is bridged directly");
            if (g_mono)
                MonoHooksQueued();
        }
        if (tndOff || (!g_game.execute && !ResolveTnd(tndOff)))
            continue;
        slot = FindVtableSlot(FindClass("UnityEngine.Rendering.HighDefinition.NVIDIA", "DLSSContext"));
    }
    il2cpp.threadDetach(thread);
    if (!slot)
    {
        if (!tndOff)
            Log("DLSSContext vtable slot for UpscalerContext.Execute not found, TND path off");
        return 0;
    }

    g_game.origExecute = reinterpret_cast<ExecuteFn>(g_game.execute->methodPointer);
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    *slot = reinterpret_cast<void*>(&HookedExecute); // single aligned pointer store, safe while running
    VirtualProtect(slot, sizeof(void*), old, &old);
    Log("hooked DLSSContext vtable slot at %p (UpscalerContext.Execute %p)", slot, g_game.origExecute);
    return 0;
}

static DWORD WINAPI InstallThread(void*) { return Install(); }

// Its own thread: Install keeps polling for TND's vtable long after the pipelines are found.
static DWORD WINAPI SummaryThread(void*)
{
    for (;;)
        LogCompatSummary(), Sleep(2000); // reads atomics only: no runtime calls from here
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(module);
        GetModuleFileNameW(module, g_logPath, MAX_PATH);
        ApplyGameDefaults();
        wcscpy_s(wcsrchr(g_logPath, L'.'), 8, L".log");
        // First log line comes once the options (Logging) are known: OptiPluginInit or PatchResult.
        if (HANDLE t = CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr))
            CloseHandle(t);
        if (HANDLE t = CreateThread(nullptr, 0, SummaryThread, nullptr, 0, nullptr))
            CloseHandle(t);
    }
    return TRUE;
}
