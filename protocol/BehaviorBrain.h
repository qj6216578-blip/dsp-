#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>

namespace remotejsfx {

// v8.38: Pure-C++17 Dual-Brain Behavioral Micro-Model (~1.5 MB runtime footprint, zero external deps).
// Designed for BOTH Android (PhoneAiScheduler) and PC (AiCoordinator) as equal-strength cooperating brains.
//
// Components:
//   1. State History Ring (16 steps x 16 features) -> 4-8s sliding context
//   2. Multi-Lag Temporal Predictor (TCN-style head) -> forecasts big/lit/thermal/rtt 2-5s ahead
//   3. Actor-Critic MLP (16 -> 64 -> 5 actions + Value head) -> smooth multi-signal policy scoring
//   4. One-Step World-Model Rollout -> evaluates candidate actions against predicted risk
//   5. Plugin / Condition Profile Table (1024 hashed slots) -> cross-session memory
//   6. Experience Replay Buffer (8192 transitions, ~1.4 MB) -> low-priority idle mini-batch SGD
//   7. Factory-Weight Snapshot + Auto-Rollback -> reverts safely if online reward degrades
//   8. Joint-Decision Negotiation -> 1-RTT consensus with conservative risk_veto arbitration
class BehaviorBrain {
public:
    static constexpr int kFeat       = 16;
    static constexpr int kWindow     = 16;
    static constexpr int kHidden     = 64;
    static constexpr int kActions    = 5;  // 0=HOLD,1=EXPAND_ANY,2=EXPAND_BIG,3=EXPAND_LITTLE,4=SHED_HEAVY
    static constexpr int kPred       = 4;  // predBig, predLit, predThermal, predRtt
    static constexpr int kReplayCap  = 8192;
    static constexpr int kProfileCap = 1024;

    struct Proposal {
        uint8_t action      = 1;     // 0..4
        uint8_t confidence  = 1;     // 0..3
        bool    riskVeto    = false;
        float   valueEst    = 0.0f;
        float   predBig     = 0.0f;
        float   predLit     = 0.0f;
        float   predThermal = 0.0f;
        float   predRttNorm = 0.0f;
        std::array<float, kActions> probs{};
    };

    struct JointDecision {
        uint8_t action     = 1;
        bool    vetoed     = false;
        uint8_t confidence = 1;
        float   score      = 0.0f;
    };

    struct PluginProfile {
        uint32_t hash       = 0;
        float    bigMs      = 0.0f;
        float    littleMs   = 0.0f;
        float    offlineMs  = 0.0f;
        float    peakRatio  = 1.0f;
        uint32_t samples    = 0;
        uint32_t glitches   = 0;
    };

    struct Weights {
        float w1[kHidden][kFeat];
        float b1[kHidden];
        float wa[kActions][kHidden];
        float ba[kActions];
        float wv[kHidden];
        float bv;
        float wt[kPred][kFeat]; // temporal predictor head over weighted recent trend
        float bt[kPred];
    };

    struct Transition {
        float   s[kFeat];
        float   ns[kFeat];
        float   reward;
        uint8_t action;
        uint8_t pad[3];
    };

    BehaviorBrain() {
        initFactoryWeights(factory_);
        w_ = factory_;
        std::memset(history_, 0, sizeof(history_));
        for (auto& p : profiles_) p = PluginProfile{};
        std::memset(replay_, 0, sizeof(replay_));
        std::memset(lastState_, 0, sizeof(lastState_));
    }

    static constexpr size_t memoryFootprintBytes() {
        return sizeof(BehaviorBrain);
    }

