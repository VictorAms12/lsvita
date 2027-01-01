/* Force-included (-include) into every unit of the Vita build, ahead of the
   precompiled header. It is the Linux port's compat header (the MSVC dialect
   spelled for gcc) with the Vita differences in front of it:

   - <cstdlib>/<ctime> are included before the compat header's `#define rand
     gtasa_rand`: newlib's libstdc++ headers, unlike glibc's, break when they
     are first parsed with that macro in place ('gtasa_rand' is not a member
     of 'std' in win32.cpp and ImplShaderCache.cpp, build-vita-probe).
   - The POSIX names the Vita's newlib declares but does not implement
     (clock_gettime, nanosleep, getcwd, chdir, fsync, fnmatch, pread,
     pthread_setname_np) are implemented in port/vita/vita_posix.cpp; the
     declarations below are the ones newlib's headers lack. */
#ifndef GTASA_VITA_COMPAT_H
#define GTASA_VITA_COMPAT_H

/* newlib gates clock_gettime/nanosleep (time.h), FNM_CASEFOLD (fnmatch.h)
   and fopencookie (stdio.h) behind these; glibc shows them by default */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#ifdef __cplusplus
#include <cstdlib>
#include <ctime>
/* <algorithm>'s random_shuffle names std::rand: parsed after the compat
   header's macro it breaks the same way, so it is parsed before it too */
#include <algorithm>
#endif

/* the SDK's pthread.h declares its C cleanup helpers (pte_push_cleanup)
   outside extern "C", so C++ units reference mangled names that don't
   link; the C++ cleanup form (an RAII object) is the one that works */
#if defined(__cplusplus) && !defined(PTE_CLEANUP_CXX)
#define PTE_CLEANUP_CXX 1
#endif

#include "../../linux/include/gtasa_linux_compat.h"

#include <pthread.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif
/* rwmbr_os.cpp names the render queue's thread; the Vita has no thread names
   for homebrew, so vita_posix.cpp's are no-ops. The one-argument form is
   macOS's, kept so shared code needs no guard. */
int pthread_setname_np(pthread_t thread, const char *name);
/* cdstream_linux.cpp's reader; newlib declares pread in <sys/unistd.h> under
   _POSIX_VISIBLE, but has no symbol. vita_posix.cpp does lseek+read under a
   lock (the CD stream's reader is its only caller). */
ssize_t pread(int fd, void *buffer, size_t count, off_t offset);
/* newlib's time.h only declares these under _POSIX_TIMERS, which the Vita
   sys/features.h never sets, and gates CLOCK_MONOTONIC likewise: declared
   here, implemented in vita_posix.cpp (values are time.h's own) */
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME ((clockid_t)1)
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC ((clockid_t)4)
#endif
int clock_gettime(clockid_t clock_id, struct timespec *tp);
int nanosleep(const struct timespec *request, struct timespec *remaining);
/* Log to ux0:data/gtasa-pc/log.txt + ux0:data/gtasa-pc-log.txt
   (vita_posix.cpp). Section 66: synchronous open/write/sync/close
   per line until VitaLogAsyncStart() in main (all pre-main boot
   lines stay synchronous), then an MPSC RAM ring drained by a
   writer thread (flush poll 5 ms, both files kept); if the writer
   thread cannot start, the synchronous path stays as fallback.
   VitaStage lines are critical: enqueue + ack wait with timeout. */
void VitaLog(const char *format, ...);
void VitaLogAsyncStart(void);
/* GL deferred-delete clock (glad_vita.cpp): ticked once per presented
   frame from the cpu-vertex arena swap; glDeleteBuffers/Textures are
   held 4 swaps so the GPU (triple buffering) is done reading a VBO/
   texture before its storage is freed/reused -- immediate delete on
   the render thread is the prime suspect for the intermittent
   approach-cutscene crash. The count also ages the texture pool. */
void VitaGlSwapTick(void);
unsigned int VitaGlSwapCount(void);

/* ---- crash/stutter instrumentation (vita_posix.cpp, 2026-12-20) ----
   Post-cutscene crash + cutscene stutter/glitches on Vita3K: every
   stage of script/cutscene/gameplay logs on entry (and exit where the
   stage can hang), so the LAST log line names the stage that died.
   VitaStage also snapshots heap (mallinfo) + free user/CDRAM/phycont
   (sceKernelGetFreeMemorySize) and the counters below into the same
   line. VitaHeartbeat is called every frame from the main loop and
   from the swap; whichever thread claims the 2 s slot logs one
   "beat:" line with deltas (fps, frame-time max/stalls, draws,
   shaders, textures, CD reads, audio fills/underruns, script and
   streaming state, memory + sampled min/max), so a hang shows which
   thread/counter stopped and a crash shows the pressure before it.
   Counters are plain atomic adds: no allocation, no log per event. */
