# Light Bleed Fix — Design (Part 1)

Status legend: **READ** = read in repo source or Ghidra; **GUESSED** = inference not verified;
**TESTED** = only if the user reported running it (nothing has been).

Baseline shader: `package/Shaders/Lighting.hlsl` at `387217aa41a211f3721b2b322269e9b12af4768b`
(`1.8.4-grass`), copied byte-identical to `Shaders/Lighting.hlsl.orig` (117,428 bytes).
Code reference: tag `working-phase4` = `7b762854f4c4f3081ad4bbe3f0bdcd10717a96ae`.
Offsets source: `/home/truman7773/RE/offsets-se-ae/offsets-ae-1.6.1170.0.txt` (ID → VA, no names).

---

## 0. Part 0 results

1. True-Shaders was clean when inspected.
2. `light-bleed-fix` origin head is `7b76285` ("apply patch 4"), one commit past `d48ad3c0`.
   Origin carries **zero tags**, so `working-phase4` was created as a **local** tag at `7b76285`
   (not fetched from origin).
3. `1.8.4-grass` = `387217aa41a211f3721b2b322269e9b12af4768b`, checked out plain, HEAD verified.
   `light-bleed-fix` not deleted or modified.
4. `Shaders/Lighting.hlsl.orig` copied unmodified and verified with `cmp`.
5. New plugin: CMake + `add_commonlibsse_plugin`, C++23, MSVC x64 static, vcpkg overlay ports
   (`clib-util`, `clib-utils-qtr`, `directxtk`, `skse-mcp`, `xbyak`, `rapidcsv`), Steam `mods`
   output. Product `LightBleedFix`, author `Truman` (uncommitted working-tree edit).
   CommonLibSSE-NG `v3.7.0-129-gb93280e8` (`b93280e8`, 2024-09-03). Existing sources:
   `plugin.cpp`, `Manager.cpp`, `Hooks.cpp`, `Events.cpp`, `Settings.cpp`,
   `Serialization.cpp`, `Utils.cpp`, `MCP.cpp`; `include/SKSEMenuFramework.h` untracked.
   Stage 1 now implements `plugin.cpp`, `Manager.cpp`, `Hooks.cpp`, and `Events.cpp`;
   `Settings.cpp`, `Serialization.cpp`, `Utils.cpp`, and `MCP.cpp` remain empty.
6. Files to copy from `working-phase4` and their Community Shaders dependencies:

   | File | CS internals used |
   |---|---|
   | `src/Features/PointLightOcclusion/PointLightOcclusion.h/.cpp` | **none.** CommonLibSSE `RE::` only (`NiLight`, `TESObjectREFR`, `TESObjectSTAT`, `BSTriShape` runtime data, `TES::ForEachReference`, `BSVisit::TraverseScenegraphGeometries`), plus `fmt` logging. |
   | `src/Features/PointLightOcclusion/CubeDepthMap.h/.cpp` | **none** in the shader. The `.cpp` uses the fork's own `Globals.h` / `Utils/D3D.h` for `globals::d3d::device` / `context` and hardcodes `Data\Shaders\LightLimitFix\CubeDepthMap.hlsl`. No `Util`, `ConstantBuffer`, `State`, `ReverseZ` or CS globals. |
   | `features/Light Limit Fix/Shaders/LightLimitFix/CubeDepthMap.hlsl` | **none.** Standalone `cbuffer b0`, no CS includes, no ReverseZ, no SRVs. |

   Incompatibilities with the new design:
   - `PointLightOcclusion` stores `NiPointer<BSTriShape>` per light and re-collects every pass;
     the new contract forbids stored shape pointers and requires a temporary list released after
     the cube build. Only its traversal logic is reusable.
   - `CubeDepthMap` keeps `lastShapePointers` (raw) but the collection still owns `NiPointer`s,
     and it binds its own `b0` CB in VS and PS and restores all D3D state. Workable for a
     separate pass, not for the main lighting pass.

---

## 1. Address mapping and sections A–E (verified in Ghidra)

The offsets file confirms every supplied address: `17610 → 14026EC50`, `106326 → 1414A0940`,
`106331 → 1414A1120`, `106332 → 1414A1250`, `106338 → 1414A21C0`.

### A. Light removal — single source of truth

