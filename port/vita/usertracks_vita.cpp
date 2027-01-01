/* User Tracks on the Vita (Victor, 2026-12-26): his own music on the
   user-track radio station. The Vorbis decoder was already linked
   (the radio streams use it) and the Wave decoder too; what was
   missing was the manager, a null stub until now. This scans
   ux0:data/gtasa-pc/User Tracks and ux0:data/gtasa-pc/user/User
   Tracks for .ogg, .wav and .mp3 files, and hands the stream thread
   decoders for them. Decoding runs where radio decoding already
   runs, off the main thread. MP3 (comfort pack 2) uses libmpg123,
   already in the softfp SDK and proven on this console by the
   Android loader port's radio; it is fed from the CAEDataStream, so
   the heap-copied path rule below covers it exactly like OGG/WAV. */
#include "../linux/platform/platform.h"
#include "vita_posix.h"

#include "Audio/AEAudioUtility.h"
#include "Audio/AEDataStream.h"
#include "Audio/AEUserRadioTrackManager.h"
#include "Audio/AEVorbisDecoder.h"
#include "Audio/AEWaveDecoder.h"
#include "Audio/AEStreamingDecoder.h"
#include "FrontEnd/Frontend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>

#include <mpg123.h>

namespace {

struct Track {
    char path[256];
    int type;
};

/* not a USER_TRACK_* value: those are PC's types (its .mp3 is
   QuickTime's); this one is only this file's scan/decoder choice */
const int kTrackMp3 = 100;

Track gTracks[512];
int gNumTracks;
bool gScanned;

bool HasExtension(const char *name, const char *ext)
{
    size_t n = strlen(name), e = strlen(ext);
    if (n <= e)
        return false;
    const char *tail = name + n - e;
    for (size_t i = 0; i < e; i++) {
        char a = tail[i], b = ext[i];
        if (a >= 'A' && a <= 'Z')
            a += 'a' - 'A';
        if (a != b)
            return false;
    }
    return true;
}

void ScanFolder(const char *folder)
{
    SceUID dir = sceIoDopen(folder);
    if (dir < 0)
        return;
    SceIoDirent entry;
    memset(&entry, 0, sizeof(entry));
    while (sceIoDread(dir, &entry) > 0) {
        const char *name = entry.d_name;
        if (name[0] == '.' || SCE_S_ISDIR(entry.d_stat.st_mode))
            continue;
        int type = USER_TRACK_NONE;
        if (HasExtension(name, ".ogg"))
            type = USER_TRACK_OGG;
        else if (HasExtension(name, ".wav"))
            type = USER_TRACK_WAV;
        else if (HasExtension(name, ".mp3"))
            type = kTrackMp3;
        else
            continue;
        if (gNumTracks >= (int)(sizeof(gTracks) / sizeof(gTracks[0])))
            break;
        snprintf(gTracks[gNumTracks].path, sizeof(gTracks[0].path), "%s/%s", folder, name);
        gTracks[gNumTracks].type = type;
        gNumTracks++;
    }
    sceIoDclose(dir);
}

int CompareTracks(const void *a, const void *b)
{
    return strcmp(((const Track *)a)->path, ((const Track *)b)->path);
}

void Scan()
{
    gNumTracks = 0;
    ScanFolder(VITA_DATA_DIR "/User Tracks");
    ScanFolder(VITA_USER_DIR "/User Tracks");
    qsort(gTracks, gNumTracks, sizeof(Track), CompareTracks);
    gScanned = true;
    VitaLog("usertracks: %d faixa(s) .ogg/.wav/.mp3 em User Tracks", gNumTracks);
}

}  // namespace

