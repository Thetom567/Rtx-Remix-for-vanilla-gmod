# Vanilla Water for Garry's Mod

Simulated water for Garry's Mod on **any map, without RTX Remix**. Water type, waves, and the
waves and splashes that players, NPCs, objects and bullets make in it, all rendered by a
native module and a Lua addon.

This is a port of *RTX Water* by Xenthio and SheepyLord, with the RTX Remix backend replaced
by CPU-built water meshes drawn through Direct3D 9.

## Download

The Vanilla Water addon is on the [Steam Workshop](https://steamcommunity.com/sharedfiles/filedetails/?id=3846829971). This repository holds the **native module**
it needs:

**[⬇ Download the module (garrysmod.zip)](https://github.com/Thetom567/Rtx-Remix-for-vanilla-gmod/releases/download/water/garrysmod.zip)**
from the [Module v1.0.0 release](https://github.com/Thetom567/Rtx-Remix-for-vanilla-gmod/releases/tag/water).
It contains `gmcl_vwater_win64.dll`. See [Installation](#installation).

## Features

- Water types and wave presets, with an "Auto" mode that follows each map's own water
- Real wave simulation: splashes spread into rings, moving objects leave wakes
- Waves from players, NPCs, props and bullet impacts, plus explosions with foam and splashes
- Shoreline foam, depth-based colour (clear shallows, dark deep water) and refraction
- Optional world reflections, with a cheap map-and-sky mode
- Under-water view effects: sky, wavering view and sun shafts
- Gerstner waves: a wave style where the water surface itself rises and falls, with floating objects riding it
- Floating objects pushed by the waves (host only)
- Quality presets from Minimal to Ultra

## Requirements

- Windows
- Garry's Mod on the **x86-64 branch** (the module is `gmcl_vwater_win64.dll`)
- The default **DirectX 9** renderer. The water does not draw with `-shaderapi shaderapidx11` or
  `shaderapidx12` in the launch options, and the addon says so on screen

## Installation

1. Subscribe to the [Vanilla Water addon on the Steam Workshop](https://steamcommunity.com/sharedfiles/filedetails/?id=3846829971).
2. Download `garrysmod.zip` from the [release](https://github.com/Thetom567/Rtx-Remix-for-vanilla-gmod/releases/tag/water)
   and extract it into your Garry's Mod folder, merging it with the existing `garrysmod` folder.
   You should end up with `garrysmod/lua/bin/gmcl_vwater_win64.dll`.
3. Start the game and load a map. The addon starts about a second after the map has loaded.

Updating: download the module again when a new release is out, and replace the DLL. The addon
refuses to run with a module older than it needs.

## Settings

Open the spawn menu and go to **Utilities > Vanilla Water**. The panel covers the quality
preset, water type, wave strength, speed, direction and size, refraction, shoreline foam,
reflections, under-water effects and what is allowed to make waves.

Performance options limit how much water is simulated and drawn: `vwater_max_tiles` caps the
simulated tiles, `vwater_draw_radius` limits how far from the camera water interaction is drawn,
and `vwater_no_budget` lifts the drawing limit. `vwater_show_stats 1` shows on screen where the
water's time goes.

The settings are console variables starting with `vwater_` (for example `vwater_enable`,
`vwater_type` and `vwater_waves`), so they can also be set from the console or a config file.
The console command `vwater_status` reports performance.

If the game freezes while the water starts, set `vwater_trace 1` and start a map again. Each
start-up step is then written to `garrysmod/data/vwater_trace.txt`, and the last line shows where it
stopped.

## Repository layout

| Path | Contents |
| --- | --- |
| `garrysmod/addons/vwater/` | The Lua addon, as published on the Workshop: client rendering and settings (`cl_*.lua`), server-side bullets, explosions and floating (`sv_*.lua`) |
| `garrysmod/lua/bin/` | The prebuilt module, `gmcl_vwater_win64.dll` |
| `vwater_source/` | C++ source of the module: wave simulation, water meshes and the Direct3D 9 renderer |
| `vwater_source/test/` | Test harnesses for the module, run under Wine |
| `vwater_source/include/GarrysMod/` | Garry's Mod Lua interface headers |

## Building and testing the module

`vwater_source/test/run.sh <build folder>` builds the module and its tests with
[zig](https://ziglang.org/) (`python3 -m ziglang`) as a Windows x86-64 cross-compile, then runs
the tests under Wine. It needs `python3` with the `ziglang` package, `wine64` and `xvfb`.

## Credits and license

Based on *RTX Water* by Xenthio and SheepyLord.

Licensed under the **GNU General Public License, version 2** (see [LICENSE](LICENSE)). The
Garry's Mod Lua interface headers in `vwater_source/include/GarrysMod/` carry their own
license, in `vwater_source/include/GarrysMod/LICENSE`.
