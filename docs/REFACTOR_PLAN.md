# Refactor plan (pending)

From a structure review on 2026-11-25; to do after the open game fixes (COCOON, POSTAL: Brain Damaged). Every step is
a pure move, buildable with `build.bat`, checked by identical log and summary lines on one game per path (Neon White:
URP 10-13, Subnautica: PPv1, a PPv2 / built-in / URP 17 game).

## Diagnosis

Sound as they are: `runtime.cpp`, `ngx_vk.cpp`, `mvfix.cpp`, `instancemv.cpp`, `hudless.cpp`, `reflex.cpp`, `hdrp.cpp`
(cohesive, internals file-static); `pure.h` + `selftest.cpp` gating the build; `Managed` / `FindManaged` /
`CallManaged` as the abstraction for stripped methods.

What hurts:
- `postprocessing.cpp` is five modules: global-texture API, "textures of ours" (RenderTexture / CommandBuffer blits,
  engine-binding fallbacks), PPv2, PPv1, built-in Force TAA, Scatterer (KSP), URP 10-13 Force TAA. URP 10-13 reaches
  into built-in TAA's state (`g_bt.cbCtor` / `cbClear`); the camera matrix helpers (`GetMatrix`, `ToMat`,
  `PpCaptureMatrices`, `PpFillRebuild`) sit in the built-in section, forward-declared for PPv2. Near-duplicates:
  `Halton`, `Ascii`, `LogCamera` / `U10LogCamera`, `IsViewCamera` / `U10IsView`; the "missing (stripped?)" needs table
  twice.
- `urp.cpp`: about ten sections (URP 14-16, 17 render graph, 17 Compatibility Mode, stacks, overlay UI, Force TAA)
  joined by forward declarations, which are the seams to cut on.
- Stripped methods handled three ways: `Managed`; hand-rolled `MethodInfo*` + `void* icall` pairs cast at each call
  (`g_pp.propertyToIdIcall`, `getGlobalIcall`, `whiteIcall`, `g_pp1.issueIcall`, `g_game.issueIcall` /
  `nativePtrIcall`); version-gated bindings with other signatures (`g_rt.blitIcall` / `copyIcall`). The same
  `FindManaged("UnityEngine", "Camera", ...)` lookups repeat in ngx.cpp, hudless.cpp, postprocessing.cpp,
  instancemv.cpp, reflex.cpp.
- `bridge.h` is NGX ABI + Unity plugin ABI + runtime API + options + every module's surface; some section labels name
  the wrong file.
- `ngx.cpp` hides a second module: texture / render-buffer plumbing (`TextureRef`, `ResolveTexture`, SEH probing, copy
  events, `IssueEvent`), unrelated to NGX.
- Game quirks scattered: `kGames` (positional fields, optiscaler.cpp), Outer Wilds ground body in `g_bt`, Scatterer.
- `CompatSummary` / `DrawStatusTab` call about 25 `XHooked()` / `XAvailable()`; each new path means bridge.h plus
  three or four edits there.

## Target (flat, file prefixes; subfolders would clash `.obj` names on the single `cl` line)

```
unity.h / unity.cpp      shared managed helpers: textures of ours + command buffers (ResolveRtApi, Rti, Blit / Copy,
                         NewTexture / FreeTexture / Alive, MethodWithParams, one EnsureCommandBuffer), camera (GetMatrix,
                         ToMat, Halton, matrix capture + rebuild fill, Ascii, one camera logger, one lazily resolved
                         CameraApi of Manageds), shader globals, a Needs helper for the "missing (stripped?)" line
textures.cpp             from ngx.cpp (render buffers, TextureRef / ResolveTexture, copy events, IssueEvent)
ppv2.cpp  ppv1.cpp  builtin_taa.cpp  urp10.cpp            from postprocessing.cpp
urp.cpp (install + shared)  urp_graph.cpp  urp14.cpp (14-16 + 17 Compatibility Mode)  urp_stack.cpp   from urp.cpp
games.cpp                kGames (named fields), Outer Wilds ground body, Scatterer
options.cpp  status.cpp  from optiscaler.cpp
abi_ngx.h  abi_unity.h   from bridge.h (still included by it)
docs/CHANGELOG.md        the README's changelog (about 220 of its 304 lines)
```

