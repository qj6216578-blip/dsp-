#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <memory>
#include <unordered_map>

#include "protocol.h"
#include "BehaviorBrain.h"

namespace remotejsfx {

// v8.37: Dual-Peer Phone AI Scheduler running natively inside dsp_server.
// - Closed-loop bidirectional ceiling negotiation (actually enforces pcSuggestedCeiling_).
// - Tracks per-track EWMA + peak DSP time, per-pool loadSlope, and sustained thermalSlope.
// - Performs zero-USB-overhead dynamic bin-packing & core migration between big and little pools.
// - Offline multi-core spill: keeps heavy offline tracks on big cores, spills light ones to little cores.
// - Sudden unplug warm-cache: retains track profiles across brief disconnects for fast re-handshake.
// - Lightweight clamped online bias self-tuning (Safe-RL guardrail; auto-clamped to factory bounds).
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

    // Sudden unplug / link drop: retain warm per-track profiles for 120s grace window
    // so rapid replug resumes immediately without re-learning from scratch.
    void onDisconnect() {
        const int64_t nowMs = nowSteadyMs();
        std::lock_guard<std::mutex> lk(mutex_);
        disconnectedAtMs_ = nowMs;
        warmResumePending_ = !tracks_.empty();
        bigWindowMs_ = 0.0;
        littleWindowMs_ = 0.0;
        windowStartMs_ = 0;
        // v8.40: Zero stale load percentages on disconnect so reconnect never inherits phantom 90%+ lockup
        bigLoadPct_ = 0.0;
        littleLoadPct_ = 0.0;
        bigSlope_ = 0.0;
        littleSlope_ = 0.0;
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
            const double prevBig = bigLoadPct_;
            const double prevLit = littleLoadPct_;
            bigLoadPct_    = bigLoadPct_ * 0.65 + rawBig * 0.35;
            littleLoadPct_ = littleLoadPct_ * 0.65 + rawLit * 0.35;
            const double dtSec = std::max(0.25, elapsedMs / 1000.0);
            bigSlope_    = bigSlope_ * 0.60 + ((bigLoadPct_ - prevBig) / dtSec) * 0.40;
            littleSlope_ = littleSlope_ * 0.60 + ((littleLoadPct_ - prevLit) / dtSec) * 0.40;

            // Gentle clamped online self-tuning: reward calm headroom, trim back on near-saturation
            if (bigLoadPct_ > 84.0 || littleLoadPct_ > 84.0) {
                adaptiveCeilingBias_ = std::max(-8.0f, adaptiveCeilingBias_ - 0.15f);
            } else if (bigLoadPct_ < 65.0 && littleLoadPct_ < 65.0 && lastThermal_ < 0.78f) {
                adaptiveCeilingBias_ = std::min(4.0f, adaptiveCeilingBias_ + 0.03f);
            }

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

        // Track slow/spike count for local backoff
        if (procMs > tr.blockBudgetMs * 0.85) {
            tr.slowStreak = std::min(10, tr.slowStreak + 1);
        } else if (tr.slowStreak > 0) {
            --tr.slowStreak;
        }

        // Prune stale tracks (>120s idle during disconnect grace, >15s while active)
        if (nowMs - lastPruneMs_ >= 3000) {
            lastPruneMs_ = nowMs;
            const int64_t staleMs = (disconnectedAtMs_ > 0 && (nowMs - disconnectedAtMs_) < 120000) ? 120000 : 15000;
            for (auto it = tracks_.begin(); it != tracks_.end(); ) {
                if (nowMs - it->second.lastSeenMs > staleMs) it = tracks_.erase(it);
                else ++it;
            }
        }
    }

