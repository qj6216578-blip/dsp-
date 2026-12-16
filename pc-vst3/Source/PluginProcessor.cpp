#include "PluginProcessor.h"
#include "PluginEditor.h"
#include <cmath>
#include <csignal>
#include <cstring>

static std::atomic<uint32_t> gNextInstanceId{ 1 };

RemoteJSFXProcessor::RemoteJSFXProcessor()
    : AudioProcessor(BusesProperties()
        .withInput("Input", juce::AudioChannelSet::stereo(), true)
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
        apvts.addParameterListener("slider_" + juce::String(i), this);
    }

    for (int i = 0; i < kRingCapacity; ++i)
    {
        txSlots_[static_cast<size_t>(i)].interleaved.resize(4096 * 2, 0.0f);
        rxSlots_[static_cast<size_t>(i)].interleaved.resize(4096 * 2, 0.0f);
    }
    for (int i = 0; i < kGfxFifoCapacity; ++i)
        gfxSlots_[static_cast<size_t>(i)].interleaved.resize(4096 * 2, 0.0f);

    startThread(juce::Thread::Priority::high);
}

RemoteJSFXProcessor::~RemoteJSFXProcessor()
{
    signalThreadShouldExit();
    notify();
    stopThread(1000);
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

    const size_t needed = static_cast<size_t>(juce::jmax(4096, samplesPerBlock) * 2);
    for (int i = 0; i < kRingCapacity; ++i)
    {
        if (txSlots_[static_cast<size_t>(i)].interleaved.size() < needed)
            txSlots_[static_cast<size_t>(i)].interleaved.resize(needed, 0.0f);
        if (rxSlots_[static_cast<size_t>(i)].interleaved.size() < needed)
            rxSlots_[static_cast<size_t>(i)].interleaved.resize(needed, 0.0f);
    }
    for (int i = 0; i < kGfxFifoCapacity; ++i)
    {
        if (gfxSlots_[static_cast<size_t>(i)].interleaved.size() < needed)
            gfxSlots_[static_cast<size_t>(i)].interleaved.resize(needed, 0.0f);
    }

    txFifo_.reset();
    rxFifo_.reset();
    gfxFifo_.reset();
    rxPrimed_.store(false);

    setLatencySamples(samplesPerBlock * kPrimeBlocks);
    pendingScriptSend_.store(true);
    notify();
}

void RemoteJSFXProcessor::releaseResources()
{
}

void RemoteJSFXProcessor::ensureAdbForward()
{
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

    juce::StringArray args;
    args.add(adbCmd);
    args.add("forward");
    args.add("tcp:" + juce::String(remotejsfx::kDefaultPort));
    args.add("tcp:" + juce::String(remotejsfx::kDefaultPort));

    juce::ChildProcess proc;
    if (proc.start(args))
        proc.waitForProcessToFinish(1500);
}

