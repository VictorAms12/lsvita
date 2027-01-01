/* Comfort batch (Victor, 2026-12-26): touch mode, camera sensitivity
   and dead zone, battery/clock in pause, continue, camera shake and
   motion blur switches, save backup/restore, pause on resume,
   autosave and the mission-start snapshot behind Restart Mission.
   Settings live in sa.ini under [Port] Vita* names (PortSettings);
   every option is toggleable from the Conforto menu page and logs as
   "comfort:" lines. Defaults keep the previous behaviour except the
   features he asked for outright (battery/clock, backup, suspend
   pause, autosave), which default on with their own off switch.
   Autosave/snapshot write only their own dedicated slots
   (GTASAsf100.b / GTASAsf101.b) through GenericSave directly,
   bypassing DoGameSpecificStuffBeforeSave: a comfort save must not
   pass six hours, clear the wanted level or end a gang war. */
#include "../linux/platform/platform.h"
#include "vita_posix.h"

#include "Core/Camera.h"
#include "Core/Game.h"
#include "Core/Pad.h"
#include "Core/player.h"
#include "Core/ModelIds.h"
#include "Vehicles/Vehicle.h"
#include "Core/World.h"
#include "Core/Timer.h"
#include "Animation/CutsceneMgr.h"
#include "Control/entryexits.h"
#include "Control/script.h"
#include "FrontEnd/Frontend.h"
#include "FrontEnd/Radar.h"
#include "Peds/PlayerPed.h"
#include "Renderer/Streaming.h"
#include "SaveLoad/GenericGameStorage.h"
#include "SaveLoad/pcsave.h"
#include "win/GameState.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>

#include <psp2/appmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <malloc.h>
#include <psp2/rtc.h>
#include <psp2/touch.h>

namespace {

struct Setting {
    const char *name;
    int value;
    int fallback;
    int low;
    int high;
    int step;
    bool loaded;
};

Setting gSettings[] = {
    {"VitaTouchMode", VITA_TOUCH_BACK, VITA_TOUCH_BACK, 0, 3, 1, false},
    {"VitaCamSensitivity", 100, 100, 40, 200, 10, false},
    {"VitaDeadZone", 16, 16, 4, 40, 2, false},
    {"VitaBatteryClock", 1, 1, 0, 1, 1, false},
    {"VitaShake", 0, 0, 0, 2, 1, false},
    {"VitaMotionBlur", 1, 1, 0, 1, 1, false},
    {"VitaSaveBackup", 1, 1, 0, 1, 1, false},
    {"VitaSuspendPause", 1, 1, 0, 1, 1, false},
    {"VitaAutosave", 1, 1, 0, 1, 1, false},
    /* comfort pack 2: every default is the previous behaviour */
    {"VitaFpsCounter", 0, 0, 0, 1, 1, false},
    {"VitaAimAssist", 0, 0, 0, 3, 1, false},
    {"VitaHudOpacity", 100, 100, 10, 100, 10, false},
    {"VitaRadarOpacity", 100, 100, 10, 100, 10, false},
    {"VitaLightTraffic", 0, 0, 0, 1, 1, false},
    /* build 95: logs on by default, Debug toggle */
    {"VitaLogs", 1, 1, 0, 1, 1, false}, /* 0 off 1 on; valor 2 da 97 antiga cai no padrao ligado */
    {"VitaDebugMode", 0, 0, 0, 1, 1, false}, /* 0 normal 1 longo */
    {"VitaGroupDrawLast", 0, 0, 0, 1, 1, false}, /* build 99: agrupamento draw-last, desligado ate provar ganho */
};

int Get(int index)
{
    Setting &s = gSettings[index];
    if (!s.loaded) {
        s.loaded = true;
        int value;
        if (PortSettingsGetInt("GTA:San Andreas", s.name, &value) && value >= s.low && value <= s.high)
            s.value = value;
        else
            s.value = s.fallback;
        VitaLog("comfort: %s=%d", s.name, s.value);
    }
    return s.value;
}

bool BenchActive()
{
#if defined(GTASA_VITA_BENCHMARK)
    return VitaBenchActive() != 0;
#else
    return false;
#endif
}

/* ---- save files (sceIo, real paths under the user folder) ---- */
void SlotPath(int slot, const char *suffix, char *out, unsigned size)
{
    snprintf(out, size, "%s/GTASAsf%d.b%s", VITA_USER_DIR, slot + 1, suffix);
}

bool CopyFile(const char *from, const char *to)
{
    SceUID in = sceIoOpen(from, SCE_O_RDONLY, 0);
    if (in < 0)
        return false;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", to);
    SceUID out = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (out < 0) {
        sceIoClose(in);
        return false;
    }
    static char buffer[16384];
    bool ok = true;
    for (;;) {
        int read = sceIoRead(in, buffer, sizeof(buffer));
        if (read < 0) { ok = false; break; }
        if (read == 0)
            break;
        if (sceIoWrite(out, buffer, read) != read) { ok = false; break; }
    }
    sceIoClose(in);
    sceIoClose(out);
    if (!ok) {
        sceIoRemove(tmp);
        return false;
    }
    sceIoRemove(to);
    return sceIoRename(tmp, to) >= 0;
}

bool FileExists(const char *path)
{
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0)
        return false;
    sceIoClose(fd);
    return true;
}

const int kAutosaveSlot = 99;   /* GTASAsf100.b */
const int kSnapshotSlot = 100;  /* GTASAsf101.b */

bool ComfortSave(int slot, const char *why, bool backup = true)
{
    if (BenchActive())
        return false;
    if (backup)
        VitaComfortBackupSlotFile(slot);
    CGenericGameStorage::MakeValidSaveName(slot);
    bool ok = CGenericGameStorage::GenericSave(0);
    VitaLog("comfort: %s slot=%d area=%d resultado=%d", why, slot + 1, CGame::currArea, ok ? 1 : 0);
    return ok;
}

