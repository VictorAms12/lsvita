/* Branch sceGxm shader unit (Victor, 2026-12-26): the GLSL ES 1.00 -> Cg
   translator and the vitaShaRK compile + on-disk GXP cache from
   glad_vita.cpp, extracted so the sceGxm renderer can compile shaders
   without GL/glad/vitaGL. Only compiled into the GTASA_VITA_SCEGXM
   variant; the playable vitaGL build keeps using glad_vita.cpp's copy.
   The two translators must stay in step: a fix in one belongs in the
   other, or the branches silently diverge.

   Why translation at all: SceShaccCg (through vitaShaRK) takes Cg, not
   GLSL. The translator emits the same shape the proven Android loader's
   shader generator does (opengl_patch.c): attributes/uniforms/varyings
   become main() parameters with semantics, gl_FragColor becomes the
   fragment return, texture2D/mix become tex2D/lerp, vec/mat types
   become float types, lowp/mediump become half. Matrix products flip
   operand order (GLSL M*v is Cg mul(v, M) with the same memory layout).

   Cache: the very same cache the vitaGL build uses --
   cache/shaders-gxp-v2/<key>.gxp, same key (translated Cg + type +
   translator/options version), same 48-byte-header file format -- so a
   shader compiled by either branch is a hit for the other, and a warm
   cache from the playable build makes this branch's first boot fast.
   The compiler options are part of the key and must stay the ones
   window_vita.cpp configures vitaGL with (SHARK_OPT_UNSAFE +
   fastmath/fastprecision/fastint), or the two branches would produce
   different GXPs under one key. Each file carries the source length, a
   second source hash and a payload hash, and the payload is checked
   with sceGxmProgramCheck/GetSize/GetType before it is handed out; a
   rejected file is deleted and recompiled. Creating cache/shaders.off
   turns the cache off (every shader compiles through vitaShaRK).
   Cache failure of any kind never fails the compile: it falls through
   to compiling directly.

   vitaShaRK's size argument is IN/OUT (disassembly of the 2021
   libvitashark.a: shark_input.size = *size before compiling): the
   caller sets *size to the Cg source length and gets the GXP size
   back. Passing 0 was the v1 cache bug in glad_vita.cpp: the compiler
   saw an empty source, refused everything, and that failed compile
   poisoned SceShaccCg for the rest of the process (the 2021
   vitaShaRK keeps the compile output in a local that shadows the
   global shark_clear_output destroys, so a failed output is never
   cleared). Hence the anti-poison rules, same as glad_vita.cpp: set
   the size, and on ANY vitaShaRK refusal disable shark compiles for
   the session and reset the compiler (shark_end + shark_init, bounded
   budget). The difference from glad_vita.cpp: there is no vitaGL
   fallback compile here, so after a refusal later cache misses fail
   (logged) while cache hits keep loading -- one bad shader must not
   take the cached ones down with it, and retrying the refused source
   on the reset compiler would only re-poison it. */
#include "vita_posix.h"
#include "include/gxm_shader.h"

/* shark_compile_shader_extended + SceGxmProgram checks; vitashark.h
   pulls psp2/gxm.h only */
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
   like glad_vita.cpp and settings.cpp */
#undef fopen
#undef mkdir

/* newlib's time.h gates clock_gettime/CLOCK_MONOTONIC away on the Vita;
   gtasa_vita_compat.h (force-included by the build flags) declares
   them, and this guarded copy (same values) keeps the unit compiling
   even if it is ever wired into a target without those flags */
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC ((clockid_t)4)
extern "C" int clock_gettime(clockid_t clock_id, struct timespec *tp);
#endif

