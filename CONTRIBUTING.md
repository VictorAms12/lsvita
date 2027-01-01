# Contributing to LSVita

Thanks for helping with the PlayStation Vita port of GTA: San Andreas.
This repository is a fork of [sa_modern](https://github.com/Almamu/sa_modern)
(GPL-3.0); the Vita-specific work lives in `port/vita/` and behind
`PLATFORM_VITA` guards in shared files. The upstream contributing guide is
preserved at
[docs/CONTRIBUTING-sa_modern-upstream.md](docs/CONTRIBUTING-sa_modern-upstream.md)
and its source rules apply to game code here.

## Ground rules

- **No game assets, ever.** Do not commit or attach game data, executables,
  textures, audio, saves or any other copyrighted material from the game,
  and do not link to downloads of it. The port runs on data from each
  user's own legitimate PC 1.0 copy. Pull requests containing assets will
  be closed.
- **No Sony binaries.** `libshacccg.suprx` and other proprietary modules
  are never distributed here.
- **Sources.** Follow upstream sa_modern's source rules for game code: only
  the Android decompilation and its IDA database for code, SilentPatch SA
  for fixes (credited at the fix site). Do not copy from other GTA
  decompilations, reimplementations or mods.
- **One change at a time.** Especially for performance work: one
  identifiable change per pull request, measured before and after on the
  same route, and reverted if it regresses.
- **No silent visual cuts.** Pop-in, reduced draw distance, missing
  effects and similar trade-offs must be named explicitly in the pull
  request, with the measured gain. Invisible optimizations come first.
- **Keep shared code building.** Changes in shared files go behind
  `PLATFORM_VITA` (or the relevant platform define) so the other ports
  keep working, and game behavior stays faithful to the PC version unless
  the change is a documented fix.

## Building

You need a VitaSDK with the **2021 softfp toolchain** (GCC 10.3). The
modern hardfp toolchain is known to render black with this project.

```sh
git clone --recurse-submodules <this-repository>
cd lsvita
cmake -S port/vita -B build/vita \
  -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake \
  -DVITASDK=$VITASDK -DCMAKE_BUILD_TYPE=Release
cmake --build build/vita -j3
```

This produces `build/vita/gtasa_vita.elf`, `.self` and `.vpk`
(Title ID `GTASAVITA`). Install the VPK with VitaShell and put your own
PC 1.0 game data in `ux0:data/gtasa-pc/` to run it. Details of the Vita
layer and its build flags are in [port/vita/README.md](port/vita/README.md).

## Testing

- Test on **real hardware** whenever possible. An emulator (Vita3K) is
  fine for checking crashes and rendering, but its performance does not
  represent the console; never report FPS numbers from an emulator as
  hardware results.
- For performance changes, run the built-in benchmark
  (Options → Debug → Benchmark) on the previous build and on yours, and
  include both logs. The benchmark covers 15 fixed scenes; report the
  full scene-by-scene comparison, including scenes that got worse.
- For visual changes, include before/after screenshots or a short video.
  If nothing visible changes, say so explicitly in the pull request.
- Keep a known-good build to roll back to, and say in the pull request
  which build you compared against.

## Reporting bugs

Open an issue with:

1. What you did, step by step, and what happened instead of what you
   expected.
2. The LSVita build number (shown in the app information as `00.NN`).
3. Your console model, firmware and whether you use overclock plugins.
4. **The log**: `ux0:data/gtasa-pc/log.txt`, attached in full. If the
   problem happens at a specific moment, use
   Options → Debug → "Mark moment in log" right after it, then attach the
   log. Make sure logging is enabled in the Debug menu first; with logs
   off, no log is written.
5. A photo or screenshot if the problem is visual.

Please do not attach game files, saves containing personal data, or links
to game downloads.

## Pull requests

- Describe what changed, why, and how you tested it (hardware or
  emulator, benchmark logs, screenshots).
- Performance claims need numbers: FPS and frame time on the benchmark
  route, before and after, not just draw counts or milliseconds.
- Credit third-party code you use, with its license, in the code and in
  [CREDITS.md](CREDITS.md) if it is a new dependency.
- By contributing, you agree that your contribution is licensed under the
  GNU General Public License v3.0, the license of this project.
