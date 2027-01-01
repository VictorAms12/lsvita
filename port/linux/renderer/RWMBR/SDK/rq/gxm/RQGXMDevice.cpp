/* Branch sceGxm (Victor, 2026-12-26): the device half of the native
   sceGxm render-queue backend (contract in RQGXM.h). GPU memory pools,
   sceGxm/context/shader-patcher/display bring-up, scenes, present,
   tracked pipeline state, the fullscreen-quad clear, the state/misc
   queue commands and the renderer glue. Buffers/draws live in
   RQGXMBuffer.cpp, shaders in RQGXMShader.cpp, textures/targets in
   RQGXMTexture.cpp.

   The shapes are the proven vitaGL 2021 ones (the build this branch
   replaces): mspace pools over sceGxmMapMemory'd memblocks plus the
   mapped newlib heap (utils/mem_utils.c), context ring buffers,
   shader patcher buffers and USSE mappings, triple-buffered display
   surfaces with MSAA 2x downscale, one shared DF32M_S8 depth/stencil
   surface and the display-queue callback (gxm.c, vgl.c). Where this
   file deliberately differs from vitaGL it says so at the spot:
   render targets here are NOT flipped the way vitaGL FBOs are, so
   viewport yScale stays negative and cull follows vitaGL's display
   branch for every target; the clear is a compiled quad (no embedded
   GXP) that covers the whole target and lets the region clip cut it,
   which is what glClear's scissor-only rule needs.

   Threading, same split as es2/vitaGL: DeviceInit runs on the main
   thread (window layer, before the renderer opens); everything else
   here runs on the graphics thread. The pools are therefore only
   touched from one thread at a time, with no locks, like vitaGL's. */
#include "RQGXM.h"

#include <malloc.h>
#include <stdio.h>

/* defined in the glue at the bottom of this file */
const char *RQGetVendor();
const char *RQGetRenderer();

