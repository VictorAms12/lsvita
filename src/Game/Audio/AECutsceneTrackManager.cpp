#include "AECutsceneTrackManager.h"
#include "AEAudioHardware.h"
#include "AEStreamingChannel.h"
#include "AudioTracks.h"
#include "../Core/Timer.h"
// for MIN_HORIZONTAL_ACCEL and handling.cfg's units, which the original's file works out at startup (84c430-84c4d0,
// ahead of its own initialiser): in every section the original has their initialisers, .rdata (85f0b0), .CRT$XCU
// entries (8a46a0) and .bss (b612c0) between AECollisionAudioEntity.cpp's and this file's own, where LINK puts this
// object's. Android's file includes neither
#include "../Core/Camera.h"
#include "../Vehicles/handlingMgr.h"

// from the DWARF (AECutsceneTrackManager.cpp:24): the cutscene track's one channel
enum eCutsceneStreams
{
    CUTSCENE_STREAM,
};

// The numbers left bare in this file (#4452), Android's literals too: the 14 beat tracks a cutscene picks by number,
// and the cutscene track's volume of -3 dB

// PC's fifth entry is AUDIO_TRACK_BEATS_FPRESIDENT (177), where Android's is AUDIO_TRACK_BEATS_GTHANG (178)
Int16 gBeatTrackLookup[14] = {
    AUDIO_TRACK_BEATS_LOWRIDER_EASY,
    AUDIO_TRACK_BEATS_BEACH_PARTY,
    AUDIO_TRACK_BEATS_GTHANG,
    AUDIO_TRACK_BEATS_HOLLYWOOD,
    AUDIO_TRACK_BEATS_FPRESIDENT,
    AUDIO_TRACK_BEATS_BEACH_PARTY,
    AUDIO_TRACK_BEATS_BEACH_PARTY,
    AUDIO_TRACK_BEATS_BEACH_PARTY,
    AUDIO_TRACK_BEATS_BEACH_PARTY,
    AUDIO_TRACK_BEATS_END_CREDITS,
    AUDIO_TRACK_BEATS_PROLOG,
    AUDIO_TRACK_BEATS_MISSION_COMPLETE_RESPECT,
    AUDIO_TRACK_BEATS_MISSION_COMPLETE_MONEY,
    AUDIO_TRACK_BEATS_LOWRIDER_HARD,
};

CAECutsceneTrackManager AECutsceneTrackManager;

void CAECutsceneTrackManager::PlayPreloadedCutsceneTrack()
{
    m_bStartCutscenePlayback = true;
    m_bManuallyPauseTrack = false;
}

void CAECutsceneTrackManager::StopCutsceneTrack()
{
    // An if chain, where Android has a switch: the original compares each status for equality in turn, and cl turns
    // any switch over these four (labels in any order, with or without a default) into a range check
    if (m_nCutsceneStatus == CUTSCENE_STARTING || m_nCutsceneStatus == CUTSCENE_WAITING_TO_PLAY ||
        m_nCutsceneStatus == CUTSCENE_READY_TO_PLAY || m_nCutsceneStatus == CUTSCENE_PLAYING)
        m_nCutsceneStatus = CUTSCENE_STOPPING;

    m_bStartCutscenePlayback = false;
    m_bManuallyPauseTrack = false;
}

Bool8 CAECutsceneTrackManager::IsCutsceneTrackActive()
{
    return m_nCutsceneStatus != CUTSCENE_STOPPED;
}

Int8 CAECutsceneTrackManager::GetCutsceneTrackStatus()
{
    Int8 TrackStatus;

    switch (m_nCutsceneStatus)
    {
    case CUTSCENE_STARTING:
    case CUTSCENE_WAITING_TO_PLAY:
        TrackStatus = CUTSCENE_TRACK_LOADING;
        break;
    case CUTSCENE_READY_TO_PLAY:
        TrackStatus = CUTSCENE_TRACK_LOADED;
        break;
    case CUTSCENE_PLAYING:
        TrackStatus = CUTSCENE_TRACK_PLAYING;
        break;
    case CUTSCENE_STOPPING:
    case CUTSCENE_STOPPING_SILENCED:
    case CUTSCENE_STOPPING_CHANNELS_STOPPED:
    case CUTSCENE_WAITING_TO_STOP:
        TrackStatus = CUTSCENE_TRACK_STOPPING;
        break;
    default:
        TrackStatus = CUTSCENE_TRACK_STOPPED;
        break;
    }

    return TrackStatus;
}

