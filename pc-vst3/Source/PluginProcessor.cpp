#include <algorithm>
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "DiagnosticLog.h"
#include <cmath>
#include <csignal>
#include <cstring>
#include <functional>

static std::atomic<uint32_t> gNextInstanceId{ 1 };
static std::atomic<uint32_t> gNextRackSubId{ 10000 };
std::atomic<bool> RemoteJSFXProcessor::gGlobalExportLock{ false };
static constexpr double kPiHalf = 1.57079632679489661923;

RemoteJSFXProcessor::RemoteJSFXProcessor()
    : AudioProcessor(BusesProperties()
        .withInput("Input", juce::AudioChannelSet::stereo(), true)
        .withInput("Sidechain", juce::AudioChannelSet::stereo(), false)
        .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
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
        rxSlots_[static_cast<size_t>(i)].interleavedD.resize(4096 * 2, 0.0);
        rxSlots_[static_cast<size_t>(i)].interleavedF.resize(4096 * 2, 0.0f);
    }
    for (int i = 0; i < kGfxFifoCapacity; ++i)
        gfxSlots_[static_cast<size_t>(i)].interleavedF.resize(4096 * 2, 0.0f);

    for (int ch = 0; ch < kMaxChannels; ++ch)
    {
        localDelayBuf_[static_cast<size_t>(ch)].resize(16384, 0.0);
        localInD_[static_cast<size_t>(ch)].resize(4096, 0.0);
        localOutD_[static_cast<size_t>(ch)].resize(4096, 0.0);
    }
    txPackD_.resize(4096 * kMaxChannels, 0.0);
    txPackF_.resize(4096 * kMaxChannels, 0.0f);
    remoteOutD_.resize(4096 * 2, 0.0);
    for (int ch = 0; ch < 2; ++ch) remoteShadowBuf_[static_cast<size_t>(ch)].assign(4096, 0.0);

    remotejsfx::MultiplexedTransport::instance().registerClient(
        instanceId_,
        [this](uint32_t seq, int n, int ch, bool dbl, const uint8_t* data, size_t bytes, float rtt, float procMs) {
            onRemoteAudio(seq, n, ch, dbl, data, bytes, rtt, procMs);
        },
        [this]() {
            preWarmLocal_.store(true);
            wantAndroid_.store(false);
            scriptSyncedOnConn_.store(false);
            scriptConfirmedOnPhone_.store(false);
            scriptRetryCount_.store(0);
            nextScriptRetryMs_.store(0);
        },
        [this](bool ok) {
            scriptConfirmedOnPhone_.store(ok);
            const int64_t ackNow = juce::Time::currentTimeMillis();
            if (ok)
            {
                lastScriptAckMs_ = ackNow;
                takeoverDiagLogged_ = false;
                scriptRetryCount_.store(0);
                nextScriptRetryMs_.store(0);
            }
            int depCount = 0;
            {
                std::lock_guard<std::mutex> lock(metaMutex_);
                depCount = static_cast<int>(depFiles_.size());
            }
            RJ_LOG("SCRIPT_ACK", "inst=" + juce::String(instanceId_) + " ok=" + juce::String(ok ? 1 : 0)
                + " deps=" + juce::String(depCount));
            if (ok)
                remotejsfx::GlobalScheduler::instance().reportScriptLoadGrace(
                    remotejsfx::kDefaultPort, ackNow);
            if (!ok)
            {
                const int retries = scriptRetryCount_.fetch_add(1) + 1;
                if (retries <= kMaxScriptRetries)
                {
                    const int64_t backoffMs = 1000LL << (retries - 1); // 1s, 2s, 4s
                    nextScriptRetryMs_.store(ackNow + backoffMs);
                    scriptSyncedOnConn_.store(false);
                    pendingScriptSend_.store(true);
                }
                else
                {
                    // Stop infinite re-send loop so big JSFX packs never saturate USB/CPU
                    scriptSyncedOnConn_.store(true);
                    pendingScriptSend_.store(false);
                    nextScriptRetryMs_.store(0);
                    RJ_LOG("SCRIPT_GIVEUP", "inst=" + juce::String(instanceId_) + " retries=" + juce::String(retries));
                }
            }
        });

    startTimer(350);
}

RemoteJSFXProcessor::~RemoteJSFXProcessor()
{
    stopTimer();
    remotejsfx::GlobalScheduler::instance().unregisterTrack(instanceId_);
    remotejsfx::MultiplexedTransport::instance().releaseMeterOwner(instanceId_);
    remotejsfx::MultiplexedTransport::instance().unregisterClient(instanceId_);
}

bool RemoteJSFXProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo()) return false;
    if (layouts.getMainInputChannelSet() != juce::AudioChannelSet::stereo()) return false;
    if (layouts.inputBuses.size() > 1)
    {
        auto sc = layouts.inputBuses[1];
        if (!sc.isDisabled() && sc != juce::AudioChannelSet::stereo()) return false;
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
    const double prevSr = currentSampleRate_.load();
    const int prevBs = currentBlockSize_.load();
    const bool srChanged = std::abs(sampleRate - prevSr) > 1.0;
    const bool bsChanged = (samplesPerBlock != prevBs);
    currentSampleRate_.store(sampleRate);
    currentBlockSize_.store(samplesPerBlock);

    const size_t needed = static_cast<size_t>(juce::jmax(4096, samplesPerBlock) * kMaxChannels);
    if (txPackD_.size() < needed) txPackD_.resize(needed, 0.0);
    if (txPackF_.size() < needed) txPackF_.resize(needed, 0.0f);
    if (remoteOutD_.size() < static_cast<size_t>(juce::jmax(4096, samplesPerBlock) * 2))
        remoteOutD_.resize(static_cast<size_t>(juce::jmax(4096, samplesPerBlock) * 2), 0.0);
    for (int ch = 0; ch < 2; ++ch)
        remoteShadowBuf_[static_cast<size_t>(ch)].assign(static_cast<size_t>(juce::jmax(4096, samplesPerBlock)), 0.0);

    localDelayLen_ = juce::jmax(1, samplesPerBlock * kPrimeBlocks);
    for (int ch = 0; ch < kMaxChannels; ++ch)
    {
        localDelayBuf_[static_cast<size_t>(ch)].assign(static_cast<size_t>(localDelayLen_ + 64), 0.0);
        if (static_cast<int>(localInD_[static_cast<size_t>(ch)].size()) < samplesPerBlock)
            localInD_[static_cast<size_t>(ch)].resize(static_cast<size_t>(samplesPerBlock), 0.0);
        if (static_cast<int>(localOutD_[static_cast<size_t>(ch)].size()) < samplesPerBlock)
            localOutD_[static_cast<size_t>(ch)].resize(static_cast<size_t>(samplesPerBlock), 0.0);
    }
    for (int ch = 0; ch < 2; ++ch)
        offlineDelayBuf_[static_cast<size_t>(ch)].assign(static_cast<size_t>(localDelayLen_ + 64), 0.0);
    offlineDelayWritePos_ = 0;
    offlineWasActive_ = false;
    prevTransportPlaying_ = false;
    lastTransportSample_ = -1;
    minValidSeq_ = 0;
    reverbResumeFadeSamples_ = 0;
    localDelayWritePos_ = 0;
    rxFifo_.reset();
    gfxFifo_.reset();
    rxPrimed_.store(false);
    prevShouldSendAndroid_ = false;
    blockCounter_ = 0;

    reportedLatencySamples_ = -1;
    updateReportedLatency();
    if (!meterHoldAfterOffline_ || std::abs(sampleRate - masterMeter_.getSampleRate()) > 1.0)
    {
        masterMeter_.reset(sampleRate);
        meterHoldAfterOffline_ = false;
        offlineMeterSawAudio_ = false;
    }
    meterL_.resize(static_cast<size_t>(juce::jmax(4096, samplesPerBlock)), 0.0f);
    meterR_.resize(static_cast<size_t>(juce::jmax(4096, samplesPerBlock)), 0.0f);
    monitorInterleaved_.resize(static_cast<size_t>(juce::jmax(4096, samplesPerBlock) * 2), 0.0f);
    // v8.31: Skip redundant script re-upload & local reload when REAPER calls
    // prepareToPlay() entering/exiting offline export on the same connection/SR/BS.
    const bool epochChanged = (remotejsfx::MultiplexedTransport::instance().getConnectionEpoch() != lastSyncedEpoch_);
    const bool needScriptResync = srChanged || epochChanged || !scriptConfirmedOnPhone_.load();
    if (srChanged || bsChanged || needScriptResync)
        pendingLocalReload_.store(true);
    if (needScriptResync)
    {
        pendingScriptSend_.store(true);
        scriptSyncedOnConn_.store(false);
    }
}

void RemoteJSFXProcessor::updateReportedLatency()
{
    const bool zeroLat = meterOnlyMode_.load(std::memory_order_relaxed)
                         && (scriptVersion_.load(std::memory_order_relaxed) == 0);
    const int target = zeroLat ? 0 : juce::jmax(0, localDelayLen_);
    if (target != reportedLatencySamples_)
    {
        reportedLatencySamples_ = target;
        setLatencySamples(target);
    }
}

void RemoteJSFXProcessor::setMeterOnlyMode(bool enabled)
{
    auto& mux = remotejsfx::MultiplexedTransport::instance();
    if (enabled)
        mux.claimMeterOwner(instanceId_);
    else
        mux.releaseMeterOwner(instanceId_);
    meterOnlyMode_.store(enabled, std::memory_order_relaxed);
    updateReportedLatency();
}

void RemoteJSFXProcessor::setListenOnlyMode(bool enabled)
{
    remotejsfx::MultiplexedTransport::instance().setListenOnlyMode(enabled);
    remotejsfx::GlobalScheduler::instance().setListenOnlyMode(enabled);
}

bool RemoteJSFXProcessor::isListenOnlyMode() const
{
    return remotejsfx::MultiplexedTransport::instance().isListenOnlyMode();
}

// v8.1: Always capture Spectrum/Loudness & Phone Monitor POST-FX (after this instance's DSP/Android writeback)
void RemoteJSFXProcessor::pushMeterAndMonitorPostFx(const juce::AudioBuffer<double>& buffer, int numSamples, int numOut, bool isOffline)
{
    auto& mux = remotejsfx::MultiplexedTransport::instance();
    const int64_t meterNowMs = juce::Time::currentTimeMillis();
    if (!isOffline && numOut > 0 && numSamples > 0)
    {
        double sumSq = 0.0;
        int cnt = 0;
        const double* pL = buffer.getReadPointer(0);
        const double* pR = buffer.getReadPointer(std::min(1, numOut - 1));
        for (int i = 0; i < numSamples; i += 8)
        {
            const double m = 0.5 * (pL[i] + pR[i]);
            sumSq += m * m;
            ++cnt;
        }
        const float meanPwr = (cnt > 0) ? static_cast<float>(sumSq / cnt) : 0.0f;
        const int rawRole = meterOnlyMode_.load(std::memory_order_relaxed) ? 2 : autoTrackRole_.load(std::memory_order_relaxed);
        mux.reportTrackPower(instanceId_, static_cast<remotejsfx::MultiplexedTransport::TrackRole>(rawRole), meanPwr, meterNowMs);
    }
    bool meterOnlyFlag = meterOnlyMode_.load(std::memory_order_relaxed);
    if (meterOnlyFlag && !mux.isMeterOwner(instanceId_))
    {
        // Another instance claimed Meter ownership; auto-uncheck this one.
        meterOnlyMode_.store(false, std::memory_order_relaxed);
        meterOnlyFlag = false;
    }
    if (meterOnlyFlag && !isOffline) mux.markMeterOnlyActive(meterNowMs);
    const bool doMeter = meterOnlyFlag;
    const bool doMon   = !isOffline && phoneMonitorEnabled_.load(std::memory_order_relaxed)
                      && (meterOnlyFlag || !mux.isAnyMeterOnlyActive(meterNowMs));
    if ((doMeter || doMon) && mux.isConnected())
    {
        if (static_cast<int>(meterL_.size()) < numSamples)
        {
            meterL_.resize(static_cast<size_t>(numSamples), 0.0f);
            meterR_.resize(static_cast<size_t>(numSamples), 0.0f);
            monitorInterleaved_.resize(static_cast<size_t>(numSamples * 2), 0.0f);
        }
        const double* sL = buffer.getReadPointer(0);
        const double* sR = buffer.getReadPointer(std::min(1, numOut - 1));
        for (int i = 0; i < numSamples; ++i)
        {
            const float l = static_cast<float>(sL[i]);
            const float r = static_cast<float>(sR[i]);
            meterL_[static_cast<size_t>(i)] = l;
            meterR_[static_cast<size_t>(i)] = r;
            monitorInterleaved_[static_cast<size_t>(i * 2)]     = l;
            monitorInterleaved_[static_cast<size_t>(i * 2 + 1)] = r;
        }
        if (doMeter)
        {
            const int64_t nowMs = juce::Time::currentTimeMillis();
            bool blockHasAudio = false;
            for (int i = 0; i < numSamples; ++i)
            {
                if (std::fabs(meterL_[static_cast<size_t>(i)]) > 1e-6f
                    || std::fabs(meterR_[static_cast<size_t>(i)]) > 1e-6f)
                {
                    blockHasAudio = true;
                    break;
                }
            }

            if (isOffline)
            {
                if (blockHasAudio && !offlineMeterSawAudio_)
                {
                    if (meterHoldAfterOffline_)
                        masterMeter_.reset(currentSampleRate_.load());
                    offlineMeterSawAudio_ = true;
                    meterHoldAfterOffline_ = true;
                }
            }
            else if (offlineMeterSawAudio_)
            {
                // Flush the very last offline export frame immediately (bypass 35ms throttle)
                // so Android locks onto the exact final Integrated LUFS / LRA / True Peak.
                remotejsfx::MeterFramePayload mf{};
                if (masterMeter_.consumeFrame(mf))
                {
                    bool vValid = false, vActive = false;
                    float vDelta = 0.0f;
                    mux.computeVocalBlend(nowMs, vValid, vActive, vDelta);
                    if (vValid) mf.flags |= 2u;
                    mf.vocal_delta_db = vDelta;
                    mf.vocal_active = vActive ? 1u : 0u;
                    lastMeterSendMs_ = nowMs;
                    mux.sendMeterFrame(mf);
                }
                offlineMeterSawAudio_ = false;
            }

            if (!isOffline && meterHoldAfterOffline_)
            {
                if (blockHasAudio)
                {
                    // User resumed real playback with audio: unfreeze and meter normally.
                    meterHoldAfterOffline_ = false;
                }
            }

            const bool shouldPush = isOffline ? (offlineMeterSawAudio_ || blockHasAudio) : !meterHoldAfterOffline_;
            if (shouldPush)
            {
                masterMeter_.pushBlock(meterL_.data(), meterR_.data(), numSamples, doMon);
                if (nowMs - lastMeterSendMs_ >= 35)
                {
                    remotejsfx::MeterFramePayload mf{};
                    if (masterMeter_.consumeFrame(mf))
                    {
                        bool vValid = false, vActive = false;
                        float vDelta = 0.0f;
                        mux.computeVocalBlend(nowMs, vValid, vActive, vDelta);
                        if (vValid) mf.flags |= 2u;
                        mf.vocal_delta_db = vDelta;
                        mf.vocal_active = vActive ? 1u : 0u;
                        lastMeterSendMs_ = nowMs;
                        mux.sendMeterFrame(mf);
                    }
                }
            }
        }
        if (doMon)
        {
            const int sr = static_cast<int>(currentSampleRate_.load());
            std::vector<float> monMono(static_cast<size_t>(numSamples));
            for (int i = 0; i < numSamples; ++i)
                monMono[static_cast<size_t>(i)] = 0.5f * (monitorInterleaved_[static_cast<size_t>(i * 2)]
                                                        + monitorInterleaved_[static_cast<size_t>(i * 2 + 1)]);
            mux.sendMonitorAudio(numSamples, 1, sr > 0 ? sr : 48000, monMono.data());
        }
    }
}

