/* The GL table (glad/loader.h's gtasa_gl) on vitaGL, in place of
   platform/gl_loader.cpp: every pointer from vglGetProcAddress, and only
   the ES 2.0 flags set. vitaGL has no ES 3.0 (no glBlitFramebuffer,
   glMapBufferRange, glFenceSync, glProgramBinary, glAlphaFuncQCOM...), and
   every use of those in the renderer is guarded by the flag or a null
   pointer with a fallback: the back buffer is the screen at the fixed
   960x544, texture uploads take the plain path, there is no program-binary
   cache, the alpha test is the shader's. Forcing the flags off here keeps
   those fallbacks chosen even if vitaGL's GL_VERSION string ever claims
   more.

   glPixelStorei: vitaGL 2021 does not export it at all (no symbol in the
   archive, vglGetProcAddress returns null), and the renderer never calls
   it -- texture rows here are always tightly packed RGBA/RGB. Treating it
   as a required entry point made PortLoadGL fail, which marked the whole
   context failed even though vitaGL was up (Vita3K log 2026-12-20). A
   shim that records the alignment and otherwise does nothing is the
   correct behaviour for this renderer; if a future upload ever needs a
   row stride, the shim is where that shows up in the log.

   Shaders: RQES2ShaderBuilder (and the glue's ramp/FXAA/smooth passes)
   make GLSL ES 1.00 source and hand it to glShaderSource through
   PortGLShaderSource below. vitaGL's compiler is SceShaccCg, which takes
   Cg, not GLSL: untranslated, every fragment shader fails to compile,
   ES2Shader::Build returns before the vertex shader is even created, no
   program ever links, and frames present black while the game loop runs
   (Vita3K 2026-12-20: 4 fragment sources logged, no vertex, frame 1800
   shown, black). So PortGLShaderSource translates the generated GLSL to
   Cg, in the same shape the proven Android loader's shader generator
   emits (opengl_patch.c): attributes/uniforms/varyings become main()
   parameters with semantics, gl_FragColor becomes the fragment return,
   texture2D/mix become tex2D/lerp, vec/mat types become float types,
   lowp/mediump become half. Matrix products flip operand order
   (GLSL M*v is Cg mul(v, M) with the same memory layout, which is how
   the loader's generator writes them). Compile/link status and the
   first draws are logged so a translation gap is loud, not black.

   Shader cache: SceShaccCg compiling the 100+ translated shaders is
   the slow part of boot (minutes on a phone Vita3K, NOTES.md 19), and
   vitaGL offers no way back out of a compiled shader (no
   glGetProgramBinary). But its glShaderBinary takes a raw GXP program
   (disassembly of the 2021 libvitaGL.a custom_shaders.o: it copies the
   bytes, registers them with the GXM shader patcher and leaves the
   shader in exactly the state a successful glCompileShader leaves --
   GL_COMPILE_STATUS is just "program pointer non-null"), and
   vitaShaRK's shark_compile_shader_extended is the very call
   vitaGL's glCompileShader makes, returning the GXP and its size.
   So the compile wrapper below compiles a cache miss itself through
   vitaShaRK (same SHARK_OPT_UNSAFE + fastmath/fastprecision/fastint
   window_vita.cpp configures vitaGL with), keeps the GXP in
   cache/shaders-gxp-v2/<key>.gxp and hands it to glShaderBinary; a
   later start loads the file and never starts the Cg compiler for
   that shader.

   vitaShaRK's size argument is IN/OUT (disassembly of the 2021
   libvitashark.a: shark_input.size = *size before compiling, and
   vitaGL's glCompileShader passes &shader.length): the caller sets
   *size to the Cg source length and gets the GXP size back. The v1
   cache passed 0, so the compiler saw an empty source and refused
   all 228 fragment shaders, and that failed compile poisoned
   SceShaccCg for the rest of the process -- every fallback compile
   through vitaGL then returned status=0 in ~2 ms and the menu
   presented black with sound (Vita3K log 17, NOTES.md 22). The
   poison survives because vitaShaRK 2021 keeps the compile output
   in a local that shadows the global shark_clear_output destroys,
   so a failed output is never cleared. Hence the rules below: set
   the size, and on ANY vitaShaRK refusal disable shark compiles
   for the session, reset the compiler (shark_end + shark_init)
   and fall back to vitaGL's own compile, retrying that once after
   a reset if it still fails. A cache must never present black. The key hashes the translated Cg, the shader type,
   the translator version and the compiler options, so a translator
   or options change is a new key (and a new folder when the format
   version in the folder name is bumped); each file also carries the
   source length, a second source hash and a payload hash, and the
   payload is checked with sceGxmProgramCheck/GetSize/GetType before
   vitaGL sees it -- glShaderBinary itself validates nothing, not
   even the format argument. Every failure on this path (no cache
   folder, corrupt file, shark refusing, binary not taking) falls
   back to glShaderSource + the real glCompileShader, which is the
   old behaviour; a rejected file is deleted and recompiled, never
   handed to vitaGL. Creating cache/shaders.off turns the cache off
   (plain vitaGL compiles, the pre-cache behaviour).
   vitaGL's own fixed-function shaders are not ours and still compile
   inside vitaGL. */
#include "vita_posix.h"

#include <glad/loader.h>

/* shark_compile_shader_extended + SceGxmProgram checks; vitashark.h
   pulls psp2/gxm.h only, none of vitaGL.h's GL type macros, so it
   coexists with glad */
#include <vitashark.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <string>
#include <vector>

/* the compat header's renames: this file works on real ux0: paths,
   like settings.cpp */
#undef fopen
#undef mkdir

GladGLContext gtasa_gl = {};

