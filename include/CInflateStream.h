/*!
    \file
    \brief Streaming zlib decompressor backed by ESP32 ROM miniz (PSRAM buffers).
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

struct tinfl_decompressor_tag;

/// @brief Streaming RFC 1950 (zlib) decompressor.
///
/// Allocates tinfl_decompressor (~11 KB) and its 32 KB circular LZ dictionary
/// in PSRAM when available (falling back to default heap), keeping task stack
/// usage minimal (<256 bytes).
class CInflateStream
{
public:
    using OutputFn = std::function<bool(const uint8_t *data, size_t size)>;

    static bool isZlibHeader(uint8_t b0, uint8_t b1);
    static bool isCompressedHeader(uint8_t b0, uint8_t b1);

    CInflateStream() = default;
    ~CInflateStream();
    CInflateStream(const CInflateStream &) = delete;
    CInflateStream &operator=(const CInflateStream &) = delete;

    /// @brief Allocate buffers and prepare a new decompression session.
    bool begin();

    /// @brief Release buffers and reset all session state.
    void reset();

    /// @brief Feed compressed bytes; invokes onOut for each unpacked chunk.
    bool feed(const uint8_t *in, size_t inSize, const OutputFn &onOut);

    /// @brief Finalize stream and verify EOF + Adler-32 checksum.
    bool finish(const OutputFn &onOut);

    bool isActive() const { return mDecomp != nullptr; }
    bool isDone() const { return mState == EState::Done; }
    size_t totalIn() const { return mTotalIn; }
    size_t totalOut() const { return mTotalOut; }
    const char *error() const { return mError; }

private:
    enum class EState : uint8_t
    {
        Idle = 0,
        Detect,
        Inflate,
        Done,
        Error
    };

    bool fail(const char *msg);
    bool pumpInflate(const uint8_t *&curIn, size_t &availIn, bool hasMoreInput, const OutputFn &onOut);

    tinfl_decompressor_tag *mDecomp = nullptr;
    uint8_t *mDict = nullptr;
    size_t mDictOfs = 0;
    size_t mTotalIn = 0;
    size_t mTotalOut = 0;
    EState mState = EState::Idle;
    uint8_t mHdrBuf[2] = {};
    uint8_t mHdrPos = 0;
    const char *mError = "";
};
