#pragma once

// Minimal host-side RFC 1950 (zlib) + RFC 1951 (deflate) implementation of
// ESP-IDF ROM miniz's tinfl_decompress() API for host unit tests.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

using mz_uint8 = uint8_t;
using mz_uint32 = uint32_t;

#define TINFL_LZ_DICT_SIZE 32768

enum
{
    TINFL_FLAG_PARSE_ZLIB_HEADER = 1,
    TINFL_FLAG_HAS_MORE_INPUT = 2,
    TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF = 4,
    TINFL_FLAG_COMPUTE_ADLER32 = 8
};

typedef enum
{
    TINFL_STATUS_BAD_PARAM = -3,
    TINFL_STATUS_ADLER32_MISMATCH = -2,
    TINFL_STATUS_FAILED = -1,
    TINFL_STATUS_DONE = 0,
    TINFL_STATUS_NEEDS_MORE_INPUT = 1,
    TINFL_STATUS_HAS_MORE_OUTPUT = 2
} tinfl_status;

struct tinfl_decompressor_tag
{
    uint32_t m_state;
    // Buffered input bytes for simple streaming host emulation
    uint8_t m_in[65536];
    size_t m_inLen;
    size_t m_outEmitted;
    uint8_t m_out[65536];
    size_t m_outLen;
    int m_done;
    tinfl_status m_finalStatus;
    size_t m_consumed;
};

typedef struct tinfl_decompressor_tag tinfl_decompressor;

inline void tinfl_init(tinfl_decompressor *r)
{
    std::memset(r, 0, sizeof(*r));
}

namespace host_tinfl
{
struct BitReader
{
    const uint8_t *buf;
    size_t len;
    size_t pos = 0;
    uint32_t bits = 0;
    int nbits = 0;

    bool ensure(int n)
    {
        while (nbits < n)
        {
            if (pos >= len)
                return false;
            bits |= static_cast<uint32_t>(buf[pos++]) << nbits;
            nbits += 8;
        }
        return true;
    }
    bool readBits(int n, uint32_t &val)
    {
        if (!ensure(n))
            return false;
        val = bits & ((1u << n) - 1u);
        bits >>= n;
        nbits -= n;
        return true;
    }
    void alignByte()
    {
        const int drop = nbits & 7;
        bits >>= drop;
        nbits -= drop;
    }
    bool readAlignedBytes(uint8_t *dst, size_t n)
    {
        alignByte();
        for (size_t i = 0; i < n; ++i)
        {
            uint32_t v = 0;
            if (!readBits(8, v))
                return false;
            dst[i] = static_cast<uint8_t>(v);
        }
        return true;
    }
};

struct Huff
{
    int count[16] = {};
    int symbol[320] = {};
    int maxLen = 0;

    bool build(const uint8_t *lengths, int numSyms)
    {
        std::memset(count, 0, sizeof(count));
        maxLen = 0;
        for (int i = 0; i < numSyms; ++i)
        {
            if (lengths[i] > 15)
                return false;
            count[lengths[i]]++;
            if (lengths[i] > maxLen)
                maxLen = lengths[i];
        }
        int offs[16] = {};
        int sum = 0;
        for (int len = 1; len <= 15; ++len)
        {
            offs[len] = sum;
            sum += count[len];
        }
        for (int i = 0; i < numSyms; ++i)
        {
            if (lengths[i] != 0)
                symbol[offs[lengths[i]]++] = i;
        }
        return true;
    }

    int decode(BitReader &br, int &sym) const
    {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= 15; ++len)
        {
            uint32_t b = 0;
            if (!br.readBits(1, b))
                return 0; // need more input
            code |= static_cast<int>(b);
            const int c = count[len];
            if (code - c < first)
            {
                sym = symbol[index + (code - first)];
                return 1;
            }
            index += c;
            first = (first + c) << 1;
            code <<= 1;
        }
        return -1; // invalid code
    }
};

