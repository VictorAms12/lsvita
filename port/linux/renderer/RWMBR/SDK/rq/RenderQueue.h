// Partial: declarations are added as decompiled units need them.
#pragma once

#include <string.h>
#include "../../../OSWrapper/arch64define.h"
#include "../../../OSWrapper/OS_BASE/OS/OSMutex.h"
#include "RQEnums.h"

// PC: defined in glue/rwmbr_os.cpp: the queue's thread sleeps until hasWork(), and the main thread wakes it (#4654)
void PortRenderQueueSleep(bool (*hasWork)());
void PortRenderQueueWake();

// The queue's alignment, a pointer's size: the arm64 original rounds its data to 8 bytes, in 64-bit arithmetic
// (`size_t`'s), armv7's to 4. The original's spelling is unconfirmed (no macros in the DWARF)
#define RQ_ALIGN_MASK (sizeof(u_native) - 1)

enum RQCommand
{
    rqVertexBufferSelect,
    rqVertexBufferCreate,
    rqVertexBufferUpdate,
    rqVertexBufferCPU,
    rqVertexBufferDelete,
    rqIndexBufferSelect,
    rqIndexBufferCreate,
    rqIndexBufferUpdate,
    rqIndexBufferCPU,
    rqIndexBufferDelete,
    rqVertexStateCreate,
    rqVertexStateApply,
    rqVertexStateDelete,
    rqSetVertexDescription,
    rqDrawIndexed,
    rqDrawNonIndexed,
    rqBuildShader,
    rqSelectShader,
    rqDeleteShader,
    rqInitTexture,
    rqTextureMipMode,
    rqTextureWrap,
    rqTextureMip,
    rqTextureAniso,
    rqSelectTexture,
    rqDeleteTexture,
    rqTargetCreate,
    rqTargetSelect,
    rqTargetDelete,
    rqTargetViewport,
    rqTargetClear,
    rqTargetScissor,
    rqEnableDepthRead,
    rqEnableDepthWrite,
    rqEnableBlend,
    rqBlendFunc,
    rqDepthFunc,
    // PC: the stencil test, which PC's stencil shadows set (D3D9's D3DRS_STENCIL*, through RenderWare's stencil
    // render states: driver/mbr/barstate.cpp). Android's game draws no stencil, so its queue has no such commands
    rqEnableStencil,
    rqStencilFunc,
    rqStencilOp,
    rqStencilWriteMask,
    rqSetCull,
    rqDisableCull,
    rqSetAlphaTest,
    rqSetZBias,
    rqSetWindingOrder,
    // PC (GTA_FIXES): the channels draws write (D3D9's D3DRS_COLORWRITEENABLE bits: red 1, green 2, blue 4, alpha
    // 8), for the moon's phases (driver/mbr/barstate.cpp's RwOpenGLSetColorWriteMask)
    rqColorWriteMask,
    rqFree,
    rqCopy,
    rqInit,
    rqReadPixels,
    rqSwapBuffers,
    rqDebugMarker,
    rqShutdown,
    rqCleanup,
    rqTextureFromBackBuffer,  // PC: the camera's copy into a texture on the GPU (basprigl.cpp)
    RQC_MAX,
};

typedef void (*RQCommandFunction)(char *&);

