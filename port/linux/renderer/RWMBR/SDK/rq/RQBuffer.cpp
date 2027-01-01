#include "RQBuffer.h"
#include "RenderQueue.h"
#include <stdlib.h>

RQVertexBuffer *RQVertexBuffer::curBuffer;
RQVertexState *RQVertexState::curState;
RQIndexBuffer *RQIndexBuffer::curBuffer;
RQVertexBufferDescription cachedDescription;
bool bufferChanged = true;

void RQVertexBuffer::Update(const void *data, unsigned int size)
{
    Set(this);
    renderQueue->PrepareFor(size + 64);
    renderQueue->QueueCommand(rqVertexBufferUpdate);
    {
        const RQVertexBuffer *send = this;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(&size, sizeof(size));
    if (size)
        renderQueue->QueueDataAligned(data, size);
    renderQueue->ApplyQueued();
}

void RQVertexBuffer::Set(RQVertexBuffer *buffer)
{
    if (RQVertexState::curState)
        RQVertexState::Apply(NULL);
    if (curBuffer != buffer)
    {
        bufferChanged = true;
        curBuffer = buffer;
        renderQueue->QueueCommand(rqVertexBufferSelect);
        {
            const RQVertexBuffer *send = buffer;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
    }
}

void RQVertexBuffer::Set(const void *data, unsigned int size, void (*QueueCPUData)())
{
    if (RQVertexState::curState)
        RQVertexState::Apply(NULL);
    if (curBuffer)
    {
        curBuffer = NULL;
        renderQueue->QueueCommand(rqVertexBufferSelect);
        {
            const RQVertexBuffer *send = NULL;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
    }
    renderQueue->PrepareFor(size + 24);
    renderQueue->QueueCommand(rqVertexBufferCPU);
    renderQueue->QueueData(&size, sizeof(size));
    if (QueueCPUData)
        QueueCPUData();
    else
        renderQueue->QueueDataAligned(data, size);
    renderQueue->ApplyQueued();
    bufferChanged = true;
}

void RQVertexBuffer::Delete(RQVertexBuffer *toDelete)
{
    /* Section 53 (audit 5): deleting the bound buffer queued a Select
       NULL but left bufferChanged false, so the next draw with the same
       description was suppressed (section 52) and its attributes kept
       pointing into the deleted buffer. Mark it changed on any delete:
       deletes are rare, so the one extra re-pointer is free. */
    bufferChanged = true;
    if (curBuffer == toDelete)
    {
        curBuffer = NULL;
        renderQueue->QueueCommand(rqVertexBufferSelect);
        {
            const RQVertexBuffer *send = NULL;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
    }
    renderQueue->QueueCommand(rqVertexBufferDelete);
    {
        const RQVertexBuffer *send = toDelete;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

void RQIndexBuffer::Update(const void *data, unsigned int size)
{
    // the rounding comes first: line 109 against Set's 111 (armv7 schedules it after the call)
    if (size & 3)
        size = (size + 3) & ~3;
    Set(this);
    renderQueue->PrepareFor(size + 64);
    renderQueue->QueueCommand(rqIndexBufferUpdate);
    {
        const RQIndexBuffer *send = this;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(&size, sizeof(size));
    if (size)
        renderQueue->QueueDataAligned(data, size);
    renderQueue->ApplyQueued();
}

void RQIndexBuffer::Set(RQIndexBuffer *buffer)
{
    if (RQVertexState::curState)
        RQVertexState::Apply(NULL);
    if (curBuffer != buffer)
    {
        curBuffer = buffer;
        renderQueue->QueueCommand(rqIndexBufferSelect);
        {
            const RQIndexBuffer *send = buffer;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
    }
}

void RQIndexBuffer::Set(const void *data, unsigned int size)
{
    int newSize = size;
    if (size & 3)
        newSize = (size + 3) & ~3;
    if (RQVertexState::curState)
        RQVertexState::Apply(NULL);
    if (curBuffer)
    {
        curBuffer = NULL;
        renderQueue->QueueCommand(rqIndexBufferSelect);
        {
            const RQIndexBuffer *send = NULL;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
    }
    renderQueue->PrepareFor(newSize + 12);
    renderQueue->QueueCommand(rqIndexBufferCPU);
    renderQueue->QueueData(&newSize, sizeof(newSize));
    renderQueue->QueueDataAligned(data, size);
    renderQueue->ApplyQueued();
}

void RQIndexBuffer::Delete(RQIndexBuffer *toDelete)
{
    if (curBuffer == toDelete)
    {
        curBuffer = NULL;
        renderQueue->QueueCommand(rqIndexBufferSelect);
        {
            const RQIndexBuffer *send = NULL;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
    }
    renderQueue->QueueCommand(rqIndexBufferDelete);
    {
        const RQIndexBuffer *send = toDelete;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

void RQSetDescription(const RQVertexBufferDescription &desc)
{
    if (RQVertexState::curState)
        RQVertexState::Apply(NULL);
#if defined(PLATFORM_VITA)
    /* Section 52 (per-draw submission cost, no visual cut; the
       section 51 LOD cap is reverted in Renderer.cpp): every draw
       used to queue this ~170 B description with force=1, and the
       render thread answered with glEnable/glDisableVertexAttribArray
       for all VAT_MAX (8) attributes plus a pointer per enabled one
       -- at ~788 draws/frame in the section 50 free-roam log that is
       up to ~6,300 enable/disable GL calls a frame at 444 MHz, for
       state that almost never changes: rqdesc there showed 94% of
       calls had the same description as the previous draw with only
       the vertex buffer changed. What actually must be re-emitted
       when the buffer changes is the attribute POINTERS (GL captures
       the bound buffer in glVertexAttribPointer); the enable/disable
       state depends only on the description, which the render
       thread already mirrors in activeDesc. So mode 2 = re-pointer
       enabled attributes, touch enables only on a real transition;
       and the rare same-description/same-buffer repeat queues
       nothing at all. CPU vertex arrays always set bufferChanged
       (RQVertexBuffer::Set(data,...)), so their per-draw arena
       pointer is still re-emitted every time, and buffer Create
       still marks bufferChanged, so the stale-binding class of bug
       the force=1 was added for stays covered. No GL state cache of
       the section 40 kind: blend/depth/etc. are untouched. */
    static unsigned int descTotal, descSuppressed, descRepointer, descNoPayload;
    descTotal++;
    const bool sameDesc = !(desc != cachedDescription);
    if (sameDesc && !bufferChanged)
    {
        descSuppressed++;
        if (descTotal % 20000 == 0)
            VitaLog("rqdesc: total=%u suppressedSameDescSameBuffer=%u repointerOnly=%u noPayload=%u (section 52/53/63)",
                    descTotal, descSuppressed, descRepointer, descNoPayload);
        return;
    }
    /* Section 53 (audit 21): repointerOnly counted every non-suppressed
       call, including real description transitions, inflating the
       section 52 win. Count only same description + changed buffer --
       the calls mode 2 actually made cheap. */
    if (sameDesc && bufferChanged)
        descRepointer++;
    if (descTotal % 20000 == 0)
        VitaLog("rqdesc: total=%u suppressedSameDescSameBuffer=%u repointerOnly=%u noPayload=%u (section 52/53/63)",
                descTotal, descSuppressed, descRepointer, descNoPayload);
    cachedDescription = desc;
    renderQueue->QueueCommand(rqSetVertexDescription);
    if (sameDesc)
    {
        /* Section 63: same description, only the buffer changed (the
           94% case) -- the render thread already mirrors this exact
           description in activeDesc, applied in queue order, so the
           ~170 B payload is pure repetition: queue mode 3 alone and
           let the handler re-pointer from activeDesc. A real
           transition (including the vertex-state cache invalidation,
           which poisons cachedDescription) still sends the full
           description as mode 2. */
        const unsigned int send = 3; // re-pointer from activeDesc, no payload
        renderQueue->QueueData(&send, sizeof(send));
        descNoPayload++;
    }
    else
    {
        const unsigned int send = 2; // re-pointer; enables only on transition
        renderQueue->QueueData(&send, sizeof(send));
        renderQueue->QueueData(&desc, sizeof(desc));
    }
    renderQueue->ApplyQueued();
    bufferChanged = false;
#else
    cachedDescription = desc;
    renderQueue->QueueCommand(rqSetVertexDescription);
    {
        const unsigned int send = 1; // force: re-emit every attribute
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(&desc, sizeof(desc));
    renderQueue->ApplyQueued();
    bufferChanged = false;
#endif
}

void RQSetBuffersAndDescription(RQVertexBuffer *vertexBuffer, RQIndexBuffer *indexBuffer,
                                bool setIndex, const RQVertexBufferDescription &desc)
{
#if defined(PLATFORM_VITA)
    /* rqmerge: one mode-4 command instead of up to three (vertex
       select + index select + description), same queue position,
       same cache state afterwards as the three calls made:
       - RQVertexBuffer::Set set bufferChanged on a real change,
         RQIndexBuffer::Set never touched it, and the description
         was suppressed only when unchanged AND bufferChanged was
         clear after the vertex select;
       - a queued description cached it and cleared bufferChanged.
       The handler (RQES2Buffer.cpp mode 4) binds vertex, then
       index, then re-points attributes, exactly as the three
       handlers did in queue order. Transparency/draw order is
       untouched: nothing moves across a draw. Counter proves
       actuation: rqmerge cmdsSaved per 20000 calls, and the
       bench:perf queueCmds/frame should fall by roughly two per
       GPU mesh draw (LV night log_13: 8067 for 1448 draws). */
    static unsigned int mergeTotal, mergeSuppressed, mergeCmdsSaved;
    mergeTotal++;
    if (RQVertexState::curState)
        RQVertexState::Apply(NULL);
    const bool vertexChanged = RQVertexBuffer::curBuffer != vertexBuffer;
    const bool indexChanged = setIndex && RQIndexBuffer::curBuffer != indexBuffer;
    const bool sameDesc = !(desc != cachedDescription);
    const bool needDesc = !(sameDesc && !bufferChanged && !vertexChanged);
    if (!vertexChanged && !indexChanged && !needDesc)
    {
        mergeSuppressed++;
        if (mergeTotal % 20000 == 0)
            VitaLog("rqmerge: total=%u suppressed=%u cmdsSaved=%u (buffers+descricao num comando so)",
                    mergeTotal, mergeSuppressed, mergeCmdsSaved);
        return;
    }
    mergeCmdsSaved += (vertexChanged ? 1 : 0) + (indexChanged ? 1 : 0) + (needDesc ? 1 : 0) - 1;
    if (mergeTotal % 20000 == 0)
        VitaLog("rqmerge: total=%u suppressed=%u cmdsSaved=%u (buffers+descricao num comando so)",
                mergeTotal, mergeSuppressed, mergeCmdsSaved);
    unsigned int flags = (vertexChanged ? 1u : 0u) | (indexChanged ? 2u : 0u) |
                         (needDesc ? 4u : 0u) | (needDesc && sameDesc ? 8u : 0u);
    renderQueue->QueueCommand(rqSetVertexDescription);
    {
        const unsigned int send = 4; // merged buffers + description
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(&flags, sizeof(flags));
    {
        const RQVertexBuffer *send = vertexBuffer;
        renderQueue->QueueData(&send, sizeof(send));
    }
    {
        const RQIndexBuffer *send = indexBuffer;
        renderQueue->QueueData(&send, sizeof(send));
    }
    if (needDesc && !sameDesc)
        renderQueue->QueueData(&desc, sizeof(desc));
    renderQueue->ApplyQueued();
    if (vertexChanged)
    {
        RQVertexBuffer::curBuffer = vertexBuffer;
        bufferChanged = true;
    }
    if (indexChanged)
        RQIndexBuffer::curBuffer = indexBuffer;
    if (needDesc)
    {
        cachedDescription = desc;
        bufferChanged = false;
    }
#else
    RQVertexBuffer::Set(vertexBuffer);
    if (setIndex)
        RQIndexBuffer::Set(indexBuffer);
    RQSetDescription(desc);
#endif
}

#if defined(PLATFORM_VITA) && !defined(GTASA_VITA_SCEGXM)
/* rqdirectarena (build 88): producer-side CPU vertex arena, main
   thread only. The render thread never allocates here; it receives
   a pointer through the queue (mode 6) after the release-store
   publication that already orders every queue byte, so the payload
   memcpy below is visible to it exactly as queue payload bytes
   were. Chunks are appended, never realloc'd, so pointers already
   queued in the current frame never move, and a mid-frame queue
   Flush/Reset cannot overwrite payload bytes (they no longer live
   in the queue). 512 KB chunks keep the retained total near the
   render arena's proven 8 MB: a typical frame (~350 KB average,
   log_16 cpuvertex avgFrameKB) fits one chunk per slot, dense
   frames append. The render-thread arena stays for the immediate
   mode path (rqVertexBufferCPU), which still copies queue->arena. */
namespace
{
struct DirectArenaChunk
{
    char *ptr;
    unsigned int cap;
};
struct DirectArenaSlot
{
    DirectArenaChunk chunks[64];
    unsigned int numChunks;
    unsigned int curChunk;
    unsigned int usedInChunk;
};
DirectArenaSlot directSlots[4];
unsigned int directSlot;
unsigned int directCount;
unsigned int directFallbacks;
unsigned long long directBytes;
bool directFailedLogged;

char *DirectArenaAlloc(unsigned int size)
{
    DirectArenaSlot &slot = directSlots[directSlot];
    const unsigned int aligned = (size + 15) & ~15u;
    if (slot.curChunk >= slot.numChunks ||
        slot.usedInChunk + aligned > slot.chunks[slot.curChunk].cap)
    {
        if (slot.curChunk + 1 < slot.numChunks &&
            aligned <= slot.chunks[slot.curChunk + 1].cap)
        {
            slot.curChunk++;
            slot.usedInChunk = 0;
        }
        else if (slot.numChunks < 64)
        {
            const unsigned int cap = aligned > 0x80000 ? aligned : 0x80000;
            char *ptr = (char *)malloc(cap);
            if (!ptr)
            {
                if (!directFailedLogged)
                {
                    directFailedLogged = true;
                    VitaLog("rqdirectarena: arena malloc failed size=%u, falling back to queue payload (build 88)",
                            size);
                }
                return NULL;
            }
            slot.chunks[slot.numChunks].ptr = ptr;
            slot.chunks[slot.numChunks].cap = cap;
            slot.curChunk = slot.numChunks;
            slot.numChunks++;
            slot.usedInChunk = 0;
        }
        else
        {
            if (!directFailedLogged)
            {
                directFailedLogged = true;
                VitaLog("rqdirectarena: arena chunk limit hit size=%u, falling back to queue payload (build 88)",
                        size);
            }
            return NULL;
        }
    }
    char *dst = slot.chunks[slot.curChunk].ptr + slot.usedInChunk;
    slot.usedInChunk += aligned;
    return dst;
}
} // namespace

void RQCpuVertexArenaFrameEnd()
{
    /* Called by the swap path after renderQueue->Finish() drained
       this frame's commands (bawines2.cpp). Rotating here means the
       slot just written is not reused for the next 4 frame ends,
       each of them Finish-synchronised -- the producer-side twin of
       the render arena's not-reused-for-4-swaps rule that keeps
       bytes alive while sceGxm reads them asynchronously. */
    directSlot = (directSlot + 1) & 3;
    directSlots[directSlot].curChunk = 0;
    directSlots[directSlot].usedInChunk = 0;
}
#else
void RQCpuVertexArenaFrameEnd() {}
#endif

void RQSetCpuBuffersAndDescription(const void *vertexData, unsigned int vertexSize,
                                   const void *indexData, unsigned int indexSize,
                                   RQIndexBuffer *indexGpu, bool setIndexGpu,
                                   const RQVertexBufferDescription &desc)
{
#if defined(PLATFORM_VITA) && !defined(GTASA_VITA_SCEGXM)
    /* rqcpumerge (build 87): mode 5, the CPU-array twin of rqmerge's
       mode 4. The old sequence (RQVertexBuffer::Set(data,...), then
       RQIndexBuffer::Set(data,...) or ::Set(gpu), then
       RQSetDescription) queued a select-NULL for each bound GPU
       buffer it displaced, both payloads and the description --
       up to five commands and five ApplyQueued/dispatch rounds per
       CPU mesh, ~100 meshes a frame in the log_15 cpuvertex line,
       inside LV night's 6584 queue commands for 1500 draws. The
       payload bytes themselves (the bulk of queueKB) are unchanged
       and still copied once here and once into the arena on the
       render thread; only command overhead is saved, so the honest
       expectation is tenths of a ms in dense scenes, near zero in
       light ones. Cache state afterwards is exactly the old
       sequence's: vertex curBuffer NULL, index curBuffer NULL for a
       CPU payload / indexGpu for a GPU select / untouched otherwise,
       description cached and bufferChanged clear (the old
       Set(data,...) set it, so the description was never
       suppressed, only sent payload-free when unchanged -- mode 5
       keeps that as flag bit3). The sceGxm variant keeps the old
       sequence: its handler does not parse mode 5. Counter proves
       actuation: rqcpumerge cmdsSaved, and bench:perf queueCmds
       should fall by roughly that many per frame in CPU-heavy
       scenes with queueKB unchanged.
       rqdirectarena (build 88): the log_16 benchmark proved the
       command saving acted (queueCmds LV 5346 vs 5918 on the 84,
       cmdsSaved 9.2M) but FPS was neutral against the 84, so the
       next lever is the payload itself: mode 6 copies the vertex
       payload once, here, straight into the producer arena above,
       and queues only its pointer; the render thread binds it with
       no queue->arena second copy, and queueKB should fall by the
       vertex payload (~350 KB/frame average, more in dense
       scenes). Index payload, flags, cache state and queue
       position are mode 5's exactly; allocation failure or an
       empty payload queues mode 5 unchanged. Counter proves
       actuation: rqdirectarena direct/fallbacks/bytesKB, the
       cpuvertex setsLastFrame collapse (only immediate mode left
       on the render arena) and bench:perf queueKB. */
    static unsigned int mergeTotal, mergeCmdsSaved;
    mergeTotal++;
    if (RQVertexState::curState)
        RQVertexState::Apply(NULL);
    const bool vertexUnbind = RQVertexBuffer::curBuffer != NULL;
    const bool cpuIndex = indexData != NULL;
    const bool indexUnbind = cpuIndex && RQIndexBuffer::curBuffer != NULL;
    const bool indexGpuChanged = !cpuIndex && setIndexGpu && RQIndexBuffer::curBuffer != indexGpu;
    const bool sameDesc = !(desc != cachedDescription);
    const unsigned int indexRounded = (indexSize + 3) & ~3u;
    unsigned int oldCmds = (vertexUnbind ? 1u : 0u) + 1u + 1u; // vertex select?, payload, description
    if (cpuIndex)
        oldCmds += (indexUnbind ? 1u : 0u) + 1u;
    else if (indexGpuChanged)
        oldCmds += 1u;
    mergeCmdsSaved += oldCmds - 1u;
    /* rqdirectarena: the one remaining copy, source -> producer
       arena, before the command is queued (publication at the draw
       orders it for the render thread). The game may reuse the
       source buffer as soon as this call returns, exactly as it
       could after the old queue copy. */
    char *directPtr = NULL;
    if (vertexData && vertexSize)
    {
        directPtr = DirectArenaAlloc(vertexSize);
        if (directPtr)
        {
            memcpy(directPtr, vertexData, vertexSize);
            directCount++;
            directBytes += vertexSize;
        }
        else
            directFallbacks++;
    }
    if (mergeTotal % 20000 == 0)
    {
        unsigned int arenaKB = 0;
        for (unsigned int i = 0; i < 4; i++)
            for (unsigned int j = 0; j < directSlots[i].numChunks; j++)
                arenaKB += directSlots[i].chunks[j].cap / 1024;
        VitaLog("rqcpumerge: total=%u cmdsSaved=%u (vertice+indice+descricao de CPU num comando so, build 87)",
                mergeTotal, mergeCmdsSaved);
        VitaLog("rqdirectarena: total=%u direct=%u fallbacks=%u bytesKB=%u arenaKB=%u "
                "(vertice de CPU copiado uma vez so, direto na arena, sem copia fila->arena, build 88)",
                mergeTotal, directCount, directFallbacks,
                (unsigned int)(directBytes / 1024), arenaKB);
    }
    unsigned int flags = (vertexUnbind ? 1u : 0u) | (cpuIndex ? 2u : 0u) |
                         (indexUnbind ? 4u : 0u) | (sameDesc ? 8u : 0u) |
                         (indexGpuChanged ? 16u : 0u);
    renderQueue->PrepareFor((directPtr ? 0u : vertexSize) + indexRounded + sizeof(desc) + 64);
    renderQueue->QueueCommand(rqSetVertexDescription);
    {
        const unsigned int send = directPtr ? 6u : 5u; // 6: vertex pointer into producer arena
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(&flags, sizeof(flags));
    renderQueue->QueueData(&vertexSize, sizeof(vertexSize));
    if (cpuIndex)
        renderQueue->QueueData(&indexRounded, sizeof(indexRounded));
    else if (indexGpuChanged)
    {
        const RQIndexBuffer *send = indexGpu;
        renderQueue->QueueData(&send, sizeof(send));
    }
    if (directPtr)
    {
        const char *send = directPtr;
        renderQueue->QueueData(&send, sizeof(send));
    }
    else
        renderQueue->QueueDataAligned(vertexData, vertexSize);
    if (cpuIndex)
        renderQueue->QueueDataAligned(indexData, indexSize);
    if (!sameDesc)
        renderQueue->QueueData(&desc, sizeof(desc));
    renderQueue->ApplyQueued();
    RQVertexBuffer::curBuffer = NULL;
    if (cpuIndex)
        RQIndexBuffer::curBuffer = NULL;
    else if (setIndexGpu)
        RQIndexBuffer::curBuffer = indexGpu;
    cachedDescription = desc;
    bufferChanged = false;
#else
    RQVertexBuffer::Set(vertexData, vertexSize, NULL);
    if (indexData)
        RQIndexBuffer::Set(indexData, indexSize);
    else if (setIndexGpu)
        RQIndexBuffer::Set(indexGpu);
    RQSetDescription(desc);
#endif
}

void RQVertexState::Delete(RQVertexState *state)
{
    if (curState == state)
        Apply(NULL);
    renderQueue->QueueCommand(rqVertexStateDelete);
    {
        const RQVertexState *send = state;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

void RQVertexState::Apply(RQVertexState *state)
{
    if (curState != state)
    {
        renderQueue->QueueCommand(rqVertexStateApply);
        {
            const RQVertexState *send = state;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
        curState = state;
        // a vertex state sets its own buffers and attributes: forget the cached ones, so the next Set and
        // RQSetDescription queue theirs again (no description or buffer matches these)
        if (state)
        {
            cachedDescription.attributes[VAT_Position].count = 0xffff;
            RQVertexBuffer::curBuffer = (RQVertexBuffer *)0xFFFFFFFF;  // 32 bits wide: arm64 stores 0x00000000ffffffff
            RQIndexBuffer::curBuffer = (RQIndexBuffer *)0xFFFFFFFF;
        }
    }
}