namespace {
void *(*procAddress)(const char *);

GLADapiproc Load(void *, const char *name)
{
    return (GLADapiproc)procAddress(name);
}

/* the ES 2.0 entry points the renderer cannot do without: if vitaGL lacks
   one, say so by name at start instead of crashing on a null call.
   glPixelStorei is not here: the shim below covers it (see the top). */
const char *const required[] = {
    "glActiveTexture", "glAttachShader", "glBindAttribLocation", "glBindBuffer",
    "glBindFramebuffer", "glBindRenderbuffer", "glBindTexture", "glBlendFunc",
    "glBufferData", "glBufferSubData", "glClear", "glCompileShader",
    "glCreateProgram", "glCreateShader", "glDeleteBuffers", "glDeleteProgram",
    "glDeleteShader", "glDeleteTextures", "glDepthFunc", "glDepthMask",
    "glDisable", "glDrawArrays", "glDrawElements", "glEnable",
    "glEnableVertexAttribArray", "glFramebufferRenderbuffer", "glFramebufferTexture2D",
    "glGenBuffers", "glGenFramebuffers", "glGenRenderbuffers", "glGenTextures",
    "glGetAttribLocation", "glGetError", "glGetIntegerv", "glGetProgramInfoLog",
    "glGetProgramiv", "glGetShaderInfoLog", "glGetShaderiv", "glGetString",
    "glGetUniformLocation", "glLinkProgram", "glReadPixels",
    "glRenderbufferStorage", "glScissor", "glShaderSource", "glTexImage2D",
    "glTexParameteri", "glTexSubImage2D", "glUniform1f", "glUniform1i",
    "glUniform2f", "glUniform3f", "glUniform4f", "glUniformMatrix4fv",
    "glUseProgram", "glVertexAttribPointer", "glViewport",
};

/* ---- glPixelStorei/f shim (vitaGL 2021 lacks both) ---- */
GLint pixelStoreUnpackAlignment = 4;
GLint pixelStorePackAlignment = 4;
bool pixelStoreLogged;

void PixelStoreiShim(GLenum pname, GLint param)
{
    if (pname == GL_UNPACK_ALIGNMENT)
        pixelStoreUnpackAlignment = param;
    else if (pname == GL_PACK_ALIGNMENT)
        pixelStorePackAlignment = param;
    if (!pixelStoreLogged) {
        pixelStoreLogged = true;
        VitaLog("glad: glPixelStorei shim, pname=0x%x param=%d (recorded, rows are packed here)",
                (unsigned)pname, (int)param);
    }
}

void PixelStorefShim(GLenum pname, GLfloat param)
{
    PixelStoreiShim(pname, (GLint)param);
}

/* ---- GLSL ES 1.00 -> Cg translation ---- */

bool IsIdentChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* replace whole-word occurrences */
std::string ReplaceWord(const std::string &in, const char *from, const char *to)
{
    std::string out;
    size_t flen = strlen(from);
    for (size_t i = 0; i < in.size();) {
        if (in.compare(i, flen, from) == 0 &&
            (i == 0 || !IsIdentChar(in[i - 1])) &&
            (i + flen >= in.size() || !IsIdentChar(in[i + flen]))) {
            out += to;
            i += flen;
        } else {
            out += in[i++];
        }
    }
    return out;
}

std::string ReplaceAll(std::string in, const char *from, const char *to)
{
    size_t pos = 0, flen = strlen(from);
    while ((pos = in.find(from, pos)) != std::string::npos) {
        in.replace(pos, flen, to);
        pos += strlen(to);
    }
    return in;
}

std::string StripComments(const std::string &in)
{
    std::string out;
    for (size_t i = 0; i < in.size();) {
        if (in.compare(i, 2, "/*") == 0) {
            size_t end = in.find("*/", i + 2);
            i = end == std::string::npos ? in.size() : end + 2;
            out += ' ';
        } else if (in.compare(i, 2, "//") == 0) {
            size_t end = in.find('\n', i);
            i = end == std::string::npos ? in.size() : end;
        } else {
            out += in[i++];
        }
    }
    return out;
}

/* types and builtins in a body/helper chunk; declarations are rebuilt
   separately and never pass through here */
std::string TranslateBody(std::string s)
{
    /* matrix products first, while the GLSL spellings are intact:
       GLSL M*v == Cg mul(v, M), GLSL v*M == Cg mul(M, v), same layout */
    s = ReplaceAll(s, "ObjMatrix * (vec4(Position,1.0) * BoneToLocal)",
                   "mul(mul(BoneToLocal, vec4(Position,1.0)), ObjMatrix)");
    s = ReplaceAll(s, "ObjMatrix * vec4(Position,1.0)", "mul(vec4(Position,1.0), ObjMatrix)");
    s = ReplaceAll(s, "ViewMatrix * WorldPos", "mul(WorldPos, ViewMatrix)");
    s = ReplaceAll(s, "ProjMatrix * ViewPos", "mul(ViewPos, ProjMatrix)");
    s = ReplaceAll(s, "mat3(ObjMatrix) * (Normal * mat3(BoneToLocal))",
                   "mul(mul(mat3(BoneToLocal), Normal), mat3(ObjMatrix))");
    s = ReplaceAll(s, "ObjMatrix * vec4(Normal,0.0)", "mul(vec4(Normal,0.0), ObjMatrix)");
    s = ReplaceAll(s, "ViewMatrix * vec4(WorldNormal, 0.0)", "mul(vec4(WorldNormal, 0.0), ViewMatrix)");
    s = ReplaceAll(s, "ViewMatrix * vec4(PCSpecDirection, 0.0)",
                   "mul(vec4(PCSpecDirection, 0.0), ViewMatrix)");
    /* (NormalMatrix * vec3(tex, 1.0)).xy, tex varies: flip the prefix and
       close the mul at the .xy */
    {
        const char *prefix = "(NormalMatrix * vec3(";
        size_t pos;
        while ((pos = s.find(prefix)) != std::string::npos) {
            s.replace(pos, strlen(prefix), "(mul(vec3(");
            size_t xy = s.find(", 1.0)).xy", pos);
            if (xy != std::string::npos)
                s.replace(xy, strlen(", 1.0)).xy"), ", 1.0), NormalMatrix)).xy");
            else
                break;
        }
    }
    /* the smooth pass's window position: no gl_FragCoord in Cg here, the
       ramp quad's uv scaled to the fixed screen is the same coordinate */
    s = ReplaceAll(s, "gl_FragCoord.xy", "(v_uv * vec2(960.0, 544.0))");

    /* precision-qualified types */
    static const char *const qualified[][2] = {
        {"lowp vec4", "half4"}, {"lowp vec3", "half3"}, {"lowp vec2", "half2"}, {"lowp float", "half"},
        {"mediump vec4", "half4"}, {"mediump vec3", "half3"}, {"mediump vec2", "half2"},
        {"mediump float", "half"}, {"highp vec4", "float4"}, {"highp vec3", "float3"},
        {"highp vec2", "float2"}, {"highp float", "float"},
    };
    for (size_t i = 0; i < sizeof(qualified) / sizeof(qualified[0]); i++)
        s = ReplaceAll(s, qualified[i][0], qualified[i][1]);
    s = ReplaceWord(s, "lowp", "");
    s = ReplaceWord(s, "mediump", "");
    s = ReplaceWord(s, "highp", "");

    s = ReplaceWord(s, "vec2", "float2");
    s = ReplaceWord(s, "vec3", "float3");
    s = ReplaceWord(s, "vec4", "float4");
    s = ReplaceWord(s, "ivec2", "int2");
    s = ReplaceWord(s, "ivec3", "int3");
    s = ReplaceWord(s, "ivec4", "int4");
    s = ReplaceWord(s, "mat2", "float2x2");
    s = ReplaceWord(s, "mat3", "float3x3");
    s = ReplaceWord(s, "mat4", "float4x4");
    s = ReplaceWord(s, "texture2D", "tex2D");
    s = ReplaceWord(s, "mix", "lerp");
    return s;
}

struct Decl {
    std::string qualifier; /* attribute / varying / uniform */
    std::string type;      /* Cg type */
    std::string name;
    std::string array;     /* "[96]" or empty */
};

std::string CgType(const std::string &precision, const std::string &glslType)
{
    bool half = precision == "lowp" || precision == "mediump";
    if (glslType == "sampler2D")
        return "sampler2D";
    if (glslType == "float")
        return half ? "half" : "float";
    if (glslType == "vec2")
        return half ? "half2" : "float2";
    if (glslType == "vec3")
        return half ? "half3" : "float3";
    if (glslType == "vec4")
        return half ? "half4" : "float4";
    if (glslType == "mat2")
        return "float2x2";
    if (glslType == "mat3")
        return "float3x3";
    if (glslType == "mat4")
        return "float4x4";
    if (glslType == "int")
        return "int";
    if (glslType == "ivec4")
        return "int4";
    return glslType;
}

/* semantics matching the loader generator's assignments, so vertex outs
   and fragment ins line up by construction */
std::string SemanticFor(const std::string &name, int &nextTexcoord)
{
    if (name == "Out_Color")
        return "COLOR0";
    if (name == "Out_Spec" || name == "Out_PCSpec")
        return "COLOR1";
    if (name == "Out_FogAmt")
        return "FOG";
    if (name == "Out_Tex0" || name == "v_uv")
        return "TEXCOORD0";
    if (name == "Out_Tex1" || name == "Out_Refl" || name == "Out_Z")
        return "TEXCOORD1";
    if (name == "Out_PCEnv")
        return "TEXCOORD2";
    char buf[32];
    snprintf(buf, sizeof(buf), "TEXCOORD%d", nextTexcoord++);
    return buf;
}

std::vector<std::string> SplitWords(const std::string &s)
{
    std::vector<std::string> words;
    std::string cur;
    for (size_t i = 0; i <= s.size(); i++) {
        char c = i < s.size() ? s[i] : ' ';
        if (IsIdentChar(c) || c == '[' || c == ']')
            cur += c;
        else if (!cur.empty()) {
            words.push_back(cur);
            cur.clear();
        }
    }
    return words;
}

bool ParseDecl(const std::string &stmt, Decl &decl)
{
    std::vector<std::string> w = SplitWords(stmt);
    if (w.size() < 3)
        return false;
    decl.qualifier = w[0];
    size_t i = 1;
    std::string precision;
    if (w[i] == "lowp" || w[i] == "mediump" || w[i] == "highp")
        precision = w[i++];
    if (i + 1 >= w.size())
        return false;
    decl.type = CgType(precision, w[i++]);
    decl.name = w[i++];
    /* name[96] arrives as one word; split the array part off */
    size_t bracket = decl.name.find('[');
    if (bracket != std::string::npos) {
        decl.array = decl.name.substr(bracket);
        decl.name = decl.name.substr(0, bracket);
    }
    return true;
}

/* Translate one generated GLSL ES shader to Cg. Returns empty on a shape
   we do not understand, and the caller passes the original through so
   the failure stays visible in the compile log. */
std::string TranslateGLSL(const std::string &source, bool fragment)
{
    std::string s = StripComments(source);

    /* preprocessor: keep #define (FXAA_TEX/TABLE_TEX), drop the rest
       (#version, #ifdef precision guards) */
    std::string defines;
    {
        std::string kept;
        size_t pos = 0;
        while (pos < s.size()) {
            size_t eol = s.find('\n', pos);
            if (eol == std::string::npos)
                eol = s.size();
            std::string line = s.substr(pos, eol - pos);
            size_t first = line.find_first_not_of(" \t\r");
            if (first != std::string::npos && line[first] == '#') {
                if (line.compare(first, 7, "#define") == 0)
                    defines += TranslateBody(line) + "\n";
            } else {
                kept += line + "\n";
            }
            pos = eol + 1;
        }
        s = kept;
    }

    /* find main() and its body */
    size_t mainPos = std::string::npos;
    for (size_t pos = 0; (pos = s.find("main", pos)) != std::string::npos; pos += 4) {
        bool leftOk = pos == 0 || !IsIdentChar(s[pos - 1]);
        size_t after = pos + 4;
        while (after < s.size() && (s[after] == ' ' || s[after] == '\t' || s[after] == '\n'))
            after++;
        if (leftOk && after < s.size() && s[after] == '(') {
            mainPos = pos;
            break;
        }
    }
    if (mainPos == std::string::npos)
        return "";
    size_t brace = s.find('{', mainPos);
    if (brace == std::string::npos)
        return "";
    int depth = 0;
    size_t bodyEnd = std::string::npos;
    for (size_t i = brace; i < s.size(); i++) {
        if (s[i] == '{')
            depth++;
        else if (s[i] == '}' && --depth == 0) {
            bodyEnd = i;
            break;
        }
    }
    if (bodyEnd == std::string::npos)
        return "";
    std::string body = s.substr(brace + 1, bodyEnd - brace - 1);
    std::string before = s.substr(0, mainPos);
    /* drop the "void" of void main from the pre-main chunk */
    {
        size_t v = before.rfind("void");
        if (v != std::string::npos && before.find_first_not_of(" \t\r\n", v + 4) == std::string::npos)
            before = before.substr(0, v);
    }

    /* split the pre-main chunk into declarations and helper code */
    std::vector<Decl> decls;
    std::string helpers;
    {
        size_t pos = 0;
        while (pos < before.size()) {
            /* skip whitespace */
            while (pos < before.size() && (before[pos] == ' ' || before[pos] == '\t' ||
                                           before[pos] == '\r' || before[pos] == '\n'))
                pos++;
            if (pos >= before.size())
                break;
            /* a top-level statement ends at ';', a helper function at its
               closing brace */
            size_t semi = before.find(';', pos);
            size_t open = before.find('{', pos);
            if (open != std::string::npos && (semi == std::string::npos || open < semi)) {
                int d = 0;
                size_t i = open;
                for (; i < before.size(); i++) {
                    if (before[i] == '{')
                        d++;
                    else if (before[i] == '}' && --d == 0) {
                        i++;
                        break;
                    }
                }
                helpers += before.substr(pos, i - pos) + "\n";
                pos = i;
            } else if (semi != std::string::npos) {
                std::string stmt = before.substr(pos, semi - pos);
                std::vector<std::string> w = SplitWords(stmt);
                if (!w.empty() && (w[0] == "attribute" || w[0] == "varying" || w[0] == "uniform")) {
                    Decl decl;
                    if (ParseDecl(stmt, decl))
                        decls.push_back(decl);
                } else if (!w.empty() && w[0] != "precision") {
                    helpers += stmt + ";\n";
                }
                pos = semi + 1;
            } else {
                break;
            }
        }
    }

    /* build the Cg main signature */
    std::string params;
    int nextTexcoord = 3;
    for (size_t i = 0; i < decls.size(); i++) {
        const Decl &d = decls[i];
        if (!params.empty())
            params += ", ";
        if (d.qualifier == "attribute") {
            params += d.type + " " + d.name;
        } else if (d.qualifier == "varying") {
            params += d.type + (fragment ? " " : " out ") + d.name + " : " +
                      SemanticFor(d.name, nextTexcoord);
        } else { /* uniform */
            params += "uniform " + d.type + " " + d.name + d.array;
        }
    }
    if (!fragment) {
        if (!params.empty())
            params += ", ";
        params += "float4 out gl_Position : POSITION";
    }

    std::string out = defines;
    out += TranslateBody(helpers);
    out += fragment ? "half4 main(" : "void main(";
    out += params;
    out += ") {\n";
    if (fragment)
        out += "half4 gl_FragColor = half4(0.0);\n";
    out += TranslateBody(body);
    if (fragment)
        out += "\nreturn gl_FragColor;\n";
    out += "}\n";
    return out;
}

/* ---- persistent GXP shader cache (see the top) ---- */
/* Bump the folder version when the file format changes, and the
   translator version when TranslateGLSL's output changes shape in a
   way the Cg text alone would not capture (it is hashed, so this is
   belt and braces). The compiler options are part of the key: they
   must stay the ones window_vita.cpp gives vglSetupRuntimeShaderCompiler,
   or a fallback compile through vitaGL would differ from a cached one. */
const char *const kShaderCacheKeyVersion =
    "gtasa-vita-gxp-cache-2 translator=1 opt=unsafe fastmath=1 fastprecision=1 fastint=1";
const char *const kShaderCacheDirName = "shaders-gxp-v2";
const uint32_t kShaderCacheFileVersion = 2;
const size_t kShaderCacheHeaderSize = 48;
const size_t kShaderCacheMaxSource = 256 * 1024;
const size_t kShaderCacheMaxPayload = 1024 * 1024;
const size_t kShaderCacheMaxMemory = 4 * 1024 * 1024; /* section 65: disk cache stays, RAM copy capped */

PFNGLCOMPILESHADERPROC realCompileShader;
PFNGLSHADERBINARYPROC realShaderBinary;
PFNGLDELETESHADERPROC realDeleteShader;
PFNGLLINKPROGRAMPROC realLinkProgram;
PFNGLDRAWARRAYSPROC realDrawArrays;
PFNGLDRAWELEMENTSPROC realDrawElements;
int compileLogged, linkLogged, drawLogged, compileFailed, linkFailed;
int compileTotal, linkTotal;  /* periodic summary past the first 12: a long first-frontend shader compile storm stays visible in the log */
int cacheHits, cacheMisses, cacheStored, cacheRejected, cacheFallbacks, cacheFailures;
bool cacheChecked, cacheOn, cacheStoreFailedLogged;
/* after the first vitaShaRK refusal (or a fallback compile failing,
   the poison symptom) no more shark compiles this session: disk
   hits still load, misses compile through vitaGL as before */
bool cacheSharkDisabled;
bool sharkOnline;
int compilerResets;
bool firstShaderErrorLogged;
/* diagnostics from the last shark compile (shark_install_log_cb):
   vitaGL's glGetShaderInfoLog is a stub that always returns empty,
   so this is the only compiler message there is */
std::string sharkDiagnostics;
std::string cacheDir;
/* whether sceGxmProgramCheck/GetSize/GetType agree with a GXP shark
   just produced: 0 unknown, 1 yes, -1 no (then hashes alone decide,
   so a stubbed check in an emulator cannot reject every entry) */
int gxpCheckTrusted;

struct PendingShader {
    GLuint shader;
    bool fragment;
    std::string cg;
    uint64_t key;
    uint64_t sourceHash;
};
/* PortGLShaderSource defers handing the Cg to vitaGL: the compile
   wrapper either loads the cached GXP or sets the source and compiles.
   One GL thread makes and compiles shaders (vitaGL is not thread-safe
   anyway), so no lock. */
std::vector<PendingShader> pendingShaders;
/* vitaGL cannot compile the same shader object twice (the first
   compile frees the source and leaves the program pointer where the
   source was), and a binary-loaded shader never had a source there:
   a second glCompileShader with no new source is a logged no-op
   instead of shark compiling a program pointer as text */
std::vector<GLuint> compiledShaders;

struct MemoryBinary {
    uint64_t key;
    std::string bytes;
};
std::vector<MemoryBinary> memoryCache;
size_t memoryCacheBytes;

uint64_t Hash64(const void *data, size_t size, uint64_t hash)
{
    const unsigned char *bytes = (const unsigned char *)data;
    for (size_t i = 0; i < size; i++)
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

uint64_t HashText(const char *text, uint64_t hash)
{
    return Hash64(text, strlen(text) + 1, hash);
}

uint64_t ShaderKey(const std::string &cg, bool fragment, uint64_t *sourceHash)
{
    unsigned char type = fragment ? 1 : 0;
    uint64_t key = HashText(kShaderCacheKeyVersion, 14695981039346656037ull);
    key = Hash64(&type, 1, key);
    key = Hash64(cg.data(), cg.size(), key);
    /* a second hash from a different basis, stored in the file: a key
       collision alone does not get a wrong shader loaded */
    uint64_t second = Hash64(&type, 1, 0x9e3779b97f4a7c15ull);
    *sourceHash = Hash64(cg.data(), cg.size(), second);
    return key;
}

long long NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

std::string CachePath(uint64_t key, const char *suffix)
{
    char name[64];
    snprintf(name, sizeof(name), "/%08x%08x%s", (unsigned)(key >> 32), (unsigned)key, suffix);
    return cacheDir + name;
}

bool ShaderCacheInit()
{
    if (cacheChecked)
        return cacheOn;
    cacheChecked = true;
    if (!realShaderBinary) {
        VitaLog("shader cache: off, vitaGL has no glShaderBinary");
        return false;
    }
    /* a real folder on ux0:; the environment override is for host
       tests of this file, the Vita has no environment to set it in */
    const char *override = getenv("GTASA_VITA_SHADER_CACHE_DIR");
    std::string base = override && override[0] ? override : VITA_CACHE_DIR;
    FILE *off = fopen((base + "/shaders.off").c_str(), "rb");
    if (off) {
        fclose(off);
        VitaLog("shader cache: off, %s/shaders.off exists", base.c_str());
        return false;
    }
    cacheDir = base + "/" + kShaderCacheDirName;
    mkdir(base.c_str(), 0777);
    mkdir(cacheDir.c_str(), 0777);
    /* prove the folder writable once, here, instead of failing every
       store silently through a whole cold boot */
    std::string probe = cacheDir + "/.probe";
    FILE *file = fopen(probe.c_str(), "wb");
    bool writable = file && fwrite("ok", 1, 2, file) == 2;
    if (file)
        writable = fclose(file) == 0 && writable;
    remove(probe.c_str());
    if (!writable) {
        VitaLog("shader cache: off, %s is not writable", cacheDir.c_str());
        cacheDir.clear();
        return false;
    }
    cacheOn = true;
    /* a previous start found sceGxmProgramCheck/GetSize/GetType
       disagreeing with a fresh GXP (ValidateGxp): remember it, or the
       first cached shader would be rejected and recompiled every start */
    FILE *marker = fopen((cacheDir + "/gxp-check-untrusted").c_str(), "rb");
    if (marker) {
        fclose(marker);
        gxpCheckTrusted = -1;
    }
    VitaLog("shader cache: on, %s (key: Cg + type + translator/options version; "
            "create %s/shaders.off to disable%s)",
            cacheDir.c_str(), base.c_str(),
            gxpCheckTrusted < 0 ? "; GXP check untrusted, hashes only" : "");
    return true;
}

/* Is this payload a GXP of the expected kind? Fresh payloads (just
   compiled by shark) calibrate the sceGxmProgram* checks: if they
   disagree with a known-good program they are not used to reject
   cached ones. Cached payloads must also pass the file's hashes,
   which the caller has already verified. */
bool ValidateGxp(const std::string &bytes, bool fragment, bool fresh)
{
    if (bytes.size() < 64 || bytes.size() > kShaderCacheMaxPayload)
        return false;
    if (gxpCheckTrusted < 0)
        return true;
    const SceGxmProgram *program = (const SceGxmProgram *)bytes.data();
    int check = sceGxmProgramCheck(program);
    unsigned int size = sceGxmProgramGetSize(program);
    SceGxmProgramType type = sceGxmProgramGetType(program);
    SceGxmProgramType expected = fragment ? SCE_GXM_FRAGMENT_PROGRAM : SCE_GXM_VERTEX_PROGRAM;
    if (check == 0 && size == bytes.size() && type == expected) {
        gxpCheckTrusted = 1;
        return true;
    }
    if (fresh) {
        gxpCheckTrusted = -1;
        VitaLog("shader cache: sceGxmProgramCheck/GetSize/GetType disagree with a fresh GXP "
                "(check=%d size=%u of %u type=%d), trusting file hashes only",
                check, size, (unsigned)bytes.size(), (int)type);
        if (cacheOn) {
            FILE *marker = fopen((cacheDir + "/gxp-check-untrusted").c_str(), "wb");
            if (marker) {
                fputs("sceGxmProgramCheck/GetSize/GetType disagreed with a fresh GXP\n", marker);
                fclose(marker);
            }
        }
        return true;
    }
    return false;
}

void PutU32(std::string &out, size_t offset, uint32_t value)
{
    memcpy(&out[offset], &value, sizeof(value));
}

void PutU64(std::string &out, size_t offset, uint64_t value)
{
    memcpy(&out[offset], &value, sizeof(value));
}

uint32_t GetU32(const std::string &in, size_t offset)
{
    uint32_t value;
    memcpy(&value, &in[offset], sizeof(value));
    return value;
}

uint64_t GetU64(const std::string &in, size_t offset)
{
    uint64_t value;
    memcpy(&value, &in[offset], sizeof(value));
    return value;
}

/* file: 48-byte header (magic, format version, type, source length,
   key, second source hash, payload length, payload hash), then the
   GXP. Written under a temporary name and renamed over any old file
   (remove first: rename over an existing file fails on the Vita,
   NOTES.md 19), so a crash mid-store never leaves half a file under
   the real name. */
bool StoreCachedBinary(const PendingShader &pending, const std::string &bytes)
{
    std::string file(kShaderCacheHeaderSize, '\0');
    memcpy(&file[0], "GSGX", 4);
    PutU32(file, 4, kShaderCacheFileVersion);
    PutU32(file, 8, pending.fragment ? 1 : 0);
    PutU32(file, 12, (uint32_t)pending.cg.size());
    PutU64(file, 16, pending.key);
    PutU64(file, 24, pending.sourceHash);
    PutU32(file, 32, (uint32_t)bytes.size());
    PutU64(file, 40, Hash64(bytes.data(), bytes.size(), 14695981039346656037ull));
    file += bytes;
    std::string path = CachePath(pending.key, ".gxp");
    std::string temporary = CachePath(pending.key, ".tmp");
    FILE *out = fopen(temporary.c_str(), "wb");
    bool ok = out && fwrite(file.data(), 1, file.size(), out) == file.size();
    if (out)
        ok = fclose(out) == 0 && ok;
    if (ok) {
        remove(path.c_str());
        ok = rename(temporary.c_str(), path.c_str()) == 0;
    }
    if (!ok) {
        remove(temporary.c_str());
        if (!cacheStoreFailedLogged) {
            cacheStoreFailedLogged = true;
            VitaLog("shader cache: could not store %s (further store failures not logged)",
                    path.c_str());
        }
        return false;
    }
    cacheStored++;
    return true;
}

bool LoadCachedBinary(const PendingShader &pending, std::string &bytes)
{
    std::string path = CachePath(pending.key, ".gxp");
    FILE *in = fopen(path.c_str(), "rb");
    if (!in)
        return false;
    fseek(in, 0, SEEK_END);
    long size = ftell(in);
    fseek(in, 0, SEEK_SET);
    std::string file;
    bool read = size > (long)kShaderCacheHeaderSize &&
                size <= (long)(kShaderCacheHeaderSize + kShaderCacheMaxPayload);
    if (read) {
        file.resize((size_t)size);
        read = fread(&file[0], 1, file.size(), in) == file.size();
    }
    fclose(in);
    bool valid = read && memcmp(file.data(), "GSGX", 4) == 0 &&
                 GetU32(file, 4) == kShaderCacheFileVersion &&
                 GetU32(file, 8) == (pending.fragment ? 1u : 0u) &&
                 GetU32(file, 12) == pending.cg.size() && GetU64(file, 16) == pending.key &&
                 GetU64(file, 24) == pending.sourceHash &&
                 GetU32(file, 32) == file.size() - kShaderCacheHeaderSize;
    if (valid) {
        bytes.assign(file.data() + kShaderCacheHeaderSize, file.size() - kShaderCacheHeaderSize);
        valid = GetU64(file, 40) ==
                    Hash64(bytes.data(), bytes.size(), 14695981039346656037ull) &&
                ValidateGxp(bytes, pending.fragment, false);
    }
    if (!valid) {
        cacheRejected++;
        if (cacheRejected <= 4)
            VitaLog("shader cache: rejecting %s (%s), deleting and recompiling",
                    path.c_str(),
                    !read ? "unreadable/short/oversized file" :
                    memcmp(file.data(), "GSGX", 4) != 0 ? "bad magic" :
                    GetU32(file, 4) != kShaderCacheFileVersion ? "old format version" :
                    GetU32(file, 8) != (pending.fragment ? 1u : 0u) ? "wrong shader type" :
                    GetU32(file, 12) != pending.cg.size() ||
                    GetU64(file, 16) != pending.key ||
                    GetU64(file, 24) != pending.sourceHash ? "source hash mismatch" :
                    GetU32(file, 32) != file.size() - kShaderCacheHeaderSize ?
                        "payload length mismatch" :
                    "payload hash/GXP check failed");
        remove(path.c_str());
        bytes.clear();
        return false;
    }
    return true;
}

void RememberBinary(uint64_t key, const std::string &bytes)
{
    if (memoryCacheBytes + bytes.size() > kShaderCacheMaxMemory)
        return;
    for (size_t i = 0; i < memoryCache.size(); i++)
        if (memoryCache[i].key == key)
            return;
    MemoryBinary entry;
    entry.key = key;
    entry.bytes = bytes;
    memoryCache.push_back(entry);
    memoryCacheBytes += bytes.size();
}

const std::string *RecallBinary(uint64_t key)
{
    for (size_t i = 0; i < memoryCache.size(); i++)
        if (memoryCache[i].key == key)
            return &memoryCache[i].bytes;
    return NULL;
}

/* Hand vitaGL the GXP. Its glShaderBinary ignores the format and
   validates nothing, so the bytes reaching here have passed the
   checks above; status afterwards is the proof it took. */
bool ApplyBinary(GLuint shader, const std::string &bytes)
{
    realShaderBinary(1, &shader, 0, bytes.data(), (GLsizei)bytes.size());
    GLint status = 0;
    gtasa_gl.GetShaderiv(shader, GL_COMPILE_STATUS, &status);
    return status != 0;
}

void SharkLogCallback(const char *msg, shark_log_level level, int line)
{
    if (!msg || sharkDiagnostics.size() > 1024)
        return;
    char head[64];
    snprintf(head, sizeof(head), "[%s line %d] ",
             level == SHARK_LOG_ERROR ? "error" :
             level == SHARK_LOG_WARNING ? "warning" : "info", line);
    sharkDiagnostics += head;
    sharkDiagnostics += msg;
    sharkDiagnostics += "\n";
}

bool StartShark(int *rcOut)
{
    /* the same start vitaGL's glCompileShader does (startShaderCompiler
       in the 2021 archive): shark_init is idempotent, so vitaGL
       starting it again later is a no-op */
    int rc = shark_init(NULL);
    if (rc < 0)
        rc = shark_init("ur0:data/external/libshacccg.suprx");
    if (rcOut)
        *rcOut = rc;
    sharkOnline = rc >= 0;
    if (sharkOnline) {
        shark_install_log_cb(SharkLogCallback);
        shark_set_warnings_level(SHARK_WARN_LOW);
    }
    return sharkOnline;
}

bool EnsureShark()
{
    static int state; /* 0 unknown, 1 online, -1 unavailable */
    if (state)
        return state > 0 && sharkOnline;
    int rc = 0;
    state = StartShark(&rc) ? 1 : -1;
    VitaLog("shader cache: vitaShaRK %s (shark_init rc=%d)",
            state > 0 ? "online" : "unavailable, compiling through vitaGL", rc);
    return state > 0;
}

/* A failed SceShaccCg compile poisons the compiler for the process
   (see the top): unload and reload libshacccg so the vitaGL fallback
   compiles on a clean compiler. shark_init runs again before the
   fallback either way, so vitaGL's is_shark_online flag (which only
   its own startShaderCompiler sets) cannot strand it with shark
   down. Bounded: resets are for the failure transition, not a loop. */
bool ResetShaderCompiler(const char *why)
{
    if (compilerResets >= 3) {
        VitaLog("shader cache: compiler reset budget spent, not resetting again (%s)", why);
        return false;
    }
    compilerResets++;
    shark_end();
    sharkOnline = false;
    int rc = 0;
    bool ok = StartShark(&rc);
    VitaLog("shader cache: reset SceShaccCg compiler #%d (%s): shark_end + shark_init rc=%d, %s",
            compilerResets, why, rc,
            ok ? "online again" : "FAILED to restart, vitaGL will retry its own start");
    return ok;
}

void LogFirstShaderError(const char *what, const PendingShader &pending)
{
    if (firstShaderErrorLogged)
        return;
    firstShaderErrorLogged = true;
    VitaLog("shader cache: FIRST ERROR: %s (%s shader, key=%08x%08x, %u bytes Cg). "
            "Compiler diagnostics: %sTranslated Cg source:\n%.1200s",
            what, pending.fragment ? "fragment" : "vertex",
            (unsigned)(pending.key >> 32), (unsigned)pending.key,
            (unsigned)pending.cg.size(),
            sharkDiagnostics.empty() ? "(none captured; vitaGL info log is always empty)\n"
                                     : sharkDiagnostics.c_str(),
            pending.cg.c_str());
}

/* Compile a miss through vitaShaRK and cache the GXP. False means the
   caller falls back to vitaGL's own compile of the same Cg. Any
   refusal here disables shark compiles for the session and resets
   the compiler first (see the top): one bad compile must not take
   every later shader, cached or not, down with it. */
bool CompileAndCache(GLuint shader, const PendingShader &pending, const char **how)
{
    if (cacheSharkDisabled)
        return false;
    if (!EnsureShark()) {
        cacheSharkDisabled = true;
        return false;
    }
    VitaLog("shader cache: miss #%d, compiling %s key=%08x%08x (%u bytes Cg, %d hits so far)",
            cacheMisses, pending.fragment ? "fragment" : "vertex",
            (unsigned)(pending.key >> 32), (unsigned)pending.key,
            (unsigned)pending.cg.size(), cacheHits);
    long long started = NowMs();
    sharkDiagnostics.clear();
    /* IN/OUT: source length in, GXP size out (see the top). Passing
       0 was the v1 bug: empty source, refusal, poisoned compiler. */
    uint32_t size = (uint32_t)pending.cg.size();
    SceGxmProgram *program = shark_compile_shader_extended(
        pending.cg.c_str(), &size,
        pending.fragment ? SHARK_FRAGMENT_SHADER : SHARK_VERTEX_SHADER,
        SHARK_OPT_UNSAFE, SHARK_ENABLE, SHARK_ENABLE, SHARK_ENABLE);
    std::string bytes;
    if (program && size >= 64 && size <= kShaderCacheMaxPayload)
        bytes.assign((const char *)program, size);
    /* the program belongs to shark's compile output: copied above,
       released here, exactly as vitaGL copies then clears (a no-op
       in the 2021 build, but keep the call for other builds) */
    shark_clear_output();
    if (bytes.empty() || !ValidateGxp(bytes, pending.fragment, true)) {
        cacheFailures++;
        cacheSharkDisabled = true;
        VitaLog("shader cache: vitaShaRK %s the %s shader (returned size=%u), "
                "disabling shark compiles this session, resetting compiler, "
                "falling back to vitaGL compile",
                program ? "returned an unusable GXP for" : "refused",
                pending.fragment ? "fragment" : "vertex", (unsigned)size);
        LogFirstShaderError("vitaShaRK refused/unusable GXP", pending);
        ResetShaderCompiler("vitaShaRK refusal");
        return false;
    }
    bool stored = StoreCachedBinary(pending, bytes);
    RememberBinary(pending.key, bytes);
    if (!ApplyBinary(shader, bytes)) {
        cacheFailures++;
        cacheSharkDisabled = true;
        VitaLog("shader cache: glShaderBinary did not take a fresh GXP, deleting it, "
                "disabling shark compiles this session, falling back");
        LogFirstShaderError("glShaderBinary refused fresh GXP", pending);
        remove(CachePath(pending.key, ".gxp").c_str());
        return false;
    }
    VitaLog("shader cache: compiled %s in %lld ms, %u bytes GXP, %s "
            "(%d hits / %d misses / %d stored / %d rejected / %d failures)",
            pending.fragment ? "fragment" : "vertex", NowMs() - started,
            (unsigned)bytes.size(), stored ? "stored" : "store failed",
            cacheHits, cacheMisses, cacheStored, cacheRejected, cacheFailures);
    *how = "cache miss, compiled+stored";
    return true;
}

/* The pre-cache path, unchanged: hand vitaGL the Cg and let its
   glCompileShader compile it. Returns the compile status. */
bool FallbackCompile(GLuint shader, const PendingShader &pending)
{
    const GLchar *cg = pending.cg.c_str();
    GLint length = (GLint)pending.cg.size();
    gtasa_gl.ShaderSource(shader, 1, &cg, &length);
    cacheFallbacks++;
    realCompileShader(shader);
    GLint status = 0;
    gtasa_gl.GetShaderiv(shader, GL_COMPILE_STATUS, &status);
    return status != 0;
}

void CompileShaderLogged(GLuint shader)
{
    unsigned long long perf69StartUs = VitaPerfNowUs();
    struct Perf69Guard { unsigned long long t; ~Perf69Guard() { VitaPerfAddUs(VP_SHADER_GFX, (unsigned int)(VitaPerfNowUs() - t)); } } perf69Guard = {perf69StartUs};
    PendingShader pending;
    bool havePending = false;
    for (size_t i = 0; i < pendingShaders.size(); i++) {
        if (pendingShaders[i].shader == shader) {
            pending = pendingShaders[i];
            pendingShaders.erase(pendingShaders.begin() + i);
            havePending = true;
            break;
        }
    }
    if (!havePending) {
        for (size_t i = 0; i < compiledShaders.size(); i++)
            if (compiledShaders[i] == shader) {
                VitaLog("shader: glCompileShader again on #%u with no new source, ignoring "
                        "(vitaGL cannot recompile a shader object)", (unsigned)shader);
                return;
            }
    }
    bool alreadyCompiled = false;
    for (size_t i = 0; i < compiledShaders.size(); i++)
        alreadyCompiled = alreadyCompiled || compiledShaders[i] == shader;
    if (!alreadyCompiled)
        compiledShaders.push_back(shader);
    VitaTraceAdd(VT_SHADER_COMPILE, 1);
    /* a NEW shader in gameplay (cutscene effects, a new area) is a
       glitch/crash suspect: log it on entry, so a death inside the
       compile/cache path names the shader, and on exit below */
    long long compileStartedMs = NowMs();
    if (VitaTraceGameplay())
        VitaLog("shader: NEW compile start %s #%u key=%08x%08x cg=%u bytes (compile #%d)",
                havePending ? (pending.fragment ? "fragment" : "vertex") : "unknown",
                (unsigned)shader,
                havePending ? (unsigned)(pending.key >> 32) : 0,
                havePending ? (unsigned)pending.key : 0,
                havePending ? (unsigned)pending.cg.size() : 0, compileTotal + 1);
    const char *how = "vitaGL compile";
    bool done = false;
    if (havePending && ShaderCacheInit()) {
        long long started = NowMs();
        const std::string *memory = RecallBinary(pending.key);
        std::string bytes;
        if (memory)
            bytes = *memory;
        if (!bytes.empty() || LoadCachedBinary(pending, bytes)) {
            if (ApplyBinary(shader, bytes)) {
                cacheHits++;
                RememberBinary(pending.key, bytes);
                how = memory ? "cache hit (memory)" : "cache hit (disk)";
                done = true;
                if (cacheHits == 1 || cacheHits % 25 == 0)
                    VitaLog("shader cache: %d hits so far (%d misses, %d stored, %d rejected, "
                            "%d failures), last %s in %lld ms",
                            cacheHits, cacheMisses, cacheStored, cacheRejected, cacheFailures,
                            pending.fragment ? "fragment" : "vertex", NowMs() - started);
            } else {
                cacheRejected++;
                cacheFailures++;
                VitaLog("shader cache: glShaderBinary did not take cached %s key=%08x%08x, "
                        "deleting it and recompiling",
                        pending.fragment ? "fragment" : "vertex",
                        (unsigned)(pending.key >> 32), (unsigned)pending.key);
                remove(CachePath(pending.key, ".gxp").c_str());
                for (size_t i = 0; i < memoryCache.size(); i++)
                    if (memoryCache[i].key == pending.key) {
                        memoryCacheBytes -= memoryCache[i].bytes.size();
                        memoryCache.erase(memoryCache.begin() + i);
                        break;
                    }
            }
        }
        if (!done) {
            cacheMisses++;
            done = CompileAndCache(shader, pending, &how);
        }
    }
    if (!done && havePending) {
        /* the deferred source (see pendingShaders): vitaGL gets the
           Cg now and compiles it as it always did */
        done = FallbackCompile(shader, pending);
        if (!done) {
            /* status=0 on the proven path means the compiler is
               poisoned (log 17): reset it and compile once more on
               the clean compiler instead of presenting black */
            cacheFailures++;
            cacheSharkDisabled = true;
            VitaLog("shader cache: vitaGL fallback compile FAILED for %s key=%08x%08x, "
                    "resetting compiler and retrying once",
                    pending.fragment ? "fragment" : "vertex",
                    (unsigned)(pending.key >> 32), (unsigned)pending.key);
            LogFirstShaderError("vitaGL fallback compile failed", pending);
            if (ResetShaderCompiler("fallback compile failed")) {
                done = FallbackCompile(shader, pending);
                how = "vitaGL compile after compiler reset";
                VitaLog("shader cache: retry after reset %s",
                        done ? "SUCCEEDED, menu should draw" : "still failed");
            }
        }
    } else if (!done) {
        realCompileShader(shader);
    }
    GLint status = 0, type = 0;
    gtasa_gl.GetShaderiv(shader, GL_COMPILE_STATUS, &status);
    gtasa_gl.GetShaderiv(shader, GL_SHADER_TYPE, &type);
    if (!status) {
        compileFailed++;
        VitaTraceAdd(VT_RENDER_FAIL_SHADER, 1);
    }
    compileTotal++;
    if (compileTotal > 12 && compileTotal % 25 == 0)
        VitaLog("shader: %d compiles so far (%d failed, cache %d hits / %d misses / "
                "%d stored / %d rejected / %d fallbacks / %d failures%s)",
                compileTotal, compileFailed, cacheHits, cacheMisses, cacheStored,
                cacheRejected, cacheFallbacks, cacheFailures,
                cacheSharkDisabled ? ", shark disabled" : "");
    if (compileLogged < 12 || !status || VitaTraceGameplay()) {
        compileLogged++;
        char log[512] = "";
        GLsizei len = 0;
        gtasa_gl.GetShaderInfoLog(shader, sizeof(log), &len, log);
        VitaLog("shader: compile %s #%u status=%d (%s) took=%lldms%s%s",
                type == GL_FRAGMENT_SHADER ? "fragment" : "vertex",
                (unsigned)shader, (int)status, how, NowMs() - compileStartedMs,
                len > 0 ? " log: " : "", len > 0 ? log : "");
    }
}

void DeleteShaderLogged(GLuint shader)
{
    for (size_t i = 0; i < pendingShaders.size(); i++)
        if (pendingShaders[i].shader == shader) {
            pendingShaders.erase(pendingShaders.begin() + i);
            break;
        }
    for (size_t i = 0; i < compiledShaders.size(); i++)
        if (compiledShaders[i] == shader) {
            compiledShaders.erase(compiledShaders.begin() + i);
            break;
        }
    realDeleteShader(shader);
}

void LinkProgramLogged(GLuint program)
{
    unsigned long long perf69StartUs = VitaPerfNowUs();
    struct Perf69Guard { unsigned long long t; ~Perf69Guard() { VitaPerfAddUs(VP_SHADER_GFX, (unsigned int)(VitaPerfNowUs() - t)); } } perf69Guard = {perf69StartUs};
    VitaTraceAdd(VT_SHADER_LINK, 1);
    long long linkStartedMs = NowMs();
    if (VitaTraceGameplay())
        VitaLog("shader: NEW link start program #%u (link #%d)",
                (unsigned)program, linkTotal + 1);
    realLinkProgram(program);
    GLint status = 0;
    gtasa_gl.GetProgramiv(program, GL_LINK_STATUS, &status);
    if (!status) {
        linkFailed++;
        VitaTraceAdd(VT_RENDER_FAIL_LINK, 1);
    }
    linkTotal++;
    if (linkTotal > 12 && linkTotal % 25 == 0)
        VitaLog("shader: %d links so far (%d failed)", linkTotal, linkFailed);
    if (linkLogged < 12 || !status || VitaTraceGameplay()) {
        linkLogged++;
        char log[512] = "";
        GLsizei len = 0;
        gtasa_gl.GetProgramInfoLog(program, sizeof(log), &len, log);
        VitaLog("shader: link program #%u status=%d took=%lldms%s%s", (unsigned)program,
                (int)status, NowMs() - linkStartedMs, len > 0 ? " log: " : "",
                len > 0 ? log : "");
    }
}

GLuint currentProgram;
void (*realUseProgram)(GLuint);
void UseProgramLogged(GLuint program)
{
    currentProgram = program;
    realUseProgram(program);
}

/* ---- GL state tracking + readback sync (2026-12-20 cutscene ghost) ----
   The intro cutscene presented translucent, with the previous camera
   positions ghosted over the current one, a strong orange wash and
   horizontal stripes (photos 42463*). The scene itself clears only
   Z+stencil (Main.cpp RwCameraClear rwCAMERACLEARZ|STENCIL) and relies
   on sky+opaque covering the frame; the ghost is CPostEffects::
   ColourFilter, which every frame copies the camera into the front
   buffer (RwRasterRenderFast) and adds it back tinted (SRC_ALPHA, ONE,
   twice). Without glBlitFramebuffer that copy is CPU readback:
   _rwOpenGLRasterLock reads the camera a row at a time through
   glReadPixels. Desktop GL syncs glReadPixels implicitly; vitaGL
   2021's glReadPixels (framebuffers.c) memcpy's the display color
   surface on the CPU with no GPU sync at all, and with MSAA 2x that
   surface only receives the resolved frame at sceGxmEndScene
   (vglSwapBuffers/glFlush), so the copy was the previous presented
   frame, tile-partial where the GPU had got to -- exactly the ghost,
   the stripes and the doubled orange grading. The fix is the sync
   desktop GL would have done: glFlush (ends the GXM scene, MSAA
   downscale queued) + glFinish (sceGxmFinish) once before the first
   read after any draw/clear, not once per row (the lock reads 544
   rows with no draws between them). The state wrappers below only
   track what the renderer set, so the first gameplay draws log the
   blend/depth/cull state they actually ran with; they forward every
   call unchanged. */
struct TrackedGLState {
    bool blend, depthTest, cullFace, stencilTest, scissorTest;
    GLenum blendSrcRGB, blendDstRGB, blendSrcA, blendDstA;
    bool depthMask;
    GLenum depthFunc;
    bool colorMask[4];
    GLenum cullFaceMode, frontFace;
    float clearColor[4];
    GLint viewport[4];
};
TrackedGLState glState = {false, false, false, false, false,
                          GL_ONE, GL_ZERO, GL_ONE, GL_ZERO,
                          true, GL_LESS, {true, true, true, true},
                          GL_BACK, GL_CCW, {0, 0, 0, 0}, {0, 0, 960, 544}};
bool frameDirtySinceRead; /* draws/clears submitted since the last readback sync */
int readSyncLogged, readSyncTotal;
int gameplayDrawLogged;
long long gameplayDrawTotal;

PFNGLENABLEPROC realEnable;
PFNGLDISABLEPROC realDisable;
PFNGLBLENDFUNCPROC realBlendFunc;
PFNGLBLENDFUNCSEPARATEPROC realBlendFuncSeparate;
PFNGLDEPTHMASKPROC realDepthMask;
PFNGLDEPTHFUNCPROC realDepthFunc;
PFNGLCOLORMASKPROC realColorMask;
PFNGLCULLFACEPROC realCullFace;
PFNGLFRONTFACEPROC realFrontFace;
PFNGLCLEARPROC realClear;
PFNGLCLEARCOLORPROC realClearColor;
PFNGLVIEWPORTPROC realViewport;
PFNGLREADPIXELSPROC realReadPixels;
PFNGLFLUSHPROC realFlush;
PFNGLFINISHPROC realFinish;

/* §41: the §40 state cache was reverted. It was the only change in
   the build that froze on a black INTRO1A title screen, so every
   state call is forwarded to vitaGL again exactly as in §39. The
   tracked values below remain only for diagnostics. */
void SetCapTracked(GLenum cap, bool on)
{
    switch (cap) {
    case GL_BLEND: glState.blend = on; break;
    case GL_DEPTH_TEST: glState.depthTest = on; break;
    case GL_CULL_FACE: glState.cullFace = on; break;
    case GL_STENCIL_TEST: glState.stencilTest = on; break;
    case GL_SCISSOR_TEST: glState.scissorTest = on; break;
    default: break;
    }
    if (on) realEnable(cap); else realDisable(cap);
}
void EnableTracked(GLenum cap) { SetCapTracked(cap, true); }
void DisableTracked(GLenum cap) { SetCapTracked(cap, false); }
void BlendFuncTracked(GLenum src, GLenum dst)
{
    glState.blendSrcRGB = glState.blendSrcA = src;
    glState.blendDstRGB = glState.blendDstA = dst;
    realBlendFunc(src, dst);
}
void BlendFuncSeparateTracked(GLenum srcRGB, GLenum dstRGB, GLenum srcA, GLenum dstA)
{
    glState.blendSrcRGB = srcRGB;
    glState.blendDstRGB = dstRGB;
    glState.blendSrcA = srcA;
    glState.blendDstA = dstA;
    realBlendFuncSeparate(srcRGB, dstRGB, srcA, dstA);
}
void DepthMaskTracked(GLboolean flag) {
    glState.depthMask = flag != GL_FALSE;
    realDepthMask(flag);
}
void DepthFuncTracked(GLenum func) {
    glState.depthFunc = func;
    realDepthFunc(func);
}
void ColorMaskTracked(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    glState.colorMask[0] = r != GL_FALSE;
    glState.colorMask[1] = g != GL_FALSE;
    glState.colorMask[2] = b != GL_FALSE;
    glState.colorMask[3] = a != GL_FALSE;
    realColorMask(r, g, b, a);
}
void CullFaceTracked(GLenum mode) {
    glState.cullFaceMode = mode;
    realCullFace(mode);
}
void FrontFaceTracked(GLenum mode) {
    glState.frontFace = mode;
    realFrontFace(mode);
}
void ClearColorTracked(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    glState.clearColor[0] = r;
    glState.clearColor[1] = g;
    glState.clearColor[2] = b;
    glState.clearColor[3] = a;
    realClearColor(r, g, b, a);
}
void ViewportTracked(GLint x, GLint y, GLsizei w, GLsizei h)
{
    glState.viewport[0] = x;
    glState.viewport[1] = y;
    glState.viewport[2] = w;
    glState.viewport[3] = h;
    realViewport(x, y, w, h);
}
void ClearTracked(GLbitfield mask)
{
    frameDirtySinceRead = true;
    realClear(mask);
    if (VitaTraceGameplay() && gameplayDrawLogged < 40)
        VitaLog("glstate: glClear mask=0x%x color=%.3f,%.3f,%.3f,%.3f depthTest=%d depthMask=%d "
                "colorMask=%d%d%d%d viewport=%d,%d %dx%d",
                (unsigned)mask, glState.clearColor[0], glState.clearColor[1],
                glState.clearColor[2], glState.clearColor[3],
                (int)glState.depthTest, (int)glState.depthMask,
                (int)glState.colorMask[0], (int)glState.colorMask[1],
                (int)glState.colorMask[2], (int)glState.colorMask[3],
                (int)glState.viewport[0], (int)glState.viewport[1],
                (int)glState.viewport[2], (int)glState.viewport[3]);
}

void ReadPixelsSynced(GLint x, GLint y, GLsizei width, GLsizei height,
                      GLenum format, GLenum type, GLvoid *pixels)
{
    if (frameDirtySinceRead) {
        frameDirtySinceRead = false;
        long long startedMs = NowMs();
        /* glFlush ends the GXM scene (the MSAA downscale into the
           surface glReadPixels memcpy's is queued there), glFinish
           waits for it: together they are the implicit sync desktop
           glReadPixels does and vitaGL's does not */
        if (realFlush)
            realFlush();
        if (realFinish)
            realFinish();
        readSyncTotal++;
        long long tookMs = NowMs() - startedMs;
        if (readSyncLogged < 8 || (tookMs > 50 && readSyncTotal % 30 == 0)) {
            readSyncLogged++;
            VitaLog("readpixels: sync #%d before read %d,%d %dx%d took=%lldms "
                    "(flush=%d finish=%d; once per copy, rows after this are unsynced)",
                    readSyncTotal, (int)x, (int)y, (int)width, (int)height, tookMs,
                    realFlush != NULL, realFinish != NULL);
        }
    }
    realReadPixels(x, y, width, height, format, type, pixels);
    /* framebuffer alpha of the first copies, sampled per row read:
       if the presented frame's alpha is not 255 the ghost could also
       be presentation blending, and this separates the two */
    static int alphaBatches;
    static long long alphaSum, alphaCount;
    static int alphaMin, alphaMax, alphaRows;
    if (pixels && format == GL_RGBA && type == GL_UNSIGNED_BYTE && width > 0 && height > 0 &&
        alphaBatches < 3) {
        const unsigned char *bytes = (const unsigned char *)pixels;
        if (alphaRows == 0) {
            alphaSum = 0;
            alphaCount = 0;
            alphaMin = 255;
            alphaMax = 0;
        }
        for (GLsizei i = 0; i < width * height; i++) {
            int a = bytes[i * 4 + 3];
            alphaSum += a;
            alphaCount++;
            if (a < alphaMin)
                alphaMin = a;
            if (a > alphaMax)
                alphaMax = a;
        }
        alphaRows += height;
        if (alphaRows >= 544) {
            alphaBatches++;
            VitaLog("readpixels: framebuffer alpha batch %d rows=%d min=%d max=%d mean=%.1f",
                    alphaBatches, alphaRows, alphaMin, alphaMax,
                    alphaCount ? (double)alphaSum / (double)alphaCount : 0.0);
            alphaRows = 0;
        }
    }
}

/* Buffer accounting (log 44 world spikes): nothing counted the VBO/IBO
   side of CDRAM, so "geometry buffers starved by streaming" was a guess
   from a cdramFree that reads 0 from boot in Vita3K. Track every
   buffer's live size (bind is O(1); the id table is only searched on
   upload/delete, never per draw), peak live bytes, upload/delete churn
   and glBufferData errors, and summarise every 20000 draws. If live
   buffers + textures stay well under CDRAM while spikes persist, the
   cause is not allocation exhaustion; if live/peak climbs with the
   streaming budget pinned at 79/80 MB, it is. Forwards every call
   unchanged. */
/* Deferred GL delete (approach crash suspect, NOTES 30): the render
   thread used to glDeleteBuffers/Textures the moment streaming evicted
   a model, while the GPU (triple buffering) could still be reading
   that VBO/texture for a frame already submitted -- vitaGL/GXM has no
   fence here to make that safe, and the approach is the churn peak
   (peds + viatura + uploads + evictions), which fits a 1-in-3 crash.
   Deletes are held 4 swaps (same clock as the cpu-vertex arena) and
   only then handed to vitaGL. Ids are not reused by us in between:
   gen creates fresh ids, and the texture pool ages its entries by
   the same swap count before reuse (RQES2Texture.cpp). */
unsigned int glSwapCount;
struct DeferredDelete { GLuint id; unsigned int dueSwap; bool texture; };
std::vector<DeferredDelete> deferredDeletes;
int deferredDeleteTotal;
/* Section 64 (safety package): quarantine for deferred deletes. A
   pending id must never be deleted twice (the second real delete
   could land after the name was recycled for a live object) and must
   never kill a name that gen handed out again before the real delete
   ran. Delete*Tracked dedupes against the pending list; Gen*Tracked
   cancels a pending entry whose id comes back from gen (the old GPU
   object leaks in that impossible case -- killing the live one is
   worse). Cancels/dedupes are counted in the gldefer summary. */
int deferredDeleteDeduped;
int deferredDeleteCancelled;
bool DeferredDeletePending(GLuint id, bool texture)
{
    for (const DeferredDelete &pending : deferredDeletes)
        if (pending.id == id && pending.texture == texture)
            return true;
    return false;
}
void CancelDeferredDelete(GLuint id, bool texture)
{
    for (size_t i = 0; i < deferredDeletes.size(); i++)
        if (deferredDeletes[i].id == id && deferredDeletes[i].texture == texture) {
            deferredDeletes[i] = deferredDeletes.back();
            deferredDeletes.pop_back();
            deferredDeleteCancelled++;
            if (deferredDeleteCancelled <= 20)
                VitaLog("gldefer: QUARANTINE gen returned pending-delete %s id=%u; "
                        "pending delete cancelled (cancels=%d)",
                        texture ? "texture" : "buffer", (unsigned)id, deferredDeleteCancelled);
            return;
        }
}
PFNGLBINDBUFFERPROC realBindBuffer;
PFNGLGENBUFFERSPROC realGenBuffers;
PFNGLDELETEBUFFERSPROC realDeleteBuffers;
PFNGLBUFFERDATAPROC realBufferData;
PFNGLBUFFERSUBDATAPROC realBufferSubData;
struct BufferShape { GLuint id; GLsizeiptr size; };
std::vector<BufferShape> bufferShapes;
GLuint boundArrayBuffer, boundElementBuffer, boundPixelUnpackBuffer;
long long bufferLiveBytes, bufferPeakBytes, bufferUploadBytes;
int bufferGenTotal, bufferDeleteTotal, bufferDataTotal, bufferErrorTotal, bufferErrorLogged;
long long bufferDrawsSinceSummary;

BufferShape *FindBufferShape(GLuint id)
{
    for (BufferShape &shape : bufferShapes)
        if (shape.id == id)
            return &shape;
    return NULL;
}
void BindBufferTracked(GLenum target, GLuint buffer)
{
    if (target == GL_ARRAY_BUFFER)
        boundArrayBuffer = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER)
        boundElementBuffer = buffer;
    else if (target == 0x88EC /* GL_PIXEL_UNPACK_BUFFER */)
        boundPixelUnpackBuffer = buffer;
    realBindBuffer(target, buffer);
}
void GenBuffersTracked(GLsizei n, GLuint *buffers)
{
    realGenBuffers(n, buffers);
    bufferGenTotal += n;
    for (GLsizei i = 0; i < n; i++)
        if (buffers[i])
            CancelDeferredDelete(buffers[i], false); /* section 64 quarantine */
    for (GLsizei i = 0; i < n; i++)
        if (!buffers[i] && bufferErrorLogged < 20) {
            bufferErrorLogged++;
            VitaLog("buffers: glGenBuffers returned id 0 (%d gens so far)", bufferGenTotal);
        }
}
void DeleteBuffersTracked(GLsizei n, const GLuint *buffers)
{
    for (GLsizei i = 0; i < n; i++) {
        if (BufferShape *shape = FindBufferShape(buffers[i])) {
            bufferLiveBytes -= shape->size;
            *shape = bufferShapes.back();
            bufferShapes.pop_back();
        }
        if (boundArrayBuffer == buffers[i])
            boundArrayBuffer = 0;
        if (boundElementBuffer == buffers[i])
            boundElementBuffer = 0;
        if (boundPixelUnpackBuffer == buffers[i])
            boundPixelUnpackBuffer = 0;
    }
    bufferDeleteTotal += n;
    for (GLsizei i = 0; i < n; i++)
        if (buffers[i]) {
            if (DeferredDeletePending(buffers[i], false)) {
                deferredDeleteDeduped++; /* section 64: never delete twice */
                continue;
            }
            deferredDeletes.push_back({buffers[i], glSwapCount + 4, false});
            deferredDeleteTotal++;
        }
}
void BufferDataTracked(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    GLuint id = target == GL_ARRAY_BUFFER ? boundArrayBuffer
                : target == GL_ELEMENT_ARRAY_BUFFER ? boundElementBuffer
                : target == 0x88EC ? boundPixelUnpackBuffer : 0;
    /* Drain any stale error first, so the error read after the upload
       is attributable to this glBufferData and not to an earlier call
       (same attribution fix the texture upload logger already has). */
    for (int i = 0; i < 8 && gtasa_gl.GetError(); i++) {}
    realBufferData(target, size, data, usage);
    bufferDataTotal++;
    bufferUploadBytes += size > 0 ? size : 0;
    if (id) {
        if (BufferShape *shape = FindBufferShape(id)) {
            bufferLiveBytes += size - shape->size;
            shape->size = size;
        } else {
            bufferShapes.push_back({id, size});
            bufferLiveBytes += size;
        }
        if (bufferLiveBytes > bufferPeakBytes)
            bufferPeakBytes = bufferLiveBytes;
    }
    GLenum error = gtasa_gl.GetError();
    if (error) {
        bufferErrorTotal++;
        if (bufferErrorLogged < 20) {
            bufferErrorLogged++;
            VitaLog("buffers: glBufferData target=0x%x id=%u size=%d usage=0x%x glError=0x%x "
                    "(live=%lldKB count=%u errors=%d)",
                    (unsigned)target, (unsigned)id, (int)size, (unsigned)usage,
                    (unsigned)error, bufferLiveBytes / 1024,
                    (unsigned)bufferShapes.size(), bufferErrorTotal);
        }
    }
}
void BufferSubDataTracked(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
    realBufferSubData(target, offset, size, data);
    bufferUploadBytes += size > 0 ? size : 0;
}
void BufferSummaryIfDue()
{
    if (++bufferDrawsSinceSummary < 20000)
        return;
    bufferDrawsSinceSummary = 0;
    VitaLog("buffers: live=%lldKB peak=%lldKB count=%u gen=%d del=%d data=%d "
            "uploadTotal=%lldMB errors=%d",
            bufferLiveBytes / 1024, bufferPeakBytes / 1024,
            (unsigned)bufferShapes.size(), bufferGenTotal, bufferDeleteTotal,
            bufferDataTotal, bufferUploadBytes / (1024 * 1024), bufferErrorTotal);
}

void LogDraw(const char *what, GLenum mode, GLint count)
{
    /* vitaGL 2021 does not answer GL_CURRENT_PROGRAM: the query itself
       generated the GL_INVALID_ENUM (0x500) every logged draw showed,
       with program stuck at 0. Track glUseProgram instead. */
    if (VitaTraceGameplay()) {
        gameplayDrawTotal++;
        if (gameplayDrawLogged < 40) {
            gameplayDrawLogged++;
            VitaLog("draw: gameplay %s #%lld mode=0x%x count=%d program=%u blend=%d "
                    "src=0x%x dst=0x%x srcA=0x%x dstA=0x%x depthTest=%d depthMask=%d "
                    "depthFunc=0x%x cull=%d/0x%x front=0x%x stencil=%d scissor=%d "
                    "colorMask=%d%d%d%d glError=0x%x",
                    what, gameplayDrawTotal, (unsigned)mode, (int)count,
                    (unsigned)currentProgram, (int)glState.blend,
                    (unsigned)glState.blendSrcRGB, (unsigned)glState.blendDstRGB,
                    (unsigned)glState.blendSrcA, (unsigned)glState.blendDstA,
                    (int)glState.depthTest, (int)glState.depthMask,
                    (unsigned)glState.depthFunc, (int)glState.cullFace,
                    (unsigned)glState.cullFaceMode, (unsigned)glState.frontFace,
                    (int)glState.stencilTest, (int)glState.scissorTest,
                    (int)glState.colorMask[0], (int)glState.colorMask[1],
                    (int)glState.colorMask[2], (int)glState.colorMask[3],
                    (unsigned)gtasa_gl.GetError());
            return;
        }
    }
    if (drawLogged >= 8)
        return;
    drawLogged++;
    GLenum error = gtasa_gl.GetError();
    VitaLog("draw: %s #%d count=%d program=%d glError=0x%x (compileFailed=%d linkFailed=%d)",
            what, drawLogged, (int)count, (int)currentProgram, (unsigned)error,
            compileFailed, linkFailed);
}

void DrawArraysLogged(GLenum mode, GLint first, GLsizei count)
{
    VitaTraceAdd(VT_DRAW, 1);
    VitaTraceAdd(VT_DRAW_VERTS, (int)count);
    frameDirtySinceRead = true;
    realDrawArrays(mode, first, count);
    BufferSummaryIfDue();
    LogDraw("glDrawArrays", mode, count);
}

void DrawElementsLogged(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    VitaTraceAdd(VT_DRAW, 1);
    VitaTraceAdd(VT_DRAW_VERTS, (int)count);
    frameDirtySinceRead = true;
    realDrawElements(mode, count, type, indices);
    BufferSummaryIfDue();
    LogDraw("glDrawElements", mode, count);
}

/* Texture uploads (2026-12-20): DXT goes native to vitaGL (UBC1/2/3
   in GXM), so a glitch/crash under streaming load is either the
   upload itself, CDRAM pressure, or a bad mip shape. Count every
   upload by format/size; in gameplay also log each upload with its
   glError and duration, throttled to the first 40 and any slow
   (>20 ms) or errored one after that, so a cutscene's new textures
   are named without flooding the log in normal streaming. */
PFNGLTEXIMAGE2DPROC realTexImage2D;
PFNGLCOMPRESSEDTEXIMAGE2DPROC realCompressedTexImage2D;
PFNGLTEXSUBIMAGE2DPROC realTexSubImage2D;
PFNGLCOMPRESSEDTEXSUBIMAGE2DPROC realCompressedTexSubImage2D;
PFNGLBINDTEXTUREPROC realBindTexture;
PFNGLDELETETEXTURESPROC realDeleteTextures;
int texLoggedInGame, texUploadTotal, texDxtTotal, texAnomalyTotal, texReuseTotal;
long long texBytesTotal;
/* Storage reuse (log 33): CPostEffects re-uploads its 1024x1024 RGBA
   front-buffer copy every frame through glTexImage2D, and vitaGL
   reallocates the texture's CDRAM storage on each call. At 12-15 FPS
   that is ~60 MB/s of CDRAM churn beside streaming; when an allocation
   fails or lags, geometry drawn from starved buffers stretches into
   the giant dark polygons in the taxi-approach photos and the scene
   then hangs. Remember each texture level's allocated shape and turn
   a same-shape re-upload into glTexSubImage2D, which reuses storage. */
struct TexShape { GLuint id; GLint level; GLsizei w, h; GLenum format; GLenum type; bool compressed; };
TexShape texShapes[64];
int texShapeNext;
GLuint boundTexture2D;
void BindTextureTracked(GLenum target, GLuint texture)
{
    if (target == GL_TEXTURE_2D)
        boundTexture2D = texture;
    realBindTexture(target, texture);
}
PFNGLGENTEXTURESPROC realGenTextures;
void GenTexturesTracked(GLsizei n, GLuint *textures)
{
    realGenTextures(n, textures);
    for (GLsizei i = 0; i < n; i++)
        if (textures[i])
            CancelDeferredDelete(textures[i], true); /* section 64 quarantine */
}
void DeleteTexturesTracked(GLsizei n, const GLuint *textures)
{
    for (GLsizei i = 0; i < n; i++) {
        for (TexShape &shape : texShapes)
            if (shape.id == textures[i])
                shape.id = 0;
        if (boundTexture2D == textures[i])
            boundTexture2D = 0; /* section 64: no stale bound id */
        if (textures[i]) {
            if (DeferredDeletePending(textures[i], true)) {
                deferredDeleteDeduped++; /* section 64: never delete twice */
                continue;
            }
            deferredDeletes.push_back({textures[i], glSwapCount + 4, true});
            deferredDeleteTotal++;
        }
    }
}
void ProcessDeferredDeletes()
{
    glSwapCount++;
    for (size_t i = 0; i < deferredDeletes.size();) {
        if ((int)(glSwapCount - deferredDeletes[i].dueSwap) >= 0) {
            GLuint id = deferredDeletes[i].id;
            if (deferredDeletes[i].texture) {
                if (realDeleteTextures)
                    realDeleteTextures(1, &id);
            } else if (realDeleteBuffers)
                realDeleteBuffers(1, &id);
            deferredDeletes[i] = deferredDeletes.back();
            deferredDeletes.pop_back();
        } else
            i++;
    }
    if (glSwapCount % 1800 == 0)
        VitaLog("gldefer: swaps=%u deferredTotal=%d pending=%u deduped=%d quarantineCancels=%d",
                glSwapCount, deferredDeleteTotal,
                (unsigned)deferredDeletes.size(), deferredDeleteDeduped,
                deferredDeleteCancelled);
}
bool TexShapeMatches(GLint level, GLsizei w, GLsizei h, GLenum format, GLenum type, bool compressed)
{
    if (!boundTexture2D)
        return false;
    for (TexShape &shape : texShapes)
        if (shape.id == boundTexture2D && shape.level == level && shape.w == w && shape.h == h &&
            shape.format == format && shape.type == type && shape.compressed == compressed)
            return true;
    return false;
}
void TexShapeRemember(GLint level, GLsizei w, GLsizei h, GLenum format, GLenum type, bool compressed)
{
    if (!boundTexture2D)
        return;
    for (TexShape &shape : texShapes)
        if (shape.id == boundTexture2D && shape.level == level) {
            shape = {boundTexture2D, level, w, h, format, type, compressed};
            return;
        }
    texShapes[texShapeNext] = {boundTexture2D, level, w, h, format, type, compressed};
    texShapeNext = (texShapeNext + 1) % 64;
}

const char *TexFormatName(GLenum format)
{
    switch (format) {
    case 0x83F0: return "DXT1/UBC1";
    case 0x83F1: return "DXT1A/UBC1";
    case 0x83F2: return "DXT3/UBC2";
    case 0x83F3: return "DXT5/UBC3";
    case 0x8C92: return "ATC_RGB";
    case 0x8C93: return "ATC_RGBA_EXPLICIT";
    case 0x8C94: return "ATC_RGBA_INTERP";
    case GL_RGBA: return "RGBA";
    case GL_RGB: return "RGB";
    case GL_LUMINANCE: return "L8";
    case GL_LUMINANCE_ALPHA: return "LA88";
    default: return "other";
    }
}

/* Expected DXT mip bytes (4x4 blocks): vitaGL's swizzle reads exactly
   this much from the caller's buffer and never checks imageSize, so a
   short upload is an out-of-bounds read (glitch/crash, timing
   dependent) and a long one means the queue's size disagrees with the
   texture's. Name it here instead of guessing from a screenshot. */
GLsizei ExpectedDxtBytes(GLenum format, GLsizei width, GLsizei height)
{
    GLsizei blocksX = (width + 3) / 4, blocksY = (height + 3) / 4;
    if (blocksX < 1) blocksX = 1;
    if (blocksY < 1) blocksY = 1;
    return blocksX * blocksY * (format == 0x83F0 || format == 0x83F1 || format == 0x8C92 ? 8 : 16);
}

void LogTexUpload(const char *what, GLenum format, GLint level, GLsizei width,
                  GLsizei height, GLsizei bytes, long long startedMs, bool dxt)
{
    texUploadTotal++;
    if (dxt)
        texDxtTotal++;
    texBytesTotal += bytes > 0 ? bytes : 0;
    long long tookMs = NowMs() - startedMs;
    GLenum error = gtasa_gl.GetError();
    bool npot = width > 0 && height > 0 &&
                ((width & (width - 1)) != 0 || (height & (height - 1)) != 0);
    GLsizei expected = dxt ? ExpectedDxtBytes(format, width, height) : bytes;
    bool anomaly = npot || (dxt && bytes != expected) ||
                   width <= 0 || height <= 0 || width > 2048 || height > 2048;
    if (anomaly)
        texAnomalyTotal++;
    bool slow = tookMs > 20;
    if (error || slow || (anomaly && texAnomalyTotal <= 4)  /* section 60: NPOT intro uploads logged 64 synced writes into the first seconds; first few still name the shape */ ||
        (VitaTraceGameplay() && texLoggedInGame < 40)) {
        if (VitaTraceGameplay())
            texLoggedInGame++;
        VitaLog("tex: %s %s format=0x%x level=%d %dx%d %dB expected=%dB%s "
                "glError=0x%x took=%lldms (uploads=%d dxt=%d anomalies=%d totalMB=%lld)",
                what, TexFormatName(format), (unsigned)format, (int)level,
                (int)width, (int)height, (int)bytes, (int)expected,
                npot ? " NPOT" : "", (unsigned)error, tookMs,
                texUploadTotal, texDxtTotal, texAnomalyTotal,
                texBytesTotal / (1024 * 1024));
    }
}

void TexImage2DLogged(GLenum target, GLint level, GLint internalformat, GLsizei width,
                      GLsizei height, GLint border, GLenum format, GLenum type,
                      const void *pixels)
{
    unsigned long long perf69StartUs = VitaPerfNowUs();
    struct Perf69Guard { unsigned long long t; ~Perf69Guard() { VitaPerfAddUs(VP_TEXUP_GFX, (unsigned int)(VitaPerfNowUs() - t)); } } perf69Guard = {perf69StartUs};
    long long startedMs = NowMs();
    (void)gtasa_gl.GetError(); /* attribute errors to this upload, not a stale one */
    if (pixels && target == GL_TEXTURE_2D && realTexSubImage2D &&
        TexShapeMatches(level, width, height, format, type, false)) {
        realTexSubImage2D(target, level, 0, 0, width, height, format, type, pixels);
        texReuseTotal++;
    } else {
        realTexImage2D(target, level, internalformat, width, height, border, format, type, pixels);
        if (target == GL_TEXTURE_2D)
            TexShapeRemember(level, width, height, format, type, false);
    }
    int bytesPerPixel = type == GL_UNSIGNED_BYTE ? (format == GL_RGBA ? 4 : format == GL_RGB ? 3 : 1) : 2;
    GLsizei bytes = pixels ? width * height * bytesPerPixel : 0;
    VitaTraceAdd(VT_TEX_UPLOAD, 1);
    VitaTraceAdd(VT_TEX_KB, (int)(bytes / 1024));
    LogTexUpload("glTexImage2D", (GLenum)internalformat, level, width, height, bytes, startedMs, false);
}

void CompressedTexImage2DLogged(GLenum target, GLint level, GLenum internalformat,
                                GLsizei width, GLsizei height, GLint border,
                                GLsizei imageSize, const void *data)
{
    unsigned long long perf69StartUs = VitaPerfNowUs();
    struct Perf69Guard { unsigned long long t; ~Perf69Guard() { VitaPerfAddUs(VP_TEXUP_GFX, (unsigned int)(VitaPerfNowUs() - t)); } } perf69Guard = {perf69StartUs};
    long long startedMs = NowMs();
    (void)gtasa_gl.GetError();
    if (data && target == GL_TEXTURE_2D && realCompressedTexSubImage2D &&
        TexShapeMatches(level, width, height, internalformat, 0, true)) {
        realCompressedTexSubImage2D(target, level, 0, 0, width, height, internalformat, imageSize, data);
        texReuseTotal++;
    } else {
        realCompressedTexImage2D(target, level, internalformat, width, height, border, imageSize, data);
        if (target == GL_TEXTURE_2D)
            TexShapeRemember(level, width, height, internalformat, 0, true);
    }
    VitaTraceAdd(VT_TEX_UPLOAD, 1);
    VitaTraceAdd(VT_TEX_KB, (int)(imageSize / 1024));
    VitaTraceAdd(VT_TEX_DXT, 1);
    LogTexUpload("glCompressedTexImage2D(DXT)", internalformat, level, width, height,
                 imageSize, startedMs, true);
}
}  // namespace

