// The Vita's intro movies (section 54): the DirectShow subset osw.cpp's
// player calls (include/prerelease/dshow.h), implemented on pl_mpeg
// (pl_mpeg.h, MIT, Dominic Szablewski): an MPEG-1 video + MP2 audio
// decoder and MPEG-PS demuxer in one header, small enough for the Vita
// and exactly the format of movies/Logo.mpg and movies/GTAtitles.mpg
// (640x480, 29.97 fps; the titles carry the music as MP2). It replaces
// stubs/movie_null.cpp in the Vita build only; the Linux build keeps
// its FFmpeg graph.
//
// The graph is one object with the interfaces the game asks for, as in
// movie/dshow_ffmpeg.cpp. What DirectShow does on its own threads is
// done in PortDirectShowPump, which the message loop calls every turn:
// decode what is due by the wall clock, draw the newest frame letterboxed
// on the game's camera (a 32-bit raster with Im2D, BGRA in memory as a
// locked 8888 raster is), feed the music to a looping DirectSound buffer
// (the port's OpenAL device), and queue EC_COMPLETE at the end so the
// state machine advances Logo -> GTAtitles -> GS_INIT_ONCE. Section 57:
// a Logo.mpg graph is a small playlist, Logo.mpg then the optional
// movies/LogoNorth.mpg (the blue Rockstar North logo, split out of the
// full-HD pack the user supplied; the original Logo.mpg held both logos
// in one file), so the sequence is orange logo -> blue logo -> titles
// without a new game state. Skipping is the state machine's own test
// (any pad button release), unchanged: it skips the logos together, as
// it did when they were one file.
//
// Failure is never a hang: a missing or unreadable movie makes
// RenderFile fail, mediaControl stays NULL and the movie states advance
// on the next pass, exactly as with movie_null. SkipIntro=1 in sa.ini
// still skips both movies entirely (the state machine never asks).
#include "../linux/platform/platform.h"
#include "vita_posix.h"

#include <windows.h>
#include <prerelease/dsound.h>
#include <prerelease/dshow.h>

#include <rwcore.h>

#include <deque>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <time.h>
#include <unistd.h>
#include <vector>

extern "C" {
#define PL_MPEG_IMPLEMENTATION
#include "pl_mpeg.h"
}

float HudWideScreenScale();

