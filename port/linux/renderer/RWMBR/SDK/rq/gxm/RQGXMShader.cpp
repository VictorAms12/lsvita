/* Branch sceGxm (Victor, 2026-12-26): shaders for the native sceGxm
   backend (GTASA_VITA_SCEGXM only). Contract: RQGXM.h. Behaviour
   mirrored from rq/es2/RQES2Shader.cpp's Vita path (dirty-constant
   masks, last-queued select suppression, the rqSelectShader payload
   format, the alpha-test-strip retry), with GLSL compiled to GXP
   through gxm_shader.cpp and programs created through the shader
   patcher instead of GL.

   One declared divergence from es2: a shader that still fails after
   the alpha-test retry does NOT crash the process (es2 dereferenced
   NULL on purpose). It is marked failed, logged with its flags, and
   its draws are skipped and counted (RQGXMBuffer.cpp) -- one bad
   shader must not take the whole branch down while it is landing.

   The translator (gxm_shader.cpp) emits attributes/uniforms as Cg
   main() parameters under their GLSL names, attributes without
   semantics, so everything here matches program parameters by name:
   an attribute's regIndex is its parameter's resource index, a
   sampler's texture index likewise (Diffuse 0, EnvMap 1 expected;
   BindActiveTextures binds by slot, so a different resource index
   is logged once per shader). Matrix uniforms keep the GL memory
   layout (the translator flips products to mul(v, M)).

   GxmShader's header layout has no room for patcher variants or
   parameter pointers, so those live in a graphics-thread side table
   keyed by shader pointer (created in Build, removed in the
   destructor, both graphics thread; the main thread never touches
   it). */
#include "RQGXM.h"

using namespace gxm;

float GxmShader::globalColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
bool GxmShader::globalColorDirty = true;
GxmShader *GxmShader::activeShader;
GxmShader *GxmShader::lastQueuedShader;