enum VitaTraceCounter
{
    VT_FRAME = 0,       /* swaps presented (window_vita.cpp) */
    VT_DRAW,            /* glDrawArrays/Elements calls (glad_vita.cpp) */
    VT_DRAW_VERTS,      /* sum of draw counts */
    VT_SHADER_COMPILE,  /* compile wrapper entries, cache hits included */
    VT_SHADER_LINK,
    VT_TEX_UPLOAD,      /* glTexImage2D + glCompressedTexImage2D */
    VT_TEX_KB,          /* uploaded KB (compressed size / w*h*bpp estimate) */
    VT_TEX_DXT,         /* compressed (DXT) uploads */
    VT_CD_READ,         /* CdStream reads completed (reader thread) */
    VT_CD_KB,
    VT_CD_ERROR,
    VT_AUDIO_FILL,      /* queued-buffer chunks filled (feeder/Play) */
    VT_AUDIO_PLAY,      /* Buffer::Play restarts */
    VT_AUDIO_UNDERRUN,  /* feeder found a wanted source stopped, restarted */
    VT_AUDIO_FEEDER,    /* feeder sweeps */
    VT_AUDIO_SERVICE,   /* CAudioEngine::Service calls */
    VT_GAME_PROCESS,    /* CGame::Process calls */
    VT_IDLE,            /* Idle() entries (gameplay frames) */
    VT_SCRIPT_PROCESS,  /* CTheScripts::Process calls */
    VT_STREAM_UPDATE,   /* CStreaming::Update calls */
    VT_LOAD_ALL,        /* CStreaming::LoadAllRequestedModels with work */
    VT_MODEL_REQUEST,
    VT_MODEL_REMOVE,
    VT_POSTFX_COPY,     /* CPostEffects front-buffer copies (readback+upload) */
    /* snapshot values, written with VitaTraceSet, not deltas: */
    VT_STREAM_REQUESTED, /* CStreaming::GetNumberModelsRequested */
    VT_STREAM_MEM_KB,    /* streaming memory used, KB */
    VT_SCRIPT_CMDS,      /* commands executed in the last script pass */
    VT_SCRIPTS_UPDATED,  /* scripts updated in the last pass */
    VT_CUT_RUNNING,
    VT_CUT_PROCESSING,
    VT_CUT_LOADED,
    VT_CUT_TIME_MS,
    VT_AUDIO_QUEUED_MAX, /* deepest audio queue seen in a feeder sweep */
    /* section 66 fine draw measurement (sums per frame, beat averages) */
    VT_VIS_ENTITIES,    /* CRenderer visible entities, summed per ConstructRenderList */
    VT_VIS_LODS,
    VT_VIS_SUPERLODS,
    VT_VIS_INVISIBLE,
    VT_SKIN_ATOMICS,    /* SetBones calls (skinned atomics drawn) */
    VT_SKIN_BONES,      /* bones handed to SetBones, summed */
    VT_SKIN_PREPS,      /* PrepareAtomicMatrix recomputes (cache misses) */
    VT_SUBMIT_CALLS,    /* ArrayState::Draw/DrawWithIndex calls */
    VT_SUBMIT_SAMPLES,  /* of those, the 1-in-16 timed samples */
    VT_RQ_FLUSHES,      /* RenderQueue::Flush calls (main thread) */
    VT_RQ_FINISHES,     /* RenderQueue::Finish calls (main thread) */
    /* section 71: three separately identifiable items */
    VT_RES_NULL_LABEL,  /* menu resolution label was NULL (guard hit) */
    VT_TEX_DEFERRED,    /* TXDs deferred by the per-frame upload budget */
    VT_TEX_BUDGET_KB,   /* TXD KB converted under that budget */
    VT_OPAQUE_SAFE,     /* safe opaque entities seen by the sorter */
    VT_OPAQUE_ANCHOR,   /* anchor entities the sorter never crosses */
    VT_OPAQUE_MOVED,    /* safe entities whose slot changed after sorting */
    /* section 72: cars stopped instead of dereferencing an invalid
       path link (transition into bWaitForValidNodes only) */
    VT_LINK_INVALID_STOP,
    /* section 73: distance-fade entities taken out of the blended
       transparent pass (near-opaque drawn as cutout, invisible skipped) */
    VT_TRANSP_CUTOUT,
    VT_TRANSP_SKIPPED,
    /* section 74: transparent object counts per sub-pass */ 
    VT_TRANSP_FADING_UNDER_N,
    VT_TRANSP_FADING_N,
    VT_TRANSP_GLASS_N,
    VT_TRANSP_DRAW_LAST_N,
    /* section 75: m_alphaEntityList objects by reason (vehicle/ped
       first, then model-alpha/draw-last, then pure distance fade) */
    VT_ALPHA_VEHICLE_N,
    VT_ALPHA_PED_N,
    VT_ALPHA_DRAWLAST_MODELALPHA_N,
    VT_ALPHA_DISTFADE_N,
    VT_ALPHA_OTHER_N,
    /* section 76: vehicle glass atomics drawn inside the alpha
       vehicle bucket, and alpha vehicles on the fading-clump path
       (glass inseparable there) */
    VT_VEH_GLASS_N,
    VT_VEH_FADE_N,
    VT_ALPHA_OPAQUE_BYPASS, /* RenderAtomicWithAlpha alpha>=255 fast path */
    /* build 86 vehmatcache: vehicle material classification cache hits
       in the alpha pass, and material classifications skipped by them */
    VT_VEH_MAT_CACHE_HIT,
    VT_VEH_MAT_SKIPPED,
    /* build 90 panelfusion (89 panelgroupsim measured it): per fused
       vehicle render, all renderable meshes for scale, the opaque
       static panel meshes actually fused, and the merged groups
       drawn. panelSaved = eligible-groups is the real draw saving.
       Fallback = armed fusion drawn at ResetAfterRender because no
       eligible atomic reached the render callback; cacheBuild =
       merged GPU buffers (re)built. */
    VT_PANEL_VEHICLES,
    VT_PANEL_MESHES,
    VT_PANEL_ELIGIBLE,
    VT_PANEL_GROUPS,
    VT_PANEL_FALLBACK,
    VT_PANEL_CACHE_BUILD,
    /* build 91 panelchassis: why fusion did/did not arm, so a zero
       panelSaved names its blocker instead of staying silent (build
       90 armed never, with no counter able to say why). Begin gates:
       scanned = vehicles that passed type/alpha/distance, then the
       three gate rejections. Scan outcome: refs found, refs<4,
       invalid geometry, saving<2, merged-buffer build failure.
       Atomic rejections are mesh counts, first matching criterion in
       callback/damaged/frame/bits-side/bits-other/geometry order;
       mesh rejections are inside an otherwise eligible atomic. */
    VT_PANEL_SCAN,
    VT_PANEL_REJ_TYPE,
    VT_PANEL_REJ_ALPHA,
    VT_PANEL_REJ_DIST,
    VT_PANEL_REFS,
    VT_PANEL_REJ_REFS,
    VT_PANEL_REJ_INVALID,
    VT_PANEL_REJ_SAVING,
    VT_PANEL_REJ_BUILD,
    VT_PANEL_REJ_CALLBACK,
    VT_PANEL_REJ_DAMAGED,
    VT_PANEL_REJ_FRAME,
    VT_PANEL_REJ_BITS_SIDE,
    VT_PANEL_REJ_BITS_OTHER,
    VT_PANEL_REJ_GEOM,
    VT_PANEL_REJ_MESH_ALPHA,
    VT_PANEL_REJ_MESH_ENVMAP2,
    VT_PANEL_REJ_MESH_PRELIT,
    VT_PANEL_REJ_MESH_BAD,
    /* build 93 panelreasons (measurement only): sub-reasons inside
       VT_PANEL_REJ_FRAME and VT_PANEL_REJ_GEOM, same mesh counts and
       first-match order, so the next log says where the chassis
       actually falls (movable ancestor / _vlo-_dam / hierarchy id
       outside the whitelist / no chassis name; native geometry /
       morph targets / unindexed or non-trilist mesh / size limits /
       other missing arrays). Sums equal the parent counters. */
    VT_PANEL_REJ_FRAME_MOVABLE,
    VT_PANEL_REJ_FRAME_VLODAM,
    VT_PANEL_REJ_FRAME_IDOUT,
    VT_PANEL_REJ_FRAME_NOCHASSIS,
    VT_PANEL_REJ_GEOM_NATIVE,
    VT_PANEL_REJ_GEOM_MORPH,
    VT_PANEL_REJ_GEOM_MESHIDX,
    VT_PANEL_REJ_GEOM_SIZE,
    VT_PANEL_REJ_GEOM_OTHER,
    /* build 95 vehsplit: opaque vehicle-body meshes drawn in the
       opaque phase, alpha/glass meshes left in the sorted alpha
       list, atomics split. Panel fusion (90-94) is off: it saved
       8.7 draws/frame and cost 5.2ms/frame in Las Venturas. */
    VT_VEH_SPLIT_ATOMIC,
    VT_VEH_SPLIT_OPAQUE_MESH,
    VT_VEH_SPLIT_ALPHA_MESH,
    /* build 97 medicao: draw-last (DL) e distance-fade (DF)
       decompostos na lista alpha ordenada. Estado = assinatura
       aditivo/sem-zwrite/cull/modelAlpha/textura do 1o material;
       simSaved = vizinhos consecutivos de mesmo estado numa faixa
       de distancia curta (setups que agrupar economizaria);
       alpha bins 0-63/64-127/128-191/192-249/250+. */
    VT_DL_STATE_CHANGES, VT_DL_TEX_CHANGES, VT_DL_SAME_STATE,
    VT_DL_SIM_SAVED, VT_DL_ADDITIVE, VT_DL_NO_ZWRITE, VT_DL_CULL_NONE,
    VT_DL_ALPHA0, VT_DL_ALPHA1, VT_DL_ALPHA2, VT_DL_ALPHA3, VT_DL_ALPHA4,
    VT_DF_STATE_CHANGES, VT_DF_TEX_CHANGES, VT_DF_SAME_STATE,
    VT_DF_SIM_SAVED, VT_DF_ADDITIVE, VT_DF_NO_ZWRITE, VT_DF_CULL_NONE,
    VT_DF_ALPHA0, VT_DF_ALPHA1, VT_DF_ALPHA2, VT_DF_ALPHA3, VT_DF_ALPHA4,
    /* build 97: falhas de renderizacao registradas */
    VT_RENDER_FAIL_SHADER, VT_RENDER_FAIL_LINK,
    VT_RENDER_FAIL_ALPHA_NULL, VT_RENDER_FAIL_VEH_NULL_MAT,
    /* build 97: pipe de veiculo por mesh/passe */
    VT_VEH_PIPE_ATOMIC, VT_VEH_PIPE_MESH, VT_VEH_PIPE_ENV1,
    VT_VEH_PIPE_ENV2, VT_VEH_PIPE_SPEC,
    /* build 98: agrupamento draw-last real (entidades movidas de
       slot dentro da faixa de 8m, faixas com 2+ elegiveis) e
       instrumentacao amostrada 1/16 (quadros amostrados) */
    VT_DL_GROUP_MOVED, VT_DL_GROUP_BANDS, VT_INSTR_SAMPLED_FRAMES,
    /* build 98 medicao: histograma de draws opacos estaticos por
       textura/estado/setor de 128m, so em quadro amostrado.
       collapsible = draws em buckets com 2+ draws; saved =
       collapsible - buckets com 2+ (draws que o batching tiraria) */
    VT_HIST_ENTITIES, VT_HIST_DRAWS, VT_HIST_BUCKETS,
    VT_HIST_COLLAPSIBLE, VT_HIST_SAVED,
    /* build 99: histograma corrigido conta varredura/rejeicao p/
       nunca mais sair zerado sem dizer onde caiu */
    VT_HIST_SCANNED, VT_HIST_REJECTED,
    /* build 100: histograma amostrado barato no normal (1/128) e
       fence do pipeline de 1 quadro (esperas/tempo/quadros) */
    VT_HIST_SAMPLED_FRAMES,
    VT_RQ_FENCE_WAITS, VT_RQ_FENCE_WAIT_US, VT_RQ_PIPELINED_FRAMES,
    VT_COUNTER_COUNT
};
void VitaTraceAdd(int counter, int delta);
/* build 98: instrumentacao pesada (decomposicao DL/DF, tempos por
   entidade da lista alpha, pipe de veiculo, histograma opaco) so
   roda 1 em 16 quadros; o custo dela derrubou a media da 97 em
   4,5 FPS e invalidava a comparacao. Contadores/tempos amostrados
   sao escalados no log pelo numero de quadros amostrados. */
