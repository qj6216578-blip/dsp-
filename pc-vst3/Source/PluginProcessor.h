#pragma once
#include <JuceHeader.h>
#include "protocol.h"
#include <array>
#include <atomic>
#include <mutex>
#include <vector>

struct SliderMeta {
    bool active = false;
    bool hidden = false;
    juce::String name;
    float minVal = 0.0f;
    float maxVal = 1.0f;
    float defaultVal = 0.5f;
    float step = 0.0f;
    juce::StringArray enumLabels;
};

class RemoteJSFXProcessor : public juce::AudioProcessor,
                            private juce::AudioProcessorValueTreeState::Listener,
                            private juce::Thread
{
public:
    static constexpr int kMaxSliders = 16;
    static constexpr int kRingCapacity = 16;
    static constexpr int kGfxFifoCapacity = 8;
    static constexpr int kPrimeBlocks = 3;

    RemoteJSFXProcessor();
    ~RemoteJSFXProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    bool loadJsfxFile(const juce::File& file);
    bool isConnected() const { return connected_.load(); }
    juce::String getLoadedScriptName() const;
    juce::String getLoadedScriptPath() const;
    juce::String getLoadedScriptSource() const;
    uint32_t getScriptVersion() const { return scriptVersion_.load(); }
    double getCurrentSampleRate() const { return currentSampleRate_.load(); }
    int getCurrentBlockSize() const { return currentBlockSize_.load(); }

    std::array<SliderMeta, kMaxSliders> getSliderMetas() const;
    float getSliderRawValue(int sliderIndex) const;
    void setSliderRawValueFromUi(int sliderIndex, float rawValue);

    void setGfxCaptureEnabled(bool enabled) { gfxCaptureEnabled_.store(enabled, std::memory_order_relaxed); }
    bool popGfxAudioBlock(std::vector<float>& interleaved, int& numSamples, int& numChannels);

    juce::AudioProcessorValueTreeState apvts;

private:
    struct AudioBlockSlot {
        uint32_t seqId = 0;
        int numSamples = 0;
        int numChannels = 2;
        std::vector<float> interleaved;
    };

    void run() override;
    void ensureAdbForward();
    void parameterChanged(const juce::String& parameterID, float newValue) override;
    void parseJsfxSliders(const juce::String& source);
    bool sendPacket(juce::StreamingSocket& sock, remotejsfx::MsgType type, const void* payload, uint32_t size);
    bool readExact(juce::StreamingSocket& sock, void* dst, int bytes);

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    std::atomic<bool> connected_{ false };
    uint32_t instanceId_ = 1;
    std::atomic<uint32_t> txSeq_{ 0 };
    std::atomic<uint32_t> scriptVersion_{ 0 };

    std::atomic<double> currentSampleRate_{ 48000.0 };
    std::atomic<int> currentBlockSize_{ 2048 };

    juce::AbstractFifo txFifo_{ kRingCapacity };
    std::array<AudioBlockSlot, kRingCapacity> txSlots_;

    juce::AbstractFifo rxFifo_{ kRingCapacity };
    std::array<AudioBlockSlot, kRingCapacity> rxSlots_;
    std::atomic<bool> rxPrimed_{ false };

    juce::AbstractFifo gfxFifo_{ kGfxFifoCapacity };
    std::array<AudioBlockSlot, kGfxFifoCapacity> gfxSlots_;
    std::atomic<bool> gfxCaptureEnabled_{ false };

    mutable std::mutex metaMutex_;
    juce::String loadedScriptSource_;
    juce::String loadedScriptName_{ "None" };
    juce::String loadedScriptPath_;
    std::atomic<bool> pendingScriptSend_{ false };
    std::array<SliderMeta, kMaxSliders> sliderMetas_;

    std::array<std::atomic<float>, kMaxSliders> pendingParamValues_;
    std::array<std::atomic<bool>, kMaxSliders> pendingParamDirty_;
};
