// ngx.cpp: NGX provider lookup and init, render sizing, per-camera features, D3D11/D3D12 evaluation, output twins.
#include "bridge.h"

IUnityGraphicsD3D12v2* g_d3d12;
static wchar_t g_ngxPath[MAX_PATH];
Frame g_frames[16];
unsigned g_frameIndex;
NgxState g_ngx;

static const char* NgxApi() { return g_vulkan ? "VULKAN" : g_d3d12 ? "D3D12" : "D3D11"; }

static FARPROC NgxExport(HMODULE m, const char* function) {
    char name[64];
    sprintf_s(name, "NVSDK_NGX_%s_%s", NgxApi(), function);
    return GetProcAddress(m, name);
}

static bool HasNgx(HMODULE m) { return m && NgxExport(m, "EvaluateFeature"); }

// NGX provider lookup, same order as OptiScaler's NVNGXProxy::InitNVNGX (no NGX SDK static lib):
// _nvngx.dll / nvngx.dll by name, then the NVIDIA driver store folder from
// HKLM ...\nvlddmkm\NGXCore\NGXPath. OptiScaler intercepts these loads and returns itself.
static HMODULE FindNgxModule() {
    const wchar_t* names[] = {L"_nvngx.dll", L"nvngx.dll"};
    for (const wchar_t* name : names)
        if (HMODULE m = LoadLibraryW(name); HasNgx(m)) return m;

    wchar_t dir[MAX_PATH];
    DWORD size = sizeof dir;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath",
                     RRF_RT_REG_SZ, nullptr, dir, &size) != ERROR_SUCCESS)
        return nullptr;
    for (const wchar_t* name : names) {
        wchar_t path[MAX_PATH];
        swprintf_s(path, L"%s\\%s", dir, name);
        if (HMODULE m = LoadLibraryW(path); HasNgx(m)) return m;
    }
    return nullptr;
}

// Capability parameters (valid after Init) carry the DLSSOptimalSettingsCallback; optional, RenderFraction has
// its own ratios without it.
static void TryOptimalSettings(HMODULE ngx) {
    auto getCaps = reinterpret_cast<NgxAllocParams>(NgxExport(ngx, "GetCapabilityParameters"));
    NVSDK_NGX_Parameter* caps = nullptr;
    void* optimal = nullptr;
    if (getCaps && NgxOk(getCaps(&caps)) && caps && NgxOk(caps->Get("DLSSOptimalSettingsCallback", &optimal)) &&
        optimal) {
        g_ngx.optimal = reinterpret_cast<NgxOptimalSettings>(optimal);
        g_ngx.caps = caps;  // publish after `optimal`
    }
}

static bool InitNgx(void* anyGameResource) {
    void* device = nullptr;
    if (g_vulkan) {
        // the device and loader come from Unity (VulkanNgxDevice), see below
    } else if (g_d3d12) {
        device = g_d3d12->getDevice();  // not AddRef'd
    } else {
        ID3D11Resource* resource = nullptr;  // IUnknown is safe to call on any API's resource
        if (FAILED(static_cast<IUnknown*>(anyGameResource)->QueryInterface(IID_PPV_ARGS(&resource))))
            return Disable("game textures are not D3D11", 0), false;
        ID3D11Device* d3d11 = nullptr;
        resource->GetDevice(&d3d11);
        resource->Release();
        d3d11->GetImmediateContext(&g_ngx.context);  // keeps the device alive
        d3d11->Release();
        device = d3d11;
    }
    HMODULE ngx = FindNgxModule();
    if (!ngx) return Disable("no NGX provider: neither OptiScaler nor the NVIDIA driver's _nvngx.dll", 0), false;
    GetModuleFileNameW(ngx, g_ngxPath, MAX_PATH);
    Log("NGX provider: %ls (%s)", g_ngxPath, NgxApi());
    auto init = reinterpret_cast<NgxInit>(NgxExport(ngx, "Init"));
    auto alloc = reinterpret_cast<NgxAllocParams>(NgxExport(ngx, "AllocateParameters"));
    g_ngx.create = reinterpret_cast<NgxCreate>(NgxExport(ngx, "CreateFeature"));
    g_ngx.evaluate = reinterpret_cast<NgxEvaluate>(NgxExport(ngx, "EvaluateFeature"));
    g_ngx.release = reinterpret_cast<NgxRelease>(NgxExport(ngx, "ReleaseFeature"));
    if (!init || !alloc || !g_ngx.create || !g_ngx.evaluate || !g_ngx.release)
        return Disable("NGX exports missing", 0), false;

    wchar_t dataPath[MAX_PATH], exeDir[MAX_PATH];
    GetTempPathW(MAX_PATH, dataPath);
    GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    *wcsrchr(exeDir, L'\\') = 0;
    const wchar_t* searchPaths[] = {exeDir};  // the game ships nvngx_dlss.dll next to the exe
    NVSDK_NGX_FeatureCommonInfo featureInfo{searchPaths, 1};
    int r;
    if (g_vulkan) {  // NVSDK_NGX_VULKAN_Init(id, path, instance, physical device, device, gipa, gdpa, info, version)
        using NgxVkInit = int(__cdecl*)(unsigned long long, const wchar_t*, void*, void*, void*, void*, void*, const void*, int);
        void *instance, *physicalDevice, *vkDevice, *gipa, *gdpa;
        VulkanNgxDevice(&instance, &physicalDevice, &vkDevice, &gipa, &gdpa);
        r = reinterpret_cast<NgxVkInit>(init)(kNgxEvent, dataPath, instance, physicalDevice, vkDevice, gipa, gdpa, &featureInfo, 0x14);
    } else {
        r = init(kNgxEvent /* "HF2D" */, dataPath, device, &featureInfo, 0x14 /* NVSDK_NGX_Version_API */);
    }
    if (!NgxOk(r)) return Disable("NGX Init failed", r), false;
    r = alloc(&g_ngx.params);
    if (!NgxOk(r) || !g_ngx.params) return Disable("NGX AllocateParameters failed", r), false;

    TryOptimalSettings(ngx);
    Log("NGX initialised via module %p, optimal-settings query %s", ngx, g_ngx.caps ? "available" : "missing");
    return true;
}

// Render-size fraction for a Unity DLSSQuality at this output size. Once our NGX is initialised, its
// optimal-settings query answers (NVIDIA's DLSS, or OptiScaler with its ratio overrides); before that we answer
// from DLSS's standard ratios ourselves, as OptiScaler does, so nothing depends on which provider is present.
float RenderFraction(uint32_t outW, uint32_t outH, uint32_t quality) {
    static const float kRatio[] = {2.0f, 1.724f, 1.5f, 3.0f, 1.0f};  // MaxPerf, Balanced, MaxQuality, UltraPerf, DLAA
    float fraction = 1.0f / kRatio[quality < 5 ? quality : 2];
    NVSDK_NGX_Parameter* p = g_ngx.caps;
    if (!p || !outW || !outH) return fraction;
    p->Set("Width", outW);
    p->Set("Height", outH);
    p->Set("PerfQualityValue", NgxQuality(quality));
    p->Set("RTXValue", 0);
    unsigned w = 0, h = 0;
    if (NgxOk(g_ngx.optimal(p)) && NgxOk(p->Get("OutWidth", &w)) && NgxOk(p->Get("OutHeight", &h)) && w && h) {
        float fw = static_cast<float>(w) / static_cast<float>(outW), fh = static_cast<float>(h) / static_cast<float>(outH);
        fraction = fw < fh ? fw : fh;
    }
    return fraction;
}

// D3D12: our command lists, each reusable once Unity's frame fence passes the value ExecuteCommandList
// returned for it. Nothing here waits: a fence value from the frame being recorded is only signalled after
// the render thread (us) moves on.
// shortcut: 64 lists, created on demand; URP 14-16 upscaling takes two per camera per frame (copy + NGX), with
// two or three frames in flight.
constexpr int kD3D12Lists = 64;
static struct {
    ID3D12CommandAllocator* alloc[kD3D12Lists];
    ID3D12GraphicsCommandList* list[kD3D12Lists];
    UINT64 done[kD3D12Lists];
    int count;
    UINT64 lastSubmit;
    struct {
        NVSDK_NGX_Handle* handle;
        UINT64 done;
    } retired[4];  // replaced features, released once the GPU is past their last use
} g_d12;

