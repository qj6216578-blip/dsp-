#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#if defined(__ANDROID__)
#include "SandboxGpuRayTracer.h"
#include "SandboxReverbModel.h"
#endif

namespace remotejsfx {

// Standalone 2.5D Indoor Acoustic Sandbox Reverb Engine (Phase 3 — Polygon Physics + Warm Silky Tank)
// - Pure C++17, zero external dependencies, 0% CPU when disabled.
// - True polygon wall-edge mirror Image Source Method (up to 16 vertices) + floor/ceiling ER.
// - Exact shoelace area & perimeter Eyring RT60 + mean free path (4V/S).
// - 6-stage cascaded stereo Allpass Diffusers + LFO-modulated 8-ch Householder FDN
//   + linear interpolation + warm wet air roll-off filter for silky, non-metallic tails.
class SandboxReverbEngine {
public:
    static constexpr double kPi = 3.14159265358979323846;
    static constexpr float  kSpeedOfSound = 343.0f;
    static constexpr int    kMaxMaterials = 7;
    static constexpr int    kFdnChannels = 16; // ECO uses 8 active, Ultra uses all 16 (non-uniform prime ratios)
    static constexpr int    kPreDelaySize = 4096;
    static constexpr int    kPreDelayMask = kPreDelaySize - 1;
    static constexpr int    kDiffStages = 6;
    static constexpr int    kMaxPolyVerts = 32;
    static constexpr int    kMaxOpenings = 8;
    static constexpr int    kMaxObstacles = 12;
    static constexpr int    kMaxRoomModes = 12;
    static constexpr int    kMaxDelaySamples = 65536; // ~1.36s @ 48kHz
    static constexpr int    kMaxDelayMask = kMaxDelaySamples - 1;
    static constexpr int    kSubBlock = 64;

    struct MaterialSpec {
        const char* name;
        float alphaLow;   // ~125-500 Hz absorption
        float alphaHigh;  // ~2-8 kHz absorption
        float scatter;    // 0..1 diffusion/scattering
    };

    static const MaterialSpec& getMaterial(int idx) {
        static constexpr MaterialSpec kMats[kMaxMaterials] = {
            { "混凝土", 0.045f, 0.090f, 0.14f }, // 0: Concrete (realistic painted/poured)
            { "瓷砖",   0.055f, 0.075f, 0.10f }, // 1: Tile (incl. grout/fixtures/real bathroom damping)
            { "石膏板", 0.140f, 0.095f, 0.18f }, // 2: Plaster / Drywall
            { "木板",   0.150f, 0.120f, 0.25f }, // 3: Wood
            { "玻璃",   0.240f, 0.055f, 0.05f }, // 4: Glass
            { "吸音棉", 0.320f, 0.840f, 0.48f }, // 5: Acoustic Foam / Sofa
            { "厚窗帘", 0.160f, 0.700f, 0.36f }, // 6: Curtain / Fabric
        };
        if (idx < 0) idx = 0;
        if (idx >= kMaxMaterials) idx = kMaxMaterials - 1;
        return kMats[idx];
    }

    struct Params {
        float width = 5.5f;
        float depth = 7.0f;
        float height = 3.0f;
        float srcX = 2.75f;
        float srcZ = 2.0f;
        float srcY = 1.4f;
        float srcWidth = 1.2f;
        float micX = 2.75f;
        float micZ = 5.0f;
        float micY = 1.5f;
        float micYaw = 0.0f;
        float srcYaw = 0.0f; // 0 = facing +Z (toward mic)
        float clutter = 0.0f;
        float wet = 1.0f;
        float dry = 0.85f;
        int   sourceMode = 0;    // 0=Mono, 1=Stereo L/R
        int   micMode = 0;       // 0=Binaural, 1=ORTF, 2=AB, 3=XY, 4=MS, 5=Mono
        int   wallMat = 2;
        int   floorMat = 3;
        int   ceilMat = 2;
        int   ceilShape = 0;     // 0=Flat, 1=Gable, 2=Slope, 3=Vault
        // Normalized polygon vertices (0..1 inside width x depth)
        int   polyCount = 4;
        float polyX[kMaxPolyVerts] = { 0.f, 1.f, 1.f, 0.f };
        float polyZ[kMaxPolyVerts] = { 0.f, 0.f, 1.f, 1.f };
        int   qualityMode = 1; // Ultra-only (4096x10 GPU + 16ch prime FDN + decorrelated 3D modes + deduped ray ER)
        uint8_t wallMats[kMaxPolyVerts] = { 2,2,2,2, 2,2,2,2, 2,2,2,2, 2,2,2,2, 2,2,2,2, 2,2,2,2, 2,2,2,2, 2,2,2,2 };
        struct OpeningSpec {
            uint8_t wallIdx = 0;
            uint8_t type = 0;    // 0=window, 1=sliding glass door, 2=open doorway
            uint8_t curtain = 0; // 0=none, 1=half, 2=closed
            float t0 = 0.3f, t1 = 0.7f, openRatio = 0.0f;
        };
        int openingCount = 0;
        OpeningSpec openings[kMaxOpenings]{};
        struct ObstacleSpec {
            uint8_t shape = 1; // 0=circle, 1=rect, 2=triangle
            uint8_t mat = 3;
            bool isCeil = false;
            bool hasClutter = false;
            float x = 0.0f, z = 0.0f, rx = 0.5f, rz = 0.5f, angle = 0.0f;
        };
        int customObsCount = 0;
        ObstacleSpec customObs[kMaxObstacles]{};
    };

    struct Metrics {
        float volumeM3 = 0.0f;
        float rt60LowS = 0.0f;
        float rt60HighS = 0.0f;
        float directDelayMs = 0.0f;
        float firstErDelayMs = 0.0f;
        float meanFreePathM = 0.0f;
    };

    explicit SandboxReverbEngine(float sampleRate = 48000.0f)
        : sampleRate_(sampleRate)
        , erBufL_(kMaxDelaySamples, 0.0f)
        , erBufR_(kMaxDelaySamples, 0.0f)
        , preDelayL_(kPreDelaySize, 0.0f)
        , preDelayR_(kPreDelaySize, 0.0f)
    {
        for (int c = 0; c < kFdnChannels; ++c) {
            fdnBuf_[c].assign(kFdnMaxLine, 0.0f);
            lfoPhase_[c] = static_cast<double>(c) * (2.0 * kPi / kFdnChannels);
        }
        initDiffusersLocked();
        rebuildAcousticsLocked();
    }

    void setSampleRate(float sr) {
        if (sr < 8000.0f || sr > 192000.0f) return;
        std::lock_guard<std::mutex> lk(mutex_);
        sampleRate_ = sr;
        initDiffusersLocked();
        rebuildAcousticsLocked();
    }

    void setEnabled(bool enabled) {
        enabled_.store(enabled, std::memory_order_release);
        if (!enabled) {
            std::lock_guard<std::mutex> lk(mutex_);
            clearBuffersLocked();
            lastUsedGpu_.store(false, std::memory_order_relaxed);
            lastRayCount_.store(0, std::memory_order_relaxed);
            lastGpuMs_.store(0.0f, std::memory_order_relaxed);
        }
    }

    bool isEnabled() const {
        return enabled_.load(std::memory_order_acquire);
    }

    void resetState() {
        std::lock_guard<std::mutex> lk(mutex_);
        clearBuffersLocked();
    }

    void setParams(const Params& p) {
        std::lock_guard<std::mutex> lk(mutex_);
        // Clamp candidate FIRST so clamped vs unclamped never triggers false GPU rebuilds.
        Params prev = params_;
        params_ = p;
        clampParamsLocked();
        // Wet/dry-only changes never alter room geometry or ray reflections — skip GPU rebuild completely!
        if (paramsNearEqualLocked(prev, params_)) return;
        rebuildAcousticsLocked();
    }

    void setPolygon(const float* xs, const float* zs, int count) {
        if (!xs || !zs || count < 3) return;
        std::lock_guard<std::mutex> lk(mutex_);
        const int n = std::clamp(count, 3, kMaxPolyVerts);
        params_.polyCount = n;
        for (int i = 0; i < n; ++i) {
            params_.polyX[i] = std::clamp(xs[i], -0.45f, 1.45f);
            params_.polyZ[i] = std::clamp(zs[i], -0.45f, 1.45f);
        }
        rebuildAcousticsLocked();
    }

    void setGeometryAndMix(const float* arr, int len) {
        if (!arr || len < 16) return;
        std::lock_guard<std::mutex> lk(mutex_);
        params_.width      = arr[0];
        params_.depth      = arr[1];
        params_.height     = arr[2];
        params_.srcX       = arr[3];
        params_.srcZ       = arr[4];
        params_.srcY       = arr[5];
        params_.srcWidth   = arr[6];
        params_.micX       = arr[7];
        params_.micZ       = arr[8];
        params_.micY       = arr[9];
        params_.micYaw     = arr[10];
        params_.clutter    = arr[11];
        params_.wet        = arr[12];
        params_.dry        = arr[13];
        params_.sourceMode = static_cast<int>(arr[14] + 0.5f);
        params_.micMode    = static_cast<int>(arr[15] + 0.5f);
        if (len >= 17) params_.srcYaw = arr[16];
        clampParamsLocked();
        rebuildAcousticsLocked();
    }

    void setMaterials(int wallMat, int floorMat, int ceilMat, int ceilShape) {
        std::lock_guard<std::mutex> lk(mutex_);
        params_.wallMat   = std::clamp(wallMat, 0, kMaxMaterials - 1);
        params_.floorMat  = std::clamp(floorMat, 0, kMaxMaterials - 1);
        params_.ceilMat   = std::clamp(ceilMat, 0, kMaxMaterials - 1);
        params_.ceilShape = std::clamp(ceilShape, 0, 2);
        rebuildAcousticsLocked();
    }

    void setQualityMode(int mode) {
        std::lock_guard<std::mutex> lk(mutex_);
        (void)mode;
        const int nm = 1; // Ultra-only (ECO removed)
        if (params_.qualityMode == nm) return;
        params_.qualityMode = nm;
        lastGpuDispatchMs_.store(0, std::memory_order_relaxed);
        rebuildAcousticsLocked();
    }

    void setWallMaterials(const uint8_t* mats, int count) {
        if (!mats || count <= 0) return;
        std::lock_guard<std::mutex> lk(mutex_);
        const int n = std::min(count, kMaxPolyVerts);
        for (int i = 0; i < n; ++i) {
            params_.wallMats[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(mats[i]), 0, kMaxMaterials - 1));
        }
        rebuildAcousticsLocked();
    }

    void setOpenings(const Params::OpeningSpec* ops, int count) {
        std::lock_guard<std::mutex> lk(mutex_);
        const int n = ops ? std::clamp(count, 0, kMaxOpenings) : 0;
        params_.openingCount = n;
        for (int i = 0; i < n; ++i) params_.openings[i] = ops[i];
        rebuildAcousticsLocked();
    }

    void setCustomObstacles(const Params::ObstacleSpec* obs, int count) {
        std::lock_guard<std::mutex> lk(mutex_);
        const int n = obs ? std::clamp(count, 0, kMaxObstacles) : 0;
        params_.customObsCount = n;
        for (int i = 0; i < n; ++i) params_.customObs[i] = obs[i];
        rebuildAcousticsLocked();
    }

    void triggerTest(int exciterType) {
        std::lock_guard<std::mutex> lk(mutex_);
        exciterType_ = std::clamp(exciterType, 0, 3);
        exciterPos_ = 0;
        switch (exciterType_) {
            case 0: exciterLen_ = static_cast<int>(sampleRate_ * 0.045f); break; // Clap
            case 1: exciterLen_ = static_cast<int>(sampleRate_ * 0.004f); break; // Impulse
            case 2: exciterLen_ = static_cast<int>(sampleRate_ * 0.095f); break; // Noise burst
            default: exciterLen_ = static_cast<int>(sampleRate_ * 0.140f); break; // Drum hit
        }
        exciterActive_ = true;
    }

    std::string getGpuStatusText() {
#if defined(__ANDROID__)
        return gpuTracer_.getLastStatus();
#else
        return "cpu_only";
#endif
    }

    void getGpuTelemetry(bool& usedGpu, int& rayCount, float& gpuMs) const noexcept {
        usedGpu = lastUsedGpu_.load(std::memory_order_relaxed);
        rayCount = lastRayCount_.load(std::memory_order_relaxed);
        gpuMs = lastGpuMs_.load(std::memory_order_relaxed);
    }

