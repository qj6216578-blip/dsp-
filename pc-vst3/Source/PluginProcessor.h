#pragma once
#include <JuceHeader.h>
#include "protocol.h"
#include <atomic>
#include <mutex>
#include <vector>

class RemoteJSFXProcessor : public juce::AudioProcessor,
                            private juce::AudioProcessorValueTreeState::Listener
{
public:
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
    juce::String getLoadedScriptName() const { return loadedScriptName_; }

    juce::AudioProcessorValueTreeState apvts;

private:
    void parameterChanged(const juce::String& parameterID, float newValue) override;
    bool ensureConnected();
    void disconnectSocket();
    bool sendPacket(remotejsfx::MsgType type, const void* payload, uint32_t size);
    bool readExact(void* dst, int bytes);

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    std::unique_ptr<juce::StreamingSocket> socket_;
    std::mutex socketMutex_;
    std::atomic<bool> connected_{ false };

    uint32_t instanceId_ = 1;
    uint32_t seqId_ = 0;
    double currentSampleRate_ = 44100.0;
    int currentBlockSize_ = 512;

    juce::String loadedScriptSource_;
    juce::String loadedScriptName_{ "None" };
    std::vector<float> ioScratch_;
};
