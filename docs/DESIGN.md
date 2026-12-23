# Design notes

How each path works, moved out of the source comments (2026-11-26). The code points here with
`// How it works: docs/DESIGN.md, "<heading>".` Wording is as it was in the comments.

## Overview

### What the plugin does and how each API evaluates NGX

_Source: bridge.h, top of file (before the file map)_

Every capture point queues a render-thread plugin event that evaluates NGX through its D3D11 / D3D12 / Vulkan
exports. HDRP picks one of these per camera in DoUpscalingAndAntiAliasing:
 - DLSS: DLSSPass.Render, always bridged (whatever device HDRP has: NVIDIA module, TND's stand-in, none).
   DLSSPass.SetupFeature is forced true so HDRP offers DLSS anywhere, and SetupDRSScaling sizes the render
   target from NGX's optimal-settings query.
 - FSR2: FSR2Pass.Render, always bridged (same inputs as DLSS). Skipped when the build compiled FSR2 out.
 - STP: DoStpPasses re-records HDRP's DLSS pass instead, so it is bridged in DLSSPass.Render.
 - TAA/TAAU: the TAA render-graph pass is replaced (DLAA at native resolution).
 - TND framework, fallback only when DLSSPass.Render cannot be hooked (House Flipper 2's "DLSS" mode has no
   TND DLSS plugin and silently runs TND's FSR3): HDRP fills a DLSSContext with NGX-ready data and calls the
   virtual TND UpscalerContext.Execute; we replace that vtable slot for DLSSContext.
Everything is resolved by name through the IL2CPP or Mono runtime API, so no per-build addresses are needed
(HDRP 12 / Unity 2021.2 and HDRP 17 / Unity 6 layouts).
D3D11: NGX runs on the immediate context inside the plugin event. D3D12: NGX records into our own command
list, handed to Unity's IUnityGraphicsD3D12::ExecuteCommandList with the resource states it needs, so Unity
inserts the barriers and orders it with its own work (IUnityInterfaces is caught from a native plugin's
UnityPluginLoad). Vulkan: NGX records into Unity's own command buffer (ngx_vk.cpp).
Loaded by OptiScaler as an .asi plugin (Plugins.LoadAsiPlugins = true).

## Textures

### Render buffers

_Source: textures.cpp, before g_rb (static RenderBuffers g_rb[256])_

GetNativeTexturePtr makes the main thread wait for Unity's render thread (R.E.P.O.: ~180 us a call; HF2: spikes up to
34 ms). A RenderTexture's render buffers (colorBuffer / depthBuffer) cost ~0.2 us to read, and Unity's plugin
interface (TextureFromRenderBuffer) turns a render surface into the GPU resource on the render thread. So a texture
bound for a frame goes as a tagged pointer to its render buffers, resolved in the render event: colour first, else
depth (a depth-only texture has no colour resource), as GetNativeTexturePtr answers.
With threaded rendering (the default) the main thread only holds Unity's client-side proxy of each surface, which
TextureFromRenderBuffer misreads (HF2: a non-COM pointer; with -force-gfx-direct it matched). The proxy points at the
render thread's surface at an offset Unity does not document, so it is found at run time: on the first textures,
which also carry GetNativeTexturePtr's answer, by reading only committed memory for a pointer whose object leads (in
one or two hops) to that exact resource, and TextureFromRenderBuffer on it giving the same answer. Until 8 textures
agree every texture keeps that answer as a fallback; no match or any difference turns the route off for good.
D3D11 / D3D12 only: Vulkan's AccessRenderBufferTexture changes resource state, so it cannot be probed this way.

## HDRP

### HDRP Force TAA

_Source: hdrp.cpp, HookedUpdateAntialiasing_

HDCamera.UpdateAntialiasing copies the camera's own mode (HDAdditionalCameraData.antialiasing) once a frame, before the
jitter, history buffers and post-processing are set up from it. The mode reads TAA during that call only, so HDRP runs
its own TAA pass, which goes to NGX as in a game that offers it, and the game's setting is never changed. Left alone:
cameras that are not game cameras or draw into a texture, and cameras whose frame settings have post-processing,
anti-aliasing (HDRP would jitter without running TAA) or motion vectors off. The setting bits are the same in HDRP 10-17.

## Built-in pipeline

### PPv2 TAA capture

_Source: ppv2.cpp, before g_pp_

