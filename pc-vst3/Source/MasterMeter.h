#pragma once
#include <JuceHeader.h>
#include "protocol.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>

namespace remotejsfx {

// Standards-compliant Master Loudness (ITU-R BS.1770-4 gated Integrated + EBU R 128 Tech 3342
// global LRA) + True Peak + Stereo Phase + Hann-compensated 64-band Spectrum Analyzer.
// Runs only when Master Meter mode is enabled (zero overhead for normal DSP tracks).
class MasterMeterAnalyzer
{
public:
    static constexpr int kFftOrder = 13; // 8192-point FFT (~5.86 Hz/bin at 48 kHz)
    static constexpr int kFftSize  = 1 << kFftOrder;
    static constexpr int kFftHop   = 2048; // 75% overlap (42.67ms @ 48kHz), matches phase fan rate

    // 0.1 LU resolution histogram from -70.0 to +10.0 LUFS (800 bins) for global BS.1770-4 / EBU Tech 3342 gating.
    static constexpr int   kHistBins  = 800;
    static constexpr float kHistMinLu = -70.0f;
    static constexpr float kHistStep  = 0.1f;

    MasterMeterAnalyzer() : fft_(kFftOrder)
    {
        for (int i = 0; i < kFftSize; ++i)
            window_[static_cast<size_t>(i)] = 0.5f * (1.0f - std::cos(2.0f * juce::MathConstants<float>::pi * i / (kFftSize - 1)));
        reset(48000.0);
    }

    void reset(double sampleRate)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sampleRate_ = (sampleRate > 8000.0) ? sampleRate : 48000.0;
        initKWeighting(sampleRate_);
        kStateL1_ = kStateL2_ = kStateR1_ = kStateR2_ = 0.0;
        kStateL3_ = kStateL4_ = kStateR3_ = kStateR4_ = 0.0;
        fifoPos_ = 0;
        prevL_ = prevR_ = 0.0f;
        momentaryWin_.clear();
        shortTermWin_.clear();
        intHist_.fill(0);
        intHistEnergy_.fill(0.0);
        lraHist_.fill(0);
        lraHistEnergy_.fill(0.0);
        lastLraAccumSec_ = 0.0;
        totalElapsedSec_ = 0.0;
        lastIntLufs_ = -70.0f;
        lastLraLu_ = 0.0f;
        peakHold_.fill(-90.0f);
        avgSmooth_.fill(-90.0f);
        phaseSmooth_.fill(-90.0f);
        phaseLrSmooth_.fill(0.0f);
        lastFrame_ = {};
        lastFrame_.momentary_lufs = -70.0f;
        lastFrame_.short_term_lufs = -70.0f;
        lastFrame_.integrated_lufs = -70.0f;
        lastFrame_.true_peak_l_db = -90.0f;
        lastFrame_.true_peak_r_db = -90.0f;
        lastFrame_.rms_l_db = -90.0f;
        lastFrame_.rms_r_db = -90.0f;
        lastFrame_.rms_m_db = -90.0f;
        lastFrame_.phase_corr = 1.0f;
        lastFrame_.sample_rate = static_cast<float>(sampleRate_);
        for (int i = 0; i < kMeterSpectrumBands; ++i)
        {
            lastFrame_.spectrum_avg[i] = -90.0f;
            lastFrame_.spectrum_max[i] = -90.0f;
            lastFrame_.phase_lr_db[i] = 0.0f;
        }
        for (int i = 0; i < kMeterPhaseBins; ++i)
            lastFrame_.phase_bins[i] = -90.0f;
    }

