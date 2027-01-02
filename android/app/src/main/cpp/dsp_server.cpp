#include <jni.h>
#include <android/log.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "protocol.h"
#include "PhoneAiScheduler.h"
#include "wire_codec.h"
#include "audio_codecs.h"
#include "ysfx.h"

// Auto-adapt between 3-arg and 4-arg ysfx_slider_set_value across ysfx revisions
template <typename Fn>
inline void rjfxCallSliderSetValue(Fn fn, ysfx_t* fx, uint32_t index, ysfx_real value, bool notify) {
    if constexpr (std::is_invocable_v<Fn, ysfx_t*, uint32_t, ysfx_real, bool>) {
        fn(fx, index, value, notify);
    } else {
        (void)notify;
        fn(fx, index, value);
    }
}
#include "SandboxReverbEngine.h"

#define LOG_TAG "RemoteJSFXv5"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

std::atomic<bool>     gRunning{ false };
std::atomic<int>      gListenFd{ -1 };
std::atomic<int>      gActiveClients{ 0 };
std::atomic<int>      gActiveInstances{ 0 };
std::atomic<double>   gCpuLoadPct{ 0.0 };
std::atomic<double>   gSandboxCpuLoadPct{ 0.0 };
std::atomic<double>   gSandboxLatencyMs{ 0.0 };
std::atomic<int64_t>  gLastSandboxDspMs{ 0 };
std::mutex            gRemoteSandboxMutex;
remotejsfx::SandboxParamsPayload gRemoteSandboxParams{};
std::atomic<uint32_t> gLastSandboxInstanceId{ 1 };
std::atomic<int64_t>  gRemoteSandboxSeq{ 0 };
// Multi-instance reverb registry keyed by PC track instance_id (0 = local phone audition)
std::mutex gSandboxMapMutex;
std::unordered_map<uint32_t, std::shared_ptr<remotejsfx::SandboxReverbEngine>> gSandboxInstances;
static void unpackSandboxPayload(const remotejsfx::SandboxParamsPayload& sp,
                                 remotejsfx::SandboxReverbEngine::Params& rp) {
    rp.width = sp.width; rp.depth = sp.depth; rp.height = sp.height;
    rp.srcX = sp.src_x; rp.srcZ = sp.src_z; rp.srcY = sp.src_y; rp.srcWidth = sp.src_width;
    rp.micX = sp.mic_x; rp.micZ = sp.mic_z; rp.micY = sp.mic_y; rp.micYaw = sp.mic_yaw; rp.srcYaw = sp.src_yaw;
    rp.clutter = sp.clutter; rp.wet = sp.wet; rp.dry = sp.dry;
    rp.sourceMode = sp.source_mode; rp.micMode = sp.mic_mode;
    rp.wallMat = std::clamp(static_cast<int>(sp.wall_mat), 0, 6);
    rp.floorMat = std::clamp(static_cast<int>(sp.floor_mat), 0, 6);
    rp.ceilMat = std::clamp(static_cast<int>(sp.ceil_mat), 0, 6);
    rp.ceilShape = std::clamp(static_cast<int>(sp.ceil_shape), 0, 2);
    rp.qualityMode = 1; // Ultra-only (ECO removed)
    if (sp.poly_count >= 3 && sp.poly_count <= remotejsfx::kSandboxMaxWalls) {
        rp.polyCount = static_cast<int>(sp.poly_count);
        for (int i = 0; i < rp.polyCount; ++i) {
            rp.polyX[i] = std::clamp(sp.poly_x[i], -0.45f, 1.45f);
            rp.polyZ[i] = std::clamp(sp.poly_z[i], -0.45f, 1.45f);
            rp.wallMats[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(sp.wall_mats[i]), 0, 6));
        }
    }
    const int nOp = std::clamp(static_cast<int>(sp.opening_count), 0, remotejsfx::SandboxReverbEngine::kMaxOpenings);
    rp.openingCount = nOp;
    for (int i = 0; i < nOp; ++i) {
        rp.openings[i].wallIdx   = sp.opening_wall[i];
        rp.openings[i].type      = static_cast<uint8_t>(std::clamp(static_cast<int>(sp.opening_type[i]), 0, 2));
        rp.openings[i].curtain   = static_cast<uint8_t>(std::clamp(static_cast<int>(sp.opening_curtain[i]), 0, 2));
        rp.openings[i].t0        = std::clamp(sp.opening_t0[i], 0.0f, 1.0f);
        rp.openings[i].t1        = std::clamp(sp.opening_t1[i], rp.openings[i].t0, 1.0f);
        rp.openings[i].openRatio = std::clamp(sp.opening_open[i], 0.0f, 1.0f);
    }
    const int nOb = std::clamp(static_cast<int>(sp.obs_count), 0, remotejsfx::SandboxReverbEngine::kMaxObstacles);
    rp.customObsCount = nOb;
    for (int i = 0; i < nOb; ++i) {
        rp.customObs[i].shape      = static_cast<uint8_t>(std::clamp(static_cast<int>(sp.obs_shape[i]), 0, 2));
        rp.customObs[i].mat        = static_cast<uint8_t>(std::clamp(static_cast<int>(sp.obs_mat[i] & 0x0Fu), 0, 6));
        rp.customObs[i].hasClutter = (sp.obs_mat[i] & 0x40u) != 0;
        rp.customObs[i].isCeil     = (sp.obs_mat[i] & 0x80u) != 0;
        rp.customObs[i].x          = sp.obs_x[i];
        rp.customObs[i].z          = sp.obs_z[i];
        rp.customObs[i].rx         = std::max(0.05f, sp.obs_rx[i]);
        rp.customObs[i].rz         = std::max(0.05f, sp.obs_rz[i]);
        rp.customObs[i].angle      = sp.obs_angle[i];
    }
}

std::shared_ptr<remotejsfx::SandboxReverbEngine> getOrCreateSandboxPtrLocked(uint32_t instanceId) {
    auto& slot = gSandboxInstances[instanceId];
    if (!slot) slot = std::make_shared<remotejsfx::SandboxReverbEngine>(48000.0f);
    return slot;
}
remotejsfx::SandboxReverbEngine& getOrCreateSandboxLocked(uint32_t instanceId) {
    return *getOrCreateSandboxPtrLocked(instanceId);
}
std::atomic<double>   gJitterMs{ 0.0 };
std::atomic<double>   gLastLatencyMs{ 0.0 };
std::atomic<uint64_t> gPacketsProcessed{ 0 };

std::atomic<double>   gWindowProcMsSum{ 0.0 };
std::atomic<int64_t>  gWindowStartMs{ 0 };
std::atomic<int64_t>  gLastAudioMs{ 0 };

std::atomic<float>    gThermalHeadroom{ 0.0f };
std::atomic<int>      gMemPressure{ 0 };
std::atomic<int>      gPrevCrashFlag{ 0 };
std::atomic<int>      gLastExitReason{ 0 };
std::atomic<int>      gWantSustainedPerf{ 0 };
std::atomic<int>      gWantAdpf{ 0 };

std::mutex            gWriteMutex;
std::mutex            gClientFdMutex;
std::atomic<int>      gActiveClientFd{ -1 };
std::atomic<bool>     gServerBusy{ false };
std::atomic<uint64_t> gServerGen{ 0 };
std::string           gCacheDir;
std::mutex            gDeviceIdMutex;
std::string           gDeviceId = "AndroidDevice";

std::vector<int>      gBigCores;
std::vector<int>      gLittleCores;
remotejsfx::PhoneAiScheduler gPhoneAi;

struct InstanceState {
    std::mutex mutex;
    ysfx_config_u config;
    ysfx_u fx;
    double sampleRate = 48000.0;
    uint32_t blockSize = 2048;
    std::vector<float> inF[4], outF[2];
    std::vector<double> inD[4], outD[2];
};

std::mutex gInstMutex;
std::unordered_map<uint32_t, std::shared_ptr<InstanceState>> gInstances;

// v8.2: Single-link multi-slot Rack chain orders keyed by head_instance_id
std::mutex gChainMutex;
std::unordered_map<uint32_t, std::vector<remotejsfx::ChainSlotEntry>> gChainOrders;

std::mutex gMeterMutex;
remotejsfx::MeterFramePayload gLastMeter{};
std::atomic<bool> gHasMeterFrame{ false };
std::atomic<int64_t> gLastMeterMs{ 0 };

std::mutex gMonitorMutex;
std::deque<float> gMonitorRing;
remotejsfx::audio_codec::OpusBlockCodec gMonitorOpusDec;

std::mutex gOpusInstMutex;
std::unordered_map<uint32_t, std::shared_ptr<remotejsfx::audio_codec::OpusBlockCodec>> gOpusInst;

std::shared_ptr<remotejsfx::audio_codec::OpusBlockCodec> getOpusCodec(uint32_t id) {
    std::lock_guard<std::mutex> lock(gOpusInstMutex);
    auto& slot = gOpusInst[id];
    if (!slot) slot = std::make_shared<remotejsfx::audio_codec::OpusBlockCodec>();
    return slot;
}


struct DspJob {
    int fd = -1;
    uint32_t instanceId = 0;
    uint16_t flags = 0;
    std::shared_ptr<InstanceState> inst;
    std::vector<uint8_t> payload;
};

std::mutex gBigQMutex, gLittleQMutex;
std::condition_variable gBigQCV, gLittleQCV;
std::deque<DspJob> gBigQueue, gLittleQueue;
std::vector<std::thread> gWorkers;

void detectCpuTopology() {
    gBigCores.clear();
    gLittleCores.clear();
    std::vector<std::pair<int, long>> freqs;
    long maxFreq = 0;
    for (int cpu = 0; cpu < 16; ++cpu) {
        char path[128];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        std::ifstream f(path);
        if (!f.is_open()) continue;
        long khz = 0;
        f >> khz;
        if (khz > 0) {
            freqs.emplace_back(cpu, khz);
            if (khz > maxFreq) maxFreq = khz;
        }
    }
    if (freqs.empty()) return;
    long threshold = static_cast<long>(maxFreq * 0.95);
    for (const auto& p : freqs) {
        if (p.second >= threshold) gBigCores.push_back(p.first);
        else gLittleCores.push_back(p.first);
    }
    if (gLittleCores.empty()) gLittleCores = gBigCores;
    gPhoneAi.setTopology(static_cast<int>(gBigCores.size()), static_cast<int>(gLittleCores.size()));
    LOGI("v4 CPU topology: %zu big cores, %zu little cores (max %ld kHz)", gBigCores.size(), gLittleCores.size(), maxFreq);
}

