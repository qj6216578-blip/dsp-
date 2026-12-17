#pragma once
#include <JuceHeader.h>
#include "protocol.h"
#include "AiCoordinator.h"
#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace remotejsfx {

class MultiplexedTransport : private juce::Thread
{
public:
    using AudioCallback = std::function<void(uint32_t seqId, int numSamples, int numChannels,
                                             bool isDouble, const uint8_t* data, size_t bytes, float rttMs)>;
    using EventCallback = std::function<void()>;
    using ScriptAckCallback = std::function<void(bool ok)>;

    static MultiplexedTransport& instance()
    {
        static MultiplexedTransport g;
        return g;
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
    }

    bool isConnected() const { return connected_.load(); }
    uint32_t getConnectionEpoch() const { return connectionEpoch_.load(); }
    float getPhoneLoadPct() const { return phoneLoadPct_.load(); }
    int getDropCount() const { return dropCount_.load(); }
    void recordDrop() { dropCount_.fetch_add(1, std::memory_order_relaxed); }

    bool sendPacket(MsgType type, uint16_t flags, uint32_t instanceId, const void* payload, uint32_t size)
    {
        if (!connected_.load()) return false;
        PacketHeader hdr{};
        hdr.magic = kMagic;
        hdr.msg_type = static_cast<uint16_t>(type);
        hdr.flags = flags;
        hdr.instance_id = instanceId;
        hdr.payload_len = size;
        std::lock_guard<std::mutex> lock(writeMutex_);
        if (!sock_ || !sock_->isConnected()) return false;
        if (sock_->write(&hdr, sizeof(hdr)) != sizeof(hdr)) return false;
        if (size > 0 && sock_->write(payload, static_cast<int>(size)) != static_cast<int>(size)) return false;
        return true;
    }

    void enqueueAudio(uint32_t instanceId, uint32_t seqId, int numSamples, int numChannels,
                      bool isDouble, bool isHeavy, const void* sampleData, size_t sampleBytes)
    {
        if (!connected_.load()) return;
        const uint32_t totalPayload = static_cast<uint32_t>(sizeof(AudioPayloadHeader) + sampleBytes);
        std::vector<uint8_t> pkt(sizeof(PacketHeader) + totalPayload);
        auto* ph = reinterpret_cast<PacketHeader*>(pkt.data());
        ph->magic = kMagic;
        ph->msg_type = static_cast<uint16_t>(MsgType::AudioReq);
        uint16_t flags = isDouble ? kFlagDoublePrecision : 0;
        if (numChannels > 2) flags |= kFlagSidechain;
        if (isHeavy) flags |= kFlagHeavyCore;
        ph->flags = flags;
        ph->instance_id = instanceId;
        ph->payload_len = totalPayload;

        auto* ah = reinterpret_cast<AudioPayloadHeader*>(pkt.data() + sizeof(PacketHeader));
        ah->seq_id = seqId;
        ah->num_samples = static_cast<uint32_t>(numSamples);
        ah->num_channels = static_cast<uint16_t>(numChannels);
        ah->reserved = 0;
        std::memcpy(pkt.data() + sizeof(PacketHeader) + sizeof(AudioPayloadHeader), sampleData, sampleBytes);

        {
            std::lock_guard<std::mutex> lock(txMutex_);
            if (txQueue_.size() < 1024)
            {
                txQueue_.push_back(std::move(pkt));
                sendTimes_[(static_cast<uint64_t>(instanceId) << 32) | seqId] = juce::Time::getMillisecondCounterHiRes();
            }
        }
        notify();
    }

private:
    struct Client { AudioCallback onAudio; EventCallback onGoingOffline; ScriptAckCallback onScriptAck; };

