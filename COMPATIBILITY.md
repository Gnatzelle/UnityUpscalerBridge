# Compatibility

Games the bridge has been tried in. If your game isn't listed, try it: most Unity games that offer TAA, or that use
one of the supported render pipelines, have a good chance. Please [report how it went](https://github.com/cdozdil/UnityUpscalerBridge/issues/new/choose), whether
it works or not.

**How to read the table**

- **Upscales:** *Yes* means you can render at a lower resolution and let DLSS / FSR / XeSS upscale. *No (DLAA)* means
  the bridge replaces the game's anti-aliasing at native resolution only (DLAA, FSR / XeSS native AA): better image
  quality, no performance gain.
- **In game, choose:** the graphics setting to pick. *Force TAA* means the game has no TAA of its own: turn on
  `Force TAA` in the bridge's tab in OptiScaler's menu (or `ForceTaa=true` in `UnityUpscalerBridge.ini`). *Automatic*
  means the bridge already turns it on for that game.
- **Tested with:** the graphics API it was confirmed on. Other APIs may work too; DirectX 11 is the most tested.

---

- _Not all games will see benefits from using upscaling, especially if they have special artstyles led by creative direction. Below list is made for general testing purposes._

---

## Works

| Game | Upscales | In game, choose | Tested with | Notes |
|---|---|---|---|---|
| ATLYSS | No (DLAA) | Automatic | DX11 | The game's MSAA is switched off while it runs |
| BALL x PIT | No (DLAA) | Automatic | DX11 | _**UI ghosts when moving**_, Reflex works |
| Bendy and the Dark Revival | No (DLAA) | TAA (tested with Force TAA on) | DX11 | Hudless and Reflex work |
| Blue Prince | No (DLAA) | TAA | DX11 | No Hudless: the game colour-grades the screen after drawing its UI |
| Castlevania: Belmont's Curse | Yes | Force TAA | DX11, DX12 |  |
| Cities: Skylines II | Yes | DLSS | DX11 | No TAA option; for native-resolution AA set OptiScaler's upscale ratio to 1.0 |
| COCOON | No (DLAA) | Force TAA | DX11 | The game's MSAA is switched off while it runs. Things that move on their own (the player, creatures) can smear; `ObjectMotion` (optional, experimental) gives them their own motion (as a whole) |
| Contraband Police | No (DLAA) | Force TAA | DX11 | Hudless and Reflex work |
| Cult of the Lamb | No (DLAA) | Automatic | DX11 | See-through object outlines flicker; turning `JitterTransparents` off may help, Reflex works |
| Darkest Dungeon II | Yes, see notes | TAA, or Force TAA | DX11 | The carriage's dust can show in the wrong place. TAA in fights: fix being tested |
| Deep Rock Survivor | Yes, see notes | TAA | DX11 | Upscaling works, but the UI goes through the upscaler too and moves with the camera: keep the render scale at 1.0 for now |
| Dinkum | Yes | Force TAA | DX11 | Fine after the intro; during the intro's zeppelin flight FSR 3.1 shows dark blocks around its moving shadow. Reflex and Hudless work |
| FAR: Changing Tides | No (DLAA) | Automatic | DX11 | Reflex works |
| Hell Clock | No (DLAA) | Automatic | DX11 |  |
| Hollow Knight: Silksong | No (DLAA) | Automatic | DX11 | Reflex works |
| House Flipper 2 | Yes | DLSS or TAA | DX11 | The game's own DLSS option actually runs FSR 3; with the bridge you get the upscaler picked in OptiScaler |
| Into the Dead: Our Darkest Days | Yes | DLSS | DX11, DX12 | |
| Iron Harvest | No (DLAA) | Automatic | DX11 | Reflex works |
| Kerbal Space Program | No (DLAA) | Automatic | DX11 | The game's MSAA is switched off while it runs. With the Scatterer mod, Scatterer's own TAA and SMAA are switched off while the bridge runs; its settings file isn't changed |
| LEGO Builder's Journey | Yes | DLSS or TAA | DX12 | The game's FSR option is FSR 1 and isn't taken over |
| Life is Strange: Before the Storm Remastered | No (DLAA) | Automatic | DX11 | |
| Megabonk | No (DLAA) | Automatic | DX11 | Reflex works |
| NEBULOUS: Fleet Command (demo) | No (DLAA) | TAA | DX11 | Reflex and Hudless work. The game itself doesn't start on DX12 |
| Neptunia Riders VS Dogoos | No (DLAA) | Force TAA | DX11 | Reflex works |
| Nine Sols | No (DLAA) | Automatic | DX11 | Reflex works |
| Nunholy | No (DLAA) | Force TAA | | |
| Neon White | No (DLAA) | Automatic | DX11 | Force TAA and `ObjectMotion` are on by default: the bridge draws motion vectors for moving objects itself (experimental; characters move as a whole, limb animation still relies on camera MVs). Reflex works |
| Outer Wilds | No (DLAA) | Automatic | DX11 | NPCs, foliage and particles can smear. `ObjectMotion` (optional, experimental) gives walking NPCs and other moving objects their own motion (as a whole: animation in place still relies on camera MVs). Reflex works |
| Outward: Definitive Edition | No (DLAA) | Force TAA | DX11 | The game's render scale only stretches the image. Hudless works at full render scale only |
| Oxygen Not Included | No (DLAA) | Automatic | DX11 | Works, but not recommended due to artstyle changes, Reflex works |
| PEAK | Yes | STP, or TAA with Force TAA | DX11, DX12, Vulkan | |
| Pools | Yes | DLSS, FSR or TAA | DX11 | |
| POSTAL: Brain Damaged | No (DLAA) | Automatic | DX11 | Relies on Camera MVs due to old engine version (ML upscalers deal with it), Force TAA and `ObjectMotion` are on by default: enemies and other moving things get their own motion instead of smearing, Reflex works |
| Prince of Persia: The Lost Crown | No (DLAA) | Automatic | DX11 | Relies on Camera MVs due to old engine version (ML upscalers deal with it), Reflex works |
| Prodeus | No (DLAA) | Force TAA | DX11 | Some MV blob issue. Reflex works |
| Project Warlock II | No (DLAA) | Automatic | DX11 | Reflex works |
| Raft | No (DLAA) | Automatic | DX11 | Reflex works |
| R.E.P.O. | No (DLAA) | Automatic | DX11, DX12 | The image is darker with TAA on (the game's own TAA does the same). No Hudless |
| Risk of Rain 2 | No (DLAA) | Automatic | DX11 | |
| Rogue Legacy 2 | No (DLAA) | Automatic | DX11 | Works, but not recommended due to artstyle changes |
| Shape of Dreams | Yes | Automatic | DX11 | Turn the game's dynamic resolution off: it switches TAA off while it scales |
| shapez 2 | Yes | Automatic | DX11, DX12, Vulkan | The bridge repairs the game's motion data. Still smearing: the hub's centre portal, the trains' coloured panels and the belts' moving surface. The UI renders at the lower resolution when upscaling |
| Sons of the Forest | Yes | DLSS or TAA | DX11 | The game's FSR 3 option isn't taken over. Hudless works |
| Stick it to the Stickman | No (DLAA) | Automatic | DX11 | Works, but stutters during transitions (lots of camera hooks), Reflex works |
| Subnautica | No (DLAA) | Automatic | DX11 | Creatures and other things that move on their own can smear. No Hudless: the game tonemaps and adds film grain after drawing its UI |
| SULFUR | No (DLAA) | Automatic | DX11 | Reflex and Hudless work |
| The Long Dark | No (DLAA) | TAA | DX11 | The game hands over poor depth information, which limits quality. Hudless works |
| The Planet Crafter | Yes | Force TAA | DX11 | The game's MSAA is switched off while it runs. Hudless works |
| The Rogue Prince of Persia | No (DLAA) | Automatic | DX11 | Reflex works |
| The Stanley Parable: Ultra Deluxe | No (DLAA) | Automatic | DX11 | Reflex works |
| Timberborn | Yes | Force TAA | DX11 | The game itself doesn't run on DX12 |
| Touhou Dystopian (demo) | Yes | Automatic | DX11, DX12 | |
| TUNIC | No (DLAA) | Automatic | DX11 | Uses orthogonal camera which makes the depth act weird (FSR kinda deals with it, but XeSS and DLSS might have issues). Reflex works |
| Turbo Overkill | No (DLAA) | Automatic | DX11 | Game has TAA (also works with Force TAA). Debug view has some weirdness, but seems to work otherwise. Reflex works |
| Untitled Goose Game | No (DLAA) | Automatic | DX11 |  |
| V Rising | No (DLAA) | TAA | DX11 | The game's DLSS isn't included in its build. `Fsr1ToTaau` (experimental) upscales but blurs the game's edge effects. Reflex works |
| Valheim | No (DLAA) | TAA | DX11, DX12, Vulkan | The game's own render scale isn't taken over. Hudless needs that render scale off |
| Viscerafest | No (DLAA) | TAA | DX11 | Hudless works |
| Warhammer 40,000: Rogue Trader | Yes | TAA; for upscaling also the game's FSR option (its quality sets the render scale) | DX11 | The bridge replaces the game's FSR 1 upscale. While upscaling, selection highlights are drawn before post-processing. Hudless has no UI, but its colours differ slightly from the final frame: the game colour-grades the whole screen again after drawing its UI. Reflex works |
| Wasteland 3 | No (DLAA) | Automatic | DX11 | Use in-game TAA, using Force TAA makes the UI ghost, Reflex works |
| Windblown | No (DLAA) | Automatic | DX11 | Reflex works |



*Hudless* and *Reflex* are optional, experimental extras: Hudless gives OptiScaler's frame generation a frame without
the UI, Reflex lowers input latency. Both are off by default.

## Reported by players

**Not working yet:**
- Skul: didn't work in 0.4.8; 0.4.9 adds support for its engine version, to be retested.

## Doesn't work

| Game | Why |
|---|---|
| Blasphemous 2 | 2D camera, upscaling won't work |
| DREDGE | 32-bit game; OptiScaler and the bridge are 64-bit only |
| Golden Light | Its Unity version has no TAA. 0.4.9's Force TAA for older URP may change that (not tried) |
| Gunfire Reborn | Its render pipeline (LWRP) has no TAA to take over |
| Ori and the Will of the Wisps | Its own renderer draws the scene in separate layers, which can't be upscaled as one image |
| Solo Leveling: ARISE OVERDRIVE | The game's modified TAA crashes when forced on (black screen) |
| The Last Campfire | Built for OpenGL only, which OptiScaler doesn't support; `-force-d3d11` can't help (no DirectX shaders in the build) |
| Viewfinder | The game has no TAA and lacks the motion data TAA needs, so Force TAA can't add it |

## Not tested yet

- HDRP games on Vulkan.
- Post Processing v2 games on Vulkan: not supported yet.

Technical details per game (Unity version, render pipeline, graphics APIs in the build) and how to check a game
before buying or downloading it: [docs/GAMES_TECHNICAL.md](docs/GAMES_TECHNICAL.md).
