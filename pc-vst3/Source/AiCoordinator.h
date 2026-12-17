#pragma once
#include <JuceHeader.h>
#include "DiagnosticLog.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace remotejsfx {

struct AiDecision {
    bool    useAndroid         = false;
    bool    preWarmLocal       = false;
    bool    useDoublePrecision = true;
    bool    adpfEnabled        = false;
    bool    sustainedPerf      = false;
    uint8_t coreClass          = 0; // 1=big, 2=little
    int     tracksOnPhone      = 0;
    int     totalTracks        = 0;
    int     shedCount          = 0;
};

class GlobalScheduler
{
public:
    struct TrackSnapshot {
        uint32_t instanceId      = 0;
        int      port            = 19876;
        bool     connected       = false;
        bool     onAndroid       = false;
        bool     isOfflineRender = false;
        bool     exportLocked    = false;
        bool     isSilent        = false;
        float    localCostMs     = 0.1f;
        float    blockBudgetMs   = 42.67f;
        float    lastRttMs       = 0.0f;
        int64_t  nowMs           = 0;
    };

    struct PhoneTelemetry {
        int          port            = 19876;
        juce::String deviceId;
        float        cpuLoadPct      = 0.0f;
        float        jitterMs        = 0.0f;
        float        thermalHeadroom = 0.0f;
        int          bigCores        = 2;
        int          littleCores     = 6;
        uint8_t      memPressure     = 0;
        uint8_t      crashFlag       = 0;
        uint32_t     activeInstances = 0;
        int64_t      nowMs           = 0;
    };

    static GlobalScheduler& instance()
    {
        static GlobalScheduler g;
        return g;
    }

