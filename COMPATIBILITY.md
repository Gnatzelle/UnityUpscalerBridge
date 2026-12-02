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

## Works

| Game | Upscales | In game, choose | Tested with | Notes |
|---|---|---|---|---|
| House Flipper 2 | Yes | DLSS or TAA | DX11 | The game's own DLSS option actually runs FSR 3; with the bridge you get the upscaler picked in OptiScaler |
| Pools | Yes | DLSS, FSR or TAA | DX11 | |
| LEGO Builder's Journey | Yes | DLSS or TAA | DX12 | The game's FSR option is FSR 1 and isn't taken over |
| Sons of the Forest | Yes | DLSS or TAA | DX11 | The game's FSR 3 option isn't taken over. Hudless works |
| Into the Dead: Our Darkest Days | Yes | DLSS | DX11, DX12 | |
| Cities: Skylines II | Yes | DLSS | DX11 | No TAA option; for native-resolution AA set OptiScaler's upscale ratio to 1.0 |
| NEBULOUS: Fleet Command (demo) | No (DLAA) | TAA | DX11 | Reflex and Hudless work. The game itself doesn't start on DX12 |
| V Rising | No (DLAA) | TAA | DX11 | The game's DLSS isn't included in its build. `Fsr1ToTaau` (experimental) upscales but blurs the game's edge effects. Reflex works |
| PEAK | Yes | STP, or TAA with Force TAA | DX11, DX12, Vulkan | |
| Timberborn | Yes | Force TAA | DX11 | The game itself doesn't run on DX12 |
| Shape of Dreams | Yes | Automatic | DX11 | Turn the game's dynamic resolution off: it switches TAA off while it scales |
| shapez 2 | Yes | Automatic | DX11, DX12, Vulkan | The bridge repairs the game's motion data. Still smearing: the hub's centre portal, the trains' coloured panels and the belts' moving surface. The UI renders at the lower resolution when upscaling |
| Deep Rock Survivor | Yes, see notes | TAA | DX11 | Upscaling works, but the UI goes through the upscaler too and moves with the camera: keep the render scale at 1.0 for now |
| Dinkum | Yes | Force TAA | DX11 | Fine after the intro; during the intro's zeppelin flight FSR 3.1 shows dark blocks around its moving shadow. Reflex and Hudless work |
| Neptunia Riders VS Dogoos | No (DLAA) | Force TAA | DX11 | Reflex works |
| Nunholy | No (DLAA) | Force TAA | | |
| Neon White | No (DLAA) | Force TAA | DX11 | Things that move on their own can smear |
| Darkest Dungeon II | Yes, see notes | TAA, or Force TAA | DX11 | The carriage's dust can show in the wrong place. TAA in fights: fix being tested |
| Prodeus | No (DLAA) | Force TAA | DX11 | |
| COCOON | No (DLAA) | Force TAA | DX11 | The game's MSAA is switched off while it runs. Things that move on their own (the player, creatures) can smear |
| The Planet Crafter | Yes | Force TAA | DX11 | The game's MSAA is switched off while it runs. Hudless works |
| Touhou Dystopian (demo) | Yes | Automatic | DX11, DX12 | |
| Castlevania: Belmont's Curse | Yes | Force TAA | DX11, DX12 | |
| ATLYSS | No (DLAA) | Automatic | DX11 | The game's MSAA is switched off while it runs |
| Kerbal Space Program | No (DLAA) | Automatic | DX11 | The game's MSAA is switched off while it runs. With the Scatterer mod, Scatterer's own TAA and SMAA are switched off while the bridge runs; its settings file isn't changed |
| Valheim | No (DLAA) | TAA | DX11, DX12, Vulkan | The game's own render scale isn't taken over. Hudless needs that render scale off |
| Life is Strange: Before the Storm Remastered | No (DLAA) | Automatic | DX11 | |
| Raft | No (DLAA) | Automatic | DX11 | Reflex works |
| Contraband Police | No (DLAA) | Force TAA | DX11 | Hudless and Reflex work |
| R.E.P.O. | No (DLAA) | Automatic | DX11, DX12 | The image is darker with TAA on (the game's own TAA does the same). No Hudless |
| Risk of Rain 2 | No (DLAA) | Automatic | DX11 | |
| The Long Dark | No (DLAA) | TAA | DX11 | The game hands over poor depth information, which limits quality. Hudless works |
| Outward: Definitive Edition | No (DLAA) | Force TAA | DX11 | The game's render scale only stretches the image. Hudless works at full render scale only |
| Subnautica | No (DLAA) | Automatic | DX11 | Creatures and other things that move on their own can smear. No Hudless: the game tonemaps and adds film grain after drawing its UI |
| Outer Wilds | No (DLAA) | Automatic | DX11 | NPCs, foliage and particles can smear. Reflex works |
| Bendy and the Dark Revival | No (DLAA) | TAA (tested with Force TAA on) | DX11 | Hudless and Reflex work |
| Blue Prince | No (DLAA) | TAA | DX11 | No Hudless: the game colour-grades the screen after drawing its UI |
| Warhammer 40,000: Rogue Trader | Yes | TAA; for upscaling also the game's FSR option (its quality sets the render scale) | DX11 | The bridge replaces the game's FSR 1 upscale. While upscaling, selection highlights are drawn before post-processing. Hudless has no UI, but its colours differ slightly from the final frame: the game colour-grades the whole screen again after drawing its UI |

*Hudless* and *Reflex* are optional, experimental extras: Hudless gives OptiScaler's frame generation a frame without
the UI, Reflex lowers input latency. Both are off by default.

## Reported by players

Not tested by us; reported with version 0.4.8.

**Working:** SULFUR, Hell Clock, FAR: Changing Tides, Megabonk, Untitled Goose Game, Nine Sols, The Stanley Parable:
Ultra Deluxe, Windblown, Hollow Knight: Silksong, Project Warlock II, Iron Harvest, The Rogue Prince of Persia.

**Working, with issues:**
- Wasteland 3: the UI ghosted with Force TAA on; 0.4.9 should fix that (not yet confirmed).
- BALL x PIT: the HUD ghosts.
- Cult of the Lamb: see-through objects jitter; turning `JitterTransparents` off may help.
- Rogue Legacy 2, Oxygen Not Included: the 2D art looks worse; not recommended.
- Stick it to the Stickman: stutters during transitions.

**Not working yet:**
- Skul, POSTAL: Brain Damaged, Prince of Persia: The Lost Crown: didn't work in 0.4.8; 0.4.9 adds support for their
  engine version, to be retested.
- TUNIC, Blasphemous 2: the game's build leaves out parts the bridge needs.
- The Last Campfire, Viscerafest, Turbo Overkill: cause unknown; a report with logs would help.

## Doesn't work

| Game | Why |
|---|---|
| Viewfinder | The game has no TAA and lacks the motion data TAA needs, so Force TAA can't add it |
| Golden Light | Its Unity version has no TAA. 0.4.9's Force TAA for older URP may change that (not tried) |
| DREDGE | 32-bit game; OptiScaler and the bridge are 64-bit only |
| Gunfire Reborn | Its render pipeline (LWRP) has no TAA to take over |
| Ori and the Will of the Wisps | Its own renderer draws the scene in separate layers, which can't be upscaled as one image |
| Solo Leveling: ARISE OVERDRIVE | The game's modified TAA crashes when forced on (black screen) |

## Not tested yet

- HDRP games on Vulkan.
- Post Processing v2 games on Vulkan: not supported yet.

Technical details per game (Unity version, render pipeline, graphics APIs in the build) and how to check a game
before buying or downloading it: [docs/GAMES_TECHNICAL.md](docs/GAMES_TECHNICAL.md).
