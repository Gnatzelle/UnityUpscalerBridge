# Compatibility: technical notes

The player-facing list is [COMPATIBILITY.md](../COMPATIBILITY.md). This page keeps the details used for diagnosis:
Unity version, render pipeline, scripting runtime and graphics APIs per game, and how to check a game.

## What the bridge takes over, per pipeline and API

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


Games the bridge has been run in. "Tested on" is what has been confirmed in game. "Built with" lists the graphics APIs
in the game's build: Vulkan works only when it is listed, D3D12 usually also works when only D3D11 is (`-force-d3d12`),
except where the game needs compute shaders, which Unity builds per API (NEBULOUS: HDRP fails to start on D3D12).

## Works

| Game | Unity | Pipeline | Runtime | What the bridge takes over | Tested on | Built with | Notes |
|---|---|---|---|---|---|---|---|
| House Flipper 2 | 6000.3 | HDRP 17 | IL2CPP | DLSS, TAA | D3D11 | D3D11, D3D12 | Game's DLSS option runs TND FSR3; the bridge routes it to NGX and keeps jitter on |
| Pools | 6000.0 | HDRP 17 | IL2CPP | DLSS, TND FSR, TAA | D3D11 | | |
| LEGO Builder's Journey | 2021.2 | HDRP 12 | IL2CPP | DLSS (presets listed), TAA | D3D12 | D3D12, D3D11 | The game's "FSR" is FSR 1 after TAA |
| Sons of the Forest | 2022.2 | HDRP 14 | IL2CPP | DLSS, TAA | D3D11 | | Two HDRP cameras; FSR 3 option is the game's own and is not bridged; Hudless works (0.4.3) |
| Into the Dead: Our Darkest Days | 6000.5 | HDRP 17 | IL2CPP | DLSS | D3D11, D3D12 | | HDRP builds its pipeline before the bridge loads; the bridge then builds the DLSS pass itself (0.4.7) |
| Cities: Skylines II | 2022.3 | HDRP 14 (forked) | Mono | DLSS | D3D11 | | No TAA option; DLSS at ratio 1.0 in OptiScaler gives DLAA |
| NEBULOUS: Fleet Command (demo) | 2020.3 | HDRP 10 | Mono | TAA (as DLAA) | D3D11 | D3D11 | Reflex and Hudless work (0.4.5). No D3D12: `-force-d3d12` leaves HDRP without its compute kernels (`KSampleCopy4_1_x_8` not found) |
| V Rising | 2022.3 | HDRP 14 | IL2CPP | TAA (as DLAA) | D3D11 | | DLSS compiled out of the game. `Fsr1ToTaau` upscales but blurs the game's edge effects; Reflex works (0.4.4) |
| PEAK | 6000.3 | URP 17 | Mono | STP upscaling; TAA, TAA upscaling (`ForceTaa`, render scale Native) | STP: D3D11, D3D12, Vulkan; TAA: D3D12, Vulkan | D3D12, D3D11, Vulkan | |
| Timberborn | 6000.5 | URP 17 | Mono | TAA, TAA upscaling | D3D11 | D3D11 | Needs `ForceTaa` (MSAA / FXAA / SMAA only). `-force-d3d12` fails in the game itself (water compute shader missing) |
| Shape of Dreams | 6000.0 | URP 17 (Compatibility Mode) | Mono | TAA, TAA upscaling (`ForceTaa`, `UrpStackTaa`, `UrpOverlayUi`) | D3D11 | D3D11 | `ForceTaa` and `UrpOverlayUi` on by default for it: TAA only in its developer console, UI through a stacked overlay camera. Turn the game's dynamic resolution off (it turns TAA off while it scales) |
| shapez 2 | 6000.3 | URP 17 | Mono | TAA, TAA upscaling (`ForceTaa`, `UrpStackTaa`, `CameraMotionVectors`, `InstanceMotionVectors`) | D3D11, D3D12, Vulkan | D3D11, D3D12, Vulkan | `ForceTaa`, `CameraMotionVectors` and `InstanceMotionVectors` on by default for it (off / SMAA / MSAA only; MSAA is turned off on the forced camera). URP's motion vectors are wrong on the backdrop and some decorative geometry (near 0.4, far 1e6); the bridge rebuilds them from depth (D3D11 / D3D12). The game draws its moving things without previous transforms; `InstanceMotionVectors` matches them frame to frame, so belt items, buildings and most of a train move with their own motion. Not perfect: the hub's centre portal still gets wrong motion with `InstanceMotionVectors`, and not covered are the trains' coloured panels (drawn through a per-instance buffer the game's shader reads) and the belts' scrolling surface (a texture animation). The UI renders at render scale: its camera does not fit `UrpOverlayUi` |
| Deep Rock Survivor | 6000.4 | URP 17 | IL2CPP | TAA (as DLAA), TAA upscaling | D3D11 | | Upscaling in its camera stack: the UI camera's renderer has no post-processing, so it borrows the base camera's for its final pass (0.4.7). The stacked UI goes through the upscaler too and moves with the camera (`UrpOverlayUi` helps only partly): render scale 1.0 for now |
| Dinkum | 6000.0 | URP 17 (Compatibility Mode) | Mono | TAA, TAA upscaling (`ForceTaa`, `UrpRenderScale`) | D3D11 | D3D11 | Tested with `ForceTaa`; Reflex and Hudless run. The intro's zeppelin flight (cutscene cameras at render scale 1.25, DLAA) shows hard, tile-aligned dark blocks around the zeppelin's moving shadow with OptiScaler's FSR 3.1, not with URP's own TAA (Bridge TAA unticked). Likely FSR holding the moving shadow in its history on the still ground; XeSS not tried yet. Fine after the intro |
| Neptunia Riders VS Dogoos | ? | URP 14-16 | IL2CPP | TAA (as DLAA, via `ForceTaa`) | D3D11 | | The game offers SMAA and MSAA only. Force TAA turns MSAA off before URP computes the jitter (0.4.8): dropped after it, TAA ran with no jitter. Reflex works |
| Nunholy | ? | URP 14-16 | ? | TAA (as DLAA, via `ForceTaa`) | ? | | As Neptunia Riders VS Dogoos: Force TAA on a camera with MSAA ran with no jitter until 0.4.8 turned MSAA off before URP computes it |
| Neon White | 2020.3 | URP 10 | Mono | TAA (as DLAA, the bridge's own via `ForceTaa`; `ObjectMotion`; both on by default for it) | D3D11 | D3D11 | URP 10 has no TAA, jitter or motion vectors: the bridge jitters the main camera, URP renders its depth texture, camera motion is rebuilt from depth and NGX runs before URP's post-processing (0.4.9). `ObjectMotion` (0.5.1): the bridge draws the moving meshes' motion with Unity's built-in motion shader; enemies, the replay runner and held objects move as a whole (no limb animation; the end screen's runner runs in place, so it shows only the hips' bob) |
| Darkest Dungeon II | 2022.3 | URP 14 (modified) | Mono | TAA, TAA upscaling | D3D11 | | Its URP keeps the camera's depth textures in a handle table of its own (no `m_DepthTexture` / `m_CameraDepthAttachment`): depth from `m_ActiveCameraDepthAttachment`. TAA stopped in fights (URP's `IsTemporalAAEnabled` refusing it, likely stacked overlay cameras): `UrpStackTaa` now covers URP 14's CameraData too, untested. The carriage's dust can show in the wrong place (seen while upscaling; cause not found). Force TAA also reaches a 1125x653 texture camera |
| POSTAL: Brain Damaged | 2021.3 | URP 12 | IL2CPP | TAA (as DLAA, the bridge's own via `ForceTaa`; `ObjectMotion`; both on by default for it) | D3D11 | D3D11 | IL2CPP stripped `CommandBuffer.Blit` / `CopyTexture`: their engine bindings stand in (0.4.9). The view camera `WorldCamera` has no post-processing: turned on for it. `ObjectMotion` queues URP 12's own motion-vector pass (built for XR): enemies and gibs get their own motion, kept over the rebuilt camera motion |
| Between Horizons (demo) | 2021.3 | URP 12 | IL2CPP | TAA (as DLAA, the bridge's own via `ForceTaa`; `ObjectMotion`; `LateDepth` on by default for it) | D3D11 | D3D11 | Characters are SpriteRenderers (opaque cut-out, writing depth), which URP's motion pass draws as whole quads: taken out of it, their motion goes over the rebuild by depth. Holograms (`HoloObject`, queue 2999) write depth after URP's depth texture is made: `LateDepth` reads the renderer's depth buffer (0.5.2). `Renderer.localToWorldMatrix` is stripped: matrices from the transforms |
| Prodeus | 2020.3 | Built-in | IL2CPP | TAA (as DLAA, via `ForceTaa`) | D3D11 | | IL2CPP stripped the camera getters (allowHDR, allowMSAA, orthographic), QualitySettings.antiAliasing and the RenderTexture size / format getters: engine bindings and native texture sizes stand in. Its RenderTargetIdentifier constructors are kept but set nothing (every identifier all zeros, so every blit went nowhere): detected once, then filled field by field as in TUNIC. The gameplay camera ('Player Camera') draws into a texture that the orthographic 'FinalGameCamera' shows; the menu and final cameras are orthographic with empty depth |
| COCOON | 2020.3 | URP 10 | Mono | TAA (as DLAA, the bridge's own via `ForceTaa`) | D3D11 | D3D11 | URP's post-processing source never reaches the screen: the game renders into its own buffers (`BlitRendererFeature`) and composites them in `AfterRendering`. NGX runs there on its `colorBack` with `depthBack` handed over as they are, the result copied back natively (a Unity blit or a re-bound camera target froze or flipped the screen). The view camera is the one its compositor runs for ('Main Camera', not 'Mirror Camera'); its 4x MSAA is off while Force TAA runs. Camera motion only, rebuilt from depth (URP 10 has no motion vectors): the camera is close and narrow (near 50, far 117, fov 20), so depth spans about 0.12-0.20 and looks flat. `ObjectMotion` (0.5.1, optional): the player and creatures get their own motion, drawn right after URP's opaque pass (COCOON's own view-projection, flipped by hand, is put back after; its player rig's root bone has a scale of 1.375). No upscaling yet |
| The Planet Crafter | 6000.3 | URP 17 | Mono | TAA, TAA upscaling (`ForceTaa`) | D3D11 | D3D11, D3D12 | MSAA only (8x): Force TAA turns it off on the forced camera (0.4.7). Far plane 16 000, so URP's motion is rebuilt from depth on the most distant pixels. Hudless works (Beautify ships too, but not graded after the UI as in Blue Prince) |
| Touhou Dystopian (demo) | 2022.3 | URP 14 | Mono | TAA, TAA upscaling | D3D11, D3D12 | D3D11 | `ForceTaa` on by default for it |
| Castlevania: Belmont's Curse | 2022.3 | URP 14 | IL2CPP | TAA, TAA upscaling | D3D11, D3D12 | | Needs `ForceTaa` (the game's own modes are off / SMAA) |
| ATLYSS | 2022.3 | Built-in | Mono | TAA (as DLAA, via `ForceTaa`) | D3D11 | D3D11 | `ForceTaa` on by default for it (no TAA option). No camera is tagged MainCamera: the bridge picks the screen camera drawing the most layers (main menu, character screen and gameplay). The game's MSAA is turned off while it runs |
| Frontier Hunter | 2021.3 | Built-in + PPv1 / PPv2 (both unused) | Mono | TAA (as DLAA, the bridge's own via `ForceTaa`) | D3D11 | | `ForceTaa` on by default for it. Own TAA is Livenda's CTAA (`CTAA_PC` on the MainCamera cameras), off while the bridge's runs. Menus and dialogue without a 3D camera: TAA runs on `UICamera` / `DialogueCamera` (orthographic, empty depth) |
| Kerbal Space Program | 2019.4 | Built-in | Mono | TAA (as DLAA, via `ForceTaa`) | D3D11 | D3D11, OpenGL Core | `ForceTaa` on by default for it (MSAA only). Where no camera is tagged MainCamera (main menu, map view, loading screens) the bridge picks the screen camera drawing the most layers (`Camera ScaledSpace`; `UIMainCamera` on loading screens). The game's MSAA is turned off while it runs. With the Scatterer mod, its own TAA and SMAA are turned off in memory while Force TAA runs (its TAA jitters the same camera: the image jittered and blurred, and sky motion vectors went stale); its settings file is left as it is |
| Valheim | 6000.0 | Built-in + PPv1 | Mono | TAA | D3D11, D3D12, Vulkan | D3D11, Vulkan | Game's own render scale is not bridged. `Hudless` needs that render scale off and the game at the window's resolution |
| Life is Strange: Before the Storm Remastered | 2019.4 | Built-in + PPv1 | IL2CPP | TAA (as DLAA, via `ForceTaa`) | D3D11 | D3D11 | `ForceTaa` on by default for it: turns PPv1's own TAA on (the game has no TAA option) |
| Raft | 2021.3 | Built-in + PPv1 | Mono | TAA (as DLAA, via `ForceTaa`) | D3D11 | D3D11 | `ForceTaa` on by default for it: turns PPv1's own TAA on. Reflex works |
| Contraband Police | 2022.3 | Built-in + PPv1 | IL2CPP | TAA (as DLAA, via `ForceTaa`) | D3D11 | D3D11 | Tested with `ForceTaa` on in OptiScaler's settings. Hudless and Reflex work (0.4.7) |
| R.E.P.O. | 6000.3 | Built-in + PPv2 | Mono | TAA (via `ForceTaa`) | D3D11, D3D12 | D3D11, D3D12 | `ForceTaa` on by default for it; the 128-bit screen camera keeps its own pass. The image is darker with TAA on (PPv2's own TAA too, not the bridge). No `Hudless`: the game shows its low-resolution render texture through its own screen camera, together with the HUD |
| Risk of Rain 2 | 2021.3 | Built-in + PPv2 (forked) | Mono | TAA (via `ForceTaa`) | D3D11 | | `ForceTaa` on by default for it (no TAA option). Its PPv2 replays cached command buffers until a volume changes; while TAA is on the layer is re-recorded every frame |
| The Long Dark | 6000.0 | Built-in + PPv2 (vendored) | IL2CPP | TAA | D3D11 | D3D11, OpenGL Core | Depth is poor (the TAA camera is a full-screen composite); motion vectors set by default. `Hudless` works (no `Camera.main` in-game; copied flipped from the UI camera's target, `Opti.Hudless.Flip`) |
| Viscerafest | 6000.2 | Built-in + PPv2 | IL2CPP | TAA (as DLAA) | D3D11 | | IL2CPP stripped `Camera.allCameras`: `GetAllCamerasImpl` lists the cameras, so `Hudless` finds the in-level `UI Camera` (depth 1) after `Main Camera`. No screen lookup (`RenderTexture.GetTemporary` stripped): the UI camera's bound HDR target is still captured, checked against the swap chain's buffer. The HUD canvases are Screen Space - Overlay |
| Outward: Definitive Edition | 2020.3 | Built-in + PPv2 | IL2CPP | TAA (as DLAA, via `ForceTaa`) | D3D11 | D3D11 | `SetRenderTarget(RenderTargetIdentifier)` stripped: the bridge goes through `SetRenderTargetSingle_Internal` (0.4.7). The game's render scale only stretches the TAA'd image (no upscaling). `Hudless` at full render scale only: below it the main camera draws into a texture that no screen camera shows |
| Subnautica | 2019.4 | Built-in + PPv1 | Mono | TAA (as DLAA, via `ForceTaa`) | D3D11 | D3D11, OpenGL Core | `ForceTaa` and `CameraMotionVectors` on by default for it. `ForceTaa` turns PPv1's own TAA on; `CameraMotionVectors` rebuilds camera motion from depth instead of Unity's motion vectors; creatures and other things moving on their own then get none. No `Hudless`: at the UI camera's start its target holds the scene before tonemapping and the screen still the previous frame (UI included); the legacy Tonemapping / Noise And Grain image effects and PPv1's grain run on the composite with the UI |
| Outer Wilds | 2019.4 | Built-in + PPv1 (old) | Mono | TAA (as DLAA, via `ForceTaa`) | D3D11 | D3D11 | Unity renders no motion vectors here: camera motion rebuilt from depth, relative to the planet the player stands on (`GroundBodyMotion`; both on by default for it, 0.4.8). NPCs, foliage and particles get no motion. `ObjectMotion` (0.5.1, optional, experimental): the build has no motion-vector shader (stripped), so objects moving against the planet (walking NPCs, carried props, elevators) are drawn as numbers with `Hidden/Internal-Colored` and get their motion on their own pixels; atmosphere and fog shells, the blob-shadow projector and the player's shadow-only meshes are left out. Animation in place is not seen. PPv1's own TAA is too old to take over. Reflex works |
| Bendy and the Dark Revival | 2022.3 | Built-in + PPv2 | IL2CPP | TAA (as DLAA) | D3D11 | D3D11 | `SetRenderTarget(RenderTargetIdentifier)` stripped, as in Outward (0.4.7). Hudless and Reflex work. Tested with `ForceTaa` on |
| Blue Prince | 6000.0 | Built-in + PPv2 | IL2CPP | TAA | D3D11 | | Unity 6's `CommandBuffer.IssuePluginEventAndDataInternal_Injected` (C# wrapper stripped). No `Hudless`: the last camera (`Brightness cam`) runs Beautify's grading over the whole screen after the HUD is drawn, so no graded frame without UI exists (a UI-free copy before it comes out ungraded, washed out) |
| Warhammer 40,000: Rogue Trader | 6000.0 | Owlcat Waaagh (URP fork, render graph) | Mono | TAA (as DLAA); TAA upscaling at the game's render scale (its FSR option) | D3D11 | D3D11 | Owlcat's TAA render-graph pass (`<DoTemporalAntialiasing>b__59_0`) replaced as HDRP's. Upscaling: post-processing recorded at output size into the camera's full-size colour buffer, TAA reads the scaled colour after the game's StopNaN material, the final blit's FSR 1 off (skipped where overlay cameras follow), highlight passes moved before post-processing (render-size depth). Texture mip bias one level below the game's FSR 1 bias while upscaling. Hudless: the base camera's resolve (or its colour buffer at full resolution) copied to 8 bits before the overlay / UI cameras; `UICamera(Clone)` runs its own ColorGradingLutPass and PostProcessPass after drawing the UI, so the Hudless colours differ from the final frame everywhere (kept by choice). Approach after RogueTrader_DLSS (no code taken) |
| Tormented Souls | 2020.3 | Built-in + PPv2 | IL2CPP | TAA | D3D11 | | Player report (2560x1440, NVIDIA, OptiScaler 10 dev). Before 0.5.2 the bridge took NGX from the driver's `_nvngx.dll` (OptiScaler had not caught its load): CreateFeature failed with 0xBAD0000B (no `nvngx_dlss.dll` found), the game kept its own TAA. 0.5.1 takes NGX from OptiScaler's module first |
| Atelier Resleriana RW | | URP 14 | | TAA (via `ForceTaa`, on by default for it) | | | Contributor's patch (PR #1, 0.5.2), no log. Stacked UI camera, no TAA option in the game. Before the patch Force TAA stopped working after a short while (`NoteTaaPass` was never called on URP 14-16). Upscaling not reported |
| VED | 2022.3 | URP 14 | IL2CPP | TAA (via `ForceTaa`, `UrpStackTaa`) | D3D11 | | Player report (2560x1440, NVIDIA, OptiScaler 10 dev). The game's own mode is SMAA with MSAA 8x; cameras are stacked. First scene: orthographic base camera with post-processing. Second: post-processing off on the base camera, on in overlays above it: post-processing for TAA alone (0.5.2). Upscaling not reported |
| Death Must Die | 2021.3 | URP 12-13 | Mono | TAA (as DLAA, the bridge's own via `ForceTaa`) | D3D11 | | Player report (1920x1080, RTX 3060 Ti, OptiScaler 10 dev). Orthographic view camera, supported since 0.5.2 |
| Echoes of Mystralia | 2022.3 | URP 14 | IL2CPP | TAA (via `ForceTaa`, `UrpStackTaa`) | D3D11 | | Player report (1920x1080, OptiScaler 10 dev). MSAA 2x, stacked cameras. 0.5.1 turned TAA off after 3 s (PR #1's fix is in 0.5.2). Upscaling not reported |
| Realm of Ink | 2022.3 | Built-in + PPv2 | IL2CPP | TAA (as DLAA, via `ForceTaa`) | D3D11 | | Player report (1916x1078, RTX 3060 Ti, OptiScaler 10 dev). Orthographic camera; PPv2's TAA draw came without a depth texture: the global one, or a flat one of the bridge's, is used |
| Occupy Mars: The Game | 2021.3 | Built-in + PPv2 | Mono | TAA (as DLAA) | D3D11 | | Player report with log (3840x2160, RX 9070 XT, 0.5.1, OptiScaler 10 nightly). Reflex's low latency mode turned on without errors; frame generation works per the player. Ships PPv1 too |
| GTFO | 2019.4 | Built-in + PPv2 | IL2CPP | TAA (as DLAA) | D3D11 | | PPv2's `jitter` is static (0.5.2). In game its TAA draw binds no depth buffer: the shader's inputs are logged and the global `_CameraDepthTexture` (16-bit colour) taken. Reflex works; Hudless textures created, not checked on screen; upscaling not tried |
| REPLACED | 6000.0 | Sad Cat Studios' own SRP (`ScsRenderPipeline`) | IL2CPP | TAA (as DLAA) | D3D11 | D3D11, D3D12, Vulkan | `TaaPass.Encode` (compute) is recorded as usual and NGX writes over its output. No motion vectors in the game: rebuilt from depth and `FrameRenderingParams`' matrices. TAA can be off per scene (volume settings); not run in the menu. `Hudless`: the present pass runs once more before `UIRenderPipeline.Render` |

## Reported by users (0.4.8)

Not tested here; the tester's notes as given, pipeline details unknown unless listed above.

Working: SULFUR, Hell Clock, FAR: Changing Tides, Megabonk, Untitled Goose Game, Nine Sols, The Stanley Parable: Ultra
Deluxe, Windblown, Hollow Knight: Silksong, Project Warlock II, Iron Harvest, The Rogue Prince of Persia, and (also
above) Deep Rock Survivor, Castlevania: Belmont's Curse, Shape of Dreams, Valheim (D3D11, Vulkan), Risk of Rain 2,
Outer Wilds.

Working, with notes:
- Wasteland 3: has TAA of its own. At 0.4.8 `ForceTaa` also forced it onto the UI camera's PPv2 layer and the UI
  ghosted; 0.4.9 leaves other layers alone while the game's own TAA runs (untested there).
- BALL x PIT: the HUD ghosts (drawn before TAA).
- Cult of the Lamb: transparents jitter; `JitterTransparents` off may help.
- Rogue Legacy 2: edges look worse (2D art).
- Oxygen Not Included: not recommended, the 2D art style suffers.
- Stick it to the Stickman: stutters in transitions.

Not working at 0.4.8:
- Skul, COCOON (URP 10), POSTAL: Brain Damaged, Prince of Persia: The Lost Crown (URP 12), Neon White (URP 10): URP
  before 14. 0.4.9's URP 10-13 Force TAA covers these (Neon White tested); to be retried. Skul's own log (Mono) also
  found no plugin-event / native-texture API: probably managed stripping, as Hell Clock 1.2.1 (0.5.2 uses the engine
  bindings there); to be retried.
- TUNIC, Blasphemous 2: built-in pipeline, IL2CPP stripped what built-in Force TAA needs (as Disco Elysium):
  waits for engine-binding fallbacks.
- Turbo Overkill: "weird inputs"; unclear whether the bridge (Reflex) or OptiScaler's menu input.

## Doesn't work

| Game | Unity | Pipeline | Why |
|---|---|---|---|
| Viewfinder | 2022.3 | URP 14 (modified) | No TAA option and post-processing is off on every camera; `ForceTaa` cannot help: the build has no URP camera motion-vector shader |
| Golden Light | 2021.2 | URP 12 | URP before 14 has no TAA (FXAA / SMAA only). Not tried with 0.4.9's URP 10-13 Force TAA (as Neon White), which may change that |
| DREDGE | 2021.3 | URP 12 | 32-bit game (OptiScaler and the bridge are 64-bit); URP 12 also has no TAA |
| Gunfire Reborn | 2018.4 | LWRP + PPv2 | LWRP has no TAA, jitter or motion vectors; PPv2 ships with it but its TAA never runs under LWRP. |
| Ori and the Will of the Wisps | 2018.4 | Custom SRP (Moon Studios) | Its own pipeline draws the 2.5D scene as up to 8 layers ("slices"), each with its own render target, dynamic resolution, TAA, motion vectors, FXAA and blur, then blends them into the scene: an upscaler per layer would lose the alpha the blend needs. Camera command buffers (built-in `ForceTaa`) are ignored by an SRP. Unity 2018.4 has no `GetCurrentPlayerLoopInternal` and no `RenderPipelineManager.DoRenderLoop_Internal`, so no Reflex or Hudless either |
| Solo Leveling: ARISE OVERDRIVE | 2021.3 | URP 12 (Netmarble's, URP 14 TAA backported) | The game runs MSAA, never TAA. Forced, its own `TemporalAA.ExecutePass` (called from its `NeoPostProcessPass`) throws a NullReferenceException every frame: black screen. Force TAA stays off there (no `Hidden/Universal Render Pipeline/CameraMotionVectors`; URP 12 names it `Hidden/kMotion/...`). Its `ExecutePass` takes RenderTargetIdentifiers, not RTHandles, so the URP 14-16 path could not read its textures even with TAA running. `boot.config` has `nolog=` (remove it for a Unity log) |
| The Good Life (demo) | 2020.1 | Custom SRP (White Owls, `DeferredRP`) | Deferred GBuffer pipeline ending in `Hidden/FinalPost` with FXAA (`FinalPost_BlitTex_FXAA`): no TAA, jitter or motion-vector pass to replace. Camera command buffers (built-in `ForceTaa`) are ignored by an SRP, and IL2CPP stripped what built-in Force TAA needs anyway. Reflex works |
| Tales of Berseria Remastered | 2022.3 | Custom SRP (`CustomRenderPipelineAsset`) | IL2CPP; Unity hosts the original engine (`TLSampleViewerTO12.dll`), whose D3D9-style render states appear in the C# side. Its AA options are FXAA and SMAA (`TL_Fxaa*`, `TL_Smaa*` shaders): no TAA, jitter or motion-vector pass found by name (no frame capture taken). Camera command buffers (built-in `ForceTaa`) are ignored by an SRP, and IL2CPP stripped what built-in Force TAA needs anyway. Runs D3D12; Reflex low latency mode turns on per the log |
| Lost in Random (2021) | 2020.3 | URP before 14 | IL2CPP. No TAA, jitter or motion vectors; `ForceTaa` cannot run: `Camera.projectionMatrix` / `nonJitteredProjectionMatrix` setters and getters, `worldToCameraMatrix` and `ResetProjectionMatrix` not found (stripped?). From a player's log (issue #3, Proton, RX 9060 XT). Closes at start there: with an OptiScaler nightly on a glibc "double free" right after `amdxc64.dll` loads, later also without the bridge; with OptiScaler 0.9.5 after its window shows, when the bridge is loaded (cause not found). Not pursued |
| Motorsport Manager | 5.3 (a player's: 5.5) | Built-in | Legacy Mono (`MM_Data\Mono\mono.dll`, not `mono-2.0-bdwgc.dll`): the bridge stops at start ("this game's Unity is too old"); its Mono path also needs the newer profiler API (`mono_profiler_create`). The game's AA toggle only sets `Antialiasing.DisableAA` (Standard Assets FXAA / NFAA / DLAA effect); Cinematic Effects SMAA and an SSAA plugin ship unused by its code. No TAA, and Unity 5.3 has no camera motion vectors. Not pursued |
| Cities Skylines | 5.6 | Built-in | Legacy Mono (`Cities_Data\Mono\mono.dll`), as Motorsport Manager. 0.5.1's first release crashed at start: `ColossalNative.dll` invokes managed code through the bridge's `runtime_invoke`, whose Mono exports were never loaded (issue #5) |
| The Last Campfire | 2018.4 | Built-in + PPv1 | `m_GraphicsAPIs` lists OpenGL Core only: OptiScaler hooks D3D11 / D3D12 / Vulkan, and `-force-d3d11` cannot pick an API whose shaders are not in the build (that run quit after 2.7 s, before Unity loaded its plugins). The earlier "runs D3D12" report was likely another build |

## Gaps

- Not tested: HDRP on Vulkan (no HDRP game here has Vulkan in its build).
- Not tested: URP 14-16 TAA on Vulkan; built-in pipeline `ForceTaa` (no post-processing stack) on D3D12 or Vulkan;
  `ReactiveMask` with a game whose materials use the flag.
- Not supported yet: Post Processing v2 on Vulkan.

## Checking a game

Before downloading a game for a test, the Unity version and pipeline are often on its PCGamingWiki or SteamDB page.
Once installed, this tells what it is built with, without running it: Unity version, 32/64-bit, Mono / IL2CPP,
render pipeline, post-processing stack, which TAA the bridge can take over, graphics APIs, known troublemakers
(Beautify, `nolog=` in `boot.config`) and a verdict in the bridge's terms:

```
python tools/unity_probe.py "<game folder>"
```

It reads names from the game's files only: whether a hook really fires (a stripped method, an inlined call) shows in
the bridge's log. For a remote report, run the game once with the bridge, then:

```
python tools/unity_probe.py --report "<game folder>" [--find <name> ...]
```

That writes `<game>_bridge_report.txt` (a few hundred lines) to send: the above, which engine bindings `UnityPlayer.dll`
has (renamed or stripped ones show), the bridge's and OptiScaler's last session with repeats dropped, the game's own
`Player.log` header and errors (with stack traces), and the settings changed from `auto`. `--find` lists every shipped
name containing a word (and, on Mono, which DLLs have it). User profile paths are replaced by `%USERPROFILE%`. One
file, Python 3 only.

The bridge's log (`UnityUpscalerBridge.log` in the plugins folder) names the pipeline, runtime, graphics API and every
pass it hooked or skipped.
