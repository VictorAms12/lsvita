# GTA San Andreas (sa_modern) no PS Vita — port nativo

Fork de trabalho do [Almamu/sa_modern](https://github.com/Almamu/sa_modern)
(commit `31319d3`, 2026-12-18) para o PS Vita, reaproveitando o andar do
jogo do port Linux (`port/linux/`: osw, win32, cdstream, dinput, settings,
renderer RWMBR GLES2) e escrevendo o andar interno do Vita nesta pasta.
O clone original fica intacto ao lado (`../sa_modern`); as mudanças em
arquivos compartilhados são guards `#if defined(PLATFORM_VITA)` pontuais.

Meta: menu + entrar no jogo, mirando 30 FPS estáveis com gráficos bons.
Sem arquivos do jogo no VPK: os dados são do usuário (cópia PC 1.0 dele).

## Layout

| Arquivo | Papel |
|---|---|
| `CMakeLists.txt` | build próprio (seleção/flags espelham `port/linux/CMakeLists.txt`, arch ARM32 softfp), incluindo `../linux/platform-units.cmake` |
| `include/gtasa_vita_compat.h` | force-include: compat do Linux + `<cstdlib>` antes do macro `rand` + declarações POSIX que faltam |
| `window_vita.cpp` | janela fixa 960×544, vitaGL (MSAA 2×, triple buffering), present direto sem blit, tela inicial/fatal |
| `pads_vita.cpp` | sceCtrl + touch (traseiro = L2/R2, cantos frontais = L3/R3), layout PS2 do `pads_sdl2.cpp` |
| `paths_vita.cpp` | tudo em `ux0:data/gtasa-pc` (+ `user/`, `cache/`), checagem dos dados |
| `vita_posix.cpp` | clock/sleep/cwd virtual/fsync/fnmatch/pread que o newlib não tem; log em `ux0:data/gtasa-pc/log.txt` |
| `glad_vita.cpp` | tabela `gtasa_gl` via `vglGetProcAddress`, só flags ES 2.0; tradução GLSL→Cg; cache persistente de GXP em `cache/shaders-gxp-v2/` (miss compila via vitaShaRK — tamanho da fonte Cg no argumento IN/OUT — e guarda, hit validado por hash/GXP entra por `glShaderBinary`; recusa do vitaShaRK desliga o cache de compilação na sessão, reseta o SceShaccCg e cai para a compilação do vitaGL; `cache/shaders.off` desliga); log dos primeiros shaders |
| `stubs_vita.cpp` | watchdog/crash/diagnostics/Discord como no-ops (o log é o relatório) |

Defines: `PLATFORM_LINUX` (o switch que `src/` enxerga) + `PLATFORM_VITA`
+ `NOASM` + `RQ_SINGLE_BACKEND` (um backend, sem prefixo de símbolos).
Flags: `-march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp
-mthumb -ffp-contract=off -fno-short-enums -fno-strict-aliasing
-fsigned-char`; jogo `gnu++98` sem exceções/RTTI, renderer `gnu++11`.
Áudio `audio_null`, filmes e user tracks null, Vorbis embutido
(`thirdparty/libogg` + `libvorbis`). StreamingMemoryMB default 80 (máx. 128).

Toolchain: o SDK 2021 softfp (GCC 10.3) já usado no port Android — o
toolchain moderno hardfp desenhava preto neste console. Heap newlib
192 MB (bring-up; subir depois do boot provado), stack da main 4 MB.

## Build

```sh
cmake -S port/vita -B build/vita \
  -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake \
  -DVITASDK=$VITASDK -DCMAKE_BUILD_TYPE=Release
cmake --build build/vita -j3
# build/vita/gtasa_vita.elf, .self, .vpk (GTASAVITA)
```

`-DGTASA_VITA_OPT=-O2` para o build de performance (default `-O1`).

## No console

1. Instalar o VPK (precisa de `libshacccg.suprx`, como todo vitaGL).
2. Copiar os dados do PC 1.0 para `ux0:data/gtasa-pc/` como estão
   (`models/`, `data/`, `audio/`, `text/`, `anim/`, `movies/`…).
   Maiúsculas/minúsculas não importam (ResolvePath casa sem case).
3. Abrir: tela azul-escura = começou; vermelha = faltam dados;
   roxa = renderer não subiu. Tudo fica em `ux0:data/gtasa-pc/log.txt`
   (stdout/stderr inteiros, com timestamps) — é o arquivo para mandar
   de volta em qualquer falha. Saves e `sa.ini` vão para `user/`.

## Conhecido / próximos passos

- **Shaders (o item grande)**: o builder do RWMBR gera GLSL ES 1.00 e o
  compilador do vitaGL (SceShaccCg) espera Cg. Nesta etapa a fonte vai
  sem tradução, os primeiros shaders e os erros de compilação vão para o
  log. Tradução GLSL→Cg (attribute/varying/gl_FragColor/texture2D,
  entry points com semântica) é a etapa seguinte se o menu não desenhar.
- **Áudio**: null por enquanto. O OpenAL do SDK é velho demais para o
  device do port Linux (`AL_SOFT_callback_buffer`); device novo com
  buffers enfileirados ou `sceAudioOut` depois do menu.
- **Contexto GL entre threads**: a fila de renderização desenha na thread
  dela; a tela inicial desenha na main. Se o vitaGL/GXM não tolerar a
  troca, aparece no primeiro frame do renderer — correção seria criar o
  contexto na thread da fila ou rodar a fila inline.
- Gamma/FXAA/MSAA do menu: sem `glBlitFramebuffer` (ES3) não há passe de
  swap; gamma não aplica, FXAA fica desligado, MSAA é o do vitaGL.
- Sem teclado/mouse: menus pelo pad (layout PS2); cheats digitados não.
- Memória: heap 192 MB + pools do vitaGL; streaming 80 MB. Medir no
  aparelho antes de subir qualquer um dos três.
