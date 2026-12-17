#include "PluginProcessor.h"
#include "PluginEditor.h"
#include <cmath>
#include <csignal>
#include <cstring>

static std::atomic<uint32_t> gNextInstanceId{ 1 };
std::atomic<bool> RemoteJSFXProcessor::gGlobalExportLock{ false };

RemoteJSFXProcessor::RemoteJSFXProcessor()
    : AudioProcessor(BusesProperties()
        .withInput("Input", juce::AudioChannelSet::stereo(), true)
        .withInput("Sidechain", juce::AudioChannelSet::stereo(), false)
        .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      Thread("RemoteJSFXNet"),
      apvts(*this, nullptr, "PARAMS", createParameterLayout()),
      instanceId_(gNextInstanceId.fetch_add(1))
{
#if !JUCE_WINDOWS
    std::signal(SIGPIPE, SIG_IGN);
#endif

    for (int i = 0; i < kMaxSliders; ++i)
    {
        pendingParamValues_[static_cast<size_t>(i)].store(0.5f);
        pendingParamDirty_[static_cast<size_t>(i)].store(false);
        localParamDirty_[static_cast<size_t>(i)].store(false);
        apvts.addParameterListener("slider_" + juce::String(i), this);
    }

    for (int i = 0; i < kRingCapacity; ++i)
    {
        txSlots_[static_cast<size_t>(i)].interleavedD.resize(4096 * kMaxChannels, 0.0);
        txSlots_[static_cast<size_t>(i)].interleavedF.resize(4096 * kMaxChannels, 0.0f);
        rxSlots_[static_cast<size_t>(i)].interleavedD.resize(4096 * kMaxChannels, 0.0);
        rxSlots_[static_cast<size_t>(i)].interleavedF.resize(4096 * kMaxChannels, 0.0f);
    }
    for (int i = 0; i < kGfxFifoCapacity; ++i)
        gfxSlots_[static_cast<size_t>(i)].interleavedF.resize(4096 * 2, 0.0f);

    for (int ch = 0; ch < kMaxChannels; ++ch)
    {
        localDelayBuf_[static_cast<size_t>(ch)].resize(16384, 0.0);
        localInD_[static_cast<size_t>(ch)].resize(4096, 0.0);
        localOutD_[static_cast<size_t>(ch)].resize(4096, 0.0);
    }
    scratchD_.resize(4096 * kMaxChannels, 0.0);
    scratchF_.resize(4096 * kMaxChannels, 0.0f);
    remoteOutD_.resize(4096 * kMaxChannels, 0.0);

    startThread(juce::Thread::Priority::high);
}

RemoteJSFXProcessor::~RemoteJSFXProcessor()
{
    signalThreadShouldExit();
    notify();
    stopThread(1000);
}

bool RemoteJSFXProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
        return false;
    if (layouts.getMainInputChannelSet() != juce::AudioChannelSet::stereo())
        return false;
    if (layouts.inputBuses.size() > 1)
    {
        auto sc = layouts.inputBuses[1];
        if (!sc.isDisabled() && sc != juce::AudioChannelSet::stereo())
            return false;
    }
    return true;
}

juce::AudioProcessorValueTreeState::ParameterLayout RemoteJSFXProcessor::createParameterLayout()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;
    for (int i = 0; i < kMaxSliders; ++i)
    {
        auto id = "slider_" + juce::String(i);
        auto name = "Slider " + juce::String(i + 1);
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            id, name, juce::NormalisableRange<float>(0.0f, 1.0f), 0.5f));
    }
    return { params.begin(), params.end() };
}

void RemoteJSFXProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    currentSampleRate_.store(sampleRate);
    currentBlockSize_.store(samplesPerBlock);

    const size_t needed = static_cast<size_t>(juce::jmax(4096, samplesPerBlock) * kMaxChannels);
    for (int i = 0; i < kRingCapacity; ++i)
    {
        if (txSlots_[static_cast<size_t>(i)].interleavedD.size() < needed)
            txSlots_[static_cast<size_t>(i)].interleavedD.resize(needed, 0.0);
        if (txSlots_[static_cast<size_t>(i)].interleavedF.size() < needed)
            txSlots_[static_cast<size_t>(i)].interleavedF.resize(needed, 0.0f);
        if (rxSlots_[static_cast<size_t>(i)].interleavedD.size() < needed)
            rxSlots_[static_cast<size_t>(i)].interleavedD.resize(needed, 0.0);
        if (rxSlots_[static_cast<size_t>(i)].interleavedF.size() < needed)
            rxSlots_[static_cast<size_t>(i)].interleavedF.resize(needed, 0.0f);
    }
    for (int i = 0; i < kGfxFifoCapacity; ++i)
    {
        if (gfxSlots_[static_cast<size_t>(i)].interleavedF.size() < static_cast<size_t>(juce::jmax(4096, samplesPerBlock) * 2))
            gfxSlots_[static_cast<size_t>(i)].interleavedF.resize(static_cast<size_t>(juce::jmax(4096, samplesPerBlock) * 2), 0.0f);
    }

    localDelayLen_ = juce::jmax(1, samplesPerBlock * kPrimeBlocks);
    for (int ch = 0; ch < kMaxChannels; ++ch)
    {
        localDelayBuf_[static_cast<size_t>(ch)].assign(static_cast<size_t>(localDelayLen_ + 64), 0.0);
        if (static_cast<int>(localInD_[static_cast<size_t>(ch)].size()) < samplesPerBlock)
            localInD_[static_cast<size_t>(ch)].resize(static_cast<size_t>(samplesPerBlock), 0.0);
        if (static_cast<int>(localOutD_[static_cast<size_t>(ch)].size()) < samplesPerBlock)
            localOutD_[static_cast<size_t>(ch)].resize(static_cast<size_t>(samplesPerBlock), 0.0);
    }
    localDelayWritePos_ = 0;

    if (scratchD_.size() < needed) scratchD_.resize(needed, 0.0);
    if (scratchF_.size() < needed) scratchF_.resize(needed, 0.0f);
    if (remoteOutD_.size() < needed) remoteOutD_.resize(needed, 0.0);

    txFifo_.reset();
    rxFifo_.reset();
    gfxFifo_.reset();
    rxPrimed_.store(false);
    prevShouldSendAndroid_ = false;
    blockCounter_ = 0;

    // Keep constant PDC so plugging/unplugging Android never shifts REAPER timeline
    setLatencySamples(localDelayLen_);
    pendingLocalReload_.store(true);
    pendingScriptSend_.store(true);
    notify();
}

