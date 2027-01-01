/* Branch sceGxm (Victor, 2026-12-26): native sceGxm render-queue
   backend replacing rq/es2+vitaGL in the GTASA_VITA_SCEGXM variant
   only (separate bubble GTASAGXM1 "LSVita sceGxm", same
   ux0:data/gtasa-pc data/saves). The playable vitaGL build never
   compiles this folder.

   Shape mirrors rq/es2: the main thread queues commands through
   RenderQueue, the graphics thread executes them here. Everything
   GPU-facing (context, scenes, patcher programs, texture memory)
   lives on the graphics thread, except GxmWindowInit, which the
   window layer calls on the main thread before the renderer opens
   (the same thread vitaGL was initialised on); the context is then
   used from the graphics thread, as vitaGL's was.

   First-build honesty: opaque + translucent scene draws, render
   targets, clear/viewport/scissor, blend/depth/stencil/cull state
   and the benchmark route are the target. Screenshot/readback,
   back-buffer blit/copy, gamma/FXAA/smooth passes and the PS2
   filter's front-buffer path are declared failures in the log
   until they get a sceGxm path of their own. */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include "../RenderQueue.h"
#include "../RQBuffer.h"
#include "../RQRenderTarget.h"
#include "../RQShader.h"
#include "../RQTexture.h"
#include "../RQVector.h"
#include "../../../../OSWrapper/OS_BASE/OS/OSSystem.h"
#include "../../../../glue/renderer_glue.h"
#include "vita_posix.h"
#include "gxm_shader.h"

extern int RQMaxBones;

namespace gxm {

/* ---- GPU memory (RQGXMDevice.cpp) ----
   Three mspace pools over memblocks mapped into sceGxm, the same
   shape vitaGL uses (mem_utils.c): CDRAM (fast, scarce), USER_RW
   uncached RAM, PHYCONT. The newlib heap is mapped too, so plain
   malloc memory (the render queue, CPU vertex arenas) is readable
   by the GPU. Frees of anything the GPU may still read are deferred
   four swaps (triple buffering + one), like the es2 texture pool. */
enum MemKind { MEM_CDRAM, MEM_RAM, MEM_PHYCONT, MEM_KIND_COUNT };

void *GpuAlloc(unsigned int size, unsigned int alignment, MemKind preferred);
void GpuFreeDeferred(void *ptr); /* NULL ok; freed after 4 swaps */
void GpuFreeNow(void *ptr);      /* only for never-submitted memory */
unsigned int SwapCount();
void AgeDeferredFrees(); /* at each present */
void LogMemory(const char *where);

/* ---- device / display / scene (RQGXMDevice.cpp) ---- */
extern SceGxmContext *context;
extern SceGxmShaderPatcher *patcher;
extern int displayWidth;
extern int displayHeight;
extern int displayStride; /* pixels */
extern bool deviceUp;
extern unsigned int drawCount;       /* this frame, for the log */
extern unsigned int skippedDraws;    /* cumulative, declared in log */
extern unsigned int sceneCount;

bool DeviceInit(int width, int height); /* GxmWindowInit's body */
/* Present the back buffer (ending any open scene first) and rotate.
   Called from OS_ScreenSwapBuffers (graphics thread) and from
   GxmWindowSwap (window layer; same present, vsync honoured). */
void Present(bool vsync);
/* Make sure a scene is open on the current target (or the back
   buffer). Returns false when the device is not up. */
bool EnsureScene();
void EndSceneIfOpen();
/* The current render target changed (or NULL = back buffer):
   closes the scene; the next draw/clear opens a fresh one. */
void TargetSelected(class GxmRenderTarget *target);
class GxmRenderTarget *CurrentTarget();
unsigned int CurrentTargetWidth();
unsigned int CurrentTargetHeight();
bool CurrentTargetIsBackBuffer();
SceGxmColorFormat CurrentColorFormat(); /* for fragment variants */
SceGxmMultisampleMode CurrentMultisample();

/* Tracked pipeline state, applied at draw time (blend is baked into
   the fragment program variant; the rest are context setters). */
struct PipelineState {
    bool blendEnabled;
    RQBlendFactor blendSrc, blendDst;
    bool blendSeparateAlpha; /* the (zero, 1-srcColor) special case */
    bool depthRead;
    bool depthWrite;
    RQDepthFunc depthFunc;
    bool stencilEnabled;
    RQDepthFunc stencilFunc;
    unsigned int stencilRef, stencilCompareMask, stencilWriteMask;
    RQStencilOp stencilFail, stencilDepthFail, stencilPass;
    RQCullMode cullMode;
    bool cullDisabled;
    RQWindingOrder winding;
    bool zbias;
    unsigned int colorWriteMask; /* R 1, G 2, B 4, A 8 */
    int viewportX, viewportY;
    unsigned int viewportW, viewportH;
    bool viewportSet;
    bool scissorEnabled;
    int scissorX, scissorY; /* GL-style, y from the bottom */
    unsigned int scissorW, scissorH;
    PipelineState();
};
extern PipelineState state;
void ApplyContextState(); /* depth/stencil/cull/viewport/scissor */
/* BlendInfo for the current state + colour mask (fragment variant key). */
SceGxmBlendInfo CurrentBlendInfo();

/* Clear the current target (colour/depth/stencil per flags),
   honouring viewport+scissor like glClear does. */
void ClearTarget(unsigned int flags, const RQVector &color, float depth, int stencil);

/* ---- buffers (RQGXMBuffer.cpp) ---- */
class GxmVertexBuffer : public RQVertexBuffer {
public:
    void *data; /* GPU memory, or NULL until first update */
    unsigned int size;
    unsigned int capacity;
    GxmVertexBuffer() : data(NULL), size(0), capacity(0) {}
};
class GxmIndexBuffer : public RQIndexBuffer {
public:
    void *data;
    unsigned int size;
    unsigned int capacity;
    GxmIndexBuffer(RQIndexBufferFormat f) : RQIndexBuffer(f), data(NULL), size(0), capacity(0) {}
};
extern GxmVertexBuffer *boundVertexBuffer;
extern const void *cpuVertexData; /* arena copy, or NULL */
extern unsigned int cpuVertexSize;
extern GxmIndexBuffer *boundIndexBuffer;
extern const void *cpuIndexData; /* arena copy, or NULL */
extern unsigned int cpuIndexSize;
extern RQVertexBufferDescription activeDesc;
extern bool descValid;
void CpuArenaSwap(); /* rotate CPU vertex/index arenas at present */
/* Sequential U16 indices 0..count-1 in GPU memory (non-indexed draws). */
const void *SequentialIndices(unsigned int count);

/* ---- shader (RQGXMShader.cpp) ---- */
class GxmShader : public RQShader {
public:
    unsigned int flags;
    SceGxmProgram *vertexGxp;   /* owned, free after unregister */
    SceGxmProgram *fragmentGxp; /* owned, free after unregister */
    SceGxmShaderPatcherId vertexId;
    SceGxmShaderPatcherId fragmentId;
    bool built;
    bool failed;
    /* constant values, main-thread written, graphics-thread read
       through the select command's payload (same split as es2) */
    float vectors[SCV_MAX][4];
    unsigned int vectorNumVals[SCV_MAX];
    float matrices[SCM_MAX][16];
    unsigned long long dirtyVectorMask;
    unsigned int dirtyMatrixMask;
    static float globalColor[4];
    static bool globalColorDirty;
    static GxmShader *activeShader;    /* graphics thread */
    static GxmShader *lastQueuedShader; /* main thread */
    /* graphics-thread copies, updated by rqSelectShader */
    float gpuVectors[SCV_MAX][4];
    float gpuMatrices[SCM_MAX][16];
    float gpuBones[32 * 3][4];
    int gpuBoneCount;
    float gpuGlobalColor[4];

