# Light Bleed Fix — Design

## Scope

Runtime occlusion for flagged point lights. Each built light owns a cube face set in a
`TextureCubeArray`; the lighting shader uses those cubes to test whether a pixel is occluded.

## Occluder table

- 8 entries, 32 bytes each, uploaded as a `StructuredBuffer` at `t39` and bound once per frame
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
each lit pixel on a flagged light costs 8 cube samples.

## Lifecycle

- Slots are owned by the cube build; `ReleaseSlot` clears the slot and marks the bind dirty.
  Max lights is capped at 8 and the table size is fixed.
- `frameId` advances in the Present hook, so the first SetupGeometry of the next frame sees
  a new id. The registry mutex protects reading entries and light pointers; the D3D upload
  is the single CPU write to the GPU buffer for a refresh.
