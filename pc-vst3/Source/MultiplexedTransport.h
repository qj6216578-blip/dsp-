#pragma once
#include <JuceHeader.h>
#include "protocol.h"
#include "AiCoordinator.h"
#include "DiagnosticLog.h"
#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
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
    juce::String getLastErrorTag() const
    {
        std::lock_guard<std::mutex> lock(errMutex_);
        return lastErrTag_;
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
            if (txQueue_.size() < 4096)
                txQueue_.push_back(std::move(pkt));
            else
                return false;
        }
        notify();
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
            if (txQueue_.size() < 4096)
            {
                txQueue_.push_back(std::move(pkt));
                sendTimes_[(static_cast<uint64_t>(instanceId) << 32) | seqId] = juce::Time::getMillisecondCounterHiRes();
            }
            else
            {
                dropCount_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        notify();
    }

private:
    struct Client { AudioCallback onAudio; EventCallback onGoingOffline; ScriptAckCallback onScriptAck; };

    MultiplexedTransport() : Thread("RemoteJSFXMuxTx") {}
    ~MultiplexedTransport() override
    {
        signalThreadShouldExit();
        stopReader_.store(true);
        notify();
        stopThread(1200);
        if (readerThread_.joinable()) readerThread_.join();
    }

    void setLastError(const char* tag)
    {
        {
            std::lock_guard<std::mutex> lock(errMutex_);
            lastErrTag_ = tag;
        }
        if (tag && tag[0])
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
#else
        juce::ignoreUnused(sock);
#endif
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
                if (++retries > 8) { setLastError("tx_to"); return false; }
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
        return total == bytes;
#else
        int retries = 0;
        while (total < bytes && !threadShouldExit())
        {
            int ready = sock.waitUntilReady(false, 250);
            if (ready < 0) { setLastError("tx_w"); return false; }
            if (ready == 0)
            {
                if (++retries > 8) { setLastError("tx_to"); return false; }
                continue;
            }
            retries = 0;
            int n = sock.write(ptr + total, bytes - total);
            if (n <= 0) { setLastError("tx_err"); return false; }
            total += n;
        }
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
        return total == bytes;
#endif
    }

    void readerLoop(std::shared_ptr<juce::StreamingSocket> sock)
    {
        std::vector<uint8_t> rxBuf(131072);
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
            if (hdr.payload_len > 4 * 1024 * 1024)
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

            const auto type = static_cast<MsgType>(hdr.msg_type);
            if (type == MsgType::GoingOffline)
            {
                setLastError("offline");
                connected_.store(false);
                std::lock_guard<std::mutex> lock(clientsMutex_);
                for (auto& kv : clients_)
                    if (kv.second.onGoingOffline) kv.second.onGoingOffline();
                break;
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
                    if (sendTimes_.size() > 4096) sendTimes_.clear();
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
        std::vector<std::vector<uint8_t>> localBatch;
        int64_t lastHbMs = 0;

        while (!threadShouldExit())
        {
            if (!connected_.load() || !sock_ || !sock_->isConnected())
            {
                if (sock_)
                    GlobalScheduler::instance().reportConnectionDrop(kDefaultPort, juce::Time::currentTimeMillis());
                connected_.store(false);
                stopReader_.store(true);
                if (readerThread_.joinable()) readerThread_.join();
                if (sock_) { sock_->close(); sock_.reset(); }

                {
                    std::lock_guard<std::mutex> lock(txMutex_);
                    txQueue_.clear();
                    sendTimes_.clear();
                }

                ensureAdbForward();
                auto cand = std::make_shared<juce::StreamingSocket>();
                if (cand->connect("127.0.0.1", kDefaultPort, 200))
                {
                    tuneSocket(*cand);
                    sock_ = cand;
                    stopReader_.store(false);
                    auto ep = connectionEpoch_.fetch_add(1, std::memory_order_release) + 1;
                    RJ_LOG("CONN_OK", "epoch=" + juce::String(ep));
                    connected_.store(true);
                    lastHbMs = 0;
                    readerThread_ = std::thread([this, cand]() { readerLoop(cand); });
                }
                else
                {
                    setLastError("conn");
                    wait(300);
                    continue;
                }
            }

            {
                std::lock_guard<std::mutex> lock(txMutex_);
                localBatch.swap(txQueue_);
            }
            if (!localBatch.empty() && sock_)
            {
                for (const auto& pkt : localBatch)
                {
                    if (!writeAll(*sock_, pkt.data(), static_cast<int>(pkt.size())))
                    {
                        connected_.store(false);
                        break;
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

            wait(2);
        }

        stopReader_.store(true);
        if (sock_) { sock_->close(); sock_.reset(); }
        if (readerThread_.joinable()) readerThread_.join();
    }

    std::shared_ptr<juce::StreamingSocket> sock_;
    std::thread readerThread_;
    std::atomic<bool> stopReader_{ false };
    std::atomic<bool> connected_{ false };
    std::atomic<uint32_t> connectionEpoch_{ 0 };

    std::mutex txMutex_;
    std::vector<std::vector<uint8_t>> txQueue_;
    std::unordered_map<uint64_t, double> sendTimes_;

    std::mutex clientsMutex_;
    std::unordered_map<uint32_t, Client> clients_;

    mutable std::mutex errMutex_;
    juce::String lastErrTag_;

    std::atomic<float> phoneLoadPct_{ 0.0f };
    std::atomic<int>   dropCount_{ 0 };
    int64_t lastAdbMs_ = 0;
};

} // namespace remotejsfx
