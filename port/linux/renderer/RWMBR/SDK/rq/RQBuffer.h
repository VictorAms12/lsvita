// Partial: declarations are added as decompiled units need them.
#pragma once

#include "RQBackendNames.h"

#include <string.h>
#include "RQEnums.h"

struct RQVertexAttributeDescription
{
    bool enabled;
    bool normalized;
    unsigned int count;
    unsigned int stride;
    unsigned int offset;
    RQVertexAttributeFormat format;
    RQVertexAttributeDescription()
        : enabled(false)
    {
    }
    bool operator!=(const RQVertexAttributeDescription &other) const
    {
        return memcmp(this, &other, sizeof(RQVertexAttributeDescription)) != 0;
    }
};

struct RQVertexBufferDescription
{
    RQVertexAttributeDescription attributes[VAT_MAX];
    // the bodies are from their users (emu_glEndInternal)
    void SetAttribute(RQVertexAttributeType type, unsigned int count, RQVertexAttributeFormat format, bool norm,
                      unsigned int stride, unsigned int offset)
    {
        attributes[type].enabled = true;
        attributes[type].count = count;
        attributes[type].format = format;
        attributes[type].normalized = norm;
        attributes[type].stride = stride;
        attributes[type].offset = offset;
    }
    void DisableAttribute(RQVertexAttributeType type) { attributes[type].enabled = false; }
    bool operator!=(const RQVertexBufferDescription &other) const
    {
        return memcmp(this, &other, sizeof(RQVertexBufferDescription)) != 0;
    }
};

class RQVertexBuffer
{
public:
    static RQVertexBuffer *curBuffer;

protected:
    virtual ~RQVertexBuffer() {}

public:
    void Update(const void *data, unsigned int size);
    static RQVertexBuffer *RQ_BACKEND_MEMBER(Create)(const void *data, unsigned int size);
    static void Set(RQVertexBuffer *buffer);
    static void Set(const void *data, unsigned int size, void (*QueueCPUData)());
    static void Delete(RQVertexBuffer *toDelete);
    static void RQ_BACKEND_MEMBER(SetSafe)();
};

class RQIndexBuffer
{
public:
    static RQIndexBuffer *curBuffer;

protected:
    RQIndexBufferFormat format;
    RQIndexBuffer(RQIndexBufferFormat withFormat)
        : format(withFormat)
    {
    }
    virtual ~RQIndexBuffer() {}

public:
    void Update(const void *data, unsigned int size);
    static RQIndexBuffer *RQ_BACKEND_MEMBER(Create)(RQIndexBufferFormat format, const void *data, unsigned int size);
    static void Set(RQIndexBuffer *buffer);
    static void Set(const void *data, unsigned int size);
    static void Delete(RQIndexBuffer *toDelete);
    static void RQ_BACKEND_MEMBER(SetSafe)();
};

class RQVertexState
{
public:
    static RQVertexState *curState;

protected:
    virtual ~RQVertexState() {}

public:
    static RQVertexState *RQ_BACKEND_MEMBER(Create)(RQVertexBuffer *vBuffer, RQIndexBuffer *iBuffer, RQVertexBufferDescription *usingDesc);
    static void Delete(RQVertexState *state);
    static void Apply(RQVertexState *state);
};

// defined in RQBuffer.cpp
void RQSetDescription(const RQVertexBufferDescription &desc);
/* Vita (rqmerge, 2026-12-26, log_13 LV night: 8067 queue commands for
   1448 draws): the GPU-resource draw path queued vertex-buffer select,
   index-buffer select and vertex description as three commands per
   mesh, ~5.6 commands/draw, on top of texture/shader selects and the
   draw itself. This queues the three as ONE rqSetVertexDescription
   mode-4 command at the exact same queue position, with the same
   cache decisions (same buffer/description repeats still queue
   nothing) and the render thread executing the same binds and
   attribute pointers in the same order. CPU-array payloads keep the
   old path. setIndex=false leaves the index buffer untouched, as
   the non-indexed draw path always did. */
void RQSetBuffersAndDescription(RQVertexBuffer *vertexBuffer, RQIndexBuffer *indexBuffer,
                                bool setIndex, const RQVertexBufferDescription &desc);
/* Vita build 87 (rqcpumerge): the CPU-array draw path the rqmerge
   above left behind queued up to five commands per mesh -- vertex
   select-NULL, vertex payload, index select-NULL, index payload,
   description -- for the ~100 CPU-array draws a frame (cpuvertex
   setsLastFrame, log_15) inside the ~4.4 queue commands/draw of LV
   night. This queues them as ONE rqSetVertexDescription mode-5
   command at the same queue position, payloads byte for byte, the
   render thread running the same unbinds, arena copy and attribute
   pointers in the same order. indexData non-NULL is a CPU index
   payload; else setIndexGpu selects indexGpu; else the index
   buffer is untouched, as the old sequence left it. */
void RQSetCpuBuffersAndDescription(const void *vertexData, unsigned int vertexSize,
                                   const void *indexData, unsigned int indexSize,
                                   RQIndexBuffer *indexGpu, bool setIndexGpu,
                                   const RQVertexBufferDescription &desc);
/* Vita build 88 (rqdirectarena): the mode-5 payload above was copied
   twice -- main thread into the render queue, render thread out of
   the queue into its CPU vertex arena (the arena exists because
   vitaGL hands the client vertex pointer to sceGxm, which reads it
   asynchronously; see RQES2Buffer.cpp). Now the main thread copies
   the vertex payload ONCE, straight into a producer arena slot it
   owns, and the queue carries only the pointer (mode 6); the render
   thread binds that pointer with no second copy. Index payloads keep
   the queue path (vitaGL copies client indices inside glDrawElements,
   so they were never double-copied). Slots rotate in
   RQCpuVertexArenaFrameEnd(), called by the swap path after
   renderQueue->Finish() has drained the frame's commands, and a slot
   is not reused for 4 frame ends -- the same not-reused-for-4-swaps
   margin the render-thread arena proved, with each frame end
   Finish-synchronised. Allocation failure falls back to the mode-5
   queue payload, byte for byte. The sceGxm variant keeps mode 5's
   old sequence and never calls this. */
void RQCpuVertexArenaFrameEnd();
// Vita: set by the ES2 buffer Create paths too (they rebind GL buffers
// behind the description cache's back; see RQSetDescription)
extern bool bufferChanged;
