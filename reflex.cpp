// reflex.cpp: NVIDIA Reflex latency markers and sleep for Unity games (D3D11 / D3D12).
//
// Native steps go into Unity's player loop (PlayerLoopSystemInternal.updateFunction: native code, no C#), so the
// same code serves IL2CPP and Mono:
//   first step of the frame          NvAPI_D3D_Sleep, SIMULATION_START (main thread)
//   after the input update           INPUT_SAMPLE
//   start of PostLateUpdate          SIMULATION_END; RENDERSUBMIT_START (render thread, plugin event)
//   before PresentAfterDraw          RENDERSUBMIT_END, PRESENT_START (render thread)
//   after PresentAfterDraw           PRESENT_END (render thread)
// Render-thread markers are GL.IssuePluginEvent events queued in that order, so they run where the render thread
// reaches that point of the frame; the event id carries the frame number. The calls go through nvapi64.dll:
// the driver's Reflex, or OptiScaler's low-latency layer (fakenvapi, Anti-Lag 2, XeLL), which hooks it.
#include "bridge.h"
#include <tlhelp32.h>

namespace
{

// nvapi.h (R455+), NV_SET_SLEEP_MODE_PARAMS_V1 / NV_LATENCY_MARKER_PARAMS_V1
struct SleepModeParams
{
    uint32_t version;
    uint8_t lowLatencyMode, lowLatencyBoost;
    uint32_t minimumIntervalUs;
    uint8_t useMarkersToOptimize, useMinQueueTime, rsvd[30];
};
struct MarkerParams
{
    uint32_t version;
    uint64_t frameId;
    int32_t markerType;
    uint64_t rsvd0;
    uint8_t rsvd[56];
};
static_assert(sizeof(SleepModeParams) == 44 && sizeof(MarkerParams) == 88, "nvapi.h layout");
template <typename T> constexpr uint32_t NvVersion() { return static_cast<uint32_t>(sizeof(T)) | (1u << 16); }
enum Marker
{
    kSimStart = 0,
    kSimEnd = 1,
    kSubmitStart = 2,
    kSubmitEnd = 3,
    kPresentStart = 4,
    kPresentEnd = 5,
    kInputSample = 6,
    kSubmitEndPresentStart = 15 /* ours: both, one event */
};

struct
{
    int(__cdecl* setSleepMode)(IUnknown*, SleepModeParams*);
    int(__cdecl* sleep)(IUnknown*);
    int(__cdecl* marker)(IUnknown*, MarkerParams*);
} g_nv;

// The player loop API: PlayerLoop.Get/SetPlayerLoopInternal work on the flattened tree (pre-order, numSubSystems =
// every descendant), the same on IL2CPP (engine bindings) and Mono (C# externs).
struct
{
    Managed get, set, issue; // + GL.IssuePluginEvent(IntPtr, int)
    Managed frameCount;      // Time.frameCount
    void* element;           // PlayerLoopSystemInternal
    int32_t size;
    size_t type, updateDelegate, updateFunction, loopCondition, numSubSystems;
} g_loop;

std::atomic<bool> g_ready;     // install thread resolved everything
std::atomic<bool> g_installed; // our steps are in the current player loop
std::atomic<DWORD> g_mainThread;
std::atomic<uint64_t> g_frame;   // Reflex frame id, strictly increasing
std::atomic<IUnknown*> g_device; // ID3D11Device / ID3D12Device, Unity's
std::atomic<unsigned> g_steps;   // steps inserted (status)
std::atomic<ULONGLONG> g_beat;   // last frame-start step: stale while our steps are out of the loop
bool g_gaveUp;                   // main thread: install failed 10 times
bool g_indirect;                 // updateFunction points at a function pointer (else at the code)
const char* g_unavailable;       // why Reflex cannot run (string literal)
constexpr size_t kObjectHeader = 0x10;
constexpr uint64_t kFrameBits = 0xFFFFFF; // frame bits an event id carries
constexpr int kStartupFrames = 60;        // the loop is left alone until Unity has run this many frames

// Keeps the loop change out of Unity's startup (swap chain creation, first resolution switch). The V Rising failures
// there came from the steps' borrowed types (see InstallSteps); this is a margin on top, tested with that fix.
// Time.frameCount dereferences Unity's TimeManager, which does not exist while the global managers load (Nebulous,
// Mono: IsManagedCodeWorking is invoked from there and crashed in it), so it is read only once g_looping is set.
bool g_looping; // main thread: a MonoBehaviour player-loop message was invoked
bool PastStartup()
{
    return g_looping && (!g_loop.frameCount.found() || CallManaged<int>(g_loop.frameCount) >= kStartupFrames);
}

IUnknown* Device()
{
    if (IUnknown* d = g_device)
        return d;
    IUnityInterfaces* in = g_unityInterfaces;
    int renderer = UnityRenderer();
    IUnknown* d = nullptr;
    if (in && renderer == kRendererD3D11)
    {
        auto api = static_cast<ID3D11Device*(__stdcall**) ()>(
            in->getInterfaceSplit(0xAAB37EF87A87D748ull, 0xBF76967F07EFB177ull));
        d = api ? api[0]() : nullptr;
    }
    else if (in && renderer == kRendererD3D12)
    {
        auto api =
            static_cast<IUnityGraphicsD3D12v2*>(in->getInterfaceSplit(0xEC39D2F18446C745ull, 0xB1A2626641D6B11Full));
        d = api ? api->getDevice() : nullptr;
    }
    if (d)
        g_device = d, Log("Reflex: %s device %p", renderer == kRendererD3D11 ? "D3D11" : "D3D12", d);
    return d;
}

void SetMarker(int type, uint64_t frame)
{
    IUnknown* d = g_device;
    if (!d || !g_nv.marker)
        return;
    MarkerParams p {};
    p.version = NvVersion<MarkerParams>();
    p.frameId = frame;
    p.markerType = type;
    int r = g_nv.marker(d, &p);
    static std::atomic<bool> logged; // main and render thread
    if (r != 0 && !logged.exchange(true))
        Log("Reflex: NvAPI_D3D_SetLatencyMarker(%d) failed 0x%X", type, r);
}

// Applied when the option changes: low latency on with it, off without; boost and frame cap stay off (the game's
// own cap and OptiScaler's settings decide).
void ApplySleepMode(bool on)
{
    static int applied = -1; // main thread
    IUnknown* d = g_device;
    if (!d || !g_nv.setSleepMode || applied == static_cast<int>(on))
        return;
    SleepModeParams p {};
    p.version = NvVersion<SleepModeParams>();
    p.lowLatencyMode = on;
    p.useMarkersToOptimize = on;
    int r = g_nv.setSleepMode(d, &p);
    applied = on;
    Log("Reflex: low latency mode %s (NvAPI_D3D_SetSleepMode 0x%X)", on ? "on" : "off", r);
}

bool Active() { return g_opt.reflex && g_device && !g_unavailable; }

// Render thread: a frame id from the event's low bits, next to the main thread's current one.
void __stdcall OnMarkerEvent(int id)
{
    uint64_t current = g_frame, low = static_cast<uint64_t>(id) >> 4;
    uint64_t frame = (current & ~kFrameBits) | low;
    if (frame > current)
        frame -= kFrameBits + 1;
    int type = id & 15;
    if (type == kSubmitEndPresentStart)
        SetMarker(kSubmitEnd, frame), SetMarker(kPresentStart, frame);
    else
        SetMarker(type, frame);
}
void QueueMarker(int type)
{
    int id = static_cast<int>(((g_frame & kFrameBits) << 4) | static_cast<uint64_t>(type));
    CallManaged<void>(g_loop.issue, reinterpret_cast<void*>(&OnMarkerEvent), id);
}

// The steps (main thread, called by Unity's player loop). Nothing runs until the option is on and a D3D device is
// known.
void StepFrameStart()
{
    g_beat = GetTickCount64();
    HudlessFrameStart();
    bool on = g_opt.reflex && !g_unavailable && Device();
    ApplySleepMode(on);
    if (!on)
        return;
    uint64_t frame = ++g_frame;
    if (int r = g_nv.sleep ? g_nv.sleep(g_device) : 0; r != 0)
    {
        static bool logged; // main thread
        if (!logged && (logged = true))
            Log("Reflex: NvAPI_D3D_Sleep failed 0x%X", r);
    }
    SetMarker(kSimStart, frame);
}
void StepInput()
{
    if (Active())
        SetMarker(kInputSample, g_frame);
}
void StepSimulationEnd()
{
    if (!Active())
        return;
    SetMarker(kSimEnd, g_frame);
    QueueMarker(kSubmitStart);
}
void StepBeforePresent()
{
    if (Active())
        QueueMarker(kSubmitEndPresentStart);
}
void StepAfterPresent()
{
    if (Active())
        QueueMarker(kPresentEnd);
}
using StepFn = void (*)();
StepFn g_stepFns[] = { StepFrameStart, StepInput, StepSimulationEnd, StepBeforePresent, StepAfterPresent };
enum Step
{
    kStepFrameStart,
    kStepInput,
    kStepSimulationEnd,
    kStepBeforePresent,
    kStepAfterPresent
};
intptr_t StepPointer(int step)
{ // what goes into updateFunction
    return g_indirect ? reinterpret_cast<intptr_t>(&g_stepFns[step]) : reinterpret_cast<intptr_t>(g_stepFns[step]);
}

bool Executable(const void* p)
{
    MEMORY_BASIC_INFORMATION mbi;
    return p && VirtualQuery(p, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
           (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}

// Main thread. Reads the current loop, adds the steps that are missing, sets it again.
bool InstallSteps()
{
    auto array = static_cast<uint8_t*>(CallManaged<void*>(g_loop.get));
    if (!array)
        return Log("Reflex: no player loop"), false;
    size_t n = *reinterpret_cast<size_t*>(array + kArrayLength);
    uint8_t* data = array + kArrayData;
    auto at = [&](size_t i) { return data + i * static_cast<size_t>(g_loop.size); };
    auto field = [&](size_t i, size_t offset) -> intptr_t& { return *reinterpret_cast<intptr_t*>(at(i) + offset); };
    auto children = [&](size_t i) { return *reinterpret_cast<int32_t*>(at(i) + g_loop.numSubSystems); };
    auto name = [&](size_t i) -> const char*
    {
        auto type = reinterpret_cast<uint8_t*>(field(i, g_loop.type));
        void* klass = type ? il2cpp.classFromType(*reinterpret_cast<void**>(type + kObjectHeader)) : nullptr;
        return klass ? il2cpp.classGetName(klass) : "";
    };
    if (n < 2 || children(0) != static_cast<int32_t>(n - 1))
        return Log("Reflex: player loop layout not understood"), false;

    // How Unity calls a native step: once, from the first native leaf.
    static bool probed;
    if (!probed)
    {
        for (size_t i = 1; i < n && !probed; i++)
        {
            auto fn = reinterpret_cast<void*>(field(i, g_loop.updateFunction));
            if (!fn || children(i) || field(i, g_loop.updateDelegate))
                continue; // native leaves only (not UniTask's)
            if (Executable(fn))
                probed = true, g_indirect = false;
            else if (Executable(*static_cast<void**>(fn)))
                probed = true, g_indirect = true;
        }
        if (!probed)
            return Log("Reflex: no native player loop step to learn the call from"), false;
        Log("Reflex: player loop steps are %s", g_indirect ? "pointers to function pointers" : "function pointers");
    }

    auto parent = [&](size_t i) {  // closest earlier element whose subtree holds i
        for (size_t p = i; p-- > 0;)
            if (p + static_cast<size_t>(children(p)) >= i) return p;
        return size_t{0};
    };
    auto find = [&](const char* wanted)
    {
        for (size_t i = 0; i < n; i++)
            if (!strcmp(name(i), wanted))
                return i;
        return n;
    };
    struct Insert
    {
        size_t at, parent;
        int step;
    };
    Insert inserts[5];
    int count = 0;
    for (size_t i = 0; i < n; i++)
        for (int s = 0; s < 5; s++)
            if (field(i, g_loop.updateFunction) == StepPointer(s))
                return true; // ours are already in this loop
    size_t first = 1;        // the first phase (TimeUpdate since 2020.2, Initialization before)
    // Always inside the phase: a top-level leaf typed like a phase breaks code that looks phases up by type.
    inserts[count++] = { first + 1, first, kStepFrameStart };
    size_t input = find("NewInputUpdate");
    if (input == n)
        input = find("UpdateInputManager");
    if (input < n)
        inserts[count++] = { input + 1, parent(input), kStepInput };
    size_t post = find("PostLateUpdate");
    if (post == n)
        return Log("Reflex: player loop has no PostLateUpdate"), false;
    inserts[count++] = { post + 1, post, kStepSimulationEnd };
    size_t present = find("PresentAfterDraw");
    if (present < n)
    {
        inserts[count++] = { present, parent(present), kStepBeforePresent };
        inserts[count++] = { present + 1, parent(present), kStepAfterPresent };
    }
    else
    {
        inserts[count++] = { post + 1 + static_cast<size_t>(children(post)), post, kStepBeforePresent };
    }
    std::stable_sort(inserts, inserts + count, [](const Insert& a, const Insert& b) { return a.at < b.at; });

    auto grown = static_cast<uint8_t*>(il2cpp.arrayNew(g_loop.element, n + count));
    if (!grown)
        return Log("Reflex: cannot allocate the player loop"), false;
    uint8_t* out = grown + kArrayData;
    auto storeRef = [&](uint8_t* slot, intptr_t value) {  // incremental GC: references in heap objects need the barrier
        if (il2cpp.wbarrierSetField)
            il2cpp.wbarrierSetField(grown, reinterpret_cast<void**>(slot), reinterpret_cast<void*>(value));
        else *reinterpret_cast<intptr_t*>(slot) = value;
    };
    auto copy = [&](size_t i, uint8_t* to)
    {
        memcpy(to, at(i), static_cast<size_t>(g_loop.size));
        storeRef(to + g_loop.type, field(i, g_loop.type));
        storeRef(to + g_loop.updateDelegate, field(i, g_loop.updateDelegate));
        int32_t extra = 0; // our steps that land inside this element's subtree
        for (int k = 0; k < count; k++)
        {
            size_t a = inserts[k].parent;
            while (true)
            {
                if (a == i)
                    extra++;
                if (a == 0)
                    break;
                a = parent(a);
            }
        }
        *reinterpret_cast<int32_t*>(to + g_loop.numSubSystems) += extra;
    };
    size_t w = 0;
    int k = 0;
    for (size_t i = 0; i <= n; i++)
    {
        for (; k < count && inserts[k].at == i; k++, w++)
        {
            uint8_t* to = out + w * static_cast<size_t>(g_loop.size);
            memset(to, 0, static_cast<size_t>(g_loop.size));
            // The profiler names a step after its type: borrow the parent phase's. Not the neighbour's: a step typed
            // like TimeUpdate.WaitForLastPresentationAndUpdateTime / PresentAfterDraw is the suspect for Unity
            // presenting without its wait (V Rising, steps added to a running loop).
            storeRef(to + g_loop.type, field(inserts[k].parent, g_loop.type));
            *reinterpret_cast<intptr_t*>(to + g_loop.updateFunction) = StepPointer(inserts[k].step);
        }
        if (i < n)
            copy(i, out + w++ * static_cast<size_t>(g_loop.size));
    }
    CallManaged<void>(g_loop.set, static_cast<void*>(grown));
    g_steps = static_cast<unsigned>(count);
    Log("Reflex: %d steps added to the player loop (%zu systems; input %s, present %s)", count, n,
        input < n ? name(input) : "not found", present < n ? "PresentAfterDraw" : "not found (end of PostLateUpdate)");
    return true;
}

// PlayerLoop.SetPlayerLoop from the game (UniTask, Input System, ...) replaces ours: put them back right after.
using SetLoopFn = void (*)(void* loop, const MethodInfo*);
SetLoopFn g_origSetLoop;
void HookedSetPlayerLoop(void* loop, const MethodInfo* method)
{
    g_origSetLoop(loop, method);
    if (g_ready && (g_opt.reflex || g_opt.hudless) && GetCurrentThreadId() == g_mainThread && PastStartup())
        InstallSteps();
}

} // namespace

// Unity's main thread is the process's first thread.
DWORD FirstThread()
{
    DWORD pid = GetCurrentProcessId(), best = 0;
    ULONGLONG bestTime = ~0ull;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    THREADENTRY32 te { sizeof te };
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != pid)
            continue;
        if (HANDLE t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID))
        {
            FILETIME created, exited, kernel, user;
            if (GetThreadTimes(t, &created, &exited, &kernel, &user))
            {
                ULONGLONG c = (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
                if (c < bestTime)
                    bestTime = c, best = te.th32ThreadID;
            }
            CloseHandle(t);
        }
    }
    CloseHandle(snap);
    return best;
}

