#include "AEDataStream.h"
#include "AEStreamTransformer.h"
#if defined(PLATFORM_VITA)
#include <psp2/io/fcntl.h>
#include <string.h>
#endif

CAEStreamTransformer AEStreamTransformer;

// First, as libGTASA defines it (AEDataStream.cpp:17, FillBuffer :46): IUnknown's implicit constructor then comes out
// at its slot, ahead of FillBuffer, as the original's 4dc1b0 does, and the constructor waits for it (4dc620)
CAEDataStream::CAEDataStream(int ID, char *file, int start, int size, bool encrypted)
    : m_bInitialised(false),
      m_pFileName(file),
      m_ID(ID),
      m_start(start),
      m_size(size),
      m_cur(0),
      m_cRefs(1),
      m_bEncrypted(encrypted)
{
}

// Second, as libGTASA defines it (AEDataStream.cpp:31): it inlines Close, defined later, so it waits a round and comes
// out after ISequentialStream(), with its vtable's in-class methods and ??_G (4dc480-4dc550); Release, which inlines
// ??_G, then waits one more and comes after IStream() (4dc5a0, 4dc5b0)
CAEDataStream::~CAEDataStream()
{
    if (m_bInitialised)
        Close();

    if (m_pFileName)
    {
        delete[] m_pFileName;
        m_pFileName = NULL;
    }
}

size_t CAEDataStream::FillBuffer(void *dest, size_t destSize)
{
    DWORD dwBytes = 0;

    /* Remaining bytes in this track: m_cur is the absolute file
       position (Seek stores it so), the track spans
       [m_start, m_start + m_size). The old expression,
       m_cur - m_size - m_start, is the negated remainder: as an
       unsigned it is huge until the exact end, so the decoder read
       and decrypted straight past the track into the next track's
       header and Ogg pages. vorbisfile then sees a chained stream:
       ov_time_total reports a bogus short length (log 44: lenMs=1185
       for both PROLOG tracks) and ov_read can hit a hole/EOF at the
       boundary, so FillBuffer came back short, the streaming channel
       went STARVED and stopped a few seconds into the cutscene --
       silent cutscene while menu/loading (bank sounds) were fine.
       m_size == 0 is a whole file (user tracks, sized in Initialise
       when it can be): leave those unbounded as before. */
    DWORD toRead = (DWORD)destSize;
    if (m_size != 0)
    {
        unsigned int end = m_start + m_size;
        unsigned int remaining = m_cur < end ? end - m_cur : 0;
        if (remaining < toRead)
            toRead = remaining;
        if (toRead == 0)
            return 0;
    }

    if (!ReadFile(m_File, dest, toRead, &dwBytes, NULL))
        GetLastError();

    if (m_bEncrypted)
        AEStreamTransformer.TransformBuffer(dest, dwBytes, m_cur);

    m_cur += dwBytes;

    return dwBytes;
}

bool CAEDataStream::ReadPayload(unsigned char *dest, unsigned long size)
{
    /* Chunked seek+read, each chunk's position verified through
       GetCurrentPosition and its decrypt phase computed from the
       chunk's own absolute offset (m_start + offset). FillBuffer's
       phase comes from m_cur, which a seek sets from SetFilePointer's
       return value: if that return (or the seek itself) diverges on
       the Vita/Vita3K file layer, every page after the first chunk
       decrypts wrong and vorbisfile's bisect finds only the first
       ~1.2 s of the track (log 55/56: 706/708/174 lenMs=1185,
       read=151780, needToFinish=1, silent cutscene; the same logic
       over a host file at the same offsets gives the full length).
       Reading the payload once, verified, and serving vorbisfile
       from RAM removes the file layer from decode and bisect alike. */
    unsigned long offset = 0;
    while (offset < size)
    {
        unsigned long chunk = size - offset;
        if (chunk > 65536)
            chunk = 65536;
        Seek((long)offset, FILE_BEGIN);
        if (GetCurrentPosition() != (long)offset)
            return false;
        unsigned long done = 0;
        while (done < chunk)
        {
            DWORD dwBytes = 0;
            if (!ReadFile(m_File, dest + offset + done, chunk - done, &dwBytes, NULL) || dwBytes == 0)
                return false;
            if (m_bEncrypted)
                AEStreamTransformer.TransformBuffer(dest + offset + done, dwBytes, m_start + offset + done);
            done += dwBytes;
        }
        m_cur = m_start + offset + chunk;
        offset += chunk;
    }
    return true;
}

unsigned long CAEDataStream::GetFileSizeBytes()
{
    DWORD size = GetFileSize(m_File, NULL);
    return size == INVALID_FILE_SIZE ? 0 : size;
}

