#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "RenderQueue.h"
#include "RQBuffer.h"
#include "RQBackend.h"
#include "../../../OSWrapper/OS_BASE/OS/OSSemaphore.h"
#include "../../../OSWrapper/OS_BASE/OS/OSThread.h"

// defined in src/texdb/batexdb_runtime.cpp
bool IsLowSpecDevice();
// defined in OS_AND/ANDMain.cpp
extern "C" int IsAndroidPaused;

// PC: the commands are the selected backend's (RQBackend.h, #4685), but for rqFree and rqCopy, this file's
void RQ_Command_rqFree(char *&qData);
void RQ_Command_rqCopy(char *&qData);

bool commandLog;
OSThreadHandle GraphicsThreadHandle;
OSSemaphore GraphicsFlushSemaphore;
OSSemaphore GraphicsFinishSemaphore;
#if defined(PLATFORM_VITA)
OSSemaphore GraphicsFenceSemaphore; /* build 100 pipeline fence */
#endif
bool KillGraphicsThread;
RenderQueue *renderQueue;
// PC: the backend's caps and bone count, set by its rqInit (rq/es2/RQES2Misc.cpp's or rq/vulkan/RQVKDevice.cpp's), here
// so the backends share them (were RQES2Misc.cpp's)
bool RQCaps[RQC_MAXCAP];
int RQMaxBones;

// PC: $GTASA_PORT_RATE's counters (#4654): what the main thread waited on the queue's thread (flushes, finishes), and
// what the queue's thread spent drawing, swapping (rwmbr_os.cpp's OS_ScreenSwapBuffers) and idle, printed once a real
// second by the queue's thread
static bool rateTrace;
static unsigned int rateFlushes, rateFinishes, rateSleeps;
static unsigned long long rateMainWait, rateIdle;
unsigned long long rqRateSwap;
// PC: platform/platform.h's, for the rate trace's long frames: totals the main thread waited
extern unsigned long long portRateQueueWait;
extern unsigned portRateQueueFlushes, portRateQueueFinishes;

#if defined(_WIN32)
extern "C" __declspec(dllimport) int __stdcall QueryPerformanceCounter(long long *count);
extern "C" __declspec(dllimport) int __stdcall QueryPerformanceFrequency(long long *frequency);
#endif

unsigned long long RQ_Nanoseconds()
{
#if defined(_WIN32)
    // the clang-built Windows exe's (#4688)
    static long long frequency;
    long long count;
    if (!frequency)
        QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&count);
    return (unsigned long long)(count / frequency) * 1000000000ull +
           (unsigned long long)(count % frequency) * 1000000000ull / frequency;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000000000ull + now.tv_nsec;
#endif
}

static void TraceRate()
{
    static unsigned long long start;
    unsigned long long now = RQ_Nanoseconds();
    if (!start)
        start = now;
    if (now - start < 1000000000ull)
        return;
    double real = (now - start) / 1e9, ms = 1e6 * real;
    unsigned long long busy = (now - start) - rateIdle - rqRateSwap;
    fprintf(stderr,
            "rq: %.0f flushes %.0f finishes a second; main thread waited %.0f ms; queue's thread drew %.0f ms, "
            "swapped %.0f ms, idle %.0f ms (%.0f sleeps)\n",
            rateFlushes / real, rateFinishes / real, rateMainWait / ms, busy / ms, rqRateSwap / ms, rateIdle / ms,
            rateSleeps / real);
    start = now;
    rateFlushes = rateFinishes = rateSleeps = 0;
    rateMainWait = rateIdle = rqRateSwap = 0;
}

