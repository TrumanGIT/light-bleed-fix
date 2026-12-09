# Light Bleed Fix

Experimental SKSE plugin for The Elder Scrolls V: Skyrim Special Edition, Anniversary
Edition, and VR.

The goal is to fix light bleed by occluding flagged lights behind geometry. Stage 1 only
tracks lights and cell entries; occlusion, the light cube, and the shader edit are not
active yet. The plugin logs what it finds and changes nothing on screen.

Status: early development, not validated in game.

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

- `src/` and `include/`: Stage 1 implementation — light registry, hooks, and cell-enter
  tracking
- `Shaders/Lighting.hlsl.orig`: unmodified copy of the Community Shaders `Lighting.hlsl`
  baseline; no shader edits are committed yet
- `docs/DESIGN.md`: design notes, address mapping, and contracts
- `docs/STAGE1_TEST.md`: Stage 1 test plan (logging only)

Built on the QTR SKSE template.