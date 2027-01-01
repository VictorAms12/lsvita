// A counting semaphore for the POSIX layer (win32.cpp's CreateSemaphore, the renderer glue's OS_Semaphore): POSIX's
// unnamed sem_t on Linux. macOS has no unnamed semaphores (sem_init fails with ENOSYS) and no sem_timedwait, so there
// (docs/macos-port.md#platform-layer) it's a count under a mutex and a condition, with the same behaviour.
// Vita: a count under a mutex, polled every 1 ms. The 2021 SDK/Vita3K condvar wakeup already proved unreliable
// here (it never woke the CdStream reader, NOTES.md 18; the win32 thread wait and the render-queue sleep were
// moved to polling for the same reason), and sem_wait/sem_timedwait sit on that same wakeup path. This semaphore
// is what the main thread waits on for the render queue's Flush/Finish every frame: a lost wake there freezes
// main and swap together while audio keeps playing (INTRO1A hang, log 2_7ytk: frame 1800 shown, then 23 s of
// audio fill only). Polling a count under a mutex has no wake to lose.
#pragma once

#include <errno.h>
#include <pthread.h>
#include <time.h>
#if !defined(__APPLE__) && !defined(PLATFORM_VITA)
#include <semaphore.h>
#endif

class PortSemaphore
{
public:
    explicit PortSemaphore(unsigned initial)
    {
#if defined(__APPLE__)
        pthread_mutex_init(&lock, NULL);
        pthread_cond_init(&posted, NULL);
        count = initial;
#elif defined(PLATFORM_VITA)
        pthread_mutex_init(&lock, NULL);
        count = initial;
#else
        sem_init(&semaphore, 0, initial);
#endif
    }

    ~PortSemaphore()
    {
#if defined(__APPLE__)
        pthread_cond_destroy(&posted);
        pthread_mutex_destroy(&lock);
#elif defined(PLATFORM_VITA)
        pthread_mutex_destroy(&lock);
#else
        sem_destroy(&semaphore);
#endif
    }

    void Post()
    {
#if defined(__APPLE__) || defined(PLATFORM_VITA)
        pthread_mutex_lock(&lock);
        count++;
#if defined(__APPLE__)
        pthread_cond_signal(&posted);
#endif
        pthread_mutex_unlock(&lock);
#else
        sem_post(&semaphore);
#endif
    }

    void Wait()
    {
#if defined(__APPLE__)
        pthread_mutex_lock(&lock);
        while (count == 0)
            pthread_cond_wait(&posted, &lock);
        count--;
        pthread_mutex_unlock(&lock);
#elif defined(PLATFORM_VITA)
        while (!TryTake()) {
            struct timespec wait = {0, 1000000L};
            nanosleep(&wait, NULL);
        }
#else
        while (sem_wait(&semaphore) == -1 && errno == EINTR) {
        }
#endif
    }

    // true if it was taken within the time
    bool WaitFor(unsigned milliseconds)
    {
#if defined(PLATFORM_VITA)
        /* Poll on the monotonic clock: no condvar/sem_timedwait wake to
           lose, and a wall-clock change can't stretch the wait. */
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (;;) {
            if (TryTake())
                return true;
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long long elapsedMs = (long long)(now.tv_sec - start.tv_sec) * 1000 +
                                  (now.tv_nsec - start.tv_nsec) / 1000000L;
            if (elapsedMs >= (long long)milliseconds)
                return false;
            struct timespec wait = {0, 1000000L};
            nanosleep(&wait, NULL);
        }
#else
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += milliseconds / 1000;
        until.tv_nsec += (long)(milliseconds % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }
#if defined(__APPLE__)
        bool taken = false;
        pthread_mutex_lock(&lock);
        while (count == 0)
            if (pthread_cond_timedwait(&posted, &lock, &until) == ETIMEDOUT)
                break;
        if (count > 0) {
            count--;
            taken = true;
        }
        pthread_mutex_unlock(&lock);
        return taken;
#else
        return sem_timedwait(&semaphore, &until) == 0;
#endif
#endif
    }

    int Value()
    {
#if defined(__APPLE__) || defined(PLATFORM_VITA)
        pthread_mutex_lock(&lock);
        int value = (int)count;
        pthread_mutex_unlock(&lock);
        return value;
#else
        int value = 0;
        sem_getvalue(&semaphore, &value);
        return value;
#endif
    }

private:
#if defined(PLATFORM_VITA)
    bool TryTake()
    {
        pthread_mutex_lock(&lock);
        bool taken = count > 0;
        if (taken)
            count--;
        pthread_mutex_unlock(&lock);
        return taken;
    }
#endif
#if defined(__APPLE__)
    pthread_mutex_t lock;
    pthread_cond_t posted;
    unsigned count;
#elif defined(PLATFORM_VITA)
    pthread_mutex_t lock;
    unsigned count;
#else
    sem_t semaphore;
#endif
};