RenderQueue::RenderQueue()
    : multiThread(true),
      useMutex(true)
{
    commandMutex = OS_MutexCreate("RenderCommand");
#if defined(PLATFORM_VITA)
    /* Section 68: 4 MB command queue instead of 1 MB. The section 67
       real-hardware city log publishes a median ~427 KB/frame and
       Finish does not reset the queue, so the 1 MB ring filled and
       forced a drain/reset Flush about 0.42 times/frame, costing a
       median ~1.1 ms/frame of main-thread wait (perf2 rqflush) while
       the graphics thread was only ~27% busy. Quadrupling the ring
       should cut those mid-frame flushes roughly fourfold with no
       visual, distance, lighting or command-order change; the extra
       3 MB is plain heap, and the section 64 end guard/grow/clamp
       logic is unchanged. rqbatch queueCap proves the size. */
    const unsigned int queueCapacity = 0x400000;
#else
    // 512 KB of commands on low-spec devices, else 1 MB
    const unsigned int queueCapacity = IsLowSpecDevice() ? 0x80000 : 0x100000;
#endif
    queueStart = (char *)malloc(queueCapacity);
    queueEnd = queueStart + queueCapacity;
    renderPointer = queueStart;
    mainPointer = queueStart;
    mainWorkPointer = queueStart;
    flushQueue = false;
    finishQueue = false;
#if defined(PLATFORM_VITA)
    vitaDeferredApplies = 0;
    vitaPublishes = 0;
    vitaQueueBytes = 0; /* section 66 */
    vitaLastPublished = queueStart;
    VitaPerfRegisterQueueCounters(&vitaDeferredApplies, &vitaQueueBytes, &vitaPublishes);
    vitaQueueCapacity = (unsigned int)(queueEnd - queueStart); /* section 64 */
    vitaGuardFlushes = 0;
    vitaGuardGrows = 0;
    vitaGuardClamps = 0;
    vitaAtBoundary = true;
    vitaFenceQueued = 0;
    vitaFenceDone = 0;
#endif
    RQSelectedBackend();  // PC: the first linked, if none was selected
#define RQCOMMAND(name, size) \
    commands[name] = rqBackend.commands[name]; \
    commandSizes[name] = size; \
    commandNames[name] = #name;
#include "RQCommands.inl"
#undef RQCOMMAND
}

RenderQueue::~RenderQueue()
{
    free(queueStart);
    queueStart = queueEnd = NULL;
}

char *RenderQueue::ProcessCommand(char *curPointer)
{
    unsigned int command = *(unsigned int *)curPointer;
    curPointer += sizeof(unsigned int);
    unsigned short flags = command >> 16;
    RQCommand cmd = (RQCommand)(command & 0xffff);
    commands[cmd](curPointer);
#if defined(PLATFORM_VITA)
    /* build 100: rqDebugMarker is the frame fence (unused elsewhere
       in the queue); reaching it in stream order means every draw
       and the swap before it executed on this thread */
    if (cmd == rqDebugMarker && multiThread)
    {
        __atomic_add_fetch(&vitaFenceDone, 1, __ATOMIC_RELEASE);
        OS_SemaphorePost(GraphicsFenceSemaphore);
    }
#endif
    return curPointer;
}

void RenderQueue::Reset()
{
#if defined(PLATFORM_VITA)
    vitaLastPublished = queueStart; /* section 66: pointers rewind below */
#endif
    if (useMutex)
        OS_MutexObtain(commandMutex);
    __sync_fetch_and_sub((u_native *)&mainPointer, mainPointer - queueStart);
    __sync_fetch_and_sub((u_native *)&mainWorkPointer, mainWorkPointer - queueStart);
    __sync_fetch_and_sub((u_native *)&renderPointer, renderPointer - queueStart);
    if (useMutex)
        OS_MutexRelease(commandMutex);
}

bool RenderQueue::Process()
{
#if defined(PLATFORM_VITA)
    /* §44 (CPU/draw; §43 kept: median 29.3->29.15 FPS, mean
       28.65->28.68, p10 26.8->26.9, only 2.8% of texture selects
       skipped, no regression): this loop took commandMutex once
       per queued command -- thousands of times per frame at ~700
       draws (description + shader/texture/buffer selects + draw),
       on the render thread, while the main thread takes the same
       mutex in every ApplyQueued. At 444 MHz that lock/unlock and
       cache-line ping-pong is pure submission overhead. Take the
       mutex once, snapshot mainPointer (only ever advanced by
       ApplyQueued under this mutex, after a whole command is
       written, so the snapshot never splits a command), release,
       and process exactly up to the snapshot. Commands queued
       meanwhile wait for the next Process() call, which the
       graphics thread makes immediately when flush/finish is set
       and on its next loop otherwise -- same order, no command
       skipped, no GL state touched (the §40 cache stays
       reverted). Reset() still runs under the mutex with the main
       thread waiting on the flush semaphore. Counters name the
       batch size on the same route. */
    /* §62: mainPointer is published with a release store in
       PublishQueued(); this acquire load pairs with it, so every
       command byte up to the snapshot is visible. No mutex. */
    char *const end = __atomic_load_n(&mainPointer, __ATOMIC_ACQUIRE);
    bool ret = false;
    unsigned int batch = 0;
    while (renderPointer < end)
    {
        renderPointer = ProcessCommand(renderPointer);
        ret = true;
        batch++;
    }
    if (batch)
    {
        static unsigned int batches, commands;
        batches++;
        commands += batch;
        if (commands >= 1000000)
        {
            VitaLog("rqbatch: batches=%u commands=%u avgPerBatch=%u deferredApplies=%u publishes=%u "
                    "guardFlushes=%u guardGrows=%u guardClamps=%u queueCap=%u (section 62/64)",
                    batches, commands, commands / batches, vitaDeferredApplies, vitaPublishes,
                    vitaGuardFlushes, vitaGuardGrows, vitaGuardClamps, vitaQueueCapacity);
            batches = 0;
            commands = 0;
        }
    }
    return ret;
#else
    bool ret = false;
    while (true)
    {
        if (useMutex)
            OS_MutexObtain(commandMutex);
        if (renderPointer >= mainPointer)
        {
            if (useMutex)
                OS_MutexRelease(commandMutex);
            break;
        }
        if (useMutex)
            OS_MutexRelease(commandMutex);
        renderPointer = ProcessCommand(renderPointer);
        ret = true;
    }
    return ret;
#endif
}

