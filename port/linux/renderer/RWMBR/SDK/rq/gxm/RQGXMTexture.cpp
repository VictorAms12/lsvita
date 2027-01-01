/* Branch sceGxm: textures and render targets for the native sceGxm
   backend (see RQGXM.h). Mirrors rq/es2/RQES2Texture.cpp's queue
   payloads and main/graphics thread split exactly; only the GPU side
   differs. Viewport/scissor/clear live in the device file; this file
   owns texture memory, sampler state, target surfaces and the
   rqInitTexture/rqDeleteTexture/rqSelectTexture/rqTextureMipMode/
   rqTextureWrap/rqTextureAniso/rqTextureMip/rqTextureFromBackBuffer/
   rqTargetCreate/rqTargetSelect/rqTargetDelete commands.

   Layout: one GPU block per texture (MEM_RAM preferred, CDRAM is the
   scarce pool; the other pool is retried on failure) holding every
   mip level in sceGxm swizzled layout -- InitSwizzled when both
   dimensions are powers of two, InitSwizzledArbitrary otherwise.
   Each level is padded to power-of-two element counts (pixels, or
   4x4 blocks for DXT) and stored in Morton order with the y bits in
   the even positions and the x bits in the odd positions, the order
   vitaGL 2021's swizzle_compressed_texture_region produces and the
   SGX texture unit reads; beyond the smaller dimension the remaining
   bits of the larger axis sit above the interleaved part. Uploads
   convert the tightly packed linear level the queue carries into
   that order. PVRTC data arrives already twiddled (that is the
   format), so PVR levels are copied as vitaGL copies them.

   Mip count: the block is allocated for the full chain when the
   texture has mips, but the count declared to sceGxm only grows as
   levels are actually uploaded (a TXD chain can stop early, and
   declaring unuploaded levels would sample the zero fill), capped
   at the levels that fit the smaller side, which is as far as the
   texture unit walks. MM_None declares one level whatever was
   uploaded, like GL_LINEAR in vitaGL.

   Channel order (bytes the queue carries are the GL upload bytes
   es2 handed vitaGL, whose format choices this mirrors; the sceGxm
   suffix lists channels from the most significant bits down, so no
   R/B swap is needed anywhere):
     RGBA8888  bytes R,G,B,A      -> U8U8U8U8_ABGR
     RGB888    bytes R,G,B        -> expanded to RGBA8888, alpha 1
               (U8U8U8_BGR exists, but a 3-byte element in a swizzled
               layout is the odd case vitaGL only ever used linear;
               expanding costs a third more memory on a format the
               game barely creates and keeps one element size)
     RGB565    u16 R5<<11|G6<<5|B5          -> U5U6U5_RGB, alpha 1
     RGBA5551  u16 R5<<11|G5<<6|B5<<1|A1    -> U5U5U5U1_RGBA
     RGBA4444  u16 R4<<12|G4<<8|B4<<4|A4    -> U4U4U4U4_RGBA
     L8        byte L             -> L8 (samples L,L,L,1)
     LA88      bytes L,A          -> A8L8 (samples L,L,L,A)
     DXT1      -> UBC1_1BGR (alpha forced 1; vitaGL lumps DXT1 and
               DXT1A into UBC1_ABGR, which would make the punch-
               through index of an opaque DXT1 transparent)
     DXT1A/DXT3/DXT5 -> UBC1/UBC2/UBC3_ABGR
     PVR RGB   -> PVRT2BPP/4BPP_1BGR, PVR RGBA -> ..._ABGR
     ATC/ETC1  -> no sceGxm format. With DXT caps on (the device
               reports them; the SGX decodes BC1-3 in hardware) the
               swizzler never produces ATC, and ETC1 is not a format
               this game's data arrives in, so both are a declared
               failure: logged once per format, sampled as the white
               fallback, uploads dropped. No crash, no silent garbage.

   Anisotropy: sceGxm has no aniso knob in this SDK and vitaGL
   advertises a maximum of 1, so AM_High is ignored (logged once)
   rather than faked with an integer-step lod bias that would
   shimmer. The lod bias is left at the init default.

   Render targets: the colour memory is one linear block with a
   64-pixel-aligned stride, written through a LINEAR colour surface
   and sampled through a linear-strided texture over the same bytes
   (the shape vitaGL's FBO path proves, with an explicit stride so
   NPOT targets like 960x544 sample correctly; a swizzled colour
   surface would need power-of-two dimensions). 565 targets sample
   with alpha 1, as GL_RGB did. Depth is DF32M_S8 for both LowAcc
   and HighAcc -- vitaGL's FBO depth is always DF32M_S8, and the
   main scene (565 + HighAcc back target, stencil shadows included)
   already renders with a stencil buffer on the es2 build, so
   matching that beats saving the stencil bytes with D16. No MSAA:
   the game's targets are never multisampled (the display path owns
   any MSAA decision). Colour/depth prefer CDRAM (few, hot) with a
   RAM retry. Frees and sceGxmDestroyRenderTarget are deferred four
   swaps, like texture memory, because submitted scenes may still
   reference the surfaces. */
#include "RQGXM.h"