```
0x1414A21C0  ShadowSceneNode::RemoveAllLights             (343 B)
   loops list1 [base +0x130, count +0x140] and list2 [base +0x148, count +0x158]
   per non-null entry:
       LOCK; ++entry[1];  call 0x1414A1250(this,&entry)      @0x1414A2228 / @0x1414A2298
       LOCK; --entry[1]; if 0 -> vtable+8() release
   then zeroes array [base +0x230, count +0x240], setting +0x520 = 0

0x1414A1120  ShadowSceneNode::RemoveLight(NiLight*)        (296 B)
   requires light != null && *(byte*)(this+0x300) != 0
   scan list1 for entry[9] == light; on hit:
       LOCK; ++ref; call 0x1414A1250(this,&entry,this,index,-2)  @0x1414A119F
       unlink, --ref, release if 0, return
   else scan list2 (+0x148/+0x158); same call @0x1414A121E, unlink/release

0x1414A1250  ShadowSceneNode::RemoveLight(const NiPointer<BSLight>&)  (281 B)
   guard FUN_1401949B0(this+0x1A8, p3, p4, -2)
   FUN_140CC6890(this+0x188, &key, *(this+0x180), 8) -> index
   write entry into array [this+0x178]; ++refcount at +8; return
```

**Yes — one removal function is called by the others.** Both `RemoveAllLights` and
`RemoveLight(NiLight*)` funnel every removal into `0x1414A1250` (the `NiPointer<BSLight>&`
overload), once per list, after locating the entry by the light pointer at offset 9.

But `0x1414A1250` also has three direct external callers, so it is the shared core, not the
only light-touching code:

| Call site | Function | Context |
|---|---|---|
| `0x1414A119F`, `0x1414A121E` | `FUN_1414A1120` | `RemoveLight(NiLight*)`, one per list |
| `0x1414A2228`, `0x1414A2298` | `FUN_1414A21C0` | `RemoveAllLights`, one per list |
| `0x1405B1F56` | `FUN_1405B1F00` | teardown/disable: if flag bit3 at `+0xF8` and `+0xC8 != 0`, calls `0x1414A1250(DAT_142033060 /*global scene node*/, this+0xC8, p3, p4, -2)`, then clears `+0xC8` and releases; then destroys other refs |
| `0x140974B9D` | `FUN_140974B70` | direct |
| `0x1405B2ECD` | `FUN_1405B2EB0` | direct |
| `0x14371C650` | — | DATA xref (function pointer / vtable slot) |

`0x1405B1F00` confirms the pattern: it removes the light held at `+0xC8` from the *global*
scene node and releases it — a path that bypasses both named functions.

**Practical conclusion:** hook `0x1414A1250` as the single source of truth. Hooking only
`RemoveAllLights` + `RemoveLight(NiLight*)` would miss the three direct callers, at least one
of which (`0x1405B1F00`) is a real removal/teardown path.

Threads: all four use `LOCK`/`UNLOCK` plus a thread-id-owned guard (`local_res18`/`local_50`
patterns), so they are serialized/reentrant and can be called from multiple threads. The hooks
run on whatever thread calls them — not guaranteed to be the render thread.

### B. Light entry

`0x1414A0940` `ShadowSceneNode::AddLight` (758 B) creates the object, links it at `+0x26`,
calls `FUN_1414A6260(this+0x160, newLight)`, sets flags/radius/colour from the params struct.
Callers: `0x14026F180` **inside `CreatePointLight`**, `0x1414A0924` (`0x1414A08E0`),
`0x140974DB6` (`0x140974C00`), `0x1414A0F70` (`0x1414A0E60`).

**`CreatePointLight` does call `AddLight` inside itself** at `0x14026F180`.
`AddLight` is the main creator/linker, but it has three callers outside `CreatePointLight`
(two in `0x1414A08E0`/`0x1414A0E60`, one in `0x140974C00`), so it is not provably the only
way a light enters those lists; those three are unverified siblings.

### C. Creation hook order

- `0x14026EB23` (in `0x14026E950`) and `0x1402E13A8` (in `0x1402E12F0`) are both verified
  **unconditional calls to `0x14026EC50` (`CreatePointLight`)**.
