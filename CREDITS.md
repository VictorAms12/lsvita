# Credits and third-party licenses

LSVita is a PlayStation Vita port built on top of existing open-source work.
This file lists that work and the license each part is under. The project as
a whole is distributed under the GNU General Public License v3.0 (see
[LICENSE](LICENSE)); the components below keep their own licenses.

## Base codebase

- **[sa_modern](https://github.com/Almamu/sa_modern)** by Almamu and
  contributors — the modernized, decompiled Grand Theft Auto: San Andreas
  PC 1.0 codebase this port is built from, including the Linux port and the
  RWMBR GLES2 renderer reused by the Vita build. GPL-3.0. This repository
  is a fork of sa_modern at commit `31319d3` (2026-12-18) with the Vita
  platform layer and Vita-specific changes added. The upstream README is
  preserved at [docs/README-sa_modern-upstream.md](docs/README-sa_modern-upstream.md).
- **[gtasa-windows-matching](https://github.com/Almamu/gtasa-windows-matching)**
  — the byte-matching decompilation upstream of sa_modern. GPL-3.0.
- **SilentPatch SA** by Silent (Adrian Zdanowicz) — fixes for PC-version
  bugs, translated into plain source and credited at each fix site, as in
  upstream. MIT (`thirdparty/silentpatch/LICENSE`).

## PlayStation Vita platform

- **[vitaGL](https://github.com/Rinnegatamante/vitaGL)** by Rinnegatamante —
  the OpenGL implementation over sceGxm that the renderer runs on. Linked
  from the VitaSDK; not vendored in this repository.
- **[vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK)** by
  Rinnegatamante — runtime GLSL-to-Cg shader translation used with the
  persistent shader cache. Linked from the VitaSDK; not vendored here.
- **[VitaSDK](https://vitasdk.org/)** and its contributors — toolchain,
  headers, stubs and port libraries (OpenAL Soft, libmpg123, mathneon,
  pthread). Each library keeps its own license; none are vendored here.
- **pl_mpeg** by Dominic Szablewski (phoboslab) — single-header MPEG-1
  decoder used for in-game movies (`port/vita/pl_mpeg.h`). MIT.

`libshacccg.suprx`, Sony's shader compiler module required by vitaGL at
runtime, is **not** part of this project and is never distributed with it.
Users install it on their own console through the usual homebrew channels.

## Vendored libraries (`thirdparty/`)

Vendored byte-for-byte from their upstream releases, as in sa_modern, each
with its license file and a `VENDOR.md` recording origin and checksums.
See [docs/third-party.md](docs/third-party.md) for the full inventory.

| Library | License |
|---|---|
| zlib 1.1.3 | zlib license |
| libpng 1.0.12 | libpng license |
| IJG libjpeg 6b | IJG license |
| libogg 1.3.6 | BSD-3-Clause |
| libvorbis 1.3.7 | BSD-3-Clause |
| GLAD | MIT |
| Khronos EGL/GLES2/KHR headers | MIT / Apache-2.0 |
| Vulkan headers 1.4.357 | Apache-2.0 OR MIT |

## Submodules

Declared in `.gitmodules`, fetched from their own repositories, each under
its own license:

- `scm/compiler` — [sa_script_compiler](https://github.com/Almamu/sa_script_compiler)
- `scm/sources` — [sa_scm_sources](https://github.com/Almamu/sa_scm_sources)
- `datafiles/sources` — [sa_data_files](https://github.com/Almamu/sa_data_files)
- `thirdparty/gtasamf` — [gtasa-multiplatform-modding](https://github.com/Almamu/gtasa-multiplatform-modding)

## Trademarks

Grand Theft Auto: San Andreas, Rockstar Games and Take-Two Interactive are
trademarks of their respective owners. LSVita is an unofficial,
non-commercial fan project. It contains no game assets: all game data is
supplied by the user from their own legitimate copy of the PC 1.0 release.
