#include "PluginProcessor.h"
#include "PluginEditor.h"
#include <cstring>

static std::atomic<uint32_t> gNextInstanceId{ 1 };

RemoteJSFXProcessor::RemoteJSFXProcessor()
    : AudioProcessor(BusesProperties()
        .withInput("Input", juce::AudioChannelSet::stereo(), true)
        .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      apvts(*this, nullptr, "PARAMS", createParameterLayout()),
      instanceId_(gNextInstanceId.fetch_add(1))
{
    for (int i = 0; i < 16; ++i)
        apvts.addParameterListener("slider_" + juce::String(i), this);
}

RemoteJSFXProcessor::~RemoteJSFXProcessor()
{
    disconnectSocket();
}

juce::AudioProcessorValueTreeState::ParameterLayout RemoteJSFXProcessor::createParameterLayout()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;
    for (int i = 0; i < 16; ++i)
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
    currentSampleRate_ = sampleRate;
    currentBlockSize_ = samplesPerBlock;
    ioScratch_.resize(static_cast<size_t>(samplesPerBlock * 2));
    setLatencySamples(samplesPerBlock);
}

void RemoteJSFXProcessor::releaseResources()
{
}

bool RemoteJSFXProcessor::ensureConnected()
{
    if (connected_.load() && socket_ && socket_->isConnected())
        return true;

    socket_ = std::make_unique<juce::StreamingSocket>();
    if (socket_->connect("127.0.0.1", remotejsfx::kDefaultPort, 50))
    {
        connected_.store(true);
        if (loadedScriptSource_.isNotEmpty())
        {
            auto utf8 = loadedScriptSource_.toRawUTF8();
            auto len = static_cast<uint32_t>(std::strlen(utf8));
            std::vector<uint8_t> buf(sizeof(remotejsfx::LoadScriptPayloadHeader) + len);
            auto* hdr = reinterpret_cast<remotejsfx::LoadScriptPayloadHeader*>(buf.data());
            hdr->sample_rate = currentSampleRate_;
            hdr->block_size = static_cast<uint32_t>(currentBlockSize_);
            hdr->channels = 2;
            hdr->reserved = 0;
            std::memcpy(buf.data() + sizeof(*hdr), utf8, len);
            sendPacket(remotejsfx::MsgType::LoadScript, buf.data(), static_cast<uint32_t>(buf.size()));
        }
        return true;
    }
    connected_.store(false);
    return false;
}

void RemoteJSFXProcessor::disconnectSocket()
{
    std::lock_guard<std::mutex> lock(socketMutex_);
    if (socket_ && socket_->isConnected())
    {
        sendPacket(remotejsfx::MsgType::Unload, nullptr, 0);
        socket_->close();
    }
    socket_.reset();
    connected_.store(false);
}

bool RemoteJSFXProcessor::sendPacket(remotejsfx::MsgType type, const void* payload, uint32_t size)
{
    if (!socket_ || !socket_->isConnected())
        return false;

    remotejsfx::PacketHeader hdr{};
    hdr.magic = remotejsfx::kMagic;
    hdr.msg_type = static_cast<uint16_t>(type);
    hdr.flags = 0;
    hdr.instance_id = instanceId_;
    hdr.payload_len = size;

    if (socket_->write(&hdr, sizeof(hdr)) != sizeof(hdr))
        return false;
    if (size > 0 && socket_->write(payload, static_cast<int>(size)) != static_cast<int>(size))
        return false;
    return true;
}

bool RemoteJSFXProcessor::readExact(void* dst, int bytes)
{
    int total = 0;
    auto* ptr = static_cast<uint8_t*>(dst);
    while (total < bytes)
    {
        if (socket_->waitUntilReady(true, 15) <= 0)
            return false;
        int n = socket_->read(ptr + total, bytes - total, false);
        if (n <= 0)
            return false;
        total += n;
    }
    return true;
}

bool RemoteJSFXProcessor::loadJsfxFile(const juce::File& file)
{
    if (!file.existsAsFile())
        return false;

    loadedScriptSource_ = file.loadFileAsString();
    loadedScriptName_ = file.getFileName();

    std::lock_guard<std::mutex> lock(socketMutex_);
    if (!ensureConnected())
        return false;

    auto utf8 = loadedScriptSource_.toRawUTF8();
    auto len = static_cast<uint32_t>(std::strlen(utf8));
    std::vector<uint8_t> buf(sizeof(remotejsfx::LoadScriptPayloadHeader) + len);
    auto* hdr = reinterpret_cast<remotejsfx::LoadScriptPayloadHeader*>(buf.data());
    hdr->sample_rate = currentSampleRate_;
    hdr->block_size = static_cast<uint32_t>(currentBlockSize_);
    hdr->channels = 2;
    hdr->reserved = 0;
    std::memcpy(buf.data() + sizeof(*hdr), utf8, len);

    return sendPacket(remotejsfx::MsgType::LoadScript, buf.data(), static_cast<uint32_t>(buf.size()));
}