- `CreatePointLight` has **16 call sites total** plus one data pointer at `0x143622648`:
  `0x14026EB23`, `0x1402E13A8`, `0x14021720C`, `0x1407D9B0D`, `0x1407E0D96`, `0x1407EE74D`,
  `0x1405B3A57`, `0x1405B1E6D`, `0x1405B2E36`, `0x1405BADB2`, `0x1405BABBC`, `0x1407D46C6`,
  `0x1407D3983`, `0x1407E0FC6`, `0x1407E1622`, `0x1407E755C`.
  The two call sites are therefore **not** the only callers; detouring the function itself is
  the only way to cover all creations, which is why the call-site hooks are dropped.
- CS detours `CreatePointLight` (`REL::RelocationID(17208, 17610)`) and writes the overlay in
  its thunk after `func(...)` returns. Our hook is also a function detour (post-return), so
  both sit on the same target; see the Detours chaining note below.
- Every `CreatePointLight` caller reaches `AddLight` (`0x14026F180`), so the `AddLight` hook
  sees all creations. But `AddLight` runs inside `CreatePointLight`, before CS writes the
  overlay after `CreatePointLight` returns; at that moment the overlay is not yet
  runtime-initialised. That is why ESP lights are registered in the `CreatePointLight`
  post-return hook and never depend on the overlay there. Runtime lights are handled by the
  `AddLight` hook when the overlay flag+marker is present; if it is not, the `AddLight` hook
  logs and defers to the `CreatePointLight` hook.

### D. Enable / Disable (static-change triggers)

- **Enable:** AE 19800, `0x1402EC2B0`.
- **Disable:** virtual slot `0x8A` of the `TESObjectREFR` vtable at `0x1417AE180`.
  Reading the slot gives **`0x1402ECDA0`** (`FUN_1402ECDA0`, 537 B, `(this, bool)`), which
  detaches children and walks `+0x70` calling vtable `+0x118/+0x120` — the Disable override.
  12 vtables carry that same pointer at `+0x450`: `0x1417AE180` plus
  `0x141890680`, `0x1418BDCA8`, `0x1418BE5F0`, `0x1418BF090`, `0x1418BF900`,
  `0x1418C06A8`, `0x1418C0DC0`, `0x1418C15F0`, `0x1418C2038`, `0x1418C28B8`,
  `0x1418C4470`. No derived vtable in that set replaces the slot, i.e. statics inherit it
  rather than override it. I could not resolve the RTTI class names with a quick script, so I
  did not name `TESObjectSTAT`'s vtable individually; the override check is "all 12 share the
  same pointer", not per-class naming.
- **BSLight → NiLight:** `BSLight` derives from `NiRefObject`, **not** `NiLight`
  (`include/RE/B/BSLight.h`). It holds `NiPointer<NiLight> light` at **`0x48`**; the NiPointer's
  pointer is the first 8 bytes, so the NiLight* is at **BSLight + 0x48**. The RemoveLight hook
  reads that pointer before calling the original (the original may unlink/release the BSLight).
- The RemoveLight core `0x1414A1250` is the five-argument function described in §5: it receives
  `this`, the entry pointer, the lock owner, the lock index, and `-2`. The detour declares all
  five and forwards them unchanged; it reads the BSLight from `*entry` and the NiLight from
  BSLight+0x48 before the original, null-checking both.

SetDestroyed is out of scope; it is not hooked or researched.

### E. Threads

The removal/entry functions use locks and thread-id-owned guards (see A), so they are safe from
multiple threads; hooks inherit the caller thread. No render-thread assumption is supported by
the code. Cell-enter tracking uses a separate event sink (see §7), not a TESCellFullyLoadedEvent.

### Source-verified notes (F/G/H)