bool RemoteJSFXProcessor::sendPacket(juce::StreamingSocket& sock, remotejsfx::MsgType type, const void* payload, uint32_t size)
{
    if (!sock.isConnected())
        return false;

    remotejsfx::PacketHeader hdr{};
    hdr.magic = remotejsfx::kMagic;
    hdr.msg_type = static_cast<uint16_t>(type);
    hdr.flags = 0;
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
    std::vector<uint8_t> scratchBuf(65536);
    int adbRetryCounter = 0;

    while (!threadShouldExit())
    {
        if (!sock || !sock->isConnected())
        {
            connected_.store(false);
            juce::String scriptCopy;
            {
                std::lock_guard<std::mutex> lock(metaMutex_);
                scriptCopy = loadedScriptSource_;
            }

            if (scriptCopy.isEmpty())
            {
                wait(100);
                continue;
            }

            if (adbRetryCounter % 6 == 0)
                ensureAdbForward();
            ++adbRetryCounter;

            auto candidate = std::make_unique<juce::StreamingSocket>();
            if (candidate->connect("127.0.0.1", remotejsfx::kDefaultPort, 150))
            {
                sock = std::move(candidate);
                connected_.store(true);
                pendingScriptSend_.store(true);
                adbRetryCounter = 0;
            }
            else
            {
                wait(300);
                continue;
            }
        }

        if (pendingScriptSend_.exchange(false))
        {
            juce::String scriptCopy;
            {
                std::lock_guard<std::mutex> lock(metaMutex_);
                scriptCopy = loadedScriptSource_;
            }

            if (scriptCopy.isNotEmpty())
            {
                auto utf8 = scriptCopy.toRawUTF8();
                auto len = static_cast<uint32_t>(std::strlen(utf8));
                scratchBuf.resize(sizeof(remotejsfx::LoadScriptPayloadHeader) + len);
                auto* lhdr = reinterpret_cast<remotejsfx::LoadScriptPayloadHeader*>(scratchBuf.data());
                lhdr->sample_rate = currentSampleRate_.load();
                lhdr->block_size = static_cast<uint32_t>(currentBlockSize_.load());
                lhdr->channels = 2;
                lhdr->reserved = 0;
                std::memcpy(scratchBuf.data() + sizeof(*lhdr), utf8, len);

                if (!sendPacket(*sock, remotejsfx::MsgType::LoadScript, scratchBuf.data(), static_cast<uint32_t>(scratchBuf.size())))
                {
                    sock->close();
                    sock.reset();
                    continue;
                }

                std::lock_guard<std::mutex> lock(metaMutex_);
                for (int i = 0; i < kMaxSliders; ++i)
                {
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
                    if (isActive)
                        mappedVal = m.minVal + norm * (m.maxVal - m.minVal);
                }
                if (!isActive)
                    continue;

                remotejsfx::SetParamPayload p{};
                p.slider_index = static_cast<uint16_t>(i);
                p.value = mappedVal;
                if (!sendPacket(*sock, remotejsfx::MsgType::SetParam, &p, sizeof(p)))
                {
                    sock->close();
                    sock.reset();
                    break;
                }
            }
        }
        if (!sock) continue;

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
            const size_t floatCount = static_cast<size_t>(slot.numSamples * slot.numChannels);
            const uint32_t reqSize = static_cast<uint32_t>(sizeof(remotejsfx::AudioPayloadHeader) + floatCount * sizeof(float));
            if (scratchBuf.size() < reqSize)
                scratchBuf.resize(reqSize);

            auto* ahdr = reinterpret_cast<remotejsfx::AudioPayloadHeader*>(scratchBuf.data());
            ahdr->seq_id = slot.seqId;
            ahdr->num_samples = static_cast<uint32_t>(slot.numSamples);
            ahdr->num_channels = static_cast<uint16_t>(slot.numChannels);
            ahdr->reserved = 0;
            std::memcpy(scratchBuf.data() + sizeof(*ahdr), slot.interleaved.data(), floatCount * sizeof(float));
            txFifo_.finishedRead(1);

            if (!sendPacket(*sock, remotejsfx::MsgType::AudioReq, scratchBuf.data(), reqSize))
            {
                sock->close();
                sock.reset();
                break;
            }

            remotejsfx::PacketHeader respHdr{};
            if (!readExact(*sock, &respHdr, sizeof(respHdr)) ||
                respHdr.magic != remotejsfx::kMagic ||
                respHdr.msg_type != static_cast<uint16_t>(remotejsfx::MsgType::AudioRes) ||
                respHdr.payload_len < sizeof(remotejsfx::AudioPayloadHeader) ||
                respHdr.payload_len > 1024 * 1024)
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

            const auto* rhdr = reinterpret_cast<const remotejsfx::AudioPayloadHeader*>(scratchBuf.data());
            const size_t respFloats = static_cast<size_t>(rhdr->num_samples) * static_cast<size_t>(rhdr->num_channels);
            if (sizeof(remotejsfx::AudioPayloadHeader) + respFloats * sizeof(float) <= respHdr.payload_len)
            {
                int wStart1, wSize1, wStart2, wSize2;
                rxFifo_.prepareToWrite(1, wStart1, wSize1, wStart2, wSize2);
                if (wSize1 > 0)
                {
                    auto& outSlot = rxSlots_[static_cast<size_t>(wStart1)];
                    if (outSlot.interleaved.size() < respFloats)
                        outSlot.interleaved.resize(respFloats);
                    outSlot.seqId = rhdr->seq_id;
                    outSlot.numSamples = static_cast<int>(rhdr->num_samples);
                    outSlot.numChannels = static_cast<int>(rhdr->num_channels);
                    std::memcpy(outSlot.interleaved.data(),
                                scratchBuf.data() + sizeof(remotejsfx::AudioPayloadHeader),
                                respFloats * sizeof(float));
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
        sendPacket(*sock, remotejsfx::MsgType::Unload, nullptr, 0);
        sock->close();
    }
    connected_.store(false);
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
    }

    parseJsfxSliders(src);
    scriptVersion_.fetch_add(1);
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
        notify();
    }
}

void RemoteJSFXProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const int numSamples = buffer.getNumSamples();
    const int numChannels = juce::jmin(2, buffer.getNumChannels());

    if (numSamples <= 0 || numChannels <= 0)
        return;

    if (gfxCaptureEnabled_.load(std::memory_order_relaxed))
    {
        int gStart1, gSize1, gStart2, gSize2;
        gfxFifo_.prepareToWrite(1, gStart1, gSize1, gStart2, gSize2);
        if (gSize1 > 0)
        {
            auto& gslot = gfxSlots_[static_cast<size_t>(gStart1)];
            const size_t needed = static_cast<size_t>(numSamples * numChannels);
            if (gslot.interleaved.size() >= needed)
            {
                gslot.numSamples = numSamples;
                gslot.numChannels = numChannels;
                for (int ch = 0; ch < numChannels; ++ch)
                {
                    const float* s = buffer.getReadPointer(ch);
                    for (int i = 0; i < numSamples; ++i)
                        gslot.interleaved[static_cast<size_t>(i * numChannels + ch)] = s[i];
                }
                gfxFifo_.finishedWrite(1);
            }
            else
            {
                gfxFifo_.finishedWrite(0);
            }
        }
        else
        {
            gfxFifo_.finishedWrite(0);
        }
    }

    if (!connected_.load())
        return;

    int wStart1, wSize1, wStart2, wSize2;
    txFifo_.prepareToWrite(1, wStart1, wSize1, wStart2, wSize2);
    if (wSize1 > 0)
    {
        auto& slot = txSlots_[static_cast<size_t>(wStart1)];
        const size_t needed = static_cast<size_t>(numSamples * numChannels);
        if (slot.interleaved.size() >= needed)
        {
            slot.seqId = txSeq_.fetch_add(1) + 1;
            slot.numSamples = numSamples;
            slot.numChannels = numChannels;
            for (int ch = 0; ch < numChannels; ++ch)
            {
                const float* src = buffer.getReadPointer(ch);
                for (int i = 0; i < numSamples; ++i)
                    slot.interleaved[static_cast<size_t>(i * numChannels + ch)] = src[i];
            }
            txFifo_.finishedWrite(1);
            notify();
        }
        else
        {
            txFifo_.finishedWrite(0);
        }
    }
    else
    {
        txFifo_.finishedWrite(0);
    }

    if (!rxPrimed_.load())
    {
        if (rxFifo_.getNumReady() >= kPrimeBlocks)
        {
            rxPrimed_.store(true);
        }
        else
        {
            buffer.clear();
            return;
        }
    }

    int rStart1, rSize1, rStart2, rSize2;
    rxFifo_.prepareToRead(1, rStart1, rSize1, rStart2, rSize2);
    if (rSize1 > 0)
    {
        const auto& outSlot = rxSlots_[static_cast<size_t>(rStart1)];
        const int copySamples = juce::jmin(numSamples, outSlot.numSamples);
        const int copyCh = juce::jmin(numChannels, outSlot.numChannels);
        if (static_cast<size_t>(copySamples * outSlot.numChannels) <= outSlot.interleaved.size())
        {
            for (int ch = 0; ch < copyCh; ++ch)
            {
                float* dst = buffer.getWritePointer(ch);
                for (int i = 0; i < copySamples; ++i)
                {
                    float s = outSlot.interleaved[static_cast<size_t>(i * outSlot.numChannels + ch)];
                    if (!std::isfinite(s))
                        s = 0.0f;
                    dst[i] = juce::jlimit(-2.0f, 2.0f, s);
                }
                for (int i = copySamples; i < numSamples; ++i)
                    dst[i] = 0.0f;
            }
        }
        rxFifo_.finishedRead(1);
    }
    else
    {
        rxFifo_.finishedRead(0);
        buffer.clear();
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
    std::memcpy(interleaved.data(), slot.interleaved.data(), count * sizeof(float));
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
            parseJsfxSliders(sSource);
            scriptVersion_.fetch_add(1);
            pendingScriptSend_.store(true);
            notify();
        }
    }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new RemoteJSFXProcessor();
}