/* MP3 decoder (comfort pack 2) on libmpg123's feed API: the stream
   thread feeds it chunks read from the CAEDataStream and it decodes
   stereo 16-bit PCM, the format the streaming channel expects.
   Forced stereo so a mono file still fills whole 4-byte frames.
   The base class owns (and deletes) the data stream, whose filename
   is the heap copy CreateDecoder made. Length is estimated from
   file size and the first frame's bitrate (feed mode has no exact
   length; VBR makes it approximate) -- it only feeds the radio's
   play-time display, the track's real end is FillBuffer coming up
   short, which is what loops a single song / advances the list
   through the existing keep-playing guard. */
class CAEMp3DecoderVita : public CAEStreamingDecoder
{
    mpg123_handle *m_mh;
    CAEDataStream *m_stream;
    long m_rate;
    long m_lengthMs;
    unsigned long long m_servedBytes;
    bool m_initialised;
    bool m_eof;       /* the file is fully fed */
    bool m_done;      /* mpg123 reported the track ended */
    unsigned char m_prime[16384];
    unsigned int m_primeLen;
    unsigned int m_primePos;

    bool OpenHandle()
    {
        static bool mpg123Ready = false;
        if (!mpg123Ready) {
            if (mpg123_init() != MPG123_OK)
                return false;
            mpg123Ready = true;
        }
        int err = MPG123_OK;
        m_mh = mpg123_new(NULL, &err);
        if (!m_mh)
            return false;
        mpg123_param(m_mh, MPG123_ADD_FLAGS, MPG123_FORCE_STEREO | MPG123_QUIET, 0.0);
        mpg123_format_none(m_mh);
        static const long rates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
        for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
            mpg123_format(m_mh, rates[i], MPG123_STEREO, MPG123_ENC_SIGNED_16);
        if (mpg123_open_feed(m_mh) != MPG123_OK) {
            mpg123_delete(m_mh);
            m_mh = NULL;
            return false;
        }
        return true;
    }

    void CloseHandle()
    {
        if (m_mh) {
            mpg123_close(m_mh);
            mpg123_delete(m_mh);
            m_mh = NULL;
        }
    }

    /* decode into dest (up to size bytes); returns bytes written.
       Feeds from the file whenever mpg123 asks for more */
    long DecodeInto(void *dest, unsigned long size)
    {
        unsigned long total = 0;
        unsigned char in[16384];
        while (total < size && !m_done) {
            size_t done = 0;
            int rc;
            if (m_eof) {
                rc = mpg123_decode(m_mh, NULL, 0, (unsigned char *)dest + total, size - total, &done);
            } else {
                /* one decode attempt with what mpg123 already has;
                   only read the file when it asks */
                rc = mpg123_decode(m_mh, NULL, 0, (unsigned char *)dest + total, size - total, &done);
                if (rc == MPG123_NEED_MORE && done == 0) {
                    size_t read = m_stream->FillBuffer(in, sizeof(in));
                    if (read == 0) {
                        m_eof = true;
                        continue;
                    }
                    size_t fedDone = 0;
                    rc = mpg123_decode(m_mh, in, read, (unsigned char *)dest + total, size - total,
                                       &fedDone);
                    done = fedDone;
                }
            }
            total += (unsigned long)done;
            if (rc == MPG123_DONE) {
                m_done = true;
                break;
            }
            if (rc == MPG123_ERR) {
                VitaLog("usertracks: mp3 erro de decode (%s), encerrando a faixa",
                        mpg123_strerror(m_mh));
                m_done = true;
                break;
            }
            if (done == 0 && rc == MPG123_NEED_MORE && m_eof)
                break;
            if (done == 0 && rc != MPG123_NEW_FORMAT && rc != MPG123_NEED_MORE && rc != MPG123_OK)
                break;
        }
        return (long)total;
    }

public:
    CAEMp3DecoderVita(CAEDataStream *stream)
        : CAEStreamingDecoder(stream), m_mh(NULL), m_stream(stream), m_rate(0), m_lengthMs(0),
          m_servedBytes(0), m_initialised(false), m_eof(false), m_done(false), m_primeLen(0),
          m_primePos(0)
    {
    }

    virtual ~CAEMp3DecoderVita() { CloseHandle(); }