struct RenderQueue
{
    // PC: RQC_MAX of each (was 50, Android's command count, which the stencil commands outgrow)
    RQCommandFunction commands[RQC_MAX];
    int commandSizes[RQC_MAX];
    const char *commandNames[RQC_MAX];
    bool multiThread;
    bool useMutex;
    OSMutex commandMutex;
    char *queueStart;
    char *queueEnd;
    char *renderPointer;
    bool flushQueue;
    bool finishQueue;
    char *mainPointer;
    char *mainWorkPointer;
    RQCommand curQueueingCommand;
    RenderQueue();
    ~RenderQueue();
    char *ProcessCommand(char *curPointer);
    bool Process();
    void Reset();
    void Flush();
    void Finish();
#if defined(PLATFORM_VITA)
    /* §62 (draw submission; §61 log, Vita real 500 MHz: city median
       19.3 FPS, draw 35.6 ms/frame vs logic 8.6/stream 1.4/wait 4.6,
       ~777 draws/frame): every queued command used to publish through
       ApplyQueued -- a pthread mutex lock/unlock per command, thousands
       of times per frame on the main thread, contended with the
       graphics thread's snapshot. The queue is single-producer
       (mainWorkPointer is only written here) and the graphics thread
       only reads up to mainPointer, so publication is one atomic
       release store. Commands are now published in batches: at each
       draw, at Flush/Finish, at the swap, and when the queue nears
       full. Order is unchanged, no command or GL state is skipped
       (the §40 state cache stays reverted), and Flush/Finish publish
       before waiting, so anything that needs the graphics thread's
       side effect still synchronises exactly where it did. */
    unsigned int vitaDeferredApplies;
    unsigned int vitaPublishes;
    /* section 66: bytes published to the graphics thread (beat
       perf2 queue cmds/bytesKB/publishes per frame; commands are
       vitaDeferredApplies). Plain main-thread counters, registered
       with the heartbeat -- no atomic add per command. */
    unsigned int vitaQueueBytes;
    char *vitaLastPublished;
    /* Section 64 (safety package, audit 2026-12-21): the 1 MB queue
       had no end guard. Large payloads PrepareFor(size) then write,
       but a single payload bigger than the queue overflowed the heap
       after the flush, and small commands without PrepareFor (e.g.
       UploadMip's pointer path) relied on ApplyQueued's 1024-byte
       margin after the command was already written. Now: PrepareFor
       grows the queue (after a flush, at a command boundary, so no
       reader holds pointers into it) when one command cannot fit;
       QueueCommand flushes first when less than 4 KB remains at a
       boundary (every small command is well under that; the shader
       select, the biggest unprepared one, is ~1.2 KB); and every
       write is clamped at queueEnd as a last resort, counted and
       logged, so a bug truncates instead of corrupting the heap.
       Order and visuals unchanged. */
    unsigned int vitaQueueCapacity;
    unsigned int vitaGuardFlushes;
    unsigned int vitaGuardGrows;
    unsigned int vitaGuardClamps;
    bool vitaAtBoundary;
    void VitaGrowQueue(unsigned int need)
    {
        if (need <= vitaQueueCapacity)
            return;
        unsigned int newCapacity = (need + 0xffffu) & ~0xffffu;
        char *grown = (char *)malloc(newCapacity);
        if (!grown)
        {
            VitaLog("rqguard: queue grow to %u FAILED, keeping %u (writes will clamp)",
                    newCapacity, vitaQueueCapacity);
            return;
        }
        free(queueStart);
        queueStart = grown;
        queueEnd = grown + newCapacity;
        renderPointer = mainPointer = mainWorkPointer = grown;
        vitaLastPublished = grown; /* section 66 */
        vitaQueueCapacity = newCapacity;
        vitaGuardGrows++;
        VitaLog("rqguard: queue grown to %u bytes for one oversized command (grows=%u)",
                newCapacity, vitaGuardGrows);
    }
    unsigned int VitaClampWrite(unsigned int bytes)
    {
        unsigned int room = mainWorkPointer < queueEnd ? (unsigned int)(queueEnd - mainWorkPointer) : 0;
        if (bytes <= room)
            return bytes;
        vitaGuardClamps++;
        if (vitaGuardClamps <= 20)
            VitaLog("rqguard: CLAMPED queue write of %u bytes to %u at queue end (clamps=%u) -- "
                    "a command did not PrepareFor its payload", bytes, room, vitaGuardClamps);
        return room;
    }
    /* build 100 render-thread pipeline: 1 frame in flight. The
       swap used to Finish() (drain the whole frame on the graphics
       thread) before queueing the present, so main-thread logic +
       submission of frame N+1 never overlapped graphics execution
       of frame N. Now the swap waits only the PREVIOUS frame's
       fence (an rqDebugMarker in stream order, posted by the
       graphics thread when reached), queues swap+fence and returns;
       main proceeds while graphics executes the current frame.
       Bounded: at most one frame behind, +1 frame input latency.
       Flush() still drains everything (queue full, readback,
       shutdown) and its fence post is consumed by the next wait,
       so counts stay exact. */
    unsigned int vitaFenceQueued;
    unsigned int vitaFenceDone;
    void WaitPreviousFrame();
    void QueueFrameFence();
    void PublishQueued()
    {
        if (mainWorkPointer > vitaLastPublished)
            vitaQueueBytes += (unsigned int)(mainWorkPointer - vitaLastPublished);
        vitaLastPublished = mainWorkPointer;
        __atomic_store_n(&mainPointer, mainWorkPointer, __ATOMIC_RELEASE);
        vitaPublishes++;
        if (!multiThread)
            Process();
    }
#endif
    void ApplyQueued()
    {
#if defined(PLATFORM_VITA)
        vitaAtBoundary = true; /* section 64: command complete */
        vitaDeferredApplies++;
        if (mainWorkPointer + 1024 > queueEnd)
            Flush();
#else
        if (useMutex)
            OS_MutexObtain(commandMutex);

        __sync_fetch_and_add((u_native *)&mainPointer, mainWorkPointer - mainPointer);

        if (useMutex)
            OS_MutexRelease(commandMutex);

        if (!multiThread)
            Process();
        else
            PortRenderQueueWake();  // PC: Android's thread polls (#4654)

        if (mainPointer + 1024 > queueEnd)
            Flush();
#endif
    }
    void QueueCommand(RQCommand cmd)
    {
#if defined(PLATFORM_VITA)
        /* Section 64: at a command boundary, never start a command
           with less than 4 KB left -- flush (publish + drain + reset)
           first. Mid-command (no ApplyQueued since the last command)
           flushing would publish a partial command, so only the
           write clamp below guards that path. */
        if (vitaAtBoundary && queueEnd - mainWorkPointer < 4096)
        {
            Flush();
            vitaGuardFlushes++;
        }
        vitaAtBoundary = false;
#endif
        curQueueingCommand = cmd;
        *(RQCommand *)mainWorkPointer = cmd;
        mainWorkPointer += sizeof(RQCommand);
    }
    void QueueDataAligned(const void *data, unsigned int bytes)
    {
        mainWorkPointer = (char *)(((u_native)mainWorkPointer + RQ_ALIGN_MASK) & ~RQ_ALIGN_MASK);
#if defined(PLATFORM_VITA)
        memcpy(mainWorkPointer, data, VitaClampWrite(bytes));
#else
        memcpy(mainWorkPointer, data, bytes);
#endif
        // an if/else: the original's arm64 select tests (bytes & mask) == 0, and the merged add has line 0
        if (bytes & RQ_ALIGN_MASK)
            mainWorkPointer += (bytes + RQ_ALIGN_MASK) & ~RQ_ALIGN_MASK;
        else
            mainWorkPointer += bytes;
        if (mainWorkPointer > queueEnd)
            mainWorkPointer = queueEnd; /* section 64: never past the end */
    }
    void QueueAlign() { mainWorkPointer = (char *)(((u_native)mainWorkPointer + RQ_ALIGN_MASK) & ~RQ_ALIGN_MASK); }
    // keeps the queue word-aligned: QueueImmCPUData queues byte sizes that aren't multiples of 4 back to back
    void QueueData(const void *data, unsigned int bytes)
    {
#if defined(PLATFORM_VITA)
        memcpy(mainWorkPointer, data, VitaClampWrite(bytes));
#else
        memcpy(mainWorkPointer, data, bytes);
#endif
        mainWorkPointer += (bytes + sizeof(unsigned int) - 1) & ~(sizeof(unsigned int) - 1);
        if (mainWorkPointer > queueEnd)
            mainWorkPointer = queueEnd; /* section 64: never past the end */
    }
    void PrepareFor(unsigned int size)
    {
#if defined(PLATFORM_VITA)
        /* Section 64: one command bigger than the whole queue used to
           flush and then write past the end anyway. Grow instead
           (PrepareFor is only called at command boundaries). The
           16 MB ceiling refuses absurd sizes from corrupt data; the
           write clamp then truncates instead of corrupting. */
        if (size + 4096 > vitaQueueCapacity && size < 16 * 1024 * 1024)
        {
            Flush();
            VitaGrowQueue(size + 4096);
            return;
        }
#endif
        if (!HasFree(size))
            Flush();
    }
#if defined(PLATFORM_VITA)
    /* Unpublished commands already occupy queue space. */
    bool HasFree(unsigned int size) { return mainWorkPointer + size + RQ_ALIGN_MASK <= queueEnd; }
#else
    bool HasFree(unsigned int size) { return mainPointer + size + RQ_ALIGN_MASK <= queueEnd; }
#endif
    static void Initialize();
    static void Kill();
};