extern "C" void VitaGlSwapTick(void) { ProcessDeferredDeletes(); }
extern "C" unsigned int VitaGlSwapCount(void) { return glSwapCount; }

bool PortLoadGL(void *(*getProcAddress)(const char *), bool desktop)
{
    (void)desktop; /* vitaGL is ES, never desktop GL */
    procAddress = getProcAddress;
    GladGLContext next = {};
    int version = gladLoadGLES2ContextUserPtr(&next, Load, NULL);
    if (!version || !next.ES_VERSION_2_0) {
        VitaLog("glad: vitaGL did not load as ES 2.0 (version %d)", version);
        memset(&gtasa_gl, 0, sizeof(gtasa_gl));
        return false;
    }
    /* ES 2.0 only, whatever the version string said (see the top) */
    next.ES_VERSION_3_0 = next.ES_VERSION_3_1 = next.ES_VERSION_3_2 = 0;
    next.VERSION_3_0 = 0;
    gtasa_gl = next;
    /* DXT stays native by default: vitaGL 2021 maps DXT1/3/5 straight
       to GXM UBC1/UBC2/UBC3 (source/textures.c), i.e. the SGX543 does
       decode BC1-3 in hardware, and s3tc=1 in the log is honest.
       Turning it off would make DXTTextureSwizzler decompress every
       texture to 565/4444 (2-4x the GPU bytes, plus CPU per upload)
       under exactly the streaming load that already stalls, so it is
       an A/B experiment only: cache/dxt.off clears the caps before
       RQES2Misc reads them (RQC_DXT off, STF_UNC decompression), to
       prove or clear the native path on the same cutscene. */
    /* vitaGL advertises AMD ATC, but GXM has no ATC (Adreno format):
       RQES2Texture then converts every DXT texture to ATC in place
       (DXT1A into a fresh double-size block) and uploads 0x8c92/93,
       bypassing the native UBC1/2/3 path entirely (log 33: 2728
       "anomalies", all ATC). Clear the cap so DXT stays DXT. */
    if (gtasa_gl.AMD_compressed_ATC_texture) {
        gtasa_gl.AMD_compressed_ATC_texture = 0;
        VitaLog("glad: AMD ATC cap cleared (GXM has no ATC; DXT native UBC)");
    }
    {
        FILE *dxtOff = fopen(VITA_CACHE_DIR "/dxt.off", "rb");
        if (dxtOff) {
            fclose(dxtOff);
            gtasa_gl.EXT_texture_compression_s3tc = 0;
            gtasa_gl.EXT_texture_compression_dxt1 = 0;
            VitaLog("glad: cache/dxt.off exists, DXT caps cleared for A/B "
                    "(CPU decompress to 565/4444, expect more memory/stalls)");
        } else {
            VitaLog("glad: DXT native on (GXM UBC1/2/3); create %s/dxt.off for the A/B off run",
                    VITA_CACHE_DIR);
        }
    }
    /* vitaGL 2021 has no glPixelStorei/f: install the shim so the table
       is complete and the context is not marked failed over a function
       the renderer never calls */
    if (!gtasa_gl.PixelStorei) {
        gtasa_gl.PixelStorei = PixelStoreiShim;
        VitaLog("glad: glPixelStorei missing in vitaGL, shim installed");
    }
    if (!gtasa_gl.PixelStoref)
        gtasa_gl.PixelStoref = PixelStorefShim;
    /* logging/cache wrappers around compile/link/draw (originals kept);
       glShaderBinary is the cache's way in, not wrapped itself */
    realCompileShader = gtasa_gl.CompileShader;
    realShaderBinary = gtasa_gl.ShaderBinary;
    realDeleteShader = gtasa_gl.DeleteShader;
    realLinkProgram = gtasa_gl.LinkProgram;
    realDrawArrays = gtasa_gl.DrawArrays;
    realDrawElements = gtasa_gl.DrawElements;
    realTexImage2D = gtasa_gl.TexImage2D;
    realCompressedTexImage2D = gtasa_gl.CompressedTexImage2D;
    realTexSubImage2D = gtasa_gl.TexSubImage2D;
    realCompressedTexSubImage2D = gtasa_gl.CompressedTexSubImage2D;
    realBindTexture = gtasa_gl.BindTexture;
    realDeleteTextures = gtasa_gl.DeleteTextures;
    realGenTextures = gtasa_gl.GenTextures;
    if (realGenTextures)
        gtasa_gl.GenTextures = GenTexturesTracked; /* section 64 quarantine */
    if (realBindTexture)
        gtasa_gl.BindTexture = BindTextureTracked;
    if (realDeleteTextures)
        gtasa_gl.DeleteTextures = DeleteTexturesTracked;
    /* buffer accounting wrappers (see BufferSummaryIfDue above) */
    realBindBuffer = gtasa_gl.BindBuffer;
    realGenBuffers = gtasa_gl.GenBuffers;
    realDeleteBuffers = gtasa_gl.DeleteBuffers;
    realBufferData = gtasa_gl.BufferData;
    realBufferSubData = gtasa_gl.BufferSubData;
    if (realBindBuffer)
        gtasa_gl.BindBuffer = BindBufferTracked;
    if (realGenBuffers)
        gtasa_gl.GenBuffers = GenBuffersTracked;
    if (realDeleteBuffers)
        gtasa_gl.DeleteBuffers = DeleteBuffersTracked;
    if (realBufferData)
        gtasa_gl.BufferData = BufferDataTracked;
    if (realBufferSubData)
        gtasa_gl.BufferSubData = BufferSubDataTracked;
    realUseProgram = gtasa_gl.UseProgram;
    /* state tracking + readback sync (see TrackedGLState above) */
    realEnable = gtasa_gl.Enable;
    realDisable = gtasa_gl.Disable;
    realBlendFunc = gtasa_gl.BlendFunc;
    realBlendFuncSeparate = gtasa_gl.BlendFuncSeparate;
    realDepthMask = gtasa_gl.DepthMask;
    realDepthFunc = gtasa_gl.DepthFunc;
    realColorMask = gtasa_gl.ColorMask;
    realCullFace = gtasa_gl.CullFace;
    realFrontFace = gtasa_gl.FrontFace;
    realClear = gtasa_gl.Clear;
    realClearColor = gtasa_gl.ClearColor;
    realViewport = gtasa_gl.Viewport;
    realReadPixels = gtasa_gl.ReadPixels;
    realFlush = gtasa_gl.Flush;
    realFinish = gtasa_gl.Finish;
    if (realEnable)
        gtasa_gl.Enable = EnableTracked;
    if (realDisable)
        gtasa_gl.Disable = DisableTracked;
    if (realBlendFunc)
        gtasa_gl.BlendFunc = BlendFuncTracked;
    if (realBlendFuncSeparate)
        gtasa_gl.BlendFuncSeparate = BlendFuncSeparateTracked;
    if (realDepthMask)
        gtasa_gl.DepthMask = DepthMaskTracked;
    if (realDepthFunc)
        gtasa_gl.DepthFunc = DepthFuncTracked;
    if (realColorMask)
        gtasa_gl.ColorMask = ColorMaskTracked;
    if (realCullFace)
        gtasa_gl.CullFace = CullFaceTracked;
    if (realFrontFace)
        gtasa_gl.FrontFace = FrontFaceTracked;
    if (realClear)
        gtasa_gl.Clear = ClearTracked;
    if (realClearColor)
        gtasa_gl.ClearColor = ClearColorTracked;
    if (realViewport)
        gtasa_gl.Viewport = ViewportTracked;
    if (realReadPixels)
        gtasa_gl.ReadPixels = ReadPixelsSynced;
    VitaLog("glad: readback sync %s (glFlush=%d glFinish=%d before first glReadPixels "
            "after draws; vitaGL glReadPixels itself does not sync)",
            realReadPixels && (realFlush || realFinish) ? "on" : "UNAVAILABLE",
            realFlush != NULL, realFinish != NULL);
    if (realCompileShader)
        gtasa_gl.CompileShader = CompileShaderLogged;
    if (realDeleteShader)
        gtasa_gl.DeleteShader = DeleteShaderLogged;
    if (realLinkProgram)
        gtasa_gl.LinkProgram = LinkProgramLogged;
    if (realDrawArrays)
        gtasa_gl.DrawArrays = DrawArraysLogged;
    if (realDrawElements)
        gtasa_gl.DrawElements = DrawElementsLogged;
    if (realUseProgram)
        gtasa_gl.UseProgram = UseProgramLogged;
    if (realTexImage2D)
        gtasa_gl.TexImage2D = TexImage2DLogged;
    if (realCompressedTexImage2D)
        gtasa_gl.CompressedTexImage2D = CompressedTexImage2DLogged;
    int missing = 0;
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++)
        if (!getProcAddress(required[i])) {
            VitaLog("glad: vitaGL lacks %s (required)", required[i]);
            missing++;
        }
    VitaLog("glad: ES 2.0 table loaded from vitaGL, %d required entry points missing, "
            "extensions: s3tc=%d aniso=%d etc1=%d depth24=%d packed_depth_stencil=%d qcom_alpha=%d",
            missing, (int)gtasa_gl.EXT_texture_compression_s3tc, (int)gtasa_gl.EXT_texture_filter_anisotropic,
            (int)gtasa_gl.OES_compressed_ETC1_RGB8_texture, (int)gtasa_gl.OES_depth24,
            (int)gtasa_gl.OES_packed_depth_stencil, (int)gtasa_gl.QCOM_alpha_test);
    return missing == 0;
}