void RemoteJSFXProcessor::updateTrackProperties(const TrackProperties& properties)
{
    if (!properties.name.has_value()) return;
    const juce::String nm = properties.name->toLowerCase();
    int role = 0; // Backing
    if (nm.contains("vocal") || nm.contains("vox") || nm.contains("lead") || nm.contains("voice")
        || nm.contains("sing") || nm.contains(juce::String::fromUTF8(u8"人声"))
        || nm.contains(juce::String::fromUTF8(u8"主唱")) || nm.contains(juce::String::fromUTF8(u8"和声")))
    {
        role = 1; // Vocal
    }
    else if (nm.contains("master") || nm.contains("main") || nm.contains(juce::String::fromUTF8(u8"母带"))
             || nm.contains(juce::String::fromUTF8(u8"总输出")))
    {
        role = 2; // Master
    }
    autoTrackRole_.store(role, std::memory_order_relaxed);
}

void RemoteJSFXProcessor::releaseResources()
{
    for (int ch = 0; ch < kMaxChannels; ++ch)
        std::fill(localDelayBuf_[static_cast<size_t>(ch)].begin(), localDelayBuf_[static_cast<size_t>(ch)].end(), 0.0);
    for (int ch = 0; ch < 2; ++ch)
    {
        std::fill(remoteShadowBuf_[static_cast<size_t>(ch)].begin(), remoteShadowBuf_[static_cast<size_t>(ch)].end(), 0.0);
        std::fill(offlineDelayBuf_[static_cast<size_t>(ch)].begin(), offlineDelayBuf_[static_cast<size_t>(ch)].end(), 0.0);
    }
    localDelayWritePos_ = 0;
    offlineDelayWritePos_ = 0;
    offlineWasActive_ = false;
    prevTransportPlaying_ = false;
    lastTransportSample_ = -1;
    prevShouldSendAndroid_ = false;
    rxPrimed_.store(false);
    warmupBlocksLeft_ = 0;
    lateHoldStreak_ = 0;
    missStreak_ = 0;
    reSyncCooldown_ = 0;
    crossfadeMix_ = 0.0f;
}