    // Shared Team Reward: BOTH brains score the outcome of a joint decision with the exact same formula
    // so they learn cooperatively instead of shifting load onto each other.
    static float computeTeamReward(float bigLoadPct, float litLoadPct, float thermalHeadroom,
                                   float rttMs, int dropsDelta, int resyncDelta, bool isOffline) {
        const float bigU = std::clamp(bigLoadPct / 100.0f, 0.0f, 1.0f);
        const float litU = std::clamp(litLoadPct / 100.0f, 0.0f, 1.0f);
        const float avgUtil = (bigU + litU) * 0.5f;
        const float imbalance = std::fabs(bigU - litU);
        const float utilScore = (isOffline ? (avgUtil * 1.1f) : (avgUtil * 0.85f)) - imbalance * 0.25f;

        const float dropPen   = std::min(1.5f, dropsDelta * 0.22f + resyncDelta * 0.15f);
        const float rttPen    = (rttMs > 60.0f) ? std::min(0.8f, (rttMs - 60.0f) / 300.0f) : 0.0f;
        const float thermPen  = (thermalHeadroom > 0.78f) ? std::min(1.0f, (thermalHeadroom - 0.78f) * 4.0f) : 0.0f;

        return std::clamp(utilScore - dropPen - rttPen - thermPen, -2.0f, 1.5f);
    }

    // 1-RTT Joint-Decision Negotiation between two equal-strength brains.
    static JointDecision negotiateJointDecision(const Proposal& local, uint8_t peerAction,
                                                uint8_t peerConf, bool peerVeto) {
        JointDecision out{};
        const float wLocal = 0.25f + 0.25f * static_cast<float>(local.confidence & 0x03u);
        const float wPeer  = 0.25f + 0.25f * static_cast<float>(peerConf & 0x03u);

        // Conservative risk veto: if either brain predicts severe risk, refuse expansion.
        if (local.riskVeto || peerVeto) {
            out.vetoed = true;
            out.action = (local.action == 4 || peerAction == 4) ? 4 : 0; // SHED_HEAVY or HOLD
            out.confidence = std::max(local.confidence, peerConf);
            out.score = -1.0f;
            return out;
        }

        if (local.action == peerAction) {
            out.action = local.action;
            out.confidence = std::min<uint8_t>(3, std::max(local.confidence, peerConf));
            out.score = wLocal + wPeer;
            return out;
        }

        // Conflict resolution: weighted preference, biasing gently toward safer non-expansion under uncertainty.
        const bool localIsExpand = (local.action >= 1 && local.action <= 3);
        const bool peerIsExpand  = (peerAction >= 1 && peerAction <= 3);
        if (localIsExpand && !peerIsExpand && wPeer >= wLocal * 0.75f) {
            out.action = peerAction;
        } else if (peerIsExpand && !localIsExpand && wLocal >= wPeer * 0.75f) {
            out.action = local.action;
        } else {
            out.action = (wPeer > wLocal) ? peerAction : local.action;
        }
        out.confidence = (wPeer > wLocal) ? peerConf : local.confidence;
        out.score = std::fabs(wLocal - wPeer);
        return out;
    }

