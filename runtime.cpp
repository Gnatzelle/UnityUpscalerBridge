// runtime.cpp: IL2CPP and Mono name resolution, hooking (MinHook; Mono via its JIT callback).
#include "bridge.h"
#include <vector>

RuntimeApi il2cpp;
GameApi g_game;

void* FindClass(const char* ns, const char* name)
{
    void* domain = il2cpp.domainGet();
    if (!domain)
        return nullptr;
    size_t count = 0;
    void** assemblies = il2cpp.domainGetAssemblies(domain, &count);
    for (size_t i = 0; i < count; i++)
        if (void* klass = il2cpp.classFromName(il2cpp.assemblyGetImage(assemblies[i]), ns, name))
            return klass;
    return nullptr;
}

// The engine's version, from UnityPlayer.dll's file version (2021.3.14.x); games before Unity 2017.2 have no
// UnityPlayer.dll, their exe carries it. Engine bindings change their parameters between versions.
bool UnityVersion(int& year, int& minor, int& patch)
{
    static int cached[3] = { -1, 0, 0 };
    if (cached[0] < 0)
    {
        cached[0] = 0;
        wchar_t path[MAX_PATH];
        HMODULE player = GetModuleHandleW(L"UnityPlayer.dll");
        DWORD handle = 0,
              size = GetModuleFileNameW(player, path, MAX_PATH) ? GetFileVersionInfoSizeW(path, &handle) : 0;
        std::vector<BYTE> info(size);
        VS_FIXEDFILEINFO* fixed = nullptr;
        UINT len = 0;
        if (size && GetFileVersionInfoW(path, 0, size, info.data()) &&
            VerQueryValueW(info.data(), L"\\", reinterpret_cast<void**>(&fixed), &len) && fixed && len >= sizeof *fixed)
            cached[0] = HIWORD(fixed->dwFileVersionMS), cached[1] = LOWORD(fixed->dwFileVersionMS),
            cached[2] = HIWORD(fixed->dwFileVersionLS);
    }
    year = cached[0], minor = cached[1], patch = cached[2];
    return year != 0;
}

// il2cpp reports value-type field offsets including the boxed object header (klass + monitor).
constexpr size_t kObjectHeader = 0x10;
size_t FieldOffset(void* klass, const char* name, bool valueType, bool& ok)
{
    void* field = klass ? il2cpp.fieldFromName(klass, name) : nullptr;
    if (!field)
        return ok = false, 0;
    return il2cpp.fieldOffset(field) - (valueType ? kObjectHeader : 0);
}