static bool isIdentChar(juce::juce_wchar c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static juce::String replaceCallWithExpr(const juce::String& src,
                                        const char* fnName,
                                        const char* replacement)
{
    if (!src.contains(fnName)) return src;
    const int fnLen = static_cast<int>(std::strlen(fnName));
    const int len = src.length();
    juce::String out;
    out.preallocateBytes(static_cast<size_t>(src.getNumBytesAsUTF8()) + 32);
    int pos = 0;
    while (pos < len)
    {
        const int idx = src.indexOf(pos, fnName);
        if (idx < 0) { out += src.substring(pos); break; }
        out += src.substring(pos, idx);
        const bool leftOk = (idx == 0) || !isIdentChar(src[idx - 1]);
        int p = idx + fnLen;
        const bool rightOk = (p >= len) || !isIdentChar(src[p]);
        if (leftOk && rightOk)
        {
            while (p < len && (src[p] == ' ' || src[p] == '\t')) ++p;
            if (p < len && src[p] == '(')
            {
                int depth = 0, closeIdx = -1;
                for (int j = p; j < len; ++j)
                {
                    const juce::juce_wchar ch = src[j];
                    if (ch == '(') ++depth;
                    else if (ch == ')') { --depth; if (depth == 0) { closeIdx = j; break; } }
                }
                if (closeIdx > p)
                {
                    out += replacement;
                    pos = closeIdx + 1;
                    continue;
                }
            }
        }
        out += fnName;
        pos = idx + fnLen;
    }
    return out;
}

juce::String RemoteJSFXProcessor::sanitizeJsfxForYsfx(const juce::String& src)
{
    // Rewrite REAPER 6/7-only APIs rejected by jpcima/ysfx ONLY in memory/temp compat files,
    // never touching the user's .jsfx file on disk.
    juce::String cur = src;

    // 1. REAPER 6.74+ 2-arg slider_automate(mask, end_touch) -> slider_automate(mask)
    if (cur.contains("slider_automate"))
    {
        juce::String out;
        out.preallocateBytes(static_cast<size_t>(cur.getNumBytesAsUTF8()) + 16);
        int pos = 0;
        const int len = cur.length();
        while (pos < len)
        {
            const int idx = cur.indexOf(pos, "slider_automate");
            if (idx < 0) { out += cur.substring(pos); break; }
            out += cur.substring(pos, idx);
            int p = idx + 15;
            while (p < len && (cur[p] == ' ' || cur[p] == '\t')) ++p;
            if (p < len && cur[p] == '(')
            {
                int depth = 0, commaIdx = -1, closeIdx = -1;
                for (int j = p; j < len; ++j)
                {
                    const juce::juce_wchar ch = cur[j];
                    if (ch == '(') ++depth;
                    else if (ch == ')') { --depth; if (depth == 0) { closeIdx = j; break; } }
                    else if (ch == ',' && depth == 1 && commaIdx < 0) commaIdx = j;
                }
                if (closeIdx > p && commaIdx > p)
                {
                    out += "slider_automate" + cur.substring(idx + 15, commaIdx) + ")";
                    pos = closeIdx + 1;
                    continue;
                }
            }
            out += "slider_automate";
            pos = idx + 15;
        }
        cur = out;
    }

    // 2. REAPER 6/7 host-inspection APIs missing from jpcima/ysfx (e.g. Tukan Inline Channel S2)
    cur = replaceCallWithExpr(cur, "get_host_placement", "0");
    cur = replaceCallWithExpr(cur, "get_host_numchan", "num_ch");
    cur = replaceCallWithExpr(cur, "set_host_numchan", "0");

    // 3. Tukan SumChannel S2 typo: `selection_type` is never assigned (always 0), so
    //    `comp_selection != comp_selection_old` stays true and calls init_knobs() every @gfx frame
    //    for any compressor other than Strip Compressor (comp_selection == 0).
    if (cur.contains("comp_selection_old = selection_type"))
        cur = cur.replace("comp_selection_old = selection_type", "comp_selection_old = comp_selection");
    return cur;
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
    {
        primarySourceMissing_.store(false, std::memory_order_relaxed);
        return;
    }

    // v8.40: If original JSFX file was deleted from disk, release DSP immediately instead of running a temp copy
    juce::File targetFile(scriptPath);
    if (scriptPath.isNotEmpty() && !targetFile.existsAsFile())
    {
        primarySourceMissing_.store(true, std::memory_order_relaxed);
        RJ_LOG("JSFX_MISSING", "inst=" + juce::String(instanceId_) + " path=" + scriptPath);
        return;
    }
    primarySourceMissing_.store(false, std::memory_order_relaxed);

    localConfig_.reset(ysfx_config_new());
    ysfx_register_builtin_audio_formats(localConfig_.get());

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

    bool localOk = ysfx_load_file(localFx_.get(), targetFile.getFullPathName().toRawUTF8(), 0) &&
                   ysfx_compile(localFx_.get(), ysfx_compile_no_gfx | ysfx_compile_no_serialize);
    if (!localOk)
    {
        const auto sanitized = sanitizeJsfxForYsfx(scriptSource);
        if (sanitized != scriptSource)
        {
            const juce::File origDir = juce::File(scriptPath).getParentDirectory();
            juce::File compatFile = origDir.isDirectory()
                ? origDir.getChildFile(".remotejsfx_local_compat_" + juce::String(instanceId_) + ".jsfx")
                : juce::File::getSpecialLocation(juce::File::tempDirectory)
                      .getChildFile("remotejsfx_local_compat_" + juce::String(instanceId_) + ".jsfx");
            bool wroteCompat = compatFile.replaceWithText(sanitized);
            if (!wroteCompat && origDir.isDirectory())
            {
                compatFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                                 .getChildFile("remotejsfx_local_compat_" + juce::String(instanceId_) + ".jsfx");
                wroteCompat = compatFile.replaceWithText(sanitized);
            }
            if (wroteCompat)
            {
                localFx_.reset(ysfx_new(localConfig_.get()));
                ysfx_set_sample_rate(localFx_.get(), sr > 0.0 ? sr : 48000.0);
                ysfx_set_block_size(localFx_.get(), bs > 0 ? static_cast<uint32_t>(bs) : 2048);
                localOk = ysfx_load_file(localFx_.get(), compatFile.getFullPathName().toRawUTF8(), 0) &&
                          ysfx_compile(localFx_.get(), ysfx_compile_no_gfx | ysfx_compile_no_serialize);
                compatFile.deleteFile();
            }
        }
    }
    if (localOk)
    {
        // Push saved slider values BEFORE ysfx_init so @init & initial @slider see exact saved state
        for (int i = 0; i < kMaxSliders; ++i)
            ysfx_slider_set_value(localFx_.get(), static_cast<uint32_t>(i),
                                  static_cast<double>(getSliderRawValue(i)), true);
        ysfx_init(localFx_.get());
    }
    else
    {
        localFx_.reset();
    }
}

void RemoteJSFXProcessor::onRemoteAudio(uint32_t seqId, int numSamples, int numChannels,
                                        bool isDouble, const uint8_t* data, size_t bytes, float rttMs, float procMs)
{
    lastRttMs_.store(rttMs);
    if (procMs > 0.01f)
        androidCostMs_.store(androidCostMs_.load() > 0.01f ? (androidCostMs_.load() * 0.8f + procMs * 0.2f) : procMs);
    const double sr = currentSampleRate_.load();
    const float budget = (sr > 0.0) ? static_cast<float>((numSamples / sr) * 1000.0) : 42.67f;
    const int64_t nowMs = juce::Time::currentTimeMillis();
    auto& muxRef = remotejsfx::MultiplexedTransport::instance();
    if (!muxRef.isInOfflineOrCooldown(nowMs, 2500))
        remotejsfx::GlobalScheduler::instance().reportStableBlock(remotejsfx::kDefaultPort, rttMs, budget, muxRef.getBandwidthMBs());

    int wStart1, wSize1, wStart2, wSize2;
    rxFifo_.prepareToWrite(1, wStart1, wSize1, wStart2, wSize2);
    if (wSize1 > 0)
    {
        auto& outSlot = rxSlots_[static_cast<size_t>(wStart1)];
        outSlot.seqId = seqId;
        outSlot.numSamples = numSamples;
        outSlot.numChannels = numChannels;
        outSlot.isDouble = isDouble;
        if (isDouble)
        {
            const size_t cnt = bytes / sizeof(double);
            if (outSlot.interleavedD.size() < cnt) outSlot.interleavedD.resize(cnt);
            std::memcpy(outSlot.interleavedD.data(), data, bytes);
        }
        else
        {
            const size_t cnt = bytes / sizeof(float);
            if (outSlot.interleavedF.size() < cnt) outSlot.interleavedF.resize(cnt);
            std::memcpy(outSlot.interleavedF.data(), data, bytes);
        }
        rxFifo_.finishedWrite(1);
    }
    else
    {
        rxFifo_.finishedWrite(0);
    }
}

void RemoteJSFXProcessor::syncScriptAndParams()
{
    auto& mux = remotejsfx::MultiplexedTransport::instance();
    if (!mux.isConnected())
    {
        scriptSyncedOnConn_.store(false);
        scriptConfirmedOnPhone_.store(false);
        sandboxParamsSyncedOnConn_.store(false, std::memory_order_relaxed);
        return;
    }

    const uint32_t curEpoch = mux.getConnectionEpoch();
    if (curEpoch != lastSyncedEpoch_)
    {
        lastSyncedEpoch_ = curEpoch;
        scriptSyncedOnConn_.store(false);
        scriptConfirmedOnPhone_.store(false);
        sandboxParamsSyncedOnConn_.store(false, std::memory_order_relaxed);
        scriptRetryCount_.store(0);
        {
            std::lock_guard<std::mutex> rlk(rackMutex_);
            for (auto& sl : rackSlots_) sl.scriptSynced = false;
        }
        chainOrderDirty_.store(true, std::memory_order_relaxed);
        // v8.0 (#10): Stagger concurrent multi-track LoadScript/SCRIPT_ACK bursts on reconnect
        const int64_t staggerMs = static_cast<int64_t>(instanceId_ % 6u) * 45;
        nextScriptRetryMs_.store(juce::Time::currentTimeMillis() + staggerMs);
    }

    const int64_t syncNow = juce::Time::currentTimeMillis();
    const bool retryReady = (syncNow >= nextScriptRetryMs_.load());
    if (retryReady && (pendingScriptSend_.exchange(false) || !scriptSyncedOnConn_.load()))
    {
        juce::String scriptCopy;
        std::vector<DepFileEntry> depsCopy;
        {
            std::lock_guard<std::mutex> lock(metaMutex_);
            scriptCopy = sanitizeJsfxForYsfx(loadedScriptSource_);
            depsCopy = depFiles_;
        }
        if (scriptCopy.isNotEmpty())
        {
            std::vector<uint8_t> buf;
            for (const auto& dep : depsCopy)
            {
                auto relUtf8 = dep.relPath.toRawUTF8();
                auto relLen = static_cast<uint16_t>(std::strlen(relUtf8));
                auto dataLen = static_cast<uint32_t>(dep.data.getSize());
                buf.resize(sizeof(remotejsfx::LoadDepFileHeader) + relLen + dataLen);
                auto* dh = reinterpret_cast<remotejsfx::LoadDepFileHeader*>(buf.data());
                dh->rel_path_len = relLen;
                dh->reserved = 0;
                dh->data_len = dataLen;
                std::memcpy(buf.data() + sizeof(*dh), relUtf8, relLen);
                if (dataLen > 0) std::memcpy(buf.data() + sizeof(*dh) + relLen, dep.data.getData(), dataLen);
                mux.sendPacket(remotejsfx::MsgType::LoadDepFile, 0, instanceId_, buf.data(), static_cast<uint32_t>(buf.size()));
            }

            auto utf8 = scriptCopy.toRawUTF8();
            auto len = static_cast<uint32_t>(std::strlen(utf8));
            buf.resize(sizeof(remotejsfx::LoadScriptPayloadHeader) + len);
            auto* lhdr = reinterpret_cast<remotejsfx::LoadScriptPayloadHeader*>(buf.data());
            lhdr->sample_rate = currentSampleRate_.load();
            lhdr->block_size = static_cast<uint32_t>(currentBlockSize_.load());
            lhdr->channels = static_cast<uint16_t>(getTotalNumInputChannels());
            lhdr->reserved = 0;
            std::memcpy(buf.data() + sizeof(*lhdr), utf8, len);

            if (mux.sendPacket(remotejsfx::MsgType::LoadScript, 0, instanceId_, buf.data(), static_cast<uint32_t>(buf.size())))
            {
                scriptSyncedOnConn_.store(true);
                std::lock_guard<std::mutex> lock(metaMutex_);
                for (int i = 0; i < kMaxSliders; ++i)
                    if (sliderMetas_[static_cast<size_t>(i)].active)
                        pendingParamDirty_[static_cast<size_t>(i)].store(true);
            }
        }
    }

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
                if (isActive) mappedVal = m.minVal + norm * (m.maxVal - m.minVal);
            }
            if (!isActive) continue;
            remotejsfx::SetParamPayload p{};
            p.slider_index = static_cast<uint16_t>(i);
            p.value = mappedVal;
            mux.sendPacket(remotejsfx::MsgType::SetParam, 0, instanceId_, &p, sizeof(p));
        }
    }

    // v8.2 / v8.34: Sync extra Rack slots (subInstanceId >= 10000) and ChainOrder only after CONN_OK handshake
    if (mux.isSessionVerified())
    {
        std::vector<RackSlot> toSend;
        {
            std::lock_guard<std::mutex> rlk(rackMutex_);
            for (auto& sl : rackSlots_)
            {
                if (sl.subInstanceId != instanceId_ && !sl.isSandbox && !sl.scriptSynced && sl.source.isNotEmpty())
                {
                    toSend.push_back(sl);
                }
            }
        }
        for (const auto& sl : toSend)
        {
            std::vector<uint8_t> buf;
            for (const auto& dep : sl.deps)
            {
                auto relUtf8 = dep.relPath.toRawUTF8();
                auto relLen = static_cast<uint16_t>(std::strlen(relUtf8));
                auto dataLen = static_cast<uint32_t>(dep.data.getSize());
                buf.resize(sizeof(remotejsfx::LoadDepFileHeader) + relLen + dataLen);
                auto* dh = reinterpret_cast<remotejsfx::LoadDepFileHeader*>(buf.data());
                dh->rel_path_len = relLen;
                dh->reserved = 0;
                dh->data_len = dataLen;
                std::memcpy(buf.data() + sizeof(*dh), relUtf8, relLen);
                if (dataLen > 0) std::memcpy(buf.data() + sizeof(*dh) + relLen, dep.data.getData(), dataLen);
                mux.sendPacket(remotejsfx::MsgType::LoadDepFile, 0, sl.subInstanceId, buf.data(), static_cast<uint32_t>(buf.size()));
            }
            juce::String clean = sanitizeJsfxForYsfx(sl.source);
            auto utf8 = clean.toRawUTF8();
            auto len = static_cast<uint32_t>(std::strlen(utf8));
            buf.resize(sizeof(remotejsfx::LoadScriptPayloadHeader) + len);
            auto* lhdr = reinterpret_cast<remotejsfx::LoadScriptPayloadHeader*>(buf.data());
            lhdr->sample_rate = currentSampleRate_.load();
            lhdr->block_size = static_cast<uint32_t>(currentBlockSize_.load());
            lhdr->channels = static_cast<uint16_t>(getTotalNumInputChannels());
            lhdr->reserved = 0;
            std::memcpy(buf.data() + sizeof(*lhdr), utf8, len);
            if (mux.sendPacket(remotejsfx::MsgType::LoadScript, 0, sl.subInstanceId, buf.data(), static_cast<uint32_t>(buf.size())))
            {
                // v8.14: Replay non-primary slot's own slider values to Android so project restore / reconnect stays in sync
                if (sl.sliderValuesInit)
                {
                    auto metas = parseSliderMetasFromSource(sl.source);
                    for (int si = 0; si < kMaxSliders; ++si)
                    {
                        if (!metas[static_cast<size_t>(si)].active) continue;
                        remotejsfx::SetParamPayload sp{};
                        sp.slider_index = static_cast<uint16_t>(si);
                        sp.value = sl.sliderValues[static_cast<size_t>(si)];
                        mux.sendPacket(remotejsfx::MsgType::SetParam, 0, sl.subInstanceId, &sp, sizeof(sp));
                    }
                }
                RJ_LOG("RACK_SYNC", "inst=" + juce::String(instanceId_) + " sub=" + juce::String(sl.subInstanceId)
                    + " name=" + sl.name + " deps=" + juce::String(static_cast<int>(sl.deps.size())));
                std::lock_guard<std::mutex> rlk(rackMutex_);
                for (auto& rs : rackSlots_)
                    if (rs.subInstanceId == sl.subInstanceId) rs.scriptSynced = true;
                chainOrderDirty_.store(true, std::memory_order_relaxed);
            }
        }
        if (chainOrderDirty_.exchange(false, std::memory_order_relaxed))
            pushChainOrderToPhone();
    }

    // Re-sync saved Sandbox Reverb room/settings to phone on project reload, toggle ON, or reconnect
    // (runs on timer/message thread even when the plugin UI window is closed).
    if (sandboxEnabled_.load(std::memory_order_relaxed)
        && scriptVersion_.load(std::memory_order_relaxed) == 0
        && !meterOnlyMode_.load(std::memory_order_relaxed)
        && !sandboxParamsSyncedOnConn_.load(std::memory_order_relaxed))
    {
        remotejsfx::SandboxParamsPayload sp{};
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(sandboxStateMutex_);
            if (hasSavedSandboxParams_)
            {
                sp = savedSandboxParams_;
                have = true;
            }
        }
        if (have)
        {
            mux.sendSandboxParams(instanceId_, sp);
            sandboxParamsSyncedOnConn_.store(true, std::memory_order_relaxed);
        }
    }
}

void RemoteJSFXProcessor::timerCallback()
{
    if (pendingLocalReload_.exchange(false))
        reloadLocalFx();

    syncScriptAndParams();

    auto& mux = remotejsfx::MultiplexedTransport::instance();
    remotejsfx::GlobalScheduler::TrackSnapshot st;
    st.instanceId = instanceId_;
    st.port = remotejsfx::kDefaultPort;
    st.connected = mux.isConnected() && scriptConfirmedOnPhone_.load();
    st.onAndroid = activeRouteAndroid_.load();
    st.isOfflineRender = isNonRealtime();
    st.isPinnedToPhone = (scriptVersion_.load(std::memory_order_relaxed) == 0 && !meterOnlyMode_.load(std::memory_order_relaxed) && sandboxEnabled_.load(std::memory_order_relaxed));
    st.isSilent = inputSilent_.load();
    const double sr = currentSampleRate_.load();
    const int bs = currentBlockSize_.load();
    st.blockBudgetMs = (sr > 0.0) ? static_cast<float>((bs / sr) * 1000.0) : 42.67f;
    st.localCostMs = localCostMs_.load();
    st.androidCostMs = androidCostMs_.load();
    st.lastRttMs = lastRttMs_.load();
    st.curBandwidthMBs = mux.getBandwidthMBs();
    st.compRatio = static_cast<float>(mux.getCompRatioPct()) * 0.01f;
    st.pluginName = getLoadedScriptName();
    st.nowMs = juce::Time::currentTimeMillis();

    auto dec = remotejsfx::GlobalScheduler::instance().evaluate(st);
    tracksOnPhone_.store(dec.tracksOnPhone);
    totalTracks_.store(dec.totalTracks);

    wantAndroid_.store(dec.useAndroid);
    preWarmLocal_.store(dec.preWarmLocal);
    if (scriptConfirmedOnPhone_.load() && !activeRouteAndroid_.load() && !takeoverDiagLogged_
        && lastScriptAckMs_ > 0 && (st.nowMs - lastScriptAckMs_) > 1200)
    {
        takeoverDiagLogged_ = true;
        RJ_LOG("TAKEOVER_WAIT", "inst=" + juce::String(instanceId_)
            + " want=" + juce::String(wantAndroid_.load() ? 1 : 0)
            + " rxQ=" + juce::String(rxFifo_.getNumReady())
            + " cd=" + juce::String(reSyncCooldown_)
            + " warm=" + juce::String(warmupBlocksLeft_)
            + " sil=" + juce::String(inputSilent_.load() ? 1 : 0));
    }
    useDoubleTransport_.store(dec.useDoublePrecision);
    isHeavyTrack_.store(dec.coreClass == 1);

    if (mux.isConnected())
    {
        remotejsfx::ControlHintPayload hint{};
        hint.adpf_enabled = dec.adpfEnabled ? 1 : 0;
        hint.sustained_perf = dec.sustainedPerf ? 1 : 0;
        hint.core_class = dec.coreClass;
        hint.is_offline_render = st.isOfflineRender ? 1 : 0;
        mux.sendPacket(remotejsfx::MsgType::ControlHint, 0, instanceId_, &hint, sizeof(hint));
    }
}