    // Build normalized 16-d state vector from raw hardware & link signals, run temporal predictor + Actor-Critic + 1-step rollout.
    Proposal observeAndPropose(const float raw[kFeat]) {
        std::lock_guard<std::mutex> lk(mutex_);

        float s[kFeat];
        for (int i = 0; i < kFeat; ++i) {
            s[i] = std::clamp(raw[i], -2.0f, 2.0f);
            history_[histHead_][i] = s[i];
        }
        histHead_ = (histHead_ + 1) % kWindow;
        if (histCount_ < kWindow) ++histCount_;

        // Temporal summary (exponentially emphasizes recent frames + trend delta)
        float trend[kFeat]{};
        if (histCount_ >= 2) {
            const int prevIdx = (histHead_ + kWindow - std::min(histCount_, 6)) % kWindow;
            for (int i = 0; i < kFeat; ++i) {
                trend[i] = 0.65f * s[i] + 0.35f * (s[i] - history_[prevIdx][i]);
            }
        } else {
            std::memcpy(trend, s, sizeof(trend));
        }

        // 1. Temporal horizon forecast (2-5s ahead)
        float pred[kPred]{};
        for (int o = 0; o < kPred; ++o) {
            float acc = w_.bt[o];
            for (int i = 0; i < kFeat; ++i) acc += w_.wt[o][i] * trend[i];
            pred[o] = std::clamp(acc, 0.0f, 1.0f);
        }

        // 2. Actor-Critic MLP forward pass
        float h[kHidden];
        for (int j = 0; j < kHidden; ++j) {
            float acc = w_.b1[j];
            for (int i = 0; i < kFeat; ++i) acc += w_.w1[j][i] * s[i];
            h[j] = std::tanh(acc);
        }

        float logits[kActions];
        float maxLogit = -1e9f;
        for (int a = 0; a < kActions; ++a) {
            float acc = w_.ba[a];
            for (int j = 0; j < kHidden; ++j) acc += w_.wa[a][j] * h[j];
            logits[a] = acc;
            if (acc > maxLogit) maxLogit = acc;
        }

        float val = w_.bv;
        for (int j = 0; j < kHidden; ++j) val += w_.wv[j] * h[j];

        // 3. One-step world-model risk rollout adjustment
        const float bigLoad     = s[0];
        const float litLoad     = s[1];
        const float thermal     = s[4];
        const float memPress    = s[6];
        const float rttNorm     = s[7];
        const float dropsNorm   = s[9];
        const float predBig     = std::max(bigLoad, pred[0]);
        const float predLit     = std::max(litLoad, pred[1]);
        const float predThermal = std::max(thermal, pred[2]);

        const bool hardRisk = (predThermal >= 0.91f) || (memPress >= 0.95f)
                           || (predBig > 0.90f && predLit > 0.84f) || (dropsNorm > 0.70f && rttNorm > 0.65f);

        // Apply world-model penalties directly to candidate action logits
        if (predBig > 0.78f) { logits[1] -= 0.8f; logits[2] -= 1.6f; logits[3] += 0.6f; }
        if (predLit > 0.78f) { logits[1] -= 0.8f; logits[3] -= 1.6f; logits[2] += 0.4f; }
        if (hardRisk)        { logits[4] += 2.5f; logits[1] -= 2.0f; logits[2] -= 2.0f; logits[3] -= 2.0f; }

        // Softmax
        maxLogit = -1e9f;
        for (int a = 0; a < kActions; ++a) maxLogit = std::max(maxLogit, logits[a]);
        float sumExp = 0.0f;
        Proposal prop{};
        for (int a = 0; a < kActions; ++a) {
            prop.probs[a] = std::exp(logits[a] - maxLogit);
            sumExp += prop.probs[a];
        }
        uint8_t bestA = 0;
        float bestP = -1.0f;
        for (int a = 0; a < kActions; ++a) {
            prop.probs[a] /= std::max(1e-6f, sumExp);
            if (prop.probs[a] > bestP) {
                bestP = prop.probs[a];
                bestA = static_cast<uint8_t>(a);
            }
        }

        // Record previous transition if we have a prior observation
        if (hasLast_) {
            const float r = computeTeamReward(bigLoad * 100.0f, litLoad * 100.0f, thermal,
                                              rttNorm * 300.0f, static_cast<int>(std::round(dropsNorm * 10.0f)),
                                              0, s[10] > 0.5f);
            pushTransitionLocked(lastState_, lastAction_, r, s);
        }

        std::memcpy(lastState_, s, sizeof(lastState_));
        lastAction_ = bestA;
        hasLast_ = true;

        prop.action = bestA;
        prop.riskVeto = hardRisk;
        prop.confidence = (bestP >= 0.55f && histCount_ >= 4) ? 3 : ((bestP >= 0.35f) ? 2 : 1);
        prop.valueEst = val;
        prop.predBig = predBig;
        prop.predLit = predLit;
        prop.predThermal = predThermal;
        prop.predRttNorm = pred[3];
        return prop;
    }

