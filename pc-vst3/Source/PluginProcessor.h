#pragma once
#include <JuceHeader.h>
#include "protocol.h"
#include "AiCoordinator.h"
#include "ysfx.h"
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

struct DepFileEntry {
    juce::String relPath;
    juce::MemoryBlock data;
};

class RemoteJSFXProcessor : public juce::AudioProcessor,
                            private juce::AudioProcessorValueTreeState::Listener,
                            private juce::Thread
{
public:
    static constexpr int kMaxSliders = 64;
    static constexpr int kRingCapacity = 16;
    static constexpr int kGfxFifoCapacity = 8;
    static constexpr int kPrimeBlocks = 3;
    static constexpr int kMaxChannels = 4; // 2 main + optional 2 sidechain

    RemoteJSFXProcessor();
    ~RemoteJSFXProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
    bool supportsDoublePrecisionProcessing() const override { return true; }
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlock(juce::AudioBuffer<double>&, juce::MidiBuffer&) override;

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
    bool isUsingAndroid() const { return activeRouteAndroid_.load(); }
    bool isUsingDoubleTransport() const { return useDoubleTransport_.load(); }
    float getPhoneLoadPct() const { return phoneLoadPct_.load(); }
    juce::String getExportWarning() const;
    void clearExportWarning();

    static bool isGlobalExportLocked() { return gGlobalExportLock.load(); }
    static void setGlobalExportLocked(bool locked) { gGlobalExportLock.store(locked); }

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
        bool isDouble = true;
        std::vector<double> interleavedD;
        std::vector<float> interleavedF;
    };

    void run() override;
    void ensureAdbForward();
    void parameterChanged(const juce::String& parameterID, float newValue) override;
    void parseJsfxSliders(const juce::String& source);
    void scanDependencies(const juce::File& scriptFile, const juce::String& source);
    void reloadLocalFx();
    void processLocalDouble(const double* const* inChs, double* const* outChs, int numSamples, int numCh);
    bool sendPacket(juce::StreamingSocket& sock, remotejsfx::MsgType type, uint16_t flags, const void* payload, uint32_t size);
    bool readExact(juce::StreamingSocket& sock, void* dst, int bytes);

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    static std::atomic<bool> gGlobalExportLock;

    std::atomic<bool> connected_{ false };
    std::atomic<bool> activeRouteAndroid_{ false };
    std::atomic<bool> wantAndroid_{ false };
    std::atomic<bool> useDoubleTransport_{ true };
    std::atomic<bool> goingOffline_{ false };
    std::atomic<float> phoneLoadPct_{ 0.0f };
    std::atomic<float> localCostMs_{ 0.1f };
    std::atomic<float> lastRttMs_{ 0.0f };
    std::atomic<bool> inputSilent_{ false };

    int silentBlockStreak_ = 0;
    float crossfadeMix_ = 0.0f; // 0.0 = PC Local, 1.0 = Android
    bool prevShouldSendAndroid_ = false;
    uint32_t blockCounter_ = 0;
    uint32_t instanceId_ = 1;
    std::atomic<uint32_t> txSeq_{ 0 };
    std::atomic<uint32_t> scriptVersion_{ 0 };
    int activePort_ = remotejsfx::kDefaultPort;

    std::atomic<double> currentSampleRate_{ 48000.0 };
    std::atomic<int> currentBlockSize_{ 2048 };

    juce::AbstractFifo txFifo_{ kRingCapacity };
    std::array<AudioBlockSlot, kRingCapacity> txSlots_;

    juce::AbstractFifo rxFifo_{ kRingCapacity };
    std::array<AudioBlockSlot, kRingCapacity> rxSlots_;
    std::atomic<bool> rxPrimed_{ false };

    // Constant-PDC delay line for PC-local fallback so switching never shifts REAPER timeline
    std::array<std::vector<double>, kMaxChannels> localDelayBuf_;
    int localDelayWritePos_ = 0;
    int localDelayLen_ = 0;

    // Local ysfx fallback engine
    std::mutex localFxMutex_;
    ysfx_config_u localConfig_;
    ysfx_u localFx_;
    std::array<std::vector<double>, kMaxChannels> localInD_;
    std::array<std::vector<double>, kMaxChannels> localOutD_;
    std::vector<double> scratchD_;
    std::vector<float> scratchF_;
    std::vector<double> remoteOutD_;

    juce::AbstractFifo gfxFifo_{ kGfxFifoCapacity };
    std::array<AudioBlockSlot, kGfxFifoCapacity> gfxSlots_;
    std::atomic<bool> gfxCaptureEnabled_{ false };

    mutable std::mutex metaMutex_;
    juce::String loadedScriptSource_;
    juce::String loadedScriptName_{ "None" };
    juce::String loadedScriptPath_;
    juce::String exportWarning_;
    std::vector<DepFileEntry> depFiles_;
    std::atomic<bool> pendingScriptSend_{ false };
    std::atomic<bool> pendingLocalReload_{ false };
    std::array<SliderMeta, kMaxSliders> sliderMetas_;

    std::array<std::atomic<float>, kMaxSliders> pendingParamValues_;
    std::array<std::atomic<bool>, kMaxSliders> pendingParamDirty_;
    std::array<std::atomic<bool>, kMaxSliders> localParamDirty_;

    remotejsfx::AiCoordinator ai_;
};
