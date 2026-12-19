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

// Lightweight Master Loudness (BS.1770 K-weighted) + True Peak + Stereo Phase + 64-band Spectrum Analyzer.
// Runs only when Master Meter mode is enabled (zero overhead for normal DSP tracks).
class MasterMeterAnalyzer
{
public:
    static constexpr int kFftOrder = 11; // 2048-point FFT
    static constexpr int kFftSize  = 1 << kFftOrder;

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
        integratedSum_ = 0.0;
        integratedCnt_ = 0;
        lraBlocks_.clear();
        peakHold_.fill(-90.0f);
        avgSmooth_.fill(-90.0f);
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
        }
    }

    void pushBlock(const float* inL, const float* inR, int numSamples, bool monitorEnabled)
    {
        if (!inL || !inR || numSamples <= 0) return;
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return;

        double sumL2 = 0.0, sumR2 = 0.0, sumM2 = 0.0, sumLR = 0.0, sumDiff2 = 0.0;
        double sumK = 0.0;
        float tpL = 0.0f, tpR = 0.0f;

        for (int i = 0; i < numSamples; ++i)
        {
            const float sL = std::isfinite(inL[i]) ? inL[i] : 0.0f;
            const float sR = std::isfinite(inR[i]) ? inR[i] : 0.0f;

            // Simple 4x linear/cubic midpoint oversampled peak approximation (dBTP approx)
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

            // BS.1770 K-weighting biquad cascade (stage 1: high-shelf, stage 2: RLB high-pass)
            const double kL = applyBiquad(applyBiquad(sL, b1_, a1_, kStateL1_, kStateL2_), b2_, a2_, kStateL3_, kStateL4_);
            const double kR = applyBiquad(applyBiquad(sR, b1_, a1_, kStateR1_, kStateR2_), b2_, a2_, kStateR3_, kStateR4_);
            sumK += (kL * kL + kR * kR);

            // Feed FFT FIFO (L+R mono and Max L/R)
            fftInAvg_[static_cast<size_t>(fifoPos_)] = static_cast<float>(m);
            fftInMax_[static_cast<size_t>(fifoPos_)] = (std::fabs(sL) >= std::fabs(sR)) ? sL : sR;
            if (++fifoPos_ >= kFftSize)
            {
                computeSpectrum();
                fifoPos_ = 0;
            }
        }

        const double blockEnergyK = sumK / static_cast<double>(numSamples);
        const double blockSec = static_cast<double>(numSamples) / sampleRate_;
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

        if (momLufs > -70.0f)
        {
            integratedSum_ += momMean;
            ++integratedCnt_;
            if (stLufs > -60.0f)
            {
                lraBlocks_.push_back(stLufs);
                if (lraBlocks_.size() > 200) lraBlocks_.pop_front();
            }
        }

        const float intLufs = (integratedCnt_ > 0) ? energyToLufs(integratedSum_ / integratedCnt_) : -70.0f;
        float lra = 0.0f;
        if (lraBlocks_.size() >= 10)
        {
            std::vector<float> sorted(lraBlocks_.begin(), lraBlocks_.end());
            std::sort(sorted.begin(), sorted.end());
            const float p10 = sorted[sorted.size() / 10];
            const float p95 = sorted[std::min(sorted.size() - 1, (sorted.size() * 95) / 100)];
            lra = std::max(0.0f, p95 - p10);
        }

        const double denom = std::sqrt(sumL2 * sumR2) + 1e-12;
        const float phase = static_cast<float>(juce::jlimit(-1.0, 1.0, sumLR / denom));
        const float width = static_cast<float>(juce::jlimit(0.0, 1.0, std::sqrt(sumDiff2 / (sumM2 + sumDiff2 + 1e-12))));

        lastFrame_.momentary_lufs  = momLufs;
        lastFrame_.short_term_lufs = stLufs;
        lastFrame_.integrated_lufs = intLufs;
        lastFrame_.lra_lu          = lra;
        lastFrame_.true_peak_l_db  = ampToDb(tpL);
        lastFrame_.true_peak_r_db  = ampToDb(tpR);
        lastFrame_.rms_l_db        = ampToDb(static_cast<float>(std::sqrt(sumL2 / numSamples)));
        lastFrame_.rms_r_db        = ampToDb(static_cast<float>(std::sqrt(sumR2 / numSamples)));
        lastFrame_.rms_m_db        = ampToDb(static_cast<float>(std::sqrt(sumM2 / numSamples)));
        lastFrame_.phase_corr      = phase;
        lastFrame_.stereo_width    = width;
        lastFrame_.sample_rate     = static_cast<float>(sampleRate_);
        lastFrame_.flags           = monitorEnabled ? 1u : 0u;
        hasNewFrame_ = true;
    }

    bool consumeFrame(MeterFramePayload& out)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!hasNewFrame_) return false;
        hasNewFrame_ = false;
        out = lastFrame_;
        return true;
    }