std::array<SliderMeta, RemoteJSFXProcessor::kMaxSliders> RemoteJSFXProcessor::parseSliderMetasFromSource(const juce::String& source)
{
    std::array<SliderMeta, kMaxSliders> parsed;
    juce::StringArray lines;
    lines.addLines(source);

    for (const auto& rawLine : lines)
    {
        auto line = rawLine.trim();
        if (line.startsWithIgnoreCase("desc:")) continue;
        if (line.startsWithChar('@')) break;
        if (!line.startsWithIgnoreCase("slider")) continue;

        int colonIdx = line.indexOfChar(':');
        if (colonIdx <= 6) continue;
        int sliderNum = line.substring(6, colonIdx).getIntValue();
        if (sliderNum < 1 || sliderNum > kMaxSliders) continue;

        auto rest = line.substring(colonIdx + 1);
        int ltIdx = rest.indexOfChar('<');
        int gtIdx = rest.indexOfChar('>');
        if (ltIdx < 0 || gtIdx <= ltIdx) continue;

        auto& meta = parsed[static_cast<size_t>(sliderNum - 1)];
        meta.active = true;
        auto defStr = rest.substring(0, ltIdx).trim();
        const int eqIdx = defStr.indexOfChar('=');
        if (eqIdx >= 0) defStr = defStr.substring(eqIdx + 1).trim();
        meta.defaultVal = defStr.getFloatValue();
        auto rangeStr = rest.substring(ltIdx + 1, gtIdx);
        int braceOpen = rangeStr.indexOfChar('{');
        int braceClose = rangeStr.indexOfChar('}');
        if (braceOpen >= 0 && braceClose > braceOpen)
        {
            meta.enumLabels = juce::StringArray::fromTokens(rangeStr.substring(braceOpen + 1, braceClose), ",", "");
            for (auto& s : meta.enumLabels) s = s.trim();
            rangeStr = rangeStr.substring(0, braceOpen).trim();
        }
        auto rangeTokens = juce::StringArray::fromTokens(rangeStr, ",", "");
        if (rangeTokens.size() >= 2)
        {
            meta.minVal = rangeTokens[0].trim().getFloatValue();
            meta.maxVal = rangeTokens[1].trim().getFloatValue();
            if (rangeTokens.size() >= 3) meta.step = rangeTokens[2].trim().getFloatValue();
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
        if (meta.name.isEmpty()) meta.name = "Slider " + juce::String(sliderNum);
    }
    return parsed;
}

void RemoteJSFXProcessor::parseJsfxSliders(const juce::String& source, bool applyDefaults)
{
    auto parsed = parseSliderMetasFromSource(source);

    {
        std::lock_guard<std::mutex> lock(metaMutex_);
        sliderMetas_ = parsed;
    }

    if (applyDefaults)
    {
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
}

std::vector<DepFileEntry> RemoteJSFXProcessor::collectDependenciesForFile(const juce::File& scriptFile, const juce::String& source)
{
    std::vector<DepFileEntry> deps;
    auto baseDir = scriptFile.getParentDirectory();
    juce::StringArray seen;

    std::function<void(const juce::File&, const juce::String&, int)> walk =
        [&](const juce::File& curFile, const juce::String& curSource, int depth) {
            if (depth > 8) return;
            auto curDir = curFile.getParentDirectory();
            auto lines = juce::StringArray::fromLines(curSource);

            auto tryAdd = [&](const juce::String& rel) {
                auto clean = rel.trim().unquoted().replaceCharacter('\\', '/');
                if (clean.isEmpty() || seen.contains(clean)) return;
                // Android runs ysfx_compile_no_gfx; skip pure UI image sprites to save bandwidth & flash I/O
                const auto ext = juce::File::createFileWithoutCheckingPath(clean).getFileExtension().toLowerCase();
                if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".gif" || ext == ".webp" || ext == ".svg")
                    return;

                // Resolve relative to current include file first, then script root dir
                juce::File candidate = curDir.getChildFile(clean);
                if (!candidate.existsAsFile())
                    candidate = baseDir.getChildFile(clean);
                // v8.35: Fallback recursive search up to Effects root (max 4 parent levels)
                // Fixes Tukan / suite plugins importing shared .jsfx-inc from sibling/parent folders (e.g. EQT-2Kan S2).
                if (!candidate.existsAsFile())
                {
                    const auto leafName = juce::File::createFileWithoutCheckingPath(clean).getFileName();
                    juce::File searchRoot = baseDir;
                    for (int up = 0; up < 4; ++up)
                    {
                        auto parent = searchRoot.getParentDirectory();
                        if (!parent.isDirectory() || parent == searchRoot) break;
                        searchRoot = parent;
                        if (searchRoot.getFileName().equalsIgnoreCase("Effects")) break;
                    }
                    if (searchRoot.isDirectory() && leafName.isNotEmpty())
                    {
                        juce::Array<juce::File> matches;
                        searchRoot.findChildFiles(matches, juce::File::findFiles, true, leafName);
                        for (const auto& m : matches)
                        {
                            if (m.existsAsFile() && m.getSize() < 8 * 1024 * 1024)
                            {
                                candidate = m;
                                break;
                            }
                        }
                    }
                }
                if (!candidate.existsAsFile() || candidate.getSize() >= 8 * 1024 * 1024)
                    return;

                // v8.15: Keep exact path relative to script root (baseDir) so nested imports inside subdirs
                // (e.g. S2GFX/tk_lib.jsfx-inc importing another file) land in the right directory on Android.
                juce::String relOut = candidate.getRelativePathFrom(baseDir).replaceCharacter('\\', '/');
                if (relOut.isEmpty() || relOut.startsWith("../"))
                    relOut = clean;
                if (seen.contains(relOut)) return;
                seen.add(relOut);
                DepFileEntry e;
                e.relPath = relOut;
                const bool isJsfxInc = (ext == ".jsfx-inc" || ext == ".jsfx" || ext == ".txt-inc");
                if (isJsfxInc)
                {
                    const juce::String rawInc = candidate.loadFileAsString();
                    const juce::String cleanInc = sanitizeJsfxForYsfx(rawInc);
                    const auto utf8 = cleanInc.toRawUTF8();
                    e.data.append(utf8, std::strlen(utf8));
                    deps.push_back(std::move(e));
                    // Recurse into nested imports inside .jsfx-inc (v8.8)
                    walk(candidate, rawInc, depth + 1);
                }
                else
                {
                    candidate.loadFileAsData(e.data);
                    deps.push_back(std::move(e));
                }
            };

            for (const auto& raw : lines)
            {
                auto line = raw.trim();
                if (line.startsWithIgnoreCase("import ")) tryAdd(line.substring(7));
                else if (line.startsWithIgnoreCase("filename:"))
                {
                    auto comma = line.indexOfChar(',');
                    if (comma > 0) tryAdd(line.substring(comma + 1));
                }
            }
        };

    walk(scriptFile, source, 0);

    return deps;
}

void RemoteJSFXProcessor::scanDependencies(const juce::File& scriptFile, const juce::String& source)
{
    auto deps = collectDependenciesForFile(scriptFile, source);
    std::lock_guard<std::mutex> lock(metaMutex_);
    depFiles_ = std::move(deps);
}

bool RemoteJSFXProcessor::loadJsfxFile(const juce::File& file)
{
    if (!file.existsAsFile()) return false;
    auto src = file.loadFileAsString();
    {
        std::lock_guard<std::mutex> lock(metaMutex_);
        loadedScriptSource_ = src;
        loadedScriptName_ = file.getFileName();
        loadedScriptPath_ = file.getFullPathName();
        exportWarning_.clear();
    }
    scanDependencies(file, src);
    parseJsfxSliders(src);
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        ensurePrimaryRackSlotLocked();
        selectedRackSlot_.store(0, std::memory_order_relaxed);
        rackVersion_.fetch_add(1, std::memory_order_relaxed);
    }
    scriptRetryCount_.store(0);
    nextScriptRetryMs_.store(0);
    scriptVersion_.fetch_add(1);
    pendingLocalReload_.store(true);
    pendingScriptSend_.store(true);
    return true;
}

juce::String RemoteJSFXProcessor::getLoadedScriptName() const { std::lock_guard<std::mutex> lock(metaMutex_); return loadedScriptName_; }
juce::String RemoteJSFXProcessor::getLoadedScriptPath() const { std::lock_guard<std::mutex> lock(metaMutex_); return loadedScriptPath_; }
juce::String RemoteJSFXProcessor::getLoadedScriptSource() const { std::lock_guard<std::mutex> lock(metaMutex_); return loadedScriptSource_; }
juce::String RemoteJSFXProcessor::getExportWarning() const { std::lock_guard<std::mutex> lock(metaMutex_); return exportWarning_; }
void RemoteJSFXProcessor::clearExportWarning() { std::lock_guard<std::mutex> lock(metaMutex_); exportWarning_.clear(); }
std::array<SliderMeta, RemoteJSFXProcessor::kMaxSliders> RemoteJSFXProcessor::getSliderMetas() const { std::lock_guard<std::mutex> lock(metaMutex_); return sliderMetas_; }

float RemoteJSFXProcessor::getSliderRawValue(int sliderIndex) const
{
    if (sliderIndex < 0 || sliderIndex >= kMaxSliders) return 0.0f;
    float norm = pendingParamValues_[static_cast<size_t>(sliderIndex)].load();
    std::lock_guard<std::mutex> lock(metaMutex_);
    const auto& m = sliderMetas_[static_cast<size_t>(sliderIndex)];
    if (m.active && m.maxVal > m.minVal) return m.minVal + norm * (m.maxVal - m.minVal);
    return norm;
}

void RemoteJSFXProcessor::setSliderRawValueFromUi(int sliderIndex, float rawValue)
{
    if (sliderIndex < 0 || sliderIndex >= kMaxSliders) return;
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
    if (!parameterID.startsWith("slider_")) return;
    int idx = parameterID.fromFirstOccurrenceOf("slider_", false, false).getIntValue();
    if (idx >= 0 && idx < kMaxSliders)
    {
        pendingParamValues_[static_cast<size_t>(idx)].store(newValue);
        pendingParamDirty_[static_cast<size_t>(idx)].store(true);
        localParamDirty_[static_cast<size_t>(idx)].store(true);
    }
}