    // Explicitly apply external Shared Team Reward (from PC+Phone joint outcome) & run lightweight online step
    void recordTeamFeedback(float teamReward, bool allowTrainStep) {
        std::lock_guard<std::mutex> lk(mutex_);
        rollingReward_ = rollingReward_ * 0.90f + teamReward * 0.10f;
        ++feedbackSteps_;

        // Auto-rollback if learned weights persistently underperform factory baseline
        if (feedbackSteps_ >= 40 && rollingReward_ < -0.55f) {
            w_ = factory_;
            rollingReward_ = 0.0f;
            feedbackSteps_ = 0;
            ++rollbackCount_;
            return;
        }

        if (allowTrainStep && replayCount_ >= 16) {
            trainMiniBatchLocked(8, 0.0025f);
        }
    }

    void updatePluginProfile(uint32_t hash, float ms, bool isBig, bool isOffline, bool glitched) {
        if (hash == 0) return;
        std::lock_guard<std::mutex> lk(mutex_);
        auto& slot = profiles_[hash % kProfileCap];
        if (slot.hash != hash) {
            slot = PluginProfile{};
            slot.hash = hash;
        }
        if (isOffline) {
            slot.offlineMs = (slot.samples == 0) ? ms : (slot.offlineMs * 0.85f + ms * 0.15f);
        } else if (isBig) {
            slot.bigMs = (slot.bigMs <= 0.0f) ? ms : (slot.bigMs * 0.85f + ms * 0.15f);
        } else {
            slot.littleMs = (slot.littleMs <= 0.0f) ? ms : (slot.littleMs * 0.85f + ms * 0.15f);
        }
        if (glitched) ++slot.glitches;
        ++slot.samples;
    }

    bool saveToFile(const char* path) const {
        if (!path || !*path) return false;
        std::lock_guard<std::mutex> lk(mutex_);
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        const uint32_t magic = 0x524A424Du; // "RJBM"
        const uint32_t ver   = 1u;
        ofs.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
        ofs.write(reinterpret_cast<const char*>(&ver), sizeof(ver));
        ofs.write(reinterpret_cast<const char*>(&w_), sizeof(w_));
        ofs.write(reinterpret_cast<const char*>(profiles_), sizeof(profiles_));
        return ofs.good();
    }

    bool loadFromFile(const char* path) {
        if (!path || !*path) return false;
        std::lock_guard<std::mutex> lk(mutex_);
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return false;
        uint32_t magic = 0, ver = 0;
        ifs.read(reinterpret_cast<char*>(&magic), sizeof(magic));
        ifs.read(reinterpret_cast<char*>(&ver), sizeof(ver));
        if (magic != 0x524A424Du || ver != 1u) return false;
        Weights tmpW{};
        ifs.read(reinterpret_cast<char*>(&tmpW), sizeof(tmpW));
        if (!ifs) return false;
        ifs.read(reinterpret_cast<char*>(profiles_), sizeof(profiles_));
        if (!ifs) return false;
        w_ = tmpW;
        return true;
    }

    uint32_t getRollbackCount() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return rollbackCount_;
    }

    float getRollingReward() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return rollingReward_;
    }

    int getReplayCount() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return replayCount_;
    }