namespace gxm {

SceGxmContext *context;
SceGxmShaderPatcher *patcher;
int displayWidth;
int displayHeight;
int displayStride;
bool deviceUp;
unsigned int drawCount;
unsigned int skippedDraws;
unsigned int sceneCount;
PipelineState state;

PipelineState::PipelineState()
    : blendEnabled(false),
      blendSrc(RBF_One),
      blendDst(RBF_Zero),
      blendSeparateAlpha(false),
      depthRead(false),
      depthWrite(true),
      depthFunc(RDF_Less),
      stencilEnabled(false),
      stencilFunc(RDF_Always),
      stencilRef(0),
      stencilCompareMask(0xff),
      stencilWriteMask(0xff),
      stencilFail(RSO_Keep),
      stencilDepthFail(RSO_Keep),
      stencilPass(RSO_Keep),
      cullMode(RCM_None),
      cullDisabled(false),
      winding(WO_CCW),
      zbias(false),
      colorWriteMask(0xf),
      viewportX(0),
      viewportY(0),
      viewportW(0),
      viewportH(0),
      viewportSet(false),
      scissorEnabled(false),
      scissorX(0),
      scissorY(0),
      scissorW(0),
      scissorH(0)
{
}

namespace {

unsigned int AlignUp(unsigned int value, unsigned int alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

unsigned int AlignDown(unsigned int value, unsigned int alignment)
{
    return value & ~(alignment - 1);
}

int ClampInt(int value, int low, int high)
{
    return value < low ? low : (value > high ? high : value);
}

float ClampFloat(float value, float low, float high)
{
    return value < low ? low : (value > high ? high : value);
}

/* sceGxmSetViewport takes six floats. The 2021 softfp SDK passes
   floats in core registers/stack while libgxm's stub expects them in
   s0-s5 (hardfp), so vitaGL carries a naked shuffle (vgl.c's
   sceGxmSetViewport_sfp, HAVE_SOFTFP_ABI). Same shuffle here, with
   zScale loaded from the right stack slot: vitaGL's copy loads r2
   twice (zOffset into both s4 and s5), invisible there because both
   are 0.5. This is the only float-argument sceGxm call in the file;
   everything else passes pointers or integers. */
#if !defined(__ARM_PCS_VFP)
__attribute__((naked)) void SetViewportSoftfp(SceGxmContext *ctx, float xOffset, float xScale,
                                              float yOffset, float yScale, float zOffset,
                                              float zScale)
{
    (void)ctx; (void)xOffset; (void)xScale; (void)yOffset;
    (void)yScale; (void)zOffset; (void)zScale;
    asm volatile(
        "vmov s0, r1\n"
        "vmov s1, r2\n"
        "vmov s2, r3\n"
        "ldr r1, [sp]\n"
        "ldr r2, [sp, #4]\n"
        "ldr r3, [sp, #8]\n"
        "vmov s3, r1\n"
        "vmov s4, r2\n"
        "vmov s5, r3\n"
        "b sceGxmSetViewport\n");
}
#define GXM_SET_VIEWPORT SetViewportSoftfp
#else
#define GXM_SET_VIEWPORT sceGxmSetViewport
#endif

/* ---- GPU memory pools ---- */

struct Pool {
    const char *name;
    SceKernelMemBlockType type;
    SceUID uid;
    void *base;
    unsigned int size;
    SceClibMspace mspace;
};

Pool pools[MEM_KIND_COUNT] = {
    {"cdram", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 0, NULL, 0, NULL},
    {"ram", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 0, NULL, 0, NULL},
    {"phycont", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 0, NULL, 0, NULL},
};
bool poolsReady;
void *heapBase;
unsigned int heapSize;
unsigned int swapCounter;
unsigned int allocFailures;
unsigned int heapFallbacks;

struct DeferredFree {
    void *ptr;
    unsigned int dueSwap;
};
DeferredFree *deferredFrees;
unsigned int deferredCount;
unsigned int deferredCapacity;

bool CreatePool(Pool &pool, unsigned int size, unsigned int alignment, unsigned int minimum)
{
    size = AlignDown(size, alignment);
    while (size >= minimum) {
        char blockName[32];
        snprintf(blockName, sizeof(blockName), "gxm_%s_pool", pool.name);
        SceUID uid = sceKernelAllocMemBlock(blockName, pool.type, size, NULL);
        if (uid >= 0) {
            void *base = NULL;
            int rc = sceKernelGetMemBlockBase(uid, &base);
            if (rc >= 0 && base) {
                rc = sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_RW);
                if (rc >= 0) {
                    SceClibMspace mspace = sceClibMspaceCreate(base, size);
                    if (mspace) {
                        pool.uid = uid;
                        pool.base = base;
                        pool.size = size;
                        pool.mspace = mspace;
                        VitaLog("scegxm: pool %s %uKB at %p", pool.name, size / 1024, base);
                        return true;
                    }
                    VitaLog("scegxm: pool %s mspace create failed for %uKB", pool.name,
                            size / 1024);
                } else {
                    VitaLog("scegxm: pool %s sceGxmMapMemory %uKB rc=0x%08x", pool.name,
                            size / 1024, (unsigned int)rc);
                }
            } else {
                VitaLog("scegxm: pool %s get base rc=0x%08x base=%p", pool.name,
                        (unsigned int)rc, base);
            }
            sceKernelFreeMemBlock(uid);
            return false;
        }
        VitaLog("scegxm: pool %s alloc %uKB failed rc=0x%08x, retrying smaller", pool.name,
                size / 1024, (unsigned int)uid);
        size = AlignDown(size / 2, alignment);
    }
    VitaLog("scegxm: pool %s unavailable (wanted at least %uKB)", pool.name, minimum / 1024);
    return false;
}

/* Pool sizes are vitaGL's vglInitExtended budget (window_vita.cpp's
   proven call: 16MB RAM threshold, then vgl.c's 256KB CDRAM and 1MB
   PHYCONT thresholds), taken from what is free after sceGxmInitialize
   has taken its parameter buffer, exactly as initGxm -> vgl_mem_init
   ordered it. CDRAM is scarce (cdramFree already hit 0 in the vitaGL
   build's logs), so a missing or tiny CDRAM pool is not fatal: the
   fallback chain in GpuAlloc puts the work in RAM/PHYCONT. */
bool InitPools()
{
    if (poolsReady)
        return true;
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    int rc = sceKernelGetFreeMemorySize(&info);
    VitaLog("scegxm: free memory rc=0x%08x user=%dKB cdram=%dKB phycont=%dKB",
            (unsigned int)rc, info.size_user / 1024, info.size_cdram / 1024,
            info.size_phycont / 1024);

    unsigned int ramSize = info.size_user > 16 * 1024 * 1024
                               ? (unsigned int)info.size_user - 16 * 1024 * 1024
                               : (unsigned int)info.size_user;
    if (ramSize > 0xc800000u) /* mem_utils.c: memblocks cap out near 200MB */
        ramSize = 0xc800000u;
    unsigned int cdramSize = info.size_cdram > 256 * 1024
                                 ? (unsigned int)info.size_cdram - 256 * 1024
                                 : 0;
    unsigned int phycontSize = info.size_phycont > 1024 * 1024
                                   ? (unsigned int)info.size_phycont - 1024 * 1024
                                   : 0;

    CreatePool(pools[MEM_RAM], ramSize, 4 * 1024, 4 * 1024 * 1024);
    CreatePool(pools[MEM_CDRAM], cdramSize, 256 * 1024, 256 * 1024);
    CreatePool(pools[MEM_PHYCONT], phycontSize, 1024 * 1024, 1024 * 1024);
    if (!pools[MEM_RAM].mspace && !pools[MEM_CDRAM].mspace && !pools[MEM_PHYCONT].mspace) {
        VitaLog("scegxm: no GPU memory pool could be created");
        return false;
    }

    /* Map the newlib heap too (mem_utils.c's shape), so plain malloc
       memory -- the render queue, CPU vertex/index arenas -- is
       readable by the GPU. */
    void *dummy = malloc(1);
    SceKernelMemBlockInfo blockInfo;
    memset(&blockInfo, 0, sizeof(blockInfo));
    blockInfo.size = sizeof(blockInfo);
    rc = dummy ? sceKernelGetMemBlockInfoByAddr(dummy, &blockInfo) : -1;
    if (rc >= 0 && blockInfo.mappedBase && blockInfo.mappedSize) {
        int mapRc = sceGxmMapMemory(blockInfo.mappedBase, blockInfo.mappedSize,
                                    SCE_GXM_MEMORY_ATTRIB_RW);
        VitaLog("scegxm: newlib heap %uKB at %p map rc=0x%08x",
                (unsigned int)blockInfo.mappedSize / 1024, blockInfo.mappedBase,
                (unsigned int)mapRc);
        if (mapRc >= 0) {
            heapBase = blockInfo.mappedBase;
            heapSize = (unsigned int)blockInfo.mappedSize;
        }
    } else {
        VitaLog("scegxm: newlib heap lookup failed rc=0x%08x (CPU arena memory will not be "
                "GPU-readable)", (unsigned int)rc);
    }
    free(dummy);

    poolsReady = true;
    return true;
}

Pool *PoolForPointer(void *ptr)
{
    for (int i = 0; i < MEM_KIND_COUNT; i++) {
        Pool &pool = pools[i];
        if (pool.base && ptr >= pool.base &&
            (const char *)ptr < (const char *)pool.base + pool.size)
            return &pool;
    }
    return NULL;
}

bool InHeap(void *ptr)
{
    return heapBase && ptr >= heapBase && (const char *)ptr < (const char *)heapBase + heapSize;
}

/* ---- display / scene state ---- */

const int kDisplayBuffers = 3;
SceGxmRenderTarget *displayTarget;
SceGxmColorSurface displaySurfaces[kDisplayBuffers];
void *displaySurfaceAddr[kDisplayBuffers];
SceGxmSyncObject *displaySync[kDisplayBuffers];
bool displaySurfaceReady[kDisplayBuffers];
void *displayDepthAddr;
void *displayStencilAddr;
SceGxmDepthStencilSurface displayDepthSurface;
bool displayDepthReady;
int frontBuffer;
int backBuffer;
bool gxmInitialized;

GxmRenderTarget *currentTarget;
bool sceneOpen;
unsigned int periodDraws;
unsigned int periodScenes;
unsigned int periodFrames;

struct DisplayCallbackData {
    void *addr;
    unsigned int vsync;
};

/* ---- scegxm-diag build (2026-12-27, after fix2 stayed black) ----
   Three independent probes in one frame, each failing differently:
   1. CPU stripes painted here in the display callback (top yellow,
      bottom cyan) straight into the surface about to be scanned
      out -- no GPU scene involved. Visible stripes prove the
      display queue, SetFrameBuf, surface address/stride/format
      and scanout; absent stripes with a black screen put the
      fault there, not in the draws.
   2. Every display clear is forced magenta (ClearTarget below):
      visible magenta proves a GPU scene lands in the display
      surface (BeginScene/MSAA resolve/fragment output/viewport).
   3. A green centre quad + white top-left quad drawn last in
      Present, state forced: visible quads over black prove a
      plain draw lands on top of whatever the game drew, so black
      around them is the game's own output (clear covered, or
      scene draws landing black), not the presentation path.
   This build is diagnostic only; the probes come out once the
   black screen is isolated. */
unsigned int diagClearCount;
unsigned int diagQuadCount;
unsigned int diagCallbackCount;

extern "C" void GxmDisplayQueueCallback(const void *callbackData)
{
    const DisplayCallbackData *data = (const DisplayCallbackData *)callbackData;
    /* Diag probe 1: CPU stripes. A8B8G8R8 in memory is the uint32
       0xAABBGGRR, so yellow (R+G) is 0xff00ffff and cyan (G+B) is
       0xffffff00. Only the visible width is painted, never the
       stride padding. If the GPU scene for this surface somehow
       runs after this callback it can paint over the stripes --
       but then its magenta clear (probe 2) is what shows instead,
       which is itself the answer. */
    if (data->addr && displayWidth > 0 && displayHeight > 0 && displayStride >= displayWidth) {
        unsigned int *pixels = (unsigned int *)data->addr;
        int stripeRows = displayHeight / 16;
        if (stripeRows < 8)
            stripeRows = 8;
        if (stripeRows > displayHeight / 2)
            stripeRows = displayHeight / 2;
        for (int y = 0; y < stripeRows; y++) {
            unsigned int *top = pixels + (size_t)y * (unsigned int)displayStride;
            unsigned int *bottom =
                pixels + (size_t)(displayHeight - 1 - y) * (unsigned int)displayStride;
            for (int x = 0; x < displayWidth; x++) {
                top[x] = 0xff00ffffu;    /* yellow */
                bottom[x] = 0xffffff00u; /* cyan */
            }
        }
    }
    SceDisplayFrameBuf frameBuf;
    memset(&frameBuf, 0, sizeof(frameBuf));
    frameBuf.size = sizeof(frameBuf);
    frameBuf.base = data->addr;
    frameBuf.pitch = (unsigned int)displayStride;
    frameBuf.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frameBuf.width = (unsigned int)displayWidth;
    frameBuf.height = (unsigned int)displayHeight;
    int rc = sceDisplaySetFrameBuf(&frameBuf, SCE_DISPLAY_SETBUF_NEXTFRAME);
    diagCallbackCount++;
    if (diagCallbackCount <= 3 || diagCallbackCount % 600 == 0 || rc < 0)
        VitaLog("scegxm-diag: callback #%u cpu-stripes top=yellow bottom=cyan SetFrameBuf "
                "%ux%u pitch=%u base=%p rc=0x%08x",
                diagCallbackCount, frameBuf.width, frameBuf.height, frameBuf.pitch,
                frameBuf.base, (unsigned int)rc);
    if (data->vsync)
        sceDisplayWaitVblankStartMulti(1);
}

extern "C" void *GxmPatcherHostAlloc(void *, SceSize size)
{
    return malloc(size);
}

extern "C" void GxmPatcherHostFree(void *, void *mem)
{
    free(mem);
}

bool TargetHasDepth(GxmRenderTarget *target)
{
    return target->GetDepthType() != TDT_None || target->GetSharedDepth() != NULL;
}

SceGxmDepthFunc DepthFuncFromRQ(RQDepthFunc func)
{
    switch (func) {
    case RDF_Never: return SCE_GXM_DEPTH_FUNC_NEVER;
    case RDF_Less: return SCE_GXM_DEPTH_FUNC_LESS;
    case RDF_Equal: return SCE_GXM_DEPTH_FUNC_EQUAL;
    case RDF_LEqual: return SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
    case RDF_Greater: return SCE_GXM_DEPTH_FUNC_GREATER;
    case RDF_NEqual: return SCE_GXM_DEPTH_FUNC_NOT_EQUAL;
    case RDF_GEqual: return SCE_GXM_DEPTH_FUNC_GREATER_EQUAL;
    case RDF_Always: return SCE_GXM_DEPTH_FUNC_ALWAYS;
    }
    return SCE_GXM_DEPTH_FUNC_ALWAYS;
}

SceGxmStencilFunc StencilFuncFromRQ(RQDepthFunc func)
{
    switch (func) {
    case RDF_Never: return SCE_GXM_STENCIL_FUNC_NEVER;
    case RDF_Less: return SCE_GXM_STENCIL_FUNC_LESS;
    case RDF_Equal: return SCE_GXM_STENCIL_FUNC_EQUAL;
    case RDF_LEqual: return SCE_GXM_STENCIL_FUNC_LESS_EQUAL;
    case RDF_Greater: return SCE_GXM_STENCIL_FUNC_GREATER;
    case RDF_NEqual: return SCE_GXM_STENCIL_FUNC_NOT_EQUAL;
    case RDF_GEqual: return SCE_GXM_STENCIL_FUNC_GREATER_EQUAL;
    case RDF_Always: return SCE_GXM_STENCIL_FUNC_ALWAYS;
    }
    return SCE_GXM_STENCIL_FUNC_ALWAYS;
}

SceGxmStencilOp StencilOpFromRQ(RQStencilOp op)
{
    switch (op) {
    case RSO_Keep: return SCE_GXM_STENCIL_OP_KEEP;
    case RSO_Zero: return SCE_GXM_STENCIL_OP_ZERO;
    case RSO_Replace: return SCE_GXM_STENCIL_OP_REPLACE;
    case RSO_IncrSat: return SCE_GXM_STENCIL_OP_INCR;
    case RSO_DecrSat: return SCE_GXM_STENCIL_OP_DECR;
    case RSO_Invert: return SCE_GXM_STENCIL_OP_INVERT;
    case RSO_Incr: return SCE_GXM_STENCIL_OP_INCR_WRAP;
    case RSO_Decr: return SCE_GXM_STENCIL_OP_DECR_WRAP;
    }
    return SCE_GXM_STENCIL_OP_KEEP;
}

SceGxmBlendFactor BlendFactorFromRQ(RQBlendFactor factor)
{
    switch (factor) {
    case RBF_Zero: return SCE_GXM_BLEND_FACTOR_ZERO;
    case RBF_One: return SCE_GXM_BLEND_FACTOR_ONE;
    case RBF_SrcColor: return SCE_GXM_BLEND_FACTOR_SRC_COLOR;
    case RBF_InvSrcColor: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case RBF_SrcAlpha: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    case RBF_InvSrcAlpha: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case RBF_DstAlpha: return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
    case RBF_InvDstAlpha: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case RBF_DstColor: return SCE_GXM_BLEND_FACTOR_DST_COLOR;
    case RBF_InvDstColor: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    }
    return SCE_GXM_BLEND_FACTOR_ZERO;
}

/* RQ colour mask bits are R1 G2 B4 A8; sceGxm's are A1 R2 G4 B8. */
SceGxmColorMask ColorMaskFromRQ(unsigned int mask)
{
    unsigned int result = SCE_GXM_COLOR_MASK_NONE;
    if (mask & 1)
        result |= SCE_GXM_COLOR_MASK_R;
    if (mask & 2)
        result |= SCE_GXM_COLOR_MASK_G;
    if (mask & 4)
        result |= SCE_GXM_COLOR_MASK_B;
    if (mask & 8)
        result |= SCE_GXM_COLOR_MASK_A;
    return (SceGxmColorMask)result;
}

/* Cull: the viewport's negative yScale flips screen-space winding, so
   GL front faces arrive reversed. This is vitaGL's change_cull_mode
   display branch (misc.c), used for every target here because our
   targets are not FBO-flipped the way vitaGL's are:
     front CCW + cull BACK  -> CULL_CW    front CW + cull BACK  -> CULL_CCW
     front CCW + cull FRONT -> CULL_CCW   front CW + cull FRONT -> CULL_CW
   RCM_All (GL_FRONT_AND_BACK) has no sceGxm equivalent; vitaGL turns
   it into a no-polygons flag its draw path checks. Nothing queues it
   today (barstate only sends None/Back/Front), so it is logged once
   and treated as no cull rather than guessing a half. */
SceGxmCullMode CullModeFromState()
{
    if (state.cullDisabled || state.cullMode == RCM_None)
        return SCE_GXM_CULL_NONE;
    if (state.cullMode == RCM_All) {
        static bool logged;
        if (!logged) {
            logged = true;
            VitaLog("scegxm: RCM_All has no sceGxm cull equivalent, drawing uncullled");
        }
        return SCE_GXM_CULL_NONE;
    }
    bool frontIsCcw = state.winding == WO_CCW;
    if (state.cullMode == RCM_Back)
        return frontIsCcw ? SCE_GXM_CULL_CW : SCE_GXM_CULL_CCW;
    return frontIsCcw ? SCE_GXM_CULL_CCW : SCE_GXM_CULL_CW; /* RCM_Front */
}

void ApplyViewportAndScissor()
{
    unsigned int targetW = CurrentTargetWidth();
    unsigned int targetH = CurrentTargetHeight();
    if (!targetW || !targetH)
        return;
    int vx = state.viewportSet ? state.viewportX : 0;
    int vy = state.viewportSet ? state.viewportY : 0;
    unsigned int vw = state.viewportSet ? state.viewportW : targetW;
    unsigned int vh = state.viewportSet ? state.viewportH : targetH;
    /* GL viewport (x, y from the bottom, w, h) -> sceGxm centre/scale
       with a negative yScale, z 0.5/0.5 (GL's [-1,1] -> [0,1]). */
    float xCenter = (float)vx + (float)vw * 0.5f;
    float xScale = (float)vw * 0.5f;
    float yCenter = (float)targetH - ((float)vy + (float)vh * 0.5f);
    float yScale = -(float)vh * 0.5f;
    GXM_SET_VIEWPORT(context, xCenter, xScale, yCenter, yScale, 0.5f, 0.5f);

    if (!state.scissorEnabled) {
        sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0, targetW - 1,
                            targetH - 1);
        return;
    }
    /* Stored GL-style (y from the bottom); the region clip wants
       top-left inclusive bounds, inverted against the current
       target's height. */
    int x0 = state.scissorX;
    int y0 = (int)targetH - (state.scissorY + (int)state.scissorH);
    int x1 = x0 + (int)state.scissorW - 1;
    int y1 = y0 + (int)state.scissorH - 1;
    x0 = ClampInt(x0, 0, (int)targetW - 1);
    y0 = ClampInt(y0, 0, (int)targetH - 1);
    x1 = ClampInt(x1, 0, (int)targetW - 1);
    y1 = ClampInt(y1, 0, (int)targetH - 1);
    if (x1 < x0 || y1 < y0 || !state.scissorW || !state.scissorH) {
        sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_ALL, 0, 0, 0, 0);
        return;
    }
    sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_OUTSIDE, (unsigned int)x0,
                        (unsigned int)y0, (unsigned int)x1, (unsigned int)y1);
}