    Metrics getMetrics() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return metrics_;
    }

    void takeAudioEnvelopes(float& outL, float& outR) {
        outL = envPeakL_.exchange(0.0f, std::memory_order_acq_rel);
        outR = envPeakR_.exchange(0.0f, std::memory_order_acq_rel);
    }

    int renderAuditionInterleaved(float* outStereo, int numFrames) {
        if (!outStereo || numFrames <= 0) return 0;
        if (!enabled_.load(std::memory_order_acquire)) {
            std::fill(outStereo, outStereo + numFrames * 2, 0.0f);
            return 0;
        }
        std::lock_guard<std::mutex> lk(mutex_);
        float blkMaxL = 0.0f, blkMaxR = 0.0f;
        for (int i = 0; i < numFrames; ++i) {
            float dryL = 0.0f, dryR = 0.0f;
            if (exciterActive_) {
                float e = nextExciterSampleLocked();
                if (params_.sourceMode == 1) {
                    dryL = e;
                    dryR = e * 0.92f;
                } else {
                    dryL = e;
                    dryR = e;
                }
            }
            const float al = std::fabs(dryL), ar = std::fabs(dryR);
            if (al > blkMaxL) blkMaxL = al;
            if (ar > blkMaxR) blkMaxR = ar;
            float outL = 0.0f, outR = 0.0f;
            processFrameLocked(dryL, dryR, outL, outR);
            outStereo[i * 2]     = softClip(outL);
            outStereo[i * 2 + 1] = softClip(outR);
        }
        float curL = envPeakL_.load(std::memory_order_relaxed);
        while (blkMaxL > curL && !envPeakL_.compare_exchange_weak(curL, blkMaxL, std::memory_order_relaxed)) {}
        float curR = envPeakR_.load(std::memory_order_relaxed);
        while (blkMaxR > curR && !envPeakR_.compare_exchange_weak(curR, blkMaxR, std::memory_order_relaxed)) {}
        return numFrames * 2;
    }

    void processStereo(const float* inL, const float* inR, float* outL, float* outR, int numFrames) {
        if (!outL || !outR || numFrames <= 0) return;
        if (!enabled_.load(std::memory_order_acquire)) {
            for (int i = 0; i < numFrames; ++i) {
                outL[i] = inL ? inL[i] : 0.0f;
                outR[i] = inR ? inR[i] : 0.0f;
            }
            return;
        }
        std::lock_guard<std::mutex> lk(mutex_);
        float blkMaxL = 0.0f, blkMaxR = 0.0f;
        const bool isStereoSrc = (params_.sourceMode == 1);
        float erSumBufL[kSubBlock];
        float erSumBufR[kSubBlock];
        float inBufL[kSubBlock];
        float inBufR[kSubBlock];

        for (int base = 0; base < numFrames; base += kSubBlock) {
            const int n = std::min(kSubBlock, numFrames - base);
            const int wBase = erWriteIdx_;
            // Stage 1: write input block into circular ER delay buffer
            for (int i = 0; i < n; ++i) {
                const float xL = inL ? inL[base + i] : 0.0f;
                const float xR = inR ? inR[base + i] : 0.0f;
                const float al = std::fabs(xL), ar = std::fabs(xR);
                if (al > blkMaxL) blkMaxL = al;
                if (ar > blkMaxR) blkMaxR = ar;
                inBufL[i] = xL;
                inBufR[i] = xR;
                const int wi = (wBase + i) & kMaxDelayMask;
                erBufL_[wi] = xL;
                erBufR_[wi] = isStereoSrc ? xR : xL;
                erSumBufL[i] = 0.0f;
                erSumBufR[i] = 0.0f;
            }
            // Stage 2: outer-loop ER taps (linear sequential reads -> L1 cache friendly!)
            const float* __restrict bufLPtr = erBufL_.data();
            const float* __restrict bufRPtr = erBufR_.data();
            for (auto& t : erTaps_) {
                const float* __restrict srcBuf = t.fromRightSrc ? bufRPtr : bufLPtr;
                const int dL = t.delayL;
                const int dR = t.delayR;
                const float gL = t.gainL;
                const float gR = t.gainR;
                const float dc = t.dampCoeff;
                const float om = 1.0f - dc;
                float lpL = t.lpfStateL;
                float lpR = t.lpfStateR;
                const float shL = t.shadowL;
                const float shR = t.shadowR;
                if (shL <= 0.001f && shR <= 0.001f) {
                    for (int i = 0; i < n; ++i) {
                        const int wi = wBase + i;
                        const float sL = srcBuf[(wi - dL) & kMaxDelayMask] * gL;
                        const float sR = srcBuf[(wi - dR) & kMaxDelayMask] * gR;
                        lpL = lpL * dc + sL * om;
                        lpR = lpR * dc + sR * om;
                        erSumBufL[i] += lpL;
                        erSumBufR[i] += lpR;
                    }
                } else {
                    const float omsL = 1.0f - shL;
                    const float omsR = 1.0f - shR;
                    float ssL = t.shStateL;
                    float ssR = t.shStateR;
                    for (int i = 0; i < n; ++i) {
                        const int wi = wBase + i;
                        float sL = srcBuf[(wi - dL) & kMaxDelayMask] * gL;
                        float sR = srcBuf[(wi - dR) & kMaxDelayMask] * gR;
                        lpL = lpL * dc + sL * om;
                        lpR = lpR * dc + sR * om;
                        sL = lpL; sR = lpR;
                        if (shL > 0.001f) { ssL = ssL * shL + sL * omsL; sL = ssL; }
                        if (shR > 0.001f) { ssR = ssR * shR + sR * omsR; sR = ssR; }
                        erSumBufL[i] += sL;
                        erSumBufR[i] += sR;
                    }
                    t.shStateL = flushDenormal(ssL);
                    t.shStateR = flushDenormal(ssR);
                }
                t.lpfStateL = flushDenormal(lpL);
                t.lpfStateR = flushDenormal(lpR);
            }
            // Stage 3: direct path + diffusers + FDN + Ultra room modes
            for (int i = 0; i < n; ++i) {
                const int wi = wBase + i;
                // v8.0 (#6): Slower glide (~42ms TC) avoids pitch-sweep chirps when dragging source/listener
                directDelaySmoothL_ += (directDelayTargetL_ - directDelaySmoothL_) * 0.0005f;
                directDelaySmoothR_ += (directDelayTargetR_ - directDelaySmoothR_) * 0.0005f;
                const int dLi = static_cast<int>(directDelaySmoothL_);
                const float dLf = directDelaySmoothL_ - static_cast<float>(dLi);
                const int dRi = static_cast<int>(directDelaySmoothR_);
                const float dRf = directDelaySmoothR_ - static_cast<float>(dRi);
                float dSigL = (bufLPtr[(wi - dLi) & kMaxDelayMask] * (1.0f - dLf) + bufLPtr[(wi - dLi - 1) & kMaxDelayMask] * dLf) * directGainL_;
                float dSigR = (bufRPtr[(wi - dRi) & kMaxDelayMask] * (1.0f - dRf) + bufRPtr[(wi - dRi - 1) & kMaxDelayMask] * dRf) * directGainR_;
                if (directShadowL_ > 0.001f) {
                    directShStateL_ = flushDenormal(directShStateL_ * directShadowL_ + dSigL * (1.0f - directShadowL_));
                    dSigL = directShStateL_;
                }
                if (directShadowR_ > 0.001f) {
                    directShStateR_ = flushDenormal(directShStateR_ * directShadowR_ + dSigR * (1.0f - directShadowR_));
                    dSigR = directShStateR_;
                }
                float l = 0.0f, r = 0.0f;
                processLateFromErLocked(inBufL[i], inBufR[i], dSigL, dSigR, erSumBufL[i], erSumBufR[i], l, r);
                outL[base + i] = softClipAdaa(l, adaaX1L_);
                outR[base + i] = softClipAdaa(r, adaaX1R_);
            }
            erWriteIdx_ = (wBase + n) & kMaxDelayMask;
        }
        float curL = envPeakL_.load(std::memory_order_relaxed);
        while (blkMaxL > curL && !envPeakL_.compare_exchange_weak(curL, blkMaxL, std::memory_order_relaxed)) {}
        float curR = envPeakR_.load(std::memory_order_relaxed);
        while (blkMaxR > curR && !envPeakR_.compare_exchange_weak(curR, blkMaxR, std::memory_order_relaxed)) {}
    }