bool CAEDataStream::ReadPayloadMode(unsigned char *dest, unsigned long size, int mode)
{
    if (mode == 0)
        return ReadPayload(dest, size);
#if defined(PLATFORM_VITA)
    if (mode == 3)
    {
        /* sceIoPread at the absolute offset, no newlib seek/read state:
           if the Vita3K/newlib layer is what garbles a cutscene pack
           past its first segment (log 64), this path reads the same
           bytes the way the loader port does. The name is the game's
           (backslashes, its case); try it as spelled, then with the
           part past the data folder lowered/raised, as Vita3K's host
           folder may not match the game's case. */
        char path[512];
        if (!m_pFileName || strlen(m_pFileName) >= sizeof(path))
            return false;
        for (int attempt = 0; attempt < 3; attempt++)
        {
            strcpy(path, m_pFileName);
            for (char *c = path; *c; c++)
            {
                if (*c == '\\')
                    *c = '/';
                else if (attempt == 1 && *c >= 'A' && *c <= 'Z' && c > path + 17)
                    *c = (char)(*c - 'A' + 'a');
                else if (attempt == 2 && *c >= 'a' && *c <= 'z' && c > path + 17)
                    *c = (char)(*c - 'a' + 'A');
            }
            SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
            if (fd < 0)
                continue;
            unsigned long offset = 0;
            bool ok = true;
            while (offset < size)
            {
                unsigned long chunk = size - offset;
                if (chunk > 65536)
                    chunk = 65536;
                int done = sceIoPread(fd, dest + offset, chunk, (SceOff)(m_start + offset));
                if (done <= 0)
                {
                    ok = false;
                    break;
                }
                if (m_bEncrypted)
                    AEStreamTransformer.TransformBuffer(dest + offset, done, m_start + offset);
                offset += (unsigned long)done;
            }
            sceIoClose(fd);
            if (ok && offset == size)
            {
                VitaLog("audio: stream pread ok path=%s start=%u size=%lu", path, m_start, size);
                return true;
            }
            VitaLog("audio: stream pread short path=%s got=%lu of %lu", path, offset, size);
            return false;
        }
        VitaLog("audio: stream pread could not open %s", m_pFileName);
        return false;
    }
#endif
    /* sequential: one seek to the track, then plain reads of 8 KB
       (mode 1) or 2 KB (mode 2), decrypt phase from the absolute
       offset as ReadPayload does */
    unsigned long chunkSize = mode == 2 ? 2048 : 8192;
    Seek(0, FILE_BEGIN);
    if (GetCurrentPosition() != 0)
        return false;
    unsigned long offset = 0;
    while (offset < size)
    {
        unsigned long chunk = size - offset;
        if (chunk > chunkSize)
            chunk = chunkSize;
        DWORD dwBytes = 0;
        if (!ReadFile(m_File, dest + offset, chunk, &dwBytes, NULL) || dwBytes == 0)
            return false;
        if (m_bEncrypted)
            AEStreamTransformer.TransformBuffer(dest + offset, dwBytes, m_start + offset);
        offset += dwBytes;
    }
    m_cur = m_start + size;
    return true;
}

long CAEDataStream::GetCurrentPosition()
{
    return SetFilePointer(m_File, 0, NULL, FILE_CURRENT) - m_start;
}

int CAEDataStream::Seek(long pos, int whence)
{
    switch (whence)
    {
    case FILE_BEGIN:
        pos += m_start;
        break;
    case FILE_END:
        /* fseek semantics: pos is a (usually negative) offset from
           the end, not a distance back from it */
        pos = (long)(m_size + m_start) + pos;
        whence = FILE_BEGIN;
        break;
    }

    m_cur = SetFilePointer(m_File, pos, NULL, whence);

    return m_cur - m_start;
}

void CAEDataStream::Close()
{
    m_bInitialised = false;
    CloseHandle(m_File);
}

bool CAEDataStream::Initialise()
{
    if (m_bInitialised)
        return true;

    bool ret = false;

    m_File = CreateFileA(m_pFileName, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);

    if (m_File != INVALID_HANDLE_VALUE)
    {
        Seek(0, FILE_BEGIN);
        ret = true;
        m_bInitialised = true;
    }

    if (m_size == 0)
        m_size = GetFileSize(m_File, NULL);

    return ret;
}

HRESULT CAEDataStream::Read(void *pv, ULONG cb, ULONG *pcbRead)
{
    *pcbRead = (ULONG)FillBuffer(pv, cb);
    return S_OK;
}

HRESULT CAEDataStream::Seek(LARGE_INTEGER dlibMove, DWORD dwOrigin, ULARGE_INTEGER *plibNewPosition)
{
    int pos = Seek(dlibMove.LowPart, dwOrigin);

    if (plibNewPosition)
    {
        memset(plibNewPosition, 0, sizeof(ULARGE_INTEGER));
        plibNewPosition->LowPart = pos;
    }

    return S_OK;
}

HRESULT CAEDataStream::Stat(STATSTG *pstatstg, DWORD grfStatFlag)
{
    if (pstatstg == NULL || grfStatFlag != STATFLAG_NONAME)
        return E_INVALIDARG;

    DWORD size = GetFileSize(m_File, NULL);

    if (size == INVALID_FILE_SIZE)
        return HRESULT_FROM_WIN32(GetLastError());

    memset(pstatstg, 0, sizeof(STATSTG));
    pstatstg->type = STGTY_STREAM;
    pstatstg->cbSize.LowPart = size;

    return S_OK;
}

HRESULT CAEDataStream::QueryInterface(REFIID riid, void **ppvObject)
{
    if (IID_IUnknown == riid || IID_IStream == riid)
    {
        *ppvObject = this;
        AddRef();
        return S_OK;
    }

    return E_NOINTERFACE;
}

ULONG CAEDataStream::AddRef()
{
    return InterlockedIncrement(&m_cRefs);
}

ULONG CAEDataStream::Release()
{
    if (InterlockedDecrement(&m_cRefs) == 0)
    {
        delete this;
        return 0;
    }

    // 0xbad: a marker where COM's Release returns the count left (meant only for tests); no name is known (#4452)
    return 0xbad;
}
