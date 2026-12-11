# Stage 2 test plan — cube build on the Present tick

Scope: Stage 2 builds the occlusion cube for flagged lights on the render thread and shows a
preview page. The per-light shader gate and t32/t33 per-frame binds are implemented separately;
this stage still does not rebuild on Enable/Disable, nearest-8 selection, or alpha-tested
(lattice) shapes. The cube is the occlusion source used by `LightBleedFix::GetVisibility`.

The agent did not build or run anything. Build and run on Windows as usual.

## Setup

- Plugin `lightbleedfixtestcell.esp` active; run `coc dlc2rrholdingcell` from the main menu.
- Test light: flags `0x10001` (bit 0 plus bit 16), between 3 solid walls and 1 holey wall (`ApoParWall01`, +X side).
- `LightBleedFix.ini` next to the DLL (the build copies it there when `SKYRIM_MODS_FOLDER` is set):

  ```ini
  [LightBleedFix]
  Enabled=1
  DebugSceneCrossCheck=1
  CubeSize=256
  MaxLights=12
  Contrast=1.0
  ```

- Shader: `Shaders/LightBleedFix/CubeDepthMap.hlsl` must be installed at
  `Data/Shaders/LightBleedFix/CubeDepthMap.hlsl` (the build copies it when `SKYRIM_FOLDER` is set).
  It is compiled at runtime with `D3DCompile`; compile errors are logged with the compiler blob.
- Capture the SKSE log. Keep logging at the default level; the cube logs one line per build.

## Expected log lines (first run)

On load / post-post-load:

- `[LBF] settings enabled=... contrast=... maxLights=... cubeSize=...`
- `[LBF] Present hook installed vtableIndex=8 original=... thread=<tid>`
- `[LBF] main thread id=<tid>`
- `[LBF] Light Bleed Fix page registered path=/Light Bleed Fix` (when the framework is loaded)

On the first frames after installation:

- `[LBF] Present call=1 thread=<tid>` (and 2, 3). All three must equal the main thread id.
  If a Present tid differs, the plugin logs
  `[LBF] Present thread <tid> != main thread <tid>; disabling scene work`, sets its failure flag,
  and stops building. The game keeps running.

When the cube resources are created (first build, or the first Present after install):

- `[LBF] cube resources ready size=256 maxLights=8 layers=48`
- Any `shader compile failed` line is a fail: the cube never builds and the previews stay empty.

When the first flagged light is created:

- `first flagged CreatePointLight thread=<tid> ligh=<ligh> ref=<ref>`
  (logged once; this is for comparison only and is not used for the thread check).

Per build (about 1 s after the cell enters, or 3 s after first creation if the cell event is late):

```
cube built ptr=<light> ref=<refFormID> slot=<0..7> pos=(x,y,z) radius=<r> shapesCollected=<n>
skipped(notTri=a outside=b noRenderer=c skinned=d alpha=e tooManyIndices=f noRawData=g) halfPrec=h
tris=<t> collectMs=<ms> renderMs=<ms> gameTid=<tid> renderTid=<tid> ms=<ms>
```

- `collectMs` is the game-thread collection (scene traversal + geometry copy, submitted with
  `SKSE::GetTaskInterface()->AddTask`); `renderMs` is the render-thread GPU build (temporary
  buffers + 6 face renders). `ms` is their sum.
- `gameTid` is the thread that collected; `renderTid` is the Present thread that built the cube.
  The existing `CreatePointLight` hook logs its own `thread=` per creation, so compare the two
  if you need to confirm they differ.
- A registration that replaces an existing entry bumps the entry generation and drops any
  pending job for the old generation (`pending dropped ptr=... reason=generation`), so a job
  started for the first registration cannot publish into the second.

- `slot` is the first free slot at build time. A build that finds all 8 slots used logs
  `[LBF] cube slots exhausted (8/8), skipping ptr=... ref=...` once per light; later attempts
  retry silently.
- `noRawData` counts collected shapes dropped in the second pass (no VF_VERTEX, null raw
  vertex/index data, or zero counts); it is not a skip of the light.
- `halfPrec` counts shapes whose vertex desc lacks `VF_FULLPREC` (positions decoded as half
  floats); it is not a skip.
- `skipped` counts are per build and use the requested reasons plus `tooManyIndices` for the
  16-bit index guard and `noRawData` for second-pass drops. There is no name-based exclusion, so
  `ApoParWall01:7` is skipped only if it has an alpha property (it is alpha tested), not because
  of its name.
- `ms` covers collection, temporary geometry copy, and the 6 face renders.

Previews (only while the page is open and a light is selected):

- The page creates the six RGBA textures lazily and renders them from the R32 cube layers on
  selection change, rebuild, or contrast change. No log is expected per frame; the images appear.

On removal / reload:

