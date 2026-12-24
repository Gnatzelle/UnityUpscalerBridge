// optiscaler.cpp: options (plugin API / OptiScaler.ini), OptiPatcher exports, OptiScaler menu tab.
#include "bridge.h"

Options g_opt;
const OptiPluginApi* g_opti;
OptiPlugin* g_optiPlugin;
std::atomic<bool> g_optionsLoaded;

// Per-game defaults, keyed by exe name: they replace the built-in defaults only, so the ini / menu still win.
enum : unsigned
{
    kForceTaa = 1,
    kOverlayUi = 2,
    kCameraMv = 4,
    kInstanceMv = 8,
    kGroundBody = 16,
    kObjectMotion = 32,
    kLateDepth = 64
};
static const struct GameDefaults
{
    const wchar_t* exe;
    unsigned
        on; // options turned on: ForceTaa, UrpOverlayUi, CameraMotionVectors, InstanceMotionVectors, GroundBodyMotion,
            // ObjectMotion, LateDepth
    const char *ppMotionVectors, *ppDepth; // nullptr: Unity's
} kGames[] = {
    // The Long Dark: own merged world + weapon motion vectors and depth (CameraGlobalRT)
    { L"tld.exe", 0, "_MergedMotionVectorsTexture", "_MergedDepthTexture" },
    // R.E.P.O.: PPv2 without a TAA option
    { L"REPO.exe", kForceTaa },
    // Touhou Dystopian (and its demo): URP 14 with FXAA on the main camera, no TAA option
    { L"Touhou Dystopian.exe", kForceTaa },
    // Atelier Resleriana RW: URP 14 with a stacked UI camera, no TAA option
    { L"AtelierReslerianaRW.exe", kForceTaa },
    // Shape of Dreams: URP 17 in Compatibility Mode, TAA only in its developer console, the whole UI through a
    // stacked overlay camera whose orthographic layout maps world units to screen pixels
    { L"Shape of Dreams.exe", kForceTaa | kOverlayUi },
    // Risk of Rain 2: no TAA option
    { L"Risk of Rain 2.exe", kForceTaa },
    // Life is Strange: Before the Storm Remastered: PPv1 with its TAA compiled in but never selected
    { L"Life is Strange - Before the Storm.exe", kForceTaa },
    // ATLYSS: built-in pipeline, no TAA option
    { L"ATLYSS.exe", kForceTaa },
    // Raft: PPv1 with its TAA off
    { L"Raft.exe", kForceTaa },
    // Kerbal Space Program: built-in pipeline, MSAA only
    { L"KSP_x64.exe", kForceTaa },
    // shapez 2: URP 17 with off / SMAA / MSAA only (MSAA 4x by default, dropped on the forced camera); URP's motion
    // vectors are wrong on distant and decorative geometry while nothing in it has object motion of its own
    { L"shapez 2.exe", kForceTaa | kCameraMv | kInstanceMv },
    // Outer Wilds: built-in + PPv1 (old, its TAA not reachable), no TAA option, no motion vectors from Unity: the
    // rebuild follows the planet the player stands on
    { L"OuterWilds.exe", kForceTaa | kGroundBody },
    // Subnautica: PPv1 with its TAA off; camera motion rebuilt from depth (Unity leaves the ocean floor at zero
    // motion), Unity's object motion kept over it
    { L"Subnautica.exe", kForceTaa | kCameraMv | kObjectMotion },
    // POSTAL: Brain Damaged: URP 12 without TAA; URP's own motion-vector pass gives enemies and gibs their motion
    { L"POSTAL Brain Damaged.exe", kForceTaa | kObjectMotion },
    // Neon White: URP 10 without TAA or motion vectors; the bridge draws its moving meshes' motion itself
    { L"Neon White.exe", kForceTaa | kObjectMotion },
    // Hell Clock: PPv2 without a TAA option
    { L"Hell Clock.exe", kForceTaa },
    // Frontier Hunter: built-in pipeline, PPv1 and PPv2 shipped unused, its own TAA is CTAA
    { L"Frontier_Hunter.exe", kForceTaa },
    // Between Horizons (demo): URP 12; its holograms are transparent and write depth, after URP's depth texture is made
    { L"Between Horizons Demo.exe", kLateDepth },
};
static const GameDefaults* g_gameDefaults;

// DllMain, before any options are read.
void ApplyGameDefaults()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* slash = wcsrchr(path, L'\\');
    const wchar_t* exe = slash ? slash + 1 : path;
    for (const auto& g : kGames)
        if (!_wcsicmp(exe, g.exe))
        {
            g_gameDefaults = &g;
            if (g.ppMotionVectors)
                strcpy_s(g_opt.ppMotionVectors, g.ppMotionVectors);
            if (g.ppDepth)
                strcpy_s(g_opt.ppDepth, g.ppDepth);
            if (g.on & kForceTaa)
                g_opt.forceTaa = true;
            if (g.on & kOverlayUi)
                g_opt.urpOverlayUi = true;
            if (g.on & kCameraMv)
                g_opt.cameraMotionVectors = true;
            if (g.on & kInstanceMv)
                g_opt.instanceMotionVectors = true;
            if (g.on & kGroundBody)
                g_opt.groundBodyMotion = true;
            if (g.on & kObjectMotion)
                g_opt.objectMotion = true;
            if (g.on & kLateDepth)
                g_opt.lateDepth = true;
        }
}

