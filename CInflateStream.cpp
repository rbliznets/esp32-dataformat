/*!
    \file
    \brief Streaming zlib decompressor backed by ESP32 ROM miniz (PSRAM buffers).
*/

#include "CInflateStream.h"
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "miniz.h"

#include <cstring>

static const char *TAG = "inflate";

namespace
{
void *allocBuffer(size_t size)
{
#if defined(CONFIG_DATAFORMAT_BUFFERS_INPSRAM) || defined(CONFIG_SPIRAM)
    if (void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM))
        return p;
#endif
    return heap_caps_malloc(size, MALLOC_CAP_DEFAULT);
}
} // namespace

bool CInflateStream::isZlibHeader(uint8_t b0, uint8_t b1)
{
    // RFC 1950: CM=8 (deflate), CINFO<=7 (window<=32KB), FCHECK makes (CMF*256+FLG) % 31 == 0, FDICT=0
    if ((b0 & 0x0Fu) != 8u)
        return false;
    if ((b0 >> 4) > 7u)
        return false;
    if ((b1 & 0x20u) != 0u) // Preset dictionary not supported
        return false;
    const uint16_t hdr = static_cast<uint16_t>((static_cast<uint16_t>(b0) << 8) | b1);
    return (hdr % 31u) == 0u;
}

bool CInflateStream::isCompressedHeader(uint8_t b0, uint8_t b1)
{
    return isZlibHeader(b0, b1);
}

CInflateStream::~CInflateStream()
{
    reset();
}

void CInflateStream::reset()
{
    if (mDecomp != nullptr)
    {
        heap_caps_free(mDecomp);
        mDecomp = nullptr;
    }
    if (mDict != nullptr)
    {
        heap_caps_free(mDict);
        mDict = nullptr;
    }
    mDictOfs = 0;
    mTotalIn = 0;
    mTotalOut = 0;
    mState = EState::Idle;
    mHdrPos = 0;
    mError = "";
}

bool CInflateStream::fail(const char *msg)
{
    mError = (msg != nullptr) ? msg : "inflate error";
    mState = EState::Error;
    ESP_LOGE(TAG, "%s", mError);
    return false;
}

bool CInflateStream::begin()
{
    reset();
    mDecomp = static_cast<tinfl_decompressor *>(allocBuffer(sizeof(tinfl_decompressor)));
    mDict = static_cast<uint8_t *>(allocBuffer(TINFL_LZ_DICT_SIZE));
    if ((mDecomp == nullptr) || (mDict == nullptr))
    {
        reset();
        return fail("no memory for inflate");
    }
    std::memset(mDecomp, 0, sizeof(tinfl_decompressor));
    tinfl_init(mDecomp);
    mState = EState::Detect;
    return true;
}

bool CInflateStream::pumpInflate(const uint8_t *&curIn, size_t &availIn, bool hasMoreInput, const OutputFn &onOut)
{
    for (;;)
    {
        size_t inBytes = availIn;
        size_t outBytes = TINFL_LZ_DICT_SIZE - mDictOfs;
        const mz_uint32 flags =
            static_cast<mz_uint32>(TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_COMPUTE_ADLER32) |
            (hasMoreInput ? static_cast<mz_uint32>(TINFL_FLAG_HAS_MORE_INPUT) : 0u);

        const tinfl_status status = tinfl_decompress(
            mDecomp,
            curIn, &inBytes,
            mDict, mDict + mDictOfs, &outBytes,
            flags);

        curIn += inBytes;
        availIn -= inBytes;

        if (outBytes > 0)
        {
            mTotalOut += outBytes;
            if (onOut && !onOut(mDict + mDictOfs, outBytes))
                return fail("inflate output failed");
            mDictOfs = (mDictOfs + outBytes) & (TINFL_LZ_DICT_SIZE - 1u);
        }

        if (status == TINFL_STATUS_DONE)
        {
            if (availIn > 0)
                return fail("trailing data after zlib stream");
            mState = EState::Done;
            return true;
        }
        if (status == TINFL_STATUS_HAS_MORE_OUTPUT)
        {
            continue;
        }
        if (status == TINFL_STATUS_NEEDS_MORE_INPUT)
        {
            if (!hasMoreInput)
                return fail("truncated compressed stream");
            return true;
        }
        if (status == TINFL_STATUS_ADLER32_MISMATCH)
            return fail("zlib checksum mismatch");
        return fail(hasMoreInput ? "invalid compressed data" : "truncated compressed stream");
    }
}

bool CInflateStream::feed(const uint8_t *in, size_t inSize, const OutputFn &onOut)
{
    if (mDecomp == nullptr || mDict == nullptr || mState == EState::Idle || mState == EState::Error)
        return fail("inflate not ready");
    if (inSize == 0)
        return true;
    if (in == nullptr)
        return fail("null input");

    mTotalIn += inSize;
    const uint8_t *cur = in;
    size_t rem = inSize;

    while (rem > 0)
    {
        switch (mState)
        {
        case EState::Detect:
        {
            mHdrBuf[mHdrPos++] = *cur++;
            --rem;
            if (mHdrPos < 2)
                break;

            if (!isZlibHeader(mHdrBuf[0], mHdrBuf[1]))
                return fail("unsupported compressed header");

            mState = EState::Inflate;
            const uint8_t *hdrPtr = mHdrBuf;
            size_t hdrRem = 2;
            if (!pumpInflate(hdrPtr, hdrRem, true, onOut))
                return false;
            break;
        }
        case EState::Inflate:
        {
            if (!pumpInflate(cur, rem, true, onOut))
                return false;
            break;
        }
        case EState::Done:
            return fail("trailing data after compressed stream");
        default:
            return fail("invalid inflate state");
        }
    }
    return true;
}

bool CInflateStream::finish(const OutputFn &onOut)
{
    if (mState == EState::Done)
        return true;
    if (mDecomp == nullptr || mDict == nullptr || mState == EState::Error)
        return fail("inflate not ready");
    if (mState == EState::Inflate)
    {
        const uint8_t *empty = nullptr;
        size_t zero = 0;
        if (!pumpInflate(empty, zero, false, onOut))
            return false;
    }
    if (mState != EState::Done)
        return fail("incomplete compressed stream");
    return true;
}