bool PlayerSafeToSave()
{
    if (FrontEndMenuManager.m_field5c)  /* pause menu open */
        return false;
    if (TheCamera.m_WideScreenOn)  /* cutscene framing */
        return false;
    if (CPad::GetPad(0)->DisablePlayerControls != 0)
        return false;
    CPed *ped = FindPlayerPed();
    if (!ped || ped->m_nHealth <= 0.0f)
        return false;
    /* Crash 2026-12-26 (crash-area-guard, dump psp2core-1798339425):
       the save format only stores the player ped on foot
       (CPools::SavePedPool skips bInVehicle, and the player's vehicle
       is not saved either), an invariant the original save points
       guarantee. An autosave/candidate taken in a vehicle therefore
       loads with no player ped at all: $PLAYER_ACTOR (handle 257)
       is invalid and the first script opcodes after load crash
       (GET_CHAR_AREA_VISIBLE, then IS_CHAR_IN_ANY_TRAIN). Defer
       comfort saves until the player is on foot again. */
    if (ped->m_nPedFlags.bInVehicle)
        return false;
    /* Limbo 2026-12-28 (build 82, log_93_60iy: CONTINUAR slot 100
       loaded and ran at 30 FPS with 1-2 visible entities, ~52
       draws/frame and the player in an empty void): a comfort save
       taken mid-transition can store a player position/area pair
       the original save points never produce -- currArea, the ped
       area code and the interior IPLs disagree, so the world
       around the player is filtered out. The interior-entry and
       mission-passed triggers fire seconds after exactly the
       moments transitions, fades and cutscenes happen, so defer
       until the world is settled and self-consistent again. */
    if (CEntryExitManager::WeAreInInteriorTransition())
        return false;
    if (CCutsceneMgr::IsCutsceneProcessing())
        return false;
    if (TheCamera.m_bFading)
        return false;
    if (ped->m_nPedFlags.bIsInTheAir || ped->m_nPedFlags.bIsLanding)
        return false;
    if (ped->GetAreaCode() != CGame::currArea && ped->GetAreaCode() != AREA_CODE_ALL)
        return false;
    const CVector &pos = ped->GetPosition();
    if (!(pos.x > -4000.0f && pos.x < 4000.0f && pos.y > -4000.0f && pos.y < 4000.0f))
        return false;
    /* interior coordinates sit far above the main map; on the main
       map a z like that is the void, not a place */
    if (CGame::currArea == AREA_MAIN_MAP && (pos.z > 400.0f || pos.z < -100.0f))
        return false;
    return true;
}

bool gMissionSnapshotReady = false;
/* after a load, the first pre-mission candidate waits: in the
   2026-12-28 limbo log it overwrote slot 101 with the limbo state
   itself one frame after the restart */
unsigned long long gCandidateNotBeforeUs = 0;

}  // namespace

extern "C" int VitaComfortTouchMode(void) { return Get(VITA_COMFORT_TOUCH); }
extern "C" int VitaComfortPlayerInHydra(void)
{
    CVehicle *vehicle = FindPlayerVehicle();
    return vehicle && vehicle->GetModelIndex() == MODEL_HYDRA ? 1 : 0;
}
extern "C" int VitaComfortDeadZone(void) { return Get(VITA_COMFORT_DEADZONE); }
extern "C" int VitaComfortCamSensitivity(void) { return Get(VITA_COMFORT_SENS); }
extern "C" int VitaComfortBatteryClock(void) { return Get(VITA_COMFORT_BATTERY); }
extern "C" int VitaComfortShake(void) { return Get(VITA_COMFORT_SHAKE); }
extern "C" int VitaComfortMotionBlur(void) { return Get(VITA_COMFORT_BLUR); }
extern "C" int VitaComfortSaveBackup(void) { return Get(VITA_COMFORT_BACKUP); }
extern "C" int VitaComfortSuspendPause(void) { return Get(VITA_COMFORT_SUSPEND); }
extern "C" int VitaComfortAutosave(void) { return Get(VITA_COMFORT_AUTOSAVE); }
extern "C" int VitaComfortFpsCounter(void) { return Get(VITA_COMFORT_FPS); }
extern "C" int VitaComfortAimAssist(void) { return Get(VITA_COMFORT_AIM); }
extern "C" int VitaComfortHudOpacity(void) { return Get(VITA_COMFORT_HUD_OPACITY); }
extern "C" int VitaComfortRadarOpacity(void) { return Get(VITA_COMFORT_RADAR_OPACITY); }
extern "C" int VitaComfortLightTraffic(void) { return Get(VITA_COMFORT_LIGHT_TRAFFIC); }
extern "C" int VitaComfortLogs(void)
{
    int value = Get(VITA_COMFORT_LOGS);
    VitaLogSetEnabled(value);
    return value;
}
extern "C" int VitaComfortDebugMode(void)
{
    int value = Get(VITA_COMFORT_DEBUG_MODE);
    VitaDebugSetMode(value);
    return value;
}
extern "C" int VitaComfortGroupDrawLast(void)
{
    /* build 99 corrigida (Victor 2027-01-01): sem item no menu Debug
       e agrupamento desligado internamente, ignorando valor salvo
       no sa.ini -- nao provou ganho no log da 98 */
    VitaGroupDrawLastSet(0);
    return 0;
}

namespace {
void StepSetting(int index, int dir, bool clamp)
{
    if (index < 0 || index >= (int)(sizeof(gSettings) / sizeof(gSettings[0])))
        return;
    Setting &s = gSettings[index];
    Get(index);
    int value = s.value + dir * s.step;
    if (clamp) {
        if (value > s.high)
            value = s.high;
        if (value < s.low)
            value = s.low;
    } else {
        if (value > s.high)
            value = s.low;
        if (value < s.low)
            value = s.high;
    }
    s.value = value;
    PortSettingsSetInt("GTA:San Andreas", s.name, s.value);
    if (index == VITA_COMFORT_LOGS)
        VitaLogSetEnabled(s.value);
    if (index == VITA_COMFORT_DEBUG_MODE)
        VitaDebugSetMode(s.value);
    if (index == VITA_COMFORT_GROUP_DL)
        VitaGroupDrawLastSet(s.value);
    VitaLog("comfort: %s=%d (menu)", s.name, s.value);
}
}  // namespace

extern "C" void VitaComfortStep(int index, int dir) { StepSetting(index, dir, false); }
extern "C" void VitaComfortStepClamp(int index, int dir) { StepSetting(index, dir, true); }

/* ---- FPS counter (pack 2): swap-to-swap moving average ----
   Fed from PortWindowSwap on the render thread, read on the main
   thread for the draw: plain floats, a torn read is one frame of a
   slightly wrong number, never a freeze. Intervals over a second
   (suspend, loading, screenshot readback) are dropped so the average
   is gameplay, not the pause. */
namespace {
volatile float gFrameMsEma = 0.0f;
/* build 95 stats overlay: last intervals for current/worst-recent */
volatile float gFrameMsLast = 0.0f;
volatile float gFrameRing[120];
volatile int gFrameRingPos = 0;
volatile int gAlphaScale = 255;
volatile int gScreenshotCountdown = -1;  /* swaps left, -1 = none */
}  // namespace