int VitaInstrSampled(void);
/* build 100: histograma opaco sozinho, 1/128 no normal (barato,
   sem a instrumentacao pesada da 97/98), 1/16 no longo */
int VitaHistSampled(void);
/* build 99: agrupamento draw-last atras de toggle no Debug,
   desligado por padrao ate provar ganho em A/B na mesma sessao */
int VitaGroupDrawLastEnabled(void);
void VitaGroupDrawLastSet(int enabled);
/* build 95 vehsplit mesh filter for the car pipeline:
   0 = draw all, 1 = opaque meshes only, 2 = alpha meshes only */
extern int VitaVehMeshFilter;
/* build 90 panelfusion (CustomCarEnvMapPipeline.cpp): arm/disarm the
   merged opaque-panel draw for one vehicle render. Begin runs at the
   end of CVehicle::SetupRender (materials already mutated for this
   vehicle), End at the start of ResetAfterRender (before they are
   restored). clump is an RpClump*. */
void VitaPanelFusionBegin(void *clump, int vehicleType, int modelIndex);
void VitaPanelFusionEnd(void *clump);
/* build 92: alpha-callback chassis atomic: draw merged opaque
   panels in the opaque phase / mark culled (atomic is RpAtomic*) */
void VitaPanelFusionDrawOpaque(void *atomic);
void VitaPanelFusionAtomicCulled(void *atomic);
void VitaTraceSet(int counter, int value);
/* a stage milestone: stores the stage text (heartbeat repeats it) and
   logs "mark: <stage> | <memory/counters>" in one synced line */