bool LoadIl2cppExports(HMODULE ga)
{
#define IL2CPP(fn, name) *reinterpret_cast<FARPROC*>(&il2cpp.fn) = GetProcAddress(ga, name)
    IL2CPP(threadAttach, "il2cpp_thread_attach");
    IL2CPP(threadDetach, "il2cpp_thread_detach");
    IL2CPP(domainGet, "il2cpp_domain_get");
    IL2CPP(domainGetAssemblies, "il2cpp_domain_get_assemblies");
    IL2CPP(assemblyGetImage, "il2cpp_assembly_get_image");
    IL2CPP(classFromName, "il2cpp_class_from_name");
    IL2CPP(methodFromName, "il2cpp_class_get_method_from_name");
    IL2CPP(fieldFromName, "il2cpp_class_get_field_from_name");
    IL2CPP(fieldOffset, "il2cpp_field_get_offset");
    IL2CPP(fieldGetType, "il2cpp_field_get_type");
    IL2CPP(classFromType, "il2cpp_class_from_type");
    IL2CPP(classGetName, "il2cpp_class_get_name");
    IL2CPP(classGetNestedTypes, "il2cpp_class_get_nested_types");
    IL2CPP(classGetMethods, "il2cpp_class_get_methods");
    IL2CPP(methodGetName, "il2cpp_method_get_name");
    IL2CPP(methodGetParamCount, "il2cpp_method_get_param_count");
    IL2CPP(methodGetParam, "il2cpp_method_get_param");
    IL2CPP(methodGetReturnType, "il2cpp_method_get_return_type");
    IL2CPP(resolveIcall, "il2cpp_resolve_icall");
    IL2CPP(classValueSize, "il2cpp_class_value_size");
    IL2CPP(wbarrierSetField, "il2cpp_gc_wbarrier_set_field");
    IL2CPP(stringNew, "il2cpp_string_new");
    IL2CPP(classIsValueType, "il2cpp_class_is_valuetype");
    IL2CPP(arrayNew, "il2cpp_array_new");
    IL2CPP(objectNew, "il2cpp_object_new");
    IL2CPP(fieldGetFlags, "il2cpp_field_get_flags");
    IL2CPP(fieldStaticGetValue, "il2cpp_field_static_get_value");
    // Handles are pointers in Unity 6 (cut to 32 bits, freeing one crashed REPLACED) and 32-bit numbers before: there the
    // upper half of rax is undefined, but free reads only the lower one, so the whole register is kept for both.
    IL2CPP(gchandleNew, "il2cpp_gchandle_new");
    IL2CPP(gchandleFree, "il2cpp_gchandle_free");
    static auto classType = reinterpret_cast<const void* (*) (void*)>(GetProcAddress(ga, "il2cpp_class_get_type"));
    static auto typeObject = reinterpret_cast<void* (*) (const void*)>(GetProcAddress(ga, "il2cpp_type_get_object"));
    if (classType && typeObject)
        il2cpp.typeObject = [](void* klass) { return typeObject(classType(klass)); };
#undef IL2CPP
    return il2cpp.threadAttach && il2cpp.threadDetach && il2cpp.domainGet && il2cpp.domainGetAssemblies &&
           il2cpp.assemblyGetImage && il2cpp.classFromName && il2cpp.methodFromName && il2cpp.fieldFromName &&
           il2cpp.fieldOffset && il2cpp.fieldGetType && il2cpp.classFromType && il2cpp.classGetName &&
           il2cpp.classGetNestedTypes && il2cpp.classGetMethods && il2cpp.methodGetName && il2cpp.methodGetParamCount &&
           il2cpp.methodGetParam && il2cpp.methodGetReturnType;
}

// --- Mono backend: the il2cpp table above filled from Mono's embedding API (il2cpp's API mirrors it) ---
// Never compile from the install thread: Mono runs the class's static constructor on compile, and HDRenderPipeline's
// queries the graphics device before it exists (Cities: Skylines II crashed there).
// How it works: docs/DESIGN.md, "Mono backend".
// Mono on Win64 uses the MS x64 ABI (large structs by pointer); the trailing MethodInfo* the hooks forward is an
// extra argument Mono code ignores.
// shortcut: a managed exception thrown through one of our native frames cannot be unwound by Mono (crash); fine
// for the HDRP methods hooked here, revisit if a hooked path is seen throwing.
struct MonoMethodRef : MethodInfo
{
    void* method;
};
static void* MonoUnwrap(const MethodInfo* m) { return static_cast<const MonoMethodRef*>(m)->method; }
bool g_mono;
static struct
{
    void (*assemblyForeach)(void (*)(void*, void*), void*);
    void* (*methodFromName)(void*, const char*, int);
    void* (*classGetMethods)(void*, void**);
    const char* (*methodGetName)(void*);
    void* (*methodSignature)(void*);
    uint32_t (*sigParamCount)(void*);
    const void* (*sigParams)(void*, void**);
    const void* (*sigReturnType)(void*);
    void* (*compileMethod)(void*);
    void* (*stringNew)(void* domain, const char*);
    void* (*arrayNew)(void* domain, void* elementClass, uintptr_t length);
    void* (*objectNew)(void* domain, void* klass);
    const void* (*classGetType)(void* klass);
    void* (*typeGetObject)(void* domain, const void* type);
    uintptr_t (*gchandleNew)(void* object, int32_t pinned);
    void* (*jitCodeStart)(void*);
    const void* (*lookupInternalCall)(void* method); // optional
} mono;

