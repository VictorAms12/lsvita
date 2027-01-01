// The CD stream (IOP/cdstream/CdStream.h) on a pthread reader, in place of eecdstream_osw.cpp's Win32 one.
//
// The same model as PC's: up to MAX_CDIMAGES image files (an image's index in a position's top 8 bits, sectors of 2048
// bytes below), one request per channel queued for one reader thread, CdStreamGetStatus polling a channel and
// CdStreamSync waiting for it. PC reads with overlapped I/O (or seeks and reads on its thread); this reads with
// pread on the thread. One difference on purpose: PC's CdStreamSync tests the request's size and then waits on the
// channel's semaphore, and a read that ends between the two leaves it waiting for good (the loading-screen stalls under
// wine). Here the channel's state is under a mutex and the wait is on a condition, so it can't miss the end.
#include "platform.h"

#include "IOP/cdstream/CdStream.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(PLATFORM_VITA)
#include <psp2/kernel/threadmgr.h>
#endif

#define CDSTREAM_SECTOR_SIZE 2048
#define CDSTREAM_IMAGE_SHIFT 24
#define CDSTREAM_SECTOR_MASK 0xffffff

char gCdImageNames[MAX_CDIMAGES][64];

namespace {

struct Channel
{
    unsigned int posn;
    unsigned int size;  // sectors still to read: nonzero while queued or reading
    void *buffer;
    int file;
    bool loading;
    int error;
};

int imageFiles[MAX_CDIMAGES];
int numChannels;
Channel *channels;
int lastPosnRead;

pthread_t reader;
bool readerRunning;
bool readerStopping;
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t queued = PTHREAD_COND_INITIALIZER;  // a request was added (or the reader should stop)
pthread_cond_t done = PTHREAD_COND_INITIALIZER;    // a request ended (on the monotonic clock: CdStreamInit)
int *queue;  // channels in request order, a ring of numChannels + 1
int queueFirst, queueLast;

void *ReaderMain(void *)
{
#if defined(PLATFORM_VITA) && defined(GTASA_VITA_CAP_UNLOCKER)
    VitaPinCurrentThread(2, "cdstream-reader");
#endif
    pthread_mutex_lock(&lock);
    for (;;) {
        PortWaitNote("a CD stream request");
#if defined(PLATFORM_VITA)
        /* Vita3K log 2026-12-20: reader started, request queued
           (loading=0) but never picked up and no read log: the
           pthread_cond signal/wait pair never woke the reader.
           Poll the queue instead of trusting condvars here. */
        while (queueFirst == queueLast && !readerStopping) {
            pthread_mutex_unlock(&lock);
            sceKernelDelayThread(1000);
            pthread_mutex_lock(&lock);
        }
#else
        while (queueFirst == queueLast && !readerStopping)
            pthread_cond_wait(&queued, &lock);
#endif
        PortWaitNote(NULL);
        if (readerStopping)
            break;
        Channel &channel = channels[queue[queueFirst]];
        channel.loading = true;
        int file = channel.file;
        void *buffer = channel.buffer;
        size_t bytes = (size_t)channel.size * CDSTREAM_SECTOR_SIZE;
        off_t offset = (off_t)channel.posn * CDSTREAM_SECTOR_SIZE;
        pthread_mutex_unlock(&lock);
#if defined(PLATFORM_VITA)
        static int readsLogged;
        if (readsLogged < 8)
            VitaLog("cdstream: read #%d file=%d offset=%u bytes=%u",
                    ++readsLogged, file, (unsigned)offset, (unsigned)bytes);
#endif
        int error = 0;
        size_t total = 0;
        while (total < bytes) {
            ssize_t got = pread(file, (char *)buffer + total, bytes - total, offset + total);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0) {
                // Fix (#5711): the end of the file inside the request (a truncated image) is an error too. PC's
                // ReadFile succeeds there with fewer bytes and nothing checked the count, so the conversion was given
                // the buffer's stale data as the file (smeas2's run on #5711); eecdstream_osw.cpp checks it now as
                // well. The end inside the last sector isn't: a tool may not pad an image's last file to a whole
                // sector, which PC read. The rest of that sector is zeroed
                if (got < 0 || bytes - total >= CDSTREAM_SECTOR_SIZE)
                    error = CDSTREAM_STATUS_READ_ERROR;
                else
                    memset((char *)buffer + total, 0, bytes - total);
                break;
            }
            total += (size_t)got;
        }

#if defined(PLATFORM_VITA)
        VitaTraceAdd(VT_CD_READ, 1);
        VitaTraceAdd(VT_CD_KB, (int)(total / 1024));
        if (error) {
            VitaTraceAdd(VT_CD_ERROR, 1);
            VitaLog("cdstream: read ERROR file=%d offset=%u bytes=%u total=%u error=%d",
                    file, (unsigned)offset, (unsigned)bytes, (unsigned)total, error);
        } else {
            /* §33: readsLogged stops at 8, so testing it here logged
               EVERY read forever (2363 synced lines in log 0_mt7i,
               each open-append-sync-close x2 under the log lock, and
               the channel only freed after it) -- the biggest
               avoidable log/FS contention in the frame-1 burst.
               Count completions separately; beat counters keep totals. */
            static int doneLogged;
            if (doneLogged < 8) {
                doneLogged++;
                VitaLog("cdstream: read done error=%d total=%u", error, (unsigned)total);
            }
        }
#endif
        pthread_mutex_lock(&lock);
        channel.error = error;
        channel.size = 0;
        channel.loading = false;
        queueFirst = (queueFirst + 1) % (numChannels + 1);
        pthread_cond_broadcast(&done);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

}  // namespace

int32 GetGTA3ImgSize()
{
    struct stat info;
    if (imageFiles[0] < 0 || fstat(imageFiles[0], &info) != 0)
        return 0;
    return (int32)info.st_size;
}

void CdStreamInit(int count)
{
    for (int i = 0; i < MAX_CDIMAGES; i++) {
        imageFiles[i] = -1;
        gCdImageNames[i][0] = '\0';
    }
    numChannels = count;
    channels = new Channel[count];
    memset(channels, 0, sizeof(Channel) * count);
    queue = new int[count + 1];
    queueFirst = queueLast = 0;
#if !defined(__APPLE__) && !defined(PLATFORM_VITA)
    // CdStreamWait's timed wait counts on the monotonic clock, so a change of the wall clock can't stretch it. macOS
    // has no pthread_condattr_setclock: its wait is relative (pthread_cond_timedwait_relative_np)
    pthread_condattr_t attributes;
    pthread_condattr_init(&attributes);
    pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    pthread_cond_destroy(&done);
    pthread_cond_init(&done, &attributes);
    pthread_condattr_destroy(&attributes);
#endif
    readerStopping = false;
#if defined(PLATFORM_VITA)
    /* Section 64: reader thread on a 256 KB stack, not the ~32 KB
       SDK default (section 33 small-stack class). */
    pthread_attr_t readerAttributes;
    pthread_attr_init(&readerAttributes);
    pthread_attr_setstacksize(&readerAttributes, 256 * 1024);
    readerRunning = pthread_create(&reader, &readerAttributes, ReaderMain, NULL) == 0;
    pthread_attr_destroy(&readerAttributes);
#else
    readerRunning = pthread_create(&reader, NULL, ReaderMain, NULL) == 0;
#endif
#if defined(PLATFORM_VITA)
    /* stderr is invisible on the Vita: a reader that never started
       would queue reads and CdStreamSync would wait forever at ~50%
       loading, with nothing in log.txt to say why */
    VitaLog("cdstream: reader thread %s (%d channels)",
            readerRunning ? "started" : "FAILED to start", count);
#endif
    if (!readerRunning)
        printf("%s: failed to create streaming thread\n", "cdvd_stream");
}

void CdStreamShutdown()
{
    if (readerRunning) {
        pthread_mutex_lock(&lock);
        readerStopping = true;
        pthread_cond_broadcast(&queued);
        pthread_mutex_unlock(&lock);
        pthread_join(reader, NULL);
        readerRunning = false;
    }
    delete[] queue;
    delete[] channels;
    queue = NULL;
    channels = NULL;
}

int CdStreamOpen(const char *pFilename, bool)
{
    int i;
    for (i = 0; i < MAX_CDIMAGES; i++)
        if (imageFiles[i] < 0)
            break;
    // Fix (#5713): a failure returns -1 (CdStream.h), where this returned 0 as PC did: the image in slot 0 (the first
    // one opened, an SFX pak or gta3.img), so the failed image's reads went to another one. -D_FILE_OFFSET_BITS=64
    // (CMakeLists.txt) lets the i386 build open an image of 2 GB or more, which failed with EOVERFLOW
    if (i == MAX_CDIMAGES)
        return -1;
    imageFiles[i] = open(ResolvePath(pFilename).c_str(), O_RDONLY);
    if (imageFiles[i] < 0)
        return -1;
    strncpy(gCdImageNames[i], pFilename, sizeof(gCdImageNames[i]) - 1);
    gCdImageNames[i][sizeof(gCdImageNames[i]) - 1] = '\0';
    return i << CDSTREAM_IMAGE_SHIFT;
}

int CdStreamRead(int cid, void *pBuffer, unsigned int posn, unsigned int size)
{
    lastPosnRead = posn + size;
    unsigned image = posn >> CDSTREAM_IMAGE_SHIFT;
    pthread_mutex_lock(&lock);
    Channel &channel = channels[cid];
    if (channel.size || channel.loading) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    // ours (#5713): an image that isn't a slot (CdStreamOpen's -1 kept as a handle) has no file, so the read fails
    channel.file = image < MAX_CDIMAGES ? imageFiles[image] : -1;
    channel.error = 0;
    channel.posn = posn & CDSTREAM_SECTOR_MASK;
    channel.size = size;
    channel.buffer = pBuffer;
    if (portRateTrace) {
        portRateCdReads++;
        portRateCdBytes += (unsigned long long)size * CDSTREAM_SECTOR_SIZE;
    }
    queue[queueLast] = cid;
    queueLast = (queueLast + 1) % (numChannels + 1);
    pthread_cond_signal(&queued);
    pthread_mutex_unlock(&lock);
    return 1;
}

int CdStreamGetStatus(int cid)
{
    int status = 0;
    pthread_mutex_lock(&lock);
    Channel &channel = channels[cid];
    if (channel.loading)
        status = CDSTREAM_STATUS_READING;
    else if (channel.size)
        status = CDSTREAM_STATUS_QUEUED;
    else if (channel.error) {
        status = channel.error;
        channel.error = 0;
    }
    pthread_mutex_unlock(&lock);
    return status;
}

int CdStreamGetLastPosn() { return lastPosnRead; }

int CdStreamSync(int cid)
{
    unsigned long long start = portRateTrace ? PortNanoseconds() : 0;
    pthread_mutex_lock(&lock);
    Channel &channel = channels[cid];
    if (channel.size)
        PortWaitNote("the CD stream's read of a channel (CdStreamSync)", &channel);
#if defined(PLATFORM_VITA)
    /* wait in 5 s slices and log: a silent infinite wait at ~50%
       loading is indistinguishable from slow loading without this */
    int slices = 0;
    int waitedMs = 0;
    while (channel.size) {
        /* Poll: same condvar that never woke the reader cannot be
           trusted to wake the waiter either. */
        pthread_mutex_unlock(&lock);
        sceKernelDelayThread(1000);
        pthread_mutex_lock(&lock);
        if (++waitedMs >= 5000 && channel.size) {
            waitedMs = 0;
            VitaLog("cdstream: CdStreamSync ch=%d still waiting (%ds, size=%u sectors, loading=%d)",
                    cid, ++slices * 5, channel.size, (int)channel.loading);
        }
    }
#else
    while (channel.size)
        pthread_cond_wait(&done, &lock);
#endif
    PortWaitNote(NULL);
    channel.loading = false;
    int error = channel.error;
    pthread_mutex_unlock(&lock);
    if (portRateTrace)
        portRateCdWait += PortNanoseconds() - start;
    return error;
}

// The streaming loop's bounded wait (#5706, CdStream.h). The same lock and condition as CdStreamSync, so the read's end
// can't be missed; the reader never waits for the main thread, so this can't deadlock with it, and the time limit
// holds however slow the disk is (the read goes on, and a later CdStreamGetStatus or CdStreamSync takes it)
int CdStreamWait(int cid, unsigned int microseconds)
{
    unsigned long long start = portRateTrace ? PortNanoseconds() : 0;
    pthread_mutex_lock(&lock);
    Channel &channel = channels[cid];
    if (channel.size) {
        PortWaitNote("the CD stream's read of a channel (CdStreamWait)", &channel);
#if defined(__APPLE__)
        unsigned long long until = PortNanoseconds() + microseconds * 1000ull;
        while (channel.size) {
            unsigned long long now = PortNanoseconds();
            if (now >= until)
                break;
            struct timespec left;
            left.tv_sec = (time_t)((until - now) / 1000000000ull);
            left.tv_nsec = (long)((until - now) % 1000000000ull);
            pthread_cond_timedwait_relative_np(&done, &lock, &left);
        }
#else
        struct timespec until;
#if defined(PLATFORM_VITA)
        clock_gettime(CLOCK_REALTIME, &until); /* the cond counts on the wall clock there */
#else
        clock_gettime(CLOCK_MONOTONIC, &until);
#endif
        until.tv_sec += microseconds / 1000000;
        until.tv_nsec += (long)(microseconds % 1000000) * 1000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }
#if defined(PLATFORM_VITA)
        {
            unsigned int leftUs = microseconds;
            while (channel.size && leftUs) {
                pthread_mutex_unlock(&lock);
                sceKernelDelayThread(leftUs > 1000 ? 1000 : leftUs);
                pthread_mutex_lock(&lock);
                leftUs -= leftUs > 1000 ? 1000 : leftUs;
            }
        }
#else
        while (channel.size)
            if (pthread_cond_timedwait(&done, &lock, &until) == ETIMEDOUT)
                break;
#endif
#endif
        PortWaitNote(NULL);
    }
    int ended = channel.size == 0;
    pthread_mutex_unlock(&lock);
    if (portRateTrace)
        portRateCdWait += PortNanoseconds() - start;
    return ended;
}

void CdStreamRemoveImages()
{
    for (int i = 0; i < numChannels; i++)
        CdStreamSync(i);
    for (int i = 0; i < MAX_CDIMAGES; i++) {
        if (imageFiles[i] >= 0)
            close(imageFiles[i]);
        imageFiles[i] = -1;
        gCdImageNames[i][0] = '\0';
    }
}
