// PC only: the Ogg Vorbis decoder, for the radio's streams and the user's tracks, through vorbisfile. Android has
// CAEMP3Decoder in its place. Written from the asm.
#include "AEDataStream.h"
#include "AEVorbisDecoder.h"
#include <stdlib.h>
#include <string.h>

// PC only, so the original's layout is the evidence for this place: its constructor (5026b0) comes out after every
// other function and `??_G` (502700) right after it, so the constructor was defined first, making the vtable's first
// store, and waited on the four callbacks it takes the addresses of, defined after it
// (docs/symptoms/2026-11-28-0533-cpx-a-g-that-waits-*)
size_t vorbisReadCB(void *ptr, size_t size, size_t nmemb, void *datasource);
int vorbisSeekCB(void *datasource, ogg_int64_t offset, int whence);
int vorbisCloseCB(void *datasource);
long vorbisTellCB(void *datasource);
size_t vorbisMemoryReadCB(void *ptr, size_t size, size_t nmemb, void *datasource);
int vorbisMemorySeekCB(void *datasource, ogg_int64_t offset, int whence);
int vorbisMemoryCloseCB(void *datasource);
long vorbisMemoryTellCB(void *datasource);

// The numbers left bare in this file (#4452): the 1000 ms a second of vorbisfile's times

CAEVorbisDecoder::CAEVorbisDecoder(CAEDataStream *dataStream, bool bStream)
    : CAEStreamingDecoder(dataStream), m_bInitialised(false), m_bCheckLength(bStream), m_pDataStream(dataStream),
      m_pInfo(NULL), m_pMemory(NULL), m_memorySize(0), m_memoryPos(0), m_lengthOverrideMs(-1), m_bNonSeekable(false)
{
    m_pOggFile = NULL;
    m_Callbacks.read_func = vorbisReadCB;
    m_Callbacks.close_func = vorbisCloseCB;
    m_Callbacks.seek_func = vorbisSeekCB;
    m_Callbacks.tell_func = vorbisTellCB;
}

void CAEVorbisDecoder::CloseOgg()
{
    if (m_pOggFile)
    {
        ov_clear(m_pOggFile);
        delete m_pOggFile;
        m_pOggFile = NULL;
    }
    m_pInfo = NULL;
}

CAEVorbisDecoder::~CAEVorbisDecoder()
{
    CloseOgg();
    free(m_pMemory);
    m_pMemory = NULL;
}

int CAEVorbisDecoder::GetStreamID()
{
    return m_pDataStream->m_ID;
}

long CAEVorbisDecoder::FillBuffer(void *pBuffer, unsigned long size)
{
    if (!m_pOggFile)
        return 0;
    int bitstream = -1;
    unsigned long total = 0;
    int holes = 0;

    while (total < size)
    {
        long read = ov_read(m_pOggFile, (char *)pBuffer + total, size - total, 0, 2, 1, &bitstream);

        if (read == 0)
            break; /* EOF */
        if (read < 0)
        {
            /* OV_HOLE: a lost packet/page, not the end of the track.
               Breaking here made the fill short, and a short fill is
               STARVED -> STOPPED in the streaming channel: one hole a
               few seconds in silenced the whole cutscene track.
               ov_read resumes after a hole, so keep going (bounded,
               in case the data is garbage all the way down). */
            if (++holes > 16)
                break;
            continue;
        }
        holes = 0;
        total += read;
    }
    return total;
}

#if defined(PLATFORM_VITA)
/* Walk the preloaded payload page by page: how many Ogg pages, how
   many bytes had to be skipped to find them, and the last page's
   granule/serial/EOS. This is the ground truth the log compares
   vorbisfile's bisect against: a healthy 706 (PROLOG1, 22.3 s at
   32 kHz) ends near granule 714656 with no skipped bytes, whatever
   ov_time_total says. */
