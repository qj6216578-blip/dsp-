#pragma once
#include <JuceHeader.h>
#include "PluginProcessor.h"

class RemoteJSFXEditor : public juce::AudioProcessorEditor,
                         private juce::Timer
{
public:
    explicit RemoteJSFXEditor(RemoteJSFXProcessor&);
    ~RemoteJSFXEditor() override = default;

    void paint(juce::Graphics&) override;
    void resized() override;

private:
    void timerCallback() override;
    void refreshLabels();

    RemoteJSFXProcessor& processor_;
    juce::TextButton loadButton_{ "Load .jsfx" };
    juce::Label statusLabel_;
    juce::OwnedArray<juce::Slider> sliders_;
    juce::OwnedArray<juce::Label> sliderLabels_;
    juce::OwnedArray<juce::AudioProcessorValueTreeState::SliderAttachment> attachments_;
    std::unique_ptr<juce::FileChooser> fileChooser_;
    juce::String lastScriptName_;
};
