#include "PluginEditor.h"

RemoteJSFXEditor::RemoteJSFXEditor(RemoteJSFXProcessor& p)
    : AudioProcessorEditor(&p), processor_(p)
{
    addAndMakeVisible(loadButton_);
    loadButton_.onClick = [this] {
        fileChooser_ = std::make_unique<juce::FileChooser>(
            "Select a JSFX script", juce::File(), "*.jsfx;*");
        fileChooser_->launchAsync(
            juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
            [this](const juce::FileChooser& fc) {
                auto file = fc.getResult();
                if (file.existsAsFile())
                    processor_.loadJsfxFile(file);
            });
    };

    addAndMakeVisible(statusLabel_);
    for (int i = 0; i < 8; ++i)
    {
        auto* s = sliders_.add(new juce::Slider(juce::Slider::RotaryHorizontalVerticalDrag,
                                                juce::Slider::TextBoxBelow));
        addAndMakeVisible(s);
        attachments_.add(new juce::AudioProcessorValueTreeState::SliderAttachment(
            processor_.apvts, "slider_" + juce::String(i), *s));
    }

    setSize(520, 260);
    startTimerHz(4);
}

void RemoteJSFXEditor::timerCallback()
{
    auto conn = processor_.isConnected() ? "Android Connected" : "Waiting for ADB (127.0.0.1:19876)";
    statusLabel_.setText(conn + juce::String(" | Script: ") + processor_.getLoadedScriptName(),
                         juce::dontSendNotification);
}

void RemoteJSFXEditor::paint(juce::Graphics& g)
{
    g.fillAll(juce::Colour(0xff1e222a));
}

void RemoteJSFXEditor::resized()
{
    auto area = getLocalBounds().reduced(12);
    auto top = area.removeFromTop(32);
    loadButton_.setBounds(top.removeFromLeft(110));
    top.removeFromLeft(10);
    statusLabel_.setBounds(top);

    area.removeFromTop(12);
    int w = area.getWidth() / 4;
    int h = area.getHeight() / 2;
    for (int i = 0; i < sliders_.size(); ++i)
    {
        int row = i / 4;
        int col = i % 4;
        sliders_[i]->setBounds(area.getX() + col * w, area.getY() + row * h, w - 6, h - 6);
    }
}
