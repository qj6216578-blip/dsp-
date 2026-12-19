#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#if defined(RJFX_HAS_WAVPACK) && RJFX_HAS_WAVPACK
#include "wavpack.h"
#endif

#if defined(RJFX_HAS_OPUS) && RJFX_HAS_OPUS
#include <opus.h>
#endif

namespace remotejsfx {
namespace audio_codec {

// =============================================================================
// 1. WavPack PURE LOSSLESS 32-bit float block codec (NEVER hybrid mode)
//    - Bit-exact (-inf dB residual).
//    - Auto-returns false if encoded bytes >= raw bytes (caller falls back to raw).
// =============================================================================
#if defined(RJFX_HAS_WAVPACK) && RJFX_HAS_WAVPACK
namespace detail {
struct WvWriteCtx {
    std::vector<uint8_t>* out = nullptr;
    size_t maxBytes = 0;
    bool overflow = false;
};

inline int wvWriteBlock(void* id, void* data, int32_t bcount)
{
    auto* ctx = static_cast<WvWriteCtx*>(id);
    if (!ctx || !ctx->out || bcount <= 0) return 1;
    if (ctx->out->size() + static_cast<size_t>(bcount) >= ctx->maxBytes)
    {
        ctx->overflow = true;
        return 0;
    }
    const auto* p = static_cast<const uint8_t*>(data);
    ctx->out->insert(ctx->out->end(), p, p + bcount);
    return 1;
}

struct WvReadCtx {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

inline int32_t wvReadBytes(void* id, void* dst, int32_t bcount)
{
    auto* ctx = static_cast<WvReadCtx*>(id);
    if (!ctx || bcount <= 0 || ctx->pos >= ctx->size) return 0;
    const size_t n = std::min(static_cast<size_t>(bcount), ctx->size - ctx->pos);
    std::memcpy(dst, ctx->data + ctx->pos, n);
    ctx->pos += n;
    return static_cast<int32_t>(n);
}

inline int64_t wvGetPos(void* id) { return static_cast<int64_t>(static_cast<WvReadCtx*>(id)->pos); }
inline int wvSetPosAbs(void* id, int64_t pos)
{
    auto* ctx = static_cast<WvReadCtx*>(id);
    if (pos < 0 || static_cast<size_t>(pos) > ctx->size) return -1;
    ctx->pos = static_cast<size_t>(pos);
    return 0;
}
inline int wvSetPosRel(void* id, int64_t delta, int mode)
{
    auto* ctx = static_cast<WvReadCtx*>(id);
    int64_t base = 0;
    if (mode == 1) base = static_cast<int64_t>(ctx->pos);
    else if (mode == 2) base = static_cast<int64_t>(ctx->size);
    return wvSetPosAbs(id, base + delta);
}
inline int wvPushBack(void* id, int c)
{
    auto* ctx = static_cast<WvReadCtx*>(id);
    if (ctx->pos == 0) return -1;
    ctx->pos -= 1;
    return c & 0xFF;
}
inline int64_t wvGetLength(void* id) { return static_cast<int64_t>(static_cast<WvReadCtx*>(id)->size); }
inline int wvCanSeek(void*) { return 1; }
inline int wvTruncateHere(void*) { return 0; }
inline int wvClose(void*) { return 0; }
} // namespace detail
#endif

inline bool encodeWavPackLossless32f(const float* interleaved, int numSamples, int numChannels,
                                     int sampleRate, std::vector<uint8_t>& out)
{
#if defined(RJFX_HAS_WAVPACK) && RJFX_HAS_WAVPACK
    if (!interleaved || numSamples < 64 || numChannels <= 0 || numChannels > 4) return false;
    const size_t rawBytes = static_cast<size_t>(numSamples) * static_cast<size_t>(numChannels) * sizeof(float);

    out.clear();
    out.reserve(rawBytes);

    detail::WvWriteCtx wctx;
    wctx.out = &out;
    wctx.maxBytes = rawBytes;

    WavpackContext* ctx = WavpackOpenFileOutput(detail::wvWriteBlock, &wctx, nullptr);
    if (!ctx) return false;

    WavpackConfig cfg{};
    cfg.bytes_per_sample = 4;
    cfg.bits_per_sample = 32;
    cfg.channel_mask = (numChannels == 1) ? 0x4 : ((numChannels == 2) ? 0x3 : 0x33);
    cfg.num_channels = numChannels;
    cfg.sample_rate = (sampleRate > 0) ? sampleRate : 48000;
    cfg.float_norm_exp = 127; // IEEE-754 32-bit float (+/-1.0)
    cfg.flags = CONFIG_FAST_FLAG; // Pure lossless fast mode — NEVER CONFIG_HYBRID_FLAG!
    cfg.block_samples = numSamples;

    if (!WavpackSetConfiguration64(ctx, &cfg, static_cast<int64_t>(numSamples), nullptr) ||
        !WavpackPackInit(ctx))
    {
        WavpackCloseFile(ctx);
        out.clear();
        return false;
    }

    const size_t totalFloats = static_cast<size_t>(numSamples) * static_cast<size_t>(numChannels);
    thread_local std::vector<int32_t> bitBuf;
    if (bitBuf.size() < totalFloats) bitBuf.resize(totalFloats);
    std::memcpy(bitBuf.data(), interleaved, rawBytes);

    const int ok1 = WavpackPackSamples(ctx, bitBuf.data(), static_cast<uint32_t>(numSamples));
    const int ok2 = ok1 ? WavpackFlushSamples(ctx) : 0;
    WavpackCloseFile(ctx);

    if (!ok1 || !ok2 || wctx.overflow || out.empty() || out.size() >= rawBytes)
    {
        out.clear();
        return false;
    }
    return true;
#else
    (void)interleaved; (void)numSamples; (void)numChannels; (void)sampleRate; (void)out;
    return false;
#endif
}

inline bool decodeWavPackLossless32f(const uint8_t* src, size_t srcLen, int expectedSamples, int expectedChannels,
                                     std::vector<uint8_t>& dstBytes)
{
#if defined(RJFX_HAS_WAVPACK) && RJFX_HAS_WAVPACK
    if (!src || srcLen < 16 || expectedSamples <= 0 || expectedChannels <= 0 || expectedChannels > 4) return false;

    detail::WvReadCtx rctx{ src, srcLen, 0 };
    WavpackStreamReader64 reader{};
    reader.read_bytes = detail::wvReadBytes;
    reader.get_pos = detail::wvGetPos;
    reader.set_pos_abs = detail::wvSetPosAbs;
    reader.set_pos_rel = detail::wvSetPosRel;
    reader.push_back_byte = detail::wvPushBack;
    reader.get_length = detail::wvGetLength;
    reader.can_seek = detail::wvCanSeek;
    reader.truncate_here = detail::wvTruncateHere;
    reader.close = detail::wvClose;

    char err[80] = {};
    WavpackContext* ctx = WavpackOpenFileInputEx64(&reader, &rctx, nullptr, err, 0, 0);
    if (!ctx) return false;

    const int ch = WavpackGetNumChannels(ctx);
    const size_t totalFloats = static_cast<size_t>(expectedSamples) * static_cast<size_t>(expectedChannels);
    dstBytes.resize(totalFloats * sizeof(float));

    if (ch == expectedChannels)
    {
        thread_local std::vector<int32_t> tmp;
        if (tmp.size() < totalFloats) tmp.resize(totalFloats);
        const uint32_t got = WavpackUnpackSamples(ctx, tmp.data(), static_cast<uint32_t>(expectedSamples));
        WavpackCloseFile(ctx);
        if (got != static_cast<uint32_t>(expectedSamples)) return false;
        std::memcpy(dstBytes.data(), tmp.data(), totalFloats * sizeof(float));
        return true;
    }
    WavpackCloseFile(ctx);
    return false;
#else
    (void)src; (void)srcLen; (void)expectedSamples; (void)expectedChannels; (void)dstBytes;
    return false;
#endif
}

// =============================================================================
// 2. Opus ULTRA-LOW-LATENCY (OPUS_APPLICATION_RESTRICTED_LOWDELAY)
//    - 48 kHz stereo, 256-510 kbps (default 320 kbps), VBR/CVBR, complexity 2-4.
//    - Includes per-block float peak scaling guard for >0 dBFS tracks!
//    Wire format:
//      [float gainScale (4B)] [uint16 numFrames (2B)]
//      followed by numFrames x ([uint16 frameBytes (2B)] [opus packet...])
// =============================================================================
class OpusBlockCodec
{
public:
    OpusBlockCodec() = default;
    ~OpusBlockCodec() { reset(); }