struct VitaPageScan
{
    long pages;
    long skipped;
    long long lastGranule;
    long lastSerial;
    int lastEos;
    long firstSerial;
    unsigned long covered;      /* bytes inside walked pages */
    unsigned long firstEosEnd;  /* offset just past the first EOS page, 0 if none */
};

static void VitaScanPages(const unsigned char *data, unsigned long size, VitaPageScan *scan)
{
    memset(scan, 0, sizeof(*scan));
    scan->lastGranule = -1;
    unsigned long pos = 0;
    while (pos + 27 <= size)
    {
        if (memcmp(data + pos, "OggS", 4) != 0)
        {
            /* resync: count the garbage a page walk had to skip */
            unsigned long next = pos + 1;
            while (next + 4 <= size && memcmp(data + next, "OggS", 4) != 0)
                next++;
            scan->skipped += (long)(next - pos);
            pos = next;
            continue;
        }
        int segments = data[pos + 26];
        if (pos + 27 + (unsigned long)segments > size)
            break;
        unsigned long body = 0;
        for (int i = 0; i < segments; i++)
            body += data[pos + 27 + i];
        /* §32: a garbage candidate's segment table can claim a body
           past the buffer; without this clamp pos/covered/firstEosEnd
           overshoot size and a junk trial can false-win the recover. */
        if (pos + 27 + (unsigned long)segments + body > size)
            break;
        long long granule = 0;
        for (int i = 7; i >= 0; i--)
            granule = (granule << 8) | data[pos + 6 + i];
        long serial = (long)(data[pos + 14] | (data[pos + 15] << 8) | (data[pos + 16] << 16) |
                             ((unsigned long)data[pos + 17] << 24));
        if (scan->pages == 0)
            scan->firstSerial = serial;
        scan->pages++;
        scan->lastGranule = granule;
        scan->lastSerial = serial;
        scan->lastEos = (data[pos + 5] & 0x04) != 0;
        pos += 27 + segments + body;
        scan->covered = pos - (unsigned long)scan->skipped;
        if (scan->lastEos && scan->firstEosEnd == 0)
            scan->firstEosEnd = pos;
    }
    if (pos < size)
        scan->skipped += (long)(size - pos);
}
#endif

bool CAEVorbisDecoder::OpenMemory(bool seekable)
{
    CloseOgg();
    m_memoryPos = 0;
    m_bNonSeekable = !seekable;
    ov_callbacks callbacks;
    callbacks.read_func = vorbisMemoryReadCB;
    callbacks.close_func = vorbisMemoryCloseCB;
    callbacks.seek_func = seekable ? vorbisMemorySeekCB : NULL;
    callbacks.tell_func = seekable ? vorbisMemoryTellCB : NULL;
    m_pOggFile = new OggVorbis_File;
    if (ov_open_callbacks(this, m_pOggFile, NULL, 0, callbacks) != 0)
    {
        delete m_pOggFile;
        m_pOggFile = NULL;
        return false;
    }
    m_pInfo = ov_info(m_pOggFile, -1);
    return m_pInfo != NULL;
}

#if defined(PLATFORM_VITA)
#include "AEStreamTransformer.h"
extern CAEStreamTransformer AEStreamTransformer;

/* Log 64's cutscene signature: the payload's first segment walks
   clean (4 pages, 9504 bytes, EOS, granule 37945 = 1185 ms, the same
   shared intro on 174/706/708) and no OggS exists after it under the
   absolute-offset decrypt, while 184 (start 29.5 MB, phase 0) walks
   whole. Two families of cause fit: the bytes after the intro are
   encrypted with a phase that resets at the segment/track (the
   header's Streams[] are separate streams), or the Vita3K/newlib
   read path garbles a large-offset pack read after its first
   segment. Rather than guess, try every cheap interpretation and
   keep the one whose page walk covers the payload: whole-buffer
   phase shifts, tail re-phased from the first EOS with every base,
   and re-reads (sequential 8 KB / 2 KB, sceIoPread direct). Each
   candidate's walk is logged, so the next log names the cause even
   if none wins. Only runs when the plain walk is already broken,
   so healthy tracks (radio, 184) pay nothing. */
