# Settings

The same options appear in the bridge's tab in OptiScaler's menu (OptiScaler builds with the plugin API) and in
`UnityUpscalerBridge.ini`, whose comments describe each one.

All keys live in `UnityUpscalerBridge.ini` (section `[Plugin.UnityUpscalerBridge]`); the same keys in OptiScaler.ini's
section of that name are used when the plugin's own ini doesn't set them. `auto` means the default; a few games have
their own defaults.

| Key | Default | Meaning |
|---|---|---|
| `BridgeTaa` | true | Route TAA (HDRP, URP 14-17, PPv1, PPv2) |
| `BridgeFsr2` | true | Route HDRP's FSR 2 pass |
| `BridgeStp` | true | Route STP (HDRP, URP 17) |
| `ForceTaa` | false | Turn TAA on in URP 14-17 / PPv2 games without it (URP: MSAA off on the forced camera), or add TAA to the main camera of built-in games (not with MSAA) |
| `LimitRenderScale` | true | Punishing: Gray Raven: scenes the game renders above the output's resolution (1.33x, 1.4x) are rendered at the output's while the upscaler runs. False: as the game does |
| `UrpRenderScale` | 1.0 | URP TAA upscaling: render scale, 0.33 (1/3) - 1.0; 1.0 is off. Values like 0.67 snap to the exact ratio (1/1.5) |
| `UrpStackTaa` | true | URP 14-17: TAA also on base cameras with stacked overlay cameras, and with dynamic resolution allowed at 100% (not with STP) |
| `UrpOverlayUi` | false | URP TAA upscaling: stacked UI cameras' canvases switched to Screen Space - Overlay, drawn at output resolution (only canvases whose UI camera maps world units to pixels) |
| `CameraMotionVectors` | false | URP 17, PPv1 and PPv2 TAA, D3D11 / D3D12: every pixel's motion vectors rebuilt from depth and the camera's movement, for games whose own are wrong (URP 17: object motion is kept with `InstanceMotionVectors`, else dropped; PPv1 / PPv2: dropped) |
| `InstanceMotionVectors` | false | URP 17: objects drawn with `Graphics.RenderMeshInstanced` and no previous transform get last frame's (matched instance by instance), so URP draws their own motion; materials need a MotionVectors pass |
| `ObjectMotion` | false | D3D11 / D3D12: camera motion rebuilt from depth for every pixel, objects moving on their own keep their motion. URP 12-13 Force TAA: URP's own motion-vector pass (built for XR, never queued on desktop) is queued for the jittered camera (experimental: cut-out materials move as whole quads, shader vertex animation is not seen, transparents get camera motion only); sprites that write depth move as a whole (D3D11, perspective cameras). URP 10-11 Force TAA (no motion pass of URP's own): the bridge draws the meshes that moved since last frame with Unity's built-in `Hidden/Internal-MotionVectors` (experimental: animated characters move as a whole, by their own transform; transparents get camera motion only; COCOON: drawn right after its opaque pass, off by default). Built-in Force TAA without motion vectors from Unity: the same; where the build has no motion shader (Outer Wilds), each moving object is drawn as a number with `Hidden/Internal-Colored` and gets its motion on its own pixels, over the rebuilt camera motion (experimental, D3D11; effect volumes such as atmosphere shells and blob-shadow projectors are left out). REPLACED: the same, with its sprite characters (experimental, D3D11, off by default). PPv1 / PPv2 TAA: Unity's motion vectors where they read as an object's motion, an exact zero counting as missing (Subnautica's ocean floor). On by default for POSTAL: Brain Damaged, Subnautica and Neon White Punishing: Gray Raven: as in Outer Wilds (D3D11), skinned characters included |
| `GroundBodyMotion` | false | Built-in Force TAA without motion vectors from Unity: the camera motion rebuilt from depth is measured on the body the player stands on (planet, ship), which moves through the world. Outer Wilds only (its player controller's ground body); on by default there |
| `LateDepth` | false | URP 12-13 Force TAA, D3D11 (experimental): transparents that write depth (holograms) get camera motion and depth at their own distance, from the camera's depth buffer after they are drawn, not those of what is behind them. Glass that writes depth gets its own too. On by default for Between Horizons Demo |
| `JitterTransparents` | true | PPv1/PPv2: jitter transparents too |
| `ReactiveMask` | false | HDRP 14+: hand HDRP's mask of materials excluded from TAA to OptiScaler (DLSS bias mask, FSR / XeSS reactive mask) |
| `Fsr1ToTaau` | false | HDRP: replace FSR 1 with a temporal upscale (experimental) |
| `PpMotionVectors`, `PpDepth` | `_CameraMotionVectorsTexture`, `_CameraDepthTexture` | PPv1/PPv2 global texture names (PPv2: D3D11 only) |
| `Reflex` | false | Reflex latency markers and sleep from Unity's frame loop (D3D11 / D3D12, experimental) |
| `Hudless` | false | Copy each frame before Unity draws the UI and hand it to OptiScaler's frame generation (`Opti.Hudless`; D3D11 / D3D12, experimental) |
| `HudlessSrgb` | true | Hudless, built-in pipeline in linear colour space captured from the cameras' HDR target at the UI camera's start (Subnautica; D3D11): encoded to sRGB as Unity's final blit to the screen does; off copies it as is (dark) |
| `Logging` | true | Write `UnityUpscalerBridge.log` in the plugins folder |

## When the upscaler fails

If the upscaler can't be created, the bridge steps aside for 2 seconds and tries again; three failures in a row (or
any failure while HDRP's DLSS pass is bridged) turn it off and the game keeps its own pass. The reason is in the log and the menu tab.