    virtual bool Initialise()
    {
        m_initialised = false;
        if (!OpenHandle())
            return false;
        /* prime: decode the first chunk now so the sample rate and a
           length estimate exist before PrepareStream asks, and so a
           file that is not really MP3 fails here instead of mid-song.
           The primed PCM is served first by FillBuffer, so the song
           still starts at its beginning */
        long primed = DecodeInto(m_prime, sizeof(m_prime));
        if (primed <= 0) {
            VitaLog("usertracks: mp3 nao decodificou o inicio, faixa recusada");
            CloseHandle();
            return false;
        }
        m_primeLen = (unsigned int)primed;
        m_primePos = 0;
        long rate = 0;
        int channels = 0, encoding = 0;
        if (mpg123_getformat(m_mh, &rate, &channels, &encoding) == MPG123_OK && rate > 0)
            m_rate = rate;
        if (m_rate <= 0) {
            CloseHandle();
            return false;
        }
        struct mpg123_frameinfo info;
        memset(&info, 0, sizeof(info));
        unsigned long fileBytes = m_stream->GetFileSizeBytes();
        if (mpg123_info(m_mh, &info) == MPG123_OK && info.bitrate > 0 && fileBytes > 0)
            m_lengthMs = (long)((unsigned long long)fileBytes * 8ull / (unsigned long long)info.bitrate);
        VitaLog("usertracks: mp3 rate=%ld bitrate=%d lenMs~%ld arquivo=%lu", m_rate, info.bitrate,
                m_lengthMs, fileBytes);
        m_initialised = true;
        return true;
    }

    virtual long FillBuffer(void *dest, unsigned long size)
    {
        if (!m_initialised)
            return 0;
        unsigned long total = 0;
        if (m_primePos < m_primeLen) {
            unsigned long take = m_primeLen - m_primePos;
            if (take > size)
                take = size;
            memcpy(dest, m_prime + m_primePos, take);
            m_primePos += (unsigned int)take;
            total += take;
        }
        if (total < size)
            total += (unsigned long)DecodeInto((unsigned char *)dest + total, size - total);
        m_servedBytes += total;
        return (long)total;
    }

    virtual long GetStreamLengthMs() { return m_initialised ? m_lengthMs : -1; }

    virtual long GetStreamPlayTimeMs()
    {
        if (!m_initialised || m_rate <= 0)
            return -1;
        return (long)(m_servedBytes / 4ull * 1000ull / (unsigned long long)m_rate);
    }

    virtual void SetCursor(unsigned long ms)
    {
        if (!m_initialised)
            return;
        if (ms == 0 && m_servedBytes == 0 && m_primePos == 0)
            return;  /* already at the beginning, the user-track case */
        /* reopen and feed from the estimated byte offset; mpg123
           resyncs on the next frame. Only ms==0 is used for user
           tracks today (start from the beginning / loop) */
        CloseHandle();
        m_eof = false;
        m_done = false;
        m_primeLen = 0;
        m_primePos = 0;
        unsigned long fileBytes = m_stream->GetFileSizeBytes();
        long offset = 0;
        if (ms > 0 && m_lengthMs > 0 && fileBytes > 0)
            offset = (long)((unsigned long long)fileBytes * ms / (unsigned long long)m_lengthMs);
        m_stream->Seek(offset, SEEK_SET);
        m_servedBytes = m_rate > 0 ? (unsigned long long)ms * (unsigned long long)m_rate * 4ull / 1000ull : 0;
        if (!OpenHandle()) {
            m_initialised = false;
            return;
        }
        long primed = DecodeInto(m_prime, sizeof(m_prime));
        if (primed > 0) {
            m_primeLen = (unsigned int)primed;
            m_primePos = 0;
        }
        VitaLog("usertracks: mp3 cursor=%lums offset=%ld", ms, offset);
    }

    virtual long GetSampleRate() { return m_initialised ? m_rate : -1; }
    virtual int GetStreamID() { return m_stream->m_ID; }
};