static void ReadOptions(const wchar_t* ini, const wchar_t* section);
static void LoadIniFallback();

// [Plugin.<name>]: <name> is this file's name without extension or "-loadlate", as OptiScaler has it.
static void PluginSection(wchar_t (&section)[MAX_PATH])
{
    wchar_t name[MAX_PATH];
    wcscpy_s(name, wcsrchr(g_logPath, L'\\') + 1); // <name>.log
    *wcsrchr(name, L'.') = 0;
    if (size_t n = wcslen(name); n > 9 && !_wcsicmp(name + n - 9, L"-loadlate"))
        name[n - 9] = 0;
    swprintf_s(section, L"Plugin.%s", name);
}

// <plugins>\<name>.ini next to the .asi, same [Plugin.<name>] section and keys: read after OptiScaler's options, so
// keys set there win, and the bridge can be configured without touching OptiScaler.ini.
static void LoadOwnIni()
{
    wchar_t ini[MAX_PATH], section[MAX_PATH];
    wcscpy_s(ini, g_logPath); // <plugins>\<name>.log
    wcscpy_s(wcsrchr(ini, L'.'), 5, L".ini");
    if (GetFileAttributesW(ini) == INVALID_FILE_ATTRIBUTES)
        return;
    PluginSection(section);
    ReadOptions(ini, section);
    Log("options from %ls (over OptiScaler's): BridgeTaa %d, BridgeFsr2 %d, BridgeStp %d, Fsr1ToTaau %d, ForceTaa %d, "
        "JitterTransparents %d, UrpRenderScale %.2f, UrpStackTaa %d, UrpOverlayUi %d, CameraMotionVectors %d, "
        "ObjectMotion %d, GroundBodyMotion %d, LateDepth %d, ReactiveMask %d, Reflex %d, Hudless %d",
        ini, g_opt.taa.load(), g_opt.fsr2.load(), g_opt.stp.load(), g_opt.fsr1Taau.load(), g_opt.forceTaa.load(),
        g_opt.jitterTransparents.load(), g_opt.urpRenderScale.load(), g_opt.urpStackTaa.load(),
        g_opt.urpOverlayUi.load(), g_opt.cameraMotionVectors.load(), g_opt.objectMotion.load(),
        g_opt.groundBodyMotion.load(), g_opt.lateDepth.load(), g_opt.reactiveMask.load(), g_opt.reflex.load(), g_opt.hudless.load());
}

void LoadOptions()
{
    if (!g_optionsLoaded.exchange(true))
        LoadIniFallback();
    static bool own;
    if (!own && (own = true))
        LoadOwnIni();
    static bool logged;
    if (g_gameDefaults && !logged && (logged = true))
        Log("game defaults for %ls: PpMotionVectors %s, PpDepth %s, ForceTaa %d, UrpOverlayUi %d, CameraMotionVectors "
            "%d, "
            "GroundBodyMotion %d, ObjectMotion %d, LateDepth %d (now %s, %s, %d, %d, %d, %d, %d, %d)",
            g_gameDefaults->exe, g_gameDefaults->ppMotionVectors ? g_gameDefaults->ppMotionVectors : "Unity's",
            g_gameDefaults->ppDepth ? g_gameDefaults->ppDepth : "Unity's", !!(g_gameDefaults->on & kForceTaa),
            !!(g_gameDefaults->on & kOverlayUi), !!(g_gameDefaults->on & kCameraMv),
            !!(g_gameDefaults->on & kGroundBody), !!(g_gameDefaults->on & kObjectMotion),
            !!(g_gameDefaults->on & kLateDepth), g_opt.ppMotionVectors,
            g_opt.ppDepth, g_opt.forceTaa.load(), g_opt.urpOverlayUi.load(), g_opt.cameraMotionVectors.load(),
            g_opt.groundBodyMotion.load(), g_opt.objectMotion.load(), g_opt.lateDepth.load());
}

// The bridge's keys from one ini section; a missing key or "auto" leaves the option as it is.
static void ReadOptions(const wchar_t* ini, const wchar_t* section)
{
    auto get = [&](const wchar_t* key, std::atomic<bool>& opt)
    {
        wchar_t v[16];
        GetPrivateProfileStringW(section, key, L"auto", v, 16, ini);
        if (!_wcsicmp(v, L"true") || !wcscmp(v, L"1"))
            opt = true;
        else if (!_wcsicmp(v, L"false") || !wcscmp(v, L"0"))
            opt = false;
    };
    get(L"Logging", g_opt.log); // first: decides whether anything below is written
    get(L"BridgeTaa", g_opt.taa);
    get(L"BridgeFsr2", g_opt.fsr2);
    get(L"BridgeStp", g_opt.stp);
    get(L"Fsr1ToTaau", g_opt.fsr1Taau);
    get(L"ForceTaa", g_opt.forceTaa);
    get(L"LimitRenderScale", g_opt.limitRenderScale);
    get(L"JitterTransparents", g_opt.jitterTransparents);
    get(L"UrpStackTaa", g_opt.urpStackTaa);
    get(L"UrpOverlayUi", g_opt.urpOverlayUi);
    get(L"CameraMotionVectors", g_opt.cameraMotionVectors);
    get(L"InstanceMotionVectors", g_opt.instanceMotionVectors);
    get(L"ObjectMotion", g_opt.objectMotion);
    get(L"GroundBodyMotion", g_opt.groundBodyMotion);
    get(L"LateDepth", g_opt.lateDepth);
    get(L"ReactiveMask", g_opt.reactiveMask);
    get(L"Reflex", g_opt.reflex);
    get(L"Hudless", g_opt.hudless);
    get(L"HudlessSrgb", g_opt.hudlessSrgb);
    wchar_t scale[32];
    GetPrivateProfileStringW(section, L"UrpRenderScale", L"auto", scale, 32, ini);
    if (_wcsicmp(scale, L"auto") != 0 && scale[0])
        g_opt.urpRenderScale = ClampRenderScale(static_cast<float>(_wtof(scale)));
    auto shaderName = [&](const wchar_t* key, char* out) {  // ASCII shader names; a missing key or "auto" keeps the default
        wchar_t v[64];
        GetPrivateProfileStringW(section, key, L"auto", v, 64, ini);
        if (_wcsicmp(v, L"auto") != 0 && v[0])
            for (int i = 0; i < 64; i++) out[i] = static_cast<char>(v[i]);
    };
    shaderName(L"PpMotionVectors", g_opt.ppMotionVectors);
    shaderName(L"PpDepth", g_opt.ppDepth);
}

