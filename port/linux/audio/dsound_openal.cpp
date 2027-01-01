// The DirectSound 8 subset PC's audio device units call (include/prerelease/dsound.h), on OpenAL Soft, so that
// AEAudioHardwarePC, AEAudioChannel, AEStaticChannel_PC, AEStreamingChannel and AESmoothFadeThread run as PC's code:
// PC's channel count, sample rates, volumes, fades, stream slots and play times (docs/linux-port.md#audio).
//
// A secondary buffer is an OpenAL source playing a callback buffer (AL_SOFT_callback_buffer) that reads the buffer's
// memory at its play cursor, so the units' Lock/Unlock, GetCurrentPosition and SetCurrentPosition keep DirectSound's
// meaning: a ring the streaming channel refills behind the cursor, a static sound's copies of its loop. As Android's
// OALSource stands where PC has an IDirectSoundBuffer (AESmoothFadeThread.h), the mapping is Android's OALManagement's:
// one source per buffer, the volume in decibels made a gain, the listener at the origin; with PC's numbers: a 48000 Hz
// device (InitialisePrimaryBuffer's primary format), a listener gain of 1 (Android's 0.5 and 22050 Hz are its own,
// docs items 40-41), no HRTF (item 45), and DirectSound's software mixing (no free hardware 3D buffers, so
// CAEAudioHardware::Initialise makes PC's 48 software channels and 30/28 ms fades, item 42).
//
// EAX (#4455): a 3D buffer's IKsPropertySet takes the EAX 4.0 properties PC sets (InitialiseEAX, SetReverbAndDepth,
// UpdateEnvironmentWithSoundType) and puts them on OpenAL Soft's EFX: FXSlot0's reverb is an EAX reverb effect on one
// auxiliary slot, loaded with the EAX environment's preset (efx-presets.h, Creative's EAX presets in EFX's units) and
// its Room level, and a source's Room is its send to that slot. So PC's zone and interior reverbs play as on a card
// with EAX. GTASA_PORT_EAX=0 leaves it out, as a card without EAX: InitialiseEAX then leaves m_nDA8 at 2. The send
// is at EAX's level against the dry path and the tails are narrowed so that they don't swing between speakers (#4923,
// at Efx).
//
// Panning (#4771): a 3D buffer is panned here with DirectSound's software-3D law on stereo speakers, as measured on
// real Windows (PanGains), and a mono buffer reaches OpenAL Soft in the device's channels on direct channels, so its
// own panning and listener aren't used. On quad, 5.1, 6.1 or 7.1 speakers the device keeps its layout and a 3D buffer
// is panned among them, as DirectSound's default algorithm does on a surround speaker setup (#4427, SurroundGains).
//
// The radio's bass EQ (#4631): SetFX's DirectSound ParamEq effects (CAEStreamingChannel::InitialiseEQ, SetBassEQ) are
// peaking biquads run on the buffer's samples as the source reads them, as DirectSound runs its effect DMOs on a
// buffer's data before mixing it. EFX has no peaking band below 200 Hz (its equalizer's low band is a shelf), so the
// EQ is done here and the sound stays on the source's dry path.
//
// Windows (#4835): both Windows exes (tools/windows.py, ide/vs2025: x86 and x64) compile this file into the game in
// place of DirectSound's dsound.lib and Creative's eax.lib, on OpenAL Soft's prebuilt OpenAL32.dll (build/windows-libs),
// so that EAX's reverb plays on any card and on 64-bit Windows, where there is no EAX.DLL. There it's compiled against
// the SDK's own dsound.h, as the game is, so each interface has every one of its methods: those PC never calls are
// refused (DSERR_UNSUPPORTED), and the few POSIX calls here are on Win32's (the shims below).
//
// A lost device (#4427, devA): when the output goes away (a USB or Bluetooth headset unplugged, HDMI off, the sound
// server's last sink removed), OpenAL Soft disconnects the device (ALC_EXT_disconnect) and stops every source, and
// until then the port stayed disconnected for good: no sound until the game was restarted, and the stream's play time
// stood still. Device::Watch now notices it, plays every buffer on silently at its rate (each one's callback is run on
// a clock and its output dropped, so cursors, play times and the ends of sounds go on as if heard), and reopens the
// device on the default output once a second (alcReopenDeviceSOFT, or alcResetDeviceSOFT before OpenAL Soft 1.22),
// then plays the buffers that are playing again. See docs/linux-port.md#audio-portlinuxaudio.
//
// No device at the start (#4427, devA): with no output at all (a headless box, a sound server with no sinks)
// alcOpenDevice fails, and so did EAXDirectSoundCreate8, which on PC too leaves CAEAudioHardware::Initialise failed and
// the game crashing at the menu's first sound (CAEFrontendAudioEntity::AddAudioEvent on m_pAudioEventVolumes, never
// made). The game's device now opens without one: its buffers keep their memory and play silently, EAX takes its
// properties, and the watcher opens the default output once one appears, then gives every buffer its source.
//
// PS Vita (PLATFORM_VITA): the SDK's OpenAL Soft 1.19.1 has no AL_SOFT_callback_buffer (1.21) and no
// ALC_SOFT_output_mode, so a secondary buffer there is a source playing a queue of plain AL buffers (Buffer::QUEUE_*)
// that a feeder thread refills through the same Read/Spread the callback uses, on plain stereo speakers at 44100 Hz
// (the rate the loader port proved on this library). The cursor is then the fill cursor, ahead of the speakers by
// what is queued, so GetCurrentPosition subtracts the queued-but-unplayed part, and Stop/SetCurrentPosition/Play
// flush and requeue. Everything Vita-only is under PLATFORM_VITA; other platforms keep the callback buffer.
//
// The default device changing (#4427, devA): OpenAL Soft's WASAPI and CoreAudio backends stay on the device they
// opened when the default output changes (a headset plugged in), where PC's DirectSound follows it. With
// ALC_SOFT_system_events (1.24) the watcher reopens the device on the new default. Linux's sound servers move the
// stream themselves, so there it's off unless GTASA_PORT_AUDIO_FOLLOW=1 (0 turns it off on Windows and macOS).
#if defined(_WIN32)
#include <windows.h>
#endif
#include <dsound.h>

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx-presets.h>

#include <math.h>
#if !defined(_WIN32)
#include <pthread.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(PLATFORM_VITA)
// the Vita layer's log (port/vita/vita_posix.cpp), declared here as this file is a shared Linux unit
extern "C" void VitaLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* trace counters (vita_posix.cpp; enum in gtasa_vita_compat.h, force-included here) */
extern "C" void VitaTraceAdd(int counter, int delta);
/* section 76: time blocked acquiring any mutex in this file, all
   threads (feeder/mixer included); overlaps the soundMgr segments,
   so it is read as a share, not added to them */
static inline int VitaDsLock(pthread_mutex_t *mutex)
{
    unsigned long long t = VitaPerfNowUs();
    int r = pthread_mutex_lock(mutex);
    VitaPerfAddUs(VP_SM_LOCKWAIT, (unsigned int)(VitaPerfNowUs() - t));
    return r;
}
#define pthread_mutex_lock VitaDsLock
extern "C" void VitaTraceSet(int counter, int value);
// OpenAL Soft 1.19.1's headers lack the output-mode and direct-channels-remix enums below. The output-mode ones are
// never passed to OpenAL on the Vita (the probing in Device::OpenOutput is compiled out and the layout stays the
// stereo entry of speakerLayouts); they only keep that table compiling, so their values are dummies.
// AL_REMIX_UNMATCHED_SOFT's is the extension's own, and is likewise never reached on stereo.
#ifndef ALC_STEREO_BASIC_SOFT
#define ALC_STEREO_BASIC_SOFT 0x7F01
#endif
#ifndef ALC_SURROUND_5_1_SOFT
#define ALC_SURROUND_5_1_SOFT 0x7F02
#endif
#ifndef ALC_SURROUND_6_1_SOFT
#define ALC_SURROUND_6_1_SOFT 0x7F03
#endif
#ifndef ALC_SURROUND_7_1_SOFT
#define ALC_SURROUND_7_1_SOFT 0x7F04
#endif
#ifndef ALC_OUTPUT_MODE_SOFT
#define ALC_OUTPUT_MODE_SOFT 0x7F05
#endif
#ifndef ALC_ANY_SOFT
#define ALC_ANY_SOFT 0x7F06
#endif
#ifndef AL_REMIX_UNMATCHED_SOFT
#define AL_REMIX_UNMATCHED_SOFT 0x0002
#endif
#endif

#if defined(_WIN32)
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
// the POSIX calls this file makes, on Win32's: a mutex as a slim reader/writer lock (none is taken recursively), the
// monotonic clock as the performance counter, and the reference counts' atomics as interlocked adds
typedef SRWLOCK pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
static inline int pthread_mutex_init(pthread_mutex_t *mutex, void *)
{
    InitializeSRWLock(mutex);
    return 0;
}
static inline int pthread_mutex_destroy(pthread_mutex_t *) { return 0; }
static inline int pthread_mutex_lock(pthread_mutex_t *mutex)
{
    AcquireSRWLockExclusive(mutex);
    return 0;
}
static inline int pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    ReleaseSRWLockExclusive(mutex);
    return 0;
}
#define CLOCK_MONOTONIC 1
static inline int clock_gettime(int, struct timespec *now)
{
    LARGE_INTEGER counter, frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    now->tv_sec = (time_t)(counter.QuadPart / frequency.QuadPart);
    now->tv_nsec = (long)(counter.QuadPart % frequency.QuadPart * 1000000000 / frequency.QuadPart);
    return 0;
}
// a thread as pthread_create's: Win32's runs a WINAPI function, which calls the POSIX-shaped one
typedef HANDLE WatchThread;
struct WatchStart
{
    void *(*function)(void *);
    void *argument;
};
static DWORD WINAPI WatchThreadMain(LPVOID start)
{
    WatchStart call = *(WatchStart *)start;
    free(start);
    call.function(call.argument);
    return 0;
}
static inline void StartWatchThread(WatchThread *thread, void *(*function)(void *), void *argument)
{
    WatchStart *start = (WatchStart *)malloc(sizeof(WatchStart));
    start->function = function;
    start->argument = argument;
    *thread = CreateThread(NULL, 0, WatchThreadMain, start, 0, NULL);
}
static inline void JoinWatchThread(WatchThread thread)
{
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
}
static inline void SleepMs(int ms) { Sleep(ms); }
#if !defined(__clang__)
// MSVC's; clang has gcc's atomics as builtins, which can't be redeclared (modern.py --link --x64, #4835)
#define __ATOMIC_ACQ_REL 4
static inline LONG __atomic_add_fetch(volatile LONG *value, LONG add, int) { return InterlockedExchangeAdd(value, add) + add; }
static inline LONG __atomic_sub_fetch(volatile LONG *value, LONG sub, int) { return InterlockedExchangeAdd(value, -sub) - sub; }
#endif
#else
typedef pthread_t WatchThread;
static inline void StartWatchThread(WatchThread *thread, void *(*function)(void *), void *argument)
{
#if defined(PLATFORM_VITA)
    /* Section 64: 256 KB stack, not the ~32 KB SDK default. */
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 256 * 1024);
    pthread_create(thread, &attributes, function, argument);
    pthread_attr_destroy(&attributes);
#else
    pthread_create(thread, NULL, function, argument);
#endif
}
static inline void JoinWatchThread(WatchThread thread) { pthread_join(thread, NULL); }
static inline void SleepMs(int ms)
{
    struct timespec wait = {0, ms * 1000000L};
    nanosleep(&wait, NULL);
}
#endif