static void LoadNvapi()
{
    HMODULE nvapi = LoadLibraryW(L"nvapi64.dll");
    auto query =
        nvapi ? reinterpret_cast<void*(__cdecl*) (unsigned)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    auto init = query ? reinterpret_cast<int(__cdecl*)()>(query(0x0150E828)) : nullptr; // NvAPI_Initialize
    if (!init || init() != 0)
        return g_unavailable = "no nvapi64.dll (NVIDIA driver or fakenvapi)", Log("Reflex: %s", g_unavailable);
    *reinterpret_cast<void**>(&g_nv.setSleepMode) = query(0xAC1CA9E0);
    *reinterpret_cast<void**>(&g_nv.sleep) = query(0x852CD1D2);
    *reinterpret_cast<void**>(&g_nv.marker) = query(0xD9984C05);
    if (!g_nv.setSleepMode || !g_nv.sleep || !g_nv.marker)
        return g_unavailable = "nvapi64.dll has no Reflex functions", Log("Reflex: %s", g_unavailable);
}

void InstallReflex()
{
    // Told by the element type: IL2CPP strips the PlayerLoop class of a game that never calls it (LEGO, Unity 2021),
    // leaving the engine bindings (icalls) and the struct they fill.
    const char* ns =
        FindClass("UnityEngine.LowLevel", "PlayerLoopSystemInternal") || FindClass("UnityEngine.LowLevel", "PlayerLoop")
            ? "UnityEngine.LowLevel"
            : "UnityEngine.Experimental.LowLevel";
    char getName[96], setName[96];
    sprintf_s(getName, "%s.PlayerLoop::GetCurrentPlayerLoopInternal", ns);
    sprintf_s(setName, "%s.PlayerLoop::SetPlayerLoopInternal", ns);
    g_loop.get = FindManaged(ns, "PlayerLoop", "GetCurrentPlayerLoopInternal", 0, getName);
    g_loop.set = FindManaged(ns, "PlayerLoop", "SetPlayerLoopInternal", 1, setName);
    g_loop.issue = FindManaged("UnityEngine", "GL", "IssuePluginEvent", 2, "UnityEngine.GL::GLIssuePluginEvent");
    g_loop.frameCount = FindManaged("UnityEngine", "Time", "get_frameCount", 0, "UnityEngine.Time::get_frameCount");
    g_loop.element = FindClass(ns, "PlayerLoopSystemInternal");
    uint32_t align = 0;
    g_loop.size = g_loop.element && il2cpp.classValueSize ? il2cpp.classValueSize(g_loop.element, &align) : 0;
    bool ok = g_loop.get.found() && g_loop.set.found() && g_loop.issue.found() && g_loop.size > 0 && il2cpp.arrayNew;
    g_loop.type = FieldOffset(g_loop.element, "type", true, ok);
    g_loop.updateDelegate = FieldOffset(g_loop.element, "updateDelegate", true, ok);
    g_loop.updateFunction = FieldOffset(g_loop.element, "updateFunction", true, ok);
    g_loop.loopCondition = FieldOffset(g_loop.element, "loopConditionFunction", true, ok);
    g_loop.numSubSystems = FieldOffset(g_loop.element, "numSubSystems", true, ok);
    if (!ok)
        return g_unavailable = "Unity's player loop API is missing",
               Log("frame loop: %s (no Reflex, no Hudless): %s%s%s%s%s", g_unavailable,
                   g_loop.get.found() ? "" : "GetCurrentPlayerLoopInternal ",
                   g_loop.set.found() ? "" : "SetPlayerLoopInternal ",
                   g_loop.issue.found() ? "" : "GL.IssuePluginEvent ", g_loop.size ? "" : "PlayerLoopSystemInternal ",
                   il2cpp.arrayNew ? "" : "array_new ");
    void* playerLoop =
        FindClass(ns, "PlayerLoop"); // stripped when the game never calls it: its SetPlayerLoop is then unused
    const MethodInfo* setLoop = playerLoop ? il2cpp.methodFromName(playerLoop, "SetPlayerLoop", 1) : nullptr;
    bool watched =
        setLoop && !IsStub(setLoop) && Hook(setLoop, reinterpret_cast<void*>(&HookedSetPlayerLoop), &g_origSetLoop);
    g_mainThread = FirstThread();
    LoadNvapi();
    g_ready = true;
    Log("frame loop: player loop %s, main thread %lu%s; Reflex %s", ns, g_mainThread.load(),
        watched ? ", game's SetPlayerLoop watched" : "", g_unavailable ? "unavailable" : "available (option Reflex)");
}

