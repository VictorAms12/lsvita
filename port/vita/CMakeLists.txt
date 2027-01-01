# The Vita port's build: the Linux port's game, RenderWare and RWMBR GLES2
# renderer (port/linux/) on the Vita layer in this folder (window/pads/paths
# on vitaGL+sceCtrl, vita_posix, glad on vglGetProcAddress), audio on OpenAL, movies on pl_mpeg (movie_vita.cpp),
# user-tracks null, Vorbis embedded. It mirrors port/linux/CMakeLists.txt's
# source selection and flags, with the arch swapped for ARM32 softfp; the
# Linux file itself can't be configured for the Vita (GTASA_PORT_ARCH,
# pkg-config SDL2/OpenAL/FFmpeg, gtasamf, tests are coupled in).
#
#   cmake -S port/vita -B build/vita \
#     -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake \
#     -DVITASDK=$VITASDK -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/vita -j3        (gtasa_vita.elf, .self, .vpk)
#
# $VITASDK is the 2021 softfp SDK (GCC 10.3): the modern hardfp toolchain
# made the Android loader's builds draw black on this console, and the
# 2021 softfp one is proven there. -fno-short-enums everywhere of ours:
# the Vita ABI's short enums break the game's save-layout static_asserts
# (build-vita-probe/REPORT.md item 1); no enum crosses into SDK libraries.
cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  message(FATAL_ERROR "Give the Vita toolchain: -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake -DVITASDK=$VITASDK")
endif()
project(gtasa-vita C CXX)

get_filename_component(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)
set(LINUX_DIR ${ROOT}/port/linux)
set(RENDERER_DIR ${LINUX_DIR}/renderer)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(${LINUX_DIR}/platform-units.cmake)
# audio: the PC device units on dsound_openal.cpp over the SDK's OpenAL
# Soft 1.19.1 (queued buffers on Vita: 1.19.1 has no
# AL_SOFT_callback_buffer), or the null device with
# -DGTASA_VITA_AUDIO=null (the known-good silent build, one flag away).
# User Tracks: usertracks_vita.cpp scans User Tracks/ for
# .ogg/.wav/.mp3 and uses the Vorbis/Wave decoders already linked
# for the radio plus libmpg123 from the SDK (comfort pack 2,
# Victor, 2026-12-26; the loader port already proves it here).
set(GTASA_VITA_AUDIO "openal" CACHE STRING "The audio device: openal or null")
set_property(CACHE GTASA_VITA_AUDIO PROPERTY STRINGS openal null)
if(GTASA_VITA_AUDIO STREQUAL "openal")
  list(REMOVE_ITEM GTASA_PLATFORM_UNITS ${GTASA_AUDIO_DEVICE_UNITS})
  set(VITA_AUDIO_SOURCES ${LINUX_DIR}/audio/dsound_openal.cpp)
else()
  set(VITA_AUDIO_SOURCES ${LINUX_DIR}/stubs/audio_null.cpp)
endif()