    void reset()
    {
        std::lock_guard<std::mutex> lock(mutex_);
#if defined(RJFX_HAS_OPUS) && RJFX_HAS_OPUS
        if (enc_) { opus_encoder_destroy(enc_); enc_ = nullptr; }
        if (dec_) { opus_decoder_destroy(dec_); dec_ = nullptr; }
#endif
        curChannels_ = 0;
        curDecChannels_ = 0;
        curBitrate_ = 0;
        encFifo_.clear();
        decFifo_.clear();
    }

    // Continuous zero-padding-free Opus low-delay encoder (5ms = 240 samples @ 48kHz).
    // Uses a persistent sample FIFO across blocks so arbitrary DAW buffer sizes (e.g. 2048)
    // NEVER inject silence/zeros into Opus MDCT overlap state!
    bool encode(const float* interleaved, int numSamples, int numChannels,
                int sampleRate, int bitrateBps, std::vector<uint8_t>& out)
    {
#if defined(RJFX_HAS_OPUS) && RJFX_HAS_OPUS
        if (!interleaved || numSamples <= 0 || (numChannels != 1 && numChannels != 2)) return false;
        if (sampleRate != 48000) return false; // Strict 48kHz low-delay path

        constexpr int kFrameSamples = 240; // 5ms @ 48kHz (valid for RESTRICTED_LOWDELAY)
        bitrateBps = std::clamp(bitrateBps, 256000, 510000);
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enc_ || curChannels_ != numChannels || curBitrate_ != bitrateBps)
        {
            if (enc_) { opus_encoder_destroy(enc_); enc_ = nullptr; }
            int err = 0;
            enc_ = opus_encoder_create(48000, numChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
            if (!enc_ || err != OPUS_OK) { enc_ = nullptr; return false; }
            opus_encoder_ctl(enc_, OPUS_SET_BITRATE(bitrateBps));
            opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(1));
            opus_encoder_ctl(enc_, OPUS_SET_VBR(1));
            opus_encoder_ctl(enc_, OPUS_SET_VBR_CONSTRAINT(1));
            opus_encoder_ctl(enc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
            curChannels_ = numChannels;
            curBitrate_ = bitrateBps;
            // Pre-seed exactly 1 frame of leading silence? No — just clear FIFO cleanly.
            encFifo_.clear();
        }

        // Append sanitized samples directly into persistent FIFO (never zero-pad!)
        const size_t totalFloats = static_cast<size_t>(numSamples) * static_cast<size_t>(numChannels);
        const size_t oldSize = encFifo_.size();
        encFifo_.resize(oldSize + totalFloats);
        for (size_t i = 0; i < totalFloats; ++i)
        {
            const float s = interleaved[i];
            encFifo_[oldSize + i] = std::isfinite(s) ? s : 0.0f;
        }

        const size_t frameFloats = static_cast<size_t>(kFrameSamples * numChannels);
        const int numFrames = static_cast<int>(encFifo_.size() / frameFloats);
        if (numFrames <= 0 || numFrames > 32) return false;

        // Peak scaling guard across ONLY the frames we are about to emit
        const size_t consumeFloats = static_cast<size_t>(numFrames) * frameFloats;
        float peak = 0.0f;
        for (size_t i = 0; i < consumeFloats; ++i)
        {
            const float a = std::fabs(encFifo_[i]);
            if (a > peak) peak = a;
        }
        const float gainScale = (peak > 0.98f) ? (peak / 0.95f) : 1.0f;
        const float invScale = 1.0f / gainScale;

        out.clear();
        out.reserve(static_cast<size_t>(numFrames) * 600 + 16);
        out.resize(sizeof(float) + sizeof(uint16_t));
        std::memcpy(out.data(), &gainScale, sizeof(float));
        const uint16_t nf16 = static_cast<uint16_t>(numFrames);
        std::memcpy(out.data() + sizeof(float), &nf16, sizeof(uint16_t));

        if (frameIn_.size() < frameFloats) frameIn_.resize(frameFloats);
        uint8_t pktBuf[1500];
        for (int f = 0; f < numFrames; ++f)
        {
            const size_t base = static_cast<size_t>(f) * frameFloats;
            for (size_t i = 0; i < frameFloats; ++i)
                frameIn_[i] = encFifo_[base + i] * invScale;
            const int encoded = opus_encode_float(enc_, frameIn_.data(), kFrameSamples, pktBuf, sizeof(pktBuf));
            if (encoded <= 0 || encoded > 1500) return false;
            const uint16_t sz16 = static_cast<uint16_t>(encoded);
            out.push_back(static_cast<uint8_t>(sz16 & 0xFF));
            out.push_back(static_cast<uint8_t>((sz16 >> 8) & 0xFF));
            out.insert(out.end(), pktBuf, pktBuf + encoded);
        }
        // Erase emitted complete frames; leftover (< 5ms) carries seamlessly into the next block!
        encFifo_.erase(encFifo_.begin(), encFifo_.begin() + static_cast<std::ptrdiff_t>(consumeFloats));
        return true;
#else
        (void)interleaved; (void)numSamples; (void)numChannels; (void)sampleRate; (void)bitrateBps; (void)out;
        return false;
#endif
    }