static void VitaRecoverPayload(CAEDataStream *stream, unsigned char *memory, unsigned long payload,
                               VitaPageScan *scan)
{
    if (scan->skipped <= 1024 || payload < 65536)
        return;
    unsigned int start = stream->GetStart();
    /* §32: log 0_q1dk crashed ~15 ms after the stream header, before
       any recover line and before PostEffects::Render ever ran, so
       neither §31 block executed; the death is in this window
       (ReadPayload/scan/old trials racing frame 1) or latent heap
       corruption the §31 layout exposed. Log entry + the tail hex
       up front (manual hex, no sprintf/newlib on the audio thread)
       so the next log bisects the window and still names the tail
       format even if the trials never finish. */
    VitaLog("audio: stream recover enter trackID=%d payload=%lu skipped=%ld covered=%lu firstEosEnd=%lu",
            stream->GetID(), payload, scan->skipped, scan->covered, scan->firstEosEnd);
    if (scan->firstEosEnd > 0 && scan->firstEosEnd < payload)
    {
        static const char hexDigits[] = "0123456789abcdef";
        char hexDec[97], hexRaw[97];
        unsigned long tail0 = scan->firstEosEnd;
        int n = 0;
        for (int i = 0; i < 32 && tail0 + i < payload; i++, n++)
        {
            unsigned char dec = memory[tail0 + i];
            unsigned char raw = dec;
            AEStreamTransformer.TransformBuffer(&raw, 1, start + tail0 + i);
            hexDec[i * 3] = hexDigits[dec >> 4];
            hexDec[i * 3 + 1] = hexDigits[dec & 15];
            hexDec[i * 3 + 2] = ' ';
            hexRaw[i * 3] = hexDigits[raw >> 4];
            hexRaw[i * 3 + 1] = hexDigits[raw & 15];
            hexRaw[i * 3 + 2] = ' ';
        }
        hexDec[n * 3] = '\0';
        hexRaw[n * 3] = '\0';
        VitaLog("audio: stream recover trackID=%d tail@%lu decrypted=%s", stream->GetID(), tail0, hexDec);
        VitaLog("audio: stream recover trackID=%d tail@%lu raw=%s", stream->GetID(), tail0, hexRaw);
    }
    /* §33: the interpretation trials (candidate malloc, ~79
       memcpy/transform/scan passes and pack re-reads, all on the
       stream thread holding its mutex, racing frame 1 / cdstream /
       heap) are removed from this window. Logs 0_q1dk/1_1cbo die
       after prepare and before recover even logs its entry, while
       log 0_mt7i ran the same route; every trial family tried so
       far (phase shifts, tail re-phase, seq/pread re-reads) covered
       only the shared 9504-byte intro anyway. The scan + tail hex
       above stay: they are cheap, allocate nothing, and the hex
       names the tail format for the next audio step, which should
       run off this thread/window. Plain payload plays as in §30. */
    VitaLog("audio: stream recover trackID=%d winner=plain covered=%lu of %lu pages=%ld skipped=%ld "
            "lastGranule=%lld eos=%d firstEosEnd=%lu (trials removed §33)",
            stream->GetID(), scan->covered, payload, scan->pages, scan->skipped,
            scan->lastGranule, scan->lastEos, scan->firstEosEnd);
    /* §36: the user states the copied game files are complete, so
       the §35 "stripped pack" conclusion is withdrawn -- decrypted
       zeros after the intro are a symptom, not a verdict. Possible
       causes left: the pack copy inside the emulator is truncated/
       sparse, TRAKLKUP/STRMPAKS in audio/config do not match the
       packs (offsets landing in padding), or the read path returns
       key-pattern bytes. Log the evidence that separates them --
       pack path, pack file size vs track end, zero share, samples
       at 25/50/75% of the tail -- and re-read the payload once via
       sceIoPread direct (ReadPayloadMode 3, bypassing newlib); if
       that walk covers more, keep it. Cost on real Vita hardware:
       only on already-broken tracks, one extra read of <=~1.4 MB
       for a cutscene track plus linear scans, no extra allocation
       (same buffer), a few ms on the 444 MHz CPU. */
    if (scan->firstEosEnd > 0 && scan->firstEosEnd < payload)
    {
        unsigned long tailBytes = payload - scan->firstEosEnd;
        unsigned long zeroBytes = 0;
        for (unsigned long i = scan->firstEosEnd; i < payload; i++)
            if (memory[i] == 0)
                zeroBytes++;
        unsigned long q1 = scan->firstEosEnd + tailBytes / 4;
        unsigned long q2 = scan->firstEosEnd + tailBytes / 2;
        unsigned long q3 = scan->firstEosEnd + tailBytes * 3 / 4;
        VitaLog("audio: stream trackID=%d tail-check file=%s fileSize=%lu trackStart=%u trackEnd=%lu "
                "intro=%lu tailZeros=%lu/%lu samples@25/50/75%%=%02x %02x %02x",
                stream->GetID(), stream->GetFileName() ? stream->GetFileName() : "?",
                stream->GetFileSizeBytes(), start, (unsigned long)start + payload,
                scan->firstEosEnd, zeroBytes, tailBytes,
                q1 < payload ? memory[q1] : 0, q2 < payload ? memory[q2] : 0,
                q3 < payload ? memory[q3] : 0);
        if (tailBytes > 65536 && zeroBytes * 10 >= tailBytes * 9)
        {
            if (stream->ReadPayloadMode(memory, payload, 3))
            {
                VitaPageScan rescan;
                VitaScanPages(memory, payload, &rescan);
                VitaLog("audio: stream trackID=%d pread re-read walk pages=%ld covered=%lu skipped=%ld "
                        "lastGranule=%lld (plain covered=%lu)",
                        stream->GetID(), rescan.pages, rescan.covered, rescan.skipped,
                        rescan.lastGranule, scan->covered);
                if (rescan.covered > scan->covered)
                    *scan = rescan;
            }
            else
                VitaLog("audio: stream trackID=%d pread re-read failed, keeping plain payload",
                        stream->GetID());
        }
    }
}
#endif

