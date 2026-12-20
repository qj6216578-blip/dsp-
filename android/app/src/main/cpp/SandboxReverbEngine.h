#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <vector>

namespace remotejsfx {

// Standalone 2.5D Indoor Acoustic Sandbox Reverb Engine (Phase 1)
// - Pure C++17, zero external dependencies, 0% CPU when disabled.
// - Hybrid physics: Image Source Method (order 0-2) + 8-ch Householder FDN.
// - Supports Mono & Stereo L/R dual emitter sources, 6 mic formats (incl. Binaural HRTF),
//   6 wall/floor/ceiling materials, 4 ceiling shapes, and built-in test exciters.
class SandboxReverbEngine {
public:
    static constexpr double kPi = 3.14159265358979323846;
    static constexpr float  kSpeedOfSound = 343.0f;
    static constexpr int    kMaxMaterials = 6;
    static constexpr int    kFdnChannels = 8;
    static constexpr int    kMaxDelaySamples = 65536; // ~1.36s @ 48kHz

    struct MaterialSpec {
        const char* name;
        float alphaLow;   // ~125-500 Hz absorption
        float alphaHigh;  // ~2-8 kHz absorption
        float scatter;    // 0..1 diffusion/scattering
    };

    static const MaterialSpec& getMaterial(int idx) {
        static constexpr MaterialSpec kMats[kMaxMaterials] = {
            { "瓷砖",   0.015f, 0.025f, 0.08f }, // 0: Tile
            { "混凝土", 0.020f, 0.045f, 0.12f }, // 1: Concrete
            { "石膏板", 0.100f, 0.080f, 0.18f }, // 2: Plaster / Drywall
            { "木板",   0.150f, 0.120f, 0.28f }, // 3: Wood
            { "吸音棉", 0.320f, 0.860f, 0.55f }, // 4: Acoustic Foam
            { "地毯帘", 0.180f, 0.580f, 0.45f }, // 5: Carpet / Curtain
        };
        if (idx < 0) idx = 0;
        if (idx >= kMaxMaterials) idx = kMaxMaterials - 1;
        return kMats[idx];
    }

    struct Params {
        float width = 5.5f;      // X (meters)
        float depth = 7.0f;      // Z (meters)
        float height = 3.0f;     // Y (meters)
        float srcX = 2.75f;
        float srcZ = 2.0f;
        float srcY = 1.4f;
        float srcWidth = 1.2f;   // Stereo L/R emitter spacing (m)
        float micX = 2.75f;
        float micZ = 5.0f;
        float micY = 1.5f;
        float micYaw = 0.0f;     // radians (0 = facing -Z toward front wall)
        float clutter = 0.20f;   // 0..1 furniture/diffusion
        float wet = 0.55f;       // 0..1
        float dry = 0.85f;       // 0..1
        int   sourceMode = 0;    // 0=Mono, 1=Stereo L/R
        int   micMode = 0;       // 0=Binaural, 1=ORTF, 2=AB, 3=XY, 4=MS, 5=Mono
        int   wallMat = 2;
        int   floorMat = 3;
        int   ceilMat = 2;
        int   ceilShape = 0;     // 0=Flat, 1=Gable, 2=Slope, 3=Vault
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
    {
        for (int c = 0; c < kFdnChannels; ++c) {
            fdnBuf_[c].assign(kFdnMaxLine, 0.0f);
        }
        rebuildAcousticsLocked();
    }

    void setSampleRate(float sr) {
        if (sr < 8000.0f || sr > 192000.0f) return;
        std::lock_guard<std::mutex> lk(mutex_);
        sampleRate_ = sr;
        rebuildAcousticsLocked();
    }

    void setEnabled(bool enabled) {
        enabled_.store(enabled, std::memory_order_release);
        if (!enabled) {
            std::lock_guard<std::mutex> lk(mutex_);
            clearBuffersLocked();
        }
    }

    bool isEnabled() const {
        return enabled_.load(std::memory_order_acquire);
    }

    void setParams(const Params& p) {
        std::lock_guard<std::mutex> lk(mutex_);
        params_ = p;
        clampParamsLocked();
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
        clampParamsLocked();
        rebuildAcousticsLocked();
    }