extern "C" void VitaComfortFrameTimeUs(unsigned int microseconds)
{
    if (microseconds == 0 || microseconds > 1000000u)
        return;
    float ms = microseconds / 1000.0f;
    float ema = gFrameMsEma;
    gFrameMsEma = ema <= 0.0f ? ms : ema + (ms - ema) * 0.05f;
    gFrameMsLast = ms;
    gFrameRing[gFrameRingPos] = ms;
    gFrameRingPos = (gFrameRingPos + 1) % 120;
}

extern "C" int VitaComfortFpsText(char *out, unsigned size)
{
    if (!out || size < 24 || BenchActive())
        return 0;
    float ms = gFrameMsEma;
    if (ms <= 0.0f)
        snprintf(out, size, "-- FPS");
    else
        snprintf(out, size, "%.0f FPS %.1f ms", 1000.0f / ms, (double)ms);
    return 1;
}


/* ---- build 95: stats overlay (same Debug toggle, off by default) ----
   Text is rebuilt at most twice a second into a static cache; the
   per-frame cost when on is drawing ~8 short lines, when off zero.
   Section times are the existing perf accumulators diffed over the
   window and divided by frames presented in it. Main-thread CPU is
   real (sceKernelGetThreadInfo runClocks delta over wall time, with
   the last core it ran on). There is no public per-core or GPU
   percentage on the Vita: the graphics thread figure is an estimate
   from its measured sleep, and GPU load is labelled unavailable
   with the render-queue wait as the honest proxy. Memory, clocks
   and battery are direct system reads. */
namespace {
char gStatsCache[768];
unsigned long long gStatsBuiltUs = 0;
unsigned int gStatsPrevUs[VP_SECTION_COUNT];
int gStatsPrevFrames = 0, gStatsPrevDraws = 0;
unsigned long long gStatsPrevWallUs = 0, gStatsPrevRunClocks = 0;
bool gStatsPrimed = false;

float SectionMsPerFrame(int section, int frames)
{
    unsigned int now = VitaPerfSectionUsTotal(section);
    unsigned int delta = now - gStatsPrevUs[section];
    gStatsPrevUs[section] = now;
    return frames > 0 ? (float)delta / 1000.0f / (float)frames : 0.0f;
}
}  // namespace

extern "C" int VitaComfortStatsText(char *out, unsigned size)
{
    if (!out || size < 64 || BenchActive())
        return 0;
    unsigned long long nowUs = sceKernelGetProcessTimeWide();
    if (gStatsCache[0] && nowUs - gStatsBuiltUs < 500000ull) {
        snprintf(out, size, "%s", gStatsCache);
        return 1;
    }
    int framesNow = VitaTraceCounterValue(VT_FRAME);
    int drawsNow = VitaTraceCounterValue(VT_DRAW);
    int frames = framesNow - gStatsPrevFrames;
    int draws = drawsNow - gStatsPrevDraws;
    float logic = SectionMsPerFrame(VP_LOGIC, frames);
    float stream = SectionMsPerFrame(VP_STREAM, frames);
    float drawGross = SectionMsPerFrame(VP_DRAW, frames);
    float rqWait = SectionMsPerFrame(VP_RQWAIT, frames);
    float limitWait = SectionMsPerFrame(VP_LIMITWAIT, frames);
    float transp = SectionMsPerFrame(VP_TRANSP, frames);
    float gfxSleep = SectionMsPerFrame(VP_GFXSLEEP, frames);
    /* drain the rest so the next window starts clean */
    for (int i = 0; i < VP_SECTION_COUNT; i++)
        gStatsPrevUs[i] = VitaPerfSectionUsTotal(i);
    float drawNet = drawGross > rqWait ? drawGross - rqWait : 0.0f;
    float wait = rqWait + limitWait;

    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    int cpuMain = -1, cpuCore = -1;
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) == 0) {
        cpuCore = info.lastExecutedCpuId;
        unsigned long long run = (unsigned long long)info.runClocks;
        if (gStatsPrimed && nowUs > gStatsPrevWallUs && run >= gStatsPrevRunClocks) {
            cpuMain = (int)((run - gStatsPrevRunClocks) * 100ull /
                            (nowUs - gStatsPrevWallUs));
            if (cpuMain > 100)
                cpuMain = 100;
        }
        gStatsPrevRunClocks = run;
    }
    gStatsPrevWallUs = nowUs;
    gStatsPrevFrames = framesNow;
    gStatsPrevDraws = drawsNow;
    gStatsPrimed = true;

    float ema = gFrameMsEma;
    float worst = 0.0f;
    for (int i = 0; i < 120; i++)
        if (gFrameRing[i] > worst)
            worst = gFrameRing[i];
    float gfxBusy = ema > 0.0f ? 100.0f * (1.0f - gfxSleep / ema) : 0.0f;
    if (gfxBusy < 0.0f) gfxBusy = 0.0f;
    if (gfxBusy > 100.0f) gfxBusy = 100.0f;

    struct mallinfo heap = mallinfo();
    SceKernelFreeMemorySizeInfo freeInfo;
    memset(&freeInfo, 0, sizeof(freeInfo));
    freeInfo.size = (int)sizeof(freeInfo);
    int memRc = sceKernelGetFreeMemorySize(&freeInfo);
    int battery = scePowerGetBatteryLifePercent();

    char cpuText[48];
    if (cpuMain >= 0)
        snprintf(cpuText, sizeof(cpuText), "CPU principal %d%% (nucleo %d)", cpuMain, cpuCore);
    else
        snprintf(cpuText, sizeof(cpuText), "CPU principal --%% (medindo)");

    snprintf(gStatsCache, sizeof(gStatsCache),
             "%.0f FPS  frame %.1f/%.1f ms  pior %.1f ms\n"
             "desenho %.1f ms (transp %.1f)  logica %.1f  stream %.1f\n"
             "espera %.1f ms (fila %.1f)  draws %d/quadro\n"
             "%s  thread grafica ~%.0f%% est.\n"
             "GPU %% indisponivel (sem API)  fila=proxy acima\n"
             "heap %u/%u MB usado/livre  CDRAM livre %d MB  user %d MB\n"
             "clock ARM %d BUS %d GPU %d XBAR %d MHz  bateria %d%%%s",
             ema > 0.0f ? 1000.0f / ema : 0.0f, (double)gFrameMsLast,
             (double)ema, (double)worst,
             (double)drawNet, (double)transp, (double)logic, (double)stream,
             (double)wait, (double)rqWait,
             frames > 0 ? draws / frames : 0,
             cpuText, (double)gfxBusy,
             (unsigned)(heap.uordblks / 1048576), (unsigned)(heap.fordblks / 1048576),
             memRc == 0 ? freeInfo.size_cdram / 1048576 : -1,
             memRc == 0 ? freeInfo.size_user / 1048576 : -1,
             scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
             scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency(),
             battery, scePowerIsBatteryCharging() ? "+" : "");
    gStatsBuiltUs = nowUs;
    snprintf(out, size, "%s", gStatsCache);
    return 1;
}