    bool decode(const uint8_t* src, size_t srcLen, int expectedSamples, int numChannels,
                std::vector<uint8_t>& dstBytes)
    {
#if defined(RJFX_HAS_OPUS) && RJFX_HAS_OPUS
        if (!src || srcLen < sizeof(float) + sizeof(uint16_t) || expectedSamples <= 0 ||
            (numChannels != 1 && numChannels != 2))
            return false;

        constexpr int kFrameSamples = 240; // 5ms @ 48kHz
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dec_ || curDecChannels_ != numChannels)
        {
            if (dec_) { opus_decoder_destroy(dec_); dec_ = nullptr; }
            int err = 0;
            dec_ = opus_decoder_create(48000, numChannels, &err);
            if (!dec_ || err != OPUS_OK) { dec_ = nullptr; return false; }
            curDecChannels_ = numChannels;
            decFifo_.clear();
        }

        float gainScale = 1.0f;
        uint16_t numFrames = 0;
        std::memcpy(&gainScale, src, sizeof(float));
        std::memcpy(&numFrames, src + sizeof(float), sizeof(uint16_t));
        if (!std::isfinite(gainScale) || gainScale <= 0.0f || gainScale > 64.0f) gainScale = 1.0f;
        if (numFrames == 0 || numFrames > 32) return false;

