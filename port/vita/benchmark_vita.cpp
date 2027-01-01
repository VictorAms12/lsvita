/* The automatic benchmark route (GTASA_VITA_BENCHMARK variant of
   section 81; benchmark_vita.cpp is only compiled in that build).
   "Benchmark forte" (Victor's request, 2026-12-26: "pode ser um bench
   mais forte e tals, com trajetos, andar, talvez aviao, mais
   localidades, mais tempo"), after the first real run of the menu-fix
   variant (8/9 scenes ok, the driven freeway stretch wedged: its
   recoveries teleported the car stopped, heading north, onto a spot
   whose ground Z was 59, and it never moved again).
 *
 * Armed either from the menu's Benchmark item (main menu in the PC
 * style, Game page in the PS2 style, behind a confirmation screen) or
 * with ux0:data/gtasa-pc/benchmark.txt present at boot (consumed by
 * VitaBenchCheckFlag in vita_posix.cpp before gameplay, so it runs
 * exactly once per activation), this controller:
 *
 *   1. starts a NEW GAME exactly as the main menu's New Game does
 *      (DoSettingsBeforeStartingAGame + m_field32, WantsToLoad=false).
 *      His saves are never loaded and never written: SaveSlot,
 *      DeleteSlot, GenericSave, the save-menu script command, the
 *      pause menu and sa.ini writes are all blocked while active
 *      (guards at those call sites, same define). The game is
 *      disposable and the process quits cleanly at the end -- it
 *      never returns to the menu.
 *   2. waits for the intro to reach stable free gameplay, skipping
 *      cutscenes only through the game's own skip path. The scripted
 *      intro scenes that are not cutscenes play out; the wait is
 *      bounded and logged, and a timeout quits instead of hanging.
 *   3. runs 15 fixed scenes (about 13 minutes of scenes, 14-15 with
 *      the intro): 8 standing scenes (10 s warmup discarded + 30 s
 *      measured, slow synthetic camera orbit) including the
 *      comparable pairs of the first run (downtown dry/rain, SF
 *      dry/fog, same spot and seed), the sandstorm, the beach and
 *      Mount Chiliad; then 7 routes driven by synthetic input
 *      by the native AI (8 s warmup + 55 s measured, flight 75 s):
 *      on foot from Grove Street toward downtown, driving downtown
 *      LS into Vinewood with traffic, SF hills, the LV Strip at
 *      night, a long east-LS freeway stretch, countryside into the
 *      desert, and a Shamal flight from LS airport toward SF
 *      (airborne start, no takeoff/landing). Weather/hour frozen per
 *      scene, fixed seed, densities 1.0, wanted 0, health pinned.
 *   4. route control is the game's own AI, not synthetic stick input
 *      ("trajetos-ia", after the carro-grain run: 81 recovery lines,
 *      CJ grinding walls, the car airborne and headingless). Root
 *      causes found in that code/log: straight lines to hand-picked
 *      waypoints cross buildings; FindGroundZForCoord returns the
 *      HIGHEST surface (a casino roof at the Strip anchor, z=49.4,
 *      and bridge/roof tops at several waypoints), so ground
 *      validation rejected real road points and recoveries fell back
 *      to the previous waypoint; at the last waypoint the recovery
 *      heading was HeadingDegOf(waypoint - carPos) with the car
 *      already AT the waypoint, a near-zero vector whose direction
 *      is noise (headings 90/122/-61/-123/127/-144 in the log), and
 *      the car was relaunched at 5 m/s along it from groundZ+0.5
 *      (below its centre-of-mass-to-base distance). Now: on foot CJ
 *      gets CTaskComplexFollowNodeRoute (ped path nodes, sidewalks)
 *      to a far destination, exactly as
 *      COMMAND_TASK_FOLLOW_PATH_NODES_TO_COORD gives it; driving he
 *      gets CTaskComplexDriveToPoint (mode NORMAL: CCarAI::
 *      GetCarToGoToCoors, vehicle node route, cruise speed per
 *      scene, DRIVINGMODE_AVOIDCARS), as COMMAND_TASK_CAR_DRIVE_
 *      TO_COORD gives it -- GetCarToGoToCoors itself sets the car
 *      STATUS_PHYSICS, so the autopilot (CCarCtrl::
 *      SteerAICarWithPhysics) drives even with CJ at the wheel,
 *      while the camera still follows because he is in the vehicle;
 *      the flight sets the plane autopilot MISSION_PLANE_FLYTOCOORS
 *      + STATUS_PHYSICS (CCarCtrl::SteerAIPlaneTowardsTargetCoors).
 *      The pad is cleared on routes, so the player cannot interfere
 *      (abort stays raw sceCtrl). Ground vehicles spawn STOPPED on
 *      the nearest vehicle path node to the anchor (node coords and
 *      a heading along a link toward the destination, z = node z +
 *      centre-of-mass-to-base, PlaceOnRoadProperly), never launched.
 *      A destination reached early is extended to a second leg, not
 *      parked on. Recovery is a last resort (max 3, counted): first
 *      re-issue the native task, then reposition stopped on the
 *      nearest path node (airborne, heading at the destination, for
 *      the flight) and re-issue. If recoveries run out the scene
 *      still finishes its window and records valid/invalid by
 *      distance -- never an early travado-sem-recovery. The route
 *      task is cleared and the vehicle handed back STATUS_PLAYER at
 *      every scene end, failure, abort and watchdog.
 *   5. the frame limiter is uncapped ONLY inside each measured
 *      window (bench:limiter lines in the log; restored at the end
 *      of the window, on abort and on watchdog). Audit: the limiter
 *      is WaitForFrameLimit in osw_linux.cpp, fed by GetFrameLimit
 *      (Frontend_PC.cpp; m_PrefsFrameLimiter on = 30, the menu itself
 *      also offers 60/90/120/140/300/0 uncapped). The override makes
 *      FrameLimitInUse return 0 while measuring, so the wait is
 *      skipped and PlayFlipFlags asks for vsync+mailbox; the Vita
 *      swap (window_vita.cpp) ignores the mailbox and still waits
 *      for vblank, so the effective ceiling is the 60 Hz display.
 *      The game timestep is proportional to elapsed time
 *      (CTimer::UpdateVariables: step = ms/20, clamped), so 60 fps
 *      is a step of about 0.83 against 1.67 at 30 fps -- the same
 *      regime the PC menu's uncapped choice already runs. Warmup,
 *      intro and normal gameplay keep the player's own limiter:
 *      without arming, gameplay is identical to section 81. This
 *      exists because the first run sat at 30.0 fps with 6-23 ms of
 *      limit wait per frame in most scenes, hiding the headroom.
 *   6. logs bench:result + bench:perf per scene as the window ends
 *      (frame-time distribution from exact swap-to-swap
 *      microseconds, per-scene deltas of the monotonic perf/counter
 *      accumulators), then a bench:summary table, bench:done and a
 *      clean quit.
 *
 * Abort: hold Select+Start for ~1 s (raw sceCtrl, checked in the
 * main loop in every state). A 20-minute watchdog quits cleanly if
 * anything wedges. No FPS counter on screen, no visual cut, no
 * intro change.
 *
 * Determinism is partial and the log says so: spot, weather, hour,
 * seed, densities, destinations and cruise speeds are fixed; population
 * and traffic spawns, script ambient threads and collisions on the
 * routes still vary between runs. Per-core CPU is not measured (no
 * documented API in the local SDK headers); occupation is per thread.
 */
#include "Core/Game.h"
#include "FrontEnd/Frontend.h"
#include "Core/Pad.h"
#include "Core/Camera.h"
#include "Core/player.h"
#include "Core/World.h"
#include "Peds/PlayerPed.h"
#include "Peds/population.h"
#include "Peds/PedIntelligence.h"
#include "Control/carctrl.h"
#include "Control/roadblocks.h"
#include "Control/script.h"
#include "Control/cheat.h"
#include "Core/Wanted.h"
#include "Core/General.h"
#include "Core/ModelIds.h"
#include "Vehicles/Vehicle.h"
#include "Vehicles/Automobile.h"
#include "Vehicles/Planes.h"
#include "Task/TaskCar.h"
#include "Task/TaskGoTo.h"
#include "Task/TaskCarAccessories.h"
#include "skeleton/skeleton.h"
#include "win/GameState.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Frontend_PC.cpp: the menu's frame limit, 0 uncapped (read for the
   bench:limiter log lines; the override itself lives in
   osw_linux.cpp's FrameLimitInUse, fed by VitaBenchLimiterUncapped) */
int32 GetFrameLimit();

/* vita_posix.cpp: the measured-window limiter override (declared
   here, not in gtasa_vita_compat.h, which is force-included in every
   TU and would rebuild the whole variant for two declarations) */
extern "C" void VitaBenchSetLimiterUncapped(int uncapped);
extern "C" int VitaBenchLimiterUncapped(void);
extern "C" int VitaDebugMode(void); /* 0 normal, 1 longo (comfort_vita) */