## Steps, by value against risk

Progress (2026-11-26): steps 1 and 2 done as one move (string literals of the build unchanged). Left out of them, not
pure moves: Scatterer and the ground body stay in builtin_taa.cpp; the `Needs` helper, one `CameraApi`, and merging
`LogCamera` / `U10LogCamera`, `IsViewCamera` / `U10IsView`, the other `Halton`s.
Steps 3 and 4 done the same day. Copy events stayed in ngx.cpp: they record into its D3D12 command lists (`g_d12`).
bridge.h's ngx.cpp declarations sat under `// mvfix.cpp` with comments on the wrong lines; regrouped.
Then the trimmed rest (chosen over the full plan): kGames flags, four icall pairs through `Managed`, bridge.h labels.
Dropped: the bridge.h split, the urp.cpp split (until a new URP version needs it), status.cpp / options.cpp, the
status struct, and merging the camera helpers (they share a seen-once table only; their scoring differs and URP
10-13's is still changing for COCOON). There are no other `Halton`s. The `_Injected` and version-gated bindings stay
hand-rolled.

1. Extract `unity.h/.cpp` from postprocessing.cpp (unblocks the rest; drop `static`, move; `g_bt.cbCtor/cbClear` to the
   shared command-buffer helper).
2. Split `urp10.cpp`, then `builtin_taa.cpp`, `ppv1.cpp`, `ppv2.cpp`; Scatterer and ground body to `games.cpp`.
3. Split `textures.cpp` out of `ngx.cpp`.
4. Changelog to `docs/CHANGELOG.md`.
5. Split `bridge.h` into the ABI headers (still included by it: no includer changes).
6. Split `urp.cpp` (riskiest: about 15 statics become externs in `urp.h`; URP 17 works, so last of the moves).
7. `status.cpp` / `options.cpp`; `kGames` with named fields; optionally one status struct per path instead of the
   predicates (behaviour-adjacent: separate from the moves).
8. Hand-rolled icall pairs to `Managed`, one call site per commit (not a pure move).
9. Optional: `build.bat` with `*.cpp` and a `build\` output folder, `build.bat release` writing the .7z there. Postponed:
   it churns git history for little gain (`.gitignore` already covers the artifacts).

## Risks to keep in view

- Name collisions once statics become external: `g_ui` (urp.cpp and hudless.cpp), `Renderer()` vs `UrpRenderer`,
  `Distance`, `g_urp*`: prefix them or keep them static.
- `ApplyGameDefaults` runs in `DllMain` and writes `g_opt`: `g_opt` and `kGames` stay constant-initialised (no
  constructors, no `std::string`).
- Lazy `static Managed x = FindManaged(...)` stays lazy: eager resolution on the install thread runs before the graphics
  device and Mono's assemblies exist.
- Mono hook timing: every `Install*` before `MonoHooksQueued()` in the same pass, `InstallBuiltinTaa` last (reads
  `g_found`).
- `PreHook` detours stay frame-free (Mono's exception unwinding); no helper that calls the original around them.
- `HookedRuntimeInvoke` is per-invoke hot: `BuiltinTaaOnMainThread` stays a cheap direct call.
- The `Blit` / `Copy` engine-binding gate (Unity 2020.3 / 2021.3) moves together with its casts.
- Splitting without LTCG loses some inlining of per-frame helpers (`RtiOf`, `GetMatrix`): negligible.

Tests worth adding to `selftest`: `ToMat`, `FillRebuild` / `Invert`, `Halton`, `ClampRenderScale`, the `kGames`
lookup; `CompatSummary`'s decision as a pure function of a status struct.