extern "C" void VitaComfortStatsReset(void)
{
    for (int i = 0; i < 120; i++)
        gFrameRing[i] = 0.0f;
    gFrameMsEma = 0.0f;
    gFrameMsLast = 0.0f;
    gStatsCache[0] = '\0';
    gStatsBuiltUs = 0;
    gStatsPrimed = false;
    VitaLog("comfort: estatisticas resetadas pelo menu Debug");
}

extern "C" void VitaComfortLogMarker(void)
{
    VitaLogCritical("mark: MARCADOR MANUAL do Victor (menu Debug)");
}

extern "C" void VitaComfortSetAlphaScale(int scale)
{
    if (scale < 0)
        scale = 0;
    if (scale > 255)
        scale = 255;
    gAlphaScale = scale;
}

extern "C" int VitaComfortAlphaScale(void) { return gAlphaScale; }

extern "C" float VitaComfortTrafficFactor(void)
{
    if (BenchActive())
        return 1.0f;
    return VitaComfortLightTraffic() ? 0.6f : 1.0f;
}

/* ---- screenshot (pack 2): PNG encode off the critical path ----
   The capture itself (glReadPixels after a flush/finish, in
   window_vita.cpp) hitches one frame; the encode and the file write
   run here on a short-lived thread so the game does not wait for
   zlib or the memory card. One screenshot at a time: a second
   request while one encodes is logged and dropped. */
namespace {

struct ShotJob {
    unsigned char *pixels;  /* RGBA, GL order (bottom row first) */
    int width;
    int height;
    char path[256];
};

volatile int gShotBusy = 0;

/* the game's own zlib (thirdparty 1.1.3, linked for libpng): its
   trimmed tree has deflate/crc32 but no compress.c, so the PNG IDAT
   goes through deflate directly */
#include "../../thirdparty/zlib-1.1.3/zlib.h"

void Put32(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

bool WriteChunk(SceUID fd, const char *type, const unsigned char *data, unsigned int len)
{
    unsigned char head[8];
    Put32(head, len);
    memcpy(head + 4, type, 4);
    if (sceIoWrite(fd, head, 8) != 8)
        return false;
    if (len && sceIoWrite(fd, data, len) != (int)len)
        return false;
    unsigned long crc = crc32(0, (const unsigned char *)type, 4);
    if (len)
        crc = crc32(crc, data, len);
    unsigned char tail[4];
    Put32(tail, (unsigned int)crc);
    return sceIoWrite(fd, tail, 4) == 4;
}

void *ShotEncodeThread(void *arg)
{
    ShotJob *job = (ShotJob *)arg;
    unsigned long long startedUs = sceKernelGetProcessTimeWide();
    bool ok = false;
    /* scanlines top-down RGB with a filter byte, from the GL-order
       RGBA capture */
    unsigned int rowBytes = (unsigned int)job->width * 3 + 1;
    unsigned long rawLen = (unsigned long)rowBytes * (unsigned int)job->height;
    unsigned char *raw = (unsigned char *)malloc(rawLen);
    unsigned char *comp = NULL;
    if (raw) {
        for (int y = 0; y < job->height; y++) {
            const unsigned char *src =
                job->pixels + (size_t)(job->height - 1 - y) * (size_t)job->width * 4;
            unsigned char *dst = raw + (size_t)y * rowBytes;
            dst[0] = 0;
            for (int x = 0; x < job->width; x++) {
                dst[1 + x * 3] = src[x * 4];
                dst[2 + x * 3] = src[x * 4 + 1];
                dst[3 + x * 3] = src[x * 4 + 2];
            }
        }
        unsigned long compCap = rawLen + rawLen / 8 + 64;
        unsigned long compLen = 0;
        comp = (unsigned char *)malloc(compCap);
        if (comp) {
            z_stream stream;
            memset(&stream, 0, sizeof(stream));
            if (deflateInit(&stream, 6) == Z_OK) {
                stream.next_in = raw;
                stream.avail_in = (uInt)rawLen;
                stream.next_out = comp;
                stream.avail_out = (uInt)compCap;
                if (deflate(&stream, Z_FINISH) == Z_STREAM_END)
                    compLen = stream.total_out;
                deflateEnd(&stream);
            }
        }
        if (compLen) {
            sceIoMkdir(VITA_DATA_DIR "/screenshots", 0777);
            SceUID fd = sceIoOpen(job->path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            if (fd >= 0) {
                static const unsigned char signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
                unsigned char ihdr[13];
                Put32(ihdr, (unsigned int)job->width);
                Put32(ihdr + 4, (unsigned int)job->height);
                ihdr[8] = 8;  /* bit depth */
                ihdr[9] = 2;  /* colour type RGB */
                ihdr[10] = ihdr[11] = ihdr[12] = 0;
                ok = sceIoWrite(fd, signature, 8) == 8 &&
                     WriteChunk(fd, "IHDR", ihdr, 13) &&
                     WriteChunk(fd, "IDAT", comp, (unsigned int)compLen) &&
                     WriteChunk(fd, "IEND", NULL, 0);
                sceIoClose(fd);
                if (!ok)
                    sceIoRemove(job->path);
            }
        }
    }
    VitaLog("comfort: screenshot %s resultado=%d encode=%llums", job->path, ok ? 1 : 0,
            (sceKernelGetProcessTimeWide() - startedUs) / 1000ull);
    free(raw);
    free(comp);
    free(job->pixels);
    free(job);
    gShotBusy = 0;
    return NULL;
}

}  // namespace

extern "C" void VitaComfortScreenshotRequest(void)
{
    if (BenchActive()) {
        VitaLog("comfort: screenshot ignorado (benchmark ativo)");
        return;
    }
    if (gShotBusy || gScreenshotCountdown >= 0) {
        VitaLog("comfort: screenshot ja em andamento, ignorado");
        return;
    }
    /* ~20 presented frames: the pause menu is gone and the world is
       back on screen before the capture swap */
    gScreenshotCountdown = 20;
    VitaLog("comfort: screenshot pedido, capturando apos fechar o pause");
}

extern "C" int VitaComfortScreenshotDue(void)
{
    int countdown = gScreenshotCountdown;
    if (countdown < 0)
        return 0;
    if (countdown > 0) {
        gScreenshotCountdown = countdown - 1;
        return 0;
    }
    gScreenshotCountdown = -1;
    return 1;
}

extern "C" void VitaComfortScreenshotSubmit(unsigned char *pixels, int width, int height)
{
    if (!pixels || width <= 0 || height <= 0) {
        free(pixels);
        VitaLog("comfort: screenshot sem pixels, descartado");
        return;
    }
    ShotJob *job = (ShotJob *)malloc(sizeof(ShotJob));
    if (!job) {
        free(pixels);
        VitaLog("comfort: screenshot sem memoria, descartado");
        return;
    }
    job->pixels = pixels;
    job->width = width;
    job->height = height;
    SceDateTime time;
    memset(&time, 0, sizeof(time));
    sceRtcGetCurrentClockLocalTime(&time);
    snprintf(job->path, sizeof(job->path), "%s/screenshots/LSVita-%04d%02d%02d-%02d%02d%02d.png",
             VITA_DATA_DIR, time.year, time.month, time.day, time.hour, time.minute, time.second);
    gShotBusy = 1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, ShotEncodeThread, job) != 0) {
        VitaLog("comfort: screenshot sem thread, codificando na hora");
        ShotEncodeThread(job);
        return;
    }
    pthread_detach(thread);
}

