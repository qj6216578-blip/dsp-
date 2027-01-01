#pragma once
#include <JuceHeader.h>
#include "protocol.h"
#include "wire_codec.h"
#include "audio_codecs.h"
#include "AiCoordinator.h"
#include "DiagnosticLog.h"
#include "MacUsbAoa.h"
#include <algorithm>
#include <atomic>
#if !JUCE_WINDOWS
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <errno.h>
#endif
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <cmath>
#include <vector>

#if !JUCE_WINDOWS
#include <cerrno>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#endif

namespace remotejsfx {

class MultiplexedTransport : private juce::Thread
{
public:
    using AudioCallback = std::function<void(uint32_t seqId, int numSamples, int numChannels,
                                             bool isDouble, const uint8_t* data, size_t bytes,
                                             float rttMs, float procMs)>;
    using EventCallback = std::function<void()>;
    using ScriptAckCallback = std::function<void(bool ok)>;

    struct OfflineResult {
        bool ready = false;
        uint32_t seqId = 0;
        int numSamples = 0;
        int numChannels = 0;
        bool isDouble = true;
        std::vector<uint8_t> data;
    };

    static MultiplexedTransport& instance()
    {
        // v8.0 (#1): Immortal singleton prevents static-destruction deadlock on macOS REAPER exit
        static MultiplexedTransport* g = new MultiplexedTransport();
        return *g;
    }

    void registerClient(uint32_t instanceId, AudioCallback onAudio, EventCallback onGoingOffline, ScriptAckCallback onScriptAck = nullptr)
    {
        {
            std::lock_guard<std::mutex> lock(clientsMutex_);
            Client c;
            c.onAudio = std::move(onAudio);
            c.onGoingOffline = std::move(onGoingOffline);
            c.onScriptAck = std::move(onScriptAck);
            clients_[instanceId] = std::move(c);
        }
        if (!isThreadRunning())
            startThread(juce::Thread::Priority::high);
    }

    void unregisterClient(uint32_t instanceId)
    {
        sendPacket(MsgType::Unload, 0, instanceId, nullptr, 0);
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clients_.erase(instanceId);
        std::lock_guard<std::mutex> ol(opusMutex_);
        opusCodecs_.erase(instanceId);
    }

    bool isConnected() const { return connected_.load(); }
    bool isSessionVerified() const { return sessionVerified_.load(std::memory_order_acquire); }
    uint32_t getConnectionEpoch() const { return connectionEpoch_.load(); }

    // v8.32: Scene-semantic state shared across all instances (Wi-Fi Listen-Only + Offline BW isolation)
    void setListenOnlyMode(bool enabled) { listenOnlyMode_.store(enabled, std::memory_order_relaxed); }
    bool isListenOnlyMode() const { return listenOnlyMode_.load(std::memory_order_relaxed); }
    void setOfflineActive(bool active, int64_t nowMs)
    {
        if (active)
        {
            offlineActiveCount_.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            int cur = offlineActiveCount_.fetch_sub(1, std::memory_order_relaxed);
            if (cur <= 1)
            {
                offlineActiveCount_.store(0, std::memory_order_relaxed);
                lastOfflineEndMs_.store(nowMs, std::memory_order_relaxed);
            }
        }
    }
    bool isInOfflineOrCooldown(int64_t nowMs, int64_t cooldownMs = 2500) const
    {
        if (offlineActiveCount_.load(std::memory_order_relaxed) > 0) return true;
        const int64_t endMs = lastOfflineEndMs_.load(std::memory_order_relaxed);
        return (endMs > 0 && nowMs >= endMs && (nowMs - endMs) < cooldownMs);
    }
    float getPhoneLoadPct() const { return phoneLoadPct_.load(); }
    float getBandwidthMBs() const { return bandwidthMBs_.load(); }
    int getCompRatioPct() const { return compRatioPct_.load(); }
    void setAudioCodecMode(AudioCodecMode mode)
    {
        codecMode_.store(static_cast<int>(mode), std::memory_order_relaxed);
        saveTransportConfig(getTransportMode(), getTargetHost());
        RJ_LOG("CODEC_MODE", "mode=" + juce::String(static_cast<int>(mode)));
    }

    AudioCodecMode getAudioCodecMode() const
    {
        return static_cast<AudioCodecMode>(codecMode_.load(std::memory_order_relaxed));
    }

    bool isRemoteMonitorEnabled() const { return remoteMonitorEnabled_.load(std::memory_order_relaxed); }
    uint32_t getRemoteMonitorSeq() const { return remoteMonitorSeq_.load(std::memory_order_acquire); }
    void markMeterOnlyActive(int64_t nowMs) { lastMeterOnlyMs_.store(nowMs, std::memory_order_relaxed); }
    bool isAnyMeterOnlyActive(int64_t nowMs) const { return (nowMs - lastMeterOnlyMs_.load(std::memory_order_relaxed)) < 500; }
    // v8.1: Global single-owner Meter mutual exclusion (last-checked instance wins)
    void claimMeterOwner(uint32_t instanceId) { activeMeterInstanceId_.store(instanceId, std::memory_order_relaxed); }
    void releaseMeterOwner(uint32_t instanceId) {
        uint32_t expected = instanceId;
        activeMeterInstanceId_.compare_exchange_strong(expected, 0, std::memory_order_relaxed);
    }
    uint32_t getActiveMeterOwner() const { return activeMeterInstanceId_.load(std::memory_order_relaxed); }
    bool isMeterOwner(uint32_t instanceId) const { return activeMeterInstanceId_.load(std::memory_order_relaxed) == instanceId; }

    enum class TrackRole { Backing = 0, Vocal = 1, Master = 2 };

    void reportTrackPower(uint32_t instanceId, TrackRole role, float meanPower, int64_t nowMs)
    {
        std::lock_guard<std::mutex> lk(blendMutex_);
        auto& e = blendTracks_[instanceId];
        e.role = role;
        e.meanPower = (meanPower > 0.0f && std::isfinite(meanPower)) ? meanPower : 0.0f;
        e.lastMs = nowMs;
    }

    void computeVocalBlend(int64_t nowMs, bool& outValid, bool& outVocalActive, float& outDeltaDb)
    {
        outValid = false;
        outVocalActive = false;
        outDeltaDb = 0.0f;
        double vocalPwr = 0.0, backingPwr = 0.0, masterPwr = 0.0;
        int vocalCnt = 0, backingCnt = 0, masterCnt = 0;
        {
            std::lock_guard<std::mutex> lk(blendMutex_);
            for (auto it = blendTracks_.begin(); it != blendTracks_.end(); )
            {
                if (nowMs - it->second.lastMs > 1200)
                {
                    it = blendTracks_.erase(it);
                    continue;
                }
                if (it->second.role == TrackRole::Vocal)        { vocalPwr   += it->second.meanPower; ++vocalCnt; }
                else if (it->second.role == TrackRole::Master)  { masterPwr  += it->second.meanPower; ++masterCnt; }
                else                                            { backingPwr += it->second.meanPower; ++backingCnt; }
                ++it;
            }
        }
        if (vocalCnt <= 0) return;
        double refBackPwr = backingPwr;
        if (backingCnt <= 0 && masterCnt > 0)
            refBackPwr = std::max(1e-12, masterPwr - vocalPwr);
        const float vDb = static_cast<float>(10.0 * std::log10(std::max(1e-12, vocalPwr)));
        const float bDb = static_cast<float>(10.0 * std::log10(std::max(1e-12, refBackPwr)));
        outValid = true;
        outVocalActive = (vDb > -42.0f);
        outDeltaDb = vDb - bDb;
    }

    // v8.2: Send single-link Rack chain execution order to Android
    void sendChainOrder(uint32_t headInstanceId, const std::vector<ChainSlotEntry>& slots)
    {
        if (!isConnected()) return;
        const uint32_t count = static_cast<uint32_t>(std::min<size_t>(slots.size(), kMaxRackSlots));
        std::vector<uint8_t> payload(sizeof(ChainOrderHeader) + count * sizeof(ChainSlotEntry), 0);
        auto* ch = reinterpret_cast<ChainOrderHeader*>(payload.data());
        ch->head_instance_id = headInstanceId;
        ch->slot_count = count;
        if (count > 0)
            std::memcpy(payload.data() + sizeof(ChainOrderHeader), slots.data(), count * sizeof(ChainSlotEntry));
        sendPacket(MsgType::ChainOrder, 0, headInstanceId, payload.data(), static_cast<uint32_t>(payload.size()));
    }