/* ---- clear quad ---- */

struct ClearPrograms {
    bool tried;
    bool ok;
    SceGxmProgram *vertexGxp;
    SceGxmProgram *fragmentGxp;
    SceGxmShaderPatcherId vertexId;
    SceGxmShaderPatcherId fragmentId;
    SceGxmVertexProgram *vertexProgram;
    /* [multisample mode][RQ colour mask] fragment variants: blend is
       baked into the fragment program, so the colour mask the clear
       must respect is a variant key, exactly as for scene draws. */
    SceGxmFragmentProgram *fragmentPrograms[3][16];
    const SceGxmProgramParameter *positionParam;
    const SceGxmProgramParameter *depthParam;
    const SceGxmProgramParameter *colorParam;
    void *quad; /* 4 x vec3 vertices, then 4 x u16 indices */
};
ClearPrograms clearPrograms;

const char *kClearVertexGlsl =
    "attribute vec3 Position;\n"
    "uniform float ClearDepth;\n"
    "void main() { gl_Position = vec4(Position.xy, ClearDepth, 1.0); }\n";
const char *kClearFragmentGlsl =
    "precision mediump float;\n"
    "uniform vec4 ClearColor;\n"
    "void main() { gl_FragColor = ClearColor; }\n";

bool BuildClearPrograms()
{
    if (clearPrograms.tried)
        return clearPrograms.ok;
    clearPrograms.tried = true;
    if (!deviceUp || !patcher) {
        VitaLog("scegxm: clear shader build skipped, device not up");
        return false;
    }
    unsigned int vertexSize = 0, fragmentSize = 0;
    if (!GxmCompileGLSL(kClearVertexGlsl, false, &clearPrograms.vertexGxp, &vertexSize) ||
        !GxmCompileGLSL(kClearFragmentGlsl, true, &clearPrograms.fragmentGxp, &fragmentSize)) {
        VitaLog("scegxm: clear shader compile failed, clears will be skipped");
        return false;
    }
    int rc = sceGxmShaderPatcherRegisterProgram(patcher, clearPrograms.vertexGxp,
                                                &clearPrograms.vertexId);
    if (rc < 0) {
        VitaLog("scegxm: clear vertex register rc=0x%08x", (unsigned int)rc);
        return false;
    }
    rc = sceGxmShaderPatcherRegisterProgram(patcher, clearPrograms.fragmentGxp,
                                            &clearPrograms.fragmentId);
    if (rc < 0) {
        VitaLog("scegxm: clear fragment register rc=0x%08x", (unsigned int)rc);
        return false;
    }
    clearPrograms.positionParam =
        sceGxmProgramFindParameterByName(clearPrograms.vertexGxp, "Position");
    clearPrograms.depthParam =
        sceGxmProgramFindParameterByName(clearPrograms.vertexGxp, "ClearDepth");
    clearPrograms.colorParam =
        sceGxmProgramFindParameterByName(clearPrograms.fragmentGxp, "ClearColor");
    if (!clearPrograms.positionParam || !clearPrograms.depthParam || !clearPrograms.colorParam) {
        VitaLog("scegxm: clear shader parameters missing (Position=%p ClearDepth=%p "
                "ClearColor=%p)", (const void *)clearPrograms.positionParam,
                (const void *)clearPrograms.depthParam, (const void *)clearPrograms.colorParam);
        return false;
    }
    SceGxmVertexAttribute attribute;
    memset(&attribute, 0, sizeof(attribute));
    attribute.streamIndex = 0;
    attribute.offset = 0;
    attribute.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    attribute.componentCount = 3;
    attribute.regIndex =
        (uint16_t)sceGxmProgramParameterGetResourceIndex(clearPrograms.positionParam);
    SceGxmVertexStream stream;
    memset(&stream, 0, sizeof(stream));
    stream.stride = 3 * sizeof(float);
    stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    rc = sceGxmShaderPatcherCreateVertexProgram(patcher, clearPrograms.vertexId, &attribute, 1,
                                                &stream, 1, &clearPrograms.vertexProgram);
    if (rc < 0) {
        VitaLog("scegxm: clear vertex program create rc=0x%08x", (unsigned int)rc);
        return false;
    }
    clearPrograms.quad = GpuAlloc(4 * 3 * sizeof(float) + 4 * sizeof(unsigned short), 16, MEM_RAM);
    if (!clearPrograms.quad) {
        VitaLog("scegxm: clear quad allocation failed");
        return false;
    }
    static const float vertices[4][3] = {
        {-1.0f, -1.0f, 0.0f}, {1.0f, -1.0f, 0.0f}, {1.0f, 1.0f, 0.0f}, {-1.0f, 1.0f, 0.0f}};
    memcpy(clearPrograms.quad, vertices, sizeof(vertices));
    unsigned short *indices =
        (unsigned short *)((char *)clearPrograms.quad + 4 * 3 * sizeof(float));
    indices[0] = 0;
    indices[1] = 1;
    indices[2] = 2;
    indices[3] = 3;
    clearPrograms.ok = true;
    VitaLog("scegxm: clear shader ready (vertex %u bytes, fragment %u bytes)", vertexSize,
            fragmentSize);
    return true;
}

