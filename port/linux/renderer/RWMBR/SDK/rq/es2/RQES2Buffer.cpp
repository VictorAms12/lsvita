#include <stdlib.h>
#include <string.h>
#include "RQES2.h"
#include "../RQBuffer.h"

bool invalidateActiveAttribs;

GLenum RQVertexAttrFormatToGL(RQVertexAttributeFormat f)
{
    switch (f)
    {
    case VAF_Float:
        return GL_FLOAT;
    case VAF_Byte:
        return GL_BYTE;
    case VAF_UByte:
        return GL_UNSIGNED_BYTE;
    case VAF_Short:
        return GL_SHORT;
    case VAF_UShort:
        return GL_UNSIGNED_SHORT;
    }
    return 0;
}

class ES2VertexBuffer : public RQVertexBuffer
{
public:
    unsigned int size;
    GLuint bufferId;
    static const void *curCPUBuffer;
    static unsigned int curCPUSize;
    static void *safeCPUBuffer;
    static unsigned int safeCPUSize;

    ES2VertexBuffer()
        : size(0),
          bufferId(0)
    {
    }
    ~ES2VertexBuffer() {}

    void SetData(const void *data, unsigned int withSize)
    {
        size = withSize;
        glBufferData(GL_ARRAY_BUFFER, withSize, data, GL_STATIC_DRAW);
    }
};

const void *ES2VertexBuffer::curCPUBuffer;
unsigned int ES2VertexBuffer::curCPUSize;
void *ES2VertexBuffer::safeCPUBuffer;
unsigned int ES2VertexBuffer::safeCPUSize;

RQVertexBuffer *RQVertexBuffer::RQ_BACKEND_MEMBER(Create)(const void *data, unsigned int size)
{
    ES2VertexBuffer *ret = new ES2VertexBuffer();
    curBuffer = ret;
    bufferChanged = true; // Vita: Create rebinds GL behind the desc cache
    renderQueue->QueueCommand(rqVertexBufferCreate);
    {
        const ES2VertexBuffer *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    ret->Update(data, size);
    return ret;
}

extern RQVertexBufferDescription activeDesc;

#if defined(PLATFORM_VITA)
/* Vita geometry root cause (log 56 + photos 424684-424690, NOTES 27):
   CPU-side vertex arrays are the skinned characters. RQMaxBones is 26
   (vitaGL reports 128 vertex uniform vectors), CJ/cops/peds have
   37-61 bones, so UseSkinning() is false and they are blended on the
   CPU and drawn from a client pointer. Upstream that pointer aims
   into the 1 MB render queue, which is fine on GLES2 (the driver
   consumes client data inside glDrawElements) but not on vitaGL:
   disassembly of the SDK 2021 libvitaGL.a shows client indices ARE
   copied at draw time (gpu_alloc_mapped_temp + sceClibMemcpy in
   glDrawElements), while client vertices are NOT copied at all --
   _glDrawElements_CustomShadersIMPL hands the stored attribute
   pointer straight to sceGxmSetVertexStream and sceGxmDraw queues
   it, so the GPU reads that memory asynchronously, after the queue
   has been flushed/reset and overwritten by later commands (and by
   the next frame). Static world/car geometry lives in VBOs and the
   HUD is drawn last, so they stay correct while peds/cops/CJ
   explode into shards; PROLOG1 (~49 draws/frame, low queue churn)
   stayed clean and the approach/gameplay (~836 draws/frame) did
   not, exactly as reported.
   Fix: copy every CPU vertex array into a per-frame arena slot that
   is not reused for 4 swaps (triple buffering + one), so the bytes
   the GPU captured stay untouched until it is done with them.
   Chunks are appended, never realloc'd, so pointers already issued
   in the current frame never move. Render-thread only, like every
   RQ command, so no locking. glBufferSubData is not an alternative
   on this vitaGL: it reallocates and copies the whole buffer. */
namespace
{
struct CpuVertexChunk
{
    char *ptr;
    unsigned int cap;
};
struct CpuVertexSlot
{
    CpuVertexChunk chunks[64];
    unsigned int numChunks;
    unsigned int curChunk;
    unsigned int usedInChunk;
};
CpuVertexSlot cpuVertexSlots[4];
unsigned int cpuVertexSlot;
unsigned int cpuVertexFrameBytes;
unsigned int cpuVertexFrameSets;
unsigned int cpuVertexMaxFrameBytes;
unsigned int cpuVertexFrames;
unsigned long long cpuVertexTotalBytes;
bool cpuVertexArenaLogged;
bool cpuVertexArenaFailed;

const void *CpuVertexArenaCopy(const void *data, unsigned int size)
{
    if (!size)
        return data;
    CpuVertexSlot &slot = cpuVertexSlots[cpuVertexSlot];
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
            const unsigned int cap = aligned > 0x100000 ? aligned : 0x100000;
            char *ptr = (char *)malloc(cap);
            if (!ptr)
            {
                if (!cpuVertexArenaFailed)
                {
                    cpuVertexArenaFailed = true;
                    VitaLog("cpuvertex: arena malloc failed size=%u, falling back to queue pointer", size);
                }
                return data;
            }
            slot.chunks[slot.numChunks].ptr = ptr;
            slot.chunks[slot.numChunks].cap = cap;
            slot.curChunk = slot.numChunks;
            slot.numChunks++;
            slot.usedInChunk = 0;
        }
        else
        {
            if (!cpuVertexArenaFailed)
            {
                cpuVertexArenaFailed = true;
                VitaLog("cpuvertex: arena chunk limit hit size=%u, falling back to queue pointer", size);
            }
            return data;
        }
    }
    char *dst = slot.chunks[slot.curChunk].ptr + slot.usedInChunk;
    memcpy(dst, data, size);
    slot.usedInChunk += aligned;
    cpuVertexFrameBytes += aligned;
    cpuVertexFrameSets++;
    if (!cpuVertexArenaLogged)
    {
        cpuVertexArenaLogged = true;
        VitaLog("cpuvertex: arena on (4 slots, client vertices copied out of the render queue)");
    }
    return dst;
}
} // namespace