inline uint32_t adler32(const uint8_t *data, size_t len)
{
    uint32_t s1 = 1, s2 = 0;
    for (size_t i = 0; i < len; ++i)
    {
        s1 = (s1 + data[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

// Returns: 1 = DONE, 0 = NEEDS_MORE_INPUT, -1 = FAILED, -2 = ADLER32_MISMATCH
inline int tryInflate(const uint8_t *in, size_t inLen, bool parseZlib, bool checkAdler32,
                      uint8_t *out, size_t outCap, size_t &outLen, size_t &consumed)
{
    outLen = 0;
    consumed = 0;
    size_t start = 0;
    if (parseZlib)
    {
        if (inLen < 2)
            return 0;
        const uint8_t cmf = in[0], flg = in[1];
        if ((cmf & 0x0F) != 8 || (cmf >> 4) > 7 || (flg & 0x20) != 0 || (((cmf << 8) | flg) % 31) != 0)
            return -1;
        start = 2;
    }

    BitReader br{in + start, inLen - start};
    static constexpr uint16_t kLenBase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static constexpr uint8_t kLenExtra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static constexpr uint16_t kDistBase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static constexpr uint8_t kDistExtra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static constexpr uint8_t kClOrder[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

    uint32_t bfinal = 0;
    do
    {
        uint32_t btype = 0;
        if (!br.readBits(1, bfinal) || !br.readBits(2, btype))
            return 0;
        if (btype == 3)
            return -1;
        if (btype == 0)
        {
            uint8_t hdr[4];
            if (!br.readAlignedBytes(hdr, 4))
                return 0;
            const uint16_t len = static_cast<uint16_t>(hdr[0] | (hdr[1] << 8));
            const uint16_t nlen = static_cast<uint16_t>(hdr[2] | (hdr[3] << 8));
            if ((len ^ 0xFFFFu) != nlen)
                return -1;
            if (outLen + len > outCap)
                return -1;
            if (!br.readAlignedBytes(out + outLen, len))
                return 0;
            outLen += len;
        }
        else
        {
            Huff litLen, dist;
            if (btype == 1)
            {
                uint8_t ll[288], dl[32];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                litLen.build(ll, 288);
                dist.build(dl, 32);
            }
            else
            {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.readBits(5, hlit) || !br.readBits(5, hdist) || !br.readBits(4, hclen))
                    return 0;
                hlit += 257;
                hdist += 1;
                hclen += 4;
                if (hlit > 286 || hdist > 30)
                    return -1;
                uint8_t clLens[19] = {};
                for (uint32_t i = 0; i < hclen; ++i)
                {
                    uint32_t v = 0;
                    if (!br.readBits(3, v))
                        return 0;
                    clLens[kClOrder[i]] = static_cast<uint8_t>(v);
                }
                Huff clHuff;
                if (!clHuff.build(clLens, 19))
                    return -1;
                uint8_t lengths[320] = {};
                const uint32_t total = hlit + hdist;
                uint32_t idx = 0;
                while (idx < total)
                {
                    int sym = 0;
                    const int rc = clHuff.decode(br, sym);
                    if (rc <= 0)
                        return rc;
                    if (sym < 16)
                    {
                        lengths[idx++] = static_cast<uint8_t>(sym);
                    }
                    else
                    {
                        uint32_t rep = 0;
                        uint8_t val = 0;
                        if (sym == 16)
                        {
                            if (idx == 0)
                                return -1;
                            if (!br.readBits(2, rep))
                                return 0;
                            rep += 3;
                            val = lengths[idx - 1];
                        }
                        else if (sym == 17)
                        {
                            if (!br.readBits(3, rep))
                                return 0;
                            rep += 3;
                        }
                        else
                        {
                            if (!br.readBits(7, rep))
                                return 0;
                            rep += 11;
                        }
                        if (idx + rep > total)
                            return -1;
                        for (uint32_t k = 0; k < rep; ++k)
                            lengths[idx++] = val;
                    }
                }
                if (!litLen.build(lengths, static_cast<int>(hlit)) ||
                    !dist.build(lengths + hlit, static_cast<int>(hdist)))
                    return -1;
            }

            for (;;)
            {
                int sym = 0;
                const int rc = litLen.decode(br, sym);
                if (rc <= 0)
                    return rc;
                if (sym < 256)
                {
                    if (outLen >= outCap)
                        return -1;
                    out[outLen++] = static_cast<uint8_t>(sym);
                }
                else if (sym == 256)
                {
                    break;
                }
                else
                {
                    const int lIdx = sym - 257;
                    if (lIdx < 0 || lIdx >= 29)
                        return -1;
                    uint32_t extra = 0;
                    if (kLenExtra[lIdx] > 0 && !br.readBits(kLenExtra[lIdx], extra))
                        return 0;
                    const size_t length = kLenBase[lIdx] + extra;
                    int dSym = 0;
                    const int drc = dist.decode(br, dSym);
                    if (drc <= 0)
                        return drc;
                    if (dSym < 0 || dSym >= 30)
                        return -1;
                    uint32_t dExtra = 0;
                    if (kDistExtra[dSym] > 0 && !br.readBits(kDistExtra[dSym], dExtra))
                        return 0;
                    const size_t distance = kDistBase[dSym] + dExtra;
                    if (distance == 0 || distance > outLen || outLen + length > outCap)
                        return -1;
                    for (size_t k = 0; k < length; ++k)
                        out[outLen + k] = out[outLen - distance + k];
                    outLen += length;
                }
            }
        }
    } while (!bfinal);

    br.alignByte();
    size_t used = start + br.pos - static_cast<size_t>(br.nbits / 8);
    if (parseZlib)
    {
        if (used + 4 > inLen)
            return 0;
        const uint32_t expected = (static_cast<uint32_t>(in[used]) << 24) |
                                  (static_cast<uint32_t>(in[used + 1]) << 16) |
                                  (static_cast<uint32_t>(in[used + 2]) << 8) |
                                  static_cast<uint32_t>(in[used + 3]);
        used += 4;
        consumed = used;
        if (checkAdler32 && expected != adler32(out, outLen))
            return -2;
    }
    else
    {
        consumed = used;
    }
    return 1;
}
} // namespace host_tinfl

inline tinfl_status tinfl_decompress(tinfl_decompressor *r,
                                     const mz_uint8 *pIn_buf_next, size_t *pIn_buf_size,
                                     mz_uint8 * /*pOut_buf_start*/, mz_uint8 *pOut_buf_next, size_t *pOut_buf_size,
                                     const mz_uint32 decomp_flags)
{
    const size_t inAvail = *pIn_buf_size;
    const size_t outCap = *pOut_buf_size;
    *pIn_buf_size = 0;
    *pOut_buf_size = 0;
    if (r == nullptr)
        return TINFL_STATUS_BAD_PARAM;

    if (!r->m_done)
    {
        if (inAvail > 0)
        {
            if (r->m_inLen + inAvail > sizeof(r->m_in))
                return TINFL_STATUS_FAILED;
            std::memcpy(r->m_in + r->m_inLen, pIn_buf_next, inAvail);
            const size_t prevLen = r->m_inLen;
            r->m_inLen += inAvail;
            size_t outLen = 0, consumed = 0;
            const int rc = host_tinfl::tryInflate(
                r->m_in, r->m_inLen,
                (decomp_flags & TINFL_FLAG_PARSE_ZLIB_HEADER) != 0,
                (decomp_flags & TINFL_FLAG_COMPUTE_ADLER32) != 0,
                r->m_out, sizeof(r->m_out), outLen, consumed);
            if (rc == 0)
            {
                *pIn_buf_size = inAvail;
                return TINFL_STATUS_NEEDS_MORE_INPUT;
            }
            if (rc == -2)
            {
                *pIn_buf_size = (consumed >= prevLen) ? (consumed - prevLen) : inAvail;
                return TINFL_STATUS_ADLER32_MISMATCH;
            }
            if (rc < 0)
            {
                *pIn_buf_size = inAvail;
                return TINFL_STATUS_FAILED;
            }
            // rc == 1: DONE! Report exact bytes consumed from this call.
            *pIn_buf_size = (consumed >= prevLen) ? (consumed - prevLen) : 0;
            r->m_outLen = outLen;
            r->m_done = 1;
            r->m_finalStatus = TINFL_STATUS_DONE;
        }
        else
        {
            return ((decomp_flags & TINFL_FLAG_HAS_MORE_INPUT) != 0)
                       ? TINFL_STATUS_NEEDS_MORE_INPUT
                       : TINFL_STATUS_FAILED;
        }
    }

    const size_t remOut = r->m_outLen - r->m_outEmitted;
    const size_t take = (remOut < outCap) ? remOut : outCap;
    if (take > 0)
    {
        std::memcpy(pOut_buf_next, r->m_out + r->m_outEmitted, take);
        r->m_outEmitted += take;
        *pOut_buf_size = take;
    }
    return (r->m_outEmitted < r->m_outLen) ? TINFL_STATUS_HAS_MORE_OUTPUT : r->m_finalStatus;
}