void RemoteJSFXProcessor::parameterChanged(const juce::String& parameterID, float newValue)
{
    if (!parameterID.startsWith("slider_"))
        return;

    int idx = parameterID.fromFirstOccurrenceOf("slider_", false, false).getIntValue();
    remotejsfx::SetParamPayload p{};
    p.slider_index = static_cast<uint16_t>(idx);
    p.value = newValue;

    std::lock_guard<std::mutex> lock(socketMutex_);
    if (connected_.load())
        sendPacket(remotejsfx::MsgType::SetParam, &p, sizeof(p));
}

void RemoteJSFXProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const int numSamples = buffer.getNumSamples();
    const int numChannels = juce::jmin(2, buffer.getNumChannels());

    if (loadedScriptSource_.isEmpty() || numSamples <= 0 || numChannels <= 0)
        return;

    std::unique_lock<std::mutex> lock(socketMutex_, std::try_to_lock);
    if (!lock.owns_lock() || !ensureConnected())
        return; // Bypass safely on disconnect or contention

    const size_t floatCount = static_cast<size_t>(numSamples * numChannels);
    if (ioScratch_.size() < floatCount)
        ioScratch_.resize(floatCount);

    for (int ch = 0; ch < numChannels; ++ch)
    {
        const float* src = buffer.getReadPointer(ch);
        for (int i = 0; i < numSamples; ++i)
            ioScratch_[static_cast<size_t>(i * numChannels + ch)] = src[i];
    }

    std::vector<uint8_t> reqBuf(sizeof(remotejsfx::AudioPayloadHeader) + floatCount * sizeof(float));
    auto* reqHdr = reinterpret_cast<remotejsfx::AudioPayloadHeader*>(reqBuf.data());
    reqHdr->seq_id = ++seqId_;
    reqHdr->num_samples = static_cast<uint32_t>(numSamples);
    reqHdr->num_channels = static_cast<uint16_t>(numChannels);
    reqHdr->reserved = 0;
    std::memcpy(reqBuf.data() + sizeof(*reqHdr), ioScratch_.data(), floatCount * sizeof(float));

    if (!sendPacket(remotejsfx::MsgType::AudioReq, reqBuf.data(), static_cast<uint32_t>(reqBuf.size())))
    {
        connected_.store(false);
        return;
    }

    remotejsfx::PacketHeader respHdr{};
    if (!readExact(&respHdr, sizeof(respHdr)) || respHdr.magic != remotejsfx::kMagic)
    {
        connected_.store(false);
        return;
    }

    if (respHdr.payload_len > sizeof(remotejsfx::AudioPayloadHeader))
    {
        std::vector<uint8_t> respBuf(respHdr.payload_len);
        if (!readExact(respBuf.data(), static_cast<int>(respHdr.payload_len)))
        {
            connected_.store(false);
            return;
        }
        const float* outInterleaved = reinterpret_cast<const float*>(respBuf.data() + sizeof(remotejsfx::AudioPayloadHeader));
        for (int ch = 0; ch < numChannels; ++ch)
        {
            float* dst = buffer.getWritePointer(ch);
            for (int i = 0; i < numSamples; ++i)
                dst[i] = outInterleaved[i * numChannels + ch];
        }
    }
}

juce::AudioProcessorEditor* RemoteJSFXProcessor::createEditor()
{
    return new RemoteJSFXEditor(*this);
}

void RemoteJSFXProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    state.setProperty("scriptName", loadedScriptName_, nullptr);
    state.setProperty("scriptSource", loadedScriptSource_, nullptr);
    std::unique_ptr<juce::XmlElement> xml(state.createXml());
    copyXmlToBinary(*xml, destData);
}

void RemoteJSFXProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xmlState(getXmlFromBinary(data, sizeInBytes));
    if (xmlState && xmlState->hasTagName(apvts.state.getType()))
    {
        auto tree = juce::ValueTree::fromXml(*xmlState);
        loadedScriptName_ = tree.getProperty("scriptName", "None");
        loadedScriptSource_ = tree.getProperty("scriptSource", "");
        apvts.replaceState(tree);
    }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new RemoteJSFXProcessor();
}
