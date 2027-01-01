#include <string.h>
#include "AEAudioChannel.h"
#include "AEAudioEnvironment.h"
#include "AEAudioUtility.h"
#include "AEMP3BankLoader.h"
#include "AETrackLoader.h"
#include "AEAudioHardware.h"
#include "AEStreamingChannel.h"
#include "AEStaticChannel.h"
#include "../FrontEnd/Frontend.h"
#include "../Core/Timer.h"
// GetBeatInfo's input delay (#4956): half a frame, in milliseconds a time step (PC's took a fixed 50 ms)
#define BEAT_INPUT_DELAY_MS_PER_STEP (1000.0f / TIMER_STEPS_PER_SECOND / 2.0f)
#include "../Core/Timer.h"
#include "../Maths/Maths.h"
#include "../skeleton/skeleton.h"
#include "../win/win.h"
#include "../win/osw.h"
// IsForeground (Android's has IsForegroundApp in its place)
#include "AEUserRadioTrackManager.h"

// EAX 4.0 (eax.h): EAXDirectSoundCreate8 and the property sets InitialiseEAX sets, which AEAudioChannel.cpp defines
#include "eax.h"

#include "AESmoothFadeThread.h"

// The numbers left bare in this file (#4452), with no name in Android's or the SDKs' headers: the wave formats'
// (16-bit samples, 44100 and 48000 Hz, a 1024-byte probe buffer), the decibel conversions (10 to the dB / 20),
// the volume compression's scale (16383.0f full scale, 6.4f and 0.8f its headroom, 1.2f dB a frame for the loudest
// sound's decay), the 50 ms taken off the track's play time for the beats, the hardware channel counts (24 free 3D
// buffers to mix in hardware, 7 of them kept back, 48 channels mixed in software) and the media scan's 100 ms waits

CAEAudioHardware AEAudioHardware;
CAESmoothFadeThread AESmoothFadeThread;

#if defined(PLATFORM_VITA)
/* Section 81: work distribution, audio service off the main thread.
   Measured on the section 80 log: hwService is ~2.4 ms/frame in dry
   city traffic and ~11 ms/frame in the rain segment (lockWait
   1.3 -> 4.4 ms overlapping), all of it on the main thread inside
   the draw head. Affinity alone was already tested (section 62
   cap-unlocker variant: no gain), so this build moves the work:
   a dedicated audio thread (CPU2+CPU3 mask, CPU3 only when the
   CapUnlocker plugin accepts it, CPU2 alone otherwise -- the
   fourth core is a bonus, never a requirement) runs the whole
   CAEAudioHardware::Service body (CommitDeferredSettings,
   RescaleChannelVolumes, channel SynchPlayback/Service,
   bank-loader UpdateVirtualChannels/readAudioStreams) once per
   tick signalled from the main thread, and executes the channel
   commands the main thread used to run inline (PlaySound,
   StopSound, SetChannelPosition, LoadSoundBank, LoadSound,
   PauseAllSounds, ResumeAllSounds) from a FIFO queue, in order,
   before the tick's service. Everything else stays where it was:
   the sound manager's virtual/prioritisation pass, the track
   managers, speech/police and entity audio still run on the main
   thread (their lists and live entity state are mutated there;
   section 75 audit), and the deferred volume/frequency arrays are
   still written by the main thread and consumed by Rescale, as
   before. GetChannelPlayTimes no longer touches channel objects
   from the main thread (Stop/Service release buffers on the audio
   thread now, so a main-thread read would race the release): it
   copies the play-time snapshot the audio thread publishes after
   each service, at most one tick stale. If the thread fails to
   start, every entry point falls back to the section 80 inline
   behaviour. Counters ride in the perf7 beat line (audio81). */
#include <pthread.h>

extern "C" int sceKernelChangeThreadCpuAffinityMask(int thid, int mask);
extern "C" int sceKernelGetThreadCpuAffinityMask(int thid);
extern "C" int sceKernelGetThreadId(void);
extern "C" int sceKernelGetThreadCurrentPriority(void);
extern "C" int sceKernelDelayThread(unsigned int microseconds);

extern "C" {
volatile unsigned int VitaAudio81Ticks;
volatile unsigned int VitaAudio81Cmds;
volatile unsigned int VitaAudio81Coalesced;
volatile unsigned int VitaAudio81MaxQueue;
volatile unsigned int VitaAudio81SvcUs;
volatile unsigned int VitaAudio81SvcN;
volatile int VitaAudio81Mask;
}