namespace {

const unsigned long long kSecondUs = 1000000ull;
const unsigned long long kWaitGameplayTimeoutUs = 240 * kSecondUs;
const unsigned long long kStableUs = 3 * kSecondUs;
const unsigned long long kWatchdogUs = 20 * 60 * kSecondUs;
const unsigned long long kAbortHoldUs = 1 * kSecondUs;
const unsigned long long kEnterTimeoutUs = 25 * kSecondUs;
const uint32 kFrozenMsPerGameMinute = 3600000; /* 1 real hour per game minute */
const int kMaxRecoveries = 3; /* trajetos-ia: recovery is a last resort */
const int kFrameBufferSize = 16384; /* 75 s flight at 60 fps is 4500 */

enum BenchKind {
    KIND_STATIC,
    KIND_WALK,
    KIND_DRIVE,
    KIND_FLY
};

struct BenchScene {
    const char *name;
    BenchKind kind;
    float x, y;        /* anchor (static/walk) or route start */
    float headingDeg;  /* 0 = north, forward = (-sin, cos) */
    int weather;
    const char *weatherName;
    int hour;
    float rain, wet, wind, sandstorm;
    unsigned int seed;
    int warmupSec;
    int measureSec;
    int vehicleModel;  /* 0 = on foot */
    float targetSpeed; /* m/s on routes */
    float startZ;      /* flight: airborne start altitude, 0 = ground */
    float startSpeed;  /* flight: velocity handed over at the start */
    float minDistance; /* measured metres for valid=1 on routes */
    float groundZMin, groundZMax; /* plausible anchor ground */
    float destX, destY, destZ;    /* native-AI destination (far: the
                                     window, not the route, ends it) */
    float extendX, extendY;       /* second leg if dest is reached */
    int wantedLevel;              /* 0 except the long pursuit scene */
};

/* Route destinations for the native AI (trajetos-ia): one far
   destination per route, routed by the game's ped/vehicle path
   nodes, plus a second leg in case it is reached inside the window.
   Destination z is the approximate road level there (the node search
   uses it to pick the right level), not a FindGroundZForCoord roof. */
/* Weather ids are eWeatherType (weather.h): 1 SUNNY_LA, 5 SUNNY_SF,
   8 RAINY_SF, 9 FOGGY_SF, 10 SUNNY_VEGAS, 14 SUNNY_COUNTRYSIDE,
   19 SANDSTORM_DESERT. The first six anchors and their ground Z are
   proven by the first real run; the new ones (beach, Chiliad, route
   starts) log their real position/ground Z and a scene whose ground
   Z is outside its plausible band is marked failed, not hidden. */
const BenchScene kScenes[] = {
    {"grove-dry", KIND_STATIC, 2495.0f, -1675.0f, 0.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 1101, 10, 30, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     -10.0f, 90.0f, 2430.0f, -1660.0f, 13.0f, 2495.0f, -1675.0f},
    /* cenas-v2 (log_13): ls-downtown destino 1470,-1434 era curto
       demais -- o pedestre chegava a <12m dele dentro da janela,
       virava a volta (trecho=2) e a desaceleracao/virada comia a
       medida (22-23m, minimo 25m). Destino longo na mesma rua
       provada pelo log (desce p/ -1433 e segue a oeste):
       1400,-1434,14 nao e alcancado na janela, andar continuo.
       Ancora/clima/seed/regua (25m) inalterados. */
    {"ls-downtown-dry", KIND_STATIC, 1500.0f, -1400.0f, 0.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 2202, 10, 30, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     -10.0f, 90.0f, 1400.0f, -1434.0f, 14.0f, 1500.0f, -1400.0f},
    {"ls-downtown-rain", KIND_STATIC, 1500.0f, -1400.0f, 0.0f, 8, "RAINY_SF", 12,
     1.0f, 1.0f, 1.0f, 0.0f, 2202, 10, 30, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     -10.0f, 90.0f, 1400.0f, -1434.0f, 14.0f, 1500.0f, -1400.0f},
    {"sf-dry", KIND_STATIC, -1900.0f, 250.0f, -90.0f, 5, "SUNNY_SF", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 3303, 10, 30, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     -10.0f, 90.0f, -1900.0f, 330.0f, 40.0f, -1900.0f, 250.0f},
    {"sf-fog", KIND_STATIC, -1900.0f, 250.0f, -90.0f, 9, "FOGGY_SF", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 3303, 10, 30, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     -10.0f, 90.0f, -1900.0f, 330.0f, 40.0f, -1900.0f, 250.0f},
    {"desert-sandstorm", KIND_STATIC, 300.0f, 1700.0f, 0.0f, 19, "SANDSTORM_DESERT", 12,
     0.0f, 0.0f, 1.2f, 0.8f, 4404, 10, 30, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     -10.0f, 90.0f, 360.0f, 1700.0f, 17.0f, 300.0f, 1700.0f},
    {"beach-dry", KIND_STATIC, 600.0f, -1750.0f, 90.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 7707, 10, 30, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     -5.0f, 30.0f, 600.0f, -1680.0f, 12.0f, 600.0f, -1750.0f},
    {"chiliad-dry", KIND_STATIC, -2325.0f, -1645.0f, 0.0f, 14, "SUNNY_COUNTRYSIDE", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 8808, 10, 30, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     300.0f, 700.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
    /* trajetos-ia: targetSpeed is the autopilot cruise speed now
       (UInt8 in CAutoPilot; script cars cruise at 13, goto at 20) */
    {"walk-grove-downtown", KIND_WALK, 2495.0f, -1675.0f, 0.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 9909, 8, 55, 0, 0.0f, 0.0f, 0.0f, 150.0f,
     -10.0f, 90.0f, 1500.0f, -1400.0f, 23.0f, 850.0f, -980.0f},
    {"drive-ls-vinewood", KIND_DRIVE, 1500.0f, -1400.0f, 0.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 1010, 8, 55, MODEL_SULTAN, 14.0f, 0.0f, 0.0f, 300.0f,
     -10.0f, 90.0f, 600.0f, -1000.0f, 30.0f, 200.0f, -700.0f},
    {"drive-sf-hills", KIND_DRIVE, -1900.0f, 250.0f, 0.0f, 5, "SUNNY_SF", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 1111, 8, 55, MODEL_SULTAN, 13.0f, 0.0f, 0.0f, 280.0f,
     -10.0f, 90.0f, -1750.0f, 1350.0f, 30.0f, -1500.0f, 700.0f},
    /* the Strip anchor sits in a casino footprint (FindGroundZ there
       is the roof, 49.4 in the carro-grain log): the car spawns on
       the nearest vehicle path node instead, on the Strip itself */
    {"drive-lv-strip-night", KIND_DRIVE, 2100.0f, 1000.0f, 0.0f, 10, "SUNNY_VEGAS", 22,
     0.0f, 0.0f, 0.0f, 0.0f, 6606, 8, 55, MODEL_SULTAN, 15.0f, 0.0f, 0.0f, 350.0f,
     -10.0f, 90.0f, 2050.0f, 2600.0f, 15.0f, 1900.0f, 1400.0f},
    /* cenas-v2 (log_13 invalida 587m<650m; log_5 957m, log_12 719m,
       mesmo inicio/destino): destino antigo 2600,-100,15 e nivel de
       superficie a oeste da via elevada -- a rota as vezes desce e
       segue a oeste em z=13 com travadas de trafego (log_13), as
       vezes sobe p/ a freeway z=30+ e vai ao norte (log_5). Destino
       ao norte no nivel elevado 2650,-400,30 p/ a busca de no e a
       rota ficarem na freeway; segundo trecho segue ao norte.
       Cruise/regua (650m) inalterados. */
    {"drive-freeway-long", KIND_DRIVE, 2750.0f, -2150.0f, 0.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 1212, 8, 55, MODEL_SULTAN, 26.0f, 0.0f, 0.0f, 650.0f,
     -10.0f, 90.0f, 2650.0f, -400.0f, 30.0f, 2650.0f, 900.0f},
    {"drive-countryside-desert", KIND_DRIVE, 300.0f, -100.0f, 0.0f, 14, "SUNNY_COUNTRYSIDE", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 5505, 8, 55, MODEL_SULTAN, 22.0f, 0.0f, 0.0f, 550.0f,
     -10.0f, 90.0f, 350.0f, 2400.0f, 17.0f, 200.0f, 2900.0f},
    {"fly-ls-sf", KIND_FLY, 1800.0f, -2400.0f, 90.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 1313, 8, 75, MODEL_SHAMAL, 55.0f, 200.0f, 50.0f, 2200.0f,
     -10.0f, 60.0f, -1950.0f, 350.0f, 230.0f, -2600.0f, 1400.0f},
};
const int kNormalSceneCount = (int)(sizeof(kScenes) / sizeof(kScenes[0]));

/* Build 97 corrected again (Victor, 2027-01-01): DEBUG LONGO is a
   LONGER BENCHMARK, not more frequent log windows. Normal mode runs
   the 15 standard scenes above, unchanged. Long mode appends these
   8 longer scenes (60-90 s measured) covering places/situations the
   standard route does not: a hangar interior, LS airport, LS port,
   desert by day, heavy rain, a police pursuit (wanted 3, the only
   scene that raises wanted, inside the disposable bench game),
   LV at night in rain and a long SF walk. Same native-AI route
   control, same disposable save protection, same log rhythm. */
const BenchScene kLongScenes[] = {
    {"long-interior-hangar", KIND_STATIC, 412.0f, 2530.0f, 0.0f, 18, "SUNNY_DESERT", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 2101, 10, 60, 0, 0.0f, 0.0f, 0.0f, 0.0f,
     -10.0f, 90.0f, 350.0f, 2400.0f, 17.0f, 412.0f, 2530.0f, 0},
    {"long-airport-ls-drive", KIND_DRIVE, 1800.0f, -2400.0f, 0.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 2102, 8, 90, MODEL_SULTAN, 14.0f, 0.0f, 0.0f, 450.0f,
     -10.0f, 90.0f, 1200.0f, -2600.0f, 15.0f, 600.0f, -2200.0f, 0},
    {"long-port-ls-drive", KIND_DRIVE, 2700.0f, -2450.0f, 0.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 2103, 8, 90, MODEL_SULTAN, 16.0f, 0.0f, 0.0f, 450.0f,
     -10.0f, 90.0f, 2300.0f, -2750.0f, 10.0f, 1800.0f, -2600.0f, 0},
    {"long-desert-day-drive", KIND_DRIVE, 300.0f, 1700.0f, 0.0f, 18, "SUNNY_DESERT", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 2104, 8, 90, MODEL_SULTAN, 22.0f, 0.0f, 0.0f, 700.0f,
     -10.0f, 90.0f, 350.0f, 2400.0f, 17.0f, 200.0f, 2900.0f, 0},
    {"long-heavy-rain-ls-drive", KIND_DRIVE, 1500.0f, -1400.0f, 0.0f, 8, "RAINY_SF", 18,
     1.0f, 1.0f, 1.0f, 0.0f, 2105, 8, 90, MODEL_SULTAN, 13.0f, 0.0f, 0.0f, 350.0f,
     -10.0f, 90.0f, 600.0f, -1000.0f, 30.0f, 200.0f, -700.0f, 0},
    {"long-pursuit-ls-drive", KIND_DRIVE, 1500.0f, -1400.0f, 0.0f, 1, "SUNNY_LA", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 2106, 8, 90, MODEL_SULTAN, 16.0f, 0.0f, 0.0f, 400.0f,
     -10.0f, 90.0f, 600.0f, -1000.0f, 30.0f, 200.0f, -700.0f, 3},
    {"long-lv-rain-night-drive", KIND_DRIVE, 2100.0f, 1000.0f, 0.0f, 10, "SUNNY_VEGAS", 22,
     1.0f, 1.0f, 1.0f, 0.0f, 2107, 8, 90, MODEL_SULTAN, 15.0f, 0.0f, 0.0f, 450.0f,
     -10.0f, 90.0f, 2050.0f, 2600.0f, 15.0f, 1900.0f, 1400.0f, 0},
    {"long-sf-walk", KIND_WALK, -1900.0f, 250.0f, 0.0f, 5, "SUNNY_SF", 12,
     0.0f, 0.0f, 0.0f, 0.0f, 2108, 8, 90, 0, 0.0f, 0.0f, 0.0f, 200.0f,
     -10.0f, 90.0f, -1750.0f, 1350.0f, 30.0f, -1500.0f, 700.0f, 0},
};
const int kLongSceneCount = (int)(sizeof(kLongScenes) / sizeof(kLongScenes[0]));
bool benchLongMode; /* captured when the bench starts */
int SceneCount()
{
    return kNormalSceneCount + (benchLongMode ? kLongSceneCount : 0);
}
const BenchScene &SceneAt(int index)
{
    return index < kNormalSceneCount ? kScenes[index]
                                     : kLongScenes[index - kNormalSceneCount];
}

bool IsStaticWalkScene(const BenchScene &scene)
{
    /* bench-walk (Victor, 2026-12-26): former standing scenes walk a
       short out-and-back near the anchor where the ground allows.
       Chiliad summit stays standing: no safe short route at the top. */
    return scene.kind == KIND_STATIC && strcmp(scene.name, "chiliad-dry") != 0;
}

const char *KindName(const BenchScene &scene)
{
    switch (scene.kind) {
    case KIND_STATIC: return IsStaticWalkScene(scene) ? "andar-curto" : "parado";
    case KIND_WALK: return "andar";
    case KIND_DRIVE: return "dirigir";
    case KIND_FLY: return "voar";
    }
    return "?";
}

enum BenchState {
    BENCH_WAIT_FRONTEND,
    BENCH_WAIT_GAMEPLAY,
    BENCH_SCENE_SETUP,
    BENCH_VEHICLE_ENTER,
    BENCH_WARMUP,
    BENCH_MEASURE,
    BENCH_DONE,
    BENCH_FAILED
};

BenchState benchState = BENCH_WAIT_FRONTEND;
bool benchQuitRequested;
bool summaryPrinted;
unsigned long long benchStartUs;      /* first main-loop tick while active */
unsigned long long abortHeldSinceUs;
int frontendTicks;
unsigned long long waitGameplaySinceUs;
unsigned long long stableSinceUs;
unsigned long long lastWaitLogUs;
unsigned long long lastSkipUs;
int cutsceneSkips;
int sceneIndex;
int scenesValid;
int scenesInvalid;
int scenesFailed;
unsigned long long phaseSinceUs;      /* warmup/measure/enter start */
float sceneGroundZ;
CVector sceneTarget;
VitaBenchSnapshot measureStart;
unsigned int frameBuffer[kFrameBufferSize];
unsigned int tickCounter;

/* native-AI route following (walk/drive/fly) */
CVehicle *routeVehicle;
CVector routeDest;
int routeLeg;                 /* 1 = destination, 2 = extended leg */
bool routeTaskIssued;
bool routeNeedReissue;        /* warped back in: re-issue the task */
bool recoveryExhaustedLogged;
float routeDistanceTotal;
float routeDistanceMeasure;
CVector routeLastPos;
int routeRecoveries;
unsigned long long routeGraceUntilUs;   /* no stuck checks until then */
unsigned long long stuckSinceUs;
float bestDestDist;
unsigned long long lastProgressUs;
unsigned long long notInVehicleSinceUs;
unsigned long long airborneSinceUs;     /* carro no ar/capotado */
float lastGoodGroundZ;

struct BenchSummaryEntry {
    const char *name;
    const char *kind;
    const char *weather;
    int hour;
    float fps;
    float medianMs;
    float p95Ms;
    float distance;
    int recoveries;
    int valid;   /* 1 valid, 0 invalid result, -1 failed/no result */
};
BenchSummaryEntry summaryEntries[32];
int summaryCount;

unsigned long long NowUs()
{
    return VitaPerfNowUs();
}

const BenchScene &Scene()
{
    return SceneAt(sceneIndex);
}

float ClampF(float value, float lo, float hi)
{
    return value < lo ? lo : (value > hi ? hi : value);
}

/* heading of a 2D direction, degrees, 0 = north, forward = (-sin, cos) */
float HeadingDegOf(float dx, float dy)
{
    return atan2f(-dx, dy) * 57.2957795f;
}

void SetLimiterUncapped(bool uncapped, const char *where)
{
    VitaBenchSetLimiterUncapped(uncapped ? 1 : 0);
    VitaLogCritical("bench:limiter %s cena=%s limitadorDoJogador=%d "
                    "(destravar so na janela medida; swap continua no vblank de 60Hz)",
                    uncapped ? "destravado" : "restaurado", where,
                    (int)GetFrameLimit());
}

void PrintSummary(const char *why)
{
    if (summaryPrinted)
        return;
    summaryPrinted = true;
    VitaLogCritical("bench:summary inicio bench-walk (%s) validas=%d invalidas=%d falharam=%d de %d",
                    why, scenesValid, scenesInvalid, scenesFailed, SceneCount());
    for (int i = 0; i < summaryCount; i++) {
        const BenchSummaryEntry &e = summaryEntries[i];
        VitaLogCritical("bench:summary %d %s tipo=%s clima=%s hora=%02d:00 fps=%.1f "
                        "medianMs=%.1f p95Ms=%.1f dist=%.0fm recoveries=%d resultado=%s",
                        i + 1, e.name, e.kind, e.weather, e.hour, e.fps,
                        e.medianMs, e.p95Ms, e.distance, e.recoveries,
                        e.valid > 0 ? "valida" : (e.valid == 0 ? "invalida" : "falhou"));
    }
    VitaLogCritical("bench:summary fim");
}

void RecordSummary(float fps, float medianMs, float p95Ms, float distance, int valid)
{
    if (summaryCount >= (int)(sizeof(summaryEntries) / sizeof(summaryEntries[0])))
        return;
    BenchSummaryEntry &e = summaryEntries[summaryCount++];
    e.name = Scene().name;
    e.kind = KindName(Scene());
    e.weather = Scene().weatherName;
    e.hour = Scene().hour;
    e.fps = fps;
    e.medianMs = medianMs;
    e.p95Ms = p95Ms;
    e.distance = distance;
    e.recoveries = routeRecoveries;
    e.valid = valid;
}

void ClearRouteControl(const char *why);
void IssueRouteTask(const char *why);

void RequestQuit(BenchState endState, const char *why)
{
    ClearRouteControl(why);
    if (VitaBenchLimiterUncapped())
        SetLimiterUncapped(false, why);
    PrintSummary(why);
    benchState = endState;
    benchQuitRequested = true;
    VitaBenchFrameRecordStop();
}

/* runtime globals only, re-applied every tick so script/cutscene
   code cannot drift the scene conditions mid-measurement */
void ApplySceneConditions()
{
    if (benchState == BENCH_SCENE_SETUP || benchState == BENCH_VEHICLE_ENTER ||
        benchState == BENCH_WARMUP || benchState == BENCH_MEASURE) {
        CPopulation::PedDensityMultiplier = 1.0f;
        CCarCtrl::CarDensityMultiplier = 1.0f;
        CClock::ms_nMillisecondsPerGameMinute = kFrozenMsPerGameMinute;
    }
    {
        int wanted = (benchState == BENCH_SCENE_SETUP ||
                      benchState == BENCH_VEHICLE_ENTER ||
                      benchState == BENCH_WARMUP ||
                      benchState == BENCH_MEASURE)
                         ? Scene().wantedLevel : 0;
        CWanted::SetMaximumWantedLevel(wanted);
    }
    /* city barriers (Victor watching the bench, 2026-12-26): the
       disposable new game still has the early-story bridge barriers,
       and routes crossing into SF/LV/countryside wedged on them.
       The barriers are script roadblocks, generated on approach;
       clearing them every tick inside the bench only (never in a
       real game, this file only runs the disposable bench) keeps
       them from spawning. Already-spawned barrier objects are
       temporary and despawn with distance between scenes. */
    {
        static bool loggedBarriers = false;
        CRoadBlocks::ClearScriptRoadBlocks();
        if (!loggedBarriers) {
            loggedBarriers = true;
            VitaLogCritical("bench: barreiras de cidade liberadas so no benchmark descartavel (script roadblocks limpos por tick)");
        }
    }
    if (benchState == BENCH_VEHICLE_ENTER || benchState == BENCH_WARMUP ||
        benchState == BENCH_MEASURE) {
        const BenchScene &scene = Scene();
        CWeather::Rain = scene.rain;
        CWeather::WetRoads = scene.wet;
        CWeather::Wind = scene.wind;
        CWeather::Sandstorm = scene.sandstorm;
    }
    CPlayerPed *player = FindPlayerPed();
    if (player) {
        if (player->m_nHealth < 100.0f)
            player->m_nHealth = 100.0f;
        {
            int wanted = (benchState == BENCH_SCENE_SETUP ||
                          benchState == BENCH_VEHICLE_ENTER ||
                          benchState == BENCH_WARMUP ||
                          benchState == BENCH_MEASURE)
                             ? Scene().wantedLevel : 0;
            if (player->GetWantedLevel() != wanted)
                player->SetWantedLevel(wanted);
        }
    }
    if (routeVehicle && routeVehicle->m_nHealth < 1000.0f)
        routeVehicle->m_nHealth = 1000.0f;
}

/* the trip-skip teleport sequence (gamelogic.cpp), blocking loads
   outside any measurement */
float TeleportPlayer(float x, float y, float headingDeg)
{
    CPlayerPed *player = FindPlayerPed();
    CVector dest(x, y, 0.0f);
    VitaLogCritical("bench: teleport -> %.0f,%.0f (LoadScene bloqueante, fora da medicao)", x, y);
    CTimer::Suspend();
    CStreaming::LoadSceneCollision(dest);
    float groundZ = CWorld::FindGroundZForCoord(x, y);
    dest.z = groundZ + 1.0f;
    CStreaming::LoadScene(dest);
    CTheScripts::ClearSpaceForMissionEntity(dest, player);
    player->Teleport(dest, false);
    player->SetMoveSpeed(0.0f, 0.0f, 0.0f);
    player->SetTurnSpeed(0.0f, 0.0f, 0.0f);
    float heading = DEGTORAD(headingDeg);
    player->m_fCurrentHeading = heading;
    player->m_fDesiredHeading = heading;
    player->SetHeading(heading);
    player->SetAreaCode(AREA_MAIN_MAP);
    CGame::currArea = AREA_MAIN_MAP;
    CTimer::Resume();
    TheCamera.SetCameraDirectlyBehindForFollowPed_CamOnAString();
    TheCamera.RestoreWithJumpCut();
    sceneTarget = dest;
    return groundZ;
}

void ApplyWeatherHourSeed(const BenchScene &scene)
{
    CWeather::ForceWeatherNow((Int16)scene.weather);
    CClock::SetGameClock((uint8)scene.hour, 0, 0);
    CClock::ms_nMillisecondsPerGameMinute = kFrozenMsPerGameMinute;
    CGeneral::SetRandomSeed(scene.seed);
    CPopulation::PedDensityMultiplier = 1.0f;
    CCarCtrl::CarDensityMultiplier = 1.0f;
    CWanted::SetMaximumWantedLevel(scene.wantedLevel);
    CPlayerPed *player = FindPlayerPed();
    if (player)
        player->SetWantedLevel(scene.wantedLevel);
}

void StartWarmup()
{
    benchState = BENCH_WARMUP;
    phaseSinceUs = NowUs();
    routeGraceUntilUs = phaseSinceUs + 6 * kSecondUs;
    stuckSinceUs = 0;
    airborneSinceUs = 0;
    bestDestDist = 1e9f;
    lastProgressUs = phaseSinceUs;
    notInVehicleSinceUs = 0;
}

void NextSceneOrDone()
{
    routeVehicle = NULL;
    sceneIndex++;
    if (sceneIndex >= SceneCount()) {
        VitaLogCritical("bench:done validas=%d invalidas=%d falharam=%d cutsceneSkips=%d "
                        "(fecha sozinho, sem voltar ao menu)",
                        scenesValid, scenesInvalid, scenesFailed, cutsceneSkips);
        RequestQuit(BENCH_DONE, "fim-da-rota");
    } else {
        benchState = BENCH_SCENE_SETUP;
    }
}

void SceneFailed(const char *reason)
{
    ClearRouteControl(reason);
    if (VitaBenchLimiterUncapped())
        SetLimiterUncapped(false, Scene().name);
    VitaLogCritical("bench:scene-failed %d/%d %s tipo=%s reason=%s pos=%.0f,%.0f,%.0f "
                    "dist=%.0fm recoveries=%d (segue p/ proxima cena)",
                    sceneIndex + 1, SceneCount(), Scene().name, KindName(Scene()),
                    reason, FindPlayerCoors().x, FindPlayerCoors().y, FindPlayerCoors().z,
                    routeDistanceMeasure, routeRecoveries);
    RecordSummary(0.0f, 0.0f, 0.0f, routeDistanceMeasure, -1);
    scenesFailed++;
    VitaBenchFrameRecordStop();
    NextSceneOrDone();
}

int CompareUnsigned(const void *a, const void *b)
{
    unsigned int x = *(const unsigned int *)a;
    unsigned int y = *(const unsigned int *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

double PerfMsPerFrame(const VitaBenchSnapshot &start, const VitaBenchSnapshot &end,
                      int section, double frames)
{
    return (end.perf[section] - start.perf[section]) / 1000.0 / frames;
}

int CounterDelta(const VitaBenchSnapshot &start, const VitaBenchSnapshot &end, int counter)
{
    return end.counters[counter] - start.counters[counter];
}

void FinishMeasure(bool forceInvalid, const char *invalidReason)
{
    ClearRouteControl("fim-da-cena");
    VitaBenchFrameRecordStop();
    if (VitaBenchLimiterUncapped())
        SetLimiterUncapped(false, Scene().name);
    VitaBenchSnapshot end;
    VitaBenchTakeSnapshot(&end);
    const BenchScene &scene = Scene();
    double seconds = (end.nowUs - measureStart.nowUs) / 1000000.0;
    int frameCount = VitaBenchFrameCopy(frameBuffer, kFrameBufferSize);
    /* the first recorded interval straddles the limiter release at
       the window edge; it is not a measured frame */
    if (frameCount > 1) {
        memmove(frameBuffer, frameBuffer + 1, (frameCount - 1) * sizeof(unsigned int));
        frameCount--;
    }
    if (seconds <= 0.0 || frameCount < 30) {
        SceneFailed("sem-frames-na-medicao");
        return;
    }
    unsigned long long frameSumUs = 0;
    int stalls33 = 0, stalls50 = 0, stalls100 = 0;
    for (int i = 0; i < frameCount; i++) {
        frameSumUs += frameBuffer[i];
        if (frameBuffer[i] > 33000) stalls33++;
        if (frameBuffer[i] > 50000) stalls50++;
        if (frameBuffer[i] > 100000) stalls100++;
    }
    double worst30Ms = 0.0;
    if (frameCount >= 30) {
        unsigned long long window = 0;
        for (int i = 0; i < frameCount; i++) {
            window += frameBuffer[i];
            if (i >= 30)
                window -= frameBuffer[i - 30];
            if (i >= 29) {
                double avgMs = window / 30.0 / 1000.0;
                if (avgMs > worst30Ms)
                    worst30Ms = avgMs;
            }
        }
    }
    qsort(frameBuffer, frameCount, sizeof(unsigned int), CompareUnsigned);
    double medianMs = frameBuffer[frameCount / 2] / 1000.0;
    double p25Ms = frameBuffer[frameCount / 4] / 1000.0;
    double p95Ms = frameBuffer[(frameCount * 95) / 100] / 1000.0;
    double p99Ms = frameBuffer[(frameCount * 99) / 100] / 1000.0;
    double maxMs = frameBuffer[frameCount - 1] / 1000.0;
    double meanMs = frameSumUs / (double)frameCount / 1000.0;
    double fps = frameCount / seconds;

    int idleDelta = CounterDelta(measureStart, end, VT_IDLE);
    double frames = idleDelta > 0 ? idleDelta : frameCount;
    double logicMs = PerfMsPerFrame(measureStart, end, VP_LOGIC, frames);
    double streamMs = PerfMsPerFrame(measureStart, end, VP_STREAM, frames);
    double drawGrossMs = PerfMsPerFrame(measureStart, end, VP_DRAW, frames);
    double rqWaitMs = PerfMsPerFrame(measureStart, end, VP_RQWAIT, frames);
    double limitWaitMs = PerfMsPerFrame(measureStart, end, VP_LIMITWAIT, frames);
    double drawNetMs = drawGrossMs > rqWaitMs ? drawGrossMs - rqWaitMs : 0.0;
    double gfxSleepUs = (double)(end.perf[VP_GFXSLEEP] - measureStart.perf[VP_GFXSLEEP]);
    double gfxBusyPct = 100.0 * (1.0 - gfxSleepUs / (seconds * 1000000.0));
    if (gfxBusyPct < 0.0) gfxBusyPct = 0.0;
    if (gfxBusyPct > 100.0) gfxBusyPct = 100.0;
    unsigned int svcN = end.audioSvcN - measureStart.audioSvcN;
    double audioSvcMs = svcN ? (end.audioSvcUs - measureStart.audioSvcUs) / 1000.0 / svcN : 0.0;

    CVector pos = FindPlayerCoors();
    float displacement = (pos - sceneTarget).Magnitude2D();
    bool valid;
    if (scene.kind == KIND_STATIC && IsStaticWalkScene(scene))
        valid = routeDistanceMeasure >= 25.0f && displacement < 180.0f &&
                routeRecoveries <= kMaxRecoveries;
    else if (scene.kind == KIND_STATIC)
        valid = displacement < 60.0f;
    else
        valid = routeDistanceMeasure >= scene.minDistance &&
                routeRecoveries <= kMaxRecoveries;
    if (forceInvalid)
        valid = false;

    VitaLogCritical(
        "bench:result %d/%d %s tipo=%s valid=%d%s fps=%.1f frameMs mean=%.1f median=%.1f p25=%.1f "
        "p95=%.1f p99=%.1f max=%.1f worst30=%.1f stalls33=%d stalls50=%d stalls100=%d frames=%d "
        "secs=%.1f res=%dx%d clock arm=%d bus=%d gpu=%d xbar=%dMHz weather=%s rain=%.2f wet=%.2f "
        "wtype=%d hour=%02d:%02d pos=%.0f,%.0f,%.0f groundZ=%.0f disp=%.0fm dist=%.0fm "
        "distTotal=%.0fm trecho=%d recoveries=%d limiter=destravado-na-medicao",
        sceneIndex + 1, SceneCount(), scene.name, KindName(scene), valid ? 1 : 0,
        forceInvalid ? invalidReason : "", fps, meanMs, medianMs, p25Ms,
        p95Ms, p99Ms, maxMs, worst30Ms, stalls33, stalls50, stalls100, frameCount, seconds,
        (int)RsGlobal.screenWidth, (int)RsGlobal.screenHeight,
        end.clockArm, end.clockBus, end.clockGpu, end.clockXbar,
        scene.weatherName, CWeather::Rain, CWeather::WetRoads, (int)CWeather::NewWeatherType,
        (int)CClock::GetGameClockHours(), (int)CClock::GetGameClockMinutes(),
        pos.x, pos.y, pos.z, sceneGroundZ, displacement,
        scene.kind == KIND_STATIC && !IsStaticWalkScene(scene) ? displacement : routeDistanceMeasure,
        routeDistanceTotal, routeLeg, routeRecoveries);
    VitaLogCritical(
        "bench:perf %s ms/frame logic=%.2f stream=%.2f drawNet=%.2f drawGross=%.2f wait=%.2f "
        "(rq=%.2f limit=%.2f) list=%.2f prerender=%.2f scene=%.2f fx2d=%.2f resid=%.2f sky=%.2f "
        "opaque=%.2f water=%.2f shadow=%.2f grass=%.2f transp=%.2f particle=%.2f hud=%.2f "
        "head=%.2f tail=%.2f endwait=%.2f audioService=%.2f soundMgr=%.2f smHwQuery=%.2f "
        "smVirtual=%.2f smSetPlay=%.2f smHwService=%.2f lockWait=%.2f gfxBusyApprox=%.0f%% "
        "gfxShader=%.2f gfxTexup=%.2f audio81 mask=%08x ticks=%.2f svcMs=%.2f coalesced=+%u | "
        "draws=%.0f vertsK=%.0f submit=%.0f visEnt=%.0f visLod=%.0f texUp=%.1f texKB=%.0f "
        "cd=%.1f cdKB=%.0f audioFill=%.1f under=+%d queueCmds=%.0f queueKB=%.0f "
        "panelVeh=%.1f panelMesh=%.1f panelElig=%.1f panelGroups=%.1f panelSaved=%.1f "
        "panelScan=%.1f panelRefs=%.1f panelRejType=%.1f panelRejAlpha=%.1f panelRejDist=%.1f "
        "panelRejRefs=%.1f panelRejInvalid=%.1f panelRejSaving=%.1f panelRejBuild=%.1f "
        "panelRejCb=%.1f panelRejDamaged=%.1f panelRejFrame=%.1f panelRejBitsSide=%.1f "
        "panelRejBitsOther=%.1f panelRejGeom=%.1f panelRejMeshAlpha=%.1f panelRejEnvmap2=%.1f "
        "panelRejPrelit=%.1f panelRejMeshBad=%.1f "
        "panelRejFrameMovable=%.1f panelRejFrameVloDam=%.1f panelRejFrameIdOut=%.1f "
        "vehSplitAtomic=%.1f vehSplitOpaqueMesh=%.1f vehSplitAlphaMesh=%.1f "
        "panelRejFrameNoChassis=%.1f panelRejGeomNative=%.1f panelRejGeomMorph=%.1f "
        "panelRejGeomMeshIdx=%.1f panelRejGeomSize=%.1f panelRejGeomOther=%.1f | "
        "streamReq=%d streamMem=%dMB heapUsed=%uMB userFree=%dMB cdramFree=%dMB",
        scene.name, logicMs, streamMs, drawNetMs, drawGrossMs, rqWaitMs + limitWaitMs,
        rqWaitMs, limitWaitMs,
        PerfMsPerFrame(measureStart, end, VP_LIST, frames),
        PerfMsPerFrame(measureStart, end, VP_PRERENDER, frames),
        PerfMsPerFrame(measureStart, end, VP_SCENE, frames),
        PerfMsPerFrame(measureStart, end, VP_FX2D, frames),
        drawGrossMs - (PerfMsPerFrame(measureStart, end, VP_LIST, frames) +
                       PerfMsPerFrame(measureStart, end, VP_PRERENDER, frames) +
                       PerfMsPerFrame(measureStart, end, VP_SCENE, frames) +
                       PerfMsPerFrame(measureStart, end, VP_FX2D, frames)),
        PerfMsPerFrame(measureStart, end, VP_SKY, frames),
        PerfMsPerFrame(measureStart, end, VP_OPAQUE, frames),
        PerfMsPerFrame(measureStart, end, VP_WATER, frames),
        PerfMsPerFrame(measureStart, end, VP_SHADOW, frames),
        PerfMsPerFrame(measureStart, end, VP_GRASS, frames),
        PerfMsPerFrame(measureStart, end, VP_TRANSP, frames),
        PerfMsPerFrame(measureStart, end, VP_PARTICLE, frames),
        PerfMsPerFrame(measureStart, end, VP_HUD, frames),
        PerfMsPerFrame(measureStart, end, VP_HEAD, frames),
        PerfMsPerFrame(measureStart, end, VP_TAIL, frames),
        PerfMsPerFrame(measureStart, end, VP_ENDWAIT, frames),
        PerfMsPerFrame(measureStart, end, VP_AUDIO_SERVICE, frames),
        PerfMsPerFrame(measureStart, end, VP_AUDIO_SOUNDMGR, frames),
        PerfMsPerFrame(measureStart, end, VP_SM_HWQUERY, frames),
        PerfMsPerFrame(measureStart, end, VP_SM_VIRTUAL, frames),
        PerfMsPerFrame(measureStart, end, VP_SM_SETPLAY, frames),
        PerfMsPerFrame(measureStart, end, VP_SM_HWSERVICE, frames),
        PerfMsPerFrame(measureStart, end, VP_SM_LOCKWAIT, frames),
        gfxBusyPct,
        PerfMsPerFrame(measureStart, end, VP_SHADER_GFX, frames),
        PerfMsPerFrame(measureStart, end, VP_TEXUP_GFX, frames),
        (unsigned int)end.audioMask,
        (end.audioTicks - measureStart.audioTicks) / frames, audioSvcMs,
        end.audioCoalesced - measureStart.audioCoalesced,
        CounterDelta(measureStart, end, VT_DRAW) / frames,
        CounterDelta(measureStart, end, VT_DRAW_VERTS) / 1024.0 / frames,
        CounterDelta(measureStart, end, VT_SUBMIT_CALLS) / frames,
        CounterDelta(measureStart, end, VT_VIS_ENTITIES) / frames,
        CounterDelta(measureStart, end, VT_VIS_LODS) / frames,
        CounterDelta(measureStart, end, VT_TEX_UPLOAD) / frames,
        CounterDelta(measureStart, end, VT_TEX_KB) / frames,
        CounterDelta(measureStart, end, VT_CD_READ) / frames,
        CounterDelta(measureStart, end, VT_CD_KB) / frames,
        CounterDelta(measureStart, end, VT_AUDIO_FILL) / frames,
        CounterDelta(measureStart, end, VT_AUDIO_UNDERRUN),
        (end.queueCmds - measureStart.queueCmds) / frames,
        (end.queueBytes - measureStart.queueBytes) / 1024.0 / frames,
        CounterDelta(measureStart, end, VT_PANEL_VEHICLES) / frames,
        CounterDelta(measureStart, end, VT_PANEL_MESHES) / frames,
        CounterDelta(measureStart, end, VT_PANEL_ELIGIBLE) / frames,
        CounterDelta(measureStart, end, VT_PANEL_GROUPS) / frames,
        (CounterDelta(measureStart, end, VT_PANEL_ELIGIBLE) -
         CounterDelta(measureStart, end, VT_PANEL_GROUPS)) / frames,
        CounterDelta(measureStart, end, VT_PANEL_SCAN) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REFS) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_TYPE) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_ALPHA) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_DIST) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_REFS) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_INVALID) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_SAVING) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_BUILD) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_CALLBACK) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_DAMAGED) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_FRAME) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_BITS_SIDE) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_BITS_OTHER) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_GEOM) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_MESH_ALPHA) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_MESH_ENVMAP2) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_MESH_PRELIT) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_MESH_BAD) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_FRAME_MOVABLE) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_FRAME_VLODAM) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_FRAME_IDOUT) / frames,
        CounterDelta(measureStart, end, VT_VEH_SPLIT_ATOMIC) / frames,
        CounterDelta(measureStart, end, VT_VEH_SPLIT_OPAQUE_MESH) / frames,
        CounterDelta(measureStart, end, VT_VEH_SPLIT_ALPHA_MESH) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_FRAME_NOCHASSIS) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_GEOM_NATIVE) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_GEOM_MORPH) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_GEOM_MESHIDX) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_GEOM_SIZE) / frames,
        CounterDelta(measureStart, end, VT_PANEL_REJ_GEOM_OTHER) / frames,
        end.counters[VT_STREAM_REQUESTED], end.counters[VT_STREAM_MEM_KB] / 1024,
        end.heapUsedKb / 1024, end.userFreeKb / 1024, end.cdramFreeKb / 1024);

    RecordSummary((float)fps, (float)medianMs, (float)p95Ms,
                  scene.kind == KIND_STATIC && !IsStaticWalkScene(scene) ? displacement : routeDistanceMeasure,
                  valid ? 1 : 0);
    if (valid)
        scenesValid++;
    else
        scenesInvalid++;
    NextSceneOrDone();
}