CUserTracksStuff userTracksStuff;

CUserTracksStuff::CUserTracksStuff()
{
    m_pTrackInfo = NULL;
    m_bTracksLoaded = false;
    m_bInitialised = false;
    m_nNumTracks = 0;
    memset(m_bDecoderAvailable, 0, sizeof(m_bDecoderAvailable));
    m_bDecoderAvailable[USER_TRACK_OGG] = true;
    m_bDecoderAvailable[USER_TRACK_WAV] = true;
    m_ThreadID = 0;
    m_hThread = NULL;
    m_nScanState = 0;
}

CUserTracksStuff::~CUserTracksStuff() {}

void CUserTracksStuff::SetScanState(Int32 state) { m_nScanState = state; }
void CUserTracksStuff::Func4f2fb0() {}

bool CUserTracksStuff::InitializeUtrax()
{
    Scan();
    m_nNumTracks = (UInt16)gNumTracks;
    m_bTracksLoaded = gNumTracks > 0;
    m_bInitialised = true;
    return m_bTracksLoaded;
}

bool CUserTracksStuff::startUtraxThread()
{
    /* the scan is a folder listing: synchronous is instant, no thread */
    InitializeUtrax();
    m_nScanState = gNumTracks > 0 ? USER_TRACKS_SCAN_DONE : USER_TRACKS_SCAN_FAILED;
    return true;
}

void CUserTracksStuff::CancelScan() { m_nScanState = USER_TRACKS_SCAN_IDLE; }

Int32 CUserTracksStuff::GetNextTrackID()
{
    if (!gScanned)
        InitializeUtrax();
    if (gNumTracks == 0)
        return -1;
    if (FrontEndMenuManager.m_PrefsPlayMode == AE_PLAY_MODE_SEQUENTIAL) {
        FrontEndMenuManager.m_PrefsLastUserTrackID =
            (FrontEndMenuManager.m_PrefsLastUserTrackID + 1) % gNumTracks;
        return FrontEndMenuManager.m_PrefsLastUserTrackID;
    }
    Int32 track;
    do
        track = CAEAudioUtility::GetRandomNumberInRange(0, gNumTracks - 1);
    while (gNumTracks > 1 && track == FrontEndMenuManager.m_PrefsLastUserTrackID);
    FrontEndMenuManager.m_PrefsLastUserTrackID = track;
    return track;
}

Int8 CUserTracksStuff::GetPlayMode() { return FrontEndMenuManager.m_PrefsPlayMode; }

void CUserTracksStuff::SetLastTrackID(Int32 track)
{
    if (track != -1)
        FrontEndMenuManager.m_PrefsLastUserTrackID = track;
}

CAEStreamingDecoder *CUserTracksStuff::CreateDecoder(Int32 track)
{
    if (!gScanned)
        InitializeUtrax();
    if (track < 0 || track >= gNumTracks)
        return NULL;
    /* CAEDataStream owns its filename and delete[]s it in its
       destructor (the track loader heap-allocates it for exactly
       that reason). Handing it the static gTracks path freed BSS
       memory on the first decoder delete (track end / station
       change), corrupting the heap: the radio then crashed on
       re-entry with LR overwritten by path text (Victor,
       2026-12-26, log_9_wpeh + core dump, lr='data'). Heap-copy. */
    char *path = new char[strlen(gTracks[track].path) + 1];
    strcpy(path, gTracks[track].path);
    CAEDataStream *stream = new CAEDataStream(track, path, 0, 0, false);
    if (!stream->Initialise()) {
        VitaLog("usertracks: nao abriu %s", path);
        delete stream;
        return NULL;
    }
    VitaLog("usertracks: tocando %s", path);
    if (gTracks[track].type == USER_TRACK_WAV)
        return new CAEWaveDecoder(stream);
    if (gTracks[track].type == kTrackMp3)
        return new CAEMp3DecoderVita(stream);
    return new CAEVorbisDecoder(stream, true);
}
