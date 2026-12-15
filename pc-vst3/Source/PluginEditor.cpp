#include "PluginEditor.h"

RemoteJSFXEditor::RemoteJSFXEditor(RemoteJSFXProcessor& p)
    : AudioProcessorEditor(&p), processor_(p)
{
    addAndMakeVisible(loadButton_);
    loadButton_.onClick = [this] {
        juce::Component::SafePointer<RemoteJSFXEditor> safeThis(this);
        fileChooser_ = std::make_unique<juce::FileChooser>(
            "Select a JSFX script", juce::File(), "*");
        fileChooser_->launchAsync(
            juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
            [safeThis](const juce::FileChooser& fc) {
                if (safeThis == nullptr)
                    return;
                auto file = fc.getResult();
                if (file.existsAsFile())
                {
                    safeThis->processor_.loadJsfxFile(file);
                    safeThis->refreshLabels();
                }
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

        auto* lbl = sliderLabels_.add(new juce::Label());
        lbl->setJustificationType(juce::Justification::centred);
        lbl->setFont(juce::Font(12.0f));
        lbl->setText("Slider " + juce::String(i + 1), juce::dontSendNotification);
        addAndMakeVisible(lbl);
    }

    refreshLabels();
    setSize(580, 310);
    startTimerHz(4);
}

void RemoteJSFXEditor::refreshLabels()
{
    auto metas = processor_.getSliderMetas();
    bool anyActive = false;
    for (int i = 0; i < 8; ++i)
        if (metas[static_cast<size_t>(i)].active)
            anyActive = true;

    for (int i = 0; i < 8; ++i)
    {
        const auto& m = metas[static_cast<size_t>(i)];
        if (anyActive)
        {
            sliders_[i]->setVisible(m.active);
            sliderLabels_[i]->setVisible(m.active);
            if (m.active)
                sliderLabels_[i]->setText(m.name, juce::dontSendNotification);
        }
        else
        {
            sliders_[i]->setVisible(true);
            sliderLabels_[i]->setVisible(true);
            sliderLabels_[i]->setText("Slider " + juce::String(i + 1), juce::dontSendNotification);
        }
    }
}

void RemoteJSFXEditor::timerCallback()
{
    auto scriptName = processor_.getLoadedScriptName();
    if (scriptName != lastScriptName_)
    {
        lastScriptName_ = scriptName;
        refreshLabels();
    }

    auto conn = processor_.isConnected() ? "Android Connected" : "Waiting for ADB (127.0.0.1:19876)";
    statusLabel_.setText(conn + juce::String(" | Script: ") + scriptName,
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

    area.removeFromTop(10);
    int w = area.getWidth() / 4;
    int h = area.getHeight() / 2;
    for (int i = 0; i < sliders_.size(); ++i)
    {
        int row = i / 4;
        int col = i % 4;
        auto cell = juce::Rectangle<int>(area.getX() + col * w, area.getY() + row * h, w - 6, h - 6);
        sliderLabels_[i]->setBounds(cell.removeFromTop(20));
        sliders_[i]->setBounds(cell);
    }
}