void RenderQueue::Flush()
{
#if defined(PLATFORM_VITA)
    /* section 66: Flush vs Finish count + whole-call wait (publish
       included; the semaphore part is already inside VP_RQWAIT) */
    unsigned long long perfFlushStartUs = VitaPerfNowUs();
    VitaTraceAdd(VT_RQ_FLUSHES, 1);
    PublishQueued(); /* §62: deferred commands go out before waiting */
#endif
    if (multiThread)
    {
        unsigned long long start = rateTrace ? RQ_Nanoseconds() : 0;
        // PC: seen by the queue's thread before it sleeps, or it's woken (#4654)
        __atomic_store_n(&flushQueue, true, __ATOMIC_SEQ_CST);
        PortRenderQueueWake();
        OS_SemaphoreWait(GraphicsFlushSemaphore);
        if (rateTrace)
        {
            unsigned long long waited = RQ_Nanoseconds() - start;
            rateFlushes++;
            rateMainWait += waited;
            portRateQueueFlushes++;
            portRateQueueWait += waited;
        }
    }
    else
        Reset();
#if defined(PLATFORM_VITA)
    VitaPerfAddUs(VP_RQFLUSH_WAIT, (unsigned int)(VitaPerfNowUs() - perfFlushStartUs));
#endif
}

void RenderQueue::Finish()
{
#if defined(PLATFORM_VITA)
    unsigned long long perfFinishStartUs = VitaPerfNowUs();
    VitaTraceAdd(VT_RQ_FINISHES, 1);
    PublishQueued(); /* §62: deferred commands go out before waiting */
#endif
    if (multiThread)
    {
        unsigned long long start = rateTrace ? RQ_Nanoseconds() : 0;
        // PC: seen by the queue's thread before it sleeps, or it's woken (#4654)
        __atomic_store_n(&finishQueue, true, __ATOMIC_SEQ_CST);
        PortRenderQueueWake();
        OS_SemaphoreWait(GraphicsFinishSemaphore);
        if (rateTrace)
        {
            unsigned long long waited = RQ_Nanoseconds() - start;
            rateFinishes++;
            rateMainWait += waited;
            portRateQueueFinishes++;
            portRateQueueWait += waited;
        }
    }
#if defined(PLATFORM_VITA)
    VitaPerfAddUs(VP_RQFINISH_WAIT, (unsigned int)(VitaPerfNowUs() - perfFinishStartUs));
#endif
}

#if defined(PLATFORM_VITA)
void RenderQueue::WaitPreviousFrame()
{
    if (!multiThread || vitaFenceQueued == 0)
        return;
    unsigned long long startUs = VitaPerfNowUs();
    OS_SemaphoreWait(GraphicsFenceSemaphore);
    unsigned int waitedUs = (unsigned int)(VitaPerfNowUs() - startUs);
    VitaPerfAddUs(VP_RQFINISH_WAIT, waitedUs);
    VitaTraceAdd(VT_RQ_FENCE_WAITS, 1);
    VitaTraceAdd(VT_RQ_FENCE_WAIT_US, (int)waitedUs);
    vitaFenceQueued--;
}