extern "C" int VitaComfortBatteryClockText(char *out, unsigned size)
{
    if (!VitaComfortBatteryClock() || !out || size < 16)
        return 0;
    SceDateTime time;
    memset(&time, 0, sizeof(time));
    sceRtcGetCurrentClockLocalTime(&time);
    int battery = scePowerGetBatteryLifePercent();
    if (battery < 0)
        battery = 0;
    if (battery > 100)
        battery = 100;
    /* percentage first: the battery icon is drawn immediately left
       of this text, so it sits beside the percentage, with the
       clock separated after it (Victor, 2026-12-26) */
    snprintf(out, size, "%d%%%s  %02d:%02d", battery,
             scePowerIsBatteryCharging() ? "+" : "", time.hour, time.minute);
    return 1;
}

/* Menu touch sampling (defined with VitaComfortMenuTouchPoll at the
   end of this file): every main-loop pass, menu open or not, so the
   gesture's start is always attributed to gameplay or to the menu */
static void MenuTouchSample();

/* Pause on resume: the SDK exposes only the ON_RESUME system event,
   so the pause opens on the first main-loop pass after returning,
   before that frame's gameplay runs. */
extern "C" void VitaComfortMainLoopTick(unsigned int gameState)
{
    MenuTouchSample();
    /* every comfort option in the log at boot (pack 2), not only the
       ones a menu or a subsystem happens to read first */
    static bool loggedSettings = false;
    if (!loggedSettings) {
        loggedSettings = true;
        for (unsigned i = 0; i < sizeof(gSettings) / sizeof(gSettings[0]); i++)
            Get((int)i);
        VitaComfortLogs();  /* apply the saved logs toggle */
        VitaComfortDebugMode();  /* apply the saved debug mode */
        VitaComfortGroupDrawLast();  /* apply the saved draw-last grouping toggle (default off) */
    }
    SceAppMgrSystemEvent event;
    memset(&event, 0, sizeof(event));
    while (sceAppMgrReceiveSystemEvent(&event) >= 0) {
        if (event.systemEvent == SCE_APPMGR_SYSTEMEVENT_ON_RESUME) {
            VitaLog("comfort: retorno de suspensao (estado=%u pausa=%d)", gameState,
                    VitaComfortSuspendPause());
            if (VitaComfortSuspendPause() && gameState == GS_PLAYING_GAME &&
                !FrontEndMenuManager.m_field5c && !BenchActive()) {
                /* SwitchMenuOnAndOff alone is a no-op without Start/
                   Escape just pressed: arm the lost-focus path
                   (m_field33, as CGame::InitAfterLostFocus does) */
                FrontEndMenuManager.m_field33 = true;
                FrontEndMenuManager.SwitchMenuOnAndOff();
                VitaLog("comfort: pausa ao suspender resultado=%d", FrontEndMenuManager.m_field5c ? 1 : 0);
            }
        }
        memset(&event, 0, sizeof(event));
    }
}

extern "C" void VitaComfortBackupSlotFile(int slot)
{
    if (!VitaComfortSaveBackup() || BenchActive())
        return;
    char from[256], to[256];
    SlotPath(slot, "", from, sizeof(from));
    SlotPath(slot, ".bak", to, sizeof(to));
    if (FileExists(from))
        VitaLog("comfort: backup do slot %d resultado=%d", slot + 1, CopyFile(from, to) ? 1 : 0);
}

extern "C" int VitaComfortRestoreNewestBackup(void)
{
    if (BenchActive())
        return 0;
    PcSaveHelper.PopulateSlotInfo();
    for (int i = 0; i < CGenericGameStorage::GetNumberOfSaves(); i++) {
        CSaveSlotInfo *save = CGenericGameStorage::GetSaveInList(i);
        if (!save)
            continue;
        char bak[256], cur[256], keep[256];
        SlotPath(save->Slot, ".bak", bak, sizeof(bak));
        if (!FileExists(bak))
            continue;
        SlotPath(save->Slot, "", cur, sizeof(cur));
        SlotPath(save->Slot, ".pre-restore.bak", keep, sizeof(keep));
        if (FileExists(cur))
            CopyFile(cur, keep);  /* the replaced save is kept too */
        bool ok = CopyFile(bak, cur);
        VitaLog("comfort: restaurar backup do slot %d resultado=%d", save->Slot + 1, ok ? 1 : 0);
        if (ok)
            PcSaveHelper.PopulateSlotInfo();
        return ok ? 1 : 0;
    }
    VitaLog("comfort: restaurar backup sem nenhum .bak");
    return 0;
}