    void unregisterTrack(uint32_t instanceId)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tracks_.erase(instanceId);
    }

    void reportPhoneTelemetry(const PhoneTelemetry& t)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[t.port];
        if (t.deviceId.isNotEmpty() && dev.deviceId != t.deviceId)
        {
            dev.deviceId = t.deviceId.replaceCharacters("/\\: *?\"<>|", "__________");
            loadProfileLocked(dev);
        }

        const float prevLoad = dev.ewmaLoad;
        dev.ewmaLoad = dev.ewmaLoad * 0.72f + t.cpuLoadPct * 0.28f;
        dev.loadSlope = dev.loadSlope * 0.70f + (dev.ewmaLoad - prevLoad) * 0.30f;
        dev.jitterMs = dev.jitterMs * 0.78f + t.jitterMs * 0.22f;
        dev.thermalHeadroom = std::isfinite(t.thermalHeadroom) ? t.thermalHeadroom : 0.0f;
        dev.bigCores = std::max(1, t.bigCores);
        dev.littleCores = std::max(0, t.littleCores);
        dev.memPressure = t.memPressure;
        dev.activeInstances = t.activeInstances;
        dev.lastSeenMs = t.nowMs;

        if (t.crashFlag && !dev.crashRecorded)
        {
            dev.crashRecorded = true;
            const float crashLoad = (t.cpuLoadPct > 20.0f) ? t.cpuLoadPct : 85.0f;
            const float crashTherm = (dev.thermalHeadroom > 0.1f) ? dev.thermalHeadroom : 0.85f;
            dev.safeLoadCeiling = juce::jlimit(62.0f, 96.0f, std::min(dev.safeLoadCeiling, crashLoad * 0.88f));
            dev.safeThermalCeiling = juce::jlimit(0.65f, 0.98f, std::min(dev.safeThermalCeiling, crashTherm * 0.90f));
            saveProfileLocked(dev);
        }
    }

    void reportStableBlock(int port, float rttMs, float budgetMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        dev.ewmaRttMs = dev.ewmaRttMs * 0.88f + rttMs * 0.12f;
        const float margin = budgetMs - rttMs;
        if (margin > budgetMs * 0.18f && dev.ewmaLoad > 50.0f && dev.ewmaLoad <= 96.0f)
        {
            if (++dev.stableBlocks > 800)
            {
                dev.stableBlocks = 0;
                // Only nudge ceiling upward very cautiously if we haven't tripped recently
                if (dev.activeTracksOnPhone >= dev.learnedMaxTracks - 1 && dev.tripStreak == 0)
                    dev.safeLoadCeiling = juce::jmin(96.0f, dev.safeLoadCeiling + 0.5f);
                saveProfileLocked(dev);
            }
        }
    }

    void reportConnectionDrop(int port, int64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        if (nowMs - dev.lastTripMs < 1500) return; // coalesce burst events into 1 trip
        dev.lastTripMs = nowMs;
        dev.tripStreak = std::min(dev.tripStreak + 1, 5);
        dev.stableBlocks = 0;

        // Learn the real track/load ceiling where this phone tripped so we DON'T climb right back into the cliff!
        if (dev.peakTracksBeforeTrip > 1)
        {
            const int targetCap = std::max(1, dev.peakTracksBeforeTrip - 2);
            dev.learnedMaxTracks = (dev.learnedMaxTracks <= 0)
                ? targetCap
                : std::min(dev.learnedMaxTracks, targetCap);
        }
        const float peakL = (dev.peakLoadBeforeTrip > 20.0f) ? dev.peakLoadBeforeTrip : dev.ewmaLoad;
        if (peakL > 25.0f)
            dev.safeLoadCeiling = juce::jlimit(50.0f, 94.0f, std::min(dev.safeLoadCeiling, peakL * 0.88f));

        // Exponential hold time before probing upward again: 10s -> 20s -> 40s -> 80s -> 120s
        static constexpr int kHoldMs[] = { 10000, 20000, 40000, 80000, 120000 };
        dev.reclaimHoldUntilMs = nowMs + kHoldMs[std::min(dev.tripStreak - 1, 4)];
        dev.peakTracksBeforeTrip = 0;
        dev.peakLoadBeforeTrip = 0.0f;
        RJ_LOG("AI_DROP_LEARN", "peakTracks=" + juce::String(dev.learnedMaxTracks)
            + " safeLoad=" + juce::String(dev.safeLoadCeiling, 1)
            + "% holdMs=" + juce::String(kHoldMs[std::min(dev.tripStreak - 1, 4)])
            + " streak=" + juce::String(dev.tripStreak));
        saveProfileLocked(dev);
    }

    AiDecision evaluate(const TrackSnapshot& snap)
    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto& tr = tracks_[snap.instanceId];
        tr.id = snap.instanceId;
        tr.port = snap.port;
        tr.connected = snap.connected;
        tr.onAndroid = snap.onAndroid;
        tr.isOfflineRender = snap.isOfflineRender;
        tr.exportLocked = snap.exportLocked;
        tr.isSilent = snap.isSilent;
        tr.localCostMs = std::max(0.01f, snap.localCostMs);
        tr.blockBudgetMs = snap.blockBudgetMs > 0.0f ? snap.blockBudgetMs : 42.67f;
        tr.lastRttMs = snap.lastRttMs;
        tr.lastUpdateMs = snap.nowMs;

        auto& dev = phones_[snap.port];
        const int totalCores = std::max(1, dev.bigCores + dev.littleCores);
        const float singleCorePct = (tr.localCostMs / tr.blockBudgetMs) * 100.0f;
        tr.estLoadPct = juce::jlimit(0.1f, 85.0f, (singleCorePct * 1.25f) / static_cast<float>(totalCores));
        tr.isHeavy = (singleCorePct > 8.0f);

        if (!tr.initialized)
        {
            tr.initialized = true;
            tr.targetAndroid = false;
            tr.preWarmUntilMs = 0;
        }

        if (snap.nowMs - lastRebalanceMs_ >= 350)
        {
            lastRebalanceMs_ = snap.nowMs;
            rebalanceAllLocked(snap.nowMs);
        }

        int totalTracks = 0;
        int onPhoneCount = 0;
        for (const auto& kv : tracks_)
        {
            if (snap.nowMs - kv.second.lastUpdateMs > 10000) continue;
            ++totalTracks;
            if (kv.second.targetAndroid && kv.second.connected) ++onPhoneCount;
        }

        AiDecision d;
        d.totalTracks = totalTracks;
        d.tracksOnPhone = onPhoneCount;
        d.shedCount = dev.totalSheds;

        if (!snap.connected)
        {
            d.useAndroid = false;
            d.preWarmLocal = false;
            d.useDoublePrecision = true;
            return d;
        }

        if (snap.isOfflineRender)
        {
            d.useAndroid = tr.onAndroid;
            d.preWarmLocal = false;
            d.useDoublePrecision = true;
            d.adpfEnabled = true;
            d.sustainedPerf = true;
            d.coreClass = 1;
            return d;
        }

        if (snap.exportLocked)
        {
            dev.useDoubleMode = true;
            d.useDoublePrecision = true;
        }
        else
        {
            const bool usbTooTight = (dev.ewmaRttMs > tr.blockBudgetMs * 0.68f) && (dev.ewmaLoad < dev.safeLoadCeiling - 5.0f);
            const bool usbRelaxed  = (dev.ewmaRttMs < tr.blockBudgetMs * 0.48f);
            if (usbTooTight)
            {
                if (dev.useDoubleMode)
                    RJ_LOG("PREC", "64b->32b rtt=" + juce::String(dev.ewmaRttMs, 1) + "ms budget=" + juce::String(tr.blockBudgetMs, 1) + "ms");
                dev.useDoubleMode = false;
                dev.doubleCooldownUntilMs = snap.nowMs + 8000;
            }
            else if (!dev.useDoubleMode && snap.nowMs >= dev.doubleCooldownUntilMs && usbRelaxed)
            {
                RJ_LOG("PREC", "32b->64b rtt=" + juce::String(dev.ewmaRttMs, 1) + "ms budget=" + juce::String(tr.blockBudgetMs, 1) + "ms");
                dev.useDoubleMode = true;
            }
            d.useDoublePrecision = dev.useDoubleMode;
        }

        d.coreClass = tr.isHeavy ? 1 : 2;
        d.adpfEnabled = (dev.ewmaLoad > 24.0f || dev.jitterMs > tr.blockBudgetMs * 0.14f || snap.exportLocked);
        d.sustainedPerf = (dev.ewmaLoad > 58.0f || dev.thermalHeadroom > 0.60f);

        if (tr.preWarmUntilMs > 0 && snap.nowMs < tr.preWarmUntilMs)
        {
            d.useAndroid = true;
            d.preWarmLocal = true;
        }
        else
        {
            if (tr.preWarmUntilMs > 0 && snap.nowMs >= tr.preWarmUntilMs)
            {
                tr.preWarmUntilMs = 0;
                tr.targetAndroid = false;
            }
            d.useAndroid = tr.targetAndroid;
            d.preWarmLocal = false;
        }
        return d;
    }