- **F. Slot audit at `387217a` (verified by grep over `package/` and `features/`, and by
  `PSSetShaderResources`/`CSSetShaderResources` in `src/`).** `Lighting.hlsl` declares
  `b0, b1, b2, b11, b12` and `t0`–`t15`; other shaders add `t71`–`t100`. Used t slots:
  0–15, 17–20, 25, 26, 30, 31, 35–37, 45, 50, 53, 55, 60, 65, 70–100. C++ also binds
  t17, t19, t25, t26, t30–31, t72–73, t76–79, t80, t98. b0–b12 are **all used**:
  b3 = LLF strict lights, b4 = per-shader, b5 = SharedData (also GrassCollisionPerFrame),
  b6 = FeatureData, b7 = skin (also RunGrass cb7), b8 = linear lighting (also cb8),
  b9/b10 = bones, b11 = AlphaTestRef, b12 = PerFrame/Lighting. There is **no free constant
  buffer**, so light data must be a StructuredBuffer. Proposed: cube array at t38, light data
  in a StructuredBuffer at t39 (no constant buffer), reusing `SampColorSampler`. t38/t39 are
  free in the build: no `register(t38)`/`register(t39)` in `package/` or `features/`, and no
  `PSSetShaderResources`/`CSSetShaderResources` slot 38/39 in `src/`.
- **G.** `LightLimitFix::SetLightPosition` computes `positionWS = lightWorldPos - eyePosition`,
  where `eyePosition` is `Util::GetEyePosition()` =
  `globals::game::shadowState->GetRuntimeData().posAdjust.getEye()` (the *adjusted* eye, not
  the raw camera position). To match the shader exactly, the DLL must subtract that same
  adjusted eye, not the raw camera position.
- **H.** `ISLCommon::RuntimeLightDataExt` is byte-identical between `387217a` and
  `working-phase4`; the only diff is the added enumerator `kLightBleedFix = 1 << 18` in
  `TES_LIGHT_FLAGS_EXT` (the record flag; the fork's runtime `LightFlags::LightBleedFix` is bit
  12). Field order/size is unchanged (`flags, cutoffOverride, lighFormId,
  diffuse, radius, pad1C, size, fade, unk138`), and neither version has a `static_assert` on
  its size.

---

## 2. Scope and contracts (design)

- A light is flagged when its `TESObjectLIGH` record flags have bit 18 (`1u << 18`) and none
  of negative (2), spot-shadow (10), hemi-shadow (11), omni-shadow (12). The person flagging
  guarantees the light never moves. Only refs whose base form type is `Static` occlude;
  everything else is ignored and behaves vanilla. Log base form type for every candidate and
  every skipped object.