// Hooks waiting for their method to be JIT-compiled, and methods compiled before their hook was queued.
struct PendingHook
{
    void* method;
    void* detour;
    void* original;
    MethodInfo* ref;
};
static struct
{
    SRWLOCK lock = SRWLOCK_INIT;
    PendingHook pending[32];
    int pendingCount;
    struct
    {
        void* method;
        void* code;
    } seen[65536]; // only while the install thread queues hooks
    unsigned seenCount;
    bool recording = true;
} g_jit;

// MinHook's trampoline must sit within 1 GB of the hooked code, which Mono's GC heap can fill (Risk of Rain 2:
// OnPreCull, MH_ERROR_MEMORY_ALLOC on some launches). How it works: docs/DESIGN.md, "Spare memory for hook
// trampolines". Under g_jit.lock. A search that finds no free granule is remembered too: JitDone runs for every method
// compiled, on the game's main thread, and walking a fragmented GC heap region by region each time stalled the game for
// minutes (ATLYSS, JIT code inside the GC heap).
struct AddressList
{
    uintptr_t at[64];
    unsigned count;
};
static AddressList g_spare, g_noSpare;
constexpr uintptr_t kSpareReach = uintptr_t { 256 } << 20; // a spare serves code this close (MinHook reaches 1 GB)
constexpr uintptr_t kGranule = 0x10000;

static uintptr_t Distance(uintptr_t a, uintptr_t b) { return a > b ? a - b : b - a; }

static void ReserveSpareNear(void* code)
{
    uintptr_t c = reinterpret_cast<uintptr_t>(code);
    for (const AddressList* list : { &g_spare, &g_noSpare })
        for (unsigned i = 0; i < list->count; i++)
            if (Distance(c, list->at[i]) < kSpareReach)
                return;
    if (g_spare.count == _countof(g_spare.at) || g_noSpare.count == _countof(g_noSpare.at))
        return;
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t found = 0;
    // The nearest free granule below the code, then above it.
    for (uintptr_t a = c; !found && a > kSpareReach && c - a < kSpareReach &&
                          VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi));)
    {
        uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), top = (base + mbi.RegionSize) & ~(kGranule - 1);
        if (mbi.State == MEM_FREE && top >= base + kGranule)
            found = top - kGranule;
        a = base - 1;
    }
    for (uintptr_t a = c; !found && a - c < kSpareReach && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi));)
    {
        uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), end = base + mbi.RegionSize;
        uintptr_t bottom = (base + kGranule - 1) & ~(kGranule - 1);
        if (mbi.State == MEM_FREE && bottom + kGranule <= end)
            found = bottom;
        a = end;
    }
    if (found && VirtualAlloc(reinterpret_cast<void*>(found), kGranule, MEM_RESERVE, PAGE_NOACCESS))
        g_spare.at[g_spare.count++] = found;
    else
        g_noSpare.at[g_noSpare.count++] = c,
        Log("Mono: no free memory within 256 MB of JIT code at %p to keep for a hook", code);
}

// The spare nearest the code back to free memory, for MinHook to take; false if none is in its reach.
static bool ReleaseSpareNear(void* code)
{
    uintptr_t c = reinterpret_cast<uintptr_t>(code);
    unsigned best = g_spare.count;
    for (unsigned i = 0; i < g_spare.count; i++)
        if (Distance(c, g_spare.at[i]) < (uintptr_t { 1 } << 30) - kGranule &&
            (best == g_spare.count || Distance(c, g_spare.at[i]) < Distance(c, g_spare.at[best])))
            best = i;
    if (best == g_spare.count)
        return false;
    VirtualFree(reinterpret_cast<void*>(g_spare.at[best]), 0, MEM_RELEASE);
    g_spare.at[best] = g_spare.at[--g_spare.count];
    return true;
}

