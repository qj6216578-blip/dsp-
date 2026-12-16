#pragma once
#include <JuceHeader.h>
#include "PluginProcessor.h"
#include "ysfx.h"

class RemoteJSFXEditor : public juce::AudioProcessorEditor,
                         private juce::Timer
{
public:
    explicit RemoteJSFXEditor(RemoteJSFXProcessor&);
    ~RemoteJSFXEditor() override = default;

    void paint(juce::Graphics&) override;
    void resized() override;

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

    void timerCallback() override;
    void refreshLabels();
    void reloadGfxEffect();

    static int32_t onShowMenu(void* userData, const char* menuSpec, int32_t xpos, int32_t ypos);

    RemoteJSFXProcessor& processor_;
    juce::TextButton loadButton_{ "Load .jsfx" };
    juce::Label statusLabel_;

    GfxCanvas gfxCanvas_{ *this };
    juce::Image gfxImage_;
    ysfx_config_u gfxConfig_;
    ysfx_u gfxFx_;
    bool hasGfx_{ false };

    juce::OwnedArray<juce::Slider> sliders_;
    juce::OwnedArray<juce::Label> sliderLabels_;
    juce::OwnedArray<juce::AudioProcessorValueTreeState::SliderAttachment> attachments_;
    std::unique_ptr<juce::FileChooser> fileChooser_;
    uint32_t lastScriptVersion_{ 0 };
};
