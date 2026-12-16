#include <jni.h>
#include <android/log.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ysfx.h"
#include "protocol.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "RemoteJSFX", __VA_ARGS__)

static std::atomic<bool> gRunning{ false };
static std::atomic<int> gActiveClients{ 0 };
static std::atomic<double> gCpuLoadPct{ 0.0 };
static std::atomic<double> gLastLatencyMs{ 0.0 };
static std::atomic<int> gActiveInstances{ 0 };
static std::atomic<uint64_t> gPacketsProcessed{ 0 };
static std::string gCacheDir;
static int gListenFd = -1;

struct JsfxDeleter {
    void operator()(ysfx_t* p) const { if (p) ysfx_free(p); }
};
struct ConfigDeleter {
    void operator()(ysfx_config_t* p) const { if (p) ysfx_config_free(p); }
};

struct InstanceState {
    std::unique_ptr<ysfx_config_t, ConfigDeleter> config;
    std::unique_ptr<ysfx_t, JsfxDeleter> fx;
    double sampleRate = 48000.0;
    uint32_t blockSize = 2048;
    std::vector<float> inL, inR, outL, outR;
};

static bool readExact(int fd, void* dst, size_t len) {
    size_t total = 0;
    auto* p = static_cast<uint8_t*>(dst);
    while (total < len) {
        ssize_t n = recv(fd, p + total, len - total, 0);
        if (n <= 0) return false;
        total += static_cast<size_t>(n);
    }
    return true;
}

static bool writeExact(int fd, const void* src, size_t len) {
    size_t total = 0;
    const auto* p = static_cast<const uint8_t*>(src);
    while (total < len) {
        ssize_t n = send(fd, p + total, len - total, 0);
        if (n <= 0) return false;
        total += static_cast<size_t>(n);
    }
    return true;
}