// defined in RenderQueue.cpp
extern RenderQueue *renderQueue;

// defined in RenderQueue.cpp
void RQ_CheckThread();

template <typename T>
inline T RQMax(T a, T b)
{
    return a > b ? a : b;
}

// defined in RenderQueue.cpp (PC: was es2/RQES2Misc.cpp)
extern "C" bool RQCaps[RQC_MAXCAP];

inline bool RQIsPowerOf2(unsigned int val)
{
    return (val & (val - 1)) == 0;
}

inline bool RQHasCap(RQCapability cap)
{
    return RQCaps[cap];
}

template <typename T>
inline T RQ_PopFromQueue(char *&data)
{
    T ret;
    memcpy(&ret, data, sizeof(T));
    data += sizeof(T);
    return ret;
}

template <typename T>
inline T RQ_PopFromQueueAligned(char *&data)
{
    data = (char *)(((u_native)data + RQ_ALIGN_MASK) & ~RQ_ALIGN_MASK);
    T ret;
    memcpy(&ret, data, sizeof(T));
    data += sizeof(T);
    return ret;
}

template <typename T>
inline T RQMin(T a, T b)
{
    return a < b ? a : b;
}

template <typename T>
inline const T *RQ_GetFromQueue(char *&data)
{
    const T *ret = (const T *)data;
    data += sizeof(T);
    return ret;
}

inline const char *RQ_GetDataQueue(char *&data, unsigned int size)
{
    const char *ret = (const char *)(((u_native)data + RQ_ALIGN_MASK) & ~RQ_ALIGN_MASK);
    if (size & RQ_ALIGN_MASK)
        size = (size + RQ_ALIGN_MASK) & ~RQ_ALIGN_MASK;
    data = (char *)ret + size;
    return ret;
}
