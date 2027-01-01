/* Branch sceGxm (Victor, 2026-12-26): vertex/index buffers, the CPU
   vertex+index arena and the draw commands for the native sceGxm
   backend (GTASA_VITA_SCEGXM only; the playable vitaGL build never
   compiles this folder). Contract: RQGXM.h. Behaviour mirrored from
   rq/es2/RQES2Buffer.cpp (queue payloads, rqmerge mode 4, the Vita
   CPU-vertex arena), with the GPU side speaking sceGxm instead of GL.

   Split with RQGXMShader.cpp: BindForDraw() there creates/fetches the
   program variant for activeDesc, binds the programs, writes the
   default uniform buffers AND sets the vertex streams for the draw
   (stream per attribute: enabled attributes read from the base below
   -- cpuVertexData when a CPU array is bound, else the bound GPU
   buffer -- at the description's offset/stride; attributes the
   shader declares but the description does not enable get a constant
   stream, stride 0). The draw commands here only pick the index
   source and emit sceGxmDraw, so the variant's stream layout never
   has to cross files. */
#include "RQGXM.h"

using namespace gxm;

namespace gxm {
GxmVertexBuffer *boundVertexBuffer;
const void *cpuVertexData;
unsigned int cpuVertexSize;
GxmIndexBuffer *boundIndexBuffer;
const void *cpuIndexData;
unsigned int cpuIndexSize;
RQVertexBufferDescription activeDesc;
bool descValid;
} // namespace gxm

/* ---- CPU arena -----------------------------------------------------
   The es2 Vita fix, extended to indices: a CPU-side array queued
   through rqVertexBufferCPU/rqIndexBufferCPU points into the render
   queue, but sceGxmDraw only queues the pointer -- the GPU reads it
   asynchronously, after the queue has been flushed/reset and
   overwritten (skinned peds exploded into shards on vitaGL for
   exactly this; vitaGL copied client indices at draw time, sceGxm
   copies neither). So every CPU vertex AND index array is copied
   into a per-frame arena slot that is not reused for 4 swaps (triple
   buffering + one, rotated by CpuArenaSwap at present). Chunks are
   append-only, never realloc'd, so pointers already issued this
   frame never move. The heap is mapped into sceGxm (RQGXM.h), so
   plain malloc chunks are GPU-readable. Generated index lists
   (LineStrip pairs) come out of the same arena. Render-thread only,
   like every RQ command, so no locking. */