    // Dynamic core bin-packing with hysteresis + trend prediction + offline little-core spill.
    bool decidePoolForTrack(uint32_t instanceId, bool hintHeavy, bool isOffline) {
        const int64_t nowMs = nowSteadyMs();
        std::lock_guard<std::mutex> lk(mutex_);

        auto it = tracks_.find(instanceId);
        if (it == tracks_.end()) {
            TrackInfo t;
            t.assignedBig = isOffline ? (hintHeavy || littleLoadPct_ >= 70.0) : hintHeavy;
            t.lastSeenMs = nowMs;
            t.lastMigrateMs = nowMs;
            tracks_[instanceId] = t;
            return t.assignedBig;
        }

        TrackInfo& t = it->second;
        t.lastSeenMs = nowMs;
        const double loadRatio = t.ewmaProcMs / std::max(1.0, t.blockBudgetMs);

        // v8.37: Offline multi-core spill (don't lock all 18 offline tracks onto 2 big cores!).
        if (isOffline) {
            const bool offHeavy = hintHeavy || t.ewmaProcMs >= 3.5 || loadRatio >= 0.085 || t.slowStreak >= 2;
            if (offHeavy) {
                t.assignedBig = true;
                return true;
            }
            // Lightweight offline tracks spill to the 6 little cores when little pool has room
            if (t.ewmaProcMs > 0.0 && t.ewmaProcMs < 2.2 && littleLoadPct_ < 72.0) {
                if (t.assignedBig && nowMs - t.lastMigrateMs >= 1000) {
                    t.assignedBig = false;
                    t.lastMigrateMs = nowMs;
                    ++rebalanceCount_;
                }
                return t.assignedBig;
            }
            return t.assignedBig;
        }

        const bool isMeasuredHeavy = (t.ewmaProcMs >= 4.0) || (loadRatio >= 0.12) || (t.slowStreak >= 2);
        const bool isMeasuredLight = (t.ewmaProcMs > 0.0) && (t.ewmaProcMs <= 1.8) && (loadRatio <= 0.055) && (t.slowStreak == 0);
        const double projBig = std::clamp(bigLoadPct_ + bigSlope_ * 1.5, 0.0, 100.0);
        const double projLit = std::clamp(littleLoadPct_ + littleSlope_ * 1.5, 0.0, 100.0);

        bool wantBig = t.assignedBig;
        if (nowMs - t.lastMigrateMs >= 1500) {
            // Case 1: Heavy or slow-streaking track on little core -> promote to big if projected big has headroom
            if (!t.assignedBig && isMeasuredHeavy && projBig < 82.0) {
                wantBig = true;
            }
            // Case 2: Light track on big core -> demote to little when big is warm/rising or little is roomy
            else if (t.assignedBig && isMeasuredLight && (projBig > 42.0 || littleLoadPct_ < 60.0)) {
                wantBig = false;
            }
            // Case 3: Big pool approaching saturation while little has room -> spill lighter tracks
            else if (t.assignedBig && projBig > 76.0 && projLit < 58.0 && loadRatio < 0.25) {
                wantBig = false;
            }
            // Case 4: Little pool approaching saturation while big has room -> promote medium/heavier tracks
            else if (!t.assignedBig && projLit > 76.0 && projBig < 58.0 && t.ewmaProcMs >= 1.2) {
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
            bigSlope_ *= 0.50;
            littleSlope_ *= 0.50;
            windowStartMs_ = nowMs;
            bigWindowMs_ = 0.0;
            littleWindowMs_ = 0.0;
        }
    }

    AiHandshakePayload buildHandshakePayload(float thermalHeadroom, uint8_t memPressure) {
        const int64_t nowMs = nowSteadyMs();
        std::lock_guard<std::mutex> lk(mutex_);
        AiHandshakePayload out{};
        out.role = 0; // Phone -> PC

        // Update thermal slope (smoothed rate per second)
        if (lastThermalMs_ > 0 && nowMs > lastThermalMs_) {
            const double dtSec = std::max(0.25, (nowMs - lastThermalMs_) / 1000.0);
            const float instSlope = static_cast<float>((thermalHeadroom - lastThermal_) / dtSec);
            thermalSlope_ = thermalSlope_ * 0.70f + instSlope * 0.30f;
        }
        lastThermal_ = thermalHeadroom;
        lastThermalMs_ = nowMs;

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

        // Adaptive safe ceiling: base + clamped online bias, thermal slope backoff, mem pressure, AND closed-loop PC ceiling!
        float ceiling = (adpf ? 90.0f : 86.0f) + adaptiveCeilingBias_;
        if (thermalHeadroom >= 0.90f) ceiling = std::min(ceiling, 72.0f);
        else if (thermalHeadroom >= 0.80f || thermalSlope_ >= 0.015f) ceiling = std::min(ceiling, 80.0f);
        if (memPressure >= 2) ceiling = std::min(ceiling, 65.0f);
        else if (memPressure == 1) ceiling = std::min(ceiling, 78.0f);

        // v8.37: Actually enforce PC's negotiated safe ceiling when fresh (< 8s)
        if (pcPolicyRxMs_ > 0 && (nowMs - pcPolicyRxMs_) < 8000) {
            ceiling = std::min(ceiling, pcSuggestedCeiling_);
        }
        ceiling = std::clamp(ceiling, 55.0f, 92.0f);

        const float bigLoad = static_cast<float>(bigLoadPct_);
        const float litLoad = static_cast<float>(littleLoadPct_);
        const float projBig = static_cast<float>(std::clamp(bigLoadPct_ + bigSlope_ * 1.5, 0.0, 100.0));
        const float projLit = static_cast<float>(std::clamp(littleLoadPct_ + littleSlope_ * 1.5, 0.0, 100.0));
        const float bigHead = std::max(0.0f, ceiling - std::max(bigLoad, projBig));
        const float litHead = std::max(0.0f, ceiling - std::max(litLoad, projLit));

        // v8.40: Suppress phantom little/big pool load readings when no tracks are active at all
        out.big_load_pct = (bigCnt + litCnt == 0) ? 0.0f : bigLoad;
        out.little_load_pct = (bigCnt + litCnt == 0) ? 0.0f : litLoad;
        out.big_headroom_pct = bigHead;
        out.little_headroom_pct = litHead;
        out.safe_ceiling_pct = ceiling;
        out.heaviest_track_pct = static_cast<float>(std::min(100.0, heaviestPct));

        // v8.38: Feed 16-d state vector to 1.1 MB pure-C++ BehaviorBrain (prediction + Actor-Critic + rollout)
        const float feat[BehaviorBrain::kFeat] = {
            bigLoad / 100.0f, litLoad / 100.0f,
            static_cast<float>(std::clamp(bigSlope_ / 50.0, -1.0, 1.0)),
            static_cast<float>(std::clamp(littleSlope_ / 50.0, -1.0, 1.0)),
            thermalHeadroom, std::clamp(thermalSlope_ * 10.0f, -1.0f, 1.0f),
            memPressure / 2.0f, 0.0f, 0.0f, 0.0f, 0.0f,
            std::min(1.0f, static_cast<float>(tracks_.size()) / 24.0f),
            adpf ? 1.0f : 0.0f, batt ? 1.0f : 0.0f,
            static_cast<float>(heaviestPct / 100.0),
            ceiling / 100.0f
        };
        const auto prop = brain_->observeAndPropose(feat);
        const float teamR = BehaviorBrain::computeTeamReward(bigLoad, litLoad, thermalHeadroom, 20.0f, 0, 0, false);
        brain_->recordTeamFeedback(teamR, (bigLoad < 30.0f && litLoad < 30.0f));

        // v8.40: Never trigger load-based SHED/veto when zero DSP tracks are actually running on phone
        const bool hasActiveTracks = (bigCnt + litCnt) > 0;
        const bool hardRisk = (thermalHeadroom >= 0.92f) || (thermalSlope_ >= 0.03f && thermalHeadroom >= 0.78f)
                           || (memPressure >= 2)
                           || (hasActiveTracks && ((projBig > 90.0f && projLit > 84.0f) || (heaviestPct > 92.0)));
        const bool riskVeto = hardRisk || (hasActiveTracks && prop.riskVeto);

        if (riskVeto)
            out.advice = kAdviceShedHeavy;
        else if (litHead >= 20.0f && bigHead < 20.0f)
            out.advice = kAdviceExpandLittle;
        else if (bigHead >= 20.0f && litHead < 20.0f)
            out.advice = kAdviceExpandBig;
        else if (bigHead >= 20.0f && litHead >= 20.0f)
            out.advice = (prop.action == kAdviceHold && prop.confidence >= 3) ? kAdviceHold : kAdviceExpandAny;
        else
            out.advice = kAdviceHold;

        // v8.38: Populate version code & dual-brain negotiation flags2
        out.build_code = kAppBuildCode;
        const uint8_t conf = std::max<uint8_t>(prop.confidence, (tracks_.size() >= 4) ? 2u : 1u);
        const uint8_t warmBit = warmResumePending_ ? 8u : 0u;
        out.flags2 = static_cast<uint8_t>((conf & 0x03u)
                   | (riskVeto ? 4u : 0u)
                   | warmBit
                   | ((out.advice & 0x0Fu) << 4));
        if (warmResumePending_) {
            warmResumePending_ = false;
            disconnectedAtMs_ = 0;
        }

        return out;
    }

    void applyPcPolicy(const AiHandshakePayload& pc) {
        std::lock_guard<std::mutex> lk(mutex_);
        pcSuggestedCeiling_ = std::clamp(pc.safe_ceiling_pct, 55.0f, 95.0f);
        pcPolicyRxMs_ = nowSteadyMs();
    }

private:
    struct TrackInfo {
        double ewmaProcMs = 0.0;
        double peakProcMs = 0.0;
        double blockBudgetMs = 42.67;
        bool assignedBig = false;
        int slowStreak = 0;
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
    int64_t disconnectedAtMs_ = 0;
    bool warmResumePending_ = false;

    double bigWindowMs_ = 0.0;
    double littleWindowMs_ = 0.0;
    double bigLoadPct_ = 0.0;
    double littleLoadPct_ = 0.0;
    double bigSlope_ = 0.0;
    double littleSlope_ = 0.0;

    float lastThermal_ = 0.0f;
    float thermalSlope_ = 0.0f;
    int64_t lastThermalMs_ = 0;

    float adaptiveCeilingBias_ = 0.0f;
    uint32_t rebalanceCount_ = 0;
    float pcSuggestedCeiling_ = 86.0f;
    int64_t pcPolicyRxMs_ = 0;
    std::unordered_map<uint32_t, TrackInfo> tracks_;
    std::unique_ptr<BehaviorBrain> brain_{std::make_unique<BehaviorBrain>()};
};

} // namespace remotejsfx