void RemoteJSFXProcessor::releaseResources()
{
}

void RemoteJSFXProcessor::reloadLocalFx()
{
    juce::String scriptPath, scriptSource;
    {
        std::lock_guard<std::mutex> lock(metaMutex_);
        scriptPath = loadedScriptPath_;
        scriptSource = loadedScriptSource_;
    }

    std::lock_guard<std::mutex> fxLock(localFxMutex_);
    localFx_.reset();
    localConfig_.reset();

    if (scriptSource.isEmpty())
        return;

    localConfig_.reset(ysfx_config_new());
    ysfx_register_builtin_audio_formats(localConfig_.get());

    juce::File targetFile(scriptPath);
    if (!targetFile.existsAsFile())
    {
        targetFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                         .getChildFile("remotejsfx_local_tmp_" + juce::String(instanceId_) + ".jsfx");
        targetFile.replaceWithText(scriptSource);
    }
    else
    {
        ysfx_guess_file_roots(localConfig_.get(), scriptPath.toRawUTF8());
    }

    localFx_.reset(ysfx_new(localConfig_.get()));
    double sr = currentSampleRate_.load();
    int bs = currentBlockSize_.load();
    ysfx_set_sample_rate(localFx_.get(), sr > 0.0 ? sr : 48000.0);
    ysfx_set_block_size(localFx_.get(), bs > 0 ? static_cast<uint32_t>(bs) : 2048);

    if (ysfx_load_file(localFx_.get(), targetFile.getFullPathName().toRawUTF8(), 0) &&
        ysfx_compile(localFx_.get(), ysfx_compile_no_gfx | ysfx_compile_no_serialize))
    {
        ysfx_init(localFx_.get());
        for (int i = 0; i < kMaxSliders; ++i)
            ysfx_slider_set_value(localFx_.get(), static_cast<uint32_t>(i),
                                  static_cast<double>(getSliderRawValue(i)));
    }
    else
    {
        localFx_.reset();
    }
}

static std::mutex gAdbMutex;
static std::atomic<int64_t> gLastAdbCheckMs{ 0 };
static std::atomic<int> gAdbDeviceCount{ 1 };

void RemoteJSFXProcessor::ensureAdbForward()
{
    const int64_t nowMs = juce::Time::currentTimeMillis();
    if (nowMs - gLastAdbCheckMs.load() < 2500)
    {
        const int count = juce::jmax(1, gAdbDeviceCount.load());
        activePort_ = remotejsfx::kDefaultPort + static_cast<int>((instanceId_ - 1) % static_cast<uint32_t>(count));
        return;
    }
    std::unique_lock<std::mutex> lock(gAdbMutex, std::try_to_lock);
    if (!lock.owns_lock())
        return;
    gLastAdbCheckMs.store(juce::Time::currentTimeMillis());
    juce::String adbCmd;
#if JUCE_MAC
    const juce::File candidates[] = {
        juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile("Downloads/pt34/platform-tools/adb"),
        juce::File("/opt/homebrew/bin/adb"),
        juce::File("/usr/local/bin/adb")
    };
    for (const auto& f : candidates)
    {
        if (f.existsAsFile())
        {
            adbCmd = f.getFullPathName();
            break;
        }
    }
    if (adbCmd.isEmpty())
        adbCmd = "adb";
#else
    adbCmd = "adb";
#endif

    // Check connected devices for multi-phone USB hub support
    juce::StringArray devArgs{ adbCmd, "devices" };
    juce::ChildProcess devProc;
    juce::StringArray serials;
    if (devProc.start(devArgs))
    {
        auto out = devProc.readAllProcessOutput();
        devProc.waitForProcessToFinish(1200);
        for (auto line : juce::StringArray::fromLines(out))
        {
            line = line.trim();
            if (line.endsWith("\tdevice") || line.endsWith(" device"))
            {
                auto tok = line.upToFirstOccurrenceOf("\t", false, false).upToFirstOccurrenceOf(" ", false, false).trim();
                if (tok.isNotEmpty() && tok != "List")
                    serials.add(tok);
            }
        }
    }

    if (serials.isEmpty())
    {
        juce::ChildProcess proc;
        if (proc.start({ adbCmd, "forward", "tcp:" + juce::String(remotejsfx::kDefaultPort),
                         "tcp:" + juce::String(remotejsfx::kDefaultPort) }))
            proc.waitForProcessToFinish(1500);
        activePort_ = remotejsfx::kDefaultPort;
        return;
    }

    // Map each attached device to 19876, 19877, ... and distribute instances across them
    for (int d = 0; d < serials.size(); ++d)
    {
        const int port = remotejsfx::kDefaultPort + d;
        juce::ChildProcess proc;
        if (proc.start({ adbCmd, "-s", serials[d], "forward",
                         "tcp:" + juce::String(port),
                         "tcp:" + juce::String(remotejsfx::kDefaultPort) }))
            proc.waitForProcessToFinish(1500);
    }
    gAdbDeviceCount.store(serials.size());
    activePort_ = remotejsfx::kDefaultPort + static_cast<int>((instanceId_ - 1) % static_cast<uint32_t>(serials.size()));
}

bool RemoteJSFXProcessor::sendPacket(juce::StreamingSocket& sock, remotejsfx::MsgType type, uint16_t flags, const void* payload, uint32_t size)
{
    if (!sock.isConnected())
        return false;

    remotejsfx::PacketHeader hdr{};
    hdr.magic = remotejsfx::kMagic;
    hdr.msg_type = static_cast<uint16_t>(type);
    hdr.flags = flags;
    hdr.instance_id = instanceId_;
    hdr.payload_len = size;

    if (sock.write(&hdr, sizeof(hdr)) != sizeof(hdr))
        return false;
    if (size > 0 && sock.write(payload, static_cast<int>(size)) != static_cast<int>(size))
        return false;
    return true;
}