// [Plugin.<name>] of OptiScaler.ini read directly, for OptiScaler builds without the plugin API: same file, keys and
// "auto" meaning default as the API.
static void LoadIniFallback()
{
    wchar_t dir[MAX_PATH], section[MAX_PATH], ini[MAX_PATH], exeDir[MAX_PATH];
    PluginSection(section);
    wcscpy_s(dir, g_logPath); // <plugins>\<name>.log
    *wcsrchr(dir, L'\\') = 0; // dir = plugins folder
    GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    *wcsrchr(exeDir, L'\\') = 0;
    // OptiScaler.ini sits next to OptiScaler: the game folder, or a folder above plugins.
    bool found = false;
    for (int i = 0; i < 4 && !found; i++)
    {
        if (i == 0)
            swprintf_s(ini, L"%s\\OptiScaler.ini", exeDir);
        else
        {
            swprintf_s(ini, L"%s\\OptiScaler.ini", dir);
            if (wchar_t* up = wcsrchr(dir, L'\\'))
                *up = 0;
        }
        found = GetFileAttributesW(ini) != INVALID_FILE_ATTRIBUTES;
    }
    if (!found)
        return Log("UnityUpscalerBridge " UUB_VERSION_STR " loaded, no OptiScaler.ini found: options at defaults");
    ReadOptions(ini, section);
    Log("UnityUpscalerBridge " UUB_VERSION_STR " loaded, options from [%ls] of %ls (no OptiScaler plugin API): "
        "BridgeTaa %d, BridgeFsr2 %d, BridgeStp %d, Fsr1ToTaau %d, ForceTaa %d",
        section, ini, g_opt.taa.load(), g_opt.fsr2.load(), g_opt.stp.load(), g_opt.fsr1Taau.load(),
        g_opt.forceTaa.load());
}

// OptiScaler calls these right after loading an .asi (the OptiPatcher contract). PatchResult() == true tells it the
// game's vendor check is handled, so it turns DXGI/Vulkan spoofing off where the ini leaves it on auto. The bridge
// handles HDRP's DLSS check (forced SetupFeature, late DLSSPass, GetOptimalSettings) when the game ships HDRP with
// Unity's NVIDIA module; nothing has run yet at this point, so that is read off the build's assembly list.
static bool GameHasHdrpDlss()
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    *wcsrchr(exe, L'.') = 0; // "...\Game" -> "...\Game_Data\..."
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%s_Data\\ScriptingAssemblies.json", exe); // IL2CPP and Mono builds since Unity 2020
    if (FILE* f = nullptr; !_wfopen_s(&f, path, L"rb") && f)
    { // the whole list: big games pass 64 KB
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        std::string text(size > 0 ? static_cast<size_t>(size) : 0, '\0');
        text.resize(fread(text.data(), 1, text.size(), f));
        fclose(f);
        return text.find("Unity.RenderPipelines.HighDefinition.Runtime") != std::string::npos &&
               text.find("UnityEngine.NVIDIAModule") != std::string::npos;
    }
    auto managed = [&](const wchar_t* dll) {  // older Mono builds: the assemblies themselves
        swprintf_s(path, L"%s_Data\\Managed\\%s", exe, dll);
        return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    };
    return managed(L"Unity.RenderPipelines.HighDefinition.Runtime.dll") && managed(L"UnityEngine.NVIDIAModule.dll");
}

extern "C" __declspec(dllexport) void InitializeASI() {}

extern "C" __declspec(dllexport) bool PatchResult()
{
    LoadOptions(); // OptiPluginInit, if this OptiScaler has the API, ran just before
    bool handled = GameHasHdrpDlss();
    Log("PatchResult: %s", handled
                               ? "true (HDRP + NVIDIA module: the bridge handles the DLSS check, no spoofing needed)"
                               : "false (no HDRP DLSS in this build, spoofing left as configured)");
    return handled;
}

static const char* RendererName(int r)
{
    return r == kRendererD3D11    ? "D3D11"
           : r == kRendererD3D12  ? "D3D12"
           : r == kRendererVulkan ? "Vulkan"
           : r < 0                ? "not known yet"
                                  : "other (not supported)";
}
// Before the first frame, Unity's own answer (IUnityGraphics::GetRenderer, thread safe).
static int CurrentRenderer()
{
    return g_ngx.params ? (g_vulkan ? kRendererVulkan : g_d3d12 ? kRendererD3D12 : kRendererD3D11) : UnityRenderer();
}