void ES2CpuVertexArenaSwap()
{
    VitaGlSwapTick(); /* deferred GL deletes age on the same clock */
    cpuVertexFrames++;
    cpuVertexTotalBytes += cpuVertexFrameBytes;
    if (cpuVertexFrameBytes > cpuVertexMaxFrameBytes)
        cpuVertexMaxFrameBytes = cpuVertexFrameBytes;
    if (cpuVertexFrames % 600 == 0)
    {
        unsigned int arenaKB = 0;
        for (unsigned int i = 0; i < 4; i++)
            for (unsigned int j = 0; j < cpuVertexSlots[i].numChunks; j++)
                arenaKB += cpuVertexSlots[i].chunks[j].cap / 1024;
        VitaLog("cpuvertex: frames=%u lastFrameKB=%u maxFrameKB=%u avgFrameKB=%u setsLastFrame=%u arenaKB=%u failed=%d",
                cpuVertexFrames, cpuVertexFrameBytes / 1024, cpuVertexMaxFrameBytes / 1024,
                (unsigned int)(cpuVertexTotalBytes / cpuVertexFrames / 1024), cpuVertexFrameSets, arenaKB,
                cpuVertexArenaFailed ? 1 : 0);
    }
    cpuVertexFrameBytes = 0;
    cpuVertexFrameSets = 0;
    cpuVertexSlot = (cpuVertexSlot + 1) & 3;
    cpuVertexSlots[cpuVertexSlot].curChunk = 0;
    cpuVertexSlots[cpuVertexSlot].usedInChunk = 0;
}
#endif