static void handleClient(int clientFd) {
    int flag = 1;
    setsockopt(clientFd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

    gActiveClients.fetch_add(1);
    std::unordered_map<uint32_t, InstanceState> instances;

    while (gRunning.load()) {
        remotejsfx::PacketHeader hdr{};
        if (!readExact(clientFd, &hdr, sizeof(hdr))) break;
        if (hdr.magic != remotejsfx::kMagic) break;

        std::vector<uint8_t> payload(hdr.payload_len);
        if (hdr.payload_len > 0 && !readExact(clientFd, payload.data(), hdr.payload_len)) break;

        auto type = static_cast<remotejsfx::MsgType>(hdr.msg_type);
        bool isNew = (instances.find(hdr.instance_id) == instances.end());
        auto& inst = instances[hdr.instance_id];
        if (isNew) {
            gActiveInstances.fetch_add(1);
        }

        if (type == remotejsfx::MsgType::LoadScript && payload.size() >= sizeof(remotejsfx::LoadScriptPayloadHeader)) {
            auto* lhdr = reinterpret_cast<const remotejsfx::LoadScriptPayloadHeader*>(payload.data());
            std::string source(reinterpret_cast<const char*>(payload.data() + sizeof(*lhdr)),
                               payload.size() - sizeof(*lhdr));

            std::string tmpPath = gCacheDir + "/script_" + std::to_string(hdr.instance_id) + ".jsfx";
            if (FILE* f = std::fopen(tmpPath.c_str(), "wb")) {
                std::fwrite(source.data(), 1, source.size(), f);
                std::fclose(f);
            }

            inst.config.reset(ysfx_config_new());
            inst.fx.reset(ysfx_new(inst.config.get()));
            inst.sampleRate = lhdr->sample_rate > 0 ? lhdr->sample_rate : 48000.0;
            inst.blockSize = lhdr->block_size > 0 ? lhdr->block_size : 2048;

            ysfx_set_sample_rate(inst.fx.get(), inst.sampleRate);
            ysfx_set_block_size(inst.fx.get(), inst.blockSize);

            if (ysfx_load_file(inst.fx.get(), tmpPath.c_str(), 0)) {
                ysfx_compile(inst.fx.get(), ysfx_compile_no_gfx);
                ysfx_init(inst.fx.get());
            }
        } else if (type == remotejsfx::MsgType::SetParam && payload.size() >= sizeof(remotejsfx::SetParamPayload)) {
            if (inst.fx) {
                auto* p = reinterpret_cast<const remotejsfx::SetParamPayload*>(payload.data());
                ysfx_slider_set_value(inst.fx.get(), p->slider_index, p->value);
            }
        } else if (type == remotejsfx::MsgType::AudioReq && payload.size() >= sizeof(remotejsfx::AudioPayloadHeader)) {
            auto t0 = std::chrono::steady_clock::now();

            auto* ahdr = reinterpret_cast<const remotejsfx::AudioPayloadHeader*>(payload.data());
            uint32_t n = ahdr->num_samples;
            uint16_t ch = ahdr->num_channels;
            const float* inInterleaved = reinterpret_cast<const float*>(payload.data() + sizeof(*ahdr));

            inst.inL.resize(n);
            inst.inR.resize(n);
            inst.outL.resize(n);
            inst.outR.resize(n);

            for (uint32_t i = 0; i < n; ++i) {
                inst.inL[i] = inInterleaved[i * ch];
                inst.inR[i] = (ch > 1) ? inInterleaved[i * ch + 1] : inst.inL[i];
            }

            if (inst.fx) {
                const float* ins[2] = { inst.inL.data(), inst.inR.data() };
                float* outs[2] = { inst.outL.data(), inst.outR.data() };
                ysfx_process_float(inst.fx.get(), ins, outs, 2, 2, n);
            } else {
                inst.outL = inst.inL;
                inst.outR = inst.inR;
            }

            auto t1 = std::chrono::steady_clock::now();
            double procUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
            double blockBudgetUs = (static_cast<double>(n) / inst.sampleRate) * 1e6;
            double loadPct = (blockBudgetUs > 0.0) ? (procUs / blockBudgetUs) * 100.0 : 0.0;

            double prevLoad = gCpuLoadPct.load();
            gCpuLoadPct.store(prevLoad * 0.95 + loadPct * 0.05);
            double prevMs = gLastLatencyMs.load();
            gLastLatencyMs.store(prevMs * 0.9 + (procUs / 1000.0) * 0.1);
            gPacketsProcessed.fetch_add(1);

            std::vector<uint8_t> respPayload(sizeof(remotejsfx::AudioPayloadHeader) + n * ch * sizeof(float));
            auto* rhdr = reinterpret_cast<remotejsfx::AudioPayloadHeader*>(respPayload.data());
            *rhdr = *ahdr;
            float* outInterleaved = reinterpret_cast<float*>(respPayload.data() + sizeof(*rhdr));
            for (uint32_t i = 0; i < n; ++i) {
                outInterleaved[i * ch] = inst.outL[i];
                if (ch > 1) outInterleaved[i * ch + 1] = inst.outR[i];
            }

            remotejsfx::PacketHeader respPkt{};
            respPkt.magic = remotejsfx::kMagic;
            respPkt.msg_type = static_cast<uint16_t>(remotejsfx::MsgType::AudioRes);
            respPkt.instance_id = hdr.instance_id;
            respPkt.payload_len = static_cast<uint32_t>(respPayload.size());

            if (!writeExact(clientFd, &respPkt, sizeof(respPkt)) ||
                !writeExact(clientFd, respPayload.data(), respPayload.size())) {
                break;
            }
        } else if (type == remotejsfx::MsgType::Unload) {
            instances.erase(hdr.instance_id);
            gActiveInstances.fetch_sub(1);
        }
    }

    int erased = static_cast<int>(instances.size());
    if (erased > 0) {
        gActiveInstances.fetch_sub(erased);
    }
    int rem = gActiveClients.fetch_sub(1) - 1;
    if (rem <= 0) {
        gCpuLoadPct.store(0.0);
        gLastLatencyMs.store(0.0);
    }
    close(clientFd);
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_DspForegroundService_startDspServer(JNIEnv* env, jobject, jint port, jstring cacheDir) {
    const char* dirChars = env->GetStringUTFChars(cacheDir, nullptr);
    if (dirChars) {
        gCacheDir = dirChars;
        env->ReleaseStringUTFChars(cacheDir, dirChars);
    }

    gRunning.store(true);
    gListenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (gListenFd < 0) return;

    int opt = 1;
    setsockopt(gListenFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port));

    if (bind(gListenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        listen(gListenFd, 16) < 0) {
        close(gListenFd);
        gListenFd = -1;
        gRunning.store(false);
        return;
    }

    LOGI("DSP server listening on port %d", port);
    while (gRunning.load()) {
        int clientFd = accept(gListenFd, nullptr, nullptr);
        if (clientFd >= 0) {
            std::thread(handleClient, clientFd).detach();
        }
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_DspForegroundService_stopDspServer(JNIEnv*, jobject) {
    gRunning.store(false);
    if (gListenFd >= 0) {
        shutdown(gListenFd, SHUT_RDWR);
        close(gListenFd);
        gListenFd = -1;
    }
}

extern "C" JNIEXPORT jdoubleArray JNICALL
Java_com_remotejsfx_dsp_MainActivity_getDspStats(JNIEnv* env, jobject) {
    jdouble vals[6] = {
        gRunning.load() ? 1.0 : 0.0,
        gActiveClients.load() > 0 ? 1.0 : 0.0,
        gCpuLoadPct.load(),
        gLastLatencyMs.load(),
        static_cast<double>(gActiveInstances.load() > 0 ? gActiveInstances.load() : 0),
        static_cast<double>(gPacketsProcessed.load())
    };
    jdoubleArray arr = env->NewDoubleArray(6);
    env->SetDoubleArrayRegion(arr, 0, 6, vals);
    return arr;
}