#if defined(_WIN32)
// the GUIDs: the game defines them (dsound.h's in conversations.cpp, eax.h's in AEAudioChannel.cpp, each under
// initguid.h), and the SDK's dsound.h declares its own; eax.h's are declared here
extern "C" {
extern const GUID EAXPROPERTYID_EAX40_Context;
extern const GUID EAXPROPERTYID_EAX40_FXSlot0;
extern const GUID EAXPROPERTYID_EAX40_Source;
}
#else
// the GUIDs the units name (the SDK's values: dsound.h, and eax.h's for EAX 4.0)
extern "C" {
extern const GUID GUID_NULL = {0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};
extern const GUID IID_IDirectSound3DListener = {0x279AFA84, 0x4981, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
extern const GUID IID_IDirectSound3DBuffer = {0x279AFA86, 0x4981, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
extern const GUID IID_IKsPropertySet = {0x31efac30, 0x515c, 0x11d0, {0xa9, 0xaa, 0x00, 0xaa, 0x00, 0x61, 0xbe, 0x93}};
extern const GUID IID_IDirectSoundFXParamEq = {0xc03ca9fe, 0xfe90, 0x4204, {0x80, 0x78, 0x82, 0x33, 0x4c, 0xd1, 0x77, 0xda}};
extern const GUID GUID_DSFX_STANDARD_PARAMEQ = {0x120ced89, 0x3bf4, 0x4173, {0xa1, 0x32, 0x3c, 0xb4, 0x06, 0xcf, 0x32, 0x31}};
extern const GUID GUID_All_Objects = {0xaa114de5, 0xc262, 0x4169, {0xa1, 0xc8, 0x23, 0xd6, 0x98, 0xcc, 0x73, 0xb5}};
extern const GUID EAXPROPERTYID_EAX40_Context = {0x1d4870ad, 0x0def, 0x43c0, {0xa4, 0x0c, 0x52, 0x36, 0x32, 0x29, 0x63, 0x42}};
extern const GUID EAXPROPERTYID_EAX40_FXSlot0 = {0xc4d79f1e, 0xf1ac, 0x436b, {0xa8, 0x1d, 0xa7, 0x38, 0xe7, 0x04, 0x54, 0x69}};
extern const GUID EAXPROPERTYID_EAX40_Source = {0x1b86b823, 0x22df, 0x4eae, {0x8b, 0x3c, 0x12, 0x78, 0xce, 0x54, 0x42, 0x27}};
}
#endif

namespace {

#if !defined(PLATFORM_VITA)
LPALBUFFERCALLBACKSOFT pAlBufferCallbackSOFT;
#endif
bool traceAudio;
struct timespec deviceOpened;

// the trace's time: seconds since the device opened, which is where OpenAL Soft's wave writer starts its file
double TraceTime()
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - deviceOpened.tv_sec) + (double)(now.tv_nsec - deviceOpened.tv_nsec) / 1e9;
}

// hundredths of a decibel (DSBVOLUME_MIN is silence) as OpenAL's linear gain
float GainFromVolume(LONG volume)
{
    if (volume <= DSBVOLUME_MIN)
        return 0.0f;
    if (volume >= DSBVOLUME_MAX)
        return 1.0f;
    return powf(10.0f, (float)volume / 2000.0f);
}

// The listener as DirectSound has it (its own left-handed coordinates), which the 3D buffers' pan reads on OpenAL's
// mixer thread, under its lock. DirectSound's defaults: at the origin, front +z, top +y, roll-off 1.
struct ListenerState
{
    float position[3], front[3], top[3];
    float rolloff;
} listenerState = {{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f}, 1.0f};
pthread_mutex_t listenerLock = PTHREAD_MUTEX_INITIALIZER;
float dopplerFactor = 1.0f;  // OpenAL's, given again to a device that opens late (Device::OpenOutput)

// DirectSound's software 3D on stereo speakers (DS3DALG_DEFAULT, PC's path with no hardware 3D buffers), as
// measured on real Windows with port/linux/tools/dslevels.cpp (#4735, #4771; docs/linux-port.md, Real Windows
// results): the per-channel gains of a source at `position`. Constant power at -4.8 dB, split by t from -1 (left
// only) to 1 (right only): left (1 - t) / 2 and right (1 + t) / 2 of that power. In the listener's horizontal plane
// t is the tangent of half the azimuth (x / (h + |y|), h the horizontal distance), so 22.5°, 45°, 67.5° and 90° give
// 1.8, 3.8, 7.0 dB and one channel only, and behind is as ahead; above or below, |z| counts a little in the
// denominator (90° right and 45° up: -25.4 / -5.0 dB); and within 2.5 m horizontally the pan narrows in proportion
// (90° right at 0.5, 1, 1.5, 2 m: 1.8, 3.7, 6.0, 9.5 dB). Each of dslevels' 28 3D cases is within 0.2 dB of
// Windows. Distance, with a roll-off, is DirectSound's inverse law from its default minimum distance of 1 m.
const float SOFTWARE_3D_GAIN = 0.5754399f;  // -4.8 dB

// `position` against the listener in DirectSound's axes (x right, y ahead, z up, in metres) and DirectSound's level
// for it: the software 3D's -4.8 dB, rolled off with distance if the listener has a roll-off
void Relative(const float position[3], float &x, float &y, float &z, float &gain)
{
    pthread_mutex_lock(&listenerLock);
    ListenerState l = listenerState;
    pthread_mutex_unlock(&listenerLock);

    float rel[3] = {position[0] - l.position[0], position[1] - l.position[1], position[2] - l.position[2]};
    // DirectSound's right: top × front (+x for its default listener, and for the game's: front +y, top -z)
    float side[3] = {l.top[1] * l.front[2] - l.top[2] * l.front[1], l.top[2] * l.front[0] - l.top[0] * l.front[2],
                     l.top[0] * l.front[1] - l.top[1] * l.front[0]};
    float sideLength = sqrtf(side[0] * side[0] + side[1] * side[1] + side[2] * side[2]);
    float frontLength = sqrtf(l.front[0] * l.front[0] + l.front[1] * l.front[1] + l.front[2] * l.front[2]);
    float topLength = sqrtf(l.top[0] * l.top[0] + l.top[1] * l.top[1] + l.top[2] * l.top[2]);
    if (sideLength == 0.0f || frontLength == 0.0f || topLength == 0.0f) {
        sideLength = frontLength = topLength = 1.0f;
        side[0] = side[1] = side[2] = 0.0f;
    }
    x = (rel[0] * side[0] + rel[1] * side[1] + rel[2] * side[2]) / sideLength;
    y = (rel[0] * l.front[0] + rel[1] * l.front[1] + rel[2] * l.front[2]) / frontLength;
    z = (rel[0] * l.top[0] + rel[1] * l.top[1] + rel[2] * l.top[2]) / topLength;

    gain = SOFTWARE_3D_GAIN;
    float distance = sqrtf(x * x + y * y + z * z);
    if (l.rolloff > 0.0f && distance > 1.0f)
        gain /= 1.0f + l.rolloff * (distance - 1.0f);
}

// how much of the pan a sound gets (PanGains' t is the tangent of half its azimuth times this): 1 in the horizontal
// plane from 2.5 m, less above or below and closer in, 0 straight above, below or at the listener
float PanWidth(float x, float y, float z)
{
    float horizontal = sqrtf(x * x + y * y);
    if (horizontal <= 0.0f)
        return 0.0f;
    float width = (horizontal + fabsf(y)) / (horizontal + fabsf(y) + 0.0183f * fabsf(z));
    if (horizontal < 2.5f)
        width *= horizontal / 2.5f;
    return width;
}

void PanGains(const float position[3], float &left, float &right)
{
    float x, y, z, gain;
    Relative(position, x, y, z, gain);
    float horizontal = sqrtf(x * x + y * y);
    float t = horizontal > 0.0f ? x / (horizontal + fabsf(y)) * PanWidth(x, y, z) : 0.0f;
    left = gain * sqrtf((1.0f - t) * 0.5f);
    right = gain * sqrtf((1.0f + t) * 0.5f);
}

// The output's speakers (#4427, surA). On PC, DirectSound's default 3D algorithm "pans the sound among the available
// directional speakers" when Windows' speaker setup is a surround one (DSBUFFERDESC's DS3DALG_DEFAULT, on WDM
// drivers), and plain left/right panning on stereo speakers, which is the law above. Until surA the port always gave
// OpenAL Soft stereo (ALC_STEREO_BASIC_SOFT), so on quad, 5.1 or 7.1 speakers every sound was in the front pair (on
// Windows and macOS) or copied front to back by the sound server (PulseAudio, PipeWire): a car behind the player was
// heard ahead of him. Now the device's own layout is asked for (Device::Open), and on a surround one a 3D buffer is
// panned among its speakers here (SurroundGains), with the stereo law's level and shape; a 2D buffer plays in the
// front pair, as DirectSound plays a stereo or centred mono buffer, and the LFE channel gets nothing. Each layout is
// OpenAL Soft's channel order for its format, with the speakers' azimuths in degrees clockwise from ahead (the usual
// ITU placements); LFE has none.
const float LFE = 1000.0f;
struct SpeakerLayout
{
    const char *name;
    int channels;
    ALCint mode;          // ALC_OUTPUT_MODE_SOFT's
    ALenum format;        // a 3D or mono buffer's samples, as floats in the device's own channels
    DWORD speakerConfig;  // GetSpeakerConfig's DSSPEAKER_*
    float azimuth[8];
};
const SpeakerLayout speakerLayouts[] = {
    // DSSPEAKER_STEREO; PanGains' law, whose left and right are at -90 and 90 degrees
    {"stereo", 2, ALC_STEREO_BASIC_SOFT, AL_FORMAT_STEREO_FLOAT32, 4, {-90.0f, 90.0f}},
    // DSSPEAKER_QUAD
    {"quad", 4, ALC_QUAD_SOFT, AL_FORMAT_QUAD32, 3, {-45.0f, 45.0f, -135.0f, 135.0f}},
    // DSSPEAKER_5POINT1: FL FR FC LFE SL SR
    {"5.1", 6, ALC_SURROUND_5_1_SOFT, AL_FORMAT_51CHN32, 6, {-30.0f, 30.0f, 0.0f, LFE, -110.0f, 110.0f}},
    // DirectSound has no 6.1: DSSPEAKER_5POINT1. FL FR FC LFE BC SL SR
    {"6.1", 7, ALC_SURROUND_6_1_SOFT, AL_FORMAT_61CHN32, 6, {-30.0f, 30.0f, 0.0f, LFE, 180.0f, -90.0f, 90.0f}},
    // DSSPEAKER_7POINT1_SURROUND: FL FR FC LFE BL BR SL SR
    {"7.1", 8, ALC_SURROUND_7_1_SOFT, AL_FORMAT_71CHN32, 8,
     {-30.0f, 30.0f, 0.0f, LFE, -150.0f, 150.0f, -90.0f, 90.0f}},
};
const SpeakerLayout *speakerLayout = &speakerLayouts[0];  // the device's (Device::Open)
bool directChannelsRemix;                                  // AL_SOFT_direct_channels_remix

// DirectSound's software 3D on surround speakers: PanGains' law between the two speakers either side of the sound,
// which on a stereo pair at -90 and 90 degrees is that law exactly. Between speakers a and b, b clockwise of a by s
// degrees, a sound at d degrees from their middle has t = tan(d / 2) / tan(s / 4), -1 at a and 1 at b; a gets
// (1 - t) / 2 of the power times PanWidth, and b (1 + t) / 2 times PanWidth. What PanWidth takes off the pan is
// shared by every directional speaker alike, as the stereo law gives it to both channels. The power is constant at
// -4.8 dB, as on stereo speakers. DirectSound's own law on surround speakers hasn't been measured (#4427).
void SurroundGains(const float position[3], const SpeakerLayout &layout, float *gains)
{
    float x, y, z, gain;
    Relative(position, x, y, z, gain);
    float width = PanWidth(x, y, z);
    float power[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    int directional = 0;
    for (int i = 0; i < layout.channels; i++)
        directional += layout.azimuth[i] != LFE;
    if (width > 0.0f) {
        float azimuth = atan2f(x, y) * (float)(180.0 / M_PI);
        // the speakers either side: a the nearest at or anticlockwise of the sound, b the nearest clockwise of it
        int a = -1, b = -1;
        float fromA = 360.0f, toB = 360.0f;
        for (int i = 0; i < layout.channels; i++) {
            if (layout.azimuth[i] == LFE)
                continue;
            float back = fmodf(azimuth - layout.azimuth[i] + 720.0f, 360.0f);
            float ahead = fmodf(layout.azimuth[i] - azimuth + 720.0f, 360.0f);
            if (back < fromA) {
                fromA = back;
                a = i;
            }
            if (ahead > 0.0f && ahead < toB) {
                toB = ahead;
                b = i;
            }
        }
        float spread = fromA + toB;
        float t = tanf((fromA - spread * 0.5f) * (float)(M_PI / 360.0)) / tanf(spread * (float)(M_PI / 720.0));
        power[a] += width * (1.0f - t) * 0.5f;
        power[b] += width * (1.0f + t) * 0.5f;
    }
    for (int i = 0; i < layout.channels; i++)
        if (layout.azimuth[i] != LFE)
            power[i] += (1.0f - width) / (float)directional;
    for (int i = 0; i < layout.channels; i++)
        gains[i] = gain * sqrtf(power[i]);
}

// EAX 4.0's property ids (deps/eax40/include/eax.h's enums): the ones PC sets
enum
{
    EAXCONTEXT_PRIMARYFXSLOTID = 2,
    EAXREVERB_ENVIRONMENT = 2,
    EAXREVERB_ROOM = 5,
    EAXSOURCE_ROOM = 7,
    EAX_ENVIRONMENT_COUNT = 26,
};

// EAX's environments in eax.h's order (EAX_ENVIRONMENT_GENERIC to EAX_ENVIRONMENT_PSYCHOTIC), as OpenAL Soft's
// efx-presets.h gives Creative's presets
const EFXEAXREVERBPROPERTIES eaxPresets[EAX_ENVIRONMENT_COUNT] = {
    EFX_REVERB_PRESET_GENERIC,       EFX_REVERB_PRESET_PADDEDCELL,    EFX_REVERB_PRESET_ROOM,
    EFX_REVERB_PRESET_BATHROOM,      EFX_REVERB_PRESET_LIVINGROOM,    EFX_REVERB_PRESET_STONEROOM,
    EFX_REVERB_PRESET_AUDITORIUM,    EFX_REVERB_PRESET_CONCERTHALL,   EFX_REVERB_PRESET_CAVE,
    EFX_REVERB_PRESET_ARENA,         EFX_REVERB_PRESET_HANGAR,        EFX_REVERB_PRESET_CARPETEDHALLWAY,
    EFX_REVERB_PRESET_HALLWAY,       EFX_REVERB_PRESET_STONECORRIDOR, EFX_REVERB_PRESET_ALLEY,
    EFX_REVERB_PRESET_FOREST,        EFX_REVERB_PRESET_CITY,          EFX_REVERB_PRESET_MOUNTAINS,
    EFX_REVERB_PRESET_QUARRY,        EFX_REVERB_PRESET_PLAIN,         EFX_REVERB_PRESET_PARKINGLOT,
    EFX_REVERB_PRESET_SEWERPIPE,     EFX_REVERB_PRESET_UNDERWATER,    EFX_REVERB_PRESET_DRUGGED,
    EFX_REVERB_PRESET_DIZZY,         EFX_REVERB_PRESET_PSYCHOTIC,
};

// EAX's FXSlot0 on EFX: one auxiliary slot holding an EAX reverb, and a filter for the sources' sends.
//
// The levels (#4923): EAX's Rooms are the reverb's level against the source's direct path, so a 3D source's send
// carries the same -4.8 dB as its dry path (the samples, PanGains) and counts as one mono source. OpenAL Soft puts a
// stereo source's two channels into the reverb at +-30 degrees, where for a sound ahead they add up in phase (+3 dB):
// STEREO_SEND_GAIN takes that back, so a sound ahead sends at its dry level exactly and one at 90 degrees, in one
// channel only, 1.9 dB below it. Until #4923 the send had neither, and the reverb was 7.8 dB louder against the
// direct sound than EAX's Rooms say (5.9 dB at 90 degrees).
//
// The width (#4923): OpenAL Soft's reverb tails come out of the two speakers decorrelated (a correlation of about
// 0.5), and in 5 ms blocks a voice's tail swings from one speaker to the other by up to 10 dB, for tens of ms at a
// time. Between syllables and footsteps, where the tail is all there is, that's heard as the sound hopping from one
// side to the other (the user's A/B of 2026-12-03: gone with GTASA_PORT_EAX=0). The game's positions don't come into
// it: the tail swings as much for a still source as for one jittered by 20 cm a frame. Both tails' pans are therefore
// focused towards the front by DEFAULT_FOCUS, which on stereo speakers (ALC_STEREO_BASIC_SOFT) draws the two channels
// together (a correlation of 0.98): no 5 ms block of a tail is more than 3 dB off the middle, and the presets' levels,
// delays and decays are EAX's as they were; on surround speakers (speakerLayout) the tails lean to the front ones.
// GTASA_PORT_EAX_FOCUS sets it from 0 (EAX's presets' zero pans, the full width; 0.5 and 0.6 leave a few swings) to 1
// (one sound in the middle).
const float STEREO_SEND_GAIN = 0.7071068f;  // -3 dB
const float DEFAULT_FOCUS = 0.7f;
struct Efx
{
    bool on;      // EAX is given to the game (IKsPropertySet)
    bool opened;  // on, or to be (OpenLater): the reverb's settings are kept
    ALuint slot, effect, filter;
    EFXEAXREVERBPROPERTIES reverb;  // FXSlot0's reverb as EAX last set it
    float focus;                    // the tails' narrowing (Apply): 0 is EAX's full width, 1 one sound in the middle
    LPALGENEFFECTS GenEffects;
    LPALDELETEEFFECTS DeleteEffects;
    LPALEFFECTI Effecti;
    LPALEFFECTF Effectf;
    LPALEFFECTFV Effectfv;
    LPALGENAUXILIARYEFFECTSLOTS GenAuxiliaryEffectSlots;
    LPALDELETEAUXILIARYEFFECTSLOTS DeleteAuxiliaryEffectSlots;
    LPALAUXILIARYEFFECTSLOTI AuxiliaryEffectSloti;
    LPALGENFILTERS GenFilters;
    LPALDELETEFILTERS DeleteFilters;
    LPALFILTERI Filteri;
    LPALFILTERF Filterf;

    template <typename T> bool Get(T &function, const char *name)
    {
        function = (T)alGetProcAddress(name);
        return function != NULL;
    }

    // EAX isn't turned off (GTASA_PORT_EAX=0)
    static bool Wanted()
    {
#if defined(PLATFORM_VITA)
        /* No EAX reverb on the Vita: the aux send is one more thing between
           a menu sound and the speakers on OpenAL Soft 1.19.1/Vita3K (the
           dry path is what the menu needs), and the reverb costs CPU the
           streaming will want. The game then takes its no-EAX path. */
        return false;
#endif
        const char *setting = getenv("GTASA_PORT_EAX");
        return !(setting && setting[0] == '0');
    }

    // EAX for a device still to come (no output yet): its properties are taken and kept, and given to EFX when
    // Open makes the slot
    void OpenLater()
    {
        on = Wanted();
        opened = on;
        slot = effect = filter = 0;
        LoadSettings();
    }

    void LoadSettings()
    {
        focus = DEFAULT_FOCUS;
        const char *focusSetting = getenv("GTASA_PORT_EAX_FOCUS");
        if (focusSetting && *focusSetting) {
            focus = (float)atof(focusSetting);
            focus = focus < 0.0f ? 0.0f : focus > 1.0f ? 1.0f : focus;
        }
        // EAX's start: FXSlot0 holds the generic environment
        reverb = eaxPresets[0];
    }

    // on the current context, if it has EFX's EAX reverb and EAX isn't turned off; the reverb EAX was given before
    // (OpenLater) is kept
    bool Open(ALCdevice *device)
    {
        bool before = opened;
        on = opened = false;
        if (!Wanted())
            return false;
        if (!alcIsExtensionPresent(device, "ALC_EXT_EFX") || !Get(GenEffects, "alGenEffects") ||
            !Get(DeleteEffects, "alDeleteEffects") || !Get(Effecti, "alEffecti") || !Get(Effectf, "alEffectf") ||
            !Get(Effectfv, "alEffectfv") || !Get(GenAuxiliaryEffectSlots, "alGenAuxiliaryEffectSlots") ||
            !Get(DeleteAuxiliaryEffectSlots, "alDeleteAuxiliaryEffectSlots") ||
            !Get(AuxiliaryEffectSloti, "alAuxiliaryEffectSloti") || !Get(GenFilters, "alGenFilters") ||
            !Get(DeleteFilters, "alDeleteFilters") || !Get(Filteri, "alFilteri") || !Get(Filterf, "alFilterf"))
            return false;
        alGetError();
        GenAuxiliaryEffectSlots(1, &slot);
        GenEffects(1, &effect);
        GenFilters(1, &filter);
        Effecti(effect, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
        Filteri(filter, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        if (alGetError() != AL_NO_ERROR) {
            Close();
            return false;
        }
        on = opened = true;
        if (!before)
            LoadSettings();
        Apply();
        return true;
    }

    void Close()
    {
        if (slot) {
            AuxiliaryEffectSloti(slot, AL_EFFECTSLOT_EFFECT, AL_EFFECT_NULL);
            DeleteAuxiliaryEffectSlots(1, &slot);
        }
        if (effect)
            DeleteEffects(1, &effect);
        if (filter)
            DeleteFilters(1, &filter);
        slot = effect = filter = 0;
        on = opened = false;
    }

    // the reverb's parameters to the effect, and the effect again to the slot, which copies it
    void Apply()
    {
        if (!slot)
            return;
        EFXEAXREVERBPROPERTIES r = reverb;
        // the port's narrowing (#4923): both tails focused towards the front by `focus`, which on stereo speakers
        // brings their two channels together; EAX's presets leave the pans at zero
        r.flReflectionsPan[2] = r.flLateReverbPan[2] = -focus;
        Effectf(effect, AL_EAXREVERB_DENSITY, r.flDensity);
        Effectf(effect, AL_EAXREVERB_DIFFUSION, r.flDiffusion);
        Effectf(effect, AL_EAXREVERB_GAIN, r.flGain);
        Effectf(effect, AL_EAXREVERB_GAINHF, r.flGainHF);
        Effectf(effect, AL_EAXREVERB_GAINLF, r.flGainLF);
        Effectf(effect, AL_EAXREVERB_DECAY_TIME, r.flDecayTime);
        Effectf(effect, AL_EAXREVERB_DECAY_HFRATIO, r.flDecayHFRatio);
        Effectf(effect, AL_EAXREVERB_DECAY_LFRATIO, r.flDecayLFRatio);
        Effectf(effect, AL_EAXREVERB_REFLECTIONS_GAIN, r.flReflectionsGain);
        Effectf(effect, AL_EAXREVERB_REFLECTIONS_DELAY, r.flReflectionsDelay);
        Effectfv(effect, AL_EAXREVERB_REFLECTIONS_PAN, r.flReflectionsPan);
        Effectf(effect, AL_EAXREVERB_LATE_REVERB_GAIN, r.flLateReverbGain);
        Effectf(effect, AL_EAXREVERB_LATE_REVERB_DELAY, r.flLateReverbDelay);
        Effectfv(effect, AL_EAXREVERB_LATE_REVERB_PAN, r.flLateReverbPan);
        Effectf(effect, AL_EAXREVERB_ECHO_TIME, r.flEchoTime);
        Effectf(effect, AL_EAXREVERB_ECHO_DEPTH, r.flEchoDepth);
        Effectf(effect, AL_EAXREVERB_MODULATION_TIME, r.flModulationTime);
        Effectf(effect, AL_EAXREVERB_MODULATION_DEPTH, r.flModulationDepth);
        Effectf(effect, AL_EAXREVERB_AIR_ABSORPTION_GAINHF, r.flAirAbsorptionGainHF);
        Effectf(effect, AL_EAXREVERB_HFREFERENCE, r.flHFReference);
        Effectf(effect, AL_EAXREVERB_LFREFERENCE, r.flLFReference);
        Effectf(effect, AL_EAXREVERB_ROOM_ROLLOFF_FACTOR, r.flRoomRolloffFactor);
        Effecti(effect, AL_EAXREVERB_DECAY_HFLIMIT, r.iDecayHFLimit);
        AuxiliaryEffectSloti(slot, AL_EFFECTSLOT_EFFECT, (ALint)effect);
    }

    // a source's EAX Room (its send to FXSlot0, in mB): EAX's default 0 sends it at the dry path's level
    void SetSend(ALuint source, LONG room)
    {
        if (!slot || !source)
            return;
        float gain = (room >= 0 ? 1.0f : GainFromVolume(room)) * STEREO_SEND_GAIN;
        Filterf(filter, AL_LOWPASS_GAIN, gain);
        Filterf(filter, AL_LOWPASS_GAINHF, 1.0f);
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, (ALint)slot, 0, (ALint)filter);
    }
} efx;

// DirectSound's ParamEq (GUID_DSFX_STANDARD_PARAMEQ): a peaking band, its centre in Hz, its width in semitones and its
// gain in dB, in the DMO's ranges and with its defaults
struct EqBand
{
    DSFXParamEq params;
    float b0, b1, b2, a1, a2;  // normalised by a0
    float z1[2], z2[2];        // transposed direct form II, per channel

    void Reset(DWORD sampleRate)
    {
        params.fCenter = 8000.0f;
        params.fBandwidth = 12.0f;
        params.fGain = 0.0f;
        z1[0] = z1[1] = z2[0] = z2[1] = 0.0f;
        Design(sampleRate);
    }

    // the cookbook's peaking EQ (R. Bristow-Johnson), with the bandwidth in octaves
    void Design(DWORD sampleRate)
    {
        float A = powf(10.0f, params.fGain / 40.0f);
        float w0 = 2.0f * (float)M_PI * params.fCenter / (float)sampleRate;
        float octaves = params.fBandwidth / 12.0f;
        float alpha = sinf(w0) * sinhf(logf(2.0f) / 2.0f * octaves * w0 / sinf(w0));
        float a0 = 1.0f + alpha / A;
        b0 = (1.0f + alpha * A) / a0;
        b1 = -2.0f * cosf(w0) / a0;
        b2 = (1.0f - alpha * A) / a0;
        a1 = b1;
        a2 = (1.0f - alpha / A) / a0;
    }

    float Run(int channel, float x)
    {
        float y = b0 * x + z1[channel];
        z1[channel] = b1 * x - a1 * y + z2[channel];
        z2[channel] = b2 * x - a2 * y;
        return y;
    }
};

enum
{
    MAX_FX = 8,
    DSFXR_LOCSOFTWARE = 2,
    DSFXR_UNKNOWN = 5,
};

class Listener : public IDirectSound3DListener
{
    volatile LONG refs;

public:
    Listener() : refs(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **object)
    {
        *object = NULL;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() { return __atomic_add_fetch(&refs, 1, __ATOMIC_ACQ_REL); }
    ULONG STDMETHODCALLTYPE Release()
    {
        ULONG left = __atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL);
        if (left == 0)
            delete this;
        return left;
    }
    // the listener's place, orientation and roll-off are kept for the 3D buffers' pan (PanGains), which the port does
    // itself: OpenAL's listener isn't used
    HRESULT STDMETHODCALLTYPE SetPosition(D3DVALUE x, D3DVALUE y, D3DVALUE z, DWORD)
    {
        pthread_mutex_lock(&listenerLock);
        listenerState.position[0] = x;
        listenerState.position[1] = y;
        listenerState.position[2] = z;
        pthread_mutex_unlock(&listenerLock);
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOrientation(D3DVALUE frontX, D3DVALUE frontY, D3DVALUE frontZ, D3DVALUE topX,
                                             D3DVALUE topY, D3DVALUE topZ, DWORD)
    {
        pthread_mutex_lock(&listenerLock);
        listenerState.front[0] = frontX;
        listenerState.front[1] = frontY;
        listenerState.front[2] = frontZ;
        listenerState.top[0] = topX;
        listenerState.top[1] = topY;
        listenerState.top[2] = topZ;
        pthread_mutex_unlock(&listenerLock);
        return DS_OK;
    }
    // PC sets 0: the game rolls the sounds off itself (CAESound's volumes), so the sources keep their gain at any
    // distance
    HRESULT STDMETHODCALLTYPE SetRolloffFactor(D3DVALUE factor, DWORD)
    {
        pthread_mutex_lock(&listenerLock);
        listenerState.rolloff = factor;
        pthread_mutex_unlock(&listenerLock);
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE SetDopplerFactor(D3DVALUE factor, DWORD)
    {
        pthread_mutex_lock(&listenerLock);
        dopplerFactor = factor;
        pthread_mutex_unlock(&listenerLock);
        alDopplerFactor(factor);
        return DS_OK;
    }
    // the settings were applied as they came: deferring them would only hold back a frame's positions
    HRESULT STDMETHODCALLTYPE CommitDeferredSettings() { return DS_OK; }
#if defined(_WIN32)
    // the SDK's interface's others, which PC doesn't call
    HRESULT STDMETHODCALLTYPE GetAllParameters(LPDS3DLISTENER) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetDistanceFactor(D3DVALUE *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetDopplerFactor(D3DVALUE *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetOrientation(D3DVECTOR *, D3DVECTOR *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetPosition(D3DVECTOR *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetRolloffFactor(D3DVALUE *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetVelocity(D3DVECTOR *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetAllParameters(LPCDS3DLISTENER, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetDistanceFactor(D3DVALUE, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetVelocity(D3DVALUE, D3DVALUE, D3DVALUE, DWORD) { return DSERR_UNSUPPORTED; }
#endif
};

class Buffer;

// every secondary buffer, so that a lost device's watcher (Device::Watch) can play them on silently and start them
// again on the reopened device. Taken before a buffer's own lock, never after it
pthread_mutex_t buffersLock = PTHREAD_MUTEX_INITIALIZER;
Buffer *firstBuffer;
#if defined(PLATFORM_VITA)
// the queued buffers' feeder thread (defined after Buffer): started once, from the first buffer attached or the
// first device opened, whichever comes first
void StartVitaFeeder();
// underrun accounting (2026-12-20): under Vita3K load the feeder/mixer can be starved for tens of ms at a time
// (shader compiles, streaming, cutscene start), which is heard as music stopping and short sounds cut. These
// count a queue that drained while more was wanted, a source the feeder had to restart, and a finished sound
// replayed while its tail was still queued; the feeder logs them rate-limited with its own worst gap/sweep, so
// the next log separates feeder starvation (gap large) from a stop/fade the game asked for (no underrun)
volatile LONG vitaUnderruns, vitaRestarts, vitaEndedReplays;
#endif

// OpenAL Soft's ALC_SOFT_reopen_device (1.22) and ALC_SOFT_HRTF's reset (which tries to reconnect a lost device since
// 1.20), declared here as the headers of 1.21 have no reopen
typedef ALCboolean(ALC_APIENTRY *ReopenDeviceFunction)(ALCdevice *, const ALCchar *, const ALCint *);
typedef ALCboolean(ALC_APIENTRY *ResetDeviceFunction)(ALCdevice *, const ALCint *);

// ALC_SOFT_system_events (1.24), declared here as older headers have none (and 1.24's are noexcept in C++17)
typedef void(ALC_APIENTRY *SystemEventFunction)(ALCenum, ALCenum, ALCdevice *, ALCsizei, const ALCchar *, void *);
typedef ALCboolean(ALC_APIENTRY *EventControlFunction)(ALCsizei, const ALCenum *, ALCboolean);
typedef void(ALC_APIENTRY *EventCallbackFunction)(SystemEventFunction, void *);
const ALCenum EVENT_DEFAULT_DEVICE_CHANGED = 0x19D6;  // ALC_EVENT_TYPE_DEFAULT_DEVICE_CHANGED_SOFT
const ALCenum EVENT_PLAYBACK_DEVICE = 0x19D4;         // ALC_PLAYBACK_DEVICE_SOFT

// ALC_EXT_disconnect: the device has gone (its sources are stopped)
bool DeviceLost(ALCdevice *device)
{
    if (!device)
        return false;
    ALCint connected = ALC_TRUE;
    alcGetIntegerv(device, ALC_CONNECTED, 1, &connected);
    return connected == ALC_FALSE;
}

// the 3D side of a buffer (QueryInterface's IID_IDirectSound3DBuffer): its references are the buffer's
class Buffer3D : public IDirectSound3DBuffer
{
public:
    Buffer *owner;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object);
    ULONG STDMETHODCALLTYPE AddRef();
    ULONG STDMETHODCALLTYPE Release();
    HRESULT STDMETHODCALLTYPE SetPosition(D3DVALUE x, D3DVALUE y, D3DVALUE z, DWORD apply);
#if defined(_WIN32)
    // the SDK's interface's others, which PC doesn't call
    HRESULT STDMETHODCALLTYPE GetAllParameters(LPDS3DBUFFER) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetConeAngles(LPDWORD, LPDWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetConeOrientation(D3DVECTOR *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetConeOutsideVolume(LPLONG) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetMaxDistance(D3DVALUE *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetMinDistance(D3DVALUE *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetMode(LPDWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetPosition(D3DVECTOR *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetVelocity(D3DVECTOR *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetAllParameters(LPCDS3DBUFFER, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetConeAngles(DWORD, DWORD, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetConeOrientation(D3DVALUE, D3DVALUE, D3DVALUE, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetConeOutsideVolume(LONG, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetMaxDistance(D3DVALUE, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetMinDistance(D3DVALUE, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetMode(DWORD, DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetVelocity(D3DVALUE, D3DVALUE, D3DVALUE, DWORD) { return DSERR_UNSUPPORTED; }
#endif
};

class Buffer : public IDirectSoundBuffer8
{
    volatile LONG refs;
    bool primary;
    DWORD caps;
    ALuint source, alBuffer;
    unsigned char *data;
    DWORD size;
    DWORD sampleRate;
    WORD blockAlign;
    LONG volume;
    // the play cursor, which OpenAL's mixer moves (Callback) and the units read and set, under lock
    pthread_mutex_t lock;
    DWORD cursor;
    bool looping;
    bool ended;  // a sound that isn't looped has been given to its end: no more until it's played again
    Buffer3D facet;
    // SetFX's ParamEq bands, run in order on the samples the source reads (16-bit buffers only), under lock
    WORD channels, bits;
    DWORD fxCount;
    EqBand fx[MAX_FX];
    // a mono buffer is given to OpenAL as floats in the device's channels (speakerLayout: stereo, or a surround
    // layout) with its own gain per channel (Spread), so OpenAL Soft pans nothing: a 3D buffer at DirectSound's pan
    // (PanGains or SurroundGains, from its position, under lock), a 2D one at unity in the front pair, as DirectSound
    // plays a mono buffer at pan 0
    bool spread;
    const SpeakerLayout *layout;  // the device's when the buffer was made
    float position[3];
    float pan[8];  // the gains the last block ended at (OpenAL's mixer thread)
    // what DirectSound would say of the buffer when OpenAL can't (a lost device stops every source): played and not
    // stopped since, nor at its end; under lock. And its pitch and the device it plays on, for playing on silently
    bool wantPlaying;
    float pitch;
    LONG room;  // EAX's Room for a 3D buffer's send (EAXSOURCE_ROOM), given again to a source made late (Attach)
    double silentFrames;  // the part of a frame the silent clock owes it (PlaySilently)
    ALCdevice *alDevice;  // NULL until it has a source (no output yet)
    ALenum alFormatGiven;  // OpenAL's format of the buffer's own samples
    bool listed;
    Buffer *next, *previous;  // the list of buffers (firstBuffer), under buffersLock
#if defined(PLATFORM_VITA)
    // the queued AL buffers in place of the callback buffer: QUEUE_BUFFERS chunks of about 21 ms each (chunkFrames
    // is the rate / 48, 256..1024 frames), so the fill cursor runs about 167 ms ahead of the speakers at any rate
    // (8 chunks since 2026-12-20: 4 chunks/85 ms underran under Vita3K load -- loading and cutscene start starve
    // the feeder and the OpenAL mixer alike; the deeper queue is the cushion, and Stop/SetCurrentPosition flush
    // it, so it adds no stop/seek latency, only a longer tail a retrigger must flush, which Play now does).
    // queuedIds/queuedFrames are the queue in play order (a ring at queuedHead), freeIds the rest; together they
    // are queueBuffers once Attach has made them. All of it, and every AL queue call on the source, is under
    // queueLock, which is taken before lock wherever both are held (the feeder, Play, Stop, SetCurrentPosition,
    // GetCurrentPosition, PlayAgain, Attach, the destructor)
    enum
    {
        QUEUE_BUFFERS = 8,
        QUEUE_MIN_FRAMES = 256,
        QUEUE_MAX_FRAMES = 1024,
    };
    ALuint queueBuffers[QUEUE_BUFFERS];
    ALuint queuedIds[QUEUE_BUFFERS];
    ALint queuedFrames[QUEUE_BUFFERS];
    int queuedHead, queuedCount;
    ALuint freeIds[QUEUE_BUFFERS];
    int freeCount;
    ALsizei chunkFrames;
    unsigned char *chunk;  // one chunk's samples, filled by Read/Spread and given to alBufferData
    pthread_mutex_t queueLock;
    /* section 80: 8 ms query cache. RescaleChannelVolumes, the sound
       manager and CAEStaticChannel::Service each ask every channel
       for play time/status in the same frame; each ask took queueLock
       + two alGetSourcei against the feeder/mixer (perf7 hwService
       2.6 ms median, 4-6 ms in San Fierro, lockWait 1.3-3.3 ms).
       A position/status at most 8 ms old (under half an audio chunk)
       collapses the duplicates; Play/Stop/SetCurrentPosition/
       PlayAgain invalidate. Aligned 32-bit fields, benign races. */
    volatile unsigned int cachedPosAtMs, cachedStatusAtMs;
    volatile DWORD cachedPos, cachedStatus;
    static unsigned int VitaNowMs()
    {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        return (unsigned int)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
    }
    void VitaInvalidateQueryCache() { cachedPosAtMs = cachedStatusAtMs = 0; }
#endif

    void RunFX(unsigned char *samples, ALsizei bytes)
    {
        short *sample = (short *)samples;
        ALsizei count = bytes / 2;
        for (ALsizei i = 0; i < count; i++) {
            int channel = channels == 2 ? (i & 1) : 0;
            float value = sample[i];
            for (DWORD band = 0; band < fxCount; band++)
                value = fx[band].Run(channel, value);
            sample[i] = value >= 32767.0f ? 32767 : value <= -32768.0f ? -32768 : (short)lrintf(value);
        }
    }

    // the buffer's bytes from the play cursor, as many as fit in `bytes`, under lock
    ALsizei Read(unsigned char *to, ALsizei bytes)
    {
        Buffer *buffer = this;
        ALsizei given = 0;
        DWORD position = buffer->cursor;
        while (given < bytes && buffer->size && !buffer->ended) {
            if (position >= buffer->size) {
                if (!buffer->looping) {
                    buffer->ended = true;
                    break;
                }
                position = 0;
            }
            DWORD part = buffer->size - position;
            if (part > (DWORD)(bytes - given))
                part = bytes - given;
            memcpy(to + given, buffer->data + position, part);
            given += part;
            position += part;
        }
        // a sound that isn't looped ends here, and OpenAL stops the source once it has played what it was given;
        // DirectSound's cursor goes back to the start
        if (position >= buffer->size && !buffer->looping) {
            buffer->ended = true;
            position = 0;
        }
        buffer->cursor = position;
        if (buffer->ended)
            buffer->wantPlaying = false;
        if (buffer->fxCount)
            buffer->RunFX(to, given);
        return given;
    }

    // the gains of a mono buffer's channels now: a 3D buffer's pan from its position, a 2D one's unity in the front
    // pair (the first two channels of every layout)
    void Gains(float *gains)
    {
        if (!(caps & DSBCAPS_CTRL3D)) {
            for (int c = 0; c < layout->channels; c++)
                gains[c] = c < 2 ? 1.0f : 0.0f;
        } else if (layout->channels == 2)
            PanGains(position, gains[0], gains[1]);
        else
            SurroundGains(position, *layout, gains);
    }

    // a mono buffer's samples, read into the end of the block, as floats in the layout's channels from its start
    // (each frame is written after it's read, and never over a frame still to be read), the gains going from the last
    // block's to this one's across it
    ALsizei Spread(unsigned char *to, ALsizei bytes)
    {
        int count = layout->channels;
        ALsizei frames = bytes / (4 * count);
        unsigned char *from = to + bytes - frames * blockAlign;
        ALsizei given = Read(from, frames * blockAlign) / blockAlign;
        float gains[8], steps[8];
        Gains(gains);
        for (int c = 0; c < count; c++)
            steps[c] = given ? (gains[c] - pan[c]) / (float)given : 0.0f;
        float *out = (float *)to;
        for (ALsizei i = 0; i < given; i++) {
            float sample = bits == 16 ? ((short *)from)[i] * (1.0f / 32768.0f) : (from[i] - 128) * (1.0f / 128.0f);
            for (int c = 0; c < count; c++)
                out[i * count + c] = sample * (pan[c] + steps[c] * (float)(i + 1));
        }
        for (int c = 0; c < count; c++)
            pan[c] = gains[c];
        return given * 4 * count;
    }

    static ALsizei AL_APIENTRY Callback(ALvoid *user, ALvoid *out, ALsizei bytes)
    {
        Buffer *buffer = (Buffer *)user;
        pthread_mutex_lock(&buffer->lock);
        ALsizei given =
            buffer->spread ? buffer->Spread((unsigned char *)out, bytes) : buffer->Read((unsigned char *)out, bytes);
        pthread_mutex_unlock(&buffer->lock);
        return given;
    }

#if defined(PLATFORM_VITA)
    // one frame's bytes as OpenAL is given it: a mono buffer spread to
    // stereo 16-bit (below), or the buffer's own frame
    ALsizei FrameBytesOut() const { return spread ? 4 : blockAlign; }

    // Spread, but to stereo 16-bit instead of stereo float32: the float
    // format + AL_DIRECT_CHANNELS_SOFT combination the desktop path uses
    // is unproven on the Vita's OpenAL Soft 1.19.1 (and in Vita3K), where
    // every proven consumer (the loader port) queues plain 16-bit PCM.
    // Menu sounds are mono, so they all took the float path and none was
    // heard although the device opened at 44100 Hz and the feeder ran.
    ALsizei Spread16(unsigned char *to, ALsizei bytes)
    {
        ALsizei frames = bytes / 4;
        unsigned char *from = to + bytes - frames * blockAlign;
        ALsizei given = Read(from, frames * blockAlign) / blockAlign;
        float gains[8], steps[8];
        Gains(gains);
        for (int c = 0; c < 2; c++)
            steps[c] = given ? (gains[c] - pan[c]) / (float)given : 0.0f;
        short *out = (short *)to;
        for (ALsizei i = 0; i < given; i++) {
            float sample = bits == 16 ? ((short *)from)[i] * (1.0f / 32768.0f) : (from[i] - 128) * (1.0f / 128.0f);
            for (int c = 0; c < 2; c++) {
                float value = sample * (pan[c] + steps[c] * (float)(i + 1)) * 32767.0f;
                out[i * 2 + c] = value >= 32767.0f ? 32767 : value <= -32768.0f ? -32768 : (short)lrintf(value);
            }
        }
        for (int c = 0; c < 2; c++)
            pan[c] = gains[c];
        return given * 4;
    }

    // where the speakers are in the buffer, in its bytes: the fill cursor less what is queued but not yet played
    // (the processed buffers whole, and AL_SAMPLE_OFFSET into the one playing), wrapped into the buffer. Under
    // queueLock, so the queue and the fill cursor stand still while OpenAL's offsets are read; a finished sound's
    // queue is all processed and its cursor is back at 0, and a small loop's queue can hold the buffer more than
    // once, which the wrap takes care of
    DWORD PlayPositionLocked()
    {
        pthread_mutex_lock(&lock);
        DWORD fill = cursor, bytes = size;
        WORD align = blockAlign;
        pthread_mutex_unlock(&lock);
        if (!source || !queuedCount || !bytes)
            return fill;
        ALint processed = 0, offset = 0;
        alGetSourcei(source, AL_BUFFERS_PROCESSED, &processed);
        alGetSourcei(source, AL_SAMPLE_OFFSET, &offset);
        if (processed < 0)
            processed = 0;
        if (processed > queuedCount)
            processed = queuedCount;
        long long unplayed = 0;
        for (int i = processed; i < queuedCount; i++)
            unplayed += queuedFrames[(queuedHead + i) % QUEUE_BUFFERS];
        if (processed < queuedCount) {
            // AL_SAMPLE_OFFSET is into the buffer playing, the first unprocessed one
            ALint playing = queuedFrames[(queuedHead + processed) % QUEUE_BUFFERS];
            ALint left = playing - offset;
            unplayed += (left > 0 ? left : 0) - playing;
        }
        long long position = (long long)fill - unplayed * align;
        position %= bytes;
        if (position < 0)
            position += bytes;
        return (DWORD)position;
    }

    // the queue emptied and the source stopped, every buffer free again, under queueLock. The fill cursor is the
    // caller's to put right (RewindToPlayPositionLocked, SetCurrentPosition, PlayAgain)
    void FlushQueueLocked()
    {
        if (source) {
            alSourceStop(source);  // every queued buffer is processed now, so all of them unqueue
            if (queuedCount) {
                ALuint ids[QUEUE_BUFFERS];
                for (int i = 0; i < queuedCount; i++)
                    ids[i] = queuedIds[(queuedHead + i) % QUEUE_BUFFERS];
                alSourceUnqueueBuffers(source, queuedCount, ids);
            }
        }
        for (int i = 0; i < queuedCount; i++)
            freeIds[freeCount++] = queuedIds[(queuedHead + i) % QUEUE_BUFFERS];
        queuedHead = queuedCount = 0;
    }

    // back to where the speakers had got to, queue flushed: Stop's pause and a Play that restarts keep the
    // unplayed tail instead of skipping it. A sound that had ended and finished is at 0 and can be played again
    void RewindToPlayPositionLocked()
    {
        DWORD position = PlayPositionLocked();
        pthread_mutex_lock(&lock);
        cursor = position;
        ended = false;
        pthread_mutex_unlock(&lock);
        FlushQueueLocked();
    }

    // every free buffer filled from the cursor through Read/Spread, as the callback would, and queued, under
    // queueLock. A sound that isn't looped queues its last chunk and no more (Read sets ended and wantPlaying
    // false as it fills it, as on the callback path); the feeder unqueues the tail as it finishes
    void RefillQueueLocked()
    {
        if (!source || !chunk)
            return;
        alGetError();  // a stale error (a direct-channels set the library lacks) isn't this fill's
        while (freeCount > 0) {
            pthread_mutex_lock(&lock);
            bool fill = wantPlaying && !ended;
            ALsizei given = 0;
            if (fill)
                given = spread ? Spread16(chunk, chunkFrames * FrameBytesOut())
                               : Read(chunk, chunkFrames * FrameBytesOut());
            pthread_mutex_unlock(&lock);
            ALsizei frames = given / FrameBytesOut();
            if (!fill || frames <= 0)
                break;
            {
                /* the first fills, with their peak: peak 0 means the game
                   gave silence (volume/bank), peak > 0 queued and playing
                   but unheard means the device/backend. Either way the
                   next log says which side of OpenAL the silence is on */
                static int logged;
                static long long fillTotal;
                fillTotal++;
                if (logged < 12)  /* section 80: no periodic fill log; VitaLog syncs storage from the feeder under queueLock (530 lines in the section 79 log) */ {
                    int peak = 0;
                    if (bits == 16 || spread)
                        for (ALsizei i = 0; i + 1 < given; i += 2) {
                            int v = ((short *)chunk)[i / 2];
                            if (v < 0)
                                v = -v;
                            if (v > peak)
                                peak = v;
                        }
                    VitaLog("audio: fill #%lld rate=%u ch=%u spread=%d frames=%d peak=%d gain=%.3f queued=%d",
                            fillTotal, (unsigned)sampleRate, (unsigned)channels, spread ? 1 : 0, (int)frames, peak,
                            GainFromVolume(volume), queuedCount);
                    logged++;
                }
            }
            VitaTraceAdd(VT_AUDIO_FILL, 1);
            ALuint id = freeIds[--freeCount];
            alBufferData(id, spread ? AL_FORMAT_STEREO16 : alFormatGiven, chunk, given, sampleRate);
            alSourceQueueBuffers(source, 1, &id);
            if (alGetError() != AL_NO_ERROR) {
                freeIds[freeCount++] = id;
                break;
            }
            int at = (queuedHead + queuedCount) % QUEUE_BUFFERS;
            queuedIds[at] = id;
            queuedFrames[at] = frames;
            queuedCount++;
        }
    }
#endif

public:
    Buffer()
        : refs(1), primary(false), caps(0), source(0), alBuffer(0), data(NULL), size(0), sampleRate(0), blockAlign(1),
          volume(DSBVOLUME_MAX), cursor(0), looping(false), ended(false), channels(1), bits(16), fxCount(0),
          spread(false), layout(speakerLayout), wantPlaying(false), pitch(1.0f), room(0), silentFrames(0.0),
          alDevice(NULL), alFormatGiven(0), listed(false), next(NULL), previous(NULL)
    {
        position[0] = position[1] = position[2] = 0.0f;
        for (int c = 0; c < 8; c++)
            pan[c] = 0.0f;
        pthread_mutex_init(&lock, NULL);
#if defined(PLATFORM_VITA)
        for (int i = 0; i < QUEUE_BUFFERS; i++)
            queueBuffers[i] = queuedIds[i] = freeIds[i] = 0, queuedFrames[i] = 0;
        queuedHead = queuedCount = freeCount = 0;
        chunkFrames = 0;
        chunk = NULL;
        pthread_mutex_init(&queueLock, NULL);
        cachedPosAtMs = cachedStatusAtMs = 0;
        cachedPos = cachedStatus = 0;
#endif
        facet.owner = this;
    }

    ~Buffer()
    {
        if (listed) {
            pthread_mutex_lock(&buffersLock);
            if (previous)
                previous->next = next;
            else
                firstBuffer = next;
            if (next)
                next->previous = previous;
            pthread_mutex_unlock(&buffersLock);
        }
#if defined(PLATFORM_VITA)
        // unlisted above, so the feeder takes no new reference to it; one already servicing it holds a reference
        // and finishes first. queueLock keeps a stray Play/GetCurrentPosition out of the teardown
        pthread_mutex_lock(&queueLock);
        if (source) {
            alSourceStop(source);
            alSourcei(source, AL_BUFFER, 0);  // detaches the whole queue
            alDeleteSources(1, &source);
        }
        {
            ALuint ids[QUEUE_BUFFERS];
            int count = 0;
            for (int i = 0; i < QUEUE_BUFFERS; i++)
                if (queueBuffers[i])
                    ids[count++] = queueBuffers[i];
            if (count)
                alDeleteBuffers(count, ids);
        }
        pthread_mutex_unlock(&queueLock);
        pthread_mutex_destroy(&queueLock);
        free(chunk);
#else
        if (source) {
            alSourceStop(source);
            alSourcei(source, AL_BUFFER, 0);
            alDeleteSources(1, &source);
        }
        if (alBuffer)
            alDeleteBuffers(1, &alBuffer);
#endif
        free(data);
        pthread_mutex_destroy(&lock);
    }

    HRESULT Create(LPCDSBUFFERDESC desc)
    {
        caps = desc->dwFlags;
        if (caps & DSBCAPS_PRIMARYBUFFER) {
            primary = true;
            return DS_OK;
        }
        const WAVEFORMATEX *format = desc->lpwfxFormat;
        if (!format || format->wFormatTag != WAVE_FORMAT_PCM || !desc->dwBufferBytes || format->nChannels < 1 ||
            format->nChannels > 2 || (format->wBitsPerSample != 8 && format->wBitsPerSample != 16))
            return DSERR_INVALIDPARAM;
        // as DirectSound: a 3D buffer is mono
        if ((caps & DSBCAPS_CTRL3D) && format->nChannels != 1)
            return DSERR_INVALIDPARAM;

        ALenum alFormat = format->nChannels == 1 ? (format->wBitsPerSample == 8 ? AL_FORMAT_MONO8 : AL_FORMAT_MONO16)
                                                 : (format->wBitsPerSample == 8 ? AL_FORMAT_STEREO8 : AL_FORMAT_STEREO16);
        sampleRate = format->nSamplesPerSec;
        channels = format->nChannels;
        bits = format->wBitsPerSample;
        blockAlign = format->nBlockAlign ? format->nBlockAlign : 1;
        size = desc->dwBufferBytes / blockAlign * blockAlign;
        data = (unsigned char *)calloc(1, size);
        if (!data)
            return DSERR_GENERIC;
        alFormatGiven = alFormat;
        spread = channels == 1;

        // the source now, or when the device comes (Device::Watch: no output yet)
        pthread_mutex_lock(&buffersLock);
        HRESULT result = alcGetCurrentContext() ? Attach() : DS_OK;
        if (SUCCEEDED(result)) {
            next = firstBuffer;
            if (next)
                next->previous = this;
            firstBuffer = this;
            listed = true;
        }
        pthread_mutex_unlock(&buffersLock);
        return result;
    }

    // the buffer's OpenAL source on the current context, with the volume, pitch and EAX send it was given
    HRESULT Attach()
    {
#if defined(PLATFORM_VITA)
        // held for the whole attach: a buffer made before the device is already listed, and the feeder must not
        // service a half-made queue
        pthread_mutex_lock(&queueLock);
#endif
        alGetError();
        alGenSources(1, &source);
        if (alGetError() != AL_NO_ERROR) {
            source = 0;
#if defined(PLATFORM_VITA)
            pthread_mutex_unlock(&queueLock);
#endif
            return DSERR_GENERIC;
        }
        // a mono buffer's floats are in the layout of the device it's attached to (a late device's too)
        if (spread) {
            pthread_mutex_lock(&lock);
            layout = speakerLayout;
            Gains(pan);
            pthread_mutex_unlock(&lock);
        }
#if defined(PLATFORM_VITA)
        // the queue in place of the callback buffer, and the chunk the feeder fills through Read/Spread
        chunkFrames = sampleRate / 48;
        if (chunkFrames < QUEUE_MIN_FRAMES)
            chunkFrames = QUEUE_MIN_FRAMES;
        if (chunkFrames > QUEUE_MAX_FRAMES)
            chunkFrames = QUEUE_MAX_FRAMES;
        chunk = (unsigned char *)malloc(chunkFrames * FrameBytesOut());
        alGenBuffers(QUEUE_BUFFERS, queueBuffers);
        if (!chunk || alGetError() != AL_NO_ERROR) {
            pthread_mutex_unlock(&queueLock);
            return DSERR_GENERIC;
        }
        for (int i = 0; i < QUEUE_BUFFERS; i++)
            freeIds[freeCount++] = queueBuffers[i];
#else
        alGenBuffers(1, &alBuffer);
        pAlBufferCallbackSOFT(alBuffer, spread ? layout->format : alFormatGiven, sampleRate, Callback, this);
        alSourcei(source, AL_BUFFER, alBuffer);
        if (alGetError() != AL_NO_ERROR)
            return DSERR_GENERIC;
#endif

        // every buffer goes to the speakers as it is: a 2D buffer (the stream's, the silence) and a 3D one panned
        // here (Spread). A surround buffer's channels that a device reopened on fewer speakers lacks are mixed into
        // those it has, rather than dropped
        alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
        alSource3f(source, AL_POSITION, 0.0f, 0.0f, 0.0f);
#if !defined(PLATFORM_VITA)
        /* not on the Vita: a stereo buffer isn't spatialised anyway, and
           direct channels on 1.19.1/Vita3K is one more unproven switch
           between the queue and the speakers */
        alSourcei(source, AL_DIRECT_CHANNELS_SOFT,
                  spread && layout->channels > 2 && directChannelsRemix ? AL_REMIX_UNMATCHED_SOFT : AL_TRUE);
#endif
        // with EAX, a 3D buffer sends to FXSlot0 at EAX's default Room of 0 (a 2D buffer has no EAX)
        if ((caps & DSBCAPS_CTRL3D) && efx.on)
            efx.SetSend(source, room);
        alSourcef(source, AL_GAIN, GainFromVolume(volume));
        alSourcef(source, AL_PITCH, pitch);
        alDevice = alcGetContextsDevice(alcGetCurrentContext());
#if defined(PLATFORM_VITA)
        alGetError();  // the direct-channels set above may be one this library doesn't take; it isn't a failure
        pthread_mutex_unlock(&queueLock);
        StartVitaFeeder();
#endif
        return DS_OK;
    }

    // a buffer made before there was a device (Device::Watch): its source, and playing if it is
    bool AttachLate()
    {
        if (source)
            return true;
        if (FAILED(Attach()))
            return false;
        PlayAgain();
        return true;
    }

    // EAX's Room for the buffer's send (PropertySet)
    void SetRoom(LONG value)
    {
        room = value;
        efx.SetSend(source, room);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object)
    {
        *object = NULL;
        if (primary && iid == IID_IDirectSound3DListener) {
            *object = static_cast<IDirectSound3DListener *>(new Listener);
            return DS_OK;
        }
        if (!primary && (caps & DSBCAPS_CTRL3D) && iid == IID_IDirectSound3DBuffer) {
            AddRef();
            *object = static_cast<IDirectSound3DBuffer *>(&facet);
            return DS_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() { return __atomic_add_fetch(&refs, 1, __ATOMIC_ACQ_REL); }
    ULONG STDMETHODCALLTYPE Release()
    {
        ULONG left = __atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL);
        if (left == 0)
            delete this;
        return left;
    }

    HRESULT STDMETHODCALLTYPE GetCurrentPosition(LPDWORD play, LPDWORD write)
    {
#if defined(PLATFORM_VITA)
        unsigned int nowMs = VitaNowMs();
        DWORD position;
        if (cachedPosAtMs && nowMs - cachedPosAtMs < 8)
            position = cachedPos;
        else {
            pthread_mutex_lock(&queueLock);
            position = PlayPositionLocked();
            pthread_mutex_unlock(&queueLock);
            cachedPos = position;
            cachedPosAtMs = nowMs;
        }
#else
        pthread_mutex_lock(&lock);
        DWORD position = cursor;
        pthread_mutex_unlock(&lock);
#endif
        if (play)
            *play = position;
        if (write)
            *write = position;
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVolume(LPLONG out)
    {
        *out = volume;
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStatus(LPDWORD status)
    {
#if defined(PLATFORM_VITA)
        unsigned int nowMs = VitaNowMs();
        if (!primary && cachedStatusAtMs && nowMs - cachedStatusAtMs < 8) {
            *status = cachedStatus;
            return DS_OK;
        }
#endif
        *status = 0;
        if (primary)
            return DS_OK;
        ALint state = AL_STOPPED;
        if (source)
            alGetSourcei(source, AL_SOURCE_STATE, &state);
        // on a lost device OpenAL has stopped every source, and with no device yet there is none, but the buffer
        // plays on silently (Device::Watch)
        if (state != AL_PLAYING) {
#if defined(PLATFORM_VITA)
            /* A sound shorter than the queue (~167 ms: menu navigation)
               is read to its end at Play, so ended is already true and
               wantPlaying false while its whole tail is still queued.
               Reporting it stopped then made CAEStaticChannel::Service
               release the buffer and cut the sound. A non-empty queue
               is playing, whatever ended/wantPlaying say; the feeder
               empties it as chunks are processed. Lock order is
               queueLock before lock, as everywhere else. */
            pthread_mutex_lock(&queueLock);
            bool queuedTail = queuedCount > 0;
            pthread_mutex_lock(&lock);
            bool playing = queuedTail || (wantPlaying && !ended);
            pthread_mutex_unlock(&lock);
            pthread_mutex_unlock(&queueLock);
#else
            pthread_mutex_lock(&lock);
            bool playing = wantPlaying;
            pthread_mutex_unlock(&lock);
#endif
            if (playing && (!source || DeviceLost(alDevice)
#if defined(PLATFORM_VITA)
                            || true
#endif
                            ))
                state = AL_PLAYING;
        }
        if (state == AL_PLAYING) {
            *status = DSBSTATUS_PLAYING | DSBSTATUS_LOCSOFTWARE;
            if (looping)
                *status |= DSBSTATUS_LOOPING;
        }
#if defined(PLATFORM_VITA)
        if (!primary) {
            cachedStatus = *status;
            cachedStatusAtMs = nowMs;
        }
#endif
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE Lock(DWORD offset, DWORD bytes, LPVOID *audio1, LPDWORD bytes1, LPVOID *audio2,
                                   LPDWORD bytes2, DWORD flags)
    {
        if (!data)
            return DSERR_INVALIDPARAM;
        if (flags & DSBLOCK_ENTIREBUFFER) {
            offset = 0;
            bytes = size;
        }
        if (offset >= size || bytes > size)
            return DSERR_INVALIDPARAM;
        DWORD first = size - offset < bytes ? size - offset : bytes;
        *audio1 = data + offset;
        *bytes1 = first;
        if (audio2) {
            *audio2 = first < bytes ? data : NULL;
            if (bytes2)
                *bytes2 = bytes - first;
        }
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE Unlock(LPVOID, DWORD, LPVOID, DWORD) { return DS_OK; }
    // plays on from the cursor (a stopped buffer keeps its place, as DirectSound's does)
    HRESULT STDMETHODCALLTYPE Play(DWORD, DWORD, DWORD flags)
    {
        if (primary)
            return DSERR_INVALIDPARAM;
#if defined(PLATFORM_VITA)
        VitaInvalidateQueryCache();
        pthread_mutex_lock(&queueLock);
        ALint vitaState = AL_STOPPED;
        if (source)
            alGetSourcei(source, AL_SOURCE_STATE, &vitaState);
        pthread_mutex_lock(&lock);
        if (!source && wantPlaying)
            vitaState = AL_PLAYING;  // no device yet: playing silently
        looping = (flags & DSBPLAY_LOOPING) != 0;
        wantPlaying = true;
        // a finished sound (Read gave its end and put the cursor back at 0) whose tail is still queued/playing:
        // Play again is a replay from the start, not a no-op. With the callback buffer the tail is a few ms and
        // this was unreachable; with ~167 ms queued, a retriggered short sound (menu navigation) lands in it,
        // and leaving ended set meant the feeder never refilled it and the replay was silently lost
        bool finished = ended;
        bool restart = vitaState != AL_PLAYING || finished;
        VitaTraceAdd(VT_AUDIO_PLAY, 1);
        if (restart) {
            ended = false;
            if (spread && (caps & DSBCAPS_CTRL3D))
                Gains(pan);
        }
        pthread_mutex_unlock(&lock);
        if (restart && source) {
            if (finished && vitaState == AL_PLAYING)
                __atomic_add_fetch(&vitaEndedReplays, 1, __ATOMIC_ACQ_REL);
            // whatever the queue still holds is stale (a finished tail, an underrun's processed buffers, a pause):
            // back to where the speakers got to, then a fresh queue from there. After SetCurrentPosition or Stop
            // the queue is already flushed and the cursor already right, so the rewind is a no-op. A finished
            // sound's cursor is already 0, so its queue is just flushed and it replays from the start
            if (finished)
                FlushQueueLocked();
            else
                RewindToPlayPositionLocked();
            RefillQueueLocked();
            if (queuedCount)
                alSourcePlay(source);
            {
                static int logged;
                if (logged < 8) {
                    ALint state = AL_STOPPED;
                    if (source)
                        alGetSourcei(source, AL_SOURCE_STATE, &state);
                    VitaLog("audio: play #%d rate=%u ch=%u queued=%d state=0x%x alError=0x%x", logged,
                            (unsigned)sampleRate, (unsigned)channels, queuedCount, (unsigned)state,
                            (unsigned)alGetError());
                    logged++;
                }
            }
        }
        pthread_mutex_unlock(&queueLock);
        return DS_OK;
#else
        ALint state = AL_STOPPED;
        if (source)
            alGetSourcei(source, AL_SOURCE_STATE, &state);
        pthread_mutex_lock(&lock);
        if (!source && wantPlaying)
            state = AL_PLAYING;  // no device yet: playing silently
        looping = (flags & DSBPLAY_LOOPING) != 0;
        wantPlaying = true;
        if (state != AL_PLAYING) {
            ended = false;
            // a sound starts at its own position's pan, not ramping from the last sound's
            if (spread && (caps & DSBCAPS_CTRL3D))
                Gains(pan);
        }
        pthread_mutex_unlock(&lock);
        if (state != AL_PLAYING && source)
            alSourcePlay(source);
        return DS_OK;
#endif
    }
    HRESULT STDMETHODCALLTYPE SetCurrentPosition(DWORD position)
    {
#if defined(PLATFORM_VITA)
        VitaInvalidateQueryCache();
        pthread_mutex_lock(&queueLock);
        ALint state = AL_STOPPED;
        if (source)
            alGetSourcei(source, AL_SOURCE_STATE, &state);
        pthread_mutex_lock(&lock);
        cursor = position < size ? position / blockAlign * blockAlign : 0;
        ended = false;
        // playing, or still playing out a finished sound's tail (wantPlaying is already false then): either way it
        // goes on from the new place, as the callback would have read it
        bool playing = wantPlaying || state == AL_PLAYING;
        if (playing)
            wantPlaying = true;
        pthread_mutex_unlock(&lock);
        // the queued chunks are from the old place: flush them, and a playing buffer goes on from the new one at
        // once rather than waiting for the feeder to notice a stopped source
        FlushQueueLocked();
        if (playing && source) {
            RefillQueueLocked();
            if (queuedCount)
                alSourcePlay(source);
        }
        pthread_mutex_unlock(&queueLock);
#else
        pthread_mutex_lock(&lock);
        cursor = position < size ? position / blockAlign * blockAlign : 0;
        ended = false;
        pthread_mutex_unlock(&lock);
#endif
        return DS_OK;
    }
    // the primary buffer's format: the device mixes at InitialisePrimaryBuffer's 48000 Hz from the start
    HRESULT STDMETHODCALLTYPE SetFormat(LPCWAVEFORMATEX) { return primary ? DS_OK : DSERR_INVALIDPARAM; }
    HRESULT STDMETHODCALLTYPE SetVolume(LONG value)
    {
        if (value < DSBVOLUME_MIN)
            value = DSBVOLUME_MIN;
        if (value > DSBVOLUME_MAX)
            value = DSBVOLUME_MAX;
        volume = value;
        if (source)
            alSourcef(source, AL_GAIN, GainFromVolume(value));
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFrequency(DWORD frequency)
    {
        if (sampleRate) {
            pthread_mutex_lock(&lock);
            pitch = frequency ? (float)frequency / (float)sampleRate : 1.0f;
            pthread_mutex_unlock(&lock);
            if (source)
                alSourcef(source, AL_PITCH, pitch);
        }
        return DS_OK;
    }
    // DirectSound's Stop keeps the cursor where it is: a pause
    HRESULT STDMETHODCALLTYPE Stop()
    {
#if defined(PLATFORM_VITA)
        VitaInvalidateQueryCache();
        pthread_mutex_lock(&queueLock);
        pthread_mutex_lock(&lock);
        wantPlaying = false;
        pthread_mutex_unlock(&lock);
        // a pause, as DirectSound's: the cursor goes back to where the speakers got to and the queue is flushed,
        // so the next Play replays the unplayed tail instead of skipping it
        if (source)
            RewindToPlayPositionLocked();
        pthread_mutex_unlock(&queueLock);
#else
        pthread_mutex_lock(&lock);
        wantPlaying = false;
        pthread_mutex_unlock(&lock);
        if (source) {
            ALint state = AL_STOPPED;
            alGetSourcei(source, AL_SOURCE_STATE, &state);
            if (state == AL_PLAYING)
                alSourcePause(source);
        }
#endif
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE Restore() { return DS_OK; }
    // DirectSound's effects on a buffer made with DSBCAPS_CTRLFX, set while it isn't playing; only the ParamEq
    // (CAEStreamingChannel's), each starting at the DMO's defaults (8000 Hz, 12 semitones, 0 dB: flat)
    HRESULT STDMETHODCALLTYPE SetFX(DWORD count, LPDSEFFECTDESC effects, LPDWORD results)
    {
        if (primary || !(caps & DSBCAPS_CTRLFX) || count > MAX_FX || (count && !effects) || bits != 16)
            return DSERR_INVALIDPARAM;
        DWORD status = 0;
        GetStatus(&status);
        if (status & DSBSTATUS_PLAYING)
            return DSERR_INVALIDCALL;
        for (DWORD i = 0; i < count; i++) {
            if (effects[i].guidDSFXClass != GUID_DSFX_STANDARD_PARAMEQ) {
                if (results) {
                    for (DWORD j = 0; j < count; j++)
                        results[j] = DSFXR_UNKNOWN;
                }
                return DSERR_UNSUPPORTED;
            }
        }
        pthread_mutex_lock(&lock);
        fxCount = count;
        for (DWORD i = 0; i < count; i++) {
            fx[i].Reset(sampleRate);
            if (results)
                results[i] = DSFXR_LOCSOFTWARE;
        }
        pthread_mutex_unlock(&lock);
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE GetObjectInPath(REFGUID object, DWORD index, REFGUID iid, LPVOID *out);
#if defined(_WIN32)
    // the SDK's interface's others, which PC doesn't call
    HRESULT STDMETHODCALLTYPE GetCaps(LPDSBCAPS) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetFormat(LPWAVEFORMATEX, DWORD, LPDWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetPan(LPLONG) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GetFrequency(LPDWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE Initialize(LPDIRECTSOUND, LPCDSBUFFERDESC) { return DSERR_ALREADYINITIALIZED; }
    HRESULT STDMETHODCALLTYPE SetPan(LONG) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE AcquireResources(DWORD, DWORD, LPDWORD) { return DSERR_UNSUPPORTED; }
#endif

    // IDirectSoundFXParamEq::SetAllParameters on band `index`: out of the DMO's ranges (80 Hz to 16 kHz and below a
    // third of the rate, 1 to 36 semitones, -15 to +15 dB) is refused and the band kept, as the DMO does
    HRESULT SetEq(DWORD index, LPCDSFXParamEq params)
    {
        if (!params || params->fCenter < 80.0f || params->fCenter > 16000.0f ||
            params->fCenter > (float)sampleRate / 3.0f || params->fBandwidth < 1.0f || params->fBandwidth > 36.0f ||
            params->fGain < -15.0f || params->fGain > 15.0f)
            return E_INVALIDARG;
        pthread_mutex_lock(&lock);
        if (index < fxCount) {
            fx[index].params = *params;
            fx[index].Design(sampleRate);
        }
        pthread_mutex_unlock(&lock);
        if (traceAudio)
            fprintf(stderr, "gta_sa: %.2f s: ParamEq %u: %.0f Hz, %.0f semitones, %+.2f dB\n", TraceTime(),
                    (unsigned)index, params->fCenter, params->fBandwidth, params->fGain);
        return DS_OK;
    }

    ALuint Source() const { return source; }
    ALCdevice *AlDevice() const { return alDevice; }
    Buffer *Next() const { return next; }

    // `seconds` of the buffer played on a lost device, to `scratch`'s `size` bytes at a time and dropped: the cursor
    // moves, a loop wraps and a sound that isn't looped ends, as the mixer would have them (Device::Watch)
    void PlaySilently(double seconds, unsigned char *scratch, ALsizei size)
    {
        pthread_mutex_lock(&lock);
        ALsizei frameBytes = spread ? 4 * layout->channels : blockAlign;
        if (wantPlaying && size >= frameBytes) {
            silentFrames += seconds * (double)sampleRate * (double)pitch;
            while (silentFrames >= 1.0 && wantPlaying) {
                double frames = silentFrames < (double)(size / frameBytes) ? silentFrames : (double)(size / frameBytes);
                ALsizei bytes = (ALsizei)frames * frameBytes;
                if (spread)
                    Spread(scratch, bytes);
                else
                    Read(scratch, bytes);
                silentFrames -= (double)(ALsizei)frames;
            }
        }
        if (!wantPlaying)
            silentFrames = 0.0;
        pthread_mutex_unlock(&lock);
    }

    // the device is back: the buffer plays again from its cursor if it was playing
    void PlayAgain()
    {
#if defined(PLATFORM_VITA)
        VitaInvalidateQueryCache();
        pthread_mutex_lock(&queueLock);
        pthread_mutex_lock(&lock);
        bool playing = wantPlaying;
        silentFrames = 0.0;
        pthread_mutex_unlock(&lock);
        if (source) {
            // no rewind: the silent clock (or the wait for a device) already moved the cursor past whatever the
            // queue holds, so the queue is flushed as stale and refilled from the cursor
            FlushQueueLocked();
            if (playing) {
                RefillQueueLocked();
                if (queuedCount)
                    alSourcePlay(source);
            }
        }
        pthread_mutex_unlock(&queueLock);
#else
        pthread_mutex_lock(&lock);
        bool playing = wantPlaying;
        silentFrames = 0.0;
        pthread_mutex_unlock(&lock);
        ALint state = AL_STOPPED;
        if (source)
            alGetSourcei(source, AL_SOURCE_STATE, &state);
        if (playing && source && state != AL_PLAYING)
            alSourcePlay(source);
#endif
    }

#if defined(PLATFORM_VITA)
    // the feeder's unlocked hint: only buffers playing or holding a queue need a step. Read without queueLock
    // (a stale answer costs one 5 ms sweep; Play refills and starts synchronously, so a just-started buffer
    // never waits on this), rechecked under queueLock in VitaService. Skipping the ~48 idle static channels
    // keeps a sweep to the handful of buffers actually sounding, which matters when the CPU is the bottleneck
    bool VitaServiceHint() const { return queuedCount > 0 || wantPlaying; }

    // one feeder step: the processed chunks unqueued, the free ones refilled and queued, and a source that
    // underran (stopped with a queue to play) started again. A finished sound's tail is unqueued as it drains
    void VitaService()
    {
        pthread_mutex_lock(&queueLock);
        if (source && (queuedCount || freeCount)) {
            pthread_mutex_lock(&lock);
            bool want = wantPlaying && !ended;
            pthread_mutex_unlock(&lock);
            int queuedBefore = queuedCount;
            if (queuedBefore > 0) {
                static volatile int queuedMaxSeen;
                if (queuedBefore > queuedMaxSeen) {
                    queuedMaxSeen = queuedBefore;
                    VitaTraceSet(VT_AUDIO_QUEUED_MAX, queuedBefore);
                }
            }
            if (queuedCount) {
                ALint processed = 0;
                alGetSourcei(source, AL_BUFFERS_PROCESSED, &processed);
                if (processed > queuedCount)
                    processed = queuedCount;
                if (processed > 0) {
                    ALuint ids[QUEUE_BUFFERS];
                    for (int i = 0; i < processed; i++)
                        ids[i] = queuedIds[(queuedHead + i) % QUEUE_BUFFERS];
                    alSourceUnqueueBuffers(source, processed, ids);
                    for (int i = 0; i < processed; i++)
                        freeIds[freeCount++] = ids[i];
                    queuedHead = (queuedHead + processed) % QUEUE_BUFFERS;
                    queuedCount -= processed;
                }
            }
            if (want && queuedBefore > 0 && queuedCount == 0) {
                // the whole queue played out while more was wanted: the speakers starved (feeder or mixer
                // starved under load), however briefly. Counted always, logged for the first few only --
                // VitaLog syncs to storage, and logging every underrun under load would deepen it. The
                // feeder's rate-limited summary carries the totals and its worst gap
                LONG total = __atomic_add_fetch(&vitaUnderruns, 1, __ATOMIC_ACQ_REL);
                VitaTraceAdd(VT_AUDIO_UNDERRUN, 1);
                if (total <= 3)
                    VitaLog("audio: UNDERRUN #%ld rate=%u ch=%u size=%u queuedBefore=%d (queue drained while "
                            "playing; feeder/mixer starved?)",
                            (long)total, (unsigned)sampleRate, (unsigned)channels, (unsigned)size, queuedBefore);
            }
            if (want) {
                RefillQueueLocked();
                ALint state = AL_STOPPED;
                alGetSourcei(source, AL_SOURCE_STATE, &state);
                if (state != AL_PLAYING && state != AL_PAUSED && queuedCount) {
                    if (queuedBefore > 0)
                        __atomic_add_fetch(&vitaRestarts, 1, __ATOMIC_ACQ_REL);
                    alSourcePlay(source);
                }
            }
        }
        pthread_mutex_unlock(&queueLock);
    }
#endif

    void SetPosition3D(float x, float y, float z)
    {
        pthread_mutex_lock(&lock);
        position[0] = x;
        position[1] = y;
        position[2] = z;
        pthread_mutex_unlock(&lock);
    }
};

#if defined(PLATFORM_VITA)
// the feeder: every 5 ms, every sounding buffer's processed chunks are unqueued and refilled
// (Buffer::VitaService). A chunk is about 21 ms and eight are queued (~167 ms), so a step can be very late
// under load before a source underruns, and an underrun is restarted by the next step. The buffers are
// snapshotted under buffersLock with a reference each, so servicing one never holds that lock (creating or
// destroying a buffer isn't held up by a sweep) and a buffer released mid-sweep lives until its step is done.
// Only buffers with a queue or wanting to play are snapshotted (VitaServiceHint), and the snapshot array is
// kept and grown, not malloc'd every 5 ms: under load this thread must cost as little as possible, since its
// lateness is exactly what underruns. Its worst start-to-start gap and sweep time are logged rate-limited
// with the underrun/restart totals, so a log shows whether starvation (gap >> 5 ms) or something else
// (a fade/stop, a stream slot not refilled) cut the sound. The thread runs for the process's life, like the
// watcher's; it is started once, by the first Attach or OpenOutput
void *VitaFeederMain(void *)
{
#if defined(GTASA_VITA_CAP_UNLOCKER)
    VitaPinCurrentThread(2, "audio-feeder");
#endif
    Buffer **buffers = NULL;
    int capacity = 0;
    double lastStart = 0.0, lastSummary = 0.0, maxGapMs = 0.0, maxSweepMs = 0.0;
    LONG loggedUnderruns = 0, loggedRestarts = 0;
    for (;;) {
        SleepMs(5);
        VitaTraceAdd(VT_AUDIO_FEEDER, 1);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double start = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
        if (lastStart > 0.0 && (start - lastStart) * 1000.0 > maxGapMs)
            maxGapMs = (start - lastStart) * 1000.0;
        lastStart = start;
        pthread_mutex_lock(&buffersLock);
        int total = 0;
        for (Buffer *buffer = firstBuffer; buffer; buffer = buffer->Next())
            total++;
        if (total > capacity) {
            Buffer **grown = (Buffer **)realloc(buffers, total * sizeof(Buffer *));
            if (grown) {
                buffers = grown;
                capacity = total;
            }
        }
        int count = 0;
        if (buffers)
            for (Buffer *buffer = firstBuffer; buffer && count < capacity; buffer = buffer->Next())
                if (buffer->VitaServiceHint()) {
                    buffer->AddRef();
                    buffers[count++] = buffer;
                }
        pthread_mutex_unlock(&buffersLock);
        for (int i = 0; i < count; i++) {
            buffers[i]->VitaService();
            buffers[i]->Release();
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        double sweepMs = ((double)now.tv_sec + (double)now.tv_nsec / 1e9 - start) * 1000.0;
        if (sweepMs > maxSweepMs)
            maxSweepMs = sweepMs;
        LONG underruns = __atomic_add_fetch(&vitaUnderruns, 0, __ATOMIC_ACQ_REL);
        LONG restarts = __atomic_add_fetch(&vitaRestarts, 0, __ATOMIC_ACQ_REL);
        if ((underruns != loggedUnderruns || restarts != loggedRestarts || maxGapMs > 40.0) &&
            start - lastSummary >= 5.0) {
            lastSummary = start;
            VitaLog("audio: feeder summary underruns=%ld (+%ld) restarts=%ld (+%ld) endedReplays=%ld "
                    "maxGapMs=%.0f maxSweepMs=%.1f activeBuffers=%d queueChunks=%d",
                    (long)underruns, (long)(underruns - loggedUnderruns), (long)restarts,
                    (long)(restarts - loggedRestarts),
                    (long)__atomic_add_fetch(&vitaEndedReplays, 0, __ATOMIC_ACQ_REL), maxGapMs, maxSweepMs, count,
                    8);
            loggedUnderruns = underruns;
            loggedRestarts = restarts;
            maxGapMs = maxSweepMs = 0.0;
        }
    }
    return NULL;
}

pthread_mutex_t vitaFeederLock = PTHREAD_MUTEX_INITIALIZER;
bool vitaFeederStarted;

void StartVitaFeeder()
{
    pthread_mutex_lock(&vitaFeederLock);
    if (!vitaFeederStarted) {
        pthread_t thread;
        /* Section 64: feeder on a 256 KB stack, not the ~32 KB SDK
           default (section 33 small-stack class). */
        pthread_attr_t feederAttributes;
        pthread_attr_init(&feederAttributes);
        pthread_attr_setstacksize(&feederAttributes, 256 * 1024);
        bool feederCreated = pthread_create(&thread, &feederAttributes, VitaFeederMain, NULL) == 0;
        pthread_attr_destroy(&feederAttributes);
        if (feederCreated) {
            pthread_detach(thread);
            vitaFeederStarted = true;
            VitaLog("audio: queued-buffer feeder thread started (8 chunks of ~21 ms per buffer, ~167 ms queued, 5 ms step)");
        } else
            VitaLog("audio: feeder thread FAILED to start: queued buffers will underrun after ~167 ms");
    }
    pthread_mutex_unlock(&vitaFeederLock);
}
#endif

// a band of SetFX's ParamEq (GetObjectInPath): its references are the buffer's
class ParamEq : public IDirectSoundFXParamEq
{
    volatile LONG refs;
    Buffer *owner;
    DWORD index;

public:
    ParamEq(Buffer *buffer, DWORD band) : refs(1), owner(buffer), index(band) { owner->AddRef(); }
    ~ParamEq() { owner->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **object)
    {
        *object = NULL;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() { return __atomic_add_fetch(&refs, 1, __ATOMIC_ACQ_REL); }
    ULONG STDMETHODCALLTYPE Release()
    {
        ULONG left = __atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL);
        if (left == 0)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE SetAllParameters(LPCDSFXParamEq params) { return owner->SetEq(index, params); }
#if defined(_WIN32)
    HRESULT STDMETHODCALLTYPE GetAllParameters(LPDSFXParamEq) { return DSERR_UNSUPPORTED; }
#endif
};

HRESULT STDMETHODCALLTYPE Buffer::GetObjectInPath(REFGUID object, DWORD index, REFGUID iid, LPVOID *out)
{
    *out = NULL;
    if (object != GUID_All_Objects && object != GUID_DSFX_STANDARD_PARAMEQ)
        return DSERR_OBJECTNOTFOUND;
    if (iid != IID_IDirectSoundFXParamEq)
        return E_NOINTERFACE;
    pthread_mutex_lock(&lock);
    DWORD count = fxCount;
    pthread_mutex_unlock(&lock);
    if (index >= count)
        return DSERR_OBJECTNOTFOUND;
    *out = static_cast<IDirectSoundFXParamEq *>(new ParamEq(this, index));
    return DS_OK;
}

// EAX 4.0 through a 3D buffer (eax.h's property sets): the context's primary slot, FXSlot0's reverb environment and
// Room, and the source's Room; anything else PC doesn't set and is refused
class PropertySet : public IKsPropertySet
{
    volatile LONG refs;
    Buffer *owner;

public:
    explicit PropertySet(Buffer *buffer) : refs(1), owner(buffer) { owner->AddRef(); }
    ~PropertySet() { owner->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **object)
    {
        *object = NULL;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() { return __atomic_add_fetch(&refs, 1, __ATOMIC_ACQ_REL); }
    ULONG STDMETHODCALLTYPE Release()
    {
        ULONG left = __atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL);
        if (left == 0)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE Set(REFGUID set, ULONG id, LPVOID, ULONG, LPVOID data, ULONG length)
    {
        // EAX's deferred flag: the settings are applied as they come, as the listener's are
        id &= ~0x80000000u;
        if (!efx.on || !data)
            return E_INVALIDARG;
        if (set == EAXPROPERTYID_EAX40_Context && id == EAXCONTEXT_PRIMARYFXSLOTID && length >= sizeof(GUID))
            // the only slot there is
            return *(const GUID *)data == EAXPROPERTYID_EAX40_FXSlot0 ? DS_OK : E_INVALIDARG;
        if (set == EAXPROPERTYID_EAX40_FXSlot0 && id == EAXREVERB_ENVIRONMENT && length >= 4) {
            unsigned environment = *(const unsigned *)data;
            if (environment >= EAX_ENVIRONMENT_COUNT)
                return E_INVALIDARG;
            // as EAX does, the environment sets every reverb parameter to its preset, its Room among them
            efx.reverb = eaxPresets[environment];
            efx.Apply();
            if (traceAudio)
                fprintf(stderr, "gta_sa: %.2f s: EAX environment %u\n", TraceTime(), environment);
            return DS_OK;
        }
        if (set == EAXPROPERTYID_EAX40_FXSlot0 && id == EAXREVERB_ROOM && length >= 4) {
            LONG room = *(const LONG *)data;
            if (room < -10000 || room > 0)
                return E_INVALIDARG;
            efx.reverb.flGain = GainFromVolume(room);
            efx.Apply();
            if (traceAudio)
                fprintf(stderr, "gta_sa: %.2f s: EAX room %ld mB\n", TraceTime(), (long)room);
            return DS_OK;
        }
        if (set == EAXPROPERTYID_EAX40_Source && id == EAXSOURCE_ROOM && length >= 4) {
            LONG room = *(const LONG *)data;
            if (room < -10000 || room > 1000)
                return E_INVALIDARG;
            owner->SetRoom(room);
            return DS_OK;
        }
        return E_NOTIMPL;
    }
#if defined(_WIN32)
    HRESULT STDMETHODCALLTYPE Get(REFGUID, ULONG, LPVOID, ULONG, LPVOID, ULONG, PULONG) { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QuerySupport(REFGUID, ULONG, PULONG) { return E_NOTIMPL; }
#endif
};

// a 3D buffer's IKsPropertySet: EAX, when there is EFX to put it on
HRESULT STDMETHODCALLTYPE Buffer3D::QueryInterface(REFIID iid, void **object)
{
    *object = NULL;
    if (iid == IID_IKsPropertySet && efx.on) {
        *object = static_cast<IKsPropertySet *>(new PropertySet(owner));
        return DS_OK;
    }
    return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE Buffer3D::AddRef() { return owner->AddRef(); }
ULONG STDMETHODCALLTYPE Buffer3D::Release() { return owner->Release(); }
HRESULT STDMETHODCALLTYPE Buffer3D::SetPosition(D3DVALUE x, D3DVALUE y, D3DVALUE z, DWORD)
{
    owner->SetPosition3D(x, y, z);
    return DS_OK;
}

class Device : public IDirectSound8
{
    volatile LONG refs;
    ALCdevice *device;
    ALCcontext *context;
    bool eax;  // this device has EAX on EFX (the game's, not the movies')
    bool withEax;  // the game's device
    ALCint attributes[10];  // the context's, for a reopen
    // the watcher (Watch): a lost device's buffers played on silently and the device reopened
    WatchThread watcher;
    bool watching;
    volatile LONG quit;
    ReopenDeviceFunction ReopenDevice;
    ResetDeviceFunction ResetDevice;
    LPALCGETINTEGER64VSOFT GetInteger64;
    // the default output's changes (ALC_SOFT_system_events), followed where the backend doesn't (FollowDefault)
    EventControlFunction EventControl;
    EventCallbackFunction EventCallback;
    volatile LONG defaultChanged;

    static bool FollowDefault()
    {
        const char *setting = getenv("GTASA_PORT_AUDIO_FOLLOW");
        if (setting && *setting)
            return setting[0] != '0';
#if defined(_WIN32) || defined(__APPLE__)
        return true;
#else
        return false;
#endif
    }

    static void ALC_APIENTRY SystemEvent(ALCenum event, ALCenum deviceType, ALCdevice *, ALCsizei, const ALCchar *,
                                         void *self)
    {
        if (event == EVENT_DEFAULT_DEVICE_CHANGED && deviceType == EVENT_PLAYBACK_DEVICE)
            __atomic_add_fetch(&((Device *)self)->defaultChanged, 1, __ATOMIC_ACQ_REL);
    }

    void WatchDefault(bool on)
    {
        if (!EventControl || !EventCallback)
            return;
        if (on)
            EventCallback(SystemEvent, this);
        EventControl(1, &EVENT_DEFAULT_DEVICE_CHANGED, on ? ALC_TRUE : ALC_FALSE);
        if (!on)
            EventCallback(NULL, NULL);
    }

    enum
    {
        WATCH_MS = 20,        // the silent clock's step
        REOPEN_MS = 1000,     // between two tries at reopening a lost device
        RESUME_MS = 5000,     // the longest the silent clock waits for a reopened device's mixer to start
        SCRATCH_BYTES = 0x10000,
    };

    static double Seconds()
    {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
    }

    static void *WatchMain(void *device)
    {
        ((Device *)device)->Watch();
        return NULL;
    }

    // the device's clock (ALC_SOFT_device_clock), which goes on only while its mixer runs; -1 without it
    ALCint64SOFT MixerClock()
    {
        ALCint64SOFT clock = -1;
        if (GetInteger64)
            GetInteger64(device, ALC_DEVICE_CLOCK_SOFT, 1, &clock);
        return clock;
    }

    void ForEachBuffer(void (*function)(Buffer *, double, unsigned char *), double seconds, unsigned char *scratch)
    {
        pthread_mutex_lock(&buffersLock);
        for (Buffer *buffer = firstBuffer; buffer; buffer = buffer->Next()) {
            if (buffer->AlDevice() == device)
                function(buffer, seconds, scratch);
        }
        pthread_mutex_unlock(&buffersLock);
    }
    static void PlaySilently(Buffer *buffer, double seconds, unsigned char *scratch)
    {
        buffer->PlaySilently(seconds, scratch, SCRATCH_BYTES);
    }
    static void PlayAgain(Buffer *buffer, double, unsigned char *) { buffer->PlayAgain(); }

    // DirectSound has no lost device on the software path PC takes: its buffers play on (CAEAudioChannel::Lost
    // waits out a lost hardware buffer, DSERR_BUFFERLOST). OpenAL Soft's lost device stops every source and stays
    // lost, so the game's buffers are played on here without a sound and the device is reopened on the default
    // output (where a headset unplugged leaves the sound, or the same one plugged back), then they play again. The
    // silent clock runs on after the reopen until the new output's mixer starts, which can take a second or more
    void Watch()
    {
        unsigned char *scratch = (unsigned char *)malloc(SCRATCH_BYTES);
        bool lost = false, resuming = false;
        double last = Seconds(), lastTry = 0.0, lostAt = 0.0, reopenedAt = 0.0;
        ALCint64SOFT clockAtReopen = -1;
        while (!__atomic_add_fetch(&quit, 0, __ATOMIC_ACQ_REL)) {
            SleepMs(WATCH_MS);
            double now = Seconds();
            double elapsed = now - last;
            last = now;
            if (!device) {
                // no output yet: the buffers play silently, and the default output is opened once there is one
                ForEachBuffer(PlaySilently, elapsed, scratch);
                if (now - lastTry < REOPEN_MS / 1000.0)
                    continue;
                lastTry = now;
                if (!OpenOutput(false))
                    continue;
                // its context is current: a buffer made from here gets its source at once (Buffer::Create), and
                // those made before get theirs here
                int attached = 0, failed = 0;
                pthread_mutex_lock(&buffersLock);
                for (Buffer *buffer = firstBuffer; buffer; buffer = buffer->Next())
                    buffer->AttachLate() ? attached++ : failed++;
                pthread_mutex_unlock(&buffersLock);
                resuming = true;
                reopenedAt = Seconds();
                clockAtReopen = MixerClock();
                fprintf(stderr, "gta_sa: an audio device is there: %s (%d buffers%s)\n",
                        alcGetString(device, ALC_ALL_DEVICES_SPECIFIER), attached, failed ? ", some failed" : "");
                continue;
            }
            LONG defaultChanges = __atomic_add_fetch(&defaultChanged, 0, __ATOMIC_ACQ_REL);
            if (DeviceLost(device)) {
                if (!lost) {
                    fprintf(stderr, "gta_sa: the audio device is gone: the sound goes on silently until there is "
                                    "one\n");
                    lostAt = lastTry = now;
                }
                lost = true;
                resuming = false;
            } else if (lost) {
                lost = false;  // reconnected by OpenAL itself
            } else if (defaultChanges && ReopenDevice) {
                // the default output changed: the device goes to it, its sources playing on
                __atomic_sub_fetch(&defaultChanged, defaultChanges, __ATOMIC_ACQ_REL);
                if (ReopenDevice(device, NULL, attributes) != ALC_FALSE && !DeviceLost(device)) {
                    resuming = true;
                    reopenedAt = Seconds();
                    clockAtReopen = MixerClock();
                    fprintf(stderr, "gta_sa: the default audio device changed: now on %s\n",
                            alcGetString(device, ALC_ALL_DEVICES_SPECIFIER));
                    ForEachBuffer(PlayAgain, 0.0, scratch);
                }
            }
            if (resuming && (MixerClock() != clockAtReopen || now - reopenedAt > RESUME_MS / 1000.0))
                resuming = false;
            if (!lost && !resuming)
                continue;
            ForEachBuffer(PlaySilently, elapsed, scratch);
            if (!lost || now - lastTry < REOPEN_MS / 1000.0)
                continue;
            lastTry = now;
            // the default output, with the context's attributes (48000 Hz, its speakers, no HRTF, EFX's send)
            bool back = ReopenDevice ? ReopenDevice(device, NULL, attributes) != ALC_FALSE
                                     : ResetDevice && ResetDevice(device, attributes) != ALC_FALSE;
            if (!back || DeviceLost(device))
                continue;
            lost = false;
            resuming = true;
            reopenedAt = Seconds();
            clockAtReopen = MixerClock();
            fprintf(stderr, "gta_sa: the audio device is back after %.1f s: %s\n", reopenedAt - lostAt,
                    alcGetString(device, ALC_ALL_DEVICES_SPECIFIER));
            ForEachBuffer(PlayAgain, 0.0, scratch);
        }
        free(scratch);
    }

public:
    Device()
        : refs(1), device(NULL), context(NULL), eax(false), withEax(false), watching(false), quit(0), ReopenDevice(NULL),
          ResetDevice(NULL), GetInteger64(NULL), EventControl(NULL),
          EventCallback(NULL), defaultChanged(0)
    {
    }
    ~Device()
    {
        WatchDefault(false);
        if (watching) {
            __atomic_add_fetch(&quit, 1, __ATOMIC_ACQ_REL);
            JoinWatchThread(watcher);
        }
        if (eax)
            efx.Close();
        alcMakeContextCurrent(NULL);
        if (context)
            alcDestroyContext(context);
        if (device)
            alcCloseDevice(device);
    }

    bool Open(bool withEax)
    {
        traceAudio = getenv("GTASA_PORT_TRACE") != NULL;
        clock_gettime(CLOCK_MONOTONIC, &deviceOpened);
        this->withEax = withEax;
        if (!OpenOutput(true)) {
            // the movies' device fails, and they play without sound; the game's opens without an output, as
            // the watcher opens one once there is one (Watch)
            if (!withEax || device)
                return false;
            fprintf(stderr, "gta_sa: no audio device: the game starts silently and plays on the first output\n");
            efx.OpenLater();
            eax = efx.on;
        }
        // the game's device follows the default output where the backend doesn't (FollowDefault)
        if (withEax && FollowDefault() && alcIsExtensionPresent(NULL, "ALC_SOFT_system_events")) {
            EventControl = (EventControlFunction)alcGetProcAddress(NULL, "alcEventControlSOFT");
            EventCallback = (EventCallbackFunction)alcGetProcAddress(NULL, "alcEventCallbackSOFT");
            WatchDefault(true);
        }
        StartWatchThread(&watcher, WatchMain, this);
        watching = true;
        return true;
    }

    // the default output and the device's context, current; `first`: the game's start, which reports a failure
    bool OpenOutput(bool first)
    {
        ALCdevice *opened = alcOpenDevice(NULL);
        if (!opened) {
            if (first)
                fprintf(stderr, "gta_sa: no OpenAL device: no sound\n");
#if defined(PLATFORM_VITA)
            VitaLog("audio: alcOpenDevice(NULL) FAILED (first=%d): no sound%s", first ? 1 : 0,
                    first ? ", watcher will retry" : "");
#endif
            return false;
        }
        // PC's primary buffer: 48000 Hz (InitialisePrimaryBuffer(2, 48000, 16)) and no HRTF (the 3D buffers are panned
        // here, PanGains or SurroundGains, and reach OpenAL Soft in the device's channels on direct channels), on
        // the device's speakers: plain stereo, or the surround layout it has (speakerLayout)
        int n = 0;
        attributes[n++] = ALC_FREQUENCY;
#if defined(PLATFORM_VITA)
        attributes[n++] = 44100;  // the rate this library is proven at on the Vita (the loader port), not PC's 48000
#else
        attributes[n++] = 48000;
#endif
        attributes[n++] = ALC_HRTF_SOFT;
        attributes[n++] = ALC_FALSE;
        int mode = -1;
#if !defined(PLATFORM_VITA)  // 1.19.1 has no ALC_SOFT_output_mode: the Vita stays on plain stereo speakers
        if (alcIsExtensionPresent(opened, "ALC_SOFT_output_mode")) {
            attributes[n++] = ALC_OUTPUT_MODE_SOFT;
            mode = n++;
        }
#endif
        // EAX's sources send to one slot, FXSlot0
        if (withEax && alcIsExtensionPresent(opened, "ALC_EXT_EFX")) {
            attributes[n++] = ALC_MAX_AUXILIARY_SENDS;
            attributes[n++] = 1;
        }
        attributes[n] = 0;
        speakerLayout = &speakerLayouts[0];
        if (mode >= 0) {
            // the layout OpenAL Soft picks for the device (its channel map, or OpenAL's own `channels` setting), kept
            // if it's a surround one; GTASA_PORT_SURROUND=0 keeps stereo, as before #4427's surA. The reopens (Watch)
            // ask for the same layout with these attributes
            const char *surround = getenv("GTASA_PORT_SURROUND");
            if (!(surround && surround[0] == '0')) {
                attributes[mode] = ALC_ANY_SOFT;
                ALCcontext *probe = alcCreateContext(opened, attributes);
                if (probe && alcMakeContextCurrent(probe) && alIsExtensionPresent("AL_EXT_MCFORMATS")) {
                    ALCint output = 0;
                    alcGetIntegerv(opened, ALC_OUTPUT_MODE_SOFT, 1, &output);
                    for (size_t i = 1; i < sizeof(speakerLayouts) / sizeof(speakerLayouts[0]); i++)
                        if (speakerLayouts[i].mode == output)
                            speakerLayout = &speakerLayouts[i];
                }
                alcMakeContextCurrent(NULL);
                if (probe)
                    alcDestroyContext(probe);
            }
            attributes[mode] = speakerLayout->mode;
        }
        // a device opened at the start is kept even when it fails below (the game then has no sound, as before);
        // a late one is closed again
        if (first)
            device = opened;
        ALCcontext *made = alcCreateContext(opened, attributes);
        if (!made || !alcMakeContextCurrent(made)) {
            fprintf(stderr, "gta_sa: no OpenAL context: no sound\n");
#if defined(PLATFORM_VITA)
            VitaLog("audio: alcCreateContext/make-current FAILED (context=%p): no sound", (void *)made);
#endif
            return CloseLate(opened, made, first);
        }
        if (first)
            context = made;
        directChannelsRemix = alIsExtensionPresent("AL_SOFT_direct_channels_remix") != AL_FALSE;
#if !defined(PLATFORM_VITA)  // on the Vita the queued buffers replace the callback buffer; its absence is expected
        if (!alIsExtensionPresent("AL_SOFT_callback_buffer") ||
            !(pAlBufferCallbackSOFT = (LPALBUFFERCALLBACKSOFT)alGetProcAddress("alBufferCallbackSOFT"))) {
            fprintf(stderr, "gta_sa: OpenAL has no AL_SOFT_callback_buffer (OpenAL Soft 1.21 or later): no sound\n");
            return CloseLate(opened, made, first);
        }
#endif
        // the mono buffers' stereo floats (Buffer::Spread); the Vita
        // spreads to stereo 16-bit instead (Buffer::Spread16)
#if !defined(PLATFORM_VITA)
        if (!alIsExtensionPresent("AL_EXT_FLOAT32")) {
            fprintf(stderr, "gta_sa: OpenAL has no AL_EXT_FLOAT32: no sound\n");
#if defined(PLATFORM_VITA)
            VitaLog("audio: no AL_EXT_FLOAT32 (mono buffers spread to stereo floats): no sound");
#endif
            return CloseLate(opened, made, first);
        }
#endif
        alListenerf(AL_GAIN, 1.0f);
        pthread_mutex_lock(&listenerLock);
        alDopplerFactor(dopplerFactor);
        pthread_mutex_unlock(&listenerLock);
        if (withEax)
            eax = efx.Open(opened);
        // a lost device (ALC_EXT_disconnect, which OpenAL Soft always has) is watched for and reopened
        if (alcIsExtensionPresent(opened, "ALC_SOFT_reopen_device"))
            ReopenDevice = (ReopenDeviceFunction)alcGetProcAddress(opened, "alcReopenDeviceSOFT");
        if (alcIsExtensionPresent(opened, "ALC_SOFT_HRTF"))
            ResetDevice = (ResetDeviceFunction)alcGetProcAddress(opened, "alcResetDeviceSOFT");
        if (alcIsExtensionPresent(opened, "ALC_SOFT_device_clock"))
            GetInteger64 = (LPALCGETINTEGER64VSOFT)alcGetProcAddress(opened, "alcGetInteger64vSOFT");
        device = opened;
        context = made;
#if defined(PLATFORM_VITA)
        {
            ALCint frequency = 0;
            alcGetIntegerv(device, ALC_FREQUENCY, 1, &frequency);
            const ALCchar *specifier = alcGetString(device, ALC_DEVICE_SPECIFIER);
            const ALCchar *all = alcGetString(device, ALC_ALL_DEVICES_SPECIFIER);
            VitaLog("audio: OpenAL opened device=%s all=%s version=%s renderer=%s vendor=%s",
                    specifier ? specifier : "(null)", all ? all : "(null)",
                    alGetString(AL_VERSION) ? (const char *)alGetString(AL_VERSION) : "(null)",
                    alGetString(AL_RENDERER) ? (const char *)alGetString(AL_RENDERER) : "(null)",
                    alGetString(AL_VENDOR) ? (const char *)alGetString(AL_VENDOR) : "(null)");
            VitaLog("audio: rate requested=44100 actual=%d Hz, stereo, queued buffers (no callback buffer), "
                    "EAX/EFX=%s, float32=%d direct_channels=%d direct_channels_remix=%d callback_buffer=%d",
                    frequency, eax ? "on" : "off", alIsExtensionPresent("AL_EXT_FLOAT32") != AL_FALSE,
                    alIsExtensionPresent("AL_SOFT_direct_channels") != AL_FALSE, directChannelsRemix ? 1 : 0,
                    alIsExtensionPresent("AL_SOFT_callback_buffer") != AL_FALSE);
            // the extension lists, in pieces VitaLog's line holds
            const char *lists[2] = {(const char *)alGetString(AL_EXTENSIONS),
                                    (const char *)alcGetString(device, ALC_EXTENSIONS)};
            const char *names[2] = {"AL", "ALC"};
            for (int i = 0; i < 2; i++) {
                const char *list = lists[i] ? lists[i] : "(null)";
                int length = (int)strlen(list);
                for (int at = 0; at < length; at += 700)
                    VitaLog("audio: %s extensions[%d]: %.700s", names[i], at, list + at);
            }
        }
        StartVitaFeeder();
#endif
        if (traceAudio) {
            ALCint frequency = 0;
            alcGetIntegerv(device, ALC_FREQUENCY, 1, &frequency);
            fprintf(stderr, "gta_sa: OpenAL %s on %s, %d Hz, %s speakers, %s\n", alGetString(AL_VERSION),
                    alcGetString(device, ALC_ALL_DEVICES_SPECIFIER), frequency, speakerLayout->name,
                    eax ? "EAX on EFX" : "no EAX");
        }
        return true;
    }

    static bool CloseLate(ALCdevice *opened, ALCcontext *made, bool first)
    {
        if (!first) {
            alcMakeContextCurrent(NULL);
            if (made)
                alcDestroyContext(made);
            alcCloseDevice(opened);
        }
        return false;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **object)
    {
        *object = NULL;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() { return __atomic_add_fetch(&refs, 1, __ATOMIC_ACQ_REL); }
    ULONG STDMETHODCALLTYPE Release()
    {
        ULONG left = __atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL);
        if (left == 0)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE CreateSoundBuffer(LPCDSBUFFERDESC desc, IDirectSoundBuffer **out, LPUNKNOWN)
    {
        *out = NULL;
        Buffer *buffer = new Buffer;
        HRESULT result = buffer->Create(desc);
        if (FAILED(result)) {
            if (traceAudio)
                fprintf(stderr, "gta_sa: CreateSoundBuffer failed (0x%lx)\n", (unsigned long)result);
            buffer->Release();
            return result;
        }
        *out = buffer;
        return DS_OK;
    }
    // no free hardware 3D buffers: PC's software mixing (48 channels)
    HRESULT STDMETHODCALLTYPE GetCaps(LPDSCAPS caps)
    {
        DWORD size = caps->dwSize;
        memset(caps, 0, sizeof(*caps));
        caps->dwSize = size;
        caps->dwMinSecondarySampleRate = 100;
        caps->dwMaxSecondarySampleRate = 200000;
        caps->dwPrimaryBuffers = 1;
        return DS_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND, DWORD) { return DS_OK; }
    HRESULT STDMETHODCALLTYPE GetSpeakerConfig(LPDWORD config)
    {
        *config = speakerLayout->speakerConfig;
        return DS_OK;
    }
#if defined(_WIN32)
    // the SDK's interface's others, which PC doesn't call
    HRESULT STDMETHODCALLTYPE DuplicateSoundBuffer(LPDIRECTSOUNDBUFFER, LPDIRECTSOUNDBUFFER *) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE Compact() { return DS_OK; }
    HRESULT STDMETHODCALLTYPE SetSpeakerConfig(DWORD) { return DSERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE Initialize(LPCGUID) { return DSERR_ALREADYINITIALIZED; }
    HRESULT STDMETHODCALLTYPE VerifyCertification(LPDWORD) { return DSERR_UNSUPPORTED; }
#endif
};

// a missing OpenAL device fails it, as a missing sound card fails DirectSound's
HRESULT CreateDevice(LPDIRECTSOUND8 *out, bool withEax)
{
    Device *device = new Device;
    if (!device->Open(withEax)) {
        device->Release();
        *out = NULL;
        return DSERR_GENERIC;
    }
    *out = device;
    return DS_OK;
}
}  // namespace

// EAX.DLL's: the device CAEAudioHardware::Initialise makes, with EAX on EFX
extern "C" HRESULT WINAPI EAXDirectSoundCreate8(GUID *, LPDIRECTSOUND8 *out, IUnknown *)
{
    return CreateDevice(out, true);
}

// DirectSound's: the same device, which the movies' sound renderer opens (port/linux/movie/dshow_ffmpeg.cpp), as
// DirectShow's plays through DirectSound. It is closed before CAEAudioHardware::Initialise opens the game's
extern "C" HRESULT WINAPI DirectSoundCreate8(const GUID *, LPDIRECTSOUND8 *out, LPUNKNOWN)
{
    return CreateDevice(out, false);
}