    void sendMeterFrame(const MeterFramePayload& frame)
    {
        if (!connected_.load()) return;
        sendPacket(MsgType::MeterFrame, kFlagMeterOnly, 0, &frame, static_cast<uint32_t>(sizeof(frame)));
    }

    void sendSandboxParams(uint32_t instanceId, const SandboxParamsPayload& params)
    {
        if (!connected_.load()) return;
        sendPacket(MsgType::SandboxParams, kFlagSandboxReverb, instanceId, &params, static_cast<uint32_t>(sizeof(params)));
    }

    bool pollRemoteSandboxParams(int64_t& lastSeq, SandboxParamsPayload& out)
    {
        const int64_t cur = remoteSandboxSeq_.load(std::memory_order_acquire);
        if (cur <= lastSeq) return false;
        std::lock_guard<std::mutex> lk(remoteSandboxMutex_);
        out = remoteSandboxParams_;
        lastSeq = cur;
        return true;
    }

    void sendMonitorAudio(int numSamples, int numChannels, int sampleRate, const float* interleaved)
    {
        if (!connected_.load() || !interleaved || numSamples <= 0 || numChannels <= 0) return;
        // Always send single stereo monitor stream as uncompressed Raw float32 (~0.37 MB/s @ 48kHz)
        // to eliminate Opus stutter and save CPU on both PC audio thread and Android.
        (void)sampleRate;
        const uint16_t flags = kFlagMeterOnly;
        const size_t rawBytes = static_cast<size_t>(numSamples * numChannels) * sizeof(float);
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(interleaved);
        const size_t len = rawBytes;
        const uint32_t totalPayload = static_cast<uint32_t>(sizeof(AudioPayloadHeader) + len);
        std::vector<uint8_t> pkt(sizeof(PacketHeader) + totalPayload);
        auto* ph = reinterpret_cast<PacketHeader*>(pkt.data());
        ph->magic = kMagic;
        ph->msg_type = static_cast<uint16_t>(MsgType::MonitorAudio);
        ph->flags = flags;
        ph->instance_id = 0;
        ph->payload_len = totalPayload;
        auto* ah = reinterpret_cast<AudioPayloadHeader*>(pkt.data() + sizeof(PacketHeader));
        ah->seq_id = 0;
        ah->num_samples = static_cast<uint32_t>(numSamples);
        ah->num_channels = static_cast<uint16_t>(numChannels);
        ah->proc_ms_x100 = 0;
        std::memcpy(pkt.data() + sizeof(PacketHeader) + sizeof(AudioPayloadHeader), ptr, len);
        {
            std::lock_guard<std::mutex> lock(txMutex_);
            if (txAudioQueue_.size() < 64)
                txAudioQueue_.push_back(std::move(pkt));
        }
        notify();
    }

    int getDropCount() const { return dropCount_.load(); }
    void recordDrop() { dropCount_.fetch_add(1, std::memory_order_relaxed); }

    juce::String getLastErrorTag() const
    {
        std::lock_guard<std::mutex> lock(errMutex_);
        return lastErrTag_;
    }

    // Mode: "auto" (USB preferred + auto failover to discovered Wi-Fi/Hotspot),
    //       "usb"  (force 127.0.0.1 adb forward),
    //       "lan"  (force auto-discovered Wi-Fi/Hotspot IP or manual override).
    void setTransportMode(const juce::String& rawMode)
    {
        juce::String m = rawMode.trim().toLowerCase();
        if (m == "wifi") m = "lan";
        if (m != "lan" && m != "aoa") m = "aoa";
        bool changed = false;
        juce::String hostNow;
        {
            std::lock_guard<std::mutex> lock(hostMutex_);
            if (transportMode_ != m)
            {
                transportMode_ = m;
                changed = true;
            }
            hostNow = manualHost_;
        }
        saveTransportConfig(m, hostNow);
        if (changed)
        {
            RJ_LOG("CONN_MODE", "mode=" + m);
            forceReconnect_.store(true);
            connected_.store(false);
            reconnectBackoffMs_.store(300);
            notify();
        }
    }

    juce::String getTransportMode() const
    {
        std::lock_guard<std::mutex> lock(hostMutex_);
        return transportMode_;
    }

    void setTargetHost(const juce::String& rawHost)
    {
        juce::String cleaned = rawHost.trim();
        if (cleaned.equalsIgnoreCase("auto") || cleaned.isEmpty())
            cleaned.clear();
        else if (cleaned.equalsIgnoreCase("usb") || cleaned.equalsIgnoreCase("localhost"))
            cleaned = "127.0.0.1";

        juce::String newMode;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(hostMutex_);
            newMode = cleaned.isEmpty() ? juce::String("aoa")
                    : (isUsbHost(cleaned) ? juce::String("usb") : juce::String("lan"));
            if (manualHost_ != cleaned || transportMode_ != newMode)
            {
                manualHost_ = cleaned;
                transportMode_ = newMode;
                changed = true;
            }
        }
        saveTransportConfig(newMode, cleaned);
        if (changed)
        {
            RJ_LOG("CONN_TARGET", "mode=" + newMode + " host=" + (cleaned.isEmpty() ? juce::String("AUTO") : cleaned));
            forceReconnect_.store(true);
            connected_.store(false);
            reconnectBackoffMs_.store(300);
            notify();
        }
    }

    juce::String getTargetHost() const
    {
        std::lock_guard<std::mutex> lock(hostMutex_);
        return manualHost_;
    }

    juce::String getDiscoveredIp() const
    {
        std::lock_guard<std::mutex> lock(hostMutex_);
        return discoveredIp_;
    }

    bool isActiveLan() const
    {
        return activeLinkIsLan_.load(std::memory_order_relaxed);
    }

    bool isLanMode() const
    {
        return activeLinkIsLan_.load(std::memory_order_relaxed);
    }

    bool isActiveAoa() const
    {
        return activeLinkIsAoa_.load(std::memory_order_relaxed);
    }

    bool sendPacket(MsgType type, uint16_t flags, uint32_t instanceId, const void* payload, uint32_t size)
    {
        if (!connected_.load()) return false;
        std::vector<uint8_t> pkt(sizeof(PacketHeader) + size);
        auto* hdr = reinterpret_cast<PacketHeader*>(pkt.data());
        hdr->magic = kMagic;
        hdr->msg_type = static_cast<uint16_t>(type);
        hdr->flags = flags;
        hdr->instance_id = instanceId;
        hdr->payload_len = size;
        if (size > 0 && payload != nullptr)
            std::memcpy(pkt.data() + sizeof(PacketHeader), payload, size);

        {
            std::lock_guard<std::mutex> lock(txMutex_);
            if (txCtrlQueue_.size() < 2048)
                txCtrlQueue_.push_back(std::move(pkt));
            else
                return false;
        }
        notify();
        return true;
    }

