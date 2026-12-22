# Unity Upscaler Bridge

Brings DLSS, FSR and XeSS to Unity games through [OptiScaler](https://github.com/optiscaler/OptiScaler), including
games that only offer TAA, or no TAA at all. On NVIDIA RTX cards it also works on its own with any ASI loader, using
DLSS directly.

OptiScaler swaps one upscaler for another, but most Unity games give it nothing to swap: they ship Unity's own TAA,
or an upscaler Unity wires up internally. This plugin finds the game's anti-aliasing step and hands it to OptiScaler,
so you can choose any upscaler OptiScaler offers.

<div align="center">
  <a href="https://discord.gg/wEyd9w4hG5"><img src="https://img.shields.io/badge/OptiScaler-blue?style=for-the-badge&logo=discord&logoColor=white&logoSize=auto&color=5865F2" alt="Discord invite"></a>
  <a href="https://github.com/cdozdil/UnityUpscalerBridge/blob/master/COMPATIBILITY.md"><img src="https://img.shields.io/badge/Supported%20games-blue?style=for-the-badge&logo=gitbook&logoColor=white&logoSize=auto" alt="Supported games"></a>
  <a href="https://github.com/cdozdil/UnityUpscalerBridge/releases"><img src="https://img.shields.io/badge/Releases-download-green?style=for-the-badge&logo=github&logoSize=auto" alt="Release"></a>
  <a href="https://github.com/cdozdil/UnityUpscalerBridge/releases"><img src="https://img.shields.io/github/downloads/cdozdil/UnityUpscalerBridge/latest/total?style=for-the-badge&logo=gitextensions&logoSize=auto&label=Total" alt="Total DL"></a>
  <a href="https://github.com/cdozdil/UnityUpscalerBridge/stargazers"><img src="https://img.shields.io/github/stars/cdozdil/UnityUpscalerBridge?style=for-the-badge&logo=githubsponsors&logoColor=white&label=S.T.A.R.S." alt="Stars"></a>
</div>


## Features

- Works with Unity's three render pipelines: HDRP, URP and the built-in pipeline (with or without Post Processing).
- DirectX 11, DirectX 12 and Vulkan.
- **Force TAA** turns TAA on in games that only offer FXAA, SMAA or MSAA, so they can use an upscaler too.
- Upscaling in URP games that have none, through a render scale setting.
- Its own tab in OptiScaler's menu: what was found in the game, what is running, and all options.
- Works without OptiScaler too: with an ASI loader on an NVIDIA RTX card, it hands the game to DLSS directly.
- Safe by design: if the upscaler can't start, the bridge steps aside and the game keeps its own anti-aliasing.
- Experimental extras: NVIDIA Reflex, and frames without the UI for OptiScaler's frame generation (Hudless).

See which games work, and how well, in the [compatibility list](COMPATIBILITY.md).

## Requirements

- A 64-bit Windows Unity game, Unity 2019 or newer. The oldest version a game is confirmed to work on is 2019.4.
  Unity 5 games can't work; the bridge's menu tab says so. To see a game's Unity version, open the Properties of
  `UnityPlayer.dll` (or of the game's `.exe` if there is none) and look at the file version on the Details tab.
- One of:
  - [OptiScaler](https://github.com/optiscaler/OptiScaler), on any graphics card: choose DLSS, FSR, XeSS or any other
    upscaler it offers. For the bridge's menu tab, an OptiScaler build from 2026-11-03 or newer; older builds still
    load the bridge, configured through its ini file.
  - An ASI loader, such as [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader), and an NVIDIA
    RTX card with a current driver: DLSS only, configured through the ini file.

## Install

### With OptiScaler

1. Install OptiScaler in the game's folder, following
   [OptiScaler's instructions](https://github.com/optiscaler/OptiScaler#installation).
2. In `OptiScaler.ini`, under `[Plugins]`, set `LoadAsiPlugins=true`.
3. Download the latest release from the [Releases](https://github.com/cdozdil/UnityUpscalerBridge/releases) page.
4. Copy `UnityUpscalerBridge.asi` and `UnityUpscalerBridge.ini` into OptiScaler's `plugins` folder:
   `<game folder>\OptiScaler\plugins\`. Create the folder if it doesn't exist.
5. Start the game and pick **TAA** (or DLSS, FSR or STP, if the game offers them) in its graphics settings.
6. Press **Insert** to open OptiScaler's menu and choose the upscaler.

If the game has no TAA option, open the bridge's tab in OptiScaler's menu and tick **Force TAA**, or set
`ForceTaa=true` in `UnityUpscalerBridge.ini`. The [compatibility list](COMPATIBILITY.md) says which setting each
tested game needs.

### With an ASI loader (NVIDIA RTX, DLSS only)

1. Install the ASI loader in the game's folder, following its instructions.
2. Download the latest release from the [Releases](https://github.com/cdozdil/UnityUpscalerBridge/releases) page and
   copy `UnityUpscalerBridge.asi` and `UnityUpscalerBridge.ini` to where the loader looks for `.asi` files (the game
   folder, or a `scripts` / `plugins` folder, depending on the loader).
3. DLSS needs `nvngx_dlss.dll` next to the game's `.exe`. Games with a DLSS option usually ship it; otherwise copy it
   from NVIDIA's [DLSS SDK](https://github.com/NVIDIA/DLSS).
4. Start the game and pick **TAA** (or DLSS, if the game offers it) in its graphics settings. Settings such as
   `ForceTaa` are changed in `UnityUpscalerBridge.ini`.

## Settings

The bridge works without changing anything. The options you're most likely to use:

| Option | What it does |
|---|---|
| Force TAA | Turns TAA on in games that don't offer it, so the upscaler has something to replace |
| URP render scale | In URP games, renders below native resolution and lets the upscaler bring it back up (1.0 is off) |
| Camera motion vectors | Rebuilds motion data in games whose own is broken (ghosting or smearing when the camera moves) |
| Reflex, Hudless | Experimental: lower latency, and UI-free frames for frame generation |

All options are in `UnityUpscalerBridge.ini`, with a comment on each, and with OptiScaler also in the bridge's tab
in its menu.
The full list: [docs/SETTINGS.md](docs/SETTINGS.md).

## Troubleshooting

- **Nothing changes:** make sure the game's TAA (or DLSS / FSR / STP) option is on, or turn on Force TAA. The bridge's
  tab in OptiScaler's menu shows what it found and why a path is off.
- **The game crashes or looks wrong:** remove `UnityUpscalerBridge.asi` from the plugins folder to get the game's own
  behaviour back, then please report it.
- **Logs:** the bridge writes `UnityUpscalerBridge.log` next to the `.asi`; OptiScaler, if used, writes
  `OptiScaler.log`.

## Reporting a game

Whether a game works or not, a report helps: [open an issue](https://github.com/cdozdil/UnityUpscalerBridge/issues/new/choose)
and pick the template that fits. Please attach `UnityUpscalerBridge.log`, and `OptiScaler.log` if you can.

If you have Python installed, `python tools/unity_probe.py --report "<game folder>"` collects the logs and what the
game is built with into one text file, with your Windows user name removed from paths.

## For developers

- How it works: [docs/DESIGN.md](docs/DESIGN.md).
- Per-game technical notes and checking a game: [docs/GAMES_TECHNICAL.md](docs/GAMES_TECHNICAL.md).
- Changes per version: [docs/CHANGELOG.md](docs/CHANGELOG.md).
- Building: Visual Studio 2022 or later with the x64 C++ tools, then run `build.bat`. It runs the self-test first
  and writes `UnityUpscalerBridge.asi`.

## License

GPL-3.0, see [LICENSE](LICENSE). Includes [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause, in
`minhook/`). Made for [OptiScaler](https://github.com/optiscaler/OptiScaler).