// A client-side (CPU) buffer points into the render queue; SetSafe copies it to storage of its own (grown to 4/3 of
// what's needed) so it stays valid for later draws
void RQVertexBuffer::RQ_BACKEND_MEMBER(SetSafe)()
{
#if defined(PLATFORM_VITA)
    /* The arena copy already outlives the queue flush and the GPU's
       deferred read; the single reusable safe buffer would put the
       bytes back into memory the next flush overwrites. */
    return;
#endif
    if (ES2VertexBuffer::curCPUBuffer == NULL)
        return;

    if (ES2VertexBuffer::safeCPUSize < ES2VertexBuffer::curCPUSize)
    {
        if (ES2VertexBuffer::safeCPUBuffer)
            free(ES2VertexBuffer::safeCPUBuffer);
        ES2VertexBuffer::safeCPUSize = ES2VertexBuffer::curCPUSize * 4 / 3;
        ES2VertexBuffer::safeCPUBuffer = malloc(ES2VertexBuffer::safeCPUSize);
    }
    memcpy(ES2VertexBuffer::safeCPUBuffer, ES2VertexBuffer::curCPUBuffer, ES2VertexBuffer::curCPUSize);
    ES2VertexBuffer::curCPUBuffer = ES2VertexBuffer::safeCPUBuffer;
    // PC: GL's attributes keep the pointers rqSetVertexDescription gave them, into the queue, which the flush that
    // called this is about to reuse. A draw queued after the flush (the description before it, the draw after) read
    // its vertices from there: as they were while the main thread hadn't yet written over them, else whatever commands
    // it had written since (#4741, seen with a stalled queue thread). They follow the copy, while no GPU buffer is
    // bound (a buffer's attributes are set again when its draw's description comes: bufferChanged)
    GLint bound = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &bound);
    if (bound != 0)
        return;
    for (unsigned int i = 0; i < VAT_MAX; i++)
    {
        const RQVertexAttributeDescription &attr = activeDesc.attributes[i];
        if (attr.enabled)
            glVertexAttribPointer(i, attr.count, RQVertexAttrFormatToGL(attr.format), attr.normalized, attr.stride,
                                  (const char *)ES2VertexBuffer::curCPUBuffer + attr.offset);
    }
}

void RQ_Command_rqVertexBufferCreate(char *&qData)
{
    ES2VertexBuffer *buff = RQ_PopFromQueue<ES2VertexBuffer *>(qData);
    glGenBuffers(1, &buff->bufferId);
    glBindBuffer(GL_ARRAY_BUFFER, buff->bufferId);
    ES2VertexBuffer::curCPUBuffer = NULL; // Vita: a GPU buffer is bound now; no stale CPU pointer
    ES2VertexBuffer::curCPUSize = 0;
}

void RQ_Command_rqVertexBufferSelect(char *&qData)
{
    ES2VertexBuffer *buff = RQ_PopFromQueue<ES2VertexBuffer *>(qData);
    if (buff)
    {
        glBindBuffer(GL_ARRAY_BUFFER, buff->bufferId);
        ES2VertexBuffer::curCPUBuffer = NULL;
        ES2VertexBuffer::curCPUSize = 0;
    }
    else
    {
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        /* Section 53 (audit 5): Select NULL left curCPUBuffer pointing at
           the previous CPU array, so a following description re-pointer
           (and SetSafe) used that stale pointer as if a CPU array were
           still bound. The index-buffer Select already cleared its own. */
        ES2VertexBuffer::curCPUBuffer = NULL;
        ES2VertexBuffer::curCPUSize = 0;
    }
}

void RQ_Command_rqVertexBufferUpdate(char *&qData)
{
    ES2VertexBuffer *buff = RQ_PopFromQueue<ES2VertexBuffer *>(qData);
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    if (size)
    {
        const void *dataPtr = RQ_GetDataQueue(qData, size);
        buff->SetData(dataPtr, size);
    }
}