void BeginMeasure()
{
    /* the limiter comes off only now, for the measured window only */
    SetLimiterUncapped(true, Scene().name);
    VitaBenchTakeSnapshot(&measureStart);
    VitaBenchFrameRecordStart();
    benchState = BENCH_MEASURE;
    phaseSinceUs = NowUs();
    routeDistanceMeasure = 0.0f;
    CVector pos = FindPlayerCoors();
    VitaLogCritical("bench:measure-start %d/%d %s tipo=%s pos=%.0f,%.0f,%.0f rain=%.2f wet=%.2f "
                    "wtype=%d hour=%02d:%02d distWarmup=%.0fm trecho=%d destino=%.0f,%.0f recoveries=%d "
                    "streamReq=%d streamMem=%dMB clock arm=%d gpu=%dMHz",
                    sceneIndex + 1, SceneCount(), Scene().name, KindName(Scene()),
                    pos.x, pos.y, pos.z,
                    CWeather::Rain, CWeather::WetRoads, (int)CWeather::NewWeatherType,
                    (int)CClock::GetGameClockHours(), (int)CClock::GetGameClockMinutes(),
                    routeDistanceTotal, routeLeg, routeDest.x, routeDest.y, routeRecoveries,
                    measureStart.counters[VT_STREAM_REQUESTED],
                    measureStart.counters[VT_STREAM_MEM_KB] / 1024,
                    measureStart.clockArm, measureStart.clockGpu);
}