namespace {

enum VitaAudio81CmdType
{
    VITA_A81_PLAY,
    VITA_A81_STOP,
    VITA_A81_SETPOS,
    VITA_A81_LOADBANK,
    VITA_A81_LOADSOUND,
    VITA_A81_PAUSEALL,
    VITA_A81_RESUMEALL
};

struct VitaAudio81Cmd
{
    int type;
    Int16 client;
    UInt16 channel;
    UInt16 soundId;
    Int16 bankSlot;
    Int16 startOffset;
    Int16 flags;
    float freq;
    float x, y, z;
    Bool8 forceFront;
};

const int VITA_A81_QUEUE = 1024;
VitaAudio81Cmd vitaA81Queue[VITA_A81_QUEUE];
int vitaA81Head; /* next slot to fill */
int vitaA81Tail; /* next slot to drain */
int vitaA81Count;
bool vitaA81TickPending;
bool vitaA81Quit;
bool vitaA81Running;
pthread_t vitaA81Thread;
/* No pthread_cond: the 2021 SDK condvar wakeup proved unreliable
   on this port (it never woke the CdStream reader; the semaphore
   shim polls for the same reason, port_semaphore.h). The service
   thread polls the queue/tick flags every 1 ms instead -- a lost
   wake is impossible and 1 ms is nothing next to the ~167 ms of
   queued audio. */
pthread_mutex_t vitaA81Lock = PTHREAD_MUTEX_INITIALIZER;
/* Guards the deferred arrays the main thread writes every frame
   (requested volume/frequency/flags, virtual channel settings)
   against the snapshot copy the service thread takes at each
   tick; Rescale then works on the snapshot, so its destructive
   in-place edits never race a main-thread write. */
pthread_mutex_t vitaA81ArrayLock = PTHREAD_MUTEX_INITIALIZER;
float vitaA81SnapVolume[AE_NUM_PHYSICAL_CHANNELS];
float vitaA81SnapFreq[AE_NUM_PHYSICAL_CHANNELS];
Int16 vitaA81SnapFlags[AE_NUM_PHYSICAL_CHANNELS];
tVirtualChannelSettings vitaA81SnapSettings;
volatile short vitaA81PlayTimes[AE_NUM_PHYSICAL_CHANNELS];
__thread bool vitaA81InThread;

bool VitaA81Active()
{
    return __atomic_load_n(&vitaA81Running, __ATOMIC_ACQUIRE) && !vitaA81InThread;
}

void VitaA81Enqueue(const VitaAudio81Cmd &cmd)
{
    for (;;)
    {
        pthread_mutex_lock(&vitaA81Lock);
        if (vitaA81Count < VITA_A81_QUEUE || vitaA81Quit)
        {
            vitaA81Queue[vitaA81Head] = cmd;
            vitaA81Head = (vitaA81Head + 1) % VITA_A81_QUEUE;
            vitaA81Count++;
            if (vitaA81Count > (int)VitaAudio81MaxQueue)
                VitaAudio81MaxQueue = (unsigned int)vitaA81Count;
            pthread_mutex_unlock(&vitaA81Lock);
            return;
        }
        pthread_mutex_unlock(&vitaA81Lock);
        /* queue full: the service thread drains every poll, so
           this only spins if it is stuck; never drop a command */
        sceKernelDelayThread(1000);
    }
}

void VitaA81SignalTick()
{
    pthread_mutex_lock(&vitaA81Lock);
    if (vitaA81TickPending)
        __sync_fetch_and_add(&VitaAudio81Coalesced, 1);
    vitaA81TickPending = true;
    __sync_fetch_and_add(&VitaAudio81Ticks, 1);
    pthread_mutex_unlock(&vitaA81Lock);
}

void VitaA81Execute(const VitaAudio81Cmd &cmd)
{
    switch (cmd.type)
    {
    case VITA_A81_PLAY:
        AEAudioHardware.PlaySound(cmd.client, cmd.channel, cmd.soundId, cmd.bankSlot,
                                  cmd.startOffset, cmd.flags, cmd.freq);
        break;
    case VITA_A81_STOP:
        AEAudioHardware.StopSound(cmd.client, cmd.channel);
        break;
    case VITA_A81_SETPOS:
    {
        CVector position(cmd.x, cmd.y, cmd.z);
        AEAudioHardware.SetChannelPosition(cmd.client, cmd.channel, &position, cmd.forceFront);
        break;
    }
    case VITA_A81_LOADBANK:
        AEAudioHardware.LoadSoundBank(cmd.soundId, cmd.bankSlot);
        break;
    case VITA_A81_LOADSOUND:
        AEAudioHardware.LoadSound(cmd.soundId, cmd.channel, cmd.bankSlot);
        break;
    case VITA_A81_PAUSEALL:
        AEAudioHardware.PauseAllSounds();
        break;
    case VITA_A81_RESUMEALL:
        AEAudioHardware.ResumeAllSounds();
        break;
    }
    __sync_fetch_and_add(&VitaAudio81Cmds, 1);
}

void *VitaA81ThreadMain(void *)
{
    vitaA81InThread = true;
    int thid = sceKernelGetThreadId();
    int before = sceKernelGetThreadCpuAffinityMask(thid);
    /* CPU2+CPU3: without CapUnlocker the CPU3 bit is refused or
       stripped and the read-back proves it; fall back to CPU2 */
    int rc = sceKernelChangeThreadCpuAffinityMask(thid, 0x00040000 | 0x00080000);
    int after = sceKernelGetThreadCpuAffinityMask(thid);
    if (rc < 0 || !(after & 0x00040000))
    {
        rc = sceKernelChangeThreadCpuAffinityMask(thid, 0x00040000);
        after = sceKernelGetThreadCpuAffinityMask(thid);
    }
    VitaAudio81Mask = after;
    /* priority left at the background default, same as the stream
       and fade threads: raising it is a separate variable and
       could starve the feeder on a shared core */
    VitaLog("audio81: service thread up, affinity %08x -> %08x rc=%d%s, priority %d; "
            "hwService+channel commands off the main thread, tick per frame, 1ms poll",
            before, after, rc, (after & 0x00080000) ? " (CPU3 unlocked)" : " (CPU2, no CapUnlocker)",
            sceKernelGetThreadCurrentPriority());

    static VitaAudio81Cmd batch[VITA_A81_QUEUE];
    for (;;)
    {
        pthread_mutex_lock(&vitaA81Lock);
        if (vitaA81Quit && !vitaA81Count && !vitaA81TickPending)
        {
            pthread_mutex_unlock(&vitaA81Lock);
            break;
        }
        int n = 0;
        while (vitaA81Count)
        {
            batch[n++] = vitaA81Queue[vitaA81Tail];
            vitaA81Tail = (vitaA81Tail + 1) % VITA_A81_QUEUE;
            vitaA81Count--;
        }
        bool tick = vitaA81TickPending;
        vitaA81TickPending = false;
        pthread_mutex_unlock(&vitaA81Lock);

        if (!n && !tick)
        {
            sceKernelDelayThread(1000);
            continue;
        }
        for (int i = 0; i < n; i++)
            VitaA81Execute(batch[i]);
        if (tick)
            AEAudioHardware.Service();
    }
    VitaLog("audio81: service thread stopped");
    return NULL;
}

void VitaA81Start()
{
    if (vitaA81Running)
        return;
    for (int i = 0; i < AE_NUM_PHYSICAL_CHANNELS; i++)
        vitaA81PlayTimes[i] = -1;
    vitaA81Head = vitaA81Tail = vitaA81Count = 0;
    vitaA81TickPending = false;
    vitaA81Quit = false;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    /* 256 KB floor, same as the other game threads (section 33) */
    pthread_attr_setstacksize(&attributes, 256 * 1024);
    int error = pthread_create(&vitaA81Thread, &attributes, VitaA81ThreadMain, NULL);
    pthread_attr_destroy(&attributes);
    if (error != 0)
    {
        VitaLog("audio81: service thread FAILED to start (error %d), inline section 80 behaviour", error);
        return;
    }
    __atomic_store_n(&vitaA81Running, true, __ATOMIC_RELEASE);
}

void VitaA81Stop()
{
    if (!__atomic_load_n(&vitaA81Running, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&vitaA81Running, false, __ATOMIC_RELEASE);
    pthread_mutex_lock(&vitaA81Lock);
    vitaA81Quit = true;
    pthread_mutex_unlock(&vitaA81Lock);
    pthread_join(vitaA81Thread, NULL);
}

} // namespace
#endif /* PLATFORM_VITA */

CAEAudioHardware::CAEAudioHardware()
{
    for (int i = 0; i < AE_NUM_PHYSICAL_CHANNELS; i++)
    {
        m_ClientChannelAllocationList[i] = 0;
        m_fRequestedChannelVolumeList[i] = -1000.0f;
        m_nRequestedChannelSoundFlagsList[i] = 0;
    }

    for (int i = 0; i < AE_NUM_VIRTUAL_CHANNELS; i++)
    {
        m_VirtualChannelSettings.BankSlotIDs[i] = -1;
        m_VirtualChannelSettings.SoundIDs[i] = -1;
    }

    m_fMusicMasterScalingFactor = 1.0f;
    m_fEffectsMasterScalingFactor = 1.0f;
    m_fMusicFaderScalingFactor = 1.0f;
    m_fEffectsFaderScalingFactor = 1.0f;
    m_fStreamFaderScalingFactor = 1.0f;
    m_fNonStreamFaderScalingFactor = 1.0f;

    m_nAvailableChannels = 0;
    m_nDA8 = 0;

    m_bEffectsLoadingDisabled = false;
    m_bInitialised = false;

    m_nReverbEnvironment = -1;
    m_nReverbDepth = EAXREVERB_MINROOM;
}

// The scheduler (logging compiler) issues the immediate stores to BufferDesc and WaveFormat at one priority, so they
// come out in source order, and the GUID's third dword, the one store of the copy whose register isn't reused, ties
// with them: the original stores it after dwSize, so the GUID is copied right after dwSize. Any order with that and
// nChannels before wFormatTag matches (56 of 264 tried).
// PC only, not in Android: makes a 3D buffer and sets EAX's properties through it, which leaves m_nDA8 1 if they
// were set and 2 if not
void CAEAudioHardware::InitialiseEAX()
{
    IDirectSoundBuffer *pDirectSoundBuffer;
    IDirectSound3DBuffer *pDirectSound3DBuffer;
    IKsPropertySet *pPropertySet;
    Int32 Environment;
    Int32 Room;
    GUID PropertySet;
    WAVEFORMATEX WaveFormat;
    DSBUFFERDESC BufferDesc;

    BufferDesc.dwFlags = DSBCAPS_CTRL3D;
    BufferDesc.dwReserved = 0;
    BufferDesc.dwSize = sizeof(DSBUFFERDESC);
    BufferDesc.guid3DAlgorithm = GUID_NULL;
    BufferDesc.lpwfxFormat = &WaveFormat;
    BufferDesc.dwBufferBytes = 1024;
    WaveFormat.nChannels = 1;
    WaveFormat.wFormatTag = WAVE_FORMAT_PCM;
    WaveFormat.cbSize = 0;
    WaveFormat.wBitsPerSample = 16;
    WaveFormat.nSamplesPerSec = 44100;
    WaveFormat.nAvgBytesPerSec = 88200;
    WaveFormat.nBlockAlign = 2;

    if (field_DA0->CreateSoundBuffer(&BufferDesc, &pDirectSoundBuffer, NULL) < 0)
        return;

    if (pDirectSoundBuffer->QueryInterface(IID_IDirectSound3DBuffer, (void **)&pDirectSound3DBuffer) < 0)
        return;

    if (pDirectSoundBuffer && pDirectSound3DBuffer)
    {
        if (pDirectSound3DBuffer->QueryInterface(IID_IKsPropertySet, (void **)&pPropertySet) == 0)
        {
            Environment = EAX_ENVIRONMENT_ROOM;
            Room = EAXREVERB_DEFAULTROOM;
            PropertySet = EAXPROPERTYID_EAX40_FXSlot0;

            if (pPropertySet->Set(EAXPROPERTYID_EAX40_Context, EAXCONTEXT_PRIMARYFXSLOTID, NULL, 0, &PropertySet,
                                  sizeof(GUID)) >= 0 &&
                pPropertySet->Set(EAXPROPERTYID_EAX40_FXSlot0, EAXREVERB_ENVIRONMENT, NULL, 0, &Environment,
                                  sizeof(Environment)) >= 0 &&
                pPropertySet->Set(EAXPROPERTYID_EAX40_FXSlot0, EAXREVERB_ROOM, NULL, 0, &Room, sizeof(Room)) >= 0)
                m_nDA8 = 1;

            if (pPropertySet)
                pPropertySet->Release();
        }

        if (!m_nDA8)
            m_nDA8 = 2;
    }

    if (pDirectSound3DBuffer)
        pDirectSound3DBuffer->Release();
    pDirectSound3DBuffer = NULL;

    if (pDirectSoundBuffer)
    {
        pDirectSoundBuffer->Release();
        pDirectSoundBuffer = NULL;
    }
}

void CAEAudioHardware::Terminate()
{
#if defined(PLATFORM_VITA)
    /* section 81: stop the service thread before any channel or
       loader it touches is deleted below */
    VitaA81Stop();
#endif
    m_bInitialised = false;

    m_streamThread.Stop();
    AESmoothFadeThread.Stop();

    m_streamThread.WaitForExit();
    AESmoothFadeThread.WaitForExit();

    for (UInt32 i = 0; i < AE_NUM_PHYSICAL_CHANNELS; i++)
    {
        if (m_pPhysicalAudioChannels[i])
        {
            delete m_pPhysicalAudioChannels[i];
            m_pPhysicalAudioChannels[i] = NULL;
        }
    }

    if (m_pBankLoader)
    {
        delete m_pBankLoader;
        m_pBankLoader = NULL;
    }
    if (m_pTrackLoader)
    {
        delete m_pTrackLoader;
        m_pTrackLoader = NULL;
    }

    if (field_E0C)
        field_E0C->Release();
    field_E0C = NULL;

    if (field_DA0)
        field_DA0->Release();
    field_DA0 = NULL;
}

void CAEAudioHardware::Service()
{
#if defined(PLATFORM_VITA)
    /* section 81: from the main thread this only signals the tick;
       the body below runs on the audio service thread. Busy-wait
       callers (bank loading, radio/cutscene stop loops) still make
       progress because each of their iterations signals a tick and
       the service thread runs the body as fast as it can. */
    if (VitaA81Active())
    {
        VitaA81SignalTick();
        return;
    }
    unsigned long long vitaA81SvcStart = vitaA81InThread ? VitaPerfNowUs() : 0;
    if (vitaA81InThread)
    {
        /* snapshot the deferred arrays/settings the main thread
           writes, under the same lock its setters take */
        pthread_mutex_lock(&vitaA81ArrayLock);
        memcpy(vitaA81SnapVolume, m_fRequestedChannelVolumeList, sizeof(vitaA81SnapVolume));
        memcpy(vitaA81SnapFreq, m_fRequestedChannelFrequencyScalingFactors, sizeof(vitaA81SnapFreq));
        memcpy(vitaA81SnapFlags, m_nRequestedChannelSoundFlagsList, sizeof(vitaA81SnapFlags));
        vitaA81SnapSettings = m_VirtualChannelSettings;
        pthread_mutex_unlock(&vitaA81ArrayLock);
    }
#endif
    IsForeground();

    field_E0C->CommitDeferredSettings();

    RescaleChannelVolumes();

    if (m_nDA8)
        UpdateReverbEnvironment();

    for (int i = 1; i < m_nNumAudioChannels; i++)
        m_pPhysicalAudioChannels[i]->SynchPlayback();

    for (int i = 1; i < m_nNumAudioChannels; i++)
        m_pPhysicalAudioChannels[i]->Service();

#if defined(PLATFORM_VITA)
    m_pBankLoader->UpdateVirtualChannels(vitaA81InThread ? &vitaA81SnapSettings : &m_VirtualChannelSettings,
                                         m_VirtualChannelSoundLengths, m_VirtualChannelLoopTimes);
#else
    m_pBankLoader->UpdateVirtualChannels(&m_VirtualChannelSettings, m_VirtualChannelSoundLengths,
                                         m_VirtualChannelLoopTimes);
#endif
    m_pBankLoader->readAudioStreams();
#if defined(PLATFORM_VITA)
    if (vitaA81InThread)
    {
        /* publish play times for the main thread's snapshot reads */
        for (int i = 0; i < AE_NUM_PHYSICAL_CHANNELS; i++)
            vitaA81PlayTimes[i] = (i >= 1 && i < m_nNumAudioChannels && m_pPhysicalAudioChannels[i])
                                      ? (short)m_pPhysicalAudioChannels[i]->GetPlayTime()
                                      : -1;
        __sync_fetch_and_add(&VitaAudio81SvcUs,
                             (unsigned int)(VitaPerfNowUs() - vitaA81SvcStart));
        __sync_fetch_and_add(&VitaAudio81SvcN, 1);
    }
#endif
}

void CAEAudioHardware::PlaySound(Int16 ClientHandle, UInt16 Channel, UInt16 SoundID, UInt16 BankSlotID,
                                 Int16 StartOffsetMs, Int16 SoundFlags, float FrequencyFac)
{
#if defined(PLATFORM_VITA)
    if (VitaA81Active())
    {
        VitaAudio81Cmd cmd = {};
        cmd.type = VITA_A81_PLAY;
        cmd.client = ClientHandle;
        cmd.channel = Channel;
        cmd.soundId = SoundID;
        cmd.bankSlot = BankSlotID;
        cmd.startOffset = StartOffsetMs;
        cmd.flags = SoundFlags;
        cmd.freq = FrequencyFac;
        VitaA81Enqueue(cmd);
        return;
    }
#endif
    UInt32 numBytes;
    UInt16 freq, channel;
    void *buf;
    int loopStartOffset;
    long int SoundLengthMs;

    if (ClientHandle >= 0 && Channel < m_ClientChannelAllocationList[ClientHandle])
    {
        buf = m_pBankLoader->GetSoundBuffer(SoundID, BankSlotID, &numBytes, &freq);
        if (buf)
        {
            loopStartOffset = m_pBankLoader->GetLoopOffset(SoundID, BankSlotID);

            channel = ClientHandle + Channel;

            if (channel <= AE_NUM_PHYSICAL_CHANNELS)
            {
                if (((CAEStaticChannel *)m_pPhysicalAudioChannels[channel])
                        ->SetAudioData(buf, numBytes, SoundID, BankSlotID, loopStartOffset, freq))
                {
                    if (StartOffsetMs < 0)
                        StartOffsetMs = 0;

                    SoundLengthMs = m_pPhysicalAudioChannels[channel]->GetLength();

                    if ((SoundFlags & AE_CHANNEL_START_PERCENTAGE) && StartOffsetMs > 0)
                        StartOffsetMs = (Int16)CMaths::Floor(SoundLengthMs * (StartOffsetMs / 100.0f));

                    if (StartOffsetMs > SoundLengthMs)
                        StartOffsetMs = SoundLengthMs;

                    if (m_nDA8)
                    {
                        Bool8 bSomething = true;
                        if (SoundFlags & AE_CHANNEL_FRONT_END_UNPAUSABLE)
                            bSomething = false;
                        m_pPhysicalAudioChannels[channel]->UpdateEnvironmentWithSoundType(bSomething);
                    }

                    m_pPhysicalAudioChannels[channel]->Play(StartOffsetMs, SoundFlags, FrequencyFac);

#if defined(PLATFORM_VITA)
                    pthread_mutex_lock(&vitaA81ArrayLock);
#endif
                    m_nRequestedChannelSoundFlagsList[ClientHandle + Channel] = SoundFlags;
#if defined(PLATFORM_VITA)
                    pthread_mutex_unlock(&vitaA81ArrayLock);
#endif
                    m_pPhysicalAudioChannels[channel]->SetFlags(SoundFlags);
                }
            }
        }
    }
}

UInt16 CAEAudioHardware::GetNumAvailableChannels()
{
    return m_nAvailableChannels;
}

void CAEAudioHardware::GetChannelPlayTimes(Int16 ClientHandle, Int16 *pPlayTimes)
{
    UInt32 firstChannel = ClientHandle;
    UInt32 numChannels = m_ClientChannelAllocationList[ClientHandle];
    UInt32 idx = 0;

    // A fix of PC's own bug (#4427, the wiki's Fixes page). PC's loop stopped at `firstChannel + numChannels - 1`
    // (Android's too), so the client's last channel was never written: the sound manager's m_ChannelPosition (a new
    // Int16[] nothing clears) kept whatever the heap held for it. That channel is used only when all the others are
    // busy, and a sound on it then got that value as its play time every frame: -1 dropped it from the sound manager
    // after one frame while it went on playing, and anything else held it (and the channel) as playing until the
    // priority pass pushed it out, a minute or more. Every channel of the client is written now
    if (pPlayTimes)
    {
#if defined(PLATFORM_VITA)
        /* section 81: snapshot published by the service thread;
           touching the channel objects here would race the buffer
           release in Stop/Service on that thread */
        if (VitaA81Active())
        {
            for (UInt32 i = firstChannel; i < firstChannel + numChannels; i++)
                pPlayTimes[idx++] = i < AE_NUM_PHYSICAL_CHANNELS ? vitaA81PlayTimes[i] : -1;
            return;
        }
#endif
        for (UInt32 i = firstChannel; i < firstChannel + numChannels; i++)
            pPlayTimes[idx++] = (UInt16)m_pPhysicalAudioChannels[i]->GetPlayTime();
    }
}

void CAEAudioHardware::SetChannelVolume(Int16 ClientHandle, UInt16 Channel, float fVolume, Bool8 bInvertPhase)
{
    if (ClientHandle >= 0 && Channel < m_ClientChannelAllocationList[ClientHandle])
    {
#if defined(PLATFORM_VITA)
        pthread_mutex_lock(&vitaA81ArrayLock);
#endif
        m_fRequestedChannelVolumeList[ClientHandle + Channel] = fVolume;
#if defined(PLATFORM_VITA)
        pthread_mutex_unlock(&vitaA81ArrayLock);
#endif
    }
}

void CAEAudioHardware::LoadSoundBank(UInt16 BankID, Int16 BankSlotID)
{
#if defined(PLATFORM_VITA)
    if (VitaA81Active())
    {
        if (!m_bEffectsLoadingDisabled)
        {
            VitaAudio81Cmd cmd = {};
            cmd.type = VITA_A81_LOADBANK;
            cmd.soundId = BankID;
            cmd.bankSlot = BankSlotID;
            VitaA81Enqueue(cmd);
        }
        return;
    }
#endif
    if (!m_bEffectsLoadingDisabled)
        m_pBankLoader->LoadSoundBank(BankID, BankSlotID);
}

Bool8 CAEAudioHardware::IsSoundBankLoaded(UInt16 BankID, Int16 BankSlotID)
{
    return m_pBankLoader->IsSoundBankLoaded(BankID, BankSlotID);
}

UInt8 CAEAudioHardware::GetSoundBankLoadingStatus(UInt16 BankID, Int16 BankSlotID)
{
    return m_pBankLoader->GetSoundBankLoadingStatus(BankID, BankSlotID);
}

void CAEAudioHardware::StopSound(Int16 ClientHandle, UInt16 Channel)
{
#if defined(PLATFORM_VITA)
    if (VitaA81Active())
    {
        VitaAudio81Cmd cmd = {};
        cmd.type = VITA_A81_STOP;
        cmd.client = ClientHandle;
        cmd.channel = Channel;
        VitaA81Enqueue(cmd);
        return;
    }
#endif
    if (ClientHandle >= 0 && Channel < m_ClientChannelAllocationList[ClientHandle])
    {
        if (m_pPhysicalAudioChannels[ClientHandle + Channel])
            m_pPhysicalAudioChannels[ClientHandle + Channel]->Stop();
    }
}

void CAEAudioHardware::SetChannelPosition(Int16 ClientHandle, UInt16 Channel, CVector *pPosition, Bool8 bForceFront)
{
#if defined(PLATFORM_VITA)
    if (VitaA81Active())
    {
        VitaAudio81Cmd cmd = {};
        cmd.type = VITA_A81_SETPOS;
        cmd.client = ClientHandle;
        cmd.channel = Channel;
        cmd.x = pPosition->x;
        cmd.y = pPosition->y;
        cmd.z = pPosition->z;
        cmd.forceFront = bForceFront;
        VitaA81Enqueue(cmd);
        return;
    }
#endif
    if (ClientHandle >= 0 && Channel < m_ClientChannelAllocationList[ClientHandle])
    {
        if (m_pPhysicalAudioChannels[ClientHandle + Channel])
            m_pPhysicalAudioChannels[ClientHandle + Channel]->SetPosition(pPosition);
    }
}

void CAEAudioHardware::SetChannelFrequencyScalingFactor(Int16 ClientHandle, UInt16 Channel, float fScalingFactor)
{
    if (ClientHandle >= 0 && Channel < m_ClientChannelAllocationList[ClientHandle])
    {
#if defined(PLATFORM_VITA)
        pthread_mutex_lock(&vitaA81ArrayLock);
#endif
        m_fRequestedChannelFrequencyScalingFactors[ClientHandle + Channel] = fScalingFactor;
#if defined(PLATFORM_VITA)
        pthread_mutex_unlock(&vitaA81ArrayLock);
#endif
    }
}

// A fix of PC's own frame-rate dependence (#4956, GTA_FIXES: the wiki's Fixes page). RescaleChannelVolumes, once a
// frame from Service, ducks every other sound under the loudest one above 0 dB (an explosion, a gunshot's crack,
// mission dialogue) and lets them back up by 1.2 dB a frame once it's gone (0.5 dB for a sound with
// AE_CHANNEL_SMOOTH_DUCKING), so 6 dB came back in 0.2 s at 25 fps, 0.04 s at 140 and 0.02 s at 300. Here the steps are
// a time step's, half PC's a frame, so at 25 fps (2.0 of time step) nothing changes
#define AE_DUCKING_RELEASE(step) ((step)*0.5f * CTimer::GetTimeStep())

void CAEAudioHardware::RescaleChannelVolumes()
{
#if defined(PLATFORM_VITA)
    /* section 81: on the service thread, work on the tick snapshot
       of the deferred arrays (see vitaA81Snap*), never on the live
       arrays the main thread is writing; inline runs keep the
       original in-place semantics exactly */
    float *reqVolumeList = vitaA81InThread ? vitaA81SnapVolume : m_fRequestedChannelVolumeList;
    float *reqFreqList = vitaA81InThread ? vitaA81SnapFreq : m_fRequestedChannelFrequencyScalingFactors;
    Int16 *reqFlagsList = vitaA81InThread ? vitaA81SnapFlags : m_nRequestedChannelSoundFlagsList;
#else
    float *reqVolumeList = m_fRequestedChannelVolumeList;
    float *reqFreqList = m_fRequestedChannelFrequencyScalingFactors;
    Int16 *reqFlagsList = m_nRequestedChannelSoundFlagsList;
#endif
    Bool8 bLoudestIsSmoothDucking = false, bLoudestFrontendIsSmoothDucking = false;
    Int16 SoundLengthMs;
    int Channel;
    float fLoudest = 0.0f, fLoudestFrontend = 0.0f, fTotalCompressableVolume = 0.0f;
    float fTotalUncompressableVolume = 0.0f, fCompressedHardwareScalingFactor;
    float fCompressionContribution;

    for (Channel = 0; Channel < m_nNumAudioChannels; Channel++)
    {
        if (m_pPhysicalAudioChannels[Channel] && m_pPhysicalAudioChannels[Channel]->GetPlayTime() != -1)
        {
            if (reqVolumeList[Channel] > fLoudest)
            {
                fLoudest = reqVolumeList[Channel];
                bLoudestIsSmoothDucking = (reqFlagsList[Channel] & AE_CHANNEL_SMOOTH_DUCKING) != 0;
            }

            if (reqFlagsList[Channel] & AE_CHANNEL_FRONT_END)
            {
                if (reqVolumeList[Channel] > fLoudestFrontend)
                {
                    fLoudestFrontend = reqVolumeList[Channel];
                    bLoudestFrontendIsSmoothDucking =
                        (reqFlagsList[Channel] & AE_CHANNEL_SMOOTH_DUCKING) != 0;
                }
            }
        }
        else
            reqVolumeList[Channel] = AE_VOLUME_SILENT;
    }

    if (fLoudest < m_fLoudestOverallSoundVolumeLastFrame)
    {
        if (m_bLoudestOverallSoundWasSmoothDucking)
        {
            if (m_fLoudestOverallSoundVolumeLastFrame - AE_DUCKING_RELEASE(0.5f) > fLoudest)
            {
                fLoudest = m_fLoudestOverallSoundVolumeLastFrame - AE_DUCKING_RELEASE(0.5f);
                bLoudestIsSmoothDucking = true;
            }
        }
        else
            fLoudest = CMaths::Max(m_fLoudestOverallSoundVolumeLastFrame - AE_DUCKING_RELEASE(1.2f), fLoudest);
    }

    if (fLoudestFrontend < m_fLoudestFrontendSoundVolumeLastFrame)
    {
        if (m_bLoudestFrontendSoundWasSmoothDucking)
        {
            if (m_fLoudestFrontendSoundVolumeLastFrame - AE_DUCKING_RELEASE(0.5f) > fLoudestFrontend)
            {
                fLoudestFrontend = m_fLoudestFrontendSoundVolumeLastFrame - AE_DUCKING_RELEASE(0.5f);
                bLoudestFrontendIsSmoothDucking = true;
            }
        }
        else
            fLoudestFrontend = MAX(m_fLoudestFrontendSoundVolumeLastFrame - AE_DUCKING_RELEASE(1.2f), fLoudestFrontend);
    }

    for (Channel = 0; Channel < m_nNumAudioChannels; Channel++)
    {
        if (reqFlagsList[Channel] & AE_CHANNEL_UNDUCKABLE)
        {
            reqVolumeList[Channel] = MIN(reqVolumeList[Channel], 0.0f);
        }
        else
        {
            if (reqFlagsList[Channel] & AE_CHANNEL_FRONT_END)
                reqVolumeList[Channel] -= fLoudestFrontend;
            else
                reqVolumeList[Channel] -= fLoudest;
        }

        m_fLinearChannelVolumeList[Channel] = CMaths::Pow(10.0f, reqVolumeList[Channel] / 20.0f);

        if (reqFlagsList[Channel] & AE_CHANNEL_UNCOMPRESSABLE)
            fTotalUncompressableVolume += m_fLinearChannelVolumeList[Channel];
        else if ((reqFlagsList[Channel] & AE_CHANNEL_ROLLED_OFF) &&
                 m_pPhysicalAudioChannels[Channel] && m_pPhysicalAudioChannels[Channel]->GetPlayTime() >= 0)
        {
            SoundLengthMs = (Int16)(m_pPhysicalAudioChannels[Channel]->GetLength());
            fCompressionContribution = m_fLinearChannelVolumeList[Channel] *
                                       (float)(SoundLengthMs - m_pPhysicalAudioChannels[Channel]->GetPlayTime()) /
                                       (float)SoundLengthMs;
            if (fCompressionContribution < 0.0f)
                fCompressionContribution = 0.0f;
            else if (fCompressionContribution > m_fLinearChannelVolumeList[Channel])
                fCompressionContribution = m_fLinearChannelVolumeList[Channel];
            fTotalCompressableVolume += fCompressionContribution;
        }
        else
            fTotalCompressableVolume += m_fLinearChannelVolumeList[Channel];
    }

    m_fLoudestFrontendSoundVolumeLastFrame = fLoudestFrontend;
    m_fLoudestOverallSoundVolumeLastFrame = fLoudest;
    m_bLoudestFrontendSoundWasSmoothDucking = bLoudestFrontendIsSmoothDucking;
    m_bLoudestOverallSoundWasSmoothDucking = bLoudestIsSmoothDucking;

    if (fTotalCompressableVolume == 0.0f)
        fCompressedHardwareScalingFactor = 0.0f;
    else
    {
        fCompressedHardwareScalingFactor =
            ((6.4f - (fTotalUncompressableVolume * 0.8f)) * 16383.0f) / fTotalCompressableVolume;
    }

    if (fCompressedHardwareScalingFactor > 16383.0f)
        fCompressedHardwareScalingFactor = 16383.0f;

    for (Channel = 0; Channel < m_nNumAudioChannels; Channel++)
    {
        if (reqFlagsList[Channel] & AE_CHANNEL_UNCOMPRESSABLE)
            m_fLinearChannelVolumeList[Channel] *= 16383.0f;
        else
            m_fLinearChannelVolumeList[Channel] *= fCompressedHardwareScalingFactor;

        if (reqFlagsList[Channel] & AE_CHANNEL_MUSIC_MASTERED)
            m_fLinearChannelVolumeList[Channel] *= m_fMusicMasterScalingFactor * m_fMusicFaderScalingFactor;
        else
            m_fLinearChannelVolumeList[Channel] *= m_fEffectsMasterScalingFactor * m_fEffectsFaderScalingFactor;

        if (reqFlagsList[Channel] & AE_CHANNEL_STREAM)
            m_fLinearChannelVolumeList[Channel] *= m_fStreamFaderScalingFactor;
        else
            m_fLinearChannelVolumeList[Channel] *= m_fNonStreamFaderScalingFactor;

        if (m_fLinearChannelVolumeList[Channel] == 0.0f)
        {
            if (m_pPhysicalAudioChannels[Channel])
                m_pPhysicalAudioChannels[Channel]->SetVolume(AE_VOLUME_SILENT);
        }
        else
        {
            if (m_pPhysicalAudioChannels[Channel])
                m_pPhysicalAudioChannels[Channel]->SetVolume(
                    CAEAudioUtility::AudioLog10(m_fLinearChannelVolumeList[Channel] / 16383.0f) * 20.0f);
        }

        if (m_pPhysicalAudioChannels[Channel])
            m_pPhysicalAudioChannels[Channel]->SetFrequencyScalingFactor(
                reqFreqList[Channel]);
    }
}

void CAEAudioHardware::UpdateReverbEnvironment()
{
    Int8 Environment;
    Int32 Depth;

    CAEAudioEnvironment::GetReverbEnvironmentAndDepth(&Environment, &Depth);

    if (Environment == m_nReverbEnvironment && Depth == m_nReverbDepth)
        return;

    for (int i = 0; i < m_nNumAudioChannels; i++)
    {
        if (m_pPhysicalAudioChannels[i] && m_pPhysicalAudioChannels[i]->SetReverbAndDepth(Environment, Depth))
        {
            m_nReverbEnvironment = Environment;
            m_nReverbDepth = Depth;
            return;
        }
    }
}

float CAEAudioHardware::GetSoundHeadroom(UInt16 SoundID, Int16 BankSlotID)
{
    return m_pBankLoader->GetSoundHeadroom(SoundID, BankSlotID);
}

void CAEAudioHardware::EnableEffectsLoading()
{
    m_bEffectsLoadingDisabled = false;
}

void CAEAudioHardware::DisableEffectsLoading()
{
    m_bEffectsLoadingDisabled = true;
}

void CAEAudioHardware::RequestVirtualChannelSoundInfo(UInt16 VirtualChannel, UInt16 SoundID, UInt16 BankSlotID)
{
    if (VirtualChannel < AE_NUM_VIRTUAL_CHANNELS)
    {
#if defined(PLATFORM_VITA)
        pthread_mutex_lock(&vitaA81ArrayLock);
#endif
        m_VirtualChannelSettings.BankSlotIDs[VirtualChannel] = BankSlotID;
        m_VirtualChannelSettings.SoundIDs[VirtualChannel] = SoundID;
#if defined(PLATFORM_VITA)
        pthread_mutex_unlock(&vitaA81ArrayLock);
#endif
    }
}

void CAEAudioHardware::GetVirtualChannelSoundLengths(Int16 *pSoundLengths)
{
    memcpy(pSoundLengths, m_VirtualChannelSoundLengths, sizeof(m_VirtualChannelSoundLengths));
}

void CAEAudioHardware::GetVirtualChannelSoundLoopStartTimes(Int16 *pSoundLoopStartTimes)
{
    memcpy(pSoundLoopStartTimes, m_VirtualChannelLoopTimes, sizeof(m_VirtualChannelLoopTimes));
}

void CAEAudioHardware::LoadSound(UInt16 BankID, UInt16 SoundID, Int16 BankSlotID)
{
#if defined(PLATFORM_VITA)
    if (VitaA81Active())
    {
        if (!m_bEffectsLoadingDisabled)
        {
            VitaAudio81Cmd cmd = {};
            cmd.type = VITA_A81_LOADSOUND;
            cmd.soundId = BankID;
            cmd.channel = SoundID;
            cmd.bankSlot = BankSlotID;
            VitaA81Enqueue(cmd);
        }
        return;
    }
#endif
    if (!m_bEffectsLoadingDisabled)
        m_pBankLoader->LoadSound(BankID, SoundID, BankSlotID);
}

Bool8 CAEAudioHardware::IsSoundLoaded(UInt16 BankID, UInt16 SoundID, Int16 BankSlotID)
{
    return m_pBankLoader->IsSoundLoaded(BankID, SoundID, BankSlotID);
}

UInt8 CAEAudioHardware::GetSoundLoadingStatus(UInt16 BankID, UInt16 SoundID, Int16 BankSlotID)
{
    return m_pBankLoader->GetSoundLoadingStatus(BankID, SoundID, BankSlotID);
}

void CAEAudioHardware::PlayTrack(unsigned int TrackID, int NextTrackID, unsigned int StartOffsetMs, char TrackFlags,
                                 bool bUserTrack, bool bUserNextTrack)
{
    m_cTrackFlags = TrackFlags;

    m_streamThread.PlayTrack(TrackID, NextTrackID, StartOffsetMs, TrackFlags, bUserTrack, bUserNextTrack);
}

void CAEAudioHardware::StartTrackPlayback()
{
    m_pStreamingChannel->Play(0, m_cTrackFlags, 1.0f);
}

void CAEAudioHardware::StopTrack()
{
    m_streamThread.StopTrack();
}

long int CAEAudioHardware::GetTrackPlayTime()
{
    return m_streamThread.GetTrackPlayTime();
}

long int CAEAudioHardware::GetTrackLengthMs()
{
    return m_streamThread.GetTrackLengthMs();
}

int CAEAudioHardware::GetActiveTrackID()
{
    return m_streamThread.GetActiveTrackID();
}

int CAEAudioHardware::GetPlayingTrackID()
{
    return m_streamThread.GetPlayingTrackID();
}

void CAEAudioHardware::GetBeatInfo(tBeatInfo *pComplexBeatInfo)
{
    if (GetActiveTrackID() == -1)
    {
        gBeatInfo.bBeatInfoPresent = false;
        memset(gBeatInfo.BeatWindow, 0, sizeof(gBeatInfo.BeatWindow));
        return;
    }

    tTrackHeader *header = m_pTrackLoader->ReadTrackHeader(GetActiveTrackID());

    tBeatInfoBeat *pTrackBeatInfo = header->BeatInfoList;

    int PlayTimeMs = GetTrackPlayTime();

    int BeatIndex = 0, BeatIndex2;
    int LastBeatIndex;

    if (PlayTimeMs < 0 || pTrackBeatInfo[0].Time < 0)
    {
        // a paused track keeps the last frame's beat window
        if (PlayTimeMs != STREAM_STATUS_PAUSED)
        {
            gBeatInfo.bBeatInfoPresent = false;
            memset(gBeatInfo.BeatWindow, 0, sizeof(gBeatInfo.BeatWindow));
        }
    }
    else
    {
        LastBeatIndex = gBeatInfo.BeatNumber;
        if (LastBeatIndex >= 0)
            // A behaviour change at the user's request (#4956, "re-centre and widen slightly"; the scripts' wider
            // windows are sa_scm_sources'): PC judged the beat minigames' presses against the play time less a fixed
            // 50 ms, so a press on the beat counted as 50 ms early less the frame's input delay: up to 46 ms early at
            // the 25-30 fps the minigames are held to, against the Perfect window's 35 ms. A press is seen at the pad
            // update after it, on average half a frame late, so that half frame is taken off instead: a press on
            // the beat is judged on it, at any frame rate. The arrows, drawn from the same times, now reach the ring
            // half a frame after the beat where they reached it 50 ms after
            PlayTimeMs = MAX(0, PlayTimeMs - (int)(CTimer::ms_fTimeStepNonClipped * BEAT_INPUT_DELAY_MS_PER_STEP));

        gBeatInfo.bBeatInfoPresent = true;
        gBeatInfo.BeatTypeThisFrame = 0;
        gBeatInfo.BeatNumber = -1;

        memset(gBeatInfo.BeatWindow, 0, sizeof(gBeatInfo.BeatWindow));

        while (pTrackBeatInfo[BeatIndex].Time < PlayTimeMs && pTrackBeatInfo[BeatIndex].Type > 0)
            BeatIndex++;

        if (pTrackBeatInfo[BeatIndex].Type > 0)
        {
            if (BeatIndex != LastBeatIndex && BeatIndex > 0)
                gBeatInfo.BeatTypeThisFrame = pTrackBeatInfo[BeatIndex - 1].Type;

            for (BeatIndex2 = 1; BeatIndex2 <= BEAT_WINDOW_HALF; BeatIndex2++)
            {
                if ((BeatIndex - BeatIndex2) >= 0)
                {
                    gBeatInfo.BeatWindow[BEAT_WINDOW_HALF - BeatIndex2].Time =
                        pTrackBeatInfo[BeatIndex - BeatIndex2].Time - PlayTimeMs;
                    gBeatInfo.BeatWindow[BEAT_WINDOW_HALF - BeatIndex2].Type =
                        pTrackBeatInfo[BeatIndex - BeatIndex2].Type;
                }
            }

            for (BeatIndex2 = 0; BeatIndex2 < BEAT_WINDOW_HALF; BeatIndex2++)
            {
                if (BeatIndex + BeatIndex2 < MAX_TRACK_BEATS && pTrackBeatInfo[BeatIndex + BeatIndex2].Type > 0)
                {
                    gBeatInfo.BeatWindow[BEAT_WINDOW_HALF + BeatIndex2].Time =
                        pTrackBeatInfo[BeatIndex + BeatIndex2].Time - PlayTimeMs;
                    gBeatInfo.BeatWindow[BEAT_WINDOW_HALF + BeatIndex2].Type =
                        pTrackBeatInfo[BeatIndex + BeatIndex2].Type;
                }
            }

            gBeatInfo.BeatNumber = BeatIndex;
        }
        else
        {
            if (BeatIndex > 0)
            {
                for (BeatIndex2 = 1; BeatIndex2 <= BEAT_WINDOW_HALF; BeatIndex2++)
                {
                    if ((BeatIndex - BeatIndex2) >= 0)
                    {
                        gBeatInfo.BeatWindow[BEAT_WINDOW_HALF - BeatIndex2].Time =
                            pTrackBeatInfo[BeatIndex - BeatIndex2].Time - PlayTimeMs;
                        gBeatInfo.BeatWindow[BEAT_WINDOW_HALF - BeatIndex2].Type =
                            pTrackBeatInfo[BeatIndex - BeatIndex2].Type;
                    }
                }
            }
        }
    }

    *pComplexBeatInfo = gBeatInfo;
    delete header;
}

void CAEAudioHardware::SetBassSetting(Int8 bassSetting, float fScalingFactor)
{
    m_nBassSetting = bassSetting;
    m_fBassFactor = fScalingFactor;

    m_pStreamingChannel->SetBassEQ(bassSetting, fScalingFactor);
}

void CAEAudioHardware::DisableBassEq()
{
    m_pStreamingChannel->SetBassEQ(BASS_EQ_NORMAL, 0.0f);
}

void CAEAudioHardware::EnableBassEq()
{
    m_pStreamingChannel->SetBassEQ(m_nBassSetting, m_fBassFactor);
}

void CAEAudioHardware::SetChannelFlags(Int16 ClientHandle, UInt16 Channel, Int16 flags)
{
    if (ClientHandle >= 0 && Channel < m_ClientChannelAllocationList[ClientHandle])
    {
#if defined(PLATFORM_VITA)
        pthread_mutex_lock(&vitaA81ArrayLock);
#endif
        m_nRequestedChannelSoundFlagsList[ClientHandle + Channel] = flags;
#if defined(PLATFORM_VITA)
        pthread_mutex_unlock(&vitaA81ArrayLock);
#endif
    }
}

void CAEAudioHardware::SetMusicMasterScalingFactor(float fScalingFactor)
{
    m_fMusicMasterScalingFactor = fScalingFactor;
}

void CAEAudioHardware::SetEffectsMasterScalingFactor(float fScalingFactor)
{
    m_fEffectsMasterScalingFactor = fScalingFactor;
}

void CAEAudioHardware::SetMusicFaderScalingFactor(float fScalingFactor)
{
    m_fMusicFaderScalingFactor = fScalingFactor;
}

void CAEAudioHardware::SetEffectsFaderScalingFactor(float fScalingFactor)
{
    m_fEffectsFaderScalingFactor = fScalingFactor;
}

float CAEAudioHardware::GetEffectsMasterScalingFactor()
{
    return m_fEffectsMasterScalingFactor;
}

float CAEAudioHardware::GetMusicMasterScalingFactor()
{
    return m_fMusicMasterScalingFactor;
}

float CAEAudioHardware::GetEffectsFaderScalingFactor()
{
    return m_fEffectsFaderScalingFactor;
}

#if defined(PLATFORM_VITA)
float CAEAudioHardware::GetMusicFaderScalingFactor()
{
    return m_fMusicFaderScalingFactor;
}

float CAEAudioHardware::GetStreamFaderScalingFactor()
{
    return m_fStreamFaderScalingFactor;
}

float CAEAudioHardware::GetNonStreamFaderScalingFactor()
{
    return m_fNonStreamFaderScalingFactor;
}
#endif

void CAEAudioHardware::SetStreamFaderScalingFactor(float fScalingFactor)
{
    m_fStreamFaderScalingFactor = fScalingFactor;
}

void CAEAudioHardware::SetNonStreamFaderScalingFactor(float fScalingFactor)
{
    m_fNonStreamFaderScalingFactor = fScalingFactor;
}

Bool8 CAEAudioHardware::IsStreamingFromDVD()
{
    return m_pTrackLoader->IsStreamingFromDVD();
}

char CAEAudioHardware::GetDVDDriveLetter()
{
    return m_pTrackLoader->GetDVDDriveLetter();
}

Bool8 CAEAudioHardware::CheckDVD()
{
    return m_pTrackLoader->isCurrentAudioStreamAvailable();
}

void CAEAudioHardware::PauseAllSounds()
{
#if defined(PLATFORM_VITA)
    if (VitaA81Active())
    {
        VitaAudio81Cmd cmd = {};
        cmd.type = VITA_A81_PAUSEALL;
        VitaA81Enqueue(cmd);
        return;
    }
#endif
    if (m_bInitialised)
    {
        for (int i = 0; i < m_nNumAudioChannels; i++)
            m_pPhysicalAudioChannels[i]->SetFrequencyScalingFactor(0.0f);
    }
}

void CAEAudioHardware::ResumeAllSounds()
{
#if defined(PLATFORM_VITA)
    if (VitaA81Active())
    {
        VitaAudio81Cmd cmd = {};
        cmd.type = VITA_A81_RESUMEALL;
        VitaA81Enqueue(cmd);
        return;
    }
#endif
    if (m_bInitialised)
        RescaleChannelVolumes();
}

// DirectSound's in place of Android's OpenAL: as many channels as the card has free 3D buffers, if it has 24, up to 64,
// with 7 kept for smooth fades, or else 48 in software. The user tracks are scanned first if the menu asks for it
Bool8 CAEAudioHardware::Initialise()
{
    int ScanResult;

    m_pBankLoader = new CAEMP3BankLoader;
    m_pTrackLoader = new CAETrackLoader;

    if (!m_pBankLoader->Initialise())
        return false;

    if (!m_pTrackLoader->Initialise())
        return false;

    CoInitialize(NULL);

#if defined(GTASA_PORT_NO_EAX)
    // a build without Creative's EAX.DLL (the IDE projects' Normal|x64: it has no 64-bit build, #4835): DirectSound
    // itself, as on a card without EAX. InitialiseEAX's property sets then fail and leave m_nDA8 2, as they do there
    HRESULT hr = DirectSoundCreate8(NULL, &field_DA0, NULL);
#else
    HRESULT hr = EAXDirectSoundCreate8(NULL, &field_DA0, NULL);
#endif
    if (FAILED(hr))
        return false;

    field_DAC.dwSize = sizeof(DSCAPS);
    field_DA0->GetCaps(&field_DAC);

    hr = field_DA0->SetCooperativeLevel((HWND)PSGLOBAL(m_field0), DSSCL_PRIORITY);
    if (FAILED(hr))
        return false;

    if (!InitialisePrimaryBuffer(2, 48000, 16))
        return false;

    field_DA0->GetSpeakerConfig(&field_DA4);

    m_pStreamingChannel = new CAEStreamingChannel(field_DA0, 0);
#if defined(PLATFORM_VITA)
    VitaLog("audio-init: primary buffer done, streaming channel + silence buffer next");
#endif
    m_pStreamingChannel->Initialise();
#if defined(PLATFORM_VITA)
    VitaLog("audio-init: streaming channel done (silence playing), static channels next");
#endif

    if (field_DAC.dwFreeHw3DAllBuffers >= 24)
    {
        // Accepted as the original's: RV, PC's own code excludes mobile's form
        // (maintainer, 2026-11-20, #3296; was FAKEMATCH #3324).
        // libGTASA's DWARF declares actualNumHardwareChannels an int (line 310; weak, as mobile's is
        // OpenAL's constant 32); an int is 1 byte off (the 64 clamp's jump)
        UInt32 actualNumHardwareChannels = field_DAC.dwFreeHw3DAllBuffers;
        if (actualNumHardwareChannels >= AE_NUM_PHYSICAL_CHANNELS)
            actualNumHardwareChannels = AE_NUM_PHYSICAL_CHANNELS;

        m_nNumAudioChannels = actualNumHardwareChannels - 7;
        m_bHardwareMixing = true;
        AESmoothFadeThread.SetSmoothFadeLimit(7);
    }
    else
    {
        m_nNumAudioChannels = 48;
        m_bHardwareMixing = false;
        AESmoothFadeThread.SetSmoothFadeLimit(48);
    }

    for (int i = 1; i < m_nNumAudioChannels; i++)
        m_pPhysicalAudioChannels[i] = new CAEStaticChannel(field_DA0, i, m_bHardwareMixing, 44100, 16);

    m_pPhysicalAudioChannels[0] = m_pStreamingChannel;
    m_pPhysicalAudioChannels[0]->SetVolume(AE_VOLUME_SILENT);

    m_nRequestedChannelSoundFlagsList[0] = AE_CHANNEL_FRONT_END | AE_CHANNEL_UNCOMPRESSABLE | AE_CHANNEL_UNDUCKABLE |
                                           AE_CHANNEL_MUSIC_MASTERED | AE_CHANNEL_STREAM;

    if (FrontEndMenuManager.m_PrefsAutoMediaScan)
    {
        userTracksStuff.startUtraxThread();

        for (;;)
        {
            ScanResult = userTracksStuff.GetScanResult();
            if (ScanResult != 1)
                break;
            Sleep(100);
        }
    }

#if defined(PLATFORM_VITA)
    VitaLog("audio-init: static channels done (%d), user tracks + fade/stream threads next", m_nNumAudioChannels);
#endif
    userTracksStuff.InitializeUtrax();
#if defined(PLATFORM_VITA)
    VitaLog("audio-init: user tracks done, smooth-fade thread next");
#endif

    AESmoothFadeThread.Initialise();
    AESmoothFadeThread.Start();
#if defined(PLATFORM_VITA)
    VitaLog("audio-init: smooth-fade thread started, stream thread next");
#endif

    m_streamThread.Initialise(m_pStreamingChannel);
    m_streamThread.Start();
#if defined(PLATFORM_VITA)
    VitaLog("audio-init: stream thread started, AEAudioHardware::Initialise returning");
#endif

    m_nAvailableChannels = m_nNumAudioChannels;

    m_bInitialised = true;

#if defined(PLATFORM_VITA)
    /* section 81: channels and loaders exist; hand the service
       body and channel commands to the audio thread from here */
    VitaA81Start();
#endif

    return true;
}

// Not in Android: the primary buffer, with its format, and the 3D listener from it, at the origin facing +y with -z up
Bool8 CAEAudioHardware::InitialisePrimaryBuffer(UInt16 nChannels, UInt32 nSamplesPerSec, UInt32 wBitsPerSample)
{
    IDirectSoundBuffer *pPrimaryBuffer = NULL;
    DSBUFFERDESC desc;
    WAVEFORMATEX format;

    if (!field_DA0)
        return false;

    memset(&desc, 0, sizeof(desc));
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DSBCAPS_PRIMARYBUFFER | DSBCAPS_CTRL3D;
    desc.dwBufferBytes = 0;
    desc.lpwfxFormat = NULL;

    if (FAILED(field_DA0->CreateSoundBuffer(&desc, &pPrimaryBuffer, NULL)))
        return false;

    memset(&format, 0, sizeof(format));
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = nChannels;
    format.nSamplesPerSec = nSamplesPerSec;
    format.wBitsPerSample = wBitsPerSample;
    format.nBlockAlign = (format.wBitsPerSample / 8) * nChannels;
    format.nAvgBytesPerSec = format.nBlockAlign * nSamplesPerSec;

    if (FAILED(pPrimaryBuffer->SetFormat(&format)))
        return false;

    if (FAILED(pPrimaryBuffer->QueryInterface(IID_IDirectSound3DListener, (void **)&field_E0C)))
    {
        if (pPrimaryBuffer)
            pPrimaryBuffer->Release();
        return false;
    }

    field_E0C->SetPosition(0.0f, 0.0f, 0.0f, DS3D_DEFERRED);
    field_E0C->SetOrientation(0.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, DS3D_DEFERRED);
    field_E0C->SetRolloffFactor(0.0f, DS3D_DEFERRED);
    field_E0C->SetDopplerFactor(0.0f, DS3D_DEFERRED);
    field_E0C->CommitDeferredSettings();

    if (pPrimaryBuffer)
        pPrimaryBuffer->Release();
    pPrimaryBuffer = NULL;

    InitialiseEAX();

    return true;
}