bool CAEVorbisDecoder::Initialise()
{
    bool bResult = false;

#if defined(PLATFORM_VITA)
    /* Preload the payload and serve vorbisfile from RAM (tracks up to
       16 MB: every stream-pack track, cutscene and radio alike; a
       bigger user track keeps the file callbacks). Over the file
       callbacks the PROLOG tracks were born dead -- log 55/56:
       706 start=78346485 size=331543, 708 start=78994283
       size=1118329, both lenMs=1185 read=151780 needToFinish=1,
       STARVED/STOPPED, no CJ speech from the start, only a couple
       of approach sounds later; 174 the same 1185, while 184
       (start=29520368) played its full 75502 ms. The §26 size fix
       (payload = NumBytes - header) was already in those logs and
       changed nothing, and the identical callback logic over a host
       file at the same offsets/sizes reports the full length, so
       the divergence is in the Vita file layer under vorbisfile's
       seek/bisect, not in the track bounds. One verified chunked
       read (AEDataStream::ReadPayload) plus RAM callbacks removes
       that layer from both bisect and decode. */
    unsigned long payload = m_pDataStream ? m_pDataStream->GetSize() : 0;
    if (payload > 0 && payload <= 16 * 1024 * 1024)
    {
        m_pMemory = (unsigned char *)malloc(payload);
        if (m_pMemory && m_pDataStream->ReadPayload(m_pMemory, payload))
        {
            m_memorySize = payload;
            VitaPageScan scan;
            VitaScanPages(m_pMemory, payload, &scan);
            VitaRecoverPayload(m_pDataStream, m_pMemory, payload, &scan);
            if (OpenMemory(true))
            {
                long rate = m_pInfo->rate;
                long ovLenMs = (long)(ov_time_total(m_pOggFile, -1) * 1000.0);
                long scanLenMs = (rate > 0 && scan.lastGranule > 0)
                                     ? (long)(scan.lastGranule * 1000 / rate)
                                     : -1;
                VitaLog("audio: stream memory trackID=%d start=%u size=%lu end=%u pages=%ld skipped=%ld "
                        "firstSerial=%ld lastSerial=%ld lastGranule=%lld eos=%d links=%ld rate=%ld "
                        "ovLenMs=%ld scanLenMs=%ld",
                        GetStreamID(), m_pDataStream->GetStart(), payload,
                        m_pDataStream->GetStart() + (unsigned int)payload, scan.pages, scan.skipped,
                        scan.firstSerial, scan.lastSerial, scan.lastGranule, scan.lastEos,
                        (long)m_pOggFile->links, rate, ovLenMs, scanLenMs);
                if (scanLenMs > ovLenMs + 2000)
                {
                    /* The pages on disk say the track is far longer
                       than vorbisfile's bisect found (the 1185 ms
                       signature): decode sequentially instead, where
                       ov_read walks every link to the real EOS, and
                       report the scanned length. SetCursor(0/1)
                       reopens from RAM for loop tracks. */
                    m_lengthOverrideMs = scanLenMs;
                    if (OpenMemory(false))
                        VitaLog("audio: stream memory trackID=%d bisect short (ovLenMs=%ld < scanLenMs=%ld), "
                                "decoding sequentially, length override %ld ms",
                                GetStreamID(), ovLenMs, scanLenMs, m_lengthOverrideMs);
                    else
                    {
                        m_lengthOverrideMs = -1;
                        OpenMemory(true);
                    }
                }
                m_bInitialised = true;
                if (m_bCheckLength && GetStreamLengthMs() < MIN_STREAM_LENGTH_MS)
                    m_bInitialised = false;
                else
                    bResult = true;
                return bResult;
            }
            VitaLog("audio: stream memory trackID=%d start=%u size=%lu pages=%ld skipped=%ld "
                    "ov_open over RAM failed, falling back to file callbacks",
                    GetStreamID(), m_pDataStream->GetStart(), payload, scan.pages, scan.skipped);
        }
        else
            VitaLog("audio: stream memory trackID=%d start=%u size=%lu preload failed (malloc/read/verify), "
                    "falling back to file callbacks",
                    GetStreamID(), m_pDataStream ? m_pDataStream->GetStart() : 0, payload);
        free(m_pMemory);
        m_pMemory = NULL;
        m_memorySize = 0;
        if (m_pDataStream)
            m_pDataStream->Seek(0, 0 /* FILE_BEGIN */);
    }
#endif

    m_pOggFile = new OggVorbis_File;
    if (ov_open_callbacks(m_pDataStream, m_pOggFile, NULL, 0, m_Callbacks) == 0)
    {
        m_pInfo = ov_info(m_pOggFile, -1);
        m_bInitialised = true;
        if (m_bCheckLength && GetStreamLengthMs() < MIN_STREAM_LENGTH_MS)
        {
            bResult = false;
            m_bInitialised = false;
        }
        else
        {
            bResult = true;
        }
    }
    return bResult;
}

