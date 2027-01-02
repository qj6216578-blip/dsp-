#pragma once
#include <JuceHeader.h>
#include "PluginProcessor.h"
#include "AutoUpdater.h"
#include "ysfx.h"
#include "SandboxReverbPanel.h"
#include "JsfxBrowserOverlay.h"
#include <memory>
#include <vector>

class RemoteJSFXEditor : public juce::AudioProcessorEditor,
                         private juce::Timer
{
public:
    explicit RemoteJSFXEditor(RemoteJSFXProcessor&);
    ~RemoteJSFXEditor() override;

    void paint(juce::Graphics&) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent& e) override;

private:
    class GfxCanvas : public juce::Component
    {
    public:
        explicit GfxCanvas(RemoteJSFXEditor& owner) : owner_(owner)
        {
            setWantsKeyboardFocus(true);
        }

        void paint(juce::Graphics& g) override;
        void mouseMove(const juce::MouseEvent& e) override;
        void mouseDown(const juce::MouseEvent& e) override;
        void mouseDrag(const juce::MouseEvent& e) override;
        void mouseUp(const juce::MouseEvent& e) override;
        void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override;
        bool keyPressed(const juce::KeyPress& key) override;

    private:
        void forwardMouse(const juce::MouseEvent& e, float wheelY, float wheelX);
        RemoteJSFXEditor& owner_;
    };

    struct ParamRow
    {
        int sliderIndex = 0;
        SliderMeta meta;
        std::unique_ptr<juce::Label> label;
        std::unique_ptr<juce::Slider> slider;
        std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachment;
        std::unique_ptr<juce::ComboBox> combo;
    };

    // v8.2: Ultra-slim 28px single-line Rack Chain tab strip with left-click drag reordering
    class RackChainBar : public juce::Component
    {
    public:
        explicit RackChainBar(RemoteJSFXEditor& owner) : owner_(owner) {}
        void paint(juce::Graphics& g) override;
        void mouseDown(const juce::MouseEvent& e) override;
        void mouseDrag(const juce::MouseEvent& e) override;
        void mouseUp(const juce::MouseEvent& e) override;

    private:
        struct ChipRect {
            int idx = 0;
            juce::Rectangle<int> bounds;
            juce::Rectangle<int> bypassHit;
            juce::Rectangle<int> closeHit;
        };
        std::vector<ChipRect> computeChips() const;
        int computeDropIndex(int x, const std::vector<ChipRect>& chips) const;
        RemoteJSFXEditor& owner_;
        int dragFromIdx_ = -1;
        int dragInsertIdx_ = -1;
        int dragStartX_ = 0;
        bool isDragging_ = false;
    };

    void timerCallback() override;
    void rebuildParamRows();
    void reloadGfxEffect();
    void updateEditorLayoutSize();

    static int32_t onShowMenu(void* userData, const char* menuSpec, int32_t xpos, int32_t ypos);

    RemoteJSFXProcessor& processor_;
    juce::TextButton loadButton_{ "Add Path" };
    juce::TextButton addSlotButton_{ "+" };
    RackChainBar rackChainBar_{ *this };
    uint32_t lastRackVersion_{ 0 };
    uint32_t lastRenderedSubId_{ 0 };
    juce::ToggleButton reverbButton_{ "Reverb" };
    juce::ToggleButton awayButton_{ "Away" };
    remotejsfx::JsfxBrowserOverlay jsfxBrowser_;
    int thumbCaptureTicks_{ 0 };
    juce::ComboBox modeCombo_;
    juce::ComboBox codecCombo_;
    juce::ToggleButton meterButton_{ "Meter" };
    juce::ToggleButton spkButton_{ "Spk" };
    juce::TextButton reportButton_{ "Rpt" };
    juce::TextEditor targetHostEditor_;
    juce::TextButton applyHostButton_{ "Apply" };
    juce::ToggleButton lockButton_{ "Export Lock" };
    juce::Label statusLabel_;
    juce::Label warningLabel_;

    std::unique_ptr<juce::LookAndFeel> customLaf_;
    juce::Rectangle<int> toolbarRect_;
    juce::Rectangle<int> contentRect_;
    juce::Rectangle<int> footerRect_;
    remotejsfx::AutoUpdater autoUpdater_;
    juce::Viewport paramViewport_;
    juce::Component paramContainer_;
    std::vector<std::unique_ptr<ParamRow>> paramRows_;

    GfxCanvas gfxCanvas_{ *this };
    SandboxReverbPanel sandboxPanel_;
    int64_t lastRemoteSandboxSeq_ = 0;
    bool forceReverbView_{ false };
    juce::Image gfxImage_;
    ysfx_config_u gfxConfig_;
    ysfx_u gfxFx_;
    bool hasGfx_{ false };
    bool gfxMouseDragging_{ false };
    bool inGfxRun_{ false };
    bool menuOpen_{ false };
    int32_t pendingMenuResult_{ 0 };
    bool replayMenuClick_{ false };
    int32_t lastMouseX_{ 0 };
    int32_t lastMouseY_{ 0 };
    uint32_t lastMouseButtons_{ 0 };
    uint32_t lastMouseMods_{ 0 };
    int32_t menuClickX_{ 0 };
    int32_t menuClickY_{ 0 };
    uint32_t menuClickButtons_{ 0 };
    uint32_t menuClickMods_{ 0 };
    int64_t lastSandboxSendMs_{ 0 };
    int lastSandboxSig_{ -1 };
    bool sandboxSendPending_{ false };
    remotejsfx::SandboxParamsPayload pendingSandboxParams_{};
    int gfxMouseGraceTicks_{ 0 };
    int gfxTickCounter_{ 0 };
    int targetGfxW_{ 640 };
    int targetGfxH_{ 180 };

    std::vector<float> gfxInterleaved_;
    std::vector<float> gfxInL_;
    std::vector<float> gfxInR_;
    std::vector<float> gfxOutL_;
    std::vector<float> gfxOutR_;

    std::unique_ptr<juce::FileChooser> fileChooser_;
    uint32_t lastScriptVersion_{ 0 };
    uint32_t lastStateVersion_{ 0 };
    void syncUiFromProcessorState();
};
