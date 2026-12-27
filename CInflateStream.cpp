/*!
    \file
    \brief Streaming zlib/gzip decompressor backed by ESP32 ROM miniz (PSRAM buffers).
*/

#include "CInflateStream.h"
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "miniz.h"
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#endif

#include <cstring>

static const char *TAG = "inflate";

namespace
{
constexpr uint8_t kGzipFlagHcrc = 0x02;
constexpr uint8_t kGzipFlagExtra = 0x04;
constexpr uint8_t kGzipFlagName = 0x08;
constexpr uint8_t kGzipFlagComment = 0x10;
constexpr uint8_t kGzipFlagReserved = 0xE0;

void *allocBuffer(size_t size)
{
#if defined(CONFIG_DATAFORMAT_BUFFERS_INPSRAM) || defined(CONFIG_SPIRAM)
    if (void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM))
        return p;
#endif
    return heap_caps_malloc(size, MALLOC_CAP_DEFAULT);
}

uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t len)
{
#ifdef ESP_PLATFORM
    return esp_rom_crc32_le(crc, data, static_cast<uint32_t>(len));
#else
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i)
    {
        c ^= data[i];
        for (int b = 0; b < 8; ++b)
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
    }
    return ~c;
#endif
}

uint32_t readLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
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

bool CInflateStream::isGzipHeader(uint8_t b0, uint8_t b1)
{
    return (b0 == 0x1Fu) && (b1 == 0x8Bu);
}

bool CInflateStream::isCompressedHeader(uint8_t b0, uint8_t b1)
{
    return isGzipHeader(b0, b1) || isZlibHeader(b0, b1);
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
    mCrc32 = 0;
    mRequestedFormat = EFormat::Auto;
    mFormat = EFormat::Auto;
    mState = EState::Idle;
    mGzipFlags = 0;
    mHdrPos = 0;
    mSkipBytes = 0;
    mError = "";
}

bool CInflateStream::fail(const char *msg)
{
    mError = (msg != nullptr) ? msg : "inflate error";
    mState = EState::Error;
    ESP_LOGE(TAG, "%s", mError);
    return false;
}

bool CInflateStream::begin(EFormat format)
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
    mRequestedFormat = format;
    mFormat = format;
    mState = EState::Detect;
    return true;
}

void CInflateStream::advanceGzipHeader(uint8_t completedBit)
{
    // Order defined by RFC 1952: FEXTRA -> FNAME -> FCOMMENT -> FHCRC -> deflate payload
    if (completedBit < kGzipFlagExtra && (mGzipFlags & kGzipFlagExtra) != 0)
    {
        mHdrPos = 0;
        mState = EState::GzipExtraLen;
    }
    else if (completedBit < kGzipFlagName && (mGzipFlags & kGzipFlagName) != 0)
    {
        mState = EState::GzipName;
    }
    else if (completedBit < kGzipFlagComment && (mGzipFlags & kGzipFlagComment) != 0)
    {
        mState = EState::GzipComment;
    }
    else if (completedBit != 0xFF && (mGzipFlags & kGzipFlagHcrc) != 0)
    {
        mSkipBytes = 2;
        mState = EState::GzipHcrc;
    }
    else
    {
        mState = EState::Inflate;
    }
}

