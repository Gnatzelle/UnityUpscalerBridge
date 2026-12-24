# Compatibility

Below is a list of games in which the Unity Upscaler Bridge has been tested. If your game isn't listed, feel free to try it: most Unity games that offer TAA, or that use one of the supported render pipelines, have a good chance of working.  

Please [report your feedback](https://github.com/cdozdil/UnityUpscalerBridge/issues/new/choose), whether it works or not, so the list can be updated.

The game needs Unity 2019 or newer; the oldest version confirmed to work is 2019.4. Unity 5 games can't work.

---

**How to read the table**

- **Upscales:**
  - *Yes* means you can render at a lower resolution and let DLSS / FSR / XeSS upscale.
  - *No (DLAA)* means the bridge replaces the game's anti-aliasing at native resolution only (DLAA, FSR / XeSS native AA). Better image quality, no performance gain.
- **In game, choose:** the graphics setting to pick.
  - *Force TAA* means the game has no TAA of its own - turn on `Force TAA` in the bridge's tab in OptiScaler's menu (or `ForceTaa=true` in `UnityUpscalerBridge.ini`).
  - *Automatic* means the bridge already turns it on for that game.
- **Tested with:** the graphics API it was confirmed on.
  - Other APIs may work too; DirectX 11 is the most tested.

---
> [!NOTE]
> - _Not all games will see benefits from using upscaling, especially if they have distinct artstyles led by creative direction. Below list is made for general testing purposes._
> - **Hudless** and **Reflex** are optional, experimental extras
>   - _Hudless gives OptiScaler's frame generation a frame without the UI, Reflex lowers input latency. Both are off by default._

---

## Works

| Game | Upscales | In game, choose | Tested with | Notes | Images |
|---|---|---|---|---|---|
| 1000xRESIST | No (DLAA) | TAA | DX11 | | [1](https://github.com/user-attachments/assets/89df965c-ad95-4404-9b6c-7ba03cfa8d0b) [2](https://github.com/user-attachments/assets/7d99f9e3-e2e7-45e0-9f7e-cc4cb78db7c4) |
| Against the Storm | No (DLAA) | Force TAA | DX11 | Force TAA on. Reflex option works. | [1](https://github.com/user-attachments/assets/35e02bd9-c324-4c3c-b0f4-821f21ec4d52) [2](https://github.com/user-attachments/assets/2aa4a960-dbe4-4504-b921-0ba04d58a020) [3](https://github.com/user-attachments/assets/1bca55df-6260-4a57-8c54-ea9471bc8d46) |
| Atelier Resleriana RW | Not reported | Automatic | Not reported | Reported working by a contributor. Needs 0.5.2 |  |
| ATLYSS | No (DLAA) | Automatic | DX11 | The game's MSAA is switched off while it runs |  |
| Art of Rally | No (DLAA) | Automatic | DX11 |  | [1](https://github.com/user-attachments/assets/41b642a4-9e5b-4e01-ada4-cb41ec557269) |
| BALL x PIT | No (DLAA) | Automatic | DX11 | _**UI ghosts when moving**_, Reflex works | [1](https://github.com/user-attachments/assets/6a7e528c-bdc4-40d0-bc93-90abd0ced92e) [2](https://github.com/user-attachments/assets/6eddca26-f6b9-4585-af0d-4ab46fc05467) |
| Bendy and the Dark Revival | No (DLAA) | TAA (tested with Force TAA on) | DX11 | Hudless and Reflex work |
| Between Horizons | No (DLAA) | Force TAA | DX11 | Using upscaling seems to alter the white lines effect on the blue holograms in the background. | [1](https://github.com/user-attachments/assets/e4906d13-e0bb-4c88-a190-f157bac531cc) |
| Between Horizons (demo) | No (DLAA) | Force TAA | DX11 | Turn `ObjectMotion` on too (experimental): characters get their own motion as a whole, their walk animation none. Holograms' motion (`LateDepth`) is on by default, their flicker gets none. Needs 0.5.2 |  |
| Blue Prince | No (DLAA) | TAA | DX11 | No Hudless: the game colour-grades the screen after drawing its UI |
| Castlevania: Belmont's Curse | Yes | Force TAA | DX11, DX12 |  | [1](https://github.com/user-attachments/assets/e599b77d-6f24-41be-97dc-0dffecc60332) [2](https://github.com/user-attachments/assets/45d486f9-336e-4b92-aeb9-e3c5e268e07c) |
| Cities: Skylines II | Yes | DLSS | DX11 | No TAA option; for native-resolution AA set OptiScaler's upscale ratio to 1.0 |
| COCOON | No (DLAA) | Force TAA | DX11 | The game's MSAA is switched off while it runs. Things that move on their own (the player, creatures) can smear; `ObjectMotion` (optional, experimental) gives them their own motion (as a whole) | [1](https://github.com/user-attachments/assets/25e8b1dc-6d63-487e-872d-9a2a3c954ec7) [2](https://github.com/user-attachments/assets/2b70b01f-6e01-4bde-9ef6-ff2e8789d68f) |
| Contraband Police | No (DLAA) | Force TAA | DX11 | Hudless and Reflex work |
| Cult of the Lamb | No (DLAA) | Automatic | DX11 | See-through object outlines flicker; turning `JitterTransparents` off may help, Reflex works | [1](https://github.com/user-attachments/assets/f162f431-7e76-469e-9d4e-4253bb6b3164) [2](https://github.com/user-attachments/assets/9ff45e47-2711-40b3-82f7-52d24644eae6) |
| Darkest Dungeon II | Yes, see notes | TAA, or Force TAA | DX11 | The carriage's dust can show in the wrong place. TAA in fights: fix being tested |
| Death's Door | No (DLAA) | TAA | DX11 | In-Game ANTI ALIASING option must be enabled. Reflex option works | [1](https://github.com/user-attachments/assets/2e405a52-6cde-492a-8ad5-5b10ef5672b6) [2](https://github.com/user-attachments/assets/ef1b28a9-2795-49a0-a580-5696aa68a415) [3](https://github.com/user-attachments/assets/f9a02d97-b937-4d8e-a272-6dd81add218d) |
| Death Must Die | No (DLAA) | Force TAA | DX11 | Player report. Things that move on their own can smear (camera motion only). Needs 0.5.2 |  |
| Deep Rock Survivor | Yes, see notes | TAA | DX11 | Upscaling works, but the UI goes through the upscaler too and moves with the camera: keep the render scale at 1.0 for now | [1](https://github.com/user-attachments/assets/19cc6e02-260a-4b62-90b6-cb450a32ff3c) [2](https://github.com/user-attachments/assets/bc8e482f-375a-446f-b898-3ce6d5be7f3c) |
| Dinkum | Yes | Force TAA | DX11 | Fine after the intro; during the intro's zeppelin flight FSR 3.1 shows dark blocks around its moving shadow. Reflex and Hudless work |
| Dungeons of Hinterberg | No (DLAA) | Force TAA | DX11 | | [1](https://github.com/user-attachments/assets/071cfa8b-34fb-4340-b82e-425b23549082) [2](https://github.com/user-attachments/assets/40348aef-a654-42e5-9208-fdc21dea86e7) |
| Egging On | Yes | TAA | DX11 | | |
| Echoes of Mystralia | Not reported | Force TAA | DX11 | Player report (DLAA). The game's MSAA is switched off while it runs. Needs 0.5.2 |  |
| FAR: Changing Tides | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/946d9535-0b90-48ce-a3b0-000d5b554671) [2](https://github.com/user-attachments/assets/50fe724d-aa4b-4098-8f50-41a12041e398) |
| Frontier Hunter | No (DLAA) | Automatic | DX11 | The game's own TAA (CTAA) and MSAA are switched off while it runs. Needs 0.5.2 |  |
| GTFO | Not tried (DLAA works) | TAA | DX11 | Reflex works; upscaling not tried yet | [1](https://github.com/user-attachments/assets/d44b520a-2b0b-42f5-b652-9c29ff3c04e8) |
| Hell Clock | No (DLAA) | Automatic | DX11 |  | [1](https://github.com/user-attachments/assets/bdc65b50-a747-452b-9f9e-fc35d93b205c) [2](https://github.com/user-attachments/assets/74926a49-98c8-46c0-9f7d-c6b33e7ea090) |
| Hollow Knight: Silksong | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/080d32c2-ed9b-4b2a-bdfe-8543260b4c7c) [2](https://github.com/user-attachments/assets/de0c806a-1618-4a31-b522-c9e55b72babf) |
| House Flipper 2 | Yes | DLSS or TAA | DX11 | The game's own DLSS option actually runs FSR 3; with the bridge you get the upscaler picked in OptiScaler |
| Into the Dead: Our Darkest Days | Yes | DLSS | DX11, DX12 | |
| Iron Harvest | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/0a9ee6b5-bf89-4ab6-b747-c1e83de0a6ee) [2](https://github.com/user-attachments/assets/fd5d4ba0-a6af-4168-b62d-20411c338731) |
| Kerbal Space Program | No (DLAA) | Automatic | DX11 | The game's MSAA is switched off while it runs. With the Scatterer mod, Scatterer's own TAA and SMAA are switched off while the bridge runs; its settings file isn't changed |
| LEGO Builder's Journey | Yes | DLSS or TAA | DX12 | The game's FSR option is FSR 1 and isn't taken over |
| Life is Strange: Before the Storm Remastered | No (DLAA) | Automatic | DX11 | |
| Lost in Random: The Eternal Die | Yes | TAA; for upscaling lower the game's render scale | Not reported | Reported working by a player (FSR 4, render scale 0.75) |  |
| Megabonk | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/630a4de1-1516-481d-ad7e-a5212bf2c013) |
| NEBULOUS: Fleet Command (demo) | No (DLAA) | TAA | DX11 | Reflex and Hudless work. The game itself doesn't start on DX12 |
| Neptunia Riders VS Dogoos | No (DLAA) | Force TAA | DX11 | Reflex works |
| Nine Sols | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/520217db-3ce8-4832-8fc7-e8e8fb8d4a9f) [2](https://github.com/user-attachments/assets/6bdf9de5-931f-41c8-b5ae-b89792fe7176) |
| Nunholy | No (DLAA) | Force TAA | | |
| Neon White | No (DLAA) | Automatic | DX11 | Force TAA and `ObjectMotion` are on by default: the bridge draws motion vectors for moving objects itself (experimental; characters move as a whole, limb animation still relies on camera MVs). Reflex works | [1](https://github.com/user-attachments/assets/847ca94e-8583-4c9b-af93-60f07131fc3c) [2](https://github.com/user-attachments/assets/c1d40329-7f54-44dc-a9d1-9d6fcd77ee6f) |
| Nuclear Option | Yes | Force TAA | DX11 | No hudless |  |
| Occupy Mars: The Game | No (DLAA) | TAA | DX11 | Reported working by a player, also with frame generation |  |
| Outer Wilds | No (DLAA) | Automatic | DX11 | NPCs, foliage and particles can smear. `ObjectMotion` (optional, experimental) gives walking NPCs and other moving objects their own motion (as a whole: animation in place still relies on camera MVs). Reflex works |  |
| Outward: Definitive Edition | No (DLAA) | Force TAA | DX11 | The game's render scale only stretches the image. Hudless works at full render scale only | [1](https://github.com/user-attachments/assets/0e94465b-3252-43d1-8df4-106e49477cbd) |
| Oxygen Not Included | No (DLAA) | Automatic | DX11 | Works, but not recommended due to artstyle changes, Reflex works | [1](https://github.com/user-attachments/assets/6ec5b8e3-14b7-4c4e-b91a-98d63574aa85) [2](https://github.com/user-attachments/assets/a2f1e329-4c56-4df2-8c56-eaff134970d4) |
| PEAK | Yes | STP, or TAA with Force TAA | DX11, DX12, Vulkan | |
| Pools | Yes | DLSS, FSR or TAA | DX11 | |
| POSTAL: Brain Damaged | No (DLAA) | Automatic | DX11 | Relies on Camera MVs due to old engine version (ML upscalers deal with it), Force TAA and `ObjectMotion` are on by default: enemies and other moving things get their own motion instead of smearing, Reflex works | [1](https://github.com/user-attachments/assets/7c8dae56-3634-4fe2-8ca9-2dbc7781ebbb) [2](https://github.com/user-attachments/assets/f2c84bb9-0b5d-4ca6-9d52-fe9f7309f460) |
| Prince of Persia: The Lost Crown | No (DLAA) | Automatic | DX11 | Relies on Camera MVs due to old engine version (ML upscalers deal with it), Reflex works | [1](https://github.com/user-attachments/assets/b76fd944-4ba4-4635-b350-c8f72d11bbd7) [2](https://github.com/user-attachments/assets/c71b70a5-35f6-4625-aec7-b116d1747338) |
| Prodeus | No (DLAA) | Force TAA | DX11 | Some MV blob issue. Reflex works | [1](https://github.com/user-attachments/assets/810077cf-cc9b-45f5-a263-57fc938b7de9) [2](https://github.com/user-attachments/assets/f68cfeb5-fb60-493a-90fa-1802fb268737) |
| Project Warlock II | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/52fbe9f3-49fc-471e-8915-d19680e27d65) [2](https://github.com/user-attachments/assets/5dabaa24-8c1f-41c3-bb43-a59d65f18564) |
| Punishing: Gray Raven | No (DLAA) | Force TAA | DX11 | Newer stages have the game's own TAA (keep its anti-aliasing on), the rest needs Force TAA. `ObjectMotion` (optional) gives characters their own motion, as a whole; without it, camera motion only. Stages the game renders at 1.4x the output's resolution run at 1x (`LimitRenderScale`); the lobby stays at 1.33x. Reflex works. Online game with an anti-cheat (ACE): use at your own risk |  |
| Raft | No (DLAA) | Automatic | DX11 | Reflex works |
| Realm of Ink | No (DLAA) | Force TAA | DX11 | Player report. Needs 0.5.2 |  |
| R.E.P.O. | No (DLAA) | Automatic | DX11, DX12 | The image is darker with TAA on (the game's own TAA does the same). No Hudless |
| REPLACED | No (DLAA) | Automatic | DX11 | Things that move on their own can smear (camera MVs only, as in the game's own TAA); `ObjectMotion` (optional, experimental) gives moving characters and objects their own motion as a whole, animation in place still gets none. Hudless works. Needs 0.5.2 |  |
| Risk of Rain 2 | No (DLAA) | Automatic | DX11 | | [1](https://github.com/user-attachments/assets/9c48be7e-5065-476d-b99f-c67230fcbc6e) [2](https://github.com/user-attachments/assets/77df3ac0-2f0a-41b0-8dec-3f52a905968e) |
| Rogue Legacy 2 | No (DLAA) | Automatic | DX11 | Works, but not recommended due to artstyle changes | [1](https://github.com/user-attachments/assets/e82270b3-1e8c-4f6b-9a71-9aeb36fef5a8) [2](https://github.com/user-attachments/assets/4bef1a21-4c8d-42b2-9372-3fbfac4fccf8) |
| Shape of Dreams | Yes | Automatic | DX11 | Turn the game's dynamic resolution off: it switches TAA off while it scales | [1](https://github.com/user-attachments/assets/c213d301-43dd-4c08-8253-b1358daf6ed0) [2](https://github.com/user-attachments/assets/262789ca-be29-4459-a804-d2a0835fb20b) |
| shapez 2 | Yes | Automatic | DX11, DX12, Vulkan | The bridge repairs the game's motion data. Still smearing: the hub's centre portal, the trains' coloured panels and the belts' moving surface. The UI renders at the lower resolution when upscaling |
| Slime Rancher | No (DLAA) | Force TAA | DX11 | | [1](https://github.com/user-attachments/assets/3ad94711-23c5-4115-87b3-d6d0add99c48) |
| Sons of the Forest | Yes | DLSS or TAA | DX11 | The game's FSR 3 option isn't taken over. Hudless works |
| Soulstone Survivors | Yes | TAA | DX11 | | [1](https://github.com/user-attachments/assets/46a15c83-7659-44fe-867d-bfcd8c767a76) |
| Stick it to the Stickman | No (DLAA) | Automatic | DX11 | Works, but stutters during transitions (lots of camera hooks), Reflex works | [1](https://github.com/user-attachments/assets/5407170d-92bb-46aa-8e38-0c32446dc0f5) [2](https://github.com/user-attachments/assets/e6590c41-c2a7-4abf-ad6d-1f57d2d57817) |
| Subnautica | No (DLAA) | Automatic | DX11 | Requires `Camera motion vectors...` & `Object motion over...` |
| Subnautica: Below Zero | No (DLAA) | Automatic | DX11 | Requires `Camera motion vectors...` & `Object motion over...` | [1](https://github.com/user-attachments/assets/ed690a73-f152-4473-831e-789110a03d85) [2](https://github.com/user-attachments/assets/43eb2746-f417-4cd8-bb8a-7e88f84577fe) |
| SULFUR | No (DLAA) | Automatic | DX11 | Reflex and Hudless work | [1](https://github.com/user-attachments/assets/bd4be8a5-f27c-41f1-a07d-ac0e77a4e059) [2](https://github.com/user-attachments/assets/5b41e7a0-d29d-4218-885e-00fe42c85e35) [3](https://github.com/user-attachments/assets/1926c555-3bcc-4e1c-be1b-7702bfe43ee1) [4](https://github.com/user-attachments/assets/f06eb902-3ba7-491a-b9ff-b3db59aeff5e) |
| SWORN | Yes | TAA | DX11 | | [1](https://github.com/user-attachments/assets/4ff5107c-3b93-45ab-b7b9-0eb931ec8363) [2](https://github.com/user-attachments/assets/4fb6b090-b2b6-4578-b9c3-ba63c20da76a) |
| Synthetik 2 | No (DLAA) | TAA | DX11 |  | [1](https://github.com/user-attachments/assets/3d949377-b7af-42ae-b843-d72d203a5e6e) |
| The Last Hero of Nostalgaia | No (DLAA] | Force TAA | DX11 | Force TAA on required. Reflex option works. | [1](https://github.com/user-attachments/assets/1cb5244c-af49-44d5-b534-79b127b8fcf7) [2](https://github.com/user-attachments/assets/21e8b131-20a9-4392-9dc6-12cce1db3345) |
| The Long Dark | No (DLAA) | TAA | DX11 | The game hands over poor depth information, which limits quality. Hudless works |
| The Planet Crafter | Yes | Force TAA | DX11 | The game's MSAA is switched off while it runs. Hudless works |
| The Rogue Prince of Persia | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/fdb51768-4b6b-4c47-8d40-c9e9fae3f64c) [2](https://github.com/user-attachments/assets/d9a74453-f0ab-45c1-b5db-2a0786f84328) |
| The Stanley Parable: Ultra Deluxe | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/a8897762-c785-417b-859f-465a8347ac42) [2](https://github.com/user-attachments/assets/ec65d65d-9ba9-4f7d-bf46-85a5fbc15809) |
| Timberborn | Yes | Force TAA | DX11 | The game itself doesn't run on DX12 |
| Tormented Souls | No (DLAA) | TAA | DX11 | DLSS failed to start before 0.5.2 | [1](https://github.com/user-attachments/assets/9b5f386e-b209-46b6-bf11-b39f210770ba) |
| Touhou Dystopian | Yes | Automatic | DX11, DX12 |  | [1](https://github.com/user-attachments/assets/7b5558b8-ed90-428e-a654-91956c7ee8b8) |
| TUNIC | No (DLAA) | Automatic | DX11 | Uses orthogonal camera which makes the depth act weird (FSR kinda deals with it, but XeSS and DLSS might have issues). Reflex works | [1](https://github.com/user-attachments/assets/32bc1e4a-2f9f-4b5e-a976-52510d7bf8a9) [2](https://github.com/user-attachments/assets/73ca6398-1986-4571-9220-50cc5cb351ac) |
| Turbo Overkill | No (DLAA) | Automatic | DX11 | Game has TAA (also works with Force TAA). Debug view has some weirdness, but seems to work otherwise. Reflex works | [1](https://github.com/user-attachments/assets/b4e0181f-2ab7-4f8a-bd0d-6ceb5b522dfb) [2](https://github.com/user-attachments/assets/b39a4a04-6821-4d0c-aa7e-89e65fdc5707) |
| VED | Not reported | Force TAA | DX11 | Reported working by a player. Needs 0.5.2 |  |
| Untitled Goose Game | No (DLAA) | Automatic | DX11 |  | [1](https://github.com/user-attachments/assets/6b428e8f-c3a9-4b7a-8268-25ef1b16aa6d) [2](https://github.com/user-attachments/assets/17220c6a-88de-4702-914b-25f95d903a47) |
| ULTRA KILL | No (DLAA) | Force TAA | DX11 | | [1](https://github.com/user-attachments/assets/60c945fb-1aa5-4fe9-92af-4bccf26fe058) |
| V Rising | No (DLAA) | TAA | DX11 | The game's DLSS isn't included in its build. `Fsr1ToTaau` (experimental) upscales but blurs the game's edge effects. Reflex works |
| Valheim | No (DLAA) | TAA | DX11, DX12, Vulkan | The game's own render scale isn't taken over. Hudless needs that render scale off | [1](https://github.com/user-attachments/assets/34669370-a71b-4fd9-94a4-7048a0853ed5) [2](https://github.com/user-attachments/assets/3993e9f6-faf7-4bd0-8077-97ca9ac2b78f) [3](https://github.com/user-attachments/assets/864bd79a-78dd-4187-807f-40a63e10a78e) [4](https://github.com/user-attachments/assets/c170e61d-1d21-4643-846a-ae15bbacd337) |
| Viscerafest | No (DLAA) | TAA | DX11 | Game has TAA (also works with Force TAA). Hudless works | [1](https://github.com/user-attachments/assets/25e7fb7f-c3ab-4784-abd7-d6f4ec713020) [2](https://github.com/user-attachments/assets/93d22e15-3433-4ad5-840f-c7ee35e37681) |
| Warhammer 40,000: Rogue Trader | Yes | TAA; for upscaling also the game's FSR option (its quality sets the render scale) | DX11 | The bridge replaces the game's FSR 1 upscale. While upscaling, selection highlights are drawn before post-processing. Hudless has no UI, but its colours differ slightly from the final frame: the game colour-grades the whole screen again after drawing its UI. Reflex works | [1](https://github.com/user-attachments/assets/8aa2e9f7-ad23-4f1d-8ab3-9acb72c32a48) [2](https://github.com/user-attachments/assets/673c0eee-4da3-4e4b-81d5-360fa7dfb6c7) |
| Wasteland 3 | No (DLAA) | Automatic | DX11 | Use in-game TAA, using Force TAA makes the UI ghost, Reflex works | [1](https://github.com/user-attachments/assets/3909ee81-1c6b-48cd-9dd4-736d827516c0) [2](https://github.com/user-attachments/assets/b32e4ee0-9854-4edb-9c2d-f321e943853a) |
| Windblown | No (DLAA) | Automatic | DX11 | Reflex works | [1](https://github.com/user-attachments/assets/c85b66c1-7bc9-49e2-9b61-4a28116e9364) [2](https://github.com/user-attachments/assets/1d88e567-713f-40a5-b84f-01b267a74366) |

---

## Doesn't work

| Game | Why |
|---|---|
| Blasphemous 2 | 2D camera, upscaling won't work |
| Cities Skylines | Unity 5 with the old Mono runtime, which the bridge doesn't support |
| DREDGE | 32-bit game; OptiScaler and the bridge are 64-bit only |
| Golden Light | Its Unity version has no TAA. 0.4.9's Force TAA for older URP may change that (not tried) |
| Gunfire Reborn | Its render pipeline (LWRP) has no TAA to take over |
| Lost in Random (2021) | The game has no TAA (FXAA only) and its build lacks what Force TAA needs. It also closes at start on Proton |
| Motorsport Manager | Unity 5 with the old Mono runtime, which the bridge doesn't support; its only anti-aliasing is FXAA-style post effects (no TAA) |
| Ori and the Will of the Wisps | Its own renderer draws the scene in separate layers, which can't be upscaled as one image |
| Pathfinder: Wrath of the Righteous | Custom renderer |
| Skul: The Hero Slayer | Not compatible: Unity's plugin-event/native-texture API is missing |
| Solo Leveling: ARISE OVERDRIVE | The game's modified TAA crashes when forced on (black screen) |
| Tales of Berseria Remastered | Its own renderer has no TAA (FXAA and SMAA only) and no motion data, so there is nothing to take over |
| The Good Life (demo) | Its own renderer has no TAA (FXAA only) and no motion data, so there is nothing to take over |
| The Last Campfire | Built for OpenGL only, which OptiScaler doesn't support; `-force-d3d11` can't help (no DirectX shaders in the build) |
| Viewfinder | The game has no TAA and lacks the motion data TAA needs, so Force TAA can't add it |

---

## Not tested yet

- HDRP games on Vulkan.
- Post Processing v2 games on Vulkan: not supported yet.

Technical details per game _(Unity version, render pipeline, graphics APIs in the build)_ and how to check a game: [docs/GAMES_TECHNICAL.md](docs/GAMES_TECHNICAL.md).