long CAEVorbisDecoder::GetSampleRate()
{
    if (m_bInitialised)
        return m_pInfo->rate;
    return -1;
}

size_t vorbisReadCB(void *ptr, size_t size, size_t nmemb, void *datasource)
{
    if (!datasource)
        return 0;
    return ((CAEDataStream *)datasource)->FillBuffer(ptr, size * nmemb) / size;
}

int vorbisSeekCB(void *datasource, ogg_int64_t offset, int whence)
{
    if (!datasource)
        return -1;
    /* vorbisfile's seek callback contract is fseek's: 0 on success,
       -1 on error. CAEDataStream::Seek returns the new position, so
       every successful seek to a nonzero offset read as a failure
       and ov_open/ov_time_total's bisect over the track went wrong
       (part of the lenMs=1185 cutscene tracks). A failed
       SetFilePointer comes back negative once m_start is subtracted. */
    int pos = ((CAEDataStream *)datasource)->Seek((long)offset, whence);
    return pos < 0 ? -1 : 0;
}

#pragma warning(disable : 4715)
// the original returns nothing after the close: its result is what Close leaves in eax.
// The explicit return is load-bearing on the Vita build: without it GCC
// falls through into vorbisTellCB below, which calls GetCurrentPosition
// with Close's leftover return value (1) as `this` and data-aborts
// (LSVita section 78 crash, ov_clear on the audio stream thread).
int vorbisCloseCB(void *datasource)
{
    if (!datasource)
        return -1;
    ((CAEDataStream *)datasource)->Close();
    return 0;
}