void pinWorkerToPool(bool isBig) {
    setpriority(PRIO_PROCESS, 0, -16);
    const auto& pool = isBig ? gBigCores : gLittleCores;
    if (pool.empty()) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int c : pool) CPU_SET(c, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

void ensureDirRecursive(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
    }
    mkdir(path.c_str(), 0755);
}

bool readAll(int fd, void* dst, size_t n) {
    size_t got = 0;
    auto* p = static_cast<uint8_t*>(dst);
    while (got < n && gRunning.load()) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) {
            if (!gRunning.load()) return false;
            continue;
        }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            LOGE("readAll timed out (half-open socket): %zu/%zu", got, n);
            return false;
        }
        LOGE("readAll failed: r=%zd errno=%d (%zu/%zu)", r, errno, got, n);
        return false;
    }
    return got == n;
}

bool writeAllLocked(int fd, const void* src, size_t n) {
    size_t sent = 0;
    const auto* p = static_cast<const uint8_t*>(src);
    int eagainRetries = 0;
    while (sent < n && gRunning.load()) {
        ssize_t r = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
        if (r > 0) {
            sent += static_cast<size_t>(r);
            eagainRetries = 0;
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (++eagainRetries > 20) {
                LOGE("writeAllLocked timed out after EAGAIN (%zu/%zu)", sent, n);
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        LOGE("writeAllLocked failed: r=%zd errno=%d (%zu/%zu)", r, errno, sent, n);
        return false;
    }
    return sent == n;
}

bool sendPacket(int fd, remotejsfx::MsgType type, uint16_t flags, uint32_t instanceId, const void* data, uint32_t len) {
    remotejsfx::PacketHeader hdr{};
    hdr.magic = remotejsfx::kMagic;
    hdr.msg_type = static_cast<uint16_t>(type);
    hdr.flags = flags;
    hdr.instance_id = instanceId;
    hdr.payload_len = len;
    std::lock_guard<std::mutex> lock(gWriteMutex);
    if (!writeAllLocked(fd, &hdr, sizeof(hdr))) return false;
    if (len > 0 && !writeAllLocked(fd, data, len)) return false;
    return true;
}

void decayIfIdle() {
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t last = gLastAudioMs.load(std::memory_order_relaxed);
    if (last > 0 && nowMs - last > 400) {
        gCpuLoadPct.store(0.0);
        gSandboxCpuLoadPct.store(0.0);
        gJitterMs.store(0.0);
        gLastLatencyMs.store(0.0);
        gWindowProcMsSum.store(0.0);
        gWindowStartMs.store(0);
    }
}

void processJob(DspJob& job, bool ranOnBig, std::vector<uint8_t>& respPayload, std::vector<uint8_t>& decompBuf, std::vector<uint8_t>& compOut, std::vector<uint8_t>& packed) {
    auto& inst = *job.inst;
    auto t0 = std::chrono::steady_clock::now();
    auto* ahdr = reinterpret_cast<const remotejsfx::AudioPayloadHeader*>(job.payload.data());
    uint32_t n = ahdr->num_samples;
    uint16_t ch = std::min<uint16_t>(ahdr->num_channels, 4);
    if (n == 0 || ch == 0) return;
    const bool isDouble = (job.flags & remotejsfx::kFlagDoublePrecision) != 0;
    const bool isComp   = (job.flags & remotejsfx::kFlagCompressed) != 0;
    const bool isWv     = (job.flags & remotejsfx::kFlagCodecWavPack) != 0;
    const bool isOpus   = (job.flags & remotejsfx::kFlagCodecOpus) != 0;
    const uint8_t* rawInPtr = job.payload.data() + sizeof(*ahdr);
    size_t rawInBytes = job.payload.size() - sizeof(*ahdr);
    if (isWv && !isDouble) {
        if (!remotejsfx::audio_codec::decodeWavPackLossless32f(rawInPtr, rawInBytes, static_cast<int>(n), static_cast<int>(ch), decompBuf))
            return;
        rawInPtr = decompBuf.data();
        rawInBytes = decompBuf.size();
    } else if (isOpus && !isDouble) {
        auto oc = getOpusCodec(job.instanceId);
        if (!oc || !oc->decode(rawInPtr, rawInBytes, static_cast<int>(n), static_cast<int>(ch), decompBuf))
            return;
        rawInPtr = decompBuf.data();
        rawInBytes = decompBuf.size();
    } else if (isComp) {
        const size_t elemSz = isDouble ? sizeof(double) : sizeof(float);
        if (!remotejsfx::codec::decompressBitExact(rawInPtr, rawInBytes, elemSz, decompBuf))
            return;
        rawInPtr = decompBuf.data();
        rawInBytes = decompBuf.size();
    }

    {
        std::lock_guard<std::mutex> ilock(inst.mutex);
        if (isDouble) {
            if (rawInBytes < static_cast<size_t>(n) * ch * sizeof(double)) return;
            const double* inPtr = reinterpret_cast<const double*>(rawInPtr);
            for (int c = 0; c < 4; ++c) inst.inD[c].resize(n);
            for (int c = 0; c < 2; ++c) inst.outD[c].resize(n);
            const bool isScJobD = (job.flags & remotejsfx::kFlagSidechain) != 0;
            const bool scMainMonoD = isScJobD && ((job.flags & remotejsfx::kFlagMainMono) != 0);
            const bool scChMonoD = isScJobD && ((job.flags & remotejsfx::kFlagSidechainMono) != 0);
            const uint16_t effChD = isScJobD ? 4 : ch;
            if (isScJobD && (scMainMonoD || scChMonoD) && ch >= 2) {
                for (uint32_t i = 0; i < n; ++i) {
                    const double* src = inPtr + i * ch;
                    size_t off = 0;
                    inst.inD[0][i] = src[off++];
                    inst.inD[1][i] = scMainMonoD ? inst.inD[0][i] : src[off++];
                    const double scL = (off < ch) ? src[off++] : 0.0;
                    inst.inD[2][i] = scL;
                    inst.inD[3][i] = scChMonoD ? scL : ((off < ch) ? src[off] : scL);
                }
            } else {
                for (uint32_t i = 0; i < n; ++i) {
                    for (uint16_t c = 0; c < ch; ++c) inst.inD[c][i] = inPtr[i * ch + c];
                    for (uint16_t c = ch; c < 4; ++c) inst.inD[c][i] = inst.inD[c % ch][i];
                }
            }
            std::vector<remotejsfx::ChainSlotEntry> chainCopy;
            {
                std::lock_guard<std::mutex> clk(gChainMutex);
                auto cit = gChainOrders.find(job.instanceId);
                if (cit != gChainOrders.end()) chainCopy = cit->second;
            }
            if (!chainCopy.empty()) {
                // v8.2: Run entire Rack chain sequentially in RAM (double64, 1x USB bandwidth)
                inst.outD[0] = inst.inD[0];
                inst.outD[1] = inst.inD[1];
                for (const auto& slot : chainCopy) {
                    if ((slot.flags & remotejsfx::kChainFlagBypassed) != 0) continue;
                    if ((slot.flags & remotejsfx::kChainFlagSandbox) != 0) {
                        for (int c = 0; c < 2; ++c) {
                            inst.inF[c].resize(n);
                            inst.outF[c].resize(n);
                            for (uint32_t i = 0; i < n; ++i)
                                inst.inF[c][i] = static_cast<float>(inst.outD[c][i]);
                        }
                        std::shared_ptr<remotejsfx::SandboxReverbEngine> eng;
                        {
                            std::lock_guard<std::mutex> slk(gSandboxMapMutex);
                            eng = getOrCreateSandboxPtrLocked(slot.instance_id);
                        }
                        eng->setEnabled(true);
                        eng->processStereo(inst.inF[0].data(), inst.inF[1].data(),
                                           inst.outF[0].data(), inst.outF[1].data(), static_cast<int>(n));
                        for (int c = 0; c < 2; ++c)
                            for (uint32_t i = 0; i < n; ++i)
                                inst.outD[c][i] = static_cast<double>(inst.outF[c][i]);
                    } else if (slot.instance_id == job.instanceId) {
                        if (inst.fx) {
                            const uint32_t procInChChainD = std::max<uint16_t>(effChD, 2);
                            const double* ins[4] = { inst.outD[0].data(), inst.outD[1].data(), inst.inD[2].data(), inst.inD[3].data() };
                            double* outs[2] = { inst.inD[0].data(), inst.inD[1].data() };
                            ysfx_process_double(inst.fx.get(), ins, outs, procInChChainD, 2, n);
                            inst.outD[0].swap(inst.inD[0]);
                            inst.outD[1].swap(inst.inD[1]);
                        }
                    } else {
                        std::shared_ptr<InstanceState> sub;
                        {
                            std::lock_guard<std::mutex> ml(gInstMutex);
                            auto sit = gInstances.find(slot.instance_id);
                            if (sit != gInstances.end()) sub = sit->second;
                        }
                        if (sub) {
                            std::lock_guard<std::mutex> slock(sub->mutex);
                            if (sub->fx) {
                                const uint32_t procInChSubD = std::max<uint16_t>(effChD, 2);
                                const double* ins[4] = { inst.outD[0].data(), inst.outD[1].data(), inst.inD[2].data(), inst.inD[3].data() };
                                double* outs[2] = { inst.inD[0].data(), inst.inD[1].data() };
                                ysfx_process_double(sub->fx.get(), ins, outs, procInChSubD, 2, n);
                                inst.outD[0].swap(inst.inD[0]);
                                inst.outD[1].swap(inst.inD[1]);
                            }
                        }
                    }
                }
            } else if ((job.flags & remotejsfx::kFlagSandboxReverb) != 0) {
                for (int c = 0; c < 2; ++c) {
                    inst.inF[c].resize(n);
                    inst.outF[c].resize(n);
                    for (uint32_t i = 0; i < n; ++i)
                        inst.inF[c][i] = static_cast<float>(inst.inD[c][i]);
                }
                {
                    std::shared_ptr<remotejsfx::SandboxReverbEngine> eng;
                    {
                        std::lock_guard<std::mutex> slk(gSandboxMapMutex);
                        eng = getOrCreateSandboxPtrLocked(job.instanceId);
                    }
                    eng->setEnabled(true);
                    eng->processStereo(inst.inF[0].data(), inst.inF[1].data(),
                                       inst.outF[0].data(), inst.outF[1].data(), static_cast<int>(n));
                }
                for (int c = 0; c < 2; ++c) {
                    for (uint32_t i = 0; i < n; ++i)
                        inst.outD[c][i] = static_cast<double>(inst.outF[c][i]);
                }
            } else if (inst.fx) {
                const double* ins[4] = { inst.inD[0].data(), inst.inD[1].data(), inst.inD[2].data(), inst.inD[3].data() };
                double* outs[2] = { inst.outD[0].data(), inst.outD[1].data() };
                const uint32_t procInChD = std::max<uint16_t>(effChD, 2);
                ysfx_process_double(inst.fx.get(), ins, outs, procInChD, 2, n);
            } else {
                inst.outD[0] = inst.inD[0];
                inst.outD[1] = inst.inD[1];
            }
            respPayload.resize(sizeof(remotejsfx::AudioPayloadHeader) + n * 2 * sizeof(double));
            auto* rhdr = reinterpret_cast<remotejsfx::AudioPayloadHeader*>(respPayload.data());
            *rhdr = *ahdr;
            rhdr->num_channels = 2;
            double* outPtr = reinterpret_cast<double*>(respPayload.data() + sizeof(*rhdr));
            for (uint32_t i = 0; i < n; ++i) {
                outPtr[i * 2] = inst.outD[0][i];
                outPtr[i * 2 + 1] = inst.outD[1][i];
            }
        } else {
            if (rawInBytes < static_cast<size_t>(n) * ch * sizeof(float)) return;
            const float* inPtr = reinterpret_cast<const float*>(rawInPtr);
            for (int c = 0; c < 4; ++c) inst.inF[c].resize(n);
            for (int c = 0; c < 2; ++c) inst.outF[c].resize(n);
            const bool isScJobF = (job.flags & remotejsfx::kFlagSidechain) != 0;
            const bool scMainMonoF = isScJobF && ((job.flags & remotejsfx::kFlagMainMono) != 0);
            const bool scChMonoF = isScJobF && ((job.flags & remotejsfx::kFlagSidechainMono) != 0);
            const uint16_t effChF = isScJobF ? 4 : ch;
            if (isScJobF && (scMainMonoF || scChMonoF) && ch >= 2) {
                for (uint32_t i = 0; i < n; ++i) {
                    const float* src = inPtr + i * ch;
                    size_t off = 0;
                    inst.inF[0][i] = src[off++];
                    inst.inF[1][i] = scMainMonoF ? inst.inF[0][i] : src[off++];
                    const float scL = (off < ch) ? src[off++] : 0.0f;
                    inst.inF[2][i] = scL;
                    inst.inF[3][i] = scChMonoF ? scL : ((off < ch) ? src[off] : scL);
                }
            } else {
                for (uint32_t i = 0; i < n; ++i) {
                    for (uint16_t c = 0; c < ch; ++c) inst.inF[c][i] = inPtr[i * ch + c];
                    for (uint16_t c = ch; c < 4; ++c) inst.inF[c][i] = inst.inF[c % ch][i];
                }
            }
            const bool isSandboxJob = (job.flags & remotejsfx::kFlagSandboxReverb) != 0;
            std::vector<remotejsfx::ChainSlotEntry> chainCopyF;
            {
                std::lock_guard<std::mutex> clk(gChainMutex);
                auto cit = gChainOrders.find(job.instanceId);
                if (cit != gChainOrders.end()) chainCopyF = cit->second;
            }
            if (!chainCopyF.empty()) {
                // v8.2: Run entire Rack chain sequentially in RAM (float32, 1x USB bandwidth)
                inst.outF[0] = inst.inF[0];
                inst.outF[1] = inst.inF[1];
                for (const auto& slot : chainCopyF) {
                    if ((slot.flags & remotejsfx::kChainFlagBypassed) != 0) continue;
                    if ((slot.flags & remotejsfx::kChainFlagSandbox) != 0) {
                        std::shared_ptr<remotejsfx::SandboxReverbEngine> eng;
                        {
                            std::lock_guard<std::mutex> slk(gSandboxMapMutex);
                            eng = getOrCreateSandboxPtrLocked(slot.instance_id);
                        }
                        eng->setEnabled(true);
                        eng->processStereo(inst.outF[0].data(), inst.outF[1].data(),
                                           inst.inF[0].data(), inst.inF[1].data(), static_cast<int>(n));
                        inst.outF[0].swap(inst.inF[0]);
                        inst.outF[1].swap(inst.inF[1]);
                    } else if (slot.instance_id == job.instanceId) {
                        if (inst.fx) {
                            const uint32_t procInChChainF = std::max<uint16_t>(effChF, 2);
                            const float* ins[4] = { inst.outF[0].data(), inst.outF[1].data(), inst.inF[2].data(), inst.inF[3].data() };
                            float* outs[2] = { inst.inF[0].data(), inst.inF[1].data() };
                            ysfx_process_float(inst.fx.get(), ins, outs, procInChChainF, 2, n);
                            inst.outF[0].swap(inst.inF[0]);
                            inst.outF[1].swap(inst.inF[1]);
                        }
                    } else {
                        std::shared_ptr<InstanceState> sub;
                        {
                            std::lock_guard<std::mutex> ml(gInstMutex);
                            auto sit = gInstances.find(slot.instance_id);
                            if (sit != gInstances.end()) sub = sit->second;
                        }
                        if (sub) {
                            std::lock_guard<std::mutex> slock(sub->mutex);
                            if (sub->fx) {
                                const uint32_t procInChSubF = std::max<uint16_t>(effChF, 2);
                                const float* ins[4] = { inst.outF[0].data(), inst.outF[1].data(), inst.inF[2].data(), inst.inF[3].data() };
                                float* outs[2] = { inst.inF[0].data(), inst.inF[1].data() };
                                ysfx_process_float(sub->fx.get(), ins, outs, procInChSubF, 2, n);
                                inst.outF[0].swap(inst.inF[0]);
                                inst.outF[1].swap(inst.inF[1]);
                            }
                        }
                    }
                }
            } else if (isSandboxJob) {
                std::shared_ptr<remotejsfx::SandboxReverbEngine> eng;
                {
                    std::lock_guard<std::mutex> slk(gSandboxMapMutex);
                    eng = getOrCreateSandboxPtrLocked(job.instanceId);
                }
                eng->setEnabled(true);
                eng->processStereo(inst.inF[0].data(), inst.inF[1].data(),
                                   inst.outF[0].data(), inst.outF[1].data(), static_cast<int>(n));
            } else if (inst.fx) {
                const float* ins[4] = { inst.inF[0].data(), inst.inF[1].data(), inst.inF[2].data(), inst.inF[3].data() };
                float* outs[2] = { inst.outF[0].data(), inst.outF[1].data() };
                const uint32_t procInChF = std::max<uint16_t>(effChF, 2);
                ysfx_process_float(inst.fx.get(), ins, outs, procInChF, 2, n);
            } else {
                inst.outF[0] = inst.inF[0];
                inst.outF[1] = inst.inF[1];
            }
            // Lossless mono return: exact bit-check outL==outR (never breaks stereo-widening plugins)
            bool outIsMono = (!isSandboxJob);
            if (outIsMono) {
                for (uint32_t i = 0; i < n; ++i) {
                    if (inst.outF[0][i] != inst.outF[1][i]) { outIsMono = false; break; }
                }
            }
            const uint16_t retCh = outIsMono ? 1 : 2;
            respPayload.resize(sizeof(remotejsfx::AudioPayloadHeader) + n * retCh * sizeof(float));
            auto* rhdr = reinterpret_cast<remotejsfx::AudioPayloadHeader*>(respPayload.data());
            *rhdr = *ahdr;
            rhdr->num_channels = retCh;
            float* outPtr = reinterpret_cast<float*>(respPayload.data() + sizeof(*rhdr));
            if (retCh == 1) {
                for (uint32_t i = 0; i < n; ++i)
                    outPtr[i] = inst.outF[0][i];
            } else {
                for (uint32_t i = 0; i < n; ++i) {
                    outPtr[i * 2] = inst.outF[0][i];
                    outPtr[i * 2 + 1] = inst.outF[1][i];
                }
            }
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    double procMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1.time_since_epoch()).count();
    gLastAudioMs.store(nowMs, std::memory_order_relaxed);

    double curSum = gWindowProcMsSum.load(std::memory_order_relaxed);
    while (!gWindowProcMsSum.compare_exchange_weak(curSum, curSum + procMs, std::memory_order_relaxed)) {}
    int64_t winStart = gWindowStartMs.load(std::memory_order_relaxed);
    if (winStart == 0) {
        gWindowStartMs.store(nowMs, std::memory_order_relaxed);
    } else if (nowMs - winStart >= 250) {
        if (gWindowStartMs.compare_exchange_strong(winStart, nowMs)) {
            double elapsedMs = static_cast<double>(nowMs - winStart);
            double totalMs = gWindowProcMsSum.exchange(0.0);
            int numCores = std::max(1, static_cast<int>(gBigCores.size() + gLittleCores.size()));
            double aggLoad = std::clamp((totalMs / (elapsedMs * numCores)) * 100.0, 0.0, 100.0);
            gCpuLoadPct.store(gCpuLoadPct.load() * 0.70 + aggLoad * 0.30);
        }
    }

    double prevMs = gLastLatencyMs.load();
    gLastLatencyMs.store(prevMs * 0.9 + procMs * 0.1);
    gJitterMs.store(gJitterMs.load() * 0.85 + std::abs(procMs - prevMs) * 0.15);
    gPhoneAi.recordJob(job.instanceId, procMs, ranOnBig, 42.67);
    gPacketsProcessed.fetch_add(1, std::memory_order_relaxed);

    auto* rhdrOut = reinterpret_cast<remotejsfx::AudioPayloadHeader*>(respPayload.data());
    rhdrOut->proc_ms_x100 = static_cast<uint16_t>(std::clamp(procMs * 100.0, 0.0, 65535.0));

    uint16_t rflags = isDouble ? remotejsfx::kFlagDoublePrecision : 0;
    if (!isDouble && respPayload.size() > sizeof(remotejsfx::AudioPayloadHeader) + 64) {
        const uint8_t* rawOut = respPayload.data() + sizeof(remotejsfx::AudioPayloadHeader);
        const size_t rawOutLen = respPayload.size() - sizeof(remotejsfx::AudioPayloadHeader);
        const float* outF = reinterpret_cast<const float*>(rawOut);
        bool encoded = false;
        if (isWv && remotejsfx::audio_codec::encodeWavPackLossless32f(outF, static_cast<int>(n), static_cast<int>(rhdrOut->num_channels), 48000, compOut)
            && compOut.size() < rawOutLen) {
            rflags |= remotejsfx::kFlagCodecWavPack;
            encoded = true;
        } else if (isOpus) {
            auto oc = getOpusCodec(job.instanceId);
            if (oc && oc->encode(outF, static_cast<int>(n), static_cast<int>(rhdrOut->num_channels), 48000, 320000, compOut)
                && compOut.size() < rawOutLen) {
                rflags |= remotejsfx::kFlagCodecOpus;
                encoded = true;
            }
        } else if (isComp && remotejsfx::codec::compressBitExact(rawOut, rawOutLen, sizeof(float), compOut)) {
            rflags |= remotejsfx::kFlagCompressed;
            encoded = true;
        }
        if (encoded) {
            packed.resize(sizeof(remotejsfx::AudioPayloadHeader) + compOut.size());
            std::memcpy(packed.data(), respPayload.data(), sizeof(remotejsfx::AudioPayloadHeader));
            std::memcpy(packed.data() + sizeof(remotejsfx::AudioPayloadHeader), compOut.data(), compOut.size());
            sendPacket(job.fd, remotejsfx::MsgType::AudioRes, rflags, job.instanceId,
                       packed.data(), static_cast<uint32_t>(packed.size()));
            return;
        }
    }
    sendPacket(job.fd, remotejsfx::MsgType::AudioRes, rflags, job.instanceId,
               respPayload.data(), static_cast<uint32_t>(respPayload.size()));
}

void workerLoop(bool isBig) {
    pinWorkerToPool(isBig);
    std::vector<uint8_t> respPayload, decompBuf, compOut, packed;
    auto& myMutex = isBig ? gBigQMutex : gLittleQMutex;
    auto& myCV    = isBig ? gBigQCV    : gLittleQCV;
    auto& myQ     = isBig ? gBigQueue  : gLittleQueue;
    auto& otMutex = isBig ? gLittleQMutex : gBigQMutex;
    auto& otQ     = isBig ? gLittleQueue  : gBigQueue;

    while (gRunning.load()) {
        DspJob job;
        bool gotJob = false;
        {
            std::unique_lock<std::mutex> lock(myMutex);
            if (!myQ.empty()) {
                job = std::move(myQ.front());
                myQ.pop_front();
                gotJob = true;
            }
        }
        if (!gotJob) {
            // Work-stealing: little cores help drain heavy big-core backlog immediately
            std::lock_guard<std::mutex> olock(otMutex);
            if (!otQ.empty()) {
                job = std::move(otQ.front());
                otQ.pop_front();
                gotJob = true;
            }
        }
        if (!gotJob) {
            std::unique_lock<std::mutex> lock(myMutex);
            myCV.wait_for(lock, std::chrono::milliseconds(5), [&] { return !gRunning.load() || !myQ.empty(); });
            if (!gRunning.load()) break;
            continue;
        }
        if (job.inst && job.fd >= 0) {
            processJob(job, isBig, respPayload, decompBuf, compOut, packed);
        }
    }
}

void startWorkerPool() {
    gWorkers.clear();
    int nBig = std::max(1, static_cast<int>(gBigCores.size()));
    int nLit = std::max(1, static_cast<int>(gLittleCores.size()));
    for (int i = 0; i < nBig; ++i) gWorkers.emplace_back(workerLoop, true);
    for (int i = 0; i < nLit; ++i) gWorkers.emplace_back(workerLoop, false);
    LOGI("Started fixed worker pool: %d big + %d little threads", nBig, nLit);
}

void stopWorkerPool() {
    gBigQCV.notify_all();
    gLittleQCV.notify_all();
    for (auto& t : gWorkers) if (t.joinable()) t.join();
    gWorkers.clear();
    { std::lock_guard<std::mutex> lock(gBigQMutex); gBigQueue.clear(); }
    { std::lock_guard<std::mutex> lock(gLittleQMutex); gLittleQueue.clear(); }
}

std::shared_ptr<InstanceState> getOrCreateInstance(uint32_t id) {
    std::lock_guard<std::mutex> lock(gInstMutex);
    auto it = gInstances.find(id);
    if (it != gInstances.end()) return it->second;
    auto inst = std::make_shared<InstanceState>();
    gInstances[id] = inst;
    return inst;
}

void handleMuxConnection(int fd) {
    // v6.1: Match worker thread priority so UI switches (e.g. WeChat) do not starve packet dispatch.
    setpriority(PRIO_PROCESS, 0, -16);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int bufSz = 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufSz, sizeof(bufSz));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufSz, sizeof(bufSz));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
    int kaIdle = 2;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &kaIdle, sizeof(kaIdle));
#endif
#ifdef TCP_KEEPINTVL
    int kaIntvl = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &kaIntvl, sizeof(kaIntvl));