void RemoteJSFXProcessor::processLocalDouble(const double* const* inChs, double* const* outChs, int numSamples, int numCh)
{
    bool primaryBypassed = false;
    {
        std::unique_lock<std::mutex> rlk(rackMutex_, std::try_to_lock);
        if (rlk.owns_lock())
        {
            for (const auto& sl : rackSlots_)
                if (sl.subInstanceId == instanceId_) { primaryBypassed = sl.bypassed; break; }
        }
    }
    if (primaryBypassed)
    {
        for (int ch = 0; ch < 2; ++ch)
            std::memcpy(outChs[ch], inChs[ch], static_cast<size_t>(numSamples) * sizeof(double));
        return;
    }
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
                                  static_cast<double>(getSliderRawValue(i)), true);
    }

    const double* ins[4] = { inChs[0], inChs[1], numCh > 2 ? inChs[2] : inChs[0], numCh > 3 ? inChs[3] : inChs[1] };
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
    if (numSamples <= 0 || numOut <= 0) return;

    double peak = 0.0;
    for (int ch = 0; ch < numOut; ++ch)
    {
        const double* s = buffer.getReadPointer(ch);
        for (int i = 0; i < numSamples; i += 8)
            peak = std::max(peak, std::abs(s[i]));
    }
    if (peak < 1e-6) silentBlockStreak_ = std::min(silentBlockStreak_ + 1, 200);
    else silentBlockStreak_ = 0;
    inputSilent_.store(silentBlockStreak_ > 48);

    if (gfxCaptureEnabled_.load(std::memory_order_relaxed))
    {
        int gStart1, gSize1, gStart2, gSize2;
        gfxFifo_.prepareToWrite(1, gStart1, gSize1, gStart2, gSize2);
        if (gSize1 > 0)
        {
            auto& gslot = gfxSlots_[static_cast<size_t>(gStart1)];
            const int gfxCh = (totalIn > 2) ? 4 : 2;
            const size_t needed = static_cast<size_t>(numSamples * gfxCh);
            if (gslot.interleavedF.size() < needed)
                gslot.interleavedF.resize(needed, 0.0f);
            gslot.numSamples = numSamples;
            gslot.numChannels = gfxCh;
            for (int ch = 0; ch < gfxCh; ++ch)
            {
                const bool hasCh = (ch < buffer.getNumChannels());
                const double* s = hasCh ? buffer.getReadPointer(ch) : nullptr;
                for (int i = 0; i < numSamples; ++i)
                    gslot.interleavedF[static_cast<size_t>(i * gfxCh + ch)] = hasCh ? static_cast<float>(s[i]) : 0.0f;
            }
            gfxFifo_.finishedWrite(1);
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

    auto& mux = remotejsfx::MultiplexedTransport::instance();
    // Lightweight UI-only peak meter for audio-reactive reverb rays (zero DSP processing)
    {
        float pL = 0.0f, pR = 0.0f;
        const int nIn = buffer.getNumChannels();
        if (nIn > 0) {
            const auto* ch0 = buffer.getReadPointer(0);
            const auto* ch1 = buffer.getReadPointer(std::min(1, nIn - 1));
            for (int i = 0; i < numSamples; i += 4) {
                const float al = static_cast<float>(std::fabs(ch0[i]));
                const float ar = static_cast<float>(std::fabs(ch1[i]));
                if (al > pL) pL = al;
                if (ar > pR) pR = ar;
            }
        }
        float curL = inputEnvPeakL_.load(std::memory_order_relaxed);
        while (pL > curL && !inputEnvPeakL_.compare_exchange_weak(curL, pL, std::memory_order_relaxed)) {}
        float curR = inputEnvPeakR_.load(std::memory_order_relaxed);
        while (pR > curR && !inputEnvPeakR_.compare_exchange_weak(curR, pR, std::memory_order_relaxed)) {}
    }
    const uint32_t curSeq = ++blockCounter_;
    const bool isOffline = isNonRealtime();
    const bool isReverbMode = (scriptVersion_.load(std::memory_order_relaxed) == 0)
                              && !meterOnlyMode_.load(std::memory_order_relaxed)
                              && sandboxEnabled_.load(std::memory_order_relaxed);
    const bool hasActiveDsp = (scriptVersion_.load(std::memory_order_relaxed) > 0) || isReverbMode;
    const bool connReady = hasActiveDsp && mux.isConnected() && (scriptConfirmedOnPhone_.load() || isReverbMode);


    // Sync reverse phone-speaker monitor toggle from Android ONLY on the active '频谱/响度' (meterOnly) bus
    // (so loading RemoteJSFX on multiple tracks never causes all tracks to collide in the monitor stream).
    {
        const uint32_t rMonSeq = mux.getRemoteMonitorSeq();
        if (rMonSeq != lastRemoteMonSeq_)
        {
            lastRemoteMonSeq_ = rMonSeq;
            const bool remoteOn = mux.isRemoteMonitorEnabled();
            if (!remoteOn || meterOnlyMode_.load(std::memory_order_relaxed))
                phoneMonitorEnabled_.store(remoteOn, std::memory_order_relaxed);
        }
    }

    // v8.1: Enforce global single-owner Meter mutual exclusion (auto-uncheck if another instance took over)
    bool meterOnlyFlag = meterOnlyMode_.load(std::memory_order_relaxed);
    if (meterOnlyFlag && !mux.isMeterOwner(instanceId_))
    {
        meterOnlyMode_.store(false, std::memory_order_relaxed);
        meterOnlyFlag = false;
    }

    // Meter-only pass-through MUST always bypass localDelayBuf_ with 0-sample PDC,
    // whether the phone is connected or disconnected (fixes 256ms metronome drift!).
    if (meterOnlyFlag && scriptVersion_.load(std::memory_order_relaxed) == 0)
    {
        if (reportedLatencySamples_ != 0)
            updateReportedLatency();
        activeRouteAndroid_.store(false);
        pushMeterAndMonitorPostFx(buffer, numSamples, numOut, isOffline);
        return;
    }

    // --- Transport stop / seek detection (online only) ---
    bool isTransportPlaying = true;
    bool transportResetNeeded = false;
    if (!isOffline)
    {
        if (offlineWasActive_)
        {
            const int64_t endNow = juce::Time::currentTimeMillis();
            mux.setOfflineActive(false, endNow);
            remotejsfx::GlobalScheduler::instance().reportOfflineActivity(remotejsfx::kDefaultPort, false, endNow);
        }
        offlineWasActive_ = false;
        if (auto* ph = getPlayHead())
        {
            if (auto pos = ph->getPosition())
            {
                isTransportPlaying = pos->getIsPlaying();
                const auto curPosSample = pos->getTimeInSamples();
                if (prevTransportPlaying_ && !isTransportPlaying)
                    transportResetNeeded = true;
                else if (!prevTransportPlaying_ && isTransportPlaying)
                {
                    transportResetNeeded = true;
                    remotejsfx::GlobalScheduler::instance().reportPlaybackWakeGrace(
                        remotejsfx::kDefaultPort, juce::Time::currentTimeMillis());
                }
                if (curPosSample.hasValue())
                {
                    const int64_t sPos = *curPosSample;
                    if (lastTransportSample_ >= 0 && isTransportPlaying)
                    {
                        const int64_t delta = sPos - lastTransportSample_;
                        if (delta < 0 || delta > static_cast<int64_t>(numSamples) * 3)
                            transportResetNeeded = true;
                    }
                    lastTransportSample_ = sPos;
                }
                prevTransportPlaying_ = isTransportPlaying;
            }
        }
        if (transportResetNeeded)
        {
            const int ready = rxFifo_.getNumReady();
            if (ready > 0)
            {
                int rStart1, rSize1, rStart2, rSize2;
                rxFifo_.prepareToRead(ready, rStart1, rSize1, rStart2, rSize2);
                rxFifo_.finishedRead(rSize1 + rSize2);
            }
            for (int ch = 0; ch < kMaxChannels; ++ch)
                std::fill(localDelayBuf_[static_cast<size_t>(ch)].begin(), localDelayBuf_[static_cast<size_t>(ch)].end(), 0.0);
            for (int ch = 0; ch < 2; ++ch)
                std::fill(remoteShadowBuf_[static_cast<size_t>(ch)].begin(), remoteShadowBuf_[static_cast<size_t>(ch)].end(), 0.0);
            localDelayWritePos_ = 0;
            crossfadeMix_ = 0.0f;
            rxPrimed_.store(false);
            warmupBlocksLeft_ = isTransportPlaying ? (isReverbMode ? 2 : 3) : 0;
            lateHoldStreak_ = 0;
            missStreak_ = 0;
            reSyncCooldown_ = 0;
            minValidSeq_ = curSeq; // Discard stale pre-stop in-flight packets silently
            reverbResumeFadeSamples_ = isTransportPlaying ? (isReverbMode ? 256 : 128) : 0;
            // v8.0 (#3): Absorb loop/seek/play-stop discontinuities without incrementing fake drops
            transportDropGraceBlocks_ = isTransportPlaying ? 14 : 0; // v8.1: absorb wake/seek rxQ refill
            remotejsfx::GlobalScheduler::instance().reportTransportSeek(remotejsfx::kDefaultPort, juce::Time::currentTimeMillis());
        }
        else if (isTransportPlaying && transportDropGraceBlocks_ > 0)
        {
            --transportDropGraceBlocks_;
        }
    }

    // Ensure reported PDC matches active processing mode (0 for meter-only pass-through, localDelayLen_ otherwise)
    {
        const bool zeroLat = meterOnlyMode_.load(std::memory_order_relaxed)
                             && (scriptVersion_.load(std::memory_order_relaxed) == 0);
        const int expectedLat = zeroLat ? 0 : juce::jmax(0, localDelayLen_);
        if (reportedLatencySamples_ != expectedLat)
            updateReportedLatency();
    }

    // Reset offline flags cleanly on falling edge so a second export always starts fresh!
    if (!isOffline)
    {
        if (offlineWasActive_) offlineWasActive_ = false;
        if (offlineAbortedByDisconnect_) offlineAbortedByDisconnect_ = false;
        if (offlineSeenAudio_) offlineSeenAudio_ = false;
    }

    // --- OFFLINE RENDER: Strictly locked on Android (NO fall-through to online/PC!) ---
    // Sends OFFLINE_PREPARE before block 0 to clear residual tail & warm up CPU.
    // Sandbox Reverb uses 32-bit float (matches internal engine, half AOA packet size).
    // Regular JSFX uses uncompressed 64-bit double.
    // v8.22: Empty-track fast path during offline export.
    // Only engage Android offline DSP (and disconnect wait) once the track actually receives non-silent audio
    // (> -120 dBFS), while still processing all subsequent reverb/delay tail blocks once audio has started.
    if (isOffline && !offlineSeenAudio_)
    {
        const int nIn = buffer.getNumChannels();
        double maxAbs = 0.0;
        for (int ch = 0; ch < nIn; ++ch)
        {
            const auto* r = buffer.getReadPointer(ch);
            for (int i = 0; i < numSamples; ++i)
            {
                const double a = std::fabs(r[i]);
                if (a > maxAbs) { maxAbs = a; if (maxAbs > 1e-6) break; }
            }
            if (maxAbs > 1e-6) break;
        }
        if (maxAbs > 1e-6)
        {
            offlineSeenAudio_ = true;
        }
        else
        {
            // Pure silent track so far: skip Android handshake & never wait if USB is unplugged
            buffer.clear();
            activeRouteAndroid_.store(false);
            pushMeterAndMonitorPostFx(buffer, numSamples, numOut, isOffline);
            return;
        }
    }

    // v8.21: If a prior block in this offline export already aborted due to physical disconnect,
    // immediately return silence (0 ms wait) so REAPER never hangs 30s per block!
    if (isOffline && offlineAbortedByDisconnect_ && !mux.isConnected())
    {
        buffer.clear();
        activeRouteAndroid_.store(false);
        pushMeterAndMonitorPostFx(buffer, numSamples, numOut, isOffline);
        return;
    }
    if (isOffline && offlineAbortedByDisconnect_ && mux.isConnected())
        offlineAbortedByDisconnect_ = false;

    if (isOffline && (connReady || offlineWasActive_))
    {
        if (!offlineWasActive_)
        {
            for (int ch = 0; ch < 2; ++ch)
                std::fill(offlineDelayBuf_[static_cast<size_t>(ch)].begin(), offlineDelayBuf_[static_cast<size_t>(ch)].end(), 0.0);
            offlineDelayWritePos_ = 0;
            if (!offlineWasActive_) { const int64_t sNow = juce::Time::currentTimeMillis(); mux.setOfflineActive(true, sNow); remotejsfx::GlobalScheduler::instance().reportOfflineActivity(remotejsfx::kDefaultPort, true, sNow); }
        offlineWasActive_ = true;
            const bool prepOk = mux.prepareOfflineSync(instanceId_, 1500);
            RJ_LOG("OFFLINE_PREP", "inst=" + juce::String(instanceId_) + " ok=" + juce::String(prepOk ? 1 : 0));
        }
        const bool sendDouble = !isReverbMode;
        const size_t cnt = static_cast<size_t>(numSamples * useCh);
        const void* txPtr = nullptr;
        size_t txBytes = 0;
        if (sendDouble)
        {
            if (txPackD_.size() < cnt) txPackD_.resize(cnt);
            for (int i = 0; i < numSamples; ++i)
                for (int ch = 0; ch < useCh; ++ch)
                    txPackD_[static_cast<size_t>(i * useCh + ch)] = localInD_[static_cast<size_t>(ch)][static_cast<size_t>(i)];
            txPtr = txPackD_.data();
            txBytes = cnt * sizeof(double);
        }
        else
        {
            if (txPackF_.size() < cnt) txPackF_.resize(cnt);
            for (int i = 0; i < numSamples; ++i)
                for (int ch = 0; ch < useCh; ++ch)
                    txPackF_[static_cast<size_t>(i * useCh + ch)] = static_cast<float>(localInD_[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
            txPtr = txPackF_.data();
            txBytes = cnt * sizeof(float);
        }

        std::vector<uint8_t> syncOut;
        bool gotOffline = false;
        const int64_t startWaitMs = juce::Time::currentTimeMillis();
        uint32_t lastEpoch = mux.getConnectionEpoch();
        bool waitingReconn = false;
        int retryCount = 0;
        // v8.21: Wait through transient AOA/USB drops (single 5s grace window) so brief glitches resume
        // cleanly, but if the cable is actually unplugged abort immediately and latch so later blocks don't hang.
        while (!gotOffline && (juce::Time::currentTimeMillis() - startWaitMs) < 5000)
        {
            const bool readyNow = mux.isConnected() && (scriptConfirmedOnPhone_.load() || isReverbMode);
            if (!readyNow)
            {
                if (!waitingReconn)
                {
                    waitingReconn = true;
                    RJ_LOG("OFFLINE_WAIT_RECONN", "inst=" + juce::String(instanceId_) + " seq=" + juce::String(curSeq)
                        + " conn=" + juce::String(mux.isConnected() ? 1 : 0)
                        + " scriptOk=" + juce::String(scriptConfirmedOnPhone_.load() ? 1 : 0));
                }
                juce::Thread::sleep(50);
                continue;
            }
            if (waitingReconn)
            {
                waitingReconn = false;
                const uint32_t curEpoch = mux.getConnectionEpoch();
                if (curEpoch != lastEpoch)
                {
                    lastEpoch = curEpoch;
                    // Brief settle so RACK_SYNC SetParam replay completes before processing this block
                    juce::Thread::sleep(120);
                }
                RJ_LOG("OFFLINE_RECONN_OK", "inst=" + juce::String(instanceId_) + " seq=" + juce::String(curSeq)
                    + " epoch=" + juce::String(lastEpoch));
            }

            gotOffline = mux.processOfflineSync(instanceId_, curSeq, numSamples, useCh,
                                                isHeavyTrack_.load() || isReverbMode,
                                                txPtr, txBytes, syncOut, 3000,
                                                isReverbMode ? remotejsfx::kFlagSandboxReverb : 0,
                                                sendDouble);
            if (!gotOffline)
            {
                ++retryCount;
                const bool stillConn = mux.isConnected();
                RJ_LOG("OFFLINE_RETRY", "inst=" + juce::String(instanceId_) + " seq=" + juce::String(curSeq)
                    + " retry=" + juce::String(retryCount)
                    + " conn=" + juce::String(stillConn ? 1 : 0));
                if (stillConn)
                    juce::Thread::sleep(std::min(50 + retryCount * 25, 250));
            }
        }

        if (gotOffline)
        {
            const size_t elemSz = sendDouble ? sizeof(double) : sizeof(float);
            const size_t availSamples = syncOut.size() / (elemSz * 2);
            const int copyN = juce::jmin(numSamples, static_cast<int>(availSamples));
            const auto* outD = sendDouble ? reinterpret_cast<const double*>(syncOut.data()) : nullptr;
            const auto* outF = sendDouble ? nullptr : reinterpret_cast<const float*>(syncOut.data());
            const int dStride = juce::jmax(1, localDelayLen_) + 1;
            for (int i = 0; i < numSamples; ++i)
            {
                const int readPos = (offlineDelayWritePos_ + 1) % dStride;
                for (int ch = 0; ch < numOut; ++ch)
                {
                    double inS = 0.0;
                    if (i < copyN)
                    {
                        double s = sendDouble ? outD[static_cast<size_t>(i * 2 + ch)]
                                              : static_cast<double>(outF[static_cast<size_t>(i * 2 + ch)]);
                        inS = std::isfinite(s) ? juce::jlimit(-2.0, 2.0, s) : 0.0;
                    }
                    auto& ring = offlineDelayBuf_[static_cast<size_t>(juce::jmin(ch, 1))];
                    ring[static_cast<size_t>(offlineDelayWritePos_)] = inS;
                    buffer.getWritePointer(ch)[i] = ring[static_cast<size_t>(readPos)];
                }
                offlineDelayWritePos_ = (offlineDelayWritePos_ + 1) % dStride;
            }
            useDoubleTransport_.store(sendDouble);
            activeRouteAndroid_.store(true);
            crossfadeMix_ = 1.0f;
            pushMeterAndMonitorPostFx(buffer, numSamples, numOut, isOffline);
            return;
        }

        // Safety exit only on physical disconnect or timeout — NEVER fall through to online/PC!
        // Latch disconnect abort & clear offlineWasActive_ so remaining blocks never re-enter the wait loop.
        if (!mux.isConnected())
        {
            offlineAbortedByDisconnect_ = true;
            offlineWasActive_ = false;
        }
        buffer.clear();
        activeRouteAndroid_.store(false);
        {
            std::lock_guard<std::mutex> lock(metaMutex_);
            exportWarning_ = "Offline export interrupted: phone disconnected or timed out.";
        }
        RJ_LOG("OFFLINE_ABORT", "inst=" + juce::String(instanceId_) + " seq=" + juce::String(curSeq)
            + " conn=" + juce::String(mux.isConnected() ? 1 : 0)
            + " latched=" + juce::String(offlineAbortedByDisconnect_ ? 1 : 0));
        return;
    }

    // --- ONLINE REAL-TIME MIXING: 32-bit float + bit-exact lossless compression ---
    const bool shouldSendAndroid = connReady && (wantAndroid_.load() || isReverbMode);

    if (shouldSendAndroid && !prevShouldSendAndroid_)
    {
        // Drain stale packets safely on consumer thread (do not reset() while producer writes)
        const int ready = rxFifo_.getNumReady();
        if (ready > 0)
        {
            int rStart1, rSize1, rStart2, rSize2;
            rxFifo_.prepareToRead(ready, rStart1, rSize1, rStart2, rSize2);
            rxFifo_.finishedRead(rSize1 + rSize2);
        }
        rxPrimed_.store(false);
        warmupBlocksLeft_ = isReverbMode ? 0 : 6; // v8.1: longer RX warmup grace prevents post-transition RX_RESYNC
        transportDropGraceBlocks_ = juce::jmax(transportDropGraceBlocks_, isReverbMode ? 12 : 14);
        lateHoldStreak_ = 0;
        missStreak_ = 0;
        reSyncCooldown_ = 0;
    }
    prevShouldSendAndroid_ = shouldSendAndroid;

    // Self-healing re-sync cooldown: pause sending briefly so Android worker queues drain cleanly
    if (shouldSendAndroid && reSyncCooldown_ > 0)
    {
        const int ready = rxFifo_.getNumReady();
        if (ready > 0)
        {
            int rStart1, rSize1, rStart2, rSize2;
            rxFifo_.prepareToRead(ready, rStart1, rSize1, rStart2, rSize2);
            rxFifo_.finishedRead(rSize1 + rSize2);
        }
        --reSyncCooldown_;
        if (reSyncCooldown_ == 0)
        {
            warmupBlocksLeft_ = isReverbMode ? 0 : 3;
            missStreak_ = 0;
            lateHoldStreak_ = 0;
            rxPrimed_.store(false);
        }
    }

    const bool activeSend = shouldSendAndroid && (reSyncCooldown_ == 0) && (!isReverbMode || isTransportPlaying);
    if (isReverbMode && !isTransportPlaying)
    {
        minValidSeq_ = curSeq; // Keep advancing floor while paused so late pre-stop packets are silently dropped
        const int ready = rxFifo_.getNumReady();
        if (ready > 0)
        {
            int rStart1, rSize1, rStart2, rSize2;
            rxFifo_.prepareToRead(ready, rStart1, rSize1, rStart2, rSize2);
            rxFifo_.finishedRead(rSize1 + rSize2);
        }
    }
    if (activeSend)
    {
        // Lossless exact mono detection (full 32-bit float, zero quality loss).
        // Lets JSFX plugins checking num_ch==1 activate mono DSP mode & halves uplink bandwidth!
        int txCh = useCh;
        uint16_t extraTxFlags = isReverbMode ? remotejsfx::kFlagSandboxReverb : 0;
        bool mainMono = false;
        bool scMono = false;
        if (useCh == 2)
        {
            mainMono = true;
            const auto& inL = localInD_[0];
            const auto& inR = localInD_[1];
            for (int i = 0; i < numSamples; ++i)
            {
                if (inL[static_cast<size_t>(i)] != inR[static_cast<size_t>(i)]) { mainMono = false; break; }
            }
            if (mainMono) txCh = 1;
        }
        else if (useCh == 4)
        {
            // v8.12: Independent bit-exact mono detection for Main (1/2) and Sidechain (3/4)
            // Saves 25% uplink BW when one pair is mono, 50% when both are mono (lossless).
            mainMono = true;
            scMono = true;
            const auto& inL = localInD_[0];
            const auto& inR = localInD_[1];
            const auto& scL = localInD_[2];
            const auto& scR = localInD_[3];
            for (int i = 0; i < numSamples; ++i)
            {
                const size_t idx = static_cast<size_t>(i);
                if (mainMono && inL[idx] != inR[idx]) mainMono = false;
                if (scMono && scL[idx] != scR[idx]) scMono = false;
                if (!mainMono && !scMono) break;
            }
            extraTxFlags |= remotejsfx::kFlagSidechain;
            if (mainMono) extraTxFlags |= remotejsfx::kFlagMainMono;
            if (scMono) extraTxFlags |= remotejsfx::kFlagSidechainMono;
            txCh = (mainMono ? 1 : 2) + (scMono ? 1 : 2);
        }
        const size_t cnt = static_cast<size_t>(numSamples * txCh);
        if (txPackF_.size() < cnt) txPackF_.resize(cnt);
        if (txCh == 1)
        {
            for (int i = 0; i < numSamples; ++i)
                txPackF_[static_cast<size_t>(i)] = static_cast<float>(localInD_[0][static_cast<size_t>(i)]);
        }
        else if (useCh == 4 && (mainMono || scMono))
        {
            for (int i = 0; i < numSamples; ++i)
            {
                const size_t idx = static_cast<size_t>(i);
                size_t dst = idx * static_cast<size_t>(txCh);
                txPackF_[dst++] = static_cast<float>(localInD_[0][idx]);
                if (!mainMono) txPackF_[dst++] = static_cast<float>(localInD_[1][idx]);
                txPackF_[dst++] = static_cast<float>(localInD_[2][idx]);
                if (!scMono) txPackF_[dst++] = static_cast<float>(localInD_[3][idx]);
            }
        }
        else
        {
            for (int i = 0; i < numSamples; ++i)
                for (int ch = 0; ch < txCh; ++ch)
                    txPackF_[static_cast<size_t>(i * txCh + ch)] = static_cast<float>(localInD_[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
        }
        mux.enqueueAudio(instanceId_, curSeq, numSamples, txCh, false, isHeavyTrack_.load() || isReverbMode,
                         true, txPackF_.data(), cnt * sizeof(float), extraTxFlags);
    }

    bool remoteReady = false;
    int lastLag = 0;
    if (activeSend && curSeq > static_cast<uint32_t>(kPrimeBlocks))
    {
        const uint32_t targetSeq = curSeq - static_cast<uint32_t>(kPrimeBlocks);
        while (rxFifo_.getNumReady() > 0)
        {
            int rStart1, rSize1, rStart2, rSize2;
            rxFifo_.prepareToRead(1, rStart1, rSize1, rStart2, rSize2);
            if (rSize1 <= 0) { rxFifo_.finishedRead(0); break; }
            const auto& outSlot = rxSlots_[static_cast<size_t>(rStart1)];
            if (outSlot.seqId < minValidSeq_)
            {
                rxFifo_.finishedRead(1);
                continue;
            }
            if (outSlot.seqId < targetSeq)
            {
                lastLag = static_cast<int>(curSeq - outSlot.seqId);
                rxFifo_.finishedRead(1);
                continue;
            }
            if (outSlot.seqId > targetSeq)
            {
                rxFifo_.finishedRead(0);
                break;
            }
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
            if (copyCh == 1)
            {
                std::copy_n(remoteOutD_.data(), numSamples, remoteOutD_.data() + numSamples);
            }
            rxFifo_.finishedRead(1);
            if (warmupBlocksLeft_ > 0)
            {
                --warmupBlocksLeft_;
                remoteReady = false; // Stay on PC while Android internal DSP state warms up!
            }
            else
            {
                rxPrimed_.store(true);
                remoteReady = true;
                lateHoldStreak_ = 0;
                missStreak_ = 0;
            }
            break;
        }
    }
    else
    {
        rxPrimed_.store(false);
    }

    // Track sustained misses (e.g. phone fell behind targetSeq) and trigger self-healing re-sync
    // v8.1: Suppress false RX_RESYNC during PC->Android transition grace window
    if (activeSend && !remoteReady && warmupBlocksLeft_ == 0 && transportDropGraceBlocks_ == 0 && rxPrimed_.load())
    {
        ++missStreak_;
        const int readyNow = rxFifo_.getNumReady();
        const bool pureEmptyFifo = (lastLag == 0 && readyNow == 0);
        const int resyncThreshold = (isReverbMode ? 12 : 8) + (pureEmptyFifo ? 6 : 0);
        if (missStreak_ >= resyncThreshold)
        {
            reSyncCooldown_ = isReverbMode ? 2 : 8; // faster recovery for Reverb (~85ms vs ~340ms dead drop)
            missStreak_ = 0;
            lateHoldStreak_ = 0;
            rxPrimed_.store(false);
            RJ_LOG("RX_RESYNC", "inst=" + juce::String(instanceId_)
                + " lag=" + juce::String(lastLag)
                + " rxQ=" + juce::String(readyNow)
                + " rtt=" + juce::String(lastRttMs_.load(), 1) + "ms");
            remotejsfx::GlobalScheduler::instance().reportTrackGlitch(instanceId_, getLoadedScriptName());
            if (!pureEmptyFifo)
            {
                remotejsfx::GlobalScheduler::instance().reportLinkCongestion(
                    remotejsfx::kDefaultPort,
                    juce::Time::currentTimeMillis(),
                    lastRttMs_.load(),
                    mux.getBandwidthMBs());
            }
        }
    }

    // Same-timeline micro-hold to absorb brief USB/AOA jitter without route flapping
    bool usingMicroHold = false;
    const int maxMicroHold = isReverbMode ? 10 : 6;
    if (isTransportPlaying && !remoteReady && activeSend && reSyncCooldown_ == 0 && warmupBlocksLeft_ == 0 && rxPrimed_.load() && lateHoldStreak_ < maxMicroHold)
    {
        usingMicroHold = true;
        ++lateHoldStreak_;
    }

    const bool needLocal = (!remoteReady && !usingMicroHold) || crossfadeMix_ < 0.999f || !wantAndroid_.load() || preWarmLocal_.load();
    if (needLocal)
    {
        const double* ins[4] = { localInD_[0].data(), localInD_[1].data(), localInD_[2].data(), localInD_[3].data() };
        double* outs[2] = { localOutD_[0].data(), localOutD_[1].data() };
        processLocalDouble(ins, outs, numSamples, useCh);
    }

    const bool nowAndroid = (remoteReady || usingMicroHold);
    const float targetMix = nowAndroid ? 1.0f : 0.0f;
    bool prevRoute = activeRouteAndroid_.exchange(nowAndroid);
    if (prevRoute != nowAndroid)
    {
        if (nowAndroid)
            reverbResumeFadeSamples_ = isReverbMode ? 256 : 128; // ~5.3ms (reverb) / ~2.7ms @ 48kHz anti-click fade-in
        if (!nowAndroid && isTransportPlaying && !transportResetNeeded && transportDropGraceBlocks_ == 0 && activeSend)
            mux.recordDrop();
        RJ_LOG("ROUTE", "inst=" + juce::String(instanceId_)
            + (nowAndroid ? " PC->Android" : " Android->PC")
            + " drops=" + juce::String(mux.getDropCount())
            + " bw=" + juce::String(mux.getBandwidthMBs(), 1) + "MB/s"
            + " rtt=" + juce::String(lastRttMs_.load(), 1) + "ms"
            + " rxQ=" + juce::String(rxFifo_.getNumReady())
            + " lag=" + juce::String(lastLag));
    }

    const float startMix = crossfadeMix_;
    const float endMix = (std::abs(targetMix - startMix) > 0.001f) ? targetMix : startMix;
    const float step = (endMix - startMix) / static_cast<float>(juce::jmax(1, numSamples));
    const int dStride = juce::jmax(1, localDelayLen_) + 1; // Exact dLen-sample delay
    const bool isCrossfading = (startMix != endMix);

    for (int i = 0; i < numSamples; ++i)
    {
        double gLocal = 1.0, gRemote = 0.0;
        if (isCrossfading)
        {
            const float mix = startMix + step * static_cast<float>(i);
            gLocal = std::cos(mix * kPiHalf);
            gRemote = std::sin(mix * kPiHalf);
        }
        const int readPos = (localDelayWritePos_ + 1) % dStride;
        const int fadeLen = isReverbMode ? 256 : 128;
        const double resumeGain = (remoteReady && reverbResumeFadeSamples_ > 0)
            ? static_cast<double>(juce::jmax(0, fadeLen - reverbResumeFadeSamples_)) / static_cast<double>(fadeLen)
            : 1.0;
        if (remoteReady && reverbResumeFadeSamples_ > 0)
            --reverbResumeFadeSamples_;
        for (int ch = 0; ch < numOut; ++ch)
        {
            // localDelayBuf_ ONLY stores PC localOutD_ (or 0.0 when running on Android OR in Reverb mode,
            // because PC has no local reverb DSP and must never leak raw dry audio on play/stop).
            double localSample = localDelayBuf_[static_cast<size_t>(ch)][static_cast<size_t>(readPos)];
            const bool writeLocalDry = needLocal && !isReverbMode;
            localDelayBuf_[static_cast<size_t>(ch)][static_cast<size_t>(localDelayWritePos_)] =
                writeLocalDry ? localOutD_[static_cast<size_t>(ch)][static_cast<size_t>(i)] : 0.0;

            double remoteSample = localSample;
            if (remoteReady)
            {
                remoteSample = remoteOutD_[static_cast<size_t>(ch * numSamples + i)] * resumeGain;
                remoteShadowBuf_[static_cast<size_t>(ch)][static_cast<size_t>(i)] = remoteSample;
            }
            else if (usingMicroHold)
            {
                // Smoothly decay same-timeline shadow buffer in-place so consecutive hold blocks never snap back to 1.0
                const double fade = 1.0 - (static_cast<double>(i) / static_cast<double>(juce::jmax(1, numSamples))) * 0.5;
                const double held = remoteShadowBuf_[static_cast<size_t>(ch)][static_cast<size_t>(i)] * fade;
                remoteShadowBuf_[static_cast<size_t>(ch)][static_cast<size_t>(i)] = held;
                remoteSample = held;
            }

            double out = isCrossfading
                ? (localSample * gLocal + remoteSample * gRemote)
                : ((remoteReady || usingMicroHold) ? remoteSample : localSample);
            if (!std::isfinite(out)) out = 0.0;
            buffer.getWritePointer(ch)[i] = juce::jlimit(-2.0, 2.0, out);
        }
        localDelayWritePos_ = (localDelayWritePos_ + 1) % dStride;
    }
    crossfadeMix_ = endMix;
    pushMeterAndMonitorPostFx(buffer, numSamples, numOut, isOffline);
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
        for (int i = 0; i < nS; ++i) d[i] = static_cast<double>(s[i]);
    }
    processBlock(dBuf, midi);
    for (int ch = 0; ch < nCh; ++ch)
    {
        const double* s = dBuf.getReadPointer(ch);
        float* d = buffer.getWritePointer(ch);
        for (int i = 0; i < nS; ++i) d[i] = static_cast<float>(s[i]);
    }
}

bool RemoteJSFXProcessor::popGfxAudioBlock(std::vector<float>& interleaved, int& numSamples, int& numChannels)
{
    int start1, size1, start2, size2;
    gfxFifo_.prepareToRead(1, start1, size1, start2, size2);
    if (size1 <= 0) { gfxFifo_.finishedRead(0); return false; }
    const auto& slot = gfxSlots_[static_cast<size_t>(start1)];
    const size_t count = static_cast<size_t>(slot.numSamples * slot.numChannels);
    if (interleaved.size() < count) interleaved.resize(count);
    std::memcpy(interleaved.data(), slot.interleavedF.data(), count * sizeof(float));
    numSamples = slot.numSamples;
    numChannels = slot.numChannels;
    gfxFifo_.finishedRead(1);
    return true;
}

juce::AudioProcessorEditor* RemoteJSFXProcessor::createEditor() { return new RemoteJSFXEditor(*this); }

// --- v8.2: Single-Instance Multi-Slot Rack Chain API ---
void RemoteJSFXProcessor::ensurePrimaryRackSlotLocked()
{
    if (rackSlots_.empty())
    {
        RackSlot s0;
        s0.subInstanceId = instanceId_;
        {
            std::lock_guard<std::mutex> lk(metaMutex_);
            s0.name = loadedScriptName_;
            s0.path = loadedScriptPath_;
            s0.source = loadedScriptSource_;
        }
        s0.isSandbox = (s0.source.isEmpty() && sandboxEnabled_.load(std::memory_order_relaxed));
        if (s0.isSandbox && (s0.name.isEmpty() || s0.name == "None"))
            s0.name = "Sandbox";
        s0.scriptVersion = scriptVersion_.load();
        rackSlots_.push_back(std::move(s0));
    }
    else
    {
        // Keep primary slot synced when loaded via standard loadJsfxFile()
        for (auto& sl : rackSlots_)
        {
            if (sl.subInstanceId == instanceId_)
            {
                std::lock_guard<std::mutex> lk(metaMutex_);
                if (loadedScriptSource_.isNotEmpty())
                {
                    sl.name = loadedScriptName_;
                    sl.path = loadedScriptPath_;
                    sl.source = loadedScriptSource_;
                    sl.isSandbox = false;
                }
                else if (sandboxEnabled_.load(std::memory_order_relaxed))
                {
                    sl.isSandbox = true;
                    if (sl.name.isEmpty() || sl.name == "None") sl.name = "Sandbox";
                }
                break;
            }
        }
    }
}

int RemoteJSFXProcessor::getRackSlotCount() const
{
    std::lock_guard<std::mutex> rlk(rackMutex_);
    return static_cast<int>(rackSlots_.size());
}

std::vector<RackSlotSummary> RemoteJSFXProcessor::getRackSlotSummaries() const
{
    std::vector<RackSlotSummary> out;
    std::lock_guard<std::mutex> rlk(rackMutex_);
    out.reserve(rackSlots_.size());
    for (const auto& sl : rackSlots_)
    {
        const bool isMissing = (!sl.isSandbox && sl.path.isNotEmpty()
                                && !juce::File(sl.path).existsAsFile());
        out.push_back(RackSlotSummary{ sl.subInstanceId, sl.name, sl.bypassed, sl.isSandbox, isMissing });
    }
    return out;
}

void RemoteJSFXProcessor::selectRackSlot(int idx)
{
    int count = 0;
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        ensurePrimaryRackSlotLocked();
        count = static_cast<int>(rackSlots_.size());
    }
    if (idx < 0 || idx >= count) return;
    selectedRackSlot_.store(idx, std::memory_order_relaxed);
    rackVersion_.fetch_add(1, std::memory_order_relaxed);
}

bool RemoteJSFXProcessor::addRackSlotFromFile(const juce::File& file)
{
    if (!file.existsAsFile()) return false;
    juce::String src = file.loadFileAsString();
    if (src.isEmpty()) return false;
    int newIdx = -1;
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        ensurePrimaryRackSlotLocked();
        if (static_cast<int>(rackSlots_.size()) >= remotejsfx::kMaxRackSlots) return false;
        RackSlot sl;
        sl.subInstanceId = gNextRackSubId.fetch_add(1);
        sl.name = file.getFileNameWithoutExtension();
        sl.path = file.getFullPathName();
        sl.source = src;
        sl.deps = collectDependenciesForFile(file, src);
        auto parsedMetas = parseSliderMetasFromSource(src);
        for (int si = 0; si < kMaxSliders; ++si)
            sl.sliderValues[static_cast<size_t>(si)] = parsedMetas[static_cast<size_t>(si)].active
                ? parsedMetas[static_cast<size_t>(si)].defaultVal : 0.0f;
        sl.sliderValuesInit = true;
        sl.bypassed = false;
        sl.isSandbox = false;
        sl.scriptSynced = false;
        sl.scriptVersion = 1;
        rackSlots_.push_back(std::move(sl));
        newIdx = static_cast<int>(rackSlots_.size()) - 1;
    }
    selectedRackSlot_.store(newIdx, std::memory_order_relaxed);
    chainOrderDirty_.store(true, std::memory_order_relaxed);
    rackVersion_.fetch_add(1, std::memory_order_relaxed);
    syncScriptAndParams();
    return true;
}

bool RemoteJSFXProcessor::addRackSlotSandbox()
{
    int newIdx = -1;
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        ensurePrimaryRackSlotLocked();
        if (static_cast<int>(rackSlots_.size()) >= remotejsfx::kMaxRackSlots) return false;
        RackSlot sl;
        sl.subInstanceId = gNextRackSubId.fetch_add(1);
        sl.name = "Sandbox";
        sl.isSandbox = true;
        sl.bypassed = false;
        sl.scriptSynced = true;
        rackSlots_.push_back(std::move(sl));
        newIdx = static_cast<int>(rackSlots_.size()) - 1;
    }
    selectedRackSlot_.store(newIdx, std::memory_order_relaxed);
    chainOrderDirty_.store(true, std::memory_order_relaxed);
    rackVersion_.fetch_add(1, std::memory_order_relaxed);
    pushChainOrderToPhone();
    return true;
}

void RemoteJSFXProcessor::removeRackSlot(int idx)
{
    uint32_t removedId = 0;
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        ensurePrimaryRackSlotLocked();
        if (idx < 0 || idx >= static_cast<int>(rackSlots_.size()) || rackSlots_.size() <= 1) return;
        removedId = rackSlots_[static_cast<size_t>(idx)].subInstanceId;
        rackSlots_.erase(rackSlots_.begin() + idx);
        int curSel = selectedRackSlot_.load(std::memory_order_relaxed);
        if (curSel >= static_cast<int>(rackSlots_.size()))
            selectedRackSlot_.store(static_cast<int>(rackSlots_.size()) - 1, std::memory_order_relaxed);
    }
    if (removedId != 0 && removedId != instanceId_)
        remotejsfx::MultiplexedTransport::instance().sendPacket(remotejsfx::MsgType::Unload, 0, removedId, nullptr, 0);
    chainOrderDirty_.store(true, std::memory_order_relaxed);
    rackVersion_.fetch_add(1, std::memory_order_relaxed);
    pushChainOrderToPhone();
}