private:
    struct TrackEntry {
        uint32_t id              = 0;
        int      port            = 19876;
        bool     initialized     = false;
        bool     connected       = false;
        bool     onAndroid       = false;
        bool     targetAndroid   = false;
        bool     isOfflineRender = false;
        bool     exportLocked    = false;
        bool     isSilent        = false;
        bool     isHeavy         = false;
        float    localCostMs     = 0.1f;
        float    blockBudgetMs   = 42.67f;
        float    estLoadPct      = 1.0f;
        float    lastRttMs       = 0.0f;
        int      consecutiveFallbacks = 0;
        int64_t  cooldownUntilMs = 0;
        int64_t  preWarmUntilMs  = 0;
        int64_t  lastUpdateMs    = 0;
    };

    struct PhoneEntry {
        juce::String deviceId;
        float        ewmaLoad           = 0.0f;
        float        loadSlope          = 0.0f;
        float        jitterMs           = 0.0f;
        float        thermalHeadroom    = 0.0f;
        float        ewmaRttMs          = 0.0f;
        float        safeLoadCeiling    = 91.0f;
        float        safeThermalCeiling = 0.88f;
        int          bigCores           = 2;
        int          littleCores        = 6;
        int64_t      doubleCooldownUntilMs = 0;
        bool         useDoubleMode      = true;
        int          stableBlocks       = 0;
        int          totalSheds         = 0;
        int          activeTracksOnPhone = 0;
        int          peakTracksBeforeTrip = 0;
        int          learnedMaxTracks   = 0; // 0 = not yet learned
        float        peakLoadBeforeTrip = 0.0f;
        int          tripStreak         = 0;
        int64_t      lastTripMs         = 0;
        int64_t      reclaimHoldUntilMs = 0;
        uint32_t     activeInstances    = 0;
        uint8_t      memPressure        = 0;
        bool         crashRecorded      = false;
        int64_t      lastSeenMs         = 0;
        int64_t      lastShedMs         = 0;
        int64_t      lastReclaimMs      = 0;
    };

    void rebalanceAllLocked(int64_t nowMs)
    {
        for (auto it = tracks_.begin(); it != tracks_.end(); )
        {
            if (nowMs - it->second.lastUpdateMs > 15000) it = tracks_.erase(it);
            else ++it;
        }

        for (auto& kv : tracks_)
        {
            auto& tr = kv.second;
            if (!tr.connected)
            {
                tr.targetAndroid = false;
                tr.preWarmUntilMs = 0;
                continue;
            }
            if (tr.isSilent && !tr.exportLocked && !tr.isOfflineRender)
            {
                tr.targetAndroid = false;
                tr.preWarmUntilMs = 0;
            }
        }

        for (auto& pkv : phones_)
        {
            const int port = pkv.first;
            auto& dev = pkv.second;
            if (nowMs - dev.lastSeenMs > 5000) continue;

            int curOnPhone = 0;
            for (const auto& kv : tracks_)
                if (kv.second.port == port && kv.second.connected && kv.second.targetAndroid)
                    ++curOnPhone;
            dev.activeTracksOnPhone = curOnPhone;
            if (curOnPhone > dev.peakTracksBeforeTrip) dev.peakTracksBeforeTrip = curOnPhone;
            if (dev.ewmaLoad > dev.peakLoadBeforeTrip) dev.peakLoadBeforeTrip = dev.ewmaLoad;

            const float predictedLoad = dev.ewmaLoad + dev.loadSlope * 3.0f;
            const bool thermalDanger = (dev.thermalHeadroom >= dev.safeThermalCeiling);
            const bool memDanger = (dev.memPressure >= 2);
            const bool overloaded = thermalDanger || memDanger ||
                                    (predictedLoad > dev.safeLoadCeiling) ||
                                    (dev.ewmaLoad > dev.safeLoadCeiling - 3.0f && dev.jitterMs > 12.0f);

            if (overloaded)
            {
                if (nowMs - dev.lastShedMs < 1100) continue;

                float deficit = std::max(2.0f, predictedLoad - (dev.safeLoadCeiling - 6.0f));
                std::vector<TrackEntry*> candidates;
                for (auto& kv : tracks_)
                {
                    auto& tr = kv.second;
                    if (tr.port != port || !tr.connected || !tr.targetAndroid || tr.isOfflineRender) continue;
                    if (tr.preWarmUntilMs > 0) continue;
                    if (tr.exportLocked && !(memDanger || dev.thermalHeadroom > 0.97f)) continue;
                    candidates.push_back(&tr);
                }

                if (!candidates.empty())
                {
                    std::sort(candidates.begin(), candidates.end(), [deficit](const TrackEntry* a, const TrackEntry* b) {
                        return std::abs(a->estLoadPct - deficit) < std::abs(b->estLoadPct - deficit);
                    });
                    auto* victim = candidates.front();
                    victim->preWarmUntilMs = (memDanger || dev.thermalHeadroom > 0.96f) ? 0 : (nowMs + 250);
                    if (victim->preWarmUntilMs == 0)
                        victim->targetAndroid = false;
                    static constexpr int kBackoffMs[] = { 2000, 3500, 6000, 12000, 25000, 25000 };
                    victim->consecutiveFallbacks = std::min(victim->consecutiveFallbacks + 1, 5);
                    victim->cooldownUntilMs = nowMs + kBackoffMs[victim->consecutiveFallbacks];
                    if (curOnPhone > 1)
                        dev.learnedMaxTracks = (dev.learnedMaxTracks <= 0) ? (curOnPhone - 1) : std::min(dev.learnedMaxTracks, curOnPhone - 1);
                    dev.tripStreak = std::min(dev.tripStreak + 1, 5);
                    static constexpr int kShedHoldMs[] = { 12000, 24000, 48000, 90000, 120000 };
                    dev.reclaimHoldUntilMs = nowMs + kShedHoldMs[std::min(dev.tripStreak - 1, 4)];
                    dev.lastShedMs = nowMs;
                    ++dev.totalSheds;
                    RJ_LOG("AI_SHED", "inst=" + juce::String(victim->id)
                        + " load=" + juce::String(dev.ewmaLoad, 1)
                        + "% pred=" + juce::String(predictedLoad, 1)
                        + "% onPhone=" + juce::String(curOnPhone)
                        + " cap=" + juce::String(dev.learnedMaxTracks));
                }
            }
            else if (!thermalDanger && !memDanger && nowMs - dev.lastReclaimMs >= 650)
            {
                // If we already learned the phone's real steady-state ceiling, stop BEFORE the cliff!
                const bool atLearnedCap = (dev.learnedMaxTracks > 0 && curOnPhone >= dev.learnedMaxTracks);
                if (atLearnedCap && nowMs < dev.reclaimHoldUntilMs)
                    continue;
                if (atLearnedCap && nowMs >= dev.reclaimHoldUntilMs)
                {
                    // Cautiously probe +1 track after the hold expires
                    dev.learnedMaxTracks = curOnPhone + 1;
                    dev.reclaimHoldUntilMs = nowMs + 25000;
                }
                const float headroom = (dev.safeLoadCeiling - 5.0f) - dev.ewmaLoad;
                if (headroom > 0.5f)
                {
                    TrackEntry* best = nullptr;
                    for (auto& kv : tracks_)
                    {
                        auto& tr = kv.second;
                        if (tr.port != port || !tr.connected || tr.targetAndroid || tr.isSilent || tr.exportLocked || tr.isOfflineRender) continue;
                        if (tr.preWarmUntilMs > 0 || nowMs < tr.cooldownUntilMs) continue;
                        if (tr.estLoadPct <= headroom)
                        {
                            if (!best || tr.estLoadPct > best->estLoadPct)
                                best = &tr;
                        }
                    }
                    if (best)
                    {
                        best->targetAndroid = true;
                        dev.lastReclaimMs = nowMs;
                        RJ_LOG("AI_RECLAIM", "inst=" + juce::String(best->id)
                            + " load=" + juce::String(dev.ewmaLoad, 1)
                            + "% onPhone=" + juce::String(curOnPhone + 1)
                            + " cap=" + juce::String(dev.learnedMaxTracks));
                    }
                }
            }
        }
    }

    static juce::File getProfileFile(const juce::String& devId)
    {
        auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                       .getChildFile("RemoteJSFX");
        dir.createDirectory();
        return dir.getChildFile("ai_" + (devId.isEmpty() ? juce::String("default") : devId) + ".cfg");
    }

    static void loadProfileLocked(PhoneEntry& dev)
    {
        auto f = getProfileFile(dev.deviceId);
        if (!f.existsAsFile()) return;
        for (const auto& l : juce::StringArray::fromLines(f.loadFileAsString()))
        {
            if (l.startsWith("safeLoad="))
                dev.safeLoadCeiling = juce::jlimit(62.0f, 96.0f, l.substring(9).getFloatValue());
            else if (l.startsWith("safeThermal="))
                dev.safeThermalCeiling = juce::jlimit(0.65f, 0.98f, l.substring(12).getFloatValue());
        }
    }

    static void saveProfileLocked(const PhoneEntry& dev)
    {
        auto f = getProfileFile(dev.deviceId);
        juce::String txt;
        txt << "safeLoad=" << juce::String(dev.safeLoadCeiling, 2) << "\n"
            << "safeThermal=" << juce::String(dev.safeThermalCeiling, 3) << "\n";
        f.replaceWithText(txt);
    }

    std::mutex mutex_;
    std::unordered_map<uint32_t, TrackEntry> tracks_;
    std::unordered_map<int, PhoneEntry> phones_;
    int64_t lastRebalanceMs_ = 0;
};

} // namespace remotejsfx