SceGxmFragmentProgram *ClearFragmentProgram(SceGxmMultisampleMode msaa, unsigned int rqMask)
{
    int msaaIndex = (int)msaa;
    if (msaaIndex < 0 || msaaIndex > 2)
        msaaIndex = 0;
    rqMask &= 0xf;
    SceGxmFragmentProgram *&program = clearPrograms.fragmentPrograms[msaaIndex][rqMask];
    if (program)
        return program;
    SceGxmBlendInfo blend;
    memset(&blend, 0, sizeof(blend));
    blend.colorMask = (uint8_t)ColorMaskFromRQ(rqMask);
    blend.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
    blend.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
    blend.colorSrc = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    blend.colorDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    blend.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    int rc = sceGxmShaderPatcherCreateFragmentProgram(
        patcher, clearPrograms.fragmentId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, msaa, &blend,
        clearPrograms.vertexGxp, &program);
    if (rc < 0 || !program) {
        /* The translated fragment returns half4 with no declared
           output semantic; if UCHAR4 is refused for it, DECLARED is
           the other spelling (same fallback as RQGXMShader.cpp). */
        program = NULL;
        rc = sceGxmShaderPatcherCreateFragmentProgram(
            patcher, clearPrograms.fragmentId, SCE_GXM_OUTPUT_REGISTER_FORMAT_DECLARED, msaa,
            &blend, clearPrograms.vertexGxp, &program);
    }
    if (rc < 0 || !program) {
        VitaLog("scegxm: clear fragment program create msaa=%d mask=0x%x rc=0x%08x", msaaIndex,
                rqMask, (unsigned int)rc);
        program = NULL;
    } else {
        static bool clearFmtLogged;
        if (!clearFmtLogged) {
            clearFmtLogged = true;
            VitaLog("scegxm: clear fragment program output format logged rc=0x%08x (UCHAR4 first, DECLARED only on refusal)", (unsigned int)rc);
        }
    }
    return program;
}

/* Diag probe 3: one quad through the clear programs with every
   piece of state that could silently discard it forced on --
   full region clip, no cull, depth ALWAYS without write, stencil
   keep, fragment programs enabled, colour mask all (the mask
   0xf fragment variant), MSAA 2x variant for the display scene.
   The clear quad's NDC -1..1 corners are placed by the viewport
   centre/scale, so the caller picks the rectangle. Returns the
   sceGxmDraw rc, or -1 when the clear programs are unavailable.
   Scene must already be open on the display surface. */