namespace {

/* Attribute names by VAT_ index: the glBindAttribLocation order es2
   used, which is also the builder's declaration names. */
const char *const kAttributeNames[VAT_MAX] = {
    "Position", "TexCoord0", "Normal", "GlobalColor",
    "BoneWeight", "BoneIndices", "Color2", "TexCoord1",
};

/* Uniform names: ES2Shader::InitializeAfterCompile's table, indexed
   by SCV_/SCM_ id. */
const char *const kVectorNames[SCV_MAX] = {
    "AmbientLightColor",     /* SCV_AmbientLightColor */
    "DirLightDiffuseColor",  /* SCV_DirLightDiffuseColor */
    "DirLightDirection",     /* SCV_DirLightDirection */
    "DirBackLightDirection", /* SCV_DirBackLightDirection */
    "DirLight2DiffuseColor", /* SCV_DirLight2DiffuseColor */
    "DirLight2Direction",    /* SCV_DirLight2Direction */
    "DirLight3DiffuseColor", /* SCV_DirLight3DiffuseColor */
    "DirLight3Direction",    /* SCV_DirLight3Direction */
    "MaterialEmissive",      /* SCV_MaterialEmissive */
    "MaterialAmbient",       /* SCV_MaterialAmbient */
    "MaterialDiffuse",       /* SCV_MaterialDiffuse */
    "EnvMapCoefficient",     /* SCV_EnvMapCoefficient */
    "CameraPosition",        /* SCV_CameraPosition */
    "FogDistances",          /* SCV_FogDistances */
    "FogColor",              /* SCV_FogColor */
    "ContrastMult",          /* SCV_ContrastMult */
    "ContrastAdd",           /* SCV_ContrastAdd */
    "DetailTiling",          /* SCV_DetailTilingFactor */
    "AlphaModulate",         /* SCV_AlphaModulate */
    "ColorInterp",           /* SCV_ColorInterp */
    "RedGrade",              /* SCV_RedGrade */
    "GreenGrade",            /* SCV_GreenGrade */
    "BlueGrade",             /* SCV_BlueGrade */
    "WaterSpecs",            /* SCV_WaterSpecs */
    "PCEnvU",                /* SCV_PCEnvU */
    "PCEnvV",                /* SCV_PCEnvV */
    "PCEnvW",                /* SCV_PCEnvW */
    "PCEnvCombine",          /* SCV_PCEnvCombine */
    "PCSpecDirection",       /* SCV_PCSpecDirection */
    "PCSpecColor",           /* SCV_PCSpecColor */
    "PCSpecLight",           /* SCV_PCSpecLight */
    "DirLight4DiffuseColor", /* SCV_DirLight4DiffuseColor */
    "DirLight4Direction",    /* SCV_DirLight4Direction */
    "DirLight5DiffuseColor", /* SCV_DirLight5DiffuseColor */
    "DirLight5Direction",    /* SCV_DirLight5Direction */
    "DirLight6DiffuseColor", /* SCV_DirLight6DiffuseColor */
    "DirLight6Direction",    /* SCV_DirLight6Direction */
    "DirLight7DiffuseColor", /* SCV_DirLight7DiffuseColor */
    "DirLight7Direction",    /* SCV_DirLight7Direction */
    "PCMaterialColor",       /* SCV_PCMaterialColor */
    "AlphaTestRef",          /* SCV_AlphaTestRef */
};
const char *const kMatrixNames[SCM_MAX] = {
    "ProjMatrix",   /* SCM_ProjectionMatrix */
    "ViewMatrix",   /* SCM_ViewMatrix */
    "ObjMatrix",    /* SCM_ObjectMatrix */
    "NormalMatrix", /* SCM_NormalMatrix */
};

/* The generic colour attribute is global state (es2's aBindings):
   the graphics thread's current value, synced into each shader's
   gpuGlobalColor on select and again at draw, so a shader selected
   without an attribute payload still draws with the current colour. */
float gpuGlobalColorCurrent[4] = {1.0f, 1.0f, 1.0f, 1.0f};

struct VariantKey {
    /* per VAT: enabled | count<<8 | format<<16 | normalized<<24,
       stride, offset; zeroed for attributes the shader does not
       declare, so description changes the shader cannot see do not
       multiply variants. GlobalColor being constant vs streamed is
       the VAT_Color enabled bit; its value is written per draw into
       the constant stream, never baked into the variant. */
    unsigned int attr[VAT_MAX][3];
    unsigned int blend;       /* SceGxmBlendInfo's 4 bytes */
    unsigned int colorFormat; /* CurrentColorFormat() */
    unsigned int multisample; /* CurrentMultisample() */
};

struct Variant {
    VariantKey key;
    SceGxmVertexProgram *vertexProgram;
    SceGxmFragmentProgram *fragmentProgram;
    /* streams to set per draw, one per declared attribute, stream
       dense index, compacted like vitaGL */
    struct Stream {
        int vat;
        int streamIndex; /* dense 0..n-1, like vitaGL compaction (fix2) */
        bool constant;
    };
    Stream streams[VAT_MAX];
    int streamCount;
    bool failed; /* creation failed; cached so draws skip without retrying */
};

struct UniformSlot {
    const SceGxmProgramParameter *param;
    int kind;  /* 0 vector, 1 matrix, 2 bones */
    int index; /* SCV_/SCM_ id */
};

struct ShaderGpu {
    GxmShader *shader;
    Variant *variants;
    int variantCount;
    int variantCap;
    int attrRegIndex[VAT_MAX];  /* -1 = not declared by the vertex program */
    int attrComponents[VAT_MAX];
    unsigned int declaredMask;
    bool unknownAttribute;      /* vertex program declares an attribute we cannot feed */
    bool outputUchar4;          /* DECLARED output format refused; UCHAR4 works */
    unsigned int gpuVectorNumVals[SCV_MAX];
    UniformSlot vertexUniforms[SCV_MAX + SCM_MAX + 1];
    int vertexUniformCount;
    UniformSlot fragmentUniforms[SCV_MAX + SCM_MAX + 1];
    int fragmentUniformCount;
    int diffuseTextureIndex;    /* sampler resource indices, -1 = absent */
    int envMapTextureIndex;
    bool samplerIndexLogged;
};

ShaderGpu **gpuTable;
int gpuTableCount;
int gpuTableCap;
ShaderGpu *gpuLastUsed;
unsigned int totalVariantsCreated;
unsigned int totalShadersBuilt;
unsigned int totalShadersFailed;

ShaderGpu *FindGpu(GxmShader *shader)
{
    if (gpuLastUsed && gpuLastUsed->shader == shader)
        return gpuLastUsed;
    for (int i = 0; i < gpuTableCount; i++) {
        if (gpuTable[i]->shader == shader) {
            gpuLastUsed = gpuTable[i];
            return gpuLastUsed;
        }
    }
    return NULL;
}

/* Graphics thread only (Build, rqSelectShader, destructor). */
ShaderGpu *GetOrCreateGpu(GxmShader *shader)
{
    ShaderGpu *gpu = FindGpu(shader);
    if (gpu)
        return gpu;
    gpu = (ShaderGpu *)calloc(1, sizeof(ShaderGpu));
    if (!gpu)
        return NULL;
    gpu->shader = shader;
    for (int i = 0; i < VAT_MAX; i++)
        gpu->attrRegIndex[i] = -1;
    for (int i = 0; i < SCV_MAX; i++)
        gpu->gpuVectorNumVals[i] = 4;
    gpu->diffuseTextureIndex = -1;
    gpu->envMapTextureIndex = -1;
    if (gpuTableCount == gpuTableCap) {
        int grown = gpuTableCap ? gpuTableCap * 2 : 64;
        ShaderGpu **next = (ShaderGpu **)realloc(gpuTable, grown * sizeof(ShaderGpu *));
        if (!next) {
            free(gpu);
            return NULL;
        }
        gpuTable = next;
        gpuTableCap = grown;
    }
    gpuTable[gpuTableCount++] = gpu;
    gpuLastUsed = gpu;
    return gpu;
}

void RemoveGpu(GxmShader *shader)
{
    for (int i = 0; i < gpuTableCount; i++) {
        if (gpuTable[i]->shader == shader) {
            if (gpuLastUsed == gpuTable[i])
                gpuLastUsed = NULL;
            free(gpuTable[i]->variants);
            free(gpuTable[i]);
            gpuTable[i] = gpuTable[--gpuTableCount];
            return;
        }
    }
}

void ReleaseVariants(ShaderGpu *gpu)
{
    if (!gpu)
        return;
    for (int i = 0; i < gpu->variantCount; i++) {
        if (patcher && gpu->variants[i].vertexProgram)
            sceGxmShaderPatcherReleaseVertexProgram(patcher, gpu->variants[i].vertexProgram);
        if (patcher && gpu->variants[i].fragmentProgram)
            sceGxmShaderPatcherReleaseFragmentProgram(patcher, gpu->variants[i].fragmentProgram);
    }
    gpu->variantCount = 0;
}

/* ---- constant attribute streams ------------------------------------
   An attribute the shader declares but the description does not
   enable is fed from a stride-0 stream holding one vec4. The value
   is per draw (GlobalColor changes), and sceGxmDraw queues the
   pointer for the GPU to read asynchronously, so each draw gets
   fresh memory from a 4-slot append-only arena rotated by
   SwapCount -- the same shape as RQGXMBuffer.cpp's CPU arena, kept
   separate because there is no shared private header between the
   two units. Heap memory is mapped into sceGxm (RQGXM.h). */
struct ConstChunk {
    char *ptr;
    unsigned int cap;
};
struct ConstSlot {
    ConstChunk chunks[16];
    unsigned int numChunks;
    unsigned int curChunk;
    unsigned int usedInChunk;
    unsigned int stamp; /* SwapCount this slot was last reset for */
    bool stampValid;
};
ConstSlot constSlots[4];
bool constArenaFailed;

float *ConstAlloc()
{
    ConstSlot &slot = constSlots[SwapCount() & 3];
    if (!slot.stampValid || slot.stamp != SwapCount()) {
        slot.stamp = SwapCount();
        slot.stampValid = true;
        slot.curChunk = 0;
        slot.usedInChunk = 0;
    }
    const unsigned int aligned = 16;
    if (slot.curChunk >= slot.numChunks ||
        slot.usedInChunk + aligned > slot.chunks[slot.curChunk].cap) {
        if (slot.curChunk + 1 < slot.numChunks) {
            slot.curChunk++;
            slot.usedInChunk = 0;
        } else if (slot.numChunks < 16) {
            const unsigned int cap = 0x40000;
            char *ptr = (char *)GpuAlloc(cap, 16, MEM_RAM); /* uncached constant stream (fix2) */
            if (!ptr) {
                if (!constArenaFailed) {
                    constArenaFailed = true;
                    VitaLog("scegxm: constant-stream arena GpuAlloc failed, constant attributes use a shared fallback");
                }
                static float *fallback = (float *)GpuAlloc(16, 16, MEM_RAM);
                return fallback;
            }
            slot.chunks[slot.numChunks].ptr = ptr;
            slot.chunks[slot.numChunks].cap = cap;
            slot.curChunk = slot.numChunks;
            slot.numChunks++;
            slot.usedInChunk = 0;
        } else {
            if (!constArenaFailed) {
                constArenaFailed = true;
                VitaLog("scegxm: constant-stream arena chunk limit hit, constant attributes use a shared fallback");
            }
            static float *fallback = (float *)GpuAlloc(16, 16, MEM_RAM);
            return fallback;
        }
    }
    float *dst = (float *)(slot.chunks[slot.curChunk].ptr + slot.usedInChunk);
    slot.usedInChunk += aligned;
    return dst;
}

/* The constant value for an attribute the description does not
   enable: GL's generic attribute defaults, with GlobalColor the
   live global colour. */
void ConstantValue(GxmShader *shader, int vat, float out[4])
{
    switch (vat) {
    case VAT_Color:
        out[0] = shader->gpuGlobalColor[0];
        out[1] = shader->gpuGlobalColor[1];
        out[2] = shader->gpuGlobalColor[2];
        out[3] = shader->gpuGlobalColor[3];
        break;
    case VAT_Normal:
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 1.0f; out[3] = 0.0f;
        break;
    case VAT_Color2:
        out[0] = 1.0f; out[1] = 1.0f; out[2] = 1.0f; out[3] = 1.0f;
        break;
    case VAT_Position:
    case VAT_TexCoord:
    case VAT_TexCoord1:
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        break;
    default: /* BoneWeight, BoneIndices */
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 0.0f;
        break;
    }
}

bool AttributeFormat(const RQVertexAttributeDescription &attr, SceGxmAttributeFormat *out)
{
    switch (attr.format) {
    case VAF_Float:
        *out = SCE_GXM_ATTRIBUTE_FORMAT_F32;
        return true;
    case VAF_UByte:
        *out = attr.normalized ? SCE_GXM_ATTRIBUTE_FORMAT_U8N : SCE_GXM_ATTRIBUTE_FORMAT_U8;
        return true;
    case VAF_Byte:
        *out = attr.normalized ? SCE_GXM_ATTRIBUTE_FORMAT_S8N : SCE_GXM_ATTRIBUTE_FORMAT_S8;
        return true;
    case VAF_UShort:
        *out = attr.normalized ? SCE_GXM_ATTRIBUTE_FORMAT_U16N : SCE_GXM_ATTRIBUTE_FORMAT_U16;
        return true;
    case VAF_Short:
        *out = attr.normalized ? SCE_GXM_ATTRIBUTE_FORMAT_S16N : SCE_GXM_ATTRIBUTE_FORMAT_S16;
        return true;
    default: /* VAF_CMP and anything new: no sceGxm spelling here */
        return false;
    }
}

unsigned int AttributeTypeSize(RQVertexAttributeFormat format)
{
    switch (format) {
    case VAF_Float:
        return 4;
    case VAF_Short:
    case VAF_UShort:
        return 2;
    default:
        return 1;
    }
}

void BuildVariantKey(ShaderGpu *gpu, VariantKey *key)
{
    memset(key, 0, sizeof(*key));
    for (int vat = 0; vat < VAT_MAX; vat++) {
        if (!(gpu->declaredMask & (1u << vat)))
            continue;
        const RQVertexAttributeDescription &attr = activeDesc.attributes[vat];
        if (!attr.enabled)
            continue; /* constant stream; the zeroed entry says so */
        key->attr[vat][0] = 1u | (attr.count << 8) | ((unsigned int)attr.format << 16) |
                            (attr.normalized ? (1u << 24) : 0u);
        key->attr[vat][1] = attr.stride;
        key->attr[vat][2] = attr.offset;
    }
    SceGxmBlendInfo blend = CurrentBlendInfo();
    memcpy(&key->blend, &blend, sizeof(key->blend));
    key->colorFormat = (unsigned int)CurrentColorFormat();
    key->multisample = (unsigned int)CurrentMultisample();
}

/* Create one variant: a vertex program with one stream per declared
   attribute (stream dense index, compacted like vitaGL; enabled attributes read the
   vertex base at the description's offset/stride, unenabled ones a
   stride-0 constant stream -- one stream per attribute rather than
   a shared stream 0, because descriptions may give attributes
   different strides and the constant attributes need their own
   anyway; the common single-stride case just sets the same base on
   several streams), and a fragment program for the current blend
   state and target. Returns the cached variant, failed or not. */
Variant *CreateVariant(GxmShader *shader, ShaderGpu *gpu, const VariantKey &key)
{
    if (gpu->variantCount == gpu->variantCap) {
        int grown = gpu->variantCap ? gpu->variantCap * 2 : 8;
        Variant *next = (Variant *)realloc(gpu->variants, grown * sizeof(Variant));
        if (!next)
            return NULL;
        gpu->variants = next;
        gpu->variantCap = grown;
    }
    Variant *variant = &gpu->variants[gpu->variantCount++];
    memset(variant, 0, sizeof(*variant));
    variant->key = key;
    variant->failed = true; /* until both programs exist */

    if (gpu->unknownAttribute) {
        VitaLog("scegxm: shader flags=0x%x declares an attribute this backend cannot feed, variant failed",
                shader->flags);
        return variant;
    }

    SceGxmVertexAttribute attributes[VAT_MAX];
    SceGxmVertexStream streams[VAT_MAX];
    int attributeCount = 0;
    int streamCount = 0;
    memset(streams, 0, sizeof(streams));
    for (int vat = 0; vat < VAT_MAX; vat++) {
        if (!(gpu->declaredMask & (1u << vat)))
            continue;
        const RQVertexAttributeDescription &desc = activeDesc.attributes[vat];
        SceGxmVertexAttribute &attr = attributes[attributeCount];
        attr.streamIndex = (uint16_t)attributeCount; /* dense, no sparse holes (fix2) */
        attr.regIndex = (uint16_t)gpu->attrRegIndex[vat];
        bool constant = !desc.enabled;
        if (desc.enabled) {
            SceGxmAttributeFormat format;
            if (!AttributeFormat(desc, &format) || desc.count == 0 || desc.count > 4 ||
                desc.offset > 0xffff || desc.stride > 0xffff) {
                static bool logged;
                if (!logged) {
                    logged = true;
                    VitaLog("scegxm: unsupported vertex attribute %s format=%d count=%u stride=%u offset=%u, variant failed",
                            kAttributeNames[vat], (int)desc.format, desc.count, desc.stride,
                            desc.offset);
                }
                return variant;
            }
            attr.offset = (uint16_t)desc.offset;
            attr.format = (uint8_t)format;
            attr.componentCount = (uint8_t)desc.count;
            streams[attributeCount].stride = (uint16_t)(desc.stride
                                                 ? desc.stride
                                                 : desc.count * AttributeTypeSize(desc.format));
        } else {
            int components = gpu->attrComponents[vat];
            if (components < 1)
                components = 1;
            if (components > 4)
                components = 4;
            attr.offset = 0;
            attr.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            attr.componentCount = (uint8_t)components;
            streams[attributeCount].stride = 0; /* constant: every vertex reads the same vec4 */
        }
        streams[attributeCount].indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
        variant->streams[variant->streamCount].vat = vat;
        variant->streams[variant->streamCount].streamIndex = attributeCount;
        variant->streams[variant->streamCount].constant = constant;
        variant->streamCount++;
        attributeCount++;
        streamCount = attributeCount;
    }

    int rc = sceGxmShaderPatcherCreateVertexProgram(patcher, shader->vertexId, attributes,
                                                    attributeCount, streams, streamCount,
                                                    &variant->vertexProgram);
    if (rc < 0 || !variant->vertexProgram) {
        VitaLog("scegxm: CreateVertexProgram failed rc=0x%x flags=0x%x attrs=%d, draws with this variant skipped",
                rc, shader->flags, attributeCount);
        variant->vertexProgram = NULL;
        return variant;
    }

    SceGxmBlendInfo blend = CurrentBlendInfo();
    /* The translated fragment returns half4 with no declared output
       semantic (the translator's shape). DECLARED creates fine but
       binds no output register, so every draw lands black -- the
       first hardware run's black screen with draws counted and
       skipped=0. vitaGL always patches fragment programs as
       UCHAR4 (blending.c rebuild_frag_shader); every target here
       is 8-bit (A8B8G8R8 / R5G6B5), so UCHAR4 unconditionally. */
    SceGxmOutputRegisterFormat outputFormat = SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4;
    gpu->outputUchar4 = true;
    rc = sceGxmShaderPatcherCreateFragmentProgram(patcher, shader->fragmentId, outputFormat,
                                                  CurrentMultisample(), &blend,
                                                  shader->vertexGxp, &variant->fragmentProgram);
    if (rc < 0 || !variant->fragmentProgram) {
        VitaLog("scegxm: CreateFragmentProgram failed rc=0x%x flags=0x%x output=%d msaa=%d blend=0x%08x, draws with this variant skipped",
                rc, shader->flags, (int)outputFormat, (int)CurrentMultisample(), key.blend);
        variant->fragmentProgram = NULL;
        sceGxmShaderPatcherReleaseVertexProgram(patcher, variant->vertexProgram);
        variant->vertexProgram = NULL;
        return variant;
    }

    variant->failed = false;
    totalVariantsCreated++;
    if (totalVariantsCreated <= 40 || totalVariantsCreated % 100 == 0)
        VitaLog("scegxm: variant created flags=0x%x shaderVariants=%d totalVariants=%u blend=0x%08x colorFormat=0x%x msaa=%u output=UCHAR4",
                shader->flags, gpu->variantCount, totalVariantsCreated, key.blend,
                key.colorFormat, key.multisample);
    return variant;
}

void WriteUniform(void *buffer, const SceGxmProgramParameter *param,
                  const float *data, unsigned int componentCount)
{
    unsigned int capacity = sceGxmProgramParameterGetComponentCount(param) *
                            sceGxmProgramParameterGetArraySize(param);
    if (componentCount > capacity)
        componentCount = capacity;
    if (componentCount)
        sceGxmSetUniformDataF(buffer, param, 0, componentCount, data);
}

void WriteUniforms(GxmShader *shader, ShaderGpu *gpu, void *buffer,
                   const UniformSlot *slots, int slotCount)
{
    if (!buffer)
        return;
    for (int i = 0; i < slotCount; i++) {
        const UniformSlot &slot = slots[i];
        if (slot.kind == 0) {
            WriteUniform(buffer, slot.param, shader->gpuVectors[slot.index],
                         gpu->gpuVectorNumVals[slot.index]);
        } else if (slot.kind == 1) {
            if (slot.index == SCM_NormalMatrix) {
                /* mat3 in the shader, mat4 in the payload: the same
                   9-float extraction es2 fed glUniformMatrix3fv.
                   componentCount*arraySize of a float3x3 parameter
                   is expected to be 3*3=9; WriteUniform clamps to
                   whatever the GXP actually declares. */
                const float *m = shader->gpuMatrices[slot.index];
                const float mat33[9] = {m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]};
                WriteUniform(buffer, slot.param, mat33, 9);
            } else {
                WriteUniform(buffer, slot.param, shader->gpuMatrices[slot.index], 16);
            }
        } else {
            /* gpuBoneCount counts vec4s, as the queue payload does
               (es2 handed it straight to glUniform4fv): bones*3
               vec4s arrive already multiplied. */
            WriteUniform(buffer, slot.param, &shader->gpuBones[0][0],
                         (unsigned int)shader->gpuBoneCount * 4);
        }
    }
}

