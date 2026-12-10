# Stage 1 test plan — cell tracking, light arrival, enable/disable, removal

Scope: Stage 1 validates plumbing and logging only. **Nothing is built, no occlusion is applied,
and no D3D/shader work happens.** The test light between walls is a marker for later stages, not
something Stage 1 should visually change. Expected result is log lines, not a visual change.

## Setup

- Plugin `lightbleedfixtestcell.esp` active; run `coc dlc2rrholdingcell` from the main menu.
- Test light: flags `0x10001` (bit 0 plus bit 16), sitting between 3 solid walls and 1 wall with holes
  (`ApoParWall01`, +X side).
- Capture the SKSE log; keep plugin logging at verbose enough to see registration, cell-enter,
  threshold, backstop, enable/disable, and removal lines.
- Runtime/CS: the plugin logs `runtime version=...` and does not require 1.6.1170; it installs
  hooks if CommunityShaders.dll is loaded and warns when it is not 1.8.4.0. If
  CommunityShaders.dll is absent, expect an error and no hook installation.
- Baseline log lines to expect:
  - one sink registration line (and a skip line if the data-loaded path fires again);
  - cell-enter lines: cell form ID, `IsInteriorCell()`, timestamp/ms;
  - `cell loaded after 1 s` lines with the cell ID, interior flag, and ms since enter;
  - `CreatePointLight` lines: LIGH form ID, ref form ID, record flags, bleedFix bit, exclusion and
    why, thread ID, overlay initialised bit, `arrival=...` (number, or `no cell enter`), and
    cell form ID;
  - `AddLight` lines: light pointer, `ref=00000000` (AddLight runs inside CreatePointLight
    before the ref is attached to the returned light), LIGH form ID, overlay flags, runtime
    flag, thread ID, `arrival=...`, and cell ID. A runtime light with a zero world translate
    also logs `AddLight runtime zero position ptr=...`.
  - `registered light not built after 3 s` lines: pointer, ref, cell, firstSeen/age, once per
    registered light;
  - `RemoveLight` lines: pointer, registered or not, thread ID, registry size after the erase;
  - `Enable`/`Disable` lines only for Static refs with `lightsWithin1000 > 0`: ref form ID,
    thread ID, and the number of registered lights within 1000 units. Non-Static refs and
    Static refs with zero nearby lights log nothing.
  - `cross-check registered-not-in-scene ptr=...` and
    `cross-check scene-not-registered ptr=...` lines when the INI cross-check is enabled;
  - queue add/remove/rebuild trace lines.
- The 3-second backstop is expected once per registered light in Stage 1 (nothing is built), and
  it stops if the light is removed.

## 1. Interior → interior

1. Start in an interior. Wait > 1 s. Expect `cell loaded after 1 s` for that cell ID, once.
2. Move to a different interior (journal/`coc` or walk). Expect a new cell-enter line with the
   new cell ID and interior flag, then a second `cell loaded after 1 s` ~1 s later.
3. Create/observe lights during the move: their log lines should show small ms-since-cell-enter
   (< 1000) and the new cell ID while the new timer is running; after the threshold, ms > 1000.
4. Pass: each cell enter produces exactly one threshold log ~1 s later; ms values match arrival
   time relative to that enter; no duplicate sink registration.

## 2. Leave and quickly re-enter the same interior

1. Exit the interior to the world (or another cell), then re-enter the same interior quickly
   (well under 1 s after exit).
2. Expect a new cell-enter line for the **same** cell form ID, a fresh `cellEnterTime`, and a
   second `cell loaded after 1 s` ~1 s after re-entry — not the old threshold firing again.
3. Lights arriving right after re-entry should log ms since the new enter (small) and the same
   cell ID; the timer must have reset, not accumulated.
4. Pass: re-entry resets the timer and logs a second threshold; no duplicate sink registration;
   no stale "cell loaded" for the previous timer.

## 3. Load a save inside the cell