private:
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
        auto runFft = [&](const std::array<float, kFftSize>& in, std::array<float, kMeterSpectrumBands>& bands) {
            std::fill(fftBuf_.begin(), fftBuf_.end(), 0.0f);
            for (int i = 0; i < kFftSize; ++i)
                fftBuf_[static_cast<size_t>(i)] = in[static_cast<size_t>(i)] * window_[static_cast<size_t>(i)];
            fft_.performFrequencyOnlyForwardTransform(fftBuf_.data());

            const float minF = 20.0f;
            const float maxF = std::min(20000.0f, static_cast<float>(sampleRate_ * 0.48));
            const float logMin = std::log(minF);
            const float logSpan = std::log(maxF / minF);
            const float scale = 2.0f / static_cast<float>(kFftSize);

            for (int b = 0; b < kMeterSpectrumBands; ++b)
            {
                const float f0 = std::exp(logMin + logSpan * (static_cast<float>(b) / kMeterSpectrumBands));
                const float f1 = std::exp(logMin + logSpan * (static_cast<float>(b + 1) / kMeterSpectrumBands));
                int k0 = std::clamp(static_cast<int>(f0 * kFftSize / sampleRate_), 1, kFftSize / 2 - 1);
                int k1 = std::clamp(static_cast<int>(f1 * kFftSize / sampleRate_), k0 + 1, kFftSize / 2);
                float mag = 0.0f;
                for (int k = k0; k < k1; ++k)
                    mag = std::max(mag, fftBuf_[static_cast<size_t>(k)] * scale);
                bands[static_cast<size_t>(b)] = ampToDb(mag);
            }
        };

        std::array<float, kMeterSpectrumBands> curAvg{}, curMax{};
        runFft(fftInAvg_, curAvg);
        runFft(fftInMax_, curMax);

        for (int b = 0; b < kMeterSpectrumBands; ++b)
        {
            const size_t idx = static_cast<size_t>(b);
            avgSmooth_[idx] = (curAvg[idx] > avgSmooth_[idx])
                ? (avgSmooth_[idx] * 0.40f + curAvg[idx] * 0.60f)
                : (avgSmooth_[idx] * 0.78f + curAvg[idx] * 0.22f);
            peakHold_[idx] = std::max(curMax[idx], peakHold_[idx] - 0.35f);
            lastFrame_.spectrum_avg[b] = avgSmooth_[idx];
            lastFrame_.spectrum_max[b] = peakHold_[idx];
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
    std::array<float, kFftSize> fftInAvg_{};
    std::array<float, kFftSize> fftInMax_{};
    std::array<float, kFftSize * 2> fftBuf_{};
    int fifoPos_ = 0;

    std::deque<double> momentaryWin_;
    std::deque<double> shortTermWin_;
    double integratedSum_ = 0.0;
    int integratedCnt_ = 0;
    std::deque<float> lraBlocks_;

    std::array<float, kMeterSpectrumBands> avgSmooth_{};
    std::array<float, kMeterSpectrumBands> peakHold_{};
    MeterFramePayload lastFrame_{};
    bool hasNewFrame_ = false;
};

} // namespace remotejsfx