static bool HookCompiled(PendingHook& p, void* code, const char* when)
{
    MH_STATUS s = MH_CreateHook(code, p.detour, static_cast<void**>(p.original));
    bool spare = s == MH_ERROR_MEMORY_ALLOC && ReleaseSpareNear(code);
    if (spare)
        s = MH_CreateHook(code, p.detour, static_cast<void**>(p.original));
    if (s == MH_OK)
        s = MH_EnableHook(code);
    p.ref->methodPointer = code;
    Log("hooked %s %s%s (%s)%s", mono.methodGetName(p.method), when, spare ? ", trampoline in reserved memory" : "",
        MH_StatusToString(s), s == MH_OK ? "" : ": NOT hooked");
    return s == MH_OK;
}

// Mono profiler jit_done: raised on the compiling thread after codegen, before the method first runs.
static void JitDone(void*, void* method, void* jitInfo)
{
    AcquireSRWLockExclusive(&g_jit.lock);
    ReserveSpareNear(mono.jitCodeStart(jitInfo));
    bool hooked = false;
    for (int i = 0; i < g_jit.pendingCount && !hooked; i++)
        if (g_jit.pending[i].method == method)
        {
            HookCompiled(g_jit.pending[i], mono.jitCodeStart(jitInfo), "as Mono compiled it");
            g_jit.pending[i] = g_jit.pending[--g_jit.pendingCount];
            hooked = true;
        }
    if (!hooked && g_jit.recording && g_jit.seenCount < _countof(g_jit.seen))
        g_jit.seen[g_jit.seenCount++] = { method, mono.jitCodeStart(jitInfo) };
    ReleaseSRWLockExclusive(&g_jit.lock);
}

static bool MonoQueueHook(const MethodInfo* m, void* detour, void* original)
{
    PendingHook p { MonoUnwrap(m), detour, original, const_cast<MethodInfo*>(m) };
    AcquireSRWLockExclusive(&g_jit.lock);
    bool ok = true;
    unsigned i = 0;
    while (i < g_jit.seenCount && g_jit.seen[i].method != p.method)
        i++;
    if (i < g_jit.seenCount)
        ok = HookCompiled(p, g_jit.seen[i].code, "(already compiled)");
    else if ((ok = g_jit.pendingCount < 32))
        g_jit.pending[g_jit.pendingCount++] = p;
    ReleaseSRWLockExclusive(&g_jit.lock);
    return ok;
}

void MonoHooksQueued()
{
    AcquireSRWLockExclusive(&g_jit.lock);
    g_jit.recording = false;
    if (g_jit.seenCount == _countof(g_jit.seen))
        Log("Mono JIT record overflowed: early-compiled hooks may be missed");
    Log("Mono: %d hook(s) waiting for the game to compile their method", g_jit.pendingCount);
    ReleaseSRWLockExclusive(&g_jit.lock);
}

// Per thread: the install thread is still resolving while hooks already fire on the main thread, and a lookup that
// sees another thread's reset list misses (and some lookups cache that miss).
static thread_local void* g_monoAssemblies[1024];
static thread_local size_t g_monoAssemblyCount;
static void** MonoDomainGetAssemblies(void*, size_t* count)
{
    g_monoAssemblyCount = 0;
    mono.assemblyForeach(
        [](void* assembly, void*)
        {
            if (g_monoAssemblyCount < 1024)
                g_monoAssemblies[g_monoAssemblyCount++] = assembly;
        },
        nullptr);
    *count = g_monoAssemblyCount;
    return g_monoAssemblies;
}