// GPU progress marks: D3D12's frame fence, or Vulkan's frame numbers from Unity's recording state.
static UINT64 GpuCompleted() { return g_vulkan ? VulkanCompleted() : g_d3d12->getFrameFence()->GetCompletedValue(); }
static UINT64 GpuSubmitted() { return g_vulkan ? VulkanSubmitted() : g_d12.lastSubmit; }

static void ReleaseRetired(bool all) {
    UINT64 completed = GpuCompleted();
    for (auto& r : g_d12.retired)
        if (r.handle && (all || r.done <= completed)) g_ngx.release(r.handle), r.handle = nullptr;
}

static void RetireFeature(NVSDK_NGX_Handle* handle) {
    if (!g_d3d12 && !g_vulkan) return void(g_ngx.release(handle));  // D3D11 tracks GPU use itself
    ReleaseRetired(false);
    for (auto& r : g_d12.retired)
        if (!r.handle) return void(r = {handle, GpuSubmitted()});
    // shortcut: 4 feature changes within the GPU's frame latency is not expected; drop the oldest unsafely.
    ReleaseRetired(true);
    g_d12.retired[0] = {handle, GpuSubmitted()};
}

static int AcquireList() {
    UINT64 completed = g_d3d12->getFrameFence()->GetCompletedValue();
    for (int i = 0; i < g_d12.count; i++)
        if (g_d12.done[i] <= completed) return i;
    int i = g_d12.count;
    if (i == kD3D12Lists) return -1;
    ID3D12Device* device = g_d3d12->getDevice();
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_d12.alloc[i]))))
        return -1;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_d12.alloc[i], nullptr,
                                         IID_PPV_ARGS(&g_d12.list[i])))) {
        g_d12.alloc[i]->Release();
        return -1;
    }
    g_d12.list[i]->Close();  // created open; every use starts with Reset
    g_d12.count++;
    return i;
}

static void SetResource(NVSDK_NGX_Parameter* p, const char* name, void* resource) {
    if (g_vulkan) p->Set(name, resource);  // NVSDK_NGX_Resource_VK*
    else if (g_d3d12) p->Set(name, static_cast<ID3D12Resource*>(resource));
    else p->Set(name, static_cast<ID3D11Resource*>(resource));
}

// This camera's feature, (re)created when its sizes/quality/flags change; a new camera takes a free slot or the
// least recently used one.
static Feature* EnsureFeature(const void* key, const DLSSInit& in, void* target) {
    Feature* slot = nullptr;
    for (auto& ft : g_ngx.features)
        if (ft.handle && ft.key == key) slot = &ft;
    // A camera silent for seconds has been through a scene load: Mono can give a new Camera the old one's address,
    // and reusing its feature with the new scene's textures lost the GPU device under real DLSS (R.E.P.O., RTX 5060).
    // Short gaps (feature creation itself stalls ~0.5-1 s) keep the feature and only reset its history.
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    bool stale = slot && slot->evaluations && now.QuadPart - slot->lastQpc.QuadPart > 5 * freq.QuadPart;
    const DLSSInit* c = slot && !stale ? &slot->init : nullptr;
    if (c && c->inW == in.inW && c->inH == in.inH && c->outW == in.outW && c->outH == in.outH &&
        c->quality == in.quality && c->flags == in.flags)
        return slot->lastUse = ++g_ngx.useClock, slot;
    if (!slot) {
        slot = &g_ngx.features[0];
        for (auto& ft : g_ngx.features) {
            if (!ft.handle) {
                slot = &ft;
                break;
            }
            if (ft.lastUse < slot->lastUse) slot = &ft;
        }
    }
    if (slot->handle) RetireFeature(slot->handle), slot->handle = nullptr;

    int flags = NgxFeatureFlags(in.flags);
    int quality = NgxQuality(in.quality);

    NVSDK_NGX_Parameter* p = g_ngx.params;
    p->Set("Width", in.inW);
    p->Set("Height", in.inH);
    p->Set("OutWidth", in.outW);
    p->Set("OutHeight", in.outH);
    p->Set("PerfQualityValue", quality);
    p->Set("DLSS.Feature.Create.Flags", flags);
    p->Set("CreationNodeMask", 1u);
    p->Set("VisibilityNodeMask", 1u);
    int r = g_ngx.create(target, 1 /* NVSDK_NGX_Feature_SuperSampling */, p, &slot->handle);
    // A failed creation can pass (the upscaler picked in OptiScaler's menu cannot start, a second context of it while
    // the old one is still alive): the game's own passes for 2 s, then again; three in a row turn the bridge off.
    static int failures;  // render thread, consecutive
    if (!NgxOk(r) || !slot->handle) {
        slot->handle = nullptr;
        if (++failures >= 3) return Disable("NGX CreateFeature failed 3 times in a row", r), nullptr;
        return Pause("NGX CreateFeature failed", r, 2000), nullptr;
    }
    failures = 0;
    slot->key = key;
    slot->init = in;
    slot->evaluations = 0;
    slot->lastUse = ++g_ngx.useClock;
    Log("feature created (camera %p%s): %ux%u -> %ux%u, quality %d, flags 0x%X", key, stale ? ", back after a pause" : "",
        in.inW, in.inH, in.outW, in.outH, quality, flags);
    return slot;
}

// Camera.nearClipPlane / farClipPlane / fieldOfView, by method or (stripped IL2CPP) icall. Main thread.
void SetCamera(Frame& f, void* camera) {
    static const Managed getters[3] = {
        FindManaged("UnityEngine", "Camera", "get_nearClipPlane", 0, "UnityEngine.Camera::get_nearClipPlane"),
        FindManaged("UnityEngine", "Camera", "get_farClipPlane", 0, "UnityEngine.Camera::get_farClipPlane"),
        FindManaged("UnityEngine", "Camera", "get_fieldOfView", 0, "UnityEngine.Camera::get_fieldOfView")};
    float v[3] = {};
    for (int i = 0; camera && i < 3; ++i) v[i] = CallManaged<float>(getters[i], camera);
    f.nearPlane = v[0], f.farPlane = v[1], f.fovY = v[2] * 0.0174532925f;
}

// Camera.useJitteredProjectionMatrixForTransparentRendering = true, by method or (stripped IL2CPP) icall. Main thread.
void JitterTransparents(void* camera) {
    static const Managed setter = [] {
        Managed m = FindManaged("UnityEngine", "Camera", "set_useJitteredProjectionMatrixForTransparentRendering", 1,
                                "UnityEngine.Camera::set_useJitteredProjectionMatrixForTransparentRendering");
        Log("jittered transparents: %s", m.found() ? "available" : "unavailable (Camera setter not found)");
        return m;
    }();
    if (camera) CallManaged<void>(setter, camera, true);
}