/* Collect the parameter pointers a built shader writes per draw:
   attributes by name (regIndex/components), uniforms present in
   each program, sampler resource indices. */
void CollectParameters(GxmShader *shader, ShaderGpu *gpu)
{
    gpu->declaredMask = 0;
    gpu->unknownAttribute = false;
    for (int vat = 0; vat < VAT_MAX; vat++) {
        gpu->attrRegIndex[vat] = -1;
        gpu->attrComponents[vat] = 0;
    }
    unsigned int paramCount = sceGxmProgramGetParameterCount(shader->vertexGxp);
    for (unsigned int i = 0; i < paramCount; i++) {
        const SceGxmProgramParameter *param = sceGxmProgramGetParameter(shader->vertexGxp, i);
        if (!param || sceGxmProgramParameterGetCategory(param) != SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE)
            continue;
        const char *name = sceGxmProgramParameterGetName(param);
        int vat = -1;
        for (int v = 0; v < VAT_MAX; v++) {
            if (name && strcmp(name, kAttributeNames[v]) == 0) {
                vat = v;
                break;
            }
        }
        if (vat < 0) {
            gpu->unknownAttribute = true;
            VitaLog("scegxm: shader flags=0x%x vertex attribute '%s' has no VAT_ slot, its draws will be skipped",
                    shader->flags, name ? name : "(null)");
            continue;
        }
        gpu->declaredMask |= 1u << vat;
        gpu->attrRegIndex[vat] = (int)sceGxmProgramParameterGetResourceIndex(param);
        gpu->attrComponents[vat] = (int)sceGxmProgramParameterGetComponentCount(param);
    }

    gpu->vertexUniformCount = 0;
    gpu->fragmentUniformCount = 0;
    for (int stage = 0; stage < 2; stage++) {
        const SceGxmProgram *program = stage == 0 ? shader->vertexGxp : shader->fragmentGxp;
        UniformSlot *slots = stage == 0 ? gpu->vertexUniforms : gpu->fragmentUniforms;
        int &slotCount = stage == 0 ? gpu->vertexUniformCount : gpu->fragmentUniformCount;
        for (int i = 0; i < SCV_MAX; i++) {
            const SceGxmProgramParameter *param =
                sceGxmProgramFindParameterByName(program, kVectorNames[i]);
            if (param) {
                slots[slotCount].param = param;
                slots[slotCount].kind = 0;
                slots[slotCount].index = i;
                slotCount++;
            }
        }
        for (int i = 0; i < SCM_MAX; i++) {
            const SceGxmProgramParameter *param =
                sceGxmProgramFindParameterByName(program, kMatrixNames[i]);
            if (param) {
                slots[slotCount].param = param;
                slots[slotCount].kind = 1;
                slots[slotCount].index = i;
                slotCount++;
            }
        }
        const SceGxmProgramParameter *bones =
            sceGxmProgramFindParameterByName(program, "Bones");
        if (bones) {
            slots[slotCount].param = bones;
            slots[slotCount].kind = 2;
            slots[slotCount].index = 0;
            slotCount++;
        }
    }

    gpu->diffuseTextureIndex = -1;
    gpu->envMapTextureIndex = -1;
    const SceGxmProgramParameter *diffuse =
        sceGxmProgramFindParameterByName(shader->fragmentGxp, "Diffuse");
    if (diffuse)
        gpu->diffuseTextureIndex = (int)sceGxmProgramParameterGetResourceIndex(diffuse);
    const SceGxmProgramParameter *envMap =
        sceGxmProgramFindParameterByName(shader->fragmentGxp, "EnvMap");
    if (envMap)
        gpu->envMapTextureIndex = (int)sceGxmProgramParameterGetResourceIndex(envMap);
    if (!gpu->samplerIndexLogged &&
        ((gpu->diffuseTextureIndex >= 0 && gpu->diffuseTextureIndex != 0) ||
         (gpu->envMapTextureIndex >= 0 && gpu->envMapTextureIndex != 1))) {
        gpu->samplerIndexLogged = true;
        VitaLog("scegxm: shader flags=0x%x sampler resource indices Diffuse=%d EnvMap=%d, expected 0/1 (BindActiveTextures binds by slot)",
                shader->flags, gpu->diffuseTextureIndex, gpu->envMapTextureIndex);
    }
}

} // namespace