extern "C" int VitaComfortMissionSnapshotReady(void) { return gMissionSnapshotReady ? 1 : 0; }
extern "C" int VitaComfortMissionSnapshotFileExists(void)
{
    char path[256];
    SlotPath(kSnapshotSlot, "", path, sizeof(path));
    return FileExists(path) ? 1 : 0;
}
extern "C" void VitaComfortInvalidateMissionSnapshot(void)
{
    if (gMissionSnapshotReady)
        VitaLog("comfort: candidato pre-missao invalidado por load");
    gMissionSnapshotReady = false;
    gCandidateNotBeforeUs = sceKernelGetProcessTimeWide() + 15ull * 1000 * 1000;
}

/* Limbo recovery (2026-12-28, build 82 log_93_60iy): CONTINUAR on
   the autosave loaded, ran at 30 FPS and drew ~52 draws/frame with
   1-2 visible entities -- the player restored into a void where
   position, ped area code and currArea disagree (a comfort save
   taken mid-transition; PlayerSafeToSave now refuses those, this
   rescues saves already written that way). Called at the top of
   DoGameSpecificStuffAfterSucessLoad, before LoadScene, so the
   scene streams around the recovered position. A sane save only
   gets the one diagnostic line; nothing else changes. */
extern "C" void VitaComfortRecoverLimboAfterLoad(void)
{
    CPed *ped = FindPlayerPed();
    if (!ped) {
        VitaLog("save-load: sem player ped area=%d", CGame::currArea);
        return;
    }
    const CVector pos = ped->GetPosition();
    const int pedArea = ped->GetAreaCode();
    const int currArea = CGame::currArea;
    VitaLog("save-load: pos=%.1f,%.1f,%.1f pedArea=%d currArea=%d", pos.x, pos.y, pos.z, pedArea,
            currArea);
    const bool posSane = pos.x > -4000.0f && pos.x < 4000.0f && pos.y > -4000.0f && pos.y < 4000.0f &&
                         pos.z > -100.0f && pos.z < 2000.0f;
    const bool areaMismatch = pedArea != currArea && pedArea != AREA_CODE_ALL;
    const bool interiorCoordsOnMainMap = currArea == AREA_MAIN_MAP && pos.z > 400.0f;
    if (posSane && !areaMismatch && !interiorCoordsOnMainMap)
        return;
    if (posSane && !interiorCoordsOnMainMap) {
        /* only the area codes disagree: trust currArea (it drives
           IPL/streaming visibility) and align the ped to it */
        ped->SetAreaCode((uint8)currArea);
        VitaStage("save-recovery: limbo area ped=%d curr=%d pos=%.1f,%.1f,%.1f, ped alinhado",
                  pedArea, currArea, pos.x, pos.y, pos.z);
        return;
    }
    /* interior coordinates (or nonsense) on the main map: the place
       itself is gone, put the player back on solid ground at Grove
       Street (the benchmark's proven anchor) instead of the void.
       Everything else in the save -- progress, weapons, money --
       is untouched. */
    CVector dest(2495.0f, -1675.0f, 0.0f);
    CStreaming::LoadSceneCollision(dest);
    float groundZ = CWorld::FindGroundZForCoord(dest.x, dest.y);
    dest.z = (groundZ > -100.0f ? groundZ : 13.0f) + 1.0f;
    CStreaming::LoadScene(dest);
    ped->Teleport(dest, false);
    ped->SetMoveSpeed(0.0f, 0.0f, 0.0f);
    ped->SetTurnSpeed(0.0f, 0.0f, 0.0f);
    ped->SetAreaCode(AREA_MAIN_MAP);
    CGame::currArea = AREA_MAIN_MAP;
    TheCamera.GetMatrix().SetTranslate(dest);
    VitaStage("save-recovery: limbo pos=%.1f,%.1f,%.1f pedArea=%d currArea=%d, "
              "player devolvido a Grove Street %.1f,%.1f,%.1f",
              pos.x, pos.y, pos.z, pedArea, currArea, dest.x, dest.y, dest.z);
}

/* Autosave triggers + mission snapshot, once per gameplay frame.
   Mission passed: LastMissionPassedTime changes; save after a short
   settle, only off-mission and alive. Interior: currArea changes
   into an interior. Snapshot: on-mission rising edge, saved once
   the player is alive and the frontend is closed; Restart Mission
   loads it. All writes go to the dedicated slots only. */