static bool Evaluate(const Frame& f, Feature& feature, void* target, void* output) {
    NVSDK_NGX_Parameter* p = g_ngx.params;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    float gapMs = feature.evaluations ? static_cast<float>(now.QuadPart - feature.lastQpc.QuadPart) * 1000.0f / static_cast<float>(freq.QuadPart)
                                      : 0.0f;
    // A camera back after a pause (menus, cutscenes, switched off) starts from fresh history: games' own reset flags
    // often miss these, and stale history ghosts.
    int reset = f.exec.reset || gapMs > 500.0f ? 1 : 0;
    // XeSS rejects jitter beyond half a pixel; Halton offsets stay inside it, so only a wrong reading gets clamped.
    float jitterX = std::clamp(f.exec.jitterX, -0.5f, 0.5f), jitterY = std::clamp(f.exec.jitterY, -0.5f, 0.5f);
    // OptiScaler's FSR backends take these over their ini values (UseFsrInputValues), in FFX's convention: with
    // inverted depth "near" is the far plane. Unity's real planes matter for distant cameras (Timberborn: all depth
    // below 0.001), where the ini defaults leave FSR's depth almost flat.
    // shortcut: a frame without a camera (TND) keeps the previous camera's values, fine while one path feeds a game.
    if (f.farPlane > 0.0f && f.nearPlane > 0.0f) {
        FsrPlanes planes = FsrCameraPlanes(f.nearPlane, f.farPlane, (f.init.flags & 0x8) != 0);
        p->Set("FSR.cameraNear", planes.cameraNear);
        p->Set("FSR.cameraFar", planes.cameraFar);
        p->Set("FSR.cameraFovAngleVertical", f.fovY);
    }
    SetResource(p, "Color", f.color);
    SetResource(p, "Output", output);
    SetResource(p, "Depth", f.depth);
    SetResource(p, "MotionVectors", f.mv);
    SetResource(p, "ExposureTexture", f.exposure);
    // Bias mask: DLSS's own input; also FSR's reactive mask (OptiScaler's D3D menus only count FSR.reactive as one).
    SetResource(p, "DLSS.Input.Bias.Current.Color.Mask", f.mask);
    SetResource(p, "FSR.reactive", f.mask);
    // OptiScaler's frame generation reads it at the next present, after our copy later in this frame (hudless.cpp).
    if (!g_vulkan) {
        bool flipped = false;
        SetResource(p, "Opti.Hudless", g_opt.hudless ? HudlessForEvaluate(&flipped) : nullptr);
        p->Set("Opti.Hudless.Flip", flipped ? 1u : 0u);  // 1: upside down (built-in HDR camera target), flip on read
        // D3D12_RESOURCE_STATES the texture is left in (hudless.cpp keeps it in COPY_SOURCE); D3D11 has none
        p->Set("Opti.Hudless.State", g_d3d12 ? static_cast<unsigned>(D3D12_RESOURCE_STATE_COPY_SOURCE) : 0u);
    }
    p->Set("Jitter.Offset.X", jitterX);
    p->Set("Jitter.Offset.Y", jitterY);
    if (gapMs > 0.0f) p->Set("FrameTimeDeltaInMsec", std::clamp(gapMs, 1.0f, 100.0f));  // FSR 3 / frame generation
    p->Set("MV.Scale.X", f.exec.mvScaleX);
    p->Set("MV.Scale.Y", f.exec.mvScaleY);
    p->Set("Sharpness", f.exec.sharpness);
    p->Set("Reset", reset);
    p->Set("DLSS.Pre.Exposure", f.exec.preExposure);
    p->Set("DLSS.Exposure.Scale", 1.0f);
    // HDRP renders into the top-left subrect of larger RTHandle textures.
    p->Set("DLSS.Input.Color.Subrect.Base.X", f.exec.subX);
    p->Set("DLSS.Input.Color.Subrect.Base.Y", f.exec.subY);
    p->Set("DLSS.Render.Subrect.Dimensions.Width", f.exec.subW);
    p->Set("DLSS.Render.Subrect.Dimensions.Height", f.exec.subH);

    int r = g_ngx.evaluate(target, feature.handle, p, nullptr);
    if (!NgxOk(r)) return Disable("NGX EvaluateFeature failed", r), false;
    // First frames of a feature are transitional (HDRP's jitter starts at ~0); ~2 s later shows steady state.
    feature.source = f.source;
    feature.last = f.exec;
    feature.mask = f.mask != nullptr;
    feature.lastTick = GetTickCount64();
    feature.lastQpc = now;
    // Jitter health: the same offset 120 evaluations running means the game's jitter is off or misread.
    bool frozen = feature.evaluations && jitterX == feature.lastJitterX && jitterY == feature.lastJitterY;
    feature.frozenJitter = frozen ? feature.frozenJitter + 1 : 0;
    feature.lastJitterX = jitterX, feature.lastJitterY = jitterY;
    if (feature.frozenJitter == 120)
        Log("camera %p (%s): jitter stuck at %.3f,%.3f for 120 frames: the upscaler gets no sub-pixel detail from it",
            feature.key, f.source, jitterX, jitterY);
    if (reset && !f.exec.reset && feature.evaluations)
        Log("camera %p: history reset after a %.0f ms gap", feature.key, gapMs);
    unsigned n = feature.evaluations++;
    if (n < 2 || n == 120 || n == 121)
        Log("evaluate ok (camera %p #%u): render %ux%u, jitter %.3f,%.3f, mv scale %.0f,%.0f, preExposure %.3f, reset %d, near %.3f far %.1f fov %.1f",
            feature.key, n,
            f.exec.subW, f.exec.subH, f.exec.jitterX, f.exec.jitterY, f.exec.mvScaleX, f.exec.mvScaleY,
            f.exec.preExposure, reset, f.nearPlane, f.farPlane, f.fovY * 57.2957795f);
    return true;
}

// Hands our list to Unity with the states NGX needs; Unity barriers from its tracked states and
// records these as the states afterwards.
static void SubmitD3D12(int slot, const Frame& f, bool copiedIntoOutput) {
    constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    UnityD3D12ResourceState states[6];
    int n = 0;
    for (void* input : {f.color, f.depth, f.mv, f.exposure, f.mask})  // ours (mvfix.cpp) are in kRead already
        if (input && !IsRebuiltInput(input)) states[n++] = {static_cast<ID3D12Resource*>(input), kRead, kRead};
    constexpr auto kOut = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const auto out = copiedIntoOutput ? D3D12_RESOURCE_STATE_COPY_DEST : kOut;
    states[n++] = {static_cast<ID3D12Resource*>(f.output), out, out};
    g_d12.done[slot] = g_d12.lastSubmit = g_d3d12->executeCommandList(g_d12.list[slot], n, states);
}