namespace {

struct FmtInfo {
    SceGxmTextureFormat gxmFormat;
    unsigned char srcBytes;  /* bytes per source element (block for DXT) */
    unsigned char dstBytes;  /* bytes per stored element */
    unsigned char blockW;    /* element width in pixels (4 for DXT) */
    unsigned char blockH;
    bool supported;
    bool pvrtc;              /* level copied verbatim, size by formula */
    const char *name;
};

/* Indexed by RQTextureFormat. */
const FmtInfo kFormats[19] = {
    {SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 4, 4, 1, 1, true, false, "RGBA8888"},
    {SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 3, 4, 1, 1, true, false, "RGB888->RGBA8888"},
    {SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB, 2, 2, 1, 1, true, false, "RGB565"},
    {SCE_GXM_TEXTURE_FORMAT_U5U5U5U1_RGBA, 2, 2, 1, 1, true, false, "RGBA5551"},
    {SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_RGBA, 2, 2, 1, 1, true, false, "RGBA4444"},
    {SCE_GXM_TEXTURE_FORMAT_L8, 1, 1, 1, 1, true, false, "L8"},
    {SCE_GXM_TEXTURE_FORMAT_A8L8, 2, 2, 1, 1, true, false, "LA88"},
    {SCE_GXM_TEXTURE_FORMAT_UBC1_1BGR, 8, 8, 4, 4, true, false, "DXT1"},
    {SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR, 8, 8, 4, 4, true, false, "DXT1A"},
    {SCE_GXM_TEXTURE_FORMAT_UBC2_ABGR, 16, 16, 4, 4, true, false, "DXT3"},
    {SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR, 16, 16, 4, 4, true, false, "DXT5"},
    {SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 4, 4, 4, false, false, "ATC_NoAlpha"},
    {SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 16, 4, 4, 4, false, false, "ATC_InterpAlpha"},
    {SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 16, 4, 4, 4, false, false, "ATC_ExplicitAlpha"},
    {SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_1BGR, 0, 0, 1, 1, true, true, "PVR2_RGB"},
    {SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_ABGR, 0, 0, 1, 1, true, true, "PVR2_RGBA"},
    {SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_1BGR, 0, 0, 1, 1, true, true, "PVR4_RGB"},
    {SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_ABGR, 0, 0, 1, 1, true, true, "PVR4_RGBA"},
    {SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 4, 4, 4, false, false, "ETC1"},
};

const FmtInfo &FormatOf(RQTextureFormat format)
{
    return kFormats[(unsigned int)format < 19 ? (unsigned int)format : 0];
}

unsigned int Pow2Ceil(unsigned int v)
{
    unsigned int p = 1;
    while (p < v)
        p <<= 1;
    return p;
}

unsigned int AlignUp(unsigned int v, unsigned int alignment)
{
    return (v + alignment - 1) & ~(alignment - 1);
}

void MipDims(unsigned int width, unsigned int height, unsigned int level,
             unsigned int &mipW, unsigned int &mipH)
{
    mipW = width >> level;
    mipH = height >> level;
    if (!mipW)
        mipW = 1;
    if (!mipH)
        mipH = 1;
}

/* Levels the allocation holds: the full chain down to 1x1 when the
   texture has mips, else just the base level. */
unsigned int AllocatedLevels(unsigned int width, unsigned int height, bool hasMips)
{
    if (!hasMips)
        return 1;
    unsigned int levels = 1;
    while ((width > 1 || height > 1) && levels < 16) {
        if (width > 1)
            width >>= 1;
        if (height > 1)
            height >>= 1;
        levels++;
    }
    return levels;
}

/* Levels worth declaring to sceGxm: at most down to one texel on the
   smaller side. */
unsigned int DeclaredLevelCap(unsigned int width, unsigned int height)
{
    unsigned int smaller = width < height ? width : height;
    unsigned int levels = 0;
    while ((smaller >> levels) && levels < 13)
        levels++;
    return levels ? levels : 1;
}

/* Stored bytes of one level, padding included. */
unsigned int LevelDataSize(RQTextureFormat format, unsigned int width, unsigned int height,
                           unsigned int level)
{
    const FmtInfo &info = FormatOf(format);
    if (!info.supported)
        return 0;
    unsigned int mipW, mipH;
    MipDims(width, height, level, mipW, mipH);
    if (info.pvrtc) {
        /* vitaGL's compressed mip size, on the padded dimensions. */
        bool twoBpp = format == TF_PVR_2BPP_RGB || format == TF_PVR_2BPP_RGBA;
        unsigned int paddedW = Pow2Ceil(mipW);
        unsigned int paddedH = Pow2Ceil(mipH);
        if (twoBpp)
            return (RQMax(paddedW, 16u) * RQMax(paddedH, 8u) * 2 + 7) / 8;
        return (RQMax(paddedW, 8u) * RQMax(paddedH, 8u) * 4 + 7) / 8;
    }
    unsigned int cols = (mipW + info.blockW - 1) / info.blockW;
    unsigned int rows = (mipH + info.blockH - 1) / info.blockH;
    return Pow2Ceil(cols) * Pow2Ceil(rows) * info.dstBytes;
}

unsigned int Part1By1(unsigned int v)
{
    static unsigned short table[256];
    static bool built;
    if (!built) {
        for (unsigned int i = 0; i < 256; i++) {
            unsigned int spread = 0;
            for (unsigned int bit = 0; bit < 8; bit++)
                if (i & (1u << bit))
                    spread |= 1u << (bit * 2);
            table[i] = (unsigned short)spread;
        }
        built = true;
    }
    return table[v & 0xff] | ((unsigned int)table[(v >> 8) & 0xff] << 16);
}

/* Element index in a swizzled level padded to paddedW x paddedH
   elements (both powers of two): y bits even, x bits odd. */
unsigned int SwizzleIndex(unsigned int x, unsigned int y,
                          unsigned int paddedW, unsigned int paddedH)
{
    unsigned int k = 0;
    while ((1u << k) < paddedW && (1u << k) < paddedH)
        k++;
    unsigned int mask = (1u << k) - 1;
    return (((x >> k) | (y >> k)) << (2 * k)) |
           (Part1By1(x & mask) << 1) | Part1By1(y & mask);
}

/* Graphics-thread counters for the periodic log lines. */
unsigned int texCreated;
unsigned int texDeleted;
unsigned long long texBytesAllocated;
unsigned int targetCreated;
bool unsupportedLogged[19];
bool anisoLogged;
unsigned int truncatedUploads;
unsigned int droppedUploads;
unsigned int backBufferCopies;

/* sceGxmDestroyRenderTarget deferred four swaps, aged from
   BindActiveTextures and the target commands (the only per-frame
   hooks this file has). If nothing draws again the last few render
   targets simply stay allocated until the next bind. */
struct DeferredRenderTarget {
    SceGxmRenderTarget *renderTarget;
    unsigned int queuedSwap;
};
DeferredRenderTarget deferredRenderTargets[64];
unsigned int deferredRenderTargetCount;

void AgeDeferredRenderTargets()
{
    unsigned int i = 0;
    while (i < deferredRenderTargetCount) {
        if ((int)(gxm::SwapCount() - deferredRenderTargets[i].queuedSwap) >= 4) {
            sceGxmDestroyRenderTarget(deferredRenderTargets[i].renderTarget);
            deferredRenderTargets[i] = deferredRenderTargets[--deferredRenderTargetCount];
        } else
            i++;
    }
}

void DeferDestroyRenderTarget(SceGxmRenderTarget *renderTarget)
{
    if (!renderTarget)
        return;
    AgeDeferredRenderTargets();
    if (deferredRenderTargetCount >= 64) {
        VitaLog("scegxm: deferred render-target list full, destroying one now");
        sceGxmDestroyRenderTarget(deferredRenderTargets[0].renderTarget);
        deferredRenderTargets[0] = deferredRenderTargets[--deferredRenderTargetCount];
    }
    deferredRenderTargets[deferredRenderTargetCount].renderTarget = renderTarget;
    deferredRenderTargets[deferredRenderTargetCount].queuedSwap = gxm::SwapCount();
    deferredRenderTargetCount++;
}

void *GpuAllocWithRetry(unsigned int size, unsigned int alignment, gxm::MemKind preferred)
{
    void *mem = gxm::GpuAlloc(size, alignment, preferred);
    if (!mem)
        mem = gxm::GpuAlloc(size, alignment,
                            preferred == gxm::MEM_RAM ? gxm::MEM_CDRAM : gxm::MEM_RAM);
    return mem;
}

} // namespace