void CAECutsceneTrackManager::PauseTrack(Bool8 On)
{
    m_bManuallyPauseTrack = On;
}

#if defined(PLATFORM_VITA)
/* Services since StartTrackPlayback, for the early fader re-raise in
   CUTSCENE_PLAYING below. File-static: no layout change. */
static int s_cutscenePlayingServices;
static int s_cutsceneFaderLogs;

/* The cutscene track is effects-mastered (no AE_CHANNEL_MUSIC_MASTERED)
   and stream-faded, so its gain is
   10^(-3/20) * effectsMaster * effectsFader * streamFader.
   After loading, the effects fader can still sit at the loading
   tune's ~0: ServiceLoadingTune only raises it 0.005 a call, and
   CCamera::ProcessMusicFade does not apply its fade-in at all while
   the loading tune is active (the section-24 fix keeps the fade
   pending, but nothing raises the fader until the tune stops --
   heard as cutscene sound arriving late, or not at all). A cutscene
   that has just been told to play must be audible from its first
   frame, so raise both faders it depends on here; menu/loading
   sounds are bank sounds on other channels and are untouched, and a
   later script fade-out still applies through ProcessMusicFade once
   the early window below has passed. */
static void VitaRaiseCutsceneFaders(const char *where)
{
    float effectsFader = AEAudioHardware.GetEffectsFaderScalingFactor();
    float streamFader = AEAudioHardware.GetStreamFaderScalingFactor();
    float gain = 0.7079f * AEAudioHardware.GetEffectsMasterScalingFactor() * effectsFader * streamFader;

    bool log = ++s_cutsceneFaderLogs <= 4;
    if (log)
        VitaLog("audio: cutscene start (%s) gain=%.3f effectsMaster=%.3f effectsFader=%.3f streamFader=%.3f "
                "musicFader=%.3f nonStreamFader=%.3f",
                where, gain, AEAudioHardware.GetEffectsMasterScalingFactor(), effectsFader, streamFader,
                AEAudioHardware.GetMusicFaderScalingFactor(), AEAudioHardware.GetNonStreamFaderScalingFactor());

    if (effectsFader < 1.0f)
        AEAudioHardware.SetEffectsFaderScalingFactor(1.0f);
    if (streamFader < 1.0f)
        AEAudioHardware.SetStreamFaderScalingFactor(1.0f);
    if (log && (effectsFader < 1.0f || streamFader < 1.0f))
        VitaLog("audio: cutscene faders raised to 1.0 (was effects=%.3f stream=%.3f), expected gain=%.3f",
                effectsFader, streamFader,
                0.7079f * AEAudioHardware.GetEffectsMasterScalingFactor());
}
#endif

void CAECutsceneTrackManager::StartTrackPlayback()
{
#if defined(PLATFORM_VITA)
    s_cutscenePlayingServices = 0;
    s_cutsceneFaderLogs = 0;
    VitaRaiseCutsceneFaders("StartTrackPlayback");
#endif
    AEAudioHardware.DisableBassEq();
    AEAudioHardware.SetChannelFlags(m_nHardwareClientHandle, CUTSCENE_STREAM,
                                    AE_CHANNEL_FRONT_END | AE_CHANNEL_UNCOMPRESSABLE | AE_CHANNEL_UNDUCKABLE |
                                        AE_CHANNEL_STREAM);
    AEAudioHardware.SetChannelVolume(m_nHardwareClientHandle, CUTSCENE_STREAM, -3.0f, false);
    AEAudioHardware.StartTrackPlayback();
}