PPv2 hands TAA its textures as RenderTargetIdentifiers, often temporary-RT ids with no Texture object behind them,
and Unity's camera motion vectors are not reachable from scripts at all. So PPv2's own TAA draw runs and the render
thread reads what it used: our command buffer binds the source first (captured), then right after PPv2's draw a
plugin event reads the still-bound destination and shader inputs (motion vectors, depth), and NGX overwrites the
destination. A frame missing a texture keeps PPv2's result, except that an orthographic camera's without depth (none
bound, no global one) gets a flat depth texture of ours. Only configured global names (PpMotionVectors / PpDepth,
for games whose TAA inputs are not the camera's own) are looked up on the main thread: GetNativeTexturePtr waits for
Unity's render thread (R.E.P.O.: ~180 us per call, ~1 ms per frame), the bound inputs cost nothing.
D3D12 has no bound-state query, so there PPv2's TAA still runs and then, in its own command buffer, its source,
Unity's camera motion vectors and depth, and its result are blitted into textures of ours; NGX reads those and
overwrites our copy of the result, which is blitted back to PPv2's destination (a skipped frame leaves PPv2's).
Unity's camera motion vectors and depth only (PpMotionVectors / PpDepth names are D3D11 only).

### PPv2 Force TAA

_Source: ppv2.cpp, before g_ppForce (kPpTaa)_

Force TAA (opt-in, ForceTaa): a game shipping PPv2 without offering its TAA gets PostProcessLayer.antialiasingMode
set to TAA before each OnPreCull, where PPv2 decides on jitter and camera motion vectors; the PPv2 TAA hook then
hands it to NGX. Unticked (or the bridge disabled), the game's own mode comes back. Some PPv2 forks (Risk of Rain 2)
re-record the layer's command buffers only when a volume changed and replay them otherwise. TAA needs them recorded
every frame: the jittered projection, PPv2's TAA constants and the frame NGX evaluates (jitter, reset) are all set
while recording. Such a layer is marked changed before each OnPreCull while its mode is TAA, and once when a forced
mode is given back, as the game's own setting does through DispatchVolumeSettingsChangedEvent.

### PPv1 TAA

_Source: ppv1.cpp, before g_pp1_