// Reads atomics and the feature table only (any thread, no runtime calls); a value may be a frame old.
const char* CompatSummary(char* buf, size_t size)
{
    if (g_disabled)
    {
        snprintf(buf, size, "Off: %s, the game runs its own passes", g_disabledWhy ? g_disabledWhy : "?");
        return buf;
    }
    ULONGLONG now = GetTickCount64();
    // Not before the pipelines are found: until then nothing below needs it, and without Unity's interfaces it scans every
    // loaded module, right while the game creates its device (Lost in Random on Proton dies there, issue #3).
    int renderer = g_ngx.params || g_found.done ? CurrentRenderer() : -1;
    for (const Feature& ft : g_ngx.features)
        if (ft.handle && now - ft.lastTick < 1000)
        {
            snprintf(buf, size, "Compatible, working: %s %ux%u -> %ux%u on %s", ft.source ? ft.source : "?",
                     ft.init.inW, ft.init.inH, ft.init.outW, ft.init.outH, RendererName(renderer));
            return buf;
        }
    if (const char* stop = g_found.stop)
        return snprintf(buf, size, "Not compatible: %s", stop), buf;
    if (!g_found.done)
        return snprintf(buf, size, "Checking: waiting for the game's render pipeline"), buf;
    if (renderer >= 0 && renderer != kRendererD3D11 && renderer != kRendererD3D12 && renderer != kRendererVulkan)
        return snprintf(buf, size, "Not compatible: graphics API not supported (D3D11, D3D12 or Vulkan)"), buf;

    bool hdrp = HdrpDlssHooked() || HdrpFsr2Hooked() || HdrpStpHooked() || HdrpTaaHooked() || g_game.origExecute;
    bool urpStp = UrpStpHooked(), urpTaa = UrpTaaHooked(), pp1 = Ppv1Hooked(), pp2 = Ppv2Hooked();
    int urp = g_found.urp;
    if (pp1 && !hdrp && !urpStp && !urpTaa && !pp2 && (BuiltinTaaHooked() || Ppv1Forceable()) && g_opt.forceTaa &&
        g_opt.taa)
        return snprintf(buf, size, "Compatible (Post Processing v1), idle: Force TAA is on, waiting for Camera.main"),
               buf;
    // Before the PPv2 check: LWRP games ship PPv2, whose TAA never runs there.
    if (urp == 13 && Urp10TaaHooked())
        return snprintf(buf, size,
                        g_opt.forceTaa ? "Compatible (URP 10-13), idle: Force TAA is on, waiting for the main camera "
                                         "with post-processing"
                                       : "Compatible (URP 10-13): tick Force TAA to add TAA"),
               buf;
    if (KuroTaaHooked() && KuroForceTaaAvailable())
        return snprintf(buf, size, "Compatible (Kuro's URP), idle: %s",
                        !g_opt.taa       ? "Bridge TAA is unticked"
                        : g_opt.forceTaa ? "Force TAA is on, waiting for a 3D scene"
                                         : "tick Force TAA"),
               buf;
    if (urp == 13)
        return snprintf(buf, size, "Not compatible: LWRP / URP before 14 has no TAA, jitter or motion vectors"), buf;
    // A scriptable pipeline that is neither HDRP nor URP (Rogue Trader: Owlcat's own): built-in hooks never run there
    if (WaaaghTaaHooked())
        return snprintf(buf, size, "Compatible (Owlcat's Waaagh pipeline), idle: %s",
                        g_opt.taa ? "turn on TAA in the game's settings" : "Bridge TAA is unticked"),
               buf;
    if (ScsTaaHooked())
        return snprintf(buf, size, "Compatible (Sad Cat Studios' pipeline), idle: %s",
                        g_opt.taa ? "waiting for the game's own TAA to run" : "Bridge TAA is unticked"),
               buf;
    if (const char* srp = SrpRunning(); srp && !g_found.hdrp && !urp && !g_found.waaagh)
        return snprintf(buf, size, "Not compatible: the game's own render pipeline (%s), no pass the bridge knows",
                        *srp ? srp : "?"),
               buf;
    if (hdrp || urpStp || urpTaa || pp1 || pp2)
    {
        // Paths that are hooked but cannot run on this API.
        if (pp2 && !hdrp && !urpStp && !urpTaa && !pp1 && renderer == kRendererVulkan)
            return snprintf(buf, size, "Not compatible on Vulkan: Post Processing v2 TAA needs D3D11 or D3D12"), buf;
        if (HdrpForceTaaAvailable() && g_opt.forceTaa && g_opt.taa)
            return snprintf(buf, size, "Compatible (HDRP), idle: Force TAA is on, waiting for the game's camera"), buf;
        const char* what = hdrp               ? (HdrpDlssHooked() ? "DLSS, FSR 2, STP or TAA" : "TAA")
                           : urpStp && urpTaa ? "STP or TAA"
                           : urpStp           ? "STP upscaling"
                                              : "TAA";
        bool taaOnly = !hdrp && !urpStp;
        bool force = (ForceTaaAvailable() || UrpForceTaaAvailable() || BuiltinTaaHooked() || Ppv1Forceable() ||
                      HdrpForceTaaAvailable()) &&
                     !g_opt.forceTaa;
        snprintf(buf, size, "Compatible (%s), idle: %s%s%s",
                 hdrp               ? "HDRP"
                 : urpStp || urpTaa ? (urp == 17 ? "URP 17" : "URP 14-16")
                 : pp1              ? "Post Processing v1"
                                    : "Post Processing v2",
                 taaOnly && !g_opt.taa ? "Bridge TAA is unticked" : "turn on ", taaOnly && !g_opt.taa ? "" : what,
                 taaOnly && !g_opt.taa ? ""
                 : force               ? " in the game, or tick Force TAA"
                                       : " in the game's settings");
        return buf;
    }
    bool found = g_found.hdrp || urp || g_found.ppv1 || g_found.ppv2;
    if (found && g_mono && !BuiltinTaaHooked()) // Mono hooks go in when the game first runs the method
        return snprintf(buf, size, "Checking: render pipeline found, waiting for the game to use it"), buf;
    if (found && !BuiltinTaaHooked())
        return snprintf(buf, size,
                        "Not compatible: render pipeline found but its passes could not be hooked (see log)"),
               buf;
    if (BuiltinTaaHooked())
        return snprintf(buf, size,
                        g_opt.forceTaa
                            ? "Compatible (built-in pipeline), idle: Force TAA is on, waiting for the game's camera"
                            : "Compatible (built-in pipeline): tick Force TAA to add TAA"),
               buf;
    return snprintf(buf, size, "Not compatible: built-in pipeline, and the bridge's own TAA cannot run here (see log)"),
           buf;
}