// A plugin Unity loaded before us (NVUnityPlugin.dll loads before OptiScaler) already received IUnityInterfaces:
// a typical UnityPluginLoad stores its argument first thing, `mov [rip+disp32], rcx`, before calling anything.
// Follow the export's jmp thunks, find that store and read the global, accepted only if the object's four entries
// point into UnityPlayer.dll. Plugins that store something else (PEAK's MemoryWrapper keeps the memory-manager
// interface it fetched, whose entries also point into UnityPlayer) are rejected: their first store follows a call.
static IUnityInterfaces* StoredInterfaces(const uint8_t* code, const uint8_t* unity, size_t unitySize) {
    auto inUnity = [=](const void* p) { return p >= unity && p < unity + unitySize; };
    __try {
        for (int hops = 0; code && code[0] == 0xE9 && hops < 3; hops++) code += 5 + *reinterpret_cast<const int32_t*>(code + 1);
        for (int i = 0; code && i < 48; i++) {
            if (code[i] == 0xE8 || code[i] == 0xFF || code[i] == 0xC3) return nullptr;  // call / jmp / ret first
            if (code[i] != 0x48 || code[i + 1] != 0x89 || code[i + 2] != 0x0D) continue;  // mov [rip+disp32], rcx
            auto ui = *reinterpret_cast<IUnityInterfaces* const*>(code + i + 7 + *reinterpret_cast<const int32_t*>(code + i + 3));
            if (ui && inUnity(ui->getInterface) && inUnity(ui->registerInterface) && inUnity(ui->getInterfaceSplit) &&
                inUnity(ui->registerInterfaceSplit))
                return ui;
            return nullptr;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

static IUnityInterfaces* InterfacesFromLoadedPlugin() {
    HMODULE unity = GetModuleHandleW(L"UnityPlayer.dll");
    MODULEINFO info{};
    HMODULE modules[1024];
    DWORD bytes = 0;
    if (!unity || !GetModuleInformation(GetCurrentProcess(), unity, &info, sizeof info) ||
        !EnumProcessModules(GetCurrentProcess(), modules, sizeof modules, &bytes))
        return nullptr;
    auto getProc = g_origGetProcAddress ? g_origGetProcAddress : &GetProcAddress;  // our hook would hand out a wrapper
    for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; i++) {
        auto code = reinterpret_cast<const uint8_t*>(getProc(modules[i], "UnityPluginLoad"));
        if (IUnityInterfaces* ui = StoredInterfaces(code, static_cast<const uint8_t*>(info.lpBaseOfDll), info.SizeOfImage)) {
            wchar_t name[MAX_PATH];
            GetModuleFileNameW(modules[i], name, MAX_PATH);
            Log("IUnityInterfaces %p read from %ls (it loaded before us)", ui, name);
            return ui;
        }
    }
    return nullptr;
}

// Which backend: a native texture answers QueryInterface for its own API only. Render thread, first event.
// With graphics jobs Unity records D3D12 command lists on worker threads and submits them later, so a list handed to
// ExecuteCommandList from the plugin event can land out of order with the pass it replaces (PEAK flickered).
// IUnityGraphicsD3D12v6/v7's ConfigureEvent makes Unity sync its workers and submit what it recorded before our event.
struct UnityD3D12EventConfig {
    int graphicsQueueAccess;  // kUnityD3D12GraphicsQueueAccess_Allow = 1
    UINT32 flags;             // FlushCommandBuffers 2 | SyncWorkerThreads 4 | ModifiesCommandBuffersState 8
    bool ensureActiveRenderTextureIsBound;
};
// IUnityGraphicsD3D12v6/v7::CommandRecordingState: the command list Unity is recording, inside a configured event.
struct UnityD3D12RecordingState {
    ID3D12GraphicsCommandList* commandList;
};
using RecordingStateFn = bool(__stdcall*)(UnityD3D12RecordingState* state);
static RecordingStateFn g_recordingState;

static void ConfigureNgxEvent(IUnityInterfaces* interfaces) {
    using ConfigureEventFn = void(__stdcall*)(int eventId, const UnityD3D12EventConfig* config);
    auto v7 = static_cast<void* const*>(interfaces->getInterfaceSplit(0x4624B0DA41B64AACull, 0x915AABCB9BC3F0D3ull));
    auto v6 = v7 ? nullptr : static_cast<void* const*>(interfaces->getInterfaceSplit(0xA396DCE58CAC4D78ull, 0xAFDD9B281F20B840ull));
    auto configure = reinterpret_cast<ConfigureEventFn>(v7 ? v7[11] : v6 ? v6[8] : nullptr);  // ConfigureEvent
    g_recordingState = reinterpret_cast<RecordingStateFn>(v7 ? v7[12] : v6 ? v6[9] : nullptr);
    if (!configure) return Log("D3D12: no ConfigureEvent (IUnityGraphicsD3D12v6+), NGX may be out of order with graphics jobs");
    const UnityD3D12EventConfig config{1, 2 | 4 | 8, false};
    configure(kNgxEvent, &config);
    configure(kNgxEvent + 1, &config);                                           // copy events
    // The capture records into Unity's own list (CommandRecordingState), configured as Unity's plugin sample does
    // for that: no flush, no queue access. With the flush above, Unity 2021 handed out a list it had already
    // submitted: recording into it removed the device (LEGO, 887a0001); Unity 6 let it pass.
    const UnityD3D12EventConfig record{0, 1 | 4 | 8, false};  // EnsurePreviousFrameSubmission | Sync | ModifiesState
    configure(kHudlessEvent, g_recordingState ? &record : &config);              // Hudless capture
    for (int slot = 0; slot < 16; slot++) configure(kGlEvent + slot, &config);  // PPv1's GL.IssuePluginEvent ids
    Log("D3D12: NGX event configured (IUnityGraphicsD3D12v%d: flush recorded work, sync worker threads)", v7 ? 7 : 6);
}

// Which renderer Unity runs (IUnityGraphics::GetRenderer, thread safe), or -1 without its interfaces.
int UnityRenderer() {
    IUnityInterfaces* interfaces = g_unityInterfaces;
    static std::atomic<ULONGLONG> nextScan;  // the menu asks every frame; under Wine the interfaces never arrive
    if (ULONGLONG now = GetTickCount64(); !interfaces && now >= nextScan) {
        nextScan = now + 1000;
        g_unityInterfaces = interfaces = InterfacesFromLoadedPlugin();
    }
    using GetRendererFn = int(__stdcall*)();
    auto graphics = interfaces ? static_cast<GetRendererFn*>(interfaces->getInterfaceSplit(0x7CBA0A9CA4DDB544ull, 0x8C5AD4926EB17B11ull))
                               : nullptr;
    return graphics ? graphics[0]() : -1;
}

// Main thread: Unity's renderer from its plugin interfaces, else from SystemInfo.graphicsDeviceType (same numbering).
// Wine/Proton never routes GetProcAddress through kernelbase's GetProcAddressForCaller, so there the interfaces are
// never captured and only the C# answer is available.
int MainThreadRenderer() {
    int renderer = UnityRenderer();
    if (renderer >= 0) return renderer;
    static const Managed getter = FindManaged("UnityEngine", "SystemInfo", "get_graphicsDeviceType", 0,
                                              "UnityEngine.SystemInfo::GetGraphicsDeviceType");
    int type = getter.found() ? CallManaged<int>(getter) : -1;
    static bool logged;
    if (type >= 0 && !logged && (logged = true))
        Log("graphics API from SystemInfo.graphicsDeviceType: %d (Unity's plugin interfaces were not captured)", type);
    return type;
}

static bool DetectApi(void* anyGameResource) {
    if (g_d3d12) return true;  // already found by an earlier copy event
    // Unity's answer first: a Vulkan texture pointer is a VkImage*, not something to QueryInterface. So the plugin scan
    // runs here unconditionally, not at UnityRenderer's once-a-second pace.
    if (!g_unityInterfaces) g_unityInterfaces = InterfacesFromLoadedPlugin();
    int renderer = UnityRenderer();
    if (renderer == kRendererVulkan) {
        if (!VulkanAttach(g_unityInterfaces)) return Disable("Vulkan, but Unity has no usable IUnityGraphicsVulkan", 0), false;
        Log("graphics API: Vulkan");
        return true;
    }
    if (renderer >= 0 && renderer != kRendererD3D11 && renderer != kRendererD3D12)
        return Disable("graphics API is not D3D11, D3D12 or Vulkan", renderer), false;
    auto unknown = static_cast<IUnknown*>(anyGameResource);
    ID3D12Resource* d3d12 = nullptr;
    ID3D11Resource* d3d11 = nullptr;
    if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&d3d12)))) {
        d3d12->Release();
        IUnityInterfaces* interfaces = g_unityInterfaces;
        g_d3d12 = interfaces ? static_cast<IUnityGraphicsD3D12v2*>(interfaces->getInterfaceSplit(kD3D12v2High, kD3D12v2Low))
                             : nullptr;
        if (!g_d3d12)
            return Disable(interfaces ? "D3D12, but Unity has no IUnityGraphicsD3D12v2"
                                      : "D3D12, but no native plugin's UnityPluginLoad was seen (loaded before us?)", 0),
                   false;
        ConfigureNgxEvent(interfaces);
    } else if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&d3d11)))) {
        d3d11->Release();
    } else {
        return Disable("graphics API is neither D3D11 nor D3D12", 0), false;
    }
    Log("graphics API: %s", g_d3d12 ? "D3D12" : "D3D11");
    return true;
}

// NGX upscalers write their output from compute shaders (UAV). A plain render target (PPv2's TAA destination) gets a
// UAV-capable twin of the same size and format, copied back after the evaluation. Render thread only.
// D3D12 has its own twin (Dx12Twin below).
// One twin per size/format (several cameras of different sizes run each frame), least recently used one replaced:
// recreating a twin every frame would also hand OptiScaler freed resources at reused addresses.
struct Twin {
    ID3D11Texture2D* tex;
    D3D11_TEXTURE2D_DESC desc;
    unsigned lastUse;
};
static Twin g_twins[8];
static unsigned g_twinClock;