void PortGLShaderSource(GLuint shader, GLsizei count, const GLchar *const *strings, const GLint *lengths)
{
    /* concatenate, translate GLSL -> Cg, and keep the Cg pending for
       the compile wrapper, which either loads the cached GXP or hands
       vitaGL the Cg and compiles it (see the top). The first few
       sources are logged so a compile failure in the log can be
       matched to what was actually compiled. */
    std::string source;
    for (GLsizei i = 0; i < count; i++) {
        if (!strings[i])
            continue;
        if (lengths && lengths[i] >= 0)
            source.append(strings[i], (size_t)lengths[i]);
        else
            source += strings[i];
    }
    GLint type = 0;
    if (gtasa_gl.GetShaderiv)
        gtasa_gl.GetShaderiv(shader, GL_SHADER_TYPE, &type);
    bool fragment = type == GL_FRAGMENT_SHADER;
    std::string translated = TranslateGLSL(source, fragment);
    static int logged;
    if (logged < 4) {
        logged++;
        VitaLog("shader: source %d (%s), %u bytes GLSL -> %u bytes Cg:\n%.600s",
                logged, fragment ? "fragment" : "vertex", (unsigned)source.size(),
                (unsigned)translated.size(),
                translated.empty() ? source.c_str() : translated.c_str());
    }
    if (translated.empty() || translated.size() > kShaderCacheMaxSource) {
        /* not cacheable: vitaGL gets the source now, as before, and
           the compile wrapper finds nothing pending */
        if (translated.empty())
            VitaLog("shader: translation failed, passing GLSL through unchanged (%u bytes)",
                    (unsigned)source.size());
        else
            VitaLog("shader: %u bytes Cg is over the cache limit, compiling uncached",
                    (unsigned)translated.size());
        const GLchar *cg = translated.empty() ? NULL : translated.c_str();
        GLint cgLength = (GLint)translated.size();
        if (cg)
            glShaderSource(shader, 1, &cg, &cgLength);
        else
            glShaderSource(shader, count, strings, lengths);
        return;
    }
    PendingShader pending;
    pending.shader = shader;
    pending.fragment = fragment;
    pending.cg = translated;
    pending.key = ShaderKey(pending.cg, fragment, &pending.sourceHash);
    for (size_t i = 0; i < pendingShaders.size(); i++)
        if (pendingShaders[i].shader == shader) {
            pendingShaders[i] = pending;
            return;
        }
    pendingShaders.push_back(pending);
}