void LogCompatSummary()
{
    if (!g_optionsLoaded)
        return;            // the first log line waits for the Logging option
    static char last[256]; // summary thread only
    char now[256];
    CompatSummary(now, sizeof now);
    if (strcmp(now, last) != 0)
        strcpy_s(last, now), Log("summary: %s", now);
}

// The render pipeline as the install thread found it, for the menu tab's working line.
static const char* PipelineName()
{
    int urp = g_found.urp;
    if (g_found.hdrp)
        return "HDRP";
    if (urp == 17)
        return "URP 17";
    if (urp == 14)
        return "URP 14-16";
    if (urp == 13)
        return Urp10TaaHooked() ? "URP 10-13" : "LWRP";
    if (urp)
        return "URP";
    return g_found.ppv2 ? "built-in + PPv2" : g_found.ppv1 ? "built-in + PPv1" : "built-in";
}

// OptiScaler menu tab (plugin API, OptiScaler's plugin-api branch): what the bridge feeds NGX. Runs on the present
// thread while the menu is open; it only reads render-thread state, so a value may be a frame old.
static void DrawStatusTab(void*)
{
    const OptiPluginApi& a = *g_opti;
    char line[512];
    a.Section("Unity Upscaler Bridge v" UUB_VERSION_STR);
    CompatSummary(line, sizeof line);
    // "Compatible, working: <pass> <in> -> <out> on <API>": the pass on one line, sizes and API on the next.
    char* sizes = nullptr;
    if (!strncmp(line, "Compatible, working", 19))
        if (char* arrow = strstr(line, " -> "))
            for (char* p = arrow; p > line; --p)
                if (p[-1] == ' ')
                {
                    sizes = p, p[-1] = 0;
                    break;
                }
    if (!strncmp(line, "Off", 3) || !strncmp(line, "Not", 3))
        a.TextColored(1.0f, 0.4f, 0.4f, 1.0f, line);
    else if (!strncmp(line, "Compatible, working", 19))
        a.TextColored(0.4f, 1.0f, 0.4f, 1.0f, line);
    else
        a.Text(line);
    if (sizes)
    {
        char second[160];
        sprintf_s(second, "%s, %s", sizes, PipelineName());
        a.TextColored(0.4f, 1.0f, 0.4f, 1.0f, second);
    }
    if (g_disabled)
        sprintf_s(line, "Result 0x%08X", g_disabledResult), a.TextDisabled(line);
    if (!sizes)
    { // the working line already names it
        sprintf_s(line, "Graphics API: %s", RendererName(CurrentRenderer()));
        a.Text(line);
    }
    if (const char* note = ScattererNote())
        a.TextDisabled(note);

    a.Section("Passes");
    // Only what this game has: passes it does not hook, and options it cannot use, are left out.
    bool anyHooked = false;
    auto hooked = [&](const char* name, bool on)
    {
        if (!on)
            return;
        sprintf_s(line, "%s: hooked", name);
        a.Text(line), anyHooked = true;
    };
    hooked("HDRP DLSS", HdrpDlssHooked());
    hooked("HDRP TAA", HdrpTaaHooked());
    hooked("URP STP", UrpStpHooked());
    hooked("URP TAA (URP 14-17)", UrpTaaHooked());
    hooked("PPv2 TAA (built-in pipeline, D3D11 / D3D12)", Ppv2Hooked());
    hooked("PPv1 TAA (built-in pipeline)", Ppv1Hooked());
    hooked("TND DLSSContext (fallback)", g_game.origExecute != nullptr);
    hooked("Built-in TAA (Force TAA)", BuiltinTaaHooked());
    hooked("URP 10-13 TAA (Force TAA, D3D11 / D3D12)", Urp10TaaHooked());
    if (!anyHooked)
        a.TextDisabled("No pass hooked");
    // Unticked: the engine's own pass runs again from the next frame, for A/B comparison.
    auto toggle = [&](const char* label, std::atomic<bool>& opt, const char* key, bool present, const char* tip)
    {
        if (!present)
            return;
        bool v = opt;
        if (a.Checkbox(label, &v))
            opt = v, a.SetBool(g_optiPlugin, key, v);
        a.ItemTooltip(tip);
    };
    toggle("Bridge TAA (HDRP / URP / PPv1 / PPv2)", g_opt.taa, "BridgeTaa",
           HdrpTaaHooked() || Ppv2Hooked() || Ppv1Hooked() || UrpTaaHooked() || Urp10TaaHooked(),
           "Ticked: TAA frames go to OptiScaler's upscaler (DLAA-style at\n"
           "render size, or upscaled with URP render scale / FSR 1 -> TAAU).\n"
           "Unticked: the engine's own TAA shader.");
    toggle("Bridge HDRP FSR2", g_opt.fsr2, "BridgeFsr2", HdrpFsr2Hooked(),
           "Ticked: HDRP's FSR2 pass goes to OptiScaler.\nUnticked: HDRP's built-in FSR2.");
    toggle("Bridge STP (HDRP / URP)", g_opt.stp, "BridgeStp", HdrpStpHooked() || UrpStpHooked(),
           "Ticked: STP's upscale goes to OptiScaler (HDRP: through the DLSS pass).\n"
           "Unticked: the engine's STP.");
    toggle("Write log", g_opt.log, "Logging", true,
           "UnityUpscalerBridge.log in the plugins folder,\nalso copied into OptiScaler's log.");
    toggle("Force TAA (games without TAA)", g_opt.forceTaa, "ForceTaa",
           ForceTaaAvailable() || UrpForceTaaAvailable() || BuiltinTaaHooked() || Ppv1Forceable() || Urp10TaaHooked() ||
               HdrpForceTaaAvailable(),
           "Ticked: PPv1, PPv2, URP, HDRP and built-in pipeline games without a TAA option\n"
           "get TAA, which the bridge hands to OptiScaler (built-in: the main\n"
           "camera, TAA of the bridge's own). Not with MSAA. Changes the game's look.");
    toggle("TAA on stacked cameras (URP 14+)", g_opt.urpStackTaa, "UrpStackTaa", UrpStackTaaAvailable(),
           "Ticked: URP's TAA also runs on a base camera with overlay cameras\n"
           "stacked on it (URP turns it off there), or with the game's dynamic\n"
           "resolution idle at 100%. Not with STP.\n"
           "Unticked: URP decides, as without the bridge.");
    toggle("Stacked UI at output resolution (URP upscaling)", g_opt.urpOverlayUi, "UrpOverlayUi",
           UrpOverlayUiAvailable(),
           "Ticked: while TAA upscales, UI canvases drawn by a stacked overlay\n"
           "camera are switched to Screen Space - Overlay, so URP draws them\n"
           "after the upscale at output size. Only canvases whose UI camera\n"
           "maps world units to screen pixels; others stay at render scale.\n"
           "Unticked: the UI renders at render scale with the scene.");
    if (Urp10TaaHooked())
    { // camera motion: nothing to choose, URP 10-13 renders no motion vectors and the rebuild is the only motion
        a.TextDisabled("Camera motion vectors: rebuilt from depth (URP 10-13 has none)");
        a.ItemTooltip("URP before 14 renders no motion vectors, so the bridge's own TAA\n"
                      "always rebuilds camera motion from depth (D3D11 / D3D12).\n"
                      "Objects moving on their own get camera motion only,\n"
                      "unless URP 12-13's motion pass is turned on below.");
    }
    else if (Urp17TaaHooked() || Ppv1RebuildAvailable() ||
             Ppv2RebuildAvailable()) // URP 17's render-graph TAA, PPv1's, PPv2's
        toggle("Camera motion vectors from depth (URP 17 / PPv1 / PPv2)", g_opt.cameraMotionVectors,
               "CameraMotionVectors", true,
               "Ticked: camera motion is rebuilt from depth for every pixel\n"
               "(D3D11 / D3D12), for games whose own motion vectors are wrong.\n"
               "Objects moving on their own lose their motion (URP 17: kept\n"
               "with the option below).\n"
               "Unticked: the game's motion vectors (URP 17: rebuilt only for the\n"
               "most distant pixels of cameras with a far plane 100 000x the near).");
    // Camera motion rebuilt from depth, objects' own kept: URP 12-13's motion pass, or Unity's for PPv1 / PPv2
    toggle("Object motion over rebuilt camera motion (URP 10-13 / PPv1 / PPv2)", g_opt.objectMotion, "ObjectMotion",
           Urp10ObjectMotionAvailable() || Ppv1RebuildAvailable() || Ppv2RebuildAvailable(),
           "Ticked: camera motion is rebuilt from depth for every pixel and\n"
           "objects moving on their own keep their motion (D3D11 / D3D12).\n"
           "URP 12-13: from URP's own motion pass (made for XR, never run on\n"
           "desktop; experimental: cut-out materials move as whole quads);\n"
           "sprites as a whole, by depth (D3D11, perspective cameras).\n"
           "URP 10-11 / built-in without Unity's motion vectors: moving meshes\n"
           "drawn by the bridge with Unity's motion shader, or outlined with\n"
           "another of its shaders where the build lacks it (Outer Wilds;\n"
           "experimental, D3D11). Animated characters move as a whole.\n"
           "PPv1 / PPv2: from Unity's motion vectors, where an exact zero\n"
           "counts as missing (surfaces Unity leaves without motion).\n"
           "Unticked: URP 10-13: camera motion only; PPv1 / PPv2: as the\n"
           "option above decides.");
    toggle("Motion for transparents that write depth (URP 12-13)", g_opt.lateDepth, "LateDepth",
           Urp10LateDepthAvailable(),
           "Ticked: transparent things that write depth (holograms) get camera\n"
           "motion at their own distance, not that of what is behind them\n"
           "(experimental, D3D11). Glass that writes depth gets its own too.\n"
           "Unticked: motion and depth of what is behind them.");
    if (Urp17TaaHooked())
    {
        toggle("Object motion for instanced draws (URP 17)", g_opt.instanceMotionVectors, "InstanceMotionVectors",
               InstanceMotionAvailable(),
               "Ticked: objects drawn with Graphics.RenderMeshInstanced and no\n"
               "previous transform get last frame's (the same object found by\n"
               "position, motion and shape), so URP draws their own motion. For\n"
               "games whose moving things carry camera motion only and ghost.");
    }
    toggle("Motion relative to the player's ground", g_opt.groundBodyMotion, "GroundBodyMotion",
           BuiltinTaaHooked() && GroundBodyAvailable(),
           "Ticked: built-in TAA's motion rebuilt from depth is measured on the\n"
           "body the player stands on (planet, ship), which moves through the\n"
           "world: standing still then reads as still.\n"
           "Unticked: measured in world space (the moving ground reads as motion).");
    toggle("Jitter transparents (PPv1 / PPv2)", g_opt.jitterTransparents, "JitterTransparents",
           Ppv2Hooked() || Ppv1Hooked(),
           "Ticked: particles, water and glass are drawn with TAA jitter too,\n"
           "so the upscaler resolves their edges.\n"
           "Unticked: PPv1/PPv2 draw them unjittered (the engine default);\n"
           "try this if transparents shimmer.");
    toggle("Reactive mask (HDRP)", g_opt.reactiveMask, "ReactiveMask", HdrpMaskAvailable(),
           "Ticked: HDRP's mask of materials excluded from TAA (DLSS / FSR2\n"
           "passes) goes to OptiScaler: DLSS's bias mask, FSR / XeSS's reactive\n"
           "mask. Empty unless the game's materials use that flag.");
    if (KuroRenderScaleAvailable())
        toggle("Limit render scale to 100%", g_opt.limitRenderScale, "LimitRenderScale", g_opt.taa,
               "Ticked: scenes the game renders above the output's resolution\n"
               "(1.33x, 1.4x) are rendered at the output's while the upscaler\n"
               "runs. Much lighter.\n"
               "Unticked: the game's own render scale.");
    if (UrpUpscaleAvailable())
    {
        // Applied on release (or when Ctrl+click typing ends): every new render size recreates the upscaler, so not on
        // each frame of a drag.
        static float pending = -1.0f; // render thread (draw callback); < 0 = not being edited
        float renderScale = pending >= 0.0f ? pending : g_opt.urpRenderScale.load();
        if (a.SliderFloat("URP render scale (TAA upscaling)", &renderScale, kMinRenderScale, 1.0f, "%.2f"))
            pending = renderScale;
        bool released = OPTI_API_HAS(g_opti, ItemDeactivatedAfterEdit) ? a.ItemDeactivatedAfterEdit() : pending >= 0.0f;
        if (pending >= 0.0f && released)
        {
            renderScale = ClampRenderScale(pending); // typed values can be anything ("0." is 0)
            g_opt.urpRenderScale = renderScale, a.SetFloat(g_optiPlugin, "UrpRenderScale", renderScale);
            pending = -1.0f;
        }
        a.ItemTooltip("Below 1.00: URP renders at this scale and the TAA frame is\n"
                      "upscaled to the output by OptiScaler\n"
                      "(needs TAA, the game's or Force TAA).\n1.00: off.");
    }
    toggle("HDRP FSR 1 -> TAAU (experimental)", g_opt.fsr1Taau, "Fsr1ToTaau", Fsr1SwapAvailable(),
           "Ticked: when the game uses HDRP's FSR 1 with TAA, TAA upscales to\n"
           "output size through OptiScaler and FSR 1 is skipped.\n"
           "Unticked: TAA at render size, then FSR 1.");

    a.Section("Latency and frame generation");
    toggle("Reflex (D3D11 / D3D12, experimental)", g_opt.reflex, "Reflex", true,
           "Ticked: Reflex latency markers and sleep from Unity's frame loop,\n"
           "for the driver's Reflex or OptiScaler's low-latency options\n"
           "(Anti-Lag 2, XeLL, LatencyFleX through fakenvapi).\n"
           "Unticked: no markers, low latency mode off.");
    ReflexStatus(line, sizeof line);
    a.TextDisabled(line);
    toggle("Hudless for frame generation (D3D11 / D3D12)", g_opt.hudless, "Hudless", true,
           "Ticked: each frame is copied before Unity draws the UI and handed to\n"
           "OptiScaler's frame generation (Opti.Hudless), so the UI is not\n"
           "smeared in generated frames. Needs an OptiScaler that reads it.\n"
           "Unticked: no copy.");
    toggle("Hudless: encode a linear HDR capture to sRGB", g_opt.hudlessSrgb, "HudlessSrgb", g_opt.hudless,
           "Built-in pipeline in linear colour space, captured from the cameras'\n"
           "HDR target at the UI camera's start (Subnautica; D3D11).\n"
           "Ticked: encoded to sRGB as Unity's final blit to the screen does,\n"
           "so it matches the screen.\n"
           "Unticked: copied as is (looks dark if the game's frame is linear).");
    HudlessStatus(line, sizeof line);
    a.TextDisabled(line);

    a.Section("Cameras");
    static const char* kQuality[] = { "Performance", "Balanced", "Quality", "Ultra Performance", "DLAA" };
    ULONGLONG now = GetTickCount64();
    bool any = false;
    for (const Feature& ft : g_ngx.features)
    {
        if (!ft.handle)
            continue;
        any = true;
        const DLSSInit& in = ft.init;
        bool live = now - ft.lastTick < 1000;
        sprintf_s(line, "%s%s", ft.source ? ft.source : "?", live ? "" : "  (idle)");
        live ? a.Text(line) : a.TextDisabled(line);
        // One line in the tab's width: the reactive mask is named only when it is used.
        sprintf_s(line, "  %ux%u -> %ux%u (%.0f%%) %s, exposure %s%s", in.inW, in.inH, in.outW, in.outH,
                  in.outW ? 100.0f * static_cast<float>(in.inW) / static_cast<float>(in.outW) : 0.0f,
                  in.quality < 5 ? kQuality[in.quality] : "?", in.flags & kAutoExposure ? "auto" : "game",
                  ft.mask ? ", reactive mask" : "");
        a.Text(line);
        // Always signed: "+0.123" / "-0.123" keep the row's width.
        sprintf_s(line, "  jitter %+.3f, %+.3f  mv scale %.0f, %.0f  evaluations %u", ft.last.jitterX, ft.last.jitterY,
                  ft.last.mvScaleX, ft.last.mvScaleY, ft.evaluations);
        a.TextDisabled(line);
    }
    if (!any)
        a.TextDisabled("No NGX feature yet");
}

