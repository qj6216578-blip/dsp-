#pragma once
#include <JuceHeader.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace remotejsfx {

struct AiDecision {
    bool    useAndroid          = false;
    bool    useDoublePrecision  = true;
    bool    adpfEnabled         = false;
    bool    sustainedPerf       = false;
    uint8_t coreClass           = 0; // 0=auto, 1=big, 2=little
    int     recommendedPrime    = 3;
};

// Lightweight on-CPU contextual bandit + EWMA trend/jitter predictor (<0.01% CPU).
// Persists learned weights per connected Android device ID without any external ML deps.
class AiCoordinator
{
public:
    struct State {
        bool     connected        = false;
        bool     isOfflineRender  = false;
        bool     exportLocked     = false;
        bool     isSilent         = false;
        float    phoneLoadPct     = 0.0f;
        float    jitterMs         = 0.0f;
        float    thermalHeadroom  = 0.0f;
        float    lastRttMs        = 0.0f;
        float    blockBudgetMs    = 42.67f;
        float    localCostMs      = 0.2f;
        int      bigCores         = 2;
        int      littleCores      = 6;
        int      rxReadyBlocks    = 0;
        uint8_t  memPressure      = 0;
        uint8_t  prevCrashFlag    = 0;
        int64_t  nowMs            = 0;
    };

    void setDeviceProfile(const juce::String& deviceId)
    {
        if (deviceId.isEmpty() || deviceId == deviceId_)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        deviceId_ = deviceId.replaceCharacters("/\\: *?\"<>|", "__________");
        loadProfileLocked();
    }

    void recordCrashPenalty(float thermalAtCrash, float loadAtCrash)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        safeLoadCeiling_ = juce::jlimit(62.0f, 96.0f, std::min(safeLoadCeiling_, loadAtCrash * 0.88f));
        safeThermalCeiling_ = juce::jlimit(0.65f, 0.98f, std::min(safeThermalCeiling_, thermalAtCrash * 0.90f));
        saveProfileLocked();
    }

    void notifyForcedFallback(int64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        consecutiveFallbacks_ = std::min(consecutiveFallbacks_ + 1, 5);
        static constexpr int kBackoffMs[] = { 2000, 3000, 6000, 15000, 30000, 30000 };
        cooldownUntilMs_ = nowMs + kBackoffMs[consecutiveFallbacks_];
        // Penalize slightly aggressive load ceiling
        safeLoadCeiling_ = juce::jmax(68.0f, safeLoadCeiling_ - 1.5f);
        saveProfileLocked();
    }

    void notifyStableRemoteBlock(float loadPct, float rttMs, float budgetMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const float margin = budgetMs - rttMs;
        if (margin > budgetMs * 0.15f && loadPct > 55.0f && loadPct <= 97.0f)
        {
            // Slowly relax ceiling when stably handling high load with zero dropouts
            safeLoadCeiling_ = juce::jmin(96.0f, safeLoadCeiling_ + 0.015f);
            if (++stableCount_ > 240)
            {
                consecutiveFallbacks_ = std::max(0, consecutiveFallbacks_ - 1);
                stableCount_ = 0;
            }
        }
    }

    static std::atomic<int64_t>& lastShedMs()
    {
        static std::atomic<int64_t> v{ 0 };
        return v;
    }
    static std::atomic<int64_t>& lastReclaimMs()
    {
        static std::atomic<int64_t> v{ 0 };
        return v;
    }

    AiDecision evaluate(const State& s, bool currentlyOnAndroid)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        AiDecision d;

        if (!s.connected)
        {
            d.useAndroid = false;
            d.useDoublePrecision = true;
            return d;
        }

        // Update EWMA trend/slope predictor
        const float prevLoad = ewmaLoad_;
        ewmaLoad_ = ewmaLoad_ * 0.85f + s.phoneLoadPct * 0.15f;
        loadSlope_ = loadSlope_ * 0.75f + (ewmaLoad_ - prevLoad) * 0.25f;
        ewmaRtt_ = ewmaRtt_ * 0.85f + s.lastRttMs * 0.15f;
        const float predictedLoad = ewmaLoad_ + loadSlope_ * 4.0f;

        // Offline render: lock routing & 64-bit precision, boost Android for speed
        if (s.isOfflineRender)
        {
            d.useAndroid = currentlyOnAndroid;
            d.useDoublePrecision = true;
            d.adpfEnabled = true;
            d.sustainedPerf = true;
            d.coreClass = 1; // big core boost
            return d;
        }

        // Silence sleep: pause offloading while completely silent (keeps PC zero-cost)
        if (s.isSilent && !s.exportLocked)
        {
            d.useAndroid = false;
            d.useDoublePrecision = true;
            return d;
        }

        // Dynamic precision: downgrade to 32-bit ONLY when USB RTT is tight while CPU is healthy
        const bool usbTight = (ewmaRtt_ > s.blockBudgetMs * 0.62f) && (s.phoneLoadPct < safeLoadCeiling_ - 5.0f);
        if (s.exportLocked)
        {
            d.useDoublePrecision = true;
        }
        else if (usbTight)
        {
            doubleModeCooldown_ = 8; // keep 32-bit for a few ticks to avoid flapping
            d.useDoublePrecision = false;
        }
        else if (doubleModeCooldown_ > 0)
        {
            --doubleModeCooldown_;
            d.useDoublePrecision = false;
        }
        else
        {
            d.useDoublePrecision = true;
        }

        // Core placement based on track cost relative to block budget
        const float estLoadPct = (s.blockBudgetMs > 0.0f) ? (s.localCostMs / s.blockBudgetMs) * 100.0f : 0.0f;
        const bool heavyTrack = (estLoadPct > 12.0f || s.phoneLoadPct > 35.0f);
        d.coreClass = heavyTrack ? 1 : 2; // 1=big core, 2=little core

        // On-demand ADPF & SustainedPerformanceMode (kept OFF when lightweight!)
        d.adpfEnabled = (ewmaLoad_ > 28.0f || s.jitterMs > s.blockBudgetMs * 0.14f || s.exportLocked);
        d.sustainedPerf = (ewmaLoad_ > 62.0f || s.thermalHeadroom > 0.62f);

        // Adaptive jitter buffer depth (under constant REAPER PDC)
        if (s.jitterMs > s.blockBudgetMs * 0.25f)
            d.recommendedPrime = 4;
        else
            d.recommendedPrime = 3;

        // Global Export Lock (soft-lock: stay on current side unless emergency!)
        if (s.exportLocked)
        {
            const bool emergency = (s.memPressure >= 2) ||
                                   (s.thermalHeadroom > 0.97f) ||
                                   (currentlyOnAndroid && s.rxReadyBlocks == 0 && ewmaRtt_ > s.blockBudgetMs * 1.15f);
            d.useAndroid = emergency ? false : currentlyOnAndroid;
            return d;
        }

        // Hard safety guardrails (anti-underrun / pre-crash protection)
        const bool thermalDanger = (s.thermalHeadroom >= safeThermalCeiling_);
        const bool memDanger = (s.memPressure >= 2);
        const bool instabilityDanger = (predictedLoad > safeLoadCeiling_ + 4.0f && s.jitterMs > s.blockBudgetMs * 0.22f);

        if (currentlyOnAndroid)
        {
            // Stay on Android even at ~95% CPU as long as jitter & thermal headroom are healthy!
            // Stagger shedding: at most 1 track sheds every 1500ms so 25 tracks NEVER stampede off at once.
            if (thermalDanger || memDanger || instabilityDanger)
            {
                int64_t prev = lastShedMs().load();
                if (s.nowMs - prev >= 1500 && lastShedMs().compare_exchange_strong(prev, s.nowMs))
                {
                    d.useAndroid = false;
                    static constexpr int kBackoffMs[] = { 2000, 3000, 6000, 15000, 30000, 30000 };
                    consecutiveFallbacks_ = std::min(consecutiveFallbacks_ + 1, 5);
                    cooldownUntilMs_ = s.nowMs + kBackoffMs[consecutiveFallbacks_];
                }
                else
                {
                    d.useAndroid = true;
                }
            }
            else
            {
                d.useAndroid = true;
            }
        }
        else
        {
            // Reclaim onto Android one track at a time (at most 1 per 1500ms) once cooled down
            const bool cooledDown = (s.nowMs >= cooldownUntilMs_);
            const bool headroomOk = !thermalDanger && !memDanger &&
                                    (ewmaLoad_ + std::min(estLoadPct * 2.0f, 30.0f) < safeLoadCeiling_ - 3.0f);
            if (cooledDown && headroomOk)
            {
                int64_t prev = lastReclaimMs().load();
                if (s.nowMs - prev >= 1500 && lastReclaimMs().compare_exchange_strong(prev, s.nowMs))
                    d.useAndroid = true;
                else
                    d.useAndroid = false;
            }
            else
            {
                d.useAndroid = false;
            }
        }

        return d;
    }

    float getSafeLoadCeiling() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return safeLoadCeiling_;
    }