    GxmShader();
    virtual ~GxmShader();
    bool Build(const char *pixelSource, const char *vertexSource, unsigned int withFlags);
    virtual void SetVectorConstant(RQShaderVectorConstantID id, const float *val, int numVals);
    virtual void SetMatrixConstant(RQShaderMatrixConstantID id, const float *val);
    virtual void SetBonesConstant(int boneCount, const float *val);
    virtual void SetColorAttribute(const float *val);
    virtual void Select();
    /* Graphics thread, at draw: create/fetch the vertex+fragment
       program variants for the active description + blend state,
       bind them, write default uniform buffers, bind textures.
       Returns false (draw skipped, counted) when the shader failed
       to build or a variant cannot be created. */
    bool BindForDraw();
};

/* ---- textures and targets (RQGXMTexture.cpp) ---- */
class GxmTexture : public RQTexture {
public:
    void *data; /* GPU memory holding all mips, swizzled */
    unsigned int dataSize;
    SceGxmTexture texture;
    bool textureInit;
    bool isTargetTexture;
    /* sampler state (main-thread setters queue commands; these are
       the graphics-thread copies the commands update) */
    RQWrapMode gpuWrapX, gpuWrapY;
    RQMipMode gpuMipMode;
    RQAnisoMode gpuAniso;
    unsigned int mipCount;
    GxmTexture(RQTextureFormat f, unsigned int w, unsigned int h, bool mips);
    GxmTexture(class GxmRenderTarget *forTarget, unsigned int w, unsigned int h);
    virtual ~GxmTexture();
    virtual void UploadMip(unsigned int mipLevel, const void *data);
    virtual void Select(unsigned int slot);
    void InitGpu();                    /* graphics thread */
    void UploadMipGpu(unsigned int level, const void *src, unsigned int size);
    void ApplySamplerState();          /* graphics thread */
    unsigned int MipOffset(unsigned int level) const;
    unsigned int MipDataSize(unsigned int level) const;
};
extern GxmTexture *activeTextures[3]; /* graphics thread */
void BindActiveTextures();            /* graphics thread, at draw */
GxmTexture *WhiteTexture();           /* 1x1 fallback, graphics thread */

class GxmRenderTarget : public RQRenderTarget {
public:
    SceGxmRenderTarget *renderTarget;
    SceGxmColorSurface colorSurface;
    SceGxmDepthStencilSurface depthSurface;
    void *depthData;
    void *stencilData;
    bool gpuInit;
    GxmRenderTarget(unsigned int width, unsigned int height, RQTargetColorType colorType,
                    RQTargetDepthType depthType);
    GxmRenderTarget(unsigned int width, unsigned int height, RQTargetColorType colorType,
                    GxmRenderTarget *shared);
    virtual ~GxmRenderTarget();
    void InitGpu(); /* graphics thread */
    GxmTexture *Tex() { return (GxmTexture *)targetTexture; }
};

} // namespace gxm