- `RemoveLight` no longer touches D3D; it pushes a Remove event to the render queue, and
  FrameTick releases the slot there. If the removed light was selected, the selection is
  cleared and the previews are released after the frame that last drew them (deferred two
  frames).

## 1. Load the test cell

1. From the main menu, `coc dlc2rrholdingcell`.
2. Wait about 1 s after the cell-enter threshold (or 3 s after the light's first creation if the
   cell event did not produce a 1 s mark).
3. Expect exactly one `cube built` line for the test light (or the first eligible light), with a
   valid slot 0-7, radius > 0, shapes/tris > 0, and a small ms.
4. Pass: the cube is built once per light; a light already built is not rebuilt every frame.
   The 3 s backstop in the Stage 1 worker must stop logging `registered light not built after 3 s`
   once the entry is `built`.

## 2. Thread check

1. Note the main thread id from `[LBF] main thread id=...` and the first three Present tids.
2. Pass: all Present tids equal the main thread id. If they do not, the plugin logs the error,
   stops scene work, and the cube is not built. Report the observed ids; do not “fix” it by
   comparing against AddLight (AddLight can run on loader threads such as 29072).

## 3. Preview page

1. Open the SKSE Menu Framework menu and find the **Light Bleed Fix** page.
2. Pass: the page shows a master toggle, a table of registered lights with FormID, Ref, radius,
   built yes/no, slot, shapes, tris, build ms, and a Rebuild button per row; a Contrast slider;
   a Save INI button; and six face images for the selected light.
3. Select the test light. Pass: six previews appear. They should show the three solid walls plus
   the frame of the holey wall. The lattice opening should be empty (the alpha-tested lattice is
   skipped by the collector). This is expected, not a failure.
4. Move the Contrast slider. Pass: the six images change without a rebuild (FrameTick re-renders
   them from the cube layers).
5. Press Rebuild on the test light. Pass: the entry returns to built=no briefly and then rebuilds
   on the same slot with a fresh ms and the same shapes/tris (geometry is static).
6. Toggle the master switch off and on. Pass: when off, FrameTick returns before any build; when
   on, builds resume. The toggle writes `Enabled` to the INI.

## 4. Rebuild / removal / slots

1. With 8+ flagged lights present, fill all slots and add another; pass: the new light logs
   `cube slots exhausted` and is not built, and no crash.
2. Remove the selected light (or leave the cell). Pass: its slot is free (a later light can take
   it), the selection clears, and the previews are released after the last drawing frame.
3. Load a save / pre-load: the registry is cleared, previews are released, and the cell state
   resets; builds restart after the cell threshold or 3 s.

## 5. Failure behavior

1. If any D3D call fails or FrameTick throws, the plugin logs it, sets its failure flag, and stops
   building. The Present hook still calls the original Present, so the game must not crash.
2. Pass: a failure is logged once with the failing call, and the game keeps running. (Do not
   force this in normal play; note it if the log shows it.)

## Disable/Enable (carried from Stage 1)

Stage 2 does not rebuild on Enable/Disable; that is Stage 4. These commands exercise the
Stage 1 logging path only.

1. In the console, click a solid wall static near the test light (not the lattice).
2. Run `disable`, wait a frame, then `enable`.
3. Expected, in order:

```
Disable ref=<wall> baseType=Static static=true thread=<tid> lightsWithin1000=1
queue rebuild marked
Enable ref=<wall> baseType=Static static=true thread=<tid> lightsWithin1000=1 resetInventory=false
queue rebuild marked
```

   The required fields are the action, ref form ID, `static=true`, `lightsWithin1000=1`, and
   for Enable `resetInventory=false`; each must be followed by `queue rebuild marked`.
4. Pass: both lines log with the same ref and count 1, each followed by `queue rebuild marked`.
   No `cube built` line for these commands is expected in Stage 2.

## ImTextureID note

`SKSEMenuFramework.h` defines `ImTextureID` as `void*` and exposes `LoadTexture` as an opaque
function pointer; it contains no D3D11 types or notes. Upstream usage shows `LoadTexture` passed
to `ImGui::Image`, and the ImGui D3D11 backend contract is that `ImTextureID` holds an
`ID3D11ShaderResourceView*`. The plugin passes the preview SRV directly to `ImGuiMCP::Image`
(implicitly converted to `void*`) and logs the assumption once. The framework header itself does
not establish the pointed-to type; this is inferred from the D3D11 ImGui backend contract, not
from a framework comment.

## Not verified by the agent

- No build and no in-game run were performed. The plugin is Windows/MSVC; this container is Linux.
- The hook detours the DXGI Present implementation (vtable[8] of the game's swap chain).
  Confirm that `Present call` lines appear and match the main thread.
- The exact shape/vertex layout of `ApoParWall01:7` and the test cell's light are only known from
  the test setup; the collector rules are implemented per the Stage 2 spec.