void SetupScene()
{
    const BenchScene &scene = Scene();
    ClearRouteControl("nova-cena");
    routeVehicle = NULL;
    routeDest = CVector(scene.destX, scene.destY, scene.destZ);
    routeLeg = 1;
    routeTaskIssued = false;
    routeNeedReissue = false;
    recoveryExhaustedLogged = false;
    routeDistanceTotal = 0.0f;
    routeDistanceMeasure = 0.0f;
    routeRecoveries = 0;
    stuckSinceUs = 0;
    airborneSinceUs = 0;
    notInVehicleSinceUs = 0;
    if (VitaBenchLimiterUncapped())
        SetLimiterUncapped(false, scene.name);
    VitaLogCritical("bench:scene-start %d/%d %s tipo=%s alvo=%.0f,%.0f heading=%.0f weather=%s(%d) "
                    "hour=%02d:00 seed=%u warmup=%ds measure=%ds destino=%.0f,%.0f cruise=%.0f",
                    sceneIndex + 1, SceneCount(), scene.name, KindName(scene),
                    scene.x, scene.y, scene.headingDeg, scene.weatherName, scene.weather,
                    scene.hour, scene.seed, scene.warmupSec, scene.measureSec,
                    scene.destX, scene.destY, scene.targetSpeed);
    sceneGroundZ = TeleportPlayer(scene.x, scene.y, scene.headingDeg);
    ApplyWeatherHourSeed(scene);
    lastGoodGroundZ = sceneGroundZ;
    CVector pos = FindPlayerCoors();
    routeLastPos = pos;
    VitaLogCritical("bench:scene-placed %s pos=%.0f,%.0f,%.0f groundZ=%.1f area=%d",
                    scene.name, pos.x, pos.y, pos.z, sceneGroundZ, (int)CGame::currArea);
    if (sceneGroundZ > scene.groundZMax || sceneGroundZ < scene.groundZMin) {
        /* inside a tower footprint, on a structure or off the map:
           measuring there would lie about the scene, so skip it */
        SceneFailed("groundZ-implausivel");
        return;
    }
    if (!scene.vehicleModel) {
        /* walk: issue 2 s into warmup, after ThePaths streaming has
           had frames to load the ped nodes around the teleport */
        if (scene.kind == KIND_WALK || IsStaticWalkScene(scene)) {
            routeNeedReissue = true;
            if (IsStaticWalkScene(scene))
                VitaLogCritical("bench-walk %s andar-curto ida-e-volta destino=%.0f,%.0f volta=%.0f,%.0f "
                                "(regua nova: nao comparar com parado antigo)",
                                scene.name, scene.destX, scene.destY, scene.extendX, scene.extendY);
        } else if (scene.kind == KIND_STATIC)
            VitaLogCritical("bench-walk %s parado motivo=topo-sem-rota-segura", scene.name);
        StartWarmup();
        return;
    }
    /* vehicle route: settle a few seconds first (distant cars from
       the previous scene leave the pool; the cheat spawn refuses a
       pool over 50), then spawn + position + warp in ENTER */
    benchState = BENCH_VEHICLE_ENTER;
    phaseSinceUs = NowUs();
}