bool RemoteJSFXProcessor::readExact(juce::StreamingSocket& sock, void* dst, int bytes)
{
    int total = 0;
    auto* ptr = static_cast<uint8_t*>(dst);
    while (total < bytes && !threadShouldExit())
    {
        int ready = sock.waitUntilReady(true, 100);
        if (ready < 0)
            return false;
        if (ready == 0)
            continue;
        int n = sock.read(ptr + total, bytes - total, false);
        if (n <= 0)
            return false;
        total += n;
    }
    return total == bytes;
}

void RemoteJSFXProcessor::run()
{
    std::unique_ptr<juce::StreamingSocket> sock;
    std::vector<uint8_t> scratchBuf(131072);
    int adbRetryCounter = 0;
    int64_t lastHeartbeatMs = 0;
    float phoneJitterMs = 0.0f;
    float phoneThermal = 0.0f;
    int bigCores = 2;
    int littleCores = 6;
    uint8_t memPressure = 0;
    bool prevCrashRecorded = false;

    while (!threadShouldExit())
    {
        if (pendingLocalReload_.exchange(false))
            reloadLocalFx();

        if (!sock || !sock->isConnected())
        {
            connected_.store(false);
            activeRouteAndroid_.store(false);
            wantAndroid_.store(false);
            goingOffline_.store(false);

            juce::String scriptCopy;
            {
                std::lock_guard<std::mutex> lock(metaMutex_);
                scriptCopy = loadedScriptSource_;
            }
            if (scriptCopy.isEmpty())
            {
                wait(120);
                continue;
            }

            if (adbRetryCounter % 6 == 0)
                ensureAdbForward();
            ++adbRetryCounter;

            auto candidate = std::make_unique<juce::StreamingSocket>();
            if (candidate->connect("127.0.0.1", activePort_, 150))
            {
                sock = std::move(candidate);
                connected_.store(true);
                pendingScriptSend_.store(true);
                adbRetryCounter = 0;
                lastHeartbeatMs = 0;
                prevCrashRecorded = false;
            }
            else
            {
                wait(350);
                continue;
            }
        }

        const int64_t nowMs = juce::Time::currentTimeMillis();

        // Send script + dependency files
        if (pendingScriptSend_.exchange(false))
        {
            juce::String scriptCopy;
            std::vector<DepFileEntry> depsCopy;
            {
                std::lock_guard<std::mutex> lock(metaMutex_);
                scriptCopy = loadedScriptSource_;
                depsCopy = depFiles_;
            }

            bool ok = true;
            for (const auto& dep : depsCopy)
            {
                auto relUtf8 = dep.relPath.toRawUTF8();
                auto relLen = static_cast<uint16_t>(std::strlen(relUtf8));
                auto dataLen = static_cast<uint32_t>(dep.data.getSize());
                scratchBuf.resize(sizeof(remotejsfx::LoadDepFileHeader) + relLen + dataLen);
                auto* dh = reinterpret_cast<remotejsfx::LoadDepFileHeader*>(scratchBuf.data());
                dh->rel_path_len = relLen;
                dh->reserved = 0;
                dh->data_len = dataLen;
                std::memcpy(scratchBuf.data() + sizeof(*dh), relUtf8, relLen);
                if (dataLen > 0)
                    std::memcpy(scratchBuf.data() + sizeof(*dh) + relLen, dep.data.getData(), dataLen);
                if (!sendPacket(*sock, remotejsfx::MsgType::LoadDepFile, 0, scratchBuf.data(), static_cast<uint32_t>(scratchBuf.size())))
                {
                    ok = false;
                    break;
                }
            }

            if (ok && scriptCopy.isNotEmpty())
            {
                auto utf8 = scriptCopy.toRawUTF8();
                auto len = static_cast<uint32_t>(std::strlen(utf8));
                scratchBuf.resize(sizeof(remotejsfx::LoadScriptPayloadHeader) + len);
                auto* lhdr = reinterpret_cast<remotejsfx::LoadScriptPayloadHeader*>(scratchBuf.data());
                lhdr->sample_rate = currentSampleRate_.load();
                lhdr->block_size = static_cast<uint32_t>(currentBlockSize_.load());
                lhdr->channels = static_cast<uint16_t>(getTotalNumInputChannels());
                lhdr->reserved = 0;
                std::memcpy(scratchBuf.data() + sizeof(*lhdr), utf8, len);

                ok = sendPacket(*sock, remotejsfx::MsgType::LoadScript, 0, scratchBuf.data(), static_cast<uint32_t>(scratchBuf.size()));
            }

            if (!ok)
            {
                sock->close();
                sock.reset();
                continue;
            }

            std::lock_guard<std::mutex> lock(metaMutex_);
            for (int i = 0; i < kMaxSliders; ++i)
                if (sliderMetas_[static_cast<size_t>(i)].active)
                    pendingParamDirty_[static_cast<size_t>(i)].store(true);
        }

        // Send parameter changes
        for (int i = 0; i < kMaxSliders; ++i)
        {
            if (pendingParamDirty_[static_cast<size_t>(i)].exchange(false))
            {
                float norm = pendingParamValues_[static_cast<size_t>(i)].load();
                float mappedVal = norm;
                bool isActive = false;
                {
                    std::lock_guard<std::mutex> lock(metaMutex_);
                    const auto& m = sliderMetas_[static_cast<size_t>(i)];
                    isActive = m.active;
                    if (isActive)
                        mappedVal = m.minVal + norm * (m.maxVal - m.minVal);
                }
                if (!isActive)
                    continue;

                remotejsfx::SetParamPayload p{};
                p.slider_index = static_cast<uint16_t>(i);
                p.value = mappedVal;
                if (!sendPacket(*sock, remotejsfx::MsgType::SetParam, 0, &p, sizeof(p)))
                {
                    sock->close();
                    sock.reset();
                    break;
                }
            }
        }
        if (!sock) continue;

        // Periodic Heartbeat + AI Coordinator evaluation (~2 Hz)
        if (nowMs - lastHeartbeatMs >= 500)
        {
            lastHeartbeatMs = nowMs;
            if (sendPacket(*sock, remotejsfx::MsgType::Heartbeat, 0, nullptr, 0))
            {
                remotejsfx::PacketHeader respHdr{};
                if (readExact(*sock, &respHdr, sizeof(respHdr)) &&
                    respHdr.magic == remotejsfx::kMagic)
                {
                    if (respHdr.msg_type == static_cast<uint16_t>(remotejsfx::MsgType::GoingOffline))
                    {
                        goingOffline_.store(true);
                        wantAndroid_.store(false);
                        activeRouteAndroid_.store(false);
                        sock->close();
                        sock.reset();
                        continue;
                    }
                    if (respHdr.msg_type == static_cast<uint16_t>(remotejsfx::MsgType::HeartbeatRes) &&
                        respHdr.payload_len >= sizeof(remotejsfx::HeartbeatResPayload))
                    {
                        remotejsfx::HeartbeatResPayload hb{};
                        if (readExact(*sock, &hb, sizeof(hb)))
                        {
                            phoneLoadPct_.store(hb.cpu_load_pct);
                            phoneJitterMs = hb.jitter_ms;
                            phoneThermal = hb.thermal_headroom;
                            bigCores = hb.big_cores > 0 ? hb.big_cores : 2;
                            littleCores = hb.little_cores;
                            memPressure = hb.mem_pressure;
                            juce::String devId(hb.device_id, strnlen(hb.device_id, sizeof(hb.device_id)));
                            if (devId.isNotEmpty())
                                ai_.setDeviceProfile(devId);
                            if (hb.crash_flag && !prevCrashRecorded)
                            {
                                prevCrashRecorded = true;
                                ai_.recordCrashPenalty(phoneThermal > 0.1f ? phoneThermal : 0.85f,
                                                       hb.cpu_load_pct > 20.0f ? hb.cpu_load_pct : 85.0f);
                            }
                        }
                    }
                    else if (respHdr.payload_len > 0)
                    {
                        scratchBuf.resize(std::min<uint32_t>(respHdr.payload_len, 65536));
                        readExact(*sock, scratchBuf.data(), static_cast<int>(std::min<uint32_t>(respHdr.payload_len, 65536)));
                    }
                }
                else
                {
                    sock->close();
                    sock.reset();
                    continue;
                }
            }

            remotejsfx::AiCoordinator::State st;
            st.connected = connected_.load() && !goingOffline_.load();
            st.isOfflineRender = isNonRealtime();
            st.exportLocked = gGlobalExportLock.load();
            st.isSilent = inputSilent_.load();
            st.phoneLoadPct = phoneLoadPct_.load();
            st.jitterMs = phoneJitterMs;
            st.thermalHeadroom = phoneThermal;
            st.lastRttMs = lastRttMs_.load();
            const double sr = currentSampleRate_.load();
            const int bs = currentBlockSize_.load();
            st.blockBudgetMs = (sr > 0.0) ? static_cast<float>((bs / sr) * 1000.0) : 42.67f;
            st.localCostMs = localCostMs_.load();
            st.bigCores = bigCores;
            st.littleCores = littleCores;
            st.rxReadyBlocks = rxFifo_.getNumReady();
            st.memPressure = memPressure;
            st.nowMs = nowMs;

            auto dec = ai_.evaluate(st, activeRouteAndroid_.load());
            if (st.exportLocked && activeRouteAndroid_.load() && !dec.useAndroid)
            {
                std::lock_guard<std::mutex> lock(metaMutex_);
                exportWarning_ = "Export Warning: Fell back to PC";
            }

            wantAndroid_.store(dec.useAndroid);
            useDoubleTransport_.store(dec.useDoublePrecision);

            remotejsfx::ControlHintPayload hint{};
            hint.adpf_enabled = dec.adpfEnabled ? 1 : 0;
            hint.sustained_perf = dec.sustainedPerf ? 1 : 0;
            hint.core_class = dec.coreClass;
            hint.is_offline_render = st.isOfflineRender ? 1 : 0;
            sendPacket(*sock, remotejsfx::MsgType::ControlHint, 0, &hint, sizeof(hint));
        }

        // Stream audio blocks to Android
        bool didWork = false;
        while (txFifo_.getNumReady() > 0 && !threadShouldExit())
        {
            int start1, size1, start2, size2;
            txFifo_.prepareToRead(1, start1, size1, start2, size2);
            if (size1 <= 0)
            {
                txFifo_.finishedRead(0);
                break;
            }

            const auto& slot = txSlots_[static_cast<size_t>(start1)];
            const size_t sampleCount = static_cast<size_t>(slot.numSamples * slot.numChannels);
            const bool sendDouble = slot.isDouble;
            const size_t bytesPerSample = sendDouble ? sizeof(double) : sizeof(float);
            const uint32_t reqSize = static_cast<uint32_t>(sizeof(remotejsfx::AudioPayloadHeader) + sampleCount * bytesPerSample);
            if (scratchBuf.size() < reqSize)
                scratchBuf.resize(reqSize);

            auto* ahdr = reinterpret_cast<remotejsfx::AudioPayloadHeader*>(scratchBuf.data());
            ahdr->seq_id = slot.seqId;
            ahdr->num_samples = static_cast<uint32_t>(slot.numSamples);
            ahdr->num_channels = static_cast<uint16_t>(slot.numChannels);
            ahdr->reserved = 0;
            if (sendDouble)
                std::memcpy(scratchBuf.data() + sizeof(*ahdr), slot.interleavedD.data(), sampleCount * sizeof(double));
            else
                std::memcpy(scratchBuf.data() + sizeof(*ahdr), slot.interleavedF.data(), sampleCount * sizeof(float));
            txFifo_.finishedRead(1);

            uint16_t flags = sendDouble ? remotejsfx::kFlagDoublePrecision : 0;
            if (slot.numChannels > 2)
                flags |= remotejsfx::kFlagSidechain;

            const double t0 = juce::Time::getMillisecondCounterHiRes();
            if (!sendPacket(*sock, remotejsfx::MsgType::AudioReq, flags, scratchBuf.data(), reqSize))
            {
                sock->close();
                sock.reset();
                break;
            }

            remotejsfx::PacketHeader respHdr{};
            if (!readExact(*sock, &respHdr, sizeof(respHdr)) || respHdr.magic != remotejsfx::kMagic)
            {
                sock->close();
                sock.reset();
                break;
            }

            if (respHdr.msg_type == static_cast<uint16_t>(remotejsfx::MsgType::GoingOffline))
            {
                goingOffline_.store(true);
                wantAndroid_.store(false);
                activeRouteAndroid_.store(false);
                sock->close();
                sock.reset();
                break;
            }

            if (respHdr.msg_type != static_cast<uint16_t>(remotejsfx::MsgType::AudioRes) ||
                respHdr.payload_len < sizeof(remotejsfx::AudioPayloadHeader) ||
                respHdr.payload_len > 2 * 1024 * 1024)
            {
                sock->close();
                sock.reset();
                break;
            }

            if (scratchBuf.size() < respHdr.payload_len)
                scratchBuf.resize(respHdr.payload_len);
            if (!readExact(*sock, scratchBuf.data(), static_cast<int>(respHdr.payload_len)))
            {
                sock->close();
                sock.reset();
                break;
            }

            const float rtt = static_cast<float>(juce::Time::getMillisecondCounterHiRes() - t0);
            lastRttMs_.store(rtt);
            const double sr = currentSampleRate_.load();
            const float budget = (sr > 0.0) ? static_cast<float>((slot.numSamples / sr) * 1000.0) : 42.67f;
            ai_.notifyStableRemoteBlock(phoneLoadPct_.load(), rtt, budget);

            const bool respIsDouble = (respHdr.flags & remotejsfx::kFlagDoublePrecision) != 0;
            const auto* rhdr = reinterpret_cast<const remotejsfx::AudioPayloadHeader*>(scratchBuf.data());
            const size_t respCount = static_cast<size_t>(rhdr->num_samples) * static_cast<size_t>(rhdr->num_channels);
            const size_t respBytes = respCount * (respIsDouble ? sizeof(double) : sizeof(float));

            if (sizeof(remotejsfx::AudioPayloadHeader) + respBytes <= respHdr.payload_len)
            {
                int wStart1, wSize1, wStart2, wSize2;
                rxFifo_.prepareToWrite(1, wStart1, wSize1, wStart2, wSize2);
                if (wSize1 > 0)
                {
                    auto& outSlot = rxSlots_[static_cast<size_t>(wStart1)];
                    outSlot.seqId = rhdr->seq_id;
                    outSlot.numSamples = static_cast<int>(rhdr->num_samples);
                    outSlot.numChannels = static_cast<int>(rhdr->num_channels);
                    outSlot.isDouble = respIsDouble;
                    if (respIsDouble)
                    {
                        if (outSlot.interleavedD.size() < respCount) outSlot.interleavedD.resize(respCount);
                        std::memcpy(outSlot.interleavedD.data(), scratchBuf.data() + sizeof(remotejsfx::AudioPayloadHeader), respBytes);
                    }
                    else
                    {
                        if (outSlot.interleavedF.size() < respCount) outSlot.interleavedF.resize(respCount);
                        std::memcpy(outSlot.interleavedF.data(), scratchBuf.data() + sizeof(remotejsfx::AudioPayloadHeader), respBytes);
                    }
                    rxFifo_.finishedWrite(1);
                }
                else
                {
                    rxFifo_.finishedWrite(0);
                }
            }
            didWork = true;
        }

        if (!didWork)
            wait(5);
    }

    if (sock && sock->isConnected())
    {
        sendPacket(*sock, remotejsfx::MsgType::Unload, 0, nullptr, 0);
        sock->close();
    }
    connected_.store(false);
    activeRouteAndroid_.store(false);
}