extern "C" void VitaComfortGameTick(void)
{
    /* build 97: posicao do CJ p/ mapeamento de cenario no log */
    if (CPed *ped = FindPlayerPed()) {
        const CVector &p = ped->GetPosition();
        VitaTraceSetPlayerPos(p.x, p.y, p.z, CGame::currArea);
    }
    if (BenchActive())
        return;
    static unsigned int lastMissionPassed = 0xffffffffu;
    static int lastArea = -1;
    static bool wasOnMission = false;
    static unsigned long long autosaveDueUs = 0;
    static unsigned long long candidateLastUs = 0;
    static float candidateX = 0, candidateY = 0, candidateZ = 0;
    static const char *autosaveWhy = "";
    unsigned long long now = sceKernelGetProcessTimeWide();

    if (lastMissionPassed == 0xffffffffu)
        lastMissionPassed = CTheScripts::LastMissionPassedTime;
    if (CTheScripts::LastMissionPassedTime != lastMissionPassed) {
        lastMissionPassed = CTheScripts::LastMissionPassedTime;
        if (VitaComfortAutosave()) {
            autosaveDueUs = now + 5ull * 1000 * 1000;
            autosaveWhy = "autosave missao concluida";
        }
    }
    if (lastArea < 0)
        lastArea = CGame::currArea;
    if (CGame::currArea != lastArea) {
        bool enteredInterior = CGame::currArea != 0 && lastArea == 0;
        lastArea = CGame::currArea;
        if (enteredInterior && VitaComfortAutosave()) {
            autosaveDueUs = now + 5ull * 1000 * 1000;
            autosaveWhy = "autosave interior";
        }
    }
    bool onMission = CTheScripts::IsPlayerOnAMission() != 0;
    if (onMission && !wasOnMission)
        VitaLog("comfort: missao comecou, candidato pre-missao pronto=%d", gMissionSnapshotReady ? 1 : 0);
    wasOnMission = onMission;

    if (autosaveDueUs && now >= autosaveDueUs && !onMission && PlayerSafeToSave()) {
        autosaveDueUs = 0;
        ComfortSave(kAutosaveSlot, autosaveWhy);
    }

    /* Pre-mission candidate instead of a mid-mission snapshot: a save
       taken 4s into a mission restored script/interior state into a
       limbo for Victor. While off-mission, on the main map, with
       controls live and no cutscene framing, refresh the dedicated
       snapshot; entering a mission freezes the last sane world state
       and Restart Mission loads that (the marker can be entered
       again). Cadence v2 (Victor, 2026-12-26: v1's 20s/>10m returned
       him to the CJ house door, the marker being seconds away):
       baseline every 6s after moving >8m; near a contact/destination
       blip (<=35m) every 2.5s after >4m, so the frozen state sits
       beside the marker; and once on stopping after >12m, the
       arrival point. Still never on-mission. */
    if (!onMission && CGame::currArea == 0 && now >= gCandidateNotBeforeUs && PlayerSafeToSave()) {
        CPed *ped = FindPlayerPed();
        const CVector &pos = ped->GetPosition();
        float dx = pos.x - candidateX, dy = pos.y - candidateY, dz = pos.z - candidateZ;
        float movedSq = dx * dx + dy * dy + dz * dz;
        /* speed from position delta, smoothed; teleport/load spikes
           are clamped away */
        static float lastX = 0, lastY = 0, speed = 0;
        static unsigned long long lastPosUs = 0, blipScanUs = 0;
        static bool nearMarker = false;
        if (lastPosUs && now > lastPosUs) {
            float dt = (now - lastPosUs) / 1000000.0f;
            float step = sqrtf((pos.x - lastX) * (pos.x - lastX) + (pos.y - lastY) * (pos.y - lastY));
            float instant = dt > 0.001f ? step / dt : 0;
            if (instant < 80.0f)
                speed = speed * 0.8f + instant * 0.2f;
        }
        lastX = pos.x;
        lastY = pos.y;
        lastPosUs = now;
        if (now >= blipScanUs) {
            blipScanUs = now + 500ull * 1000;
            nearMarker = false;
            for (int i = 0; i < NUM_RADAR_TRACES && !nearMarker; i++) {
                const sRadarTrace &blip = CRadar::ms_RadarTrace[i];
                if (blip.nBlipDisplayFlag == BLIPDISPLAY_NEITHER)
                    continue;
                if (blip.BlipType != BLIPTYPE_CONTACT && blip.BlipType != BLIPTYPE_COORDS)
                    continue;
                float bx = blip.position.x - pos.x, by = blip.position.y - pos.y;
                if (bx * bx + by * by < 35.0f * 35.0f)
                    nearMarker = true;
            }
        }
        unsigned long long sinceCandidate = candidateLastUs ? now - candidateLastUs : ~0ull;
        const char *why = NULL;
        if (!gMissionSnapshotReady && sinceCandidate > 3ull * 1000 * 1000)
            why = "candidato pre-missao (primeiro)";
        else if (nearMarker && movedSq > 16.0f && sinceCandidate > 2500ull * 1000)
            why = "candidato pre-missao (perto do marcador)";
        else if (speed < 1.5f && movedSq > 144.0f && sinceCandidate > 3ull * 1000 * 1000)
            why = "candidato pre-missao (parado)";
        else if (movedSq > 64.0f && sinceCandidate > 6ull * 1000 * 1000)
            why = "candidato pre-missao";
        if (why) {
            candidateLastUs = now;
            if (ComfortSave(kSnapshotSlot, why, false)) {
                gMissionSnapshotReady = true;
                candidateX = pos.x;
                candidateY = pos.y;
                candidateZ = pos.z;
            }
        }
    }
}

/* Battery level/charging for the pause icon (Victor asked for the
   icon beside the percentage). Returns 0 when the readout is off. */
extern "C" int VitaComfortBatteryInfo(int *percent, int *charging)
{
    if (!VitaComfortBatteryClock())
        return 0;
    int battery = scePowerGetBatteryLifePercent();
    if (battery < 0)
        battery = 0;
    if (battery > 100)
        battery = 100;
    *percent = battery;
    *charging = scePowerIsBatteryCharging() ? 1 : 0;
    return 1;
}

/* Front-panel touch for the pause map (v2, Victor 2026-12-26: the
   first version only moved the cursor lines, dragging did not pan
   and there was no zoom). One finger: drag pans the map with the
   finger (panDx/panDy are this frame's normalised movement), a tap
   (release quickly without dragging) is the waypoint gesture at
   nx/ny. Two fingers: pinchRatio is this frame's finger-distance
   ratio (1 = no change) about the midpoint nx/ny, and panning is
   suppressed so zoom does not fight the drag. */
extern "C" int VitaComfortMapTouch2(float *nx, float *ny, int *tap, float *panDx, float *panDy,
                                    float *pinchRatio)
{
    static bool wasHeld = false;
    static float startX = 0, startY = 0, lastX = 0, lastY = 0, lastPinch = 0;
    static unsigned long long downUs = 0;
    *tap = 0;
    *panDx = 0;
    *panDy = 0;
    *pinchRatio = 1.0f;
    SceTouchData data;
    memset(&data, 0, sizeof(data));
    bool held = sceTouchPeek(SCE_TOUCH_PORT_FRONT, &data, 1) >= 0 && data.reportNum > 0;
    unsigned long long now = sceKernelGetProcessTimeWide();
    if (held) {
        float x0 = data.report[0].x / 1920.0f;
        float y0 = data.report[0].y / 1088.0f;
        if (data.reportNum > 1) {
            float x1 = data.report[1].x / 1920.0f;
            float y1 = data.report[1].y / 1088.0f;
            float dx = x1 - x0, dy = y1 - y0;
            float dist = sqrtf(dx * dx + dy * dy);
            if (wasHeld && lastPinch > 0.01f && dist > 0.01f)
                *pinchRatio = dist / lastPinch;
            lastPinch = dist;
            lastX = (x0 + x1) * 0.5f;
            lastY = (y0 + y1) * 0.5f;
            if (!wasHeld) {
                startX = lastX;
                startY = lastY;
                downUs = now;
            }
            /* a pinch is never a tap */
            startX = -1.0f;
            wasHeld = true;
            *nx = lastX;
            *ny = lastY;
            return 1;
        }
        lastPinch = 0;
        if (!wasHeld) {
            startX = x0;
            startY = y0;
            downUs = now;
        } else if (startX >= 0.0f) {
            *panDx = x0 - lastX;
            *panDy = y0 - lastY;
        }
        lastX = x0;
        lastY = y0;
        wasHeld = true;
        *nx = lastX;
        *ny = lastY;
        return 1;
    }
    lastPinch = 0;
    if (wasHeld) {
        wasHeld = false;
        float dx = lastX - startX, dy = lastY - startY;
        if (startX >= 0.0f && dx * dx + dy * dy < 0.02f * 0.02f && now - downUs < 600ull * 1000) {
            *nx = lastX;
            *ny = lastY;
            *tap = 1;
            return 1;
        }
    }
    return 0;
}