bool FrameLoopReady() { return g_steps != 0; }

void QueueRenderEvent(void(__stdcall* callback)(int), int id)
{
    if (g_loop.issue.found())
        CallManaged<void>(g_loop.issue, reinterpret_cast<void*>(callback), id);
}

// Only once an option needs it: changing the player loop is the riskiest thing the bridge does, so games where
// neither Reflex nor the Hudless is on never see it.
void ReflexOnMainThread(const MethodInfo* invoked)
{
    if (!g_ready || g_gaveUp || !(g_opt.reflex || g_opt.hudless) || GetCurrentThreadId() != g_mainThread)
        return;
    ULONGLONG now = GetTickCount64();
    // Installed, and the frame-start step still runs: nothing to do. Stale for 3 s: the game replaced the loop
    // in a way the SetPlayerLoop hook missed (an inlined call), so put the steps back.
    if (g_installed && now - g_beat < 3000)
        return;
    // Engine calls only from a player-loop message's invoke. Other invokes come from where Unity rejects them: the
    // global managers loading (no TimeManager yet: crash) and the game's log handler reporting an exception
    // (ThreadAndSerializationSafeCheck raises, Mono exits); both seen in Nebulous.
    const char* n = InvokedMethodName(invoked);
    if (!n || (strcmp(n, "Start") && strcmp(n, "Update") && strcmp(n, "LateUpdate") && strcmp(n, "FixedUpdate")))
        return;
    if (!g_looping)
        g_looping = true, Log("frame loop: player loop running (%s invoked)", n);
    if (!PastStartup())
        return;            // not an attempt: the retry below picks it up once startup is over
    static ULONGLONG next; // main thread; a failed attempt (loop not built yet) is retried every 2 s, 10 times
    static int attempts;
    if (now < next)
        return;
    next = now + 2000;
    if (g_installed)
        Log("Reflex: frame-start step stopped running, checking the player loop");
    if (InstallSteps())
        g_installed = true, g_beat = now, attempts = 0;
    else if (++attempts >= 10)
        g_gaveUp = true, Log("Reflex: gave up adding steps to the player loop (see above)");
}

const char* ReflexStatus(char* buf, size_t size)
{
    if (g_unavailable)
        snprintf(buf, size, "Reflex: unavailable (%s)", g_unavailable);
    else if (!g_ready)
        snprintf(buf, size, "Reflex: not set up yet");
    else if (g_gaveUp)
        snprintf(buf, size, "Reflex: could not change the player loop (see log)");
    else if (!g_steps && !(g_opt.reflex || g_opt.hudless))
        snprintf(buf, size, "Reflex: off");
    else if (!g_steps)
        snprintf(buf, size, "Reflex: waiting for the main thread (%lu)", g_mainThread.load());
    else if (!g_opt.reflex)
        snprintf(buf, size, "Reflex: off");
    else if (!g_device)
        snprintf(buf, size, "Reflex: on, needs D3D11 or D3D12");
    else
        snprintf(buf, size, "Reflex: on, frame %llu", static_cast<unsigned long long>(g_frame.load()));
    return buf;
}