/* ---- native-AI route control (trajetos-ia) ----
   The game's own tasks/autopilot follow the path nodes; this code
   only issues the destination, watches for a real wedge, and hands
   control back. No synthetic steering anywhere on a route. */

/* hand CJ and the vehicle back: clear our primary task (the default
   player-on-foot / car-drive task takes over again), stop the
   autopilot mission and return the vehicle to STATUS_PLAYER */
void ClearRouteControl(const char *why)
{
    if (!routeTaskIssued &&
        (!routeVehicle ||
         (routeVehicle->AutoPilot.Mission == CAutoPilot::MISSION_NONE &&
          routeVehicle->GetStatus() != STATUS_PHYSICS)))
        return; /* already handed back (scene end, then setup) */
    CPlayerPed *player = FindPlayerPed();
    if (routeTaskIssued && player)
        player->GetPedIntelligence()->AddTaskPrimary(NULL, true);
    if (routeVehicle) {
        routeVehicle->AutoPilot.Mission = CAutoPilot::MISSION_NONE;
        routeVehicle->AutoPilot.TempAction = CAutoPilot::TEMPACT_NONE;
        if (player && player->m_nPedFlags.bInVehicle &&
            player->m_pMyVehicle == routeVehicle)
            routeVehicle->SetStatus(STATUS_PLAYER);
    }
    VitaLogCritical("bench:controle-restaurado cena=%s why=%s (tarefa IA limpa, "
                    "veiculo de volta ao jogador)", Scene().name, why);
    routeTaskIssued = false;
    routeNeedReissue = false;
}