- Record flags and CS runtime flags are different words. Record: 14 inverse-square, 15 linear,
  18 bleed fix (vanilla 2/10/11/12 are negative and the shadow types). Runtime
  (`LightLimitFix::LightFlags`): 8 initialised, 10 inverse-square, 11 linear, 12 LightBleedFix
  (the fork's bit), plus this design's runtime `1 << 30` + marker for runtime lights. The DLL
  must not rely on any CS runtime bit.
- Requires Community Shaders. Disable if the `CommunityShaders` module is not loaded after
  post-post-load (check the loaded module, not just the file), and log CS's version.

## 3. Identification

- ESP lights: in the **`CreatePointLight` function detour** (after the original returns), test
  `ligh->data.flags` for record bit 18 plus the exclusions; register the returned `NiLight`
  immediately; do not read the overlay for these.
- Runtime lights: in the `AddLight` hook (after the original returns), if the pointer is not
  registered, read the overlay. Flag only with runtime `kRuntimeBleedFixFlag = 1u << 30` **and**
  marker `kRuntimeBleedFixMarker = 0x4C424658` ("LBFX") in `pad1C`. Define both in one shared
  header the relight mod also uses. Never trust the flag without the marker. If not set yet,
  retry for 3 frames (only for lights confirmed present), then give up.
- Dedupe by light pointer.
- Every registration log line includes: light pointer, ref form ID, record/runtime flags used,
  milliseconds since the last `cellEnterTime`, and the current cell form ID.

Overlay (from CS): `uint32 flags; float cutoffOverride; FormID lighFormId; NiColor diffuse;
float radius; float pad1C; float size; float fade; uint32 unk138;` via
`reinterpret_cast` of `niLight->GetLightRuntimeData()`; `static_assert` its size.

## 4. Registry (plain data only)

Keyed by `NiLight` pointer, used only as a key, never dereferenced later. Per light: ref form
ID, built position, built radius, cube slot, dirty flag + timestamp, cell ID, and a
**first_seen** timestamp (steady_clock, or milliseconds since a fixed epoch). No `NiPointer`s,
no stored shape pointers; walls go into a local temporary list during the cube build and are
released. Hooks push `(event, pointer)` onto a lock-protected queue; the tick drains
in order (Stage 1 timer worker; Stage 2 render thread). The registry must tolerate AddLight
firing before CreatePointLight for ESP lights (see §5).

## 5. Hook list, installation and Detours chaining

All hooks install **once** at post-post-load, from a **single thread**, with
`clib_utilsQTR::write_prologue_hook` (`<clibqtrutils/hooks.h>`, see `detours.hpp`), which runs a
Detours transaction, attaches the prologue, and returns the trampoline. Store each trampoline
before anything can call the destination.

| Hook | Target | Mode | Action |
|---|---|---|---|
| `RemoveLight` core `(this, const NiPointer<BSLight>*, p3, p4, int -2)` | `0x1414A1250` (AE 106332) | prologue, **before** original | Read `*entry` as BSLight*, then NiLight* = BSLight* + 0x48 (null-check both). Erase the registry entry by that pointer, log pointer/registered/thread/registry size, push (remove, ptr), forward all five args unchanged. Erase before the original because it unlinks/releases. |
| `AddLight` `(this, NiLight*, const LIGHT_CREATE_PARAMS*)` | `0x1414A0940` (AE 106326) | after original returns | Runtime lights only: read overlay, require `1<<30` + marker in `pad1C`, dedupe by pointer, register; log ligh form ID/flags/runtime/thread/ms/cell. Ignore ESP lights (handled by CreatePointLight). |
| `CreatePointLight` `(LIGH*, REF*, root, bool, bool, bool)` | `0x14026EC50` (AE 17610) | detour the function, after original returns | Test `ligh->data.flags` bit 18 plus exclusions; log LIGH/ref form IDs, flags, bit 18, exclusion/why, thread, overlay initialised bit `1<<8`, ms/cell; register the returned NiLight when flagged and not excluded; never read the overlay for registration. Covers all 16 callers. |
| `Enable` `(TESObjectREFR*)` | `0x1402EC2B0` (AE 19800) | hook | Log ref form ID, base form type, Static or not, thread ID, registered lights within 1000 units; if Static, mark those dirty and queue a rebuild. |
| `Disable` `(TESObjectREFR*, bool)` | vtable slot `0x8A` of `0x1417AE180` → `0x1402ECDA0` | hook | Same log/dirty logic; the collector skips disabled refs. |

### Detour signatures (Ghidra-verified)

- RemoveLight core `0x1414A1250`: `std::uint64_t f(void* this, const NiPointer<BSLight>* entry, void* lockOwner, void* lockIndex, std::int32_t flags)`. Ghidra names the first four parameters and shows the fifth as the `-2` lock/flags argument; all five are declared and forwarded unchanged. `lockOwner`/`lockIndex` are the `p3`/`p4` values; `flags` is the `-2` argument.
- AddLight `0x1414A0940`: `BSLight* f(void* this, NiLight* light, const void* params)`.
- CreatePointLight `0x14026EC50`: `NiLight* f(TESObjectLIGH* ligh, TESObjectREFR* ref, void* root, bool b4, bool b5, bool b6)`.
- Enable `0x1402EC2B0`: `void f(TESObjectREFR* this)`.
- Disable `0x1402ECDA0`: `void f(TESObjectREFR* this, bool enable)`.

Two Detours hooks on one target (ours and CS's on `CreatePointLight`): Detours chains them.
The newest installed hook is outermost; its trampoline contains the previous instruction bytes,
which jump to the previous hook, so the chain runs newest → previous → original. Install order
decides the nesting: ours installed last → ours is outer (trampoline → CS hook → original);
CS installed last → CS is outer (calls ours → original). Either way the original executes once.
Our post-return code sees CS's overlay write **only if our hook is the outer one**: with ours
outer, our trampoline runs CS's thunk before returning, so the `1 << 8` runtime-initialised bit
is already set when our post-return code runs; with CS outer, our post-return runs before CS's
overlay write and sees the bit clear. This does not matter for ESP lights (they never read the
overlay), but Stage 1 logs the bit inside the `CreatePointLight` hook after the original returns
so the observed order is visible. Ghidra cannot show runtime detours: `0x14026EC50` is intact on
disk (1,851 B); the chaining is a Detours runtime property. If both are installed in one
transaction, order is transaction order; if CS installs later, CS wraps ours.

Rebuild order: `AddLight` is called by `CreatePointLight` at `0x14026F180`, so for ESP lights
the `AddLight` hook fires **before** our `CreatePointLight` post-hook. The registry must tolerate
that: `AddLight` ignores lights it cannot identify (no overlay flag+marker for ESP records),
then the `CreatePointLight` hook registers them. Dedupe by pointer makes the order harmless.

## 6. Removal

Hook `0x1414A1250`, the shared core from A — not only the two wrappers, which would miss
the three direct callers. The hook erases the registry entry and pushes the event before the
original. The core queues the entry into `[this+0x178]` and increments its refcount; it does
not unlink it from `+0x130`/`+0x148`. The callers release their temporary references, and the
engine's deferred queue processing performs the actual unlink. Clear the registry on
`kPreLoadGame` only; `OnLoadGame` keeps the ForceNow cell timer.

## 7. Cell-enter tracking (Stage 1) and build gating

No `TESCellFullyLoadedEvent`. Instead, a **`BGSActorCellEvent` sink**:

- Registered **once** when the player singleton exists (`kDataLoaded` is acceptable). The
  registration is guarded so a save load that re-fires the data-loaded path cannot register a
  second sink: keep a `std::atomic<bool> registered` (or equivalent) and skip registration when
  it is already set; log "sink registered" once and "sink already registered, skipping" on any
  later attempt.
- Handler pattern (from the relight mod): ignore events whose flags are `kLeave`; look the cell
  up from `event->cellID`; then store, atomically and only: `cellEnterTime = steady_clock::now()`,
  the cell form ID, and `IsInteriorCell()`. The handler **only stores those values and logs** —
  no building, no D3D, no registry mutation.
- "Cell loaded" is defined as `steady_clock::now() - cellEnterTime >= 1 second`, evaluated on
  the render thread. In Stage 1 nothing is built: when the threshold is crossed for the current
  cell, log `cell loaded after 1 s` with the cell ID (once per cell entry).
- Every `CreatePointLight` and `AddLight` log line also carries the milliseconds since the last
  `cellEnterTime` (or "no cell enter" if none) and the current cell form ID, so arrival delays
  after a cell enter are visible.
- Registry entries carry a **first_seen** timestamp. The tick logs any registered light
  still not marked built after **3 seconds** (timeout backstop). In Stage 1 nothing is built, so
  this only logs — expected once per registered light, not per frame.
- On `kPostLoadGame` and `kNewGame`, the manager also sets `cellEnterTime = now` (and the
  player's current cell ID/`IsInteriorCell()`) because the cell-enter event may not fire for
  those loads; it logs `load game: cell enter forced cell=... interior=...`. On `kPreLoadGame`,
  clear the registry and cell state. This is required by the save-load test: a fresh threshold
  must appear ~1 s after a load even if no cell-enter event fires.
- Stage 1 evaluates the 1 s and 3 s clocks on a 250 ms timer worker, not the render thread;
  there is no render-thread hook wired yet. Stage 2 replaces the worker with the render-thread
  tick when building the cube.

## 8. Building the cube (later stages)

- Building waits for the cell rule: a light is built only when its cell has satisfied
  `now - cellEnterTime >= 1 s` (or when the 3 s backstop applies, per the Stage 2 policy). The
  render thread evaluates the clock; the event handler never builds.
- Rebuild when live radius exceeds built radius.
- Dirty triggers: hooks on **`Enable` and `Disable` only**. If the ref's base form is `Static`,
  mark every registry light within 1000 game units dirty (against our registry, not the engine
  list). Rebuild after ~0.5 s without new marks. The collector skips refs that are disabled.
  Destruction is not handled (see Known gaps).
- Max 8 flagged lights in the cube array; nearest to camera get slots, with hysteresis.
- Stage 1 builds nothing; this section is the Stage 2 target and is listed so the gating rule
  is fixed before any build code is written.

## 9. Shader (Community Shaders required)

Baseline is `Lighting.hlsl` at `387217a`. One new file
`Shaders/LightBleedFix/LightBleedFix.hlsli` holds the cube texture array, the light-data
StructuredBuffer (flagged lights: position, radius, slot, bias, apply, show; no constant
buffer) and `GetVisibility()`, matching by position **and** radius. The edit is one
`#include` and one line in the point-light loop where
`lightShadow` is multiplied in, before `pointLightShadow` is computed:
`lightShadow *= LightBleedFix::GetVisibility(...)`. Use the existing `SampColorSampler`; the
no-new-sampler rule applies only to `s0`–`s15`, and reusing `SampColorSampler` satisfies it.
The cube TEXTURE may use any free `t` slot up to `t127`; propose `t38`. Light data goes in a
StructuredBuffer at `t39` (no constant buffer). Whether filtered cube sampling blurs depth at
wall edges must be answered explicitly when the file is written (point sampling vs bilinear).

Exact changed lines of the baseline must be listed. Keep the old fork's Show Visibility debug
view as an option in the same file if it needs no extra edits.

## 10. Settings UI

SKSE Menu Framework for the debug UI (Show Visibility, Apply Occlusion, Bias, cube preview),
INI for defaults. Whether the framework can draw a texture is to be confirmed from
`SKSEMenuFramework.h` (ImGui `ImGui::Image` path) before promising a cube preview.

## 11. Flags / known gaps

- `PointLightOcclusion` as copied keeps `NiPointer<BSTriShape>` and re-collects each pass —
  incompatible with "no stored shape pointers"; rewrite, don't copy verbatim.
- The fork sets runtime bit `12` (`LightLimitFix::LightFlags::LightBleedFix`), not `1 << 18`.
  Bit `18` is the record flag (`TES_LIGHT_FLAGS_EXT` / LIGH data). This design uses runtime
  `1 << 30` + marker for runtime lights; the shared header must be the single source of truth.
- `Lighting.hlsl` uses `t0`–`t15`, but the full build also uses `t17`–`t100`; see §1 F. The
  proposed cube array is `t38` and the light-data StructuredBuffer is `t39`, both free at the
  baseline; no new samplers in `s0`–`s15` (reuse `SampColorSampler`).
- The overlay size has no `static_assert` in either fork revision; the new header adds one.
- `CreatePointLight` has 16 call sites; detouring the function (not the two call sites) is what
  covers them.
- **Known gap: destruction is out of scope.** No `SetDestroyed` hook and no destroyed-state
  handling; the collector only skips refs that are disabled, and removal is covered by
  `0x1414A1250` when the engine removes a light.
- **Known gap: Stage 1 builds nothing.** Occlusion, the cube array and the shader edit are not
  exercised until Stage 2; Stage 1 validates cell tracking and arrival logs only.

## 12. File layout (new plugin)

```
Shaders/Lighting.hlsl.orig              baseline from 387217a (done)
Shaders/LightBleedFix/LightBleedFix.hlsli   cube array + CB + GetVisibility (not written)
include/clibqtrutils/hooks.h            Detours helper (written)
src/Manager.cpp                        registry, queue, cell state, Stage 1 tick (written)
src/Hooks.cpp                          RemoveLight/AddLight/CreatePointLight/Enable/Disable hooks (written)
src/Events.cpp                         BGSActorCellEvent sink (written)
src/plugin.cpp                         message wiring (updated)
docs/DESIGN.md                         this file
docs/STAGE1_TEST.md                    Stage 1 test procedures
```

## 13. Open questions

1. After the new `LightBleedFix.hlsli` is compiled into the point-light pass, are t38/t39 still
   free in the actual technique permutation? (The baseline audit says yes; re-verify in the build.)
2. Resolved: yes — `ImGuiMCP::Image` exists. `ImTextureID` is `void*` and the header does not
   establish the pointed-to type; the D3D11 backend contract (SRV) is inferred and logged once
   (see §14).
3. Should the shared flag constants live in the relight mod's header or a third header both
   include?

---

## 14. Stage 2 — Present-tick cube build (implemented, not built)

**Decision: hook Present, not the worker.** `Manager::InstallPresentHook()` runs at kDataLoaded,
reads `IDXGISwapChain::Present` from the swap chain vtable (index 8) and detours it with
`clib_utilsQTR::write_prologue_hook`. `Manager::FrameTick()` runs before the original Present.
The device, immediate context, and swap chain come from
`RE::BSGraphics::Renderer::GetSingleton()->data` (`forwarder`, `context`,
`renderWindows[0].swapChain`); no `Globals.h` / `Utils/D3D.h`.

**Thread.** The main-thread id is captured at kDataLoaded (SKSE messages are delivered on the main
thread). Each Present logs its tid for the first three calls and compares it to that captured id.
The first flagged `CreatePointLight` tid is logged once for comparison. `AddLight` is explicitly
not used for the check: it also runs on loader threads (e.g. 29072). On mismatch the plugin logs
an error, sets `g_failed`, skips scene work, and still calls the original Present.

**FrameTick.** Immediate return when `g_failed`, the feature is disabled, or the registry is empty
(only a dangling-selection cleanup when empty). No scene-graph work when the player, parent cell,
or player 3D is null (loading/teleport guard). It drains the queue (Remove frees the slot and
clears/releases previews for the selected light; Rebuild requests a rebuild), honors one
rebuild request, and builds at most one eligible light per tick. Eligibility:
`!built && (cell Loaded1s && cellID == current || now - firstSeen >= 3000)`, with a 1 s retry
delay after a failed attempt.

**Build.** `BuildLight` takes a `NiPointer<NiLight>` under the registry lock (so removal cannot
free it), snapshots the entry, and builds outside the lock. Collection skips disabled refs,
non-Static bases, non-TriShapes, outside-light-bounds geometries, missing renderer data, skinned
meshes, alpha-property meshes (which is what skips the alpha-tested lattice), and shapes with
> 0xFFFF indices. Geometry is copied to temporary GPU buffers with world positions relative to the
light and 16-bit indices, the 6 faces are rendered into the slot's 6 layers, and everything is
released. The old `ScopedState` guard (old `CubeDepthMap.cpp` ~80-135) wraps all D3D work.
Any HRESULT failure sets `g_failed` and stops building; the game is not crashed.

**Cube/slots.** One TextureCubeArray: 8 slots x 256 px per face, R32_TYPELESS, 48 D32_FLOAT
DSVs (8 x 6), R32_FLOAT TEXTURECUBEARRAY SRV. First free slot; freed on Remove (hook and queue);
all 8 in use logs and skips. No nearest selection (Stage 4). The old face matrices/orientation,
R32_TYPELESS/D32_FLOAT/R32_FLOAT choices, and `RebuildGeometry` logic are ported.

**Previews.** Six RGBA256 textures per selection, generated from the R32 cube layers by a small
preview PS using the old contrast remap. They are created lazily, rendered only while the UI is
open and a light is selected, and regenerated on selection/rebuild/contrast change. They are
released after the last drawing frame (one UI-stall frame) and on removal/pre-load. They are UI
resources, not scene state, so the "store nothing" rule is unaffected. The old geometry is not
retained, which is why previews sample the cube layers instead of re-drawing vertices.

**ImTextureID check.** `SKSEMenuFramework.h` only has `typedef void* ImTextureID` and an opaque
`LoadTexture` function pointer; no D3D11 types, no notes. Upstream usage passes `LoadTexture` to
`ImGui::Image`; the ImGui D3D11 backend contract is that `ImTextureID` holds an
`ID3D11ShaderResourceView*`. The header itself does not establish the type, so the plugin passes
the SRV (implicit conversion to `void*`) and logs the assumption once. This is reported as an
inference from the backend contract, not a framework-documented guarantee.

**Kept/removed.** The CreatePointLight stale-entry erase is kept (a create at a registered
pointer is a new light; unflagged means the old entry is stale). The AddLight erase stays removed.
Upsert still handles pointer reuse in CreatePointLight.

**Out of scope for Stage 2:** any edit to `Lighting.hlsl` or `LightBleedFix.hlsli`, t38/t39
texture binds, rebuild-on Enable/Disable, nearest-8 selection, and alpha-tested/lattice support.

**New/changed files.** `include/Features/PointLightOcclusion/CubeDepthMap.h`,
`src/Features/PointLightOcclusion/CubeDepthMap.cpp`,
`Shaders/LightBleedFix/CubeDepthMap.hlsl`, `LightBleedFix.ini`,
`docs/STAGE2_TEST.md`; `Manager.h/.cpp` (Entry fields, FrameTick, slots, Present hook, page,
settings), `Hooks.cpp` (slot release on remove, first flagged CreatePointLight tid),
`CMakeLists.txt` (shader/INI copy when the game/mods folders are set).
