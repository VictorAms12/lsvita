/* The POSIX the Vita's newlib declares but does not implement, on the Sce
   kernel calls (build-vita-probe/REPORT.md item 3): the monotonic and real
   clocks, sleeping, the virtual working directory, fsync, fnmatch, pread
   and thread names. Everything else the shared Linux units call (open,
   read, stat, opendir, access, mkdir, rename, fopencookie, pthread_*) the
   SDK's libc/libpthread already have.
   Also the log: stdout/stderr to ux0:data/gtasa-pc/log.txt. */
#include "vita_posix.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <psp2/display.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>
#include <psp2/power.h>
#if defined(GTASA_VITA_BENCHMARK)
#include <psp2/ctrl.h> /* benchmark abort gesture: Select+Start */
#endif

/* the compat header's renames: this file implements the real names */
#undef fopen
#undef chdir
#undef mkdir
#undef getcwd

/* ---- the virtual working directory ---- */

namespace {
char virtualCwd[256] = VITA_DATA_DIR;
pthread_mutex_t cwdLock = PTHREAD_MUTEX_INITIALIZER;
char cwdSnapshot[256];
}  // namespace

extern "C" const char *VitaVirtualCwd()
{
    pthread_mutex_lock(&cwdLock);
    snprintf(cwdSnapshot, sizeof(cwdSnapshot), "%s", virtualCwd);
    pthread_mutex_unlock(&cwdLock);
    return cwdSnapshot;
}

extern "C" void VitaSetVirtualCwd(const char *path)
{
    pthread_mutex_lock(&cwdLock);
    snprintf(virtualCwd, sizeof(virtualCwd), "%s", path);
    /* no trailing slash (but keep "ux0:" itself whole) */
    size_t length = strlen(virtualCwd);
    while (length > 1 && virtualCwd[length - 1] == '/' && virtualCwd[length - 2] != ':')
        virtualCwd[--length] = '\0';
    pthread_mutex_unlock(&cwdLock);
}

extern "C" char *getcwd(char *buffer, size_t size)
{
    const char *cwd = VitaVirtualCwd();
    if (!buffer) {
        /* glibc's form (paths.cpp's CurrentDirectory): a malloc'd copy */
        size = strlen(cwd) + 1;
        buffer = (char *)malloc(size);
        if (!buffer)
            return NULL;
    }
    if (strlen(cwd) + 1 > size) {
        errno = ERANGE;
        return NULL;
    }
    memcpy(buffer, cwd, strlen(cwd) + 1);
    return buffer;
}

extern "C" int chdir(const char *path)
{
    if (!path || !*path) {
        errno = ENOENT;
        return -1;
    }
    /* win32.cpp's gtasa_chdir resolves the game's path first (case matched,
       absolute under the virtual cwd), so what arrives here is a real
       ux0: path; a relative one is taken from the virtual cwd */
    char full[512];
    if (strchr(path, ':') && path[1] != '\\')
        snprintf(full, sizeof(full), "%s", path);
    else if (path[0] == '/')
        snprintf(full, sizeof(full), "ux0:%s", path);
    else
        snprintf(full, sizeof(full), "%s/%s", VitaVirtualCwd(), path);
    struct stat info;
    if (stat(full, &info) != 0 || !S_ISDIR(info.st_mode)) {
        errno = ENOENT;
        return -1;
    }
    VitaSetVirtualCwd(full);
    return 0;
}

/* ---- clocks and sleeping ---- */

extern "C" int clock_gettime(clockid_t clockId, struct timespec *tp)
{
    if (!tp) {
        errno = EINVAL;
        return -1;
    }
    if (clockId == CLOCK_MONOTONIC) {
        /* microseconds since the process started */
        unsigned long long us = sceKernelGetProcessTimeWide();
        tp->tv_sec = (time_t)(us / 1000000ull);
        tp->tv_nsec = (long)(us % 1000000ull) * 1000L;
        return 0;
    }
    /* CLOCK_REALTIME and anything else: the wall clock. SceRtc ticks are
       microseconds since 0001-01-01; the Unix epoch is 62135596800 s after
       that. This is the clock pthread_cond_timedwait/sem_timedwait count
       on in the SDK's libpthread, so the port's timed waits (win32.cpp,
       port_semaphore.h, cdstream) line up with it. */
    SceRtcTick tick;
    if (sceRtcGetCurrentTick(&tick) < 0) {
        tp->tv_sec = time(NULL);
        tp->tv_nsec = 0;
        return 0;
    }
    unsigned long long us = tick.tick;
    tp->tv_sec = (time_t)(us / 1000000ull - 62135596800ull);
    tp->tv_nsec = (long)(us % 1000000ull) * 1000L;
    return 0;
}

extern "C" int nanosleep(const struct timespec *request, struct timespec *remaining)
{
    if (!request) {
        errno = EINVAL;
        return -1;
    }
    unsigned long long us = (unsigned long long)request->tv_sec * 1000000ull +
                            (unsigned long long)(request->tv_nsec / 1000);
    while (us > 0) {
        unsigned chunk = us > 1000000ull ? 1000000u : (unsigned)us;
        sceKernelDelayThread(chunk);
        us -= chunk;
    }
    if (remaining) {
        remaining->tv_sec = 0;
        remaining->tv_nsec = 0;
    }
    return 0;
}

extern "C" int fsync(int fd)
{
    /* No-op (2026-12-20). This used to sceIoSync("ux0:", 0) -- a sync of
       the whole device -- because newlib's fd isn't a SceUID the port can
       hand sceIoSyncByFd. It was NOT rare: every sa.ini save fsync'd, and
       sa.ini saved on every menu press (MenuStyle toggling), so each press
       stalled the main thread on a device-wide sync in Vita3K. The writes
       themselves already go through sceIoWrite and fclose before the
       rename; durability against a power cut mid-save is traded for not
       stalling the frontend, and Load() recovers a whole sa.ini.new if a
       save is interrupted. The log keeps its own per-line sceIoSyncByFd. */
    (void)fd;
    return 0;
}

extern "C" ssize_t pread(int fd, void *buffer, size_t count, off_t offset)
{
    /* lseek+read under a lock: the CD stream's reader thread is the only
       caller and it is one thread, but nothing here may move another
       thread's file position mid-read */
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    off_t saved = lseek(fd, 0, SEEK_CUR);
    ssize_t done = -1;
    if (lseek(fd, offset, SEEK_SET) >= 0)
        done = read(fd, buffer, count);
    if (saved >= 0)
        lseek(fd, saved, SEEK_SET);
    pthread_mutex_unlock(&lock);
    return done;
}

extern "C" int pthread_setname_np(pthread_t, const char *)
{
    return 0; /* no thread names for homebrew; rwmbr_os.cpp only labels */
}

/* The 2021 SDK's libpthread declares pthread_once but does not define it:
   the symbol links weak-undefined and every call becomes a nop. That
   silently broke libgcc's __emutls_get_address, whose __gthread_once
   never ran emutls_init, leaving its mutex and pthread_key zeroed; the
   first __thread access (gtasa_rand's seed, from Camera.cpp's global
   initializer via CHandShaker::Reset) then hung in Vita3K at init[30].
   One winner runs the routine, everyone else waits for done; no lock is
   held while it runs, so a nested pthread_once on another control is
   fine. */
extern "C" int pthread_once(pthread_once_t *once_control, void (*init_routine)(void))
{
    if (!once_control || !init_routine)
        return EINVAL;
    if (__sync_bool_compare_and_swap(&once_control->state, 0, 1)) {
        init_routine();
        __sync_synchronize();
        once_control->done = 1;
        __sync_synchronize();
        once_control->state = 2;
        return 0;
    }
    while (!once_control->done)
        sceKernelDelayThread(100);
    __sync_synchronize();
    return 0;
}

/* ---- fnmatch (win32.cpp's FindFirstFileA masks: "*.dat", "*.*") ---- */

namespace {
bool MatchHere(const char *pattern, const char *text, bool fold)
{
    while (*pattern) {
        if (*pattern == '*') {
            while (*pattern == '*')
                pattern++;
            if (!*pattern)
                return true;
            for (const char *rest = text;; rest++) {
                if (MatchHere(pattern, rest, fold))
                    return true;
                if (!*rest)
                    return false;
            }
        }
        if (!*text)
            return false;
        if (*pattern == '?') {
            pattern++;
            text++;
            continue;
        }
        if (*pattern == '[') {
            const char *close = strchr(pattern, ']');
            if (close && close > pattern + 1) {
                bool negate = pattern[1] == '!' || pattern[1] == '^';
                bool found = false;
                char c = fold ? (char)tolower((unsigned char)*text) : *text;
                for (const char *p = pattern + 1 + (negate ? 1 : 0); p < close; p++) {
                    char lo = fold ? (char)tolower((unsigned char)*p) : *p;
                    if (p + 2 < close && p[1] == '-') {
                        char hi = fold ? (char)tolower((unsigned char)p[2]) : p[2];
                        if (c >= lo && c <= hi)
                            found = true;
                        p += 2;
                    } else if (c == lo) {
                        found = true;
                    }
                }
                if (found == negate)
                    return false;
                pattern = close + 1;
                text++;
                continue;
            }
        }
        char a = *pattern, b = *text;
        if (fold) {
            a = (char)tolower((unsigned char)a);
            b = (char)tolower((unsigned char)b);
        }
        if (a != b)
            return false;
        pattern++;
        text++;
    }
    return *text == '\0';
}
}  // namespace

extern "C" int fnmatch(const char *pattern, const char *text, int flags)
{
    if (!pattern || !text)
        return FNM_NOMATCH;
    return MatchHere(pattern, text, (flags & FNM_CASEFOLD) != 0) ? 0 : FNM_NOMATCH;
}

/* ---- the log ----
   Vita3K test 2026-12-20: log.txt existed but was EMPTY, no fallback,
   black screen. The file being created proves the constructor ran and
   sceIoOpen worked; death/hang was after the open, before any byte
   landed (candidates: the second fopen() of the same path for the
   stdout redirect, the pthread mutex, or an unchecked sceIoWrite
   failing silently in the emulator). Heap is NOT the suspect: crt0
   allocates it before constructors, and the process was alive.
   New design, deliberately primitive: every line is open-append-write-
   sync-CLOSE, to the primary path AND the fallback, with the write
   result checked. No stdio, no mutex, no long-lived descriptor. The
   first line is written immediately after the folders, before
   anything else. Milestones only, so the cost is irrelevant. */

namespace {
bool logReady;
unsigned long long logStartUs;
char logPathUsed[128] = VITA_LOG_PATH;

/* Section 66: asynchronous log. Until VitaLogAsyncStart() (called
   from main, after its first line) every line is written exactly
   as before -- open-append-write-sync-close to BOTH files,
   serialised by logLock -- so all pre-main boot evidence is on
   storage before the next constructor runs. After that, VitaLog
   formats the stamped line on the caller's stack and enqueues it
   in a bounded MPSC RAM ring (128 slots x 1408 B, ~180 KB BSS);
   one writer thread polls every 5 ms (flush well under the 100 ms
   bound), writes each batch to both files (one open/write/sync/
   close per file per batch) and acks. A full ring drops the line
   and counts it -- producers never block on storage. VitaStage
   lines are critical: enqueue, then wait for the writer ack with
   a 500 ms timeout; on timeout the line is also written
   synchronously (bounded lock wait, a duplicate is possible and
   preferable to losing the stage that was about to crash) and
   ackTimeouts counts it. If the writer thread cannot be created,
   async stays off and the synchronous path is the fallback.
   Counters ride in every beat: enqueued/written/dropped/
   truncated/flushes/syncUs deltas, highWater absolute. */
#define LOG_SLOTS 128
#define LOG_SLOT_TEXT 1408
struct LogSlot {
    volatile unsigned int seq; /* claim index when free, claim+1 when ready */
    unsigned int length;
    char text[LOG_SLOT_TEXT];
};
LogSlot logRing[LOG_SLOTS];
volatile unsigned int logTail;      /* next claim index (producers CAS) */
volatile unsigned int logHead;      /* next index the writer frees */
volatile unsigned int logAcked;     /* lines written+synced (critical ack) */
volatile int logAsyncOn;
volatile int logAsyncFailed;
volatile unsigned int logEnqueued, logWritten, logDropped, logTruncated;
volatile unsigned int logFlushes, logSyncUs, logHighWater, logAckTimeouts;
volatile int logLock;

bool LogLockTry(int tries)
{
    for (int i = 0; i < tries; i++) {
        if (__sync_bool_compare_and_swap(&logLock, 0, 1))
            return true;
        sceKernelDelayThread(100);
    }
    return false;
}
void LogUnlock()
{
    __sync_synchronize();
    logLock = 0;
}

bool AppendLineAt(const char *path, const char *text, int length)
{
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd < 0)
        return false;
    int written = sceIoWrite(fd, text, length);
    sceIoSyncByFd(fd);
    sceIoClose(fd);
    return written == length;
}

void WriteRawBoth(const char *text, int length)
{
    /* primary first; fallback always gets the same content too, so a
       primary that exists-but-stays-empty can never hide the boot */
    AppendLineAt(VITA_LOG_PATH, text, length);
    AppendLineAt("ux0:data/gtasa-pc-log.txt", text, length);
}