static ID3D11Resource* Dx11Writable(ID3D11Resource* out) {
    D3D11_TEXTURE2D_DESC d;
    if (!Dx11Desc(out, d) || (d.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) return out;
    D3D11_TEXTURE2D_DESC want = d;
    want.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    want.Usage = D3D11_USAGE_DEFAULT;
    want.CPUAccessFlags = want.MiscFlags = 0;
    Twin* slot = &g_twins[0];
    for (Twin& twin : g_twins) {
        if (twin.tex && memcmp(&twin.desc, &want, sizeof want) == 0) return twin.lastUse = ++g_twinClock, twin.tex;
        if (twin.lastUse < slot->lastUse) slot = &twin;
    }
    if (slot->tex) slot->tex->Release(), slot->tex = nullptr;
    ID3D11Device* device = nullptr;
    out->GetDevice(&device);
    HRESULT hr = device->CreateTexture2D(&want, nullptr, &slot->tex);
    device->Release();
    if (FAILED(hr)) return Log("cannot create a UAV twin of the output (format %d, 0x%08X)", d.Format, hr), nullptr;
    slot->desc = want;
    slot->lastUse = ++g_twinClock;
    Log("output has no UAV: evaluating into a %ux%u twin (format %d), copied back", d.Width, d.Height, d.Format);
    return slot->tex;
}

// D3D12: the same twin idea. Ours, created as a UAV and kept there between uses; the copy into the game's target is
// recorded in our list after NGX, with Unity putting the target into COPY_DEST first. A twin is only replaced once
// the GPU has finished the last list that used it.
struct Twin12 {
    ID3D12Resource* tex;
    D3D12_RESOURCE_DESC desc;
    unsigned lastUse;
    UINT64 lastSubmit;
};
static Twin12 g_twins12[8];

// Field by field: D3D12_RESOURCE_DESC has padding after Dimension, garbage in a GetDesc() copy, so memcmp missed
// matching twins now and then (Valheim recreated them every few seconds).
static bool SameDesc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout && a.Flags == b.Flags;
}