namespace gxm {

GxmTexture *activeTextures[3];

GxmTexture::GxmTexture(RQTextureFormat f, unsigned int w, unsigned int h, bool mips)
    : RQTexture(f, w, h, mips),
      data(NULL),
      dataSize(0),
      textureInit(false),
      isTargetTexture(false),
      gpuWrapX(WM_Clamp),
      gpuWrapY(WM_Clamp),
      gpuMipMode(MM_None),
      gpuAniso(AM_Normal),
      mipCount(1)
{
    memset(&texture, 0, sizeof(texture));
}

GxmTexture::GxmTexture(GxmRenderTarget *forTarget, unsigned int w, unsigned int h)
    : RQTexture(forTarget->GetColorType() == TCT_RGB_565 ? TF_RGB_565 : TF_RGBA_8888, w, h, false),
      data(NULL),
      dataSize(0),
      textureInit(false),
      isTargetTexture(true),
      gpuWrapX(WM_Clamp),
      gpuWrapY(WM_Clamp),
      gpuMipMode(MM_None),
      gpuAniso(AM_Normal),
      mipCount(1)
{
    memset(&texture, 0, sizeof(texture));
    target = forTarget;
}

GxmTexture::~GxmTexture()
{
    for (unsigned int i = 0; i < 3; i++)
        if (activeTextures[i] == this)
            activeTextures[i] = NULL;
    /* Deferred: submitted scenes may still sample it. NULL (white
       fallback, never initialised) is fine. */
    GpuFreeDeferred(data);
    data = NULL;
}

void GxmTexture::UploadMip(unsigned int mipLevel, const void *pixels)
{
    /* Payload identical to ES2Texture::UploadMip: the pixels go into
       the queue when they fit; else the queue gets the caller's
       pointer and is flushed, so the graphics thread has read them
       before this returns. The data size word (0 for a pointer)
       tells rqTextureMip which. */
    unsigned int mipsize = GetMipSize(mipLevel);
    if (renderQueue->HasFree(mipsize + 64)) {
        renderQueue->QueueCommand(rqTextureMip);
        {
            const GxmTexture *send = this;
            renderQueue->QueueData(&send, sizeof(send));
        }
        {
            const unsigned int send = mipLevel;
            renderQueue->QueueData(&send, sizeof(send));
        }
        {
            const unsigned int send = mipsize;
            renderQueue->QueueData(&send, sizeof(send));
        }
        unsigned int oldSize = mipsize;
        if (mipsize & 3)
            mipsize = (mipsize + 3) & ~3u;
        renderQueue->QueueData(&mipsize, sizeof(mipsize));
        renderQueue->QueueDataAligned(pixels, oldSize);
        renderQueue->ApplyQueued();
    } else {
        renderQueue->QueueCommand(rqTextureMip);
        {
            const GxmTexture *send = this;
            renderQueue->QueueData(&send, sizeof(send));
        }
        {
            const unsigned int send = mipLevel;
            renderQueue->QueueData(&send, sizeof(send));
        }
        {
            const unsigned int send = mipsize;
            renderQueue->QueueData(&send, sizeof(send));
        }
        {
            const unsigned int send = 0;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->QueueDataAligned(&pixels, sizeof(pixels));
        renderQueue->ApplyQueued();
        renderQueue->Flush();
    }
}

void GxmTexture::Select(unsigned int slot)
{
    if (slot >= 3) {
        /* selected[] has four entries but only three slots are ever
           bound; es2 would write past activeTextures[3] here. */
        static bool logged;
        if (!logged) {
            logged = true;
            VitaLog("scegxm: texture select slot %u ignored (only 0..2 are bound)", slot);
        }
        if (slot < 4)
            selected[slot] = this;
        return;
    }
    /* Same repeat-select skip as es2 section 43: selected[] mirrors
       queue order on this thread and Delete() clears it before the
       delete command is queued, so re-selecting the same texture in
       the same slot queues nothing; BindActiveTextures still binds
       before every draw. */
    static unsigned int selectTotal, selectSkipped;
    selectTotal++;
    if (selectTotal % 20000 == 0)
        VitaLog("scegxm: texture selects=%u skippedSameTexture=%u", selectTotal, selectSkipped);
    if (selected[slot] == this) {
        selectSkipped++;
        return;
    }
    selected[slot] = this;
    renderQueue->QueueCommand(rqSelectTexture);
    {
        const GxmTexture *send = this;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const unsigned int send = slot;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

unsigned int GxmTexture::MipDataSize(unsigned int level) const
{
    if (isTargetTexture) {
        if (level)
            return 0;
        unsigned int bpp = format == TF_RGB_565 ? 2 : 4;
        return AlignUp(width, 64) * height * bpp;
    }
    return LevelDataSize(format, width, height, level);
}

unsigned int GxmTexture::MipOffset(unsigned int level) const
{
    unsigned int offset = 0;
    for (unsigned int i = 0; i < level; i++)
        offset += MipDataSize(i);
    return offset;
}

void GxmTexture::InitGpu()
{
    if (textureInit)
        return;
    if (isTargetTexture) {
        /* The target's InitGpu owns this texture's memory and
           layout; rqInitTexture is never queued for it. */
        static bool logged;
        if (!logged) {
            logged = true;
            VitaLog("scegxm: InitGpu on a target texture ignored (target owns it)");
        }
        return;
    }
    const FmtInfo &info = FormatOf(format);
    if (!info.supported) {
        if (!unsupportedLogged[(unsigned int)format]) {
            unsupportedLogged[(unsigned int)format] = true;
            VitaLog("scegxm: texture format %s has no sceGxm equivalent, sampling white fallback "
                    "(%ux%u, uploads dropped)",
                    info.name, width, height);
        }
        if (GxmTexture *white = WhiteTexture()) {
            texture = white->texture;
            textureInit = true;
            ApplySamplerState();
        }
        return;
    }

    unsigned int levels = AllocatedLevels(width, height, hasMips);
    unsigned int size = MipOffset(levels);
    data = GpuAllocWithRetry(size, SCE_GXM_TEXTURE_ALIGNMENT, MEM_RAM);
    if (!data) {
        VitaLog("scegxm: texture alloc FAILED %s %ux%u mips=%u bytes=%u, sampling white fallback",
                info.name, width, height, levels, size);
        LogMemory("scegxm texture alloc failure");
        if (GxmTexture *white = WhiteTexture()) {
            texture = white->texture;
            textureInit = true;
            ApplySamplerState();
        }
        return;
    }
    dataSize = size;
    /* Zero fill: padding texels and not-yet-uploaded levels sample
       black instead of whatever the pool held. */
    memset(data, 0, size);

    int err;
    if (RQIsPowerOf2(width) && RQIsPowerOf2(height))
        err = sceGxmTextureInitSwizzled(&texture, data, info.gxmFormat, width, height, 1);
    else
        err = sceGxmTextureInitSwizzledArbitrary(&texture, data, info.gxmFormat, width, height, 1);
    if (err) {
        VitaLog("scegxm: texture init FAILED err=0x%x %s %ux%u, sampling white fallback",
                err, info.name, width, height);
        GpuFreeNow(data);
        data = NULL;
        dataSize = 0;
        if (GxmTexture *white = WhiteTexture()) {
            texture = white->texture;
            textureInit = true;
            ApplySamplerState();
        }
        return;
    }
    textureInit = true;
    ApplySamplerState();

    texCreated++;
    texBytesAllocated += size;
    if (texCreated <= 16 || texCreated % 512 == 0)
        VitaLog("scegxm: texture #%u %s %ux%u mips=%u bytes=%u (deleted=%u totalMB=%u)",
                texCreated, info.name, width, height, levels, size, texDeleted,
                (unsigned int)(texBytesAllocated >> 20));
}

void GxmTexture::ApplySamplerState()
{
    if (!textureInit)
        return;
    sceGxmTextureSetUAddrMode(&texture, gpuWrapX == WM_Repeat ? SCE_GXM_TEXTURE_ADDR_REPEAT
                                                               : SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&texture, gpuWrapY == WM_Repeat ? SCE_GXM_TEXTURE_ADDR_REPEAT
                                                               : SCE_GXM_TEXTURE_ADDR_CLAMP);
    /* Every RQMipMode is linear within a level (es2's table); the
       modes differ in mip use: None declares one level, NearestLinear
       picks the nearest level (mip filter off), LinearLinear blends
       levels (mip filter on). */
    sceGxmTextureSetMagFilter(&texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
    if (isTargetTexture) {
        /* Linear-strided textures have no mip fields -- those bits
           are the stride -- and the mag filter doubles as the min
           filter, so wrap plus mag (set above) is all that may be
           touched. */
        return;
    }
    sceGxmTextureSetMinFilter(&texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMipFilter(&texture, gpuMipMode == MM_LinearLinear
                                            ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED
                                            : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
    sceGxmTextureSetMipmapCount(&texture, gpuMipMode == MM_None ? 1 : mipCount);
    if (gpuAniso == AM_High && !anisoLogged) {
        anisoLogged = true;
        VitaLog("scegxm: aniso high requested, ignored (no sceGxm aniso; vitaGL advertised 1x)");
    }
}

void GxmTexture::UploadMipGpu(unsigned int level, const void *src, unsigned int size)
{
    if (!src || !size) {
        if (++droppedUploads <= 8)
            VitaLog("scegxm: texture upload dropped (null/empty) %s %ux%u level=%u",
                    FormatOf(format).name, width, height, level);
        return;
    }
    if (isTargetTexture) {
        /* A CPU upload into a camera texture: tightly packed rows
           into the strided colour memory, level 0 only. */
        if (!textureInit || !data || level) {
            if (++droppedUploads <= 8)
                VitaLog("scegxm: target texture upload dropped (init=%d level=%u) %ux%u",
                        textureInit ? 1 : 0, level, width, height);
            return;
        }
        unsigned int bpp = format == TF_RGB_565 ? 2 : 4;
        unsigned int rowBytes = width * bpp;
        unsigned int strideBytes = AlignUp(width, 64) * bpp;
        unsigned char *dst = (unsigned char *)data;
        const unsigned char *srcBytes = (const unsigned char *)src;
        for (unsigned int y = 0; y < height; y++) {
            unsigned int avail = size > y * rowBytes ? size - y * rowBytes : 0;
            if (!avail)
                break;
            memcpy(dst + y * strideBytes, srcBytes + y * rowBytes,
                   avail < rowBytes ? avail : rowBytes);
        }
        return;
    }
    if (!textureInit)
        InitGpu();
    if (!data) {
        /* White fallback (unsupported format or alloc failure): the
           upload has nowhere to go, by design. */
        return;
    }
    unsigned int levels = AllocatedLevels(width, height, hasMips);
    if (level >= levels) {
        if (++droppedUploads <= 8)
            VitaLog("scegxm: texture upload level %u dropped, only %u allocated (%s %ux%u hasMips=%d)",
                    level, levels, FormatOf(format).name, width, height, hasMips ? 1 : 0);
        return;
    }

    const FmtInfo &info = FormatOf(format);
    unsigned int mipW, mipH;
    MipDims(width, height, level, mipW, mipH);
    unsigned char *dst = (unsigned char *)data + MipOffset(level);
    const unsigned char *srcBytes = (const unsigned char *)src;
    unsigned int levelSize = MipDataSize(level);

    if (info.pvrtc) {
        memcpy(dst, srcBytes, size < levelSize ? size : levelSize);
    } else {
        unsigned int cols = (mipW + info.blockW - 1) / info.blockW;
        unsigned int rows = (mipH + info.blockH - 1) / info.blockH;
        unsigned int paddedCols = Pow2Ceil(cols);
        unsigned int paddedRows = Pow2Ceil(rows);
        bool truncated = false;
        for (unsigned int by = 0; by < rows; by++) {
            for (unsigned int bx = 0; bx < cols; bx++) {
                unsigned int srcOffset = (by * cols + bx) * info.srcBytes;
                if (srcOffset + info.srcBytes > size) {
                    truncated = true;
                    continue;
                }
                unsigned char *dstElem =
                    dst + SwizzleIndex(bx, by, paddedCols, paddedRows) * info.dstBytes;
                if (format == TF_RGB_888) {
                    dstElem[0] = srcBytes[srcOffset];
                    dstElem[1] = srcBytes[srcOffset + 1];
                    dstElem[2] = srcBytes[srcOffset + 2];
                    dstElem[3] = 0xff;
                } else
                    memcpy(dstElem, srcBytes + srcOffset, info.dstBytes);
            }
        }
        if (truncated && ++truncatedUploads <= 8)
            VitaLog("scegxm: texture upload truncated %s level=%u %ux%u size=%u expected=%u",
                    info.name, level, mipW, mipH, size, cols * rows * info.srcBytes);
    }

    /* Declare the levels that now exist (capped at what fits the
       smaller side); ApplySamplerState folds in the mip mode. */
    unsigned int want = level + 1;
    unsigned int cap = DeclaredLevelCap(width, height);
    if (want > cap)
        want = cap;
    if (want > mipCount) {
        mipCount = want;
        ApplySamplerState();
    }
}

GxmTexture *WhiteTexture()
{
    static GxmTexture *white;
    static bool failed;
    if (white)
        return white;
    if (failed)
        return NULL;
    GxmTexture *tex = new GxmTexture(TF_RGBA_8888, 1, 1, false);
    tex->data = GpuAllocWithRetry(SCE_GXM_TEXTURE_ALIGNMENT, SCE_GXM_TEXTURE_ALIGNMENT, MEM_RAM);
    if (tex->data) {
        memset(tex->data, 0xff, SCE_GXM_TEXTURE_ALIGNMENT);
        if (!sceGxmTextureInitSwizzled(&tex->texture, tex->data,
                                       SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 1, 1, 1)) {
            tex->dataSize = SCE_GXM_TEXTURE_ALIGNMENT;
            tex->textureInit = true;
            tex->ApplySamplerState();
            white = tex;
            VitaLog("scegxm: white fallback texture created");
            return white;
        }
        GpuFreeNow(tex->data);
        tex->data = NULL;
    }
    delete tex;
    failed = true;
    VitaLog("scegxm: white fallback texture FAILED to allocate");
    LogMemory("scegxm white texture failure");
    return NULL;
}

void BindActiveTextures()
{
    AgeDeferredRenderTargets();
    if (!deviceUp || !context)
        return;
    GxmTexture *white = WhiteTexture();
    for (unsigned int slot = 0; slot < 3; slot++) {
        GxmTexture *tex = activeTextures[slot];
        if (tex && tex->textureInit)
            sceGxmSetFragmentTexture(context, slot, &tex->texture);
        else if (white)
            /* An empty slot must not keep sampling whatever texture
               was bound there before (possibly a deleted one). */
            sceGxmSetFragmentTexture(context, slot, &white->texture);
    }
}

/* ---- render targets ---- */

GxmRenderTarget::GxmRenderTarget(unsigned int width, unsigned int height,
                                 RQTargetColorType colorType, RQTargetDepthType depthType)
    : RQRenderTarget(colorType, depthType),
      renderTarget(NULL),
      depthData(NULL),
      stencilData(NULL),
      gpuInit(false)
{
    memset(&colorSurface, 0, sizeof(colorSurface));
    memset(&depthSurface, 0, sizeof(depthSurface));
    targetTexture = new GxmTexture(this, width, height);
}

GxmRenderTarget::GxmRenderTarget(unsigned int width, unsigned int height,
                                 RQTargetColorType colorType, GxmRenderTarget *shared)
    : RQRenderTarget(colorType, shared->GetDepthType()),
      renderTarget(NULL),
      depthData(NULL),
      stencilData(NULL),
      gpuInit(false)
{
    memset(&colorSurface, 0, sizeof(colorSurface));
    memset(&depthSurface, 0, sizeof(depthSurface));
    sharedDepth = shared;
    targetTexture = new GxmTexture(this, width, height);
}

GxmRenderTarget::~GxmRenderTarget()
{
    /* The texture owns the colour memory; its destructor clears the
       active slots and defers the free. Depth/stencil are ours only
       when not shared (shared leaves them NULL here). The render
       target object itself is destroyed after four swaps. */
    delete targetTexture;
    targetTexture = NULL;
    GpuFreeDeferred(depthData);
    GpuFreeDeferred(stencilData);
    depthData = NULL;
    stencilData = NULL;
    DeferDestroyRenderTarget(renderTarget);
    renderTarget = NULL;
}

void GxmRenderTarget::InitGpu()
{
    if (gpuInit)
        return;
    gpuInit = true;
    GxmTexture *tex = Tex();
    unsigned int width = tex->GetWidth();
    unsigned int height = tex->GetHeight();
    bool is565 = colorType == TCT_RGB_565;
    unsigned int bpp = is565 ? 2 : 4;
    unsigned int stridePixels = AlignUp(width, 64);
    unsigned int colorBytes = stridePixels * height * bpp;

    void *colorData = GpuAllocWithRetry(colorBytes, SCE_GXM_TEXTURE_ALIGNMENT, MEM_CDRAM);
    if (colorData) {
        /* Initial clear, as es2's glClear after attaching (default
           clear colour is transparent black). */
        memset(colorData, 0, colorBytes);
        int err = sceGxmColorSurfaceInit(
            &colorSurface,
            is565 ? SCE_GXM_COLOR_FORMAT_U5U6U5_RGB : SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
            SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
            SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, width, height, stridePixels, colorData);
        if (err) {
            VitaLog("scegxm: target colour surface init FAILED err=0x%x %ux%u", err, width, height);
            sceGxmColorSurfaceInitDisabled(&colorSurface);
        }
        tex->data = colorData;
        tex->dataSize = colorBytes;
        err = sceGxmTextureInitLinearStrided(
            &tex->texture, colorData,
            is565 ? SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
            width, height, stridePixels * bpp);
        if (err) {
            VitaLog("scegxm: target texture init FAILED err=0x%x %ux%u, sampling white fallback",
                    err, width, height);
            if (GxmTexture *white = WhiteTexture())
                tex->texture = white->texture;
        }
        tex->textureInit = true;
        tex->ApplySamplerState();
    } else {
        VitaLog("scegxm: target colour alloc FAILED %ux%u bytes=%u, colour surface disabled",
                width, height, colorBytes);
        LogMemory("scegxm target colour alloc failure");
        sceGxmColorSurfaceInitDisabled(&colorSurface);
        if (GxmTexture *white = WhiteTexture()) {
            tex->texture = white->texture;
            tex->textureInit = true;
            tex->ApplySamplerState();
        }
    }

    unsigned int depthBytes = 0, stencilBytes = 0;
    if (sharedDepth) {
        GxmRenderTarget *shared = (GxmRenderTarget *)sharedDepth;
        if (!shared->gpuInit)
            shared->InitGpu();
        /* Same surface struct, same memory; ownership stays with the
           shared target (deleting it first is the caller's bug, as
           it was with es2's shared depth renderbuffer). */
        depthSurface = shared->depthSurface;
    } else if (depthType != TDT_None) {
        unsigned int strideSamples = AlignUp(width, SCE_GXM_TILE_SIZEX);
        unsigned int samples = strideSamples * AlignUp(height, SCE_GXM_TILE_SIZEY);
        depthBytes = samples * 4;
        stencilBytes = samples;
        depthData = GpuAllocWithRetry(depthBytes, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT, MEM_CDRAM);
        stencilData = GpuAllocWithRetry(stencilBytes, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT, MEM_CDRAM);
        if (depthData && stencilData) {
            int err = sceGxmDepthStencilSurfaceInit(
                &depthSurface, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M_S8,
                SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR, strideSamples, depthData, stencilData);
            if (err) {
                VitaLog("scegxm: target depth surface init FAILED err=0x%x %ux%u", err, width, height);
                sceGxmDepthStencilSurfaceInitDisabled(&depthSurface);
            } else {
                sceGxmDepthStencilSurfaceSetBackgroundDepth(&depthSurface, 1.0f);
                sceGxmDepthStencilSurfaceSetBackgroundStencil(&depthSurface, 0);
            }
        } else {
            VitaLog("scegxm: target depth alloc FAILED %ux%u depthBytes=%u stencilBytes=%u, "
                    "depth surface disabled",
                    width, height, depthBytes, stencilBytes);
            LogMemory("scegxm target depth alloc failure");
            sceGxmDepthStencilSurfaceInitDisabled(&depthSurface);
            GpuFreeNow(depthData);
            GpuFreeNow(stencilData);
            depthData = NULL;
            stencilData = NULL;
        }
    } else
        sceGxmDepthStencilSurfaceInitDisabled(&depthSurface);

    SceGxmRenderTargetParams params;
    memset(&params, 0, sizeof(params));
    params.flags = 0;
    params.width = (uint16_t)width;
    params.height = (uint16_t)height;
    /* The back/shadow/camera targets are re-entered several times a
       frame (post chain, shadow resolve); 8 scenes of headroom. */
    params.scenesPerFrame = 8;
    params.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    params.multisampleLocations = 0;
    params.driverMemBlock = (SceUID)-1;
    int err = sceGxmCreateRenderTarget(&params, &renderTarget);
    if (err) {
        VitaLog("scegxm: render target create FAILED err=0x%x %ux%u scenesPerFrame=8, retrying with 1",
                err, width, height);
        params.scenesPerFrame = 1;
        err = sceGxmCreateRenderTarget(&params, &renderTarget);
        if (err) {
            VitaLog("scegxm: render target create FAILED err=0x%x %ux%u, target unusable",
                    err, width, height);
            renderTarget = NULL;
        }
    }

    targetCreated++;
    VitaLog("scegxm: target #%u %ux%u colour=%s stride=%u colourBytes=%u depth=%s depthBytes=%u "
            "stencilBytes=%u renderTarget=%p",
            targetCreated, width, height, is565 ? "RGB565" : "RGBA8888", stridePixels, colorBytes,
            sharedDepth ? "shared" : (depthType == TDT_None ? "none" : "DF32M_S8"), depthBytes,
            stencilBytes, (void *)renderTarget);
}

} // namespace gxm

/* ---- factories (main thread, payloads as es2) ---- */

RQTexture *RQTexture::RQ_BACKEND_MEMBER(Create)(RQTextureFormat f, unsigned int w, unsigned int h, bool mips)
{
    gxm::GxmTexture *ret = new gxm::GxmTexture(f, w, h, mips);
    renderQueue->QueueCommand(rqInitTexture);
    {
        const gxm::GxmTexture *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    return ret;
}

void RQTexture::RQ_BACKEND_MEMBER(Delete)(RQTexture *toDelete)
{
    for (unsigned int i = 0; i < 4; i++)
        if (selected[i] == toDelete)
            selected[i] = NULL;
    renderQueue->QueueCommand(rqDeleteTexture);
    {
        const gxm::GxmTexture *send = (gxm::GxmTexture *)toDelete;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

void RQTexture::RQ_BACKEND_MEMBER(CopyFromBackBuffer)(RQTexture *toTexture, const int rect[8])
{
    renderQueue->QueueCommand(rqTextureFromBackBuffer);
    {
        const gxm::GxmTexture *send = (gxm::GxmTexture *)toTexture;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(rect, 8 * sizeof(int));
    renderQueue->ApplyQueued();
}

RQRenderTarget *RQRenderTarget::RQ_BACKEND_MEMBER(Create)(unsigned int width, unsigned int height,
                                                          RQTargetColorType colorType,
                                                          RQTargetDepthType depthType)
{
    gxm::GxmRenderTarget *ret = new gxm::GxmRenderTarget(width, height, colorType, depthType);
    renderQueue->QueueCommand(rqTargetCreate);
    {
        const gxm::GxmRenderTarget *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    return ret;
}

RQRenderTarget *RQRenderTarget::RQ_BACKEND_MEMBER(Create)(unsigned int width, unsigned int height,
                                                          RQTargetColorType colorType,
                                                          RQRenderTarget *sharedDepth)
{
    gxm::GxmRenderTarget *ret =
        new gxm::GxmRenderTarget(width, height, colorType, (gxm::GxmRenderTarget *)sharedDepth);
    renderQueue->QueueCommand(rqTargetCreate);
    {
        const gxm::GxmRenderTarget *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    return ret;
}

void RQRenderTarget::RQ_BACKEND_MEMBER(Select)(RQRenderTarget *toSelect, bool force)
{
    if (selected != toSelect || force) {
        selected = toSelect;
        renderQueue->QueueCommand(rqTargetSelect);
        {
            const gxm::GxmRenderTarget *send = (gxm::GxmRenderTarget *)toSelect;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
        /* Culling is turned off while a square target is selected,
           back on otherwise (es2's rule). */
        renderQueue->QueueCommand(rqDisableCull);
        {
            const unsigned int send =
                (toSelect && toSelect->GetWidth() == toSelect->GetHeight()) ? 1 : 0;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
    }
}

void RQRenderTarget::RQ_BACKEND_MEMBER(Delete)(RQRenderTarget *toDelete)
{
    if (selected == toDelete) {
        renderQueue->QueueCommand(rqTargetSelect);
        {
            const gxm::GxmRenderTarget *send = NULL;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
        selected = NULL;
    }
    /* selected[] may still hold the target's texture, as in es2; the
       next Select in that slot overwrites it (the repeat-select skip
       only ever compares against a live texture the caller holds). */
    renderQueue->QueueCommand(rqTargetDelete);
    {
        const gxm::GxmRenderTarget *send = (gxm::GxmRenderTarget *)toDelete;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

/* ---- commands (graphics thread) ---- */

void RQ_Command_rqInitTexture(char *&qData)
{
    gxm::GxmTexture *tex = RQ_PopFromQueue<gxm::GxmTexture *>(qData);
    tex->InitGpu();
}

void RQ_Command_rqDeleteTexture(char *&qData)
{
    gxm::GxmTexture *toDelete = RQ_PopFromQueue<gxm::GxmTexture *>(qData);
    texDeleted++;
    delete toDelete;
}

void RQ_Command_rqSelectTexture(char *&qData)
{
    gxm::GxmTexture *tex = RQ_PopFromQueue<gxm::GxmTexture *>(qData);
    unsigned int slot = RQ_PopFromQueue<unsigned int>(qData);
    if (slot < 3)
        gxm::activeTextures[slot] = tex;
}

void RQ_Command_rqTextureMipMode(char *&qData)
{
    gxm::GxmTexture *tex = RQ_PopFromQueue<gxm::GxmTexture *>(qData);
    tex->gpuMipMode = (RQMipMode)RQ_PopFromQueue<unsigned int>(qData);
    tex->ApplySamplerState();
}

void RQ_Command_rqTextureWrap(char *&qData)
{
    gxm::GxmTexture *tex = RQ_PopFromQueue<gxm::GxmTexture *>(qData);
    tex->gpuWrapX = (RQWrapMode)RQ_PopFromQueue<unsigned int>(qData);
    tex->gpuWrapY = (RQWrapMode)RQ_PopFromQueue<unsigned int>(qData);
    tex->ApplySamplerState();
}

void RQ_Command_rqTextureAniso(char *&qData)
{
    gxm::GxmTexture *tex = RQ_PopFromQueue<gxm::GxmTexture *>(qData);
    tex->gpuAniso = (RQAnisoMode)RQ_PopFromQueue<unsigned int>(qData);
    tex->ApplySamplerState();
}

void RQ_Command_rqTextureMip(char *&qData)
{
    gxm::GxmTexture *tex = RQ_PopFromQueue<gxm::GxmTexture *>(qData);
    unsigned int level = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int dataSize = RQ_PopFromQueue<unsigned int>(qData);
    const void *imgData;
    if (dataSize)
        imgData = RQ_GetDataQueue(qData, size);
    else
        imgData = RQ_PopFromQueueAligned<const void *>(qData);
    tex->UploadMipGpu(level, imgData, size);
}

void RQ_Command_rqTextureFromBackBuffer(char *&qData)
{
    gxm::GxmTexture *tex = RQ_PopFromQueue<gxm::GxmTexture *>(qData);
    int rect[8];
    for (int i = 0; i < 8; i++)
        rect[i] = RQ_PopFromQueue<int>(qData);
    /* Declared failure in this build (RQGXM.h): no sceGxm blit from
       the back buffer yet, so the texture keeps its previous
       contents. The post chain's front-buffer copy is the caller. */
    backBufferCopies++;
    if (backBufferCopies == 1 || backBufferCopies % 256 == 0)
        VitaLog("scegxm: rqTextureFromBackBuffer NOT IMPLEMENTED (copy #%u, tex %ux%u rect "
                "%d,%d %dx%d -> %d,%d %dx%d), texture left unchanged",
                backBufferCopies, tex ? tex->GetWidth() : 0, tex ? tex->GetHeight() : 0, rect[0],
                rect[1], rect[2], rect[3], rect[4], rect[5], rect[6], rect[7]);
}

void RQ_Command_rqTargetCreate(char *&qData)
{
    gxm::GxmRenderTarget *target = RQ_PopFromQueue<gxm::GxmRenderTarget *>(qData);
    AgeDeferredRenderTargets();
    target->InitGpu();
}

void RQ_Command_rqTargetSelect(char *&qData)
{
    gxm::GxmRenderTarget *target = RQ_PopFromQueue<gxm::GxmRenderTarget *>(qData);
    if (target && !target->gpuInit)
        target->InitGpu();
    gxm::TargetSelected(target);
}

void RQ_Command_rqTargetDelete(char *&qData)
{
    gxm::GxmRenderTarget *target = RQ_PopFromQueue<gxm::GxmRenderTarget *>(qData);
    /* The factory queues a deselect first when it was selected;
       this covers any path that did not. */
    if (gxm::CurrentTarget() == target)
        gxm::TargetSelected(NULL);
    delete target;
}