void RemoteJSFXProcessor::toggleRackSlotBypass(int idx)
{
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        ensurePrimaryRackSlotLocked();
        if (idx < 0 || idx >= static_cast<int>(rackSlots_.size())) return;
        rackSlots_[static_cast<size_t>(idx)].bypassed = !rackSlots_[static_cast<size_t>(idx)].bypassed;
    }
    chainOrderDirty_.store(true, std::memory_order_relaxed);
    rackVersion_.fetch_add(1, std::memory_order_relaxed);
    pushChainOrderToPhone();
}

void RemoteJSFXProcessor::moveRackSlot(int fromIdx, int toIdx)
{
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        ensurePrimaryRackSlotLocked();
        const int n = static_cast<int>(rackSlots_.size());
        if (fromIdx < 0 || fromIdx >= n || toIdx < 0 || toIdx >= n || fromIdx == toIdx) return;
        RackSlot item = std::move(rackSlots_[static_cast<size_t>(fromIdx)]);
        rackSlots_.erase(rackSlots_.begin() + fromIdx);
        rackSlots_.insert(rackSlots_.begin() + toIdx, std::move(item));
        const int curSel = selectedRackSlot_.load(std::memory_order_relaxed);
        if (curSel == fromIdx) selectedRackSlot_.store(toIdx, std::memory_order_relaxed);
        else if (fromIdx < curSel && toIdx >= curSel) selectedRackSlot_.store(curSel - 1, std::memory_order_relaxed);
        else if (fromIdx > curSel && toIdx <= curSel) selectedRackSlot_.store(curSel + 1, std::memory_order_relaxed);
    }
    chainOrderDirty_.store(true, std::memory_order_relaxed);
    rackVersion_.fetch_add(1, std::memory_order_relaxed);
    pushChainOrderToPhone();
}