static Twin12* Dx12Twin(ID3D12Resource* out) {
    D3D12_RESOURCE_DESC want = out->GetDesc();
    want.Flags = (want.Flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &
                 ~(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    for (Twin12& t : g_twins12)
        if (t.tex && SameDesc(t.desc, want)) return t.lastUse = ++g_twinClock, &t;
    UINT64 completed = GpuCompleted();
    Twin12* slot = nullptr;
    for (Twin12& t : g_twins12)
        if (!t.tex || (t.lastSubmit <= completed && (!slot || (slot->tex && t.lastUse < slot->lastUse)))) {
            slot = &t;
            if (!t.tex) break;
        }
    if (!slot) return nullptr;  // all eight still in flight
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Resource* tex = nullptr;
    HRESULT hr = g_d3d12->getDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &want,
                                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                               IID_PPV_ARGS(&tex));
    if (FAILED(hr)) {  // a description that cannot be a UAV (MSAA, sRGB) fails every time: the game's own passes
        Log("cannot create a D3D12 UAV twin of the output (format %d, samples %u)", want.Format, want.SampleDesc.Count);
        return Disable("D3D12 output cannot have a UAV twin", hr), nullptr;
    }
    if (slot->tex) slot->tex->Release();
    slot->tex = tex, slot->desc = want, slot->lastUse = ++g_twinClock, slot->lastSubmit = 0;
    Log("D3D12 output has no UAV: evaluating into a %llux%u twin (format %d), copied back", want.Width, want.Height,
        want.Format);
    return slot;
}

void __stdcall OnRenderEvent(int, void* data) {
    if (g_disabled) return;
    Frame queued = *static_cast<const Frame*>(data);
    bool lost = false;
    for (void** t : {&queued.color, &queued.depth, &queued.mv, &queued.exposure, &queued.output}) {
        bool ref = RenderBuffersOf(*t) != nullptr;
        *t = ResolveTexture(*t);
        lost = lost || (ref && !*t);
    }
    // Optional: a lost mask only means evaluating without it. Not on Vulkan (it would need an image view).
    queued.mask = g_vulkan ? nullptr : ResolveTexture(queued.mask);
    static bool maskLogged;  // render thread
    if (queued.mask && !maskLogged && (maskLogged = true)) Log("%s: bias colour mask passed (reactive mask)", queued.source);
    if (lost) {  // a texture gone (or not yet created) on the render thread: skip this frame, not the bridge
        static bool logged;  // render thread
        if (!logged && (logged = true)) Log("%s: a render buffer had no texture on the render thread, frame skipped", queued.source);
        return;
    }
    static const char* described[8];  // render thread: each source's textures once, as NGX gets them
    for (const char*& d : described)
        if (d == queued.source) break;
        else if (!d) { d = queued.source, Log("%s, textures as resolved:", d), LogFrameTextures(queued); break; }
    Frame bound = queued;  // with the raster pass's attachment, bound right now (D3D11), as its output
    if (queued.boundOutput && !queued.output && queued.color) {
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        static_cast<ID3D11Resource*>(queued.color)->GetDevice(&device);
        device->GetImmediateContext(&context);
        context->OMGetRenderTargets(1, &rtv, nullptr);
        ID3D11Resource* target = nullptr;
        if (rtv) rtv->GetResource(&target), rtv->Release();
        if (target) target->Release();  // Unity's render graph keeps it alive through the pass
        bound.output = target;
        static bool logged;  // render thread
        if (D3D11_TEXTURE2D_DESC d; target && !logged && (logged = true)) {
            Dx11Desc(target, d);
            Log("bound output (render target): %p %ux%u format %d bind 0x%X", target, d.Width, d.Height, d.Format, d.BindFlags);
        }
        context->Release();
        device->Release();
    }
    const Frame& f = queued.boundOutput && !queued.output ? bound : queued;
    if (!f.color || !f.depth || !f.mv || !f.output) {
        static bool logged;  // render thread
        if (!f.optional) return Disable("a frame arrived without all its textures", 0);
        if (!logged && (logged = true))
            Log("%s frame without all its textures (color %p depth %p mv %p output %p): game's own result kept",
                f.source, f.color, f.depth, f.mv, f.output);
        return;
    }
    if (!g_ngx.params && !(DetectApi(f.color) && InitNgx(f.color))) return;
    if (g_vulkan) {  // recorded into Unity's own command buffer, Unity doing the layout transitions
        void* cmd = VulkanBegin();
        if (!cmd) return Disable("Vulkan: Unity handed out no command buffer", 0);
        ReleaseRetired(false);
        Frame vk = f;
        if (!VulkanResources(cmd, f, vk)) return Disable("Vulkan: a texture could not be accessed or viewed", 0);
        Feature* feature = EnsureFeature(f.key, f.init, cmd);
        VulkanFinish(cmd, feature && Evaluate(vk, *feature, cmd, vk.output));
        return;
    }
    if (!g_d3d12) {
        auto output = static_cast<ID3D11Resource*>(f.output);
        ID3D11Resource* target = Dx11Writable(output);
        if (!target) return Disable("NGX output is not writable", 0);
        Feature* feature = EnsureFeature(f.key, f.init, g_ngx.context);
        if (feature && Evaluate(f, *feature, g_ngx.context, target) && target != output)
            g_ngx.context->CopyResource(output, target);
        return;
    }

    auto output = static_cast<ID3D12Resource*>(f.output);
    Twin12* twin = nullptr;
    if (!(output->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && !(twin = Dx12Twin(output))) {
        static bool logged;  // render thread; all eight twins still in flight (creation failures disable)
        if (!g_disabled && !logged && (logged = true)) Log("%s: no D3D12 output twin free, frame skipped", f.source);
        return;
    }
    ID3D12Resource* target = twin ? twin->tex : output;
    ReleaseRetired(false);
    int slot = AcquireList();
    if (slot < 0) return Disable("cannot get a D3D12 command list", 0);
    ID3D12GraphicsCommandList* list = g_d12.list[slot];
    g_d12.alloc[slot]->Reset();
    list->Reset(g_d12.alloc[slot], nullptr);
    Feature* feature = EnsureFeature(f.key, f.init, list);
    bool ok = feature && Evaluate(f, *feature, list, target);
    if (ok && twin) {  // NGX leaves the twin as a UAV; copy it into the game's target (COPY_DEST, set by Unity)
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &b);
        list->CopyResource(output, target);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
    }
    list->Close();
    if (!ok) return;
    SubmitD3D12(slot, f, twin != nullptr);
    if (twin) twin->lastSubmit = g_d12.lastSubmit;
}

// 16-byte handles go by pointer (to a copy), 8-byte ones by value.
void* TextureHandleRef(const uint8_t* handle, const MethodInfo* toRenderTexture, int32_t handleSize) {
    uint8_t copy[16] = {};
    memcpy(copy, handle, static_cast<size_t>(handleSize));
    void* fn = Code(toRenderTexture);
    void* rt = handleSize > 8
                   ? reinterpret_cast<void* (*)(const void*, const MethodInfo*)>(fn)(copy, toRenderTexture)
                   : reinterpret_cast<void* (*)(uint64_t, const MethodInfo*)>(fn)(*reinterpret_cast<uint64_t*>(copy), toRenderTexture);
    return TextureRef(rt);
}

bool Dx11Desc(void* resource, D3D11_TEXTURE2D_DESC& desc) {
    desc = {};
    ID3D11Texture2D* t = nullptr;
    if (g_vulkan || UnityRenderer() == kRendererVulkan) return false;  // a VkImage*, not a COM object
    if (!resource || RenderBuffersOf(resource) || FAILED(static_cast<IUnknown*>(resource)->QueryInterface(IID_PPV_ARGS(&t))))
        return false;  // a render-buffer reference is only resolved on the render thread
    t->GetDesc(&desc);
    t->Release();
    return true;
}

void LogFrameTextures(const Frame& f) {
    for (auto [what, r] : {std::pair<const char*, void*>{"color", f.color}, {"depth", f.depth}, {"motion vectors", f.mv}, {"output", f.output}}) {
        D3D11_TEXTURE2D_DESC d;
        Dx11Desc(r, d);
        Log("  %s: %p %ux%u format %d bind 0x%X samples %u", what, r, d.Width, d.Height, d.Format, d.BindFlags, d.SampleDesc.Count);
    }
}

// ID3D11Resource* or ID3D12Resource* (Vulkan: VkImage*), depending on the API Unity runs.
void* NativeTexture(void* texture) {
    if (!texture) return nullptr;
    if (g_game.nativePtr) return reinterpret_cast<NativePtrFn>(Code(g_game.nativePtr))(texture, g_game.nativePtr);
    auto icall = reinterpret_cast<void* (*)(void*)>(g_game.nativePtrIcall);
    return icall(g_game.nativePtrInjected ? *reinterpret_cast<void**>(static_cast<uint8_t*>(texture) + g_game.cachedPtr)
                                          : texture);
}

// --- Render buffers ---
// GetNativeTexturePtr makes the main thread wait for Unity's render thread (R.E.P.O.: ~180 us a call; HF2: spikes up to
// 34 ms). A RenderTexture's render buffers (colorBuffer / depthBuffer) cost ~0.2 us to read, and Unity's plugin
// interface (TextureFromRenderBuffer) turns a render surface into the GPU resource on the render thread. So a texture
// bound for a frame goes as a tagged pointer to its render buffers, resolved in the render event: colour first, else
// depth (a depth-only texture has no colour resource), as GetNativeTexturePtr answers.
// With threaded rendering (the default) the main thread only holds Unity's client-side proxy of each surface, which
// TextureFromRenderBuffer misreads (HF2: a non-COM pointer; with -force-gfx-direct it matched). The proxy points at the
// render thread's surface at an offset Unity does not document, so it is found at run time: on the first textures,
// which also carry GetNativeTexturePtr's answer, by reading only committed memory for a pointer whose object leads (in
// one or two hops) to that exact resource, and TextureFromRenderBuffer on it giving the same answer. Until 8 textures
// agree every texture keeps that answer as a fallback; no match or any difference turns the route off for good.
// D3D11 / D3D12 only: Vulkan's AccessRenderBufferTexture changes resource state, so it cannot be probed this way.
// shortcut: 256 slots outlive the 16-frame ring (at most 6 textures each, plus copy events); grow them together.
static RenderBuffers g_rb[256];  // main thread writes, the render thread reads a frame or two later
static unsigned g_rbIndex;
static std::atomic<bool> g_rbOff, g_rbVerified;
constexpr ptrdiff_t kSurfaceUnknown = -2, kSurfaceDirect = -1;
static ptrdiff_t g_rbSurface = kSurfaceUnknown;  // render thread: proxy offset of the render-thread surface
static struct {
    bool resolved, usable;
    int renderer;
    void* renderTexture;
    const MethodInfo *color, *depth;  // RenderTexture.colorBuffer / depthBuffer getters
    size_t bufferPtr;                 // RenderBuffer.m_BufferPtr
    void* (__stdcall* fromRenderBuffer)(void* surface);  // IUnityGraphicsD3D11/D3D12 TextureFromRenderBuffer
} g_rbApi;

static bool RenderBuffersUsable() {
    if (g_rbApi.resolved) return g_rbApi.usable && !g_rbOff;
    int renderer = UnityRenderer();  // -1 until Unity's interfaces are captured (never under Wine): ask again later
    IUnityInterfaces* ui = g_unityInterfaces;
    if (renderer < 0 || !ui) return false;
    g_rbApi.resolved = true;
    g_rbApi.renderer = renderer;
    g_rbApi.renderTexture = FindClass("UnityEngine", "RenderTexture");
    void* renderBuffer = FindClass("UnityEngine", "RenderBuffer");
    auto getter = [&](const char* property, const char* method) -> const MethodInfo* {
        for (const char* name : {property, method})
            if (const MethodInfo* m = g_rbApi.renderTexture ? il2cpp.methodFromName(g_rbApi.renderTexture, name, 0) : nullptr; m && !IsStub(m))
                return m;
        return nullptr;
    };
    g_rbApi.color = getter("get_colorBuffer", "GetColorBuffer");
    g_rbApi.depth = getter("get_depthBuffer", "GetDepthBuffer");
    bool ok = renderBuffer && g_rbApi.color && g_rbApi.depth;
    g_rbApi.bufferPtr = ok ? FieldOffset(renderBuffer, "m_BufferPtr", true, ok) : 0;
    if (renderer == kRendererD3D11) {
        auto d3d11 = static_cast<void* const*>(ui->getInterfaceSplit(0xAAB37EF87A87D748ull, 0xBF76967F07EFB177ull));
        g_rbApi.fromRenderBuffer = d3d11 ? reinterpret_cast<decltype(g_rbApi.fromRenderBuffer)>(d3d11[1]) : nullptr;
    } else if (renderer == kRendererD3D12) {  // v5+ only; v7 has three more entries before it
        auto v7 = static_cast<void* const*>(ui->getInterfaceSplit(0x4624B0DA41B64AACull, 0x915AABCB9BC3F0D3ull));
        auto v6 = static_cast<void* const*>(ui->getInterfaceSplit(0xA396DCE58CAC4D78ull, 0xAFDD9B281F20B840ull));
        auto v5 = static_cast<void* const*>(ui->getInterfaceSplit(0xF5C8D8A37D37BC42ull, 0xB02DFE93B5064A27ull));
        void* fn = v7 ? v7[9] : v6 ? v6[6] : v5 ? v5[6] : nullptr;
        g_rbApi.fromRenderBuffer = reinterpret_cast<decltype(g_rbApi.fromRenderBuffer)>(fn);
    }
    g_rbApi.usable = ok = ok && g_rbApi.fromRenderBuffer;
    Log("textures: %s", ok ? "render buffers, resolved on the render thread (TextureFromRenderBuffer)"
                           : "GetNativeTexturePtr (no render-buffer route for this build / API)");
    return ok;
}

static void* BufferOf(void* texture, const MethodInfo* getter) {
    alignas(16) uint8_t buffer[16] = {};  // RenderBuffer { int instanceId; IntPtr m_BufferPtr; }
    void* fn = Code(getter);
    if (g_mono) reinterpret_cast<void (*)(void*, void*, const MethodInfo*)>(fn)(texture, buffer, getter);  // Mono: this, ret
    else reinterpret_cast<void (*)(void*, void*, const MethodInfo*)>(fn)(buffer, texture, getter);           // MSVC: ret, this
    return *reinterpret_cast<void**>(buffer + g_rbApi.bufferPtr);
}

void* TextureRef(void* texture, bool depthBuffer) {
    if (!texture) return nullptr;
    auto native = [&] { return depthBuffer ? NativeDepthBuffer(texture) : NativeTexture(texture); };
    if (!RenderBuffersUsable() || ObjectClass(texture) != g_rbApi.renderTexture) return native();
    RenderBuffers& rb = g_rb[g_rbIndex++ % 256];
    rb = {depthBuffer ? nullptr : BufferOf(texture, g_rbApi.color), BufferOf(texture, g_rbApi.depth), nullptr};
    if (!rb.color && !rb.depth) return native();
    if (!g_rbVerified) rb.check = native();
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&rb) | 1);
}