    void enqueueAudio(uint32_t instanceId, uint32_t seqId, int numSamples, int numChannels,
                      bool isDouble, bool isHeavy, bool allowCompress,
                      const void* sampleData, size_t sampleBytes,
                      uint16_t extraFlags = 0)
    {
        if (!connected_.load()) return;

        uint16_t flags = (isDouble ? kFlagDoublePrecision : 0) | extraFlags;
        if (numChannels > 2) flags |= kFlagSidechain;
        if (isHeavy) flags |= kFlagHeavyCore;

        const uint8_t* wirePtr = static_cast<const uint8_t*>(sampleData);
        size_t wireBytes = sampleBytes;
        std::vector<uint8_t> compBuf;

        // v6.4: Offline (isDouble) ALWAYS uncompressed 64-bit double.
        // Online 32f uses WavPack pure lossless (default) or Opus RESTRICTED_LOWDELAY (optional), auto raw fallback.
        if (!isDouble && allowCompress && sampleBytes >= 256)
        {
            const auto mode = getAudioCodecMode();
            const float* fPtr = static_cast<const float*>(sampleData);
            if (mode == AudioCodecMode::LosslessWavPack)
            {
                if (audio_codec::encodeWavPackLossless32f(fPtr, numSamples, numChannels, 48000, compBuf)
                    && compBuf.size() < sampleBytes)
                {
                    flags |= kFlagCodecWavPack;
                    wirePtr = compBuf.data();
                    wireBytes = compBuf.size();
                }
            }
            else if (mode == AudioCodecMode::OpusLowDelay && numChannels <= 2)
            {
                std::shared_ptr<audio_codec::OpusBlockCodec> oc;
                {
                    std::lock_guard<std::mutex> lock(opusMutex_);
                    auto& slot = opusCodecs_[instanceId];
                    if (!slot) slot = std::make_shared<audio_codec::OpusBlockCodec>();
                    oc = slot;
                }
                if (oc && oc->encode(fPtr, numSamples, numChannels, 48000, 320000, compBuf)
                    && compBuf.size() < sampleBytes)
                {
                    flags |= kFlagCodecOpus;
                    wirePtr = compBuf.data();
                    wireBytes = compBuf.size();
                }
            }
        }
        const int ratioNow = (sampleBytes > 0) ? static_cast<int>((wireBytes * 100) / sampleBytes) : 100;
        const int prevRatio = compRatioPct_.load(std::memory_order_relaxed);
        compRatioPct_.store((prevRatio * 7 + ratioNow * 3) / 10, std::memory_order_relaxed);

        const uint32_t totalPayload = static_cast<uint32_t>(sizeof(AudioPayloadHeader) + wireBytes);
        std::vector<uint8_t> pkt(sizeof(PacketHeader) + totalPayload);
        auto* ph = reinterpret_cast<PacketHeader*>(pkt.data());
        ph->magic = kMagic;
        ph->msg_type = static_cast<uint16_t>(MsgType::AudioReq);
        ph->flags = flags;
        ph->instance_id = instanceId;
        ph->payload_len = totalPayload;

        auto* ah = reinterpret_cast<AudioPayloadHeader*>(pkt.data() + sizeof(PacketHeader));
        ah->seq_id = seqId;
        ah->num_samples = static_cast<uint32_t>(numSamples);
        ah->num_channels = static_cast<uint16_t>(numChannels);
        ah->proc_ms_x100 = 0;
        std::memcpy(pkt.data() + sizeof(PacketHeader) + sizeof(AudioPayloadHeader), wirePtr, wireBytes);

        {
            std::lock_guard<std::mutex> lock(txMutex_);
            if (txAudioQueue_.size() < 64)
            {
                txAudioQueue_.push_back(std::move(pkt));
                sendTimes_[(static_cast<uint64_t>(instanceId) << 32) | seqId] = juce::Time::getMillisecondCounterHiRes();
            }
            else
            {
                dropCount_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        notify();
    }

    // Pre-roll handshake before offline export block 0.
    // Always asks Android to reset residual DSP/reverb state for instanceId;
    // only triggers CPU clock warmup spin (kFlagHeavyCore) once per 1.5s session across all tracks.
    bool prepareOfflineSync(uint32_t instanceId, int timeoutMs = 1500)
    {
        if (!connected_.load()) return false;
        const int64_t nowMs = juce::Time::currentTimeMillis();
        bool wantWarmup = false;
        {
            int64_t prev = lastOfflineWarmupMs_.load(std::memory_order_relaxed);
            if (nowMs - prev >= 1500)
                wantWarmup = lastOfflineWarmupMs_.compare_exchange_strong(prev, nowMs);
        }
        auto waiter = std::make_shared<OfflineWaiter>();
        {
            std::lock_guard<std::mutex> lock(offlinePrepMutex_);
            offlinePrepWaiters_[instanceId] = waiter;
        }
        const uint16_t flags = kFlagOffline | (wantWarmup ? kFlagHeavyCore : 0);
        sendPacket(MsgType::OfflinePrepare, flags, instanceId, nullptr, 0);
        std::unique_lock<std::mutex> lk(waiter->mutex);
        const bool got = waiter->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] {
            return waiter->result.ready || !connected_.load();
        });
        {
            std::lock_guard<std::mutex> lock(offlinePrepMutex_);
            offlinePrepWaiters_.erase(instanceId);
        }
        return got && waiter->result.ready;
    }

    // Synchronous blocking request used exclusively for offline render (isNonRealtime() == true).
    // Marks packet with kFlagOffline so Android never drops/pop_fronts it.
    bool processOfflineSync(uint32_t instanceId, uint32_t seqId, int numSamples, int numChannels,
                            bool isHeavy, const void* sampleData, size_t sampleBytes,
                            std::vector<uint8_t>& outBytes, int timeoutMs = 2500,
                            uint16_t extraFlags = 0, bool isDouble = true)
    {
        if (!connected_.load()) return false;
        const uint64_t key = (static_cast<uint64_t>(instanceId) << 32) | seqId;
        auto waiter = std::make_shared<OfflineWaiter>();
        {
            std::lock_guard<std::mutex> lock(offlineMutex_);
            offlineWaiters_[key] = waiter;
        }

        enqueueAudio(instanceId, seqId, numSamples, numChannels, isDouble, isHeavy, false,
                     sampleData, sampleBytes, extraFlags | kFlagOffline);

        std::unique_lock<std::mutex> lk(waiter->mutex);
        const bool got = waiter->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] {
            return waiter->result.ready || !connected_.load();
        });

        {
            std::lock_guard<std::mutex> lock(offlineMutex_);
            offlineWaiters_.erase(key);
        }

        if (got && waiter->result.ready)
        {
            outBytes = std::move(waiter->result.data);
            return true;
        }
        return false;
    }

private:
    struct Client { AudioCallback onAudio; EventCallback onGoingOffline; ScriptAckCallback onScriptAck; };
    struct OfflineWaiter {
        std::mutex mutex;
        std::condition_variable cv;
        OfflineResult result;
    };

    MultiplexedTransport() : Thread("RemoteJSFXMuxTx") { loadTransportConfig(); }
    ~MultiplexedTransport() override
    {
        signalThreadShouldExit();
        stopReader_.store(true);
        stopDiscovery_.store(true);
        notify();
        stopThread(1200);
        if (readerThread_.joinable()) readerThread_.join();
        if (discoveryThread_.joinable()) discoveryThread_.join();
    }

    void addBytesCount(size_t n)
    {
        windowBytes_.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
        const int64_t nowMs = juce::Time::currentTimeMillis();
        int64_t ws = bwWindowStartMs_.load(std::memory_order_relaxed);
        if (ws == 0)
        {
            bwWindowStartMs_.store(nowMs, std::memory_order_relaxed);
        }
        else if (nowMs - ws >= 500)
        {
            if (bwWindowStartMs_.compare_exchange_strong(ws, nowMs))
            {
                const uint64_t bytes = windowBytes_.exchange(0, std::memory_order_relaxed);
                const float secs = static_cast<float>(nowMs - ws) * 0.001f;
                const float mbs = (secs > 0.01f) ? (static_cast<float>(bytes) / (1024.0f * 1024.0f) / secs) : 0.0f;
                bandwidthMBs_.store(bandwidthMBs_.load() * 0.4f + mbs * 0.6f, std::memory_order_relaxed);
            }
        }
    }

    void setLastError(const char* tag)
    {
        const int64_t nowMs = juce::Time::currentTimeMillis();
        bool shouldLog = false;
        {
            std::lock_guard<std::mutex> lock(errMutex_);
            lastErrTag_ = tag;
            // v8.1: Throttle repeated aoa_none/aoa_wait/no_beacon logs (once on change, else every 15s)
            if (tag && tag[0])
            {
                const juce::String t(tag);
                const bool isIdleWait = (t == "aoa_none" || t == "aoa_wait" || t == "no_beacon");
                if (t != lastLoggedErrTag_ || !isIdleWait || (nowMs - lastLoggedErrMs_) >= 15000)
                {
                    lastLoggedErrTag_ = t;
                    lastLoggedErrMs_ = nowMs;
                    shouldLog = true;
                }
            }
        }
        if (shouldLog)
            RJ_LOG("CONN_ERR", juce::String(tag));
    }

    static void tuneSocket(juce::StreamingSocket& sock)
    {
#if !JUCE_WINDOWS
        auto fd = sock.getRawSocketHandle();
        if (fd < 0) return;
        int bufSz = 1024 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufSz, sizeof(bufSz));
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufSz, sizeof(bufSz));
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        int kaIdle = 2;
        int kaIntvl = 1;
        int kaCnt = 3;