void RemoteJSFXProcessor::parseJsfxSliders(const juce::String& source)
{
    std::array<SliderMeta, kMaxSliders> parsed;
    juce::StringArray lines;
    lines.addLines(source);

    for (const auto& rawLine : lines)
    {
        auto line = rawLine.trim();
        if (line.startsWithIgnoreCase("desc:"))
            continue;
        if (line.startsWithChar('@'))
            break;
        if (!line.startsWithIgnoreCase("slider"))
            continue;

        int colonIdx = line.indexOfChar(':');
        if (colonIdx <= 6)
            continue;

        int sliderNum = line.substring(6, colonIdx).getIntValue();
        if (sliderNum < 1 || sliderNum > kMaxSliders)
            continue;

        auto rest = line.substring(colonIdx + 1);
        int ltIdx = rest.indexOfChar('<');
        int gtIdx = rest.indexOfChar('>');
        if (ltIdx < 0 || gtIdx <= ltIdx)
            continue;

        auto& meta = parsed[static_cast<size_t>(sliderNum - 1)];
        meta.active = true;
        meta.defaultVal = rest.substring(0, ltIdx).trim().getFloatValue();
        auto rangeStr = rest.substring(ltIdx + 1, gtIdx);
        int braceOpen = rangeStr.indexOfChar('{');
        int braceClose = rangeStr.indexOfChar('}');
        if (braceOpen >= 0 && braceClose > braceOpen)
        {
            auto enumStr = rangeStr.substring(braceOpen + 1, braceClose);
            meta.enumLabels = juce::StringArray::fromTokens(enumStr, ",", "");
            for (auto& s : meta.enumLabels)
                s = s.trim();
            rangeStr = rangeStr.substring(0, braceOpen).trim();
        }
        auto rangeTokens = juce::StringArray::fromTokens(rangeStr, ",", "");
        if (rangeTokens.size() >= 2)
        {
            meta.minVal = rangeTokens[0].trim().getFloatValue();
            meta.maxVal = rangeTokens[1].trim().getFloatValue();
            if (rangeTokens.size() >= 3)
                meta.step = rangeTokens[2].trim().getFloatValue();
        }
        if (meta.enumLabels.size() > 1)
        {
            meta.maxVal = juce::jmax(meta.maxVal, meta.minVal + static_cast<float>(meta.enumLabels.size() - 1));
            meta.step = 1.0f;
        }
        meta.name = rest.substring(gtIdx + 1).trim();
        if (meta.name.startsWithChar('-'))
        {
            meta.hidden = true;
            meta.name = meta.name.substring(1).trim();
        }
        if (meta.name.isEmpty())
            meta.name = "Slider " + juce::String(sliderNum);
    }

    {
        std::lock_guard<std::mutex> lock(metaMutex_);
        sliderMetas_ = parsed;
    }

    for (int i = 0; i < kMaxSliders; ++i)
    {
        const auto& m = parsed[static_cast<size_t>(i)];
        if (m.active && m.maxVal > m.minVal)
        {
            float norm = juce::jlimit(0.0f, 1.0f, (m.defaultVal - m.minVal) / (m.maxVal - m.minVal));
            if (auto* param = apvts.getParameter("slider_" + juce::String(i)))
                param->setValueNotifyingHost(norm);
        }
    }
}