void RQ_Command_rqVertexBufferCPU(char *&qData)
{
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    const void *dataPtr = RQ_GetDataQueue(qData, size);
#if defined(PLATFORM_VITA)
    dataPtr = CpuVertexArenaCopy(dataPtr, size);
#endif
    ES2VertexBuffer::curCPUBuffer = dataPtr;
    ES2VertexBuffer::curCPUSize = size;
}

void RQ_Command_rqVertexBufferDelete(char *&qData)
{
    ES2VertexBuffer *buff = RQ_PopFromQueue<ES2VertexBuffer *>(qData);
    glDeleteBuffers(1, &buff->bufferId);
    buff->bufferId = 0;
    delete buff;
}

class ES2IndexBuffer : public RQIndexBuffer
{
public:
    unsigned int size;
    GLuint bufferId;
    static const void *curCPUBuffer;
    static unsigned int curCPUSize;
    static void *safeCPUBuffer;
    static unsigned int safeCPUSize;

    ES2IndexBuffer(RQIndexBufferFormat f)
        : RQIndexBuffer(f),
          size(0),
          bufferId(0)
    {
    }
    ~ES2IndexBuffer() {}

    void SetData(const void *data, unsigned int withSize)
    {
        size = withSize;
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, withSize, data, GL_STATIC_DRAW);
    }
};

const void *ES2IndexBuffer::curCPUBuffer;
unsigned int ES2IndexBuffer::curCPUSize;
void *ES2IndexBuffer::safeCPUBuffer;
unsigned int ES2IndexBuffer::safeCPUSize;

RQIndexBuffer *RQIndexBuffer::RQ_BACKEND_MEMBER(Create)(RQIndexBufferFormat format, const void *data, unsigned int size)
{
    ES2IndexBuffer *ret = new ES2IndexBuffer(format);
    curBuffer = ret;
    bufferChanged = true; // Vita: Create rebinds GL behind the desc cache
    renderQueue->QueueCommand(rqIndexBufferCreate);
    {
        const ES2IndexBuffer *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    ret->Update(data, size);
    return ret;
}

void RQIndexBuffer::RQ_BACKEND_MEMBER(SetSafe)()
{
    if (ES2IndexBuffer::curCPUBuffer == NULL)
        return;

    if (ES2IndexBuffer::safeCPUSize < ES2IndexBuffer::curCPUSize)
    {
        if (ES2IndexBuffer::safeCPUBuffer)
            free(ES2IndexBuffer::safeCPUBuffer);
        ES2IndexBuffer::safeCPUSize = ES2IndexBuffer::curCPUSize * 4 / 3;
        ES2IndexBuffer::safeCPUBuffer = malloc(ES2IndexBuffer::safeCPUSize);
    }
    memcpy(ES2IndexBuffer::safeCPUBuffer, ES2IndexBuffer::curCPUBuffer, ES2IndexBuffer::curCPUSize);
    ES2IndexBuffer::curCPUBuffer = ES2IndexBuffer::safeCPUBuffer;
}

void RQ_Command_rqIndexBufferCreate(char *&qData)
{
    ES2IndexBuffer *buff = RQ_PopFromQueue<ES2IndexBuffer *>(qData);
    glGenBuffers(1, &buff->bufferId);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buff->bufferId);
    ES2IndexBuffer::curCPUBuffer = NULL; // Vita: a GPU buffer is bound now; no stale CPU pointer
    ES2IndexBuffer::curCPUSize = 0;
}

void RQ_Command_rqIndexBufferSelect(char *&qData)
{
    ES2IndexBuffer *buff = RQ_PopFromQueue<ES2IndexBuffer *>(qData);
    if (buff)
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buff->bufferId);
    else
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    ES2IndexBuffer::curCPUBuffer = NULL;
}

void RQ_Command_rqIndexBufferUpdate(char *&qData)
{
    ES2IndexBuffer *buff = RQ_PopFromQueue<ES2IndexBuffer *>(qData);
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    if (size)
    {
        const void *dataPtr = RQ_GetDataQueue(qData, size);
        buff->SetData(dataPtr, size);
    }
}