    void setMaterials(int wallMat, int floorMat, int ceilMat, int ceilShape) {
        std::lock_guard<std::mutex> lk(mutex_);
        params_.wallMat   = std::clamp(wallMat, 0, kMaxMaterials - 1);
        params_.floorMat  = std::clamp(floorMat, 0, kMaxMaterials - 1);
        params_.ceilMat   = std::clamp(ceilMat, 0, kMaxMaterials - 1);
        params_.ceilShape = std::clamp(ceilShape, 0, 3);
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

    Metrics getMetrics() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return metrics_;
    }

    // Renders interleaved stereo float32 frames using the internal test exciter
    // (for standalone phone auditioning without PC connection).
    int renderAuditionInterleaved(float* outStereo, int numFrames) {
        if (!outStereo || numFrames <= 0) return 0;
        if (!enabled_.load(std::memory_order_acquire)) {
            std::fill(outStereo, outStereo + numFrames * 2, 0.0f);
            return 0;
        }
        std::lock_guard<std::mutex> lk(mutex_);
        for (int i = 0; i < numFrames; ++i) {
            float dryL = 0.0f, dryR = 0.0f;
            if (exciterActive_) {
                float e = nextExciterSampleLocked();
                if (params_.sourceMode == 1) {
                    // Slight L/R transient offset for stereo source audition
                    dryL = e;
                    dryR = e * 0.92f;
                } else {
                    dryL = e;
                    dryR = e;
                }
            }
            float outL = 0.0f, outR = 0.0f;
            processFrameLocked(dryL, dryR, outL, outR);
            outStereo[i * 2]     = softClip(outL);
            outStereo[i * 2 + 1] = softClip(outR);
        }
        return numFrames * 2;
    }

    // Processes external stereo input (for future PC VST3 Send/Return mode).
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
        for (int i = 0; i < numFrames; ++i) {
            float l = 0.0f, r = 0.0f;
            processFrameLocked(inL ? inL[i] : 0.0f, inR ? inR[i] : 0.0f, l, r);
            outL[i] = softClip(l);
            outR[i] = softClip(r);
        }
    }

private:
    static constexpr int kFdnMaxLine = 8192;

    struct ErTap {
        int   delayL = 0;
        int   delayR = 0;
        float gainL = 0.0f;
        float gainR = 0.0f;
        float dampCoeff = 0.0f;   // 1-pole LPF coeff (0=bright, 0.9=dark)
        float shadowL = 0.0f;     // Binaural contralateral head-shadow L
        float shadowR = 0.0f;     // Binaural contralateral head-shadow R
        float lpfStateL = 0.0f;
        float lpfStateR = 0.0f;
        float shStateL = 0.0f;
        float shStateR = 0.0f;
        bool  fromRightSrc = false;
    };

    static inline float softClip(float x) {
        if (!std::isfinite(x)) return 0.0f;
        if (x > 0.95f)  return 0.95f + 0.05f * std::tanh((x - 0.95f) * 4.0f);
        if (x < -0.95f) return -0.95f + 0.05f * std::tanh((x + 0.95f) * 4.0f);
        return x;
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
            // Clap: crisp multi-tap burst
            float env = std::exp(-t * 6.5f);
            float micro = (t < 0.16f || (t > 0.20f && t < 0.34f)) ? 1.0f : 0.72f;
            float bp = w - 0.65f * exciterPrev_;
            exciterPrev_ = w;
            out = bp * env * micro * 0.85f;
        } else if (exciterType_ == 1) {
            // Impulse
            float env = std::sin(t * static_cast<float>(kPi));
            out = (exciterPos_ < 3 ? 0.95f : 0.0f) + env * 0.2f * w;
        } else if (exciterType_ == 2) {
            // Noise burst (pink-ish)
            float env = (t < 0.08f) ? (t / 0.08f) : std::exp(-(t - 0.08f) * 5.0f);
            exciterLp_ = exciterLp_ * 0.72f + w * 0.28f;
            out = exciterLp_ * env * 1.15f;
        } else {
            // Drum hit (pitched body + snap)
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
        params_.width  = std::clamp(params_.width, 2.0f, 30.0f);
        params_.depth  = std::clamp(params_.depth, 2.0f, 30.0f);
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
    }