void RemoteJSFXProcessor::scanDependencies(const juce::File& scriptFile, const juce::String& source)
{
    std::vector<DepFileEntry> deps;
    auto baseDir = scriptFile.getParentDirectory();
    auto lines = juce::StringArray::fromLines(source);
    juce::StringArray seen;

    auto tryAdd = [&](const juce::String& rel) {
        auto clean = rel.trim().unquoted();
        if (clean.isEmpty() || seen.contains(clean))
            return;
        auto candidate = baseDir.getChildFile(clean);
        if (candidate.existsAsFile() && candidate.getSize() < 8 * 1024 * 1024)
        {
            seen.add(clean);
            DepFileEntry e;
            e.relPath = clean;
            candidate.loadFileAsData(e.data);
            deps.push_back(std::move(e));
        }
    };

    for (const auto& raw : lines)
    {
        auto line = raw.trim();
        if (line.startsWithIgnoreCase("import "))
            tryAdd(line.substring(7));
        else if (line.startsWithIgnoreCase("filename:"))
        {
            auto comma = line.indexOfChar(',');
            if (comma > 0)
                tryAdd(line.substring(comma + 1));
        }
    }

    std::lock_guard<std::mutex> lock(metaMutex_);
    depFiles_ = std::move(deps);
}

bool RemoteJSFXProcessor::loadJsfxFile(const juce::File& file)
{
    if (!file.existsAsFile())
        return false;

    auto src = file.loadFileAsString();
    auto fname = file.getFileName();
    auto fpath = file.getFullPathName();

    {
        std::lock_guard<std::mutex> lock(metaMutex_);
        loadedScriptSource_ = src;
        loadedScriptName_ = fname;
        loadedScriptPath_ = fpath;
        exportWarning_.clear();
    }

    scanDependencies(file, src);
    parseJsfxSliders(src);
    scriptVersion_.fetch_add(1);
    pendingLocalReload_.store(true);
    pendingScriptSend_.store(true);
    notify();
    return true;
}