    void pushBlock(const float* inL, const float* inR, int numSamples, bool monitorEnabled)
    {
        if (!inL || !inR || numSamples <= 0) return;
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return;

        double sumL2 = 0.0, sumR2 = 0.0, sumM2 = 0.0, sumLR = 0.0, sumDiff2 = 0.0;
        double sumK = 0.0;
        float tpL = 0.0f, tpR = 0.0f;
        std::array<float, kMeterPhaseBins> blockPhasePeak{};

        for (int i = 0; i < numSamples; ++i)
        {
            const float sL = std::isfinite(inL[i]) ? inL[i] : 0.0f;
            const float sR = std::isfinite(inR[i]) ? inR[i] : 0.0f;

            // Oversampled inter-sample peak approximation (dBTP approx)
            const float mL = 0.5f * (sL + prevL_);
            const float mR = 0.5f * (sR + prevR_);
            tpL = std::max(tpL, std::max(std::fabs(sL), std::fabs(mL)));
            tpR = std::max(tpR, std::max(std::fabs(sR), std::fabs(mR)));
            prevL_ = sL;
            prevR_ = sR;

            const double m = 0.5 * (static_cast<double>(sL) + static_cast<double>(sR));
            const double d = 0.5 * (static_cast<double>(sL) - static_cast<double>(sR));
            sumL2 += static_cast<double>(sL) * sL;
            sumR2 += static_cast<double>(sR) * sR;
            sumM2 += m * m;
            sumDiff2 += d * d;
            sumLR += static_cast<double>(sL) * sR;

            // Real Waves PAZ Position polar histogram: atan2(R - L, |L + R|) -> -90..+90 deg
            // 0 deg = mono/center, -45 deg = hard L, +45 deg = hard R, ±45..±90 deg = instant Anti-Phase.
            const float side = sR - sL;
            const float midAbs = std::fabs(sL + sR);
            const float pAmp = std::sqrt(0.5f * (sL * sL + sR * sR));
            if (pAmp > 1e-4f)
            {
                const float angDeg = std::atan2(side, midAbs) * (180.0f / juce::MathConstants<float>::pi);
                const int pb = std::clamp(static_cast<int>(((angDeg + 90.0f) / 180.0f) * kMeterPhaseBins), 0, kMeterPhaseBins - 1);
                if (pAmp > blockPhasePeak[static_cast<size_t>(pb)])
                    blockPhasePeak[static_cast<size_t>(pb)] = pAmp;
            }

            // BS.1770 K-weighting biquad cascade (stage 1: high-shelf, stage 2: RLB high-pass)
            const double kL = applyBiquad(applyBiquad(sL, b1_, a1_, kStateL1_, kStateL2_), b2_, a2_, kStateL3_, kStateL4_);
            const double kR = applyBiquad(applyBiquad(sR, b1_, a1_, kStateR1_, kStateR2_), b2_, a2_, kStateR3_, kStateR4_);
            sumK += (kL * kL + kR * kR);

            // Feed separate L / R / L+R FFT FIFOs
            const size_t fp = static_cast<size_t>(fifoPos_);
            fftInL_[fp]   = sL;
            fftInR_[fp]   = sR;
            // Waves PAZ Analyzer "L+R" mode sums L and R directly (not (L+R)/2),
            // giving +6 dB for correlated/mono content and +3 dB for uncorrelated stereo.
            fftInAvg_[fp] = sL + sR;
            if (++fifoPos_ >= kFftSize)
            {
                computeSpectrum();
                constexpr int kKeep = kFftSize - kFftHop;
                std::memmove(fftInAvg_.data(), fftInAvg_.data() + kFftHop, static_cast<size_t>(kKeep) * sizeof(float));
                std::memmove(fftInL_.data(),   fftInL_.data()   + kFftHop, static_cast<size_t>(kKeep) * sizeof(float));
                std::memmove(fftInR_.data(),   fftInR_.data()   + kFftHop, static_cast<size_t>(kKeep) * sizeof(float));
                fifoPos_ = kKeep;
            }
        }

        const double blockEnergyK = sumK / static_cast<double>(numSamples);
        const double blockSec = static_cast<double>(numSamples) / sampleRate_;
        totalElapsedSec_ += blockSec;

        const int momCap = std::max(1, static_cast<int>(std::round(0.400 / blockSec)));
        const int stCap  = std::max(1, static_cast<int>(std::round(3.000 / blockSec)));

        momentaryWin_.push_back(blockEnergyK);
        while (static_cast<int>(momentaryWin_.size()) > momCap) momentaryWin_.pop_front();

        shortTermWin_.push_back(blockEnergyK);
        while (static_cast<int>(shortTermWin_.size()) > stCap) shortTermWin_.pop_front();

        double momMean = 0.0;
        for (double v : momentaryWin_) momMean += v;
        momMean /= std::max<size_t>(1, momentaryWin_.size());

        double stMean = 0.0;
        for (double v : shortTermWin_) stMean += v;
        stMean /= std::max<size_t>(1, shortTermWin_.size());

        const float momLufs = energyToLufs(momMean);
        const float stLufs  = energyToLufs(stMean);

        // 1) BS.1770-4 Integrated LUFS global histogram (absolute gate -70 LUFS, relative gate -10 LU)
        if (momLufs > -70.0f)
        {
            const int bin = lufsToBin(momLufs);
            intHist_[static_cast<size_t>(bin)] += 1;
            intHistEnergy_[static_cast<size_t>(bin)] += momMean;
            lastIntLufs_ = computeGatedIntegrated();
        }

        // 2) EBU R 128 Tech 3342 global LRA histogram (sampled every >= 0.2s over entire song)
        if (stLufs > -70.0f && (totalElapsedSec_ - lastLraAccumSec_) >= 0.20)
        {
            lastLraAccumSec_ = totalElapsedSec_;
            const int bin = lufsToBin(stLufs);
            lraHist_[static_cast<size_t>(bin)] += 1;
            lraHistEnergy_[static_cast<size_t>(bin)] += stMean;
            lastLraLu_ = computeGlobalLra();
        }

        const double denom = std::sqrt(sumL2 * sumR2) + 1e-12;
        const float phase = static_cast<float>(juce::jlimit(-1.0, 1.0, sumLR / denom));
        const float width = static_cast<float>(juce::jlimit(0.0, 1.0, std::sqrt(sumDiff2 / (sumM2 + sumDiff2 + 1e-12))));

        lastFrame_.momentary_lufs  = momLufs;
        lastFrame_.short_term_lufs = stLufs;
        lastFrame_.integrated_lufs = lastIntLufs_;
        lastFrame_.lra_lu          = lastLraLu_;
        lastFrame_.true_peak_l_db  = ampToDb(tpL);
        lastFrame_.true_peak_r_db  = ampToDb(tpR);
        lastFrame_.rms_l_db        = ampToDb(static_cast<float>(std::sqrt(sumL2 / numSamples)));
        lastFrame_.rms_r_db        = ampToDb(static_cast<float>(std::sqrt(sumR2 / numSamples)));
        lastFrame_.rms_m_db        = ampToDb(static_cast<float>(std::sqrt(sumM2 / numSamples)));
        lastFrame_.phase_corr      = phase;
        lastFrame_.stereo_width    = width;
        lastFrame_.sample_rate     = static_cast<float>(sampleRate_);
        for (int b = 0; b < kMeterPhaseBins; ++b)
        {
            const size_t idx = static_cast<size_t>(b);
            const float curDb = ampToDb(blockPhasePeak[idx]);
            phaseSmooth_[idx] = (curDb > phaseSmooth_[idx])
                ? curDb
                : std::max(-90.0f, phaseSmooth_[idx] - 2.2f);
            lastFrame_.phase_bins[b] = phaseSmooth_[idx];
        }
        lastFrame_.flags           = (monitorEnabled ? 1u : 0u) | 4u;
        hasNewFrame_ = true;
    }