namespace {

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
/* Identical constants to glad_vita.cpp's cache: same key version, same
   folder, same file format, so both branches share entries. Bump them
   in both files together, never in one alone. */
const char *const kShaderCacheKeyVersion =
    "gtasa-vita-gxp-cache-2 translator=1 opt=unsafe fastmath=1 fastprecision=1 fastint=1";
const char *const kShaderCacheDirName = "shaders-gxp-v2";
const uint32_t kShaderCacheFileVersion = 2;
const size_t kShaderCacheHeaderSize = 48;
const size_t kShaderCacheMaxSource = 256 * 1024;
const size_t kShaderCacheMaxPayload = 1024 * 1024;
const size_t kShaderCacheMaxMemory = 4 * 1024 * 1024; /* disk cache stays, RAM copy capped */

int cacheHits, cacheMisses, cacheStored, cacheRejected, cacheFailures;
bool cacheChecked, cacheOn, cacheStoreFailedLogged;
/* after the first vitaShaRK refusal no more shark compiles this
   session: disk/memory hits still load, misses fail (see the top) */
bool cacheSharkDisabled;
bool sharkOnline;
int compilerResets;
bool firstShaderErrorLogged;
/* diagnostics from the last shark compile (shark_install_log_cb): the
   only compiler message there is */
std::string sharkDiagnostics;
std::string cacheDir;
/* whether sceGxmProgramCheck/GetSize/GetType agree with a GXP shark
   just produced: 0 unknown, 1 yes, -1 no (then hashes alone decide,
   so a stubbed check in an emulator cannot reject every entry) */
int gxpCheckTrusted;

struct ShaderJob {
    bool fragment;
    std::string cg;
    uint64_t key;
    uint64_t sourceHash;
};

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
    /* a real folder on ux0:; the environment override is for host
       tests of this file, the Vita has no environment to set it in */
    const char *override = getenv("GTASA_VITA_SHADER_CACHE_DIR");
    std::string base = override && override[0] ? override : VITA_CACHE_DIR;
    FILE *off = fopen((base + "/shaders.off").c_str(), "rb");
    if (off) {
        fclose(off);
        VitaLog("scegxm: shader cache off, %s/shaders.off exists (compiling every shader)",
                base.c_str());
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
        VitaLog("scegxm: shader cache off, %s is not writable (compiling every shader)",
                cacheDir.c_str());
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
    VitaLog("scegxm: shader cache on, %s (shared with the vitaGL build; key: Cg + type + "
            "translator/options version; create %s/shaders.off to disable%s)",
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
        VitaLog("scegxm: sceGxmProgramCheck/GetSize/GetType disagree with a fresh GXP "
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
   (remove first: rename over an existing file fails on the Vita), so
   a crash mid-store never leaves half a file under the real name. */
bool StoreCachedBinary(const ShaderJob &job, const std::string &bytes)
{
    std::string file(kShaderCacheHeaderSize, '\0');
    memcpy(&file[0], "GSGX", 4);
    PutU32(file, 4, kShaderCacheFileVersion);
    PutU32(file, 8, job.fragment ? 1 : 0);
    PutU32(file, 12, (uint32_t)job.cg.size());
    PutU64(file, 16, job.key);
    PutU64(file, 24, job.sourceHash);
    PutU32(file, 32, (uint32_t)bytes.size());
    PutU64(file, 40, Hash64(bytes.data(), bytes.size(), 14695981039346656037ull));
    file += bytes;
    std::string path = CachePath(job.key, ".gxp");
    std::string temporary = CachePath(job.key, ".tmp");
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
            VitaLog("scegxm: could not store %s (further store failures not logged)",
                    path.c_str());
        }
        return false;
    }
    cacheStored++;
    return true;
}

bool LoadCachedBinary(const ShaderJob &job, std::string &bytes)
{
    std::string path = CachePath(job.key, ".gxp");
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
                 GetU32(file, 8) == (job.fragment ? 1u : 0u) &&
                 GetU32(file, 12) == job.cg.size() && GetU64(file, 16) == job.key &&
                 GetU64(file, 24) == job.sourceHash &&
                 GetU32(file, 32) == file.size() - kShaderCacheHeaderSize;
    if (valid) {
        bytes.assign(file.data() + kShaderCacheHeaderSize, file.size() - kShaderCacheHeaderSize);
        valid = GetU64(file, 40) ==
                    Hash64(bytes.data(), bytes.size(), 14695981039346656037ull) &&
                ValidateGxp(bytes, job.fragment, false);
    }
    if (!valid) {
        cacheRejected++;
        if (cacheRejected <= 4)
            VitaLog("scegxm: rejecting cached %s (%s), deleting and recompiling",
                    path.c_str(),
                    !read ? "unreadable/short/oversized file" :
                    memcmp(file.data(), "GSGX", 4) != 0 ? "bad magic" :
                    GetU32(file, 4) != kShaderCacheFileVersion ? "old format version" :
                    GetU32(file, 8) != (job.fragment ? 1u : 0u) ? "wrong shader type" :
                    GetU32(file, 12) != job.cg.size() ||
                    GetU64(file, 16) != job.key ||
                    GetU64(file, 24) != job.sourceHash ? "source hash mismatch" :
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
    /* the same start vitaGL's glCompileShader does: shark_init is
       idempotent, so a later start is a no-op */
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
    VitaLog("scegxm: vitaShaRK %s (shark_init rc=%d)",
            state > 0 ? "online" : "unavailable, only cached shaders will load", rc);
    return state > 0;
}

/* A failed SceShaccCg compile poisons the compiler for the process
   (see the top): unload and reload libshacccg so the compiler is
   clean again even though shark compiles stay disabled this session
   (a later unit, or the next start, inherits a working compiler).
   Bounded: resets are for the failure transition, not a loop. */
bool ResetShaderCompiler(const char *why)
{
    if (compilerResets >= 3) {
        VitaLog("scegxm: compiler reset budget spent, not resetting again (%s)", why);
        return false;
    }
    compilerResets++;
    shark_end();
    sharkOnline = false;
    int rc = 0;
    bool ok = StartShark(&rc);
    VitaLog("scegxm: reset SceShaccCg compiler #%d (%s): shark_end + shark_init rc=%d, %s",
            compilerResets, why, rc,
            ok ? "online again" : "FAILED to restart");
    return ok;
}

void LogFirstShaderError(const char *what, const ShaderJob &job)
{
    if (firstShaderErrorLogged)
        return;
    firstShaderErrorLogged = true;
    VitaLog("scegxm: FIRST ERROR: %s (%s shader, key=%08x%08x, %u bytes Cg). "
            "Compiler diagnostics: %sTranslated Cg source:\n%.1200s",
            what, job.fragment ? "fragment" : "vertex",
            (unsigned)(job.key >> 32), (unsigned)job.key,
            (unsigned)job.cg.size(),
            sharkDiagnostics.empty() ? "(none captured)\n" : sharkDiagnostics.c_str(),
            job.cg.c_str());
}

/* Compile a miss through vitaShaRK, cache the GXP, return its bytes.
   Any refusal disables shark compiles for the session and resets the
   compiler first (see the top): one bad compile must not take every
   later shader, cached or not, down with it. */
bool CompileAndCache(const ShaderJob &job, std::string &bytes)
{
    if (cacheSharkDisabled) {
        VitaLog("scegxm: %s shader key=%08x%08x not in cache and shark compiles are "
                "disabled this session (earlier refusal), failing it",
                job.fragment ? "fragment" : "vertex",
                (unsigned)(job.key >> 32), (unsigned)job.key);
        return false;
    }
    if (!EnsureShark()) {
        cacheSharkDisabled = true;
        return false;
    }
    VitaLog("scegxm: cache miss #%d, compiling %s key=%08x%08x (%u bytes Cg, %d hits so far)",
            cacheMisses, job.fragment ? "fragment" : "vertex",
            (unsigned)(job.key >> 32), (unsigned)job.key,
            (unsigned)job.cg.size(), cacheHits);
    long long started = NowMs();
    sharkDiagnostics.clear();
    /* IN/OUT: source length in, GXP size out (see the top). Passing
       0 was the v1 bug: empty source, refusal, poisoned compiler. */
    uint32_t size = (uint32_t)job.cg.size();
    SceGxmProgram *program = shark_compile_shader_extended(
        job.cg.c_str(), &size,
        job.fragment ? SHARK_FRAGMENT_SHADER : SHARK_VERTEX_SHADER,
        SHARK_OPT_UNSAFE, SHARK_ENABLE, SHARK_ENABLE, SHARK_ENABLE);
    if (program && size >= 64 && size <= kShaderCacheMaxPayload)
        bytes.assign((const char *)program, size);
    /* the program belongs to shark's compile output: copied above,
       released here, exactly as vitaGL copies then clears (a no-op
       in the 2021 build, but keep the call for other builds) */
    shark_clear_output();
    if (bytes.empty() || !ValidateGxp(bytes, job.fragment, true)) {
        cacheFailures++;
        cacheSharkDisabled = true;
        VitaLog("scegxm: vitaShaRK %s the %s shader (returned size=%u), "
                "disabling shark compiles this session and resetting compiler; "
                "cached shaders still load",
                program ? "returned an unusable GXP for" : "refused",
                job.fragment ? "fragment" : "vertex", (unsigned)size);
        LogFirstShaderError("vitaShaRK refused/unusable GXP", job);
        ResetShaderCompiler("vitaShaRK refusal");
        bytes.clear();
        return false;
    }
    bool stored = cacheOn && StoreCachedBinary(job, bytes);
    RememberBinary(job.key, bytes);
    VitaLog("scegxm: compiled %s in %lld ms, %u bytes GXP, %s "
            "(%d hits / %d misses / %d stored / %d rejected / %d failures)",
            job.fragment ? "fragment" : "vertex", NowMs() - started,
            (unsigned)bytes.size(),
            cacheOn ? (stored ? "stored" : "store failed") : "cache off, not stored",
            cacheHits, cacheMisses, cacheStored, cacheRejected, cacheFailures);
    return true;
}

} /* namespace */

std::string GxmTranslateGLSL(const std::string &source, bool fragment)
{
    /* empty on a shape the translator does not understand, exactly as
       glad_vita.cpp: the caller must not hand the original GLSL to
       SceShaccCg, it would refuse it and poison the compiler */
    return TranslateGLSL(source, fragment);
}

bool GxmCompileGLSL(const char *glsl, bool fragment, SceGxmProgram **outProgram,
                    unsigned int *outSize)
{
    if (outProgram)
        *outProgram = NULL;
    if (outSize)
        *outSize = 0;
    if (!glsl || !glsl[0] || !outProgram || !outSize) {
        VitaLog("scegxm: GxmCompileGLSL called with %s, failing",
                !glsl || !glsl[0] ? "empty GLSL source" : "null out parameter");
        return false;
    }
    ShaderJob job;
    job.fragment = fragment;
    job.cg = TranslateGLSL(glsl, fragment);
    if (job.cg.empty() || job.cg.size() > kShaderCacheMaxSource) {
        /* not a shark refusal, so shark stays enabled: the source
           shape is the problem, and it never reached the compiler */
        cacheFailures++;
        VitaLog("scegxm: translator %s a %s shader (%u bytes GLSL), failing it without "
                "touching the compiler",
                job.cg.empty() ? "did not understand" : "produced an oversized Cg for",
                fragment ? "fragment" : "vertex", (unsigned)strlen(glsl));
        return false;
    }
    job.key = ShaderKey(job.cg, fragment, &job.sourceHash);

    std::string bytes;
    if (ShaderCacheInit()) {
        const std::string *memory = RecallBinary(job.key);
        if (memory)
            bytes = *memory;
        if (!bytes.empty() || LoadCachedBinary(job, bytes)) {
            cacheHits++;
            RememberBinary(job.key, bytes);
            if (cacheHits == 1 || cacheHits % 25 == 0)
                VitaLog("scegxm: %d cache hits so far (%d misses, %d stored, %d rejected, "
                        "%d failures), last %s key=%08x%08x (%s)",
                        cacheHits, cacheMisses, cacheStored, cacheRejected, cacheFailures,
                        fragment ? "fragment" : "vertex",
                        (unsigned)(job.key >> 32), (unsigned)job.key,
                        memory ? "memory" : "disk");
        }
    }
    if (bytes.empty()) {
        cacheMisses++;
        if (!CompileAndCache(job, bytes))
            return false;
    }
    /* the caller's own copy: free() after unregistering (gxm_shader.h) */
    void *copy = malloc(bytes.size());
    if (!copy) {
        cacheFailures++;
        VitaLog("scegxm: out of memory copying %u bytes GXP for %s key=%08x%08x",
                (unsigned)bytes.size(), fragment ? "fragment" : "vertex",
                (unsigned)(job.key >> 32), (unsigned)job.key);
        return false;
    }
    memcpy(copy, bytes.data(), bytes.size());
    *outProgram = (SceGxmProgram *)copy;
    *outSize = (unsigned int)bytes.size();
    return true;
}