void CAECutsceneTrackManager::CheckForPause()
{
    float fFrequencyScalingFactor;

    if (TIMER_PAUSED || m_bManuallyPauseTrack)
        fFrequencyScalingFactor = 0.0f;
    else
        fFrequencyScalingFactor = 1.0f;

    AEAudioHardware.SetChannelFrequencyScalingFactor(m_nHardwareClientHandle, CUTSCENE_STREAM, fFrequencyScalingFactor);
}

void CAECutsceneTrackManager::Service(int TrackPlayTime)
{
    int StreamIndex = 0;  // unused: libGTASA's DWARF (66, const 0)
    // Android has OldPlayTime as an unused local. PC keeps the last play time in a static that starts at -1
    static int OldPlayTime = -1;

#if defined(PLATFORM_VITA)
    {
        static int serviceCalls;
        if (++serviceCalls % 120 == 0)
            VitaLog("audio: cutscene service status=%d playTime=%d trackID=%d lenMs=%d start=%d pause=%d timerPaused=%d "
                    "effectsFader=%.3f streamFader=%.3f nonStreamFader=%.3f",
                    (int)m_nCutsceneStatus, (int)m_ActiveSettings.PlayTime,
                    (int)m_ActiveSettings.PlayingTrackID, (int)m_ActiveSettings.TrackLengthMs,
                    m_bStartCutscenePlayback ? 1 : 0, m_bManuallyPauseTrack ? 1 : 0,
                    TIMER_PAUSED ? 1 : 0, AEAudioHardware.GetEffectsFaderScalingFactor(),
                    AEAudioHardware.GetStreamFaderScalingFactor(),
                    AEAudioHardware.GetNonStreamFaderScalingFactor());
    }
#endif
    OldPlayTime = m_ActiveSettings.PlayTime;
    m_ActiveSettings.PlayTime = TrackPlayTime;
    m_ActiveSettings.TrackLengthMs = AEAudioHardware.GetTrackLengthMs();
    m_ActiveSettings.PlayingTrackID = AEAudioHardware.GetPlayingTrackID();

    switch (m_nCutsceneStatus)
    {
    case CUTSCENE_STARTING:
        AEAudioHardware.PlayTrack(m_RequestedSettings.TrackID, -1, m_RequestedSettings.PlayTime,
                                  m_RequestedSettings.TrackFlags, false, false);
        m_nCutsceneStatus = CUTSCENE_WAITING_TO_PLAY;
        break;
    case CUTSCENE_WAITING_TO_PLAY:
        if (m_ActiveSettings.PlayTime == STREAM_STATUS_READY)
            m_nCutsceneStatus = CUTSCENE_READY_TO_PLAY;
        break;
    case CUTSCENE_READY_TO_PLAY:
        if (m_bStartCutscenePlayback)
        {
            StartTrackPlayback();
            m_nCutsceneStatus = CUTSCENE_PLAYING;
            m_bStartCutscenePlayback = false;
        }
        break;
    case CUTSCENE_STOPPING:
        AEAudioHardware.StopTrack();
        m_nCutsceneStatus = CUTSCENE_WAITING_TO_STOP;
        break;
    case CUTSCENE_STOPPING_SILENCED:
        AEAudioHardware.StopSound(m_nHardwareClientHandle, CUTSCENE_STREAM);
        m_nCutsceneStatus = CUTSCENE_STOPPING_CHANNELS_STOPPED;
        break;
    case CUTSCENE_STOPPING_CHANNELS_STOPPED:
        AEAudioHardware.StopTrack();
        m_nCutsceneStatus = CUTSCENE_WAITING_TO_STOP;
        break;
    case CUTSCENE_WAITING_TO_STOP:
        // An if chain, where Android has a switch: the original tests STOPPED, READY and then PAUSED, and cl compares
        // a switch's cases in value order whatever their order, default or type
        // A fix of PC's own bug (#4427): a track the stream thread couldn't open leaves no track, never
        // STREAM_STATUS_STOPPED, so the blocking waits for the cutscene track to stop (StopCutsceneTrack's, and
        // PreloadCutsceneTrack's and Reset's before another track) spun for good. No track is stopped, as the radio's
        // RADIO_WAITING_TO_STOP already takes it
        if (m_ActiveSettings.PlayTime == STREAM_STATUS_STOPPED || m_ActiveSettings.PlayTime == STREAM_STATUS_NO_TRACK)
            m_nCutsceneStatus = CUTSCENE_STOPPED;
        // the stream is still prepared or paused, so the stop hasn't taken yet: send it again
        else if (m_ActiveSettings.PlayTime == STREAM_STATUS_READY || m_ActiveSettings.PlayTime == STREAM_STATUS_PAUSED)
            AEAudioHardware.StopTrack();
        break;
    case CUTSCENE_PLAYING:
#if defined(PLATFORM_VITA)
        /* Re-assert flags/volume each service (ambience/radio do the
           same for volume): a one-time overwrite must not silence the
           whole cutscene. */
        AEAudioHardware.SetChannelFlags(m_nHardwareClientHandle, CUTSCENE_STREAM,
                                        AE_CHANNEL_FRONT_END | AE_CHANNEL_UNCOMPRESSABLE | AE_CHANNEL_UNDUCKABLE |
                                            AE_CHANNEL_STREAM);
        AEAudioHardware.SetChannelVolume(m_nHardwareClientHandle, CUTSCENE_STREAM, -3.0f, false);
        /* A camera fade-in still in progress (or a loading tune that
           only just stopped blocking it) re-applies its low fader
           over the raise in StartTrackPlayback on the next frames.
           Keep the faders up for the first services of the track --
           long enough for a fade-in to finish -- then leave them to
           the script/camera, so a fade-out at the end still works. */
        if (++s_cutscenePlayingServices <= 120 &&
            (AEAudioHardware.GetEffectsFaderScalingFactor() < 1.0f ||
             AEAudioHardware.GetStreamFaderScalingFactor() < 1.0f))
            VitaRaiseCutsceneFaders("early CUTSCENE_PLAYING");
#endif
        CheckForPause();
        if (m_ActiveSettings.PlayTime == STREAM_STATUS_STOPPED)
            m_nCutsceneStatus = CUTSCENE_STOPPED;
        break;
    }
}