void RQ_Command_rqIndexBufferCPU(char *&qData)
{
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    const void *dataPtr = RQ_GetDataQueue(qData, size);
    ES2IndexBuffer::curCPUBuffer = dataPtr;
    ES2IndexBuffer::curCPUSize = size;
}

void RQ_Command_rqIndexBufferDelete(char *&qData)
{
    ES2IndexBuffer *buff = RQ_PopFromQueue<ES2IndexBuffer *>(qData);
    glDeleteBuffers(1, &buff->bufferId);
    buff->bufferId = 0;
    delete buff;
}

class ES2VertexState : public RQVertexState
{
public:
    GLuint vaoId;

    ES2VertexState()
        : vaoId(0)
    {
    }
    ~ES2VertexState() {}
};

RQVertexState *RQVertexState::RQ_BACKEND_MEMBER(Create)(RQVertexBuffer *vBuffer, RQIndexBuffer *iBuffer,
                                     RQVertexBufferDescription *usingDesc)
{
    ES2VertexState *newState = new ES2VertexState();
    renderQueue->QueueCommand(rqVertexStateCreate);
    renderQueue->QueueData(&newState, sizeof(newState));
    renderQueue->QueueData(&vBuffer, sizeof(vBuffer));
    renderQueue->QueueData(&iBuffer, sizeof(iBuffer));
    renderQueue->QueueData(usingDesc, sizeof(RQVertexBufferDescription));
    renderQueue->ApplyQueued();
    return newState;
}

// Vertex states (vertex array objects) aren't implemented on ES2: these commands only read their arguments
void RQ_Command_rqVertexStateCreate(char *&qData)
{
    ES2VertexState *state = RQ_PopFromQueue<ES2VertexState *>(qData);
    ES2VertexBuffer *vBuffer = RQ_PopFromQueue<ES2VertexBuffer *>(qData);
    ES2IndexBuffer *iBuffer = RQ_PopFromQueue<ES2IndexBuffer *>(qData);
    const RQVertexBufferDescription &desc = *RQ_GetFromQueue<RQVertexBufferDescription>(qData);
}

void RQ_Command_rqVertexStateApply(char *&qData)
{
    ES2VertexState *state = RQ_PopFromQueue<ES2VertexState *>(qData);
}

void RQ_Command_rqVertexStateDelete(char *&qData)
{
    ES2VertexState *state = RQ_PopFromQueue<ES2VertexState *>(qData);
    delete state;
}

RQVertexBufferDescription activeDesc;