// An engine binding by its full name. Mono looks one up for a method object only (by its class and name), and managed
// stripping removed that with the wrapper (Hell Clock 1.2.1: IssuePluginEventAndData): so a copy of any method of the
// class, renamed. Works whenever it is asked, unlike watching Unity register them (missed when Unity started first).
static void* MonoResolveIcall(const char* name)
{
    const char* method = strstr(name, "::");
    if (!method || !mono.lookupInternalCall)
        return nullptr;
    std::string type(name, method);
    size_t dot = type.rfind('.');
    void* klass = dot != std::string::npos ? FindClass(type.substr(0, dot).c_str(), type.c_str() + dot + 1) : nullptr;
    void* iter = nullptr;
    void* any = klass ? mono.classGetMethods(klass, &iter) : nullptr;
    if (!any)
        return nullptr;
    // MonoMethod: flags (2 x 16 bits), token (32), class, signature, name, then bit fields; the same in Unity 2019-6
    constexpr size_t kName = 3;
    void* copy[8];
    memcpy(copy, any, sizeof copy);
    if (copy[1] != klass || copy[kName] != mono.methodGetName(any))
        return nullptr; // another layout
    copy[kName] = const_cast<char*>(method + 2);
    return const_cast<void*>(mono.lookupInternalCall(copy));
}

static const MethodInfo* MonoWrap(void* method)
{
    if (!method)
        return nullptr;
    auto ref = new MonoMethodRef {}; // a few thousand (enumerations), kept for the process lifetime
    ref->method = method;
    return ref;
}
static const MethodInfo* MonoMethodFromName(void* klass, const char* name, int params)
{
    return MonoWrap(mono.methodFromName(klass, name, params));
}
static const MethodInfo* MonoClassGetMethods(void* klass, void** iter)
{
    return MonoWrap(mono.classGetMethods(klass, iter));
}
static const char* MonoMethodGetName(const MethodInfo* m) { return mono.methodGetName(MonoUnwrap(m)); }
const char* InvokedMethodName(const MethodInfo* m)
{
    // Null exports: a runtime we don't load, whose runtime_invoke lookup was still answered with ours (Unity 5's
    // mono.dll: Cities Skylines, issue #5).
    if (g_mono)
        return mono.methodGetName ? mono.methodGetName(const_cast<MethodInfo*>(m)) : nullptr;
    return il2cpp.methodGetName ? il2cpp.methodGetName(m) : nullptr;
}
static uint32_t MonoMethodGetParamCount(const MethodInfo* m)
{
    return mono.sigParamCount(mono.methodSignature(MonoUnwrap(m)));
}
static const void* MonoMethodGetParam(const MethodInfo* m, uint32_t index)
{
    void* sig = mono.methodSignature(MonoUnwrap(m));
    void* iter = nullptr;
    const void* type = nullptr;
    for (uint32_t i = 0; i <= index; i++)
        type = mono.sigParams(sig, &iter);
    return type;
}
static const void* MonoMethodGetReturnType(const MethodInfo* m)
{
    return mono.sigReturnType(mono.methodSignature(MonoUnwrap(m)));
}

// Native code to call a managed method. Mono: compiled on first call, which comes from inside our hooks on the
// game's main thread, after the classes involved are initialised.
void* Code(const MethodInfo* m)
{
    if (g_mono && !m->methodPointer)
        const_cast<MethodInfo*>(m)->methodPointer = mono.compileMethod(MonoUnwrap(m));
    return m->methodPointer;
}