GxmShader::GxmShader()
    : flags(0),
      vertexGxp(NULL),
      fragmentGxp(NULL),
      vertexId(NULL),
      fragmentId(NULL),
      built(false),
      failed(false),
      dirtyVectorMask(SCV_MAX >= 64 ? ~0ull : ((1ull << SCV_MAX) - 1ull)),
      dirtyMatrixMask((1u << SCM_MAX) - 1u),
      gpuBoneCount(0)
{
    for (int i = 0; i < SCV_MAX; i++) {
        vectors[i][0] = vectors[i][1] = vectors[i][2] = vectors[i][3] = 1.0f;
        gpuVectors[i][0] = gpuVectors[i][1] = gpuVectors[i][2] = gpuVectors[i][3] = 1.0f;
        vectorNumVals[i] = 4;
    }
    for (int i = 0; i < SCM_MAX; i++) {
        for (int j = 0; j < 16; j++)
            matrices[i][j] = gpuMatrices[i][j] = (j % 5 == 0) ? 1.0f : 0.0f;
    }
    memset(gpuBones, 0, sizeof(gpuBones));
    gpuGlobalColor[0] = gpuGlobalColor[1] = gpuGlobalColor[2] = gpuGlobalColor[3] = 1.0f;
}

GxmShader::~GxmShader()
{
    /* Graphics thread (rqDeleteShader). */
    if (activeShader == this)
        activeShader = NULL;
    ShaderGpu *gpu = FindGpu(this);
    ReleaseVariants(gpu);
    if (patcher && vertexId)
        sceGxmShaderPatcherUnregisterProgram(patcher, vertexId);
    if (patcher && fragmentId)
        sceGxmShaderPatcherUnregisterProgram(patcher, fragmentId);
    vertexId = NULL;
    fragmentId = NULL;
    free(vertexGxp);
    free(fragmentGxp);
    vertexGxp = NULL;
    fragmentGxp = NULL;
    RemoveGpu(this);
}