/* issue (or re-issue) the native task for the current destination */
void IssueRouteTask(const char *why)
{
    const BenchScene &scene = Scene();
    CPlayerPed *player = FindPlayerPed();
    if (!player)
        return;
    if (scene.kind == KIND_WALK || IsStaticWalkScene(scene)) {
        /* COMMAND_TASK_FOLLOW_PATH_NODES_TO_COORD's task: ped path
           nodes (sidewalks); routes run, bench-walk scenes walk */
        CTask *task = new CTaskComplexFollowNodeRoute(
            IsStaticWalkScene(scene) ? PEDMOVE_WALK : PEDMOVE_RUN, routeDest, CTaskComplexFollowNodeRoute::ms_fTargetRadius,
            CTaskComplexFollowNodeRoute::ms_fSlowDownDistance,
            CTaskComplexFollowNodeRoute::ms_fFollowNodeThresholdHeightChange,
            true, -1, true);
        player->GetPedIntelligence()->AddTaskPrimary(task, true);
    } else if (scene.kind == KIND_DRIVE && routeVehicle) {
        /* COMMAND_TASK_CAR_DRIVE_TO_COORD's task, mode NORMAL (node
           route via CCarAI::GetCarToGoToCoors, which also sets the
           car STATUS_PHYSICS so the autopilot drives), cruise speed
           per scene, AVOIDCARS (weaves round traffic, ignores
           lights, so a red light is not a wedge), radius 25 m --
           the leg is extended well before that */
        CTask *task = new CTaskComplexDriveToPoint(
            routeVehicle, routeDest, scene.targetSpeed,
            DRIVE_TO_POINT_MODE_NORMAL, -1, 25.0f,
            CAutoPilot::DRIVINGMODE_AVOIDCARS);
        player->GetPedIntelligence()->AddTaskPrimary(task, true);
        routeVehicle->SetEngineOn(true);
    } else if (scene.kind == KIND_FLY && routeVehicle) {
        /* plane autopilot, as script cleanup sends AI planes away:
           mission + target + STATUS_PHYSICS; throttle defaults to
           full (m_fScriptThrottleControl = 1), height held at the
           destination altitude or above the terrain */
        CPlane *plane = (CPlane *)routeVehicle;
        plane->AutoPilot.SetMission(CAutoPilot::MISSION_PLANE_FLYTOCOORS);
        plane->AutoPilot.TargetCoors = routeDest;
        plane->AutoPilot.TempAction = CAutoPilot::TEMPACT_NONE;
        plane->m_LowestFlightHeight = routeDest.z;
        plane->m_MinHeightAboveTerrain = 80.0f;
        plane->m_fScriptThrottleControl = 1.0f;
        routeVehicle->SetStatus(STATUS_PHYSICS);
        routeVehicle->SetEngineOn(true);
    } else {
        return;
    }
    routeTaskIssued = true;
    routeNeedReissue = false;
    bestDestDist = 1e9f;
    lastProgressUs = NowUs();
    VitaLogCritical("bench:rota-ia %s tipo=%s destino=%.0f,%.0f,%.0f trecho=%d "
                    "cruise=%.0f why=%s (IA nativa segue os nos do mapa)",
                    scene.name, KindName(scene), routeDest.x, routeDest.y,
                    routeDest.z, routeLeg, scene.targetSpeed, why);
}

/* place the route vehicle level at (x, y), heading headingDeg, at
   speed along the heading (0 for every ground spawn/recovery: the
   car is never launched). Ground placement uses the script spawn
   formula -- surface z + centre-of-mass-to-base distance -- then
   PlaceOnRoadProperly settles pitch/roll/z on the wheel probes.
   surfaceZ is the caller's known road level (a path node's z), NOT
   FindGroundZForCoord, which returns the highest surface (roofs). */
void PlaceVehicleExact(float x, float y, float surfaceZ, float altitude,
                       float headingDeg, float speed)
{
    CVector dest(x, y, altitude > 0.0f ? altitude : surfaceZ);
    CTimer::Suspend();
    CStreaming::LoadSceneCollision(dest);
    if (altitude <= 0.0f)
        dest.z = surfaceZ + routeVehicle->GetDistanceFromCentreOfMassToBaseOfModel();
    CStreaming::LoadScene(dest);
    CTheScripts::ClearSpaceForMissionEntity(dest, routeVehicle);
    routeVehicle->Teleport(dest, false); /* zeroes move/turn speed */
    float heading = DEGTORAD(headingDeg);
    routeVehicle->SetHeading(heading);   /* level: pitch/roll reset */
    if (altitude <= 0.0f && Scene().kind == KIND_DRIVE)
        ((CAutomobile *)routeVehicle)->PlaceOnRoadProperly();
    CVector forward(-sinf(heading), cosf(heading), 0.0f);
    routeVehicle->SetMoveSpeed(forward.x * speed, forward.y * speed, 0.0f);
    routeVehicle->SetTurnSpeed(0.0f, 0.0f, 0.0f);
    routeVehicle->m_nHealth = 1000.0f;
    CTimer::Resume();
    TheCamera.RestoreWithJumpCut();
    routeLastPos = routeVehicle->GetPosition();
}

/* nearest path node of the given graph to (x, y, zHint), with a
   heading along one of its links toward the destination. Returns
   false when no loaded node is within the cutoff. This is what
   puts the car on the Strip road instead of the casino roof the
   anchor's ground probe found, and CJ on a sidewalk node. */
bool FindRouteNode(float x, float y, float zHint, int graph,
                   CVector *outPos, float *outHeadingDeg)
{
    CNodeAddress node = ThePaths.FindNodeClosestToCoors(
        CVector(x, y, zHint), (UInt8)graph, 250.0f, false, false, false,
        false, false);
    if (node.IsEmpty() || !ThePaths.IsRegionLoaded(node))
        return false;
    CPathNode *pathNode = ThePaths.FindNodePointer(node);
    *outPos = pathNode->GetCoors();
    float toDestX = routeDest.x - outPos->x;
    float toDestY = routeDest.y - outPos->y;
    float bestDot = -2.0f;
    float heading = HeadingDegOf(toDestX, toDestY);
    for (int i = 0; i < pathNode->NumberAdjNodes; i++) {
        CNodeAddress adj =
            ThePaths.pAdjacentNodes[node.GetRegion()][pathNode->IndexAdjacentNodes + i];
        if (adj.IsEmpty() || !ThePaths.IsRegionLoaded(adj))
            continue;
        CVector adjPos = ThePaths.FindNodePointer(adj)->GetCoors();
        float dx = adjPos.x - outPos->x;
        float dy = adjPos.y - outPos->y;
        float mag = sqrtf(dx * dx + dy * dy);
        float destMag = sqrtf(toDestX * toDestX + toDestY * toDestY);
        if (mag < 0.01f || destMag < 0.01f)
            continue;
        float dot = (dx * toDestX + dy * toDestY) / (mag * destMag);
        /* prefer a direction traffic may legally take from this node
           (one-way freeway/Strip links), as FindNodeOrientationFor-
           CarPlacement checks LanesFro/LanesTo */
        if (graph == PFGRAPH_CARS) {
            CLinkAddress adjLink = ThePaths.pAdjacentLinks[node.GetRegion()]
                [pathNode->IndexAdjacentNodes + i];
            if (ThePaths.pLinks[adjLink.GetRegion()]) {
                CCarPathLink *link = ThePaths.FindLinkPointer(adjLink);
                bool legal = link->Node1 == node ? link->LanesFro > 0
                                                 : link->LanesTo > 0;
                if (legal)
                    dot += 0.5f;
            }
        }
        if (dot > bestDot) {
            bestDot = dot;
            heading = HeadingDegOf(dx, dy);
        }
    }
    *outHeadingDeg = heading;
    return true;
}

void VehicleEnterTick()
{
    CPlayerPed *player = FindPlayerPed();
    const BenchScene &scene = Scene();
    unsigned long long now = NowUs();
    if (!routeVehicle) {
        if (now - phaseSinceUs < 3 * kSecondUs)
            return;
        /* spawn through the cheat's own path (model request +
           blocking load), then position it on the road ourselves */
        routeVehicle = CCheat::VehicleCheat(scene.vehicleModel);
        if (!routeVehicle) {
            SceneFailed("spawn-veiculo-falhou");
            return;
        }
        if (scene.kind == KIND_FLY) {
            PlaceVehicleExact(scene.x, scene.y, sceneGroundZ, 0.0f,
                              scene.headingDeg, 0.0f);
        } else {
            CVector nodePos;
            float nodeHeading;
            /* z hint: the destination road level, so a roof-level
               anchor probe cannot pull the search onto a structure */
            if (!FindRouteNode(scene.x, scene.y, scene.destZ, PFGRAPH_CARS,
                               &nodePos, &nodeHeading)) {
                SceneFailed("no-de-rua-nao-achado");
                return;
            }
            PlaceVehicleExact(nodePos.x, nodePos.y, nodePos.z, 0.0f,
                              nodeHeading, 0.0f);
            lastGoodGroundZ = nodePos.z;
            VitaLogCritical("bench:vehicle-node %s ancora=%.0f,%.0f no=%.0f,%.0f,%.0f "
                            "heading=%.0f (carro parado no no de rua, velocidade 0)",
                            scene.name, scene.x, scene.y, nodePos.x, nodePos.y,
                            nodePos.z, nodeHeading);
        }
        CVector carPos = routeVehicle->GetPosition();
        VitaLogCritical("bench:vehicle model=%d pos=%.0f,%.0f,%.0f heading=%.2f "
                        "velocidade=%.1f padMode=%d",
                        scene.vehicleModel, carPos.x, carPos.y, carPos.z,
                        routeVehicle->GetHeading(),
                        routeVehicle->GetMoveSpeed().Magnitude(),
                        (int)CPad::GetPad(0)->Mode);
        CTaskSimpleCarSetPedInAsDriver *task =
            new CTaskSimpleCarSetPedInAsDriver(routeVehicle, NULL);
        task->SetIsWarpingPedIntoCar();
        player->GetPedIntelligence()->AddTaskPrimary(task, true);
        return;
    }
    if (player && player->m_nPedFlags.bInVehicle && player->m_pMyVehicle == routeVehicle) {
        if (scene.kind == KIND_FLY) {
            /* airborne start over the airport: takeoff roll and
               landing are not what this scene measures. Level, at
               altitude, already fast, heading at the destination. */
            float heading = HeadingDegOf(routeDest.x - scene.x,
                                         routeDest.y - scene.y);
            PlaceVehicleExact(scene.x, scene.y, 0.0f, scene.startZ,
                              heading, scene.startSpeed);
            VitaLogCritical("bench:fly-start pos=%.0f,%.0f,%.0f heading=%.0f "
                            "velocidade=%.0f (decolagem nao medida)",
                            scene.x, scene.y, scene.startZ, heading,
                            scene.startSpeed);
        } else {
            VitaLogCritical("bench:vehicle-entered pos=%.0f,%.0f warmup dirigido %ds",
                            FindPlayerCoors().x, FindPlayerCoors().y, scene.warmupSec);
        }
        routeLastPos = routeVehicle->GetPosition();
        IssueRouteTask("inicio");
        StartWarmup();
    } else if (now - phaseSinceUs > kEnterTimeoutUs) {
        SceneFailed("entrar-no-veiculo-timeout");
    }
}

/* synthetic input: only the standing scenes' slow camera orbit.
   On routes the pad is cleared and the native AI drives/walks/flies;
   the real pad cannot interfere (abort is raw sceCtrl). */