bool LoadMonoExports(HMODULE m)
{
#define MONO(table, fn, name) *reinterpret_cast<FARPROC*>(&table.fn) = GetProcAddress(m, name)
    MONO(il2cpp, threadAttach, "mono_thread_attach");
    MONO(il2cpp, threadDetach, "mono_thread_detach");
    MONO(il2cpp, domainGet, "mono_get_root_domain");
    MONO(il2cpp, assemblyGetImage, "mono_assembly_get_image");
    MONO(il2cpp, classFromName, "mono_class_from_name");
    MONO(il2cpp, fieldFromName, "mono_class_get_field_from_name");
    MONO(il2cpp, fieldOffset, "mono_field_get_offset"); // includes the object header for value types, as il2cpp
    MONO(il2cpp, fieldGetType, "mono_field_get_type");
    MONO(il2cpp, classFromType, "mono_class_from_mono_type");
    MONO(il2cpp, classGetName, "mono_class_get_name");
    MONO(il2cpp, classGetNestedTypes, "mono_class_get_nested_types");
    MONO(il2cpp, classValueSize, "mono_class_value_size");
    MONO(il2cpp, wbarrierSetField, "mono_gc_wbarrier_set_field");
    MONO(il2cpp, classIsValueType, "mono_class_is_valuetype"); // returns mono_bool: 0/1 in eax
    MONO(mono, stringNew, "mono_string_new");
    MONO(mono, arrayNew, "mono_array_new");
    MONO(mono, objectNew, "mono_object_new");
    MONO(mono, classGetType, "mono_class_get_type");
    MONO(mono, typeGetObject, "mono_type_get_object");
    MONO(mono, gchandleNew, "mono_gchandle_new");
    MONO(il2cpp, gchandleFree, "mono_gchandle_free");
    // Unity's Mono handles are pointers: the 32-bit pair truncates them and freeing one crashes. Prefer the _v2 pair.
    if (GetProcAddress(m, "mono_gchandle_new_v2") && GetProcAddress(m, "mono_gchandle_free_v2"))
    {
        MONO(mono, gchandleNew, "mono_gchandle_new_v2");
        MONO(il2cpp, gchandleFree, "mono_gchandle_free_v2");
    }
    MONO(mono, assemblyForeach, "mono_assembly_foreach");
    MONO(mono, methodFromName, "mono_class_get_method_from_name");
    MONO(mono, classGetMethods, "mono_class_get_methods");
    MONO(mono, methodGetName, "mono_method_get_name");
    MONO(mono, methodSignature, "mono_method_signature");
    MONO(mono, sigParamCount, "mono_signature_get_param_count");
    MONO(mono, sigParams, "mono_signature_get_params");
    MONO(mono, sigReturnType, "mono_signature_get_return_type");
    MONO(mono, compileMethod, "mono_compile_method");
    MONO(mono, jitCodeStart, "mono_jit_info_get_code_start");
    MONO(mono, lookupInternalCall, "mono_lookup_internal_call");
#undef MONO
    // Registered as soon as the runtime DLL shows up, before Unity initialises it, so every compile is seen.
    auto createProfiler = reinterpret_cast<void* (*) (void*)>(GetProcAddress(m, "mono_profiler_create"));
    auto setJitDone = reinterpret_cast<void (*)(void*, void (*)(void*, void*, void*))>(
        GetProcAddress(m, "mono_profiler_set_jit_done_callback"));
    if (!createProfiler || !setJitDone || !mono.jitCodeStart)
        return g_mono = false;
    setJitDone(createProfiler(nullptr), &JitDone);
    il2cpp.domainGetAssemblies = &MonoDomainGetAssemblies;
    il2cpp.methodFromName = &MonoMethodFromName;
    il2cpp.classGetMethods = &MonoClassGetMethods;
    il2cpp.methodGetName = &MonoMethodGetName;
    il2cpp.methodGetParamCount = &MonoMethodGetParamCount;
    il2cpp.methodGetParam = &MonoMethodGetParam;
    il2cpp.methodGetReturnType = &MonoMethodGetReturnType;
    il2cpp.resolveIcall = &MonoResolveIcall; // managed stripping can remove C# wrappers on Mono too
    if (mono.stringNew)
        il2cpp.stringNew = [](const char* text) { return mono.stringNew(il2cpp.domainGet(), text); };
    if (mono.arrayNew)
        il2cpp.arrayNew = [](void* klass, size_t n) { return mono.arrayNew(il2cpp.domainGet(), klass, n); };
    if (mono.objectNew)
        il2cpp.objectNew = [](void* klass) { return mono.objectNew(il2cpp.domainGet(), klass); };
    if (mono.classGetType && mono.typeGetObject)
        il2cpp.typeObject = [](void* klass) { return mono.typeGetObject(il2cpp.domainGet(), mono.classGetType(klass)); };
    if (mono.gchandleNew)
        il2cpp.gchandleNew = [](void* object, bool pinned) { return mono.gchandleNew(object, pinned ? 1 : 0); };
    return g_mono = il2cpp.threadAttach && il2cpp.threadDetach && il2cpp.domainGet && il2cpp.assemblyGetImage &&
                    il2cpp.classFromName && il2cpp.fieldFromName && il2cpp.fieldOffset && il2cpp.fieldGetType &&
                    il2cpp.classFromType && il2cpp.classGetName && il2cpp.classGetNestedTypes && mono.assemblyForeach &&
                    mono.methodFromName && mono.classGetMethods && mono.methodGetName && mono.methodSignature &&
                    mono.sigParamCount && mono.sigParams && mono.sigReturnType && mono.compileMethod;
}

