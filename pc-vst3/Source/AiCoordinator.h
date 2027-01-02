#pragma once
#include <array>
#include <JuceHeader.h>
#include "DiagnosticLog.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <map>
#include "BehaviorBrain.h"
#include <unordered_map>
#include <vector>

namespace remotejsfx {

struct AiDecision {
    bool    useAndroid         = false;
    bool    preWarmLocal       = false;
    bool    useDoublePrecision = false; // Online: 32-bit float; Offline: 64-bit double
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
        bool     isPinnedToPhone = false; // Sandbox Reverb: always runs on phone, NEVER shed to PC
        bool     isSilent        = false;
        float    localCostMs     = 0.1f;
        float    androidCostMs   = 0.0f; // real ms reported by Android if available
        float    blockBudgetMs   = 42.67f;
        float    lastRttMs       = 0.0f;
        float    curBandwidthMBs = 0.0f;
        float    compRatio       = 1.0f; // compressed/raw ratio (0.2..1.0)
        juce::String pluginName;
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
        // v8.0: Immortal singleton so background transport threads can never lock a destroyed mutex during exit()
        static GlobalScheduler* g = new GlobalScheduler();
        return *g;
    }

    void setLinkKind(int port, bool isAoa)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        if (dev.isAoaLink != isAoa)
        {
            dev.isAoaLink = isAoa;
            dev.safeBandwidthMBs = defaultBaseBw(isAoa);
            dev.maxGoodBW = dev.safeBandwidthMBs;
            dev.ewmaBandwidthMBs = 0.0f;
            dev.baselineRttMs = 0.0f;
            dev.ewmaRttMs = 0.0f;
            dev.bwProbeStartMs = 0;
            dev.recentResyncCount = 0;
            dev.congestionWaves = 0;
            dev.congestionDangerUntilMs = 0;
            dev.scriptLoadGraceUntilMs = 0;
            dev.playbackWakeGraceUntilMs = 0;
            dev.bwBackoffGraceUntilMs = 0;
            if (dev.deviceId.isNotEmpty())
                loadProfileLocked(dev);
            RJ_LOG("AI_LINK_PROFILE", juce::String(isAoa ? "AOA" : "TCP")
                + " safeBW=" + juce::String(dev.safeBandwidthMBs, 1) + "MB/s"
                + " maxGoodBW=" + juce::String(dev.maxGoodBW, 1) + "MB/s"
                + " cap=" + juce::String(maxBwCap(isAoa), 0) + "MB/s"
                + " safeLoad=" + juce::String(dev.safeLoadCeiling, 1) + "%");
        }
    }

    void unregisterTrack(uint32_t instanceId)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tracks_.erase(instanceId);
    }

    // v6.3: Event-aware grace window when scripts are compiled/loaded on Android.
    // Prevents transient compilation stalls (SCRIPT_ACK bursts) from being misclassified as BW congestion.
    void reportPlaybackWakeGrace(int port, int64_t nowMs = juce::Time::currentTimeMillis())
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        const int64_t until = nowMs + 1800; // 1.8s transport wake grace (absorbs CPU freq ramp & GPU warmup)
        if (until > dev.playbackWakeGraceUntilMs)
            dev.playbackWakeGraceUntilMs = until;
        dev.congestionWaves = 0;
        dev.recentResyncCount = 0;
    }

    void reportScriptLoadGrace(int port, int64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        const int64_t until = nowMs + 2500;
        if (until > dev.scriptLoadGraceUntilMs)
            dev.scriptLoadGraceUntilMs = until;
        const int64_t bwGraceUntil = until + 4000; // 4s post-SCRIPT_ACK drain window
        if (bwGraceUntil > dev.bwBackoffGraceUntilMs)
            dev.bwBackoffGraceUntilMs = bwGraceUntil;
        dev.congestionWaves = 0;
        dev.recentResyncCount = 0;
        dev.congestionDangerUntilMs = 0;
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
            dev.safeLoadCeiling = juce::jlimit(62.0f, 95.0f, std::min(dev.safeLoadCeiling, crashLoad * 0.88f));
            dev.safeThermalCeiling = juce::jlimit(0.65f, 0.98f, std::min(dev.safeThermalCeiling, crashTherm * 0.90f));
            saveProfileLocked(dev);
        }
    }

    // v8.32: Scene-semantic isolation & Wi-Fi Listen-Only Mode
    void setListenOnlyMode(bool enabled)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        listenOnlyMode_ = enabled;
    }
    // v8.35: Receive Phone AI Scheduler handshake & log cooperative state changes
    void reportPhoneAiHandshake(int port, const AiHandshakePayload& p)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        auto& ai = dev.phoneAi;
        ai.advice            = p.advice;
        ai.bigTracks         = p.big_track_count;
        ai.littleTracks      = p.little_track_count;
        ai.rebalanceCount    = p.rebalance_count_lo;
        ai.adpfActive        = (p.flags & 1u) != 0;
        ai.batteryExempt     = (p.flags & 2u) != 0;
        ai.bigLoadPct        = p.big_load_pct;
        ai.littleLoadPct     = p.little_load_pct;
        ai.bigHeadroomPct    = p.big_headroom_pct;
        ai.littleHeadroomPct = p.little_headroom_pct;
        ai.safeCeilingPct    = p.safe_ceiling_pct;
        ai.heaviestTrackPct  = p.heaviest_track_pct;
        ai.phoneBuildCode    = p.build_code;
        ai.confidence        = static_cast<uint8_t>(p.flags2 & 0x03u);
        ai.riskVeto          = (p.flags2 & 0x04u) != 0;
        ai.warmResume        = (p.flags2 & 0x08u) != 0;
        const bool mismatch  = (p.build_code != kAppBuildCode);
        if (mismatch && !ai.versionMismatchLogged)
        {
            ai.versionMismatchLogged = true;
            RJ_LOG("VERSION_MISMATCH", "pc=" + juce::String(kAppBuildCode) + " phone=" + juce::String(p.build_code));
        }
        ai.versionMismatch   = mismatch;
        const int64_t nowMs  = juce::Time::currentTimeMillis();
        ai.lastRxMs          = nowMs;

        // v8.38: Dual-Brain Joint-Decision Negotiation + Shared Team Reward
        const float pcFeat[BehaviorBrain::kFeat] = {
            ai.bigLoadPct / 100.0f, ai.littleLoadPct / 100.0f,
            std::clamp(dev.loadSlope / 50.0f, -1.0f, 1.0f), 0.0f,
            dev.thermalHeadroom, 0.0f,
            dev.memPressure / 2.0f,
            std::clamp(dev.ewmaRttMs / 300.0f, 0.0f, 1.0f),
            std::clamp(dev.jitterMs / 100.0f, 0.0f, 1.0f),
            0.0f, 0.0f,
            std::min(1.0f, static_cast<float>(ai.bigTracks + ai.littleTracks) / 24.0f),
            ai.adpfActive ? 1.0f : 0.0f, ai.batteryExempt ? 1.0f : 0.0f,
            ai.heaviestTrackPct / 100.0f,
            ai.safeCeilingPct / 100.0f
        };
        const auto pcProp = brain_->observeAndPropose(pcFeat);
        const auto joint  = BehaviorBrain::negotiateJointDecision(pcProp, ai.advice, ai.confidence, ai.riskVeto);
        const float teamR = BehaviorBrain::computeTeamReward(ai.bigLoadPct, ai.littleLoadPct, dev.thermalHeadroom, dev.ewmaRttMs, 0, 0, false);
        brain_->recordTeamFeedback(teamR, (ai.bigLoadPct < 30.0f && ai.littleLoadPct < 30.0f));
        ai.jointAction = joint.action;
        ai.riskVeto    = ai.riskVeto || joint.vetoed;
        ai.lastReward  = teamR;

        if (ai.advice != ai.lastLoggedAdvice || ai.warmResume || (nowMs - ai.lastLogMs >= 10000))
        {
            ai.lastLoggedAdvice = ai.advice;
            ai.lastLogMs = nowMs;
            static const char* kAdvNames[] = { "HOLD", "EXPAND_ANY", "EXPAND_BIG", "EXPAND_LITTLE", "SHED_HEAVY" };
            const char* aname = (ai.advice <= 4) ? kAdvNames[ai.advice] : "HOLD";
            RJ_LOG("AI_HANDSHAKE", juce::String("adv=") + aname
                + " big=" + juce::String(ai.bigLoadPct, 1) + "%(n=" + juce::String(ai.bigTracks) + ",h=" + juce::String(ai.bigHeadroomPct, 1) + ")"
                + " lit=" + juce::String(ai.littleLoadPct, 1) + "%(n=" + juce::String(ai.littleTracks) + ",h=" + juce::String(ai.littleHeadroomPct, 1) + ")"
                + " adpf=" + juce::String(ai.adpfActive ? 1 : 0)
                + " batt=" + juce::String(ai.batteryExempt ? 1 : 0)
                + " reb=" + juce::String(ai.rebalanceCount)
                + " ver=" + juce::String(ai.phoneBuildCode)
                + " veto=" + juce::String(ai.riskVeto ? 1 : 0)
                + " warm=" + juce::String(ai.warmResume ? 1 : 0)
                + " joint=" + juce::String(ai.jointAction)
                + " rew=" + juce::String(ai.lastReward, 2));
        }
    }

    AiHandshakePayload buildHandshakePolicy(int port) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        AiHandshakePayload out{};
        out.role = 1; // PC -> Phone policy consensus
        out.flags = 4u; // mixing efficiency mode
        out.build_code = kAppBuildCode;
        auto it = phones_.find(port);
        if (it != phones_.end())
            out.safe_ceiling_pct = it->second.safeLoadCeiling;
        else
            out.safe_ceiling_pct = 86.0f;
        return out;
    }

    bool isListenOnlyMode() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return listenOnlyMode_;
    }
    void reportOfflineActivity(int port, bool entering, int64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        if (!entering)
        {
            dev.lastOfflineEndMs = nowMs;
            dev.playbackWakeGraceUntilMs = std::max(dev.playbackWakeGraceUntilMs, nowMs + 2500);
        }
    }
    void reportTransportSeek(int port, int64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        dev.lastTransportSeekMs = nowMs;
        dev.playbackWakeGraceUntilMs = std::max(dev.playbackWakeGraceUntilMs, nowMs + 1200);
    }
    void reportPluginCost(const juce::String& scriptKey, float costMs)
    {
        if (scriptKey.isEmpty() || !(costMs > 0.0f && std::isfinite(costMs))) return;
        std::lock_guard<std::mutex> lock(mutex_);
        auto& fp = pluginCostMap_[scriptKey];
        if (fp.samples == 0) { fp.medianMs = costMs; fp.p95Ms = costMs; }
        else
        {
            fp.medianMs = fp.medianMs * 0.90f + costMs * 0.10f;
            fp.p95Ms = (costMs > fp.p95Ms) ? (fp.p95Ms * 0.70f + costMs * 0.30f)
                                           : (fp.p95Ms * 0.985f + costMs * 0.015f);
        }
        ++fp.samples;
    }

    static float calcPercentile(const float* buf, int count, float pct)
    {
        if (count <= 0) return 0.0f;
        float tmp[32];
        const int n = std::min(count, 32);
        for (int i = 0; i < n; ++i) tmp[i] = buf[i];
        std::sort(tmp, tmp + n);
        const int idx = std::max(0, std::min(n - 1, static_cast<int>(pct * (n - 1) + 0.5f)));
        return tmp[idx];
    }

    // v6.3 BBR-style closed-loop RTT/BW estimator + deadlock-free recovery/probing.
    void reportStableBlock(int port, float rttMs, float budgetMs, float curBandwidthMBs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        const int64_t nowMs = juce::Time::currentTimeMillis();
        const bool inOfflineCooldown = (dev.lastOfflineEndMs > 0 && (nowMs - dev.lastOfflineEndMs) < 2500);
        const bool inSeekGrace = (dev.lastTransportSeekMs > 0 && (nowMs - dev.lastTransportSeekMs) < 1200);
        const bool inGrace = (nowMs < dev.scriptLoadGraceUntilMs || nowMs < dev.playbackWakeGraceUntilMs || inOfflineCooldown || inSeekGrace);
        if (inOfflineCooldown) return; // v8.32: never pollute EWMA/maxGoodBW with offline export burst
        if (!inGrace && curBandwidthMBs > 0.1f && curBandwidthMBs < 100.0f)
        {
            dev.recentBws[dev.histIdx] = curBandwidthMBs;
            if (rttMs > 0.5f && rttMs < 500.0f) dev.recentRtts[dev.histIdx] = rttMs;
            dev.recentLoads[dev.histIdx] = dev.ewmaLoad;
            dev.histIdx = (dev.histIdx + 1) % 32;
            if (dev.histCount < 32) ++dev.histCount;
        }

        if (rttMs > 0.5f && rttMs < 500.0f && !(inGrace && rttMs > 120.0f))
        {
            // Clamp extreme single-block wake-up spikes so Reverb wake jitter doesn't starve ordinary plugins
            const float effRtt = (dev.ewmaRttMs > 0.1f) ? std::min(rttMs, dev.ewmaRttMs + 40.0f) : rttMs;
            if (dev.ewmaRttMs <= 0.1f)
                dev.ewmaRttMs = effRtt;
            else
                dev.ewmaRttMs = dev.ewmaRttMs * 0.88f + effRtt * 0.12f;

            // Learn rolling minimum healthy baseline RTT (BBR RTprop), ignoring extreme fluke low outliers.
            const float minValidBase = dev.isAoaLink ? 8.0f : 5.0f;
            if (!inGrace && rttMs >= minValidBase && (dev.baselineRttMs <= 0.1f || rttMs < dev.baselineRttMs))
            {
                dev.baselineRttMs = rttMs;
                dev.lastBaseRttRefreshMs = nowMs;
            }
            else if (!inGrace && dev.lastBaseRttRefreshMs > 0 && (nowMs - dev.lastBaseRttRefreshMs) > 15000)
            {
                // Gentle upward drift so baseline adapts if transport/path changes
                dev.baselineRttMs = dev.baselineRttMs * 0.95f + dev.ewmaRttMs * 0.05f;
                dev.lastBaseRttRefreshMs = nowMs;
            }
        }
        dev.ewmaBandwidthMBs = dev.ewmaBandwidthMBs * 0.85f + curBandwidthMBs * 0.15f;

        const float baseRtt = effectiveBaseRtt(dev);
        const float ewmaQDelay = std::max(0.0f, dev.ewmaRttMs - baseRtt);
        const float margin = budgetMs - rttMs;

        // Track CPU stability ceiling
        if (margin > budgetMs * 0.20f && dev.ewmaLoad > 50.0f && dev.ewmaLoad <= 95.0f)
        {
            if (++dev.stableBlocks > 1000)
            {
                dev.stableBlocks = 0;
                if (dev.tripStreak == 0)
                    dev.safeLoadCeiling = juce::jmin(95.0f, dev.safeLoadCeiling + 0.5f);
                saveProfileLocked(dev);
            }
        }

        // Track BBR-style verified healthy bandwidth (maxGoodBW) when queuing delay stays low.
        const float bwCap = maxBwCap(dev.isAoaLink);
        const float baseBw = defaultBaseBw(dev.isAoaLink);
        const float p90Bw = (dev.histCount >= 8) ? calcPercentile(dev.recentBws.data(), dev.histCount, 0.90f) : dev.ewmaBandwidthMBs;
        if (!inGrace && margin > budgetMs * 0.25f && ewmaQDelay < 35.0f
            && dev.tripStreak == 0 && p90Bw > dev.maxGoodBW && p90Bw < bwCap)
        {
            dev.maxGoodBW = juce::jmin(bwCap, dev.maxGoodBW * 0.70f + p90Bw * 0.30f);
            dev.profileDirty = true;
        }

        // Decay congestion wave memory after 12s of clean running
        if (dev.congestionWaves > 0 && (dev.lastCongestionMs == 0 || (nowMs - dev.lastCongestionMs) > 12000))
            dev.congestionWaves = 0;

        // Two-mode BBR probing:
        // Mode A (Recover): safeBW < targetGoodBW -> ALWAYS recover (+1.0 MB/s per 10s), NO curBW > 0.80*safeBW deadlock!
        // Mode B (Explore): safeBW >= targetGoodBW -> probe higher (+0.5 MB/s per 20s) when actually pushing the link.
        const float targetGoodBw = juce::jmax(baseBw, dev.maxGoodBW);
        const bool recovering = (dev.safeBandwidthMBs < targetGoodBw - 0.1f);
        const bool linkClean =
            !inGrace
            && margin > budgetMs * 0.25f
            && dev.tripStreak == 0
            && ewmaQDelay < 45.0f
            && (dev.lastCongestionMs == 0 || (nowMs - dev.lastCongestionMs) > (recovering ? 10000 : 15000))
            && dev.safeBandwidthMBs < bwCap;

        const bool eligible = linkClean && (recovering || dev.ewmaBandwidthMBs > dev.safeBandwidthMBs * 0.75f);
        if (eligible)
        {
            const int64_t intervalMs = recovering ? 10000 : 20000;
            if (dev.bwProbeStartMs == 0)
            {
                dev.bwProbeStartMs = nowMs;
            }
            else if (nowMs - dev.bwProbeStartMs >= intervalMs)
            {
                dev.bwProbeStartMs = nowMs;
                if (recovering)
                {
                    dev.safeBandwidthMBs = juce::jmin(targetGoodBw, dev.safeBandwidthMBs + 1.0f);
                    RJ_LOG("AI_BW_RECOVER", juce::String(dev.isAoaLink ? "AOA" : "TCP")
                        + " safeBW=" + juce::String(dev.safeBandwidthMBs, 1) + "MB/s"
                        + " target=" + juce::String(targetGoodBw, 1) + "MB/s"
                        + " curBW=" + juce::String(dev.ewmaBandwidthMBs, 1) + "MB/s"
                        + " qDelay=" + juce::String(ewmaQDelay, 1) + "ms");
                }
                else
                {
                    dev.safeBandwidthMBs = juce::jmin(bwCap, dev.safeBandwidthMBs + 0.5f);
                    RJ_LOG("AI_BW_PROBE", juce::String(dev.isAoaLink ? "AOA" : "TCP")
                        + " safeBW=" + juce::String(dev.safeBandwidthMBs, 1) + "MB/s"
                        + " curBW=" + juce::String(dev.ewmaBandwidthMBs, 1) + "MB/s"
                        + " qDelay=" + juce::String(ewmaQDelay, 1) + "ms");
                }
                dev.profileDirty = true;
            }
        }
        else
        {
            dev.bwProbeStartMs = 0;
        }
    }

    // v6.3: Audio-thread safe congestion signal using relative queuing delay + 2-wave debounce.
    void reportLinkCongestion(int port, int64_t nowMs, float rttMs, float curBandwidthMBs)
    {
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return;
        auto& dev = phones_[port];

        // Ignore transient compile stalls while scripts are loading on Android.
        if (nowMs < dev.scriptLoadGraceUntilMs || nowMs < dev.playbackWakeGraceUntilMs)
        {
            dev.recentResyncCount = 0;
            dev.congestionWaves = 0;
            return;
        }

        const float baseRtt = effectiveBaseRtt(dev);
        const float qDelay = std::max(0.0f, rttMs - baseRtt);
        const float ewmaQDelay = std::max(0.0f, dev.ewmaRttMs - baseRtt);

        // If queuing delay is low (e.g. rtt=21.4ms when baseRtt=13ms), this is a brief OS/queue glitch, NOT BW saturation.
        if (qDelay < 55.0f && ewmaQDelay < 55.0f)
            return;

        dev.bwProbeStartMs = 0;
        dev.lastCongestionMs = nowMs;

        if (dev.congestionWindowStartMs == 0 || (nowMs - dev.congestionWindowStartMs) > 3500)
        {
            dev.congestionWindowStartMs = nowMs;
            dev.recentResyncCount = 1;
            dev.congestionWaves = std::min(dev.congestionWaves + 1, 5);
        }
        else
        {
            ++dev.recentResyncCount;
        }

        const float bwCap = maxBwCap(dev.isAoaLink);
        const float bwFloor = softBwFloor(dev.isAoaLink);
        const bool severeSaturation =
            (qDelay > 110.0f && curBandwidthMBs > dev.maxGoodBW * 0.85f && dev.ewmaBandwidthMBs > 14.0f);
        const bool sustainedWaves =
            (dev.congestionWaves >= 2 && (dev.recentResyncCount >= 2 || ewmaQDelay > 65.0f));

        if (sustainedWaves || severeSaturation)
        {
            dev.congestionDangerUntilMs = nowMs + 4000;
            const float minBackoffBw = dev.isAoaLink ? 18.0f : 12.0f;
            if (sustainedWaves
                && nowMs >= dev.bwBackoffGraceUntilMs
                && curBandwidthMBs > minBackoffBw
                && (dev.lastBwBackoffMs == 0 || (nowMs - dev.lastBwBackoffMs) >= 3500))
            {
                dev.lastBwBackoffMs = nowMs;
                const float targetBw = juce::jlimit(
                    bwFloor, bwCap,
                    std::min(dev.safeBandwidthMBs - 0.5f, curBandwidthMBs * 0.94f));
                if (targetBw < dev.safeBandwidthMBs - 0.05f)
                {
                    dev.safeBandwidthMBs = targetBw;
                    dev.profileDirty = true;
                    RJ_LOG("AI_BW_BACKOFF", juce::String(dev.isAoaLink ? "AOA" : "TCP")
                        + " safeBW=" + juce::String(dev.safeBandwidthMBs, 1) + "MB/s"
                        + " curBW=" + juce::String(curBandwidthMBs, 1) + "MB/s"
                        + " qDelay=" + juce::String(qDelay, 1) + "ms"
                        + " baseRtt=" + juce::String(baseRtt, 1) + "ms"
                        + " waves=" + juce::String(dev.congestionWaves));
                }
            }
        }
    }

    void reportConnectionDrop(int port, int64_t nowMs, const juce::String& reason = {})
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        if (nowMs - dev.lastTripMs < 1500) return;
        dev.lastTripMs = nowMs;
        dev.tripStreak = std::min(dev.tripStreak + 1, 5);
        dev.stableBlocks = 0;

        const float curL = dev.ewmaLoad;
        const float curB = dev.ewmaBandwidthMBs;
        const float peakL = (dev.peakLoadBeforeTrip > 15.0f) ? dev.peakLoadBeforeTrip : curL;

        // Transport disconnects (rx_eof, rx_stale, tx_to, etc.) must NOT be misclassified as CPU overload
        // or slash safeBandwidthMBs due to stale EWMA left over from a prior session.
        const bool isTransportErr =
            reason.startsWith("rx_") || reason.startsWith("tx_") || reason.startsWith("aoa_") || reason == "offline" || reason == "conn";
        const bool bwBound = (curB > dev.safeBandwidthMBs * 0.85f) && (peakL < 65.0f);
        const char* learnedType = "TRANSPORT";
        if (bwBound)
        {
            learnedType = "BW";
            dev.safeBandwidthMBs = juce::jlimit(softBwFloor(dev.isAoaLink), maxBwCap(dev.isAoaLink),
                                                std::min(dev.safeBandwidthMBs, curB * 0.94f));
        }
        else if (!isTransportErr && peakL > 65.0f)
        {
            learnedType = "CPU";
            dev.safeLoadCeiling = juce::jlimit(55.0f, 94.0f, std::min(dev.safeLoadCeiling, peakL * 0.90f));
        }

        static constexpr int kHoldMs[] = { 4000, 8000, 15000, 22000, 30000 };
        const int holdMs = kHoldMs[std::min(dev.tripStreak - 1, 4)];
        dev.reclaimHoldUntilMs = nowMs + holdMs;
        dev.peakLoadBeforeTrip = 0.0f;
        dev.peakBwBeforeTrip = 0.0f;
        dev.ewmaBandwidthMBs = 0.0f;
        dev.congestionWaves = 0;
        dev.recentResyncCount = 0;
        RJ_LOG("AI_DROP_LEARN", juce::String("type=") + learnedType
            + (reason.isNotEmpty() ? (" reason=" + reason) : juce::String())
            + " safeLoad=" + juce::String(dev.safeLoadCeiling, 1) + "%"
            + " safeBW=" + juce::String(dev.safeBandwidthMBs, 1) + "MB/s"
            + " holdMs=" + juce::String(holdMs));
        saveProfileLocked(dev);
    }

    void reportConnectionVerified(int port, int64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& dev = phones_[port];
        const int64_t maxSettle = nowMs + 2500;
        if (dev.reclaimHoldUntilMs > maxSettle)
            dev.reclaimHoldUntilMs = maxSettle;
        else if (dev.reclaimHoldUntilMs < nowMs + 1500)
            dev.reclaimHoldUntilMs = nowMs + 1500;
        dev.reclaimRampUntilMs = nowMs + 12000;
        dev.ewmaRttMs = 0.0f;
        dev.congestionWaves = 0;
        dev.recentResyncCount = 0;
        dev.congestionDangerUntilMs = 0;
        if (dev.tripStreak > 0 && nowMs - dev.lastTripMs > 15000)
            dev.tripStreak = 0;
        RJ_LOG("AI_CONN_VERIFIED", "port=" + juce::String(port)
            + " holdLeftMs=" + juce::String(std::max<int64_t>(0, dev.reclaimHoldUntilMs - nowMs))
            + " rampMs=12000 streak=" + juce::String(dev.tripStreak));
    }


    void reportTrackGlitch(uint32_t instanceId, const juce::String& pluginName)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = tracks_.find(instanceId);
        if (it != tracks_.end())
            it->second.recentGlitches = std::min(it->second.recentGlitches + 1, 20);
        if (pluginName.isNotEmpty())
        {
            auto& fp = pluginDb_[pluginName];
            fp.glitchCount += 1;
            pluginDbDirty_ = true;
        }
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
        tr.isPinnedToPhone = snap.isPinnedToPhone;
        tr.isSilent = snap.isSilent;
        if (snap.isSilent)
        {
            if (tr.silentSinceMs == 0) tr.silentSinceMs = snap.nowMs;
        }
        else
        {
            tr.silentSinceMs = 0;
        }
        tr.localCostMs = std::max(0.01f, snap.localCostMs);
        if (snap.androidCostMs > 0.01f)
            tr.androidCostMs = (tr.androidCostMs > 0.01f)
                ? (tr.androidCostMs * 0.80f + snap.androidCostMs * 0.20f)
                : snap.androidCostMs;
        tr.blockBudgetMs = snap.blockBudgetMs > 0.0f ? snap.blockBudgetMs : 42.67f;
        tr.lastRttMs = snap.lastRttMs;
        tr.lastUpdateMs = snap.nowMs;
        if (snap.pluginName.isNotEmpty())
            tr.pluginName = snap.pluginName;
        if (snap.compRatio > 0.05f && snap.compRatio <= 1.2f)
            tr.compRatio = tr.compRatio * 0.85f + snap.compRatio * 0.15f;
        if (!pluginDbLoaded_)
        {
            pluginDbLoaded_ = true;
            loadPluginDbLocked();
        }
        if (tr.pluginName.isNotEmpty() && snap.localCostMs > 0.02f)
        {
            auto& fp = pluginDb_[tr.pluginName];
            fp.pcMs = (fp.samples > 0) ? (fp.pcMs * 0.90f + tr.localCostMs * 0.10f) : tr.localCostMs;
            if (snap.androidCostMs > 0.02f)
                fp.androidMs = (fp.androidMs > 0.02f) ? (fp.androidMs * 0.90f + snap.androidCostMs * 0.10f) : snap.androidCostMs;
            fp.compRatio = (fp.samples > 0) ? (fp.compRatio * 0.90f + tr.compRatio * 0.10f) : tr.compRatio;
            ++fp.samples;
            if (fp.samples % 25 == 0) pluginDbDirty_ = true;
        }

        auto& dev = phones_[snap.port];
        if (snap.curBandwidthMBs > 0.0f)
            dev.ewmaBandwidthMBs = dev.ewmaBandwidthMBs * 0.70f + snap.curBandwidthMBs * 0.30f;

        const int totalCores = std::max(1, dev.bigCores + dev.littleCores);
        const float effCostMs = (tr.androidCostMs > 0.05f) ? tr.androidCostMs : (tr.localCostMs * 1.25f);
        const float singleCorePct = (effCostMs / tr.blockBudgetMs) * 100.0f;
        tr.estLoadPct = juce::jlimit(0.1f, 85.0f, singleCorePct / static_cast<float>(totalCores));
        tr.isHeavy = (singleCorePct > 6.0f);
        // Value density = PC CPU saved per MB/s of USB wire bandwidth (uniform per stereo track)
        const float trackBwMBs = (tr.blockBudgetMs > 0.0f)
            ? ((2048.0f * 2.0f * 4.0f * 2.0f) / (1024.0f * 1024.0f)) / (tr.blockBudgetMs * 0.001f)
            : 0.75f;
        const float effComp = juce::jlimit(0.12f, 1.0f, tr.compRatio);
        tr.estBwMBs = std::max(0.08f, trackBwMBs * effComp);
        tr.roiScore = tr.localCostMs / tr.estBwMBs;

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
            d.useDoublePrecision = snap.isOfflineRender;
            return d;
        }

        // Policy: Sandbox Reverb tracks are PINNED to phone — NEVER shed back to PC.
        if (snap.isPinnedToPhone)
        {
            tr.targetAndroid = true;
            tr.preWarmUntilMs = 0;
            d.useAndroid = true;
            d.preWarmLocal = false;
            d.useDoublePrecision = snap.isOfflineRender;
            d.adpfEnabled = true;
            d.sustainedPerf = (dev.ewmaLoad > 55.0f || dev.thermalHeadroom > 0.60f);
            d.coreClass = 1; // big A78 core pool priority
            return d;
        }

        // Policy: Offline export ALWAYS uses uncompressed 64-bit double on Android!
        if (snap.isOfflineRender)
        {
            d.useAndroid = true;
            d.preWarmLocal = false;
            d.useDoublePrecision = true;
            d.adpfEnabled = true;
            d.sustainedPerf = true;
            d.coreClass = tr.isHeavy ? 1 : 2;
            return d;
        }

        // Policy: Online real-time mixing ALWAYS uses 32-bit float wire transport (+ lossless compression).
        d.useDoublePrecision = false;
        d.coreClass = tr.isHeavy ? 1 : 2;
        d.adpfEnabled = (dev.ewmaLoad > 24.0f || dev.jitterMs > tr.blockBudgetMs * 0.14f);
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
                tr.pcFallbackUntilMs = std::max(tr.pcFallbackUntilMs, snap.nowMs + 1800);
            }
            d.useAndroid = tr.targetAndroid;
            d.preWarmLocal = false;
        }
        return d;
    }