private:
    static void initFactoryWeights(Weights& w) {
        std::memset(&w, 0, sizeof(w));
        // Distilled stable priors matching RemoteJSFX field-tested rules:
        // Features: [0]bigLoad, [1]litLoad, [2]bigSlope, [3]litSlope, [4]thermal, [5]thermalSlope,
        //           [6]memPress, [7]rttNorm, [8]jitterNorm, [9]dropsNorm, [10]isOffline, [11]trackNorm, ...
        w.ba[0] =  0.15f; // HOLD
        w.ba[1] =  0.55f; // EXPAND_ANY (default mixing-efficiency bias)
        w.ba[2] =  0.20f; // EXPAND_BIG
        w.ba[3] =  0.25f; // EXPAND_LITTLE
        w.ba[4] = -1.20f; // SHED_HEAVY (conservative unless pressure is real)

        // Small deterministic structured input->hidden weights for smooth multi-signal sensitivity
        for (int j = 0; j < kHidden; ++j) {
            w.w1[j][j % kFeat] = (j < 32) ? 0.5f : -0.5f;
            w.w1[j][(j * 3 + 1) % kFeat] = 0.2f;
            w.wv[j] = (j % 2 == 0) ? 0.05f : -0.05f;
        }
        // Actor sensitivity to pressure features (via direct hidden channels)
        for (int j = 0; j < 16; ++j) {
            w.wa[4][j] = (j == 0 || j == 1 || j == 4 || j == 6 || j == 7 || j == 9) ? 0.35f : 0.0f;
            w.wa[1][j] = (j == 0 || j == 1 || j == 4 || j == 7) ? -0.25f : 0.0f;
        }
        // Temporal predictor initialized as near-identity pass-through for big/lit/thermal/rtt
        w.wt[0][0] = 0.85f; w.wt[0][2] = 0.35f; // predBig
        w.wt[1][1] = 0.85f; w.wt[1][3] = 0.35f; // predLit
        w.wt[2][4] = 0.90f; w.wt[2][5] = 0.40f; // predThermal
        w.wt[3][7] = 0.80f; w.wt[3][8] = 0.25f; // predRtt
    }

    void pushTransitionLocked(const float s[kFeat], uint8_t action, float reward, const float ns[kFeat]) {
        Transition& tr = replay_[replayHead_];
        std::memcpy(tr.s, s, sizeof(tr.s));
        std::memcpy(tr.ns, ns, sizeof(tr.ns));
        tr.reward = reward;
        tr.action = action;
        replayHead_ = (replayHead_ + 1) % kReplayCap;
        if (replayCount_ < kReplayCap) ++replayCount_;
    }

    void trainMiniBatchLocked(int batchSize, float lr) {
        for (int b = 0; b < batchSize; ++b) {
            rngState_ = rngState_ * 1664525u + 1013904223u;
            const int idx = static_cast<int>(rngState_ % static_cast<uint32_t>(replayCount_));
            const Transition& tr = replay_[idx];

            float h[kHidden];
            for (int j = 0; j < kHidden; ++j) {
                float acc = w_.b1[j];
                for (int i = 0; i < kFeat; ++i) acc += w_.w1[j][i] * tr.s[i];
                h[j] = std::tanh(acc);
            }

            float v = w_.bv;
            for (int j = 0; j < kHidden; ++j) v += w_.wv[j] * h[j];
            const float adv = std::clamp(tr.reward - v, -1.5f, 1.5f);

            // Critic update
            w_.bv = std::clamp(w_.bv + lr * adv, -2.0f, 2.0f);
            for (int j = 0; j < kHidden; ++j) {
                w_.wv[j] = std::clamp(w_.wv[j] + lr * adv * h[j], -2.0f, 2.0f);
            }

            // Policy update on executed action only (clamped Safe-RL step)
            const uint8_t a = (tr.action < kActions) ? tr.action : 0;
            w_.ba[a] = std::clamp(w_.ba[a] + lr * adv * 0.5f, -3.0f, 3.0f);
            for (int j = 0; j < kHidden; ++j) {
                w_.wa[a][j] = std::clamp(w_.wa[a][j] + lr * adv * h[j] * 0.5f, -3.0f, 3.0f);
            }
        }
    }

    mutable std::mutex mutex_;
    Weights w_{};
    Weights factory_{};
    float history_[kWindow][kFeat]{};
    int histHead_ = 0;
    int histCount_ = 0;
    float lastState_[kFeat]{};
    uint8_t lastAction_ = 1;
    bool hasLast_ = false;
    float rollingReward_ = 0.0f;
    int feedbackSteps_ = 0;
    uint32_t rollbackCount_ = 0;
    uint32_t rngState_ = 0x13579BDFu;
    int replayHead_ = 0;
    int replayCount_ = 0;
    PluginProfile profiles_[kProfileCap]{};
    Transition replay_[kReplayCap]{};
};

} // namespace remotejsfx
