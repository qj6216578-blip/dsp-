#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace remotejsfx {
namespace codec {

// Bit-exact byte shuffle: groups byte lane k across all elements together.
// Great for IEEE-754 float/double where exponents and high mantissa bytes correlate strongly.
inline void byteShuffle(const uint8_t* src, uint8_t* dst, size_t totalBytes, size_t elemSize)
{
    if (elemSize <= 1 || totalBytes < elemSize)
    {
        std::memcpy(dst, src, totalBytes);
        return;
    }
    const size_t count = totalBytes / elemSize;
    for (size_t lane = 0; lane < elemSize; ++lane)
    {
        uint8_t* out = dst + lane * count;
        for (size_t i = 0; i < count; ++i)
            out[i] = src[i * elemSize + lane];
    }
    const size_t rem = totalBytes % elemSize;
    if (rem > 0)
        std::memcpy(dst + count * elemSize, src + count * elemSize, rem);
}

inline void byteUnshuffle(const uint8_t* src, uint8_t* dst, size_t totalBytes, size_t elemSize)
{
    if (elemSize <= 1 || totalBytes < elemSize)
    {
        std::memcpy(dst, src, totalBytes);
        return;
    }
    const size_t count = totalBytes / elemSize;
    for (size_t lane = 0; lane < elemSize; ++lane)
    {
        const uint8_t* in = src + lane * count;
        for (size_t i = 0; i < count; ++i)
            dst[i * elemSize + lane] = in[i];
    }
    const size_t rem = totalBytes % elemSize;
    if (rem > 0)
        std::memcpy(dst + count * elemSize, src + count * elemSize, rem);
}

// Fast PackBits-style RLE encoder/decoder with 4-byte little-endian uncompressed size prefix.
// Header format: [uint32_t origSize][encoded bytes...]
// Control byte c:
//   c < 128 : literal run of (c + 1) bytes
//   c >= 128: repeat next byte (c - 128 + 3) times (runs of 3..130)
inline bool compressBitExact(const uint8_t* src, size_t srcLen, size_t elemSize, std::vector<uint8_t>& out)
{
    if (srcLen < 64) return false;
    std::vector<uint8_t> shuf(srcLen);
    byteShuffle(src, shuf.data(), srcLen, elemSize);

    out.clear();
    out.reserve(srcLen + 16);
    const uint32_t orig = static_cast<uint32_t>(srcLen);
    out.push_back(static_cast<uint8_t>(orig & 0xFF));
    out.push_back(static_cast<uint8_t>((orig >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((orig >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((orig >> 24) & 0xFF));

    size_t i = 0;
    while (i < srcLen)
    {
        // Check for repeat run >= 3
        size_t run = 1;
        while (i + run < srcLen && run < 130 && shuf[i + run] == shuf[i])
            ++run;

        if (run >= 3)
        {
            out.push_back(static_cast<uint8_t>(128 + (run - 3)));
            out.push_back(shuf[i]);
            i += run;
        }
        else
        {
            size_t litStart = i;
            size_t litLen = 0;
            while (i < srcLen && litLen < 128)
            {
                if (i + 2 < srcLen && shuf[i] == shuf[i + 1] && shuf[i] == shuf[i + 2])
                    break;
                ++i;
                ++litLen;
            }
            out.push_back(static_cast<uint8_t>(litLen - 1));
            out.insert(out.end(), shuf.begin() + static_cast<ptrdiff_t>(litStart),
                       shuf.begin() + static_cast<ptrdiff_t>(litStart + litLen));
        }

        // Abort early if compression isn't saving space
        if (out.size() >= srcLen) return false;
    }
    return out.size() < srcLen;
}

inline bool decompressBitExact(const uint8_t* src, size_t srcLen, size_t elemSize, std::vector<uint8_t>& dst)
{
    if (srcLen < 4) return false;
    const uint32_t orig = static_cast<uint32_t>(src[0])
                        | (static_cast<uint32_t>(src[1]) << 8)
                        | (static_cast<uint32_t>(src[2]) << 16)
                        | (static_cast<uint32_t>(src[3]) << 24);
    if (orig == 0 || orig > 8 * 1024 * 1024) return false;

    std::vector<uint8_t> shuf;
    shuf.reserve(orig);
    size_t i = 4;
    while (i < srcLen && shuf.size() < orig)
    {
        uint8_t ctrl = src[i++];
        if (ctrl < 128)
        {
            size_t n = static_cast<size_t>(ctrl) + 1;
            if (i + n > srcLen || shuf.size() + n > orig) return false;
            shuf.insert(shuf.end(), src + i, src + i + n);
            i += n;
        }
        else
        {
            size_t n = static_cast<size_t>(ctrl - 128) + 3;
            if (i >= srcLen || shuf.size() + n > orig) return false;
            uint8_t val = src[i++];
            shuf.insert(shuf.end(), n, val);
        }
    }
    if (shuf.size() != orig) return false;

    dst.resize(orig);
    byteUnshuffle(shuf.data(), dst.data(), orig, elemSize);
    return true;
}

} // namespace codec
} // namespace remotejsfx