// Called by OptiScaler builds with the plugin API, right after InitializeASI; older builds never call it.
extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin)
{
    if (!OPTI_API_HAS(api, Log))
        return false; // v1 table, Log is its last field
    g_optionsLoaded = true;
    g_opt.log = api->GetBool(plugin, "Logging", true);
    g_opt.taa = api->GetBool(plugin, "BridgeTaa", true);
    g_opt.fsr2 = api->GetBool(plugin, "BridgeFsr2", true);
    g_opt.stp = api->GetBool(plugin, "BridgeStp", true);
    g_opt.fsr1Taau = api->GetBool(plugin, "Fsr1ToTaau", false);
    g_opt.limitRenderScale = api->GetBool(plugin, "LimitRenderScale", true);
    g_opt.forceTaa = api->GetBool(plugin, "ForceTaa", g_opt.forceTaa); // a per-game default may have set it
    g_opt.jitterTransparents = api->GetBool(plugin, "JitterTransparents", true);
    g_opt.reactiveMask = api->GetBool(plugin, "ReactiveMask", false);
    g_opt.reflex = api->GetBool(plugin, "Reflex", false);
    g_opt.hudless = api->GetBool(plugin, "Hudless", false);
    g_opt.hudlessSrgb = api->GetBool(plugin, "HudlessSrgb", true);
    g_opt.urpRenderScale = ClampRenderScale(api->GetFloat(plugin, "UrpRenderScale", 1.0f));
    g_opt.urpStackTaa = api->GetBool(plugin, "UrpStackTaa", true);
    g_opt.urpOverlayUi = api->GetBool(plugin, "UrpOverlayUi", g_opt.urpOverlayUi); // a per-game default may have set it
    g_opt.cameraMotionVectors = api->GetBool(plugin, "CameraMotionVectors", g_opt.cameraMotionVectors);
    g_opt.instanceMotionVectors = api->GetBool(plugin, "InstanceMotionVectors", g_opt.instanceMotionVectors);
    g_opt.objectMotion = api->GetBool(plugin, "ObjectMotion", g_opt.objectMotion); // a per-game default may have set it
    g_opt.groundBodyMotion = api->GetBool(plugin, "GroundBodyMotion", g_opt.groundBodyMotion);
    g_opt.lateDepth = api->GetBool(plugin, "LateDepth", g_opt.lateDepth);
    for (auto [key, out] :
         { std::pair<const char*, char*> { "PpMotionVectors", g_opt.ppMotionVectors }, { "PpDepth", g_opt.ppDepth } })
    {
        char v[64];
        if (api->GetString(plugin, key, v, sizeof v, "auto") && _stricmp(v, "auto") != 0 && v[0])
            strcpy_s(out, 64, v);
    }
    g_optiPlugin = plugin;
    g_opti = api;
    Log("UnityUpscalerBridge " UUB_VERSION_STR " loaded, OptiScaler plugin API v%u: BridgeTaa %d, BridgeFsr2 %d, "
        "BridgeStp %d, Fsr1ToTaau %d, ForceTaa %d, Reflex %d, Hudless %d",
        api->version, g_opt.taa.load(), g_opt.fsr2.load(), g_opt.stp.load(), g_opt.fsr1Taau.load(),
        g_opt.forceTaa.load(), g_opt.reflex.load(), g_opt.hudless.load());
    return api->RegisterTab(plugin, "Unity Bridge", "Unity's TAA and upscalers to OptiScaler, plus Reflex and Hudless",
                            DrawStatusTab, nullptr);
}
