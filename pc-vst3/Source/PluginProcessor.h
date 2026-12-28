#pragma once
#include <JuceHeader.h>
#include "protocol.h"
#include "AiCoordinator.h"
#include "MultiplexedTransport.h"
#include "MasterMeter.h"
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
                            private juce::Timer
{
public:
    static constexpr int kMaxSliders = 64;
    static constexpr int kRingCapacity = 32;
    static constexpr int kGfxFifoCapacity = 8;
    static constexpr int kPrimeBlocks = 6;
    static constexpr int kMaxChannels = 4;

    RemoteJSFXProcessor();
    ~RemoteJSFXProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void updateTrackProperties(const TrackProperties& properties) override;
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
    bool isConnected() const { return remotejsfx::MultiplexedTransport::instance().isConnected(); }
    bool isUsingAndroid() const { return activeRouteAndroid_.load(); }
    bool isUsingDoubleTransport() const { return useDoubleTransport_.load(); }
    float getBandwidthMBs() const { return remotejsfx::MultiplexedTransport::instance().getBandwidthMBs(); }
    int getCompRatioPct() const { return remotejsfx::MultiplexedTransport::instance().getCompRatioPct(); }
    float getPhoneLoadPct() const { return remotejsfx::MultiplexedTransport::instance().getPhoneLoadPct(); }
    int getTracksOnPhone() const { return tracksOnPhone_.load(); }
    int getTotalTracks() const { return totalTracks_.load(); }
    juce::String getExportWarning() const;
    void clearExportWarning();

    void setMeterOnlyMode(bool enabled);
    void updateReportedLatency();
    bool isMeterOnlyMode() const { return meterOnlyMode_.load(std::memory_order_relaxed); }
    uint32_t getInstanceId() const { return instanceId_; }
    float takeInputEnvL() { return inputEnvPeakL_.exchange(0.0f, std::memory_order_acq_rel); }
    float takeInputEnvR() { return inputEnvPeakR_.exchange(0.0f, std::memory_order_acq_rel); }
    void setSandboxEnabled(bool enabled)
    {
        sandboxEnabled_.store(enabled, std::memory_order_relaxed);
        if (enabled) sandboxParamsSyncedOnConn_.store(false, std::memory_order_relaxed);
    }
    bool isSandboxEnabled() const { return sandboxEnabled_.load(std::memory_order_relaxed); }
    void setSavedSandboxPreset(int idx) { savedSandboxPreset_.store(idx, std::memory_order_relaxed); }
    int getSavedSandboxPreset() const { return savedSandboxPreset_.load(std::memory_order_relaxed); }
    uint32_t getStateVersion() const { return stateVersion_.load(std::memory_order_relaxed); }
    void setSavedSandboxParams(const remotejsfx::SandboxParamsPayload& p, bool markSynced = false)
    {
        {
            std::lock_guard<std::mutex> lock(sandboxStateMutex_);
            savedSandboxParams_ = p;
            hasSavedSandboxParams_ = true;
        }
        sandboxParamsSyncedOnConn_.store(markSynced, std::memory_order_relaxed);
    }
    bool getSavedSandboxParams(remotejsfx::SandboxParamsPayload& out) const
    {
        std::lock_guard<std::mutex> lock(sandboxStateMutex_);
        if (!hasSavedSandboxParams_) return false;
        out = savedSandboxParams_;
        return true;
    }
    void setPhoneMonitorEnabled(bool enabled) { phoneMonitorEnabled_.store(enabled, std::memory_order_relaxed); }
    bool isPhoneMonitorEnabled() const { return phoneMonitorEnabled_.load(std::memory_order_relaxed); }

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

    void timerCallback() override;
    void syncScriptAndParams();
    void onRemoteAudio(uint32_t seqId, int numSamples, int numChannels,
                       bool isDouble, const uint8_t* data, size_t bytes, float rttMs, float procMs);
    void parameterChanged(const juce::String& parameterID, float newValue) override;
    void parseJsfxSliders(const juce::String& source, bool applyDefaults = true);
    void scanDependencies(const juce::File& scriptFile, const juce::String& source);
    void reloadLocalFx();
    void processLocalDouble(const double* const* inChs, double* const* outChs, int numSamples, int numCh);

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    static std::atomic<bool> gGlobalExportLock;

    std::atomic<bool> activeRouteAndroid_{ false };
    std::atomic<bool> wantAndroid_{ false };
    std::atomic<bool> preWarmLocal_{ false };
    std::atomic<bool> useDoubleTransport_{ true };
    std::atomic<bool> isHeavyTrack_{ false };
    std::atomic<bool> scriptSyncedOnConn_{ false };
    std::atomic<bool> scriptConfirmedOnPhone_{ false };
    std::atomic<int> scriptRetryCount_{ 0 };
    std::atomic<int64_t> nextScriptRetryMs_{ 0 };
    static constexpr int kMaxScriptRetries = 3;
    uint32_t lastSyncedEpoch_ = 0;
    std::atomic<float> localCostMs_{ 0.1f };
    std::atomic<float> androidCostMs_{ 0.0f };
    std::atomic<float> lastRttMs_{ 0.0f };
    std::atomic<bool> inputSilent_{ false };
    std::atomic<bool> meterOnlyMode_{ false };
    std::atomic<bool> sandboxEnabled_{ false };
    std::atomic<int> savedSandboxPreset_{ 2 };
    std::atomic<uint32_t> stateVersion_{ 0 };
    mutable std::mutex sandboxStateMutex_;
    remotejsfx::SandboxParamsPayload savedSandboxParams_{};
    bool hasSavedSandboxParams_{ false };
    std::atomic<bool> sandboxParamsSyncedOnConn_{ false };
    int64_t lastScriptAckMs_{ 0 };
    bool takeoverDiagLogged_{ false };
    std::atomic<bool> phoneMonitorEnabled_{ false };
    uint32_t lastRemoteMonSeq_ = 0;
    std::atomic<int> autoTrackRole_{ 0 }; // 0=Backing, 1=Vocal, 2=Master
    remotejsfx::MasterMeterAnalyzer masterMeter_;
    std::vector<float> meterL_, meterR_, monitorInterleaved_;
    int64_t lastMeterSendMs_ = 0;
    std::atomic<int> tracksOnPhone_{ 0 };
    std::atomic<int> totalTracks_{ 0 };

    bool prevShouldSendAndroid_ = false;
    uint32_t blockCounter_ = 0;
    int silentBlockStreak_ = 0;
    float crossfadeMix_ = 0.0f;
    uint32_t instanceId_ = 1;
    std::atomic<float> inputEnvPeakL_{0.0f};
    std::atomic<float> inputEnvPeakR_{0.0f};
    std::atomic<uint32_t> scriptVersion_{ 0 };

    std::atomic<double> currentSampleRate_{ 48000.0 };
    std::atomic<int> currentBlockSize_{ 2048 };

    juce::AbstractFifo rxFifo_{ kRingCapacity };
    std::array<AudioBlockSlot, kRingCapacity> rxSlots_;
    std::atomic<bool> rxPrimed_{ false };

    std::array<std::vector<double>, kMaxChannels> localDelayBuf_;
    std::array<std::vector<double>, 2> remoteShadowBuf_;
    std::array<std::vector<double>, 2> offlineDelayBuf_;
    int offlineDelayWritePos_ = 0;
    bool offlineWasActive_ = false;
    bool prevTransportPlaying_ = false;
    int64_t lastTransportSample_ = -1;
    int transportDropGraceBlocks_ = 0;
    int warmupBlocksLeft_ = 0;
    int lateHoldStreak_ = 0;
    int missStreak_ = 0;
    int reSyncCooldown_ = 0;
    uint32_t minValidSeq_ = 0;
    int reverbResumeFadeSamples_ = 0;
    int localDelayWritePos_ = 0;
    int localDelayLen_ = 0;
    int reportedLatencySamples_ = -1;

    std::mutex localFxMutex_;
    ysfx_config_u localConfig_;
    ysfx_u localFx_;
    std::array<std::vector<double>, kMaxChannels> localInD_;
    std::array<std::vector<double>, kMaxChannels> localOutD_;
    std::vector<double> txPackD_;
    std::vector<float> txPackF_;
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
};