int DrawDiagQuad(float xCenter, float yCenter, float xScale, float yScale, float r, float g,
                 float b)
{
    if (!BuildClearPrograms())
        return -1;
    SceGxmFragmentProgram *fragmentProgram =
        ClearFragmentProgram(SCE_GXM_MULTISAMPLE_2X, 0xf);
    if (!fragmentProgram)
        return -1;
    sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0,
                        (unsigned int)displayWidth - 1, (unsigned int)displayHeight - 1);
    sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontDepthBias(context, 0, 0);
    sceGxmSetBackDepthBias(context, 0, 0);
    sceGxmSetFrontPolygonMode(context, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(context, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontStencilFunc(context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                              SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0xff, 0);
    sceGxmSetBackStencilFunc(context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                             SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0xff, 0);
    sceGxmSetFrontFragmentProgramEnable(context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetBackFragmentProgramEnable(context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetTwoSidedEnable(context, SCE_GXM_TWO_SIDED_ENABLED);
    GXM_SET_VIEWPORT(context, xCenter, xScale, yCenter, yScale, 0.5f, 0.5f);
    sceGxmSetVertexProgram(context, clearPrograms.vertexProgram);
    sceGxmSetFragmentProgram(context, fragmentProgram);
    void *vertexUniforms = NULL;
    int rc = sceGxmReserveVertexDefaultUniformBuffer(context, &vertexUniforms);
    if (rc >= 0 && vertexUniforms) {
        float depthNdc = 0.0f;
        sceGxmSetUniformDataF(vertexUniforms, clearPrograms.depthParam, 0, 1, &depthNdc);
    }
    void *fragmentUniforms = NULL;
    rc = sceGxmReserveFragmentDefaultUniformBuffer(context, &fragmentUniforms);
    if (rc >= 0 && fragmentUniforms) {
        float rgba[4] = {r, g, b, 1.0f};
        sceGxmSetUniformDataF(fragmentUniforms, clearPrograms.colorParam, 0, 4, rgba);
    }
    sceGxmSetVertexStream(context, 0, clearPrograms.quad);
    const void *indices = (const char *)clearPrograms.quad + 4 * 3 * sizeof(float);
    return sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLE_FAN, SCE_GXM_INDEX_FORMAT_U16,
                      indices, 4);
}

} // namespace

/* ---- GPU memory ---- */

void *GpuAlloc(unsigned int size, unsigned int alignment, MemKind preferred)
{
    if (size == 0)
        size = 1;
    if (alignment < 16)
        alignment = 16;
    unsigned int rounded = 16;
    while (rounded < alignment)
        rounded <<= 1;
    alignment = rounded;

    /* Preferred first, then RAM, PHYCONT, and CDRAM last (it is the
       scarce pool; a RAM/PHYCONT-preferring allocation should not eat
       it while slower memory remains). This is gpu_alloc_mapped_
       aligned's fallback shape with the order made explicit. */
    MemKind order[MEM_KIND_COUNT + 1] = {preferred, MEM_RAM, MEM_PHYCONT, MEM_CDRAM};
    for (int i = 0; i < MEM_KIND_COUNT + 1; i++) {
        bool duplicate = false;
        for (int j = 0; j < i; j++)
            if (order[j] == order[i])
                duplicate = true;
        if (duplicate || order[i] < 0 || order[i] >= MEM_KIND_COUNT)
            continue;
        Pool &pool = pools[order[i]];
        if (!pool.mspace)
            continue;
        void *ptr = sceClibMspaceMemalign(pool.mspace, alignment, size);
        if (ptr)
            return ptr;
    }
    /* Last resort, vitaGL's use_extra_mem: the mapped newlib heap. */
    if (heapBase) {
        void *ptr = memalign(alignment, size);
        if (ptr) {
            heapFallbacks++;
            if (heapFallbacks <= 5)
                VitaLog("scegxm: GpuAlloc %u bytes fell back to the newlib heap (fallbacks=%u)",
                        size, heapFallbacks);
            return ptr;
        }
    }
    allocFailures++;
    if (allocFailures <= 20)
        VitaLog("scegxm: GpuAlloc %u bytes align %u preferred %d FAILED (failures=%u)", size,
                alignment, (int)preferred, allocFailures);
    if (allocFailures == 1)
        LogMemory("alloc failure");
    return NULL;
}

void GpuFreeNow(void *ptr)
{
    if (!ptr)
        return;
    Pool *pool = PoolForPointer(ptr);
    if (pool) {
        sceClibMspaceFree(pool->mspace, ptr);
        return;
    }
    if (InHeap(ptr)) {
        free(ptr);
        return;
    }
    static unsigned int unknownFrees;
    unknownFrees++;
    if (unknownFrees <= 10)
        VitaLog("scegxm: GpuFreeNow of unknown pointer %p, leaking it (unknown=%u)", ptr,
                unknownFrees);
}

void GpuFreeDeferred(void *ptr)
{
    if (!ptr)
        return;
    if (deferredCount == deferredCapacity) {
        unsigned int newCapacity = deferredCapacity ? deferredCapacity * 2 : 256;
        DeferredFree *grown =
            (DeferredFree *)realloc(deferredFrees, newCapacity * sizeof(DeferredFree));
        if (!grown) {
            /* Leaking beats freeing memory the GPU may still read. */
            VitaLog("scegxm: deferred-free list grow failed, leaking %p", ptr);
            return;
        }
        deferredFrees = grown;
        deferredCapacity = newCapacity;
    }
    deferredFrees[deferredCount].ptr = ptr;
    deferredFrees[deferredCount].dueSwap = swapCounter + 4;
    deferredCount++;
}

unsigned int SwapCount()
{
    return swapCounter;
}

void AgeDeferredFrees()
{
    unsigned int kept = 0;
    for (unsigned int i = 0; i < deferredCount; i++) {
        if (deferredFrees[i].dueSwap <= swapCounter)
            GpuFreeNow(deferredFrees[i].ptr);
        else
            deferredFrees[kept++] = deferredFrees[i];
    }
    deferredCount = kept;
}

void LogMemory(const char *where)
{
    for (int i = 0; i < MEM_KIND_COUNT; i++) {
        Pool &pool = pools[i];
        if (!pool.mspace) {
            VitaLog("scegxm: mem %s pool %s absent", where, pool.name);
            continue;
        }
        SceClibMspaceStats stats;
        memset(&stats, 0, sizeof(stats));
        sceClibMspaceMallocStats(pool.mspace, &stats);
        VitaLog("scegxm: mem %s pool %s size=%uKB used=%uKB free=%uKB peak=%uKB", where,
                pool.name, pool.size / 1024, (unsigned int)stats.current_in_use / 1024,
                (unsigned int)(stats.capacity - stats.current_in_use) / 1024,
                (unsigned int)stats.peak_in_use / 1024);
    }
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    sceKernelGetFreeMemorySize(&info);
    VitaLog("scegxm: mem %s heapMapped=%uKB heapFallbacks=%u allocFailures=%u deferred=%u "
            "freeUser=%dKB freeCdram=%dKB freePhycont=%dKB",
            where, heapSize / 1024, heapFallbacks, allocFailures, deferredCount,
            info.size_user / 1024, info.size_cdram / 1024, info.size_phycont / 1024);
}

/* ---- device bring-up ---- */

bool DeviceInit(int width, int height)
{
    if (deviceUp) {
        if (width != displayWidth || height != displayHeight)
            VitaLog("scegxm: DeviceInit %dx%d ignored, already up at %dx%d", width, height,
                    displayWidth, displayHeight);
        return true;
    }
    if (width <= 0 || height <= 0) {
        VitaLog("scegxm: DeviceInit bad size %dx%d", width, height);
        return false;
    }
    displayWidth = width;
    displayHeight = height;
    displayStride = (int)AlignUp((unsigned int)width, 64);
    VitaLog("scegxm: DeviceInit %dx%d stride %d", displayWidth, displayHeight, displayStride);

    if (!gxmInitialized) {
        SceGxmInitializeParams params;
        memset(&params, 0, sizeof(params));
        params.flags = 0;
        params.displayQueueMaxPendingCount = kDisplayBuffers - 1;
        params.displayQueueCallback = GxmDisplayQueueCallback;
        params.displayQueueCallbackDataSize = sizeof(DisplayCallbackData);
        params.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
        int rc = sceGxmInitialize(&params);
        VitaLog("scegxm: sceGxmInitialize rc=0x%08x paramBuffer=%uKB", (unsigned int)rc,
                (unsigned int)params.parameterBufferSize / 1024);
        if (rc < 0)
            return false;
        gxmInitialized = true;
    }

    if (!InitPools())
        return false;

    if (!context) {
        static void *vdmRing, *vertexRing, *fragmentRing, *fragmentUsse;
        static unsigned int fragmentUsseOffset;
        if (!vdmRing)
            vdmRing = GpuAlloc(SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE, 4096, MEM_CDRAM);
        if (!vertexRing)
            vertexRing = GpuAlloc(SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE, 4096, MEM_CDRAM);
        if (!fragmentRing)
            fragmentRing = GpuAlloc(SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE, 4096, MEM_CDRAM);
        if (!fragmentUsse) {
            fragmentUsse =
                GpuAlloc(SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, 4096, MEM_RAM);
            if (fragmentUsse) {
                int rc = sceGxmMapFragmentUsseMemory(
                    fragmentUsse, SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE,
                    &fragmentUsseOffset);
                VitaLog("scegxm: context fragment USSE map rc=0x%08x offset=%u",
                        (unsigned int)rc, fragmentUsseOffset);
                if (rc < 0)
                    return false;
            }
        }
        void *hostMem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
        if (!vdmRing || !vertexRing || !fragmentRing || !fragmentUsse || !hostMem) {
            VitaLog("scegxm: context buffers failed vdm=%p vertex=%p fragment=%p usse=%p "
                    "host=%p", vdmRing, vertexRing, fragmentRing, fragmentUsse, hostMem);
            return false;
        }
        SceGxmContextParams params;
        memset(&params, 0, sizeof(params));
        params.hostMem = hostMem;
        params.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
        params.vdmRingBufferMem = vdmRing;
        params.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
        params.vertexRingBufferMem = vertexRing;
        params.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
        params.fragmentRingBufferMem = fragmentRing;
        params.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
        params.fragmentUsseRingBufferMem = fragmentUsse;
        params.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
        params.fragmentUsseRingBufferOffset = fragmentUsseOffset;
        int rc = sceGxmCreateContext(&params, &context);
        VitaLog("scegxm: sceGxmCreateContext rc=0x%08x context=%p", (unsigned int)rc,
                (void *)context);
        if (rc < 0 || !context) {
            context = NULL;
            return false;
        }
        sceGxmSetTwoSidedEnable(context, SCE_GXM_TWO_SIDED_ENABLED);
    }

    if (!patcher) {
        const unsigned int kPatcherBufferSize = 1024 * 1024;
        static void *patcherBuffer, *vertexUsse, *fragmentUsse;
        static unsigned int vertexUsseOffset, fragmentUsseOffset;
        if (!patcherBuffer)
            patcherBuffer = GpuAlloc(kPatcherBufferSize, 4096, MEM_CDRAM);
        if (!vertexUsse) {
            vertexUsse = GpuAlloc(kPatcherBufferSize, 4096, MEM_RAM);
            if (vertexUsse) {
                int rc = sceGxmMapVertexUsseMemory(vertexUsse, kPatcherBufferSize,
                                                   &vertexUsseOffset);
                VitaLog("scegxm: patcher vertex USSE map rc=0x%08x offset=%u", (unsigned int)rc,
                        vertexUsseOffset);
                if (rc < 0)
                    return false;
            }
        }
        if (!fragmentUsse) {
            fragmentUsse = GpuAlloc(kPatcherBufferSize, 4096, MEM_RAM);
            if (fragmentUsse) {
                int rc = sceGxmMapFragmentUsseMemory(fragmentUsse, kPatcherBufferSize,
                                                     &fragmentUsseOffset);
                VitaLog("scegxm: patcher fragment USSE map rc=0x%08x offset=%u",
                        (unsigned int)rc, fragmentUsseOffset);
                if (rc < 0)
                    return false;
            }
        }
        if (!patcherBuffer || !vertexUsse || !fragmentUsse) {
            VitaLog("scegxm: patcher buffers failed buffer=%p vertexUsse=%p fragmentUsse=%p",
                    patcherBuffer, vertexUsse, fragmentUsse);
            return false;
        }
        SceGxmShaderPatcherParams params;
        memset(&params, 0, sizeof(params));
        params.userData = NULL;
        params.hostAllocCallback = GxmPatcherHostAlloc;
        params.hostFreeCallback = GxmPatcherHostFree;
        params.bufferMem = patcherBuffer;
        params.bufferMemSize = kPatcherBufferSize;
        params.vertexUsseMem = vertexUsse;
        params.vertexUsseMemSize = kPatcherBufferSize;
        params.vertexUsseOffset = vertexUsseOffset;
        params.fragmentUsseMem = fragmentUsse;
        params.fragmentUsseMemSize = kPatcherBufferSize;
        params.fragmentUsseOffset = fragmentUsseOffset;
        int rc = sceGxmShaderPatcherCreate(&params, &patcher);
        VitaLog("scegxm: sceGxmShaderPatcherCreate rc=0x%08x patcher=%p", (unsigned int)rc,
                (void *)patcher);
        if (rc < 0 || !patcher) {
            patcher = NULL;
            return false;
        }
    }

    if (!displayTarget) {
        SceGxmRenderTargetParams params;
        memset(&params, 0, sizeof(params));
        params.flags = 0;
        params.width = (uint16_t)displayWidth;
        params.height = (uint16_t)displayHeight;
        /* vitaGL's display value: 1. scenesPerFrame partitions the
           parameter buffer per expected scene; 8 on a 720x408 MSAA2x
           target slices it eight ways and SGX drops tiles silently
           on overflow. Extra scenes in a frame serialise, which is
           the proven behaviour. */
        params.scenesPerFrame = 1;
        params.multisampleMode = SCE_GXM_MULTISAMPLE_2X;
        params.multisampleLocations = 0;
        params.driverMemBlock = -1;
        int rc = sceGxmCreateRenderTarget(&params, &displayTarget);
        VitaLog("scegxm: display render target %dx%d msaa2x scenesPerFrame=1 rc=0x%08x",
                displayWidth, displayHeight, (unsigned int)rc);
        if (rc < 0 || !displayTarget) {
            displayTarget = NULL;
            return false;
        }
    }

    for (int i = 0; i < kDisplayBuffers; i++) {
        if (displaySurfaceReady[i])
            continue;
        unsigned int surfaceSize =
            AlignUp(4u * (unsigned int)displayStride * (unsigned int)displayHeight, 1024 * 1024);
        if (!displaySurfaceAddr[i]) {
            displaySurfaceAddr[i] = GpuAlloc(surfaceSize, 4096, MEM_CDRAM);
            if (!displaySurfaceAddr[i]) {
                VitaLog("scegxm: display surface %d alloc %uKB failed", i, surfaceSize / 1024);
                return false;
            }
            memset(displaySurfaceAddr[i], 0,
                   4u * (unsigned int)displayStride * (unsigned int)displayHeight);
        }
        int rc = sceGxmColorSurfaceInit(&displaySurfaces[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8,
                                        SCE_GXM_COLOR_SURFACE_LINEAR,
                                        SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE,
                                        SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                        (unsigned int)displayWidth, (unsigned int)displayHeight,
                                        (unsigned int)displayStride, displaySurfaceAddr[i]);
        VitaLog("scegxm: display surface %d addr=%p size=%uKB init rc=0x%08x", i,
                displaySurfaceAddr[i], surfaceSize / 1024, (unsigned int)rc);
        if (rc < 0)
            return false;
        if (!displaySync[i]) {
            rc = sceGxmSyncObjectCreate(&displaySync[i]);
            VitaLog("scegxm: display sync object %d rc=0x%08x", i, (unsigned int)rc);
            if (rc < 0 || !displaySync[i])
                return false;
        }
        displaySurfaceReady[i] = true;
    }

    if (!displayDepthReady) {
        /* vitaGL's initDepthStencilBuffer at MSAA 2x: tile-aligned
           stride, twice the samples allocated, stride in samples is
           the aligned width (only 4x doubles it there). */
        unsigned int alignedW = AlignUp((unsigned int)displayWidth, SCE_GXM_TILE_SIZEX);
        unsigned int alignedH = AlignUp((unsigned int)displayHeight, SCE_GXM_TILE_SIZEY);
        unsigned int samples = alignedW * alignedH * 2;
        if (!displayDepthAddr)
            displayDepthAddr = GpuAlloc(4 * samples, 4096, MEM_CDRAM);
        if (!displayStencilAddr)
            displayStencilAddr = GpuAlloc(samples, 4096, MEM_CDRAM);
        if (!displayDepthAddr || !displayStencilAddr) {
            VitaLog("scegxm: display depth/stencil alloc failed depth=%p stencil=%p samples=%u",
                    displayDepthAddr, displayStencilAddr, samples);
            return false;
        }
        int rc = sceGxmDepthStencilSurfaceInit(&displayDepthSurface,
                                               SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M_S8,
                                               SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR, alignedW,
                                               displayDepthAddr, displayStencilAddr);
        VitaLog("scegxm: display depth/stencil DF32M_S8 stride=%u samples=%u depth=%p "
                "stencil=%p rc=0x%08x", alignedW, samples, displayDepthAddr, displayStencilAddr,
                (unsigned int)rc);
        if (rc < 0)
            return false;
        displayDepthReady = true;
    }

    currentTarget = NULL;
    sceneOpen = false;
    frontBuffer = 0;
    backBuffer = 0; /* vitaGL's start: first present queues old==new==0 */
    state = PipelineState();
    deviceUp = true;
    VitaLog("scegxm: device up %dx%d stride %d triple buffer msaa2x", displayWidth,
            displayHeight, displayStride);
    LogMemory("init");
    return true;
}

/* ---- scene / present ---- */

void EndSceneIfOpen()
{
    if (!sceneOpen)
        return;
    sceneOpen = false;
    int rc = sceGxmEndScene(context, NULL, NULL);
    if (rc < 0)
        VitaLog("scegxm: sceGxmEndScene rc=0x%08x", (unsigned int)rc);
}

bool EnsureScene()
{
    if (!deviceUp || !context)
        return false;
    if (sceneOpen)
        return true;
    int rc;
    if (currentTarget) {
        currentTarget->InitGpu();
        if (!currentTarget->renderTarget) {
            static unsigned int logged;
            if (logged++ < 10)
                VitaLog("scegxm: target %ux%u has no render target, scene skipped",
                        currentTarget->GetWidth(), currentTarget->GetHeight());
            return false;
        }
        rc = sceGxmBeginScene(context, 0, currentTarget->renderTarget, NULL, NULL, NULL,
                              &currentTarget->colorSurface,
                              TargetHasDepth(currentTarget) ? &currentTarget->depthSurface
                                                             : NULL);
    } else {
        rc = sceGxmBeginScene(context, 0, displayTarget, NULL, NULL, displaySync[backBuffer],
                              &displaySurfaces[backBuffer], &displayDepthSurface);
    }
    if (rc < 0) {
        VitaLog("scegxm: sceGxmBeginScene target=%p rc=0x%08x", (void *)currentTarget,
                (unsigned int)rc);
        return false;
    }
    sceneOpen = true;
    sceneCount++;
    /* sceGxm resets viewport/region clip at scene boundaries (vitaGL
       reapplies both in sceneReset); applying the full tracked state
       here makes command order around scene switches irrelevant. */
    ApplyContextState();
    return true;
}

void TargetSelected(GxmRenderTarget *target)
{
    EndSceneIfOpen();
    currentTarget = target;
    /* es2's rqTargetSelect resets the viewport to the whole target;
       mirror it. Scissor is not reset there and is not reset here. */
    state.viewportSet = false;
}

GxmRenderTarget *CurrentTarget()
{
    return currentTarget;
}

unsigned int CurrentTargetWidth()
{
    return currentTarget ? currentTarget->GetWidth() : (unsigned int)displayWidth;
}

unsigned int CurrentTargetHeight()
{
    return currentTarget ? currentTarget->GetHeight() : (unsigned int)displayHeight;
}

bool CurrentTargetIsBackBuffer()
{
    return currentTarget == NULL;
}

SceGxmColorFormat CurrentColorFormat()
{
    if (currentTarget && currentTarget->GetColorType() == TCT_RGB_565)
        return SCE_GXM_COLOR_FORMAT_R5G6B5;
    return SCE_GXM_COLOR_FORMAT_A8B8G8R8;
}

SceGxmMultisampleMode CurrentMultisample()
{
    /* Display scenes are MSAA 2x; render-target scenes are not
       (RQGXMTexture.cpp creates target render targets at
       SCE_GXM_MULTISAMPLE_NONE, as their colour surfaces are sampled
       directly with no resolve). Fragment variants key on this, so
       the two must stay in step. */
    return currentTarget ? SCE_GXM_MULTISAMPLE_NONE : SCE_GXM_MULTISAMPLE_2X;
}

void Present(bool vsync)
{
    if (!deviceUp) {
        static bool logged;
        if (!logged) {
            logged = true;
            VitaLog("scegxm: Present before DeviceInit, ignored");
        }
        return;
    }
    if (currentTarget) {
        static bool logged;
        if (!logged) {
            logged = true;
            VitaLog("scegxm: Present with a render target selected, presenting the back "
                    "buffer anyway");
        }
    }
    /* Diag probe 3, drawn last so nothing the game drew can cover
       it: green quad over the centre half, white quad in the
       top-left quarter (orientation marker; the yellow CPU stripe
       paints over its top rows). Opening the scene here when the
       frame had none also proves an otherwise empty present.
       State is not restored: the scene ends right below and the
       next scene reapplies the tracked state in EnsureScene. */
    {
        unsigned int diagFrame = swapCounter + 1;
        bool diagLog = diagFrame <= 3 || diagFrame % 600 == 0;
        if (!currentTarget && EnsureScene()) {
            float w = (float)displayWidth;
            float h = (float)displayHeight;
            int greenRc = DrawDiagQuad(w * 0.5f, h * 0.5f, w * 0.25f, -h * 0.25f, 0.0f, 1.0f,
                                       0.0f);
            int whiteRc = DrawDiagQuad(w * 0.125f, h * 0.125f, w * 0.125f, -h * 0.125f, 1.0f,
                                       1.0f, 1.0f);
            diagQuadCount++;
            if (diagLog || greenRc < 0 || whiteRc < 0)
                VitaLog("scegxm-diag: present frame=%u quad green-centre rc=0x%08x "
                        "white-topleft rc=0x%08x draws=%u scenes=%u clears=%u quads=%u "
                        "callbacks=%u skipped=%u",
                        diagFrame, (unsigned int)greenRc, (unsigned int)whiteRc, drawCount,
                        sceneCount, diagClearCount, diagQuadCount, diagCallbackCount,
                        skippedDraws);
        } else if (diagLog) {
            VitaLog("scegxm-diag: present frame=%u quad SKIPPED target=%p draws=%u scenes=%u "
                    "clears=%u quads=%u callbacks=%u",
                    diagFrame, (void *)currentTarget, drawCount, sceneCount, diagClearCount,
                    diagQuadCount, diagCallbackCount);
        }
    }
    EndSceneIfOpen();
    DisplayCallbackData data;
    data.addr = displaySurfaceAddr[backBuffer];
    data.vsync = vsync ? 1 : 0;
    int rc = sceGxmDisplayQueueAddEntry(displaySync[frontBuffer], displaySync[backBuffer],
                                        &data);
    if (rc < 0)
        VitaLog("scegxm: sceGxmDisplayQueueAddEntry front=%d back=%d rc=0x%08x", frontBuffer,
                backBuffer, (unsigned int)rc);
    frontBuffer = backBuffer;
    backBuffer = (backBuffer + 1) % kDisplayBuffers;
    swapCounter++;
    AgeDeferredFrees();

    periodDraws += drawCount;
    periodScenes += sceneCount;
    periodFrames++;
    if (swapCounter <= 3 || swapCounter % 600 == 0) {
        VitaLog("scegxm: present frame=%u draws=%u avgDraws=%u scenes=%u avgScenes=%u "
                "skipped=%u vsync=%d",
                swapCounter, drawCount,
                periodFrames ? periodDraws / periodFrames : 0, sceneCount,
                periodFrames ? periodScenes / periodFrames : 0, skippedDraws, vsync ? 1 : 0);
        if (swapCounter % 600 == 0)
            LogMemory("present");
        periodDraws = 0;
        periodScenes = 0;
        periodFrames = 0;
    }
    drawCount = 0;
    sceneCount = 0;
}

/* ---- tracked state ---- */

void ApplyContextState()
{
    if (!deviceUp || !context || !sceneOpen)
        return;
    sceGxmSetTwoSidedEnable(context, SCE_GXM_TWO_SIDED_ENABLED);
    sceGxmSetFrontFragmentProgramEnable(context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetBackFragmentProgramEnable(context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);

    SceGxmDepthFunc depthFunc =
        state.depthRead ? DepthFuncFromRQ(state.depthFunc) : SCE_GXM_DEPTH_FUNC_ALWAYS;
    sceGxmSetFrontDepthFunc(context, depthFunc);
    sceGxmSetBackDepthFunc(context, depthFunc);
    SceGxmDepthWriteMode depthWrite =
        state.depthWrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
    sceGxmSetFrontDepthWriteEnable(context, depthWrite);
    sceGxmSetBackDepthWriteEnable(context, depthWrite);

    /* ZBias: es2 sets glPolygonOffset(-0.15625, -0.015625), which
       vitaGL casts to the integer sceGxm depth bias -- both values
       truncate to 0, so the proven build's zbias is a no-op on the
       device. Matching that proven behaviour (0, 0) instead of
       inventing a scale for the integer bias; if a scale is ever
       proven on hardware, it belongs here and nowhere else. */
    sceGxmSetFrontDepthBias(context, 0, 0);
    sceGxmSetBackDepthBias(context, 0, 0);

    if (state.stencilEnabled) {
        SceGxmStencilFunc func = StencilFuncFromRQ(state.stencilFunc);
        SceGxmStencilOp fail = StencilOpFromRQ(state.stencilFail);
        SceGxmStencilOp depthFail = StencilOpFromRQ(state.stencilDepthFail);
        SceGxmStencilOp pass = StencilOpFromRQ(state.stencilPass);
        unsigned char compareMask = (unsigned char)(state.stencilCompareMask & 0xff);
        unsigned char writeMask = (unsigned char)(state.stencilWriteMask & 0xff);
        sceGxmSetFrontStencilFunc(context, func, fail, depthFail, pass, compareMask, writeMask);
        sceGxmSetBackStencilFunc(context, func, fail, depthFail, pass, compareMask, writeMask);
        sceGxmSetFrontStencilRef(context, state.stencilRef & 0xff);
        sceGxmSetBackStencilRef(context, state.stencilRef & 0xff);
    } else {
        sceGxmSetFrontStencilFunc(context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                                  SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0, 0);
        sceGxmSetBackStencilFunc(context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                                 SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0, 0);
    }

    sceGxmSetCullMode(context, CullModeFromState());
    ApplyViewportAndScissor();
}

SceGxmBlendInfo CurrentBlendInfo()
{
    SceGxmBlendInfo blend;
    memset(&blend, 0, sizeof(blend));
    blend.colorMask = (uint8_t)ColorMaskFromRQ(state.colorWriteMask);
    if (!state.blendEnabled) {
        /* vitaGL's change_blend_mask shape: func NONE, factors the
           usual alpha ones (ignored, but the patcher hashes them). */
        blend.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
        blend.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        blend.colorSrc = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        blend.colorDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        blend.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
        return blend;
    }
    blend.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    blend.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    blend.colorSrc = BlendFactorFromRQ(state.blendSrc);
    blend.colorDst = BlendFactorFromRQ(state.blendDst);
    if (state.blendSeparateAlpha) {
        /* es2's special case: (zero, 1-srcColor) colour blends alpha
           with (one, one) instead. */
        blend.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        blend.alphaDst = SCE_GXM_BLEND_FACTOR_ONE;
    } else {
        blend.alphaSrc = blend.colorSrc;
        blend.alphaDst = blend.colorDst;
    }
    return blend;
}

/* ---- clear ---- */

void ClearTarget(unsigned int flags, const RQVector &color, float depth, int stencil)
{
    if (!flags)
        return;
    if (!EnsureScene())
        return;
    if (!BuildClearPrograms()) {
        static bool logged;
        if (!logged) {
            logged = true;
            VitaLog("scegxm: clear skipped, clear shader unavailable (flags=0x%x)", flags);
        }
        return;
    }
    bool clearColor = (flags & CC_Color) != 0;
    bool clearDepth = (flags & CC_Depth) != 0;
    bool clearStencil = (flags & CC_Stencil) != 0;
    bool hasDepth = !currentTarget || TargetHasDepth(currentTarget);
    /* Diag probe 2: a display colour clear is forced magenta with
       the colour mask forced all-on, so neither the game's clear
       colour nor a zero mask can hide it; both originals are
       logged. The scissor is deliberately left as tracked (the
       clear path applies it below), so a magenta rectangle smaller
       than the screen names the scissor. Render-target clears are
       untouched. Depth/stencil clearing is unchanged. */
    RQVector effectiveColor = color;
    unsigned int rqMask = clearColor ? (state.colorWriteMask & 0xf) : 0;
    if (!currentTarget && clearColor) {
        diagClearCount++;
        if (diagClearCount <= 5 || diagClearCount % 600 == 0)
            VitaLog("scegxm-diag: clear #%u display forced magenta flags=0x%x origColor="
                    "%.3f,%.3f,%.3f,%.3f origMask=0x%x scissor=%d %d,%d %ux%u viewport=%d "
                    "%d,%d %ux%u",
                    diagClearCount, flags, (double)color.r, (double)color.g, (double)color.b,
                    (double)color.a, rqMask, state.scissorEnabled ? 1 : 0, state.scissorX,
                    state.scissorY, state.scissorW, state.scissorH,
                    state.viewportSet ? 1 : 0, state.viewportX, state.viewportY,
                    state.viewportW, state.viewportH);
        effectiveColor = RQVector(1.0f, 0.0f, 1.0f, 1.0f);
        rqMask = 0xf;
    }
    SceGxmFragmentProgram *fragmentProgram =
        ClearFragmentProgram(CurrentMultisample(), rqMask);
    if (!fragmentProgram)
        return;

    unsigned int targetW = CurrentTargetWidth();
    unsigned int targetH = CurrentTargetHeight();

    /* glClear ignores the viewport and the depth test, respects the
       scissor and the write masks, and never blends. So: fullscreen
       viewport over the whole target, region clip left as the
       tracked scissor set it (ApplyContextState in EnsureScene, and
       reapplied below on restore), depth func ALWAYS, and the masks
       honoured the way vitaGL's glClear honours them. */
    ApplyViewportAndScissor(); /* region clip from tracked scissor */
    GXM_SET_VIEWPORT(context, (float)targetW * 0.5f, (float)targetW * 0.5f,
                     (float)targetH * 0.5f, -(float)targetH * 0.5f, 0.5f, 0.5f);
    sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    SceGxmDepthWriteMode depthWrite = (clearDepth && hasDepth && state.depthWrite)
                                          ? SCE_GXM_DEPTH_WRITE_ENABLED
                                          : SCE_GXM_DEPTH_WRITE_DISABLED;
    sceGxmSetFrontDepthWriteEnable(context, depthWrite);
    sceGxmSetBackDepthWriteEnable(context, depthWrite);
    sceGxmSetFrontDepthBias(context, 0, 0);
    sceGxmSetBackDepthBias(context, 0, 0);
    sceGxmSetFrontPolygonMode(context, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(context, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);

    if (clearStencil && hasDepth) {
        unsigned char writeMask = (unsigned char)(state.stencilWriteMask & 0xff);
        sceGxmSetFrontStencilFunc(context, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                  SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                                  SCE_GXM_STENCIL_OP_REPLACE, 0xff, writeMask);
        sceGxmSetBackStencilFunc(context, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                 SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                                 SCE_GXM_STENCIL_OP_REPLACE, 0xff, writeMask);
        sceGxmSetFrontStencilRef(context, (unsigned int)stencil & 0xff);
        sceGxmSetBackStencilRef(context, (unsigned int)stencil & 0xff);
    } else {
        sceGxmSetFrontStencilFunc(context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                                  SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0xff, 0xff);
        sceGxmSetBackStencilFunc(context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                                 SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0xff, 0xff);
    }

    SceGxmFragmentProgramMode fragmentEnable =
        clearColor ? SCE_GXM_FRAGMENT_PROGRAM_ENABLED : SCE_GXM_FRAGMENT_PROGRAM_DISABLED;
    sceGxmSetFrontFragmentProgramEnable(context, fragmentEnable);
    sceGxmSetBackFragmentProgramEnable(context, fragmentEnable);
    sceGxmSetVertexProgram(context, clearPrograms.vertexProgram);
    sceGxmSetFragmentProgram(context, fragmentProgram);

    void *vertexUniforms = NULL;
    int rc = sceGxmReserveVertexDefaultUniformBuffer(context, &vertexUniforms);
    if (rc >= 0 && vertexUniforms) {
        float depthNdc = ClampFloat(depth, 0.0f, 1.0f) * 2.0f - 1.0f;
        sceGxmSetUniformDataF(vertexUniforms, clearPrograms.depthParam, 0, 1, &depthNdc);
    }
    void *fragmentUniforms = NULL;
    rc = sceGxmReserveFragmentDefaultUniformBuffer(context, &fragmentUniforms);
    if (rc >= 0 && fragmentUniforms) {
        float rgba[4] = {effectiveColor.r, effectiveColor.g, effectiveColor.b,
                         effectiveColor.a};
        sceGxmSetUniformDataF(fragmentUniforms, clearPrograms.colorParam, 0, 4, rgba);
    }

    sceGxmSetVertexStream(context, 0, clearPrograms.quad);
    const void *indices = (const char *)clearPrograms.quad + 4 * 3 * sizeof(float);
    rc = sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLE_FAN, SCE_GXM_INDEX_FORMAT_U16, indices,
                    4);
    if (rc < 0)
        VitaLog("scegxm: clear draw rc=0x%08x flags=0x%x", (unsigned int)rc, flags);

    /* Tracked state back on; the programs stay bound and the next
       draw's BindForDraw rebinds its own. Polygon mode is left at
       fill, the only mode the draw path leaves behind. */
    ApplyContextState();
}

/* rqInit's early build, so a clear-shader failure is in the log at
   boot and the first clear does not hitch on the compile. Not in
   RQGXM.h: only this file's rqInit calls it. */
bool BuildClearProgramsForInit()
{
    return BuildClearPrograms();
}

} // namespace gxm

namespace gxm {
bool BuildClearProgramsForInit();
}

/* ---- window layer entry points (declared in port/vita/window_vita.cpp) ---- */

bool GxmWindowInit(int width, int height)
{
    return gxm::DeviceInit(width, height);
}

void GxmWindowSwap(bool vsync)
{
    gxm::Present(vsync);
}

/* ---- state / misc queue commands ---- */

void RQ_Command_rqEnableDepthRead(char *&qData)
{
    gxm::state.depthRead = RQ_PopFromQueue<unsigned int>(qData) != 0;
}

void RQ_Command_rqEnableDepthWrite(char *&qData)
{
    gxm::state.depthWrite = RQ_PopFromQueue<unsigned int>(qData) != 0;
}

void RQ_Command_rqEnableBlend(char *&qData)
{
    gxm::state.blendEnabled = RQ_PopFromQueue<unsigned int>(qData) != 0;
}

void RQ_Command_rqBlendFunc(char *&qData)
{
    gxm::state.blendSrc = (RQBlendFactor)RQ_PopFromQueue<unsigned int>(qData);
    gxm::state.blendDst = (RQBlendFactor)RQ_PopFromQueue<unsigned int>(qData);
    /* es2: the multiplicative blend (zero, 1-srcColor) blends alpha
       with (one, one) instead. */
    gxm::state.blendSeparateAlpha =
        gxm::state.blendSrc == RBF_Zero && gxm::state.blendDst == RBF_InvSrcColor;
}

void RQ_Command_rqDepthFunc(char *&qData)
{
    gxm::state.depthFunc = (RQDepthFunc)RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqEnableStencil(char *&qData)
{
    gxm::state.stencilEnabled = RQ_PopFromQueue<unsigned int>(qData) != 0;
}

void RQ_Command_rqStencilFunc(char *&qData)
{
    gxm::state.stencilFunc = (RQDepthFunc)RQ_PopFromQueue<unsigned int>(qData);
    gxm::state.stencilRef = RQ_PopFromQueue<unsigned int>(qData);
    gxm::state.stencilCompareMask = RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqStencilOp(char *&qData)
{
    gxm::state.stencilFail = (RQStencilOp)RQ_PopFromQueue<unsigned int>(qData);
    gxm::state.stencilDepthFail = (RQStencilOp)RQ_PopFromQueue<unsigned int>(qData);
    gxm::state.stencilPass = (RQStencilOp)RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqStencilWriteMask(char *&qData)
{
    gxm::state.stencilWriteMask = RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqSetCull(char *&qData)
{
    gxm::state.cullMode = (RQCullMode)RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqDisableCull(char *&qData)
{
    gxm::state.cullDisabled = RQ_PopFromQueue<unsigned int>(qData) != 0;
}

void RQ_Command_rqSetAlphaTest(char *&qData)
{
    unsigned int func = RQ_PopFromQueue<unsigned int>(qData);
    float value = RQ_PopFromQueue<float>(qData);
    /* No fixed-function alpha test in sceGxm; the generated shaders
       discard in the fragment shader, as they already do on es2
       (GL_NEVER there means no test). Tracked nowhere else. */
    static bool logged;
    if (!logged) {
        logged = true;
        VitaLog("scegxm: rqSetAlphaTest func=%u value=%f is a no-op, alpha test lives in the "
                "shader", func, (double)value);
    }
}

void RQ_Command_rqSetZBias(char *&qData)
{
    gxm::state.zbias = RQ_PopFromQueue<unsigned int>(qData) != 0;
}

void RQ_Command_rqSetWindingOrder(char *&qData)
{
    gxm::state.winding = (RQWindingOrder)RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqColorWriteMask(char *&qData)
{
    gxm::state.colorWriteMask = RQ_PopFromQueue<unsigned int>(qData) & 0xf;
}

void RQ_Command_rqTargetViewport(char *&qData)
{
    gxm::state.viewportX = RQ_PopFromQueue<int>(qData);
    gxm::state.viewportY = RQ_PopFromQueue<int>(qData);
    gxm::state.viewportW = RQ_PopFromQueue<unsigned int>(qData);
    gxm::state.viewportH = RQ_PopFromQueue<unsigned int>(qData);
    gxm::state.viewportSet = true;
}

void RQ_Command_rqTargetScissor(char *&qData)
{
    int x = RQ_PopFromQueue<int>(qData);
    int y = RQ_PopFromQueue<int>(qData);
    unsigned int width = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int height = RQ_PopFromQueue<unsigned int>(qData);
    /* Same payload as es2: an empty rectangle turns the scissor off,
       y counts from the top. Stored GL-style (y from the bottom, of
       the target selected when the command runs). */
    if (x + y + (int)width + (int)height == 0) {
        gxm::state.scissorEnabled = false;
        return;
    }
    gxm::state.scissorEnabled = true;
    gxm::state.scissorX = x;
    gxm::state.scissorY = (int)gxm::CurrentTargetHeight() - (y + (int)height);
    gxm::state.scissorW = width;
    gxm::state.scissorH = height;
}

void RQ_Command_rqTargetClear(char *&qData)
{
    unsigned int flags = RQ_PopFromQueue<unsigned int>(qData);
    const RQVector *clearColor = RQ_GetFromQueue<RQVector>(qData);
    float clearDepth = RQ_PopFromQueue<float>(qData);
    int stencil = RQ_PopFromQueue<int>(qData);
    gxm::ClearTarget(flags, *clearColor, clearDepth, stencil);
}

void RQ_Command_rqInit(char *&qData)
{
    (void)qData;
    gxm::state = gxm::PipelineState();
    RQCaps[RQC_Depth24] = true;
    RQCaps[RQC_PackedDepthStencil] = true;
    RQCaps[RQC_NonLinearZ] = false;
    RQCaps[RQC_DXT] = true;
    RQCaps[RQC_ATC] = false;
    RQCaps[RQC_PVR] = false;
    RQCaps[RQC_RenderRGBA8] = true;
    RQCaps[RQC_Aniso] = true;
    RQCaps[RQC_LowMemory] = false;
    RQCaps[RQC_VertexState] = false;
    RQCaps[RQC_BinningControl] = false;
    RQCaps[RQC_AlphaTest] = false;
    RQCaps[RQC_IsAdreno320] = false;
    RQCaps[RQC_IsMali] = false;
    RQCaps[RQC_SlowGPU] = false;
    RQCaps[RQC_PS3] = false;
    RQMaxBones = 32;
    VitaLog("scegxm: rqinit deviceUp=%d display=%dx%d RQMaxBones=%d vendor=%s renderer=%s",
            gxm::deviceUp ? 1 : 0, gxm::displayWidth, gxm::displayHeight, RQMaxBones,
            RQGetVendor(), RQGetRenderer());
    /* Build the clear shader here, on the graphics thread before the
       first frame, so a compile failure is in the log at boot and
       the first clear does not hitch on it. */
    if (gxm::deviceUp)
        gxm::BuildClearProgramsForInit();
}

void RQ_Command_rqShutdown(char *&qData)
{
    (void)qData;
    /* The device belongs to the window layer and has no restart path
       (DeviceInit is idempotent, sceGxmInitialize is once), so this
       only closes any open scene. Pools/context/patcher stay up for
       the process lifetime, as vitaGL's did. */
    VitaLog("scegxm: rqShutdown, closing scene, device stays up");
    gxm::EndSceneIfOpen();
}

void RQ_Command_rqCleanup(char *&qData)
{
    (void)qData;
    static bool logged;
    if (!logged) {
        logged = true;
        VitaLog("scegxm: rqCleanup is a no-op (no dead-texture pool to trim here)");
    }
}

void RQ_Command_rqDebugMarker(char *&qData)
{
    (void)qData;
}

void RQ_Command_rqReadPixels(char *&qData)
{
    unsigned int x = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int y = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int width = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int height = RQ_PopFromQueue<unsigned int>(qData);
    void *dst = RQ_PopFromQueue<void *>(qData);
    /* Declared failure: no readback path in this build. Zero the
       destination so a screenshot comes out black instead of
       uninitialised memory. */
    if (dst && width && height)
        memset(dst, 0, (size_t)width * height * 4);
    static bool logged;
    if (!logged) {
        logged = true;
        VitaLog("scegxm: rqReadPixels %u,%u %ux%u unsupported, destination zeroed", x, y, width,
                height);
    }
}

void RQ_Command_rqSwapBuffers(char *&qData)
{
    (void)qData;
    gxm::Present(PortRendererSwapVsync());
    gxm::CpuArenaSwap();
}

/* ---- renderer glue ---- */

bool PortRendererCreateContext()
{
    /* The device already came up in GxmWindowInit on the main thread;
       this only reports it. */
    VitaLog("scegxm: PortRendererCreateContext deviceUp=%d", gxm::deviceUp ? 1 : 0);
    return gxm::deviceUp;
}

void PortRendererMakeCurrent(bool current)
{
    (void)current; /* one context, no current-thread notion in sceGxm */
}

bool PortRendererCanBlit()
{
    return false;
}

void PortRendererBindBackBuffer()
{
    gxm::TargetSelected(NULL); /* selects only; the next draw/clear opens the scene */
}

void PortRendererBlitFromBackBuffer(int srcX0, int srcY0, int srcX1, int srcY1, int dstX0,
                                   int dstY0, int dstX1, int dstY1)
{
    static bool logged;
    if (!logged) {
        logged = true;
        VitaLog("scegxm: PortRendererBlitFromBackBuffer %d,%d-%d,%d -> %d,%d-%d,%d unsupported "
                "in this build", srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1);
    }
}

void OS_ScreenSwapBuffers()
{
    gxm::Present(PortRendererSwapVsync());
    gxm::CpuArenaSwap();
}

const char *RQGetVendor()
{
    return "sceGxm";
}

const char *RQGetRenderer()
{
    return "PS Vita SGX543 sceGxm";
}

void ES2TargetsSetHighPrecision(bool on)
{
    static bool logged;
    if (!logged) {
        logged = true;
        VitaLog("scegxm: ES2TargetsSetHighPrecision(%d) is a no-op, targets stay 8-bit", on ? 1 : 0);
    }
}