juce::String RemoteJSFXProcessor::getLoadedScriptName() const
{
    std::lock_guard<std::mutex> lock(metaMutex_);
    return loadedScriptName_;
}

juce::String RemoteJSFXProcessor::getLoadedScriptPath() const
{
    std::lock_guard<std::mutex> lock(metaMutex_);
    return loadedScriptPath_;
}

juce::String RemoteJSFXProcessor::getLoadedScriptSource() const
{
    std::lock_guard<std::mutex> lock(metaMutex_);
    return loadedScriptSource_;
}

juce::String RemoteJSFXProcessor::getExportWarning() const
{
    std::lock_guard<std::mutex> lock(metaMutex_);
    return exportWarning_;
}

void RemoteJSFXProcessor::clearExportWarning()
{
    std::lock_guard<std::mutex> lock(metaMutex_);
    exportWarning_.clear();
}

std::array<SliderMeta, RemoteJSFXProcessor::kMaxSliders> RemoteJSFXProcessor::getSliderMetas() const
{
    std::lock_guard<std::mutex> lock(metaMutex_);
    return sliderMetas_;
}

float RemoteJSFXProcessor::getSliderRawValue(int sliderIndex) const
{
    if (sliderIndex < 0 || sliderIndex >= kMaxSliders)
        return 0.0f;

    float norm = pendingParamValues_[static_cast<size_t>(sliderIndex)].load();
    std::lock_guard<std::mutex> lock(metaMutex_);
    const auto& m = sliderMetas_[static_cast<size_t>(sliderIndex)];
    if (m.active && m.maxVal > m.minVal)
        return m.minVal + norm * (m.maxVal - m.minVal);
    return norm;
}

void RemoteJSFXProcessor::setSliderRawValueFromUi(int sliderIndex, float rawValue)
{
    if (sliderIndex < 0 || sliderIndex >= kMaxSliders)
        return;

    float norm = rawValue;
    {
        std::lock_guard<std::mutex> lock(metaMutex_);
        const auto& m = sliderMetas_[static_cast<size_t>(sliderIndex)];
        if (m.active && m.maxVal > m.minVal)
            norm = juce::jlimit(0.0f, 1.0f, (rawValue - m.minVal) / (m.maxVal - m.minVal));
    }

    if (auto* param = apvts.getParameter("slider_" + juce::String(sliderIndex)))
        param->setValueNotifyingHost(norm);
}

void RemoteJSFXProcessor::parameterChanged(const juce::String& parameterID, float newValue)
{
    if (!parameterID.startsWith("slider_"))
        return;

    int idx = parameterID.fromFirstOccurrenceOf("slider_", false, false).getIntValue();
    if (idx >= 0 && idx < kMaxSliders)
    {
        pendingParamValues_[static_cast<size_t>(idx)].store(newValue);
        pendingParamDirty_[static_cast<size_t>(idx)].store(true);
        localParamDirty_[static_cast<size_t>(idx)].store(true);
        notify();
    }
}

void RemoteJSFXProcessor::processLocalDouble(const double* const* inChs, double* const* outChs, int numSamples, int numCh)
{
    std::unique_lock<std::mutex> lock(localFxMutex_, std::try_to_lock);
    if (!lock.owns_lock() || !localFx_)
    {
        for (int ch = 0; ch < 2; ++ch)
            std::memcpy(outChs[ch], inChs[ch], static_cast<size_t>(numSamples) * sizeof(double));
        return;
    }

    for (int i = 0; i < kMaxSliders; ++i)
    {
        if (localParamDirty_[static_cast<size_t>(i)].exchange(false))
            ysfx_slider_set_value(localFx_.get(), static_cast<uint32_t>(i),
                                  static_cast<double>(getSliderRawValue(i)));
    }

    const double* ins[4] = { inChs[0], inChs[1],
                             numCh > 2 ? inChs[2] : inChs[0],
                             numCh > 3 ? inChs[3] : inChs[1] };
    double* outs[2] = { outChs[0], outChs[1] };

    const double t0 = juce::Time::getMillisecondCounterHiRes();
    ysfx_process_double(localFx_.get(), ins, outs, static_cast<uint32_t>(numCh), 2, static_cast<uint32_t>(numSamples));
    const float cost = static_cast<float>(juce::Time::getMillisecondCounterHiRes() - t0);
    localCostMs_.store(localCostMs_.load() * 0.85f + cost * 0.15f);
}