bool CInflateStream::pumpInflate(const uint8_t *&curIn, size_t &availIn, bool hasMoreInput, const OutputFn &onOut)
{
    for (;;)
    {
        size_t inBytes = availIn;
        size_t outBytes = TINFL_LZ_DICT_SIZE - mDictOfs;
        const mz_uint32 flags =
            ((mFormat == EFormat::Zlib)
                 ? static_cast<mz_uint32>(TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_COMPUTE_ADLER32)
                 : 0u) |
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
            if (mFormat == EFormat::Gzip)
                mCrc32 = crc32Update(mCrc32, mDict + mDictOfs, outBytes);
            mTotalOut += outBytes;
            if (onOut && !onOut(mDict + mDictOfs, outBytes))
                return fail("inflate output failed");
            mDictOfs = (mDictOfs + outBytes) & (TINFL_LZ_DICT_SIZE - 1u);
        }

        if (status == TINFL_STATUS_DONE)
        {
            if (mFormat == EFormat::Zlib)
            {
                if (availIn > 0)
                    return fail("trailing data after zlib stream");
                mState = EState::Done;
            }
            else
            {
                mHdrPos = 0;
                mState = EState::GzipTrailer;
            }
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

            const bool gzip = isGzipHeader(mHdrBuf[0], mHdrBuf[1]);
            const bool zlib = isZlibHeader(mHdrBuf[0], mHdrBuf[1]);
            if (mRequestedFormat == EFormat::Gzip)
            {
                if (!gzip)
                    return fail("invalid gzip header");
                mFormat = EFormat::Gzip;
                mState = EState::GzipHeader;
            }
            else if (mRequestedFormat == EFormat::Zlib)
            {
                if (!zlib)
                    return fail("invalid zlib header");
                mFormat = EFormat::Zlib;
                mState = EState::Inflate;
            }
            else if (gzip)
            {
                mFormat = EFormat::Gzip;
                mState = EState::GzipHeader;
            }
            else if (zlib)
            {
                mFormat = EFormat::Zlib;
                mState = EState::Inflate;
            }
            else
            {
                return fail("unsupported compressed header");
            }

            if (mFormat == EFormat::Zlib)
            {
                const uint8_t *hdrPtr = mHdrBuf;
                size_t hdrRem = 2;
                if (!pumpInflate(hdrPtr, hdrRem, true, onOut))
                    return false;
            }
            break;
        }
        case EState::GzipHeader:
        {
            mHdrBuf[mHdrPos++] = *cur++;
            --rem;
            if (mHdrPos < 10)
                break;
            if (mHdrBuf[2] != 8u) // CM must be deflate
                return fail("unsupported gzip method");
            if ((mHdrBuf[3] & kGzipFlagReserved) != 0u)
                return fail("invalid gzip flags");
            mGzipFlags = mHdrBuf[3];
            advanceGzipHeader(0);
            break;
        }
        case EState::GzipExtraLen:
        {
            mHdrBuf[mHdrPos++] = *cur++;
            --rem;
            if (mHdrPos == 2)
            {
                mSkipBytes = static_cast<uint16_t>(mHdrBuf[0] | (static_cast<uint16_t>(mHdrBuf[1]) << 8));
                if (mSkipBytes > 0)
                    mState = EState::GzipExtraData;
                else
                    advanceGzipHeader(kGzipFlagExtra);
            }
            break;
        }
        case EState::GzipExtraData:
        {
            const size_t skip = (rem < mSkipBytes) ? rem : mSkipBytes;
            cur += skip;
            rem -= skip;
            mSkipBytes = static_cast<uint16_t>(mSkipBytes - skip);
            if (mSkipBytes == 0)
                advanceGzipHeader(kGzipFlagExtra);
            break;
        }
        case EState::GzipName:
        {
            const uint8_t c = *cur++;
            --rem;
            if (c == 0u)
                advanceGzipHeader(kGzipFlagName);
            break;
        }
        case EState::GzipComment:
        {
            const uint8_t c = *cur++;
            --rem;
            if (c == 0u)
                advanceGzipHeader(kGzipFlagComment);
            break;
        }
        case EState::GzipHcrc:
        {
            const size_t skip = (rem < mSkipBytes) ? rem : mSkipBytes;
            cur += skip;
            rem -= skip;
            mSkipBytes = static_cast<uint16_t>(mSkipBytes - skip);
            if (mSkipBytes == 0)
                advanceGzipHeader(0xFF);
            break;
        }
        case EState::Inflate:
        {
            if (!pumpInflate(cur, rem, true, onOut))
                return false;
            break;
        }
        case EState::GzipTrailer:
        {
            mHdrBuf[mHdrPos++] = *cur++;
            --rem;
            if (mHdrPos == 8)
            {
                const uint32_t expectedCrc = readLe32(&mHdrBuf[0]);
                const uint32_t expectedSize = readLe32(&mHdrBuf[4]);
                if (expectedCrc != mCrc32)
                    return fail("gzip crc mismatch");
                if (expectedSize != static_cast<uint32_t>(mTotalOut))
                    return fail("gzip size mismatch");
                mState = EState::Done;
                if (rem > 0)
                    return fail("trailing data after gzip stream");
            }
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