// Caller must be attached to the il2cpp runtime (these calls can allocate and trigger a GC).
// Unity calls both capture paths need: queue a render-thread event, get a texture's D3D11 resource.
bool ResolveCommon()
{
    void* commandBuffer = FindClass("UnityEngine.Rendering", "CommandBuffer");
    void* texture = FindClass("UnityEngine", "Texture");
    if (!commandBuffer || !texture)
        return false;
    g_game.issueEvent = il2cpp.methodFromName(commandBuffer, "IssuePluginEventAndData", 3);
    g_game.nativePtr = il2cpp.methodFromName(texture, "GetNativeTexturePtr", 0);
    // IL2CPP strips C# wrappers no game code calls (LEGO Builder's Journey: GetNativeTexturePtr), but the engine
    // still registers the native bindings behind them.
    auto icall = [](const char* name) { return il2cpp.resolveIcall ? il2cpp.resolveIcall(name) : nullptr; };
    if (!g_game.issueEvent &&
        !(g_game.issueIcall = icall("UnityEngine.Rendering.CommandBuffer::IssuePluginEventAndDataInternal")) &&
        (g_game.issueIcall = icall("UnityEngine.Rendering.CommandBuffer::IssuePluginEventAndDataInternal_Injected")))
    { // Unity 6 (Blue Prince)
        bool ok = true;
        g_game.cmdPtr = FieldOffset(commandBuffer, "m_Ptr", false, ok);
        g_game.issueInjected = ok;
        if (!ok)
            g_game.issueIcall = nullptr;
    }
    if (!g_game.nativePtr && !(g_game.nativePtrIcall = icall("UnityEngine.Texture::GetNativeTexturePtr")) &&
        (g_game.nativePtrIcall = icall("UnityEngine.Texture::GetNativeTexturePtr_Injected")))
    { // Unity 6 binding
        bool ok = true;
        g_game.cachedPtr = FieldOffset(FindClass("UnityEngine", "Object"), "m_CachedPtr", false, ok);
        g_game.nativePtrInjected = ok;
        if (!ok)
            g_game.nativePtrIcall = nullptr;
    }
    bool ok = (g_game.issueEvent || g_game.issueIcall) && (g_game.nativePtr || g_game.nativePtrIcall);
    Log("plugin event: %s, native texture: %s",
        g_game.issueEvent   ? "C#"
        : g_game.issueIcall ? "engine binding"
                            : "MISSING",
        g_game.nativePtr        ? "C#"
        : g_game.nativePtrIcall ? (g_game.nativePtrInjected ? "engine binding (injected)" : "engine binding")
                                : "MISSING");
    return ok;
}

void* FieldClass(void* klass, const char* name)
{
    void* field = klass ? il2cpp.fieldFromName(klass, name) : nullptr;
    return field ? il2cpp.classFromType(il2cpp.fieldGetType(field)) : nullptr;
}