void RemoteJSFXProcessor::pushChainOrderToPhone()
{
    std::vector<remotejsfx::ChainSlotEntry> entries;
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        if (rackSlots_.size() <= 1)
        {
            // Clear chain override when back to single slot
            remotejsfx::MultiplexedTransport::instance().sendChainOrder(instanceId_, {});
            return;
        }
        entries.reserve(rackSlots_.size());
        for (const auto& sl : rackSlots_)
        {
            remotejsfx::ChainSlotEntry e{};
            e.instance_id = sl.subInstanceId;
            e.flags = (sl.bypassed ? remotejsfx::kChainFlagBypassed : 0)
                    | (sl.isSandbox ? remotejsfx::kChainFlagSandbox : 0);
            entries.push_back(e);
        }
    }
    remotejsfx::MultiplexedTransport::instance().sendChainOrder(instanceId_, entries);
}

juce::String RemoteJSFXProcessor::getActiveSlotSource() const
{
    std::lock_guard<std::mutex> rlk(rackMutex_);
    const int sel = selectedRackSlot_.load(std::memory_order_relaxed);
    if (sel >= 0 && sel < static_cast<int>(rackSlots_.size()))
        return rackSlots_[static_cast<size_t>(sel)].source;
    std::lock_guard<std::mutex> lk(metaMutex_);
    return loadedScriptSource_;
}

