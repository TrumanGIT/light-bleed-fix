# Light Bleed Fix — Design

## Scope

Runtime occlusion for flagged point lights. Each built light owns a cube face set in a
`TextureCubeArray`; the lighting shader uses those cubes to test whether a pixel is occluded.

## Min occluder radius

`MinOccluderRadius` is a float in world units (INI `[LightBleedFix]`, default 300, clamped 0-1000; 0 disables). Changing it marks every built entry dirty so all cubes rebuild. `CubeDepthMap::Collect` skips a reference before the touches test when its root `worldBound.radius` is below the threshold, using the reference root bound rather than individual shape bounds. Skipped references increment `skippedSmall` in `CollectResult` (logged as `small=N` in the `cube built` line's `skipped(...)` list). With `DebugCounters=1`, up to 20 small skips per collect are logged as `skipped small ref=%08X radius=%.1f`.

Cube storage is 6 faces per light at `CubeSize=256` in R32_FLOAT: about 18.9 MB at 12 lights and 25.2 MB at 16 lights.

## Occluder table

- 8 entries, 32 bytes each, uploaded as a `StructuredBuffer` at `t33` and bound once per frame
  by `CubeDepthMap`.
- Entry layout: `PositionWS` (world light position), `Radius` (cube build radius), `Slot`
  (cube index), `Enabled` (0 = unused), and padding.
- Only Built registry entries are written. `PositionWS` is the `NiLight`'s current
  `world.translate`, read under the registry mutex with a null check; `Radius` is
  `builtRadius`; `Slot` is `cubeSlot`. Every slot not filled by a Built entry is zeroed
  (`Enabled = 0`).
- The refresh runs on the first `BSLightingShader_SetupGeometry` call of a frame when
  `frameId` differs from `lastRefreshFrameId`. It fills the whole table and uploads it once.
  It does not run in `PlayerCharacter_Update`; that hook remains collect-only.
- The refresh is render-thread work and does not write NiLight memory. The only bit-16 writer
  is `CreatePointLight`, which sets/clears bit 16 in the runtime light overlay;
  `IsRuntimeFlagged` also requires the `LBFX` marker and is unchanged.

## Shader slots

`CubeDepthMap::BindLightingResources` binds the cube array and occluder buffer at
`t32`/`t33` via `kLbfFirstSlot` (32). Those slots are free in Community Shaders
1.8.4 and Open Shaders, and the HLSL declarations must match the constant.

## Shader

- `LightBleedFix.hlsli` uses `MatchDistSq = 0.0625` (0.25 world units). `GetVisibility`
  scans all 8 entries, tracks the nearest entry within that tolerance, and returns `1.0`
  when no entry matches. It then samples that entry's cube face.
- `Lighting.hlsl` still calls `GetVisibility` only when `light.lightFlags & (1u << 16)`.

## Hook

The refresh reuses the existing `BSLightingShader_SetupGeometry` vtable slot 0x6 hook; no
new address mapping or relocation ID was introduced.

## Counters

`DebugCounters` logs SetupGeometry calls, binds, frame ids, bind dirty state, and occluder
table refreshes once per second. Softness 0 uses the single-tap path; with Softness > 0
each lit pixel on a flagged light costs 8 cube samples. `DebugView` (0 normal, 1
unmatched=0, 2 matched=0, 3 radius test) is written to `Pad.y` of every occluder and read
by `GetVisibility`; with `DebugCounters=1` it also logs a per-light status line once per
second (ptr, ref, slot, flags, bit 16, overlay/built radius, position), and the `cube built`
line includes `enclosing=N` (other built lights whose radius contains the light).

## Lifecycle

- Slots are owned by the cube build; `ReleaseSlot` clears the slot and marks the bind dirty.
  Max lights is capped at 8 and the table size is fixed.
- `frameId` advances in the Present hook, so the first SetupGeometry of the next frame sees
  a new id. The registry mutex protects reading entries and light pointers; the D3D upload
  is the single CPU write to the GPU buffer for a refresh.
