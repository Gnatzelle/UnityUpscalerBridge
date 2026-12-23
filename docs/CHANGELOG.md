# Changelog

**0.5.2**
- REPLACED (Sad Cat Studios' own render pipeline): its TAA goes to the upscaler, at native resolution (DLAA). The game
  has no motion vectors; camera motion is rebuilt from depth, as the game's own TAA does (tested on D3D11). `Hudless`:
  the game's present pass runs once more before its UI is drawn, and the screen is copied then.
  `ObjectMotion` (experimental, off by default, D3D11): moving meshes and the characters, which are sprites, get their
  own motion as a whole; a sprite's pixels are found by depth, on its plane. A sprite animated in place gets none.
- `ObjectMotion` on URP 12-13 Force TAA (D3D11): sprites that write depth (Between Horizons' characters) get their own
  motion as a whole; URP's motion pass drew them as boxes. An animation in place gets none; transparent sprites and
  orthographic cameras are left out. Works in game.
- `LateDepth` (new, experimental; URP 12-13 Force TAA, D3D11): transparents that write depth (Between Horizons'
  holograms) get camera motion at their own depth, not that of what is behind them. On by default for its demo only.
- Unity 6 IL2CPP games: no crash when the bridge frees one of its object handles (textures remade at a new resolution,
  `ObjectMotion`'s object list); they are 64-bit there and were cut to 32.
- URP 17 Force TAA: a base camera with post-processing off under an overlay camera that runs it (Nuclear Option:
  `postProcessingRenderer` on `Main Camera`) gets post-processing for TAA alone, with no volumes reaching it, so the
  overlay's effects are not applied twice. TAA and TAA upscaling then work there.
- The same on URP 14-16 (VED: its second scene; a player reports it working).
- URP 14-16 Force TAA no longer stops after a short while (Atelier Resleriana RW, Force TAA on by default for it;
  contributed in PR #1): its TAA pass was never noted as run. Echoes of Mystralia works with it too (player report).
- URP 10-13 Force TAA runs on orthographic (2D, isometric) cameras too, where it was left off (Death Must Die; a
  player reports it working). The motion rebuild from depth now handles them on every path: on built-in
  Force TAA without Unity's motion vectors they got wrong motion.
- Mono games whose build was stripped of Unity's C# wrappers no longer stop at "plugin-event / native-texture API is
  missing" (Hell Clock 1.2.1, from a player's log; maybe Skul): the engine bindings behind them are used, as on IL2CPP.
  Mono looks one up for a method only, so it is asked with a renamed copy of another method of the class. Tested on
  the Mono runtimes of five games with a stand-in for the stripped assembly; works in Hell Clock.
- PPv2 on Mono games without `SetRenderTarget(RenderTargetIdentifier)` (Hell Clock 1.2.1, stripped too): the method it
  calls is used, as on IL2CPP; it was refused for not being compiled yet. Force TAA on by default for Hell Clock
  (a player reports it working).
- PPv2 on D3D11: an orthographic camera's frame without any depth texture gets a flat one of the bridge's instead of
  skipping the upscaler (Realm of Ink ran for about a second; a player reports it working).
- Vulkan: a camera with HDR off (8-bit sRGB) no longer switches the bridge off for the rest of the session (Nuclear
  Option, from a player's log: after five minutes). Colour and output go through UNORM copies, as sRGB images cannot be
  written by the upscaler. A texture Vulkan cannot hand over pauses the bridge for 2 s, the third time for good. Tested
  on a GPU with Vulkan's validation layers; works in game (player report).
- Mono games whose first managed call comes before Unity's core module is loaded no longer stop at "plugin-event /
  native-texture API is missing" (Nuclear Option, some launches): the bridge waits for it, up to a minute.
- Force TAA works on HDRP too (Tainted Grail: no TAA option in the game; not yet tried in game). Cameras that draw into
  a texture, or have motion vectors or anti-aliasing off in their frame settings, keep their own mode.
- URP 17 Force TAA leaves orthographic cameras that draw into a texture alone (Nuclear Option's cockpit screens).
- URP Force TAA (14-17) also leaves a camera alone that draws into a texture under half the view's size while the view
  runs TAA (Nuclear Option's targeting screen, 360x240): each opening made an upscaler for it, which stalled the game for
  about 0.5 s, and freeing it 5 s after it closed for about 1 s (a player's log: 58 times in 80 minutes).
- The URP camera log line names each camera.
- Built-in Force TAA runs in games that ship Post Processing v2 without using it (Frontier Hunter; works in
  game); it stays out once a PPv2 layer renders. Livenda's CTAA, that game's own TAA, is off on the camera it runs on.
  Force TAA on by default for Frontier Hunter.
- Unity 5 games no longer crash at start (Motorsport Manager, Unity 5.5): Unity's plugin interfaces are looked up
  the way every Unity version offers.
- Unity 5 games whose own plugin looks up `mono_runtime_invoke` no longer crash at start (Cities Skylines, Unity 5.6,
  issue #5): the bridge answered the lookup without having loaded that Mono. Unity 5 stays unsupported.
- Games on Unity's old Mono runtime (Unity 5) are reported as too old, at once instead of after a minute as "not a Unity
  IL2CPP or Mono game"; the README says which Unity versions work.
- Wine/Proton: Unity's lookups are watched through `GetProcAddress` (Wine has no `GetProcAddressForCaller`), so
  `runtime_invoke` needs no inline hook there and Unity's plugin interfaces are captured as on Windows (a player
  reports The Eternal Die still working with it). The log says when the inline hook is used.
- The compatibility summary no longer scans the loaded modules for Unity's interfaces before the render pipeline is
  found. It does not fix Lost in Random on Proton (issue #3), which later also failed to start without the bridge.
- A camera's upscaler context is freed 5 s after the camera stops rendering, instead of when 8 cameras have
  passed (Dawn of War 4: each scene's new camera kept the previous one's alive, filling video memory).
- PPv2 with a static `jitter` (GTFO) reads it as such; the jitter was read off the object's header (stuck, huge).
  A PPv2 TAA draw without depth logs the textures its shader reads, once per camera, and takes the global depth
  texture instead (GTFO in game: a 16-bit colour `_CameraDepthTexture`).
- NGX is taken from OptiScaler's own module first (Tormented Souls: OptiScaler did not catch the bridge's
  `_nvngx.dll` load, the NVIDIA driver's came back and DLSS creation failed with 0xBAD0000B).

**0.5.1**
- `ObjectMotion` on URP 10-11 Force TAA (Neon White; experimental): URP 10 draws no motion vectors, so the bridge
  draws the meshes that moved since last frame with Unity's built-in motion shader, depth-tested against the scene;
  their motion is kept over the rebuilt camera motion. Skinned meshes move as a whole by their own transform (drawn
  with their root bone's position and rotation; their animation is not seen), transparents get camera motion only.
  Force TAA and `ObjectMotion` on by default for Neon White.
- `ObjectMotion` on built-in Force TAA without motion vectors from Unity (Outer Wilds; experimental, off by default):
  the same objects, measured relative to the ground body. Outer Wilds' build has no motion shader: each mover is drawn
  with `Hidden/Internal-Colored` as a number into a texture of ours (depth-tested), and right after the rebuild its
  motion, per point from depth, is written on its own pixels (`boxmotion.hlsl`, D3D11). Effect volumes are left out
  (shells around the camera, shadow-only and shadowless meshes). Only visible renderers within 200 m are followed
  (Outer Wilds keeps 37 000 loaded).
- `ObjectMotion` on COCOON (optional): the movers are drawn right after URP's opaque pass, with the camera's
  view-projection, and COCOON's own (flipped by hand) put back after; handed to its compositor's rebuild.

**0.5.0**
- Warhammer 40,000: Rogue Trader (Owlcat's Waaagh pipeline, a URP fork): its TAA goes to the upscaler, at native
  resolution or upscaled from the game's own render scale (its FSR option). Post-processing then runs at output size,
  the game's FSR 1 upscale is off and the texture mip bias goes one level lower. `Hudless` captures the frame before
  the UI cameras; the UI camera grades the whole screen afterwards, so its colours differ slightly.
- A stripped IL2CPP method without code counts as missing: its engine binding is used instead (no read through a null
  pointer at install).
- Source restructured (postprocessing.cpp split per path), OptiScaler's code style, design notes in `docs/DESIGN.md`;
  GPL-3.0 license.
- NGX starts through `Init_Ext` on D3D11 / D3D12 and `Init_Ext2` on Vulkan, with no feature info (the game folder
  is no longer passed as a search path): the plain `Init` call crashed with NVIDIA's own driver (D3D11 / D3D12 not yet
  confirmed on NVIDIA hardware).
- Viscerafest works, with `Hudless`. Built-in `Hudless`: where IL2CPP stripped `Camera.allCameras` the cameras come
  from `GetAllCamerasImpl` (only `Camera.main` was seen and the capture held the UI); at a UI camera's start its bound
  target is copied also when Unity's screen can't be looked up (the swap chain's buffer had the previous frame, UI
  included). Each camera and root canvas (render mode, camera) is logged once.
- Built-in `Hudless`: a screen camera drawn after `Camera.main` without the UI layer counts as the scene (Turbo
  Overkill's weapon camera, with image effects of its own); cameras drawn after the UI camera are skipped; a capture
  from a linear-space game's HDR target is encoded to sRGB as Unity's final blit does (`HudlessSrgb`, Subnautica).
- `ObjectMotion` (new): over the camera motion rebuilt from depth, objects moving on their own keep their own motion.
  URP 12-13 Force TAA: URP's motion-vector pass (built for XR) is queued with its jitter taken off; PPv1 / PPv2: Unity's
  motion vectors, an exact zero counting as missing. On by default for POSTAL: Brain Damaged and Subnautica; POSTAL
  also gets Force TAA by default (no TAA option of its own). The D3D11 rebuild unbinds render targets first (its inputs
  read as 0 while still bound).
- Built-in TAA on IL2CPP builds that stripped what it uses (TUNIC, Prodeus): camera getters and projection setters,
  `QualitySettings.antiAliasing`, `Graphics.ExecuteCommandBuffer`, `RenderTexture.enableRandomWrite` and
  `CommandBuffer.Blit(Texture, RenderTargetIdentifier)` through their engine bindings; texture sizes read from the
  native textures without the `RenderTexture` getters; a `RenderTargetIdentifier` filled field by field when its
  constructors are stripped or set nothing. Everything missing is named in one log line.
- Built-in TAA: `Camera.main` drawing into a texture is still the view (TUNIC). Orthographic cameras give FSR a narrow,
  distant perspective stand-in whose depth is almost linear like theirs (TUNIC; checked by selftest).
- COCOON works (Force TAA, DLAA): the upscale runs in its compositor (`BlitRendererFeature.AfterRendering`) on its
  colour buffer and depth, and the result comes back by a native copy; its 4x MSAA is off while Force TAA runs. URP
  10-13 view camera: a tie goes to the camera rendered later, whose image stays on screen.
- Darkest Dungeon II: depth from the active depth attachment when URP 14's depth fields are missing; `UrpStackTaa` also
  on URP 14-16's camera data.
- Diagnosis: the depth input's range and the colour input's content logged once per camera at evaluation 120 (D3D11);
  built-in TAA logs each camera's projection.
- `tools/unity_probe.py`: a build with no D3D11 / D3D12 / Vulkan is reported as not compatible (The Last Campfire,
  OpenGL only); `ObjectMotion` is named for URP 12-13.

**0.4.9**
- URP 10-13 (no TAA, jitter or motion vectors of URP's own; Neon White, URP 10): the bridge's own TAA through
  `ForceTaa`. The view camera (of the game cameras drawing to the screen, the one with the most layers last frame,
  MainCamera breaking a tie; the tag alone picked an off-screen camera in COCOON) has its projection jittered right before `InitializeCameraData` (which copies it) and given
  back at `EndCameraRendering`; the camera data then asks for `_CameraDepthTexture` and its own FXAA / SMAA is off.
  At `PostProcessPass.Execute` the source and depth are blitted into textures of ours, camera motion is rebuilt from
  depth (shared with PPv1 / PPv2's `CameraMotionVectors`), NGX runs as DLAA and its result is blitted back, before
  bloom and grading. A view camera without post-processing gets it turned on when its renderer has the pass (with no
  effects of the game's own it changes little; COCOON). Perspective only (the rebuild; 2D orthographic cameras are
  left alone); every game camera, and why one is left alone, is logged once; D3D11 / D3D12. `PostProcessPass.m_Source` read as a `RenderTargetHandle` (URP 10) or a
  `RenderTargetIdentifier`, whichever the build has; what IL2CPP stripped is named in the log.
- OptiScaler tab: URP 10-13 TAA listed among the passes, with Force TAA / Bridge TAA for it; there the camera motion
  line is a status note (URP before 14 renders no motion vectors, the rebuild is the only motion), not a toggle. The
  Cameras line fits one row: the reactive mask is named only when used.
- PPv2 Force TAA leaves the other layers alone while one runs the game's own TAA: forced onto its UI camera's layer,
  the UI ghosted (Wasteland 3, which has TAA of its own). Games without TAA of their own are forced as before.
- IL2CPP builds that stripped `CommandBuffer.Blit(RenderTargetIdentifier, RenderTargetIdentifier)` / `CopyTexture`
  (POSTAL: Brain Damaged): the bridge's texture copies call the engine bindings behind them (`Blit_Identifier_Injected`,
  `CopyTexture_Internal`) with the arguments the C# wrappers pass, read from Unity's C# reference source for 2020.3 and
  2021.3; other Unity versions are not guessed. The log's first line names the Unity version (`UnityPlayer.dll`).
- `tools/unity_probe.py`: what a Unity game is built with, from its files; `--report` writes one text file for a
  remote diagnosis (engine bindings, the bridge's / OptiScaler's last session, the game's Player.log errors).

**0.4.8**
- URP 14-16 Force TAA on a camera with MSAA: MSAA is turned off before `InitializeAdditionalCameraData`, which computes
  the jitter only while `IsTemporalAAEnabled` (one sample). Turned off after it, TAA ran with no jitter (Neptunia Riders
  VS Dogoos, MSAA 2x; Nunholy). A camera left without post-processing gets its MSAA back with its own mode.
- `CameraMotionVectors` also for PPv1 TAA (Subnautica): camera motion rebuilt from depth, as built-in TAA's
  (matrices taken once PPv1 has jittered the camera; the rebuild runs in its GL event, before NGX). Objects moving on
  their own get none. Subnautica: `ForceTaa` and `CameraMotionVectors` on by default. Also for PPv2 TAA (untested in a game): matrices taken while PPv2 records its TAA, the rebuild
  between its captured inputs and NGX (D3D11) or on the copies (D3D12).
- Unity 6 IL2CPP with `CommandBuffer.IssuePluginEventAndData` stripped: the engine binding is
  `IssuePluginEventAndDataInternal_Injected`, called with the command buffer's `m_Ptr` (Blue Prince).
- Built-in Force TAA in a game whose cameras never get Unity's motion vectors (Outer Wilds, Unity 2019.4: the global
  stays on a destroyed texture even with `depthTextureMode` asking for them): camera motion is rebuilt from depth, as
  URP's `CameraMotionVectors` (shared `FillRebuild`, D3D11 / D3D12). Depth was rendered jittered, so positions come back
  through the jittered projection and last frame's projection gets the same jitter (a still camera got the jitter as
  motion). Objects moving on their own (NPCs, foliage, particles) get none.
- `GroundBodyMotion` (on by default for Outer Wilds, with `ForceTaa`): that rebuilt motion is measured on the body the
  player stands on (`Locator.GetPlayerController().GetGroundBody()`, in the air the last one). The planet moves through
  Unity's world, so standing still read as motion of every pixel, changing with the physics step (flicker).
- Built-in Force TAA turns itself off per camera, not for the session: a menu camera without motion vectors no longer
  keeps it off for the gameplay camera. The log names the camera.
- The log lists, once per source, the textures as OptiScaler gets them (format, size, bind flags), resolved on the
  render thread.
- OptiScaler tab: options and passes a game cannot use are left out instead of greyed out; the working status
  line is split in two (pass, then sizes, API and pipeline); the first box is captioned with the version.

**0.4.7**
- Built-in Force TAA: a scene change could crash the game (Kerbal Space Program, main menu after Settings).
  `Resources.UnloadUnusedAssets` destroyed the bridge's own textures, which only a GC handle held; reading one then
  threw through the bridge. They are now kept (`HideFlags.DontUnloadUnusedAsset`), and textures, globals and cameras
  destroyed since the last frame are checked before use.
- Mono: a game froze at startup on some launches (ATLYSS). The bridge looks for free memory near each method Mono
  compiles, to keep for a hook's trampoline; when there was none (JIT code inside the GC heap), it searched again for
  every method compiled, on the game's main thread. A search that finds nothing is now remembered.
- Built-in Force TAA without `Camera.main` (no camera tagged MainCamera): the screen camera that drew the most layers
  last frame is the one jittered. Every camera rendered meanwhile is logged once (name, size, depth, clear flags,
  culling mask, screen or texture).
- Built-in Force TAA turns MSAA off (`QualitySettings.antiAliasing`) while it runs, and puts the game's value back when
  it stops.
- Built-in Force TAA on a camera drawing to the screen: the image was upside down, and its colour upside down against
  depth and motion vectors. The copy from the screen into the bridge's texture is flipped, so all three line up.
- ATLYSS: `ForceTaa` on by default.
- LWRP (Unity 2018-2019) is reported as not compatible (no TAA, jitter or motion vectors), not as Post Processing v2
  waiting for TAA (Gunfire Reborn).
- Raft: `ForceTaa` on by default.
- HDRP 17 DLSS on a non-NVIDIA GPU when HDRP built its pipeline before the bridge's hooks: `DLSSPass.Create` ran
  Unity's own NVIDIA check (not through the hooked `SetupFeature`) and returned null, so picking DLSS only jittered the
  image. The bridge now builds the pass itself (Into the Dead: Our Darkest Days).
- URP 17 TAA upscaling in a camera stack whose last camera's renderer has no post-processing (a UI camera): URP
  skipped its final pass there, so the low-res frame went out through the plain final blit, without AA. That renderer
  now borrows the base camera's post-processing for its final pass, while the bridge upscales. The stacked UI goes
  through the upscaler too (moves with the camera); `UrpOverlayUi` helps only partly (Deep Rock Survivor). Also with
  Unity 6.3's URP, whose renderer keeps it as `m_PostProcessPassRenderGraph` (shapez 2).
- PPv2 TAA when the build stripped `CommandBuffer.SetRenderTarget(RenderTargetIdentifier)`: the path was off; it now
  calls `SetRenderTargetSingle_Internal` (what that overload runs) instead (Outward). The "PPv2 TAA API changed" log line
  names what is missing.
- Kerbal Space Program: `ForceTaa` on by default. With the Scatterer mod, its own TAA and SMAA are turned off for each
  scene while Force TAA runs: its TAA jitters the same camera, so the image jittered and blurred under the upscaler and
  its motion vectors went stale in the sky. Its settings file is not changed (the values it was loaded with are back
  before Scatterer compares them with the file). The menu tab says which state applies.
- URP Force TAA turns MSAA off on the cameras it forces (TAA cannot run with it); before, a camera with MSAA kept its
  own mode, so games that default to MSAA needed it turned off by hand.
- URP 17 stacked-camera TAA: the TAA history no longer resets every frame on a stack with two or more overlay cameras
  (they advanced the base camera's history, and URP freed it).
- Mono: with no render pipeline found after 30 s, the bridge waits until the game has run frames for 3 s (up to 3
  minutes) before settling on the built-in pipeline; a slow first load (shapez 2's shader preload) loaded URP too late.
- URP 17 stacked-camera TAA: its check that a TAA pass follows also counts about 60 frames, not only 3 s, so a long
  stall on the first upscaled frame no longer turns it off for the session (shapez 2 on D3D12).
- URP 17, D3D11 / D3D12: NGX gets the TAA pass's depth and motion vectors from textures of the bridge's own, copied
  while they are current. An upscaling stack reaches NGX only in its last camera, after the render graph has handed
  those pooled textures to the overlay cameras, which cleared the depth (shapez 2: all 0).
- URP 17, D3D11 / D3D12: camera motion vectors rebuilt from depth (`mvrebuild.hlsl`, compiled by `build.bat` with
  `fxc`). URP reconstructs a pixel's position through the inverse of the whole view-projection, which falls apart when
  the far plane is millions of times the near one: a still camera got motion of thousands of pixels on distant
  geometry. The rebuild takes the view position from depth, the camera's own motion between the two frames (in
  double) and the previous projection. For the most distant pixels (depth below 1e-6) of cameras whose far plane is
  1e5 times the near one, or for every pixel with `CameraMotionVectors`. Not on Vulkan.
- `UrpOverlayUi` leaves a canvas alone when its UI camera does not map world units to pixels (an orthographic size of
  half the screen height): shapez 2's HUD, built for a size-5 camera, disappeared as Screen Space - Overlay.
- `runtime_invoke` is watched by answering Unity's own `GetProcAddress` lookup of it, so no trampoline is needed near
  the scripting runtime; MinHook found no free memory within reach of Mono's module on some shapez 2 launches and the
  bridge stood down. The inline hook stays for runtimes looked up before the bridge loads.
- `InstanceMotionVectors` (off by default): object motion for instanced draws that carry no previous transform.
  `Graphics.Internal_RenderMeshInstanced` gets {objectToWorld, prevObjectToWorld} pairs and Object motion mode, the
  previous matrix from last frame's instance of the same mesh, material and submesh: the one nearest to where its last
  motion puts it (within 1.5 units, also closest in rotation and scale, the same index on a tie), else where it is now
  less its camera's movement (backdrops that travel with the camera), else the one at the same index (within 12).
  Anything that stood still last frame may move at most 0.25 units (a new belt piece took its neighbour's position).
  Only materials with a MotionVectors pass. With `CameraMotionVectors` the rebuild keeps URP's value where it differs
  from the camera motion by 0.05-256 pixels (an object moving).
- shapez 2: `ForceTaa`, `CameraMotionVectors` and `InstanceMotionVectors` on by default.

**0.4.6**
- URP 17 in Compatibility Mode (render graph off, Unity 6.0): TAA and TAA upscaling through URP's non-render-graph
  passes (`TemporalAA.ExecutePass`, the final pass's EASU blit), as in URP 14-16 (Shape of Dreams, Mono, D3D11).
- URP 17 Force TAA: Unity 6.0's four-parameter `CreateCameraData` is hooked too.
- `UrpStackTaa` (on by default): TAA on a base camera with overlay cameras stacked on it, which URP turns off, and with
  dynamic resolution allowed while it stays at 100%. Not with STP. Off for the session if no TAA pass follows. URP's
  warning about the stacked overlay cameras is silenced while it is on.
- `UrpOverlayUi` (off by default, on for Shape of Dreams): while TAA upscales, UI canvases drawn by a stacked overlay
  camera are switched to Screen Space - Overlay, so URP draws them at output resolution after the upscale.
- `build.bat` finds Visual Studio versions other than 2022 through vswhere.
- Risk of Rain 2: `ForceTaa` on by default. Its PPv2 replays cached command buffers until a volume changes; while TAA
  is on, the layer is re-recorded every frame, so forced TAA starts at once and the jitter and history reset advance.

**0.4.5**
- HDRP 10 (Unity 2020.3) TAA, render-graph path, as DLAA (NEBULOUS: Fleet Command demo, Mono, D3D11).
- Reflex / Hudless: engine calls (`Time.frameCount`, the player loop) only from Unity's `Start` / `Update` /
  `LateUpdate` / `FixedUpdate` invokes. Other invokes crashed while Unity loaded its managers, or made Mono exit when
  the game's log handler reported an exception (NEBULOUS: Fleet Command).

**0.4.4**
- Player loop: the steps Reflex / Hudless add take their parent phase's type, not their neighbour's. Typed like
  Unity's own wait / present steps they made Unity present without waiting: a fatal "Couldn't switch to requested
  monitor resolution" at startup, or a black screen (V Rising). They also go in only after Unity's first 60 frames.
- Player loop: left alone when Reflex and Hudless are both off (the hook on the game's `SetPlayerLoop` added the steps
  regardless).

**0.4.3**
- Hudless, IL2CPP: when no hooked `ScriptableRenderContext.Submit` runs in the render loop (IL2CPP inlined it into the
  pipeline: Sons of the Forest, HDRP 14), the copy is taken right after the loop.

**0.4.2**
- Reactive mask (option `ReactiveMask`, off by default): HDRP 14+'s mask of materials excluded from TAA, from its DLSS /
  FSR2 passes, goes to OptiScaler as DLSS's bias mask and FSR / XeSS's reactive mask (D3D11 / D3D12). The menu tab
  shows per camera whether one is passed. House Flipper 2: passed (empty there, no material uses the flag).
- Built-in pipeline Force TAA: its camera hooks run before the original (Mono: no frame of ours under game callbacks).
- PPv2 TAA on D3D12: PPv2's TAA runs, then its source and result (raw copies) and Unity's camera motion vectors and
  depth go into textures of ours for NGX, and the result is copied back. 4x32-bit float frames keep PPv2's result, as
  on D3D11.
- URP TAA on Vulkan, URP 17 TAA upscaling on D3D12 / Vulkan (PEAK): the FSR pass's output from its render graph
  pass, TAA's copy recorded into Unity's Vulkan command buffer.
- URP 17 on D3D12 / Vulkan: the bridged TAA and FSR passes run outside native render passes (NGX's event inside one
  can remove the D3D12 device). Unity 6.0-6.3 number the pass types with `Legacy` first; read from the enum.
- URP 17.3 TAA upscaling: its scaling setup and FSR passes are found in `PostProcessPassRenderGraph` (17.5 has a class
  per pass).
- Mono: GC handles through `mono_gchandle_new_v2` / `free_v2` (Unity's handles are pointers; freeing a truncated one
  crashed R.E.P.O. when a fifth camera reused a texture slot).

**0.4.1**
- Hudless, built-in pipeline: a camera is found without `Camera.main` (the last screen camera that is not UI-only);
  with a UI-only camera after it, the copy is taken at that camera's start from its target (HDR cameras reach the
  screen only after the last camera). A copy that is upside down (from a render texture) is flagged in
  `Opti.Hudless.Flip`. The Long Dark tested; needs an OptiScaler build that reads it.
- Hudless: the render-loop and camera hooks run before the game's callbacks and leave no frame of ours on the stack
  (Mono: a game exception inside them crashed Unity later; Touhou Dystopian on D3D12).
- Hudless, D3D12: the copy's event set up for Unity's command-list recording (LEGO Builder's Journey, Unity 2021,
  removed the device). The log says why captures stop.
- Frame loop found when IL2CPP stripped the `PlayerLoop` class (LEGO Builder's Journey: Reflex and Hudless).
- URP Force TAA stays off when the build lacks URP's camera motion-vector shader (Viewfinder froze).
- Menu: Reflex and Hudless in their own section; the option is called Hudless.

**0.4.0**
- OptiScaler plugin API: current master's layout (the menu tab needs an OptiScaler master build from 2026-11-03 on).
- Menu: the URP render scale slider applies on release, not on every step of a drag.
- Compatibility summary: one line in the log and the menu tab saying whether the game works and why.
- Reflex (option `Reflex`, experimental): latency markers and sleep from Unity's player loop, D3D11 / D3D12 (PEAK D3D12
  tested).
- Force TAA for built-in pipeline games without a post-processing stack: TAA of the bridge's own on the main camera
  (D3D11 / D3D12 / Vulkan, untested).
- Hudless (option `Hudless`, experimental): the frame before Unity's overlay UI, copied each frame and handed to
  OptiScaler's frame generation as `Opti.Hudless`, with its resource state in `Opti.Hudless.State` (HDRP / URP / built-in pipeline,
  D3D11 / D3D12; HF2 and PEAK tested on both; needs an OptiScaler build that reads `Opti.Hudless`). While it is on, a pipeline that draws the overlay UI itself (HDRP, URP 14+)
  leaves it to Unity, so the frame can be copied before it. Not with HDR output. Only Screen Space - Overlay canvases
  are left out; UI drawn by a camera (Screen Space - Camera, world space) is part of the frame. D3D12 records the copy
  into Unity's own command list; D3D11 copies Unity's screen texture (under OptiScaler the swap chain's buffer is
  another one).
- HDRP: a failed upscaler start turns the bridge off for good (pausing left HDRP's DLSS state broken).
- D3D12: an output that can't get a writable copy turns the bridge off instead of skipping every frame.
- Vulkan: keeps Unity's previous-frame submission guarantee; correct sync on the output copy when a copy was skipped.
- PPv1: output must match the input size; depth falls back to the texture when there is no depth buffer.

**0.3.8**
- Failed upscaler creation pauses 2 s and retries; three in a row turn the bridge off.
- `UrpRenderScale` snaps to exact ratios (0.33 = 1/3, 0.67 = 1/1.5).
- D3D12 texture lookup reads Unity's texture holder directly (fixes a crash in Unity's lookup between frames).
- PPv1: render-buffer inputs and sizes from RenderTexture; Post Processing v1 on Vulkan.
- Menu: fixed-width jitter row, no NGX provider line.

**0.3.7**
- D3D12: writable output copies for URP TAA, Force TAA and PPv1; URP 14-16 TAA upscaling on D3D12.
- Guard against Unity's render-buffer lookup on surfaces without a GPU texture; Wine renderer detection.

**0.3.6**
- Textures via render buffers instead of `GetNativeTexturePtr` (no main-thread stalls); PPv2 inputs from bound
  resources; stale NGX features recreated after a long gap (device-removed fix).

**0.3.0 - 0.3.5**
- URP 14-17 TAA, TAA upscaling and Force TAA; FSR camera planes; per-game defaults; `JitterTransparents`;
  Wine/Proton support; self-tested pure rules.

**0.2.0**
- URP 17 STP; Vulkan backend; D3D12 ordering with Unity's graphics jobs; Post Processing v1/v2; Mono runtime.

**0.1.0**
- HDRP DLSS / FSR 2 / STP / TAA to NGX on D3D11 and D3D12; IL2CPP.
