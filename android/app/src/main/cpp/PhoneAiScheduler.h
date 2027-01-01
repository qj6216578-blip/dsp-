#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <unordered_map>

#include "protocol.h"

namespace remotejsfx {

// v8.35: Phone-side AI Scheduler running natively inside dsp_server.
// - Independently tracks per-track EWMA + peak DSP time (ms) and per-pool (big / little) utilization.
// - Performs zero-USB-overhead dynamic bin-packing & core migration between big and little pools.
// - Participates in bidirectional handshake with PC AiCoordinator so both AIs jointly allocate
//   tracks and maximize multi-core utilization without overloading either pool.
class PhoneAiScheduler {
public:
    static constexpr uint8_t kAdviceHold         = 0;
    static constexpr uint8_t kAdviceExpandAny    = 1;
    static constexpr uint8_t kAdviceExpandBig    = 2;
    static constexpr uint8_t kAdviceExpandLittle = 3;
    static constexpr uint8_t kAdviceShedHeavy    = 4;

    void setTopology(int bigCores, int littleCores) {
        std::lock_guard<std::mutex> lk(mutex_);
        bigCores_    = std::max(1, bigCores);
        littleCores_ = std::max(1, littleCores);
    }

    void setPowerStatus(bool adpfActive, bool batteryExempt) {
        adpfActive_.store(adpfActive, std::memory_order_relaxed);
        batteryExempt_.store(batteryExempt, std::memory_order_relaxed);
    }

    bool isAdpfActive() const { return adpfActive_.load(std::memory_order_relaxed); }
    bool isBatteryExempt() const { return batteryExempt_.load(std::memory_order_relaxed); }

    void removeTrack(uint32_t instanceId) {
        std::lock_guard<std::mutex> lk(mutex_);
        tracks_.erase(instanceId);
    }

    void recordJob(uint32_t instanceId, double procMs, bool ranOnBig, double blockBudgetMs = 42.67) {
        const int64_t nowMs = nowSteadyMs();
        std::lock_guard<std::mutex> lk(mutex_);

        if (windowStartMs_ == 0) windowStartMs_ = nowMs;
        if (ranOnBig) bigWindowMs_ += procMs;
        else          littleWindowMs_ += procMs;

        const double elapsedMs = static_cast<double>(nowMs - windowStartMs_);
        if (elapsedMs >= 250.0) {
            const double rawBig = std::clamp((bigWindowMs_ / (elapsedMs * bigCores_)) * 100.0, 0.0, 100.0);
            const double rawLit = std::clamp((littleWindowMs_ / (elapsedMs * littleCores_)) * 100.0, 0.0, 100.0);
            bigLoadPct_    = bigLoadPct_ * 0.65 + rawBig * 0.35;
            littleLoadPct_ = littleLoadPct_ * 0.65 + rawLit * 0.35;
            bigWindowMs_    = 0.0;
            littleWindowMs_ = 0.0;
            windowStartMs_  = nowMs;
        }

        auto& tr = tracks_[instanceId];
        if (tr.ewmaProcMs <= 0.0) {
            tr.ewmaProcMs = procMs;
            tr.peakProcMs = procMs;
            tr.assignedBig = ranOnBig;
        } else {
            tr.ewmaProcMs = tr.ewmaProcMs * 0.85 + procMs * 0.15;
            tr.peakProcMs = (procMs > tr.peakProcMs) ? procMs : (tr.peakProcMs * 0.96 + procMs * 0.04);
        }
        tr.blockBudgetMs = (blockBudgetMs > 1.0) ? blockBudgetMs : 42.67;
        tr.lastSeenMs = nowMs;

        // Prune stale tracks (>15s idle) periodically
        if (nowMs - lastPruneMs_ >= 3000) {
            lastPruneMs_ = nowMs;
            for (auto it = tracks_.begin(); it != tracks_.end(); ) {
                if (nowMs - it->second.lastSeenMs > 15000) it = tracks_.erase(it);
                else ++it;
            }
        }
    }

    // Dynamic core bin-packing with hysteresis (runs on Android reader thread, zero USB cost).
    bool decidePoolForTrack(uint32_t instanceId, bool hintHeavy, bool isOffline) {
        if (isOffline) return true; // Offline render always gets big cores
        const int64_t nowMs = nowSteadyMs();
        std::lock_guard<std::mutex> lk(mutex_);

        auto it = tracks_.find(instanceId);
        if (it == tracks_.end()) {
            TrackInfo t;
            t.assignedBig = hintHeavy;
            t.lastSeenMs = nowMs;
            t.lastMigrateMs = nowMs;
            tracks_[instanceId] = t;
            return hintHeavy;
        }

        TrackInfo& t = it->second;
        t.lastSeenMs = nowMs;
        const double loadRatio = t.ewmaProcMs / std::max(1.0, t.blockBudgetMs);
        const bool isMeasuredHeavy = (t.ewmaProcMs >= 4.0) || (loadRatio >= 0.12);
        const bool isMeasuredLight = (t.ewmaProcMs > 0.0) && (t.ewmaProcMs <= 1.8) && (loadRatio <= 0.055);

        bool wantBig = t.assignedBig;
        if (nowMs - t.lastMigrateMs >= 1500) {
            // Case 1: Heavy track sitting on little core -> promote to big if big has headroom
            if (!t.assignedBig && isMeasuredHeavy && bigLoadPct_ < 82.0) {
                wantBig = true;
            }
            // Case 2: Light track sitting on big core -> demote to little when big is warm/busy
            else if (t.assignedBig && isMeasuredLight && (bigLoadPct_ > 45.0 || littleLoadPct_ < 60.0)) {
                wantBig = false;
            }
            // Case 3: Big pool saturated while little pool has clear room -> spill lighter big-pool tracks
            else if (t.assignedBig && bigLoadPct_ > 78.0 && littleLoadPct_ < 55.0 && loadRatio < 0.25) {
                wantBig = false;
            }
            // Case 4: Little pool saturated while big pool has clear room -> promote heavier little-pool tracks
            else if (!t.assignedBig && littleLoadPct_ > 78.0 && bigLoadPct_ < 55.0 && t.ewmaProcMs >= 1.2) {
                wantBig = true;
            }
        }

        if (wantBig != t.assignedBig) {
            t.assignedBig = wantBig;
            t.lastMigrateMs = nowMs;
            ++rebalanceCount_;
        }
        return t.assignedBig;
    }