file(GLOB_RECURSE GAME_SOURCES RELATIVE ${ROOT} CONFIGURE_DEPENDS ${ROOT}/src/Game/*.cpp ${ROOT}/src/Game/*.c)
file(GLOB_RECURSE RW_SOURCES RELATIVE ${ROOT} CONFIGURE_DEPENDS ${ROOT}/src/RenderWare/*.c)
foreach(list GAME_SOURCES RW_SOURCES)
  set(kept)
  foreach(source ${${list}})
    list(FIND GTASA_PLATFORM_UNITS ${source} index)
    if(index EQUAL -1)
      list(APPEND kept ${ROOT}/${source})
    endif()
  endforeach()
  set(${list} ${kept})
endforeach()

# ---- flags (port/linux/CMakeLists.txt's, arch swapped) ----
set(GTASA_VITA_OPT "-O2" CACHE STRING "Optimisation for the game/renderer (-O0, -O1, -O2)")
# CapUnlocker test variant (separate build, off by default so the
# section 62 build is unchanged): thread affinity main=CPU0,
# render queue=CPU1, background=CPU2+CPU3 when the CapUnlocker
# kernel plugin has unlocked the system core, CPU2 alone without it.
option(GTASA_VITA_CAP_UNLOCKER "Pin threads, background on CPU3 when CapUnlocker is active" OFF)
# 20 FPS test variant (separate build, off by default so section 63 is
# unchanged): gameplay's frame limit is forced to 20 regardless of sa.ini.
option(GTASA_VITA_CAP20 "Force gameplay frame limit to 20 FPS" OFF)
# Benchmark variant (separate build dir, e.g. build/vita-bench, off by
# default so the section 81 build is unchanged): an automatic,
# pre-defined route (benchmark_vita.cpp) armed from the menu's
# Benchmark item (Victor's request, 2026-12-26; main menu in the PC
# style, Game page in the PS2 style, behind a confirmation) or when
# ux0:data/gtasa-pc/benchmark.txt exists at boot; the file is consumed
# (renamed to benchmark.done.txt) before gameplay, so it runs once per
# activation and never repeats after a crash/abort. Without arming,
# gameplay is identical to section 81. Same build number / APP_VER
# 00.81: this is a variant of 81, not section 82.
option(GTASA_VITA_BENCHMARK "Automatic benchmark route variant (menu item / benchmark.txt flag file)" ON)
# sceGxm branch (separate build dir, e.g. build/vita-gxm, off by default
# so the playable vitaGL build is unchanged; Victor, 2026-12-26): the
# render queue backend is rq/gxm + gxm_shader.cpp (GLSL->Cg->GXP through
# vitaShaRK) instead of rq/es2 + glue/rwmbr_gl.cpp on vitaGL, the window
# layer presents through the backend (GxmWindowInit/GxmWindowSwap), and
# the VPK is a separate bubble (GTASAGXM1, "LSVita sceGxm") installed
# side by side with GTASAVITA. Data/saves stay in ux0:data/gtasa-pc/.
# Partial branch: screenshot/readback is a declared failure for now.
option(GTASA_VITA_SCEGXM "sceGxm backend variant (rq/gxm, separate bubble GTASAGXM1)" OFF)
add_library(gtasa_port_flags INTERFACE)
target_compile_definitions(gtasa_port_flags INTERFACE PLATFORM_LINUX PLATFORM_VITA NOASM
  $<$<BOOL:${GTASA_VITA_CAP_UNLOCKER}>:GTASA_VITA_CAP_UNLOCKER>
  $<$<BOOL:${GTASA_VITA_BENCHMARK}>:GTASA_VITA_BENCHMARK>
  $<$<BOOL:${GTASA_VITA_SCEGXM}>:GTASA_VITA_SCEGXM>)
target_compile_options(gtasa_port_flags INTERFACE
  -march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp -mthumb
  -ffp-contract=off -fno-short-enums -fno-strict-aliasing -fsigned-char
  ${GTASA_VITA_OPT} -g0
  "SHELL:-isystem ${LINUX_DIR}/include"
  "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/include/gtasa_vita_compat.h"
  $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++98 -fno-exceptions -fno-rtti -Wno-narrowing>
  $<$<COMPILE_LANGUAGE:C>:-std=gnu99>
  -Wformat -Wno-format-security -w)
target_include_directories(gtasa_port_flags INTERFACE ${ROOT}/src)
target_include_directories(gtasa_port_flags SYSTEM INTERFACE ${ROOT}/src/RenderWare/include)
target_link_options(gtasa_port_flags INTERFACE
  -march=armv7-a -mfpu=neon -mfloat-abi=softfp -fno-short-enums)

function(gtasa_quote_folders)
  foreach(source ${ARGN})
    get_filename_component(folder ${source} DIRECTORY)
    set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS "-iquote${folder}")
  endforeach()
endfunction()
gtasa_quote_folders(${GAME_SOURCES} ${RW_SOURCES})

set(GAME_CXX_OPTIONS -funsigned-char -include ${ROOT}/src/Game/precompiled.h)
foreach(source ${GAME_SOURCES})
  if(source MATCHES "\\.cpp$")
    set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS ${GAME_CXX_OPTIONS})
  else()
    set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS -funsigned-char)
  endif()
endforeach()

add_library(gtasa_game OBJECT ${GAME_SOURCES})
target_link_libraries(gtasa_game PRIVATE gtasa_port_flags)
add_library(gtasa_renderware OBJECT ${RW_SOURCES})
target_link_libraries(gtasa_renderware PRIVATE gtasa_port_flags)

# ---- third-party: jpeg/zlib/png as the Linux build makes them, plus the
# embedded libogg/libvorbis (the SDK has neither; AEVorbisDecoder.cpp needs
# vorbisfile for the radio streams) ----
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(THIRDPARTY_OUT ${CMAKE_CURRENT_BINARY_DIR}/thirdparty)
execute_process(COMMAND ${Python3_EXECUTABLE} ${LINUX_DIR}/tools/thirdparty.py ${THIRDPARTY_OUT}
                RESULT_VARIABLE thirdparty_result)
if(NOT thirdparty_result EQUAL 0)
  message(FATAL_ERROR "tools/thirdparty.py failed (${thirdparty_result})")
endif()
file(GLOB JPEG_SOURCES ${THIRDPARTY_OUT}/jpeg-6b/j*.c)
list(FILTER JPEG_SOURCES EXCLUDE REGEX "/(jmemansi|jmemdos|jmemmac|jmemname)\\.c$")
file(GLOB ZLIB_SOURCES ${THIRDPARTY_OUT}/zlib-1.1.3/*.c)
file(GLOB PNG_SOURCES ${THIRDPARTY_OUT}/libpng-1.0.12/png*.c)
set_source_files_properties(${JPEG_SOURCES} PROPERTIES LANGUAGE CXX COMPILE_OPTIONS "-funsigned-char")
add_library(gtasa_thirdparty OBJECT ${JPEG_SOURCES} ${ZLIB_SOURCES} ${PNG_SOURCES})
target_link_libraries(gtasa_thirdparty PRIVATE gtasa_port_flags)
target_include_directories(gtasa_thirdparty PRIVATE ${THIRDPARTY_OUT}/zlib-1.1.3)
target_compile_definitions(gtasa_thirdparty PRIVATE PNG_USER_MEM_SUPPORTED PNG_NO_STDIO
                           PNG_NO_PROGRESSIVE_READ PNG_NO_WRITE_tIME)
target_compile_definitions(gtasa_game PRIVATE GTASA_PORT_IJG_JPEGLIB)
target_include_directories(gtasa_game BEFORE PRIVATE ${THIRDPARTY_OUT}/jpeg-6b)
target_include_directories(gtasa_game PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${ROOT}/thirdparty/libvorbis-1.3.7/include ${ROOT}/thirdparty/libogg-1.3.6/include)

file(GLOB OGG_SOURCES ${ROOT}/thirdparty/libogg-1.3.6/src/*.c)
file(GLOB VORBIS_SOURCES ${ROOT}/thirdparty/libvorbis-1.3.7/lib/*.c)
add_library(gtasa_vorbis OBJECT ${OGG_SOURCES} ${VORBIS_SOURCES})
target_link_libraries(gtasa_vorbis PRIVATE gtasa_port_flags)
target_include_directories(gtasa_vorbis PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${ROOT}/thirdparty/libogg-1.3.6/include ${ROOT}/thirdparty/libvorbis-1.3.7/include
  ${ROOT}/thirdparty/libvorbis-1.3.7/lib)

# ---- the renderer: RWMBR GLES2, RQ_SINGLE_BACKEND (the macOS form: one
# backend, no symbol prefix, no objcopy). With GTASA_VITA_SCEGXM the one
# backend is rq/gxm + gxm_shader.cpp instead of rq/es2 + glue/rwmbr_gl.cpp;
# everything else (driver, gl2toes2, pipes, the rest of glue, and
# RQES2ShaderBuilder.cpp, which only builds the GLSL source strings the
# emulator hands the backend) is the same set in both variants ----
set(RQ_DIR ${RENDERER_DIR}/RWMBR/SDK/rq)
if(GTASA_VITA_SCEGXM)
  # CONFIGURE_DEPENDS: rq/gxm is still landing, new backend units are
  # picked up by the next build without a manual re-configure
  file(GLOB RQ_BACKEND_SOURCES CONFIGURE_DEPENDS ${RQ_DIR}/gxm/*.cpp)
  list(APPEND RQ_BACKEND_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/gxm_shader.cpp)
  set(RQ_BACKEND_NAME scegxm)
  set(RQ_BACKEND_TARGET gtasa_rq_scegxm)
  set(RQ_BACKEND_DESCRIPTION "sceGxm (rq/gxm)")
else()
  file(GLOB RQ_BACKEND_SOURCES ${RQ_DIR}/es2/*.cpp)
  list(REMOVE_ITEM RQ_BACKEND_SOURCES ${RQ_DIR}/es2/RQES2ShaderBuilder.cpp)
  list(APPEND RQ_BACKEND_SOURCES ${RENDERER_DIR}/glue/rwmbr_gl.cpp)
  set(RQ_BACKEND_NAME gles2)
  set(RQ_BACKEND_TARGET gtasa_rq_gles2)
  set(RQ_BACKEND_DESCRIPTION "GL ES 2 (rq/es2, vitaGL)")
endif()
file(GLOB RENDERER_SOURCES ${RENDERER_DIR}/RWMBR/SDK/driver/mbr/*.cpp ${RQ_DIR}/*.cpp
     ${RQ_DIR}/es2/RQES2ShaderBuilder.cpp ${RENDERER_DIR}/RWMBR/SDK/gl2toes2/*.cpp
     ${RENDERER_DIR}/RWMBR/SDK/world/pipe/p2/mbr/*.cpp ${RENDERER_DIR}/RWMBR/SDK/src/pipe/p2/mbr/*.cpp
     ${RENDERER_DIR}/RWMBR/SDK/plugin/skin2/mbr/*.cpp ${RENDERER_DIR}/RWMBR/SDK/plugin/matfx/mbr/*.cpp
     ${RENDERER_DIR}/glue/*.cpp)
list(REMOVE_ITEM RENDERER_SOURCES ${RQ_DIR}/RQBackendTable.cpp ${RQ_DIR}/RQBackend.cpp ${RQ_BACKEND_SOURCES})
if(GTASA_VITA_SCEGXM)
  # glue/rwmbr_gl.cpp is the es2 backend's glue: in the default build it
  # leaves RENDERER_SOURCES through RQ_BACKEND_SOURCES above, here it
  # must leave explicitly (the gxm backend carries its own glue)
  list(REMOVE_ITEM RENDERER_SOURCES ${RENDERER_DIR}/glue/rwmbr_gl.cpp)
endif()

# rq_backends.h: the one backend (rq/RQBackend.h)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/rq)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/rq/rq_backends.h.new
     "// written by port/vita/CMakeLists.txt: the render queue backends linked in (rq/RQBackend.h)\n#define GTASA_RQ_BACKENDS RQ_BACKEND(\"${RQ_BACKEND_NAME}\", )\n")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/rq/rq_backends.h.new ${CMAKE_CURRENT_BINARY_DIR}/rq/rq_backends.h COPYONLY)

if(GTASA_VITA_SCEGXM)
  # no glad code at all: gtasa_glad is only the include path, for the GL
  # types/constants the common renderer units declare against
  # (DXTTextureSwizzler.cpp's <glad/loader.h>); its one GL-calling
  # function is compiled out by GTASA_PORT_NO_GL below, the same guard
  # the Metal build uses (port/linux/CMakeLists.txt)
  add_library(gtasa_glad INTERFACE)
  target_include_directories(gtasa_glad INTERFACE ${ROOT}/thirdparty/glad/include)
else()
  add_library(gtasa_glad STATIC ${ROOT}/thirdparty/glad/src/gl.c glad_vita.cpp)
  target_include_directories(gtasa_glad PUBLIC ${ROOT}/thirdparty/glad/include)
  target_link_libraries(gtasa_glad PRIVATE gtasa_port_flags)
  target_compile_options(gtasa_glad PRIVATE -std=gnu++11)
endif()

add_library(gtasa_rq_dispatch OBJECT ${RQ_DIR}/RQBackend.cpp)
target_link_libraries(gtasa_rq_dispatch PRIVATE gtasa_port_flags)
target_include_directories(gtasa_rq_dispatch PRIVATE ${RENDERER_DIR} ${CMAKE_CURRENT_BINARY_DIR}/rq)
target_compile_definitions(gtasa_rq_dispatch PRIVATE RQ_SINGLE_BACKEND)
set_source_files_properties(${RQ_DIR}/RQBackend.cpp ${RQ_DIR}/RQBackendTable.cpp ${RQ_BACKEND_SOURCES}
                            PROPERTIES COMPILE_OPTIONS "-std=gnu++11;-w")

add_library(${RQ_BACKEND_TARGET} OBJECT ${RQ_BACKEND_SOURCES} ${RQ_DIR}/RQBackendTable.cpp)
target_link_libraries(${RQ_BACKEND_TARGET} PRIVATE gtasa_port_flags gtasa_glad)
target_include_directories(${RQ_BACKEND_TARGET} PRIVATE ${RENDERER_DIR} ${ROOT}/src/Game ${ROOT}/src/RenderWare)
if(GTASA_VITA_SCEGXM)
  # gxm_shader.h (include/) and vita_posix.h (this folder) for the backend
  target_include_directories(${RQ_BACKEND_TARGET} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
endif()
target_compile_definitions(${RQ_BACKEND_TARGET} PRIVATE "RQ_BACKEND_DESCRIPTION=\"${RQ_BACKEND_DESCRIPTION}\""
                           RQ_BACKEND_VULKAN_WINDOW=0)

add_library(gtasa_renderer OBJECT ${RENDERER_SOURCES})
target_link_libraries(gtasa_renderer PRIVATE gtasa_port_flags gtasa_glad)
if(GTASA_VITA_SCEGXM)
  target_compile_definitions(gtasa_renderer PRIVATE GTASA_PORT_NO_GL)
endif()
target_include_directories(gtasa_renderer PRIVATE ${RENDERER_DIR} ${ROOT}/src/Game ${ROOT}/src/RenderWare)
set_source_files_properties(${RENDERER_SOURCES} PROPERTIES COMPILE_OPTIONS "-std=gnu++11;-w")
set_property(SOURCE ${RENDERER_DIR}/RWMBR/SDK/gl2toes2/ImplShaderCache.cpp APPEND PROPERTY COMPILE_OPTIONS
             ${GAME_CXX_OPTIONS})

# ---- the platform: the Linux units that carry over, the null stubs, and
# this folder's Vita layer ----
set(PLATFORM_GAME_SOURCES
  ${LINUX_DIR}/platform/osw_linux.cpp ${LINUX_DIR}/platform/cdstream_linux.cpp
  ${LINUX_DIR}/platform/aliases.cpp ${LINUX_DIR}/stubs/render_null.cpp
  ${RENDERER_DIR}/pipes/CustomBuildingDNPipeline.cpp
  ${RENDERER_DIR}/pipes/CustomBuildingPipeline.cpp
  ${RENDERER_DIR}/pipes/CustomCarEnvMapPipeline.cpp
  window_vita.cpp pads_vita.cpp paths_vita.cpp comfort_vita.cpp
  usertracks_vita.cpp)
if(GTASA_VITA_BENCHMARK)
  # the benchmark controller reads game state (player, camera, weather),
  # so it is a game unit like osw_linux.cpp, not a plain platform unit
  list(APPEND PLATFORM_GAME_SOURCES benchmark_vita.cpp)
endif()
set(PLATFORM_SOURCES
  ${VITA_AUDIO_SOURCES}
  ${LINUX_DIR}/platform/win32.cpp ${LINUX_DIR}/platform/crt.c
  ${LINUX_DIR}/platform/settings.cpp ${LINUX_DIR}/platform/dinput_port.cpp
  ${LINUX_DIR}/platform/dinput_pads.cpp movie_vita.cpp
  vita_posix.cpp stubs_vita.cpp ${PLATFORM_GAME_SOURCES})
set_property(SOURCE ${LINUX_DIR}/stubs/render_null.cpp APPEND PROPERTY COMPILE_DEFINITIONS GTASA_PORT_GLES2)
if(GTASA_VITA_CAP20)
  set_property(SOURCE ${LINUX_DIR}/platform/osw_linux.cpp vita_posix.cpp
               APPEND PROPERTY COMPILE_DEFINITIONS GTASA_VITA_CAP20)
endif()
foreach(source ${PLATFORM_GAME_SOURCES})
  set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS ${GAME_CXX_OPTIONS})
endforeach()
add_library(gtasa_platform OBJECT ${PLATFORM_SOURCES})
target_link_libraries(gtasa_platform PRIVATE gtasa_port_flags gtasa_glad)
target_include_directories(gtasa_platform PRIVATE ${ROOT}/src/Game ${ROOT}/src/RenderWare ${RENDERER_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${ROOT}/thirdparty/libvorbis-1.3.7/include ${ROOT}/thirdparty/libogg-1.3.6/include)

add_executable(gtasa_vita.elf
  $<TARGET_OBJECTS:gtasa_game> $<TARGET_OBJECTS:gtasa_renderware>
  $<TARGET_OBJECTS:gtasa_thirdparty> $<TARGET_OBJECTS:gtasa_vorbis>
  $<TARGET_OBJECTS:gtasa_platform> $<TARGET_OBJECTS:gtasa_renderer>
  $<TARGET_OBJECTS:gtasa_rq_dispatch> $<TARGET_OBJECTS:${RQ_BACKEND_TARGET}>)
set_target_properties(gtasa_vita.elf PROPERTIES LINKER_LANGUAGE CXX)
# log every .init_array entry (vita_posix.cpp __wrap___libc_init_array):
# the Vita3K boot stopped after our constructor(101), before main
target_link_options(gtasa_vita.elf PRIVATE -Wl,--wrap=__libc_init_array
  # our pthread_once (vita_posix.cpp, first) vs libpthread's, pulled in
  # by --whole-archive for OpenAL's sched_yield/pthread_exit/sem_trywait
  -Wl,--allow-multiple-definition)
target_link_libraries(gtasa_vita.elf PRIVATE gtasa_port_flags gtasa_glad
  # sceGxm variant: no vitaGL (and gtasa_glad is include-only there);
  # vitashark + SceGxm/SceDisplay/SceShaccCg stubs below stay either way
  $<$<NOT:$<BOOL:${GTASA_VITA_SCEGXM}>>:vitaGL> vitashark mathneon
  # whole-archive pthread like the proven loader: OpenAL 1.19.1 needs
  # sched_yield/pthread_exit/sem_trywait etc. that only resolve that way
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
  mpg123
  m
  $<$<STREQUAL:${GTASA_VITA_AUDIO},openal>:openal>
  SceGxm_stub SceDisplay_stub SceCtrl_stub SceTouch_stub SceAudio_stub SceAudioIn_stub
  SceAppMgr_stub SceAppUtil_stub SceSysmodule_stub SceCommonDialog_stub
  SceLibKernel_stub SceKernelDmacMgr_stub SceShaccCg_stub SceRtc_stub ScePower_stub
  $<$<BOOL:${GTASA_VITA_CAP_UNLOCKER}>:SceKernelThreadMgr_stub>)

# ---- SELF + VPK (vita.cmake from the toolchain) ----
# Display name is just "LSVita" (Víctor, 2026-12-24). TITLE_ID stays
# GTASAVITA so installing over the top keeps the same bubble, data and
# saves (ux0:data/gtasa-pc). APP_VER shown in the app information must
# track the build number every release: build N -> "00.NN" (bump
# LSVITA_BUILD_NUMBER with each new build).
# The sceGxm variant is a separate bubble side by side (Víctor,
# 2026-12-26): GTASAGXM1 / "LSVita sceGxm", same APP_VER, and the same
# ux0:data/gtasa-pc data/saves (only the bubble changes).
set(LSVITA_BUILD_NUMBER "100" CACHE STRING "LSVita build number, shown as APP_VER 00.NN (01.00 from build 100)")
if(GTASA_VITA_SCEGXM)
  set(LSVITA_TITLE_ID GTASAGXM1)
  set(LSVITA_NAME "LSVita sceGxm")
else()
  set(LSVITA_TITLE_ID GTASAVITA)
  set(LSVITA_NAME "LSVita")
endif()
if(VITASDK)
  include(${VITASDK}/share/vita.cmake)
  vita_create_self(gtasa_vita.self gtasa_vita.elf)
  if(LSVITA_BUILD_NUMBER GREATER_EQUAL 100)
    math(EXPR LSVITA_VER_MAJOR "${LSVITA_BUILD_NUMBER} / 100")
    math(EXPR LSVITA_VER_MINOR "${LSVITA_BUILD_NUMBER} % 100")
    set(LSVITA_APP_VER "0${LSVITA_VER_MAJOR}.0${LSVITA_VER_MINOR}")
  else()
    set(LSVITA_APP_VER "00.${LSVITA_BUILD_NUMBER}")
  endif()
  vita_create_vpk(gtasa_vita.vpk ${LSVITA_TITLE_ID} gtasa_vita.self
    VERSION "${LSVITA_APP_VER}" NAME "${LSVITA_NAME}")
endif()