bool GxmShader::Build(const char *pixelSource, const char *vertexSource, unsigned int withFlags)
{
    /* Graphics thread. Re-entrant after a failure (the alpha-test
       retry): any partial registration from the previous attempt is
       released first. Never crashes: failure marks the shader failed
       and its draws are skipped and counted. */
    flags = withFlags;
    built = false;
    failed = false;
    ShaderGpu *gpu = GetOrCreateGpu(this);
    ReleaseVariants(gpu);
    if (patcher && vertexId)
        sceGxmShaderPatcherUnregisterProgram(patcher, vertexId);
    if (patcher && fragmentId)
        sceGxmShaderPatcherUnregisterProgram(patcher, fragmentId);
    vertexId = NULL;
    fragmentId = NULL;
    free(vertexGxp);
    free(fragmentGxp);
    vertexGxp = NULL;
    fragmentGxp = NULL;

    if (!patcher) {
        failed = true;
        totalShadersFailed++;
        VitaLog("scegxm: shader build flags=0x%x FAILED, no shader patcher (device not up), draws skipped",
                flags);
        return false;
    }
    unsigned int pixelSize = 0, vertexSize = 0;
    if (!GxmCompileGLSL(pixelSource, true, &fragmentGxp, &pixelSize)) {
        failed = true;
        totalShadersFailed++;
        VitaLog("scegxm: shader build flags=0x%x FAILED compiling fragment, draws skipped", flags);
        return false;
    }
    if (!GxmCompileGLSL(vertexSource, false, &vertexGxp, &vertexSize)) {
        failed = true;
        totalShadersFailed++;
        VitaLog("scegxm: shader build flags=0x%x FAILED compiling vertex, draws skipped", flags);
        free(fragmentGxp);
        fragmentGxp = NULL;
        return false;
    }
    int rc = sceGxmShaderPatcherRegisterProgram(patcher, vertexGxp, &vertexId);
    if (rc < 0 || !vertexId) {
        failed = true;
        totalShadersFailed++;
        VitaLog("scegxm: shader build flags=0x%x FAILED registering vertex rc=0x%x, draws skipped",
                flags, rc);
        vertexId = NULL;
        free(vertexGxp);
        vertexGxp = NULL;
        free(fragmentGxp);
        fragmentGxp = NULL;
        return false;
    }
    rc = sceGxmShaderPatcherRegisterProgram(patcher, fragmentGxp, &fragmentId);
    if (rc < 0 || !fragmentId) {
        failed = true;
        totalShadersFailed++;
        VitaLog("scegxm: shader build flags=0x%x FAILED registering fragment rc=0x%x, draws skipped",
                flags, rc);
        fragmentId = NULL;
        sceGxmShaderPatcherUnregisterProgram(patcher, vertexId);
        vertexId = NULL;
        free(vertexGxp);
        vertexGxp = NULL;
        free(fragmentGxp);
        fragmentGxp = NULL;
        return false;
    }
    if (gpu)
        CollectParameters(this, gpu);
    built = true;
    totalShadersBuilt++;
    if (totalShadersBuilt <= 20 || totalShadersBuilt % 100 == 0)
        VitaLog("scegxm: shader built flags=0x%x vertexGxp=%u fragmentGxp=%u attrs=0x%x uniforms v=%d f=%d (built=%u failed=%u)",
                flags, vertexSize, pixelSize, gpu ? gpu->declaredMask : 0,
                gpu ? gpu->vertexUniformCount : 0, gpu ? gpu->fragmentUniformCount : 0,
                totalShadersBuilt, totalShadersFailed);
    return true;
}