void RQ_Command_rqSetVertexDescription(char *&qData)
{
    /* Section 52: mode 1 (and an invalidation) re-emits enables and
       pointers in full, as before; mode 2 re-points every enabled
       attribute at the newly bound buffer but only enables/disables
       on a real transition against activeDesc, which mirrors the GL
       enable state this handler itself set. */
    unsigned int mode = RQ_PopFromQueue<unsigned int>(qData);
    /* rqmerge (Vita): mode 4 is the merged vertex-select +
       index-select + description command (RQSetBuffersAndDescription):
       flags bit0 vertex changed, bit1 index changed, bit2 description
       present, bit3 description is the unchanged activeDesc mirror
       (no payload, section 63). Binds run in the old queue order --
       vertex, index, attribute pointers -- so GL state at the draw
       is identical; only command dispatch is saved. */
    bool mergedDescRepointer = false;
    if (mode == 5 || mode == 6)
    {
        /* rqcpumerge (build 87): merged CPU vertex payload + index
           (CPU payload, GPU select or untouched) + description.
           Flags: bit0 unbind vertex buffer first, bit1 CPU index
           payload follows, bit2 unbind index buffer first, bit3
           description unchanged (no payload, re-pointer from
           activeDesc as mode 3), bit4 GPU index select. Execution
           mirrors the old command sequence exactly: vertex
           select-NULL, vertex CPU payload (arena copy), index
           select-NULL / CPU payload / GPU select, then the
           description re-pointer below.
           rqdirectarena (build 88): mode 6 is mode 5 with the
           vertex payload already copied once by the main thread
           into its producer arena (RQBuffer.cpp); the queue carries
           the arena pointer instead of the bytes, so there is no
           queue->arena second copy here. The slot is not reused
           for 4 Finish-synchronised frame ends, the same lifetime
           rule this file's render arena uses against sceGxm's
           asynchronous client-vertex read. Everything else --
           flags, index handling, description -- is mode 5's. */
        unsigned int flags = RQ_PopFromQueue<unsigned int>(qData);
        unsigned int vertexSize = RQ_PopFromQueue<unsigned int>(qData);
        unsigned int indexSize = 0;
        ES2IndexBuffer *iBuff = NULL;
        if (flags & 2)
            indexSize = RQ_PopFromQueue<unsigned int>(qData);
        else if (flags & 16)
            iBuff = RQ_PopFromQueue<ES2IndexBuffer *>(qData);
        const void *vertexData = (mode == 6) ? (const void *)RQ_PopFromQueue<char *>(qData)
                                             : RQ_GetDataQueue(qData, vertexSize);
        const void *indexData = (flags & 2) ? RQ_GetDataQueue(qData, indexSize) : NULL;
        if (flags & 1)
        {
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            ES2VertexBuffer::curCPUBuffer = NULL;
            ES2VertexBuffer::curCPUSize = 0;
        }
#if defined(PLATFORM_VITA)
        if (mode == 5)
            vertexData = CpuVertexArenaCopy(vertexData, vertexSize);
#endif
        ES2VertexBuffer::curCPUBuffer = vertexData;
        ES2VertexBuffer::curCPUSize = vertexSize;
        if (flags & 2)
        {
            if (flags & 4)
            {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
                ES2IndexBuffer::curCPUBuffer = NULL;
            }
            ES2IndexBuffer::curCPUBuffer = indexData;
            ES2IndexBuffer::curCPUSize = indexSize;
        }
        else if (flags & 16)
        {
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, iBuff ? iBuff->bufferId : 0);
            ES2IndexBuffer::curCPUBuffer = NULL;
        }
        mergedDescRepointer = (flags & 8) != 0;
    }
    if (mode == 4)
    {
        unsigned int flags = RQ_PopFromQueue<unsigned int>(qData);
        ES2VertexBuffer *vBuff = RQ_PopFromQueue<ES2VertexBuffer *>(qData);
        ES2IndexBuffer *iBuff = RQ_PopFromQueue<ES2IndexBuffer *>(qData);
        if (flags & 1)
        {
            glBindBuffer(GL_ARRAY_BUFFER, vBuff ? vBuff->bufferId : 0);
            ES2VertexBuffer::curCPUBuffer = NULL;
            ES2VertexBuffer::curCPUSize = 0;
        }
        if (flags & 2)
        {
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, iBuff ? iBuff->bufferId : 0);
            ES2IndexBuffer::curCPUBuffer = NULL;
        }
        if (!(flags & 4))
            return;
        mergedDescRepointer = (flags & 8) != 0;
    }
    const bool forceFull = (mode == 1) || invalidateActiveAttribs;
    const bool forcePointer = (mode != 0) || invalidateActiveAttribs;
    /* Section 63: mode 3 carries no description payload -- the main
       thread only sends it when the description is unchanged, and
       queue order guarantees the previous full description already
       landed in activeDesc, so re-pointer from that mirror. */
    const RQVertexBufferDescription &desc =
        (mode == 3 || mergedDescRepointer) ? activeDesc : *RQ_GetFromQueue<RQVertexBufferDescription>(qData);

    for (unsigned int i = 0; i < VAT_MAX; i++)
    {
        const RQVertexAttributeDescription &curAttr = desc.attributes[i];
        if (curAttr.enabled)
        {
            if (!activeDesc.attributes[i].enabled || forceFull)
                glEnableVertexAttribArray(i);
            if (activeDesc.attributes[i] != curAttr || forcePointer || ES2VertexBuffer::curCPUBuffer)
                glVertexAttribPointer(i, curAttr.count, RQVertexAttrFormatToGL(curAttr.format), curAttr.normalized,
                                      curAttr.stride, (const char *)ES2VertexBuffer::curCPUBuffer + curAttr.offset);
        }
        else if (activeDesc.attributes[i].enabled || forceFull)
            glDisableVertexAttribArray(i);
    }

    activeDesc = desc;
    invalidateActiveAttribs = false;
}

