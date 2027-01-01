# LSVita

A native PlayStation Vita port of **Grand Theft Auto: San Andreas**, built from
the open-source [sa_modern](https://github.com/Almamu/sa_modern) codebase
(GPL-3.0) with a dedicated Vita platform layer, a renderer adapted to the
console's GPU through [vitaGL](https://github.com/Rinnegatamante/vitaGL), and
performance work driven by on-device measurement.

> **This repository contains no game assets.** LSVita is an engine port: to
> run it you must supply the data files from your own legitimate copy of
> Grand Theft Auto: San Andreas for PC, version 1.0. No assets, executables
> or copyrighted game data are distributed here, and none should ever be
> committed.

| Item | Status |
|---|---|
| Platform | PlayStation Vita (homebrew, HENkaku/Ensō) |
| Architecture | ARM32 (softfp) |
| Package | VPK, Title ID `GTASAVITA` |
| Resolution | 960×544 native |
| Game data | User-supplied, PC 1.0, in `ux0:data/gtasa-pc/` |
| Performance target | Stable 30 FPS across most of the map |
| Current build | 00.96 (work in progress) |

## Status

Playable and actively developed. The game boots, menus, cutscenes, audio,
controls, saving and free-roam gameplay work on real hardware. Performance
is the current focus: the bottleneck is draw submission on the main thread,
and optimizations are landed one at a time, measured on the same benchmark
route, and reverted when they regress.

This is not a finished release. Expect rough edges, and please report issues
with a log (see [CONTRIBUTING.md](CONTRIBUTING.md)).

## Features

- Native ARM32 build of the full game code, no emulation
- Vita platform layer: display, controls (including touch for L2/R2 and
  L3/R3), filesystem, threading and timers
- GLES2 renderer (RWMBR) running on vitaGL over sceGxm, with a persistent
  shader cache
- OpenAL audio: radio, dialogue, sound effects and user tracks
  (`.ogg`/`.wav`/`.mp3` in the `User Tracks` folder)
- In-game movies via pl_mpeg
- PC-style and PS2-style menu options, GInput button prompts
- Built-in benchmark (Options → Debug) and a statistics overlay
  (FPS, frametime, draw time, memory, clocks) for performance work
- Data mods supported: textures, models, vehicles and handling files from
  the PC version. PC code mods (ASI/DLL/CLEO) do not run; see the FAQ below

## Requirements

- A PlayStation Vita with homebrew enabled (HENkaku/Ensō)
- `libshacccg.suprx` installed on the console, as required by vitaGL
  (it is Sony's shader compiler and is **not** distributed here)
- The data files from your own copy of GTA: San Andreas PC 1.0

## Installation

1. Install the LSVita VPK with VitaShell.
2. Copy your PC 1.0 game data to `ux0:data/gtasa-pc/`, keeping the original
   folder layout (`models/`, `data/`, `audio/`, `text/`, `anim/`,
   `movies/`, …). File name case does not matter.
3. Launch LSVita. Saves, settings and the shader cache live under
   `ux0:data/gtasa-pc/user/` and `ux0:data/gtasa-pc/cache/`.
4. If anything goes wrong, the full log is written to
   `ux0:data/gtasa-pc/log.txt`. Attach it to any bug report.

## Controls

| Vita | Action |
|---|---|
| Left stick / D-pad | Move / steer |
| Right stick | Camera |
| Cross | Accelerate / jump |
| Square | Brake / reverse |
| Circle | Shoot / punch |
| Triangle | Enter vehicle / action |
| L / R | Aim / fire, look left/right in vehicles |
| Rear touch (left/right) | L2 / R2 |
| Front touch corners | L3 / R3 |

## Building from source

You need a VitaSDK with the **2021 softfp toolchain** (GCC 10.3); the
modern hardfp toolchain is known to produce black rendering for this
project. With `$VITASDK` pointing at that SDK:

```sh
git clone --recurse-submodules <this-repository>
cd lsvita
cmake -S port/vita -B build/vita \
  -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake \
  -DVITASDK=$VITASDK -DCMAKE_BUILD_TYPE=Release
cmake --build build/vita -j3
# produces build/vita/gtasa_vita.elf, .self and .vpk
```

The Vita layer lives in `port/vita/`; it reuses the game and renderer from
the Linux port (`port/linux/`) with `PLATFORM_VITA` guards. See
[port/vita/README.md](port/vita/README.md) for the layout and flags, and
[CONTRIBUTING.md](CONTRIBUTING.md) before sending changes.

## Repository layout

| Path | Contents |
|---|---|
| `src/` | Game code (from sa_modern, with Vita guards) |
| `port/vita/` | The Vita platform layer written for this project |
| `port/linux/` | Linux port reused as the base for the Vita build |
| `port/windows/`, `port/macos/` | Upstream ports, kept from sa_modern |
| `thirdparty/` | Vendored libraries, each with its own license |
| `docs/` | Project documentation and development journal |
| `tools/` | Build and data helper scripts from upstream |

## FAQ

**Where do I get the game files?**
From your own copy of GTA: San Andreas for PC, version 1.0. They are not
included and will not be provided.

**Do PC mods work?**
Data mods do: textures, models, vehicles, handling and similar files.
Code mods (ASI, DLL, CLEO scripts) do not, because they are native Windows
x86 code. Features from such mods can only arrive by being reimplemented
in this codebase.

**Why does it need libshacccg?**
vitaGL compiles shaders at runtime using Sony's shader compiler module,
which every vitaGL homebrew requires on the console. It is not part of
this repository.

## License and credits

LSVita is free software under the **GNU General Public License v3.0**, the
same license as sa_modern. See [LICENSE](LICENSE).

This port stands on a lot of other people's work: sa_modern and the
gtasa-windows-matching decompilation, vitaGL and vitaShaRK by
Rinnegatamante, the VitaSDK, and the vendored libraries under
`thirdparty/`. Full attribution is in [CREDITS.md](CREDITS.md).

Grand Theft Auto: San Andreas is a trademark of Take-Two Interactive.
This is an unofficial, non-commercial fan project, not affiliated with or
endorsed by Rockstar Games or Take-Two Interactive.