bool GxmShader::BindForDraw()
{
    /* Graphics thread, scene open (the draw command ensured it). */
    if (failed || !built || !patcher || !context)
        return false;
    ShaderGpu *gpu = FindGpu(this);
    if (!gpu)
        return false;
    if (!descValid) {
        static bool logged;
        if (!logged) {
            logged = true;
            VitaLog("scegxm: draw before any vertex description, attributes read as constants");
        }
    }
    VariantKey key;
    BuildVariantKey(gpu, &key);
    Variant *variant = NULL;
    for (int i = 0; i < gpu->variantCount; i++) {
        if (memcmp(&gpu->variants[i].key, &key, sizeof(key)) == 0) {
            variant = &gpu->variants[i];
            break;
        }
    }
    if (!variant)
        variant = CreateVariant(this, gpu, key);
    if (!variant || variant->failed || !variant->vertexProgram || !variant->fragmentProgram)
        return false;

    const void *vertexBase = cpuVertexData ? cpuVertexData
                             : boundVertexBuffer ? boundVertexBuffer->data
                                                 : NULL;
    for (int i = 0; i < variant->streamCount; i++) {
        if (!variant->streams[i].constant && !vertexBase) {
            static bool logged;
            if (!logged) {
                logged = true;
                VitaLog("scegxm: draw with streamed attributes but no vertex buffer/CPU vertices, skipped");
            }
            return false;
        }
    }

    /* The global colour may have changed since this shader was
       selected (it is global state, not per-program). */
    memcpy(gpuGlobalColor, gpuGlobalColorCurrent, sizeof(gpuGlobalColor));

    sceGxmSetVertexProgram(context, variant->vertexProgram);
    sceGxmSetFragmentProgram(context, variant->fragmentProgram);

    void *vertexUniforms = NULL;
    if (sceGxmProgramGetDefaultUniformBufferSize(vertexGxp) > 0) {
        int rc = sceGxmReserveVertexDefaultUniformBuffer(context, &vertexUniforms);
        if (rc < 0 || !vertexUniforms) {
            static bool logged;
            if (!logged) {
                logged = true;
                VitaLog("scegxm: ReserveVertexDefaultUniformBuffer failed rc=0x%x, draw skipped", rc);
            }
            return false;
        }
    }
    void *fragmentUniforms = NULL;
    if (sceGxmProgramGetDefaultUniformBufferSize(fragmentGxp) > 0) {
        int rc = sceGxmReserveFragmentDefaultUniformBuffer(context, &fragmentUniforms);
        if (rc < 0 || !fragmentUniforms) {
            static bool logged;
            if (!logged) {
                logged = true;
                VitaLog("scegxm: ReserveFragmentDefaultUniformBuffer failed rc=0x%x, draw skipped", rc);
            }
            return false;
        }
    }
    WriteUniforms(this, gpu, vertexUniforms, gpu->vertexUniforms, gpu->vertexUniformCount);
    WriteUniforms(this, gpu, fragmentUniforms, gpu->fragmentUniforms, gpu->fragmentUniformCount);

    for (int i = 0; i < variant->streamCount; i++) {
        int vat = variant->streams[i].vat;
        if (variant->streams[i].constant) {
            float *value = ConstAlloc();
            ConstantValue(this, vat, value);
            sceGxmSetVertexStream(context, variant->streams[i].streamIndex, value);
        } else {
            sceGxmSetVertexStream(context, variant->streams[i].streamIndex, vertexBase);
        }
    }
    return true;
}