private:
    struct TrackEntry {
        uint32_t id                   = 0;
        int      port                 = 19876;
        bool     initialized          = false;
        bool     connected            = false;
        bool     onAndroid            = false;
        bool     targetAndroid        = false;
        bool     isOfflineRender      = false;
        bool     isPinnedToPhone      = false;
        bool     isSilent             = false;
        int64_t  silentSinceMs        = 0;
        bool     isHeavy              = false;
        float    localCostMs          = 0.1f;
        float    androidCostMs        = 0.0f;
        float    blockBudgetMs        = 42.67f;
        float    estLoadPct           = 1.0f;
        float    estBwMBs             = 0.75f;
        float    roiScore             = 0.1f;
        float    lastRttMs            = 0.0f;
        juce::String pluginName;
        float    compRatio            = 1.0f;
        int      recentGlitches       = 0;
        int      consecutiveFallbacks = 0;
        int64_t  cooldownUntilMs      = 0;
        int64_t  pcFallbackUntilMs    = 0;
        int64_t  preWarmUntilMs       = 0;
        int64_t  lastUpdateMs         = 0;
    };

    struct PhoneEntry {
        juce::String deviceId;
        float        ewmaLoad                = 0.0f;
        float        loadSlope               = 0.0f;
        float        jitterMs                = 0.0f;
        float        thermalHeadroom         = 0.0f;
        float        ewmaRttMs               = 0.0f;
        int64_t      lastIdleRttDecayMs      = 0;
        float        baselineRttMs           = 0.0f; // BBR RTprop
        float        ewmaBandwidthMBs        = 0.0f;
        float        maxGoodBW               = 26.0f; // BBR verified healthy BtlBw
        float        safeLoadCeiling         = 90.0f;
        float        safeBandwidthMBs        = 26.0f;
        float        safeThermalCeiling      = 0.88f;
        float        peakLoadBeforeTrip      = 0.0f;
        float        peakBwBeforeTrip        = 0.0f;
        int          bigCores                = 2;
        int          littleCores             = 6;
        int          stableBlocks            = 0;
        int64_t      bwProbeStartMs          = 0;
        int64_t      lastBaseRttRefreshMs    = 0;
        int64_t      scriptLoadGraceUntilMs  = 0;
        int64_t      playbackWakeGraceUntilMs = 0;
        int64_t      bwBackoffGraceUntilMs   = 0;
        int64_t      lastCongestionMs        = 0;
        int64_t      lastOfflineEndMs        = 0;
        int64_t      lastTransportSeekMs     = 0;
        std::array<float, 32> recentLoads{};
        std::array<float, 32> recentRtts{};
        std::array<float, 32> recentBws{};
        int          histIdx                 = 0;
        int          histCount               = 0;
        int64_t      congestionWindowStartMs = 0;
        int64_t      congestionDangerUntilMs = 0;
        int64_t      lastBwBackoffMs         = 0;
        int          recentResyncCount       = 0;
        int          congestionWaves         = 0;
        bool         profileDirty            = false;
        bool         isAoaLink               = false;
        int          totalSheds              = 0;
        int          tripStreak              = 0;
        uint32_t     activeInstances         = 0;
        uint8_t      memPressure             = 0;
        bool         crashRecorded           = false;
        int64_t      lastSeenMs              = 0;
        int64_t      lastShedMs              = 0;
        int64_t      lastReclaimMs           = 0;
        int64_t      lastTripMs              = 0;
        int64_t      reclaimHoldUntilMs      = 0;
        int64_t      reclaimRampUntilMs      = 0;
        int64_t      lastSkipLogMs           = 0;
        // v8.35: Phone-side AI Scheduler handshake state
        struct PhoneAiState
        {
            uint8_t advice           = 0;
            uint8_t bigTracks        = 0;
            uint8_t littleTracks     = 0;
            uint8_t rebalanceCount   = 0;
            bool    adpfActive       = false;
            bool    batteryExempt    = false;
            float   bigLoadPct       = 0.0f;
            float   littleLoadPct    = 0.0f;
            float   bigHeadroomPct   = 0.0f;
            float   littleHeadroomPct= 0.0f;
            float   safeCeilingPct   = 86.0f;
            float   heaviestTrackPct = 0.0f;
            int64_t lastRxMs         = 0;
            int64_t lastLogMs        = 0;
            uint8_t phoneBuildCode   = 0;
            uint8_t confidence       = 0;
            bool    riskVeto         = false;
            bool    warmResume       = false;
            bool    versionMismatch  = false;
            bool    versionMismatchLogged = false;
            uint8_t jointAction      = 1;
            float   lastReward       = 0.0f;
            uint8_t lastLoggedAdvice = 255;
        } phoneAi;
    };

    static float defaultBaseBw(bool isAoa) { return isAoa ? 26.0f : 18.0f; }
    static float softBwFloor(bool isAoa)   { return isAoa ? 19.0f : 12.0f; }
    static float maxBwCap(bool isAoa)      { return isAoa ? 80.0f : 40.0f; }
    static float effectiveBaseRtt(const PhoneEntry& dev)
    {
        const float floorMs = dev.isAoaLink ? 8.0f : 5.0f;
        return (dev.baselineRttMs > floorMs) ? dev.baselineRttMs : std::max(floorMs, 20.0f);
    }

    float predictGlitchRiskLocked(const PhoneEntry& dev) const
    {
        const float loadRatio = dev.ewmaLoad / std::max(1.0f, dev.safeLoadCeiling);
        const float bwRatio   = dev.ewmaBandwidthMBs / std::max(1.0f, dev.safeBandwidthMBs);
        const float qDelay    = std::max(0.0f, dev.ewmaRttMs - effectiveBaseRtt(dev)) / 100.0f;
        const float jitter    = dev.jitterMs / 30.0f;
        const float therm     = dev.thermalHeadroom;
        // Logistic risk estimator tuned for Redmi 12 5G / USB 2.0 real telemetry
        const float z = -3.4f
                      + 2.2f * std::max(0.0f, loadRatio - 0.55f)
                      + 3.1f * std::max(0.0f, bwRatio - 0.70f)
                      + 2.0f * qDelay
                      + 1.4f * std::max(0.0f, jitter - 0.35f)
                      + 2.5f * std::max(0.0f, therm - 0.70f);
        return 1.0f / (1.0f + std::exp(-z));
    }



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
                if (tr.targetAndroid)
                    tr.pcFallbackUntilMs = std::max(tr.pcFallbackUntilMs, nowMs + 1800);
                tr.targetAndroid = false;
                tr.preWarmUntilMs = 0;
                continue;
            }
            // Require sustained silence (>=30s) before shedding an ordinary track back to PC,
            // so vocal pauses and blank gaps between clips never cause PC CPU spikes or drop churn.
            const bool sustainedSilence = tr.isSilent && tr.silentSinceMs > 0 && (nowMs - tr.silentSinceMs >= 30000);
            if (sustainedSilence && !tr.isOfflineRender && !tr.isPinnedToPhone)
            {
                if (tr.targetAndroid)
                    tr.pcFallbackUntilMs = std::max(tr.pcFallbackUntilMs, nowMs + 1800);
                tr.targetAndroid = false;
                tr.preWarmUntilMs = 0;
            }
        }

        for (auto& pkv : phones_)
        {
            const int port = pkv.first;
            auto& dev = pkv.second;
            if (nowMs - dev.lastSeenMs > 5000)
            {
                bool hasWaitingTrack = false;
                for (const auto& kv : tracks_)
                    if (kv.second.port == port && kv.second.connected && !kv.second.targetAndroid && !kv.second.isOfflineRender)
                        { hasWaitingTrack = true; break; }
                if (hasWaitingTrack && nowMs - dev.lastSkipLogMs >= 3000)
                {
                    dev.lastSkipLogMs = nowMs;
                    RJ_LOG("AI_SKIP", "reason=stale_hb ageMs="
                        + juce::String(dev.lastSeenMs == 0 ? -1 : (nowMs - dev.lastSeenMs))
                        + " port=" + juce::String(port));
                }
                continue;
            }

            if (dev.tripStreak > 0 && nowMs - dev.lastTripMs > 20000)
                dev.tripStreak = 0;

            if (dev.profileDirty)
            {
                dev.profileDirty = false;
                saveProfileLocked(dev);
            }
            if (pluginDbDirty_ && nowMs - lastDbSaveMs_ > 10000)
            {
                pluginDbDirty_ = false;
                lastDbSaveMs_ = nowMs;
                savePluginDbLocked();
            }
            const float glitchRisk = predictGlitchRiskLocked(dev);

            if (dev.ewmaLoad > dev.peakLoadBeforeTrip) dev.peakLoadBeforeTrip = dev.ewmaLoad;
            if (dev.ewmaBandwidthMBs > dev.peakBwBeforeTrip) dev.peakBwBeforeTrip = dev.ewmaBandwidthMBs;

            const bool inGrace = (nowMs < dev.scriptLoadGraceUntilMs || nowMs < dev.playbackWakeGraceUntilMs);
            bool hasActiveOnPhone = false;
            for (const auto& kv : tracks_)
            {
                const auto& tr = kv.second;
                if (tr.port == port && tr.connected && tr.targetAndroid && !tr.isOfflineRender)
                {
                    hasActiveOnPhone = true;
                    break;
                }
            }
            const float baseRtt = effectiveBaseRtt(dev);
            if (!hasActiveOnPhone && dev.ewmaRttMs > baseRtt
                && (dev.lastCongestionMs == 0 || nowMs - dev.lastCongestionMs >= 3500)
                && nowMs >= dev.reclaimHoldUntilMs
                && nowMs - dev.lastIdleRttDecayMs >= 500)
            {
                dev.lastIdleRttDecayMs = nowMs;
                // No offloaded audio streams remain to refresh ewmaRttMs; decay stale spike toward baseline
                dev.ewmaRttMs = baseRtt + (dev.ewmaRttMs - baseRtt) * 0.50f;
                if (dev.ewmaRttMs - baseRtt < 2.0f)
                    dev.ewmaRttMs = baseRtt;
            }
            const float ewmaQDelay = std::max(0.0f, dev.ewmaRttMs - baseRtt);

            const float predictedLoad = dev.ewmaLoad + dev.loadSlope * 3.0f;
            const bool thermalDanger = (dev.thermalHeadroom >= dev.safeThermalCeiling);
            const bool memDanger = (dev.memPressure >= 2);
            const bool bwDanger = !inGrace && (dev.ewmaBandwidthMBs > dev.safeBandwidthMBs) && (ewmaQDelay >= 35.0f);
            const bool congDanger = !inGrace && ((nowMs < dev.congestionDangerUntilMs)
                                    || (ewmaQDelay > 105.0f && dev.ewmaBandwidthMBs > 12.0f));
            const bool overloaded = thermalDanger || memDanger || bwDanger || congDanger ||
                                    (predictedLoad > dev.safeLoadCeiling) ||
                                    (dev.ewmaLoad > dev.safeLoadCeiling - 3.0f && dev.jitterMs > 14.0f);

            if (overloaded)
            {
                if (nowMs - dev.lastShedMs < 1100) continue;

                std::vector<TrackEntry*> candidates;
                for (auto& kv : tracks_)
                {
                    auto& tr = kv.second;
                    if (tr.port != port || !tr.connected || !tr.targetAndroid || tr.isOfflineRender || tr.isPinnedToPhone) continue;
                    if (tr.preWarmUntilMs > 0) continue;
                    candidates.push_back(&tr);
                }

                if (!candidates.empty())
                {
                    // v8.39: Culprit-first shedding — evict glitching / high-RTT offenders before healthy plugins
                    std::sort(candidates.begin(), candidates.end(), [](const TrackEntry* a, const TrackEntry* b) {
                        const bool aBad = (a->recentGlitches > 0 || a->lastRttMs > a->blockBudgetMs * 2.5f);
                        const bool bBad = (b->recentGlitches > 0 || b->lastRttMs > b->blockBudgetMs * 2.5f);
                        if (aBad != bBad) return aBad > bBad;
                        if (a->recentGlitches != b->recentGlitches) return a->recentGlitches > b->recentGlitches;
                        if (aBad && bBad && std::abs(a->lastRttMs - b->lastRttMs) > 5.0f) return a->lastRttMs > b->lastRttMs;
                        return a->roiScore < b->roiScore;
                    });
                    auto* victim = candidates.front();
                    const bool isQuarantine = (victim->recentGlitches >= 2 || (congDanger && victim->lastRttMs > victim->blockBudgetMs * 2.5f));
                    victim->preWarmUntilMs = (memDanger || dev.thermalHeadroom > 0.96f) ? 0 : (nowMs + 250);
                    if (victim->preWarmUntilMs == 0)
                        victim->targetAndroid = false;
                    static constexpr int kBackoffMs[] = { 3000, 5000, 10000, 18000, 30000, 30000 };
                    victim->consecutiveFallbacks = std::min(victim->consecutiveFallbacks + 1, 5);
                    victim->cooldownUntilMs = nowMs + (isQuarantine ? 60000 : kBackoffMs[victim->consecutiveFallbacks]);
                    if (isQuarantine) victim->recentGlitches = 0;
                    dev.tripStreak = std::min(dev.tripStreak + 1, 5);
                    static constexpr int kHoldMs[] = { 4000, 8000, 15000, 22000, 28000 };
                    dev.reclaimHoldUntilMs = nowMs + kHoldMs[std::min(dev.tripStreak - 1, 4)];
                    dev.lastShedMs = nowMs;
                    ++dev.totalSheds;
                    RJ_LOG("AI_SHED", "inst=" + juce::String(victim->id)
                        + " roi=" + juce::String(victim->roiScore, 2)
                        + " load=" + juce::String(dev.ewmaLoad, 1) + "%"
                        + " bw=" + juce::String(dev.ewmaBandwidthMBs, 1) + "/" + juce::String(dev.safeBandwidthMBs, 1) + "MB/s"
                        + " qDelay=" + juce::String(ewmaQDelay, 1) + "ms"
                        + (congDanger ? " [CONG]" : (bwDanger ? " [BW]" : " [CPU]")));
                }
                else if (nowMs - dev.lastSkipLogMs >= 3000)
                {
                    bool hasWaitingTrack = false;
                    for (const auto& kv : tracks_)
                        if (kv.second.port == port && kv.second.connected && !kv.second.targetAndroid && !kv.second.isOfflineRender)
                            { hasWaitingTrack = true; break; }
                    if (hasWaitingTrack)
                    {
                        dev.lastSkipLogMs = nowMs;
                        RJ_LOG("AI_SKIP", "reason=overloaded therm=" + juce::String(thermalDanger ? 1 : 0)
                            + " mem=" + juce::String(memDanger ? 1 : 0)
                            + " bw=" + juce::String(bwDanger ? 1 : 0)
                            + " cong=" + juce::String(congDanger ? 1 : 0)
                            + " load=" + juce::String(dev.ewmaLoad, 1)
                            + " pred=" + juce::String(predictedLoad, 1)
                            + " ceil=" + juce::String(dev.safeLoadCeiling, 1)
                            + " qDelay=" + juce::String(ewmaQDelay, 1));
                    }
                }
            }
            else if (!listenOnlyMode_ && !thermalDanger && !memDanger && !congDanger
                     && (dev.lastCongestionMs == 0 || nowMs - dev.lastCongestionMs >= 8000)
                     && (dev.lastOfflineEndMs == 0 || nowMs - dev.lastOfflineEndMs >= 3000)
                     && nowMs >= dev.reclaimHoldUntilMs
                     && nowMs - dev.lastReclaimMs >= ((nowMs < dev.reclaimRampUntilMs) ? 1800 : 1200))
            {
                const float p90Load = (dev.histCount >= 8) ? calcPercentile(dev.recentLoads.data(), dev.histCount, 0.90f) : dev.ewmaLoad;
                const float effLoad = std::max(dev.ewmaLoad, p90Load);
                const bool rttSpiking = (ewmaQDelay > 50.0f);
                const bool riskHigh   = (glitchRisk > 0.72f);
                // v8.35: Cooperative PC + Phone AI consensus (mixing efficiency priority)
                const bool phoneAiAlive = (dev.phoneAi.lastRxMs > 0 && (nowMs - dev.phoneAi.lastRxMs) < 5000);
                const uint8_t phoneAdv = phoneAiAlive ? dev.phoneAi.advice : 1;
                const float margin = (phoneAiAlive && dev.phoneAi.adpfActive) ? 6.0f : (phoneAiAlive ? 8.0f : 12.0f);
                const float cpuHeadroom = (dev.safeLoadCeiling - margin) - effLoad;
                const float bwHeadroom  = (dev.safeBandwidthMBs - 2.0f) - dev.ewmaBandwidthMBs;
                const bool allowLittleFastPath = phoneAiAlive && (phoneAdv == 3) && (dev.phoneAi.littleHeadroomPct >= 18.0f);
                const bool phoneSaysShed = phoneAiAlive && (phoneAdv == 4 || dev.phoneAi.riskVeto);
                const float minRoi = (nowMs < dev.reclaimRampUntilMs || (dev.lastCongestionMs > 0 && nowMs - dev.lastCongestionMs < 15000)) ? 0.40f : 0.0f;
                if (!phoneSaysShed && !rttSpiking && !riskHigh && (cpuHeadroom > 0.5f || allowLittleFastPath) && bwHeadroom > 0.4f)
                {
                    // Value-density reclaiming: ALWAYS put at most 1 HIGHEST ROI track on Android per cycle!
                    // When Phone AI says EXPAND_LITTLE, allow a lightweight track onto idle little cores.
                    TrackEntry* best = nullptr;
                    for (auto& kv : tracks_)
                    {
                        auto& tr = kv.second;
                        if (tr.port != port || !tr.connected || tr.targetAndroid || tr.isSilent || tr.isOfflineRender) continue;
                        if (tr.preWarmUntilMs > 0 || nowMs < tr.cooldownUntilMs || nowMs < tr.pcFallbackUntilMs) continue;
                        if (tr.roiScore < minRoi) continue;
                        const bool fitsCpu = (tr.estLoadPct <= cpuHeadroom)
                                          || (allowLittleFastPath && tr.estLoadPct <= 10.0f && tr.estLoadPct <= dev.phoneAi.littleHeadroomPct * 0.85f);
                        if (fitsCpu && tr.estBwMBs <= bwHeadroom)
                        {
                            if (!best || tr.roiScore > best->roiScore)
                                best = &tr;
                        }
                    }
                    const bool qCalm = (ewmaQDelay < 30.0f) && (cpuHeadroom >= 4.0f || allowLittleFastPath);
                    if (best && qCalm)
                    {
                        best->targetAndroid = true;
                        dev.lastReclaimMs = nowMs;
                        RJ_LOG("AI_RECLAIM", "inst=" + juce::String(best->id)
                            + " roi=" + juce::String(best->roiScore, 2)
                            + " load=" + juce::String(dev.ewmaLoad, 1) + "%"
                            + " bw=" + juce::String(dev.ewmaBandwidthMBs, 1) + "/" + juce::String(dev.safeBandwidthMBs, 1) + "MB/s"
                            + " qDelay=" + juce::String(ewmaQDelay, 1) + "ms");
                    }
                    else if (nowMs - dev.lastSkipLogMs >= 3000)
                    {
                        bool hasWaitingTrack = false;
                        for (const auto& kv : tracks_)
                            if (kv.second.port == port && kv.second.connected && !kv.second.targetAndroid && !kv.second.isSilent && !kv.second.isOfflineRender)
                                { hasWaitingTrack = true; break; }
                        if (hasWaitingTrack)
                        {
                            dev.lastSkipLogMs = nowMs;
                            RJ_LOG("AI_SKIP", "reason=no_candidate cpuHead=" + juce::String(cpuHeadroom, 1)
                                + " bwHead=" + juce::String(bwHeadroom, 1)
                                + " load=" + juce::String(dev.ewmaLoad, 1)
                                + " bw=" + juce::String(dev.ewmaBandwidthMBs, 1));
                        }
                    }
                }
                else if (nowMs - dev.lastSkipLogMs >= 3000)
                {
                    bool hasWaitingTrack = false;
                    for (const auto& kv : tracks_)
                        if (kv.second.port == port && kv.second.connected && !kv.second.targetAndroid && !kv.second.isSilent && !kv.second.isOfflineRender)
                            { hasWaitingTrack = true; break; }
                    if (hasWaitingTrack)
                    {
                        dev.lastSkipLogMs = nowMs;
                        RJ_LOG("AI_SKIP", "reason=headroom rttSpk=" + juce::String(rttSpiking ? 1 : 0)
                            + " risk=" + juce::String(glitchRisk, 2)
                            + " qDelay=" + juce::String(ewmaQDelay, 1)
                            + " cpuHead=" + juce::String(cpuHeadroom, 1)
                            + " bwHead=" + juce::String(bwHeadroom, 1)
                            + " load=" + juce::String(dev.ewmaLoad, 1));
                    }
                }
            }
            else if (nowMs - dev.lastSkipLogMs >= 3000)
            {
                bool hasWaitingTrack = false;
                for (const auto& kv : tracks_)
                    if (kv.second.port == port && kv.second.connected && !kv.second.targetAndroid && !kv.second.isOfflineRender)
                        { hasWaitingTrack = true; break; }
                if (hasWaitingTrack)
                {
                    dev.lastSkipLogMs = nowMs;
                    RJ_LOG("AI_SKIP", "reason=gate therm=" + juce::String(thermalDanger ? 1 : 0)
                        + " mem=" + juce::String(memDanger ? 1 : 0)
                        + " cong=" + juce::String(congDanger ? 1 : 0)
                        + " holdLeft=" + juce::String(std::max<int64_t>(0, dev.reclaimHoldUntilMs - nowMs))
                        + " load=" + juce::String(dev.ewmaLoad, 1)
                        + " bw=" + juce::String(dev.ewmaBandwidthMBs, 1));
                }
            }
        }
    }

    static juce::File getProfileFile(const juce::String& devId, bool isAoa)
    {
        auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                       .getChildFile("RemoteJSFX");
        dir.createDirectory();
        const juce::String prefix = isAoa ? "ai_v63_aoa_" : "ai_v63_tcp_";
        return dir.getChildFile(prefix + (devId.isEmpty() ? juce::String("default") : devId) + ".cfg");
    }

    static void loadProfileLocked(PhoneEntry& dev)
    {
        auto f = getProfileFile(dev.deviceId, dev.isAoaLink);
        if (!f.existsAsFile()) return;
        const float bwCap = maxBwCap(dev.isAoaLink);
        const float bwFloor = softBwFloor(dev.isAoaLink);
        for (const auto& l : juce::StringArray::fromLines(f.loadFileAsString()))
        {
            if (l.startsWith("safeLoad="))
                dev.safeLoadCeiling = juce::jlimit(50.0f, 95.0f, l.substring(9).getFloatValue());
            else if (l.startsWith("safeBW="))
                dev.safeBandwidthMBs = juce::jlimit(bwFloor, bwCap, l.substring(7).getFloatValue());
            else if (l.startsWith("maxGoodBW="))
                dev.maxGoodBW = juce::jlimit(defaultBaseBw(dev.isAoaLink), bwCap, l.substring(10).getFloatValue());
            else if (l.startsWith("safeThermal="))
                dev.safeThermalCeiling = juce::jlimit(0.65f, 0.98f, l.substring(12).getFloatValue());
        }
    }

    static void saveProfileLocked(const PhoneEntry& dev)
    {
        auto f = getProfileFile(dev.deviceId, dev.isAoaLink);
        juce::String txt;
        txt << "safeLoad=" << juce::String(dev.safeLoadCeiling, 2) << "\n"
            << "safeBW=" << juce::String(dev.safeBandwidthMBs, 2) << "\n"
            << "maxGoodBW=" << juce::String(dev.maxGoodBW, 2) << "\n"
            << "safeThermal=" << juce::String(dev.safeThermalCeiling, 3) << "\n";
        f.replaceWithText(txt);
    }


    struct PluginFingerprint {
        float pcMs      = 0.1f;
        float androidMs = 0.0f;
        float compRatio = 1.0f;
        int   samples   = 0;
        int   glitchCount = 0;
    };

    static juce::File getPluginDbFile()
    {
        auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                       .getChildFile("RemoteJSFX");
        dir.createDirectory();
        return dir.getChildFile("plugin_db.cfg");
    }

    void loadPluginDbLocked()
    {
        auto f = getPluginDbFile();
        if (!f.existsAsFile()) return;
        for (const auto& l : juce::StringArray::fromLines(f.loadFileAsString()))
        {
            auto parts = juce::StringArray::fromTokens(l, "|", "");
            if (parts.size() >= 5)
            {
                PluginFingerprint fp;
                fp.pcMs = parts[1].getFloatValue();
                fp.androidMs = parts[2].getFloatValue();
                fp.compRatio = juce::jlimit(0.10f, 1.0f, parts[3].getFloatValue());
                fp.samples = parts[4].getIntValue();
                if (parts.size() >= 6) fp.glitchCount = parts[5].getIntValue();
                pluginDb_[parts[0]] = fp;
            }
        }
    }

    void savePluginDbLocked()
    {
        juce::String txt;
        for (const auto& kv : pluginDb_)
        {
            const auto& fp = kv.second;
            txt << kv.first << "|" << juce::String(fp.pcMs, 3) << "|"
                << juce::String(fp.androidMs, 3) << "|"
                << juce::String(fp.compRatio, 3) << "|"
                << juce::String(fp.samples) << "|"
                << juce::String(fp.glitchCount) << "\n";
        }
        getPluginDbFile().replaceWithText(txt);
    }

    mutable std::mutex mutex_;
    std::unordered_map<uint32_t, TrackEntry> tracks_;
    std::unordered_map<int, PhoneEntry> phones_;
    std::unique_ptr<BehaviorBrain> brain_{std::make_unique<BehaviorBrain>()};
    struct PluginCostFp { float medianMs = 0.0f; float p95Ms = 0.0f; int samples = 0; };
    std::map<juce::String, PluginCostFp> pluginCostMap_;
    bool listenOnlyMode_ = false;
    std::map<juce::String, PluginFingerprint> pluginDb_;
    bool pluginDbLoaded_ = false;
    bool pluginDbDirty_ = false;
    int64_t lastDbSaveMs_ = 0;
    int64_t lastRebalanceMs_ = 0;
};

} // namespace remotejsfx