namespace {
struct ArenaChunk {
    char *ptr;
    unsigned int cap;
};
struct ArenaSlot {
    ArenaChunk chunks[64];
    unsigned int numChunks;
    unsigned int curChunk;
    unsigned int usedInChunk;
};
ArenaSlot arenaSlots[4];
unsigned int arenaSlot;
unsigned int arenaFrameBytes;
unsigned int arenaFrameAllocs;
unsigned int arenaMaxFrameBytes;
unsigned int arenaFrames;
unsigned long long arenaTotalBytes;
bool arenaLogged;
bool arenaFailed;

/* Append-only allocation in the current slot; NULL when the arena
   cannot grow (the caller then falls back or skips, logged once). */
void *ArenaAlloc(unsigned int size)
{
    if (!size)
        size = 16;
    ArenaSlot &slot = arenaSlots[arenaSlot];
    const unsigned int aligned = (size + 15) & ~15u;
    if (slot.curChunk >= slot.numChunks ||
        slot.usedInChunk + aligned > slot.chunks[slot.curChunk].cap) {
        if (slot.curChunk + 1 < slot.numChunks &&
            aligned <= slot.chunks[slot.curChunk + 1].cap) {
            slot.curChunk++;
            slot.usedInChunk = 0;
        } else if (slot.numChunks < 64) {
            const unsigned int cap = aligned > 0x100000 ? aligned : 0x100000;
            char *ptr = (char *)GpuAlloc(cap, 16, MEM_RAM); /* uncached: GPU reads arena directly, cached heap would need dcache flush (fix2) */
            if (!ptr) {
                if (!arenaFailed) {
                    arenaFailed = true;
                    VitaLog("scegxm: cpu arena GpuAlloc failed size=%u, CPU arrays fall back to the queue pointer",
                            size);
                }
                return NULL;
            }
            slot.chunks[slot.numChunks].ptr = ptr;
            slot.chunks[slot.numChunks].cap = cap;
            slot.curChunk = slot.numChunks;
            slot.numChunks++;
            slot.usedInChunk = 0;
        } else {
            if (!arenaFailed) {
                arenaFailed = true;
                VitaLog("scegxm: cpu arena chunk limit hit size=%u, CPU arrays fall back to the queue pointer",
                        size);
            }
            return NULL;
        }
    }
    char *dst = slot.chunks[slot.curChunk].ptr + slot.usedInChunk;
    slot.usedInChunk += aligned;
    arenaFrameBytes += aligned;
    arenaFrameAllocs++;
    if (!arenaLogged) {
        arenaLogged = true;
        VitaLog("scegxm: cpu arena on (4 slots, client vertices+indices copied out of the render queue)");
    }
    return dst;
}

const void *ArenaCopy(const void *data, unsigned int size)
{
    if (!size)
        return data;
    void *dst = ArenaAlloc(size);
    if (!dst)
        return data; /* logged in ArenaAlloc; the queue pointer is the old, racy behaviour */
    memcpy(dst, data, size);
    return dst;
}

unsigned int totalDrawsEmitted;
unsigned int totalDrawsSkipped;

void NoteSkippedDraw(const char *why)
{
    skippedDraws++;
    totalDrawsSkipped++;
    if (totalDrawsSkipped == 1 || totalDrawsSkipped % 5000 == 0)
        VitaLog("scegxm: draw skipped (%s), skipped=%u emitted=%u", why, totalDrawsSkipped,
                totalDrawsEmitted);
}

void NoteEmittedDraw()
{
    drawCount++;
    totalDrawsEmitted++;
    if (totalDrawsEmitted % 20000 == 0)
        VitaLog("scegxm: draws emitted=%u skipped=%u (frame draws=%u)", totalDrawsEmitted,
                totalDrawsSkipped, drawCount);
}

/* One sceGxmDraw, counted. indexData must already point at the first
   U16 index. */
void EmitDraw(SceGxmPrimitiveType prim, const void *indexData, unsigned int count)
{
    if (!count || !indexData)
        return;
    int rc = sceGxmDraw(context, prim, SCE_GXM_INDEX_FORMAT_U16, indexData, count);
    static unsigned int drawLogCount;
    if (drawLogCount++ < 5 || rc < 0)
        VitaLog("scegxm: sceGxmDraw #%u prim=%d count=%u rc=0x%08x", drawLogCount, (int)prim,
                count, (unsigned int)rc);
    NoteEmittedDraw();
}

/* LineStrip has no sceGxm primitive: expand to line pairs in the
   arena. src is the strip's U16 indices (already resolved: CPU arena
   copy or GPU buffer), count its length. */
void EmitLineStripIndexed(const unsigned short *src, unsigned int count)
{
    if (count < 2)
        return;
    unsigned short *pairs = (unsigned short *)ArenaAlloc((count - 1) * 2 * sizeof(unsigned short));
    if (!pairs) {
        NoteSkippedDraw("line strip arena alloc failed");
        return;
    }
    for (unsigned int i = 0; i + 1 < count; i++) {
        pairs[i * 2] = src[i];
        pairs[i * 2 + 1] = src[i + 1];
    }
    EmitDraw(SCE_GXM_PRIMITIVE_LINES, pairs, (count - 1) * 2);
}

/* GPU buffer storage: CDRAM is scarce and wanted for surfaces, so
   vertex/index buffers prefer plain RAM (uncached USER_RW; static
   geometry is written once and read by the GPU). GpuAlloc falls back
   to the other pools on its own when the preferred one is full.
   Realloc only on growth; the old block's free is deferred four
   swaps because in-flight draws may still read it. An in-place
   update of a buffer the GPU is still reading races the same way
   glBufferData never did (it orphaned) -- the game updates static
   buffers at load/stream time and draws dynamic geometry from CPU
   arrays, so capacity-stable updates are the rare path; if that
   assumption breaks, this is the place to always realloc. */
bool BufferUpdate(void **data, unsigned int *size, unsigned int *capacity,
                  const void *src, unsigned int withSize, const char *what)
{
    if (withSize > *capacity) {
        void *grown = GpuAlloc(withSize, 16, MEM_RAM);
        if (!grown) {
            VitaLog("scegxm: %s buffer grow to %u bytes FAILED, keeping the old %u-byte buffer",
                    what, withSize, *capacity);
            return false;
        }
        memcpy(grown, src, withSize);
        GpuFreeDeferred(*data);
        *data = grown;
        *capacity = withSize;
    } else if (withSize) {
        memcpy(*data, src, withSize);
    }
    *size = withSize;
    return true;
}
} // namespace