/* ---- main-thread constant setters + select (es2 Vita shape) ---- */

void GxmShader::SetVectorConstant(RQShaderVectorConstantID id, const float *val, int numVals)
{
    if (id < 0 || id >= SCV_MAX || !val)
        return;
    if (numVals < 1)
        numVals = 1;
    if (numVals > 4)
        numVals = 4;
    bool changed = vectorNumVals[id] != (unsigned int)numVals;
    for (int i = 0; i < numVals; i++) {
        if (vectors[id][i] != val[i])
            changed = true;
        vectors[id][i] = val[i];
    }
    vectorNumVals[id] = (unsigned int)numVals;
    if (changed)
        dirtyVectorMask |= 1ull << id;
}

void GxmShader::SetMatrixConstant(RQShaderMatrixConstantID id, const float *val)
{
    if (id < 0 || id >= SCM_MAX || !val)
        return;
    if (memcmp(matrices[id], val, sizeof(matrices[id])) != 0) {
        memcpy(matrices[id], val, sizeof(matrices[id]));
        dirtyMatrixMask |= 1u << id;
    }
}

void GxmShader::SetColorAttribute(const float *val)
{
    if (!val)
        return;
    if (!globalColorDirty && memcmp(globalColor, val, sizeof(globalColor)) == 0)
        return;
    memcpy(globalColor, val, sizeof(globalColor));
    globalColorDirty = true;
}