void CAECutsceneTrackManager::PreloadCutsceneTrack(Int16 TrackID, Bool8 bWaitForPreload)
{
    m_RequestedSettings.PlayTime = 0;
    m_RequestedSettings.TrackID = TrackID;
    m_nCutsceneStatus = CUTSCENE_STARTING;

    // PC doesn't call SetPostLoadingTimer, StopTrack, Service or OS_ThreadSleep here, where Android does
    if (bWaitForPreload)
    {
#if defined(PLATFORM_VITA)
        VitaStage("audio: cutscene track preload wait id=%d (stream thread must decode)", (int)TrackID);
#endif
        while (m_nCutsceneStatus != CUTSCENE_READY_TO_PLAY)
        {
            Service(AEAudioHardware.GetTrackPlayTime());
            AEAudioHardware.Service();
#if defined(PLATFORM_VITA)
            /* 1 ms sleep: this was a pure busy-loop on the main thread,
               starving the stream/feeder/render threads it waits for
               (cutscene start stutter on Vita3K). Android sleeps here. */
            Sleep(1);
#endif
            // A fix of PC's own bug (#4427): if the stream thread couldn't open this track (its pack missing), it
            // reports no track, with this track as the one it was asked for, and the track never becomes ready, so
            // the wait (LOAD_CUTSCENE's) spun for good and the game froze. The wait ends there instead, and the track
            // is left waiting to play, as a preload that isn't waited for is: the cutscene plays without it, and its
            // stop (StopCutsceneTrack, which also drops the request to start it) ends at once
            if (m_nCutsceneStatus == CUTSCENE_WAITING_TO_PLAY && m_ActiveSettings.PlayTime == STREAM_STATUS_NO_TRACK &&
                m_ActiveSettings.PlayingTrackID == TrackID)
                break;
        }
    }
}

void CAECutsceneTrackManager::PreloadBeatTrack(Int16 TrackID, Bool8 bWaitForPreload)
{
    PreloadCutsceneTrack(gBeatTrackLookup[TrackID], bWaitForPreload);
}
