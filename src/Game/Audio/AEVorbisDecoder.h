// PC only: the Ogg Vorbis decoder (AEVorbisDecoder.cpp), for the radio's streams and the user's tracks. Android has
// CAEMP3Decoder in its place.
#pragma once

// the Ogg Vorbis SDK 1.0.1's (deps/oggvorbis-win32sdk-1.0.1): ov_callbacks, OggVorbis_File (0x2d0 bytes), vorbis_info
// and the ov_ functions
#include <vorbis/vorbisfile.h>
#include "AEStreamingDecoder.h"

class CAEDataStream;

// 0x28 bytes in the original; the Vita port adds the in-memory payload
// below (see AEVorbisDecoder.cpp: the cutscene tracks decoded as a
// 1185 ms link over the file callbacks, so the payload is preloaded
// and vorbisfile is served from RAM)
class CAEVorbisDecoder : public CAEStreamingDecoder
{
    ov_callbacks m_Callbacks;  // 0x08
    OggVorbis_File *m_pOggFile;  // 0x18
    bool m_bInitialised;  // 0x1c
    bool m_bCheckLength;  // 0x1d: a stream shorter than 7 seconds doesn't initialise
    CAEDataStream *m_pDataStream;  // 0x20
    vorbis_info *m_pInfo;  // 0x24
    unsigned char *m_pMemory;      // preloaded payload, or NULL (file callbacks)
    unsigned long m_memorySize;
    unsigned long m_memoryPos;
    long m_lengthOverrideMs;  // page-scan length when vorbisfile's bisect disagrees, else -1
    bool m_bNonSeekable;      // reopened without seek/tell after a bisect disagreement

    bool OpenMemory(bool seekable);
    void CloseOgg();

    friend size_t vorbisMemoryReadCB(void *, size_t, size_t, void *);
    friend int vorbisMemorySeekCB(void *, ogg_int64_t, int);
    friend int vorbisMemoryCloseCB(void *);
    friend long vorbisMemoryTellCB(void *);

public:
    CAEVorbisDecoder(CAEDataStream *dataStream, bool bStream);
    virtual bool Initialise();
    virtual long FillBuffer(void *, unsigned long);
    virtual long GetStreamLengthMs();
    virtual long GetStreamPlayTimeMs();
    virtual void SetCursor(unsigned long);
    virtual long GetSampleRate();
    virtual ~CAEVorbisDecoder();
    virtual int GetStreamID();
};