    double getSampleRate() const { return sampleRate_; }

    bool consumeFrame(MeterFramePayload& out)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!hasNewFrame_) return false;
        hasNewFrame_ = false;
        out = lastFrame_;
        return true;
    }

private:
    static int lufsToBin(float lufs)
    {
        const int b = static_cast<int>(std::floor((lufs - kHistMinLu) / kHistStep));
        return std::clamp(b, 0, kHistBins - 1);
    }

    static float binToLufs(int bin)
    {
        return kHistMinLu + (static_cast<float>(bin) + 0.5f) * kHistStep;
    }

    float computeGatedIntegrated() const
    {
        double ungatedSum = 0.0;
        uint64_t ungatedCnt = 0;
        for (int b = 0; b < kHistBins; ++b)
        {
            const uint32_t c = intHist_[static_cast<size_t>(b)];
            if (c > 0) { ungatedSum += intHistEnergy_[static_cast<size_t>(b)]; ungatedCnt += c; }
        }
        if (ungatedCnt == 0) return -70.0f;
        const float relGate = energyToLufs(ungatedSum / static_cast<double>(ungatedCnt)) - 10.0f;
        const int startBin = lufsToBin(relGate);
        double gatedSum = 0.0;
        uint64_t gatedCnt = 0;
        for (int b = startBin; b < kHistBins; ++b)
        {
            const uint32_t c = intHist_[static_cast<size_t>(b)];
            if (c > 0) { gatedSum += intHistEnergy_[static_cast<size_t>(b)]; gatedCnt += c; }
        }
        return (gatedCnt > 0) ? energyToLufs(gatedSum / static_cast<double>(gatedCnt)) : -70.0f;
    }

    float computeGlobalLra() const
    {
        double ungatedSum = 0.0;
        uint64_t ungatedCnt = 0;
        for (int b = 0; b < kHistBins; ++b)
        {
            const uint32_t c = lraHist_[static_cast<size_t>(b)];
            if (c > 0) { ungatedSum += lraHistEnergy_[static_cast<size_t>(b)]; ungatedCnt += c; }
        }
        if (ungatedCnt < 5) return 0.0f;
        const float relGate = energyToLufs(ungatedSum / static_cast<double>(ungatedCnt)) - 20.0f;
        const int startBin = lufsToBin(relGate);
        uint64_t total = 0;
        for (int b = startBin; b < kHistBins; ++b)
            total += lraHist_[static_cast<size_t>(b)];
        if (total < 5) return 0.0f;

        const uint64_t p10Idx = total / 10;
        const uint64_t p95Idx = (total * 95) / 100;
        uint64_t acc = 0;
        float p10 = 0.0f, p95 = 0.0f;
        bool got10 = false, got95 = false;
        for (int b = startBin; b < kHistBins; ++b)
        {
            acc += lraHist_[static_cast<size_t>(b)];
            if (!got10 && acc >= p10Idx) { p10 = binToLufs(b); got10 = true; }
            if (!got95 && acc >= p95Idx) { p95 = binToLufs(b); got95 = true; break; }
        }
        return (got10 && got95) ? std::max(0.0f, p95 - p10) : 0.0f;
    }

    static float ampToDb(float a)
    {
        return (a > 1e-5f) ? juce::jlimit(-90.0f, 12.0f, 20.0f * std::log10(a)) : -90.0f;
    }

    static float energyToLufs(double e)
    {
        return (e > 1e-10) ? juce::jlimit(-70.0f, 6.0f, static_cast<float>(-0.691 + 10.0 * std::log10(e))) : -70.0f;
    }

    static double applyBiquad(double x, const double b[3], const double a[2], double& z1, double& z2)
    {
        const double y = b[0] * x + z1;
        z1 = b[1] * x - a[0] * y + z2;
        z2 = b[2] * x - a[1] * y;
        return y;
    }

    void initKWeighting(double fs)
    {
        // Standard BS.1770-4 shelf + RLB filter coefficients adapted to sample rate
        const double f0 = 1681.974450955533;
        const double G  = 3.999843853973347;
        const double Q  = 0.7071752369554196;
        const double K  = std::tan(juce::MathConstants<double>::pi * f0 / fs);
        const double Vh = std::pow(10.0, G / 20.0);
        const double Vb = std::pow(Vh, 0.4996667741545416);
        const double a0 = 1.0 + K / Q + K * K;
        b1_[0] = (Vh + Vb * K / Q + K * K) / a0;
        b1_[1] = 2.0 * (K * K - Vh) / a0;
        b1_[2] = (Vh - Vb * K / Q + K * K) / a0;
        a1_[0] = 2.0 * (K * K - 1.0) / a0;
        a1_[1] = (1.0 - K / Q + K * K) / a0;

        const double f2 = 38.13547087602444;
        const double Q2 = 0.5003270373238773;
        const double K2 = std::tan(juce::MathConstants<double>::pi * f2 / fs);
        const double d2 = 1.0 + K2 / Q2 + K2 * K2;
        b2_[0] = 1.0 / d2;
        b2_[1] = -2.0 / d2;
        b2_[2] = 1.0 / d2;
        a2_[0] = 2.0 * (K2 * K2 - 1.0) / d2;
        a2_[1] = (1.0 - K2 / Q2 + K2 * K2) / d2;
    }

    void computeSpectrum()
    {
        // Hann window coherent gain is 0.5 -> scale = 4.0 / N for true sine-wave 0 dBFS calibration!
        const float scale = 4.0f / static_cast<float>(kFftSize);
        auto runFft = [&](const std::array<float, kFftSize>& in, std::array<float, kMeterSpectrumBands>& bands) {
            std::fill(fftBuf_.begin(), fftBuf_.end(), 0.0f);
            for (int i = 0; i < kFftSize; ++i)
                fftBuf_[static_cast<size_t>(i)] = in[static_cast<size_t>(i)] * window_[static_cast<size_t>(i)];
            fft_.performFrequencyOnlyForwardTransform(fftBuf_.data());

            const float minF = 16.0f;
            const float maxF = std::min(20000.0f, static_cast<float>(sampleRate_ * 0.48));
            const float logMin = std::log(minF);
            const float logSpan = std::log(maxF / minF);

            for (int b = 0; b < kMeterSpectrumBands; ++b)
            {
                const float f0 = std::exp(logMin + logSpan * (static_cast<float>(b) / kMeterSpectrumBands));
                const float f1 = std::exp(logMin + logSpan * (static_cast<float>(b + 1) / kMeterSpectrumBands));
                const double fk0 = static_cast<double>(f0) * kFftSize / sampleRate_;
                const double fk1 = static_cast<double>(f1) * kFftSize / sampleRate_;
                const double fkMid = 0.5 * (fk0 + fk1);
                float bandAmp = 0.0f;
                if (fk1 - fk0 < 1.5)
                {
                    // Sub-bin linear interpolation for smooth, accurate low-end (16-125 Hz) curves
                    const int i0 = std::clamp(static_cast<int>(std::floor(fkMid)), 1, kFftSize / 2 - 2);
                    const double frac = std::clamp(fkMid - static_cast<double>(i0), 0.0, 1.0);
                    const double m0 = static_cast<double>(fftBuf_[static_cast<size_t>(i0)] * scale);
                    const double m1 = static_cast<double>(fftBuf_[static_cast<size_t>(i0 + 1)] * scale);
                    bandAmp = static_cast<float>(m0 * (1.0 - frac) + m1 * frac);
                }
                else
                {
                    int k0 = std::clamp(static_cast<int>(fk0), 1, kFftSize / 2 - 1);
                    int k1 = std::clamp(static_cast<int>(fk1), k0 + 1, kFftSize / 2);
                    // Total perceptual band energy sum with Hann ENBW correction (1.5)
                    double pwrSum = 0.0;
                    for (int k = k0; k < k1; ++k)
                    {
                        const double m = static_cast<double>(fftBuf_[static_cast<size_t>(k)] * scale);
                        pwrSum += m * m;
                    }
                    bandAmp = static_cast<float>(std::sqrt(pwrSum / 1.5));
                }
                bands[static_cast<size_t>(b)] = ampToDb(bandAmp);
            }
        };

        std::array<float, kMeterSpectrumBands> curSum{};
        std::array<float, kMeterSpectrumBands> curL{};
        std::array<float, kMeterSpectrumBands> curR{};
        runFft(fftInAvg_, curSum);
        runFft(fftInL_, curL);
        runFft(fftInR_, curR);

        for (int b = 0; b < kMeterSpectrumBands; ++b)
        {
            const size_t idx = static_cast<size_t>(b);
            avgSmooth_[idx] = (curSum[idx] > avgSmooth_[idx])
                ? (avgSmooth_[idx] * 0.35f + curSum[idx] * 0.65f)
                : (avgSmooth_[idx] * 0.78f + curSum[idx] * 0.22f);
            // True Max hold of L+R sum (matches Waves PAZ Max L+R behavior)
            if (curSum[idx] > peakHold_[idx]) peakHold_[idx] = curSum[idx];
            lastFrame_.spectrum_avg[b] = avgSmooth_[idx];
            lastFrame_.spectrum_max[b] = peakHold_[idx];

            // v8.6: DMG-style per-band L-R balance in dB (-72..+72, >0=LEFT, <0=RIGHT)
            float targetLr = 0.0f;
            if (curL[idx] > -78.0f || curR[idx] > -78.0f)
                targetLr = std::clamp(curL[idx] - curR[idx], -72.0f, 72.0f);
            phaseLrSmooth_[idx] = phaseLrSmooth_[idx] * 0.25f + targetLr * 0.75f;
            lastFrame_.phase_lr_db[b] = phaseLrSmooth_[idx];
        }
    }

    std::mutex mutex_;
    juce::dsp::FFT fft_;
    double sampleRate_ = 48000.0;
    double b1_[3]{}, a1_[2]{}, b2_[3]{}, a2_[2]{};
    double kStateL1_ = 0.0, kStateL2_ = 0.0, kStateR1_ = 0.0, kStateR2_ = 0.0;
    double kStateL3_ = 0.0, kStateL4_ = 0.0, kStateR3_ = 0.0, kStateR4_ = 0.0;
    float prevL_ = 0.0f, prevR_ = 0.0f;

    std::array<float, kFftSize> window_{};
    std::array<float, kFftSize> fftInL_{};
    std::array<float, kFftSize> fftInR_{};
    std::array<float, kFftSize> fftInAvg_{};
    std::array<float, kFftSize * 2> fftBuf_{};
    int fifoPos_ = 0;

    std::deque<double> momentaryWin_;
    std::deque<double> shortTermWin_;
    std::array<uint32_t, kHistBins> intHist_{};
    std::array<double,   kHistBins> intHistEnergy_{};
    std::array<uint32_t, kHistBins> lraHist_{};
    std::array<double,   kHistBins> lraHistEnergy_{};
    double lastLraAccumSec_ = 0.0;
    double totalElapsedSec_ = 0.0;
    float lastIntLufs_ = -70.0f;
    float lastLraLu_ = 0.0f;

    std::array<float, kMeterSpectrumBands> avgSmooth_{};
    std::array<float, kMeterSpectrumBands> peakHold_{};
    std::array<float, kMeterPhaseBins>     phaseSmooth_{};
    std::array<float, kMeterSpectrumBands> phaseLrSmooth_{};
    MeterFramePayload lastFrame_{};
    bool hasNewFrame_ = false;
};

} // namespace remotejsfx