void gxm::CpuArenaSwap()
{
    arenaFrames++;
    arenaTotalBytes += arenaFrameBytes;
    if (arenaFrameBytes > arenaMaxFrameBytes)
        arenaMaxFrameBytes = arenaFrameBytes;
    if (arenaFrames % 600 == 0) {
        unsigned int arenaKB = 0;
        for (unsigned int i = 0; i < 4; i++)
            for (unsigned int j = 0; j < arenaSlots[i].numChunks; j++)
                arenaKB += arenaSlots[i].chunks[j].cap / 1024;
        VitaLog("scegxm: cpu arena frames=%u lastFrameKB=%u maxFrameKB=%u avgFrameKB=%u allocsLastFrame=%u arenaKB=%u failed=%d",
                arenaFrames, arenaFrameBytes / 1024, arenaMaxFrameBytes / 1024,
                (unsigned int)(arenaTotalBytes / arenaFrames / 1024), arenaFrameAllocs, arenaKB,
                arenaFailed ? 1 : 0);
    }
    arenaFrameBytes = 0;
    arenaFrameAllocs = 0;
    arenaSlot = (arenaSlot + 1) & 3;
    arenaSlots[arenaSlot].curChunk = 0;
    arenaSlots[arenaSlot].usedInChunk = 0;
}

/* Sequential U16 indices 0..count-1 for non-indexed draws: a draw at
   vertex offset `first` reads from element `first` of this buffer.
   Grow-only GPU buffer; the old block is freed deferred. U16 caps
   first+count at 65536 (a glDrawArrays past that has no sceGxm U16
   spelling; the draw commands clamp and log). */
const void *gxm::SequentialIndices(unsigned int count)
{
    static unsigned short *seqData;
    static unsigned int seqCapacity;
    if (count > 65536)
        count = 65536;
    if (count > seqCapacity) {
        unsigned int grown = seqCapacity ? seqCapacity : 4096;
        while (grown < count)
            grown *= 2;
        if (grown > 65536)
            grown = 65536;
        unsigned short *next = (unsigned short *)GpuAlloc(grown * sizeof(unsigned short), 16, MEM_RAM);
        if (!next) {
            VitaLog("scegxm: sequential index buffer grow to %u FAILED", grown);
            return seqData;
        }
        for (unsigned int i = 0; i < grown; i++)
            next[i] = (unsigned short)i;
        GpuFreeDeferred(seqData);
        seqData = next;
        seqCapacity = grown;
    }
    return seqData;
}

/* ---- factories (main thread; same queue payloads as es2) ---- */