    MultiplexedTransport() : Thread("RemoteJSFXMux") {}
    ~MultiplexedTransport() override
    {
        signalThreadShouldExit();
        notify();
        stopThread(1000);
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

    bool readExact(juce::StreamingSocket& sock, void* dst, int bytes)
    {
        int total = 0;
        auto* ptr = static_cast<uint8_t*>(dst);
        while (total < bytes && !threadShouldExit())
        {
            int ready = sock.waitUntilReady(true, 100);
            if (ready < 0) return false;
            if (ready == 0) continue;
            int n = sock.read(ptr + total, bytes - total, false);
            if (n <= 0) return false;
            total += n;
        }
        return total == bytes;
    }

    void drainReaders(juce::StreamingSocket& sock, std::vector<uint8_t>& rxBuf)
    {
        while (sock.waitUntilReady(true, 0) > 0 && !threadShouldExit())
        {
            PacketHeader hdr{};
            if (!readExact(sock, &hdr, sizeof(hdr)) || hdr.magic != kMagic || hdr.payload_len > 2 * 1024 * 1024)
            {
                connected_.store(false);
                return;
            }
            if (rxBuf.size() < hdr.payload_len) rxBuf.resize(hdr.payload_len);
            if (hdr.payload_len > 0 && !readExact(sock, rxBuf.data(), static_cast<int>(hdr.payload_len)))
            {
                connected_.store(false);
                return;
            }

            const auto type = static_cast<MsgType>(hdr.msg_type);
            if (type == MsgType::GoingOffline)
            {
                connected_.store(false);
                std::lock_guard<std::mutex> lock(clientsMutex_);
                for (auto& kv : clients_)
                    if (kv.second.onGoingOffline) kv.second.onGoingOffline();
                return;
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
            else if (type == MsgType::AudioRes && hdr.payload_len >= sizeof(AudioPayloadHeader))
            {
                const auto* ah = reinterpret_cast<const AudioPayloadHeader*>(rxBuf.data());
                const bool isDbl = (hdr.flags & kFlagDoublePrecision) != 0;
                const size_t bytes = hdr.payload_len - sizeof(AudioPayloadHeader);
                float rtt = 0.0f;
                {
                    std::lock_guard<std::mutex> lock(txMutex_);
                    uint64_t key = (static_cast<uint64_t>(hdr.instance_id) << 32) | ah->seq_id;
                    auto it = sendTimes_.find(key);
                    if (it != sendTimes_.end())
                    {
                        rtt = static_cast<float>(juce::Time::getMillisecondCounterHiRes() - it->second);
                        sendTimes_.erase(it);
                    }
                    if (sendTimes_.size() > 2048) sendTimes_.clear();
                }
                AudioCallback cb;
                {
                    std::lock_guard<std::mutex> lock(clientsMutex_);
                    auto it = clients_.find(hdr.instance_id);
                    if (it != clients_.end()) cb = it->second.onAudio;
                }
                if (cb)
                    cb(ah->seq_id, static_cast<int>(ah->num_samples), static_cast<int>(ah->num_channels),
                       isDbl, rxBuf.data() + sizeof(AudioPayloadHeader), bytes, rtt);
            }
        }
    }

    void run() override
    {
        std::vector<uint8_t> rxBuf(131072);
        std::vector<std::vector<uint8_t>> localBatch;
        int64_t lastHbMs = 0;

        while (!threadShouldExit())
        {
            if (!connected_.load() || !sock_ || !sock_->isConnected())
            {
                connected_.store(false);
                {
                    std::lock_guard<std::mutex> wlock(writeMutex_);
                    if (sock_) { sock_->close(); sock_.reset(); }
                }
                ensureAdbForward();
                auto cand = std::make_unique<juce::StreamingSocket>();
                if (cand->connect("127.0.0.1", kDefaultPort, 150))
                {
                    std::lock_guard<std::mutex> wlock(writeMutex_);
                    sock_ = std::move(cand);
                    connectionEpoch_.fetch_add(1, std::memory_order_release);
                    connected_.store(true);
                    lastHbMs = 0;
                }
                else
                {
                    wait(300);
                    continue;
                }
            }

            {
                std::lock_guard<std::mutex> lock(txMutex_);
                localBatch.swap(txQueue_);
            }
            if (!localBatch.empty())
            {
                std::lock_guard<std::mutex> wlock(writeMutex_);
                if (sock_ && sock_->isConnected())
                {
                    for (const auto& pkt : localBatch)
                    {
                        if (sock_->write(pkt.data(), static_cast<int>(pkt.size())) != static_cast<int>(pkt.size()))
                        {
                            connected_.store(false);
                            break;
                        }
                    }
                }
                localBatch.clear();
            }

            const int64_t nowMs = juce::Time::currentTimeMillis();
            if (connected_.load() && nowMs - lastHbMs >= 500)
            {
                lastHbMs = nowMs;
                sendPacket(MsgType::Heartbeat, 0, 0, nullptr, 0);
            }

            if (connected_.load() && sock_)
                drainReaders(*sock_, rxBuf);

            wait(2);
        }
    }

    std::mutex writeMutex_;
    std::unique_ptr<juce::StreamingSocket> sock_;
    std::atomic<bool> connected_{ false };
    std::atomic<uint32_t> connectionEpoch_{ 0 };

    std::mutex txMutex_;
    std::vector<std::vector<uint8_t>> txQueue_;
    std::unordered_map<uint64_t, double> sendTimes_;

    std::mutex clientsMutex_;
    std::unordered_map<uint32_t, Client> clients_;

    std::atomic<float> phoneLoadPct_{ 0.0f };
    std::atomic<int>   dropCount_{ 0 };
    int64_t lastAdbMs_ = 0;
};

} // namespace remotejsfx