void RQ_Command_rqDrawIndexed(char *&qData)
{
    RQDrawMode mode = (RQDrawMode)RQ_PopFromQueue<unsigned int>(qData);
    unsigned int count = RQ_PopFromQueue<unsigned int>(qData);
    u_native off = (u_native)RQ_PopFromQueue<char *>(qData);
    GLvoid *offset = (char *)ES2IndexBuffer::curCPUBuffer + off;

    ES2BindActiveTextures();

    if (mode == RDM_TriStrip && ES2IndexBuffer::curCPUBuffer && ES2VertexBuffer::curCPUBuffer && RQHasCap(RQC_IsMali))
    {
        // unused attributes still need a valid pointer
        unsigned int stride = activeDesc.attributes[VAT_Position].stride;
        for (unsigned int i = 0; i < VAT_MAX; i++)
        {
            const RQVertexAttributeDescription &curAttr = activeDesc.attributes[i];
            if (!curAttr.enabled)
            {
                glVertexAttribPointer(i, 3, GL_FLOAT, GL_FALSE, stride, ES2VertexBuffer::curCPUBuffer);
                glDisableVertexAttribArray(i);
            }
        }
    }

    switch (mode)
    {
    case RDM_Tris:
        glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_SHORT, offset);
        break;
    case RDM_TriStrip:
        glDrawElements(GL_TRIANGLE_STRIP, count, GL_UNSIGNED_SHORT, offset);
        break;
    case RDM_TriFan:
        glDrawElements(GL_TRIANGLE_FAN, count, GL_UNSIGNED_SHORT, offset);
        break;
    case RDM_Quads:
        // original bug: every quad is drawn from the same place, count bytes past offset, instead of quad i's indices
        for (unsigned int i = 0; i < count; i += 4)
            glDrawElements(GL_TRIANGLE_FAN, 4, GL_UNSIGNED_SHORT, (char *)offset + count);
        break;
    case RDM_Lines:
        glDrawElements(GL_LINES, count, GL_UNSIGNED_SHORT, offset);
        break;
    case RDM_LineStrip:
        glDrawElements(GL_LINE_STRIP, count, GL_UNSIGNED_SHORT, offset);
        break;
    }
}

void RQ_Command_rqDrawNonIndexed(char *&qData)
{
    RQDrawMode mode = (RQDrawMode)RQ_PopFromQueue<unsigned int>(qData);
    unsigned int first = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int count = RQ_PopFromQueue<unsigned int>(qData);

    ES2BindActiveTextures();

    switch (mode)
    {
    case RDM_Tris:
        glDrawArrays(GL_TRIANGLES, first, count);
        break;
    case RDM_TriStrip:
        glDrawArrays(GL_TRIANGLE_STRIP, first, count);
        break;
    case RDM_TriFan:
        glDrawArrays(GL_TRIANGLE_FAN, first, count);
        break;
    case RDM_Quads:
        for (unsigned int i = 0; i < count; i += 4)
            glDrawArrays(GL_TRIANGLE_FAN, first + i, 4);
        break;
    case RDM_Lines:
        glDrawArrays(GL_LINES, first, count);
        break;
    case RDM_LineStrip:
        glDrawArrays(GL_LINE_STRIP, first, count);
        break;
    }
}
