# UnityUpscalerBridge

An [OptiScaler](https://github.com/optiscaler/OptiScaler) plugin (`.asi`) that hands a Unity game's own temporal
anti-aliasing / upscaling pass to NGX, so OptiScaler can replace it with DLSS, FSR, XeSS or any upscaler it offers.

It hooks the render pipeline's generic passes by name (IL2CPP and Mono, no per-build offsets), feeds NGX the pass's
colour, depth, motion vectors, jitter and exposure, and writes the result back where the game expects it. Anything it
cannot handle is left to the game.

## What it bridges

| Pipeline | Pass | D3D11 | D3D12 | Vulkan |
|---|---|---|---|---|
| HDRP 12-17 | DLSS, FSR 2, STP, TAA (as DLAA) | yes | yes | untested |
| HDRP 10 (render graph) | TAA (as DLAA) | yes | untested | untested |
| URP 17 (Unity 6) | STP upscaling | yes | yes | yes |
| URP 14-17 | TAA (as DLAA) | yes | yes | yes (URP 17; URP 14-16 untested) |
| URP 14-16 | TAA upscaling (`UrpRenderScale`) | yes | yes | untested |
| URP 17 | TAA upscaling (`UrpRenderScale`) | yes | yes | yes |
| URP 17, Compatibility Mode (render graph off) | TAA (as DLAA), TAA upscaling (`UrpRenderScale`) | yes | untested | untested |
| Built-in + Post Processing v1 | TAA | yes | yes | yes |
| Built-in + Post Processing v2 | TAA | yes | yes | no |
| Built-in, no post-processing stack | TAA of the bridge's own (`ForceTaa`, main camera) | yes | yes | yes |

`ForceTaa` turns TAA on in URP 14-17 and PPv2 games that don't offer it, so the bridge has a pass to take over. In
built-in pipeline games with no post-processing stack it adds TAA of its own to the main camera (jitter, motion vectors,
the upscaler in place of a TAA shader; untested).

URP turns TAA off on a camera with overlay cameras stacked on it; `UrpStackTaa` lets it run there (URP 17). When TAA
upscales, stacked overlay cameras render at the render scale too; `UrpOverlayUi` moves their UI canvases to Screen
Space - Overlay so the UI stays at output resolution (opt-in: it suits games whose UI camera maps world units to pixels).

## Install

1. Install OptiScaler in the game folder with `LoadAsiPlugins=true`.
2. Copy `UnityUpscalerBridge.asi` and `UnityUpscalerBridge.ini` to OptiScaler's `plugins` folder.
3. Start the game and pick the game's TAA / DLSS / FSR / STP option. Choose the upscaler in OptiScaler's menu.

With an OptiScaler build that has the plugin API (master from 2026-11-03 on), the bridge adds its own tab to
OptiScaler's menu (status, inputs, options). Without it, the bridge still runs and reads its options from the ini.
Earlier plugin-API test builds lay the API out differently: use bridge 0.3.8 with those.

## Settings

All keys live in `UnityUpscalerBridge.ini` (section `[Plugin.UnityUpscalerBridge]`); the same keys in OptiScaler.ini's
section of that name are used when the plugin's own ini doesn't set them. `auto` means the default; a few games have
their own defaults.

| Key | Default | Meaning |
|---|---|---|
| `BridgeTaa` | true | Route TAA (HDRP, URP 14-17, PPv1, PPv2) |
| `BridgeFsr2` | true | Route HDRP's FSR 2 pass |
| `BridgeStp` | true | Route STP (HDRP, URP 17) |
| `ForceTaa` | false | Turn TAA on in URP 14-17 / PPv2 games without it (URP: MSAA off on the forced camera), or add TAA to the main camera of built-in games (not with MSAA) |
| `UrpRenderScale` | 1.0 | URP TAA upscaling: render scale, 0.33 (1/3) - 1.0; 1.0 is off. Values like 0.67 snap to the exact ratio (1/1.5) |
| `UrpStackTaa` | true | URP 17: TAA also on base cameras with stacked overlay cameras, and with dynamic resolution allowed at 100% (not with STP) |
| `UrpOverlayUi` | false | URP TAA upscaling: stacked UI cameras' canvases switched to Screen Space - Overlay, drawn at output resolution (only canvases whose UI camera maps world units to pixels) |
| `CameraMotionVectors` | false | URP 17, PPv1 and PPv2 TAA, D3D11 / D3D12: every pixel's motion vectors rebuilt from depth and the camera's movement, for games whose own are wrong (URP 17: object motion is kept with `InstanceMotionVectors`, else dropped; PPv1 / PPv2: dropped) |
| `InstanceMotionVectors` | false | URP 17: objects drawn with `Graphics.RenderMeshInstanced` and no previous transform get last frame's (matched instance by instance), so URP draws their own motion; materials need a MotionVectors pass |
| `GroundBodyMotion` | false | Built-in Force TAA without motion vectors from Unity: the camera motion rebuilt from depth is measured on the body the player stands on (planet, ship), which moves through the world. Outer Wilds only (its player controller's ground body); on by default there |
| `JitterTransparents` | true | PPv1/PPv2: jitter transparents too |
| `ReactiveMask` | false | HDRP 14+: hand HDRP's mask of materials excluded from TAA to OptiScaler (DLSS bias mask, FSR / XeSS reactive mask) |
| `Fsr1ToTaau` | false | HDRP: replace FSR 1 with a temporal upscale (experimental) |
| `PpMotionVectors`, `PpDepth` | `_CameraMotionVectorsTexture`, `_CameraDepthTexture` | PPv1/PPv2 global texture names (PPv2: D3D11 only) |
| `Reflex` | false | Reflex latency markers and sleep from Unity's frame loop (D3D11 / D3D12, experimental) |
| `Hudless` | false | Copy each frame before Unity draws the UI and hand it to OptiScaler's frame generation (`Opti.Hudless`; D3D11 / D3D12, experimental) |
| `Logging` | true | Write `UnityUpscalerBridge.log` in the plugins folder |

## Safety

If the upscaler can't be created, the bridge steps aside for 2 seconds and tries again; three failures in a row (or
any failure while HDRP's DLSS pass is bridged) turn it off and the game keeps its own pass. The reason is in the log and the menu tab.

## Tested games

HDRP: House Flipper 2, Pools, LEGO Builder's Journey, Sons of the Forest, Cities: Skylines II, V Rising, NEBULOUS: Fleet Command (demo).
URP: PEAK, Timberborn, The Planet Crafter, Neon White, Dinkum, Deep Rock Survivor, Neptunia Riders VS Dogoos, Nunholy, Touhou Dystopian, Castlevania: Belmont's Curse, Shape of Dreams, shapez 2. Post Processing v1/v2: Valheim, Raft, Subnautica, R.E.P.O., Risk of Rain 2, The Long Dark. Built-in, no post-processing stack: ATLYSS, Kerbal Space Program.
Details, games that don't work, and how to check a game's graphics APIs: [COMPATIBILITY.md](COMPATIBILITY.md).

## Build

Visual Studio 2022 or later (x64 C++ tools): run `build.bat`. It builds and runs `selftest.exe` first (the pure rules in `pure.h`),
then `UnityUpscalerBridge.asi`. MinHook is vendored in `minhook/`.

## Changelog

See [docs/CHANGELOG.md](docs/CHANGELOG.md).