#endif
#ifdef TCP_KEEPCNT
    int kaCnt = 3;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &kaCnt, sizeof(kaCnt));
#endif
    struct timeval rcvTo{};
    rcvTo.tv_sec = 5;
    rcvTo.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvTo, sizeof(rcvTo));
    struct timeval sndTo{};
    sndTo.tv_sec = 3;
    sndTo.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndTo, sizeof(sndTo));
    {
        std::lock_guard<std::mutex> flock(gClientFdMutex);
        gActiveClientFd.store(fd);
    }
    gActiveClients.fetch_add(1);

    std::vector<uint8_t> payload;
    while (gRunning.load()) {
        remotejsfx::PacketHeader hdr{};
        if (!readAll(fd, &hdr, sizeof(hdr))) break;
        if (hdr.magic != remotejsfx::kMagic) break;
        if (hdr.payload_len > 16 * 1024 * 1024) break;

        payload.resize(hdr.payload_len);
        if (hdr.payload_len > 0 && !readAll(fd, payload.data(), hdr.payload_len)) break;

        auto type = static_cast<remotejsfx::MsgType>(hdr.msg_type);
        if (type == remotejsfx::MsgType::LoadDepFile && payload.size() >= sizeof(remotejsfx::LoadDepFileHeader)) {
            auto* dh = reinterpret_cast<const remotejsfx::LoadDepFileHeader*>(payload.data());
            if (sizeof(*dh) + dh->rel_path_len + dh->data_len <= payload.size()) {
                std::string rel(reinterpret_cast<const char*>(payload.data() + sizeof(*dh)), dh->rel_path_len);
                std::replace(rel.begin(), rel.end(), '\\', '/');
                while (rel.rfind("./", 0) == 0) rel.erase(0, 2);
                std::string fullPath = gCacheDir + "/jsfx_cache/" + rel;
                auto slash = fullPath.find_last_of('/');
                if (slash != std::string::npos) ensureDirRecursive(fullPath.substr(0, slash));
                std::ofstream out(fullPath, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(payload.data() + sizeof(*dh) + dh->rel_path_len), dh->data_len);
                out.flush();
                out.close();
            }
        } else if (type == remotejsfx::MsgType::LoadScript && payload.size() >= sizeof(remotejsfx::LoadScriptPayloadHeader)) {
            auto inst = getOrCreateInstance(hdr.instance_id);
            auto* lhdr = reinterpret_cast<const remotejsfx::LoadScriptPayloadHeader*>(payload.data());
            std::string cacheRoot = gCacheDir + "/jsfx_cache";
            ensureDirRecursive(cacheRoot);
            std::string scriptPath = cacheRoot + "/inst_" + std::to_string(hdr.instance_id) + ".jsfx";
            std::ofstream out(scriptPath, std::ios::binary);
            out.write(reinterpret_cast<const char*>(payload.data() + sizeof(*lhdr)), payload.size() - sizeof(*lhdr));
            out.close();

            std::lock_guard<std::mutex> ilock(inst->mutex);
            bool hadFx = (inst->fx != nullptr);
            inst->sampleRate = lhdr->sample_rate > 0.0 ? lhdr->sample_rate : 48000.0;
            inst->blockSize = lhdr->block_size > 0 ? lhdr->block_size : 2048;
            inst->config.reset(ysfx_config_new());
            ysfx_register_builtin_audio_formats(inst->config.get());
            ysfx_guess_file_roots(inst->config.get(), scriptPath.c_str());
            inst->fx.reset(ysfx_new(inst->config.get()));
            ysfx_set_sample_rate(inst->fx.get(), inst->sampleRate);
            ysfx_set_block_size(inst->fx.get(), inst->blockSize);
            bool ok = false;
            if (ysfx_load_file(inst->fx.get(), scriptPath.c_str(), 0) &&
                ysfx_compile(inst->fx.get(), ysfx_compile_no_gfx | ysfx_compile_no_serialize)) {
                ysfx_init(inst->fx.get());
                ok = true;
                if (!hadFx) gActiveInstances.fetch_add(1);
                LOGI("Loaded JSFX inst=%u (active=%d)", hdr.instance_id, gActiveInstances.load());
            } else {
                LOGE("Failed to load/compile JSFX inst=%u path=%s", hdr.instance_id, scriptPath.c_str());
                inst->fx.reset();
                if (hadFx) gActiveInstances.fetch_sub(1);
            }
            sendPacket(fd, remotejsfx::MsgType::ScriptInfo, ok ? 1 : 0, hdr.instance_id, nullptr, 0);
        } else if (type == remotejsfx::MsgType::SetParam && payload.size() >= sizeof(remotejsfx::SetParamPayload)) {
            auto inst = getOrCreateInstance(hdr.instance_id);
            auto* p = reinterpret_cast<const remotejsfx::SetParamPayload*>(payload.data());
            std::lock_guard<std::mutex> ilock(inst->mutex);
            if (inst->fx) rjfxCallSliderSetValue(&ysfx_slider_set_value, inst->fx.get(), p->slider_index, p->value, true);
        } else if (type == remotejsfx::MsgType::Heartbeat) {
            decayIfIdle();
            remotejsfx::HeartbeatResPayload hb{};
            hb.cpu_load_pct = static_cast<float>(gCpuLoadPct.load());
            hb.jitter_ms = static_cast<float>(gJitterMs.load());
            hb.thermal_headroom = gThermalHeadroom.load();
            hb.big_cores = static_cast<uint8_t>(gBigCores.size());
            hb.little_cores = static_cast<uint8_t>(gLittleCores.size());
            hb.mem_pressure = static_cast<uint8_t>(gMemPressure.load());
            hb.crash_flag = static_cast<uint8_t>(gPrevCrashFlag.load());
            hb.last_exit_reason = static_cast<uint32_t>(gLastExitReason.load());
            hb.active_instances = static_cast<uint32_t>(gActiveInstances.load());
            {
                std::lock_guard<std::mutex> dlock(gDeviceIdMutex);
                std::strncpy(hb.device_id, gDeviceId.c_str(), sizeof(hb.device_id) - 1);
                hb.device_id[sizeof(hb.device_id) - 1] = '\0';
            }
            sendPacket(fd, remotejsfx::MsgType::HeartbeatRes, 0, 0, &hb, sizeof(hb));
            gPhoneAi.decayIfIdle(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            auto hs = gPhoneAi.buildHandshakePayload(hb.thermal_headroom, hb.mem_pressure);
            sendPacket(fd, remotejsfx::MsgType::AiHandshake, 0, 0, &hs, sizeof(hs));
        } else if (type == remotejsfx::MsgType::AiHandshake && payload.size() >= sizeof(remotejsfx::AiHandshakePayload)) {
            remotejsfx::AiHandshakePayload pcHs{};
            std::memcpy(&pcHs, payload.data(), sizeof(pcHs));
            if (pcHs.role == 1) gPhoneAi.applyPcPolicy(pcHs);
        } else if (type == remotejsfx::MsgType::ControlHint && payload.size() >= sizeof(remotejsfx::ControlHintPayload)) {
            auto* h = reinterpret_cast<const remotejsfx::ControlHintPayload*>(payload.data());
            gWantAdpf.store(h->adpf_enabled ? 1 : 0);
            gWantSustainedPerf.store(h->sustained_perf ? 1 : 0);
        } else if (type == remotejsfx::MsgType::OfflinePrepare) {
            // Purge stale queued jobs for this instance so block 0 starts clean
            auto purgeInst = [&](std::deque<DspJob>& q) {
                for (auto it = q.begin(); it != q.end(); ) {
                    if (it->instanceId == hdr.instance_id) it = q.erase(it);
                    else ++it;
                }
            };
            { std::lock_guard<std::mutex> lock(gBigQMutex); purgeInst(gBigQueue); }
            { std::lock_guard<std::mutex> lock(gLittleQMutex); purgeInst(gLittleQueue); }
            // Reset Sandbox Reverb residual tail if present
            {
                std::lock_guard<std::mutex> slk(gSandboxMapMutex);
                auto sit = gSandboxInstances.find(hdr.instance_id);
                if (sit != gSandboxInstances.end() && sit->second)
                    sit->second->resetState();
            }
            // Reset JSFX residual filter/delay state if present
            {
                auto inst = getOrCreateInstance(hdr.instance_id);
                std::lock_guard<std::mutex> ilock(inst->mutex);
                if (inst->fx) ysfx_init(inst->fx.get());
            }
            // v8.31: Warm up CPU governor at most once per offline session burst
            // (avoid blocking the reader thread for 18 x 90ms on multi-track export start).
            if ((hdr.flags & remotejsfx::kFlagHeavyCore) != 0) {
                static std::atomic<int64_t> gLastOfflineWarmupMs{0};
                const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                const int64_t prevMs = gLastOfflineWarmupMs.load(std::memory_order_relaxed);
                if (prevMs == 0 || (nowMs - prevMs) > 3000) {
                    gLastOfflineWarmupMs.store(nowMs, std::memory_order_relaxed);
                    const auto tEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(90);
                    volatile float acc = 0.1234f;
                    while (std::chrono::steady_clock::now() < tEnd) {
                        for (int k = 0; k < 2048; ++k)
                            acc = acc * 0.99991f + 0.00017f;
                    }
                    (void)acc;
                }
            }
            sendPacket(fd, remotejsfx::MsgType::OfflineReady, remotejsfx::kFlagOffline, hdr.instance_id, nullptr, 0);
        } else if (type == remotejsfx::MsgType::ChainOrder && payload.size() >= sizeof(remotejsfx::ChainOrderHeader)) {
            remotejsfx::ChainOrderHeader ch{};
            std::memcpy(&ch, payload.data(), sizeof(ch));
            const size_t maxEntries = std::min<size_t>(ch.slot_count, remotejsfx::kMaxRackSlots);
            const size_t avail = (payload.size() - sizeof(ch)) / sizeof(remotejsfx::ChainSlotEntry);
            const size_t nEntries = std::min(maxEntries, avail);
            std::vector<remotejsfx::ChainSlotEntry> list(nEntries);
            if (nEntries > 0)
                std::memcpy(list.data(), payload.data() + sizeof(ch), nEntries * sizeof(remotejsfx::ChainSlotEntry));
            {
                std::lock_guard<std::mutex> clk(gChainMutex);
                if (list.empty()) gChainOrders.erase(ch.head_instance_id);
                else gChainOrders[ch.head_instance_id] = std::move(list);
            }
        } else if (type == remotejsfx::MsgType::AudioReq && payload.size() >= sizeof(remotejsfx::AudioPayloadHeader)) {
            const bool isSandboxRev = (hdr.flags & remotejsfx::kFlagSandboxReverb) != 0;
            bool hasChain = false;
            {
                std::lock_guard<std::mutex> clk(gChainMutex);
                auto cit = gChainOrders.find(hdr.instance_id);
                hasChain = (cit != gChainOrders.end() && !cit->second.empty());
            }
            auto inst = getOrCreateInstance(hdr.instance_id);
            if (!isSandboxRev && !hasChain) {
                std::lock_guard<std::mutex> ilock(inst->mutex);
                if (!inst->fx) {
                    sendPacket(fd, remotejsfx::MsgType::ScriptInfo, 0, hdr.instance_id, nullptr, 0);
                    continue;
                }
            }
            DspJob job;
            job.fd = fd;
            job.instanceId = hdr.instance_id;
            job.flags = hdr.flags;
            job.inst = std::move(inst);
            job.payload = std::move(payload);

            const bool isOffReq = (hdr.flags & remotejsfx::kFlagOffline) != 0;
            const bool heavy = gPhoneAi.decidePoolForTrack(hdr.instance_id, (hdr.flags & remotejsfx::kFlagHeavyCore) != 0, isOffReq);
            auto pushSafe = [](std::deque<DspJob>& q, DspJob&& j) {
                const bool isOff = (j.flags & remotejsfx::kFlagOffline) != 0;
                if (!isOff && q.size() >= 48) {
                    for (auto it = q.begin(); it != q.end(); ++it) {
                        if ((it->flags & remotejsfx::kFlagOffline) == 0) { q.erase(it); break; }
                    }
                }
                q.push_back(std::move(j));
            };
            if (heavy) {
                size_t qLen = 0;
                { std::lock_guard<std::mutex> lock(gBigQMutex); pushSafe(gBigQueue, std::move(job)); qLen = gBigQueue.size(); }
                gBigQCV.notify_one();
                if (qLen >= 1) gLittleQCV.notify_one();
            } else {
                { std::lock_guard<std::mutex> lock(gLittleQMutex); pushSafe(gLittleQueue, std::move(job)); }
                gLittleQCV.notify_one();
            }
            payload = std::vector<uint8_t>();
        } else if (type == remotejsfx::MsgType::AudioBatch) {
            size_t off = 0;
            while (off + sizeof(remotejsfx::PacketHeader) <= payload.size()) {
                remotejsfx::PacketHeader sh{};
                std::memcpy(&sh, payload.data() + off, sizeof(sh));
                if (sh.magic != remotejsfx::kMagic || off + sizeof(sh) + sh.payload_len > payload.size())
                    break;
                if (static_cast<remotejsfx::MsgType>(sh.msg_type) == remotejsfx::MsgType::AudioReq &&
                    sh.payload_len >= sizeof(remotejsfx::AudioPayloadHeader)) {
                    const bool isSandboxRev = (sh.flags & remotejsfx::kFlagSandboxReverb) != 0;
                    auto inst = getOrCreateInstance(sh.instance_id);
                    bool hasFx = isSandboxRev;
                    if (!hasFx) {
                        std::lock_guard<std::mutex> clk(gChainMutex);
                        auto cit = gChainOrders.find(sh.instance_id);
                        hasFx = (cit != gChainOrders.end() && !cit->second.empty());
                    }
                    if (!hasFx) {
                        std::lock_guard<std::mutex> ilock(inst->mutex);
                        hasFx = (inst->fx != nullptr);
                    }
                    if (!hasFx) {
                        sendPacket(fd, remotejsfx::MsgType::ScriptInfo, 0, sh.instance_id, nullptr, 0);
                    } else {
                        DspJob job;
                        job.fd = fd;
                        job.instanceId = sh.instance_id;
                        job.flags = sh.flags;
                        job.inst = std::move(inst);
                        job.payload.assign(payload.data() + off + sizeof(sh),
                                           payload.data() + off + sizeof(sh) + sh.payload_len);
                        const bool isOffSub = (sh.flags & remotejsfx::kFlagOffline) != 0;
                        const bool heavy = gPhoneAi.decidePoolForTrack(sh.instance_id, (sh.flags & remotejsfx::kFlagHeavyCore) != 0, isOffSub);
                        auto pushBatchSafe = [](std::deque<DspJob>& q, DspJob&& j) {
                            const bool isOff = (j.flags & remotejsfx::kFlagOffline) != 0;
                            if (!isOff && q.size() >= 48) {
                                for (auto it = q.begin(); it != q.end(); ++it) {
                                    if ((it->flags & remotejsfx::kFlagOffline) == 0) { q.erase(it); break; }
                                }
                            }
                            q.push_back(std::move(j));
                        };
                        if (heavy) {
                            size_t qLen = 0;
                            { std::lock_guard<std::mutex> lock(gBigQMutex); pushBatchSafe(gBigQueue, std::move(job)); qLen = gBigQueue.size(); }
                            gBigQCV.notify_one();
                            if (qLen >= 1) gLittleQCV.notify_one();
                        } else {
                            { std::lock_guard<std::mutex> lock(gLittleQMutex); pushBatchSafe(gLittleQueue, std::move(job)); }
                            gLittleQCV.notify_one();
                        }
                    }
                }
                off += sizeof(sh) + sh.payload_len;
            }
        } else if (type == remotejsfx::MsgType::SandboxParams && payload.size() >= sizeof(remotejsfx::SandboxParamsPayload)) {
            remotejsfx::SandboxParamsPayload sp{};
            std::memcpy(&sp, payload.data(), sizeof(sp));
            remotejsfx::SandboxReverbEngine::Params rp;
            unpackSandboxPayload(sp, rp);
            {
                std::lock_guard<std::mutex> lk(gSandboxMapMutex);
                if (sp.enabled != 0) {
                    auto& eng = getOrCreateSandboxLocked(hdr.instance_id);
                    eng.setParams(rp);
                    eng.setEnabled(true);
                } else {
                    auto it = gSandboxInstances.find(hdr.instance_id);
                    if (it != gSandboxInstances.end() && it->second) {
                        it->second->setEnabled(false);
                    }
                }
            }
            {
                std::lock_guard<std::mutex> rl(gRemoteSandboxMutex);
                gRemoteSandboxParams = sp;
                gLastSandboxInstanceId.store(hdr.instance_id, std::memory_order_relaxed);
                gRemoteSandboxSeq.fetch_add(1, std::memory_order_release);
            }
        } else if (type == remotejsfx::MsgType::MeterFrame) {
            constexpr size_t kLegacyMeterSize = sizeof(remotejsfx::MeterFramePayload) - sizeof(float) * remotejsfx::kMeterSpectrumBands - 8;
            if (payload.size() >= kLegacyMeterSize) {
                std::lock_guard<std::mutex> mlock(gMeterMutex);
                std::memset(&gLastMeter, 0, sizeof(gLastMeter));
                const size_t copyLen = std::min(payload.size(), sizeof(remotejsfx::MeterFramePayload));
                std::memcpy(&gLastMeter, payload.data(), copyLen);
                gHasMeterFrame.store(true, std::memory_order_release);
                gLastMeterMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
            }
        } else if (type == remotejsfx::MsgType::MonitorAudio && payload.size() >= sizeof(remotejsfx::AudioPayloadHeader)) {
            auto* ah = reinterpret_cast<const remotejsfx::AudioPayloadHeader*>(payload.data());
            const uint8_t* ptr = payload.data() + sizeof(*ah);
            size_t len = payload.size() - sizeof(*ah);
            std::vector<uint8_t> dec;
            if ((hdr.flags & remotejsfx::kFlagCodecOpus) != 0) {
                if (!gMonitorOpusDec.decode(ptr, len, static_cast<int>(ah->num_samples), static_cast<int>(ah->num_channels), dec))
                    continue;
                ptr = dec.data();
                len = dec.size();
            }
            const size_t nFloats = len / sizeof(float);
            const float* fPtr = reinterpret_cast<const float*>(ptr);
            std::lock_guard<std::mutex> rlock(gMonitorMutex);
            constexpr size_t kMaxRing = 48000 * 2; // 1s stereo safety cap
            if (ah->num_channels == 1) {
                for (size_t i = 0; i < nFloats; ++i) {
                    const float s = std::isfinite(fPtr[i]) ? std::clamp(fPtr[i], -1.0f, 1.0f) : 0.0f;
                    gMonitorRing.push_back(s);
                    gMonitorRing.push_back(s);
                }
            } else {
                for (size_t i = 0; i < nFloats; ++i) {
                    const float s = std::isfinite(fPtr[i]) ? std::clamp(fPtr[i], -1.0f, 1.0f) : 0.0f;
                    gMonitorRing.push_back(s);
                }
            }
            while (gMonitorRing.size() > kMaxRing) gMonitorRing.pop_front();
        } else if (type == remotejsfx::MsgType::Unload) {
            { std::lock_guard<std::mutex> clk(gChainMutex); gChainOrders.erase(hdr.instance_id); }
            std::lock_guard<std::mutex> lock(gInstMutex);
            auto it = gInstances.find(hdr.instance_id);
            if (it != gInstances.end()) {
                std::lock_guard<std::mutex> ilock(it->second->mutex);
                if (it->second->fx) {
                    it->second->fx.reset();
                    gActiveInstances.fetch_sub(1);
                }
                gInstances.erase(it);
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(gInstMutex);
        gInstances.clear();
        gActiveInstances.store(0);
        { std::lock_guard<std::mutex> ol(gOpusInstMutex); gOpusInst.clear(); }
    }
    {
        std::lock_guard<std::mutex> flock(gClientFdMutex);
        gActiveClientFd.store(-1);
        close(fd);
    }
    gPhoneAi.onDisconnect();
    gActiveClients.fetch_sub(1);
}

void runDiscoveryBeacon(int tcpPort) {
    constexpr int kBeaconPort = 19877;
    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd < 0) {
        LOGE("UDP beacon socket failed: errno=%d", errno);
        return;
    }
    int yes = 1;
    setsockopt(ufd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    LOGI("UDP auto-discovery beacon started on port %d -> tcp %d", kBeaconPort, tcpPort);

    while (gRunning.load()) {
        std::string dev;
        {
            std::lock_guard<std::mutex> dlock(gDeviceIdMutex);
            dev = gDeviceId.empty() ? "Android" : gDeviceId;
        }
        std::string msg = "RJFX1:" + std::to_string(tcpPort) + ":" + dev;

        // 1) Limited broadcast
        sockaddr_in bcast{};
        bcast.sin_family = AF_INET;
        bcast.sin_port = htons(kBeaconPort);
        bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        sendto(ufd, msg.data(), msg.size(), 0, reinterpret_cast<sockaddr*>(&bcast), sizeof(bcast));

        // 2) Per-interface subnet broadcast (more reliable on Android Hotspot / HyperOS)
        ifaddrs* ifap = nullptr;
        if (getifaddrs(&ifap) == 0 && ifap) {
            for (ifaddrs* ifa = ifap; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
                if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) continue;
                if ((ifa->ifa_flags & IFF_BROADCAST) != 0 && ifa->ifa_broadaddr && ifa->ifa_broadaddr->sa_family == AF_INET) {
                    sockaddr_in dst = *reinterpret_cast<sockaddr_in*>(ifa->ifa_broadaddr);
                    dst.sin_port = htons(kBeaconPort);
                    sendto(ufd, msg.data(), msg.size(), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
                }
            }
            freeifaddrs(ifap);
        }

        for (int s = 0; s < 10 && gRunning.load(); ++s)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    close(ufd);
    LOGI("UDP auto-discovery beacon stopped");
}

} // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_DspForegroundService_startDspServer(JNIEnv* env, jobject, jint port, jstring cacheDir) {
    bool expected = false;
    if (!gServerBusy.compare_exchange_strong(expected, true)) {
        LOGI("startDspServer ignored: previous instance still shutting down");
        return;
    }
    const char* cdir = env->GetStringUTFChars(cacheDir, nullptr);
    gCacheDir = cdir ? cdir : "";
    env->ReleaseStringUTFChars(cacheDir, cdir);

    detectCpuTopology();

    int listenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd < 0) { gServerBusy.store(false); return; }

    int opt = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));

    if (bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(listenFd);
        gServerBusy.store(false);
        return;
    }
    listen(listenFd, 16);

    gServerGen.fetch_add(1);
    gListenFd.store(listenFd);
    gRunning.store(true);
    startWorkerPool();
    std::thread beaconThread(runDiscoveryBeacon, static_cast<int>(port));
    LOGI("RemoteJSFX v5.8 Multiplexed DSP Server listening on %d (+UDP beacon 19877)", port);

    while (gRunning.load()) {
        int clientFd = accept(listenFd, nullptr, nullptr);
        if (clientFd < 0) {
            if (!gRunning.load()) break;
            continue;
        }
        handleMuxConnection(clientFd);
    }

    gRunning.store(false);
    if (beaconThread.joinable()) beaconThread.join();
    stopWorkerPool();
    int lfd = gListenFd.exchange(-1);
    if (lfd >= 0) close(lfd);
    gServerBusy.store(false);
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_DspForegroundService_stopDspServer(JNIEnv*, jobject) {
    const uint64_t stopGen = gServerGen.load();
    bool sentOffline = false;
    {
        std::lock_guard<std::mutex> flock(gClientFdMutex);
        int cfd = gActiveClientFd.load();
        if (cfd >= 0) {
            sentOffline = sendPacket(cfd, remotejsfx::MsgType::GoingOffline, 0, 0, nullptr, 0);
        }
    }
    // Keep workers alive for 250ms so PC can pre-warm local ysfx & crossfade cleanly (zero glitch)
    if (sentOffline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    if (gServerGen.load() != stopGen) return;

    gRunning.store(false);
    int lfd = gListenFd.exchange(-1);
    if (lfd >= 0) {
        shutdown(lfd, SHUT_RDWR);
        close(lfd);
    }
    {
        std::lock_guard<std::mutex> flock(gClientFdMutex);
        int cfd = gActiveClientFd.load();
        if (cfd >= 0) shutdown(cfd, SHUT_RDWR);
    }
    gBigQCV.notify_all();
    gLittleQCV.notify_all();
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_updateSystemTelemetry(
    JNIEnv* env, jobject, jfloat thermalHeadroom, jint memPressure, jint prevCrash, jint exitReason, jstring devId) {
    gThermalHeadroom.store(std::isfinite(thermalHeadroom) ? thermalHeadroom : 0.0f);
    gMemPressure.store(memPressure);
    gPrevCrashFlag.store(prevCrash);
    gLastExitReason.store(exitReason);
    if (devId) {
        const char* s = env->GetStringUTFChars(devId, nullptr);
        if (s && s[0]) {
            std::lock_guard<std::mutex> dlock(gDeviceIdMutex);
            gDeviceId = s;
        }
        env->ReleaseStringUTFChars(devId, s);
    }
}

extern "C" JNIEXPORT jdoubleArray JNICALL
Java_com_remotejsfx_dsp_MainActivity_getDspStats(JNIEnv* env, jobject) {
    decayIfIdle();
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const bool sbFresh = (nowMs - gLastSandboxDspMs.load() < 1200);
    const double sbLoad = sbFresh ? gSandboxCpuLoadPct.load() : 0.0;
    const double sbLat  = sbFresh ? gSandboxLatencyMs.load() : 0.0;
    double vals[9] = {
        gRunning.load() ? 1.0 : 0.0,
        gActiveClients.load() > 0 ? 1.0 : 0.0,
        std::min(100.0, gCpuLoadPct.load() + sbLoad),
        std::max(gLastLatencyMs.load(), sbLat),
        static_cast<double>(gActiveInstances.load()),
        static_cast<double>(gPacketsProcessed.load()),
        static_cast<double>(gBigCores.size()),
        static_cast<double>(gLittleCores.size()),
        gWantSustainedPerf.load() ? 1.0 : 0.0
    };
    jdoubleArray arr = env->NewDoubleArray(9);
    env->SetDoubleArrayRegion(arr, 0, 9, vals);
    return arr;
}

extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_remotejsfx_dsp_MainActivity_getMeterFrame(JNIEnv* env, jobject) {
    if (!gHasMeterFrame.load(std::memory_order_acquire)) return nullptr;
    if (gActiveClients.load(std::memory_order_relaxed) <= 0) return nullptr;
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t lastMs = gLastMeterMs.load(std::memory_order_relaxed);
    if (lastMs <= 0 || nowMs - lastMs > 500) return nullptr;
    remotejsfx::MeterFramePayload mf{};
    {
        std::lock_guard<std::mutex> mlock(gMeterMutex);
        mf = gLastMeter;
    }
    constexpr int kBaseLen = 12 + remotejsfx::kMeterSpectrumBands * 2 + remotejsfx::kMeterPhaseBins;
    constexpr int kOutLen = kBaseLen + 2 + remotejsfx::kMeterSpectrumBands + 1;
    float out[kOutLen];
    out[0]  = mf.momentary_lufs;
    out[1]  = mf.short_term_lufs;
    out[2]  = mf.integrated_lufs;
    out[3]  = mf.lra_lu;
    out[4]  = mf.true_peak_l_db;
    out[5]  = mf.true_peak_r_db;
    out[6]  = mf.rms_l_db;
    out[7]  = mf.rms_r_db;
    out[8]  = mf.rms_m_db;
    out[9]  = mf.phase_corr;
    out[10] = mf.stereo_width;
    out[11] = (mf.flags & 1u) ? 1.0f : 0.0f;
    for (int i = 0; i < remotejsfx::kMeterSpectrumBands; ++i) {
        out[12 + i] = mf.spectrum_avg[i];
        out[12 + remotejsfx::kMeterSpectrumBands + i] = mf.spectrum_max[i];
    }
    for (int i = 0; i < remotejsfx::kMeterPhaseBins; ++i) {
        out[12 + remotejsfx::kMeterSpectrumBands * 2 + i] = mf.phase_bins[i];
    }
    out[kBaseLen]     = mf.vocal_delta_db;
    out[kBaseLen + 1] = (mf.flags & 2u) ? (mf.vocal_active ? 2.0f : 1.0f) : 0.0f;
    for (int i = 0; i < remotejsfx::kMeterSpectrumBands; ++i) {
        out[kBaseLen + 2 + i] = mf.phase_lr_db[i];
    }
    out[kOutLen - 1] = (mf.flags & 4u) ? 1.0f : 0.0f;
    jfloatArray arr = env->NewFloatArray(kOutLen);
    env->SetFloatArrayRegion(arr, 0, kOutLen, out);
    return arr;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_remotejsfx_dsp_MainActivity_pullMonitorAudio(JNIEnv* env, jobject, jfloatArray dst) {
    const jsize cap = env->GetArrayLength(dst);
    if (cap <= 0) return 0;
    std::vector<float> tmp;
    {
        std::lock_guard<std::mutex> rlock(gMonitorMutex);
        const size_t n = std::min<size_t>(static_cast<size_t>(cap), gMonitorRing.size());
        if (n == 0) return 0;
        tmp.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            tmp.push_back(gMonitorRing.front());
            gMonitorRing.pop_front();
        }
    }
    env->SetFloatArrayRegion(dst, 0, static_cast<jsize>(tmp.size()), tmp.data());
    return static_cast<jint>(tmp.size());
}

// --- Standalone Optional Paid Module: 2.5D Indoor Acoustic Sandbox Reverb (Phase 1) ---


extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxSetEnabled(JNIEnv*, jobject, jboolean enabled) {
    std::lock_guard<std::mutex> lk(gSandboxMapMutex);
    getOrCreateSandboxLocked(0).setEnabled(enabled == JNI_TRUE);
}

static void syncLocalSandboxToActiveAndPc(const std::function<void(remotejsfx::SandboxParamsPayload&)>& mutate) {
    remotejsfx::SandboxParamsPayload sp{};
    {
        std::lock_guard<std::mutex> rl(gRemoteSandboxMutex);
        mutate(gRemoteSandboxParams);
        gRemoteSandboxParams.enabled = 1;
        sp = gRemoteSandboxParams;
    }
    // Apply immediately to active PC reverb instance(s) on phone so audio responds live!
    {
        remotejsfx::SandboxReverbEngine::Params rp;
        unpackSandboxPayload(sp, rp);
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        for (auto& kv : gSandboxInstances) {
            if (kv.first != 0 && kv.second) kv.second->setParams(rp);
        }
    }
    // Push back to PC over active USB/AOA/TCP socket so PC UI mirrors phone live!
    {
        std::lock_guard<std::mutex> flock(gClientFdMutex);
        int cfd = gActiveClientFd.load();
        if (cfd >= 0) {
            const uint32_t iid = gLastSandboxInstanceId.load(std::memory_order_relaxed);
            sendPacket(cfd, remotejsfx::MsgType::SandboxParams, remotejsfx::kFlagSandboxReverb, iid, &sp, sizeof(sp));
        }
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxSetParams(JNIEnv* env, jobject, jfloatArray params) {
    if (!params) return;
    const jsize n = env->GetArrayLength(params);
    if (n < 16) return;
    const int count = std::min(static_cast<int>(n), 17);
    float tmp[17]{};
    env->GetFloatArrayRegion(params, 0, count, tmp);
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        getOrCreateSandboxLocked(0).setGeometryAndMix(tmp, count);
    }
    syncLocalSandboxToActiveAndPc([&tmp, count](remotejsfx::SandboxParamsPayload& sp) {
        sp.width = tmp[0]; sp.depth = tmp[1]; sp.height = tmp[2];
        sp.src_x = tmp[3]; sp.src_z = tmp[4]; sp.src_y = tmp[5]; sp.src_width = tmp[6];
        sp.mic_x = tmp[7]; sp.mic_z = tmp[8]; sp.mic_y = tmp[9]; sp.mic_yaw = tmp[10];
        sp.clutter = tmp[11]; sp.wet = tmp[12]; sp.dry = tmp[13];
        sp.source_mode = static_cast<uint8_t>(tmp[14] + 0.5f);
        sp.mic_mode    = static_cast<uint8_t>(tmp[15] + 0.5f);
        if (count >= 17) sp.src_yaw = tmp[16];
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxSetMaterials(
    JNIEnv*, jobject, jint wallMat, jint floorMat, jint ceilMat, jint ceilShape) {
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        getOrCreateSandboxLocked(0).setMaterials(wallMat, floorMat, ceilMat, ceilShape);
    }
    syncLocalSandboxToActiveAndPc([wallMat, floorMat, ceilMat, ceilShape](remotejsfx::SandboxParamsPayload& sp) {
        sp.wall_mat   = static_cast<uint8_t>(std::clamp(wallMat, 0, 6));
        sp.floor_mat  = static_cast<uint8_t>(std::clamp(floorMat, 0, 6));
        sp.ceil_mat   = static_cast<uint8_t>(std::clamp(ceilMat, 0, 6));
        sp.ceil_shape = static_cast<uint8_t>(std::clamp(ceilShape, 0, 2));
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxSetQualityMode(JNIEnv*, jobject, jint /*qualityMode*/) {
    const int qm = 1; // Ultra-only (ECO removed)
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        getOrCreateSandboxLocked(0).setQualityMode(qm);
    }
    __android_log_print(ANDROID_LOG_INFO, "RemoteJSFX", "[SBX_QUALITY] mode=%d", qm);
    syncLocalSandboxToActiveAndPc([qm](remotejsfx::SandboxParamsPayload& sp) {
        sp.quality_mode = static_cast<uint8_t>(qm);
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxSetPolygon(
    JNIEnv* env, jobject, jfloatArray xs, jfloatArray zs) {
    if (!xs || !zs) return;
    const jsize nx = env->GetArrayLength(xs);
    const jsize nz = env->GetArrayLength(zs);
    const int n = std::min({ static_cast<int>(nx), static_cast<int>(nz), remotejsfx::SandboxReverbEngine::kMaxPolyVerts });
    if (n < 3) return;
    float tmpX[remotejsfx::SandboxReverbEngine::kMaxPolyVerts]{};
    float tmpZ[remotejsfx::SandboxReverbEngine::kMaxPolyVerts]{};
    env->GetFloatArrayRegion(xs, 0, n, tmpX);
    env->GetFloatArrayRegion(zs, 0, n, tmpZ);
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        getOrCreateSandboxLocked(0).setPolygon(tmpX, tmpZ, n);
    }
    syncLocalSandboxToActiveAndPc([&tmpX, &tmpZ, n](remotejsfx::SandboxParamsPayload& sp) {
        sp.poly_count = static_cast<uint8_t>(n);
        for (int i = 0; i < n; ++i) {
            sp.poly_x[i] = std::clamp(tmpX[i], -0.45f, 1.45f);
            sp.poly_z[i] = std::clamp(tmpZ[i], -0.45f, 1.45f);
        }
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxSetWallMaterials(
    JNIEnv* env, jobject, jintArray mats) {
    if (!mats) return;
    const int n = std::min(static_cast<int>(env->GetArrayLength(mats)), remotejsfx::SandboxReverbEngine::kMaxPolyVerts);
    if (n <= 0) return;
    jint tmp[remotejsfx::SandboxReverbEngine::kMaxPolyVerts]{};
    uint8_t u8[remotejsfx::SandboxReverbEngine::kMaxPolyVerts]{};
    env->GetIntArrayRegion(mats, 0, n, tmp);
    for (int i = 0; i < n; ++i) {
        u8[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(tmp[i]), 0, remotejsfx::SandboxReverbEngine::kMaxMaterials - 1));
    }
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        getOrCreateSandboxLocked(0).setWallMaterials(u8, n);
    }
    syncLocalSandboxToActiveAndPc([&u8, n](remotejsfx::SandboxParamsPayload& sp) {
        for (int i = 0; i < n; ++i) sp.wall_mats[i] = u8[i];
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxSetOpenings(
    JNIEnv* env, jobject, jint count,
    jintArray walls, jintArray types, jintArray curtains,
    jfloatArray t0s, jfloatArray t1s, jfloatArray opens) {
    const int n = (walls && types && curtains && t0s && t1s && opens)
        ? std::clamp(static_cast<int>(count), 0, remotejsfx::SandboxReverbEngine::kMaxOpenings)
        : 0;
    remotejsfx::SandboxReverbEngine::Params::OpeningSpec ops[remotejsfx::SandboxReverbEngine::kMaxOpenings]{};
    if (n > 0) {
        jint wArr[8]{}, tyArr[8]{}, cArr[8]{};
        jfloat t0Arr[8]{}, t1Arr[8]{}, opArr[8]{};
        env->GetIntArrayRegion(walls, 0, n, wArr);
        env->GetIntArrayRegion(types, 0, n, tyArr);
        env->GetIntArrayRegion(curtains, 0, n, cArr);
        env->GetFloatArrayRegion(t0s, 0, n, t0Arr);
        env->GetFloatArrayRegion(t1s, 0, n, t1Arr);
        env->GetFloatArrayRegion(opens, 0, n, opArr);
        for (int i = 0; i < n; ++i) {
            ops[i].wallIdx = static_cast<uint8_t>(std::clamp(static_cast<int>(wArr[i]), 0, 15));
            ops[i].type = static_cast<uint8_t>(std::clamp(static_cast<int>(tyArr[i]), 0, 2));
            ops[i].curtain = static_cast<uint8_t>(std::clamp(static_cast<int>(cArr[i]), 0, 2));
            ops[i].t0 = std::clamp(t0Arr[i], 0.0f, 0.95f);
            ops[i].t1 = std::clamp(t1Arr[i], ops[i].t0 + 0.05f, 1.0f);
            ops[i].openRatio = std::clamp(opArr[i], 0.0f, 1.0f);
        }
    }
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        getOrCreateSandboxLocked(0).setOpenings(ops, n);
    }
    __android_log_print(ANDROID_LOG_INFO, "RemoteJSFX", "[SBX_OPENINGS] count=%d", n);
    syncLocalSandboxToActiveAndPc([&ops, n](remotejsfx::SandboxParamsPayload& sp) {
        sp.opening_count = static_cast<uint8_t>(n);
        for (int i = 0; i < n; ++i) {
            sp.opening_wall[i] = ops[i].wallIdx;
            sp.opening_type[i] = ops[i].type;
            sp.opening_curtain[i] = ops[i].curtain;
            sp.opening_t0[i] = ops[i].t0;
            sp.opening_t1[i] = ops[i].t1;
            sp.opening_open[i] = ops[i].openRatio;
        }
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxSetObstacles(
    JNIEnv* env, jobject, jint count,
    jintArray shapes, jintArray mats,
    jfloatArray xs, jfloatArray zs, jfloatArray rxs, jfloatArray rzs, jfloatArray angles) {
    const int n = (shapes && mats && xs && zs && rxs && rzs && angles)
        ? std::clamp(static_cast<int>(count), 0, remotejsfx::SandboxReverbEngine::kMaxObstacles)
        : 0;
    remotejsfx::SandboxReverbEngine::Params::ObstacleSpec obs[remotejsfx::SandboxReverbEngine::kMaxObstacles]{};
    uint8_t rawMats[remotejsfx::SandboxReverbEngine::kMaxObstacles]{};
    if (n > 0) {
        jint shArr[12]{}, mArr[12]{};
        jfloat xArr[12]{}, zArr[12]{}, rxArr[12]{}, rzArr[12]{}, aArr[12]{};
        env->GetIntArrayRegion(shapes, 0, n, shArr);
        env->GetIntArrayRegion(mats, 0, n, mArr);
        env->GetFloatArrayRegion(xs, 0, n, xArr);
        env->GetFloatArrayRegion(zs, 0, n, zArr);
        env->GetFloatArrayRegion(rxs, 0, n, rxArr);
        env->GetFloatArrayRegion(rzs, 0, n, rzArr);
        env->GetFloatArrayRegion(angles, 0, n, aArr);
        for (int i = 0; i < n; ++i) {
            obs[i].shape = static_cast<uint8_t>(std::clamp(static_cast<int>(shArr[i]), 0, 2));
            const int rm = static_cast<int>(mArr[i]);
            rawMats[i] = static_cast<uint8_t>(rm & 0xFF);
            obs[i].mat = static_cast<uint8_t>(std::clamp(rm & 0x0F, 0, remotejsfx::SandboxReverbEngine::kMaxMaterials - 1));
            obs[i].hasClutter = (rm & 0x40) != 0;
            obs[i].isCeil = (rm & 0x80) != 0;
            obs[i].x = std::clamp(xArr[i], -20.0f, 100.0f);
            obs[i].z = std::clamp(zArr[i], -20.0f, 100.0f);
            obs[i].rx = std::clamp(rxArr[i], 0.04f, 20.0f);
            obs[i].rz = std::clamp(rzArr[i], 0.04f, 20.0f);
            obs[i].angle = aArr[i];
        }
    }
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        getOrCreateSandboxLocked(0).setCustomObstacles(obs, n);
    }
    __android_log_print(ANDROID_LOG_INFO, "RemoteJSFX", "[SBX_OBS] count=%d", n);
    syncLocalSandboxToActiveAndPc([&obs, &rawMats, n](remotejsfx::SandboxParamsPayload& sp) {
        sp.obs_count = static_cast<uint8_t>(n);
        for (int i = 0; i < n; ++i) {
            sp.obs_shape[i] = obs[i].shape;
            sp.obs_mat[i] = rawMats[i];
            sp.obs_x[i] = obs[i].x;
            sp.obs_z[i] = obs[i].z;
            sp.obs_rx[i] = obs[i].rx;
            sp.obs_rz[i] = obs[i].rz;
            sp.obs_angle[i] = obs[i].angle;
        }
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxTriggerTest(JNIEnv*, jobject, jint exciterType) {
    std::lock_guard<std::mutex> lk(gSandboxMapMutex);
    auto& eng = getOrCreateSandboxLocked(0);
    eng.setEnabled(true);
    eng.triggerTest(exciterType);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxPullAudio(JNIEnv* env, jobject, jfloatArray dst) {
    if (!dst) return 0;
    const jsize cap = env->GetArrayLength(dst);
    const int numFrames = cap / 2;
    if (numFrames <= 0) return 0;
    std::vector<float> tmp(static_cast<size_t>(numFrames) * 2, 0.0f);
    int produced = 0;
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        auto it = gSandboxInstances.find(0);
        if (it != gSandboxInstances.end() && it->second) {
            const auto t0 = std::chrono::steady_clock::now();
            produced = it->second->renderAuditionInterleaved(tmp.data(), numFrames);
            const auto t1 = std::chrono::steady_clock::now();
            if (produced > 0) {
                const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                const double budgetMs = (static_cast<double>(numFrames) / 48000.0) * 1000.0;
                const double pct = std::min(100.0, (ms / std::max(0.5, budgetMs)) * 100.0);
                gSandboxLatencyMs.store(gSandboxLatencyMs.load() * 0.70 + ms * 0.30);
                gSandboxCpuLoadPct.store(gSandboxCpuLoadPct.load() * 0.70 + pct * 0.30);
                gLastSandboxDspMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                    t1.time_since_epoch()).count());
            }
        }
    }
    if (produced > 0) {
        env->SetFloatArrayRegion(dst, 0, produced, tmp.data());
    }
    return produced;
}

extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxGetMetrics(JNIEnv* env, jobject) {
    remotejsfx::SandboxReverbEngine::Metrics m{};
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        m = getOrCreateSandboxLocked(0).getMetrics();
    }
    float out[6] = {
        m.volumeM3, m.rt60LowS, m.rt60HighS,
        m.directDelayMs, m.firstErDelayMs, m.meanFreePathM
    };
    jfloatArray arr = env->NewFloatArray(6);
    env->SetFloatArrayRegion(arr, 0, 6, out);
    return arr;
}

extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxGetGpuStatus(JNIEnv* env, jobject) {
    bool usedGpu = false;
    int rayCount = 0;
    float gpuMs = 0.0f;
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        const uint32_t lastId = gLastSandboxInstanceId.load(std::memory_order_relaxed);
        auto it = (lastId != 0) ? gSandboxInstances.find(lastId) : gSandboxInstances.end();
        if (it != gSandboxInstances.end() && it->second) {
            it->second->getGpuTelemetry(usedGpu, rayCount, gpuMs);
        } else {
            getOrCreateSandboxLocked(0).getGpuTelemetry(usedGpu, rayCount, gpuMs);
        }
    }
    float out[3] = { usedGpu ? 1.0f : 0.0f, static_cast<float>(rayCount), gpuMs };
    jfloatArray arr = env->NewFloatArray(3);
    env->SetFloatArrayRegion(arr, 0, 3, out);
    return arr;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxGetGpuDetail(JNIEnv* env, jobject) {
    std::string st = "idle";
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        const uint32_t lastId = gLastSandboxInstanceId.load(std::memory_order_relaxed);
        auto it = (lastId != 0) ? gSandboxInstances.find(lastId) : gSandboxInstances.end();
        if (it != gSandboxInstances.end() && it->second) {
            st = it->second->getGpuStatusText();
        } else {
            st = getOrCreateSandboxLocked(0).getGpuStatusText();
        }
    }
    return env->NewStringUTF(st.c_str());
}

extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxPollRemoteParams(JNIEnv* env, jobject, jlong lastSeq) {
    const int64_t curSeq = gRemoteSandboxSeq.load(std::memory_order_acquire);
    if (curSeq <= lastSeq) return nullptr;
    remotejsfx::SandboxParamsPayload sp{};
    {
        std::lock_guard<std::mutex> rl(gRemoteSandboxMutex);
        sp = gRemoteSandboxParams;
    }
    float out[55]{};
    out[0]  = static_cast<float>(curSeq);
    out[1]  = sp.width;  out[2]  = sp.depth;  out[3]  = sp.height;
    out[4]  = sp.src_x;  out[5]  = sp.src_z;  out[6]  = sp.src_y;  out[7]  = sp.src_width;
    out[8]  = sp.mic_x;  out[9]  = sp.mic_z;  out[10] = sp.mic_y;  out[11] = sp.mic_yaw;
    out[12] = sp.clutter; out[13] = sp.wet;   out[14] = sp.dry;
    out[15] = static_cast<float>(sp.source_mode);
    out[16] = static_cast<float>(sp.mic_mode);
    out[17] = static_cast<float>(sp.wall_mat);
    out[18] = static_cast<float>(sp.floor_mat);
    out[19] = static_cast<float>(sp.ceil_mat);
    out[20] = static_cast<float>(sp.ceil_shape);
    out[21] = static_cast<float>(sp.poly_count);
    for (int i = 0; i < 16; ++i) {
        out[22 + i] = sp.poly_x[i];
        out[38 + i] = sp.poly_z[i];
    }
    out[54] = sp.src_yaw;
    jfloatArray arr = env->NewFloatArray(55);
    env->SetFloatArrayRegion(arr, 0, 55, out);
    return arr;
}

extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_remotejsfx_dsp_MainActivity_sandboxTakeAudioLevels(JNIEnv* env, jobject) {
    float maxL = 0.0f, maxR = 0.0f;
    {
        std::lock_guard<std::mutex> lk(gSandboxMapMutex);
        for (auto& kv : gSandboxInstances) {
            if (!kv.second) continue;
            float l = 0.0f, r = 0.0f;
            kv.second->takeAudioEnvelopes(l, r);
            if (l > maxL) maxL = l;
            if (r > maxR) maxR = r;
        }
    }
    float out[2] = { maxL, maxR };
    jfloatArray arr = env->NewFloatArray(2);
    env->SetFloatArrayRegion(arr, 0, 2, out);
    return arr;
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_setPowerStatus(JNIEnv*, jobject, jboolean adpfActive, jboolean batteryExempt) {
    gPhoneAi.setPowerStatus(adpfActive == JNI_TRUE, batteryExempt == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_remotejsfx_dsp_MainActivity_setRemoteMonitorEnabled(JNIEnv*, jobject, jboolean enabled) {
    uint8_t val = enabled ? 1 : 0;
    std::lock_guard<std::mutex> flock(gClientFdMutex);
    int cfd = gActiveClientFd.load();
    if (cfd >= 0) {
        sendPacket(cfd, remotejsfx::MsgType::MonitorCtrl, 0, 0, &val, 1);
    }
}