const RenderBuffers* RenderBuffersOf(const void* ref) {
    auto bits = reinterpret_cast<uintptr_t>(ref);
    return bits & 1 ? reinterpret_cast<const RenderBuffers*>(bits & ~uintptr_t{1}) : nullptr;
}

// How many bytes from `p` (up to `want`) are committed and readable, without touching them.
static size_t ReadableBytes(const void* p, size_t want) {
    MEMORY_BASIC_INFORMATION mbi;
    if (reinterpret_cast<uintptr_t>(p) < 0x10000 || (reinterpret_cast<uintptr_t>(p) & 7) || !VirtualQuery(p, &mbi, sizeof mbi))
        return 0;
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & readable)) return 0;
    size_t left = static_cast<size_t>(static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - static_cast<const uint8_t*>(p));
    return (std::min)(left, want);
}

// `object` holds `value` within its first 0x200 bytes, directly or through one pointer it holds (Unity 6 D3D12:
// surface +0x128 -> resource holder -> ID3D12Resource*, read so by TextureFromRenderBuffer; D3D11 within 0x100).
static bool LeadsTo(const void* object, const void* value, int hops) {
    size_t n = ReadableBytes(object, 0x200) / sizeof(void*);
    auto slots = static_cast<void* const*>(object);
    for (size_t i = 0; i < n; i++)
        if (slots[i] == value || (hops > 1 && LeadsTo(slots[i], value, hops - 1))) return true;
    return false;
}

// Unity's D3D12 TextureFromRenderBuffer faults when called outside its frame (Touhou, Unity 2022.3: the device's
// current-frame context is null between EndFrame and BeginFrame, read after Unity raised its device-ownership count).
// So on D3D12 it is only called to calibrate (see D3D12Texture); a fault there is caught and turns the route off.
static struct { void* code; ULONG_PTR data; } g_rbFault;  // render thread: where the last guarded fault was

static int FaultFilter(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    g_rbFault = {e->ExceptionRecord->ExceptionAddress, e->ExceptionRecord->ExceptionInformation[1]};
    return EXCEPTION_EXECUTE_HANDLER;
}

static void* SafeFromRenderBuffer(void* surface) {
    __try {
        return g_rbApi.fromRenderBuffer(surface);
    } __except (FaultFilter(GetExceptionInformation())) {
        return reinterpret_cast<void*>(1);  // marker: faulted (never a real resource, which is aligned)
    }
}

static void* FromRenderBuffer(void* surface) {
    void* r = SafeFromRenderBuffer(surface);
    if (r != reinterpret_cast<void*>(1)) return r;
    // A fault may leave Unity's state half-changed: never call it again.
    if (!g_rbOff.exchange(true)) {
        HMODULE module = nullptr;
        wchar_t path[MAX_PATH] = L"?";
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(g_rbFault.code), &module);
        if (module) GetModuleFileNameW(module, path, MAX_PATH);
        Log("textures: Unity's render-buffer lookup faulted at %ls+0x%zX reading %p (surface %p): frame skipped, "
            "back to GetNativeTexturePtr", wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path,
            static_cast<size_t>(static_cast<uint8_t*>(g_rbFault.code) - reinterpret_cast<uint8_t*>(module)),
            reinterpret_cast<void*>(g_rbFault.data), surface);
    }
    return nullptr;
}

// D3D12: the surface's texture holder, whose first field is the ID3D12Resource* (Unity 2021-6: +0x128), found on the
// calibration texture. Read directly afterwards: no Unity call, so no frame state or lock involved. A holder or
// resource that is missing, or whose vtable is not the calibration resource's (one per driver), reads as no texture
// (a depth-only texture's colour surface has none). Not found: Unity's lookup stays, guarded.
static ptrdiff_t g_rbHolder = -1;  // render thread
static void* g_rbResourceVtable;

static void LearnHolder(void* surface, void* resource) {
    if (g_rbApi.renderer != kRendererD3D12) return;
    auto slots = static_cast<void* const*>(surface);
    size_t n = ReadableBytes(surface, 0x200) / sizeof(void*);
    for (size_t i = 0; i < n; i++)
        if (ReadableBytes(slots[i], sizeof(void*)) && *static_cast<void* const*>(slots[i]) == resource) {
            g_rbHolder = static_cast<ptrdiff_t>(i * sizeof(void*));
            g_rbResourceVtable = *static_cast<void**>(resource);
            return Log("textures: D3D12 texture holder at +0x%zX of each surface, read directly",
                       static_cast<size_t>(g_rbHolder));
        }
}

static void* D3D12Texture(void* surface) {
    auto read = [](const void* p) { return ReadableBytes(p, sizeof(void*)) ? *static_cast<void* const*>(p) : nullptr; };
    void* resource = read(read(static_cast<uint8_t*>(surface) + g_rbHolder));
    return resource && read(resource) == g_rbResourceVtable ? resource : nullptr;
}

// Render thread, on a texture with GetNativeTexturePtr's answer: where the render-thread surface is.
static void FindSurface(const RenderBuffers& rb) {
    for (void* proxy : {rb.color, rb.depth})  // single-threaded rendering: the buffer is the surface itself
        if (proxy && LeadsTo(proxy, rb.check, 2) && FromRenderBuffer(proxy) == rb.check) {
            g_rbSurface = kSurfaceDirect;
            LearnHolder(proxy, rb.check);
            return Log("textures: render buffers are the render thread's surfaces (single-threaded rendering)");
        }
    for (ptrdiff_t k = 0; k < 0x100; k += sizeof(void*))
        for (void* proxy : {rb.color, rb.depth}) {
            void* surface = proxy && ReadableBytes(static_cast<uint8_t*>(proxy) + k, 8) ? *reinterpret_cast<void**>(static_cast<uint8_t*>(proxy) + k) : nullptr;
            if (surface && LeadsTo(surface, rb.check, 2) && FromRenderBuffer(surface) == rb.check) {
                g_rbSurface = k;
                LearnHolder(surface, rb.check);
                return Log("textures: threaded rendering, render-thread surface at +0x%zX of each render buffer", static_cast<size_t>(k));
            }
        }
    if (!g_rbOff.exchange(true)) Log("textures: no render-thread surface found behind the render buffers: back to GetNativeTexturePtr");
}

static void* SurfaceTexture(void* proxy) {
    if (!proxy) return nullptr;
    void* surface = proxy;
    if (g_rbSurface != kSurfaceDirect) {
        auto link = static_cast<uint8_t*>(proxy) + g_rbSurface;
        surface = ReadableBytes(link, sizeof(void*)) ? *reinterpret_cast<void**>(link) : nullptr;
    }
    if (!surface || g_rbOff) return nullptr;
    return g_rbHolder >= 0 ? D3D12Texture(surface) : FromRenderBuffer(surface);
}

// Render thread: the GPU resource behind one of Unity's own render buffers (the screen's), through the calibrated
// render-thread surface and Unity's lookup, never the holder read (a swap-chain surface may change its resource).
void* ResolveRenderBuffer(void* proxy) {
    if (!proxy || g_rbSurface == kSurfaceUnknown || g_rbOff || !g_rbApi.fromRenderBuffer) return nullptr;
    void* surface = proxy;
    if (g_rbSurface != kSurfaceDirect) {
        auto link = static_cast<uint8_t*>(proxy) + g_rbSurface;
        surface = ReadableBytes(link, sizeof(void*)) ? *reinterpret_cast<void**>(link) : nullptr;
    }
    return surface ? FromRenderBuffer(surface) : nullptr;
}