#ifdef TCP_KEEPALIVE
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &kaIdle, sizeof(kaIdle));
#elif defined(TCP_KEEPIDLE)
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &kaIdle, sizeof(kaIdle));
#endif
#ifdef TCP_KEEPINTVL
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &kaIntvl, sizeof(kaIntvl));
#endif
#ifdef TCP_KEEPCNT
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &kaCnt, sizeof(kaCnt));
#endif
#else
        juce::ignoreUnused(sock);
#endif
    }

    static bool isUsbHost(const juce::String& h)
    {
        return h.isEmpty() || h == "127.0.0.1" || h.equalsIgnoreCase("localhost");
    }

    static juce::File getTransportConfigFile()
    {
        auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                       .getChildFile("RemoteJSFX");
        dir.createDirectory();
        return dir.getChildFile("transport.cfg");
    }

    void loadTransportConfig()
    {
        auto f = getTransportConfigFile();
        if (!f.existsAsFile()) return;
        std::lock_guard<std::mutex> lock(hostMutex_);
        for (const auto& l : juce::StringArray::fromLines(f.loadFileAsString()))
        {
            if (l.startsWith("mode="))
            {
                juce::String m = l.substring(5).trim().toLowerCase();
                if (m == "wifi" || m == "lan")
                    transportMode_ = "lan";
                else
                    transportMode_ = "aoa";
            }
            else if (l.startsWith("host="))
            {
                juce::String h = l.substring(5).trim();
                if (h == "127.0.0.1") h.clear();
                manualHost_ = h;
            }
        }
    }

    static void saveTransportConfig(const juce::String& mode, const juce::String& host)
    {
        auto f = getTransportConfigFile();
        f.replaceWithText("mode=" + mode + "\nhost=" + host + "\n");
    }

    void startDiscoveryIfNeeded()
    {
        bool expected = false;
        if (discoveryStarted_.compare_exchange_strong(expected, true))
        {
            stopDiscovery_.store(false);
            discoveryThread_ = std::thread([this]() { discoveryLoop(); });
        }
    }

    void discoveryLoop()
    {
        // Use SO_REUSEADDR + SO_REUSEPORT + FD_CLOEXEC so child processes like `adb` never inherit UDP 19877
        // and cause persistent bind_19877_failed after REAPER quits.
        juce::DatagramSocket udp(true);
        bool bound = false;
        while (!stopDiscovery_.load() && !threadShouldExit())
        {
#if !JUCE_WINDOWS
            const int rawFd = udp.getRawSocketHandle();
            if (rawFd >= 0)
            {
                const int fdFlags = ::fcntl(rawFd, F_GETFD, 0);
                if (fdFlags >= 0) ::fcntl(rawFd, F_SETFD, fdFlags | FD_CLOEXEC);
                const int one = 1;
                ::setsockopt(rawFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
                ::setsockopt(rawFd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
            }
#endif
            if (udp.bindToPort(19877))
            {
                bound = true;
#if !JUCE_WINDOWS
                const int rawFdAfter = udp.getRawSocketHandle();
                if (rawFdAfter >= 0)
                {
                    const int fdFlags = ::fcntl(rawFdAfter, F_GETFD, 0);
                    if (fdFlags >= 0) ::fcntl(rawFdAfter, F_SETFD, fdFlags | FD_CLOEXEC);
                }
#endif
                break;
            }
#if !JUCE_WINDOWS
            RJ_LOG("DISC_ERR", "bind_19877_failed errno=" + juce::String(errno));
#else
            RJ_LOG("DISC_ERR", "bind_19877_failed");
#endif
            for (int w = 0; w < 20 && !stopDiscovery_.load() && !threadShouldExit(); ++w)
                juce::Thread::sleep(100);
        }
        if (!bound) return;
        RJ_LOG("DISC_OK", "listening_udp_19877");
        char buf[256];
        while (!stopDiscovery_.load() && !threadShouldExit())
        {
            if (udp.waitUntilReady(true, 300) <= 0)
                continue;
            juce::String senderIp;
            int senderPort = 0;
            int n = udp.read(buf, static_cast<int>(sizeof(buf) - 1), false, senderIp, senderPort);
            if (n <= 0 || senderIp.isEmpty() || senderIp == "127.0.0.1")
                continue;
            buf[n] = '\0';
            juce::String msg = juce::String::fromUTF8(buf).trim();
            if (!msg.startsWith("RJFX1:"))
                continue;

            bool isNew = false;
            {
                std::lock_guard<std::mutex> lock(hostMutex_);
                if (discoveredIp_ != senderIp)
                {
                    discoveredIp_ = senderIp;
                    isNew = true;
                }
                lastBeaconMs_.store(juce::Time::currentTimeMillis(), std::memory_order_relaxed);
            }
            if (isNew)
                RJ_LOG("DISC_FOUND", "ip=" + senderIp + " msg=" + msg);
        }
    }

    bool tryConnectTarget(const juce::String& ip, bool isLan, int timeoutMs)
    {
        auto cand = std::make_shared<juce::StreamingSocket>();
        if (!cand->connect(ip, kDefaultPort, timeoutMs))
            return false;

        tuneSocket(*cand);
        sock_ = cand;
        activeLinkIsLan_.store(isLan, std::memory_order_relaxed);
        sessionVerified_.store(false);
        gracefulOffline_.store(false);
        const int64_t connNow = juce::Time::currentTimeMillis();
        sessionStartMs_.store(connNow);
        lastRxAnyMs_.store(connNow);
        stopReader_.store(false);
        connectionEpoch_.fetch_add(1, std::memory_order_release);
        connected_.store(true);
        activeLinkIsAoa_.store(false, std::memory_order_relaxed);
        RJ_LOG("CONN_TRY", (isLan ? "mode=LAN ip=" : "mode=USB ip=") + ip);
        readerThread_ = std::thread([this, cand]() { readerLoop(cand); });
        return true;
    }

    int tryConnectAoa()
    {
#if !JUCE_MAC
        setLastError("aoa_mac_only");
        return -1;
#else
        auto cand = std::make_shared<MacUsbAoa>();
        int st = cand->openOrSwitch();
        if (st == 1)
        {
            aoa_ = cand;
            activeLinkIsLan_.store(false, std::memory_order_relaxed);
            activeLinkIsAoa_.store(true, std::memory_order_relaxed);
            sessionVerified_.store(false);
            gracefulOffline_.store(false);
            const int64_t connNow = juce::Time::currentTimeMillis();
            sessionStartMs_.store(connNow);
            lastRxAnyMs_.store(connNow);
            stopReader_.store(false);
            connectionEpoch_.fetch_add(1, std::memory_order_release);
            connected_.store(true);
            RJ_LOG("AOA_OK", "opened_bulk_pipes");
            RJ_LOG("CONN_TRY", "mode=AOA");
            readerThread_ = std::thread([this, cand]() { readerLoopAoa(cand); });
            return 1;
        }
        if (st == 0)
            RJ_LOG("AOA_SWITCH", "start_accessory_sent_waiting_reenum");
        return st;
#endif
    }

    void processParsedPacket(const PacketHeader& hdr, const std::vector<uint8_t>& rxBuf, std::vector<uint8_t>& decompBuf, bool& stopNow)
    {
        stopNow = false;
        lastRxAnyMs_.store(juce::Time::currentTimeMillis(), std::memory_order_relaxed);
        const auto type = static_cast<MsgType>(hdr.msg_type);
        if (type == MsgType::GoingOffline)
        {
            gracefulOffline_.store(true);
            setLastError("offline");
            connected_.store(false);
            std::lock_guard<std::mutex> lock(clientsMutex_);
            for (auto& kv : clients_)
                if (kv.second.onGoingOffline) kv.second.onGoingOffline();
            stopNow = true;
            return;
        }

        if (type == MsgType::ScriptInfo || type == MsgType::HeartbeatRes || type == MsgType::AudioRes || type == MsgType::SandboxParams)
        {
            if (!sessionVerified_.exchange(true))
            {
                reconnectBackoffMs_.store(300);
                const auto ep = connectionEpoch_.load(std::memory_order_acquire);
                const bool isAoa = activeLinkIsAoa_.load(std::memory_order_relaxed);
                GlobalScheduler::instance().setLinkKind(kDefaultPort, isAoa);
                RJ_LOG("CONN_OK", juce::String(isAoa ? "AOA verified epoch=" : "verified epoch=") + juce::String(ep));
                GlobalScheduler::instance().reportConnectionVerified(kDefaultPort, juce::Time::currentTimeMillis());
            }
        }
        if (type == MsgType::ScriptInfo)
        {
            ScriptAckCallback ack;
            {
                std::lock_guard<std::mutex> lock(clientsMutex_);
                auto it = clients_.find(hdr.instance_id);
                if (it != clients_.end()) ack = it->second.onScriptAck;
            }
            if (ack) ack((hdr.flags & 1u) != 0);
        }
        else if (type == MsgType::AiHandshake && hdr.payload_len >= sizeof(AiHandshakePayload))
        {
            AiHandshakePayload hs{};
            std::memcpy(&hs, rxBuf.data(), sizeof(hs));
            if (hs.role == 0)
                GlobalScheduler::instance().reportPhoneAiHandshake(kDefaultPort, hs);
        }
        else if (type == MsgType::HeartbeatRes && hdr.payload_len >= sizeof(HeartbeatResPayload))
        {
            HeartbeatResPayload hb{};
            std::memcpy(&hb, rxBuf.data(), sizeof(hb));
            phoneLoadPct_.store(hb.cpu_load_pct);

            GlobalScheduler::PhoneTelemetry pt;
            pt.port = kDefaultPort;
            pt.deviceId = juce::String(hb.device_id, strnlen(hb.device_id, sizeof(hb.device_id)));
            pt.cpuLoadPct = hb.cpu_load_pct;
            pt.jitterMs = hb.jitter_ms;
            pt.thermalHeadroom = hb.thermal_headroom;
            pt.bigCores = hb.big_cores > 0 ? hb.big_cores : 2;
            pt.littleCores = hb.little_cores;
            pt.memPressure = hb.mem_pressure;
            pt.crashFlag = hb.crash_flag;
            pt.activeInstances = hb.active_instances;
            pt.nowMs = juce::Time::currentTimeMillis();
            GlobalScheduler::instance().reportPhoneTelemetry(pt);
        }
        else if (type == MsgType::AudioRes)
        {
            handleAudioRes(hdr, rxBuf.data(), hdr.payload_len, decompBuf);
        }
        else if (type == MsgType::SandboxParams && hdr.payload_len >= sizeof(SandboxParamsPayload))
        {
            std::lock_guard<std::mutex> lk(remoteSandboxMutex_);
            std::memcpy(&remoteSandboxParams_, rxBuf.data(), sizeof(SandboxParamsPayload));
            remoteSandboxSeq_.fetch_add(1, std::memory_order_release);
        }
        else if (type == MsgType::MonitorCtrl && hdr.payload_len >= 1)
        {
            remoteMonitorEnabled_.store(rxBuf[0] != 0, std::memory_order_relaxed);
            remoteMonitorSeq_.fetch_add(1, std::memory_order_release);
        }
        else if (type == MsgType::OfflineReady)
        {
            std::shared_ptr<OfflineWaiter> waiter;
            {
                std::lock_guard<std::mutex> lock(offlinePrepMutex_);
                auto it = offlinePrepWaiters_.find(hdr.instance_id);
                if (it != offlinePrepWaiters_.end()) waiter = it->second;
            }
            if (waiter)
            {
                std::lock_guard<std::mutex> lk(waiter->mutex);
                waiter->result.ready = true;
                waiter->cv.notify_one();
            }
        }
    }

    void readerLoopAoa(std::shared_ptr<MacUsbAoa> aoa)
    {
        std::vector<uint8_t> streamBuf;
        streamBuf.reserve(262144);
        std::vector<uint8_t> chunk(65536);
        std::vector<uint8_t> rxBuf(131072);
        std::vector<uint8_t> decompBuf(65536);

        while (!stopReader_.load() && !threadShouldExit() && connected_.load())
        {
            int n = aoa->readSome(chunk.data(), static_cast<int>(chunk.size()), 150);
            if (n < 0)
            {
                const int kr = aoa->lastKr();
                if (!stopReader_.load() && connected_.load())
                {
                    RJ_LOG("AOA_ERR", "stage=rx kr=" + juce::String(kr));
                    setLastError("aoa_rx");
                }
                connected_.store(false);
                break;
            }
            if (n == 0) continue;

            addBytesCount(static_cast<size_t>(n));
            streamBuf.insert(streamBuf.end(), chunk.begin(), chunk.begin() + n);

            size_t off = 0;
            while (streamBuf.size() - off >= sizeof(PacketHeader))
            {
                PacketHeader hdr{};
                std::memcpy(&hdr, streamBuf.data() + off, sizeof(hdr));
                if (hdr.magic != kMagic)
                {
                    // Scan forward to resync on kMagic in case stale tail bytes remain on the USB bulk pipe
                    size_t found = off + 1;
                    bool resynced = false;
                    while (streamBuf.size() - found >= sizeof(hdr.magic))
                    {
                        decltype(hdr.magic) m = 0;
                        std::memcpy(&m, streamBuf.data() + found, sizeof(m));
                        if (m == kMagic)
                        {
                            resynced = true;
                            break;
                        }
                        ++found;
                    }
                    if (resynced)
                    {
                        RJ_LOG("AOA_RESYNC", "skip=" + juce::String(static_cast<int>(found - off)));
                        off = found;
                        continue;
                    }
                    if (streamBuf.size() - off >= sizeof(hdr.magic))
                        off = streamBuf.size() - (sizeof(hdr.magic) - 1);
                    break;
                }
                if (hdr.payload_len > 8 * 1024 * 1024)
                {
                    setLastError("aoa_len");
                    connected_.store(false);
                    break;
                }
                const size_t totalLen = sizeof(PacketHeader) + hdr.payload_len;
                if (streamBuf.size() - off < totalLen) break;

                if (rxBuf.size() < hdr.payload_len) rxBuf.resize(hdr.payload_len);
                if (hdr.payload_len > 0)
                    std::memcpy(rxBuf.data(), streamBuf.data() + off + sizeof(PacketHeader), hdr.payload_len);
                off += totalLen;

                bool stopNow = false;
                processParsedPacket(hdr, rxBuf, decompBuf, stopNow);
                if (stopNow)
                {
                    connected_.store(false);
                    break;
                }
            }
            if (off > 0)
                streamBuf.erase(streamBuf.begin(), streamBuf.begin() + static_cast<ptrdiff_t>(off));
        }

        {
            std::lock_guard<std::mutex> lock(offlineMutex_);
            for (auto& kv : offlineWaiters_)
                kv.second->cv.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(offlinePrepMutex_);
            for (auto& kv : offlinePrepWaiters_)
                kv.second->cv.notify_all();
        }
    }

    void ensureAdbForward()
    {
        const int64_t nowMs = juce::Time::currentTimeMillis();
        if (nowMs - lastAdbMs_ < 2500) return;
        lastAdbMs_ = nowMs;

        juce::String adbCmd;
#if JUCE_MAC
        const juce::File candidates[] = {
            juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile("Downloads/pt34/platform-tools/adb"),
            juce::File("/opt/homebrew/bin/adb"),
            juce::File("/usr/local/bin/adb")
        };
        for (const auto& f : candidates)
            if (f.existsAsFile()) { adbCmd = f.getFullPathName(); break; }
        if (adbCmd.isEmpty()) adbCmd = "adb";
#else
        adbCmd = "adb";
#endif
        juce::ChildProcess proc;
        if (proc.start({ adbCmd, "forward", "tcp:" + juce::String(kDefaultPort),
                         "tcp:" + juce::String(kDefaultPort) }))
            proc.waitForProcessToFinish(1500);
    }

    bool writeAll(juce::StreamingSocket& sock, const void* src, int bytes)
    {
        int total = 0;
        const auto* ptr = static_cast<const uint8_t*>(src);
#if !JUCE_WINDOWS
        int fd = sock.getRawSocketHandle();
        if (fd < 0) { setLastError("tx_fd"); return false; }
        int retries = 0;
        while (total < bytes && !threadShouldExit())
        {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int pr = ::poll(&pfd, 1, 250);
            if (pr < 0)
            {
                if (errno == EINTR) continue;
                setLastError("tx_poll");
                return false;
            }
            if (pr == 0)
            {
                const int maxRetries = activeLinkIsLan_.load(std::memory_order_relaxed) ? 16 : 8;
                if (++retries > maxRetries) { setLastError("tx_to"); return false; }
                continue;
            }
            retries = 0;
#ifdef MSG_NOSIGNAL
            ssize_t n = ::send(fd, ptr + total, static_cast<size_t>(bytes - total), MSG_NOSIGNAL);
#else
            ssize_t n = ::send(fd, ptr + total, static_cast<size_t>(bytes - total), 0);
#endif
            if (n < 0)
            {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                setLastError("tx_err");
                return false;
            }
            if (n == 0) { setLastError("tx_eof"); return false; }
            total += static_cast<int>(n);
        }
        addBytesCount(static_cast<size_t>(total));
        return total == bytes;
#else
        int retries = 0;
        while (total < bytes && !threadShouldExit())
        {
            int ready = sock.waitUntilReady(false, 250);
            if (ready < 0) { setLastError("tx_w"); return false; }
            if (ready == 0)
            {
                const int maxRetries = activeLinkIsLan_.load(std::memory_order_relaxed) ? 16 : 8;
                if (++retries > maxRetries) { setLastError("tx_to"); return false; }
                continue;
            }
            retries = 0;
            int n = sock.write(ptr + total, bytes - total);
            if (n <= 0) { setLastError("tx_err"); return false; }
            total += n;
        }
        addBytesCount(static_cast<size_t>(total));
        return total == bytes;
#endif
    }

    bool readExact(juce::StreamingSocket& sock, void* dst, int bytes, const char* stage)
    {
        int total = 0;
        auto* ptr = static_cast<uint8_t*>(dst);
#if !JUCE_WINDOWS
        int fd = sock.getRawSocketHandle();
        if (fd < 0) { setLastError("rx_fd"); return false; }
        while (total < bytes && !stopReader_.load() && !threadShouldExit())
        {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int pr = ::poll(&pfd, 1, 100);
            if (pr < 0)
            {
                if (errno == EINTR) continue;
                setLastError("rx_poll");
                return false;
            }
            if (pr == 0) continue;
            ssize_t n = ::recv(fd, ptr + total, static_cast<size_t>(bytes - total), 0);
            if (n < 0)
            {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                setLastError(stage);
                return false;
            }
            if (n == 0) { setLastError("rx_eof"); return false; }
            total += static_cast<int>(n);
        }
        addBytesCount(static_cast<size_t>(total));
        return total == bytes;
#else
        while (total < bytes && !stopReader_.load() && !threadShouldExit())
        {
            int ready = sock.waitUntilReady(true, 100);
            if (ready < 0) { setLastError("rx_w"); return false; }
            if (ready == 0) continue;
            int n = sock.read(ptr + total, bytes - total, false);
            if (n <= 0) { setLastError(stage); return false; }
            total += n;
        }
        addBytesCount(static_cast<size_t>(total));
        return total == bytes;
#endif
    }

    void handleAudioRes(const PacketHeader& hdr, const uint8_t* payload, size_t payloadLen, std::vector<uint8_t>& decompBuf)
    {
        if (payloadLen < sizeof(AudioPayloadHeader)) return;
        const auto* ah = reinterpret_cast<const AudioPayloadHeader*>(payload);
        const bool isDbl = (hdr.flags & kFlagDoublePrecision) != 0;
        const bool isComp = (hdr.flags & kFlagCompressed) != 0;
        const bool isWv   = (hdr.flags & kFlagCodecWavPack) != 0;
        const bool isOpus = (hdr.flags & kFlagCodecOpus) != 0;
        const float procMs = static_cast<float>(ah->proc_ms_x100) * 0.01f;

        const uint8_t* samplePtr = payload + sizeof(AudioPayloadHeader);
        size_t sampleBytes = payloadLen - sizeof(AudioPayloadHeader);
        if (isWv && !isDbl)
        {
            if (!audio_codec::decodeWavPackLossless32f(samplePtr, sampleBytes,
                                                       static_cast<int>(ah->num_samples),
                                                       static_cast<int>(ah->num_channels),
                                                       decompBuf))
                return;
            samplePtr = decompBuf.data();
            sampleBytes = decompBuf.size();
        }
        else if (isOpus && !isDbl)
        {
            std::shared_ptr<audio_codec::OpusBlockCodec> oc;
            {
                std::lock_guard<std::mutex> lock(opusMutex_);
                auto& slot = opusCodecs_[hdr.instance_id];
                if (!slot) slot = std::make_shared<audio_codec::OpusBlockCodec>();
                oc = slot;
            }
            if (!oc || !oc->decode(samplePtr, sampleBytes,
                                   static_cast<int>(ah->num_samples),
                                   static_cast<int>(ah->num_channels),
                                   decompBuf))
                return;
            samplePtr = decompBuf.data();
            sampleBytes = decompBuf.size();
        }
        else if (isComp)
        {
            const size_t elemSize = isDbl ? sizeof(double) : sizeof(float);
            if (!codec::decompressBitExact(samplePtr, sampleBytes, elemSize, decompBuf))
                return;
            samplePtr = decompBuf.data();
            sampleBytes = decompBuf.size();
        }

        const uint64_t key = (static_cast<uint64_t>(hdr.instance_id) << 32) | ah->seq_id;
        float rtt = 0.0f;
        {
            std::lock_guard<std::mutex> lock(txMutex_);
            auto it = sendTimes_.find(key);
            if (it != sendTimes_.end())
            {
                rtt = static_cast<float>(juce::Time::getMillisecondCounterHiRes() - it->second);
                sendTimes_.erase(it);
            }
            if (sendTimes_.size() > 4096) sendTimes_.clear();
        }

        // Check offline synchronous waiter first
        std::shared_ptr<OfflineWaiter> waiter;
        {
            std::lock_guard<std::mutex> lock(offlineMutex_);
            auto it = offlineWaiters_.find(key);
            if (it != offlineWaiters_.end()) waiter = it->second;
        }
        if (waiter)
        {
            std::lock_guard<std::mutex> lk(waiter->mutex);
            waiter->result.ready = true;
            waiter->result.seqId = ah->seq_id;
            waiter->result.numSamples = static_cast<int>(ah->num_samples);
            waiter->result.numChannels = static_cast<int>(ah->num_channels);
            waiter->result.isDouble = isDbl;
            waiter->result.data.assign(samplePtr, samplePtr + sampleBytes);
            waiter->cv.notify_one();
            return;
        }

        AudioCallback cb;
        {
            std::lock_guard<std::mutex> lock(clientsMutex_);
            auto it = clients_.find(hdr.instance_id);
            if (it != clients_.end()) cb = it->second.onAudio;
        }
        if (cb)
            cb(ah->seq_id, static_cast<int>(ah->num_samples), static_cast<int>(ah->num_channels),
               isDbl, samplePtr, sampleBytes, rtt, procMs);
    }

    void readerLoop(std::shared_ptr<juce::StreamingSocket> sock)
    {
        std::vector<uint8_t> rxBuf(131072);
        std::vector<uint8_t> decompBuf(65536);
        while (!stopReader_.load() && !threadShouldExit() && connected_.load())
        {
            PacketHeader hdr{};
            if (!readExact(*sock, &hdr, sizeof(hdr), "rx_hdr"))
            {
                connected_.store(false);
                break;
            }
            if (hdr.magic != kMagic)
            {
                setLastError("rx_magic");
                connected_.store(false);
                break;
            }
            if (hdr.payload_len > 8 * 1024 * 1024)
            {
                setLastError("rx_len");
                connected_.store(false);
                break;
            }
            if (rxBuf.size() < hdr.payload_len) rxBuf.resize(hdr.payload_len);
            if (hdr.payload_len > 0 && !readExact(*sock, rxBuf.data(), static_cast<int>(hdr.payload_len), "rx_pay"))
            {
                connected_.store(false);
                break;
            }

            lastRxAnyMs_.store(juce::Time::currentTimeMillis(), std::memory_order_relaxed);
            const auto type = static_cast<MsgType>(hdr.msg_type);
            if (type == MsgType::GoingOffline)
            {
                gracefulOffline_.store(true);
                setLastError("offline");
                connected_.store(false);
                std::lock_guard<std::mutex> lock(clientsMutex_);
                for (auto& kv : clients_)
                    if (kv.second.onGoingOffline) kv.second.onGoingOffline();
                break;
            }

            if (type == MsgType::ScriptInfo || type == MsgType::HeartbeatRes || type == MsgType::AudioRes || type == MsgType::SandboxParams)
            {
                if (!sessionVerified_.exchange(true))
                {
                    aoaTxFailStreak_.store(0, std::memory_order_relaxed);
                    reconnectBackoffMs_.store(300);
                    const auto ep = connectionEpoch_.load(std::memory_order_acquire);
                    GlobalScheduler::instance().setLinkKind(kDefaultPort, false);
                    RJ_LOG("CONN_OK", "verified epoch=" + juce::String(ep));
                    GlobalScheduler::instance().reportConnectionVerified(kDefaultPort, juce::Time::currentTimeMillis());
                }
            }
            if (type == MsgType::ScriptInfo)
            {
                ScriptAckCallback ack;
                {
                    std::lock_guard<std::mutex> lock(clientsMutex_);
                    auto it = clients_.find(hdr.instance_id);
                    if (it != clients_.end()) ack = it->second.onScriptAck;
                }
                if (ack) ack((hdr.flags & 1u) != 0);
            }
            else if (type == MsgType::AiHandshake && hdr.payload_len >= sizeof(AiHandshakePayload))
            {
                AiHandshakePayload hs{};
                std::memcpy(&hs, rxBuf.data(), sizeof(hs));
                if (hs.role == 0)
                    GlobalScheduler::instance().reportPhoneAiHandshake(kDefaultPort, hs);
            }
            else if (type == MsgType::HeartbeatRes && hdr.payload_len >= sizeof(HeartbeatResPayload))
            {
                HeartbeatResPayload hb{};
                std::memcpy(&hb, rxBuf.data(), sizeof(hb));
                phoneLoadPct_.store(hb.cpu_load_pct);

                GlobalScheduler::PhoneTelemetry pt;
                pt.port = kDefaultPort;
                pt.deviceId = juce::String(hb.device_id, strnlen(hb.device_id, sizeof(hb.device_id)));
                pt.cpuLoadPct = hb.cpu_load_pct;
                pt.jitterMs = hb.jitter_ms;
                pt.thermalHeadroom = hb.thermal_headroom;
                pt.bigCores = hb.big_cores > 0 ? hb.big_cores : 2;
                pt.littleCores = hb.little_cores;
                pt.memPressure = hb.mem_pressure;
                pt.crashFlag = hb.crash_flag;
                pt.activeInstances = hb.active_instances;
                pt.nowMs = juce::Time::currentTimeMillis();
                GlobalScheduler::instance().reportPhoneTelemetry(pt);
            }
            else if (type == MsgType::AudioRes)
            {
                handleAudioRes(hdr, rxBuf.data(), hdr.payload_len, decompBuf);
            }
            else if (type == MsgType::SandboxParams && hdr.payload_len >= sizeof(SandboxParamsPayload))
            {
                std::lock_guard<std::mutex> lk(remoteSandboxMutex_);
                std::memcpy(&remoteSandboxParams_, rxBuf.data(), sizeof(SandboxParamsPayload));
                remoteSandboxSeq_.fetch_add(1, std::memory_order_release);
            }
            else if (type == MsgType::MonitorCtrl && hdr.payload_len >= 1)
            {
                remoteMonitorEnabled_.store(rxBuf[0] != 0, std::memory_order_relaxed);
                remoteMonitorSeq_.fetch_add(1, std::memory_order_release);
            }
            else if (type == MsgType::OfflineReady)
            {
                std::shared_ptr<OfflineWaiter> waiter;
                {
                    std::lock_guard<std::mutex> lock(offlinePrepMutex_);
                    auto it = offlinePrepWaiters_.find(hdr.instance_id);
                    if (it != offlinePrepWaiters_.end()) waiter = it->second;
                }
                if (waiter)
                {
                    std::lock_guard<std::mutex> lk(waiter->mutex);
                    waiter->result.ready = true;
                    waiter->cv.notify_one();
                }
            }
        }

        // Wake any pending offline waiters immediately on disconnect
        {
            std::lock_guard<std::mutex> lock(offlineMutex_);
            for (auto& kv : offlineWaiters_)
                kv.second->cv.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(offlinePrepMutex_);
            for (auto& kv : offlinePrepWaiters_)
                kv.second->cv.notify_all();
        }
    }

    void run() override
    {
        startDiscoveryIfNeeded();
        std::vector<std::vector<uint8_t>> ctrlBatch;
        std::vector<std::vector<uint8_t>> audioBatch;
        int64_t lastHbMs = 0;

        while (!threadShouldExit())
        {
            if (!connected_.load() || (!sock_ && !aoa_) || (sock_ && !sock_->isConnected()) || (aoa_ && !aoa_->isOpen()))
            {
                const int64_t discNowMs = juce::Time::currentTimeMillis();
                const bool hadSocket = (sock_ != nullptr || aoa_ != nullptr);
                const bool wasVerified = sessionVerified_.exchange(false);
                const bool wasGraceful = gracefulOffline_.exchange(false);
                const int64_t sessDurMs = (sessionStartMs_.load() > 0) ? (discNowMs - sessionStartMs_.load()) : 0;

                const bool wasForcedSwitch = forceReconnect_.exchange(false);
                // Only penalize AI safe ceilings on real mid-session drops, never on fake adb-forward EOFs,
                // user-initiated host switches, or graceful Android foreground-service restarts.
                if (hadSocket && wasVerified && !wasGraceful && !wasForcedSwitch && sessDurMs >= 500)
                    GlobalScheduler::instance().reportConnectionDrop(kDefaultPort, discNowMs, getLastErrorTag());

                connected_.store(false);
                stopReader_.store(true);
                if (aoa_) { aoa_->close(); }
                if (readerThread_.joinable()) readerThread_.join();
                if (sock_) { sock_->close(); sock_.reset(); }
                if (aoa_) { aoa_.reset(); }
                activeLinkIsAoa_.store(false, std::memory_order_relaxed);

                {
                    std::lock_guard<std::mutex> lock(txMutex_);
                    txCtrlQueue_.clear();
                    txAudioQueue_.clear();
                    sendTimes_.clear();
                }

                // Always back off after an unverified EOF / disconnect to prevent adbd reconnect storms
                if (hadSocket)
                {
                    const int delay = reconnectBackoffMs_.load();
                    const int nextDelay = std::min(delay * 2, 2000);
                    reconnectBackoffMs_.store(nextDelay);
                    wait(delay);
                    if (threadShouldExit()) break;
                }

                juce::String mode;
                juce::String manualIp;
                juce::String discIp;
                {
                    std::lock_guard<std::mutex> lock(hostMutex_);
                    mode = transportMode_;
                    manualIp = manualHost_;
                    discIp = discoveredIp_;
                }
                // v5.8: Sticky fallback to last-known discovered IP so transient UDP broadcast drops
                // on router Wi-Fi / HyperOS never lock PC into [no_beacon] indefinitely.
                const juce::String lanTarget = (manualIp.isNotEmpty() && !isUsbHost(manualIp)) ? manualIp
                                             : discIp;

                bool ok = false;
                bool aoaSwitching = false;
                if (mode == "aoa")
                {
                    int aoaRes = tryConnectAoa();
                    if (aoaRes == 1) ok = true;
                    else if (aoaRes == 0) aoaSwitching = true;
                }
                else if (mode == "usb")
                {
                    ensureAdbForward();
                    ok = tryConnectTarget("127.0.0.1", false, 200);
                }
                else if (mode == "lan")
                {
                    if (lanTarget.isNotEmpty())
                        ok = tryConnectTarget(lanTarget, true, 800);
                }
                else // "auto": v6.1 priority AOA > USB (adb) > discovered Wi-Fi/LAN
                {
                    int aoaRes = tryConnectAoa();
                    if (aoaRes == 1) ok = true;
                    else if (aoaRes == 0) aoaSwitching = true;
                    else
                    {
                        ensureAdbForward();
                        ok = tryConnectTarget("127.0.0.1", false, 200);
                        if (!ok && lanTarget.isNotEmpty())
                            ok = tryConnectTarget(lanTarget, true, 800);
                    }
                }

                if (ok)
                {
                    lastHbMs = 0;
                }
                else
                {
                    if (aoaSwitching)
                    {
                        setLastError("aoa_wait");
                        wait(800);
                        continue;
                    }
                    setLastError(mode == "lan" && lanTarget.isEmpty() ? "no_beacon"
                               : (mode == "aoa" ? "aoa_none" : "conn"));
                    const int delay = reconnectBackoffMs_.load();
                    reconnectBackoffMs_.store(std::min(delay * 2, 2000));
                    wait(delay);
                    continue;
                }
            }

            {
                std::lock_guard<std::mutex> lock(txMutex_);
                ctrlBatch.swap(txCtrlQueue_);
                audioBatch.swap(txAudioQueue_);
            }

            auto sendRaw = [&](const std::vector<uint8_t>& pkt) -> bool {
                if (aoa_)
                {
                    const uint32_t txTimeoutMs = sessionVerified_.load(std::memory_order_relaxed) ? 2500u : 1000u;
                    if (!aoa_->writeAll(pkt.data(), static_cast<int>(pkt.size()), txTimeoutMs))
                    {
                        const int streak = aoaTxFailStreak_.fetch_add(1, std::memory_order_relaxed) + 1;
                        RJ_LOG("AOA_ERR", "stage=tx kr=" + juce::String(aoa_->lastKr()) + " streak=" + juce::String(streak));
                        if (streak >= 3)
                        {
                            const int backoffMs = std::min(1200 + (streak - 3) * 700, 4000);
                            RJ_LOG("AOA_SWITCH", "backoff_after_tx_timeouts ms=" + juce::String(backoffMs) + " streak=" + juce::String(streak));
                            reconnectBackoffMs_.store(backoffMs);
                            // v8.0 (#5): Mark disconnected before closing AOA pipe to silence secondary rx error log
                            stopReader_.store(true);
                            connected_.store(false);
                            aoa_->close();
                        }
                        setLastError("aoa_tx");
                        return false;
                    }
                    if (sessionVerified_.load(std::memory_order_relaxed))
                        aoaTxFailStreak_.store(0, std::memory_order_relaxed);
                    addBytesCount(pkt.size());
                    return true;
                }
                if (sock_)
                    return writeAll(*sock_, pkt.data(), static_cast<int>(pkt.size()));
                return false;
            };

            if (!ctrlBatch.empty() && (sock_ || aoa_))
            {
                for (const auto& pkt : ctrlBatch)
                {
                    if (!sendRaw(pkt))
                    {
                        connected_.store(false);
                        break;
                    }
                }
                ctrlBatch.clear();
            }

            // v5.5: Send individual AudioReq packets (~16 KB each, matching v4.7) instead of big AudioBatch bursts.
            if (connected_.load() && !audioBatch.empty() && (sock_ || aoa_))
            {
                for (const auto& pkt : audioBatch)
                {
                    if (!connected_.load()) break;
                    if (!sendRaw(pkt))
                    {
                        connected_.store(false);
                        break;
                    }
                }
                audioBatch.clear();
            }

            const int64_t nowMs = juce::Time::currentTimeMillis();
            const int64_t staleMs = activeLinkIsLan_.load(std::memory_order_relaxed) ? 6000 : 4000;
            if (connected_.load() && nowMs - sessionStartMs_.load(std::memory_order_relaxed) >= staleMs)
            {
                const int64_t lastRx = lastRxAnyMs_.load(std::memory_order_relaxed);
                if (lastRx > 0 && nowMs - lastRx >= staleMs)
                {
                    setLastError("rx_stale");
                    connected_.store(false);
                }
            }
            if (connected_.load() && nowMs - lastHbMs >= 500)
            {
                lastHbMs = nowMs;
                sendPacket(MsgType::Heartbeat, 0, 0, nullptr, 0);
                auto pcHs = GlobalScheduler::instance().buildHandshakePolicy(kDefaultPort);
                sendPacket(MsgType::AiHandshake, 0, 0, &pcHs, sizeof(pcHs));
            }

            wait(2);
        }

        stopReader_.store(true);
        if (aoa_) { aoa_->close(); }
        if (sock_) { sock_->close(); sock_.reset(); }
        if (readerThread_.joinable()) readerThread_.join();
        if (aoa_) { aoa_.reset(); }
    }

    std::shared_ptr<juce::StreamingSocket> sock_;
    std::shared_ptr<MacUsbAoa> aoa_;
    std::thread readerThread_;
    std::atomic<bool> stopReader_{ false };
    std::atomic<bool> connected_{ false };
    std::atomic<uint32_t> connectionEpoch_{ 0 };
    std::atomic<bool> listenOnlyMode_{ false };
    std::atomic<int> offlineActiveCount_{ 0 };
    std::atomic<int64_t> lastOfflineEndMs_{ 0 };
    std::atomic<bool> sessionVerified_{ false };
    std::atomic<bool> gracefulOffline_{ false };
    std::atomic<int64_t> sessionStartMs_{ 0 };
    std::atomic<int64_t> lastRxAnyMs_{ 0 };
    std::atomic<int> reconnectBackoffMs_{ 300 };

    std::mutex txMutex_;
    std::vector<std::vector<uint8_t>> txCtrlQueue_;
    std::vector<std::vector<uint8_t>> txAudioQueue_;
    std::unordered_map<uint64_t, double> sendTimes_;

    std::mutex remoteSandboxMutex_;
    SandboxParamsPayload remoteSandboxParams_{};
    std::atomic<int64_t> remoteSandboxSeq_{0};
    std::atomic<bool> remoteMonitorEnabled_{ false };
    std::atomic<uint32_t> remoteMonitorSeq_{ 0 };
    std::atomic<int64_t> lastMeterOnlyMs_{ 0 };
    std::atomic<uint32_t> activeMeterInstanceId_{ 0 };
    juce::String lastLoggedErrTag_;
    int64_t lastLoggedErrMs_ = 0;
    struct BlendEntry { TrackRole role = TrackRole::Backing; float meanPower = 0.0f; int64_t lastMs = 0; };
    std::mutex blendMutex_;
    std::unordered_map<uint32_t, BlendEntry> blendTracks_;
    std::mutex offlineMutex_;
    std::unordered_map<uint64_t, std::shared_ptr<OfflineWaiter>> offlineWaiters_;
    std::mutex offlinePrepMutex_;
    std::unordered_map<uint32_t, std::shared_ptr<OfflineWaiter>> offlinePrepWaiters_;
    std::atomic<int> aoaTxFailStreak_{0};
    std::atomic<int64_t> lastOfflineWarmupMs_{ 0 };

    std::mutex clientsMutex_;
    std::unordered_map<uint32_t, Client> clients_;

    mutable std::mutex errMutex_;
    juce::String lastErrTag_;
    mutable std::mutex hostMutex_;
    juce::String transportMode_{ "aoa" };
    juce::String manualHost_;
    juce::String discoveredIp_;
    std::atomic<int64_t> lastBeaconMs_{ 0 };
    std::atomic<bool> activeLinkIsLan_{ false };
    std::atomic<bool> activeLinkIsAoa_{ false };
    std::atomic<bool> forceReconnect_{ false };
    std::thread discoveryThread_;
    std::atomic<bool> discoveryStarted_{ false };
    std::atomic<bool> stopDiscovery_{ false };

    std::atomic<float>    phoneLoadPct_{ 0.0f };
    std::atomic<float>    bandwidthMBs_{ 0.0f };
    std::atomic<int>      compRatioPct_{ 100 };
    std::atomic<int>      codecMode_{ 2 }; // Default Raw(2); 0=WavPack lossless, 1=Opus low-delay
    std::mutex opusMutex_;
    std::unordered_map<uint32_t, std::shared_ptr<audio_codec::OpusBlockCodec>> opusCodecs_;
    audio_codec::OpusBlockCodec monitorOpus_;
    std::atomic<int>      dropCount_{ 0 };
    std::atomic<uint64_t> windowBytes_{ 0 };
    std::atomic<int64_t>  bwWindowStartMs_{ 0 };
    int64_t lastAdbMs_ = 0;
};

} // namespace remotejsfx