// IL2CPP folds compiled-out methods (empty body, `return false/null`) into one shared stub that many
// unrelated methods point at; hooking it would hook all of them.
bool IsStub(const MethodInfo* m)
{
    if (g_mono)
        return false; // the JIT compiles each method on its own, nothing is folded
    auto c = static_cast<const uint8_t*>(m->methodPointer);
    if (!c)
        return true; // no code to call: as good as a stub (the engine binding is tried instead)
    // ret / ret 0 / xor|mov al|eax; ret
    return c[0] == 0xC3 || c[0] == 0xC2 || (c[2] == 0xC3 && (c[0] == 0xB0 || (c[0] >= 0x30 && c[0] <= 0x33)));
}

// A detour that runs `pre` with the first four arguments, then jumps into the original: no frame of ours stays on the
// stack while the method runs. A managed exception from game code inside (Mono) then unwinds as without us; through a
// native frame Mono lands it on the wrong handler (Touhou D3D12: an exception in URP's BeginContextRendering left
// Unity's camera state pointing at a dead stack frame, which crashed later). x64; integer arguments only (xmm0-3 are
// not saved), r10/r11 (Mono's hidden arguments) kept.
bool PreHook(const MethodInfo* m, void (*pre)(void*, void*, void*, void*), void** original)
{
    static uint8_t* page;
    static size_t used;
    constexpr size_t kStub = 64;
    if (!page)
        page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!page || used + kStub > 4096)
        return false;
    uint8_t* stub = page + used;
    used += kStub;
    uint8_t* p = stub;
    auto put = [&](std::initializer_list<uint8_t> bytes)
    {
        for (uint8_t b : bytes)
            *p++ = b;
    };
    auto imm = [&](const void* v) { memcpy(p, &v, 8), p += 8; };
    put({ 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53 }); // push rcx, rdx, r8, r9, r10, r11
    put({ 0x48, 0x83, 0xEC, 0x28 });                                     // sub rsp, 28h (shadow space; rsp 16-aligned)
    put({ 0x48, 0xB8 }), imm(reinterpret_cast<void*>(pre));              // mov rax, pre
    put({ 0xFF, 0xD0 });                                                 // call rax
    put({ 0x48, 0x83, 0xC4, 0x28 });                                     // add rsp, 28h
    put({ 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59 }); // pop r11, r10, r9, r8, rdx, rcx
    put({ 0x48, 0xB8 }), imm(original);                                  // mov rax, &original
    put({ 0xFF, 0x20 });                                                 // jmp [rax]
    FlushInstructionCache(GetCurrentProcess(), stub, kStub);
    return Hook(m, stub, original);
}

bool Hook(const MethodInfo* m, void* detour, void* original)
{
    if (g_mono)
        return MonoQueueHook(m, detour, original);
    MH_STATUS s = MH_CreateHook(m->methodPointer, detour, static_cast<void**>(original));
    if (s == MH_OK)
        s = MH_EnableHook(m->methodPointer); // this target only: MH_ALL_HOOKS would revive runtime_invoke
    if (s != MH_OK)
        Log("MinHook failed on %s (%s)", il2cpp.methodGetName(m), MH_StatusToString(s));
    return s == MH_OK;
}

// IL2CPP objects start with their Il2CppClass*; Mono objects with a MonoVTable*, whose first field is the MonoClass*.
void* ObjectClass(void* object)
{
    void* first = *static_cast<void**>(object);
    return g_mono ? *static_cast<void**>(first) : first;
}

Managed FindManaged(const char* ns, const char* klass, const char* name, int params, const char* icallName)
{
    void* k = FindClass(ns, klass);
    const MethodInfo* m = k ? il2cpp.methodFromName(k, name, params) : nullptr;
    Managed found { m && !IsStub(m) ? m : nullptr, nullptr };
    if (!found.method && il2cpp.resolveIcall && icallName)
        found.icall = il2cpp.resolveIcall(icallName);
    return found;
}

size_t OptionalOffset(void* klass, const char* name, bool valueType)
{
    bool ok = true;
    size_t offset = FieldOffset(klass, name, valueType, ok);
    return ok ? offset : kNoField;
}