/* Front-panel touch for the menus (Victor, 2026-12-26): tap a row to
   select it, tap the already selected row to confirm, drag vertically
   to move the selection / scroll long lists (the frontend decides;
   this only reports the gesture). Sampled in VitaComfortMainLoopTick,
   not in the frontend, for two safety properties the frontend alone
   cannot give: a touch that began in gameplay (holding a front corner
   for L3/R3, or a front-top corner for L2/R2) and is still down when
   the menu opens is never a menu gesture, and a touch that began in
   the menu keeps the front panel suppressed in gameplay
   (VitaComfortFrontTouchSuppressed) until it lifts, so confirming
   Resume with a finger near a corner cannot fire L3/R3 on the first
   gameplay frame. DOWN/UP queue across polls; MOVE accumulates the
   vertical movement. A second finger cancels tap and drag. */
namespace {
struct MenuTouch {
    bool held;
    bool beganInMenu;
    bool cancelled;      /* second finger: no tap, no drag */
    bool pendingDown;
    bool pendingUp;
    bool pendingTap;
    float startX, startY;
    float lastX, lastY;
    float upX, upY;
    float accumDy;       /* normalised, since the last poll */
    float maxMove;       /* layout units (640x448), for the tap test */
    unsigned long long downUs;
    bool loggedFirst;
    bool mapActive;      /* entered map screen: front touch is the map's */
};
MenuTouch gMenuTouch;
}  // namespace

static void MenuTouchSample()
{
    SceTouchData data;
    memset(&data, 0, sizeof(data));
    bool held = sceTouchPeek(SCE_TOUCH_PORT_FRONT, &data, 1) >= 0 && data.reportNum > 0;
    unsigned long long now = sceKernelGetProcessTimeWide();
    bool menuOpen = FrontEndMenuManager.m_field5c != 0;
    if (!menuOpen) {
        gMenuTouch.mapActive = false;
        /* nobody polls with the menu closed: queued events die here
           instead of confirming something when it next opens. The
           held/beganInMenu pair survives for the suppression above */
        gMenuTouch.pendingDown = false;
        gMenuTouch.pendingUp = false;
        gMenuTouch.accumDy = 0.0f;
    }
    if (held) {
        float x = data.report[0].x / 1920.0f;
        float y = data.report[0].y / 1088.0f;
        if (!gMenuTouch.held) {
            gMenuTouch.held = true;
            gMenuTouch.beganInMenu = menuOpen;
            gMenuTouch.cancelled = data.reportNum > 1;
            gMenuTouch.startX = gMenuTouch.lastX = x;
            gMenuTouch.startY = gMenuTouch.lastY = y;
            gMenuTouch.accumDy = 0.0f;
            gMenuTouch.maxMove = 0.0f;
            gMenuTouch.downUs = now;
            if (menuOpen) {
                gMenuTouch.pendingDown = true;
                if (!gMenuTouch.loggedFirst) {
                    gMenuTouch.loggedFirst = true;
                    VitaLog("comfort: toque de menu ativo (tocar seleciona, tocar no selecionado "
                            "confirma, arrastar move a selecao)");
                }
            }
        } else {
            if (data.reportNum > 1)
                gMenuTouch.cancelled = true;
            if (gMenuTouch.beganInMenu && !gMenuTouch.cancelled)
                gMenuTouch.accumDy += y - gMenuTouch.lastY;
            float dx = (x - gMenuTouch.startX) * 640.0f;
            float dy = (y - gMenuTouch.startY) * 448.0f;
            float move = sqrtf(dx * dx + dy * dy);
            if (move > gMenuTouch.maxMove)
                gMenuTouch.maxMove = move;
            gMenuTouch.lastX = x;
            gMenuTouch.lastY = y;
        }
        return;
    }
    if (gMenuTouch.held) {
        gMenuTouch.held = false;
        if (gMenuTouch.beganInMenu && menuOpen) {
            gMenuTouch.pendingUp = true;
            gMenuTouch.upX = gMenuTouch.lastX;
            gMenuTouch.upY = gMenuTouch.lastY;
            /* a tap: short, single finger, barely moved (the map
               touch's 600 ms, with the move in menu layout units) */
            gMenuTouch.pendingTap = !gMenuTouch.cancelled && gMenuTouch.maxMove < 16.0f &&
                                    now - gMenuTouch.downUs < 600ull * 1000;
        }
        gMenuTouch.beganInMenu = false;
        gMenuTouch.cancelled = false;
    }
}

extern "C" int VitaComfortMenuTouchPoll(float *nx, float *ny, float *dy, int *tap)
{
    *nx = gMenuTouch.lastX;
    *ny = gMenuTouch.lastY;
    *dy = 0.0f;
    *tap = 0;
    if (gMenuTouch.pendingDown) {
        gMenuTouch.pendingDown = false;
        *nx = gMenuTouch.startX;
        *ny = gMenuTouch.startY;
        gMenuTouch.accumDy = 0.0f;  /* movement before the select is not a drag yet */
        return VITA_MENU_TOUCH_DOWN;
    }
    if (gMenuTouch.pendingUp) {
        gMenuTouch.pendingUp = false;
        *nx = gMenuTouch.upX;
        *ny = gMenuTouch.upY;
        *tap = gMenuTouch.pendingTap ? 1 : 0;
        gMenuTouch.accumDy = 0.0f;
        return VITA_MENU_TOUCH_UP;
    }
    if (gMenuTouch.held && gMenuTouch.beganInMenu) {
        *dy = gMenuTouch.accumDy;
        gMenuTouch.accumDy = 0.0f;
        return VITA_MENU_TOUCH_MOVE;
    }
    return VITA_MENU_TOUCH_NONE;
}

extern "C" int VitaComfortFrontTouchSuppressed(void)
{
    if (gMenuTouch.mapActive)
        return 0;  /* the map's own touch, front-top L2/R2 zoom included */
    return (FrontEndMenuManager.m_field5c || (gMenuTouch.held && gMenuTouch.beganInMenu)) ? 1 : 0;
}

extern "C" void VitaComfortMenuTouchMapActive(int active)
{
    gMenuTouch.mapActive = active != 0;
}