RQVertexBuffer *RQVertexBuffer::RQ_BACKEND_MEMBER(Create)(const void *data, unsigned int size)
{
    GxmVertexBuffer *ret = new GxmVertexBuffer();
    curBuffer = ret;
    bufferChanged = true; /* Create rebinds behind the desc cache, as on es2 */
    renderQueue->QueueCommand(rqVertexBufferCreate);
    {
        const GxmVertexBuffer *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    ret->Update(data, size);
    return ret;
}

void RQVertexBuffer::RQ_BACKEND_MEMBER(SetSafe)()
{
    /* No-op, as on Vita es2: the arena copy already outlives the queue
       flush and the GPU's deferred read. */
}

RQIndexBuffer *RQIndexBuffer::RQ_BACKEND_MEMBER(Create)(RQIndexBufferFormat format,
                                                        const void *data, unsigned int size)
{
    GxmIndexBuffer *ret = new GxmIndexBuffer(format);
    curBuffer = ret;
    bufferChanged = true; /* Create rebinds behind the desc cache, as on es2 */
    renderQueue->QueueCommand(rqIndexBufferCreate);
    {
        const GxmIndexBuffer *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    ret->Update(data, size);
    return ret;
}

void RQIndexBuffer::RQ_BACKEND_MEMBER(SetSafe)()
{
    /* No-op: unlike es2 (where vitaGL copied client indices at draw
       time), sceGxm copies neither, so indices go through the same
       arena as vertices and already outlive the queue. */
}

namespace {
class GxmVertexState : public RQVertexState {
};
} // namespace

RQVertexState *RQVertexState::RQ_BACKEND_MEMBER(Create)(RQVertexBuffer *vBuffer,
                                                        RQIndexBuffer *iBuffer,
                                                        RQVertexBufferDescription *usingDesc)
{
    GxmVertexState *newState = new GxmVertexState();
    renderQueue->QueueCommand(rqVertexStateCreate);
    renderQueue->QueueData(&newState, sizeof(newState));
    renderQueue->QueueData(&vBuffer, sizeof(vBuffer));
    renderQueue->QueueData(&iBuffer, sizeof(iBuffer));
    renderQueue->QueueData(usingDesc, sizeof(RQVertexBufferDescription));
    renderQueue->ApplyQueued();
    return newState;
}

/* ---- commands (graphics thread) ---- */

void RQ_Command_rqVertexBufferCreate(char *&qData)
{
    GxmVertexBuffer *buff = RQ_PopFromQueue<GxmVertexBuffer *>(qData);
    boundVertexBuffer = buff;
    cpuVertexData = NULL; /* a GPU buffer is bound now; no stale CPU pointer */
    cpuVertexSize = 0;
}

void RQ_Command_rqVertexBufferSelect(char *&qData)
{
    GxmVertexBuffer *buff = RQ_PopFromQueue<GxmVertexBuffer *>(qData);
    boundVertexBuffer = buff;
    /* Select NULL must clear the CPU pointer too (es2 section 53): a
       following description/draw would otherwise read the previous
       CPU array as if it were still bound. */
    cpuVertexData = NULL;
    cpuVertexSize = 0;
}

void RQ_Command_rqVertexBufferUpdate(char *&qData)
{
    GxmVertexBuffer *buff = RQ_PopFromQueue<GxmVertexBuffer *>(qData);
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    if (size) {
        const void *dataPtr = RQ_GetDataQueue(qData, size);
        BufferUpdate(&buff->data, &buff->size, &buff->capacity, dataPtr, size, "vertex");
    } else {
        buff->size = 0;
    }
}

void RQ_Command_rqVertexBufferCPU(char *&qData)
{
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    const void *dataPtr = RQ_GetDataQueue(qData, size);
    cpuVertexData = ArenaCopy(dataPtr, size);
    cpuVertexSize = size;
}

void RQ_Command_rqVertexBufferDelete(char *&qData)
{
    GxmVertexBuffer *buff = RQ_PopFromQueue<GxmVertexBuffer *>(qData);
    if (boundVertexBuffer == buff)
        boundVertexBuffer = NULL;
    GpuFreeDeferred(buff->data);
    delete buff;
}

void RQ_Command_rqIndexBufferCreate(char *&qData)
{
    GxmIndexBuffer *buff = RQ_PopFromQueue<GxmIndexBuffer *>(qData);
    boundIndexBuffer = buff;
    cpuIndexData = NULL;
    cpuIndexSize = 0;
}

void RQ_Command_rqIndexBufferSelect(char *&qData)
{
    GxmIndexBuffer *buff = RQ_PopFromQueue<GxmIndexBuffer *>(qData);
    boundIndexBuffer = buff;
    cpuIndexData = NULL;
    cpuIndexSize = 0;
}

void RQ_Command_rqIndexBufferUpdate(char *&qData)
{
    GxmIndexBuffer *buff = RQ_PopFromQueue<GxmIndexBuffer *>(qData);
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    if (size) {
        const void *dataPtr = RQ_GetDataQueue(qData, size);
        BufferUpdate(&buff->data, &buff->size, &buff->capacity, dataPtr, size, "index");
    } else {
        buff->size = 0;
    }
}

void RQ_Command_rqIndexBufferCPU(char *&qData)
{
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    const void *dataPtr = RQ_GetDataQueue(qData, size);
    cpuIndexData = ArenaCopy(dataPtr, size);
    cpuIndexSize = size;
}

void RQ_Command_rqIndexBufferDelete(char *&qData)
{
    GxmIndexBuffer *buff = RQ_PopFromQueue<GxmIndexBuffer *>(qData);
    if (boundIndexBuffer == buff)
        boundIndexBuffer = NULL;
    GpuFreeDeferred(buff->data);
    delete buff;
}

/* Vertex states aren't implemented (RQC_VertexState is false in this
   backend's rqInit, as on ES2): these commands only read their
   arguments. The description/buffers a state would have set are
   queued again by the common code because Apply poisons its caches. */
void RQ_Command_rqVertexStateCreate(char *&qData)
{
    GxmVertexState *state = RQ_PopFromQueue<GxmVertexState *>(qData);
    GxmVertexBuffer *vBuffer = RQ_PopFromQueue<GxmVertexBuffer *>(qData);
    GxmIndexBuffer *iBuffer = RQ_PopFromQueue<GxmIndexBuffer *>(qData);
    const RQVertexBufferDescription &desc = *RQ_GetFromQueue<RQVertexBufferDescription>(qData);
    (void)state;
    (void)vBuffer;
    (void)iBuffer;
    (void)desc;
}

void RQ_Command_rqVertexStateApply(char *&qData)
{
    GxmVertexState *state = RQ_PopFromQueue<GxmVertexState *>(qData);
    (void)state;
}

void RQ_Command_rqVertexStateDelete(char *&qData)
{
    GxmVertexState *state = RQ_PopFromQueue<GxmVertexState *>(qData);
    delete state;
}

void RQ_Command_rqSetVertexDescription(char *&qData)
{
    /* Modes mirror es2 (RQBuffer.cpp is the producer): 1 = full
       description, force; 2 = full description, re-pointer; 3 = no
       payload, description unchanged (activeDesc already mirrors
       it); 4 = rqmerge, the merged vertex-select + index-select +
       description command (flags bit0 vertex changed, bit1 index
       changed, bit2 description present, bit3 description is the
       unchanged activeDesc mirror, no payload). sceGxm has no
       attribute enable/pointer state to re-emit -- the description
       only feeds the shader variant key and the per-draw streams in
       BindForDraw -- so every mode just lands the same bound-buffer
       and activeDesc state the es2 handler's GL calls mirrored, in
       the same order (vertex, index, description). */
    unsigned int mode = RQ_PopFromQueue<unsigned int>(qData);
    bool mergedDescRepointer = false;
    if (mode == 4) {
        unsigned int flags = RQ_PopFromQueue<unsigned int>(qData);
        GxmVertexBuffer *vBuff = RQ_PopFromQueue<GxmVertexBuffer *>(qData);
        GxmIndexBuffer *iBuff = RQ_PopFromQueue<GxmIndexBuffer *>(qData);
        if (flags & 1) {
            boundVertexBuffer = vBuff;
            cpuVertexData = NULL;
            cpuVertexSize = 0;
        }
        if (flags & 2) {
            boundIndexBuffer = iBuff;
            cpuIndexData = NULL;
            cpuIndexSize = 0;
        }
        if (!(flags & 4))
            return;
        mergedDescRepointer = (flags & 8) != 0;
    }
    if (mode == 3 || mergedDescRepointer) {
        descValid = true; /* queue order: the full description landed earlier */
        return;
    }
    const RQVertexBufferDescription &desc = *RQ_GetFromQueue<RQVertexBufferDescription>(qData);
    activeDesc = desc;
    descValid = true;
}

/* Shared draw prologue: scene, shader, programs+streams+uniforms,
   context state, textures. False = skip (already counted). */
namespace {
bool PrepareDraw()
{
    if (!EnsureScene()) {
        NoteSkippedDraw("device/scene not up");
        return false;
    }
    GxmShader *shader = GxmShader::activeShader;
    if (!shader) {
        NoteSkippedDraw("no active shader");
        return false;
    }
    if (shader->failed || !shader->built) {
        NoteSkippedDraw(shader->failed ? "shader failed to build" : "shader not built yet");
        return false;
    }
    if (!shader->BindForDraw()) {
        NoteSkippedDraw("shader variant/bind failed");
        return false;
    }
    ApplyContextState();
    BindActiveTextures();
    return true;
}
} // namespace

void RQ_Command_rqDrawIndexed(char *&qData)
{
    RQDrawMode mode = (RQDrawMode)RQ_PopFromQueue<unsigned int>(qData);
    unsigned int count = RQ_PopFromQueue<unsigned int>(qData);
    u_native off = (u_native)RQ_PopFromQueue<char *>(qData);
    if (!count)
        return;
    if (!PrepareDraw())
        return;
    const char *indexBase = cpuIndexData ? (const char *)cpuIndexData
                            : boundIndexBuffer ? (const char *)boundIndexBuffer->data
                                               : NULL;
    if (!indexBase) {
        NoteSkippedDraw("indexed draw with no index buffer/CPU indices");
        return;
    }
    const void *offset = indexBase + off;
    switch (mode) {
    case RDM_Tris:
        EmitDraw(SCE_GXM_PRIMITIVE_TRIANGLES, offset, count);
        break;
    case RDM_TriStrip:
        EmitDraw(SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, offset, count);
        break;
    case RDM_TriFan:
        EmitDraw(SCE_GXM_PRIMITIVE_TRIANGLE_FAN, offset, count);
        break;
    case RDM_Quads:
        /* The es2 original bug, preserved: every quad is drawn from
           the same place, count bytes past offset, instead of quad
           i's indices. */
        for (unsigned int i = 0; i < count; i += 4)
            EmitDraw(SCE_GXM_PRIMITIVE_TRIANGLE_FAN, (const char *)offset + count, 4);
        break;
    case RDM_Lines:
        EmitDraw(SCE_GXM_PRIMITIVE_LINES, offset, count);
        break;
    case RDM_LineStrip:
        EmitLineStripIndexed((const unsigned short *)offset, count);
        break;
    }
}

void RQ_Command_rqDrawNonIndexed(char *&qData)
{
    RQDrawMode mode = (RQDrawMode)RQ_PopFromQueue<unsigned int>(qData);
    unsigned int first = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int count = RQ_PopFromQueue<unsigned int>(qData);
    if (!count)
        return;
    if (!PrepareDraw())
        return;
    if (first + count > 65536) {
        static bool logged;
        if (!logged) {
            logged = true;
            VitaLog("scegxm: non-indexed draw first=%u count=%u past the U16 index range, clamping",
                    first, count);
        }
        if (first >= 65536) {
            NoteSkippedDraw("non-indexed draw past U16 index range");
            return;
        }
        count = 65536 - first;
    }
    const unsigned short *seq = (const unsigned short *)SequentialIndices(first + count);
    if (!seq) {
        NoteSkippedDraw("sequential index buffer unavailable");
        return;
    }
    const void *offset = seq + first;
    switch (mode) {
    case RDM_Tris:
        EmitDraw(SCE_GXM_PRIMITIVE_TRIANGLES, offset, count);
        break;
    case RDM_TriStrip:
        EmitDraw(SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, offset, count);
        break;
    case RDM_TriFan:
        EmitDraw(SCE_GXM_PRIMITIVE_TRIANGLE_FAN, offset, count);
        break;
    case RDM_Quads:
        for (unsigned int i = 0; i < count; i += 4)
            EmitDraw(SCE_GXM_PRIMITIVE_TRIANGLE_FAN, seq + first + i, 4);
        break;
    case RDM_Lines:
        EmitDraw(SCE_GXM_PRIMITIVE_LINES, offset, count);
        break;
    case RDM_LineStrip: {
        if (count < 2)
            break;
        unsigned short *pairs =
            (unsigned short *)ArenaAlloc((count - 1) * 2 * sizeof(unsigned short));
        if (!pairs) {
            NoteSkippedDraw("line strip arena alloc failed");
            break;
        }
        for (unsigned int i = 0; i + 1 < count; i++) {
            pairs[i * 2] = (unsigned short)(first + i);
            pairs[i * 2 + 1] = (unsigned short)(first + i + 1);
        }
        EmitDraw(SCE_GXM_PRIMITIVE_LINES, pairs, (count - 1) * 2);
        break;
    }
    }
}