extern "C" {
extern const CLSID CLSID_FilterGraph = {0xe436ebb3, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
extern const IID IID_IGraphBuilder = {0x56a868a9, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
extern const IID IID_IMediaSeeking = {0x36b73880, 0xc2c8, 0x11cf, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}};
extern const IID IID_IMediaControl = {0x56a868b1, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
extern const IID IID_IMediaEventEx = {0x56a868c0, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
extern const IID IID_IVideoWindow = {0x56a868b4, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
}

#define E_ABORT_ ((HRESULT)0x80004004L)

namespace {

double MonotonicSeconds()
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

class Graph;
Graph *running;

class Graph : public IGraphBuilder, public IMediaControl, public IMediaEventEx, public IVideoWindow, public IMediaSeeking
{
    LONG refs;
    OAFilterState state;
    OAHWND notifyWindow;
    long notifyMessage;
    bool notifyPending;
    std::deque<long> events;
    bool completed;

    plm_t *plm;
    std::deque<std::string> playlist;
    size_t playlistAt;
    std::string name;
    int width, height, sampleRate, outputRate;
    double duration, movieTime;
    // the newest decoded frame, copied out of the decoder (its planes are
    // reused by the next decode): BGRA, width*height*4
    std::vector<unsigned char> frame;
    bool frameToDraw;
    bool frameInRaster;  // section 60: converted straight into the raster, no copy in DrawFrame
    long framesDecoded, audioFrames;
    int audioPeak;

    // decoded music waiting for the DirectSound buffer: 16-bit stereo
    std::vector<unsigned char> pcm;
    size_t pcmRead;
    // the movie-to-device resampler's state (section 56): decoded float
    // frames not yet consumed, the absolute frame resampleIn starts at,
    // the total frames received and the next output frame's position in
    // input-frame coordinates. Keeping the phase and history across MP2
    // frames makes the conversion continuous instead of restarting it at
    // every decoded frame or queued OpenAL chunk.
    std::vector<float> resampleIn;
    long long resampleBaseFrame, resampleInFrames;
    double resamplePos;
    bool resampleFlushed;
    // windowed-sinc coefficient table (section 59): 256 fractional
    // phases x 32 taps, built once per rate pair
    float resampleCoeffs[256][32];
    int resampleCoeffInRate, resampleCoeffOutRate;
    LPDIRECTSOUND8 sound;
    LPDIRECTSOUNDBUFFER buffer;
    DWORD bufferSize;
    unsigned long long written, played, soundEnd, audioOutputBytes;
    DWORD lastCursor;
    long syncPauses;
    double maxAudioLag, holdSince;
    bool syncDisabled;

    OAHWND owner;
    RwRaster *raster;

    double wallStart, wallPausedAt, wallPaused, lastPump;

public:
    Graph()
        : refs(1), state(State_Stopped), notifyWindow(0), notifyMessage(0), notifyPending(false), completed(false),
          plm(NULL), playlistAt(0), width(0), height(0), sampleRate(0), outputRate(0), duration(0.0), movieTime(0.0),
          frameToDraw(false), frameInRaster(false), framesDecoded(0), audioFrames(0), audioPeak(0), pcmRead(0), resampleBaseFrame(0),
          resampleInFrames(0), resamplePos(0.0), resampleFlushed(false), resampleCoeffInRate(0),
          resampleCoeffOutRate(0), sound(NULL), buffer(NULL), bufferSize(0),
          written(0), played(0), soundEnd(0), audioOutputBytes(0), lastCursor(0), syncPauses(0), maxAudioLag(0.0),
          holdSince(0.0), syncDisabled(false),
          owner(0), raster(NULL), wallStart(0.0), wallPausedAt(0.0), wallPaused(0.0), lastPump(0.0)
    {
        running = this;
    }

    ~Graph()
    {
        if (running == this)
            running = NULL;
        if (buffer) {
            buffer->Stop();
            buffer->Release();
        }
        if (sound)
            sound->Release();
        if (raster)
            RwRasterDestroy(raster);
        if (plm)
            plm_destroy(plm);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object)
    {
        if (iid == IID_IUnknown || iid == IID_IGraphBuilder)
            *object = static_cast<IGraphBuilder *>(this);
        else if (iid == IID_IMediaControl)
            *object = static_cast<IMediaControl *>(this);
        else if (iid == IID_IMediaEventEx)
            *object = static_cast<IMediaEventEx *>(this);
        else if (iid == IID_IVideoWindow)
            *object = static_cast<IVideoWindow *>(this);
        else if (iid == IID_IMediaSeeking)
            *object = static_cast<IMediaSeeking *>(this);
        else {
            *object = NULL;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() { return ++refs; }
    ULONG STDMETHODCALLTYPE Release()
    {
        ULONG left = --refs;
        if (!left)
            delete this;
        return left;
    }

    static void VideoCallback(plm_t *, plm_frame_t *decoded, void *user)
    {
        Graph *self = (Graph *)user;
        self->width = (int)decoded->width;
        self->height = (int)decoded->height;
        // BGRA in memory: what a locked 8888 raster holds (dshow_ffmpeg.cpp).
        // plm_frame_to_bgra writes only B, G and R, never the alpha byte, so
        // the frame starts opaque (0xFF) and stays that way across frames:
        // a zeroed frame uploaded alpha 0 and the quad blended/tested away
        // to black on the Vita (section 54: uploads and draws at 30 fps,
        // black screen), where FFmpeg's BGRA is opaque.
        self->framesDecoded++;
        // Section 60: present every second decoded frame (~15 fps).
        // Buffer (section 58) and resampler filter (section 59) did not
        // change the buzz/stutter, and the log shows a full queue with
        // no underrun, so the remaining suspect is per-frame main-thread
        // work starving the emulator mixer: MPEG decode plus a 640x480
        // BGRA conversion, a 1.2 MB copy and a 1.2 MB texture upload
        // every frame. Skipping conversion/presentation of alternate
        // frames halves that; decode itself must continue (P-frames
        // depend on it) and the audio path is untouched. The logos are
        // near-static and the titles pan slowly, so 15 fps presentation
        // is barely visible against clean audio.
        if ((self->framesDecoded & 1) == 0)
            return;
        // Convert straight into the locked raster when it exists
        // (created in StartSegment, alpha pre-filled opaque): one less
        // 1.2 MB copy per presented frame than via self->frame.
        if (self->raster && RwRasterGetWidth(self->raster) == self->width &&
            RwRasterGetHeight(self->raster) == self->height) {
            RwUInt8 *pixels = RwRasterLock(self->raster, 0, rwRASTERLOCKWRITE | rwRASTERLOCKNOFETCH);
            if (pixels) {
                plm_frame_to_bgra(decoded, pixels, RwRasterGetStride(self->raster));
                RwRasterUnlock(self->raster);
                self->frameInRaster = true;
                self->frameToDraw = true;
                return;
            }
        }
        size_t bytes = (size_t)self->width * self->height * 4;
        if (self->frame.size() != bytes)
            self->frame.assign(bytes, 0xFF);
        plm_frame_to_bgra(decoded, &self->frame[0], self->width * 4);
        self->frameInRaster = false;
        self->frameToDraw = true;
    }

    void AppendOutputFrame(float left, float right)
    {
        audioOutputBytes += 4;
        size_t at = pcm.size();
        pcm.resize(at + 4);
        short *out = (short *)&pcm[at];
        float values[2] = {left, right};
        for (int i = 0; i < 2; i++) {
            float v = values[i];
            if (v > 1.0f)
                v = 1.0f;
            else if (v < -1.0f)
                v = -1.0f;
            out[i] = (short)(v * 32767.0f);
            int level = out[i] < 0 ? -out[i] : out[i];
            if (level > audioPeak)
                audioPeak = level;
        }
    }

    float ResampleInput(long long frame, int channel) const
    {
        if (frame < 0)
            frame = 0;
        if (frame >= resampleInFrames)
            frame = resampleInFrames - 1;
        return resampleIn[(size_t)(frame - resampleBaseFrame) * 2 + channel];
    }

    // Section 56: GTAtitles.mpg as converted carries 48 kHz MP2, while the
    // Vita OpenAL device is opened at its proven 44.1 kHz. The §55 log
    // showed no underrun and a full queue (7-8 chunks, 96 fills per 2 s),
    // and the decoded PCM is continuous on the host, so the chopped/buzzing
    // music was the 48 -> 44.1 kHz conversion being left to OpenAL/Vita3K
    // over 1000-frame queued chunks. Convert here instead, once and
    // continuously (phase/history kept across MP2 frames), and hand the
    // DirectSound ring device-rate PCM.
    //
    // Section 59: §56's converter was Catmull-Rom cubic interpolation,
    // which has no low-pass filter: downsampling 48 -> 44.1 kHz folds
    // everything above the 22.05 kHz output Nyquist back into the audible
    // band as aliasing buzz. The §58 log rules the other suspects out --
    // the 1.5 s cushion worked (max lag 1.51/1.57 s, sync pauses 0,
    // under=0, queue 7-8 chunks the whole intro) yet the noise was
    // unchanged, and the per-frame 640x480 upload already reuses texture
    // storage through glad_vita's same-shape glTexSubImage2D path and
    // took 0-2 ms in that log. So this build changes only the converter:
    // a Blackman-windowed sinc (256 fractional phases x 32 taps, cutoff
    // at 0.92 x output Nyquist, each phase normalised to unity DC gain),
    // precomputed once so the per-sample cost stays a 32-tap dot product
    // per channel. Lead, ring, sync threshold and queue are §58's,
    // untouched. Host check of this exact table: a 23 kHz tone (which
    // aliases to 21.1 kHz) comes out -33.7 dB, against -3.1 dB for the
    // cubic; 1/10 kHz pass at 0.0 dB and the output length/chunk
    // continuity are unchanged.
    void BuildResampleCoeffs()
    {
        const double pi = 3.14159265358979323846;
        double ratio = (double)outputRate / (double)sampleRate;
        double cutoff = 0.5 * (ratio < 1.0 ? ratio : 1.0) * 0.92;  // cycles per input sample
        for (int phase = 0; phase < 256; phase++) {
            double frac = phase / 256.0;
            double sum = 0.0;
            for (int tap = 0; tap < 32; tap++) {
                double d = frac - (tap - 15);  // distance from this input sample
                double sinc = fabs(d) < 1e-12 ? 1.0 : sin(2.0 * pi * cutoff * d) / (2.0 * pi * cutoff * d);
                double x = d / 16.0;
                double window = fabs(x) < 1.0 ? 0.42 + 0.5 * cos(pi * x) + 0.08 * cos(2.0 * pi * x) : 0.0;
                double coeff = 2.0 * cutoff * sinc * window;
                resampleCoeffs[phase][tap] = (float)coeff;
                sum += coeff;
            }
            for (int tap = 0; tap < 32; tap++)
                resampleCoeffs[phase][tap] = (float)(resampleCoeffs[phase][tap] / sum);
        }
        resampleCoeffInRate = sampleRate;
        resampleCoeffOutRate = outputRate;
    }

    void GenerateResampled(bool flush)
    {
        if (sampleRate <= 0 || outputRate <= 0 || sampleRate == outputRate || resampleInFrames <= 0)
            return;
        if (resampleCoeffInRate != sampleRate || resampleCoeffOutRate != outputRate)
            BuildResampleCoeffs();
        double step = (double)sampleRate / (double)outputRate;
        size_t approx = (size_t)((resampleInFrames - resamplePos) / step) + 2;
        if (pcm.capacity() < pcm.size() + approx * 4)
            pcm.reserve(pcm.size() + approx * 4);
        for (;;) {
            long long at = (long long)floor(resamplePos);
            // the kernel reaches 16 input frames ahead; wait for them
            // (the 1.5 s lead absorbs this) instead of clamping mid-stream
            if (flush ? resamplePos >= (double)resampleInFrames : at + 16 >= resampleInFrames)
                break;
            int phase = (int)((resamplePos - (double)at) * 256.0 + 0.5);
            if (phase == 256) {
                phase = 0;
                at++;
            }
            const float *coeffs = resampleCoeffs[phase];
            float values[2] = {0.0f, 0.0f};
            for (int tap = 0; tap < 32; tap++) {
                long long frame = at + tap - 15;
                values[0] += coeffs[tap] * ResampleInput(frame, 0);
                values[1] += coeffs[tap] * ResampleInput(frame, 1);
            }
            AppendOutputFrame(values[0], values[1]);
            resamplePos += step;
        }
        long long keepFrom = (long long)floor(resamplePos) - 15;
        // Section 60: compact lazily. Erasing from the vector head on
        // every MP2 frame memmoved the whole 1.5 s lead (~0.5 MB)
        // ~41 times a second on the main thread; only compact once
        // 64k consumed frames have piled up.
        if (keepFrom - resampleBaseFrame > 65536 && keepFrom < resampleInFrames) {
            size_t drop = (size_t)(keepFrom - resampleBaseFrame) * 2;
            resampleIn.erase(resampleIn.begin(), resampleIn.begin() + drop);
            resampleBaseFrame = keepFrom;
        }
    }

    static void AudioCallback(plm_t *, plm_samples_t *samples, void *user)
    {
        Graph *self = (Graph *)user;
        self->audioFrames++;
        if (self->sampleRate == self->outputRate) {
            for (unsigned int i = 0; i < samples->count; i++)
                self->AppendOutputFrame(samples->interleaved[i * 2], samples->interleaved[i * 2 + 1]);
            return;
        }
        size_t at = self->resampleIn.size();
        self->resampleIn.resize(at + samples->count * 2);
        memcpy(&self->resampleIn[at], samples->interleaved, samples->count * 2 * sizeof(float));
        self->resampleInFrames += samples->count;
        self->GenerateResampled(false);
    }

    // One playlist segment: reset every per-movie counter/queue, then open
    // the file. The sound buffer and raster are the graph's, reused across
    // segments (the raster is dropped: a segment may differ in size).
    bool OpenMovie(const std::string &movieName, bool optional)
    {
        if (plm) {
            plm_destroy(plm);
            plm = NULL;
        }
        if (raster) {
            RwRasterDestroy(raster);
            raster = NULL;
        }
        name = movieName;
        width = height = sampleRate = outputRate = 0;
        duration = movieTime = 0.0;
        frame.clear();
        frameToDraw = false;
        frameInRaster = false;
        framesDecoded = audioFrames = 0;
        audioPeak = 0;
        pcm.clear();
        pcmRead = 0;
        resampleIn.clear();
        resampleBaseFrame = resampleInFrames = 0;
        resamplePos = 0.0;
        resampleFlushed = false;
        written = played = soundEnd = audioOutputBytes = 0;
        lastCursor = 0;
        syncPauses = 0;
        maxAudioLag = holdSince = 0.0;
        syncDisabled = false;
        wallStart = wallPausedAt = wallPaused = lastPump = 0.0;

        std::string path = ResolvePath(name.c_str());
        plm = plm_create_with_filename(path.c_str());
        if (!plm) {
            VitaLog("intro: movie %s not opened (%s); skipping it%s, boot continues", name.c_str(), path.c_str(),
                    optional ? " (optional logo)" : "");
            return false;
        }
        plm_set_loop(plm, 0);
        // Decode the music well ahead of the picture, so the ring buffer
        // is always written ahead of the Vita feeder's read cursor (it
        // queues ~167 ms before the speakers); without a lead the decoded
        // samples land in samples already queued as silence and the movie
        // plays mute (section 54: every OpenAL fill peak=0). Section 58:
        // the lead was 0.5 s, leaving only ~0.33 s between the writer and
        // the feeder's cursor; the §57 log showed no underrun and a full
        // queue (max lag exactly the 0.50 s lead), yet the sound stuttered
        // with noise -- when the main thread stalls (a 640x480 texture
        // upload and log writes every frame) past that margin, the feeder
        // wraps into stale ring data and repeats it, which no underrun
        // counter sees because the ring loops. A 1.5 s lead keeps ~1.33 s
        // of cushion; the ring below is 4 s so it holds lead + queue.
        plm_set_audio_lead_time(plm, 1.5);
        plm_set_video_decode_callback(plm, VideoCallback, this);
        plm_set_audio_decode_callback(plm, AudioCallback, this);
        width = plm_get_width(plm);
        height = plm_get_height(plm);
        sampleRate = plm_get_samplerate(plm);
        // the Vita OpenAL device's proven rate (dsound_openal.cpp opens it
        // at 44100 Hz); movie music is converted to it in AudioCallback
        outputRate = sampleRate > 0 ? 44100 : 0;
        duration = plm_get_duration(plm);
        if (width <= 0 || height <= 0) {
            VitaLog("intro: movie %s has no video stream; skipping it", name.c_str());
            plm_destroy(plm);
            plm = NULL;
            return false;
        }
        VitaLog("intro: movie %s %dx%d %.2f fps, sound %d Hz -> %d Hz%s, %.1f s (pl_mpeg, present every 2nd frame)", name.c_str(), width,
                height, plm_get_framerate(plm), sampleRate, outputRate,
                sampleRate > 0 && sampleRate != outputRate ? " windowed-sinc" : "", duration);
        return true;
    }

    // Start the current segment's sound from a clean ring: stop and rewind
    // flush whatever the previous segment left queued, prime the decoder
    // before the first fill (section 54: the buffer must start with the
    // music itself, not silence), then play.
    void StartSegment(double now)
    {
        if (!sound && sampleRate > 0)
            OpenSoundRenderer();
        if (buffer) {
            buffer->Stop();
            buffer->SetCurrentPosition(0);
            written = played = soundEnd = 0;
            lastCursor = 0;
            if (sampleRate > 0) {
                plm_decode(plm, 0.0);
                FillSoundBuffer();
                buffer->Play(0, 0, DSBPLAY_LOOPING);
            }
        }
        // Section 60: create the raster up front (alpha opaque) so the
        // video callback can convert straight into it.
        if (!raster && width > 0 && height > 0) {
            raster = RwRasterCreate(width, height, 32, rwRASTERTYPETEXTURE | rwRASTERFORMAT8888);
            if (raster) {
                RwUInt8 *pixels = RwRasterLock(raster, 0, rwRASTERLOCKWRITE | rwRASTERLOCKNOFETCH);
                if (pixels) {
                    memset(pixels, 0xFF, (size_t)RwRasterGetStride(raster) * height);
                    RwRasterUnlock(raster);
                }
            }
        }
        wallStart = now;
        wallPausedAt = wallPaused = 0.0;
        lastPump = now;
    }

    HRESULT STDMETHODCALLTYPE RenderFile(LPCWSTR wideFile, LPCWSTR)
    {
        if (plm)
            return E_FAIL;
        std::string requested;
        for (const WCHAR *c = wideFile; *c; c++)
            requested += (char)*c;
        playlist.clear();
        playlist.push_back(requested);
        // Section 57: the user's full-HD logo pack splits the two logos
        // into Logo.mpg (orange Rockstar Games) and a second file (blue
        // Rockstar North, converted to movies/LogoNorth.mpg), where the
        // original Logo.mpg held both. Play them back to back in this
        // graph; a missing LogoNorth.mpg is skipped and the titles follow
        // as before. Any other movie is a one-item playlist.
        std::string lower = requested;
        for (size_t i = 0; i < lower.size(); i++)
            if (lower[i] >= 'A' && lower[i] <= 'Z')
                lower[i] += 'a' - 'A';
        if (lower == "movies\\logo.mpg" || lower == "movies/logo.mpg" || lower == "logo.mpg") {
            playlist.push_back("movies\\LogoNorth.mpg");
            VitaLog("intro: logo sequence Logo.mpg -> LogoNorth.mpg (if present) -> GTAtitles.mpg");
        }
        playlistAt = 0;
        return OpenMovie(playlist[0], false) ? S_OK : VFW_E_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE Run()
    {
        if (!plm)
            return E_FAIL;
        if (state == State_Running)
            return S_OK;
        double now = MonotonicSeconds();
        if (state == State_Stopped && wallStart == 0.0)
            StartSegment(now);
        else {
            if (buffer && sampleRate > 0)
                buffer->Play(0, 0, DSBPLAY_LOOPING);
            if (wallPausedAt > 0.0)
                wallPaused += now - wallPausedAt;
            wallPausedAt = 0.0;
            lastPump = now;
        }
        state = State_Running;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Pause()
    {
        if (state == State_Running) {
            if (buffer)
                buffer->Stop();
            wallPausedAt = MonotonicSeconds();
        }
        state = State_Paused;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop()
    {
        Pause();
        state = State_Stopped;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetState(LONG, OAFilterState *out)
    {
        *out = state;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetEvent(long *code, LONG_PTR *param1, LONG_PTR *param2, long)
    {
        if (events.empty())
            return E_ABORT_;
        *code = events.front();
        events.pop_front();
        *param1 = 0;
        *param2 = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FreeEventParams(long, LONG_PTR, LONG_PTR) { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetNotifyWindow(OAHWND window, long message, LONG_PTR)
    {
        notifyWindow = window;
        notifyMessage = message;
        notifyPending = window && !events.empty();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE put_WindowStyle(long) { return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Owner(OAHWND window)
    {
        owner = window;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_MessageDrain(OAHWND) { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetWindowPosition(long, long, long, long) { return S_OK; }

    UINT Pump()
    {
        if (state == State_Running && !completed && plm) {
            double now = MonotonicSeconds();
            double dt = now - lastPump;
            lastPump = now;
            if (dt < 0.0)
                dt = 0.0;
            if (dt > 0.25)
                dt = 0.25;  // a stall (card read, focus) never fast-forwards the movie
            if (buffer)
                FillSoundBuffer();  // refresh `played` before deciding sync
            // Section 57, audio/video sync: the movie clock was the wall
            // clock alone, so when the speakers fell behind (the §56 log
            // in the emulator: no underrun, queue full, yet the sound
            // stuttered and lagged the picture more and more) the decoder
            // kept running ahead, the decoded-but-unheard backlog grew
            // without bound in `pcm`, and the delay only ever increased.
            // Normal decoded-ahead is the 0.5 s lead; past 0.9 s the
            // speakers are the clock: hold the decoder (and with it the
            // picture) until they catch up, so the lag is bounded and
            // the backlog cannot grow. The pause count and worst lag go
            // in the completion log, so the next log proves whether the
            // backend really lagged or the stutter is elsewhere.
            bool holdForAudio = false;
            if (!syncDisabled && buffer && sampleRate > 0 && outputRate > 0 && !plm_has_ended(plm)) {
                double lag = (double)((long long)audioOutputBytes - (long long)played) / ((double)outputRate * 4.0);
                if (lag > maxAudioLag)
                    maxAudioLag = lag;
                holdForAudio = lag > 1.9;  // normal is the 1.5 s lead (section 58)
            }
            if (holdForAudio && holdSince > 0.0 && now - holdSince > 3.0) {
                // the speakers never caught up (lost device, stuck cursor):
                // never hang the intro on sync -- play on unsynced, as §56
                VitaLog("intro: audio sync hold timed out after 3 s (lag %.2f s); continuing unsynced", maxAudioLag);
                syncDisabled = true;
                holdForAudio = false;
            }
            if (holdForAudio) {
                if (holdSince == 0.0)
                    holdSince = now;
                syncPauses++;
            } else {
                holdSince = 0.0;
                plm_decode(plm, dt);
                movieTime += dt;
            }
            if (buffer)
                FillSoundBuffer();
            if (frameToDraw && owner) {
                DrawFrame();
                frameToDraw = false;
            }
            bool soundDone = !buffer || sampleRate <= 0 || played >= soundEnd;
            if (plm_has_ended(plm) && soundDone && movieTime >= duration - 0.05) {
                VitaLog("intro: movie %s complete (%.1f s, %ld frames, %ld audio frames, audio peak %d, "
                        "sync pauses %ld, max audio lag %.2f s)",
                        name.c_str(), movieTime, framesDecoded, audioFrames, audioPeak, syncPauses, maxAudioLag);
                // next playlist segment (the blue logo after the orange
                // one), or EC_COMPLETE so the state machine advances
                bool advanced = false;
                while (playlistAt + 1 < playlist.size()) {
                    playlistAt++;
                    if (OpenMovie(playlist[playlistAt], true)) {
                        StartSegment(MonotonicSeconds());
                        advanced = true;
                        break;
                    }
                }
                if (!advanced) {
                    completed = true;
                    if (buffer)
                        buffer->Stop();
                    events.push_back(EC_COMPLETE);
                    notifyPending = notifyWindow != 0;
                }
            } else if (!frameToDraw) {
                usleep(2000);  // nothing due: don't spin the main loop at full speed
            }
        }
        if (notifyPending) {
            notifyPending = false;
            return (UINT)notifyMessage;
        }
        return 0;
    }

private:
    void OpenSoundRenderer()
    {
        if (FAILED(DirectSoundCreate8(NULL, &sound, NULL))) {
            sound = NULL;
            VitaLog("intro: no sound device for the movie; playing it silent");
            return;
        }
        WAVEFORMATEX wave;
        memset(&wave, 0, sizeof(wave));
        wave.wFormatTag = WAVE_FORMAT_PCM;
        wave.nChannels = 2;
        wave.nSamplesPerSec = outputRate;
        wave.wBitsPerSample = 16;
        wave.nBlockAlign = 4;
        wave.nAvgBytesPerSec = outputRate * 4;
        DSBUFFERDESC desc;
        memset(&desc, 0, sizeof(desc));
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_GLOBALFOCUS;
        desc.dwBufferBytes = bufferSize = outputRate * 4 * 4;  // 4 s ring: 1.5 s lead + queue (section 58)
        desc.lpwfxFormat = &wave;
        if (FAILED(sound->CreateSoundBuffer(&desc, &buffer, NULL))) {
            buffer = NULL;
            sound->Release();
            sound = NULL;
            VitaLog("intro: movie sound buffer failed; playing it silent");
        }
    }

    // decoded music ahead of the play cursor; silence only once the movie
    // has ended, to flush the tail. While it runs, an empty decode queue
    // writes nothing: advancing `written` with silence (the FFmpeg graph
    // can, it reads packets on demand inside the fill) puts the music
    // behind the feeder's read cursor on the Vita and it is never heard.
    void FillSoundBuffer()
    {
        if (!buffer || !plm)
            return;
        if (plm_has_ended(plm) && !resampleFlushed) {
            GenerateResampled(true);
            resampleFlushed = true;
        }
        DWORD cursor;
        buffer->GetCurrentPosition(&cursor, NULL);
        played += (cursor + bufferSize - lastCursor) % bufferSize;
        lastCursor = cursor;
        if (played > written)
            written = played;

        unsigned long long room = bufferSize - 4096 - (written - played);
        while (room >= 4) {
            size_t have = pcm.size() - pcmRead;
            if (!have && !plm_has_ended(plm))
                break;
            DWORD at = (DWORD)(written % bufferSize);
            DWORD bytes = (DWORD)(room < bufferSize - at ? room : bufferSize - at);
            LPVOID audio1, audio2;
            DWORD bytes1, bytes2;
            if (FAILED(buffer->Lock(at, bytes, &audio1, &bytes1, &audio2, &bytes2, 0)))
                break;
            if (have) {
                if (bytes1 > have)
                    bytes1 = (DWORD)have;
                memcpy(audio1, &pcm[pcmRead], bytes1);
                pcmRead += bytes1;
                soundEnd = written + bytes1;
                if (pcmRead == pcm.size()) {
                    pcm.clear();
                    pcmRead = 0;
                }
            } else
                memset(audio1, 0, bytes1);
            buffer->Unlock(audio1, bytes1, NULL, 0);
            written += bytes1;
            room -= bytes1;
        }
    }

    void DrawFrame()
    {
        RwCamera *camera = PortMainCamera();
        if (!camera || (frame.empty() && !frameInRaster))
            return;
        if (!raster) {
            raster = RwRasterCreate(width, height, 32, rwRASTERTYPETEXTURE | rwRASTERFORMAT8888);
            if (!raster)
                return;
        }
        if (!frameInRaster) {
            RwUInt8 *pixels = RwRasterLock(raster, 0, rwRASTERLOCKWRITE | rwRASTERLOCKNOFETCH);
            if (pixels) {
                int stride = RwRasterGetStride(raster);
                for (int y = 0; y < height; y++)
                    memcpy(pixels + y * stride, &frame[(size_t)y * width * 4], width * 4);
                RwRasterUnlock(raster);
            }
        }

        RwRaster *target = RwCameraGetRaster(camera);
        float left = 0.0f, right = (float)RwRasterGetWidth(target), bottom = (float)RwRasterGetHeight(target);
        // letterbox: the movie keeps its 4:3 shape, black at the sides
        if (HudWideScreenScale() > 1.0f) {
            const float fitted = bottom * (float)width / (float)height;
            if (fitted < right) {
                left = (right - fitted) * 0.5f;
                right = left + fitted;
            }
        }
        RwRGBA black = {0, 0, 0, 255};
        RwCameraClear(camera, &black, rwCAMERACLEARIMAGE | rwCAMERACLEARZ);
        if (!RwCameraBeginUpdate(camera))
            return;
        RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void *)FALSE);
        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void *)FALSE);
        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, (void *)FALSE);
        RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void *)FALSE);
        RwRenderStateSet(rwRENDERSTATECULLMODE, (void *)rwCULLMODECULLNONE);
        RwRenderStateSet(rwRENDERSTATETEXTUREFILTER, (void *)rwFILTERLINEAR);
        RwRenderStateSet(rwRENDERSTATETEXTUREADDRESS, (void *)rwTEXTUREADDRESSCLAMP);
        RwRenderStateSet(rwRENDERSTATETEXTURERASTER, raster);

        float z = RwIm2DGetNearScreenZ(), recipZ = 1.0f / RwCameraGetNearClipPlane(camera);
        RwIm2DVertex quad[4];
        const float corners[4][4] = {{left, 0, 0, 0}, {left, bottom, 0, 1}, {right, bottom, 1, 1}, {right, 0, 1, 0}};
        for (int i = 0; i < 4; i++) {
            RwIm2DVertexSetScreenX(&quad[i], corners[i][0]);
            RwIm2DVertexSetScreenY(&quad[i], corners[i][1]);
            RwIm2DVertexSetScreenZ(&quad[i], z);
            RwIm2DVertexSetCameraZ(&quad[i], RwCameraGetNearClipPlane(camera));
            RwIm2DVertexSetRecipCameraZ(&quad[i], recipZ);
            RwIm2DVertexSetU(&quad[i], corners[i][2], recipZ);
            RwIm2DVertexSetV(&quad[i], corners[i][3], recipZ);
            RwIm2DVertexSetIntRGBA(&quad[i], 255, 255, 255, 255);
        }
        RwIm2DRenderPrimitive(rwPRIMTYPETRIFAN, quad, 4);
        RwRenderStateSet(rwRENDERSTATETEXTURERASTER, NULL);
        RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void *)TRUE);
        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void *)TRUE);
        RwCameraEndUpdate(camera);
        RwCameraShowRaster(camera, (void *)owner, rwRASTERFLIPWAITVSYNC);
    }
};

}  // namespace

extern "C" HRESULT WINAPI CoCreateInstance(REFCLSID clsid, IUnknown *, DWORD, REFIID iid, LPVOID *object)
{
    *object = NULL;
    if (clsid != CLSID_FilterGraph)
        return REGDB_E_CLASSNOTREG;
    Graph *graph = new Graph;
    HRESULT result = graph->QueryInterface(iid, object);
    graph->Release();
    return result;
}

UINT PortDirectShowPump() { return running ? running->Pump() : 0; }