    void decayIfIdle(int64_t nowMs) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (windowStartMs_ > 0 && nowMs - windowStartMs_ >= 600) {
            bigLoadPct_ *= 0.80;
            littleLoadPct_ *= 0.80;
            windowStartMs_ = nowMs;
            bigWindowMs_ = 0.0;
            littleWindowMs_ = 0.0;
        }
    }

    AiHandshakePayload buildHandshakePayload(float thermalHeadroom, uint8_t memPressure) const {
        std::lock_guard<std::mutex> lk(mutex_);
        AiHandshakePayload out{};
        out.role = 0; // Phone -> PC

        const bool adpf = adpfActive_.load(std::memory_order_relaxed);
        const bool batt = batteryExempt_.load(std::memory_order_relaxed);
        out.flags = (adpf ? 1u : 0u) | (batt ? 2u : 0u) | 4u; // bit2: mixing efficiency priority

        uint8_t bigCnt = 0, litCnt = 0;
        double heaviestPct = 0.0;
        for (const auto& kv : tracks_) {
            if (kv.second.assignedBig) ++bigCnt;
            else ++litCnt;
            const double pct = (kv.second.ewmaProcMs / std::max(1.0, kv.second.blockBudgetMs)) * 100.0;
            if (pct > heaviestPct) heaviestPct = pct;
        }
        out.big_track_count = bigCnt;
        out.little_track_count = litCnt;
        out.rebalance_count_lo = static_cast<uint8_t>(rebalanceCount_ & 0xFFu);

        // Adaptive safe ceiling: higher when ADPF active & thermally cool; backs down under pressure
        float ceiling = adpf ? 90.0f : 86.0f;
        if (thermalHeadroom >= 0.90f) ceiling = std::min(ceiling, 72.0f);
        else if (thermalHeadroom >= 0.80f) ceiling = std::min(ceiling, 80.0f);
        if (memPressure >= 2) ceiling = std::min(ceiling, 65.0f);
        else if (memPressure == 1) ceiling = std::min(ceiling, 78.0f);

        const float bigLoad = static_cast<float>(bigLoadPct_);
        const float litLoad = static_cast<float>(littleLoadPct_);
        const float bigHead = std::max(0.0f, ceiling - bigLoad);
        const float litHead = std::max(0.0f, ceiling - litLoad);

        out.big_load_pct = bigLoad;
        out.little_load_pct = litLoad;
        out.big_headroom_pct = bigHead;
        out.little_headroom_pct = litHead;
        out.safe_ceiling_pct = ceiling;
        out.heaviest_track_pct = static_cast<float>(std::min(100.0, heaviestPct));

        if (thermalHeadroom >= 0.95f || memPressure >= 2 || (bigLoad > 92.0f && litLoad > 85.0f) || heaviestPct > 92.0)
            out.advice = kAdviceShedHeavy;
        else if (litHead >= 20.0f && bigHead < 20.0f)
            out.advice = kAdviceExpandLittle;
        else if (bigHead >= 20.0f && litHead < 20.0f)
            out.advice = kAdviceExpandBig;
        else if (bigHead >= 20.0f && litHead >= 20.0f)
            out.advice = kAdviceExpandAny;
        else
            out.advice = kAdviceHold;

        return out;
    }

    void applyPcPolicy(const AiHandshakePayload& pc) {
        std::lock_guard<std::mutex> lk(mutex_);
        pcSuggestedCeiling_ = std::clamp(pc.safe_ceiling_pct, 55.0f, 95.0f);
    }

private:
    struct TrackInfo {
        double ewmaProcMs = 0.0;
        double peakProcMs = 0.0;
        double blockBudgetMs = 42.67;
        bool assignedBig = false;
        int64_t lastSeenMs = 0;
        int64_t lastMigrateMs = 0;
    };

    static int64_t nowSteadyMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    mutable std::mutex mutex_;
    int bigCores_ = 2;
    int littleCores_ = 4;
    std::atomic<bool> adpfActive_{false};
    std::atomic<bool> batteryExempt_{false};

    int64_t windowStartMs_ = 0;
    int64_t lastPruneMs_ = 0;
    double bigWindowMs_ = 0.0;
    double littleWindowMs_ = 0.0;
    double bigLoadPct_ = 0.0;
    double littleLoadPct_ = 0.0;
    uint32_t rebalanceCount_ = 0;
    float pcSuggestedCeiling_ = 86.0f;
    std::unordered_map<uint32_t, TrackInfo> tracks_;
};

} // namespace remotejsfx