1. While inside the interior, save, then load the save.
2. Expect: no duplicate sink registration (the guard must skip re-registration); a cell-enter
   line for the current cell (or the game's equivalent re-entry), a fresh `cellEnterTime`, and
   one `cell loaded after 1 s` ~1 s after load. The manager also forces `cellEnterTime = now` on
   `kPostLoadGame`/`kNewGame` and logs `load game: cell enter forced cell=... interior=...`,
   so a fresh threshold must appear even if the cell-enter event does not fire.
3. Lights arriving after the load should log ms since the post-load enter; the registry is
   cleared on `kPreLoadGame` and not on `kPostLoadGame`, so lights for the loaded cell are
   re-created/re-registered as the cell loads.
4. Pass: exactly one sink registration for the session (plus explicit skip lines), one threshold
   log per post-load cell enter, and no per-frame spam from the 3 s backstop.

## 4. Enable/Disable the test wall

### Console

1. Select the test wall ref in the console, run `disable`, wait, then `enable`.
2. Expected for each: an `Enable`/`Disable` line with ref form ID, base form type (`Static`),
   `static=true`, thread ID, `lightsWithin1000` (the test light if registered and within 1000),
   and a `queue rebuild marked` line when the ref is Static and at least one nearby light is
   marked dirty.
3. Pass: both calls log with the same ref form ID; the count includes the test light when it is
   registered and within 1000; a non-Static ref, or a Static ref with zero nearby lights,
   logs nothing and no rebuild trace.

### Papyrus

1. Call `Disable`, `DisableNoWait`, `Enable`, and `EnableNoWait` on the test wall ref, in that
   order (or any order that exercises both paths).
2. Expected: each call logs the same fields — ref form ID, base form type, Static or not, thread
   ID, and registered lights within 1000. `DisableNoWait`/`EnableNoWait` may log with a
   different thread if the game calls them asynchronously, but the fields must be present.
3. The log prefix is the action name: `Disable`, `DisableNoWait`, `Enable`, or
   `EnableNoWait`. A valid line looks like
   `Disable ref=<wall> baseType=Static static=true thread=<tid> lightsWithin1000=1` followed,
   when the tick drains it, by `queue rebuild marked` for that ref. All four calls should show
   `baseType=Static static=true` and a count of at least the test light when it is registered
   and within 1000; `DisableNoWait`/`EnableNoWait` may use another thread.
4. Pass: all four log; the collector skips disabled refs (Stage 1 does not build, so there is no
   visual change); a non-Static ref, or a Static ref with zero nearby lights, logs nothing and
   does not mark dirty.

## 5. Fast travel out of the cell and back

1. Fast travel out of the interior to a world cell, wait, then fast travel back.
2. Expect: a cell-enter line for the destination, a fresh `cellEnterTime`, and a second
   `cell loaded after 1 s` ~1 s later. Lights arriving after re-entry log small ms and the new
   cell ID. If fast travel does not produce a `BGSActorCellEvent` enter, the load/teleport path
   still resets via the cell event; if the cell-enter line is missing, check whether the sink
   was skipped as "already registered" — that guard must not suppress a legitimate new entry.
3. Pass: new threshold, new cell ID, no duplicate sink registration.

## 6. Removal

1. Remove/destroy a registered flagged light (or let the cell clear it). Every removal logs
   `RemoveLight` with pointer, registered or not, thread ID, and registry size after the erase.
2. A removal of an unregistered light is expected for unflagged lights; it must not erase
   anything, must log `registered=false`, and must not crash.
3. A removal of a registered light must erase it and log the registry size after the erase; the
   3-second backstop must stop for that light (no further backstop line).
4. Pass: a registered removal reduces the registry size by 1 and the backstop does not repeat;
   an unregistered removal is logged and leaves the size unchanged.
5. Note: the RemoveLight log is the registry erase plus the deferred queue push. The core
   `0x1414A1250` appends the entry to `[this+0x178]`; it does not remove it from
   `+0x130`/`+0x148`. The actual unlink is deferred to the engine's queue processing, so the
   light may remain in the scene lists briefly after the log. The backstop stops when the
   registry entry is erased.

## 7. CreatePointLight line contents

For each flagged test-light creation, the line must include:

- LIGH form ID (the `TESObjectLIGH` record);
- ref form ID (the `TESObjectREFR`);
- record flags in hex;
- bleedFix bit true/false;
- excluded true/false and the exclusion/why string (`negative`, `spotShadow`, `hemiShadow`,
  `omniShadow`, or `ok`/`bleedFix clear`);
- thread ID;
- overlay initialised bit (`1 << 8`) true/false — order-dependent: true if our hook is the outer
  Detours hook, false if CS's hook is outer;
- ms since the last cell-enter and the current cell ID.

Unflagged or excluded lights must still log with `why="bleedFix clear"` or
`why="exclusions=..."` and must not register. The flagged test light should log
`bleedFix=true`, `excluded=false`, register once, and grow the registry by 1; the backstop logs it
once after 3 s.

Pass: the flagged test light appears once, registers once, and the line contains every field
above. If the overlay bit is false, note that CS's hook was outer; this does not affect ESP
registration.

## Scene cross-check (INI, off by default)

The plugin reads `[LightBleedFix] DebugSceneCrossCheck` (default `0`) from
`<plugin>.ini` next to the DLL (for example `LightBleedFix.ini`). Set it to `1` to enable:

```ini
[LightBleedFix]
DebugSceneCrossCheck=1
```

When enabled, the Stage 1 worker checks once per second. It reads the scene's runtime light
list through `BSShadowSceneNode::GetRuntimeData()` (`activeLights` and `unk148`, both
`BSTArray<NiPointer<BSLight>>`), resolves each BSLight's NiLight at `BSLight+0x48`, and compares
those pointers with the registry. Only flagged scene lights
(runtime flag/marker, or LIGH record bleedFix bit without the exclusion bits) are reported as
`scene-not-registered`; unflagged scene lights are ignored. It logs:

- `cross-check registered-not-in-scene ptr=...` for registered lights absent from both lists;
- `cross-check scene-not-registered ptr=...` for flagged scene lights absent from the registry;

It logs `cross-check scene node unavailable` if the scene node is null. These are Stage 1
logging only; the check does not modify the registry or the scene. Off by default, so normal
runs should show no cross-check lines.

## Backstop expectation

In Stage 1 every registered light is "not built" forever, so the 3-second backstop should log
once per registered light (with the light pointer and cell ID). That is the backstop working,
not a failure. Confirm it is per-light and not repeated every frame, and that it stops if the
light is removed.

## Notes

- Disable hook target: AE ID 19801 / `0x1402EC7E0` (`TESObjectREFR::Disable()`, no bool); SE ID 19374 / `0x1402986B0`. `0x1402ECDA0` is `ResetInventory(bool)` and is intentionally not hooked.
- If a cell-enter line is missing for a load or a move, check whether the sink was skipped as
  "already registered" — the guard must not suppress a legitimate new cell entry, only duplicate
  registration.
- Stage 1 uses a 250 ms timer worker for the 1 s/3 s clocks, not the render thread; Stage 2
  swaps it for the render-thread tick. The `AddLight` line logs `ref=00000000` because AddLight
  runs inside CreatePointLight before the ref is attached to the returned light; the
  `CreatePointLight` line carries the real ref. The overlay bit is order-dependent; record which
  value you see.
- Record the actual ms values from each test; they are the baseline for Stage 2 build gating
  (1 s rule, 3 s backstop).