long vorbisTellCB(void *datasource)
{
    if (!datasource)
        return -1;
    return ((CAEDataStream *)datasource)->GetCurrentPosition();
}

size_t vorbisMemoryReadCB(void *ptr, size_t size, size_t nmemb, void *datasource)
{
    CAEVorbisDecoder *decoder = (CAEVorbisDecoder *)datasource;
    if (!decoder || !decoder->m_pMemory || size == 0)
        return 0;
    unsigned long want = (unsigned long)(size * nmemb);
    unsigned long left = decoder->m_memoryPos < decoder->m_memorySize
                             ? decoder->m_memorySize - decoder->m_memoryPos
                             : 0;
    if (want > left)
        want = left;
    memcpy(ptr, decoder->m_pMemory + decoder->m_memoryPos, want);
    decoder->m_memoryPos += want;
    return want / size;
}

int vorbisMemorySeekCB(void *datasource, ogg_int64_t offset, int whence)
{
    CAEVorbisDecoder *decoder = (CAEVorbisDecoder *)datasource;
    if (!decoder)
        return -1;
    long long pos;
    switch (whence)
    {
    case 0: /* SEEK_SET */
        pos = offset;
        break;
    case 1: /* SEEK_CUR */
        pos = (long long)decoder->m_memoryPos + offset;
        break;
    case 2: /* SEEK_END */
        pos = (long long)decoder->m_memorySize + offset;
        break;
    default:
        return -1;
    }
    if (pos < 0 || pos > (long long)decoder->m_memorySize)
        return -1;
    decoder->m_memoryPos = (unsigned long)pos;
    return 0;
}

int vorbisMemoryCloseCB(void *datasource)
{
    /* the payload is the decoder's; ov_clear must not free it */
    return datasource ? 0 : -1;
}

long vorbisMemoryTellCB(void *datasource)
{
    CAEVorbisDecoder *decoder = (CAEVorbisDecoder *)datasource;
    return decoder ? (long)decoder->m_memoryPos : -1;
}

long CAEVorbisDecoder::GetStreamLengthMs()
{
    if (!m_bInitialised)
        return -1;
    if (m_lengthOverrideMs >= 0)
        return m_lengthOverrideMs;
    if (!m_pOggFile)
        return -1;
    return ov_time_total(m_pOggFile, -1) * 1000.0;
}

long CAEVorbisDecoder::GetStreamPlayTimeMs()
{
    if (!m_bInitialised || !m_pOggFile)
        return -1;
    return ov_time_tell(m_pOggFile) * 1000.0;
}

void CAEVorbisDecoder::SetCursor(unsigned long ms)
{
    if (!m_bInitialised)
        return;
    if (m_bNonSeekable)
    {
        /* sequential decode: the only cursor move is back to the
           start (loop refill, cutscene/radio start at 0), done by
           reopening over the RAM payload. A mid-track offset has
           nowhere to seek to; playing from the start is the honest
           fallback in a mode that only exists because seeking
           already misreported the track. */
        if (ms <= 1)
            OpenMemory(false);
        return;
    }
    ov_time_seek(m_pOggFile, ms / 1000.0f);
}
