#pragma once
/* Branch sceGxm (Victor, 2026-12-26): GLSL ES 1.00 -> Cg translation
   (the proven glad_vita.cpp translator, extracted) and runtime compile
   to a GXP program through vitaShaRK/SceShaccCg, with the on-disk GXP
   cache shared in shape with the vitaGL build. Only compiled into the
   GTASA_VITA_SCEGXM variant; the playable vitaGL build never sees it. */
#include <string>
struct SceGxmProgram;
std::string GxmTranslateGLSL(const std::string &source, bool fragment);
/* Compiles (or loads from cache) one shader. On success *outProgram is
   a GXP program the caller owns (free() it after unregistering) and
   *outSize its byte size. Logs scegxm: lines. Render thread only. */
bool GxmCompileGLSL(const char *glsl, bool fragment, SceGxmProgram **outProgram, unsigned int *outSize);