void VitaStage(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* at most one "beat:" line per 2 s, claimed by whichever caller
   (main loop / swap) gets there first; cheap time check otherwise */
void VitaHeartbeat(const char *where);
/* ---- section 61: per-frame time split (measurement only) ----
   Microseconds accumulated per section on the main thread, reported
   per frame in the heartbeat: logic (CGame::Process minus streaming),
   streaming (CStreaming::Update), draw (Idle's render portion,
   including any render-queue wait inside it), rqwait (the main
   thread blocked on the render queue flush/finish, a subset of draw)
   and limitwait (WaitForFrameLimit). drawNet = draw - rqwait and
   wait = rqwait + limitwait, so logic+stream+drawNet+wait is the
   main thread's frame. Atomic adds only; no allocation, no log. */
enum VitaPerfSection
{
    VP_LOGIC = 0,
    VP_STREAM,
    VP_DRAW,
    VP_RQWAIT,
    VP_LIMITWAIT,
    /* section 66: fine split of VP_DRAW (raw, any rqwait inside a
       segment stays in that segment; beat perf2 reports the gross
       draw and the residue so the split sums honestly) */
    VP_LIST,            /* CRenderer::ConstructRenderList */
    VP_PRERENDER,       /* PreRender + ProcessPedsAfterPreRender + shadow/mirror prep */
    VP_SCENE,           /* start-of-frame + mirror + RenderScene + weapon peds */
    VP_FX2D,            /* RenderEffects + motion blur + Render2dStuff */
    VP_SKIN_PREP,       /* _rpSkinPrepareAtomicMatrix recomputes */
    VP_SKIN_SETBONES,   /* bone transpose + emu_SkinSetMatrices queueing */
    VP_SKIN_CPUBLEND,   /* CPU _rpSkinGenericMatrixBlend fallback */
    VP_SUBMIT_SAMPLED,  /* sampled ArrayState::Draw us (1 in 16, scaled in beat) */
    VP_RQFLUSH_WAIT,    /* whole RenderQueue::Flush (publish + wait), subset of rqwait+publish */
    VP_RQFINISH_WAIT,   /* whole RenderQueue::Finish, same */
    VP_GFXSLEEP,        /* graphics thread asleep in PortRenderQueueSleep */
    /* section 69: residue/scene sub-split (measurement only, raw
       main-thread segments inside VP_DRAW unless noted; they overlap
       the section 66 splits, so they do not sum with them) */
    VP_SKY,             /* clouds/horizon/sky polys/rain/sun reflection */
    VP_OPAQUE,          /* roads + everything-bar-roads + break objects */
    VP_WATER,           /* RenderWater + water fog */
    VP_SHADOW,          /* static/stored/stencil shadows + realtime update */
    VP_GRASS,           /* CPlantMgr::Render */
    VP_TRANSP,          /* fading entities + glass + draw-last objects */
    VP_PARTICLE,        /* g_fx + special FX + skidmarks + weapon FX */
    VP_HUD,             /* CHud::Draw (inside fx2d) */
    VP_HEAD,            /* residue head: audio service + lights, before splits */
    VP_TAIL,            /* residue tail: menu/fade/2d-after-fade/credits */
    VP_ENDWAIT,         /* DoRWStuffEndOfFrame: end-update + show raster/swap */
    VP_SHADER_GFX,      /* graphics thread: shader compile + link */
    VP_TEXUP_GFX,       /* graphics thread: texture uploads */
    /* section 74: head/transp sub-split, measurement only */
    VP_AUDIO_SERVICE,
    VP_LIGHTS_TOD,
    VP_TRANSP_FADING_UNDER,
    VP_TRANSP_FADING,
    VP_TRANSP_GLASS,
    VP_TRANSP_DRAW_LAST,
    /* section 75: alpha-list reason split + AudioEngine.Service
       subsystem split, measurement only */
    VP_ALPHA_VEHICLE,
    VP_ALPHA_PED,
    VP_ALPHA_DRAWLAST_MODELALPHA,
    VP_ALPHA_DISTFADE,
    VP_ALPHA_OTHER,
    VP_AUDIO_HW,
    VP_AUDIO_CUTSCENE,
    VP_AUDIO_AMBIENCE,
    VP_AUDIO_RADIO,
    VP_AUDIO_ENTITIES,
    VP_AUDIO_SCRIPT,
    VP_AUDIO_SPEECH,
    VP_AUDIO_SOUNDMGR,
    VP_AUDIO_POLICE,
    /* section 76: CAESoundManager::Service sub-split + dsound lock
       wait (overlaps the others) + vehicle glass inside the alpha
       vehicle bucket; measurement only */
    VP_SM_HWQUERY,      /* GetChannelPlayTimes + virtual lengths/loop starts */
    VP_SM_VIRTUAL,      /* virtual-sound loops, UpdateParameters, volume, priority */
    VP_SM_SETPLAY,      /* StopSound/PlaySound/SetChannel* loops */
    VP_SM_HWSERVICE,    /* AEAudioHardware.Service() */
    VP_SM_LOCKWAIT,     /* time blocked in pthread_mutex_lock in dsound_openal.cpp, any thread */
    VP_VEH_GLASS,       /* RenderAlphaAtomics inside alpha-list vehicle render */
    /* build 97: DrawCarMaterial dividido (setup total inclui
       env1/env2/spec; base = draw do mesh) */
    VP_VEH_PIPE_SETUP, VP_VEH_PIPE_ENV1, VP_VEH_PIPE_ENV2,
    VP_VEH_PIPE_SPEC, VP_VEH_PIPE_BASE,
    VP_SECTION_COUNT
};
unsigned long long VitaPerfNowUs(void);
void VitaPerfAddUs(int section, unsigned int microseconds);
/* build 95 stats overlay: cumulative readers (no reset, the overlay
   diffs two snapshots over its own window) */
unsigned int VitaPerfSectionUsTotal(int section);
int VitaTraceCounterValue(int counter);
/* section 66: RenderQueue registers its plain main-thread counters
   (commands applied, bytes published, publishes) for the heartbeat
   to read without an atomic add per command */
void VitaPerfRegisterQueueCounters(volatile unsigned int *commands,
                                   volatile unsigned int *bytes,
                                   volatile unsigned int *publishes);
/* ---- CapUnlocker test variant (GTASA_VITA_CAP_UNLOCKER, off by
   default so the section 62 build is unchanged): pin the calling
   thread by role -- 0 main (CPU0), 1 render queue (CPU1),
   2 background (CPU2, plus CPU3/0x80000 when the CapUnlocker
   kernel plugin has unlocked the system core; without it the
   mask falls back to CPU2 alone). Every pin is logged with the
   mask read back, so the log proves whether CPU3 was accepted.
   A no-op in builds without the define. ---- */
void VitaPinCurrentThread(int role, const char *name);
/* swap-to-swap interval from window_vita.cpp: last/max/stalls (>50 ms)
   since the last heartbeat, for cutscene frame pacing */
void VitaTraceFrameTime(int milliseconds);
/* after a cutscene clears (or the game loads), log gameplay frames
   1,2,3,5,10,30,60,120,300,600 with memory/counters: a crash in the
   first frames back in gameplay names its frame */
void VitaTraceArmWatch(const char *label);
void VitaTraceGameplayFrame(const char *where);
/* set once GS_PLAYING_GAME is reached: new shader compiles/links and
   texture uploads are then logged individually (rare in play, and the
   suspects when a cutscene glitches), instead of only in summaries */
void VitaTraceSetGameplay(int on);
int VitaTraceGameplay(void);
/* the critical (acked) form of VitaLog, exported for the benchmark
   variant's bench: lines; VitaStage already used it internally */
void VitaLogCritical(const char *format, ...);

/* ---- comfort batch (Victor, 2026-12-26; comfort_vita.cpp) ----
   Settings kept in sa.ini ([Port] Vita* names via PortSettings), each
   option toggleable with the current behaviour as default unless he
   asked for the new behaviour itself (battery/clock, backup, suspend
   pause and autosave default on, each with its own off switch). */
enum {
    VITA_TOUCH_BACK = 0,      /* back halves L2/R2, as before */
    VITA_TOUCH_OFF = 1,       /* no L2/R2 from touch */
    VITA_TOUCH_BACK_SMALL = 2,/* back outer quarters only */
    VITA_TOUCH_FRONT_TOP = 3  /* front top-left L2, top-right R2 */
};
int VitaComfortTouchMode(void);
int VitaComfortPlayerInHydra(void);  /* build 84: bottom-touch nozzle + L3 gear, Hydra only */
int VitaComfortDeadZone(void);        /* sceCtrl counts, default 16 */
int VitaComfortCamSensitivity(void);  /* percent, default 100 */
int VitaComfortBatteryClock(void);
int VitaComfortShake(void);           /* 0 full, 1 reduced, 2 off */
int VitaComfortMotionBlur(void);
int VitaComfortSaveBackup(void);
int VitaComfortSuspendPause(void);
int VitaComfortAutosave(void);
/* comfort pack 2 (Victor, 2026-12-26): FPS counter (Debug page, off
   by default), aim assist strength (Controls; 0 padrao = the current
   lock-on, 1 desligado, 2 suave, 3 forte), HUD/radar opacity percent
   (Display > HUD page, 100 = current) and light traffic (performance
   page, off = current densities; on = 0.6x cars/peds at spawn) */
int VitaComfortFpsCounter(void);
int VitaComfortAimAssist(void);
int VitaComfortHudOpacity(void);
int VitaComfortRadarOpacity(void);
int VitaComfortLightTraffic(void);
/* menu rows: step one comfort setting by dir (+1/-1), persist + log;
   the clamp form stops at the ends (opacity sliders) */
void VitaComfortStep(int setting, int dir);
void VitaComfortStepClamp(int setting, int dir);
enum {
    VITA_COMFORT_TOUCH, VITA_COMFORT_SENS, VITA_COMFORT_DEADZONE,
    VITA_COMFORT_BATTERY, VITA_COMFORT_SHAKE, VITA_COMFORT_BLUR,
    VITA_COMFORT_BACKUP, VITA_COMFORT_SUSPEND, VITA_COMFORT_AUTOSAVE,
    VITA_COMFORT_FPS, VITA_COMFORT_AIM, VITA_COMFORT_HUD_OPACITY,
    VITA_COMFORT_RADAR_OPACITY, VITA_COMFORT_LIGHT_TRAFFIC,
    VITA_COMFORT_LOGS, VITA_COMFORT_DEBUG_MODE,
    VITA_COMFORT_GROUP_DL
};
/* FPS counter: window_vita.cpp feeds every swap-to-swap interval;
   the draw (Main.cpp Render2dStuff) reads the moving average. No
   allocation, no log per frame: the old loader counter froze the
   game, this one is two floats and one short string a frame */
void VitaComfortFrameTimeUs(unsigned int microseconds);
int VitaComfortFpsText(char *out, unsigned size);
/* build 95: full stats overlay text (multi-line, cached, refreshed
   twice a second) behind the same Debug toggle, off by default */
int VitaComfortStatsText(char *out, unsigned size);
/* build 95 debug options: logs on/off (default on; off suppresses
   every VitaLog line including benchmark output), stats reset and
   a manual marker line for finding a moment in the log */
void VitaLogSetEnabled(int enabled);
/* build 97 corrigida: log ligavel/desligavel separado do modo de
   debug. Debug 0=normal (padrao, benchmark comparavel, ja com as
   medicoes de cenario/coordenadas/falhas/overload no log padrao)
   1=longo (janelas 4x mais frequentes e linha extra de detalhe) */
void VitaDebugSetMode(int mode);
int VitaDebugMode(void);
int VitaLogHeavy(void);
void VitaTraceSetPlayerPos(float x, float y, float z, int area);
int VitaComfortLogs(void);
int VitaComfortDebugMode(void);
int VitaComfortGroupDrawLast(void);
void VitaComfortStatsReset(void);
void VitaComfortLogMarker(void);
/* screenshot from the pause menu: request arms a short countdown so
   the capture is the game after the menu closes, not the menu;
   window_vita.cpp asks Due() at each swap and, when it fires, reads
   the framebuffer before presenting and hands the RGBA pixels (GL
   order, bottom row first) to Submit, which PNG-encodes and writes
   ux0:data/gtasa-pc/screenshots/ on its own thread */
void VitaComfortScreenshotRequest(void);
int VitaComfortScreenshotDue(void);
void VitaComfortScreenshotSubmit(unsigned char *pixels, int width, int height);
/* HUD/radar opacity: a scoped 0-255 alpha multiplier CSprite2d and
   CFont apply while CHud draws (255 = untouched, the default).
   CHud::Draw sets the HUD value, DrawRadar the radar value */
void VitaComfortSetAlphaScale(int scale);
int VitaComfortAlphaScale(void);
/* light traffic spawn factor: 1.0 normally (and during the
   benchmark, whose ruler must not move), 0.6 when the option is on */
float VitaComfortTrafficFactor(void);
/* "23:41  87%" style pause line; returns 0 when the option is off */
int VitaComfortBatteryClockText(char *out, unsigned size);
/* main-loop tick: resume event -> pause before gameplay continues */
void VitaComfortMainLoopTick(unsigned int gameState);
/* gameplay tick (CGame::Process): autosave triggers + mission snapshot */
void VitaComfortGameTick(void);
/* before a slot file is overwritten: copy it to GTASAsf<n>.b.bak */
void VitaComfortBackupSlotFile(int slot);
/* restore the newest slot that has a .bak; 1 when restored */
int VitaComfortRestoreNewestBackup(void);
/* pre-mission snapshot candidate made in this session/world */
int VitaComfortMissionSnapshotReady(void);
int VitaComfortMissionSnapshotFileExists(void);
void VitaComfortInvalidateMissionSnapshot(void);
/* after a load: log restored pos/areas and rescue a limbo save
   (position/area disagreement from a mid-transition comfort save) */
void VitaComfortRecoverLimboAfterLoad(void);
/* front touch on the pause map: 1 + normalised 0..1 coords while held,
   tap flag on release without drag (waypoint), per-frame pan movement
   for one-finger drag and pinch distance ratio for two-finger zoom */
int VitaComfortMapTouch2(float *nx, float *ny, int *tap, float *panDx, float *panDy, float *pinchRatio);
/* front-panel touch for the menus (Victor, 2026-12-26): sampled every
   main-loop pass in VitaComfortMainLoopTick so a touch that began in
   gameplay (front corners L3/R3, front-top L2/R2) is never read as a
   menu gesture when the menu opens under the finger, and a touch that
   began in the menu stays suppressed in gameplay until it lifts.
   The frontend polls once per UserInput: DOWN/UP are queued (a tap
   shorter than a frame still arrives as DOWN then UP), MOVE carries
   the normalised vertical movement since the last poll, and UP's tap
   flag is a short single-finger touch without dragging. A second
   finger cancels the gesture. The map screen does not poll this for
   its rows: VitaComfortMapTouch2 owns the front panel there. */
enum {
    VITA_MENU_TOUCH_NONE = 0,
    VITA_MENU_TOUCH_DOWN,
    VITA_MENU_TOUCH_MOVE,
    VITA_MENU_TOUCH_UP
};
int VitaComfortMenuTouchPoll(float *nx, float *ny, float *dy, int *tap);
/* 1 while the front panel belongs to the menu (menu open, or a touch
   that began in the menu still held after it closed): pads_vita then
   derives no L3/R3 or front-top L2/R2 from the front panel. Back
   panel and a real pad's buttons are untouched either way */
int VitaComfortFrontTouchSuppressed(void);
/* the entered map screen: its front touch is the map's own (pan,
   pinch, waypoint, and front-top L2/R2 zoom), so the suppression
   above lifts there. The frontend reports it each poll; closing the
   menu clears it in the sampler */
void VitaComfortMenuTouchMapActive(int active);
/* battery percent/charging for the pause icon; 0 when readout is off */
int VitaComfortBatteryInfo(int *percent, int *charging);
#if defined(GTASA_VITA_BENCHMARK)
/* ---- benchmark variant (benchmark_vita.cpp + vita_posix.cpp) ----
   Only in the GTASA_VITA_BENCHMARK build. VitaBenchCheckFlag runs in
   main right after the log starts: if ux0:data/gtasa-pc/benchmark.txt
   exists it is consumed (renamed to benchmark.done.txt) and the
   benchmark arms for this boot only; if it cannot be consumed, the
   benchmark does not run and the game opens normally. */
void VitaBenchCheckFlag(void);
int VitaBenchActive(void);
/* the menu's Benchmark item (Victor's request, 2026-12-26): arm from the
   confirmation's Yes instead of the flag file. Returns 1 when this call
   armed it, 0 when already armed. Also consumes a benchmark.txt left
   around, so the next boot cannot repeat the route on its own */
int VitaBenchArmFromMenu(void);
/* the confirmation's Yes (benchmark_vita.cpp): arm + disposable new game */
int VitaBenchMenuStart(void);
/* Select+Start held right now (raw sceCtrl, for the abort gesture) */
int VitaBenchAbortHeld(void);
/* one exact snapshot of the monotonic perf/counter accumulators, the
   audio81 counters, memory and clocks, for per-scene deltas that do
   not depend on the 2 s heartbeat */
typedef struct VitaBenchSnapshot
{
    unsigned long long nowUs;
    unsigned int perf[VP_SECTION_COUNT];
    int counters[VT_COUNTER_COUNT];
    unsigned int audioTicks, audioCmds, audioCoalesced;
    unsigned int audioSvcUs, audioSvcN;
    int audioMask;
    unsigned int queueCmds, queueBytes, queuePublishes;
    unsigned int heapUsedKb, heapFreeKb;
    int userFreeKb, cdramFreeKb;
    int clockArm, clockBus, clockGpu, clockXbar;
} VitaBenchSnapshot;
void VitaBenchTakeSnapshot(VitaBenchSnapshot *out);
/* swap-to-swap frame times in microseconds, recorded only while a
   measured scene runs (window_vita.cpp feeds VitaBenchFrameTimeUs) */
void VitaBenchFrameRecordStart(void);
void VitaBenchFrameRecordStop(void);
int VitaBenchFrameCopy(unsigned int *out, int maxOut);
void VitaBenchFrameTimeUs(unsigned int microseconds);
/* the controller (benchmark_vita.cpp): main-loop tick (frontend
   trigger, abort, watchdog; returns 1 when the game should quit),
   and the gameplay tick called from CGame::Process right after
   CPad::UpdatePads, where synthetic input is applied */
int VitaBenchMainLoopTick(unsigned int gameState);
void VitaBenchGameTick(void);
#endif /* GTASA_VITA_BENCHMARK */
#ifdef __cplusplus
}
#endif

#endif