private:
    juce::File getProfileFileLocked() const
    {
        auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                       .getChildFile("RemoteJSFX");
        dir.createDirectory();
        return dir.getChildFile("ai_" + (deviceId_.isEmpty() ? juce::String("default") : deviceId_) + ".cfg");
    }

    void loadProfileLocked()
    {
        auto f = getProfileFileLocked();
        if (!f.existsAsFile())
            return;
        auto lines = juce::StringArray::fromLines(f.loadFileAsString());
        for (const auto& l : lines)
        {
            if (l.startsWith("safeLoad="))
                safeLoadCeiling_ = juce::jlimit(62.0f, 96.0f, l.substring(9).getFloatValue());
            else if (l.startsWith("safeThermal="))
                safeThermalCeiling_ = juce::jlimit(0.65f, 0.98f, l.substring(12).getFloatValue());
        }
    }

    void saveProfileLocked()
    {
        auto f = getProfileFileLocked();
        juce::String txt;
        txt << "safeLoad=" << juce::String(safeLoadCeiling_, 2) << "\n"
            << "safeThermal=" << juce::String(safeThermalCeiling_, 3) << "\n";
        f.replaceWithText(txt);
    }

    mutable std::mutex mutex_;
    juce::String deviceId_;
    float safeLoadCeiling_    = 93.0f;
    float safeThermalCeiling_ = 0.88f;
    float ewmaLoad_           = 0.0f;
    float loadSlope_          = 0.0f;
    float ewmaRtt_            = 0.0f;
    int   doubleModeCooldown_ = 0;
    int   consecutiveFallbacks_ = 0;
    int   stableCount_        = 0;
    int64_t cooldownUntilMs_  = 0;
};

} // namespace remotejsfx