--- Post Processing Stack v1 (built-in pipeline): TaaComponent.Render(RenderTexture source, RenderTexture
destination) --- v1 renders in OnRenderImage with real RenderTextures: source, destination and Unity's camera motion
vectors and depth (which v1's TAA requests from the camera, found by global name as for PPv2) go as render-buffer
references (TextureRef), sized from the managed RenderTexture, so the main thread never waits for the render thread.
v1 records no command buffer: NGX is queued with GL.IssuePluginEvent, whose callback only gets an event id, which
carries the g_frames slot.

### Built-in TAA (Force TAA)

_Source: builtin_taa.cpp, before g_bt_

Games on the built-in pipeline with no post-processing stack in use (MSAA / FXAA / SMAA only). A build may ship PPv2
that no camera uses (Frontier Hunter): this path is installed next to it and stays out for good once a
PostProcessLayer renders (its OnPreCull, hooked for PPv2 Force TAA; without that hook PPv2 rules this path out). For Camera.main, rendering
to the screen without MSAA, Unity's per-camera callbacks (static Camera.FireOnPreCull / FireOnPostRender, called
for every camera) carry it:
  before culling: request depth + motion vectors, jitter the projection (Halton, as PPv1/PPv2; the unjittered one
                  goes to nonJitteredProjectionMatrix, which Unity's motion vectors use), transparents jittered too
  after rendering (before the game's onPostRender callbacks and image effects): a command buffer copies the
                  camera's image into a texture of ours, NGX writes a random-write texture of ours, which is copied
                  back; projection reset.
Both run before the original (PreHook): no frame of ours is on the stack while game callbacks run (Mono crash rule).
Textures go as render-buffer references like PPv1's, depth and motion vectors are Unity's camera globals, so
D3D11, D3D12 and Vulkan all work. Managed methods only (Mono keeps them all; an IL2CPP build that stripped one
gets the path off, named in the log).

ObjectMotion on REPLACED (_source: scs.cpp, ScsObjectMotion; unity.cpp, SpriteBox_): the numbered meshes and boxes
described next for Outer Wilds, though this build has Unity's motion shader: the characters are SpriteRenderers, which
that shader would draw with their cut-out surround, and the matrix Unity draws a lone sprite with is unknown. A sprite
is a flat box on its own plane (Sprite.bounds, 5 cm each way): boxmotion.hlsl finds a pixel's place from its depth, so
only the sprite's visible pixels lie in it (the ground right at its feet does too). Measured in game: the pixels on the
plane held the motion wanted, within 0.01 px. A picture changed in place is no motion: no vectors for it. Numbers are
depth-tested against SceneFrame's texSceneDepth, with Unity-style projections made back from the GPU ones.

ObjectMotion where Unity draws no motion vectors (Outer Wilds; _source: unity.cpp, mvfix.cpp, boxmotion.hlsl_): the
moving meshes as on URP 10-11 (URP 10-13 Force TAA, ObjectMotion), with the ground body: matrices are compared in the
frame of the body the rebuild follows (GroundBodyMotion), so what stands on the planet is still, and a mover's last
pose and last frame's view-projection are carried along with the body. Drawn with Unity's motion shader into a motion
texture of ours (depth-tested against _CameraDepthTexture) when the build has it. Outer Wilds' has not (Graphics
Settings' motion vectors off: the shader is stripped, which is also why Unity draws no motion vectors there). There
each mover is drawn with Hidden/Internal-Colored (in unity default resources, so in every build) into a texture of
ours: its number in the colour's alpha (Unity converts a colour property from sRGB to linear in a linear-space game,
even set with SetVector: 2 became 4.6; alpha is left alone), depth-tested, so each pixel holds the number of the mover
seen there. Right after the rebuild's dispatch, boxmotion.hlsl rebuilds each pixel's view position from depth with the
rebuild's projections and, where a whole number is found and the position lies in that mover's box (its mesh's bounds
in its own space, 5 cm wider; a skinned mesh: Unity's world bounds in its root bone's space), writes the mover's
rigid motion, per point, over the rebuilt motion in place (D3D11 only). A number that is not whole (vertex alpha
scaled it) leaves the pixel alone. Without that shader the boxes alone decide (first box holding the pixel, smallest
first, up to 128), and what lies inside a box moves with it. Effect volumes are left out: a box around the camera
(Atmosphere_LOD0, FogSphere: the floor and walls took their motion), a mesh casting no shadow (the ShadowProjector cube
that follows the player) and shadow-only meshes on every path (the player's own body). Outer Wilds keeps 37 000
renderers loaded, nearly all moving against the planet (the other planets): reading every one cost 19 ms a frame, the
candidates (a few hundred) 0.3-0.5 ms. Off by default there.

### CTAA

_Source: builtin_taa.cpp, before g_ctaa_

Livenda's CTAA (Frontier Hunter: CTAA_PC on its MainCamera cameras) jitters the camera in OnPreCull and blends with its
history in OnRenderImage, which comes after our frame. On the camera built-in Force TAA last ran on, CTAA_Enabled is
set false before its OnPreCull: no jitter, and OnRenderImage only copies. Its first frame still has both. Other
cameras keep theirs, and it comes back when Force TAA stops or moves to another camera.

### Scatterer mod

_Source: builtin_taa.cpp, before g_scatterer_

Scatterer ships a TAA of its own (PPv2's, jittering the same camera) and SMAA. Under ours the image jitters (the
upscaler is told only our offset), blurs (two temporal resolves), and Scatterer's motion-vector shader keeps old
vectors in the sky. Scatterer.Init sets both up from its MainSettingsReadWrite in every scene: they are turned off
in memory just before it. On each scene change Scatterer writes its settings file when those values differ from the
file (saveMainSettingsIfChanged); just before that the file's values go back, so the file stays as the user left it.
Main thread.

## URP

### URP 10-13 Force TAA

_Source: urp10.cpp, before g_u10_

The bridge's own TAA as on the built-in pipeline. InitializeCameraData reads camera.projectionMatrix into the camera
data, so the main camera is jittered right before it and given back at EndCameraRendering (FOV changes by the game
keep working); after it, the camera data asks for a depth texture and the game's own AA (FXAA / SMAA) is off. Before
URP's post-processing (PostProcessPass.Execute), its source and the depth texture are blitted into textures of ours,
camera motion is rebuilt from depth (objects moving on their own get none, unless ObjectMotion), NGX runs, and its
result is blitted back, so bloom and grading follow as before. Cameras with post-processing only (the hook point);
D3D11 / D3D12 (the rebuild).

Orthographic cameras: the jitter goes into m03 / m13 (as on the built-in pipeline) and the rebuild uses P03, P13 and
P33 as well (0 in perspective). While such a camera only pans, its motion is the same at every depth, so sprites that
write no depth still get the right camera motion. boxmotion.hlsl (ObjectMotion as boxes) stays perspective only.

ObjectMotion (URP 12-13): URP has a motion-vector pass (MotionVectorRenderPass, built for XR Application
SpaceWarp) that UniversalRenderer.Setup queues only when a pass asks for motion input, which no desktop game does. After
Setup the bridge queues it for the jittered camera as URP would (MotionVectorRendering.GetMotionDataForCamera, the
pass's Setup, EnqueuePass). It draws camera motion full-screen, then every opaque object through its ObjectMotionVectors
shader (the previous transform, skinned meshes' previous positions) into _MotionVectorTexture, depth-tested against the
scene depth. That texture is blitted in as the rebuild's input with keepObjects, as on URP 17. URP's matrices are the
jittered ones, so its values carry the jitter's change since its last run: the rebuild takes it off (its NDC offset,
from our jittered and unjittered projections), and tolerates a 0.2% error per pixel of camera motion (half-float
storage). Kept only when URP's previous matrices are last frame's. On D3D11 the rebuild unbinds Unity's render targets
for its dispatch: the copy's destination was still bound, and D3D11 hands a shader nothing for a texture bound as a
render target (every value read as 0).

Sprites on URP 12-13 (_source: urp10.cpp, U10Run; unity.cpp, InstallMovers(true)_): Between Horizons' characters are
SpriteRenderers with an opaque cut-out material that writes depth. URP's pass draws a moving one as its whole quad,
cut-out and all, and only while it faces the camera (seen in game: a box around who walks right, nothing walking
left), so each is set to motionVectorGenerationMode Camera, which should keep it out of that pass. They go as boxes on
their own plane, as on REPLACED, over the rebuilt motion; meshes stay with URP's pass. Only SpriteRenderers are listed
(every 60 frames); transparent ones (queue 2500+) are left out. D3D11, perspective only. Renderer.localToWorldMatrix
is stripped there: the matrix comes from the transform. Works in game, both
ways (player report).

LateDepth (URP 12-13, _source: urp10.cpp, U10LateDepth; mvrebuild.hlsl_): URP's depth texture and motion pass come before
the transparents, so one that writes depth (Between Horizons' holograms, queue 2999) had the motion of the wall behind
it. The renderer's own depth buffer (m_ActiveCameraDepthAttachment, noted after Setup) holds them by post-processing: it
is copied too, and where it is nearer the rebuild takes that depth and its camera motion, and drops URP's value (the
wall's, which would read as an object's motion). Their own movement and shader effects are not seen. The depth buffer
is found and read in game. D3D11 only: D3D12's root signature has no third input. On for Between Horizons Demo only.

ObjectMotion (URP 10-11, _source: unity.cpp, before g_mov_): URP 10 has no motion-vector pass, so the bridge draws one.
Before the rebuild, the candidates' matrices are read: mesh renderers seen visible within 200 m by a rolling scan (a
slice of the scene's renderers each frame, all within about 30 frames; the renderers found every 600 frames and for a
new camera). Those that moved since last frame, are visible, sit on a layer the camera draws and have an opaque or
cut-out material are drawn into the rebuild's input with Unity's built-in Hidden/Internal-MotionVectors (pass 0, shipped
in every build; ZTest LEqual against _CameraDepthTexture bound as depth). The built-in renderer's inputs are set by
hand: last frame's matrix as _PreviousM, a global before each draw, and the unjittered view-projections _NonJitteredVP /
_PreviousVP with Y flipped as for a render texture (rows bottom first, as the rebuild's camera motion; Unity's plain
projection turned vertical motion upside down). The texture is cleared to 1000 UV units, which the rebuild reads as
broken, so undrawn pixels get camera motion and an object's exact zero (moving with the camera) is kept; nothing is
taken off (unjittered). Skinned meshes are drawn with their root bone's position and rotation, which Unity draws them
with (against the rebuilt camera motion: within 1 px; Renderer.localToWorldMatrix was 40 px off; the bone's scale left
out: COCOON's player rig has 1.375, and every vertex's last position was off by it). They move as a whole by their own
transform, whose change since last frame is applied to that drawing matrix: the root bone (the hips) sways with an idle
animation, and compared, a standing character always moved. Unity hands a command buffer's draw no previous skinning
(_HasLastPositionData read other vertex data: 300-2900 px on idle characters). Transparent materials (queue 2500+) are
left out: they write no depth, and drawn they covered what is behind them (a camera-attached overlay took the whole
frame). 50-80 us per frame on the main thread in Neon White's levels, up to 270 us with 1100 renderers. Built-in TAA
uses it too (Built-in TAA (Force TAA)).

ObjectMotion on COCOON (_source: urp10.cpp, before g_cocoon_; off by default): its upscale runs in its compositor on
colorBack / depthBack, so the movers are drawn right after URP's opaque DrawObjectsPass, which drew the world into
those buffers, into a motion texture of ours against depthBack, and handed to the compositor's rebuild. COCOON draws
its world with a view-projection of its own (its projection flipped by hand, culling inverted): left set, it mirrored
our draw (depthBack is Unity's usual bottom row first: measured from its depth, nearer at row 0 with the camera looking
down), so the draw sets the camera's own, and COCOON's is put back after (its DepthPrepass keeps what FrameSetup set
each frame), with colorBack / depthBack, which URP tracks as bound (left replaced, the grass drawn next went missing).

ObjectMotion on PPv1 / PPv2 TAA: the CameraMotionVectors rebuild with keepObjects over Unity's own motion vectors
(unjittered, so nothing to take off). Unity leaves some surfaces at exactly zero motion (Subnautica's ocean floor):
an exact zero counts as missing and gets the rebuilt camera motion; a computed object motion is almost never exactly
zero.

### URP 14-16 TAA upscaling

_Source: urp.cpp, before Vec2 / g_urpUp_

URP 14-16 temporal upscaling (UrpRenderScale below 1). URP's own path for a render scale is: post-processing at
render size, then the final pass upscales; with its FSR filter that is a blit through FSR 1's EASU into a full-size
_UpscaledTexture. The bridge makes URP take that path (render scale and FSR filter on the pipeline asset while a TAA
camera is set up), turns URP's TAA into a plain copy (TAA stays on for jitter and motion vectors), and replaces the
EASU blit with NGX: the post-processed render-size frame, its depth and motion vectors, upscaled into
_UpscaledTexture. URP's RCAS and output blit follow unchanged. EASU reads a gamma-2 copy (_ScalingSetupTexture) and
writes linear, so NGX reads that copy's source instead, the linear tonemapped frame (LDR, so no HDR flags), and
writes linear like EASU.

### URP 14-16 Force TAA

_Source: urp.cpp, before CameraInitFn / g_urp14Force_

URP 14-16 Force TAA. URP builds a camera in two steps: InitializeCameraData copies the mode
(UniversalAdditionalCameraData.m_Antialiasing, read as TAA during the call and the game's value put back after, so
unticking reverts on the next frame), then InitializeAdditionalCameraData sets post-processing, depth and jitter.
URP runs TAA inside post-processing: a camera that ends up without it gets the game's mode back after the second
step (forcing it anyway turned Viewfinder's post-less cameras black). Forcing waits until the second hook has been
seen running, so a build that inlined it never forces blind. A forced camera with post-processing gets one MSAA
sample, as in URP 17. URP itself skips TAA on stacked cameras.

### URP 17 Force TAA

_Source: urp.cpp, before kUrpTaa / CreateCameraData hooks_

URP games that offer only FXAA / SMAA / MSAA get URP's TAA, set right after CreateCameraData, before URP allocates
the TAA history and jitter; the TAA path above hands it to NGX. URP rebuilds the camera data every frame, so
unticking reverts at once. TAA cannot run with MSAA, so a forced camera also gets one sample: its target descriptor
is what URP sizes the camera's attachments from and what IsTemporalAAEnabled checks (shapez 2 defaults to MSAA 4x and
offers no TAA). Plain TAA rather than STP: builds that never use STP strip its compute shaders (Timberborn threw in
STP.Execute). An orthographic camera drawing into a texture is a display inside the scene, not the view (Nuclear
Option's cockpit screens): it is not forced. Nor is any camera drawing into a texture under half the view's width and
height while the view (a camera drawing to the screen) runs TAA: such screens come and go, and creating and freeing an
upscaler each time stalls the game. Without a view the small picture may be the game itself, so it keeps TAA.

### URP 17 Compatibility Mode

_Source: urp.cpp, before g_compat_

Unity 6.0's URP can run without the render graph (RenderGraphSettings.enableRenderCompatibilityMode; Shape of
Dreams). It then runs its URP 14-16 passes, TemporalAA.ExecutePass and the final pass's FSR 1 setup and EASU blits,
so the URP 14-16 TAA path and its upscaling take over, reading UniversalCameraData. ExecutePass's CameraData is a
struct holding only the renderer's frame data (ContextContainer); the UniversalCameraData in it is the one
CreateCameraData last made for that frame data. A stack's overlay cameras share the base camera's renderer, and each
is created only after the camera before it has rendered, so the latest one is the camera being rendered.

### Render graph retype (D3D12 / Vulkan)

_Source: urp.cpp, before g_rg_

Unity 6's render graph runs every raster pass inside a native render pass (BeginRenderPass). NGX's event flushes
Unity's D3D12 list or ends Vulkan's render pass, and a flush inside a render pass removed the D3D12 device (the UI
capture once inside URP's UI pass). So for a graph whose TAA is the bridge's, the TAA and FSR passes are turned into
unsafe passes just before the graph compiles: render targets set plainly, no render pass, as URP 14-16. The
compile cache's hash includes the type, so a cached raster compile is not reused.

### Camera motion vectors rebuilt from depth (URP 17)

_Source: urp.cpp, before g_mvData_

URP's per-camera motion data (UniversalAdditionalCameraData.m_MotionVectorsPersistentData) holds this frame's and
the last frame's projection (GPU, no jitter) and view matrices, updated before the camera records its graph. From
them the shader's constants: the current projection's terms, the camera's motion between the two views (in double),
and the previous projection. Every pixel with CameraMotionVectors; otherwise only where URP's own reconstruction
breaks down: a far plane at least 1e5 times the near plane (shapez 2: 0.4 / 1e6), depth below 1e-6 there.

### URP asset swap

_Source: urp.cpp, before g_asset (UniversalRenderPipelineAsset render scale / filter)_

The pipeline asset's render scale and upscale filter (UniversalRenderPipelineAsset.m_RenderScale /
m_UpscalingFilter), swapped in while URP sizes a camera: TAA upscaling takes URP's own render-scale path with its FSR
filter, whose EASU pass the bridge replaces. The scale is UrpRenderScale, or the game's own when that is 1.00
(Timberborn's setting). Only cameras that will run TAA (`taa`: their own mode, or Force TAA) are touched; a game on
STP keeps STP (the STP path upscales it) and only gets the slider's scale.

### Stacked-camera TAA (UrpStackTaa)

_Source: urp.cpp, before CameraDataBoolFn / g_stack_

URP 17's UniversalCameraData.IsTemporalAAEnabled turns TAA off on a base camera with overlay cameras stacked on it,
and on any camera with allowDynamicResolution. A stacked base camera runs its post-processing, TAA included, into
the stack's color target before the overlays draw on top, so TAA there works in Compatibility Mode and for plain TAA
in the render graph. STP stays off: in the render graph it upscales mid-stack into a target the overlays never see.
Dynamic resolution only counts while it scales (ScalableBufferManager below 1): a game that leaves it allowed at 100%
(Shape of Dreams' DynamicResolution component with its setting off) gets TAA. Every other condition URP checks
still holds; this answers yes only where URP said no. IL2CPP could inline the method into some callers, leaving
jitter and the TAA pass in disagreement, so a yes that no TAA pass follows within 3 seconds and 300 grants (URP asks
several times a frame: about 60 frames) turns this off. Both, because a single frame can stall for seconds (the
upscaler's first evaluate on D3D12 in shapez 2), which time alone took for an inlined method.

### TAA-only post-processing

_Source: urp.cpp, before HookedUpdateVolumeFramework_

URP's TAA is part of a camera's post-processing: without it URP neither jitters the camera nor runs the TAA pass.
Nuclear Option draws its world with post-processing off on the base camera ('Main Camera'), then the cockpit on an
overlay without it, then an overlay ('postProcessingRenderer') whose post-processing grades and tonemaps the whole
stack. With Force TAA, a base camera whose own post-processing is off, under an overlay seen running it, gets
post-processing that does TAA alone. While URP updates that camera's volumes (UpdateVolumeFramework, just before
CreateCameraData) its volume layer mask is 0, so its post-processing has the default values: no bloom, grading or
tonemapping, applied once more by the overlay. HookedIsTemporalAAEnabled sets its postProcessEnabled right after URP
copied the camera's own setting into the camera data, before URP builds the jitter; it stays set for the frame. The
overlay is noted one frame and used from the next. A camera whose volumes update only from scripts keeps the stack it
was given when it was made, which the mask reaches only if the stack is made while the mask is 0.

URP 14-16 (VED) update the volumes just before InitializeCameraData. There the camera's own post-processing setting also
reads as on during InitializeAdditionalCameraData, which decides from it whether post-processing needs depth.

### Lending post-processing to a stack's last camera

_Source: urp.cpp, before LendPost_

TAA upscaling in a camera stack: URP runs its final pass (scaling setup + FSR, which the bridge replaces) on the
stack's last camera, and only if that camera's renderer has a post-processing object
(UniversalRenderer.m_PostProcess, or m_PostProcessPassRenderGraph in Unity 6.3's URP; made only from renderer data
with post-processing). A UI camera on a renderer without it sent the low-res frame out through the plain final blit
(Deep Rock Survivor, shapez 2). So while a bridged upscale frame waits, that renderer gets the base camera's
renderer's object, for its graph only: back once a graph has executed, or when the next frame starts, before anything
could dispose it through the borrower. URP only records the final pass with it (from the camera's own data).

### Overlay cameras and the base camera's TAA history

_Source: urp.cpp, before g_origUpdateHistory_

A stack's overlay camera data carries the base camera's history manager (CreateCameraData takes the base camera's
additional data), and UniversalRenderer.UpdateCameraHistory runs for every camera: with two or more overlays the base
camera's version advances past its TAA history's request and URP frees it each frame, so every frame resets the
history (shapez 2). URP never meets this, it keeps TAA off on stacks. While stacked-camera TAA is on, only the base
camera advances its history.

### Stacked UI at output resolution (UrpOverlayUi)

_Source: urp.cpp, before g_ui_

Overlay cameras draw into the base camera's color target, which TAA upscaling renders at render scale, so UI drawn by
a stacked UI camera is upscaled with the scene. While upscaling runs, root canvases in Screen Space - Camera mode
whose camera is a stacked overlay are switched to Screen Space - Overlay, which URP draws after its final pass,
straight to the back buffer at output size. Overlay canvases sort by order alone, so the sorting layer is folded into
the order; mode and order go back when upscaling stops or the option is unticked. A switched canvas is kept alive by
a GC handle so its entry stays valid. Layout only stays in place when the UI camera maps world units to screen pixels
(an orthographic camera with size half its height), hence opt-in and a per-game default; a canvas whose camera does
not is left alone (shapez 2's HUD camera, size 5 at 1440 px, lost its whole HUD as Screen Space - Overlay). The
switch runs before CanvasScaler.Handle, which uGUI calls for every root canvas with a scaler before canvases render.

## Frame generation and latency

### Hudless capture points

_Source: hudless.cpp, before file top (anonymous namespace)_


Unity draws Screen Space - Overlay UI (uGUI, UI Toolkit, OnGUI) after the render pipeline, straight onto the
backbuffer. Right before that, the backbuffer holds the finished frame without UI; we copy it into a texture of
ours. Capture points:
  HDRP / URP: after RenderPipelineManager.DoRenderLoop_Internal returns (every camera submitted). A pipeline
              that draws the overlay UI itself (SupportedRenderingFeatures.rendersUIOverlay, URP 14+) is told it
              doesn't while the option is on, so Unity draws it after the loop as before. Set after
              RenderPipelineManager.BeginCameraRendering: URP claims the UI after beginContextRendering and leaves
              the flag to beginCameraRendering callbacks (its AdjustUIOverlayOwnership). Not with HDR output:
              there the pipeline composites the UI in its final blit, and Unity's own drawing would be wrong.
              (Capturing inside URP's UI pass instead removed the D3D12 device: a flush inside a render pass.)
              Unity adds its overlay UI to the screen camera's ScriptableRenderContext.Submit, inside the loop
              (PEAK: HUD in a copy queued after the loop), so the capture is a command buffer of ours executed
              into the context before each Submit; the last one of the frame wins. After the loop otherwise.
  REPLACED:   its pipeline draws the UI into the scene's image before presenting it. The game's present pass is run
              once more before the UI, the screen captured there; the real present draws over it (scs.cpp).
  Built-in:   the same command buffer attached to Camera.main at CameraEvent.AfterEverything: after its whole
              image-effect chain (PPv1 is not always the last one: Valheim adds its own), before Unity's overlay UI.
A capture later in the frame overwrites an earlier one (a camera rendered by script runs before the main
rendering). Three textures rotate per frame (player loop); the upscaler call, earlier in the same frame, hands
OptiScaler the one this frame fills, and OptiScaler reads it at the next present. D3D12 leaves it in
COPY_SOURCE. Vulkan: not yet.

### Hudless built-in camera choice

_Source: hudless.cpp, before g_builtin_

Built-in pipeline: the capture buffer goes on a camera once (Unity keeps it with the camera):
  the scene camera: Camera.main, or a screen camera drawn after it without the UI layer in its culling mask (a
  first-person weapon camera with image effects of its own: Turbo Overkill) and before the first UI-only camera after
  the main one (Subnautica's ImguiCamera draws after its UI camera: captured after it, the frame held the UI);
  without Camera.main the screen camera
  drawn last that is not UI-only (The Long Dark in-game: CameraGlobalRT draws its padded texture to the screen, an
  NGUI camera on the UI layer draws on top);
  when a UI-only screen camera draws after the scene camera, the start of that camera (The Long Dark: the scene
  camera reaches the screen only after its AfterEverything, which still holds the last frame, UI included);
  otherwise the end of the scene camera, after its image effects.
Cameras come from Camera.allCameras, or where IL2CPP stripped it from GetAllCamerasImpl into an array of
allCamerasCount (Viscerafest: without it only Camera.main was seen and the capture held the UI). Root canvases are
logged once with their render mode, to show where a game's UI draws.
At a UI camera's start the bound render target is copied when it is not the screen and has the screen's size; without
Unity's screen (no screen lookup) the swap chain's buffer is the screen compared against (Viscerafest).
At a UI camera's start an HDR game's frame is in the cameras' shared float target, which Unity encodes to sRGB only in
its final blit to the screen: in linear colour space (Subnautica) the capture is encoded the same way (srgbencode.hlsl,
D3D11), else it came out dark against the screen OptiScaler composites with.

### Reflex player loop steps

_Source: reflex.cpp, before file top (anonymous namespace)_


Native steps go into Unity's player loop (PlayerLoopSystemInternal.updateFunction: native code, no C#), so the
same code serves IL2CPP and Mono:
  first step of the frame          NvAPI_D3D_Sleep, SIMULATION_START (main thread)
  after the input update           INPUT_SAMPLE
  start of PostLateUpdate          SIMULATION_END; RENDERSUBMIT_START (render thread, plugin event)
  before PresentAfterDraw          RENDERSUBMIT_END, PRESENT_START (render thread)
  after PresentAfterDraw           PRESENT_END (render thread)
Render-thread markers are GL.IssuePluginEvent events queued in that order, so they run where the render thread
reaches that point of the frame; the event id carries the frame number. The calls go through nvapi64.dll:
the driver's Reflex, or OptiScaler's low-latency layer (fakenvapi, Anti-Lag 2, XeLL), which hooks it.

## Motion vectors

### Instance motion vectors

_Source: instancemv.cpp, before file top (anonymous namespace)_

(InstanceMotionVectors). Graphics.RenderMeshInstanced takes per-instance structs whose layout says where
objectToWorld and, optionally, prevObjectToWorld sit; with the previous matrix and RenderParams.motionVectorMode =
Object, URP's motion-vector pass draws each instance's own motion. Games that draw everything this way with plain
Matrix4x4 arrays (shapez 2: belt items, trains, building animations, rebuilt from the simulation every frame) give
URP no previous matrix, so all of it carries camera motion only and ghosts under the upscaler. Every such draw ends
in Graphics.Internal_RenderMeshInstanced(rparams, mesh, submesh, data, layout, count). Its matrices are swapped for
{objectToWorld, prevObjectToWorld} pairs, the previous matrix being that of the instance of the same mesh, material
and submesh last frame found by:
- the nearest within kReach of where it should be now (its position plus the motion it was matched with last frame):
  things move a fraction of their spacing per frame, so that is the same thing; a rotating part matches itself;
- else the one at the same index within kIndexReach: the game rebuilds its lists in the same order every frame, which
  catches a fast object (the main menu's trains) before it has a motion to predict from.
- else, when the draw names its camera, the one where it is now less the camera's own movement since last frame,
  within kCameraTolerance: backdrops placed at the camera's position plus an offset (shapez 2's background cylinders
  and dark matter) travel with the camera, farther than kReach while zooming. Unmatched, they counted as standing
  still in the world and showed the whole zoom as their motion.
An instance known to have stood still last frame matches nothing farther than kStart (except with the camera): a belt
piece placed next to others, with no previous self, took its neighbour's (one unit off) and kept that motion as its
own, so static belts moved. Unmatched, it has no known motion, and matches itself the next frame.
Among candidates the one also closest in rotation and scale wins, and on a tie the one at the same index: pieces of
one mesh stacked at one spot (shapez 2's hub portal layers) otherwise swapped, and the difference between two layers
showed as motion.
Instances without a match keep their current matrix (no motion). Only materials whose shader has a MotionVectors pass
are changed: URP draws object motion with that pass only.

## Runtime

### Mono backend

_Source: runtime.cpp, before MonoMethodRef_

Mono methods have no native code until JIT-compiled, so they are handed out as {code, MonoMethod*} with the code
filled later. Never compile from the install thread: Mono runs the class's static constructor on compile, and
HDRenderPipeline's queries the graphics device before it exists (Cities: Skylines II crashed there). Hooks are
installed when the game itself compiles the method (profiler JIT callback); methods we call are compiled on
first use, from inside our hooks on the game's main thread.

### Spare memory for hook trampolines

_Source: runtime.cpp, before AddressList_

MinHook puts a hook's trampoline within 1 GB of the hooked code. Mono's JIT code sits among the GC heap's sections,
which can take all of that range by the time a hook is installed (Risk of Rain 2: OnPreCull, MH_ERROR_MEMORY_ALLOC
on some launches). So one 64 KB granule is reserved near each JIT code region as it first shows up, while memory is
still free, and released just before MinHook needs it. Under g_jit.lock.