        const size_t frameFloats = static_cast<size_t>(kFrameSamples * numChannels);
        if (fullOut_.size() < frameFloats) fullOut_.resize(frameFloats);
        size_t off = sizeof(float) + sizeof(uint16_t);
        for (int f = 0; f < numFrames; ++f)
        {
            if (off + 2 > srcLen) return false;
            const uint16_t sz = static_cast<uint16_t>(src[off]) | (static_cast<uint16_t>(src[off + 1]) << 8);
            off += 2;
            if (sz == 0 || off + sz > srcLen) return false;
            const int got = opus_decode_float(dec_, src + off, sz, fullOut_.data(), kFrameSamples, 0);
            if (got <= 0) return false;
            off += sz;
            const size_t gotFloats = static_cast<size_t>(got * numChannels);
            const size_t oldSize = decFifo_.size();
            decFifo_.resize(oldSize + gotFloats);
            for (size_t i = 0; i < gotFloats; ++i)
                decFifo_[oldSize + i] = fullOut_[i] * gainScale;
        }

        const size_t totalFloats = static_cast<size_t>(expectedSamples) * static_cast<size_t>(numChannels);
        dstBytes.resize(totalFloats * sizeof(float));
        float* dst = reinterpret_cast<float*>(dstBytes.data());
        if (decFifo_.size() >= totalFloats)
        {
            std::memcpy(dst, decFifo_.data(), totalFloats * sizeof(float));
            decFifo_.erase(decFifo_.begin(), decFifo_.begin() + static_cast<std::ptrdiff_t>(totalFloats));
        }
        else
        {
            // Very first block startup only: pad leading silence once while FIFO primes.
            const size_t pad = totalFloats - decFifo_.size();
            std::fill_n(dst, pad, 0.0f);
            if (!decFifo_.empty())
            {
                std::memcpy(dst + pad, decFifo_.data(), decFifo_.size() * sizeof(float));
                decFifo_.clear();
            }
        }
        // Cap FIFO runaway in case of dropped packets
        if (decFifo_.size() > frameFloats * 16)
            decFifo_.erase(decFifo_.begin(), decFifo_.end() - static_cast<std::ptrdiff_t>(frameFloats * 8));
        return true;
#else
        (void)src; (void)srcLen; (void)expectedSamples; (void)numChannels; (void)dstBytes;
        return false;
#endif
    }

private:
    std::mutex mutex_;
#if defined(RJFX_HAS_OPUS) && RJFX_HAS_OPUS
    OpusEncoder* enc_ = nullptr;
    OpusDecoder* dec_ = nullptr;
#endif
    int curChannels_ = 0;
    int curDecChannels_ = 0;
    int curBitrate_ = 0;
    std::vector<float> frameIn_;
    std::vector<float> fullOut_;
    std::vector<float> encFifo_;
    std::vector<float> decFifo_;
};

} // namespace audio_codec
} // namespace remotejsfx
