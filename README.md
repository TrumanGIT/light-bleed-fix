# Light Bleed Fix

SKSE plugin for The Elder Scrolls V: Skyrim Special Edition, Anniversary
Edition, and VR.

The goal is to fix light bleed by occluding flagged lights behind static objects.

## Requirements

- Windows x64, MSVC, CMake 3.21+, C++23
- Skyrim SE/AE/VR with Community Shaders
- CommonLibSSE-NG and vcpkg
- A build environment that can run the preset below (MSVC developer prompt or VS)

## Build

Set these environment variables:

- `COMMONLIB_SSE_FOLDER`: path to your CommonLibSSE-NG clone
- `VCPKG_ROOT`: path to your vcpkg clone
- `SKYRIM_FOLDER` and `SKYRIM_MODS_FOLDER` (optional): game and mods folders, used for output

Then:

```sh
cmake --preset release
cmake --build build/release --config Release
```

`debug`, `relwithdebuginfo`, and `debug` presets are also defined in `CMakePresets.json`.
The plugin DLL is output to the Steam `mods` folder by default; see `CMakeLists.txt`.

Before building, update these if you change the plugin identity:

- `AUTHOR_NAME` and `PRODUCT_NAME` in `CMakeLists.txt`
- `name` and `version-string` in `vcpkg.json` (currently still `modname`)

## Layout

- `src/` and `include/`: light registry, hooks, cell-enter tracking, the Stage 2
  `CubeDepthMap` (TextureCubeArray cube, collection, previews), and the Present hook
- `Shaders/Lighting.hlsl.orig`: unmodified copy of the Community Shaders `Lighting.hlsl` baseline
- `Shaders/Lighting.hlsl`: patched CS shader; gates `LightBleedFix::GetVisibility` behind light flag bit 16
- `Shaders/LightBleedFix/LightBleedFix.hlsli`: cube SRV declarations and `GetVisibility`
- `Shaders/LightBleedFix/CubeDepthMap.hlsl`: cube depth + preview shaders, compiled at runtime
- `docs/DESIGN.md`: design notes, address mapping, and contracts
- `docs/STAGE1_TEST.md`: Stage 1 test plan (logging only)
- `docs/STAGE2_TEST.md`: Stage 2 test plan (cube build on Present, previews, threads)

## Options

- `BindEveryDraw=1` binds t32/t33 on every SetupGeometry instead of once per frame (default 0).
- `DebugCounters=1` logs SetupGeometry/bind counts once per second (default 0).

`kLbfFirstSlot` (32) is the first shader resource slot used by the fix; the cube
array and occluder buffer bind at `t32`/`t33`. Those slots are free in Community
Shaders 1.8.4 and Open Shaders, and the HLSL must match the constant.

Built on the QTR SKSE template.