void ApplySyntheticInput()
{
    CPad *pad = CPad::GetPad(0);
    memset(&pad->NewState, 0, sizeof(pad->NewState));
    if (benchState != BENCH_WARMUP && benchState != BENCH_MEASURE)
        return;
    if (Scene().kind == KIND_STATIC && !IsStaticWalkScene(Scene())) {
        /* slow camera orbit: LookAroundLeftRight only answers above
           100 of 128 and jumps to ~51, so duty-cycle the smallest
           useful deflection one frame in two (~one orbit per scene) */
        if ((tickCounter & 1) == 0)
            pad->NewState.RightStickX = 104;
    }
}

/* last-resort recovery, counted, at most kMaxRecoveries: first
   re-issue the native task (a traffic wedge usually clears), then
   reposition STOPPED on the nearest path node (airborne for the
   flight, heading at the far destination -- a long, well-defined
   vector, never the old near-zero one) and re-issue. Returns false
   only when the budget is spent; the scene then finishes its window
   and is marked by distance, never cut short. */
bool RecoverRoute(const char *why)
{
    const BenchScene &scene = Scene();
    if (routeRecoveries >= kMaxRecoveries) {
        if (!recoveryExhaustedLogged) {
            recoveryExhaustedLogged = true;
            VitaLogCritical("bench:recovery-esgotada %s why=%s recoveries=%d "
                            "(cena segue ate o fim da janela; validade pela distancia)",
                            scene.name, why, routeRecoveries);
        }
        return false;
    }
    routeRecoveries++;
    unsigned long long now = NowUs();
    routeGraceUntilUs = now + 8 * kSecondUs;
    stuckSinceUs = 0;
    airborneSinceUs = 0;
    notInVehicleSinceUs = 0;
    CVector pos = routeVehicle ? routeVehicle->GetPosition() : FindPlayerCoors();

    if (scene.kind == KIND_FLY && routeVehicle) {
        float heading = HeadingDegOf(routeDest.x - pos.x, routeDest.y - pos.y);
        PlaceVehicleExact(pos.x, pos.y, 0.0f, routeDest.z, heading,
                          scene.startSpeed);
        IssueRouteTask("recovery-voo");
        VitaLogCritical("bench:recovery %d %s why=%s acao=reposicionar-no-ar "
                        "pos=%.0f,%.0f,%.0f heading=%.0f velocidade=%.0f",
                        routeRecoveries, scene.name, why, pos.x, pos.y,
                        routeDest.z, heading, scene.startSpeed);
        return true;
    }
    if (routeRecoveries == 1) {
        IssueRouteTask("recovery-reemitir");
        VitaLogCritical("bench:recovery %d %s why=%s acao=reemitir-tarefa-ia "
                        "pos=%.0f,%.0f,%.0f (sem teleporte)",
                        routeRecoveries, scene.name, why, pos.x, pos.y, pos.z);
        return true;
    }
    if (scene.kind == KIND_WALK || IsStaticWalkScene(scene)) {
        CVector nodePos;
        float nodeHeading;
        if (FindRouteNode(pos.x, pos.y, pos.z, PFGRAPH_PEDS,
                          &nodePos, &nodeHeading)) {
            TeleportPlayer(nodePos.x, nodePos.y, nodeHeading);
            routeLastPos = FindPlayerCoors();
        }
        IssueRouteTask("recovery-no-pedestre");
        VitaLogCritical("bench:recovery %d %s why=%s acao=no-pedestre "
                        "pos=%.0f,%.0f,%.0f",
                        routeRecoveries, scene.name, why,
                        FindPlayerCoors().x, FindPlayerCoors().y,
                        FindPlayerCoors().z);
        return true;
    }
    /* drive: nearest vehicle node a little ahead, stopped on it */
    CVector forward = routeVehicle->GetForward();
    forward.z = 0.0f;
    float forwardMag = forward.Magnitude2D();
    float searchX = pos.x, searchY = pos.y;
    if (forwardMag > 0.01f) {
        searchX += forward.x / forwardMag * 30.0f;
        searchY += forward.y / forwardMag * 30.0f;
    }
    CVector nodePos;
    float nodeHeading;
    if (FindRouteNode(searchX, searchY, pos.z, PFGRAPH_CARS,
                      &nodePos, &nodeHeading)) {
        PlaceVehicleExact(nodePos.x, nodePos.y, nodePos.z, 0.0f,
                          nodeHeading, 0.0f);
        lastGoodGroundZ = nodePos.z;
    }
    IssueRouteTask("recovery-no-de-rua");
    VitaLogCritical("bench:recovery %d %s why=%s acao=no-de-rua-parado "
                    "de=%.0f,%.0f,%.0f para=%.0f,%.0f,%.0f velocidade=0",
                    routeRecoveries, scene.name, why, pos.x, pos.y, pos.z,
                    routeVehicle->GetPosition().x,
                    routeVehicle->GetPosition().y,
                    routeVehicle->GetPosition().z);
    return true;
}

void RouteBookkeeping()
{
    const BenchScene &scene = Scene();
    if (scene.kind == KIND_STATIC && !IsStaticWalkScene(scene))
        return;
    CVector pos = routeVehicle ? routeVehicle->GetPosition() : FindPlayerCoors();
    float step = (pos - routeLastPos).Magnitude2D();
    if (step < 60.0f) { /* recovery teleports do not count as distance */
        routeDistanceTotal += step;
        if (benchState == BENCH_MEASURE)
            routeDistanceMeasure += step;
    }
    routeLastPos = pos;
    if (benchState != BENCH_WARMUP && benchState != BENCH_MEASURE)
        return;
    unsigned long long now = NowUs();

    if (routeNeedReissue && (scene.kind == KIND_WALK || IsStaticWalkScene(scene)) &&
        now - phaseSinceUs > 2 * kSecondUs)
        IssueRouteTask("inicio");
    /* player back in the vehicle after a warp-back: re-issue */
    if (routeNeedReissue && routeVehicle) {
        CPlayerPed *player = FindPlayerPed();
        if (player && player->m_nPedFlags.bInVehicle &&
            player->m_pMyVehicle == routeVehicle)
            IssueRouteTask("voltou-ao-veiculo");
    }

    /* destination reached inside the window: extend to the second
       leg instead of parking (the window ends the scene) */
    float destDist = sqrtf((routeDest.x - pos.x) * (routeDest.x - pos.x) +
                           (routeDest.y - pos.y) * (routeDest.y - pos.y));
    if (IsStaticWalkScene(scene) && destDist < 12.0f && routeTaskIssued) {
        bool goingBack = routeLeg % 2 == 1;
        routeLeg++;
        routeDest = goingBack ? CVector(scene.extendX, scene.extendY, routeDest.z)
                              : CVector(scene.destX, scene.destY, routeDest.z);
        VitaLogCritical("bench-walk %s volta trecho=%d destino=%.0f,%.0f",
                        scene.name, routeLeg, routeDest.x, routeDest.y);
        IssueRouteTask("bench-walk-volta");
        destDist = sqrtf((routeDest.x - pos.x) * (routeDest.x - pos.x) +
                         (routeDest.y - pos.y) * (routeDest.y - pos.y));
    }
    float extendRadius = scene.kind == KIND_WALK ? 60.0f
                         : scene.kind == KIND_FLY ? 500.0f : 140.0f;
    if (routeLeg == 1 && !IsStaticWalkScene(scene) && destDist < extendRadius) {
        routeLeg = 2;
        routeDest = CVector(scene.extendX, scene.extendY, routeDest.z);
        VitaLogCritical("bench:route-extend %s destino alcancado a %.0fm; "
                        "segundo trecho para %.0f,%.0f",
                        scene.name, destDist, routeDest.x, routeDest.y);
        IssueRouteTask("segundo-trecho");
        destDist = sqrtf((routeDest.x - pos.x) * (routeDest.x - pos.x) +
                         (routeDest.y - pos.y) * (routeDest.y - pos.y));
    }
    if (destDist < bestDestDist - 15.0f) {
        bestDestDist = destDist;
        lastProgressUs = now;
    }

    if (now < routeGraceUntilUs)
        return;

    /* player out of the vehicle mid-route: warp back in once, then
       count it as a recovery like any other wedge */
    if (routeVehicle) {
        CPlayerPed *player = FindPlayerPed();
        if (!player || !player->m_nPedFlags.bInVehicle ||
            player->m_pMyVehicle != routeVehicle) {
            if (!notInVehicleSinceUs)
                notInVehicleSinceUs = now;
            else if (now - notInVehicleSinceUs > 2 * kSecondUs) {
                notInVehicleSinceUs = 0;
                routeGraceUntilUs = now + 8 * kSecondUs;
                if (routeRecoveries < kMaxRecoveries)
                    routeRecoveries++;
                VitaLogCritical("bench:recovery %d %s why=fora-do-veiculo (warp de volta)",
                                routeRecoveries, scene.name);
                CTaskSimpleCarSetPedInAsDriver *task =
                    new CTaskSimpleCarSetPedInAsDriver(routeVehicle, NULL);
                task->SetIsWarpingPedIntoCar();
                player->GetPedIntelligence()->AddTaskPrimary(task, true);
                routeTaskIssued = false; /* warp task owns primary now */
                routeNeedReissue = true;
            }
            return;
        }
        notInVehicleSinceUs = 0;
    }

    float speed = routeVehicle ? routeVehicle->GetMoveSpeed().Magnitude()
                               : FindPlayerPed()->GetMoveSpeed().Magnitude2D();
    /* track the road level under a moving, grounded car so the
       airborne test compares against the road, not a roof probe */
    if (scene.kind == KIND_DRIVE && routeVehicle && speed > 3.0f &&
        fabsf(pos.z - lastGoodGroundZ) < 4.0f)
        lastGoodGroundZ = pos.z;

    const char *stuckWhy = NULL;
    float stuckSeconds = 12.0f;
    if (scene.kind == KIND_DRIVE && routeVehicle &&
        (pos.z > lastGoodGroundZ + 12.0f ||
         routeVehicle->GetMatrix().GetUp().z < 0.2f)) {
        if (!airborneSinceUs)
            airborneSinceUs = now;
        else if (now - airborneSinceUs > 2500 * 1000ull) {
            stuckWhy = "carro-no-ar";
            stuckSeconds = 0.0f;
        }
    } else {
        airborneSinceUs = 0;
    }
    if (!stuckWhy && (scene.kind == KIND_WALK || IsStaticWalkScene(scene)) && speed < 0.4f) {
        /* cenas-v2 (log_13): a tarefa a pe para de andar a cada
           ~12-14s em toda cena andar-curto (recovery sempre em
           warmup+12s = graca 6s + parado 6s) e os 6s parado comiam
           a janela medida (ls-downtown 22-23m). Reemitir apos 3s
           parado: a primeira recovery cai ainda no warmup e sobra
           andar na medida. Regua de validade inalterada. */
        stuckWhy = "a-pe-parado";
        stuckSeconds = 3.0f;
    } else if (!stuckWhy && scene.kind == KIND_DRIVE && speed < 1.5f) {
        /* patient: AVOIDCARS still queues behind traffic; 12 s
           stopped is a wedge, not a queue */
        stuckWhy = "dirigido-parado";
        stuckSeconds = 12.0f;
    } else if (!stuckWhy && scene.kind == KIND_FLY &&
               (speed < 18.0f || pos.z < 60.0f ||
                routeVehicle->GetMatrix().GetUp().z < -0.2f)) {
        stuckWhy = "voo-em-risco";
        stuckSeconds = 3.0f;
    }
    if (stuckWhy) {
        if (!stuckSinceUs)
            stuckSinceUs = now;
        else if (now - stuckSinceUs >
                 (unsigned long long)(stuckSeconds * (float)kSecondUs)) {
            stuckSinceUs = 0;
            RecoverRoute(stuckWhy); /* budget spent: scene still ends
                                       by the window, marked by dist */
            return;
        }
    } else {
        stuckSinceUs = 0;
    }

    /* moving but not getting anywhere for a long stretch */
    if (scene.kind != KIND_FLY && now - lastProgressUs > 30 * kSecondUs) {
        lastProgressUs = now;
        RecoverRoute("sem-progresso");
    }
}