void RemoteJSFXProcessor::processBlock(juce::AudioBuffer<double>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const int numSamples = buffer.getNumSamples();
    const int totalIn = juce::jmin(kMaxChannels, getTotalNumInputChannels());
    const int numOut = juce::jmin(2, buffer.getNumChannels());
    if (numSamples <= 0 || numOut <= 0)
        return;

    // Detect silence for sleep/wake optimization
    double peak = 0.0;
    for (int ch = 0; ch < numOut; ++ch)
    {
        const double* s = buffer.getReadPointer(ch);
        for (int i = 0; i < numSamples; i += 8)
            peak = std::max(peak, std::abs(s[i]));
    }
    if (peak < 1e-6)
        silentBlockStreak_ = std::min(silentBlockStreak_ + 1, 200);
    else
        silentBlockStreak_ = 0;
    inputSilent_.store(silentBlockStreak_ > 48); // ~2s tail grace window

    // Feed @gfx meter FIFO when editor is open
    if (gfxCaptureEnabled_.load(std::memory_order_relaxed))
    {
        int gStart1, gSize1, gStart2, gSize2;
        gfxFifo_.prepareToWrite(1, gStart1, gSize1, gStart2, gSize2);
        if (gSize1 > 0)
        {
            auto& gslot = gfxSlots_[static_cast<size_t>(gStart1)];
            const size_t needed = static_cast<size_t>(numSamples * 2);
            if (gslot.interleavedF.size() >= needed)
            {
                gslot.numSamples = numSamples;
                gslot.numChannels = 2;
                for (int ch = 0; ch < 2; ++ch)
                {
                    const double* s = buffer.getReadPointer(std::min(ch, numOut - 1));
                    for (int i = 0; i < numSamples; ++i)
                        gslot.interleavedF[static_cast<size_t>(i * 2 + ch)] = static_cast<float>(s[i]);
                }
                gfxFifo_.finishedWrite(1);
            }
            else gfxFifo_.finishedWrite(0);
        }
        else gfxFifo_.finishedWrite(0);
    }

    const int useCh = (totalIn > 2) ? 4 : 2;
    for (int ch = 0; ch < useCh; ++ch)
    {
        if (static_cast<int>(localInD_[static_cast<size_t>(ch)].size()) < numSamples)
            localInD_[static_cast<size_t>(ch)].resize(static_cast<size_t>(numSamples), 0.0);
        if (ch < buffer.getNumChannels())
            std::memcpy(localInD_[static_cast<size_t>(ch)].data(), buffer.getReadPointer(ch),
                        static_cast<size_t>(numSamples) * sizeof(double));
        else
            std::fill_n(localInD_[static_cast<size_t>(ch)].data(), numSamples, 0.0);
    }

    const uint32_t curSeq = ++blockCounter_;
    const bool shouldSendAndroid = connected_.load() && wantAndroid_.load() && !goingOffline_.load();
    if (shouldSendAndroid && !prevShouldSendAndroid_)
    {
        // Flush any stale audio from prior connection/sleep before starting fresh sync
        txFifo_.reset();
        rxFifo_.reset();
        rxPrimed_.store(false);
    }
    prevShouldSendAndroid_ = shouldSendAndroid;

    if (shouldSendAndroid)
    {
        int wStart1, wSize1, wStart2, wSize2;
        txFifo_.prepareToWrite(1, wStart1, wSize1, wStart2, wSize2);
        if (wSize1 > 0)
        {
            auto& slot = txSlots_[static_cast<size_t>(wStart1)];
            const size_t needed = static_cast<size_t>(numSamples * useCh);
            const bool dbl = useDoubleTransport_.load();
            slot.seqId = curSeq;
            slot.numSamples = numSamples;
            slot.numChannels = useCh;
            slot.isDouble = dbl;
            if (dbl)
            {
                if (slot.interleavedD.size() >= needed)
                    for (int i = 0; i < numSamples; ++i)
                        for (int ch = 0; ch < useCh; ++ch)
                            slot.interleavedD[static_cast<size_t>(i * useCh + ch)] = localInD_[static_cast<size_t>(ch)][static_cast<size_t>(i)];
            }
            else
            {
                if (slot.interleavedF.size() >= needed)
                    for (int i = 0; i < numSamples; ++i)
                        for (int ch = 0; ch < useCh; ++ch)
                            slot.interleavedF[static_cast<size_t>(i * useCh + ch)] = static_cast<float>(localInD_[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
            }
            txFifo_.finishedWrite(1);
            notify();
        }
        else txFifo_.finishedWrite(0);
    }

    // Strict PDC alignment: remote output MUST match localDelayLen_ (curSeq - kPrimeBlocks)
    // Any stale older block in rxFifo_ is discarded so tracks can NEVER drift behind the beat.
    bool remoteReady = false;
    if (shouldSendAndroid && curSeq > static_cast<uint32_t>(kPrimeBlocks))
    {
        const uint32_t targetSeq = curSeq - static_cast<uint32_t>(kPrimeBlocks);
        while (rxFifo_.getNumReady() > 0)
        {
            int rStart1, rSize1, rStart2, rSize2;
            rxFifo_.prepareToRead(1, rStart1, rSize1, rStart2, rSize2);
            if (rSize1 <= 0)
            {
                rxFifo_.finishedRead(0);
                break;
            }
            const auto& outSlot = rxSlots_[static_cast<size_t>(rStart1)];
            if (outSlot.seqId < targetSeq)
            {
                // Drop late/stale block immediately to prevent cumulative track lag
                rxFifo_.finishedRead(1);
                continue;
            }
            if (outSlot.seqId > targetSeq)
            {
                // Leave future block queued for its exact playback turn
                rxFifo_.finishedRead(0);
                break;
            }

            // Exact seq_id match! Copy Android-processed block
            const int copySamples = juce::jmin(numSamples, outSlot.numSamples);
            const int copyCh = juce::jmin(2, outSlot.numChannels);
            if (remoteOutD_.size() < static_cast<size_t>(numSamples * 2))
                remoteOutD_.resize(static_cast<size_t>(numSamples * 2), 0.0);
            for (int ch = 0; ch < copyCh; ++ch)
            {
                for (int i = 0; i < copySamples; ++i)
                {
                    double s = outSlot.isDouble
                        ? outSlot.interleavedD[static_cast<size_t>(i * outSlot.numChannels + ch)]
                        : static_cast<double>(outSlot.interleavedF[static_cast<size_t>(i * outSlot.numChannels + ch)]);
                    if (!std::isfinite(s)) s = 0.0;
                    remoteOutD_[static_cast<size_t>(ch * numSamples + i)] = juce::jlimit(-2.0, 2.0, s);
                }
                for (int i = copySamples; i < numSamples; ++i)
                    remoteOutD_[static_cast<size_t>(ch * numSamples + i)] = 0.0;
            }
            rxFifo_.finishedRead(1);
            rxPrimed_.store(true);
            remoteReady = true;
            break;
        }
    }
    else
    {
        rxPrimed_.store(false);
    }

    // Always run local fallback (also pre-warms stateful reverbs/compressors during transitions)
    const bool needLocal = !remoteReady || crossfadeMix_ < 0.999f || !wantAndroid_.load();
    if (needLocal)
    {
        const double* ins[4] = { localInD_[0].data(), localInD_[1].data(),
                                 localInD_[2].data(), localInD_[3].data() };
        double* outs[2] = { localOutD_[0].data(), localOutD_[1].data() };
        processLocalDouble(ins, outs, numSamples, useCh);
    }

    // Apply constant PDC delay to local path so switching PC <-> Android never shifts timeline
    const float targetMix = remoteReady ? 1.0f : 0.0f;
    activeRouteAndroid_.store(remoteReady);

    const float startMix = crossfadeMix_;
    const float endMix = (std::abs(targetMix - startMix) > 0.001f) ? targetMix : startMix;
    const float step = (endMix - startMix) / static_cast<float>(juce::jmax(1, numSamples));

    const int dLen = juce::jmax(1, localDelayLen_);
    for (int i = 0; i < numSamples; ++i)
    {
        const float mix = startMix + step * static_cast<float>(i);
        const int readPos = (localDelayWritePos_ + 1) % dLen;
        for (int ch = 0; ch < numOut; ++ch)
        {
            double localSample = localDelayBuf_[static_cast<size_t>(ch)][static_cast<size_t>(readPos)];
            double remoteSample = remoteReady ? remoteOutD_[static_cast<size_t>(ch * numSamples + i)] : localSample;
            if (needLocal)
                localDelayBuf_[static_cast<size_t>(ch)][static_cast<size_t>(localDelayWritePos_)] = localOutD_[static_cast<size_t>(ch)][static_cast<size_t>(i)];
            else
                // Keep shadow buffer fresh with live processed audio so transient 1-block misses never dip to silence
                localDelayBuf_[static_cast<size_t>(ch)][static_cast<size_t>(localDelayWritePos_)] = remoteSample;
            double out = localSample * (1.0 - mix) + remoteSample * mix;
            if (!std::isfinite(out)) out = 0.0;
            buffer.getWritePointer(ch)[i] = juce::jlimit(-2.0, 2.0, out);
        }
        localDelayWritePos_ = (localDelayWritePos_ + 1) % dLen;
    }
    crossfadeMix_ = endMix;
}

void RemoteJSFXProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    const int nCh = buffer.getNumChannels();
    const int nS = buffer.getNumSamples();
    juce::AudioBuffer<double> dBuf(nCh, nS);
    for (int ch = 0; ch < nCh; ++ch)
    {
        const float* s = buffer.getReadPointer(ch);
        double* d = dBuf.getWritePointer(ch);
        for (int i = 0; i < nS; ++i)
            d[i] = static_cast<double>(s[i]);
    }
    processBlock(dBuf, midi);
    for (int ch = 0; ch < nCh; ++ch)
    {
        const double* s = dBuf.getReadPointer(ch);
        float* d = buffer.getWritePointer(ch);
        for (int i = 0; i < nS; ++i)
            d[i] = static_cast<float>(s[i]);
    }
}

bool RemoteJSFXProcessor::popGfxAudioBlock(std::vector<float>& interleaved, int& numSamples, int& numChannels)
{
    int start1, size1, start2, size2;
    gfxFifo_.prepareToRead(1, start1, size1, start2, size2);
    if (size1 <= 0)
    {
        gfxFifo_.finishedRead(0);
        return false;
    }

    const auto& slot = gfxSlots_[static_cast<size_t>(start1)];
    const size_t count = static_cast<size_t>(slot.numSamples * slot.numChannels);
    if (interleaved.size() < count)
        interleaved.resize(count);
    std::memcpy(interleaved.data(), slot.interleavedF.data(), count * sizeof(float));
    numSamples = slot.numSamples;
    numChannels = slot.numChannels;
    gfxFifo_.finishedRead(1);
    return true;
}

juce::AudioProcessorEditor* RemoteJSFXProcessor::createEditor()
{
    return new RemoteJSFXEditor(*this);
}

void RemoteJSFXProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    {
        std::lock_guard<std::mutex> lock(metaMutex_);
        state.setProperty("scriptName", loadedScriptName_, nullptr);
        state.setProperty("scriptPath", loadedScriptPath_, nullptr);
        state.setProperty("scriptSource", loadedScriptSource_, nullptr);
    }
    std::unique_ptr<juce::XmlElement> xml(state.createXml());
    copyXmlToBinary(*xml, destData);
}

void RemoteJSFXProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xmlState(getXmlFromBinary(data, sizeInBytes));
    if (xmlState && xmlState->hasTagName(apvts.state.getType()))
    {
        auto tree = juce::ValueTree::fromXml(*xmlState);
        auto sName = tree.getProperty("scriptName", "None").toString();
        auto sPath = tree.getProperty("scriptPath", "").toString();
        auto sSource = tree.getProperty("scriptSource", "").toString();
        {
            std::lock_guard<std::mutex> lock(metaMutex_);
            loadedScriptName_ = sName;
            loadedScriptPath_ = sPath;
            loadedScriptSource_ = sSource;
        }
        apvts.replaceState(tree);
        if (sSource.isNotEmpty())
        {
            juce::File f(sPath);
            if (f.existsAsFile())
                scanDependencies(f, sSource);
            parseJsfxSliders(sSource);
            scriptVersion_.fetch_add(1);
            pendingLocalReload_.store(true);
            pendingScriptSend_.store(true);
            notify();
        }
    }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new RemoteJSFXProcessor();
}