void GxmShader::SetBonesConstant(int boneCount, const float *val)
{
    /* boneCount counts vec4s (bones*3), as es2 queued it. */
    renderQueue->PrepareFor(boneCount * 4 * sizeof(float) + 64);
    renderQueue->QueueCommand(rqSelectShader);
    {
        const RQShader *send = this;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const unsigned int send = RQCT_Bones;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(&boneCount, sizeof(boneCount));
    renderQueue->QueueDataAligned(val, boneCount * 4 * sizeof(float));
    {
        const unsigned int send = RQCT_MAX;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    lastQueuedShader = this; /* the bones command also selects this shader */
}

void GxmShader::Select()
{
    /* Same suppression as es2 Vita: setters record exactly which
       constants changed, Select queues only those, and a repeat
       select of the same shader with nothing dirty queues nothing.
       Unlike es2 there is no per-program uniform location to check
       on this thread (Build runs on the graphics thread), so every
       dirty constant is queued and the graphics side stores it into
       the gpu* copies whether or not the program declares it. */
    static unsigned int selectTotal, selectSkipped;
    selectTotal++;
    if (selectTotal % 20000 == 0)
        VitaLog("scegxm: shader selects=%u skippedNoChange=%u (same shader, no dirty constants)",
                selectTotal, selectSkipped);
    if (lastQueuedShader == this && !dirtyVectorMask && !dirtyMatrixMask && !globalColorDirty) {
        selectSkipped++;
        return;
    }
    renderQueue->PrepareFor(1024);
    renderQueue->QueueCommand(rqSelectShader);
    {
        const RQShader *send = this;
        renderQueue->QueueData(&send, sizeof(send));
    }
    while (dirtyVectorMask) {
        unsigned int i = (unsigned int)__builtin_ctzll(dirtyVectorMask);
        dirtyVectorMask &= dirtyVectorMask - 1;
        const unsigned int type = RQCT_Float + vectorNumVals[i] - 1;
        renderQueue->QueueData(&type, sizeof(type));
        renderQueue->QueueData(&i, sizeof(i));
        renderQueue->QueueDataAligned(vectors[i], vectorNumVals[i] * sizeof(float));
    }
    while (dirtyMatrixMask) {
        unsigned int i = (unsigned int)__builtin_ctz(dirtyMatrixMask);
        dirtyMatrixMask &= dirtyMatrixMask - 1;
        const unsigned int type = (i == SCM_NormalMatrix) ? RQCT_Mat33 : RQCT_Mat44;
        renderQueue->QueueData(&type, sizeof(type));
        renderQueue->QueueData(&i, sizeof(i));
        renderQueue->QueueDataAligned(matrices[i], sizeof(matrices[i]));
    }
    if (globalColorDirty) {
        const unsigned int type = RQCT_Attribute;
        const unsigned int index = 0;
        renderQueue->QueueData(&type, sizeof(type));
        renderQueue->QueueData(&index, sizeof(index));
        renderQueue->QueueDataAligned(globalColor, sizeof(globalColor));
        globalColorDirty = false;
    }
    {
        const unsigned int send = RQCT_MAX;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    lastQueuedShader = this;
}

RQShader *RQCreateShader(const char *pSource, const char *vSource, unsigned int flags)
{
    GxmShader::lastQueuedShader = NULL; /* Build() activates the new shader */
    RQShader *ret = new GxmShader();
    renderQueue->QueueCommand(rqBuildShader);
    {
        const void *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const char *send = pSource;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const char *send = vSource;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const unsigned int send = flags;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    return ret;
}

void RQDeleteShader(RQShader *toDelete)
{
    if (GxmShader::lastQueuedShader == (GxmShader *)toDelete)
        GxmShader::lastQueuedShader = NULL;
    renderQueue->QueueCommand(rqDeleteShader);
    {
        const RQShader *send = toDelete;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

namespace {
/* Overwrites every occurrence of find in place: with must be as long
   as find, and gets no terminator (es2's helper). */
void StrReplace(char *str, const char *find, const char *with)
{
    char *result = str;
    unsigned int length = strlen(with);
    while ((result = strstr(result, find)) != NULL)
        memcpy(result, with, length);
}
} // namespace

void RQ_Command_rqBuildShader(char *&qData)
{
    GxmShader *shad = RQ_PopFromQueue<GxmShader *>(qData);
    const char *p = RQ_PopFromQueue<const char *>(qData);
    const char *v = RQ_PopFromQueue<const char *>(qData);
    unsigned int flags = RQ_PopFromQueue<unsigned int>(qData);

    if (!shad->Build(p, v, flags)) {
        /* Retry with the alpha test commented out, as es2 did. */
        char pTemp[4096];
        strncpy(pTemp, p, sizeof(pTemp) - 1);
        pTemp[sizeof(pTemp) - 1] = '\0';
        StrReplace(pTemp, "/*ATBEGIN*/", "/*ATBEGIN  ");
        StrReplace(pTemp, "/*ATEND*/", "  ATEND*/");
        if (!shad->Build(pTemp, v, flags)) {
            /* Declared divergence: es2 crashed on purpose here. This
               backend marks the shader failed (Build already did)
               and skips+counts its draws instead. */
            VitaLog("scegxm: shader flags=0x%x FAILED to build even without alpha test, draws skipped and counted (es2 crashed here)",
                    flags);
        } else {
            VitaLog("scegxm: shader flags=0x%x built only without alpha test", flags);
        }
    }

    free((void *)p);
    free((void *)v);
    shad->flags = flags;
}

/* The shader is followed by its constants, each a type, an index
   (none for RQCT_Bones, which has its count) and its data, up to
   RQCT_MAX (GxmShader::Select, SetBonesConstant). Stored into the
   shader's gpu* copies; BindForDraw writes the ones the programs
   actually declare. */
void RQ_Command_rqSelectShader(char *&qData)
{
    GxmShader *shad = RQ_PopFromQueue<GxmShader *>(qData);
    GxmShader::activeShader = shad;
    ShaderGpu *gpu = GetOrCreateGpu(shad);

    RQConstantType ct = (RQConstantType)RQ_PopFromQueue<unsigned int>(qData);
    while (ct != RQCT_MAX) {
        switch (ct) {
        case RQCT_Float:
        case RQCT_Vec2:
        case RQCT_Vec3:
        case RQCT_Vec4: {
            unsigned int index = RQ_PopFromQueue<unsigned int>(qData);
            unsigned int numVals = (unsigned int)ct - RQCT_Float + 1;
            const float *data =
                (const float *)RQ_GetDataQueue(qData, numVals * sizeof(float));
            if (index < SCV_MAX) {
                memcpy(shad->gpuVectors[index], data, numVals * sizeof(float));
                if (gpu)
                    gpu->gpuVectorNumVals[index] = numVals;
            }
            break;
        }
        case RQCT_Mat33:
        case RQCT_Mat44: {
            unsigned int index = RQ_PopFromQueue<unsigned int>(qData);
            const float *data = (const float *)RQ_GetDataQueue(qData, 16 * sizeof(float));
            if (index < SCM_MAX)
                memcpy(shad->gpuMatrices[index], data, 16 * sizeof(float));
            break;
        }
        case RQCT_Bones: {
            int boneCount = RQ_PopFromQueue<int>(qData);
            const float *data =
                (const float *)RQ_GetDataQueue(qData, boneCount * 4 * sizeof(float));
            int copied = boneCount;
            if (copied > 32 * 3) {
                static bool logged;
                if (!logged) {
                    logged = true;
                    VitaLog("scegxm: bones payload %d vec4s past the %d stored, clamping",
                            boneCount, 32 * 3);
                }
                copied = 32 * 3;
            }
            if (copied < 0)
                copied = 0;
            memcpy(shad->gpuBones, data, copied * 4 * sizeof(float));
            shad->gpuBoneCount = copied;
            break;
        }
        case RQCT_Attribute: {
            RQ_PopFromQueue<unsigned int>(qData); /* index, always 0 */
            const float *data = (const float *)RQ_GetDataQueue(qData, 4 * sizeof(float));
            memcpy(gpuGlobalColorCurrent, data, sizeof(gpuGlobalColorCurrent));
            break;
        }
        default: {
            /* Unknown constant type: the payload size is unknowable,
               so the rest of this command cannot be parsed. Log and
               stop; the queue's command framing resyncs at the next
               command only if the producer never does this. */
            static bool logged;
            if (!logged) {
                logged = true;
                VitaLog("scegxm: unknown shader constant type %d in select payload", (int)ct);
            }
            memcpy(shad->gpuGlobalColor, gpuGlobalColorCurrent, sizeof(shad->gpuGlobalColor));
            return;
        }
        }
        ct = (RQConstantType)RQ_PopFromQueue<unsigned int>(qData);
    }
    memcpy(shad->gpuGlobalColor, gpuGlobalColorCurrent, sizeof(shad->gpuGlobalColor));
}

void RQ_Command_rqDeleteShader(char *&qData)
{
    GxmShader *shader = RQ_PopFromQueue<GxmShader *>(qData);
    delete shader;
}