bool GameplayStable()
{
    CPlayerPed *player = FindPlayerPed();
    if (!player || player->m_nHealth <= 0.0f)
        return false;
    if (FrontEndMenuManager.m_field5c)
        return false;
    if (CCutsceneMgr::IsCutsceneProcessing() || CCutsceneMgr::IsCutsceneRunning())
        return false;
    if (TheCamera.m_WideScreenOn)
        return false;
    if (CPad::GetPad(0)->DisablePlayerControls != 0)
        return false;
    if (player->m_nPedFlags.bInVehicle)
        return false;
    if (CDraw::FadeValue != 0)
        return false;
    if (CGame::currArea != AREA_MAIN_MAP)
        return false;
    int camMode = TheCamera.Cams[TheCamera.ActiveCam].Mode;
    if (camMode != CCam::MODE_CAM_ON_A_STRING && camMode != CCam::MODE_FOLLOWPED)
        return false;
    return true;
}

void WaitGameplayTick()
{
    unsigned long long now = NowUs();
    if (!waitGameplaySinceUs) {
        waitGameplaySinceUs = now;
        VitaLogCritical("bench:wait-gameplay intro rodando (cutscenes puladas pela via normal, "
                        "cenas de script tocam; timeout 240s)");
    }
    if (CCutsceneMgr::IsCutsceneProcessing() && CCutsceneMgr::IsCutsceneLoaded() &&
        TheCamera.Cams[TheCamera.ActiveCam].Mode == CCam::MODE_FLYBY &&
        now - lastSkipUs > kSecondUs) {
        lastSkipUs = now;
        cutsceneSkips++;
        VitaLogCritical("bench:cutscene-skip %d t=%ums", cutsceneSkips,
                        (unsigned)CCutsceneMgr::GetCutsceneTimeInMilleseconds());
        CCutsceneMgr::SkipCutscene();
    }
    if (now - lastWaitLogUs > 10 * kSecondUs) {
        lastWaitLogUs = now;
        CPlayerPed *player = FindPlayerPed();
        CVector pos = FindPlayerCoors();
        VitaLogCritical("bench:wait-state t=%llus cut run=%d proc=%d loaded=%d wide=%d "
                        "disableControls=0x%x menu=%d camMode=%d fade=%d inVehicle=%d "
                        "onMission=%d pos=%.0f,%.0f,%.0f health=%.0f",
                        (now - waitGameplaySinceUs) / kSecondUs,
                        CCutsceneMgr::IsCutsceneRunning() ? 1 : 0,
                        CCutsceneMgr::IsCutsceneProcessing() ? 1 : 0,
                        CCutsceneMgr::IsCutsceneLoaded() ? 1 : 0,
                        TheCamera.m_WideScreenOn ? 1 : 0,
                        (unsigned)CPad::GetPad(0)->DisablePlayerControls,
                        FrontEndMenuManager.m_field5c ? 1 : 0,
                        (int)TheCamera.Cams[TheCamera.ActiveCam].Mode,
                        (int)CDraw::FadeValue,
                        player && player->m_nPedFlags.bInVehicle ? 1 : 0,
                        CTheScripts::IsPlayerOnAMission() ? 1 : 0,
                        pos.x, pos.y, pos.z, player ? player->m_nHealth : 0.0f);
    }
    if (GameplayStable()) {
        if (!stableSinceUs)
            stableSinceUs = now;
        else if (now - stableSinceUs >= kStableUs) {
            CVector pos = FindPlayerCoors();
            VitaLogCritical("bench:gameplay-ready t=%llus skips=%d pos=%.0f,%.0f,%.0f "
                            "onMission=%d (thread da intro fica esperando; rota comeca)",
                            (now - waitGameplaySinceUs) / kSecondUs, cutsceneSkips,
                            pos.x, pos.y, pos.z,
                            CTheScripts::IsPlayerOnAMission() ? 1 : 0);
            sceneIndex = 0;
            benchState = BENCH_SCENE_SETUP;
        }
    } else {
        stableSinceUs = 0;
    }
    if (benchState == BENCH_WAIT_GAMEPLAY &&
        now - waitGameplaySinceUs > kWaitGameplayTimeoutUs) {
        VitaLogCritical("bench:failed intro nao chegou a gameplay estavel em 240s; "
                        "fecha limpo sem medir (save intacto)");
        RequestQuit(BENCH_FAILED, "intro-timeout");
    }
}

/* the disposable new game, imitating the main menu's New Game row:
   shared by the flag-file trigger (a few frontend frames after boot)
   and the menu item's Yes (immediately, main menu or pause alike) */
void StartDisposableNewGame()
{
    VitaLogCritical("bench:new-game descartavel (como Start Game > New Game; "
                    "save dele nao e carregado nem escrito)");
    CGame::bMissionPackGame = 0;
    FrontEndMenuManager.WantsToLoad = false;
    FrontEndMenuManager.m_field5e = 0;
    FrontEndMenuManager.DoSettingsBeforeStartingAGame();
    FrontEndMenuManager.m_field32 = true;
    benchState = BENCH_WAIT_GAMEPLAY;
}

void ResetControllerState()
{
    benchState = BENCH_WAIT_FRONTEND;
    benchQuitRequested = false;
    summaryPrinted = false;
    summaryCount = 0;
    benchStartUs = 0;
    abortHeldSinceUs = 0;
    frontendTicks = 0;
    waitGameplaySinceUs = 0;
    stableSinceUs = 0;
    lastWaitLogUs = 0;
    lastSkipUs = 0;
    cutsceneSkips = 0;
    sceneIndex = 0;
    benchLongMode = VitaDebugMode() == 1;
    scenesValid = 0;
    scenesInvalid = 0;
    scenesFailed = 0;
    routeVehicle = NULL;
    routeRecoveries = 0;
    routeTaskIssued = false;
    routeNeedReissue = false;
    recoveryExhaustedLogged = false;
    airborneSinceUs = 0;
    routeDistanceTotal = 0.0f;
    routeDistanceMeasure = 0.0f;
}

}  // namespace

extern "C" int VitaBenchMainLoopTick(unsigned int gameState)
{
    if (!VitaBenchActive())
        return 0;
    unsigned long long now = NowUs();
    if (!benchStartUs) {
        benchStartUs = now;
        benchLongMode = VitaDebugMode() == 1;
        int totalSec = 0;
        for (int i = 0; i < SceneCount(); i++)
            totalSec += SceneAt(i).warmupSec + SceneAt(i).measureSec;
        VitaLogCritical("bench:start variante 81 benchmark forte trajetos-ia bench-walk cenas-v2 (ls-downtown destino-longo 1400,-1434, a-pe-parado 3s, freeway destino elevado 2650,-400,30; reguas de validade inalteradas, grao de chuva do carro-grain mantido), %d cenas "
                        "(7 andar-curto + 1 parada Chiliad 10s warmup + 30s medida, andar/dirigir 8s + 55s, "
                        "voo 8s + 75s; cenas somam %ds), limitador destravado so nas "
                        "janelas medidas (limitadorDoJogador=%d), abort Select+Start "
                        "segurado, watchdog 20min",
                        SceneCount(), totalSec, (int)GetFrameLimit());
        VitaLogCritical("bench:modo debug=%s cenas=%d (normal=15 padrao; longo=15+8 estendidas "
                        "interior/aeroporto/porto/deserto-dia/chuva-forte/perseguicao/LV-chuva-noite/SF-a-pe, "
                        "log no ritmo normal nos dois modos)",
                        benchLongMode ? "longo" : "normal", SceneCount());
    }
    if (benchQuitRequested)
        return 1;
    if (VitaBenchAbortHeld()) {
        if (!abortHeldSinceUs)
            abortHeldSinceUs = now;
        else if (now - abortHeldSinceUs >= kAbortHoldUs) {
            VitaLogCritical("bench:abort Select+Start segurado na cena %d/%d (%s); fecha limpo",
                            sceneIndex + 1, SceneCount(),
                            sceneIndex < SceneCount() ? Scene().name : "-");
            RequestQuit(BENCH_FAILED, "abort");
            return 1;
        }
    } else {
        abortHeldSinceUs = 0;
    }
    if (now - benchStartUs > (benchLongMode ? 45 * 60 * kSecondUs : kWatchdogUs)) {
        VitaLogCritical("bench:failed watchdog na cena %d/%d; fecha limpo",
                        sceneIndex + 1, SceneCount());
        RequestQuit(BENCH_FAILED, "watchdog");
        return 1;
    }
    if (benchState == BENCH_WAIT_FRONTEND && gameState == GS_FRONTEND) {
        if (++frontendTicks >= 3)
            StartDisposableNewGame();
    }
    return benchQuitRequested ? 1 : 0;
}

/* the menu confirmation's Yes: arm (once) and start the disposable new
   game through the same sequence as the flag-file path, from the main
   menu or from the pause menu's Game page alike */
extern "C" int VitaBenchMenuStart()
{
    if (!VitaBenchArmFromMenu())
        return 0;
    ResetControllerState();
    VitaLogCritical("bench:menu-start pelo item Benchmark do menu");
    StartDisposableNewGame();
    return 1;
}

extern "C" void VitaBenchGameTick()
{
    if (!VitaBenchActive() || benchQuitRequested)
        return;
    tickCounter++;
    ApplySceneConditions();
    ApplySyntheticInput();
    switch (benchState) {
    case BENCH_WAIT_GAMEPLAY:
        WaitGameplayTick();
        break;
    case BENCH_SCENE_SETUP:
        SetupScene();
        break;
    case BENCH_VEHICLE_ENTER:
        VehicleEnterTick();
        break;
    case BENCH_WARMUP:
        RouteBookkeeping();
        if (benchState == BENCH_WARMUP &&
            NowUs() - phaseSinceUs >= (unsigned long long)Scene().warmupSec * kSecondUs)
            BeginMeasure();
        break;
    case BENCH_MEASURE:
        RouteBookkeeping();
        if (benchState == BENCH_MEASURE &&
            NowUs() - phaseSinceUs >= (unsigned long long)Scene().measureSec * kSecondUs)
            FinishMeasure(false, "");
        break;
    default:
        break;
    }
}