/* synchronous write under logLock; bounded tries so a stuck writer
   cannot hang a producer forever (pre-main: 20000 x 100 us as before) */
void WriteSyncLocked(const char *text, int length, int tries)
{
    bool locked = LogLockTry(tries);
    WriteRawBoth(text, length);
    if (locked)
        LogUnlock();
}

/* claim one ring slot; returns the claim index or -1 when full */
int LogEnqueue(const char *text, int length)
{
    for (;;) {
        unsigned int tail = __atomic_load_n(&logTail, __ATOMIC_RELAXED);
        unsigned int head = __atomic_load_n(&logHead, __ATOMIC_ACQUIRE);
        if (tail - head >= LOG_SLOTS) {
            __sync_fetch_and_add(&logDropped, 1);
            return -1;
        }
        if (!__atomic_compare_exchange_n(&logTail, &tail, tail + 1, false,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            continue; /* lost the claim race, retry */
        unsigned int occupancy = tail + 1 - head;
        unsigned int seen = __atomic_load_n(&logHighWater, __ATOMIC_RELAXED);
        while (occupancy > seen &&
               !__atomic_compare_exchange_n(&logHighWater, &seen, occupancy, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
        LogSlot &slot = logRing[tail % LOG_SLOTS];
        /* occupancy check + writer freeing seq before head means the
           slot is already free (seq == tail); no wait needed */
        slot.length = (unsigned int)length;
        memcpy(slot.text, text, length);
        __atomic_store_n(&slot.seq, tail + 1, __ATOMIC_RELEASE);
        __sync_fetch_and_add(&logEnqueued, 1);
        return (int)tail;
    }
}

/* writer: one batch to one file, sync timed into logSyncUs */
bool AppendBatchAt(const char *path, unsigned int head, unsigned int count)
{
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd < 0)
        return false;
    bool ok = true;
    for (unsigned int i = 0; i < count; i++) {
        LogSlot &slot = logRing[(head + i) % LOG_SLOTS];
        if (sceIoWrite(fd, slot.text, slot.length) != (int)slot.length)
            ok = false;
    }
    unsigned long long syncStart = sceKernelGetProcessTimeWide();
    sceIoSyncByFd(fd);
    __sync_fetch_and_add(&logSyncUs,
                         (unsigned int)(sceKernelGetProcessTimeWide() - syncStart));
    sceIoClose(fd);
    return ok;
}

void *LogWriterMain(void *)
{
    for (;;) {
        unsigned int head = __atomic_load_n(&logHead, __ATOMIC_RELAXED);
        unsigned int count = 0;
        while (count < LOG_SLOTS &&
               __atomic_load_n(&logRing[(head + count) % LOG_SLOTS].seq,
                               __ATOMIC_ACQUIRE) == head + count + 1)
            count++;
        if (!count) {
            sceKernelDelayThread(5000); /* 5 ms poll: flush <= 100 ms with margin */
            continue;
        }
        /* logLock serialises against the synchronous fallback /
           critical-timeout duplicate write; the writer waits as
           long as it takes (that path is bounded) */
        while (!LogLockTry(1000)) {
        }
        bool primary = AppendBatchAt(VITA_LOG_PATH, head, count);
        bool fallback = AppendBatchAt("ux0:data/gtasa-pc-log.txt", head, count);
        LogUnlock();
        if (primary || fallback)
            __sync_fetch_and_add(&logWritten, count);
        else
            __sync_fetch_and_add(&logDropped, count);
        __sync_fetch_and_add(&logFlushes, 1);
        __atomic_store_n(&logAcked, head + count, __ATOMIC_RELEASE);
        for (unsigned int i = 0; i < count; i++)
            __atomic_store_n(&logRing[(head + i) % LOG_SLOTS].seq,
                             head + i + LOG_SLOTS, __ATOMIC_RELEASE);
        __atomic_store_n(&logHead, head + count, __ATOMIC_RELEASE);
    }
    return NULL;
}
}  // namespace

extern "C" void VitaLogAsyncStart()
{
    if (logAsyncOn || logAsyncFailed)
        return;
    if (!logReady)
        VitaLogInit();
    for (int i = 0; i < LOG_SLOTS; i++)
        logRing[i].seq = (unsigned int)i;
    __atomic_store_n(&logAsyncOn, 1, __ATOMIC_RELEASE);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 256 * 1024); /* section 64 stack lesson */
    pthread_t writer;
    int rc = pthread_create(&writer, &attributes, LogWriterMain, NULL);
    pthread_attr_destroy(&attributes);
    if (rc != 0) {
        __atomic_store_n(&logAsyncOn, 0, __ATOMIC_RELEASE);
        logAsyncFailed = 1;
        VitaLog("logasync: writer thread FAILED to start rc=%d, fallback sincrono "
                "(open/write/sync/close por linha, dois arquivos)", rc);
        return;
    }
    pthread_detach(writer);
    VitaLog("logasync: writer started, anel MPSC %d slots x %dB, poll 5ms (flush<=100ms), "
            "dois arquivos mantidos, VitaStage critico com ack timeout 500ms",
            LOG_SLOTS, LOG_SLOT_TEXT);
}

extern "C" const char *VitaLogPathUsed()
{
    return logPathUsed;
}

extern "C" void VitaLogInit()
{
    if (logReady)
        return;
    logReady = true;
    logStartUs = sceKernelGetProcessTimeWide();
    int mkData = sceIoMkdir("ux0:data", 0777);
    int mkGame = sceIoMkdir(VITA_DATA_DIR, 0777);
    /* truncate both logs once, then FIRST LINE IMMEDIATELY, before
       user/cache folders or anything that could hang */
    SceUID t1 = sceIoOpen(VITA_LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (t1 >= 0) sceIoClose(t1);
    SceUID t2 = sceIoOpen("ux0:data/gtasa-pc-log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (t2 >= 0) sceIoClose(t2);
    static const char first[] = "[     0 ms] boot: FIRST LINE - constructor alive, log writable\n";
    WriteRawBoth(first, (int)sizeof(first) - 1);
    int mkUser = sceIoMkdir(VITA_USER_DIR, 0777);
    int mkCache = sceIoMkdir(VITA_CACHE_DIR, 0777);
    VitaLog("boot: log started at %s and ux0:data/gtasa-pc-log.txt, data %s "
            "(mkdir ux0:data=%d data=%d user=%d cache=%d; negative = existed/failed)",
            VITA_LOG_PATH, VITA_DATA_DIR, mkData, mkGame, mkUser, mkCache);
    /* Section 61 measurement build: summary at the top of the log.
       Clocks are read, never set: whatever PSVshell/the system chose
       is what gets measured. The per-frame split rides in every
       "beat:" line as perf logic/stream/draw/wait ms/frame. */
#if defined(GTASA_VITA_SCEGXM)
    VitaLog("summary: build 81 scegxm-diag sem intro (DIAGNOSTICO tela preta sobre a fix2, nao e build jogavel: clear do display forcado magenta, quad verde no centro + quad branco canto superior esquerdo desenhados por ultimo no present, faixas CPU amarela em cima e ciano embaixo pintadas no callback de display direto na surface; marcadores scegxm-diag clear/present/callback no log; sobre fix2: arena CPU e constant streams em memoria uncached via GpuAlloc, heap cacheado sem flush fazia GPU ler zeros; streams de vertice densos compactados igual vitaGL, buracos esparsos nunca ligados; sobre fix1: fragment output UCHAR4 sempre, DECLARED nao ligava registrador de saida e a tela vinha preta com draws contados; display scenesPerFrame=1 igual vitaGL; rc do SetFrameBuf logado nas primeiras chamadas; branch sceGxm parcial sobre a 81: backend rq/gxm + gxm_shader GLSL->Cg->GXP via vitaShaRK no lugar de rq/es2+vitaGL, bolha separada GTASAGXM1 \"LSVita sceGxm\" lado a lado com a GTASAVITA, dados/saves na mesma ux0:data/gtasa-pc, screenshot/readback sem suporte nesta build com falha declarada no log; gameplay da 81 inalterado fora o renderer) | "
            "clock arm=%dMHz bus=%dMHz gpu=%dMHz gpuXbar=%dMHz | "
            "perf nos beats em ms/quadro: logic=CGame::Process sem streaming, stream=CStreaming::Update, "
            "draw=render do Idle sem a espera da fila, wait=espera fila+limitador (rq/limit separados)",
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
#elif defined(GTASA_VITA_BENCHMARK)
    VitaLog("summary: build 96 benchmark-restaurado sem intro (item Benchmark de volta em Opcoes > Debug: a 95 saiu da pasta build/vita com GTASA_VITA_BENCHMARK=OFF e o item sumiu do menu, foto do Victor 2027-01-01; a 96 compila em build/vita-bench com benchmark ligado, 15 cenas mesma rota, mantendo medidor/logs/reset/marcador da 95 e a otimizacao da carroceria, sem mudar gameplay nem visual fora disso; rollback 95 stats-vehsplit guardada e 88 rqdirectarena ultima com ganho provado; sobre a build 95 stats-overlay+vehsplit sem intro (otimizacao: carroceria opaca de veiculo alpha 255 sem fade fora do passe transparente -- meshes opacos do atomic alpha desenham na fase opaca, so vidro/meshes com alfa ficam na lista ordenada na ordem atual, contadores vehSplitAtomic/vehSplitOpaqueMesh/vehSplitAlphaMesh no bench:perf e perf4, bucket veiculo/vidro e transp total para provar; fusao de paineis da 94 DESLIGADA, economizou so 8,7 desenhos/quadro e custou 5,2ms/quadro em Las Venturas, base volta a 88 ultima com ganho provado; estimativa Las Venturas +0,3 a +0,9 FPS sobre 18,2 da 88 e cidade +0,3 a +0,8 sobre 24,5, sem promessa; medidor de estatisticas ligavel em Opcoes > Debug, desligado por padrao, sem mudar gameplay/menu fora do Debug/benchmark: FPS, frametime atual/medio/pior recente, desenho total/transparente, logica, streaming, espera, draws/quadro, heap usado/livre, CDRAM/user livres, CPU da thread principal real via runClocks, thread grafica estimada pelo sono da fila, GPU sem API publica de percentual (rotulado indisponivel, espera da fila como proxy), clocks e bateria reais; texto em cache atualizado 2x/s, sem alocacao por quadro; rollback 94 paneltristrip guardada e 88 rqdirectarena ultima com ganho provado; sobre a 94 paneltristrip sem intro (log da 93 provou onde o chassis cai: geometria triangle strip meshFlags 0x1, 87,2 meshes/quadro rejeitados so por formato em Las Venturas noite e 57,1 no centro de LS, frame 151,3/85,5 todo por ancestral movel que e exclusao correta de porta/roda/capo, fusao zerada como esperado na medicao; mudanca unica sobre a 93: fusao aceita tristrip indexado e expande a tira para lista de triangulos ao montar o grupo fundido, alternando orientacao e descartando triangulos degenerados e restarts, sem relaxar nenhum criterio de peca -- frame movel, bits laterais, callback, envmap2, alpha e transparente seguem como estao, menu e benchmark intocados; contadores panel* mantidos para provar se panelSaved sai do zero, teto de 87 meshes/quadro em LV antes dos cortes de alpha/envmap2 por mesh, ganho nao prometido antes do log; rollback 93 panelreasons guardada e 88 rqdirectarena ultima com ganho provado; sobre a 93 panelreasons sem intro (MEDICAO apenas, sem mudar desenho, ordem, visual, menu nem benchmark: log da 92 fechou benchmark 15/15 mas a fusao nao ativou pela terceira vez, panelSaved e panelRefs zerados, Las Venturas noite 17,8 FPS contra 18,2 da 88 e 17,6 da 91 com 1447 draws contra 1391 da 88, ou seja ruido de rota/trafego e nenhum ganho da fusao; o aceite do callback alpha da 92 derrubou panelRejCb de 286,2 para 83,4 meshes/quadro em LV noite, mas quem barra agora e panelRejFrame 155,6 e panelRejGeom 90,2, seguidos de bits laterais 39,7; mudanca unica sobre a 92: dividir esses dois bloqueios em submotivos com a mesma elegibilidade e ordem de atribuicao -- frame em ancestral movel, _vlo/_dam, hierarchyId fora da whitelist e sem nome chassis; geometria em flag nativa, morph targets, mesh sem indice/triangulo, limites de tamanho e outros arrays faltando -- com contadores panelRejFrameMovable/VloDam/IdOut/NoChassis e panelRejGeomNative/Morph/MeshIdx/Size/Other no bench:perf e perf4 somando nos pais panelRejFrame/panelRejGeom, mais linhas panel-sample dos primeiros 8 veiculos com rejeicao de frame/geometria trazendo nome e id do frame, nearestId, flags da geometria/mesh, meshes, vertices e morph targets; ganho esperado nenhum em FPS, e so medicao para provar onde o chassis cai antes de relaxar qualquer criterio, porque relaxar frame sem prova pode fundir porta, roda ou capo junto; rollback 92 panelalpha guardada e 88 rqdirectarena ultima com ganho provado; sobre a 92 panelalpha sem intro (fusao de paineis opacos aceita atomic com callback alpha: log da 91 fechou benchmark 15/15 mas panelVeh/panelMesh/panelElig/panelGroups/panelSaved zerados de novo e panelRefs=0, bloqueio dominante panelRejCb 286,2 meshes/quadro em Las Venturas noite contra 35,8 bits-laterais e 15,3 frame, ou seja o chassis cai no RenderVehicleHiDetailAlphaCB porque tem vidro/alpha no mesmo atomic e o criterio so aceitava o callback comum, rejeitando o corpo inteiro antes de envmap2; mudanca unica sobre a 91: varredura aceita tambem o callback alpha, funde so os meshes opacos dele com os mesmos criterios restantes, grupos desenhados na fase opaca a partir desse callback depois do culling e antes de entrar na lista alpha ordenada, vidro/transparente segue na lista ordenada na ordem atual e os meshes opacos fundidos sao pulados no desenho do atomic; atomic elegivel culled pelo callback mantem os paineis culled sem fallback ressuscitar; contadores panel* e panelRej* mantidos para provar se panelSaved sai do zero e nomear o proximo bloqueio, em especial envmap2 que segue excluido; ganho esperado honesto pela simulacao da 89: Las Venturas +0,3 a +1,0 FPS sobre 18,2 da 88 e cidade +0,2 a +0,7, sem promessa antes do log; rollback 91 panelchassis guardada e 88 rqdirectarena ultima com ganho provado; sobre a 91 panelchassis sem intro (correcao da fusao que nunca ativou na 90: log da 90 fechou benchmark 15/15 mas panelVeh/panelMesh/panelElig/panelGroups/panelSaved zerados em todas as cenas e perf4 panel zerado, ou seja diferencas de FPS 90 vs 88/89 foram ruido de rota/trafego e nenhum ganho veio da fusao; causa provada no codigo: o atomic do chassis fica num frame filho sem hierarchyId proprio, so componentes danificaveis sao colapsados no frame dummy no PreprocessHierarchy, entao a whitelist de frameId da 90 rejeitava o corpo inteiro do carro, e para-choques/escape que ela admitia carregam bits FRONT/REAR que o criterio de bits rejeitava em seguida, restando no maximo as asas; mudanca unica: elegibilidade de frame passa a olhar o frame ancestral mais proximo com hierarchyId (chassis/para-choque/asa/escape, sem ancestral movel roda/porta/capo/porta-malas/vidro, sem _vlo/_dam), resto dos criterios da 90 intacto, transparente na ordem atual, sem pop-in nem corte visual; contadores novos de motivo de rejeicao no bench:perf e perf4: panelScan/panelRefs e panelRejType/Alpha/Dist/Refs/Invalid/Saving/Build por veiculo e panelRejCb/Damaged/Frame/BitsSide/BitsOther/Geom/Envmap2/Prelit/MeshAlpha/MeshBad em meshes, para o proximo log nomear o que ainda bloquear, em especial envmap2 da pintura que segue excluido nesta build; ganho esperado honesto: fusao deve ativar pela primeira vez nos meshes nao-envmap2 do chassis, economia real e panelSaved medido, sem promessa de FPS antes do log; rollback 90 panelfusion guardada e 88 rqdirectarena ultima com ganho provado; sobre a 90 panelfusion sem intro (fusao real dos paineis opacos de veiculo intacto aprovada apos a medicao da 89: meshes opacos estaticos fundidos uma vez por clump em array GPU por grupo material+formato, vertices no espaco da raiz do clump, desenhados no primeiro atomic elegivel do CustomPipeRenderCB e os meshes elegiveis pulados; transparente/vidro na ordem atual, sem pop-in; elegivel mais conservador que a simulacao: so carro, alpha do clump 255, distancia hi-detail, callback hi-detail nunca lista alpha, sem alpha/upgrade/porta/topo/flat/lado/danificado, frame chassis/para-choque/asa/escape sem ancestral movel, sem _vlo/_dam, trilist indexado, material opaco, sem envmap2, prelit opaco; chave do grupo e o estado inteiro do desenho, cache validado por assinatura a cada SetupRender e reconstruido se divergir; se nenhum atomic elegivel chegar ao callback, desenha no ResetAfterRender e conta panelFallback, painel nao some; contadores panelVeh/panelMesh/panelElig/panelGroups/panelSaved agora reais no bench:perf, panelFallback/panelCacheBuild no perf4; ganho nao prometido antes do log, rollback 89; sobre a 89 panelgroupsim sem intro (MEDICAO apenas: simulava a fusao, panelSaved LV noite 80,6 desenhos/quadro, cidade 33-47, Grove 20,1; sobre a 88 rqdirectarena sem intro (payload de vertice de CPU copiado uma vez so: antes a thread principal copiava para a fila de renderizacao e a thread grafica copiava de novo da fila para a arena dela (~350KB/quadro em media no log da 87, mais nas cenas densas); agora a principal copia direto numa arena dela de 4 slots que so reusa depois de 4 fins de quadro sincronizados pelo Finish do swap, a fila carrega so o ponteiro num comando modo 6 na mesma posicao e a thread grafica liga o ponteiro sem recopiar; indice de CPU segue na fila como antes (o vitaGL ja copia indice no draw, nunca houve copia dupla dele); contador rqdirectarena direct/fallbacks/bytesKB no log, queueKB do bench:perf deve cair pelo payload de vertice e o cpuvertex setsLastFrame deve despencar (so o modo imediato fica na arena grafica); ordem de desenho, gama da 85, vehmatcache da 86 e rqcpumerge da 87 intactos, sem corte visual nem pop-in; sobre a 87 rqcpumerge sem intro (submissao por mesh: o caminho de array de CPU enfileirava ate 5 comandos por mesh -- select-NULL de vertice, payload de vertice, select-NULL de indice, payload de indice, descricao -- para os ~100 desenhos de CPU/quadro dentro dos ~4,4 comandos de fila por desenho de LV noite no log da 86; agora vai num comando so modo 5 na mesma posicao da fila, payloads byte a byte, thread grafica executando os mesmos unbinds, copia arena e ponteiros de atributo na mesma ordem, contador rqcpumerge cmdsSaved no log e queueCmds do bench:perf deve cair com queueKB igual; gama da 85 e vehmatcache da 86 intactos, sem corte visual nem pop-in; sobre a 86 vehmatcache: F3 passe transparente:  cache de classificacao dos materiais de veiculo -- placa e editaveis (cor/luzes/remap/janela) classificados uma vez por clump validado por checksum de atomos/geometrias/materiais, depois so aplica as mutacoes na mesma ordem com as mesmas guardas, sem varrer todos os materiais nem strcasecmp carplate/carpback por veiculo/quadro; contador vehmatcache no log e vehMatHit/vehMatSkipped no perf4; ordem de transparencia e desenho intactos, sem corte visual nem pop-in; preparo fora da thread principal auditado e nao feito nesta build: a fila de render e single-producer da principal e o passe muta estado global/material/iluminacao; inclui a 85 gamma-ramp ainda nao medida, teste separa foto/slider do gama e benchmark; sobre a 85 gamma-ramp: brilho/cor dos carros: a rampa de gama do PC nunca chegava a tela no Vita -- o swap desktop aplica via blit e vitaGL/ES2 nao tem glBlitFramebuffer, jogo desenha direto no display; tons medios e reflexo envmap ficavam escuros e o slider de brilho so mexia no ambiente do timecycle. Agora o shader de cena aproxima a rampa com mix para sqrt(c), fator derivado da tabela da rampa seguindo o slider, ~0,26 no brilho padrao, 0 se identidade, sem passe extra nem readback; ColourFilter segue desligado sem cache/postfx.on e filtro PS2 segue removido; sobre a 84 hydra-touch bench-exit: Hydra: toque inferior direito alterna turbina hover/voo, L3 recolhe/baixa trem de pouso, log pads: hydra nozzle; benchmark fecha direto pelo processo apos o summary, sem teardown; sobre a 83 autosave-limbo-fix: limbo ao continuar autosave 2026-12-28: PlayerSafeToSave recusa transicao de interior/cutscene/fade/no ar/area divergente/coordenada de interior no mapa principal; recuperacao save-recovery no load alinha area do ped ou devolve o player a Grove Street se a posicao e o vazio, linha save-load com pos/pedArea/currArea em todo load, candidato pre-missao espera 15s apos load; sobre a 82 sem-filtro-ps2: filtro PS2 removido a pedido do Victor 2026-12-28, ele testou e achou ruim: opcao FILTRO PS2 fora de Display Graficos nos menus PC e PS2, quads baratos fora do PostEffects, VitaPs2Filter salvo no sa.ini ignorado, ColourFilter so no caminho original com cache/postfx.on; pasta mods e toque no menu mantidos; icones de botoes GInput confirmados por ele aparecendo nos controles; sobre autosave-veiculo-fix: autosave/candidato so a pe, recuperacao save-recovery recria player ped se save sem ped; sobre crash-area-guard: guarda GET_CHAR_AREA_VISIBLE handle invalido area=0 contador script-guard; sobre icones-botoes e pack mods/touch da 81: pasta mods overlay so leitura data/text com log mods:; toque no menu selecionar-depois-confirmar e arrastar rola listas PC e PS2; submissao: vertex+index+descricao num comando so no caminho GPU, contador rqmerge, mesma ordem/estado; benchmark cenas-v2: ls-downtown destino-longo 1400,-1434, a-pe-parado 3s, freeway destino elevado 2650,-400,30, reguas inalteradas; sobre pack-conforto2: contador FPS em Opcoes Debug desligado por padrao, MP3 na radio personalizada via libmpg123, screenshot pelo pause em screenshots/, mira assistida Padrao/Desligado/Suave/Forte, opacidade HUD/radar, pagina Desempenho com trafego leve 0,6 ligavel, reiniciar missao candidato v2 pre-missao com refresh frequente perto de marcador, pre-missao fora da lista de Load so [AUTOSAVE] amarelo, barreiras de cidade liberadas so no benchmark descartavel via ClearScriptRoadBlocks, bench-walk ls-downtown destino no nivel provado 1470,-1434,14 e sem reemissao tripla no inicio; sobre autosave-destaque-fix: autosave/snapshot separados no fim da lista com rotulo e cor e protegidos de sobrescrever/apagar, CONTINUAR no save valido mais novo sem snapshot, reiniciar missao usa candidato pre-missao fora de script/interior em vez de snapshot mid-missao que caia em limbo, pausa ao suspender arma m_field33 igual perda de foco, alpha opaco nao entra no caminho de materiais transparentes com contador alphaOpaqueBypass; sobre menu-debug/radio-fix2/conforto-fix-radio-mapa: benchmark em Opcoes Debug, triangulo volta, radio OGG/WAV loop e troca livre, mapa touch arrastar/pinca/waypoint, icone de bateria ao lado da porcentagem; sobre conforto-desempenho, leva de conforto: touch L2/R2 configuravel incl frontal superior, sensibilidade/deadzone, bateria/relogio no pause, CONTINUAR, tremida/motion blur, backup de save, pausa ao suspender na volta, autosave slot 100, REINICIAR MISSAO snapshot slot 101, tocar no mapa, radio personalizada OGG/WAV na pasta User Tracks, MP3 nao entra; desempenho: cache do comando de alpha test por desenho, alphatestcache no log, sem mudanca visual; sobre a trajetos-ia aprovada 15/15 no log_5_o8me; benchmark forte trajetos-ia (sobre a 81 LSVita audio-service-thread, benchmark menu-fix, benchmark forte e carro-grain; trajetos pela IA nativa do jogo: a pe FollowNodeRoute pelos nos de pedestre, dirigindo DriveToPoint/AutoPilot pelos nos de veiculo com cruise por cena, voo MISSION_PLANE_FLYTOCOORS; carro nasce parado no no de rua mais perto da ancora, recovery ultimo recurso no maximo 3 e cena sempre fecha pela janela; grao de chuva rapido do carro-grain mantido sem refill/reupload por quadro, UV deslocado;  pedido do Victor 2026-12-26: trajetos a pe/dirigindo/voando, mais localidades, mais tempo; 15 cenas: 8 paradas 10s warmup + 30s medida, andar e 5 trajetos dirigidos 8s + 55s, voo LS-SF 8s + 75s, total 12-15min; limitador destravado SO nas janelas medidas, bench:limiter no log, swap segue no vblank de 60Hz; recovery reemite a tarefa ou reposiciona parado no no; rota pelo item Benchmark do menu com confirmacao ou benchmark.txt na abertura, consumido p/ benchmark.done.txt, uma vez so; novo jogo descartavel, save/menu de pausa/sa.ini bloqueados, linhas bench: e bench:summary no log, fecha sozinho no fim; abort segurar Select+Start ~1s; sem ativar benchmark, gameplay com conforto ligavel e padroes preservados) | "
            "clock arm=%dMHz bus=%dMHz gpu=%dMHz gpuXbar=%dMHz | "
            "perf nos beats em ms/quadro: logic=CGame::Process sem streaming, stream=CStreaming::Update, "
            "draw=render do Idle sem a espera da fila, wait=espera fila+limitador (rq/limit separados)",
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
#elif defined(GTASA_VITA_CAP20)
    VitaLog("summary: build 63 cap20 variant sem intro (sobre a 63; gameplay travado em 20 FPS) | "
            "clock arm=%dMHz bus=%dMHz gpu=%dMHz gpuXbar=%dMHz | "
            "perf nos beats em ms/quadro: logic=CGame::Process sem streaming, stream=CStreaming::Update, "
            "draw=render do Idle sem a espera da fila, wait=espera fila+limitador (rq/limit separados)",
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
#elif defined(GTASA_VITA_CAP_UNLOCKER)
    VitaLog("summary: build 62 cap-unlocker variant sem intro (sobre a 62; afinidade main=CPU0 "
            "render-queue=CPU1 background=CPU2+CPU3 se CapUnlocker ativo, fallback CPU2) | "
            "clock arm=%dMHz bus=%dMHz gpu=%dMHz gpuXbar=%dMHz | "
            "perf nos beats em ms/quadro: logic=CGame::Process sem streaming, stream=CStreaming::Update, "
            "draw=render do Idle sem a espera da fila, wait=espera fila+limitador (rq/limit separados)",
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
    VitaPinCurrentThread(0, "main");
#else
    VitaLog("summary: build 81 audio-service-thread sem intro (sobre a 80 LSVita; distribuicao de trabalho entre nucleos: thread de audio dedicada CPU2+CPU3 se CapUnlocker, senao CPU2, roda o corpo do AEAudioHardware::Service (hwService ~2,4ms seco / ~11ms na chuva na principal) e executa comandos de canal enfileirados Play/Stop/SetPos/LoadBank/LoadSound/Pause/Resume em ordem, tick por quadro sinalizado pela principal; soundMgr virtual/priorizacao e track managers seguem na principal; GetChannelPlayTimes le snapshot publicado pela thread de audio; marcador de clima rain/wet/wtype no perf7; heap160/streaming80, sem mudanca visual) | "
            "clock arm=%dMHz bus=%dMHz gpu=%dMHz gpuXbar=%dMHz | "
            "perf nos beats em ms/quadro: logic=CGame::Process sem streaming, stream=CStreaming::Update, "
            "draw=render do Idle sem a espera da fila, wait=espera fila+limitador (rq/limit separados)",
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
#endif
}

/* Visual boot signal with NO vitaGL/shader: raw sceDisplay framebuffer.
   Magenta = constructor reached and painted. If the screen stays black
   with this build, the process dies before/at the constructor or the
   display path itself is broken in the emulator; if magenta shows and
   then black, death is later (vitaGL/data) and the log separates it. */
static SceUID bootPaintBlock = -1;
static void *bootPaintBase = NULL;
extern "C" void VitaBootPaintFree(void)
{
    if (bootPaintBlock >= 0) {
        sceKernelFreeMemBlock(bootPaintBlock);
        VitaLog("boot: paint framebuffer freed (section 65, ~2MB CDRAM back)");
    }
    bootPaintBlock = -1;
    bootPaintBase = NULL;
}
extern "C" void VitaBootPaint(unsigned int abgr)
{
    /* Section 53 (audit 2): this allocated a fresh ~2 MB CDRAM bootPaintBlock on
       every call and never freed it -- magenta, then cyan, then a fatal
       repaint leaked ~4 MB of CDRAM for the whole session, CDRAM the
       vitaGL pools then cannot use. Allocate once and repaint the same
       bootPaintBlock. It is deliberately not freed: the display may still be
       scanning it out until vitaGL takes over, and the fatal path may
       need to repaint it later. */
    /* file-scope so VitaBootPaintFree can release it (section 65) */
    if (!bootPaintBase) {
        bootPaintBlock = sceKernelAllocMemBlock("gtasa-boot-fb",
            SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 960 * 544 * 4, NULL);
        if (bootPaintBlock < 0) {
            VitaLog("boot: paint framebuffer alloc failed (%d)", bootPaintBlock);
            return;
        }
        sceKernelGetMemBlockBase(bootPaintBlock, &bootPaintBase);
        if (!bootPaintBase) {
            sceKernelFreeMemBlock(bootPaintBlock);
            bootPaintBlock = -1;
            VitaLog("boot: paint framebuffer has no base, block freed");
            return;
        }
    }
    unsigned int *px = (unsigned int *)bootPaintBase;
    for (int i = 0; i < 960 * 544; i++)
        px[i] = abgr;
    SceDisplayFrameBuf fb;
    memset(&fb, 0, sizeof(fb));
    fb.size = sizeof(fb);
    fb.base = bootPaintBase;
    fb.pitch = 960;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = 960;
    fb.height = 544;
    int rc = sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    VitaLog("boot: painted raw framebuffer color=%08x rc=%d", abgr, rc);
}

__attribute__((constructor(101))) static void VitaEarlyLogConstructor()
{
    VitaLogInit();
    VitaLog("boot: constructor ran, process is alive before main");
    VitaBootPaint(0xFFFF00FFu); /* magenta, ABGR */
}

/* Vita3K test 2026-12-20 (build anterior): magenta na tela e o log
   parou logo apos o construtor 101, sem chegar ao main. A fila
   .init_array tem 131 entradas: [0] register_fini, [1] o nosso
   construtor, [2] pthread_setup do SDK (malloc + event flag +
   pthread_key_create + mutexes + __sinit), [3] frame_dummy e
   [4..128] construtores globais do jogo/renderer -- auditados no ELF:
   todos triviais, so constroem o objeto e registram o destrutor com
   __aeabi_atexit; nenhum aloca, abre arquivo ou cria thread. [129]
   e [130] sao do libstdc++ (mutex+malloc, pthread_key_create).
   Ou seja: nao ha inicializador pesado para adiar; o suspeito e o
   pthread_setup em si ou o primeiro __aeabi_atexit, no Vita3K.
   Em vez de chutar, esta build envolve o __libc_init_array
   (-Wl,--wrap no CMake) e loga inicio/fim de CADA entrada com o log
   primitivo: a ultima linha "init[N] start" sem o "done" nomeia o
   culpado exato. Ao completar a fila pinta CIANO (sem vitaGL): ciano
   = inicializadores todos passaram, main e o proximo; magenta parado
   = travou dentro da fila, e o log diz em qual entrada. */
extern "C" {
extern void (*__preinit_array_start[])(void);
extern void (*__preinit_array_end[])(void);
extern void (*__init_array_start[])(void);
extern void (*__init_array_end[])(void);
void _init(void);
}

extern "C" void __wrap___libc_init_array(void)
{
    VitaLogInit();
    int preTotal = (int)(__preinit_array_end - __preinit_array_start);
    int total = (int)(__init_array_end - __init_array_start);
    VitaLog("boot: init_array wrap: %d preinit + %d init entries, logging each",
            preTotal, total);
    for (int i = 0; i < preTotal; i++) {
        VitaLog("boot: preinit[%d/%d] start %p", i, preTotal,
                (void *)__preinit_array_start[i]);
        __preinit_array_start[i]();
        VitaLog("boot: preinit[%d] done", i);
    }
    _init();
    for (int i = 0; i < total; i++) {
        VitaLog("boot: init[%d/%d] start %p", i, total,
                (void *)__init_array_start[i]);
        __init_array_start[i]();
        VitaLog("boot: init[%d] done", i);
    }
    VitaLog("boot: init_array complete (%d entries), main is next", total);
    VitaBootPaint(0xFFFFFF00u); /* ciano, ABGR: fila completa */
}

namespace {
/* critical = VitaStage: after enqueue, wait for the writer ack
   (500 ms timeout, then a synchronous duplicate attempt) so the
   stage line is on storage before the stage runs. Non-critical
   lines never wait. Pre-main / fallback: synchronous as before. */
volatile int gVitaLogsEnabled = 1;
void VitaLogCore(bool critical, const char *format, va_list args)
{
    if (!gVitaLogsEnabled)
        return;
    if (!logReady)
        VitaLogInit();
    char line[1280];
    int formatted = vsnprintf(line, sizeof(line), format, args);
    if (formatted >= (int)sizeof(line))
        __sync_fetch_and_add(&logTruncated, 1);
    unsigned long long ms = (sceKernelGetProcessTimeWide() - logStartUs) / 1000ull;
    char stamped[LOG_SLOT_TEXT];
    int length = snprintf(stamped, sizeof(stamped), "[%6llu ms] %s\n", ms, line);
    if (length > (int)sizeof(stamped) - 1) {
        length = (int)sizeof(stamped) - 1;
        __sync_fetch_and_add(&logTruncated, 1);
    }
    if (!__atomic_load_n(&logAsyncOn, __ATOMIC_ACQUIRE)) {
        WriteSyncLocked(stamped, length, 20000);
        return;
    }
    int claim = LogEnqueue(stamped, length);
    if (claim < 0) {
        /* ring full: a critical line still goes out synchronously */
        if (critical)
            WriteSyncLocked(stamped, length, 1000);
        return;
    }
    if (!critical)
        return;
    unsigned long long deadline = sceKernelGetProcessTimeWide() + 500000ull;
    while (__atomic_load_n(&logAcked, __ATOMIC_ACQUIRE) < (unsigned int)claim + 1) {
        if (sceKernelGetProcessTimeWide() >= deadline) {
            __sync_fetch_and_add(&logAckTimeouts, 1);
            /* writer stuck/slow: duplicate synchronously (bounded
               lock wait) rather than lose the critical stage */
            if (LogLockTry(1000)) {
                WriteRawBoth(stamped, length);
                LogUnlock();
            }
            return;
        }
        sceKernelDelayThread(1000);
    }
}
}  // namespace

extern "C" void VitaLog(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    VitaLogCore(false, format, args);
    va_end(args);
}

/* exported (was file-local): the benchmark variant's bench: lines go
   through the same critical/acked path as VitaStage */
extern "C" void VitaLogCritical(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    VitaLogCore(true, format, args);
    va_end(args);
}

extern "C" void VitaLogSetEnabled(int enabled)
{
    if ((enabled ? 1 : 0) == gVitaLogsEnabled)
        return;
    /* announce the change while logs are still on, then flip */
    if (!enabled && gVitaLogsEnabled)
        VitaLog("comfort: logs desligados pelo menu Debug (benchmark nao gera log assim)");
    gVitaLogsEnabled = enabled ? 1 : 0;
    if (enabled)
        VitaLog("comfort: logs ligados pelo menu Debug");
}

/* ---- crash/stutter instrumentation (2026-12-20) ----
   The cutscene crash is not deterministic (a second run got past it
   with glitches and stalls), so this is built to leave evidence
   either way: stage marks on entry/exit of script, cutscene, audio
   and streaming stages (the last line names the stage), a 2 s
   heartbeat with counter deltas and memory, and a watch on the
   first gameplay frames after a cutscene clears. Nothing here
   allocates or changes game state; the only cost in a frame is a
   clock read and atomic adds, plus one synced log line per mark /
   heartbeat. Memory: mallinfo for the newlib heap (arena/used/free;
   the game's pools and the 80 MB streaming budget live inside it)
   and sceKernelGetFreeMemorySize for the kernel pools vitaGL draws
   from (user/CDRAM/phycont free). Sampled extremes are kept, so a
   transient squeeze between heartbeats still shows in the next one
   if a mark landed inside it. */
namespace {
volatile int traceCounters[VT_COUNTER_COUNT];
volatile int traceGameplay;
char traceStage[128] = "boot";
volatile int traceStageLock;
volatile unsigned long long traceLastBeatUs;
int tracePrevCounters[VT_COUNTER_COUNT];
unsigned long long tracePrevBeatUs;
volatile int traceFrameMsLast, traceFrameMsMax, traceFrameStalls;
char traceWatchLabel[48];
volatile int traceWatchFrames; /* 0 = disarmed, else frames+1 */
int traceMinCdramFreeKb = -1, traceMinUserFreeKb = -1;
unsigned traceMaxHeapUsedKb;

void TraceLock()
{
    for (int tries = 0; tries < 20000; tries++) {
        if (__sync_bool_compare_and_swap(&traceStageLock, 0, 1))
            return;
        sceKernelDelayThread(50);
    }
}
void TraceUnlock()
{
    __sync_synchronize();
    traceStageLock = 0;
}

struct TraceMemory {
    unsigned heapArenaKb, heapUsedKb, heapFreeKb, heapTopKb;
    int userFreeKb, cdramFreeKb, phyFreeKb, memRc;
};

TraceMemory TraceSnapshotMemory()
{
    TraceMemory mem;
    struct mallinfo info = mallinfo();
    mem.heapArenaKb = (unsigned)(info.arena / 1024);
    mem.heapUsedKb = (unsigned)(info.uordblks / 1024);
    mem.heapFreeKb = (unsigned)(info.fordblks / 1024);
    mem.heapTopKb = (unsigned)(info.keepcost / 1024);
    SceKernelFreeMemorySizeInfo freeInfo;
    memset(&freeInfo, 0, sizeof(freeInfo));
    freeInfo.size = (int)sizeof(freeInfo);
    mem.memRc = sceKernelGetFreeMemorySize(&freeInfo);
    mem.userFreeKb = mem.memRc == 0 ? freeInfo.size_user / 1024 : -1;
    mem.cdramFreeKb = mem.memRc == 0 ? freeInfo.size_cdram / 1024 : -1;
    mem.phyFreeKb = mem.memRc == 0 ? freeInfo.size_phycont / 1024 : -1;
    if (mem.cdramFreeKb >= 0 && (traceMinCdramFreeKb < 0 || mem.cdramFreeKb < traceMinCdramFreeKb))
        traceMinCdramFreeKb = mem.cdramFreeKb;
    if (mem.userFreeKb >= 0 && (traceMinUserFreeKb < 0 || mem.userFreeKb < traceMinUserFreeKb))
        traceMinUserFreeKb = mem.userFreeKb;
    if (mem.heapUsedKb > traceMaxHeapUsedKb)
        traceMaxHeapUsedKb = mem.heapUsedKb;
    return mem;
}

/* "heapUsed=..MB heapFree=..MB arena=..MB cdramFree=..MB userFree=..MB
   phyFree=..MB streamReq=.. streamMem=..MB frames=.. draws=..
   shaders=c/l tex=n/dxt cd=n/nKB audioFill=n under=n" */
void TraceSummary(char *out, size_t size, const TraceMemory &mem)
{
    snprintf(out, size,
             "heapUsed=%uMB heapFree=%uMB arena=%uMB cdramFree=%dMB userFree=%dMB phyFree=%dMB "
             "streamReq=%d streamMem=%dMB frames=%d draws=%d shaders=%d/%d tex=%d/%ddxt "
             "cd=%d/%dMB err=%d audioFill=%d under=%d",
             mem.heapUsedKb / 1024, mem.heapFreeKb / 1024, mem.heapArenaKb / 1024,
             mem.cdramFreeKb / 1024, mem.userFreeKb / 1024, mem.phyFreeKb / 1024,
             traceCounters[VT_STREAM_REQUESTED], traceCounters[VT_STREAM_MEM_KB] / 1024,
             traceCounters[VT_FRAME], traceCounters[VT_DRAW],
             traceCounters[VT_SHADER_COMPILE], traceCounters[VT_SHADER_LINK],
             traceCounters[VT_TEX_UPLOAD], traceCounters[VT_TEX_DXT],
             traceCounters[VT_CD_READ], traceCounters[VT_CD_KB] / 1024,
             traceCounters[VT_CD_ERROR], traceCounters[VT_AUDIO_FILL],
             traceCounters[VT_AUDIO_UNDERRUN]);
}

void TraceMarkLine(const char *stageText, bool critical = false)
{
    TraceMemory mem = TraceSnapshotMemory();
    char summary[512];
    TraceSummary(summary, sizeof(summary), mem);
    if (critical) {
        /* section 66: VitaStage is critical -- acked by the log
           writer (or written synchronously on timeout/fallback)
           before the stage it names runs */
        VitaLogCritical("mark: %s | %s", stageText, summary);
    } else {
        VitaLog("mark: %s | %s", stageText, summary);
    }
}
}  // namespace

namespace {
unsigned int perfUs[VP_SECTION_COUNT];
unsigned int perfPrevUs[VP_SECTION_COUNT];
/* section 66: RenderQueue's plain counters, read by the heartbeat */
volatile unsigned int *queueCmdsPtr, *queueBytesPtr, *queuePublishesPtr;
unsigned int queuePrevCmds, queuePrevBytes, queuePrevPublishes;
unsigned int logPrevEnqueued, logPrevWritten, logPrevDropped, logPrevTruncated;
unsigned int logPrevFlushes, logPrevSyncUs, logPrevAckTimeouts;
/* section 81: audio service thread counters (defined in
   AEAudioHardwarePC.cpp) + weather snapshot for the perf7 line.
   CWeather's statics are declared here with the same names/types
   as weather.h so the heartbeat can read them without pulling
   the game headers into this unit; read once per beat. */
unsigned int audio81PrevTicks, audio81PrevCmds, audio81PrevCoalesced;
unsigned int audio81PrevSvcUs, audio81PrevSvcN;
}  // namespace

extern "C" {
extern volatile unsigned int VitaAudio81Ticks;
extern volatile unsigned int VitaAudio81Cmds;
extern volatile unsigned int VitaAudio81Coalesced;
extern volatile unsigned int VitaAudio81MaxQueue;
extern volatile unsigned int VitaAudio81SvcUs;
extern volatile unsigned int VitaAudio81SvcN;
extern volatile int VitaAudio81Mask;
}

class CWeather
{
public:
    static short OldWeatherType;
    static short NewWeatherType;
    static float InterpolationValue;
    static float Rain;
    static float WetRoads;
};

extern "C" void VitaPerfRegisterQueueCounters(volatile unsigned int *commands,
                                              volatile unsigned int *bytes,
                                              volatile unsigned int *publishes)
{
    queueCmdsPtr = commands;
    queueBytesPtr = bytes;
    queuePublishesPtr = publishes;
}

extern "C" unsigned long long VitaPerfNowUs()
{
    return sceKernelGetProcessTimeWide();
}

extern "C" void VitaPerfAddUs(int section, unsigned int microseconds)
{
    if (section >= 0 && section < VP_SECTION_COUNT)
        __sync_fetch_and_add(&perfUs[section], microseconds);
}

extern "C" unsigned int VitaPerfSectionUsTotal(int section)
{
    if (section < 0 || section >= VP_SECTION_COUNT)
        return 0;
    return perfUs[section];
}

extern "C" int VitaTraceCounterValue(int counter)
{
    if (counter < 0 || counter >= VT_COUNTER_COUNT)
        return 0;
    return traceCounters[counter];
}

/* CapUnlocker test variant (see gtasa_vita_compat.h). The 2021 SDK
   header does not declare the affinity calls, but the stub library
   exports them; declared here. CPU masks: USER_0 0x10000, USER_1
   0x20000, USER_2 0x40000, SYSTEM (CPU3) 0x80000 -- the last is
   refused/stripped unless the CapUnlocker kernel plugin is loaded,
   which is exactly what the read-back mask in the log proves. */
#if defined(GTASA_VITA_CAP_UNLOCKER)
extern "C" int sceKernelChangeThreadCpuAffinityMask(int thid, int mask);
extern "C" int sceKernelGetThreadCpuAffinityMask(int thid);
#endif
extern "C" void VitaPinCurrentThread(int role, const char *name)
{
#if defined(GTASA_VITA_CAP_UNLOCKER)
    static const int roleMask[3] = {0x00010000, 0x00020000, 0x00040000};
    static const char *roleName[3] = {"main", "render-queue", "background"};
    if (role < 0 || role > 2)
        return;
    int thid = sceKernelGetThreadId();
    int before = sceKernelGetThreadCpuAffinityMask(thid);
    int wanted = roleMask[role];
    if (role == 2)
        wanted |= 0x00080000; /* CPU3, only with CapUnlocker */
    int rc = sceKernelChangeThreadCpuAffinityMask(thid, wanted);
    int after = sceKernelGetThreadCpuAffinityMask(thid);
    if (role == 2 && (rc < 0 || !(after & 0x00080000))) {
        /* no plugin (or emulator): fall back to CPU2 alone, so the
           variant still runs on the usual three cores */
        int rejected = after;
        int rc2 = sceKernelChangeThreadCpuAffinityMask(thid, roleMask[2]);
        after = sceKernelGetThreadCpuAffinityMask(thid);
        VitaLog("cap: %s (%s) CPU3 not accepted (rc=%d mask=%08x), fallback CPU2 rc=%d mask=%08x "
                "-- CapUnlocker plugin not active",
                roleName[role], name ? name : "?", rc, rejected, rc2, after);
        return;
    }
    VitaLog("cap: %s (%s) affinity %08x -> wanted %08x rc=%d mask=%08x%s",
            roleName[role], name ? name : "?", before, wanted, rc, after,
            (role == 2 && (after & 0x00080000)) ? " CPU3 unlocked" : "");
#else
    (void)role;
    (void)name;
#endif
}

extern "C" int VitaVehMeshFilter = 0;
void VitaTraceAdd(int counter, int delta)
{
    if (counter >= 0 && counter < VT_COUNTER_COUNT)
        __sync_fetch_and_add(&traceCounters[counter], delta);
}

extern "C" void VitaTraceSet(int counter, int value)
{
    if (counter >= 0 && counter < VT_COUNTER_COUNT)
        __atomic_store_n(&traceCounters[counter], value, __ATOMIC_RELAXED);
}

extern "C" void VitaTraceSetGameplay(int on)
{
    __atomic_store_n(&traceGameplay, on ? 1 : 0, __ATOMIC_RELAXED);
}

extern "C" int VitaTraceGameplay()
{
    return __atomic_load_n(&traceGameplay, __ATOMIC_RELAXED);
}

extern "C" void VitaStage(const char *format, ...)
{
    char text[192];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    TraceLock();
    snprintf(traceStage, sizeof(traceStage), "%s", text);
    TraceUnlock();
    TraceMarkLine(text, true); /* section 66: critical, acked */
}

extern "C" void VitaTraceFrameTime(int milliseconds)
{
    __atomic_store_n(&traceFrameMsLast, milliseconds, __ATOMIC_RELAXED);
    int seen = __atomic_load_n(&traceFrameMsMax, __ATOMIC_RELAXED);
    while (milliseconds > seen &&
           !__atomic_compare_exchange_n(&traceFrameMsMax, &seen, milliseconds, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (milliseconds > 50)
        __sync_fetch_and_add(&traceFrameStalls, 1);
}

extern "C" void VitaHeartbeat(const char *where)
{
    unsigned long long now = sceKernelGetProcessTimeWide();
    unsigned long long last = __atomic_load_n(&traceLastBeatUs, __ATOMIC_RELAXED);
    if (last && now - last < 2000000ull)
        return;
    if (!__atomic_compare_exchange_n(&traceLastBeatUs, &last, now, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return; /* another thread claimed this slot */
    int nowCounters[VT_COUNTER_COUNT];
    for (int i = 0; i < VT_COUNTER_COUNT; i++)
        nowCounters[i] = __atomic_load_n(&traceCounters[i], __ATOMIC_RELAXED);
    double seconds = tracePrevBeatUs ? (now - tracePrevBeatUs) / 1000000.0 : 0.0;
    int dFrames = nowCounters[VT_FRAME] - tracePrevCounters[VT_FRAME];
    char stage[128];
    TraceLock();
    snprintf(stage, sizeof(stage), "%s", traceStage);
    TraceUnlock();
    TraceMemory mem = TraceSnapshotMemory();
    /* section 61: per-frame split since the last beat. Denominator is
       Idle entries (gameplay frames); menu/boot beats fall back to
       presented frames so the numbers stay readable there too. */
    unsigned int perfNow[VP_SECTION_COUNT];
    for (int i = 0; i < VP_SECTION_COUNT; i++)
        perfNow[i] = __atomic_load_n(&perfUs[i], __ATOMIC_RELAXED);
    int dIdle = nowCounters[VT_IDLE] - tracePrevCounters[VT_IDLE];
    double perfFrames = dIdle > 0 ? dIdle : (dFrames > 0 ? dFrames : 1);
    double perfLogicMs = (perfNow[VP_LOGIC] - perfPrevUs[VP_LOGIC]) / 1000.0 / perfFrames;
    double perfStreamMs = (perfNow[VP_STREAM] - perfPrevUs[VP_STREAM]) / 1000.0 / perfFrames;
    double perfDrawMs = (perfNow[VP_DRAW] - perfPrevUs[VP_DRAW]) / 1000.0 / perfFrames;
    double perfRqMs = (perfNow[VP_RQWAIT] - perfPrevUs[VP_RQWAIT]) / 1000.0 / perfFrames;
    double perfLimitMs = (perfNow[VP_LIMITWAIT] - perfPrevUs[VP_LIMITWAIT]) / 1000.0 / perfFrames;
    double perfDrawNetMs = perfDrawMs > perfRqMs ? perfDrawMs - perfRqMs : 0.0;
    /* section 66 fine draw split (perf2 line after the beat).
       Splits are raw VP_DRAW segments; residue = gross draw minus
       the four splits (audio service, lights, menu/fade/end-frame
       and any segment-external wait live there). Beat draw stays
       net (gross - rqwait) exactly as sections 61-65. */
    double msPer = 1.0 / 1000.0 / perfFrames;
    double perfDrawGrossMs = (perfNow[VP_DRAW] - perfPrevUs[VP_DRAW]) * msPer;
    double splitListMs = (perfNow[VP_LIST] - perfPrevUs[VP_LIST]) * msPer;
    double splitPrerenderMs = (perfNow[VP_PRERENDER] - perfPrevUs[VP_PRERENDER]) * msPer;
    double splitSceneMs = (perfNow[VP_SCENE] - perfPrevUs[VP_SCENE]) * msPer;
    double splitFx2dMs = (perfNow[VP_FX2D] - perfPrevUs[VP_FX2D]) * msPer;
    double splitResidMs = perfDrawGrossMs -
        (splitListMs + splitPrerenderMs + splitSceneMs + splitFx2dMs);
    double skinPrepMs = (perfNow[VP_SKIN_PREP] - perfPrevUs[VP_SKIN_PREP]) * msPer;
    double skinSetBonesMs = (perfNow[VP_SKIN_SETBONES] - perfPrevUs[VP_SKIN_SETBONES]) * msPer;
    double skinCpuBlendMs = (perfNow[VP_SKIN_CPUBLEND] - perfPrevUs[VP_SKIN_CPUBLEND]) * msPer;
    double rqFlushWaitMs = (perfNow[VP_RQFLUSH_WAIT] - perfPrevUs[VP_RQFLUSH_WAIT]) * msPer;
    double rqFinishWaitMs = (perfNow[VP_RQFINISH_WAIT] - perfPrevUs[VP_RQFINISH_WAIT]) * msPer;
    double gfxSleepMs = (perfNow[VP_GFXSLEEP] - perfPrevUs[VP_GFXSLEEP]) * msPer;
    double perf69Ms[VP_SECTION_COUNT];
    for (int i = 0; i < VP_SECTION_COUNT; i++)
        perf69Ms[i] = (perfNow[i] - perfPrevUs[i]) * msPer;
    double gfxBusyPct = seconds > 0.0
        ? 100.0 * (1.0 - (perfNow[VP_GFXSLEEP] - perfPrevUs[VP_GFXSLEEP]) / (seconds * 1000000.0))
        : 0.0;
    if (gfxBusyPct < 0.0) gfxBusyPct = 0.0;
    if (gfxBusyPct > 100.0) gfxBusyPct = 100.0;
    int dSubmitCalls = nowCounters[VT_SUBMIT_CALLS] - tracePrevCounters[VT_SUBMIT_CALLS];
    int dSubmitSamples = nowCounters[VT_SUBMIT_SAMPLES] - tracePrevCounters[VT_SUBMIT_SAMPLES];
    double submitEstMs = dSubmitSamples > 0
        ? (perfNow[VP_SUBMIT_SAMPLED] - perfPrevUs[VP_SUBMIT_SAMPLED]) / 1000.0 /
              dSubmitSamples * dSubmitCalls / perfFrames
        : 0.0;
    unsigned int qCmds = queueCmdsPtr ? __atomic_load_n(queueCmdsPtr, __ATOMIC_RELAXED) : 0;
    unsigned int qBytes = queueBytesPtr ? __atomic_load_n(queueBytesPtr, __ATOMIC_RELAXED) : 0;
    unsigned int qPublishes = queuePublishesPtr ? __atomic_load_n(queuePublishesPtr, __ATOMIC_RELAXED) : 0;
    unsigned int dQCmds = qCmds - queuePrevCmds;
    unsigned int dQBytes = qBytes - queuePrevBytes;
    unsigned int dQPublishes = qPublishes - queuePrevPublishes;
    queuePrevCmds = qCmds; queuePrevBytes = qBytes; queuePrevPublishes = qPublishes;
    unsigned int lgEnq = __atomic_load_n(&logEnqueued, __ATOMIC_RELAXED);
    unsigned int lgWr = __atomic_load_n(&logWritten, __ATOMIC_RELAXED);
    unsigned int lgDrop = __atomic_load_n(&logDropped, __ATOMIC_RELAXED);
    unsigned int lgTrunc = __atomic_load_n(&logTruncated, __ATOMIC_RELAXED);
    unsigned int lgFlush = __atomic_load_n(&logFlushes, __ATOMIC_RELAXED);
    unsigned int lgSync = __atomic_load_n(&logSyncUs, __ATOMIC_RELAXED);
    unsigned int lgAckTO = __atomic_load_n(&logAckTimeouts, __ATOMIC_RELAXED);
    unsigned int lgHigh = __atomic_load_n(&logHighWater, __ATOMIC_RELAXED);
    int lgAsync = __atomic_load_n(&logAsyncOn, __ATOMIC_RELAXED);
    for (int i = 0; i < VP_SECTION_COUNT; i++)
        perfPrevUs[i] = perfNow[i];
    VitaLog("beat: where=%s stage=\"%s\" fps=%.1f frameMs last=%d max=%d stalls50=+%d "
            "draws=+%d vertsK=+%d shaders=+%d/+%d tex=+%d/+%dKB dxt=+%d "
            "cd=+%d/+%dKB err=%d audio fill=+%d play=+%d under=+%d feeder=+%d qMax=%d svc=+%d "
            "gameProc=+%d idle=+%d script=+%d cmds=%d scripts=%d streamUpd=+%d req=%d mem=%dMB "
            "loadAll=%d modelReq=+%d modelRem=+%d postfxCopy=+%d cut run=%d proc=%d loaded=%d t=%dms "
            "heapUsed=%uMB heapFree=%uMB arena=%uMB heapTop=%uMB cdramFree=%dMB userFree=%dMB "
            "phyFree=%dMB minCdram=%dMB minUser=%dMB maxHeapUsed=%uMB "
            "perf logic=%.1f stream=%.1f draw=%.1f wait=%.1f (rq=%.1f limit=%.1f) ms/frame "
            "clock arm=%d bus=%d gpu=%d xbar=%dMHz "
            "log enqueued=+%u written=+%u dropped=+%u truncated=+%u flushes=+%u syncUs=+%u "
            "highWater=%u ackTO=+%u async=%d",
            where ? where : "?", stage,
            seconds > 0.0 ? dFrames / seconds : 0.0,
            traceFrameMsLast, traceFrameMsMax, traceFrameStalls,
            nowCounters[VT_DRAW] - tracePrevCounters[VT_DRAW],
            (nowCounters[VT_DRAW_VERTS] - tracePrevCounters[VT_DRAW_VERTS]) / 1024,
            nowCounters[VT_SHADER_COMPILE] - tracePrevCounters[VT_SHADER_COMPILE],
            nowCounters[VT_SHADER_LINK] - tracePrevCounters[VT_SHADER_LINK],
            nowCounters[VT_TEX_UPLOAD] - tracePrevCounters[VT_TEX_UPLOAD],
            nowCounters[VT_TEX_KB] - tracePrevCounters[VT_TEX_KB],
            nowCounters[VT_TEX_DXT] - tracePrevCounters[VT_TEX_DXT],
            nowCounters[VT_CD_READ] - tracePrevCounters[VT_CD_READ],
            nowCounters[VT_CD_KB] - tracePrevCounters[VT_CD_KB],
            nowCounters[VT_CD_ERROR],
            nowCounters[VT_AUDIO_FILL] - tracePrevCounters[VT_AUDIO_FILL],
            nowCounters[VT_AUDIO_PLAY] - tracePrevCounters[VT_AUDIO_PLAY],
            nowCounters[VT_AUDIO_UNDERRUN] - tracePrevCounters[VT_AUDIO_UNDERRUN],
            nowCounters[VT_AUDIO_FEEDER] - tracePrevCounters[VT_AUDIO_FEEDER],
            nowCounters[VT_AUDIO_QUEUED_MAX],
            nowCounters[VT_AUDIO_SERVICE] - tracePrevCounters[VT_AUDIO_SERVICE],
            nowCounters[VT_GAME_PROCESS] - tracePrevCounters[VT_GAME_PROCESS],
            nowCounters[VT_IDLE] - tracePrevCounters[VT_IDLE],
            nowCounters[VT_SCRIPT_PROCESS] - tracePrevCounters[VT_SCRIPT_PROCESS],
            nowCounters[VT_SCRIPT_CMDS], nowCounters[VT_SCRIPTS_UPDATED],
            nowCounters[VT_STREAM_UPDATE] - tracePrevCounters[VT_STREAM_UPDATE],
            nowCounters[VT_STREAM_REQUESTED], nowCounters[VT_STREAM_MEM_KB] / 1024,
            nowCounters[VT_LOAD_ALL],
            nowCounters[VT_MODEL_REQUEST] - tracePrevCounters[VT_MODEL_REQUEST],
            nowCounters[VT_MODEL_REMOVE] - tracePrevCounters[VT_MODEL_REMOVE],
            nowCounters[VT_POSTFX_COPY] - tracePrevCounters[VT_POSTFX_COPY],
            nowCounters[VT_CUT_RUNNING], nowCounters[VT_CUT_PROCESSING],
            nowCounters[VT_CUT_LOADED], nowCounters[VT_CUT_TIME_MS],
            mem.heapUsedKb / 1024, mem.heapFreeKb / 1024, mem.heapArenaKb / 1024,
            mem.heapTopKb / 1024, mem.cdramFreeKb / 1024, mem.userFreeKb / 1024,
            mem.phyFreeKb / 1024, traceMinCdramFreeKb / 1024, traceMinUserFreeKb / 1024,
            traceMaxHeapUsedKb / 1024,
            perfLogicMs, perfStreamMs, perfDrawNetMs, perfRqMs + perfLimitMs,
            perfRqMs, perfLimitMs,
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency(),
            lgEnq - logPrevEnqueued, lgWr - logPrevWritten, lgDrop - logPrevDropped,
            lgTrunc - logPrevTruncated, lgFlush - logPrevFlushes, lgSync - logPrevSyncUs,
            lgHigh, lgAckTO - logPrevAckTimeouts, lgAsync);
    logPrevEnqueued = lgEnq; logPrevWritten = lgWr; logPrevDropped = lgDrop;
    logPrevTruncated = lgTrunc; logPrevFlushes = lgFlush; logPrevSyncUs = lgSync;
    logPrevAckTimeouts = lgAckTO;
    VitaLog("perf2: split list=%.1f prerender=%.1f scene=%.1f fx2d=%.1f resid=%.1f "
            "drawGross=%.1f ms/frame vis ent=%.0f lod=%.0f super=%.0f invis=%.0f "
            "queue cmds=%.0f bytesKB=%.0f publishes=%.0f/frame "
            "rqflush n=%.2f wait=%.1f rqfinish n=%.2f wait=%.1f ms/frame "
            "gfx busyApprox=%.0f%% sleep=%.1f ms/frame "
            "skin prep=%.2f setbones=%.2f cpblend=%.2f ms/frame atomics=%.1f bones=%.0f preps=%.1f/frame "
            "submit est=%.1f ms/frame calls=%.0f samples=+%d (1/16)",
            splitListMs, splitPrerenderMs, splitSceneMs, splitFx2dMs, splitResidMs,
            perfDrawGrossMs,
            (nowCounters[VT_VIS_ENTITIES] - tracePrevCounters[VT_VIS_ENTITIES]) / perfFrames,
            (nowCounters[VT_VIS_LODS] - tracePrevCounters[VT_VIS_LODS]) / perfFrames,
            (nowCounters[VT_VIS_SUPERLODS] - tracePrevCounters[VT_VIS_SUPERLODS]) / perfFrames,
            (nowCounters[VT_VIS_INVISIBLE] - tracePrevCounters[VT_VIS_INVISIBLE]) / perfFrames,
            dQCmds / perfFrames, dQBytes / 1024.0 / perfFrames, dQPublishes / perfFrames,
            (nowCounters[VT_RQ_FLUSHES] - tracePrevCounters[VT_RQ_FLUSHES]) / perfFrames,
            rqFlushWaitMs,
            (nowCounters[VT_RQ_FINISHES] - tracePrevCounters[VT_RQ_FINISHES]) / perfFrames,
            rqFinishWaitMs,
            gfxBusyPct, gfxSleepMs,
            skinPrepMs, skinSetBonesMs, skinCpuBlendMs,
            (nowCounters[VT_SKIN_ATOMICS] - tracePrevCounters[VT_SKIN_ATOMICS]) / perfFrames,
            (nowCounters[VT_SKIN_BONES] - tracePrevCounters[VT_SKIN_BONES]) / perfFrames,
            (nowCounters[VT_SKIN_PREPS] - tracePrevCounters[VT_SKIN_PREPS]) / perfFrames,
            submitEstMs, dSubmitCalls / perfFrames, dSubmitSamples);
    /* section 69: residue/scene sub-split; raw segments overlapping
       the perf2 splits (sky/opaque/water/shadow/grass/transp live in
       scene, particle/hud in fx2d, head/tail/endwait in resid;
       shader/texup are graphics-thread time, not main) */
    VitaLog("perf3: sky=%.2f opaque=%.2f water=%.2f shadow=%.2f grass=%.2f transp=%.2f "
            "particle=%.2f hud=%.2f head=%.2f tail=%.2f endwait=%.2f ms/frame "
            "gfx shader=%.2f texup=%.2f ms/frame shaderN=+%d linkN=+%d texN=+%d texKB=+%d",
            perf69Ms[VP_SKY], perf69Ms[VP_OPAQUE], perf69Ms[VP_WATER],
            perf69Ms[VP_SHADOW], perf69Ms[VP_GRASS], perf69Ms[VP_TRANSP],
            perf69Ms[VP_PARTICLE], perf69Ms[VP_HUD], perf69Ms[VP_HEAD],
            perf69Ms[VP_TAIL], perf69Ms[VP_ENDWAIT],
            perf69Ms[VP_SHADER_GFX], perf69Ms[VP_TEXUP_GFX],
            nowCounters[VT_SHADER_COMPILE] - tracePrevCounters[VT_SHADER_COMPILE],
            nowCounters[VT_SHADER_LINK] - tracePrevCounters[VT_SHADER_LINK],
            nowCounters[VT_TEX_UPLOAD] - tracePrevCounters[VT_TEX_UPLOAD],
            nowCounters[VT_TEX_KB] - tracePrevCounters[VT_TEX_KB]);
    /* section 71: each of the three items identifiable on its own;
       if one misbehaves, remove only it next build, no full rollback */
    VitaLog("perf4: resNullLabel=+%d texDeferred=+%d texBudgetKB=+%d "
            "opaqueSafe=+%d opaqueAnchor=+%d opaqueMoved=+%d linkInvalidStop=+%d "
            "transpCutout=+%d transpSkipped=+%d alphaOpaqueBypass=+%d "
            "vehMatHit=+%d vehMatSkipped=+%d "
            "panelVeh=+%d panelMesh=+%d panelElig=+%d panelGroups=+%d panelFallback=+%d panelCacheBuild=+%d "
            "panelScan=+%d panelRejType=+%d panelRejAlpha=+%d panelRejDist=+%d panelRefs=+%d "
            "panelRejRefs=+%d panelRejInvalid=+%d panelRejSaving=+%d panelRejBuild=+%d "
            "panelRejCb=+%d panelRejDamaged=+%d panelRejFrame=+%d panelRejBitsSide=+%d "
            "panelRejBitsOther=+%d panelRejGeom=+%d panelRejMeshAlpha=+%d panelRejEnvmap2=+%d "
            "panelRejPrelit=+%d panelRejMeshBad=+%d "
            "panelRejFrameMovable=+%d panelRejFrameVloDam=+%d panelRejFrameIdOut=+%d "
            "vehSplitAtomic=+%d vehSplitOpaqueMesh=+%d vehSplitAlphaMesh=+%d "
            "panelRejFrameNoChassis=+%d panelRejGeomNative=+%d panelRejGeomMorph=+%d "
            "panelRejGeomMeshIdx=+%d panelRejGeomSize=+%d panelRejGeomOther=+%d",
            nowCounters[VT_RES_NULL_LABEL] - tracePrevCounters[VT_RES_NULL_LABEL],
            nowCounters[VT_TEX_DEFERRED] - tracePrevCounters[VT_TEX_DEFERRED],
            nowCounters[VT_TEX_BUDGET_KB] - tracePrevCounters[VT_TEX_BUDGET_KB],
            nowCounters[VT_OPAQUE_SAFE] - tracePrevCounters[VT_OPAQUE_SAFE],
            nowCounters[VT_OPAQUE_ANCHOR] - tracePrevCounters[VT_OPAQUE_ANCHOR],
            nowCounters[VT_OPAQUE_MOVED] - tracePrevCounters[VT_OPAQUE_MOVED],
            nowCounters[VT_LINK_INVALID_STOP] - tracePrevCounters[VT_LINK_INVALID_STOP],
            nowCounters[VT_TRANSP_CUTOUT] - tracePrevCounters[VT_TRANSP_CUTOUT],
            nowCounters[VT_TRANSP_SKIPPED] - tracePrevCounters[VT_TRANSP_SKIPPED],
            nowCounters[VT_ALPHA_OPAQUE_BYPASS] - tracePrevCounters[VT_ALPHA_OPAQUE_BYPASS],
            nowCounters[VT_VEH_MAT_CACHE_HIT] - tracePrevCounters[VT_VEH_MAT_CACHE_HIT],
            nowCounters[VT_VEH_MAT_SKIPPED] - tracePrevCounters[VT_VEH_MAT_SKIPPED],
            nowCounters[VT_PANEL_VEHICLES] - tracePrevCounters[VT_PANEL_VEHICLES],
            nowCounters[VT_PANEL_MESHES] - tracePrevCounters[VT_PANEL_MESHES],
            nowCounters[VT_PANEL_ELIGIBLE] - tracePrevCounters[VT_PANEL_ELIGIBLE],
            nowCounters[VT_PANEL_GROUPS] - tracePrevCounters[VT_PANEL_GROUPS],
            nowCounters[VT_PANEL_FALLBACK] - tracePrevCounters[VT_PANEL_FALLBACK],
            nowCounters[VT_PANEL_CACHE_BUILD] - tracePrevCounters[VT_PANEL_CACHE_BUILD],
            nowCounters[VT_PANEL_SCAN] - tracePrevCounters[VT_PANEL_SCAN],
            nowCounters[VT_PANEL_REJ_TYPE] - tracePrevCounters[VT_PANEL_REJ_TYPE],
            nowCounters[VT_PANEL_REJ_ALPHA] - tracePrevCounters[VT_PANEL_REJ_ALPHA],
            nowCounters[VT_PANEL_REJ_DIST] - tracePrevCounters[VT_PANEL_REJ_DIST],
            nowCounters[VT_PANEL_REFS] - tracePrevCounters[VT_PANEL_REFS],
            nowCounters[VT_PANEL_REJ_REFS] - tracePrevCounters[VT_PANEL_REJ_REFS],
            nowCounters[VT_PANEL_REJ_INVALID] - tracePrevCounters[VT_PANEL_REJ_INVALID],
            nowCounters[VT_PANEL_REJ_SAVING] - tracePrevCounters[VT_PANEL_REJ_SAVING],
            nowCounters[VT_PANEL_REJ_BUILD] - tracePrevCounters[VT_PANEL_REJ_BUILD],
            nowCounters[VT_PANEL_REJ_CALLBACK] - tracePrevCounters[VT_PANEL_REJ_CALLBACK],
            nowCounters[VT_PANEL_REJ_DAMAGED] - tracePrevCounters[VT_PANEL_REJ_DAMAGED],
            nowCounters[VT_PANEL_REJ_FRAME] - tracePrevCounters[VT_PANEL_REJ_FRAME],
            nowCounters[VT_PANEL_REJ_BITS_SIDE] - tracePrevCounters[VT_PANEL_REJ_BITS_SIDE],
            nowCounters[VT_PANEL_REJ_BITS_OTHER] - tracePrevCounters[VT_PANEL_REJ_BITS_OTHER],
            nowCounters[VT_PANEL_REJ_GEOM] - tracePrevCounters[VT_PANEL_REJ_GEOM],
            nowCounters[VT_PANEL_REJ_MESH_ALPHA] - tracePrevCounters[VT_PANEL_REJ_MESH_ALPHA],
            nowCounters[VT_PANEL_REJ_MESH_ENVMAP2] - tracePrevCounters[VT_PANEL_REJ_MESH_ENVMAP2],
            nowCounters[VT_PANEL_REJ_MESH_PRELIT] - tracePrevCounters[VT_PANEL_REJ_MESH_PRELIT],
            nowCounters[VT_PANEL_REJ_MESH_BAD] - tracePrevCounters[VT_PANEL_REJ_MESH_BAD],
            nowCounters[VT_PANEL_REJ_FRAME_MOVABLE] - tracePrevCounters[VT_PANEL_REJ_FRAME_MOVABLE],
            nowCounters[VT_PANEL_REJ_FRAME_VLODAM] - tracePrevCounters[VT_PANEL_REJ_FRAME_VLODAM],
            nowCounters[VT_PANEL_REJ_FRAME_IDOUT] - tracePrevCounters[VT_PANEL_REJ_FRAME_IDOUT],
            nowCounters[VT_VEH_SPLIT_ATOMIC] - tracePrevCounters[VT_VEH_SPLIT_ATOMIC],
            nowCounters[VT_VEH_SPLIT_OPAQUE_MESH] - tracePrevCounters[VT_VEH_SPLIT_OPAQUE_MESH],
            nowCounters[VT_VEH_SPLIT_ALPHA_MESH] - tracePrevCounters[VT_VEH_SPLIT_ALPHA_MESH],
            nowCounters[VT_PANEL_REJ_FRAME_NOCHASSIS] - tracePrevCounters[VT_PANEL_REJ_FRAME_NOCHASSIS],
            nowCounters[VT_PANEL_REJ_GEOM_NATIVE] - tracePrevCounters[VT_PANEL_REJ_GEOM_NATIVE],
            nowCounters[VT_PANEL_REJ_GEOM_MORPH] - tracePrevCounters[VT_PANEL_REJ_GEOM_MORPH],
            nowCounters[VT_PANEL_REJ_GEOM_MESHIDX] - tracePrevCounters[VT_PANEL_REJ_GEOM_MESHIDX],
            nowCounters[VT_PANEL_REJ_GEOM_SIZE] - tracePrevCounters[VT_PANEL_REJ_GEOM_SIZE],
            nowCounters[VT_PANEL_REJ_GEOM_OTHER] - tracePrevCounters[VT_PANEL_REJ_GEOM_OTHER]);
    VitaLog("perf5: head audioService=%.2f lights=%.2f ms/frame transp fadingUnder=%.2fms/%.1fobj "
            "fading=%.2fms/%.1fobj glass=%.2fms/%.1fobj drawLast=%.2fms/%.1fobj",
            perf69Ms[VP_AUDIO_SERVICE], perf69Ms[VP_LIGHTS_TOD],
            perf69Ms[VP_TRANSP_FADING_UNDER], (nowCounters[VT_TRANSP_FADING_UNDER_N] - tracePrevCounters[VT_TRANSP_FADING_UNDER_N]) / perfFrames,
            perf69Ms[VP_TRANSP_FADING], (nowCounters[VT_TRANSP_FADING_N] - tracePrevCounters[VT_TRANSP_FADING_N]) / perfFrames,
            perf69Ms[VP_TRANSP_GLASS], (nowCounters[VT_TRANSP_GLASS_N] - tracePrevCounters[VT_TRANSP_GLASS_N]) / perfFrames,
            perf69Ms[VP_TRANSP_DRAW_LAST], (nowCounters[VT_TRANSP_DRAW_LAST_N] - tracePrevCounters[VT_TRANSP_DRAW_LAST_N]) / perfFrames);
    /* section 75: alpha-list reasons (perf5 fading also includes
       boat atomics, perf6 alpha does not) + audio subsystems;
       audio parts sum to perf5 audioService */
    VitaLog("perf6: alpha vehicle=%.2fms/%.1fobj ped=%.2fms/%.1fobj "
            "drawLastModelAlpha=%.2fms/%.1fobj distFade=%.2fms/%.1fobj other=%.2fms/%.1fobj "
            "audio hw=%.2f cutscene=%.2f ambience=%.2f radio=%.2f entities=%.2f "
            "script=%.2f speech=%.2f soundMgr=%.2f police=%.2f ms/frame",
            perf69Ms[VP_ALPHA_VEHICLE], (nowCounters[VT_ALPHA_VEHICLE_N] - tracePrevCounters[VT_ALPHA_VEHICLE_N]) / perfFrames,
            perf69Ms[VP_ALPHA_PED], (nowCounters[VT_ALPHA_PED_N] - tracePrevCounters[VT_ALPHA_PED_N]) / perfFrames,
            perf69Ms[VP_ALPHA_DRAWLAST_MODELALPHA], (nowCounters[VT_ALPHA_DRAWLAST_MODELALPHA_N] - tracePrevCounters[VT_ALPHA_DRAWLAST_MODELALPHA_N]) / perfFrames,
            perf69Ms[VP_ALPHA_DISTFADE], (nowCounters[VT_ALPHA_DISTFADE_N] - tracePrevCounters[VT_ALPHA_DISTFADE_N]) / perfFrames,
            perf69Ms[VP_ALPHA_OTHER], (nowCounters[VT_ALPHA_OTHER_N] - tracePrevCounters[VT_ALPHA_OTHER_N]) / perfFrames,
            perf69Ms[VP_AUDIO_HW], perf69Ms[VP_AUDIO_CUTSCENE],
            perf69Ms[VP_AUDIO_AMBIENCE], perf69Ms[VP_AUDIO_RADIO],
            perf69Ms[VP_AUDIO_ENTITIES], perf69Ms[VP_AUDIO_SCRIPT],
            perf69Ms[VP_AUDIO_SPEECH], perf69Ms[VP_AUDIO_SOUNDMGR],
            perf69Ms[VP_AUDIO_POLICE]);
    /* section 76: soundMgr sub-split (segments sum to soundMgr;
       lockWait overlaps them and counts every thread) + vehicle
       glass inside the alpha vehicle bucket (body = vehicle-glass
       for non-fading vehicles; vehFadeN fading vehicles keep glass
       inside the clump) */
    /* section 81: hwService above is now only the main thread's
       tick signal (~0); the real service time is audio81 svcMs on
       the audio thread. rain/wet/wtype segment weather in the log
       (the section 80 log had no weather marker; the rain segment
       had to be inferred from the grain upload fingerprint) */
    unsigned int a81Ticks = VitaAudio81Ticks, a81Cmds = VitaAudio81Cmds;
    unsigned int a81Coal = VitaAudio81Coalesced;
    unsigned int a81SvcUs = VitaAudio81SvcUs, a81SvcN = VitaAudio81SvcN;
    unsigned int dA81SvcN = a81SvcN - audio81PrevSvcN;
    VitaLog("perf7: soundMgr hwQuery=%.2f virtual=%.2f setPlay=%.2f hwService=%.2f lockWait=%.2f ms/frame | "
            "vehGlass=%.2fms/%.1fatom vehFade=%.1fobj/frame | "
            "audio81 mask=%08x ticks=%.2f cmds=%.1f coalesced=+%u maxQ=%u svcMs=%.2f svcN=+%u/frame | "
            "rain=%.2f wet=%.2f wtype=%d>%d@%.2f",
            perf69Ms[VP_SM_HWQUERY], perf69Ms[VP_SM_VIRTUAL],
            perf69Ms[VP_SM_SETPLAY], perf69Ms[VP_SM_HWSERVICE],
            perf69Ms[VP_SM_LOCKWAIT],
            perf69Ms[VP_VEH_GLASS],
            (nowCounters[VT_VEH_GLASS_N] - tracePrevCounters[VT_VEH_GLASS_N]) / perfFrames,
            (nowCounters[VT_VEH_FADE_N] - tracePrevCounters[VT_VEH_FADE_N]) / perfFrames,
            (unsigned int)VitaAudio81Mask,
            (a81Ticks - audio81PrevTicks) / perfFrames,
            (a81Cmds - audio81PrevCmds) / perfFrames,
            a81Coal - audio81PrevCoalesced, VitaAudio81MaxQueue,
            dA81SvcN ? (a81SvcUs - audio81PrevSvcUs) / 1000.0 / dA81SvcN : 0.0,
            dA81SvcN,
            CWeather::Rain, CWeather::WetRoads,
            CWeather::OldWeatherType, CWeather::NewWeatherType,
            CWeather::InterpolationValue);
    audio81PrevTicks = a81Ticks; audio81PrevCmds = a81Cmds;
    audio81PrevCoalesced = a81Coal;
    audio81PrevSvcUs = a81SvcUs; audio81PrevSvcN = a81SvcN;
    for (int i = 0; i < VT_COUNTER_COUNT; i++)
        tracePrevCounters[i] = nowCounters[i];
    tracePrevBeatUs = now;
    __atomic_store_n(&traceFrameMsMax, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&traceFrameStalls, 0, __ATOMIC_RELAXED);
}

extern "C" void VitaTraceArmWatch(const char *label)
{
    TraceLock();
    snprintf(traceWatchLabel, sizeof(traceWatchLabel), "%s", label ? label : "watch");
    TraceUnlock();
    __atomic_store_n(&traceWatchFrames, 1, __ATOMIC_RELAXED);
}

extern "C" void VitaTraceGameplayFrame(const char *where)
{
    int frames = __atomic_load_n(&traceWatchFrames, __ATOMIC_RELAXED);
    if (!frames)
        return;
    int frame = frames; /* armed at 1: this call is frame 1, then 2, ... */
    __atomic_store_n(&traceWatchFrames, frame >= 600 ? 0 : frame + 1, __ATOMIC_RELAXED);
    static const int kWatchAt[] = {1, 2, 3, 5, 10, 30, 60, 120, 300, 600};
    for (size_t i = 0; i < sizeof(kWatchAt) / sizeof(kWatchAt[0]); i++) {
        if (frame == kWatchAt[i]) {
            char label[48], text[160];
            TraceLock();
            snprintf(label, sizeof(label), "%s", traceWatchLabel);
            TraceUnlock();
            snprintf(text, sizeof(text), "watch %s: gameplay frame %d done (%s)",
                     label, frame, where ? where : "?");
            TraceMarkLine(text);
            return;
        }
    }
}

/* ---- boot-in-progress marker (2026-12-20) ----
   Written when GS_INIT_ONCE starts (splash next, menu style known),
   updated to "<style>:ready" when the frontend is ready (GS_INIT_
   FRONTEND done, first menu frame next), cleared after the first
   frontend frame. The stage matters (2026-12-20, "voltou visual
   PS2"): only a boot that died BEFORE the frontend was ready
   ("PC"/"PS2") triggers the PS2-menu fallback for the next session.
   A boot that reached the menu and then crashed in loading/a
   cutscene, or was closed at the menu, leaves ":ready" (or no
   marker) and the saved preference is kept as-is -- no fallback, no
   confusion about why the visual changed. The fallback itself never
   rewrites sa.ini: the preference survives and the next boot tries
   it again; the caller logs that explicitly. */
#define VITA_BOOT_MARKER_PATH VITA_USER_DIR "/boot-in-progress.txt"

extern "C" int VitaBootMarkerRead()
{
    /* -1 none, 0 PC died before frontend ready, 1 PS2 died before
       ready, 2 PC reached frontend ready, 3 PS2 reached ready */
    SceUID fd = sceIoOpen(VITA_BOOT_MARKER_PATH, SCE_O_RDONLY, 0777);
    if (fd < 0)
        return -1;
    char text[16] = {0};
    int got = sceIoRead(fd, text, sizeof(text) - 1);
    sceIoClose(fd);
    bool ready = got >= 6 && strstr(text, ":ready") != NULL;
    if (got >= 3 && text[0] == 'P' && text[1] == 'S' && text[2] == '2')
        return ready ? 3 : 1;
    if (got >= 2 && text[0] == 'P' && text[1] == 'C')
        return ready ? 2 : 0;
    return -1;
}

static void VitaBootMarkerWriteText(const char *text)
{
    SceUID fd = sceIoOpen(VITA_BOOT_MARKER_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0)
        return;
    sceIoWrite(fd, text, (int)strlen(text));
    sceIoSyncByFd(fd);
    sceIoClose(fd);
}

extern "C" void VitaBootMarkerWrite(int menuStylePS2)
{
    VitaBootMarkerWriteText(menuStylePS2 ? "PS2\n" : "PC\n");
}

extern "C" void VitaBootMarkerFrontendReady(int menuStylePS2)
{
    VitaBootMarkerWriteText(menuStylePS2 ? "PS2:ready\n" : "PC:ready\n");
}

extern "C" void VitaBootMarkerClear()
{
    sceIoRemove(VITA_BOOT_MARKER_PATH);
}

#if defined(GTASA_VITA_BENCHMARK)
/* ---- benchmark variant support (benchmark_vita.cpp is the route) ----
   Activation is a consumable flag file, the house pattern: the user
   creates ux0:data/gtasa-pc/benchmark.txt (empty is fine) and opens
   the game; main calls VitaBenchCheckFlag right after the log starts,
   before the early screen and long before gameplay. The file is
   renamed to benchmark.done.txt BEFORE anything runs, so the route
   runs exactly once: PS button, abort, crash or power loss can never
   make the next boot repeat it. If the file exists but cannot be
   consumed, the benchmark does not run at all and the game opens
   normally -- running un-consumed would repeat forever. */
#define VITA_BENCH_FLAG_PATH VITA_DATA_DIR "/benchmark.txt"
#define VITA_BENCH_DONE_PATH VITA_DATA_DIR "/benchmark.done.txt"

namespace {
volatile int benchActive;
volatile int benchFrameRecording;
volatile unsigned int benchFrameCount;
unsigned int benchFrameUs[16384]; /* 75 s flight at 60 fps is 4500; room to spare */
volatile int benchLimiterUncapped;
}  // namespace

namespace {
/* 1 = flag existed and was consumed, 0 = no flag, -1 = flag exists but
   could not be consumed */
int BenchConsumeFlagFile()
{
    SceUID fd = sceIoOpen(VITA_BENCH_FLAG_PATH, SCE_O_RDONLY, 0777);
    if (fd < 0)
        return 0;
    sceIoClose(fd);
    /* sceIoRename does not replace: clear the previous .done first */
    sceIoRemove(VITA_BENCH_DONE_PATH);
    return sceIoRename(VITA_BENCH_FLAG_PATH, VITA_BENCH_DONE_PATH) < 0 ? -1 : 1;
}
}  // namespace

extern "C" void VitaBenchCheckFlag()
{
    int consumed = BenchConsumeFlagFile();
    if (consumed == 0) {
        VitaLog("bench: sem %s, abertura normal (gameplay identico a 81; "
                "benchmark pelo item Benchmark do menu)",
                VITA_BENCH_FLAG_PATH);
        return;
    }
    if (consumed < 0) {
        VitaLogCritical("bench: %s existe mas nao deu p/ consumir (rename falhou); "
                        "benchmark NAO roda sozinho, abertura normal (menu continua valendo)",
                        VITA_BENCH_FLAG_PATH);
        return;
    }
    __atomic_store_n(&benchActive, 1, __ATOMIC_RELEASE);
    VitaLogCritical("bench: flag consumida (%s -> %s), benchmark armado p/ esta abertura; "
                    "novo jogo descartavel, save/pausa/sa.ini bloqueados, abort Select+Start segurado",
                    VITA_BENCH_FLAG_PATH, VITA_BENCH_DONE_PATH);
}

extern "C" int VitaBenchArmFromMenu()
{
    if (__atomic_load_n(&benchActive, __ATOMIC_ACQUIRE)) {
        VitaLogCritical("bench: menu pediu benchmark mas ja estava armado; ignorado");
        return 0;
    }
    /* a benchmark.txt left around (created mid-session, or one the boot
       could not consume) must not make the next boot repeat the route */
    int consumed = BenchConsumeFlagFile();
    __atomic_store_n(&benchActive, 1, __ATOMIC_RELEASE);
    VitaLogCritical("bench: armado pelo menu (item Benchmark)%s; novo jogo descartavel, "
                    "save/pausa/sa.ini bloqueados, abort Select+Start segurado",
                    consumed == 1 ? ", benchmark.txt consumido junto" :
                    consumed < 0 ? ", benchmark.txt existe e nao deu p/ consumir (apagar na mao)" : "");
    return 1;
}

extern "C" int VitaBenchActive()
{
    return __atomic_load_n(&benchActive, __ATOMIC_ACQUIRE);
}

extern "C" void VitaBenchSetLimiterUncapped(int uncapped)
{
    __atomic_store_n(&benchLimiterUncapped, uncapped ? 1 : 0, __ATOMIC_RELEASE);
}

extern "C" int VitaBenchLimiterUncapped()
{
    return __atomic_load_n(&benchLimiterUncapped, __ATOMIC_ACQUIRE);
}

extern "C" int VitaBenchAbortHeld()
{
    SceCtrlData ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    if (sceCtrlPeekBufferPositive(0, &ctrl, 1) < 0)
        return 0;
    return (ctrl.buttons & (SCE_CTRL_SELECT | SCE_CTRL_START)) ==
           (SCE_CTRL_SELECT | SCE_CTRL_START);
}

extern "C" void VitaBenchTakeSnapshot(VitaBenchSnapshot *out)
{
    memset(out, 0, sizeof(*out));
    out->nowUs = sceKernelGetProcessTimeWide();
    for (int i = 0; i < VP_SECTION_COUNT; i++)
        out->perf[i] = __atomic_load_n(&perfUs[i], __ATOMIC_RELAXED);
    for (int i = 0; i < VT_COUNTER_COUNT; i++)
        out->counters[i] = __atomic_load_n(&traceCounters[i], __ATOMIC_RELAXED);
    out->audioTicks = VitaAudio81Ticks;
    out->audioCmds = VitaAudio81Cmds;
    out->audioCoalesced = VitaAudio81Coalesced;
    out->audioSvcUs = VitaAudio81SvcUs;
    out->audioSvcN = VitaAudio81SvcN;
    out->audioMask = VitaAudio81Mask;
    out->queueCmds = queueCmdsPtr ? __atomic_load_n(queueCmdsPtr, __ATOMIC_RELAXED) : 0;
    out->queueBytes = queueBytesPtr ? __atomic_load_n(queueBytesPtr, __ATOMIC_RELAXED) : 0;
    out->queuePublishes = queuePublishesPtr ? __atomic_load_n(queuePublishesPtr, __ATOMIC_RELAXED) : 0;
    TraceMemory mem = TraceSnapshotMemory();
    out->heapUsedKb = mem.heapUsedKb;
    out->heapFreeKb = mem.heapFreeKb;
    out->userFreeKb = mem.userFreeKb;
    out->cdramFreeKb = mem.cdramFreeKb;
    out->clockArm = scePowerGetArmClockFrequency();
    out->clockBus = scePowerGetBusClockFrequency();
    out->clockGpu = scePowerGetGpuClockFrequency();
    out->clockXbar = scePowerGetGpuXbarClockFrequency();
}

/* frame times from the swap (render thread), read back on the main
   thread after recording stops; the count is atomic and entries are
   written before the count moves, so a copy never reads a torn slot
   that the count claims */
extern "C" void VitaBenchFrameRecordStart()
{
    __atomic_store_n(&benchFrameCount, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&benchFrameRecording, 1, __ATOMIC_RELEASE);
}

extern "C" void VitaBenchFrameRecordStop()
{
    __atomic_store_n(&benchFrameRecording, 0, __ATOMIC_RELEASE);
}

extern "C" void VitaBenchFrameTimeUs(unsigned int microseconds)
{
    if (!__atomic_load_n(&benchFrameRecording, __ATOMIC_ACQUIRE))
        return;
    /* one producer (the swap): write the slot first, then publish it
       by moving the count, so the main thread's copy after Stop can
       never read a claimed-but-unwritten entry */
    unsigned int index = __atomic_load_n(&benchFrameCount, __ATOMIC_RELAXED);
    if (index >= sizeof(benchFrameUs) / sizeof(benchFrameUs[0]))
        return;
    benchFrameUs[index] = microseconds;
    __atomic_store_n(&benchFrameCount, index + 1, __ATOMIC_RELEASE);
}

extern "C" int VitaBenchFrameCopy(unsigned int *out, int maxOut)
{
    unsigned int count = __atomic_load_n(&benchFrameCount, __ATOMIC_ACQUIRE);
    unsigned int capacity = sizeof(benchFrameUs) / sizeof(benchFrameUs[0]);
    if (count > capacity)
        count = capacity;
    if ((int)count > maxOut)
        count = (unsigned int)maxOut;
    for (unsigned int i = 0; i < count; i++)
        out[i] = benchFrameUs[i];
    return (int)count;
}
#endif /* GTASA_VITA_BENCHMARK */