void RenderQueue::QueueFrameFence()
{
    if (!multiThread)
        return;
    QueueCommand(rqDebugMarker);
    ApplyQueued();
    PublishQueued();
    PortRenderQueueWake();
    vitaFenceQueued++;
    VitaTraceAdd(VT_RQ_PIPELINED_FRAMES, 1);
}
#endif

// PC: what wakes the queue's thread (rwmbr_os.cpp's PortRenderQueueSleep, #4654): commands, a flush, a finish or the
// kill, each stored before the main thread's PortRenderQueueWake
static bool GraphicsThreadHasWork()
{
    return __atomic_load_n(&KillGraphicsThread, __ATOMIC_SEQ_CST) ||
           __atomic_load_n(&renderQueue->flushQueue, __ATOMIC_SEQ_CST) ||
           __atomic_load_n(&renderQueue->finishQueue, __ATOMIC_SEQ_CST) ||
           __atomic_load_n(&renderQueue->renderPointer, __ATOMIC_SEQ_CST) <
               __atomic_load_n(&renderQueue->mainPointer, __ATOMIC_SEQ_CST);
}

unsigned int GraphicsThread(void *data)
{
    OS_ThreadMakeCurrent();
    OS_ThreadSetValue(renderQueue);
    while (!__atomic_load_n(&KillGraphicsThread, __ATOMIC_SEQ_CST))
    {
        if (IsAndroidPaused)
        {
            OS_ThreadUnmakeCurrent();
            while (IsAndroidPaused)
                OS_ThreadSleep(10000);
            OS_ThreadMakeCurrent();
        }
        bool processed = renderQueue->Process();
        if (__atomic_load_n(&renderQueue->flushQueue, __ATOMIC_SEQ_CST))
        {
            renderQueue->Process();
            RQIndexBuffer::SetSafe();
            RQVertexBuffer::SetSafe();
            renderQueue->Reset();
            __atomic_store_n(&renderQueue->flushQueue, false, __ATOMIC_SEQ_CST);
            OS_SemaphorePost(GraphicsFlushSemaphore);
        }
        if (__atomic_load_n(&renderQueue->finishQueue, __ATOMIC_SEQ_CST))
        {
            renderQueue->Process();
            __atomic_store_n(&renderQueue->finishQueue, false, __ATOMIC_SEQ_CST);
            OS_SemaphorePost(GraphicsFinishSemaphore);
        }
        if (!processed)
        {
            unsigned long long start = rateTrace ? RQ_Nanoseconds() : 0;
            // PC: sleeps until there is work (Android's: OS_ThreadSleep(30))
            PortRenderQueueSleep(GraphicsThreadHasWork);
            if (rateTrace)
            {
                rateSleeps++;
                rateIdle += RQ_Nanoseconds() - start;
            }
        }
        if (rateTrace)
            TraceRate();
    }
    OS_ThreadUnmakeCurrent();
    return 0;
}

void RenderQueue::Initialize()
{
    renderQueue = new RenderQueue();
    rateTrace = getenv("GTASA_PORT_RATE") != NULL;
    if (renderQueue->multiThread)
    {
        OS_ThreadUnmakeCurrent();
        GraphicsFlushSemaphore = OS_SemaphoreCreate();
        GraphicsFinishSemaphore = OS_SemaphoreCreate();
#if defined(PLATFORM_VITA)
        GraphicsFenceSemaphore = OS_SemaphoreCreate();
#endif
        GraphicsThreadHandle = OS_ThreadLaunch(GraphicsThread, NULL, 2, "RenderQueue", 0, OSTP_MAX);
    }
}

void RenderQueue::Kill()
{
    if (renderQueue->multiThread)
    {
        __atomic_store_n(&KillGraphicsThread, true, __ATOMIC_SEQ_CST);
        PortRenderQueueWake();  // PC: #4654
        OS_ThreadWait(GraphicsThreadHandle);
        OS_ThreadClose(GraphicsThreadHandle);
        GraphicsThreadHandle = NULL;
    }
    delete renderQueue;
}

void RQ_CheckThread()
{
}

void RQ_Command_rqFree(char *&qData)
{
    void *ptr = RQ_PopFromQueue<void *>(qData);
    free(ptr);
}

void RQ_Command_rqCopy(char *&qData)
{
    void *destPtr = RQ_PopFromQueue<void *>(qData);
    void *srcPtr = RQ_PopFromQueue<void *>(qData);
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    memcpy(destPtr, srcPtr, size);
}