    void clearBuffersLocked() {
        std::fill(erBufL_.begin(), erBufL_.end(), 0.0f);
        std::fill(erBufR_.begin(), erBufR_.end(), 0.0f);
        erWriteIdx_ = 0;
        for (int c = 0; c < kFdnChannels; ++c) {
            std::fill(fdnBuf_[c].begin(), fdnBuf_[c].end(), 0.0f);
            fdnWriteIdx_[c] = 0;
            fdnLpState_[c] = 0.0;
        }
        exciterActive_ = false;
    }

    void computeEarResponseLocked(float dx, float dz, float dist, float& delayL, float& delayR,
                                  float& gainL, float& gainR, float& shadowL, float& shadowR) const {
        // Transform direction into mic-local frame (micYaw=0 faces -Z)
        const float fx = -std::sin(params_.micYaw);
        const float fz = -std::cos(params_.micYaw);
        const float rx = std::cos(params_.micYaw);
        const float rz = -std::sin(params_.micYaw);

        const float invD = 1.0f / std::max(0.15f, dist);
        const float ux = dx * invD;
        const float uz = dz * invD;

        const float localFwd   = ux * fx + uz * fz; // +1 ahead
        const float localRight = ux * rx + uz * rz; // +1 right ear

        // Base distance attenuation (clamped so pin-on-pin doesn't blow up)
        const float baseAtt = 1.0f / std::max(0.8f, dist);
        const float baseDelay = dist / kSpeedOfSound * sampleRate_;

        delayL = baseDelay;
        delayR = baseDelay;
        gainL = baseAtt;
        gainR = baseAtt;
        shadowL = 0.0f;
        shadowR = 0.0f;

        switch (params_.micMode) {
            case 0: { // Binaural (HRTF approximation: 18cm ITD + contralateral HF head-shadow)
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
            case 1: { // ORTF (17cm, ±55° cardioids)
                const float itd = (0.085f / kSpeedOfSound) * sampleRate_ * localRight;
                delayL = std::max(1.0f, baseDelay + itd);
                delayR = std::max(1.0f, baseDelay - itd);
                const float cL = std::cos(55.0f * static_cast<float>(kPi) / 180.0f);
                const float sL = std::sin(55.0f * static_cast<float>(kPi) / 180.0f);
                const float dotL = localFwd * cL - localRight * sL;
                const float dotR = localFwd * cL + localRight * sL;
                gainL = baseAtt * (0.5f + 0.5f * dotL);
                gainR = baseAtt * (0.5f + 0.5f * dotR);
                break;
            }
            case 2: { // AB (40cm spaced omnis)
                const float itd = (0.20f / kSpeedOfSound) * sampleRate_ * localRight;
                delayL = std::max(1.0f, baseDelay + itd);
                delayR = std::max(1.0f, baseDelay - itd);
                break;
            }
            case 3: { // XY (coincident ±45° cardioids)
                const float invS = 0.70710678f;
                const float dotL = (localFwd - localRight) * invS;
                const float dotR = (localFwd + localRight) * invS;
                gainL = baseAtt * (0.5f + 0.5f * dotL);
                gainR = baseAtt * (0.5f + 0.5f * dotR);
                break;
            }
            case 4: { // MS (Mid cardioid + Side fig-8 decoded to L/R)
                const float mid = 0.5f + 0.5f * localFwd;
                const float side = localRight * 0.75f;
                gainL = baseAtt * std::clamp(mid - side, 0.0f, 1.5f);
                gainR = baseAtt * std::clamp(mid + side, 0.0f, 1.5f);
                break;
            }
            default: { // Mono omni
                gainL = baseAtt;
                gainR = baseAtt;
                break;
            }
        }
    }

    void addImageReflectionsLocked(float sx, float sy, float sz, bool fromRight,
                                   float wallReflLow, float wallReflHigh,
                                   float floorReflLow, float floorReflHigh,
                                   float ceilReflLow, float ceilReflHigh) {
        const float W = params_.width;
        const float D = params_.depth;
        const float H = params_.height;
        const float mx = params_.micX;
        const float my = params_.micY;
        const float mz = params_.micZ;

        // 1st-order image sources (6 walls) + select 2nd-order horizontal images (4 corners)
        struct Img { float x, y, z; float rLow; float rHigh; };
        const float ceilShapeFactor = (params_.ceilShape == 0) ? 1.0f : (params_.ceilShape == 3 ? 1.06f : 0.92f);
        const Img imgs[] = {
            { -sx,          sy,     sz,         wallReflLow,  wallReflHigh },
            { 2.0f*W - sx,  sy,     sz,         wallReflLow,  wallReflHigh },
            { sx,           sy,    -sz,         wallReflLow,  wallReflHigh },
            { sx,           sy,     2.0f*D - sz,wallReflLow,  wallReflHigh },
            { sx,          -sy,     sz,         floorReflLow, floorReflHigh },
            { sx,           2.0f*H - sy, sz,    ceilReflLow * ceilShapeFactor, ceilReflHigh * ceilShapeFactor },
            // 2nd order horizontal corners
            { -sx,          sy,    -sz,         wallReflLow * wallReflLow, wallReflHigh * wallReflHigh },
            { 2.0f*W - sx,  sy,    -sz,         wallReflLow * wallReflLow, wallReflHigh * wallReflHigh },
            { -sx,          sy,     2.0f*D - sz,wallReflLow * wallReflLow, wallReflHigh * wallReflHigh },
            { 2.0f*W - sx,  sy,     2.0f*D - sz,wallReflLow * wallReflLow, wallReflHigh * wallReflHigh },
        };

        const float scatterAtt = 1.0f - params_.clutter * 0.28f;
        for (const auto& im : imgs) {
            const float dx = im.x - mx;
            const float dy = im.y - my;
            const float dz = im.z - mz;
            const float dist = std::sqrt(dx*dx + dy*dy + dz*dz);
            float dL, dR, gL, gR, shL, shR;
            computeEarResponseLocked(dx, dz, dist, dL, dR, gL, gR, shL, shR);

            ErTap tap;
            tap.delayL = std::clamp(static_cast<int>(dL + 0.5f), 1, kMaxDelaySamples - 2);
            tap.delayR = std::clamp(static_cast<int>(dR + 0.5f), 1, kMaxDelaySamples - 2);
            const float energy = im.rLow * scatterAtt;
            tap.gainL = gL * energy * 1.15f;
            tap.gainR = gR * energy * 1.15f;
            // HF damping proportional to (1 - rHigh/rLow) + clutter
            const float ratio = (im.rLow > 0.01f) ? std::clamp(im.rHigh / im.rLow, 0.1f, 1.0f) : 0.5f;
            tap.dampCoeff = std::clamp((1.0f - ratio) * 0.85f + params_.clutter * 0.18f, 0.02f, 0.88f);
            tap.shadowL = shL;
            tap.shadowR = shR;
            tap.fromRightSrc = fromRight;
            erTaps_.push_back(tap);
        }
    }

    void rebuildAcousticsLocked() {
        const auto& wMat = getMaterial(params_.wallMat);
        const auto& fMat = getMaterial(params_.floorMat);
        const auto& cMat = getMaterial(params_.ceilMat);

        const float W = params_.width;
        const float D = params_.depth;
        const float H = params_.height;

        const float ceilVolMult = (params_.ceilShape == 0) ? 1.0f : (params_.ceilShape == 1 ? 1.25f : (params_.ceilShape == 2 ? 1.15f : 1.32f));
        const float V = W * D * H * ceilVolMult;
        const float areaWalls = 2.0f * (W + D) * H;
        const float areaFloor = W * D;
        const float areaCeil  = W * D * ((params_.ceilShape == 0) ? 1.0f : 1.18f);
        const float S = areaWalls + areaFloor + areaCeil;

        // Effective absorption incl. clutter contribution
        const float clutterLow  = params_.clutter * 0.16f;
        const float clutterHigh = params_.clutter * 0.34f;

        const float avgAlphaLow = std::clamp(
            (areaWalls * wMat.alphaLow + areaFloor * fMat.alphaLow + areaCeil * cMat.alphaLow) / S + clutterLow,
            0.015f, 0.92f);
        const float avgAlphaHigh = std::clamp(
            (areaWalls * wMat.alphaHigh + areaFloor * fMat.alphaHigh + areaCeil * cMat.alphaHigh) / S + clutterHigh,
            0.020f, 0.96f);

        // Eyring RT60 formula
        const float rt60Low  = std::clamp(0.161f * V / (-S * std::log(1.0f - avgAlphaLow)), 0.08f, 12.0f);
        const float rt60High = std::clamp(0.161f * V / (-S * std::log(1.0f - avgAlphaHigh)), 0.06f, 10.0f);

        const float mfp = 4.0f * V / std::max(1.0f, S);

        // Direct path metrics
        const float dx = params_.srcX - params_.micX;
        const float dy = params_.srcY - params_.micY;
        const float dz = params_.srcZ - params_.micZ;
        const float directDist = std::sqrt(dx*dx + dy*dy + dz*dz);
        float dL, dR, gL, gR, shL, shR;
        computeEarResponseLocked(dx, dz, directDist, dL, dR, gL, gR, shL, shR);
        directDelayL_ = std::clamp(static_cast<int>(dL + 0.5f), 1, kMaxDelaySamples - 2);
        directDelayR_ = std::clamp(static_cast<int>(dR + 0.5f), 1, kMaxDelaySamples - 2);
        directGainL_  = std::min(1.0f, gL * 1.1f);
        directGainR_  = std::min(1.0f, gR * 1.1f);
        directShadowL_ = shL;
        directShadowR_ = shR;

        // Build ER taps
        erTaps_.clear();
        const float wReflL = std::sqrt(std::max(0.01f, 1.0f - wMat.alphaLow));
        const float wReflH = std::sqrt(std::max(0.01f, 1.0f - wMat.alphaHigh));
        const float fReflL = std::sqrt(std::max(0.01f, 1.0f - fMat.alphaLow));
        const float fReflH = std::sqrt(std::max(0.01f, 1.0f - fMat.alphaHigh));
        const float cReflL = std::sqrt(std::max(0.01f, 1.0f - cMat.alphaLow));
        const float cReflH = std::sqrt(std::max(0.01f, 1.0f - cMat.alphaHigh));

        if (params_.sourceMode == 1) {
            const float halfW = params_.srcWidth * 0.5f;
            addImageReflectionsLocked(std::clamp(params_.srcX - halfW, 0.2f, W - 0.2f), params_.srcY, params_.srcZ,
                                      false, wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
            addImageReflectionsLocked(std::clamp(params_.srcX + halfW, 0.2f, W - 0.2f), params_.srcY, params_.srcZ,
                                      true, wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
        } else {
            addImageReflectionsLocked(params_.srcX, params_.srcY, params_.srcZ,
                                      false, wReflL, wReflH, fReflL, fReflH, cReflL, cReflH);
        }

        // First ER delay metric
        float minErMs = 999.0f;
        for (const auto& t : erTaps_) {
            const float ms = (std::min(t.delayL, t.delayR) / sampleRate_) * 1000.0f;
            if (ms < minErMs) minErMs = ms;
        }

        // Configure 8-ch Householder FDN delays scaled by mean free path
        static constexpr float kBasePrimes[kFdnChannels] = {
            0.73f, 0.89f, 1.03f, 1.19f, 1.37f, 1.57f, 1.79f, 2.03f
        };
        const float mfpMs = std::clamp((mfp / kSpeedOfSound) * 1000.0f, 8.0f, 55.0f);
        for (int c = 0; c < kFdnChannels; ++c) {
            const float lineMs = std::clamp(mfpMs * kBasePrimes[c], 7.0f, 145.0f);
            const int len = std::clamp(static_cast<int>(lineMs * 0.001f * sampleRate_), 64, kFdnMaxLine - 4);
            fdnLen_[c] = len;

            const float lineSec = static_cast<float>(len) / sampleRate_;
            const float gLow  = std::pow(10.0f, -3.0f * lineSec / rt60Low);
            const float gHigh = std::pow(10.0f, -3.0f * lineSec / rt60High);
            fdnGain_[c] = std::clamp(gLow, 0.1f, 0.992f);
            // Map gHigh/gLow into 1-pole damping coeff
            const float ratio = (gLow > 0.01f) ? std::clamp(gHigh / gLow, 0.05f, 1.0f) : 0.5f;
            fdnDamp_[c] = std::clamp(1.0f - ratio, 0.02f, 0.88f);
        }

        metrics_.volumeM3 = V;
        metrics_.rt60LowS = rt60Low;
        metrics_.rt60HighS = rt60High;
        metrics_.directDelayMs = (directDist / kSpeedOfSound) * 1000.0f;
        metrics_.firstErDelayMs = (minErMs < 900.0f) ? minErMs : metrics_.directDelayMs;
        metrics_.meanFreePathM = mfp;
    }

    void processFrameLocked(float inL, float inR, float& outL, float& outR) {
        erBufL_[erWriteIdx_] = inL;
        erBufR_[erWriteIdx_] = (params_.sourceMode == 1) ? inR : inL;

        auto readTap = [&](const std::vector<float>& buf, int delay) -> float {
            int idx = erWriteIdx_ - delay;
            if (idx < 0) idx += kMaxDelaySamples;
            return buf[idx];
        };

        // Direct path
        float dSigL = readTap(erBufL_, directDelayL_) * directGainL_;
        float dSigR = readTap(erBufR_, directDelayR_) * directGainR_;
        if (directShadowL_ > 0.001f) {
            directShStateL_ = directShStateL_ * directShadowL_ + dSigL * (1.0f - directShadowL_);
            dSigL = directShStateL_;
        }
        if (directShadowR_ > 0.001f) {
            directShStateR_ = directShStateR_ * directShadowR_ + dSigR * (1.0f - directShadowR_);
            dSigR = directShStateR_;
        }

        // Early Reflections (ISM)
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

        // Advance ER ring
        if (++erWriteIdx_ >= kMaxDelaySamples) erWriteIdx_ = 0;

        // 8-channel Householder FDN late tail (double precision filter states for rock-solid decay)
        double y[kFdnChannels];
        double sum = 0.0;
        for (int c = 0; c < kFdnChannels; ++c) {
            int rIdx = fdnWriteIdx_[c] - fdnLen_[c];
            if (rIdx < 0) rIdx += kFdnMaxLine;
            const double raw = static_cast<double>(fdnBuf_[c][rIdx]);
            fdnLpState_[c] = fdnLpState_[c] * fdnDamp_[c] + raw * (1.0 - fdnDamp_[c]);
            y[c] = fdnLpState_[c] * fdnGain_[c];
            sum += y[c];
        }
        const double householder = sum * (2.0 / kFdnChannels);
        const double injectL = static_cast<double>((inL * 0.35f) + erSumL * 0.55f);
        const double injectR = static_cast<double>(((params_.sourceMode == 1 ? inR : inL) * 0.35f) + erSumR * 0.55f);

        float lateL = 0.0f, lateR = 0.0f;
        for (int c = 0; c < kFdnChannels; ++c) {
            const double inj = (c & 1) ? injectR : injectL;
            fdnBuf_[c][fdnWriteIdx_[c]] = static_cast<float>(y[c] - householder + inj * 0.25);
            if (++fdnWriteIdx_[c] >= kFdnMaxLine) fdnWriteIdx_[c] = 0;
            if (c & 1) lateR += static_cast<float>(y[c]);
            else       lateL += static_cast<float>(y[c]);
        }
        lateL *= 0.32f;
        lateR *= 0.32f;

        outL = dSigL * params_.dry + (erSumL + lateL) * params_.wet;
        outR = dSigR * params_.dry + (erSumR + lateR) * params_.wet;
    }

    mutable std::mutex mutex_;
    std::atomic<bool> enabled_{ false };
    float sampleRate_ = 48000.0f;
    Params params_{};
    Metrics metrics_{};

    std::vector<float> erBufL_;
    std::vector<float> erBufR_;
    int erWriteIdx_ = 0;
    std::vector<ErTap> erTaps_;

    int directDelayL_ = 1, directDelayR_ = 1;
    float directGainL_ = 0.8f, directGainR_ = 0.8f;
    float directShadowL_ = 0.0f, directShadowR_ = 0.0f;
    float directShStateL_ = 0.0f, directShStateR_ = 0.0f;

    std::vector<float> fdnBuf_[kFdnChannels];
    int    fdnWriteIdx_[kFdnChannels]{};
    int    fdnLen_[kFdnChannels]{};
    double fdnGain_[kFdnChannels]{};
    double fdnDamp_[kFdnChannels]{};
    double fdnLpState_[kFdnChannels]{};

    // Built-in test exciter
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