void* ResolveTexture(void* ref) {
    const RenderBuffers* rb = RenderBuffersOf(ref);
    if (!rb) return ref;
    if (g_rbSurface == kSurfaceUnknown && rb->check && !g_rbOff) FindSurface(*rb);
    void* r = nullptr;
    if (g_rbSurface != kSurfaceUnknown && !(g_rbOff && rb->check)) {
        r = SurfaceTexture(rb->color);
        if (!r) r = SurfaceTexture(rb->depth);
    }
    if (!rb->check) return r;
    static int verified;  // render thread
    if (r == rb->check) {
        if (++verified == 8 && !g_rbVerified.exchange(true)) Log("textures: render buffers verified against GetNativeTexturePtr (8 textures)");
        return r;
    }
    if (!g_rbOff.exchange(true))
        Log("textures: render buffer resolved to %p, GetNativeTexturePtr says %p: back to GetNativeTexturePtr", r, rb->check);
    return rb->check;
}

void IssueEvent(void* cmd, void (__stdcall* callback)(int, void*), int eventId, void* data) {
    auto fn = reinterpret_cast<void*>(callback);
    if (g_game.issueEvent)
        reinterpret_cast<IssueEventFn>(Code(g_game.issueEvent))(cmd, fn, eventId, data, g_game.issueEvent);
    else
        reinterpret_cast<void (*)(void*, void*, int, void*)>(g_game.issueIcall)(
            g_game.issueInjected ? *reinterpret_cast<void**>(static_cast<uint8_t*>(cmd) + g_game.cmdPtr) : cmd, fn, eventId, data);
}

void IssueNgxEvent(void* cmd, Frame* frame) { IssueEvent(cmd, &OnRenderEvent, kNgxEvent, frame); }

// A plain GPU copy recorded into a command buffer (D3D11 / D3D12 / Vulkan): replaces a pass whose work NGX does later.
static struct CopyJob {
    void *dst, *src;
} g_copies[16];
static unsigned g_copyIndex;  // main thread

// Render thread: the API behind a native texture, 11, 12, 1 for Vulkan (a VkImage* cannot be probed with
// QueryInterface), -1 when unusable; D3D12's interfaces are set up on the way. An event can come before the frame's
// first NGX event, so the API is found from the texture itself (Unity's renderer query is -1 under Wine, and rescans
// modules there).
int RenderThreadApi(void* native) {
    static int api;  // render thread: 0 unknown
    if (!api && !g_unityInterfaces) g_unityInterfaces = InterfacesFromLoadedPlugin();
    if (!api && UnityRenderer() == kRendererVulkan) api = DetectApi(native) ? 1 : -1;
    if (!api) {
        ID3D12Resource* probe = nullptr;
        api = SUCCEEDED(static_cast<IUnknown*>(native)->QueryInterface(IID_PPV_ARGS(&probe))) ? 12 : 11;
        if (probe) probe->Release();
    }
    return api == 12 && !g_d3d12 && !DetectApi(native) ? -1 : api;
}

// Render thread, D3D12: one of our command lists, open; submitted through Unity with the states its resources need.
int D3D12OpenList(ID3D12GraphicsCommandList** list) {
    if (!g_d3d12) return -1;
    ReleaseRetired(false);
    int slot = AcquireList();
    if (slot < 0) return -1;
    g_d12.alloc[slot]->Reset();
    g_d12.list[slot]->Reset(g_d12.alloc[slot], nullptr);
    *list = g_d12.list[slot];
    return slot;
}
void D3D12SubmitList(int slot, UnityD3D12ResourceState* states, int count) {
    g_d12.list[slot]->Close();
    g_d12.done[slot] = g_d12.lastSubmit = g_d3d12->executeCommandList(g_d12.list[slot], count, states);
}

static void __stdcall OnCopyEvent(int, void* data) {
    auto* job = static_cast<CopyJob*>(data);
    void* dstNative = ResolveTexture(job->dst);
    void* srcNative = ResolveTexture(job->src);
    if (g_disabled || !dstNative || !srcNative) return;
    // D3D12: recorded in our own list, Unity putting the two textures into copy states first.
    int api = RenderThreadApi(dstNative);
    if (api == 1) return VulkanCopy(dstNative, srcNative);
    if (api < 0) return;
    if (api == 12) {
        auto dst = static_cast<ID3D12Resource*>(dstNative), src = static_cast<ID3D12Resource*>(srcNative);
        // D3D11 ignores a copy between mismatched textures; on D3D12 it is invalid, so check first.
        D3D12_RESOURCE_DESC dd = dst->GetDesc(), sd = src->GetDesc();
        if (dd.Width != sd.Width || dd.Height != sd.Height || dd.DepthOrArraySize != sd.DepthOrArraySize ||
            dd.MipLevels != sd.MipLevels || dd.SampleDesc.Count != sd.SampleDesc.Count || dd.Format != sd.Format) {
            static bool logged;  // render thread
            if (!logged && (logged = true))
                Log("D3D12 copy skipped: %llux%u format %d -> %llux%u format %d do not match", sd.Width, sd.Height,
                    sd.Format, dd.Width, dd.Height, dd.Format);
            return;
        }
        ReleaseRetired(false);
        int slot = AcquireList();
        if (slot < 0) {
            static bool logged;  // render thread
            if (!logged && (logged = true)) Log("D3D12 copy skipped: all %d command lists in flight", kD3D12Lists);
            return;
        }
        ID3D12GraphicsCommandList* list = g_d12.list[slot];
        g_d12.alloc[slot]->Reset();
        list->Reset(g_d12.alloc[slot], nullptr);
        list->CopyResource(dst, src);
        list->Close();
        UnityD3D12ResourceState states[2] = {{dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST},
                                             {src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE}};
        g_d12.done[slot] = g_d12.lastSubmit = g_d3d12->executeCommandList(list, 2, states);
        return;
    }
    auto* dst = static_cast<ID3D11Resource*>(dstNative);
    auto* src = static_cast<ID3D11Resource*>(srcNative);
    ID3D11Device* device = nullptr;
    dst->GetDevice(&device);
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    context->CopyResource(dst, src);  // same size and format family, or a no-op
    context->Release();
    device->Release();
}

// Render thread: src (Unity's, put into COPY_SOURCE by Unity) copied into a texture of ours kept in COPY_SOURCE.
bool D3D12CopyToOwn(ID3D12Resource* own, ID3D12Resource* src) {
    if (!g_d3d12) return false;
    ReleaseRetired(false);
    int slot = AcquireList();
    if (slot < 0) return false;
    ID3D12GraphicsCommandList* list = g_d12.list[slot];
    g_d12.alloc[slot]->Reset();
    list->Reset(g_d12.alloc[slot], nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {own, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &b);
    list->CopyResource(own, src);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    list->Close();
    UnityD3D12ResourceState state{src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
    g_d12.done[slot] = g_d12.lastSubmit = g_d3d12->executeCommandList(list, 1, &state);
    return true;
}
// Render thread, inside the UI-free capture event: the copy recorded into Unity's own command list, in order with
// everything Unity recorded before the event whatever its threading (a list of ours via ExecuteCommandList left the
// copy ahead of the frame's final image every other frame: PEAK D3D12). src is the backbuffer, a render target
// right after the pipeline's last pass; both go back to the states they came in.
bool D3D12CopyInUnityList(ID3D12Resource* own, ID3D12Resource* src) {
    UnityD3D12RecordingState state{};
    if (!g_recordingState || !g_recordingState(&state) || !state.commandList) return false;
    D3D12_RESOURCE_BARRIER b[2]{};
    b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition = {own, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    b[1].Transition = {src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    state.commandList->ResourceBarrier(2, b);
    state.commandList->CopyResource(own, src);
    for (auto& barrier : b) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    state.commandList->ResourceBarrier(2, b);
    return true;
}

UINT64 D3D12Submitted() { return g_d12.lastSubmit; }
UINT64 D3D12NextFence() { return g_d3d12 ? g_d3d12->getNextFrameFenceValue() : 0; }
UINT64 D3D12Completed() { return g_d3d12 ? g_d3d12->getFrameFence()->GetCompletedValue() : 0; }

void IssueCopyEvent(void* cmd, void* dst, void* src) {
    CopyJob& job = g_copies[g_copyIndex++ % 16];
    job = {dst, src};
    IssueEvent(cmd, &OnCopyEvent, kNgxEvent + 1, &job);
}