private:
    static constexpr int kFdnMaxLine = 16384;
    static constexpr int kFdnMask = kFdnMaxLine - 1;

    struct Allpass {
        std::vector<float> buf;
        int idx = 0;
        float g = 0.60f;
        void init(int len, float gain) {
            len = std::max(8, len);
            buf.assign(len, 0.0f);
            idx = 0;
            g = gain;
        }
        void clear() {
            std::fill(buf.begin(), buf.end(), 0.0f);
            idx = 0;
        }
        inline float process(float x) {
            const float d = buf[idx];
            const float y = -g * x + d;
            buf[idx] = x + g * y;
            if (++idx >= static_cast<int>(buf.size())) idx = 0;
            return y;
        }
    };

    struct ErTap {
        int   delayL = 0;
        int   delayR = 0;
        float gainL = 0.0f;
        float gainR = 0.0f;
        float dampCoeff = 0.0f;
        float shadowL = 0.0f;
        float shadowR = 0.0f;
        float lpfStateL = 0.0f;
        float lpfStateR = 0.0f;
        float shStateL = 0.0f;
        float shStateR = 0.0f;
        bool  fromRightSrc = false;
    };

    void initDiffusersLocked() {
        // 6-stage mutually prime lengths (velvet bloom even for sharp hand-claps!)
        static constexpr int kDiffLensL[kDiffStages] = { 113, 179, 263, 389, 541, 727 };
        static constexpr int kDiffLensR[kDiffStages] = { 127, 193, 277, 409, 563, 751 };
        for (int s = 0; s < kDiffStages; ++s) {
            diffL_[s].init(scaleLen(kDiffLensL[s]), 0.64f - s * 0.025f);
            diffR_[s].init(scaleLen(kDiffLensR[s]), 0.64f - s * 0.025f);
        }
    }

    int scaleLen(int base48k) const {
        return std::max(8, static_cast<int>(std::round(base48k * (sampleRate_ / 48000.0f))));
    }

    static inline float softClip(float x) {
        if (!std::isfinite(x)) return 0.0f;
        if (x > 0.95f)  return 0.95f + 0.05f * std::tanh((x - 0.95f) * 4.0f);
        if (x < -0.95f) return -0.95f + 0.05f * std::tanh((x + 0.95f) * 4.0f);
        return x;
    }

    // Antiderivative of softClip(x) for 1st-order ADAA (anti-aliased output limiting)
    static inline float softClipAD(float x) {
        if (!std::isfinite(x)) return 0.0f;
        if (x > 0.95f) {
            const float u = (x - 0.95f) * 4.0f;
            const float logCosh = (u > 10.0f) ? (u - 0.69314718f) : std::log(std::cosh(u));
            return 0.45125f + 0.95f * (x - 0.95f) + 0.0125f * logCosh;
        }
        if (x < -0.95f) {
            const float u = (x + 0.95f) * 4.0f;
            const float logCosh = (u < -10.0f) ? (-u - 0.69314718f) : std::log(std::cosh(u));
            return 0.45125f - 0.95f * (x + 0.95f) + 0.0125f * logCosh;
        }
        return 0.5f * x * x;
    }

    inline float softClipAdaa(float x, float& x1) {
        if (!std::isfinite(x)) { x1 = 0.0f; return 0.0f; }
        const float dx = x - x1;
        float y = 0.0f;
        if (std::fabs(dx) < 1e-4f) {
            y = softClip(0.5f * (x + x1));
        } else {
            y = (softClipAD(x) - softClipAD(x1)) / dx;
        }
        x1 = x;
        return y;
    }

    float randUniformLocked() {
        rngState_ = rngState_ * 1664525u + 1013904223u;
        return static_cast<float>((rngState_ >> 8) & 0x00FFFFFFu) / 16777216.0f;
    }

    float nextExciterSampleLocked() {
        if (!exciterActive_) return 0.0f;
        const float t = static_cast<float>(exciterPos_) / std::max(1, exciterLen_);
        const float w = randUniformLocked() * 2.0f - 1.0f;
        float out = 0.0f;

        if (exciterType_ == 0) {
            float env = std::exp(-t * 6.5f);
            float micro = (t < 0.16f || (t > 0.20f && t < 0.34f)) ? 1.0f : 0.72f;
            float bp = w - 0.65f * exciterPrev_;
            exciterPrev_ = w;
            out = bp * env * micro * 0.85f;
        } else if (exciterType_ == 1) {
            float env = std::sin(t * static_cast<float>(kPi));
            out = (exciterPos_ < 3 ? 0.95f : 0.0f) + env * 0.2f * w;
        } else if (exciterType_ == 2) {
            float env = (t < 0.08f) ? (t / 0.08f) : std::exp(-(t - 0.08f) * 5.0f);
            exciterLp_ = exciterLp_ * 0.72f + w * 0.28f;
            out = exciterLp_ * env * 1.15f;
        } else {
            float sec = static_cast<float>(exciterPos_) / sampleRate_;
            float freq = 140.0f * std::exp(-sec * 18.0f) + 52.0f;
            exciterPhase_ += 2.0f * static_cast<float>(kPi) * freq / sampleRate_;
            float body = std::sin(exciterPhase_) * std::exp(-sec * 14.0f);
            float snap = (w - 0.5f * exciterPrev_) * std::exp(-sec * 42.0f) * 0.65f;
            exciterPrev_ = w;
            out = (body * 0.75f + snap) * 0.85f;
        }

        if (++exciterPos_ >= exciterLen_) {
            exciterActive_ = false;
            exciterPhase_ = 0.0f;
            exciterPrev_ = 0.0f;
            exciterLp_ = 0.0f;
        }
        return out;
    }

    void clampParamsLocked() {
        params_.width  = std::clamp(params_.width, 2.0f, 80.0f);
        params_.depth  = std::clamp(params_.depth, 2.0f, 80.0f);
        params_.height = std::clamp(params_.height, 2.0f, 15.0f);
        params_.srcX   = std::clamp(params_.srcX, 0.25f, params_.width - 0.25f);
        params_.srcZ   = std::clamp(params_.srcZ, 0.25f, params_.depth - 0.25f);
        params_.srcY   = std::clamp(params_.srcY, 0.3f, params_.height - 0.25f);
        params_.srcWidth = std::clamp(params_.srcWidth, 0.2f, std::min(6.0f, params_.width * 0.7f));
        params_.micX   = std::clamp(params_.micX, 0.25f, params_.width - 0.25f);
        params_.micZ   = std::clamp(params_.micZ, 0.25f, params_.depth - 0.25f);
        params_.micY   = std::clamp(params_.micY, 0.3f, params_.height - 0.25f);
        params_.clutter = std::clamp(params_.clutter, 0.0f, 1.0f);
        params_.wet     = std::clamp(params_.wet, 0.0f, 1.0f);
        params_.dry     = std::clamp(params_.dry, 0.0f, 1.0f);
        params_.sourceMode = std::clamp(params_.sourceMode, 0, 1);
        params_.micMode    = std::clamp(params_.micMode, 0, 5);
        params_.polyCount  = std::clamp(params_.polyCount, 3, kMaxPolyVerts);
        for (int i = 0; i < params_.polyCount; ++i) {
            params_.polyX[i] = std::clamp(params_.polyX[i], 0.0f, 1.0f);
            params_.polyZ[i] = std::clamp(params_.polyZ[i], 0.0f, 1.0f);
        }
    }

    void clearBuffersLocked() {
        std::fill(erBufL_.begin(), erBufL_.end(), 0.0f);
        std::fill(erBufR_.begin(), erBufR_.end(), 0.0f);
        erWriteIdx_ = 0;
        for (int s = 0; s < kDiffStages; ++s) {
            diffL_[s].clear();
            diffR_[s].clear();
        }
        for (int c = 0; c < kFdnChannels; ++c) {
            std::fill(fdnBuf_[c].begin(), fdnBuf_[c].end(), 0.0f);
            fdnWriteIdx_[c] = 0;
            fdnLpState_[c] = 0.0;
            fdnHpState_[c] = 0.0;
        }
        std::fill(preDelayL_.begin(), preDelayL_.end(), 0.0f);
        std::fill(preDelayR_.begin(), preDelayR_.end(), 0.0f);
        preDelayWriteIdx_ = 0;
        wetToneL_ = 0.0f;
        wetToneR_ = 0.0f;
        exciterActive_ = false;
    }

    void computeEarResponseLocked(float dx, float dz, float dist, float& delayL, float& delayR,
                                  float& gainL, float& gainR, float& shadowL, float& shadowR) const {
        const float fx = -std::sin(params_.micYaw);
        const float fz = -std::cos(params_.micYaw);
        const float rx = std::cos(params_.micYaw);
        const float rz = -std::sin(params_.micYaw);

        const float invD = 1.0f / std::max(0.15f, dist);
        const float ux = dx * invD;
        const float uz = dz * invD;

        const float localFwd   = ux * fx + uz * fz;
        const float localRight = ux * rx + uz * rz;

        const float baseAtt = 1.0f / std::max(0.8f, dist);
        const float baseDelay = dist / kSpeedOfSound * sampleRate_;

        delayL = baseDelay; delayR = baseDelay;
        gainL = baseAtt;    gainR = baseAtt;
        shadowL = 0.0f;     shadowR = 0.0f;

        switch (params_.micMode) {
            case 0: {
                const float itdSamples = (0.09f / kSpeedOfSound) * sampleRate_ * (localRight + std::sin(localRight * 1.15f) * 0.55f);
                delayL = std::max(1.0f, baseDelay + itdSamples);
                delayR = std::max(1.0f, baseDelay - itdSamples);
                const float ild = 0.28f * localRight;
                gainL = baseAtt * (1.0f - ild);
                gainR = baseAtt * (1.0f + ild);
                shadowL = std::clamp(localRight * 0.62f, 0.0f, 0.72f);
                shadowR = std::clamp(-localRight * 0.62f, 0.0f, 0.72f);
                break;
            }
            case 1: {
                const float itd = (0.085f / kSpeedOfSound) * sampleRate_ * localRight;
                delayL = std::max(1.0f, baseDelay + itd);
                delayR = std::max(1.0f, baseDelay - itd);
                const float cL = std::cos(55.0f * static_cast<float>(kPi) / 180.0f);
                const float sL = std::sin(55.0f * static_cast<float>(kPi) / 180.0f);
                gainL = baseAtt * (0.5f + 0.5f * (localFwd * cL - localRight * sL));
                gainR = baseAtt * (0.5f + 0.5f * (localFwd * cL + localRight * sL));
                break;
            }
            case 2: {
                const float itd = (0.20f / kSpeedOfSound) * sampleRate_ * localRight;
                delayL = std::max(1.0f, baseDelay + itd);
                delayR = std::max(1.0f, baseDelay - itd);
                break;
            }
            case 3: {
                const float invS = 0.70710678f;
                gainL = baseAtt * (0.5f + 0.5f * ((localFwd - localRight) * invS));
                gainR = baseAtt * (0.5f + 0.5f * ((localFwd + localRight) * invS));
                break;
            }
            case 4: {
                const float mid = 0.5f + 0.5f * localFwd;
                const float side = localRight * 0.75f;
                gainL = baseAtt * std::clamp(mid - side, 0.0f, 1.5f);
                gainR = baseAtt * std::clamp(mid + side, 0.0f, 1.5f);
                break;
            }
            default:
                break;
        }
    }

    struct ClutterObj { float x, z, rM; };

    bool isPointInsidePolyLocked(float px, float pz) const {
        const int n = std::clamp(params_.polyCount, 3, kMaxPolyVerts);
        bool inside = false;
        for (int i = 0, j = n - 1; i < n; j = i++) {
            const float xi = params_.polyX[i], zi = params_.polyZ[i];
            const float xj = params_.polyX[j], zj = params_.polyZ[j];
            const bool inter = ((zi > pz) != (zj > pz))
                && (px < (xj - xi) * (pz - zi) / ((zj - zi) + 1e-6f) + xi);
            if (inter) inside = !inside;
        }
        return inside;
    }

    float distToPolyEdgeMetersLocked(float nx, float nz) const {
        const int n = std::clamp(params_.polyCount, 3, kMaxPolyVerts);
        const float W = params_.width, D = params_.depth;
        const float px = nx * W, pz = nz * D;
        float best = 1e9f;
        for (int i = 0; i < n; ++i) {
            const int j = (i + 1) % n;
            const float ax = params_.polyX[i] * W, az = params_.polyZ[i] * D;
            const float bx = params_.polyX[j] * W, bz = params_.polyZ[j] * D;
            const float ex = bx - ax, ez = bz - az;
            const float len2 = ex * ex + ez * ez;
            const float t = (len2 > 1e-5f) ? std::clamp(((px - ax) * ex + (pz - az) * ez) / len2, 0.0f, 1.0f) : 0.0f;
            const float d = std::hypot(px - (ax + ex * t), pz - (az + ez * t));
            if (d < best) best = d;
        }
        return best;
    }

    void rebuildClutterLocked() {
        // Fixed pseudo-random clutter dots removed: ray tracing now bounces exclusively off
        // real user-added customObs (pillars, furniture, partitions, ceiling fixtures).
        clutterObjs_.clear();
        return;
        const int targetCount = (params_.clutter > 0.04f) ? std::clamp(static_cast<int>(params_.clutter * 24.0f + 0.5f), 1, 24) : 0;
        if (targetCount == 0) return;
        const int n = std::clamp(params_.polyCount, 3, kMaxPolyVerts);
        float minX = params_.polyX[0], maxX = minX, minZ = params_.polyZ[0], maxZ = minZ;
        for (int i = 1; i < n; ++i) {
            minX = std::min(minX, params_.polyX[i]); maxX = std::max(maxX, params_.polyX[i]);
            minZ = std::min(minZ, params_.polyZ[i]); maxZ = std::max(maxZ, params_.polyZ[i]);
        }
        // EXACT SAME deterministic seed & PRNG as PC and Android UI so sound == visual!
        uint32_t rng = 0xA341316Cu ^ static_cast<uint32_t>(targetCount * 2654435761u);
        auto nextF = [&rng]() -> float {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            return static_cast<float>(rng & 0xFFFFFFu) / static_cast<float>(0x1000000u);
        };
        const float minClearM = 0.55f;
        for (int i = 0; i < targetCount * 16 && static_cast<int>(clutterObjs_.size()) < targetCount; ++i) {
            const float nx = minX + nextF() * (maxX - minX);
            const float nz = minZ + nextF() * (maxZ - minZ);
            const float rM = 0.16f + nextF() * 0.34f;
            if (!isPointInsidePolyLocked(nx, nz)) continue;
            if (distToPolyEdgeMetersLocked(nx, nz) < rM + 0.12f) continue;
            const float xm = nx * params_.width, zm = nz * params_.depth;
            if (std::hypot(xm - params_.srcX, zm - params_.srcZ) < minClearM + rM) continue;
            if (std::hypot(xm - params_.micX, zm - params_.micZ) < minClearM + rM) continue;
            clutterObjs_.push_back({ nx, nz, rM });
        }
    }

    // Ray-segment intersection helper reused for walls, rectangles, and triangles
    static bool raySegHit2D(float ox, float oz, float dx, float dz,
                            float ax, float az, float bx, float bz,
                            float& outT, float& outU, float& outNx, float& outNz) {
        const float ex = bx - ax, ez = bz - az;
        const float denom = dx * ez - dz * ex;
        if (std::fabs(denom) < 1e-6f) return false;
        const float qx = ax - ox, qz = az - oz;
        const float t = (qx * ez - qz * ex) / denom;
        const float u = (qx * dz - qz * dx) / denom;
        if (t > 1e-3f && u >= 0.0f && u <= 1.0f) {
            outT = t; outU = u;
            const float elen = std::hypot(ex, ez);
            if (elen > 1e-5f) { outNx = -ez / elen; outNz = ex / elen; }
            else { outNx = 0.0f; outNz = 1.0f; }
            return true;
        }
        return false;
    }

    float ceilingHeightAtLocked(float x, float z) const {
        const float H = std::max(1.5f, params_.height);
        const float W = std::max(1.0f, params_.width);
        const float D = std::max(1.0f, params_.depth);
        const float nx = std::clamp(x / W, 0.0f, 1.0f);
        const float nz = std::clamp(z / D, 0.0f, 1.0f);
        switch (params_.ceilShape) {
            case 1: return H * (0.85f + 0.35f * (1.0f - std::fabs(nx * 2.0f - 1.0f))); // Gable
            case 2: return H * (0.80f + 0.40f * nz);                                   // Slope
            case 3: {                                                                  // Vault
                const float u = nx * 2.0f - 1.0f;
                return H * (0.78f + 0.44f * std::sqrt(std::max(0.0f, 1.0f - u * u)));
            }
            default: return H;                                                         // Flat
        }
    }

    // Physically realistic [yBot, yTop] meters matching PC UI kItemCatalog[12] & getItemHeightRange()
    static void inferObstacleHeightRange(const Params::ObstacleSpec& ob, float ceilH, float& yBot, float& yTop) {
        if (ob.isCeil) {
            // Chandelier hanging from ceiling
            yBot = std::max(0.5f, ceilH - 0.75f);
            yTop = ceilH;
            return;
        }
        if (ob.shape == 0) {
            // Floor-to-ceiling structural pillar/column
            yBot = 0.0f;
            yTop = ceilH;
            return;
        }
        const float maxR = std::max(ob.rx, ob.rz);
        const float minR = std::min(ob.rx, ob.rz);
        switch (ob.mat) {
            case 0: // Concrete / metal vehicle
                yBot = 0.0f;
                yTop = (maxR >= 1.80f) ? 1.48f : ceilH; // Car = 1.48m sedan height
                break;
            case 1: // Tile / ceramic bathroom fixtures
                if (maxR >= 0.65f && minR >= 0.32f) { yBot = 0.0f; yTop = 0.58f; } // Bathtub
                else if (ob.rx >= 0.29f && ob.rz <= 0.33f) { yBot = 0.0f; yTop = 0.85f; } // Sink/Vanity
                else { yBot = 0.0f; yTop = 0.72f; } // Toilet
                break;
            case 3: // Wood furniture (coffee table hasClutter=true, cabinet=false)
                yBot = 0.0f;
                yTop = ob.hasClutter ? 0.45f : 1.85f;
                break;
            case 4: // Glass partition vs wall-mounted TV
                if (ob.rz < 0.045f) { yBot = 0.0f; yTop = 2.00f; } // Glass partition
                else { yBot = 0.85f; yTop = 1.65f; } // Wall-mounted TV
                break;
            case 6: // Fabric/curtain-class soft furniture (bed vs sofa)
                if (ob.rz >= 0.85f) { yBot = 0.0f; yTop = 0.58f; } // Bed
                else { yBot = 0.0f; yTop = 0.82f; } // Sofa
                break;
            default:
                yBot = 0.0f;
                yTop = 1.10f;
                break;
        }
        yTop = std::min(yTop, ceilH);
        yBot = std::clamp(yBot, 0.0f, std::max(0.0f, yTop - 0.10f));
    }

    // True 3D Fibonacci-sphere ray-traced ER bounces (walls + floor + ceiling shape + obstacles + air absorption)
    void addUnifiedRayReflectionsLocked(float sx, float sy, float sz, bool fromRight,
                                        float wallReflLow, float wallReflHigh,
                                        float floorReflLow, float floorReflHigh,
                                        float ceilReflLow, float ceilReflHigh) {
        const int nPoly = std::clamp(params_.polyCount, 3, kMaxPolyVerts);
        const float W = params_.width, D = params_.depth;
        const float roomSpan = std::max({W, D, params_.height});

#if defined(__ANDROID__)
        const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const int64_t prevGpuMs = lastGpuDispatchMs_.load(std::memory_order_relaxed);
        const bool gpuPermanentlyFailed = gpuFailed_.load(std::memory_order_relaxed);
        const bool allowGpuNow = (!gpuPermanentlyFailed) && (nowMs - prevGpuMs >= 45);
        const bool throttledSkip = (!gpuPermanentlyFailed) && !allowGpuNow;
        if (allowGpuNow) {
            lastGpuDispatchMs_.store(nowMs, std::memory_order_relaxed);
            SandboxGpuRayTracer::GpuParams gp{};
            gp.width = W; gp.depth = D; gp.height = params_.height; gp.sampleRate = sampleRate_;
            gp.srcX = sx; gp.srcY = std::clamp(sy, 0.15f, params_.height - 0.15f); gp.srcZ = sz; gp.srcYaw = params_.srcYaw;
            gp.micX = params_.micX; gp.micY = params_.micY; gp.micZ = params_.micZ; gp.micYaw = params_.micYaw;
            gp.wallReflLow = wallReflLow; gp.wallReflHigh = wallReflHigh;
            gp.floorReflLow = floorReflLow; gp.floorReflHigh = floorReflHigh;
            gp.ceilReflLow = ceilReflLow; gp.ceilReflHigh = ceilReflHigh;
            gp.clutter = params_.clutter;
            gp.maxDist = std::clamp(roomSpan * 4.5f, 6.0f, 140.0f);
            gp.polyCount = nPoly;
            gp.openingCount = std::clamp(params_.openingCount, 0, kMaxOpenings);
            gp.obsCount = std::clamp(params_.customObsCount, 0, kMaxObstacles);
            gp.ceilShape = params_.ceilShape;
            gp.micMode = params_.micMode;
            // Keep full Ultra 4096x10 GPU ray tracing (user-preferred acoustic density)
            gp.numRays = 4096;
            gp.maxBounces = 10;
            gp.fromRight = fromRight ? 1 : 0;
            for (int i = 0; i < kMaxPolyVerts; ++i) {
                gp.polyX[i] = params_.polyX[i];
                gp.polyZ[i] = params_.polyZ[i];
                gp.wallMats[i] = static_cast<int>(params_.wallMats[i]);
            }
            for (int i = 0; i < gp.openingCount; ++i) {
                const auto& op = params_.openings[i];
                gp.opWallT0T1Ratio[i * 4 + 0] = static_cast<float>(op.wallIdx);
                gp.opWallT0T1Ratio[i * 4 + 1] = op.t0;
                gp.opWallT0T1Ratio[i * 4 + 2] = op.t1;
                gp.opWallT0T1Ratio[i * 4 + 3] = op.openRatio;
                gp.opCurtain[i] = static_cast<int>(op.curtain);
            }
            for (int i = 0; i < gp.obsCount; ++i) {
                const auto& ob = params_.customObs[i];
                gp.obsPosRxRz[i * 4 + 0] = ob.x;
                gp.obsPosRxRz[i * 4 + 1] = ob.z;
                gp.obsPosRxRz[i * 4 + 2] = ob.rx;
                gp.obsPosRxRz[i * 4 + 3] = ob.rz;
                gp.obsMeta[i * 4 + 0] = ob.angle;
                gp.obsMeta[i * 4 + 1] = static_cast<float>(ob.shape);
                gp.obsMeta[i * 4 + 2] = static_cast<float>(ob.mat);
                gp.obsMeta[i * 4 + 3] = ob.isCeil ? 1.0f : 0.0f;
                float yBot = 0.0f, yTop = params_.height;
                inferObstacleHeightRange(ob, params_.height, yBot, yTop);
                gp.obsHeight[i * 4 + 0] = yBot;
                gp.obsHeight[i * 4 + 1] = yTop;
                gp.obsHeight[i * 4 + 2] = 0.0f;
                gp.obsHeight[i * 4 + 3] = 0.0f;
            }
            for (int i = 0; i < kMaxMaterials; ++i) {
                const auto& m = getMaterial(i);
                gp.matAlphaLow[i] = m.alphaLow;
                gp.matAlphaHigh[i] = m.alphaHigh;
                gp.matScatter[i] = m.scatter;
            }
            std::vector<SandboxGpuRayTracer::BinResult> bins;
            float gpuMs = 0.0f;
            uint32_t totalHits = 0;
            if (gpuTracer_.trace(gp, bins, gpuMs, totalHits)) {
                constexpr float kGpuErScale = 1.65f;
                for (const auto& br : bins) {
                    const float baseSamp = br.delayMs * 0.001f * sampleRate_;
                    const float itdSamp = br.itdMs * 0.001f * sampleRate_;
                    ErTap tap;
                    tap.delayL = std::clamp(static_cast<int>(baseSamp + std::max(0.0f, -itdSamp) + 0.5f), 1, kMaxDelaySamples - 2);
                    tap.delayR = std::clamp(static_cast<int>(baseSamp + std::max(0.0f,  itdSamp) + 0.5f), 1, kMaxDelaySamples - 2);
                    tap.gainL = br.gainL * kGpuErScale;
                    tap.gainR = br.gainR * kGpuErScale;
                    tap.dampCoeff = br.dampCoeff;
                    tap.shadowL = br.shadowL;
                    tap.shadowR = br.shadowR;
                    tap.fromRightSrc = fromRight;
                    erTaps_.push_back(tap);
                }
                lastUsedGpu_.store(true, std::memory_order_relaxed);
                lastRayCount_.store(gp.numRays, std::memory_order_relaxed);
                lastGpuMs_.store(gpuMs, std::memory_order_relaxed);
                __android_log_print(ANDROID_LOG_INFO, "RemoteJSFX",
                    "[SBX_GPU] q=%d rays=%d bounces=%d bins=%zu hits=%u gpu_ms=%.2f",
                    params_.qualityMode, gp.numRays, gp.maxBounces, bins.size(), totalHits, gpuMs);
                return;
            }
            gpuFailed_.store(true, std::memory_order_relaxed);
            lastUsedGpu_.store(false, std::memory_order_relaxed);
        }
#endif

        const float maxDist = std::clamp(roomSpan * 3.8f, 6.0f, 110.0f);
        const int numRays = 64;
        const int maxBounces = 5;
#if defined(__ANDROID__)
        // Never overwrite GPU-active telemetry just because a drag frame was rate-limited
        if (!throttledSkip) {
            lastUsedGpu_.store(false, std::memory_order_relaxed);
            lastRayCount_.store(numRays, std::memory_order_relaxed);
            lastGpuMs_.store(0.0f, std::memory_order_relaxed);
        }
#else
        lastUsedGpu_.store(false, std::memory_order_relaxed);
        lastRayCount_.store(numRays, std::memory_order_relaxed);
        lastGpuMs_.store(0.0f, std::memory_order_relaxed);
#endif
        constexpr float kGoldenAngle = 2.39996323f;

        for (int r = 0; r < numRays; ++r) {
            // Fibonacci sphere unit direction (dx, dy, dz)
            const float yFrac = 1.0f - (2.0f * (static_cast<float>(r) + 0.5f) / static_cast<float>(numRays));
            const float radXZ = std::sqrt(std::max(0.0f, 1.0f - yFrac * yFrac));
            const float theta = kGoldenAngle * static_cast<float>(r) + params_.srcYaw;
            float ox = sx, oy = std::clamp(sy, 0.15f, params_.height - 0.15f), oz = sz;
            float dx = std::cos(theta) * radXZ;
            float dy = yFrac;
            float dz = std::sin(theta) * radXZ;
            float distSoFar = 0.0f;
            float att = 1.0f;

            for (int bounce = 0; bounce < maxBounces && distSoFar < maxDist; ++bounce) {
                float bestT = 1e9f, bestU = 0.0f;
                float hitNx = 0.0f, hitNy = 0.0f, hitNz = 0.0f;
                int hitKind = 0; // 0=wall, 1=clutter, 2=customObs, 3=floor, 4=ceiling
                int hitWallIdx = -1;
                int hitObsIdx = -1;

                // Floor (y = 0)
                if (dy < -1e-4f) {
                    const float tf = -oy / dy;
                    if (tf > 1e-3f && tf < bestT) {
                        bestT = tf; hitNx = 0.0f; hitNy = 1.0f; hitNz = 0.0f; hitKind = 3;
                    }
                }
                // Ceiling (y = ceilHeightAt(x, z))
                if (dy > 1e-4f) {
                    const float estCeilY = ceilingHeightAtLocked(ox, oz);
                    const float tc = (estCeilY - oy) / dy;
                    if (tc > 1e-3f && tc < bestT) {
                        const float ch = ceilingHeightAtLocked(ox + dx * tc, oz + dz * tc);
                        const float tc2 = (ch - oy) / dy;
                        if (tc2 > 1e-3f && tc2 < bestT) {
                            bestT = tc2; hitNx = 0.0f; hitNy = -1.0f; hitNz = 0.0f; hitKind = 4;
                        }
                    }
                }

                // 3D walls extruded vertically along polygon edges
                const float horizLen = std::hypot(dx, dz);
                if (horizLen > 1e-4f) {
                    const float invH = 1.0f / horizLen;
                    const float hdx = dx * invH, hdz = dz * invH;
                    for (int i = 0; i < nPoly; ++i) {
                        const int j = (i + 1) % nPoly;
                        float t2d, u, nx, nz;
                        if (raySegHit2D(ox, oz, hdx, hdz,
                                        params_.polyX[i] * W, params_.polyZ[i] * D,
                                        params_.polyX[j] * W, params_.polyZ[j] * D, t2d, u, nx, nz)) {
                            const float t3d = t2d * invH;
                            if (t3d < bestT) {
                                bestT = t3d; bestU = u;
                                hitNx = nx; hitNy = 0.0f; hitNz = nz;
                                hitKind = 0; hitWallIdx = i;
                            }
                        }
                    }

                }

                // True 3D height-bounded custom obstacles (cylinder + caps, or rotated 3D OBB with [yBot, yTop])
                if (params_.customObsCount > 0) {
                    for (int oi = 0; oi < params_.customObsCount; ++oi) {
                        const auto& ob = params_.customObs[oi];
                        float yBot = 0.0f, yTop = params_.height;
                        inferObstacleHeightRange(ob, params_.height, yBot, yTop);
                        if (yTop <= yBot + 0.02f) continue;
                        if (ob.shape == 0) {
                            const float rad = std::max(0.12f, 0.5f * (ob.rx + ob.rz));
                            const float relX = ox - ob.x, relZ = oz - ob.z;
                            const float a = dx * dx + dz * dz;
                            if (a > 1e-6f) {
                                const float b = relX * dx + relZ * dz;
                                const float c = relX * relX + relZ * relZ - rad * rad;
                                const float disc = b * b - a * c;
                                if (disc >= 0.0f) {
                                    const float t = (-b - std::sqrt(disc)) / a;
                                    if (t > 1e-3f && t < bestT) {
                                        const float hyHit = oy + dy * t;
                                        if (hyHit >= yBot && hyHit <= yTop) {
                                            bestT = t;
                                            hitNx = (relX + dx * t) / rad;
                                            hitNy = 0.0f;
                                            hitNz = (relZ + dz * t) / rad;
                                            hitKind = 2; hitObsIdx = oi;
                                        }
                                    }
                                }
                            }
                            if (std::fabs(dy) > 1e-4f) {
                                const float tb = (yBot - oy) / dy;
                                if (tb > 1e-3f && tb < bestT) {
                                    const float hxB = ox + dx * tb - ob.x;
                                    const float hzB = oz + dz * tb - ob.z;
                                    if (hxB * hxB + hzB * hzB <= rad * rad) {
                                        bestT = tb; hitNx = 0.0f; hitNy = -1.0f; hitNz = 0.0f;
                                        hitKind = 2; hitObsIdx = oi;
                                    }
                                }
                                const float tt = (yTop - oy) / dy;
                                if (tt > 1e-3f && tt < bestT) {
                                    const float hxT = ox + dx * tt - ob.x;
                                    const float hzT = oz + dz * tt - ob.z;
                                    if (hxT * hxT + hzT * hzT <= rad * rad) {
                                        bestT = tt; hitNx = 0.0f; hitNy = 1.0f; hitNz = 0.0f;
                                        hitKind = 2; hitObsIdx = oi;
                                    }
                                }
                            }
                        } else {
                            const float ca = std::cos(ob.angle), sa = std::sin(ob.angle);
                            const float relX = ox - ob.x, relZ = oz - ob.z;
                            const float lx = relX * ca + relZ * sa;
                            const float lz = -relX * sa + relZ * ca;
                            const float ldx = dx * ca + dz * sa;
                            const float ldz = -dx * sa + dz * ca;
                            const float rx = std::max(0.08f, ob.rx), rz = std::max(0.08f, ob.rz);
                            float tMin = -1e9f, tMax = 1e9f, lnx = 0.0f, lny = 0.0f, lnz = 0.0f;
                            if (std::fabs(ldx) > 1e-5f) {
                                float t1 = (-rx - lx) / ldx, t2 = (rx - lx) / ldx;
                                float sn = -1.0f; if (t1 > t2) { std::swap(t1, t2); sn = 1.0f; }
                                if (t1 > tMin) { tMin = t1; lnx = sn; lny = 0.0f; lnz = 0.0f; }
                                tMax = std::min(tMax, t2);
                            } else if (std::fabs(lx) > rx) { tMax = -1.0f; }
                            if (std::fabs(dy) > 1e-5f) {
                                float t1 = (yBot - oy) / dy, t2 = (yTop - oy) / dy;
                                float sn = -1.0f; if (t1 > t2) { std::swap(t1, t2); sn = 1.0f; }
                                if (t1 > tMin) { tMin = t1; lnx = 0.0f; lny = sn; lnz = 0.0f; }
                                tMax = std::min(tMax, t2);
                            } else if (oy < yBot || oy > yTop) { tMax = -1.0f; }
                            if (std::fabs(ldz) > 1e-5f) {
                                float t1 = (-rz - lz) / ldz, t2 = (rz - lz) / ldz;
                                float sn = -1.0f; if (t1 > t2) { std::swap(t1, t2); sn = 1.0f; }
                                if (t1 > tMin) { tMin = t1; lnx = 0.0f; lny = 0.0f; lnz = sn; }
                                tMax = std::min(tMax, t2);
                            } else if (std::fabs(lz) > rz) { tMax = -1.0f; }
                            if (tMax >= tMin && tMin > 1e-3f && tMin < bestT) {
                                bestT = tMin;
                                hitNx = lnx * ca - lnz * sa;
                                hitNy = lny;
                                hitNz = lnx * sa + lnz * ca;
                                hitKind = 2; hitObsIdx = oi;
                            }
                        }
                    }
                }

                if (bestT > 1e8f) break;
                const float hx = ox + dx * bestT;
                const float hy = std::clamp(oy + dy * bestT, 0.0f, ceilingHeightAtLocked(hx, oz + dz * bestT));
                const float hz = oz + dz * bestT;
                distSoFar += bestT;

                float rLow = wallReflLow, rHigh = wallReflHigh, scatter = 0.14f;
                if (hitKind == 3) {
                    rLow = floorReflLow; rHigh = floorReflHigh; scatter = 0.12f;
                } else if (hitKind == 4) {
                    rLow = ceilReflLow; rHigh = ceilReflHigh; scatter = 0.16f;
                } else if (hitKind == 0 && hitWallIdx >= 0 && hitWallIdx < kMaxPolyVerts) {
                    const auto& mat = getMaterial(static_cast<int>(params_.wallMats[hitWallIdx]));
                    rLow = std::sqrt(std::max(0.01f, 1.0f - mat.alphaLow));
                    rHigh = std::sqrt(std::max(0.01f, 1.0f - mat.alphaHigh));
                    for (int k = 0; k < params_.openingCount; ++k) {
                        const auto& op = params_.openings[k];
                        if (op.wallIdx == hitWallIdx && bestU >= op.t0 && bestU <= op.t1) {
                            const float orat = std::clamp(op.openRatio, 0.0f, 1.0f);
                            if (op.curtain == 2) {
                                rLow = 0.85f; rHigh = 0.34f; scatter = 0.40f;
                            } else if (orat > 0.05f) {
                                const float openEscape = orat * (op.curtain == 1 ? 0.55f : 1.0f);
                                if (openEscape >= 0.45f) {
                                    att = 0.0f; // escaped out open doorway/window
                                } else {
                                    const float keep = 1.0f - openEscape;
                                    rLow *= keep; rHigh *= keep;
                                }
                            } else {
                                float gReflL = 0.74f, gReflH = 0.96f;
                                if (op.curtain == 1) { gReflL = 0.68f; gReflH = 0.56f; scatter = 0.28f; }
                                rLow = gReflL; rHigh = gReflH;
                            }
                            break;
                        }
                    }
                } else if (hitKind == 2 && hitObsIdx >= 0) {
                    const auto& mat = getMaterial(static_cast<int>(params_.customObs[hitObsIdx].mat));
                    rLow = std::sqrt(std::max(0.01f, 1.0f - mat.alphaLow));
                    rHigh = std::sqrt(std::max(0.01f, 1.0f - mat.alphaHigh));
                    scatter = 0.22f;
                }

                att *= rLow;
                if (att < 0.04f) break;

                const float mx = params_.micX - hx, my = params_.micY - hy, mz = params_.micZ - hz;
                const float dMic = std::sqrt(mx * mx + my * my + mz * mz);
                const float totalD = distSoFar + dMic;
                if (totalD > 0.2f && totalD < 140.0f) {
                    float dL, dR, gL, gR, shL, shR;
                    computeEarResponseLocked(hx - params_.micX, hz - params_.micZ, totalD, dL, dR, gL, gR, shL, shR);
                    ErTap tap;
                    tap.delayL = std::clamp(static_cast<int>(dL + 0.5f), 1, kMaxDelaySamples - 2);
                    tap.delayR = std::clamp(static_cast<int>(dR + 0.5f), 1, kMaxDelaySamples - 2);
                    const float airAbs = std::exp(-0.0045f * totalD);
                    const float gainScale = ((hitKind == 0 || hitKind == 3 || hitKind == 4) ? 0.62f : 0.72f)
                                          / static_cast<float>(numRays);
                    tap.gainL = gL * att * airAbs * gainScale;
                    tap.gainR = gR * att * airAbs * gainScale;
                    const float hfAir = std::clamp(totalD * 0.0045f, 0.0f, 0.28f);
                    tap.dampCoeff = std::clamp((1.0f - rHigh) * 0.68f + 0.24f + scatter * 0.14f + hfAir, 0.24f, 0.94f);
                    tap.shadowL = shL;
                    tap.shadowR = shR;
                    tap.fromRightSrc = fromRight;
                    erTaps_.push_back(tap);
                }

                if (dx * hitNx + dy * hitNy + dz * hitNz > 0.0f) { hitNx = -hitNx; hitNy = -hitNy; hitNz = -hitNz; }
                const float ndot = dx * hitNx + dy * hitNy + dz * hitNz;
                dx -= 2.0f * ndot * hitNx;
                dy -= 2.0f * ndot * hitNy;
                dz -= 2.0f * ndot * hitNz;
                if (scatter > 0.14f) {
                    const float jitter = (((r * 37 + bounce * 19) % 11) - 5) * 0.07f * scatter;
                    const float cj = std::cos(jitter), sj = std::sin(jitter);
                    const float tx = dx * cj - dz * sj;
                    const float tz = dx * sj + dz * cj;
                    dx = tx; dz = tz;
                }
                const float dn = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (dn > 1e-5f) { dx /= dn; dy /= dn; dz /= dn; }
                ox = hx + hitNx * 1e-3f;
                oy = hy + hitNy * 1e-3f;
                oz = hz + hitNz * 1e-3f;
            }
        }
    }

    float sourceDirGainLocked(float toX, float toZ) const {
        const float dx = toX - params_.srcX;
        const float dz = toZ - params_.srcZ;
        const float d = std::hypot(dx, dz);
        if (d < 1e-4f) return 1.0f;
        const float fx = std::sin(params_.srcYaw);
        const float fz = std::cos(params_.srcYaw);
        const float dot = std::clamp((dx * fx + dz * fz) / d, -1.0f, 1.0f);
        // Gentle directional pattern (bright on-axis, warmer/softer behind)
        return 0.55f + 0.45f * dot;
    }

    void pushErTapLocked(float imgX, float imgY, float imgZ, float rLow, float rHigh,
                         float scatterAtt, float gainScale, bool fromRight) {
        const float dx = imgX - params_.micX;
        const float dy = imgY - params_.micY;
        const float dz = imgZ - params_.micZ;
        const float dist = std::sqrt(dx*dx + dy*dy + dz*dz);
        float dL, dR, gL, gR, shL, shR;
        computeEarResponseLocked(dx, dz, dist, dL, dR, gL, gR, shL, shR);

        ErTap tap;
        tap.delayL = std::clamp(static_cast<int>(dL + 0.5f), 1, kMaxDelaySamples - 2);
        tap.delayR = std::clamp(static_cast<int>(dR + 0.5f), 1, kMaxDelaySamples - 2);
        const float energy = rLow * scatterAtt;
        tap.gainL = gL * energy * gainScale;
        tap.gainR = gR * energy * gainScale;
        // Warm silky HF damping on early reflections
        const float ratio = (rLow > 0.01f) ? std::clamp(rHigh / rLow, 0.1f, 1.0f) : 0.5f;
        tap.dampCoeff = std::clamp((1.0f - ratio) * 0.72f + 0.30f + params_.clutter * 0.15f, 0.28f, 0.92f);
        tap.shadowL = shL;
        tap.shadowR = shR;
        tap.fromRightSrc = fromRight;
        erTaps_.push_back(tap);
    }

    void addPolygonReflectionsLocked(float sx, float sy, float sz, bool fromRight,
                                     float wallReflLow, float wallReflHigh,
                                     float floorReflLow, float floorReflHigh,
                                     float ceilReflLow, float ceilReflHigh) {
        const int n = std::clamp(params_.polyCount, 3, kMaxPolyVerts);
        const float W = params_.width;
        const float D = params_.depth;
        const float H = params_.height;
        const float scatterAtt = 1.0f - params_.clutter * 0.28f;
        // Normalize wall energy gain when user adds many vertices so room doesn't get artificially louder
        const float wallNorm = std::sqrt(4.0f / static_cast<float>(n));

        for (int i = 0; i < n; ++i) {
            const int j = (i + 1) % n;
            const float ax = params_.polyX[i] * W;
            const float az = params_.polyZ[i] * D;
            const float bx = params_.polyX[j] * W;
            const float bz = params_.polyZ[j] * D;
            const float ex = bx - ax;
            const float ez = bz - az;
            const float len = std::sqrt(ex*ex + ez*ez);
            if (len < 0.05f) continue;

            // Mirror source (sx, sz) across real polygon edge line A -> B
            const float nx = -ez / len;
            const float nz =  ex / len;
            const float sSide = (sx - ax) * nx + (sz - az) * nz;
            const float mSide = (params_.micX - ax) * nx + (params_.micZ - az) * nz;
            // For concave polygons (e.g. L-shape), skip walls where source & mic are on opposite sides
            // (prevents unphysical reflections shorter than the direct path).
            if (sSide * mSide <= 0.001f) continue;

            const float imgX = sx - 2.0f * sSide * nx;
            const float imgZ = sz - 2.0f * sSide * nz;

            // Check specular hit point falls on (or very near) the finite wall segment AB
            const float iSide = (imgX - ax) * nx + (imgZ - az) * nz;
            const float denom = mSide - iSide;
            if (std::fabs(denom) < 1e-4f) continue;
            const float tHit = -iSide / denom;
            if (tHit <= 0.0f || tHit >= 1.0f) continue;
            const float hx = imgX + tHit * (params_.micX - imgX);
            const float hz = imgZ + tHit * (params_.micZ - imgZ);
            const float u = ((hx - ax) * ex + (hz - az) * ez) / (len * len);
            if (u < -0.10f || u > 1.10f) continue;

            const float erDirG = sourceDirGainLocked(imgX, imgZ);
            pushErTapLocked(imgX, sy, imgZ, wallReflLow, wallReflHigh, scatterAtt, 0.85f * wallNorm * erDirG, fromRight);
        }

        // Floor & Ceiling 1st-order reflections
        const float ceilShapeFactor = (params_.ceilShape == 0) ? 1.0f : (params_.ceilShape == 3 ? 1.06f : 0.92f);
        pushErTapLocked(sx, -sy, sz, floorReflLow, floorReflHigh, scatterAtt, 0.82f, fromRight);
        pushErTapLocked(sx, 2.0f * H - sy, sz, ceilReflLow * ceilShapeFactor, ceilReflHigh * ceilShapeFactor, scatterAtt, 0.82f, fromRight);
    }

    static bool paramsNearEqualLocked(const Params& a, const Params& b) noexcept {
        auto ne = [](float x, float y) { return std::fabs(x - y) > 1.0e-4f; };
        if (ne(a.width, b.width) || ne(a.depth, b.depth) || ne(a.height, b.height)) return false;
        if (ne(a.srcX, b.srcX) || ne(a.srcZ, b.srcZ) || ne(a.srcY, b.srcY) || ne(a.srcWidth, b.srcWidth)) return false;
        if (ne(a.micX, b.micX) || ne(a.micZ, b.micZ) || ne(a.micY, b.micY)) return false;
        if (ne(a.micYaw, b.micYaw) || ne(a.srcYaw, b.srcYaw)) return false;
        if (ne(a.clutter, b.clutter)) return false;
        if (a.sourceMode != b.sourceMode || a.micMode != b.micMode || a.qualityMode != b.qualityMode) return false;
        if (a.wallMat != b.wallMat || a.floorMat != b.floorMat || a.ceilMat != b.ceilMat || a.ceilShape != b.ceilShape) return false;
        if (a.polyCount != b.polyCount || a.openingCount != b.openingCount || a.customObsCount != b.customObsCount) return false;
        for (int i = 0; i < a.polyCount && i < kMaxPolyVerts; ++i) {
            if (ne(a.polyX[i], b.polyX[i]) || ne(a.polyZ[i], b.polyZ[i]) || a.wallMats[i] != b.wallMats[i]) return false;
        }
        for (int i = 0; i < a.openingCount && i < kMaxOpenings; ++i) {
            const auto& oa = a.openings[i]; const auto& ob = b.openings[i];
            if (oa.wallIdx != ob.wallIdx || oa.type != ob.type || oa.curtain != ob.curtain ||
                ne(oa.t0, ob.t0) || ne(oa.t1, ob.t1) || ne(oa.openRatio, ob.openRatio)) return false;
        }
        for (int i = 0; i < a.customObsCount && i < kMaxObstacles; ++i) {
            const auto& oa = a.customObs[i]; const auto& ob = b.customObs[i];
            if (oa.shape != ob.shape || oa.mat != ob.mat || oa.isCeil != ob.isCeil ||
                ne(oa.x, ob.x) || ne(oa.z, ob.z) || ne(oa.rx, ob.rx) || ne(oa.rz, ob.rz) || ne(oa.angle, ob.angle)) return false;
        }
        return true;
    }

    void rebuildAcousticsLocked() {
        const auto& wMat = getMaterial(params_.wallMat);
        const auto& fMat = getMaterial(params_.floorMat);
        const auto& cMat = getMaterial(params_.ceilMat);

        const float W = params_.width;
        const float D = params_.depth;
        const float H = params_.height;

        // Exact polygon floor area (Shoelace) and perimeter
        const int n = std::clamp(params_.polyCount, 3, kMaxPolyVerts);
        float area2 = 0.0f;
        float perim = 0.0f;
        for (int i = 0; i < n; ++i) {
            const int j = (i + 1) % n;
            const float ax = params_.polyX[i] * W;
            const float az = params_.polyZ[i] * D;
            const float bx = params_.polyX[j] * W;
            const float bz = params_.polyZ[j] * D;
            area2 += (ax * bz - bx * az);
            perim += std::hypot(bx - ax, bz - az);
        }
        const float areaFloor = std::max(1.0f, std::fabs(area2) * 0.5f);
        const float perimeter = std::max(4.0f, perim);

        const float ceilVolMult = (params_.ceilShape == 0) ? 1.0f : (params_.ceilShape == 1 ? 1.25f : (params_.ceilShape == 2 ? 1.15f : 1.32f));
        const float V = areaFloor * H * ceilVolMult;
        const float areaWalls = perimeter * H;
        const float areaCeil  = areaFloor * ((params_.ceilShape == 0) ? 1.0f : 1.18f);
        const float S = areaWalls + areaFloor + areaCeil;

        const float clutterLow  = params_.clutter * 0.16f;
        const float clutterHigh = params_.clutter * 0.34f;

        const float avgAlphaLow = std::clamp(
            (areaWalls * wMat.alphaLow + areaFloor * fMat.alphaLow + areaCeil * cMat.alphaLow) / S + clutterLow,
            0.015f, 0.92f);
        const float avgAlphaHigh = std::clamp(
            (areaWalls * wMat.alphaHigh + areaFloor * fMat.alphaHigh + areaCeil * cMat.alphaHigh) / S + clutterHigh,
            0.020f, 0.96f);

        float rt60Low  = std::clamp(0.161f * V / (-S * std::log(1.0f - avgAlphaLow)), 0.08f, 12.0f);
        float rt60High = std::clamp(0.161f * V / (-S * std::log(1.0f - avgAlphaHigh)), 0.06f, 10.0f);
        const float mfp = 4.0f * V / std::max(1.0f, S);

        const float dx = params_.srcX - params_.micX;
        const float dy = params_.srcY - params_.micY;
        const float dz = params_.srcZ - params_.micZ;
        const float directDist = std::sqrt(dx*dx + dy*dy + dz*dz);

        float dL, dR, gL, gR, shL, shR;
        computeEarResponseLocked(dx, dz, directDist, dL, dR, gL, gR, shL, shR);
        directDelayL_ = std::clamp(static_cast<int>(dL + 0.5f), 1, kMaxDelaySamples - 2);
        directDelayR_ = std::clamp(static_cast<int>(dR + 0.5f), 1, kMaxDelaySamples - 2);
        directDelayTargetL_ = std::clamp(dL, 1.0f, static_cast<float>(kMaxDelaySamples - 3));
        directDelayTargetR_ = std::clamp(dR, 1.0f, static_cast<float>(kMaxDelaySamples - 3));
        if (!delayInitDone_) {
            directDelaySmoothL_ = directDelayTargetL_;
            directDelaySmoothR_ = directDelayTargetR_;
            delayInitDone_ = true;
        }
        const float srcDirG = sourceDirGainLocked(params_.micX, params_.micZ);
        directGainL_  = std::min(1.0f, gL * 1.1f * srcDirG);
        directGainR_  = std::min(1.0f, gR * 1.1f * srcDirG);
        directShadowL_ = shL;
        directShadowR_ = shR;

        erTaps_.clear();
        if (delayInitDone_) erEnv_ = 0.0f; // brief fade-in eliminates crackle on drag/wall edit
        const float wReflL = std::sqrt(std::max(0.01f, 1.0f - wMat.alphaLow));
        const float wReflH = std::sqrt(std::max(0.01f, 1.0f - wMat.alphaHigh));
        const float fReflL = std::sqrt(std::max(0.01f, 1.0f - fMat.alphaLow));
        const float fReflH = std::sqrt(std::max(0.01f, 1.0f - fMat.alphaHigh));
        const float cReflL = std::sqrt(std::max(0.01f, 1.0f - cMat.alphaLow));
        const float cReflH = std::sqrt(std::max(0.01f, 1.0f - cMat.alphaHigh));

        rebuildClutterLocked();
        if (params_.sourceMode == 1) {
            const float halfW = params_.srcWidth * 0.5f;
            const float lx = std::clamp(params_.srcX - halfW, 0.2f, W - 0.2f);
            const float rx = std::clamp(params_.srcX + halfW, 0.2f, W - 0.2f);
            addPolygonReflectionsLocked(lx, params_.srcY, params_.srcZ, false, wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
            addPolygonReflectionsLocked(rx, params_.srcY, params_.srcZ, true,  wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
            addUnifiedRayReflectionsLocked(lx, params_.srcY, params_.srcZ, false, wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
            addUnifiedRayReflectionsLocked(rx, params_.srcY, params_.srcZ, true,  wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
        } else {
            addPolygonReflectionsLocked(params_.srcX, params_.srcY, params_.srcZ, false, wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
            addUnifiedRayReflectionsLocked(params_.srcX, params_.srcY, params_.srcZ, false, wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
        }
        // Deduplicate & energy-merge overlapping near-field taps (< 1.5 ms) to eliminate
        // image-source + ray-tracer double counting and slapback/flutter echo artifacts
        const int mergeGapSamp = std::max(12, static_cast<int>(0.0015f * sampleRate_));
        if (erTaps_.size() > 1) {
            std::sort(erTaps_.begin(), erTaps_.end(),
                      [](const ErTap& a, const ErTap& b) {
                          return std::min(a.delayL, a.delayR) < std::min(b.delayL, b.delayR);
                      });
            std::vector<ErTap> merged;
            merged.reserve(erTaps_.size());
            for (const auto& t : erTaps_) {
                if (!merged.empty()) {
                    ErTap& prev = merged.back();
                    const int dPrev = std::min(prev.delayL, prev.delayR);
                    const int dCur  = std::min(t.delayL, t.delayR);
                    if (std::abs(dCur - dPrev) < mergeGapSamp) {
                        const float gPrev = prev.gainL + prev.gainR;
                        const float gCur  = t.gainL + t.gainR;
                        // Energy (RMS) merge prevents phase-coherent doubling
                        prev.gainL = std::sqrt(prev.gainL * prev.gainL + t.gainL * t.gainL);
                        prev.gainR = std::sqrt(prev.gainR * prev.gainR + t.gainR * t.gainR);
                        if (gCur > gPrev) {
                            prev.delayL = t.delayL;
                            prev.delayR = t.delayR;
                            prev.dampCoeff = t.dampCoeff;
                            prev.shadowL = t.shadowL;
                            prev.shadowR = t.shadowR;
                            prev.fromRightSrc = t.fromRightSrc;
                        }
                        continue;
                    }
                }
                merged.push_back(t);
            }
            erTaps_.swap(merged);
        }

        // Keep strongest ER taps within predictable real-time CPU budget (Ultra: 96, ECO: 48)
        const bool usedGpu = lastUsedGpu_.load(std::memory_order_relaxed);
        const size_t maxErTaps = usedGpu ? 192u : 96u;
        if (erTaps_.size() > maxErTaps) {
            std::partial_sort(erTaps_.begin(), erTaps_.begin() + static_cast<ptrdiff_t>(maxErTaps), erTaps_.end(),
                              [](const ErTap& a, const ErTap& b) {
                                  return (a.gainL + a.gainR) > (b.gainL + b.gainR);
                              });
            erTaps_.resize(maxErTaps);
        }
        // Tiny MLP v2 control-rate acoustic calibration (18->48->48->6, geometry & ray-tracing aware).
        // Runs once per scene rebuild (~0.03 ms), AFTER erTaps_ merging/truncation so it sees true
        // concavity, opening leakage, LOS occlusion, measured ER mean free path ratio, and ER density.
        auto computeConcavity = [&]() -> float {
            if (n < 4) return 0.0f;
            struct Pt { float x, z; };
            Pt pts[kMaxPolyVerts];
            for (int i = 0; i < n; ++i) pts[i] = { params_.polyX[i] * W, params_.polyZ[i] * D };
            std::sort(pts, pts + n, [](const Pt& a, const Pt& b) {
                return (a.x < b.x) || (a.x == b.x && a.z < b.z);
            });
            auto cross = [](const Pt& o, const Pt& a, const Pt& b) {
                return (a.x - o.x) * (b.z - o.z) - (a.z - o.z) * (b.x - o.x);
            };
            Pt hull[kMaxPolyVerts * 2];
            int k = 0;
            for (int i = 0; i < n; ++i) {
                while (k >= 2 && cross(hull[k - 2], hull[k - 1], pts[i]) <= 0.0f) --k;
                hull[k++] = pts[i];
            }
            for (int i = n - 2, t = k + 1; i >= 0; --i) {
                while (k >= t && cross(hull[k - 2], hull[k - 1], pts[i]) <= 0.0f) --k;
                hull[k++] = pts[i];
            }
            const int hn = std::max(0, k - 1);
            if (hn < 3) return 0.0f;
            float hArea2 = 0.0f;
            for (int i = 0; i < hn; ++i) {
                const int j = (i + 1) % hn;
                hArea2 += (hull[i].x * hull[j].z - hull[j].x * hull[i].z);
            }
            const float hullArea = std::max(areaFloor, std::fabs(hArea2) * 0.5f);
            return std::clamp(1.0f - areaFloor / hullArea, 0.0f, 1.0f);
        };
        const float polyConcavity = computeConcavity();

        float openAreaSum = 0.0f;
        for (int i = 0; i < params_.openingCount; ++i) {
            const auto& op = params_.openings[i];
            if (op.wallIdx >= n || op.curtain == 2) continue;
            const int wi = static_cast<int>(op.wallIdx);
            const int wj = (wi + 1) % n;
            const float segLen = std::hypot((params_.polyX[wj] - params_.polyX[wi]) * W,
                                            (params_.polyZ[wj] - params_.polyZ[wi]) * D);
            const float opSpan = std::clamp(op.t1 - op.t0, 0.0f, 1.0f);
            const float opH = (op.type == 0) ? (H * 0.55f) : (H * 0.80f);
            const float baseOpen = (op.type == 2) ? std::max(0.25f, op.openRatio) : op.openRatio;
            const float effOpen = std::clamp(baseOpen, 0.0f, 1.0f) * (op.curtain == 1 ? 0.55f : 1.0f);
            openAreaSum += segLen * opSpan * opH * effOpen;
        }
        const float openingRatioVal = std::clamp(openAreaSum / std::max(1.0f, areaWalls), 0.0f, 1.0f);

        auto isDirectOccluded = [&]() -> float {
            const float ax = params_.srcX, az = params_.srcZ, ay = params_.srcY;
            const float bx = params_.micX, bz = params_.micZ, by = params_.micY;
            const float sdx = bx - ax, sdz = bz - az;
            // 1) Concave wall self-occlusion
            for (int i = 0; i < n; ++i) {
                const int j = (i + 1) % n;
                const float cx = params_.polyX[i] * W, cz = params_.polyZ[i] * D;
                const float edx = params_.polyX[j] * W - cx, edz = params_.polyZ[j] * D - cz;
                const float denom = sdx * edz - sdz * edx;
                if (std::fabs(denom) < 1e-6f) continue;
                const float t = ((cx - ax) * edz - (cz - az) * edx) / denom;
                const float u = ((cx - ax) * sdz - (cz - az) * sdx) / denom;
                if (t > 0.02f && t < 0.98f && u > 0.01f && u < 0.99f) return 1.0f;
            }
            // 2) Custom height-bounded obstacle occlusion
            const float segLenSq = sdx * sdx + sdz * sdz;
            if (segLenSq > 1e-4f) {
                for (int oi = 0; oi < params_.customObsCount; ++oi) {
                    const auto& ob = params_.customObs[oi];
                    float yBot = 0.0f, yTop = H;
                    inferObstacleHeightRange(ob, H, yBot, yTop);
                    if (yTop <= yBot + 0.02f) continue;
                    const float tClosest = std::clamp(((ob.x - ax) * sdx + (ob.z - az) * sdz) / segLenSq, 0.02f, 0.98f);
                    const float hy = ay + (by - ay) * tClosest;
                    if (hy < yBot || hy > yTop) continue;
                    const float px = ax + sdx * tClosest, pz = az + sdz * tClosest;
                    const float rad = std::max(0.12f, 0.5f * (ob.rx + ob.rz));
                    const float ddx = px - ob.x, ddz = pz - ob.z;
                    if (ddx * ddx + ddz * ddz <= rad * rad) return 1.0f;
                }
            }
            return 0.0f;
        };
        const float directOccludedVal = isDirectOccluded();

        const float erDensityVal = std::clamp(static_cast<float>(erTaps_.size()) / 192.0f, 0.0f, 1.0f);
        float erMfpRatioVal = 1.0f;
        float erSkewnessVal = 0.2f;
        float dirEnergyAsymVal = 0.1f;
        if (!erTaps_.empty()) {
            double sumPathM = 0.0, sumW = 0.0, sumT = 0.0, sumEL = 0.0, sumER = 0.0;
            for (const auto& t : erTaps_) {
                const float avgSamp = 0.5f * static_cast<float>(t.delayL + t.delayR);
                const float tMs = (avgSamp / sampleRate_) * 1000.0f;
                const float eL = t.gainL * t.gainL;
                const float eR = t.gainR * t.gainR;
                const float wE = static_cast<double>(eL + eR) + 1e-12;
                sumPathM += static_cast<double>(tMs * 0.001f) * static_cast<double>(kSpeedOfSound);
                sumW += wE;
                sumT += wE * static_cast<double>(tMs);
                sumEL += static_cast<double>(eL);
                sumER += static_cast<double>(eR);
            }
            const float meanPathM = static_cast<float>(sumPathM / static_cast<double>(erTaps_.size()));
            erMfpRatioVal = std::clamp(meanPathM / std::max(0.5f, mfp), 0.1f, 3.0f);
            dirEnergyAsymVal = std::clamp(static_cast<float>(std::fabs(sumEL - sumER) / std::max(1e-9, sumEL + sumER)), 0.0f, 1.0f);
            if (erTaps_.size() >= 3 && sumW > 1e-9) {
                const double meanT = sumT / sumW;
                double m2 = 0.0, m3 = 0.0;
                for (const auto& t : erTaps_) {
                    const float avgSamp = 0.5f * static_cast<float>(t.delayL + t.delayR);
                    const double dt = (static_cast<double>(avgSamp) / sampleRate_) * 1000.0 - meanT;
                    const double wE = static_cast<double>(t.gainL * t.gainL + t.gainR * t.gainR) + 1e-12;
                    m2 += wE * dt * dt;
                    m3 += wE * dt * dt * dt;
                }
                const double var = m2 / sumW;
                const double sd = std::sqrt(std::max(1e-4, var));
                erSkewnessVal = std::clamp(static_cast<float>((m3 / sumW) / (sd * sd * sd)), -2.0f, 2.0f);
            }
        }

        // v3 shape-discriminating polygon features: parallel wall ratio & narrowest bottleneck chord
        float parallelPairRatioVal = 0.8f;
        float minNeckRatioVal = 0.8f;
        {
            float ux[kMaxPolyVerts], uz[kMaxPolyVerts];
            for (int i = 0; i < n; ++i) {
                const int j = (i + 1) % n;
                const float ex = (params_.polyX[j] - params_.polyX[i]) * W;
                const float ez = (params_.polyZ[j] - params_.polyZ[i]) * D;
                const float len = std::max(1e-4f, std::hypot(ex, ez));
                ux[i] = ex / len;
                uz[i] = ez / len;
            }
            int parCount = 0;
            for (int i = 0; i < n; ++i) {
                bool hasPar = false;
                for (int j = 0; j < n; ++j) {
                    if (j == i || j == (i + 1) % n || j == (i + n - 1) % n) continue;
                    const float d = std::fabs(ux[i] * ux[j] + uz[i] * uz[j]);
                    if (d > 0.96f) { hasPar = true; break; } // within ~16 deg of parallel
                }
                if (hasPar) ++parCount;
            }
            parallelPairRatioVal = std::clamp(static_cast<float>(parCount) / static_cast<float>(std::max(1, n)), 0.0f, 1.0f);

            const float diag = std::max(1.0f, std::hypot(W, D));
            float minChord = diag;
            if (n >= 4) {
                for (int i = 0; i < n; ++i) {
                    const float ax = params_.polyX[i] * W, az = params_.polyZ[i] * D;
                    for (int j = i + 2; j < n; ++j) {
                        if (i == 0 && j == n - 1) continue; // adjacent wrap
                        const float ch = std::hypot(params_.polyX[j] * W - ax, params_.polyZ[j] * D - az);
                        if (ch > 0.25f && ch < minChord) minChord = ch;
                    }
                }
                minNeckRatioVal = std::clamp(minChord / diag, 0.08f, 1.0f);
            } else {
                minNeckRatioVal = std::clamp(std::min(W, D) / diag, 0.2f, 1.0f);
            }
        }

        remotejsfx::SandboxReverbModel::Input mlIn{};
        mlIn.widthM = W;
        mlIn.depthM = D;
        mlIn.heightM = H;
        mlIn.trueVolumeM3 = V;
        mlIn.trueMfpM = mfp;
        mlIn.alphaLow = avgAlphaLow;
        mlIn.alphaHigh = avgAlphaHigh;
        mlIn.scatter = std::clamp(
            0.6f * wMat.scatter + 0.2f * fMat.scatter + 0.2f * cMat.scatter, 0.0f, 1.0f);
        mlIn.ceilShape = params_.ceilShape;
        mlIn.clutter = params_.clutter;
        mlIn.obsCount = params_.customObsCount;
        mlIn.srcMicDistM = directDist;
        mlIn.concavity = polyConcavity;
        mlIn.openingRatio = openingRatioVal;
        mlIn.directOccluded = directOccludedVal;
        mlIn.erMfpRatio = erMfpRatioVal;
        mlIn.erDensity = erDensityVal;
        mlIn.parallelPairRatio = parallelPairRatioVal;
        mlIn.minNeckRatio = minNeckRatioVal;
        mlIn.erSkewness = erSkewnessVal;
        mlIn.dirEnergyAsym = dirEnergyAsymVal;
        const auto mlOut = remotejsfx::SandboxReverbModel::predict(mlIn);
        rt60Low  = std::clamp(rt60Low  * mlOut.rt60LowMul,  0.08f, 12.0f);
        rt60High = std::clamp(rt60High * mlOut.rt60HighMul, 0.06f, 10.0f);
#if defined(__ANDROID__)
        __android_log_print(ANDROID_LOG_INFO, "RemoteJSFX",
            "[SBX_MLP] v3 conc=%.2f open=%.2f occ=%.0f par=%.2f neck=%.2f skew=%+.2f asym=%.2f -> rtL=%.2f rtH=%.2f tilt=%.2f ER=%.2f diff=%+.2f diffr=%.2f ds=%.2f",
            polyConcavity, openingRatioVal, directOccludedVal,
            parallelPairRatioVal, minNeckRatioVal, erSkewnessVal, dirEnergyAsymVal,
            mlOut.rt60LowMul, mlOut.rt60HighMul, mlOut.hfDampTilt,
            mlOut.erLateGainMul, mlOut.diffusionAdd, mlOut.diffractionCut, mlOut.doubleSlope);
#endif

        // 1/sqrt(tapCount) normalization keeps Ultra/ECO and GPU/CPU loudness-matched with natural depth
        erNorm_ = std::clamp(std::sqrt(24.0f / std::max(1.0f, static_cast<float>(erTaps_.size()))) * mlOut.erLateGainMul, 0.24f, 1.28f);

        float minErMs = 999.0f;
        for (const auto& t : erTaps_) {
            const float ms = (std::min(t.delayL, t.delayR) / sampleRate_) * 1000.0f;
            if (ms < minErMs) minErMs = ms;
        }

        // Non-uniform, widely spaced prime-like 16-ch FDN ratios (ECO uses 8, Ultra uses 16)
        // Eliminates uniform comb-filter clustering (boxiness) and cuts CPU load in half vs 32ch
        static constexpr float kBaseRatios[kFdnChannels] = {
            1.000f, 1.087f, 1.181f, 1.283f, 1.399f, 1.523f, 1.657f, 1.793f,
            1.949f, 2.111f, 2.287f, 2.473f, 2.677f, 2.887f, 3.119f, 3.361f
        };
        // Imperceptible micro-modulation (4-14s per cycle) removes metallic ringing with zero wave wobble
        static constexpr float kLfoHz[kFdnChannels] = {
            0.070f, 0.083f, 0.097f, 0.109f, 0.123f, 0.137f, 0.149f, 0.163f,
            0.179f, 0.191f, 0.203f, 0.217f, 0.229f, 0.241f, 0.257f, 0.271f
        };
        const float baseTankMs = std::clamp((mfp / kSpeedOfSound) * 1000.0f * 2.15f, 10.0f, 82.0f);
        const float modDepthMs = 0.0f; // Pure physical static tank (zero LFO wave/phase-interference swell)
        modDepthSamples_ = modDepthMs * 0.001f * sampleRate_;
        // Adaptive pre-delay before FDN creates a natural depth gap between ER and late tail
        const float latePreDelayMs = std::clamp((mfp / kSpeedOfSound) * 1000.0f * 0.45f, 8.0f, 34.0f);
        latePreDelaySamples_ = std::clamp(static_cast<int>(latePreDelayMs * 0.001f * sampleRate_), 1, kPreDelayMask - 1);

        for (int c = 0; c < kFdnChannels; ++c) {
            const float lineMs = std::clamp(baseTankMs * kBaseRatios[c], 10.0f, 240.0f);
            const int len = std::clamp(static_cast<int>(lineMs * 0.001f * sampleRate_), 240, kFdnMaxLine - 96);
            fdnLenTarget_[c] = static_cast<float>(len);
            if (!fdnLenInitDone_) fdnLen_[c] = fdnLenTarget_[c];
            lfoInc_[c] = 2.0 * kPi * static_cast<double>(kLfoHz[c]) / static_cast<double>(sampleRate_);

            const float lineSec = static_cast<float>(len) / sampleRate_;
            // v3 double-slope coupled-room decay: stagger early half (fast) vs late half (slow coupled zone)
            const float dsSpread = mlOut.doubleSlope * 0.24f;
            const float chRtScale = (c < (kFdnChannels / 2)) ? (1.0f - dsSpread) : (1.0f + dsSpread);
            const float chRtLow = std::clamp(rt60Low * chRtScale, 0.08f, 12.0f);
            const float effRtHigh = std::min(rt60High * chRtScale, chRtLow * 0.62f);
            const float gLow  = std::pow(10.0f, -3.0f * lineSec / chRtLow);
            const float gHigh = std::pow(10.0f, -3.0f * lineSec / std::max(0.06f, effRtHigh));
            fdnGain_[c] = std::clamp(gLow, 0.08f, 0.985f);
            const float ratio = (gLow > 0.01f) ? std::clamp(gHigh / gLow, 0.08f, 0.88f) : 0.40f;
            fdnDamp_[c] = std::clamp((1.0f - ratio + 0.18f) * mlOut.hfDampTilt, 0.22f, 0.92f);
        }

        // Gentle velvet diffuser gain
        const float diffG = std::clamp(0.62f + params_.clutter * 0.10f + mlOut.diffusionAdd, 0.50f, 0.78f);
        for (int s = 0; s < kDiffStages; ++s) {
            diffL_[s].g = diffG - s * 0.022f;
            diffR_[s].g = diffG - s * 0.022f;
        }

        // Warm silky wet-bus air roll-off coeff (~5.2 - 7.8 kHz depending on size & clutter)
        const float warmFc = std::clamp(7800.0f - params_.clutter * 1800.0f - mlOut.diffractionCut * 1500.0f - std::min(V, 1200.0f) * 1.4f, 3600.0f, 8200.0f);
        wetToneCoeff_ = std::exp(-2.0f * static_cast<float>(kPi) * warmFc / sampleRate_);

        // Real 3D Low-Frequency Room Modes (40-300 Hz) for Ultra mode standing-wave realism
        static constexpr int kModeIdx[kMaxRoomModes][3] = {
            {1,0,0},{0,0,1},{0,1,0},{1,0,1},{2,0,0},{0,0,2},
            {1,1,0},{0,1,1},{2,0,1},{1,0,2},{1,1,1},{2,0,2}
        };
        const float sxN = std::clamp(params_.srcX / std::max(0.5f, params_.width), 0.0f, 1.0f);
        const float syN = std::clamp(params_.srcY / std::max(0.5f, params_.height), 0.0f, 1.0f);
        const float szN = std::clamp(params_.srcZ / std::max(0.5f, params_.depth), 0.0f, 1.0f);
        const float mxN = std::clamp(params_.micX / std::max(0.5f, params_.width), 0.0f, 1.0f);
        const float myN = std::clamp(params_.micY / std::max(0.5f, params_.height), 0.0f, 1.0f);
        const float mzN = std::clamp(params_.micZ / std::max(0.5f, params_.depth), 0.0f, 1.0f);
        for (int m = 0; m < kMaxRoomModes; ++m) {
            const float nx = static_cast<float>(kModeIdx[m][0]);
            const float ny = static_cast<float>(kModeIdx[m][1]);
            const float nz = static_cast<float>(kModeIdx[m][2]);
            const float f = 0.5f * kSpeedOfSound * std::sqrt(
                (nx / params_.width) * (nx / params_.width) +
                (ny / params_.height) * (ny / params_.height) +
                (nz / params_.depth) * (nz / params_.depth));
            // Skip sub-28Hz / high modes instead of piling them all onto 32 Hz
            if (f < 28.0f || f > 320.0f) {
                modeGain_[m] = 0.0f;
                modeB0_[m] = 0.0f; modeA1_[m] = 0.0f; modeA2_[m] = 0.0f;
                continue;
            }
            const float w0 = 2.0f * static_cast<float>(kPi) * f / sampleRate_;
            const float q = std::clamp(rt60Low * f * 0.18f, 1.8f, 8.5f);
            const float alpha = std::sin(w0) / (2.0f * q);
            const float a0 = 1.0f + alpha;
            modeB0_[m] = alpha / a0;
            modeA1_[m] = (-2.0f * std::cos(w0)) / a0;
            modeA2_[m] = (1.0f - alpha) / a0;
            const float gSrc = std::cos(nx * static_cast<float>(kPi) * sxN)
                             * std::cos(ny * static_cast<float>(kPi) * syN)
                             * std::cos(nz * static_cast<float>(kPi) * szN);
            const float gMic = std::cos(nx * static_cast<float>(kPi) * mxN)
                             * std::cos(ny * static_cast<float>(kPi) * myN)
                             * std::cos(nz * static_cast<float>(kPi) * mzN);
            const float mg = gSrc * gMic * 0.009f;
            modeGain_[m] = (std::fabs(mg) < 1e-4f) ? 0.0f : mg;
        }

        metrics_.volumeM3 = V;
        metrics_.rt60LowS = rt60Low;
        metrics_.rt60HighS = rt60High;
        // Distance-adaptive microphone preamp gain (compensates pickup sensitivity, never source drive)
        // Partial inverse-distance lift (sqrt(dist)): ~1.0x at 1m, ~1.41x at 2m, ~1.73x at 3m, capped at 2.35x
        micPreampTarget_ = std::clamp(std::sqrt(std::max(1.0f, directDist)), 1.0f, 2.35f);
        fdnLenInitDone_ = true;
        metrics_.directDelayMs = (directDist / kSpeedOfSound) * 1000.0f;
        metrics_.firstErDelayMs = (minErMs < 900.0f) ? minErMs : metrics_.directDelayMs;
        metrics_.meanFreePathM = mfp;
    }

    // Fast branchless-friendly denormal flush
    static inline float flushDenormal(float x) noexcept {
        return (std::fabs(x) < 1.0e-18f) ? 0.0f : x;
    }

    // Smooth parabolic sine approximation for LFO in [-pi, pi] (max err < 0.001)
    static inline float fastSinLfo(float x) noexcept {
        constexpr float B = 4.0f / static_cast<float>(kPi);
        constexpr float C = -4.0f / static_cast<float>(kPi * kPi);
        const float y = B * x + C * x * std::fabs(x);
        return 0.225f * (y * std::fabs(y) - y) + y;
    }

    // 4-point Hermite cubic interpolation with power-of-2 bitmask -> zero-aliasing, zero-branch wrap
    inline float readFdnLinearLocked(int ch, float delaySamples) const noexcept {
        const float rPos = static_cast<float>(fdnWriteIdx_[ch]) - delaySamples;
        const int iFloor = static_cast<int>(std::floor(rPos));
        const float t = rPos - static_cast<float>(iFloor);
        const int i1  = iFloor & kFdnMask;
        const int im1 = (iFloor - 1) & kFdnMask;
        const int i2  = (iFloor + 1) & kFdnMask;
        const int i3  = (iFloor + 2) & kFdnMask;
        const float* __restrict b = fdnBuf_[ch].data();
        const float y0 = b[im1], y1 = b[i1], y2 = b[i2], y3 = b[i3];
        const float c0 = y1;
        const float c1 = 0.5f * (y2 - y0);
        const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        return ((c3 * t + c2) * t + c1) * t + c0;
    }

    void processLateFromErLocked(float inL, float inR, float dSigL, float dSigR,
                                 float erSumL, float erSumR, float& outL, float& outR) {
        // Normalize ER sum by 1/sqrt(tapCount) + smooth rebuild ramp to prevent zipper/click noise
        erEnv_ += (1.0f - erEnv_) * 0.0045f;
        const float erScale = erNorm_ * erEnv_;
        erSumL *= erScale;
        erSumR *= erScale;

        // Adaptive pre-delay before feeding the diffuser/FDN creates a natural front-to-back depth gap
        preDelayL_[preDelayWriteIdx_] = (inL * 0.22f) + erSumL * 0.78f;
        preDelayR_[preDelayWriteIdx_] = ((params_.sourceMode == 1 ? inR : inL) * 0.22f) + erSumR * 0.78f;
        // v8.0 (#6): Linearly interpolated smoothed pre-delay eliminates integer step clicks
        latePreDelaySmooth_ += (static_cast<float>(latePreDelaySamples_) - latePreDelaySmooth_) * 0.0008f;
        const int pdInt = static_cast<int>(latePreDelaySmooth_);
        const float pdFrac = latePreDelaySmooth_ - static_cast<float>(pdInt);
        const int pdRead0 = (preDelayWriteIdx_ - pdInt) & kPreDelayMask;
        const int pdRead1 = (preDelayWriteIdx_ - pdInt - 1) & kPreDelayMask;
        float diffInL = preDelayL_[pdRead0] * (1.0f - pdFrac) + preDelayL_[pdRead1] * pdFrac;
        float diffInR = preDelayR_[pdRead0] * (1.0f - pdFrac) + preDelayR_[pdRead1] * pdFrac;
        preDelayWriteIdx_ = (preDelayWriteIdx_ + 1) & kPreDelayMask;

        // 6-stage cascaded stereo Allpass Diffusers -> velvet attack with zero metallic ringing
        for (int s = 0; s < kDiffStages; ++s) {
            diffInL = diffL_[s].process(diffInL);
            diffInR = diffR_[s].process(diffInR);
        }

        const int activeCh = kFdnChannels;
        float y[kFdnChannels];
        float sum = 0.0f;
        constexpr float kPiF = static_cast<float>(kPi);
        constexpr float kTwoPiF = 2.0f * kPiF;
        for (int c = 0; c < activeCh; ++c) {
            const float ph = static_cast<float>(lfoPhase_[c]) - kPiF;
            const float mod = fastSinLfo(ph) * modDepthSamples_;
            lfoPhase_[c] += lfoInc_[c];
            if (lfoPhase_[c] >= kTwoPiF) lfoPhase_[c] -= kTwoPiF;

            // v8.0 (#6): Slower FDN delay glide (~35ms TC) eliminates bird-chirp Doppler sweep
            fdnLen_[c] += (fdnLenTarget_[c] - fdnLen_[c]) * 0.0006f;
            const float raw = readFdnLinearLocked(c, fdnLen_[c] + mod);
            const float damp = static_cast<float>(fdnDamp_[c]);
            const float lp = flushDenormal(static_cast<float>(fdnLpState_[c]) * damp + raw * (1.0f - damp));
            // Stronger low-mid (~155 Hz) damping clears muddy boxiness inside the feedback tank
            const float hp = flushDenormal(static_cast<float>(fdnHpState_[c]) * 0.980f + lp * 0.020f);
            fdnLpState_[c] = lp;
            fdnHpState_[c] = hp;
            const float damped = lp - hp * 0.48f;
            const float yc = damped * static_cast<float>(fdnGain_[c]);
            y[c] = yc;
            sum += yc;
        }
        const float householder = sum * ((activeCh == 16) ? 0.125f : 0.25f);

        float lateL = 0.0f, lateR = 0.0f;
        const float injScale = (activeCh == 16) ? 0.165f : 0.23f;
        for (int c = 0; c < activeCh; ++c) {
            const float inj = (c & 1) ? diffInR : diffInL;
            const float sign = (c & 2) ? -1.0f : 1.0f;
            const int wi = fdnWriteIdx_[c];
            fdnBuf_[c][wi] = flushDenormal(y[c] - householder + inj * injScale * sign);
            fdnWriteIdx_[c] = (wi + 1) & kFdnMask;
            if ((c ^ (c >> 1)) & 1) lateR += (c & 2) ? -y[c] : y[c];
            else                    lateL += (c & 2) ? -y[c] : y[c];
        }
        const float outNorm = (activeCh == 16) ? 0.285f : 0.35f;
        lateL *= outNorm;
        lateR *= outNorm;

        // Ultra mode: decorrelated 3D low-frequency room mode resonator bank (no mono boxiness)
        if (true) { // Ultra-only 3D room modes
            const float mIn = 0.5f * (inL + ((params_.sourceMode == 1) ? inR : inL));
            float modeSumL = 0.0f, modeSumR = 0.0f;
            for (int m = 0; m < kMaxRoomModes; ++m) {
                const float g = modeGain_[m];
                if (g == 0.0f) continue;
                const float out = flushDenormal(modeB0_[m] * (mIn - modeX2_[m]) - modeA1_[m] * modeY1_[m] - modeA2_[m] * modeY2_[m]);
                modeX2_[m] = modeX1_[m]; modeX1_[m] = mIn;
                modeY2_[m] = modeY1_[m]; modeY1_[m] = out;
                const float mg = out * g;
                modeSumL += mg;
                modeSumR += (m & 1) ? (-0.65f * mg) : (0.65f * mg);
            }
            lateL += modeSumL;
            lateR += modeSumR;
        }

        // Pull back direct ER weight slightly so early reflections support rather than crowd the dry voice
        const float rawWetL = erSumL * 0.30f + lateL * 0.92f;
        const float rawWetR = erSumR * 0.30f + lateR * 0.92f;
        wetToneL_ = flushDenormal(wetToneL_ * wetToneCoeff_ + rawWetL * (1.0f - wetToneCoeff_));
        wetToneR_ = flushDenormal(wetToneR_ * wetToneCoeff_ + rawWetR * (1.0f - wetToneCoeff_));

        // Distance-adaptive microphone preamp compensation (smoothed to prevent zipper noise)
        // Keeps close mics clean/unclipped while naturally lifting distant pickup sensitivity
        micPreampSmooth_ += (micPreampTarget_ - micPreampSmooth_) * 0.002f;
        outL = (dSigL * params_.dry + wetToneL_ * params_.wet) * micPreampSmooth_;
        outR = (dSigR * params_.dry + wetToneR_ * params_.wet) * micPreampSmooth_;
    }

    void processFrameLocked(float inL, float inR, float& outL, float& outR) {
        erBufL_[erWriteIdx_] = inL;
        erBufR_[erWriteIdx_] = (params_.sourceMode == 1) ? inR : inL;

        auto readTap = [&](const std::vector<float>& buf, int delay) -> float {
            int idx = erWriteIdx_ - delay;
            if (idx < 0) idx += kMaxDelaySamples;
            return buf[idx];
        };

        // v8.0 (#6): Slower glide (~42ms TC) avoids pitch-sweep chirps when dragging source/listener
        directDelaySmoothL_ += (directDelayTargetL_ - directDelaySmoothL_) * 0.0005f;
        directDelaySmoothR_ += (directDelayTargetR_ - directDelaySmoothR_) * 0.0005f;
        const int dLi = static_cast<int>(directDelaySmoothL_);
        const float dLf = directDelaySmoothL_ - static_cast<float>(dLi);
        const int dRi = static_cast<int>(directDelaySmoothR_);
        const float dRf = directDelaySmoothR_ - static_cast<float>(dRi);
        float dSigL = (readTap(erBufL_, dLi) * (1.0f - dLf) + readTap(erBufL_, dLi + 1) * dLf) * directGainL_;
        float dSigR = (readTap(erBufR_, dRi) * (1.0f - dRf) + readTap(erBufR_, dRi + 1) * dRf) * directGainR_;
        if (directShadowL_ > 0.001f) {
            directShStateL_ = directShStateL_ * directShadowL_ + dSigL * (1.0f - directShadowL_);
            dSigL = directShStateL_;
        }
        if (directShadowR_ > 0.001f) {
            directShStateR_ = directShStateR_ * directShadowR_ + dSigR * (1.0f - directShadowR_);
            dSigR = directShStateR_;
        }

        float erSumL = 0.0f, erSumR = 0.0f;
        for (auto& t : erTaps_) {
            const auto& srcBuf = t.fromRightSrc ? erBufR_ : erBufL_;
            float sL = readTap(srcBuf, t.delayL) * t.gainL;
            float sR = readTap(srcBuf, t.delayR) * t.gainR;
            t.lpfStateL = t.lpfStateL * t.dampCoeff + sL * (1.0f - t.dampCoeff);
            t.lpfStateR = t.lpfStateR * t.dampCoeff + sR * (1.0f - t.dampCoeff);
            sL = t.lpfStateL;
            sR = t.lpfStateR;
            if (t.shadowL > 0.001f) {
                t.shStateL = t.shStateL * t.shadowL + sL * (1.0f - t.shadowL);
                sL = t.shStateL;
            }
            if (t.shadowR > 0.001f) {
                t.shStateR = t.shStateR * t.shadowR + sR * (1.0f - t.shadowR);
                sR = t.shStateR;
            }
            erSumL += sL;
            erSumR += sR;
        }
        if (++erWriteIdx_ >= kMaxDelaySamples) erWriteIdx_ = 0;

        // Normalize ER sum by 1/sqrt(tapCount) + smooth rebuild ramp to prevent zipper/click noise
        erEnv_ += (1.0f - erEnv_) * 0.0045f;
        const float erScale = erNorm_ * erEnv_;
        erSumL *= erScale;
        erSumR *= erScale;

        // Adaptive pre-delay before feeding the diffuser/FDN creates a natural front-to-back depth gap
        preDelayL_[preDelayWriteIdx_] = (inL * 0.22f) + erSumL * 0.78f;
        preDelayR_[preDelayWriteIdx_] = ((params_.sourceMode == 1 ? inR : inL) * 0.22f) + erSumR * 0.78f;
        // v8.0 (#6): Linearly interpolated smoothed pre-delay eliminates integer step clicks
        latePreDelaySmooth_ += (static_cast<float>(latePreDelaySamples_) - latePreDelaySmooth_) * 0.0008f;
        const int pdInt = static_cast<int>(latePreDelaySmooth_);
        const float pdFrac = latePreDelaySmooth_ - static_cast<float>(pdInt);
        const int pdRead0 = (preDelayWriteIdx_ - pdInt) & kPreDelayMask;
        const int pdRead1 = (preDelayWriteIdx_ - pdInt - 1) & kPreDelayMask;
        float diffInL = preDelayL_[pdRead0] * (1.0f - pdFrac) + preDelayL_[pdRead1] * pdFrac;
        float diffInR = preDelayR_[pdRead0] * (1.0f - pdFrac) + preDelayR_[pdRead1] * pdFrac;
        preDelayWriteIdx_ = (preDelayWriteIdx_ + 1) & kPreDelayMask;

        // 6-stage cascaded stereo Allpass Diffusers -> velvet attack with zero metallic ringing
        for (int s = 0; s < kDiffStages; ++s) {
            diffInL = diffL_[s].process(diffInL);
            diffInR = diffR_[s].process(diffInR);
        }

        const int activeCh = kFdnChannels;
        float y[kFdnChannels];
        float sum = 0.0f;
        constexpr float kPiF = static_cast<float>(kPi);
        constexpr float kTwoPiF = 2.0f * kPiF;
        for (int c = 0; c < activeCh; ++c) {
            const float ph = static_cast<float>(lfoPhase_[c]) - kPiF;
            const float mod = fastSinLfo(ph) * modDepthSamples_;
            lfoPhase_[c] += lfoInc_[c];
            if (lfoPhase_[c] >= kTwoPiF) lfoPhase_[c] -= kTwoPiF;

            // v8.0 (#6): Slower FDN delay glide (~35ms TC) eliminates bird-chirp Doppler sweep
            fdnLen_[c] += (fdnLenTarget_[c] - fdnLen_[c]) * 0.0006f;
            const float raw = readFdnLinearLocked(c, fdnLen_[c] + mod);
            const float damp = static_cast<float>(fdnDamp_[c]);
            const float lp = flushDenormal(static_cast<float>(fdnLpState_[c]) * damp + raw * (1.0f - damp));
            // Stronger low-mid (~155 Hz) damping clears muddy boxiness inside the feedback tank
            const float hp = flushDenormal(static_cast<float>(fdnHpState_[c]) * 0.980f + lp * 0.020f);
            fdnLpState_[c] = lp;
            fdnHpState_[c] = hp;
            const float damped = lp - hp * 0.48f;
            const float yc = damped * static_cast<float>(fdnGain_[c]);
            y[c] = yc;
            sum += yc;
        }
        const float householder = sum * ((activeCh == 16) ? 0.125f : 0.25f);

        float lateL = 0.0f, lateR = 0.0f;
        const float injScale = (activeCh == 16) ? 0.165f : 0.23f;
        for (int c = 0; c < activeCh; ++c) {
            const float inj = (c & 1) ? diffInR : diffInL;
            const float sign = (c & 2) ? -1.0f : 1.0f;
            const int wi = fdnWriteIdx_[c];
            fdnBuf_[c][wi] = flushDenormal(y[c] - householder + inj * injScale * sign);
            fdnWriteIdx_[c] = (wi + 1) & kFdnMask;
            if ((c ^ (c >> 1)) & 1) lateR += (c & 2) ? -y[c] : y[c];
            else                    lateL += (c & 2) ? -y[c] : y[c];
        }
        const float outNorm = (activeCh == 16) ? 0.285f : 0.35f;
        lateL *= outNorm;
        lateR *= outNorm;

        // Ultra mode: decorrelated 3D low-frequency room mode resonator bank (no mono boxiness)
        if (true) { // Ultra-only 3D room modes
            const float mIn = 0.5f * (inL + ((params_.sourceMode == 1) ? inR : inL));
            float modeSumL = 0.0f, modeSumR = 0.0f;
            for (int m = 0; m < kMaxRoomModes; ++m) {
                const float g = modeGain_[m];
                if (g == 0.0f) continue;
                const float out = flushDenormal(modeB0_[m] * (mIn - modeX2_[m]) - modeA1_[m] * modeY1_[m] - modeA2_[m] * modeY2_[m]);
                modeX2_[m] = modeX1_[m]; modeX1_[m] = mIn;
                modeY2_[m] = modeY1_[m]; modeY1_[m] = out;
                const float mg = out * g;
                modeSumL += mg;
                modeSumR += (m & 1) ? (-0.65f * mg) : (0.65f * mg);
            }
            lateL += modeSumL;
            lateR += modeSumR;
        }

        // Pull back direct ER weight slightly so early reflections support rather than crowd the dry voice
        const float rawWetL = erSumL * 0.30f + lateL * 0.92f;
        const float rawWetR = erSumR * 0.30f + lateR * 0.92f;
        wetToneL_ = flushDenormal(wetToneL_ * wetToneCoeff_ + rawWetL * (1.0f - wetToneCoeff_));
        wetToneR_ = flushDenormal(wetToneR_ * wetToneCoeff_ + rawWetR * (1.0f - wetToneCoeff_));

        // Distance-adaptive microphone preamp compensation (smoothed to prevent zipper noise)
        // Keeps close mics clean/unclipped while naturally lifting distant pickup sensitivity
        micPreampSmooth_ += (micPreampTarget_ - micPreampSmooth_) * 0.002f;
        outL = (dSigL * params_.dry + wetToneL_ * params_.wet) * micPreampSmooth_;
        outR = (dSigR * params_.dry + wetToneR_ * params_.wet) * micPreampSmooth_;
    }

    mutable std::mutex mutex_;
    std::atomic<bool> enabled_{ false };
    std::atomic<float> envPeakL_{ 0.0f };
    std::atomic<float> envPeakR_{ 0.0f };
    float sampleRate_ = 48000.0f;
    Params params_{};
    Metrics metrics_{};

    std::vector<float> erBufL_;
    std::vector<float> erBufR_;
    int erWriteIdx_ = 0;
    std::vector<ErTap> erTaps_;
    std::vector<ClutterObj> clutterObjs_;

    Allpass diffL_[kDiffStages];
    Allpass diffR_[kDiffStages];

    int directDelayL_ = 1, directDelayR_ = 1;
    float directGainL_ = 0.8f, directGainR_ = 0.8f;
    float directShadowL_ = 0.0f, directShadowR_ = 0.0f;
    float directShStateL_ = 0.0f, directShStateR_ = 0.0f;
    float adaaX1L_ = 0.0f, adaaX1R_ = 0.0f;

    std::vector<float> fdnBuf_[kFdnChannels];
    int    fdnWriteIdx_[kFdnChannels]{};
    float  fdnLen_[kFdnChannels]{};
    double fdnGain_[kFdnChannels]{};
    double fdnDamp_[kFdnChannels]{};
    double fdnLpState_[kFdnChannels]{};
    double fdnHpState_[kFdnChannels]{};
    double lfoPhase_[kFdnChannels]{};
    double lfoInc_[kFdnChannels]{};
    float  modDepthSamples_ = 36.0f;
    float  wetToneCoeff_ = 0.40f;
    float  erNorm_ = 1.0f;
    float  micPreampTarget_ = 1.35f;
    float  micPreampSmooth_ = 1.35f;
    float  directDelayTargetL_ = 1.0f, directDelayTargetR_ = 1.0f;
    float  directDelaySmoothL_ = 1.0f, directDelaySmoothR_ = 1.0f;
    bool   delayInitDone_ = false;
    float  fdnLenTarget_[kFdnChannels]{};
    bool   fdnLenInitDone_ = false;
    std::atomic<bool>  lastUsedGpu_{ false };
    std::atomic<int>   lastRayCount_{ 0 };
    std::atomic<float> lastGpuMs_{ 0.0f };
    std::atomic<int64_t> lastGpuDispatchMs_{ 0 };
    std::atomic<bool>    gpuFailed_{ false };
#if defined(__ANDROID__)
    SandboxGpuRayTracer gpuTracer_;
#endif
    float  erEnv_ = 1.0f;
    std::vector<float> preDelayL_;
    std::vector<float> preDelayR_;
    int    preDelayWriteIdx_ = 0;
    int    latePreDelaySamples_ = 384;
    float  latePreDelaySmooth_ = 384.0f;
    float  wetToneL_ = 0.0f;
    float  wetToneR_ = 0.0f;
    float  modeB0_[kMaxRoomModes]{};
    float  modeA1_[kMaxRoomModes]{};
    float  modeA2_[kMaxRoomModes]{};
    float  modeGain_[kMaxRoomModes]{};
    float  modeX1_[kMaxRoomModes]{}, modeX2_[kMaxRoomModes]{};
    float  modeY1_[kMaxRoomModes]{}, modeY2_[kMaxRoomModes]{};

    bool     exciterActive_ = false;
    int      exciterType_ = 0;
    int      exciterPos_ = 0;
    int      exciterLen_ = 0;
    float    exciterPhase_ = 0.0f;
    float    exciterPrev_ = 0.0f;
    float    exciterLp_ = 0.0f;
    uint32_t rngState_ = 0x13579BDFu;
};

} // namespace remotejsfx