juce::String RemoteJSFXProcessor::getActiveSlotPath() const
{
    std::lock_guard<std::mutex> rlk(rackMutex_);
    const int sel = selectedRackSlot_.load(std::memory_order_relaxed);
    if (sel >= 0 && sel < static_cast<int>(rackSlots_.size()))
        return rackSlots_[static_cast<size_t>(sel)].path;
    std::lock_guard<std::mutex> lk(metaMutex_);
    return loadedScriptPath_;
}

juce::String RemoteJSFXProcessor::getActiveSlotName() const
{
    std::lock_guard<std::mutex> rlk(rackMutex_);
    const int sel = selectedRackSlot_.load(std::memory_order_relaxed);
    if (sel >= 0 && sel < static_cast<int>(rackSlots_.size()))
        return rackSlots_[static_cast<size_t>(sel)].name;
    std::lock_guard<std::mutex> lk(metaMutex_);
    return loadedScriptName_;
}

uint32_t RemoteJSFXProcessor::getActiveSlotSubId() const
{
    std::lock_guard<std::mutex> rlk(rackMutex_);
    const int sel = selectedRackSlot_.load(std::memory_order_relaxed);
    if (sel >= 0 && sel < static_cast<int>(rackSlots_.size()))
        return rackSlots_[static_cast<size_t>(sel)].subInstanceId;
    return instanceId_;
}

bool RemoteJSFXProcessor::isActiveSlotSandbox() const
{
    std::lock_guard<std::mutex> rlk(rackMutex_);
    const int sel = selectedRackSlot_.load(std::memory_order_relaxed);
    if (sel >= 0 && sel < static_cast<int>(rackSlots_.size()))
        return rackSlots_[static_cast<size_t>(sel)].isSandbox;
    return sandboxEnabled_.load(std::memory_order_relaxed) && scriptVersion_.load(std::memory_order_relaxed) == 0;
}

std::array<SliderMeta, RemoteJSFXProcessor::kMaxSliders> RemoteJSFXProcessor::getActiveSlotSliderMetas() const
{
    juce::String src;
    bool isPrimary = true;
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        const int sel = selectedRackSlot_.load(std::memory_order_relaxed);
        if (sel >= 0 && sel < static_cast<int>(rackSlots_.size()))
        {
            const auto& sl = rackSlots_[static_cast<size_t>(sel)];
            if (sl.subInstanceId != instanceId_ && !sl.isSandbox)
            {
                isPrimary = false;
                src = sl.source;
            }
        }
    }
    if (isPrimary)
        return getSliderMetas();
    return parseSliderMetasFromSource(src);
}

float RemoteJSFXProcessor::getActiveSlotSliderRawValue(int sliderIndex) const
{
    if (sliderIndex < 0 || sliderIndex >= kMaxSliders)
        return 0.0f;
    bool isPrimary = true;
    float slotVal = 0.0f;
    bool hasInit = false;
    juce::String src;
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        const int sel = selectedRackSlot_.load(std::memory_order_relaxed);
        if (sel >= 0 && sel < static_cast<int>(rackSlots_.size()))
        {
            const auto& sl = rackSlots_[static_cast<size_t>(sel)];
            if (sl.subInstanceId != instanceId_ && !sl.isSandbox)
            {
                isPrimary = false;
                hasInit = sl.sliderValuesInit;
                slotVal = sl.sliderValues[static_cast<size_t>(sliderIndex)];
                if (!hasInit)
                    src = sl.source;
            }
        }
    }
    if (isPrimary)
        return getSliderRawValue(sliderIndex);
    if (hasInit)
        return slotVal;
    auto parsed = parseSliderMetasFromSource(src);
    return parsed[static_cast<size_t>(sliderIndex)].active
        ? parsed[static_cast<size_t>(sliderIndex)].defaultVal : 0.0f;
}

void RemoteJSFXProcessor::setActiveSlotSliderFromUi(int sliderIndex, float rawValue)
{
    const uint32_t subId = getActiveSlotSubId();
    if (subId == instanceId_)
    {
        setSliderRawValueFromUi(sliderIndex, rawValue);
        return;
    }
    // v8.3/v8.13: Persist and forward extra Rack slot knob edits directly to that slot's subInstanceId on Android
    if (sliderIndex < 0 || sliderIndex >= kMaxSliders) return;
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        for (auto& sl : rackSlots_)
        {
            if (sl.subInstanceId == subId)
            {
                if (!sl.sliderValuesInit)
                {
                    const auto metas = parseSliderMetasFromSource(sl.source);
                    for (int m = 0; m < kMaxSliders; ++m)
                        if (metas[static_cast<size_t>(m)].active)
                            sl.sliderValues[static_cast<size_t>(m)] = metas[static_cast<size_t>(m)].defaultVal;
                    sl.sliderValuesInit = true;
                }
                sl.sliderValues[static_cast<size_t>(sliderIndex)] = rawValue;
                break;
            }
        }
    }
    remotejsfx::SetParamPayload p{};
    p.slider_index = static_cast<uint16_t>(sliderIndex);
    p.value = rawValue;
    remotejsfx::MultiplexedTransport::instance().sendPacket(remotejsfx::MsgType::SetParam, 0, subId, &p, sizeof(p));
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
    state.setProperty("sandboxEnabled", sandboxEnabled_.load(std::memory_order_relaxed), nullptr);
    state.setProperty("sandboxPreset", savedSandboxPreset_.load(std::memory_order_relaxed), nullptr);
    state.setProperty("meterOnlyMode", meterOnlyMode_.load(std::memory_order_relaxed), nullptr);
    state.setProperty("phoneMonitorEnabled", phoneMonitorEnabled_.load(std::memory_order_relaxed), nullptr);
    {
        std::lock_guard<std::mutex> lock(sandboxStateMutex_);
        if (hasSavedSandboxParams_)
        {
            juce::MemoryBlock mb(&savedSandboxParams_, sizeof(savedSandboxParams_));
            state.setProperty("sandboxParamsB64", mb.toBase64Encoding(), nullptr);
        }
    }
    {
        std::lock_guard<std::mutex> rlk(rackMutex_);
        if (rackSlots_.size() > 1)
        {
            juce::ValueTree rackTree("RackChain");
            for (const auto& sl : rackSlots_)
            {
                juce::ValueTree item("Slot");
                item.setProperty("isHead", sl.subInstanceId == instanceId_, nullptr);
                item.setProperty("name", sl.name, nullptr);
                item.setProperty("path", sl.path, nullptr);
                item.setProperty("source", sl.source, nullptr);
                item.setProperty("bypassed", sl.bypassed, nullptr);
                item.setProperty("isSandbox", sl.isSandbox, nullptr);
                if (sl.subInstanceId != instanceId_ && !sl.isSandbox && sl.sliderValuesInit)
                {
                    juce::StringArray vals;
                    for (int vi = 0; vi < kMaxSliders; ++vi)
                        vals.add(juce::String(sl.sliderValues[static_cast<size_t>(vi)], 6));
                    item.setProperty("sliderVals", vals.joinIntoString(","), nullptr);
                }
                rackTree.appendChild(item, nullptr);
            }
            state.appendChild(rackTree, nullptr);
        }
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
        {
            std::lock_guard<std::mutex> lock(metaMutex_);
            loadedScriptName_ = tree.getProperty("scriptName", "None").toString();
            loadedScriptPath_ = tree.getProperty("scriptPath", "").toString();
            loadedScriptSource_ = tree.getProperty("scriptSource", "").toString();
        }
        apvts.replaceState(tree);
        sandboxEnabled_.store(static_cast<bool>(tree.getProperty("sandboxEnabled", false)), std::memory_order_relaxed);
        savedSandboxPreset_.store(static_cast<int>(tree.getProperty("sandboxPreset", -1)), std::memory_order_relaxed);
        setMeterOnlyMode(static_cast<bool>(tree.getProperty("meterOnlyMode", false))); // v8.32: claimMeterOwner on restore
        phoneMonitorEnabled_.store(static_cast<bool>(tree.getProperty("phoneMonitorEnabled", false)), std::memory_order_relaxed);
        for (int i = 0; i < kMaxSliders; ++i)
        {
            if (auto* p = apvts.getParameter("slider_" + juce::String(i)))
            {
                const float norm = p->getValue();
                pendingParamValues_[static_cast<size_t>(i)].store(norm);
                pendingParamDirty_[static_cast<size_t>(i)].store(true);
                localParamDirty_[static_cast<size_t>(i)].store(true);
            }
        }
        const auto b64 = tree.getProperty("sandboxParamsB64", "").toString();
        if (b64.isNotEmpty())
        {
            juce::MemoryBlock mb;
            if (mb.fromBase64Encoding(b64) && mb.getSize() == sizeof(remotejsfx::SandboxParamsPayload))
            {
                std::lock_guard<std::mutex> lock(sandboxStateMutex_);
                std::memcpy(&savedSandboxParams_, mb.getData(), sizeof(remotejsfx::SandboxParamsPayload));
                hasSavedSandboxParams_ = true;
                sandboxParamsSyncedOnConn_.store(false, std::memory_order_relaxed);
            }
        }
        if (loadedScriptSource_.isNotEmpty())
        {
            juce::File f(loadedScriptPath_);
            if (f.existsAsFile()) scanDependencies(f, loadedScriptSource_);
            parseJsfxSliders(loadedScriptSource_, false);
            scriptVersion_.fetch_add(1);
            pendingLocalReload_.store(true);
            pendingScriptSend_.store(true);
        }
        auto rackTree = tree.getChildWithName("RackChain");
        if (rackTree.isValid())
        {
            std::lock_guard<std::mutex> rlk(rackMutex_);
            rackSlots_.clear();
            for (int si = 0; si < rackTree.getNumChildren() && si < remotejsfx::kMaxRackSlots; ++si)
            {
                auto item = rackTree.getChild(si);
                RackSlot sl;
                sl.subInstanceId = static_cast<bool>(item.getProperty("isHead", false)) ? instanceId_ : gNextRackSubId.fetch_add(1);
                sl.name = item.getProperty("name", "Slot").toString();
                sl.path = item.getProperty("path", "").toString();
                sl.source = item.getProperty("source", "").toString();
                sl.bypassed = static_cast<bool>(item.getProperty("bypassed", false));
                sl.isSandbox = static_cast<bool>(item.getProperty("isSandbox", false));
                sl.scriptSynced = false;
                if (!sl.isSandbox)
                {
                    auto parsedMetas = parseSliderMetasFromSource(sl.source);
                    for (int vi = 0; vi < kMaxSliders; ++vi)
                        sl.sliderValues[static_cast<size_t>(vi)] = parsedMetas[static_cast<size_t>(vi)].active
                            ? parsedMetas[static_cast<size_t>(vi)].defaultVal : 0.0f;
                    const auto sv = item.getProperty("sliderVals", "").toString();
                    if (sv.isNotEmpty())
                    {
                        auto toks = juce::StringArray::fromTokens(sv, ",", "");
                        for (int vi = 0; vi < juce::jmin(kMaxSliders, toks.size()); ++vi)
                            sl.sliderValues[static_cast<size_t>(vi)] = toks[vi].getFloatValue();
                    }
                    sl.sliderValuesInit = true;
                    if (sl.path.isNotEmpty())
                    {
                        juce::File sf(sl.path);
                        if (sf.existsAsFile())
                            sl.deps = collectDependenciesForFile(sf, sl.source);
                    }
                }
                rackSlots_.push_back(std::move(sl));
            }
            chainOrderDirty_.store(true, std::memory_order_relaxed);
            rackVersion_.fetch_add(1, std::memory_order_relaxed);
        }
        stateVersion_.fetch_add(1, std::memory_order_relaxed);
    }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new RemoteJSFXProcessor(); }
