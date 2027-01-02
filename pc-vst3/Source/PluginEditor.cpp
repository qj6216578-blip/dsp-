#include "DiagnosticLog.h"
#include "PluginEditor.h"
#include "AppIconData.h"
#include <cmath>
#include <utility>
#include <vector>

static uint32_t toYsfxMods(const juce::ModifierKeys& m)
{
    uint32_t mods = 0;
    if (m.isShiftDown()) mods |= ysfx_mod_shift;
    if (m.isCtrlDown())  mods |= ysfx_mod_ctrl;
    if (m.isAltDown())   mods |= ysfx_mod_alt;
    if (m.isCommandDown()) mods |= ysfx_mod_super;
    return mods;
}

static uint32_t toYsfxButtons(const juce::ModifierKeys& m)
{
    uint32_t btns = 0;
    if (m.isLeftButtonDown())   btns |= ysfx_button_left;
    if (m.isMiddleButtonDown()) btns |= ysfx_button_middle;
    if (m.isRightButtonDown())  btns |= ysfx_button_right;
    return btns;
}

void RemoteJSFXEditor::GfxCanvas::paint(juce::Graphics& g)
{
    g.fillAll(juce::Colours::black);
    if (owner_.gfxImage_.isValid())
        g.drawImage(owner_.gfxImage_, getLocalBounds().toFloat());
}

void RemoteJSFXEditor::GfxCanvas::forwardMouse(const juce::MouseEvent& e, float wheelY, float wheelX)
{
    if (!owner_.gfxFx_ || !owner_.hasGfx_)
        return;

    // Keep ysfx @gfx at 1:1 logical scale to prevent oversized/cropped corner rendering on macOS Retina
    // (e.g. ReEQ.jsfx) and keep mouse hit-testing aligned with drawn pixels.
    const double scale = 1.0;

    int32_t x = static_cast<int32_t>(e.position.x * scale);
    int32_t y = static_cast<int32_t>(e.position.y * scale);
    const uint32_t mods = toYsfxMods(e.mods);
    const uint32_t btns = toYsfxButtons(e.mods);
    owner_.lastMouseX_ = x;
    owner_.lastMouseY_ = y;
    owner_.lastMouseMods_ = mods;
    owner_.lastMouseButtons_ = btns;
    ysfx_gfx_update_mouse(
        owner_.gfxFx_.get(),
        mods,
        x, y,
        btns,
        static_cast<ysfx_real>(wheelY),
        static_cast<ysfx_real>(wheelX)
    );
}

void RemoteJSFXEditor::GfxCanvas::mouseMove(const juce::MouseEvent& e) { forwardMouse(e, 0.0f, 0.0f); }
void RemoteJSFXEditor::GfxCanvas::mouseDown(const juce::MouseEvent& e) { owner_.gfxMouseDragging_ = true; grabKeyboardFocus(); forwardMouse(e, 0.0f, 0.0f); }
void RemoteJSFXEditor::GfxCanvas::mouseDrag(const juce::MouseEvent& e) { forwardMouse(e, 0.0f, 0.0f); }
void RemoteJSFXEditor::GfxCanvas::mouseUp(const juce::MouseEvent& e)   { owner_.gfxMouseDragging_ = false; owner_.gfxMouseGraceTicks_ = 4; forwardMouse(e, 0.0f, 0.0f); }

void RemoteJSFXEditor::GfxCanvas::mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel)
{
    owner_.gfxMouseGraceTicks_ = 4;
    forwardMouse(e, wheel.deltaY * 4.0f, wheel.deltaX * 4.0f);
}

bool RemoteJSFXEditor::GfxCanvas::keyPressed(const juce::KeyPress& key)
{
    if (!owner_.gfxFx_ || !owner_.hasGfx_)
        return false;

    uint32_t k = static_cast<uint32_t>(key.getTextCharacter());
    if (key == juce::KeyPress::backspaceKey) k = ysfx_key_backspace;
    else if (key == juce::KeyPress::escapeKey) k = ysfx_key_escape;
    else if (key == juce::KeyPress::deleteKey) k = ysfx_key_delete;
    else if (key == juce::KeyPress::leftKey)   k = ysfx_key_left;
    else if (key == juce::KeyPress::upKey)     k = ysfx_key_up;
    else if (key == juce::KeyPress::rightKey)  k = ysfx_key_right;
    else if (key == juce::KeyPress::downKey)   k = ysfx_key_down;
    else if (key == juce::KeyPress::homeKey)   k = ysfx_key_home;
    else if (key == juce::KeyPress::endKey)    k = ysfx_key_end;
    else if (key == juce::KeyPress::pageUpKey) k = ysfx_key_page_up;
    else if (key == juce::KeyPress::pageDownKey) k = ysfx_key_page_down;

    if (k != 0)
    {
        ysfx_gfx_add_key(owner_.gfxFx_.get(), toYsfxMods(key.getModifiers()), k, true);
        return true;
    }
    return false;
}

int32_t RemoteJSFXEditor::onShowMenu(void* userData, const char* menuSpec, int32_t xpos, int32_t ypos)
{
    auto* self = static_cast<RemoteJSFXEditor*>(userData);
    if (!self || !menuSpec)
        return 0;

    ysfx_menu_u menu(ysfx_parse_menu(menuSpec));
    if (!menu)
        return 0;

    std::vector<std::pair<juce::PopupMenu, juce::String>> stack;
    stack.emplace_back(juce::PopupMenu(), juce::String());

    for (uint32_t i = 0; i < menu->insn_count; ++i)
    {
        const auto& insn = menu->insns[i];
        auto& cur = stack.back().first;
        switch (insn.opcode)
        {
            case ysfx_menu_item:
                cur.addItem(
                    static_cast<int>(insn.id),
                    juce::String::fromUTF8(insn.name ? insn.name : ""),
                    (insn.item_flags & ysfx_menu_item_disabled) == 0,
                    (insn.item_flags & ysfx_menu_item_checked) != 0
                );
                break;
            case ysfx_menu_separator:
                cur.addSeparator();
                break;
            case ysfx_menu_sub:
                stack.emplace_back(juce::PopupMenu(), juce::String::fromUTF8(insn.name ? insn.name : ""));
                break;
            case ysfx_menu_endsub:
                if (stack.size() > 1)
                {
                    auto finished = std::move(stack.back());
                    stack.pop_back();
                    stack.back().first.addSubMenu(finished.second, finished.first);
                }
                break;
        }
    }

    // v8.0 (#2): Non-blocking async PopupMenu avoids macOS REAPER VST3 nested modal-loop freeze
    if (self->pendingMenuResult_ != 0)
    {
        const int32_t r = self->pendingMenuResult_;
        self->pendingMenuResult_ = 0;
        return r;
    }
    if (self->menuOpen_)
        return 0;
    self->menuOpen_ = true;
    self->menuClickX_ = self->lastMouseX_;
    self->menuClickY_ = self->lastMouseY_;
    self->menuClickMods_ = self->lastMouseMods_;
    self->menuClickButtons_ = (self->lastMouseButtons_ != 0) ? self->lastMouseButtons_ : 1u;
    self->gfxMouseDragging_ = false;
    self->gfxMouseGraceTicks_ = 0;
    auto screenPos = self->gfxCanvas_.localPointToGlobal(juce::Point<int>(xpos, ypos));
    juce::Component::SafePointer<RemoteJSFXEditor> safeSelf(self);
    stack.front().first.showMenuAsync(
        juce::PopupMenu::Options()
            .withTargetScreenArea(juce::Rectangle<int>(screenPos.x, screenPos.y, 1, 1)),
        [safeSelf](int result) {
            if (safeSelf != nullptr)
            {
                safeSelf->pendingMenuResult_ = static_cast<int32_t>(result);
                safeSelf->replayMenuClick_ = (result > 0);
                safeSelf->gfxMouseDragging_ = false;
                safeSelf->gfxMouseGraceTicks_ = (result > 0) ? 6 : 0;
                safeSelf->menuOpen_ = false;
                // v8.5: Immediately replay the menu trigger click for 1 frame so JSFX consumes
                // pendingMenuResult_ immediately without waiting for the user to click again.
                juce::MessageManager::callAsync([safeSelf]() {
                    if (safeSelf != nullptr)
                    {
                        safeSelf->timerCallback();
                        safeSelf->gfxCanvas_.repaint();
                    }
                });
            }
        });
    return 0;
}


namespace {
class RemoteJsfxLookAndFeel : public juce::LookAndFeel_V4
{
public:
    RemoteJsfxLookAndFeel()
    {
        setColour(juce::TextButton::buttonColourId, juce::Colour(0xff384558));
        setColour(juce::TextButton::buttonOnColourId, juce::Colour(0xff3e4e65));
        setColour(juce::TextButton::textColourOffId, juce::Colour(0xffe2e8f0));
        setColour(juce::TextButton::textColourOnId, juce::Colour(0xffffffff));
        setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff344153));
        setColour(juce::ComboBox::textColourId, juce::Colour(0xffe2e8f0));
        setColour(juce::ComboBox::outlineColourId, juce::Colour(0xff53657f));
        setColour(juce::ComboBox::arrowColourId, juce::Colour(0xffb4c2d1));
        setColour(juce::TextEditor::backgroundColourId, juce::Colour(0xff252e3c));
        setColour(juce::TextEditor::textColourId, juce::Colour(0xffe2e8f0));
        setColour(juce::TextEditor::outlineColourId, juce::Colour(0xff495970));
        setColour(juce::TextEditor::focusedOutlineColourId, juce::Colour(0xff38bdf8));
        setColour(juce::Label::textColourId, juce::Colour(0xffdce4ee));
    }

    void drawButtonBackground(juce::Graphics& g, juce::Button& button,
                              const juce::Colour& bgColour, bool isHighlighted, bool isDown) override
    {
        auto r = button.getLocalBounds().toFloat().reduced(0.5f);
        auto fill = bgColour;
        if (isDown) fill = fill.brighter(0.14f);
        else if (isHighlighted) fill = fill.brighter(0.08f);
        g.setColour(fill);
        g.fillRoundedRectangle(r, 6.0f);
        g.setColour(isHighlighted ? juce::Colour(0xff647791) : juce::Colour(0xff566882));
        g.drawRoundedRectangle(r, 6.0f, 1.0f);
    }

    void drawToggleButton(juce::Graphics& g, juce::ToggleButton& button,
                          bool isHighlighted, bool /*isDown*/) override
    {
        auto b = button.getLocalBounds().toFloat();
        const float boxSz = 14.0f;
        juce::Rectangle<float> box(2.0f, (b.getHeight() - boxSz) * 0.5f, boxSz, boxSz);
        const bool on = button.getToggleState();

        if (on)
        {
            g.setColour(juce::Colour(0xff38bdf8));
            g.fillRoundedRectangle(box, 3.5f);
            juce::Path tick;
            tick.startNewSubPath(box.getX() + 3.2f, box.getCentreY() + 0.3f);
            tick.lineTo(box.getX() + 5.8f, box.getBottom() - 3.6f);
            tick.lineTo(box.getRight() - 3.0f, box.getY() + 3.6f);
            g.setColour(juce::Colour(0xff1a222d));
            g.strokePath(tick, juce::PathStrokeType(1.8f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        else
        {
            g.setColour(juce::Colour(0xff313d4f));
            g.fillRoundedRectangle(box, 3.5f);
            g.setColour(isHighlighted ? juce::Colour(0xff788ba6) : juce::Colour(0xff60738e));
            g.drawRoundedRectangle(box, 3.5f, 1.1f);
        }

        g.setColour(on ? juce::Colour(0xfff1f5f9) : juce::Colour(0xffdce4ee));
        g.setFont(juce::Font(juce::FontOptions(12.5f)));
        g.drawText(button.getButtonText(),
                   static_cast<int>(box.getRight() + 5.0f), 0,
                   static_cast<int>(b.getWidth() - box.getRight() - 6.0f), static_cast<int>(b.getHeight()),
                   juce::Justification::centredLeft, true);
    }

    void drawComboBox(juce::Graphics& g, int width, int height, bool /*isButtonDown*/,
                      int /*buttonX*/, int /*buttonY*/, int /*buttonW*/, int /*buttonH*/, juce::ComboBox& box) override
    {
        auto r = juce::Rectangle<float>(0.5f, 0.5f, static_cast<float>(width) - 1.0f, static_cast<float>(height) - 1.0f);
        g.setColour(box.findColour(juce::ComboBox::backgroundColourId));
        g.fillRoundedRectangle(r, 6.0f);
        g.setColour(box.findColour(juce::ComboBox::outlineColourId));
        g.drawRoundedRectangle(r, 6.0f, 1.0f);

        juce::Path arrow;
        const float cx = static_cast<float>(width) - 11.0f;
        const float cy = static_cast<float>(height) * 0.5f;
        arrow.startNewSubPath(cx - 3.5f, cy - 1.5f);
        arrow.lineTo(cx, cy + 2.0f);
        arrow.lineTo(cx + 3.5f, cy - 1.5f);
        g.setColour(box.findColour(juce::ComboBox::arrowColourId));
        g.strokePath(arrow, juce::PathStrokeType(1.4f, juce::PathStrokeType::mitered, juce::PathStrokeType::rounded));
    }

    // v8.0 (#7): Clear start/end tick lines and bipolar zero mark for horizontal JSFX sliders
    void drawLinearSlider(juce::Graphics& g, int x, int y, int width, int height,
                          float sliderPos, float minSliderPos, float maxSliderPos,
                          const juce::Slider::SliderStyle style, juce::Slider& slider) override
    {
        if (style != juce::Slider::LinearHorizontal && style != juce::Slider::LinearBar)
        {
            juce::LookAndFeel_V4::drawLinearSlider(g, x, y, width, height, sliderPos, minSliderPos, maxSliderPos, style, slider);
            return;
        }
        const float fx = static_cast<float>(x);
        const float fw = static_cast<float>(width);
        const float cy = static_cast<float>(y) + static_cast<float>(height) * 0.5f;
        const float trackH = 4.0f;
        const float tickH = 10.0f;

        // Track background
        g.setColour(juce::Colour(0xff232c38));
        g.fillRoundedRectangle(fx, cy - trackH * 0.5f, fw, trackH, 2.0f);
        g.setColour(juce::Colour(0xff4c5d75));
        g.drawRoundedRectangle(fx, cy - trackH * 0.5f, fw, trackH, 2.0f, 1.0f);

        // Start & end boundary tick lines
        g.setColour(juce::Colour(0xff8fa3bf));
        g.drawLine(fx + 0.5f, cy - tickH * 0.5f, fx + 0.5f, cy + tickH * 0.5f, 1.5f);
        g.drawLine(fx + fw - 0.5f, cy - tickH * 0.5f, fx + fw - 0.5f, cy + tickH * 0.5f, 1.5f);

        // Optional center zero line for bipolar sliders
        const double mn = slider.getMinimum();
        const double mx = slider.getMaximum();
        float fillStart = fx;
        float fillEnd = sliderPos;
        if (mn < 0.0 && mx > 0.0 && (mx - mn) > 0.0)
        {
            const float zeroPos = fx + static_cast<float>((0.0 - mn) / (mx - mn)) * fw;
            g.setColour(juce::Colour(0xff6b809d));
            g.drawLine(zeroPos, cy - 6.0f, zeroPos, cy + 6.0f, 1.2f);
            fillStart = juce::jmin(zeroPos, sliderPos);
            fillEnd = juce::jmax(zeroPos, sliderPos);
        }

        // Active fill bar
        if (fillEnd > fillStart)
        {
            g.setColour(juce::Colour(0xff38bdf8).withAlpha(0.85f));
            g.fillRoundedRectangle(fillStart, cy - trackH * 0.5f, fillEnd - fillStart, trackH, 2.0f);
        }

        // Thumb
        const float r = 6.0f;
        g.setColour(juce::Colour(0xff38bdf8));
        g.fillEllipse(sliderPos - r, cy - r, r * 2.0f, r * 2.0f);
        g.setColour(juce::Colour(0xffe2e8f0));
        g.drawEllipse(sliderPos - r, cy - r, r * 2.0f, r * 2.0f, 1.0f);
    }

    void positionComboBoxText(juce::ComboBox& box, juce::Label& label) override
    {
        label.setBounds(8, 1, box.getWidth() - 24, box.getHeight() - 2);
        label.setFont(juce::Font(juce::FontOptions(12.0f)));
    }
};

static void drawLinkGlyph(juce::Graphics& g, juce::Rectangle<float> r, juce::Colour col)
{
    const float cx = r.getCentreX();
    const float cy = r.getCentreY();
    const float rad = juce::jmin(r.getWidth(), r.getHeight()) * 0.14f;
    g.setColour(col);
    g.drawLine(cx - rad * 2.1f, cy + rad * 2.1f, cx + rad * 2.1f, cy - rad * 2.1f, 1.6f);
    g.drawEllipse(cx - rad * 3.1f, cy + rad * 1.1f, rad * 2.0f, rad * 2.0f, 1.5f);
    g.drawEllipse(cx + rad * 1.1f, cy - rad * 3.1f, rad * 2.0f, rad * 2.0f, 1.5f);
}
} // namespace

RemoteJSFXEditor::RemoteJSFXEditor(RemoteJSFXProcessor& p)
    : AudioProcessorEditor(&p), processor_(p)
{
    customLaf_ = std::make_unique<RemoteJsfxLookAndFeel>();
    setLookAndFeel(customLaf_.get());
    statusLabel_.setFont(juce::Font(juce::FontOptions(10.5f)));
    statusLabel_.setColour(juce::Label::textColourId, juce::Colour(0xffdce4ee));
    statusLabel_.setJustificationType(juce::Justification::centredLeft);
    statusLabel_.setMinimumHorizontalScale(0.55f); // v8.1: prevent '[3/4 1...' truncation on narrow bars
    targetHostEditor_.setFont(juce::Font(juce::FontOptions(12.0f)));
    targetHostEditor_.setJustification(juce::Justification::centredLeft);
    addAndMakeVisible(loadButton_);
    // v8.33: Visual JSFX Browser overlay (single library folder + incremental scan + auto-cached @gfx thumbnails)
    addChildComponent(jsfxBrowser_);
    jsfxBrowser_.onClose = [this] { jsfxBrowser_.setVisible(false); };
    jsfxBrowser_.onSelectLoad = [this](const juce::File& file) {
        if (!file.existsAsFile()) return;
        jsfxBrowser_.setVisible(false);
        forceReverbView_ = false;
        reverbButton_.setToggleState(false, juce::dontSendNotification);
        processor_.setSandboxEnabled(false);
        processor_.loadJsfxFile(file);
        thumbCaptureTicks_ = 16; // ~480ms auto-snapshot once @gfx settles
        reloadGfxEffect();
        rebuildParamRows();
        updateEditorLayoutSize();
    };
    jsfxBrowser_.onSelectAddToRack = [this](const juce::File& file) {
        if (!file.existsAsFile()) return;
        jsfxBrowser_.setVisible(false);
        processor_.addRackSlotFromFile(file);
        thumbCaptureTicks_ = 16;
        resized();
        rackChainBar_.repaint();
    };
    jsfxBrowser_.onAddSandbox = [this] {
        jsfxBrowser_.setVisible(false);
        processor_.addRackSlotSandbox();
        resized();
        rackChainBar_.repaint();
    };
    loadButton_.setTooltip("Add or change JSFX library folder path");
    loadButton_.onClick = [this] {
        jsfxBrowser_.setBounds(contentRect_.isEmpty() ? getLocalBounds().reduced(8) : contentRect_);
        jsfxBrowser_.openFolderPicker();
    };

    // v8.33: Wi-Fi Listen-Only ("Away") toggle button
    addAndMakeVisible(awayButton_);
    awayButton_.setTooltip("Wi-Fi Listen-Only Mode: pause heavy DSP offloading while away from desk");
    awayButton_.setToggleState(processor_.isListenOnlyMode(), juce::dontSendNotification);
    awayButton_.onClick = [this] {
        processor_.setListenOnlyMode(awayButton_.getToggleState());
    };

    lockButton_.setToggleState(RemoteJSFXProcessor::isGlobalExportLocked(), juce::dontSendNotification);
    lockButton_.onClick = [this] {
        bool locked = lockButton_.getToggleState();
        RemoteJSFXProcessor::setGlobalExportLocked(locked);
        if (!locked)
            processor_.clearExportWarning();
    };
    lockButton_.setVisible(false);

    modeCombo_.addItem("AOA", 1);
    modeCombo_.addItem("WiFi", 2);
    {
        auto m = remotejsfx::MultiplexedTransport::instance().getTransportMode();
        modeCombo_.setSelectedId(m == "lan" ? 2 : 1, juce::dontSendNotification);
    }
    modeCombo_.onChange = [this] {
        int id = modeCombo_.getSelectedId();
        remotejsfx::MultiplexedTransport::instance().setTransportMode(id == 2 ? "lan" : "aoa");
    };
    addAndMakeVisible(modeCombo_);

    codecCombo_.addItem("WV", 1);   // WavPack pure lossless 32f (default)
    codecCombo_.addItem("Opus", 2); // Opus RESTRICTED_LOWDELAY
    codecCombo_.addItem("Raw", 3);  // Uncompressed 32f
    {
        auto cm = remotejsfx::MultiplexedTransport::instance().getAudioCodecMode();
        codecCombo_.setSelectedId(static_cast<int>(cm) + 1, juce::dontSendNotification);
    }
    codecCombo_.setTooltip("Online codec: Raw (uncompressed, default), WV (lossless 32f), Opus (ultra-low-delay). Offline export always forces 64-bit double.");
    codecCombo_.onChange = [this] {
        int id = codecCombo_.getSelectedId();
        remotejsfx::MultiplexedTransport::instance().setAudioCodecMode(
            id == 2 ? remotejsfx::AudioCodecMode::OpusLowDelay
                    : (id == 3 ? remotejsfx::AudioCodecMode::RawUncompressed
                               : remotejsfx::AudioCodecMode::LosslessWavPack));
    };
    addAndMakeVisible(codecCombo_);

    meterButton_.setToggleState(processor_.isMeterOnlyMode(), juce::dontSendNotification);
    meterButton_.setTooltip("Stream Master Loudness Radar & Spectrum to Android (~15 KB/s one-way)");
    meterButton_.onClick = [this] {
        processor_.setMeterOnlyMode(meterButton_.getToggleState());
    };
    reverbButton_.setToggleState(processor_.isSandboxEnabled(), juce::dontSendNotification);
    reverbButton_.setTooltip("Enable/disable 2.5D Indoor Sandbox Reverb DSP on phone (OFF = 0% phone CPU)");
    reverbButton_.onClick = [this] {
        forceReverbView_ = reverbButton_.getToggleState();
        processor_.setSandboxEnabled(forceReverbView_);
        updateEditorLayoutSize();
        resized();
    };
    addAndMakeVisible(reverbButton_);
    addAndMakeVisible(meterButton_);

    spkButton_.setToggleState(processor_.isPhoneMonitorEnabled(), juce::dontSendNotification);
    spkButton_.setTooltip("1-click real-time audio monitor through phone speaker");
    spkButton_.onClick = [this] {
        processor_.setPhoneMonitorEnabled(spkButton_.getToggleState());
    };
    addAndMakeVisible(spkButton_);

    reportButton_.setTooltip("Export objective Anomaly Digest to Desktop/RemoteJSFX_report.txt");
    reportButton_.onClick = [this] {
        auto f = remotejsfx::DiagnosticLog::instance().exportAnomalyReport();
        statusLabel_.setText("Exported: " + f.getFileName(), juce::dontSendNotification);
    };
    addAndMakeVisible(reportButton_);

    targetHostEditor_.setText(remotejsfx::MultiplexedTransport::instance().getTargetHost(), false);
    targetHostEditor_.setTextToShowWhenEmpty("Auto IP", juce::Colours::grey);
    targetHostEditor_.setTooltip("Optional manual IP override (leave blank for automatic UDP discovery)");
    targetHostEditor_.onReturnKey = [this] {
        remotejsfx::MultiplexedTransport::instance().setTargetHost(targetHostEditor_.getText());
        auto m = remotejsfx::MultiplexedTransport::instance().getTransportMode();
        modeCombo_.setSelectedId(m == "lan" ? 2 : 1, juce::dontSendNotification);
    };
    addAndMakeVisible(targetHostEditor_);

    applyHostButton_.onClick = [this] {
        remotejsfx::MultiplexedTransport::instance().setTargetHost(targetHostEditor_.getText());
        auto m = remotejsfx::MultiplexedTransport::instance().getTransportMode();
        modeCombo_.setSelectedId(m == "lan" ? 2 : 1, juce::dontSendNotification);
    };
    addAndMakeVisible(applyHostButton_);

    addSlotButton_.setTooltip("Open JSFX Browser to add or load a plugin");
    autoUpdater_.checkAsync("0.8.40");
    addSlotButton_.onClick = [this] {
        jsfxBrowser_.setBounds(contentRect_.isEmpty() ? getLocalBounds().reduced(8) : contentRect_);
        jsfxBrowser_.openAndRefresh(true);
    };
    addAndMakeVisible(addSlotButton_);
    addChildComponent(rackChainBar_);
    addAndMakeVisible(statusLabel_);
    warningLabel_.setColour(juce::Label::textColourId, juce::Colour(0xffff5252));
    warningLabel_.setFont(juce::Font(juce::FontOptions(12.0f)));
    addChildComponent(warningLabel_);

    paramViewport_.setViewedComponent(&paramContainer_, false);
    paramViewport_.setScrollBarsShown(true, false);
    addAndMakeVisible(paramViewport_);
    // Welcome card is vector-painted cleanly in paint() with cyan keyword highlights
    addChildComponent(gfxCanvas_);
    sandboxPanel_.onSendParams = [this](const SandboxUiParams& sp) {
        remotejsfx::SandboxParamsPayload p{};
        p.width = sp.width; p.depth = sp.depth; p.height = sp.height;
        p.src_x = sp.srcX; p.src_z = sp.srcZ; p.src_y = sp.srcY; p.src_width = sp.srcWidth;
        p.mic_x = sp.micX; p.mic_z = sp.micZ; p.mic_y = sp.micY; p.mic_yaw = sp.micYaw; p.src_yaw = sp.srcYaw;
        p.clutter = sp.clutter; p.wet = sp.wet; p.dry = sp.dry;
        p.source_mode = static_cast<uint8_t>(sp.sourceMode);
        p.mic_mode = static_cast<uint8_t>(sp.micMode);
        p.wall_mat = static_cast<uint8_t>(sp.wallMat);
        p.floor_mat = static_cast<uint8_t>(sp.floorMat);
        p.ceil_mat = static_cast<uint8_t>(sp.ceilMat);
        p.ceil_shape = static_cast<uint8_t>(sp.ceilShape);
        p.enabled = 1;
        p.quality_mode = 1;
        for (int i = 0; i < 16; ++i) p.wall_mats[i] = static_cast<uint8_t>(juce::jlimit(0, 6, static_cast<int>(sp.wallMats[i])));
        p.opening_count = static_cast<uint8_t>(juce::jlimit(0, 8, sp.openingCount));
        for (int i = 0; i < p.opening_count; ++i) {
            p.opening_wall[i] = static_cast<uint8_t>(juce::jlimit(0, 15, static_cast<int>(sp.openingWall[i])));
            p.opening_type[i] = static_cast<uint8_t>(juce::jlimit(0, 2, static_cast<int>(sp.openingType[i])));
            p.opening_curtain[i] = static_cast<uint8_t>(juce::jlimit(0, 2, static_cast<int>(sp.openingCurtain[i])));
            p.opening_t0[i] = juce::jlimit(0.0f, 0.95f, sp.openingT0[i]);
            p.opening_t1[i] = juce::jlimit(p.opening_t0[i] + 0.05f, 1.0f, sp.openingT1[i]);
            p.opening_open[i] = juce::jlimit(0.0f, 1.0f, sp.openingOpen[i]);
        }
        p.obs_count = static_cast<uint8_t>(juce::jlimit(0, 12, sp.obsCount));
        for (int i = 0; i < p.obs_count; ++i) {
            p.obs_shape[i] = static_cast<uint8_t>(juce::jlimit(0, 2, static_cast<int>(sp.obsShape[i])));
            p.obs_mat[i] = sp.obsMat[i];
            p.obs_x[i] = sp.obsX[i];
            p.obs_z[i] = sp.obsZ[i];
            p.obs_rx[i] = sp.obsRx[i];
            p.obs_rz[i] = sp.obsRz[i];
            p.obs_angle[i] = sp.obsAngle[i];
        }
        p.poly_count = static_cast<uint8_t>(juce::jlimit(3, 16, sp.polyCount));
        for (int i = 0; i < 16; ++i) {
            p.poly_x[i] = sp.polyX[i];
            p.poly_z[i] = sp.polyZ[i];
        }
        if (!std::isfinite(p.width) || !std::isfinite(p.depth) || !std::isfinite(p.height)
            || !std::isfinite(p.src_x) || !std::isfinite(p.src_z) || !std::isfinite(p.src_y)
            || !std::isfinite(p.mic_x) || !std::isfinite(p.mic_z) || !std::isfinite(p.mic_y))
        {
            RJ_LOG("SBX_NAN", "inst=" + juce::String(processor_.getInstanceId()) + " pc_outgoing_nan_or_inf");
        }
        else if (p.width < 1.9f || p.depth < 1.9f || p.height < 1.9f || p.width > 80.1f || p.depth > 80.1f || p.height > 18.1f)
        {
            RJ_LOG("SBX_ERR", "inst=" + juce::String(processor_.getInstanceId())
                + " out_of_range WxDxH=" + juce::String(p.width, 1) + "x" + juce::String(p.depth, 1) + "x" + juce::String(p.height, 1));
        }
        else
        {
            static int64_t lastSbxLogMs = 0;
            static int lastSig = -1;
            const int sig = (int)p.quality_mode | ((int)p.ceil_shape << 2) | ((int)p.wall_mat << 4)
                          | ((int)p.opening_count << 8) | ((int)p.obs_count << 12)
                          | ((int)p.source_mode << 16) | ((int)p.mic_mode << 18) | ((int)p.poly_count << 22);
            const int64_t nowMs = juce::Time::currentTimeMillis();
            if (sig != lastSig || nowMs - lastSbxLogMs >= 250)
            {
                lastSig = sig;
                lastSbxLogMs = nowMs;
                RJ_LOG("SBX_PARAM", "inst=" + juce::String(processor_.getInstanceId())
                    + " q=" + juce::String((int)p.quality_mode)
                    + " " + juce::String(p.width, 1) + "x" + juce::String(p.depth, 1) + "x" + juce::String(p.height, 1)
                    + " poly=" + juce::String((int)p.poly_count)
                    + " wall=" + juce::String((int)p.wall_mat)
                    + " ceil=" + juce::String((int)p.ceil_shape)
                    + " ops=" + juce::String((int)p.opening_count)
                    + " obs=" + juce::String((int)p.obs_count)
                    + " mic=" + juce::String((int)p.mic_mode)
                    + " srcY=" + juce::String(p.src_y, 1)
                    + " micY=" + juce::String(p.mic_y, 1)
                    + " wet=" + juce::String(p.wet, 2));
            }
        }
        auto& mux = remotejsfx::MultiplexedTransport::instance();
        processor_.setSavedSandboxParams(p, mux.isConnected());
        // v8.0 (#4): Throttle continuous room/position drags (~60ms) to avoid RTT spikes & collateral AI_SHED
        const int curSig = (int)p.quality_mode | ((int)p.ceil_shape << 2) | ((int)p.wall_mat << 4)
                         | ((int)p.opening_count << 8) | ((int)p.obs_count << 12)
                         | ((int)p.source_mode << 16) | ((int)p.mic_mode << 18) | ((int)p.poly_count << 22);
        const int64_t sendNowMs = juce::Time::currentTimeMillis();
        if (curSig != lastSandboxSig_ || (sendNowMs - lastSandboxSendMs_) >= 60)
        {
            lastSandboxSig_ = curSig;
            lastSandboxSendMs_ = sendNowMs;
            sandboxSendPending_ = false;
            mux.sendSandboxParams(processor_.getInstanceId(), p);
        }
        else
        {
            pendingSandboxParams_ = p;
            sandboxSendPending_ = true;
        }
    };
    sandboxPanel_.onPresetChanged = [this](int idx) {
        processor_.setSavedSandboxPreset(idx);
    };
    addChildComponent(sandboxPanel_);
    syncUiFromProcessorState();

    setResizable(true, false);
    reloadGfxEffect();
    lastRackVersion_ = processor_.getRackVersion();
    rebuildParamRows();
    updateEditorLayoutSize();
    resized();
    startTimerHz(30);
}

RemoteJSFXEditor::~RemoteJSFXEditor()
{
    setLookAndFeel(nullptr);
    processor_.setGfxCaptureEnabled(false);
}


void RemoteJSFXEditor::syncUiFromProcessorState()
{
    lastStateVersion_ = processor_.getStateVersion();
    const bool meterOn = processor_.isMeterOnlyMode();
    const bool spkOn = processor_.isPhoneMonitorEnabled();
    const bool revOn = processor_.isSandboxEnabled();
    meterButton_.setToggleState(meterOn, juce::dontSendNotification);
    spkButton_.setToggleState(spkOn, juce::dontSendNotification);
    reverbButton_.setToggleState(revOn, juce::dontSendNotification);
    // v8.27: Derive view mode from active Rack slot so reopening a JSFX plugin never gets stuck on Sandbox view
    forceReverbView_ = processor_.isActiveSlotSandbox();

    remotejsfx::SandboxParamsPayload cached{};
    if (processor_.getSavedSandboxParams(cached))
    {
        SandboxUiParams u{};
        u.width = cached.width; u.depth = cached.depth; u.height = cached.height;
        u.srcX = cached.src_x; u.srcZ = cached.src_z; u.srcY = cached.src_y; u.srcWidth = cached.src_width;
        u.micX = cached.mic_x; u.micZ = cached.mic_z; u.micY = cached.mic_y; u.micYaw = cached.mic_yaw; u.srcYaw = cached.src_yaw;
        u.clutter = cached.clutter; u.wet = cached.wet; u.dry = cached.dry;
        u.sourceMode = cached.source_mode; u.micMode = cached.mic_mode;
        u.wallMat = cached.wall_mat; u.floorMat = cached.floor_mat; u.ceilMat = cached.ceil_mat; u.ceilShape = cached.ceil_shape;
        u.qualityMode = 1;
        for (int i = 0; i < 16; ++i) u.wallMats[i] = cached.wall_mats[i];
        u.openingCount = juce::jlimit(0, 8, (int)cached.opening_count);
        for (int i = 0; i < u.openingCount; ++i) {
            u.openingWall[i] = cached.opening_wall[i]; u.openingType[i] = cached.opening_type[i];
            u.openingCurtain[i] = cached.opening_curtain[i];
            u.openingT0[i] = cached.opening_t0[i]; u.openingT1[i] = cached.opening_t1[i]; u.openingOpen[i] = cached.opening_open[i];
        }
        u.obsCount = juce::jlimit(0, 12, (int)cached.obs_count);
        for (int i = 0; i < u.obsCount; ++i) {
            u.obsShape[i] = cached.obs_shape[i]; u.obsMat[i] = cached.obs_mat[i];
            u.obsX[i] = cached.obs_x[i]; u.obsZ[i] = cached.obs_z[i];
            u.obsRx[i] = cached.obs_rx[i]; u.obsRz[i] = cached.obs_rz[i]; u.obsAngle[i] = cached.obs_angle[i];
        }
        u.polyCount = juce::jlimit(3, 16, (int)cached.poly_count);
        for (int i = 0; i < 16; ++i) { u.polyX[i] = cached.poly_x[i]; u.polyZ[i] = cached.poly_z[i]; }
        sandboxPanel_.applyRemoteParams(u, processor_.getSavedSandboxPreset());
    }
}

void RemoteJSFXEditor::reloadGfxEffect()
{
    lastScriptVersion_ = processor_.getScriptVersion();
    lastRenderedSubId_ = processor_.getActiveSlotSubId();
    auto scriptPath = processor_.getActiveSlotPath();
    auto scriptSource = processor_.getActiveSlotSource();

    gfxFx_.reset();
    gfxConfig_.reset();
    hasGfx_ = false;
    processor_.setGfxCaptureEnabled(false);

    if (scriptSource.isEmpty())
    {
        gfxCanvas_.setVisible(false);
        return;
    }

    gfxConfig_.reset(ysfx_config_new());
    ysfx_register_builtin_audio_formats(gfxConfig_.get());

    juce::File targetFile(scriptPath);
    const juce::String tempSuffix = "_" + juce::String(processor_.getInstanceId())
                                  + "_" + juce::String(lastRenderedSubId_);
    if (!targetFile.existsAsFile())
    {
        targetFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                         .getChildFile("remotejsfx_ui_tmp" + tempSuffix + ".jsfx");
        targetFile.replaceWithText(scriptSource);
    }
    else
    {
        ysfx_guess_file_roots(gfxConfig_.get(), scriptPath.toRawUTF8());
    }

    gfxFx_.reset(ysfx_new(gfxConfig_.get()));
    double sr = processor_.getCurrentSampleRate();
    int bs = processor_.getCurrentBlockSize();
    ysfx_set_sample_rate(gfxFx_.get(), sr > 0.0 ? sr : 48000.0);
    ysfx_set_block_size(gfxFx_.get(), bs > 0 ? static_cast<uint32_t>(bs) : 2048);

    bool usedSanitizer = false;
    bool loadedOk = false;
    bool gfxOk = false;
    const bool needsProactiveSanitize = scriptSource.contains("comp_selection_old = selection_type");
    if (!needsProactiveSanitize)
    {
        loadedOk = ysfx_load_file(gfxFx_.get(), targetFile.getFullPathName().toRawUTF8(), 0);
        gfxOk = loadedOk && ysfx_compile(gfxFx_.get(), ysfx_compile_no_serialize);
    }
    if (!gfxOk)
    {
        // Fallback for REAPER 6/7-only APIs rejected by jpcima/ysfx (e.g. 2-arg slider_automate,
        // get_host_placement, get_host_numchan, set_host_numchan) without touching disk source.
        const juce::String sanitized = RemoteJSFXProcessor::sanitizeJsfxForYsfx(scriptSource);
        if (sanitized != scriptSource)
        {
            usedSanitizer = true;
            // Write compat file directly inside origDir so jpcima/ysfx resolves relative import and
            // filename:N,*.png sprites natively against the original script directory, then delete.
            const juce::File origDir = juce::File(scriptPath).getParentDirectory();
            const juce::String compatName = ".remotejsfx_ui_compat" + tempSuffix + ".jsfx";
            juce::File compatFile = origDir.isDirectory()
                ? origDir.getChildFile(compatName)
                : juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile(compatName);
            bool wroteCompat = compatFile.replaceWithText(sanitized);
            if (!wroteCompat && origDir.isDirectory())
            {
                compatFile = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile(compatName);
                wroteCompat = compatFile.replaceWithText(sanitized);
            }
            if (wroteCompat)
            {
                gfxFx_.reset(ysfx_new(gfxConfig_.get()));
                ysfx_set_sample_rate(gfxFx_.get(), sr > 0.0 ? sr : 48000.0);
                ysfx_set_block_size(gfxFx_.get(), bs > 0 ? static_cast<uint32_t>(bs) : 2048);
                loadedOk = ysfx_load_file(gfxFx_.get(), compatFile.getFullPathName().toRawUTF8(), 0);
                gfxOk = loadedOk && ysfx_compile(gfxFx_.get(), ysfx_compile_no_serialize);
                compatFile.deleteFile();
            }
        }
    }

    if (gfxOk)
    {
        // v8.14: Initialize @init with the ACTIVE Rack slot's own sliders, never the primary slot's!
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
            ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(i),
                                  static_cast<ysfx_real>(processor_.getActiveSlotSliderRawValue(i)), false);
        ysfx_init(gfxFx_.get());
        hasGfx_ = ysfx_has_section(gfxFx_.get(), ysfx_section_gfx);
    }

    if (hasGfx_)
    {
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
            ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(i),
                                  static_cast<ysfx_real>(processor_.getActiveSlotSliderRawValue(i)), true);

        uint32_t dim[2] = { 0, 0 };
        ysfx_get_gfx_dim(gfxFx_.get(), dim);
        targetGfxW_ = (dim[0] > 0) ? juce::jlimit(560, 1100, static_cast<int>(dim[0])) : 640;
        targetGfxH_ = (dim[1] > 0) ? juce::jlimit(120, 920, static_cast<int>(dim[1])) : 260;

        gfxCanvas_.setVisible(true);
        processor_.setGfxCaptureEnabled(true);
        remotejsfx::DiagnosticLog::instance().log("GFX_LOAD",
            "name=" + processor_.getActiveSlotName()
            + " subId=" + juce::String(lastRenderedSubId_)
            + " compat=" + juce::String(usedSanitizer ? 1 : 0)
            + " dim=" + juce::String(dim[0]) + "x" + juce::String(dim[1]));
    }
    else
    {
        gfxCanvas_.setVisible(false);
        remotejsfx::DiagnosticLog::instance().log("GFX_ERR",
            "name=" + processor_.getActiveSlotName()
            + " subId=" + juce::String(lastRenderedSubId_)
            + " loaded=" + juce::String(loadedOk ? 1 : 0)
            + " compiled=" + juce::String(gfxOk ? 1 : 0)
            + " compat=" + juce::String(usedSanitizer ? 1 : 0)
            + " fileExists=" + juce::String(juce::File(scriptPath).existsAsFile() ? 1 : 0));
    }
}

void RemoteJSFXEditor::rebuildParamRows()
{
    paramRows_.clear();
    paramContainer_.removeAllChildren();

    const bool isPrimarySlot = (processor_.getActiveSlotSubId() == processor_.getInstanceId());
    auto metas = processor_.getActiveSlotSliderMetas();
    bool anyActive = false;
    for (const auto& m : metas)
    {
        if (m.active)
        {
            anyActive = true;
            break;
        }
    }

    if (!anyActive)
        return; // Show clean welcome guide instead of fake Slider 1..8 rows

    for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
    {
        const auto& m = metas[static_cast<size_t>(i)];
        if (!m.active || m.hidden)
            continue;

        auto row = std::make_unique<ParamRow>();
        row->sliderIndex = i;
        row->meta = m;

        row->label = std::make_unique<juce::Label>();
        row->label->setJustificationType(juce::Justification::centredRight);
        row->label->setFont(juce::Font(juce::FontOptions(13.0f)));
        row->label->setText(row->meta.name, juce::dontSendNotification);
        paramContainer_.addAndMakeVisible(row->label.get());

        if (row->meta.enumLabels.size() > 0)
        {
            row->combo = std::make_unique<juce::ComboBox>();
            for (int k = 0; k < row->meta.enumLabels.size(); ++k)
                row->combo->addItem(row->meta.enumLabels[k], k + 1);

            float raw = processor_.getActiveSlotSliderRawValue(i);
            int sel = juce::jlimit(0, row->meta.enumLabels.size() - 1, juce::roundToInt(raw - row->meta.minVal));
            row->combo->setSelectedId(sel + 1, juce::dontSendNotification);

            int idx = i;
            SliderMeta metaCopy = row->meta;
            juce::ComboBox* cbPtr = row->combo.get();
            row->combo->onChange = [this, idx, metaCopy, cbPtr, isPrimarySlot] {
                int sIdx = cbPtr->getSelectedId() - 1;
                if (sIdx < 0)
                    return;
                if (isPrimarySlot)
                {
                    float denom = juce::jmax(1.0f, metaCopy.maxVal - metaCopy.minVal);
                    float norm = juce::jlimit(0.0f, 1.0f, static_cast<float>(sIdx) / denom);
                    if (auto* p = processor_.apvts.getParameter("slider_" + juce::String(idx)))
                        p->setValueNotifyingHost(norm);
                }
                else
                {
                    float rawVal = metaCopy.minVal + static_cast<float>(sIdx);
                    processor_.setActiveSlotSliderFromUi(idx, rawVal);
                    if (gfxFx_)
                        ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(idx), static_cast<ysfx_real>(rawVal), false);
                }
            };
            paramContainer_.addAndMakeVisible(row->combo.get());
        }
        else
        {
            row->slider = std::make_unique<juce::Slider>(juce::Slider::LinearHorizontal,
                                                         juce::Slider::TextBoxRight);
            row->slider->setTextBoxStyle(juce::Slider::TextBoxRight, false, 82, 22);
            paramContainer_.addAndMakeVisible(row->slider.get());

            if (isPrimarySlot)
            {
                row->attachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(
                    processor_.apvts, "slider_" + juce::String(i), *row->slider);

                // Must be assigned AFTER SliderAttachment because JUCE overwrites these callbacks
                SliderMeta metaCopy = row->meta;
                row->slider->textFromValueFunction = [metaCopy](double norm) {
                    double raw = metaCopy.minVal + norm * (metaCopy.maxVal - metaCopy.minVal);
                    int dec = 2;
                    if (metaCopy.step >= 1.0f)
                        dec = 0;
                    else if (metaCopy.step >= 0.1f)
                        dec = 1;
                    return juce::String(raw, dec);
                };
                row->slider->valueFromTextFunction = [metaCopy](const juce::String& txt) {
                    double raw = txt.getDoubleValue();
                    if (metaCopy.maxVal > metaCopy.minVal)
                        return juce::jlimit(0.0, 1.0, (raw - metaCopy.minVal) / (metaCopy.maxVal - metaCopy.minVal));
                    return 0.0;
                };
                row->slider->updateText();
            }
            else
            {
                // v8.13: Non-primary Rack slots use their own raw slider range and send directly to subInstanceId
                const double mn = static_cast<double>(row->meta.minVal);
                const double mx = (row->meta.maxVal > row->meta.minVal)
                    ? static_cast<double>(row->meta.maxVal) : (mn + 1.0);
                const double st = (row->meta.step > 0.0f) ? static_cast<double>(row->meta.step) : 0.0;
                row->slider->setRange(mn, mx, st);
                const double initVal = juce::jlimit(mn, mx, static_cast<double>(processor_.getActiveSlotSliderRawValue(i)));
                row->slider->setValue(initVal, juce::dontSendNotification);
                int idx = i;
                SliderMeta metaCopy = row->meta;
                juce::Slider* slPtr = row->slider.get();
                row->slider->textFromValueFunction = [metaCopy](double raw) {
                    int dec = 2;
                    if (metaCopy.step >= 1.0f)
                        dec = 0;
                    else if (metaCopy.step >= 0.1f)
                        dec = 1;
                    return juce::String(raw, dec);
                };
                row->slider->onValueChange = [this, idx, slPtr] {
                    const float rawVal = static_cast<float>(slPtr->getValue());
                    processor_.setActiveSlotSliderFromUi(idx, rawVal);
                    if (gfxFx_)
                        ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(idx), static_cast<ysfx_real>(rawVal), true);
                };
                row->slider->updateText();
            }
        }

        paramRows_.push_back(std::move(row));
    }

    resized();
}

void RemoteJSFXEditor::updateEditorLayoutSize()
{
    int rowCount = static_cast<int>(paramRows_.size());
    if (forceReverbView_)
    {
        setSize(880, 540);
        return;
    }
    if (rowCount == 0 && !hasGfx_)
    {
        setSize(880, 440);
        return;
    }
    int paramHeight = (rowCount > 0) ? juce::jmin(450, rowCount * 30 + 16) : 0;
    int w = hasGfx_ ? juce::jmax(860, targetGfxW_ + 28) : 860;
    int h = 104 + paramHeight + (hasGfx_ ? (targetGfxH_ + 12) : 0);
    setSize(w, juce::jmax(240, h));
}

void RemoteJSFXEditor::timerCallback()
{
    if (thumbCaptureTicks_ > 0)
    {
        if (--thumbCaptureTicks_ == 0 && hasGfx_ && gfxCanvas_.isVisible()
            && gfxCanvas_.getWidth() > 40 && gfxCanvas_.getHeight() > 30)
        {
            auto sp = processor_.getLoadedScriptPath();
            if (sp.isNotEmpty())
            {
                // v8.39: Capture from the rendered @gfx framebuffer to preserve exact native aspect ratio
                if (gfxImage_.isValid() && gfxImage_.getWidth() >= 32 && gfxImage_.getHeight() >= 24)
                    remotejsfx::JsfxLibraryIndex::instance().saveSnapshotIfMissing(sp, gfxImage_);
                else
                {
                    auto snap = gfxCanvas_.createComponentSnapshot(gfxCanvas_.getLocalBounds());
                    remotejsfx::JsfxLibraryIndex::instance().saveSnapshotIfMissing(sp, snap);
                }
            }
        }
    }
    awayButton_.setToggleState(processor_.isListenOnlyMode(), juce::dontSendNotification);
    sandboxPanel_.pushAudioEnergy(processor_.takeInputEnvL(), processor_.takeInputEnvR());
    remotejsfx::SandboxParamsPayload rSp{};
    if (remotejsfx::MultiplexedTransport::instance().pollRemoteSandboxParams(lastRemoteSandboxSeq_, rSp))
    {
        RJ_LOG("SBX_REMOTE", "inst=" + juce::String(processor_.getInstanceId())
            + " q=" + juce::String((int)rSp.quality_mode)
            + " " + juce::String(rSp.width, 1) + "x" + juce::String(rSp.depth, 1) + "x" + juce::String(rSp.height, 1)
            + " ops=" + juce::String((int)rSp.opening_count)
            + " obs=" + juce::String((int)rSp.obs_count)
            + " srcY=" + juce::String(rSp.src_y, 1)
            + " micY=" + juce::String(rSp.mic_y, 1));
        SandboxUiParams u;
        u.width = rSp.width; u.depth = rSp.depth; u.height = rSp.height;
        u.srcX = rSp.src_x; u.srcZ = rSp.src_z; u.srcY = rSp.src_y; u.srcWidth = rSp.src_width;
        u.micX = rSp.mic_x; u.micZ = rSp.mic_z; u.micY = rSp.mic_y; u.micYaw = rSp.mic_yaw; u.srcYaw = rSp.src_yaw;
        u.clutter = rSp.clutter; u.wet = rSp.wet; u.dry = rSp.dry;
        u.sourceMode = rSp.source_mode; u.micMode = rSp.mic_mode;
        u.qualityMode = 1;
        for (int i = 0; i < 16; ++i) u.wallMats[i] = static_cast<uint8_t>(juce::jlimit(0, 6, static_cast<int>(rSp.wall_mats[i])));
        u.openingCount = juce::jlimit(0, 8, static_cast<int>(rSp.opening_count));
        for (int i = 0; i < u.openingCount; ++i) {
            u.openingWall[i] = rSp.opening_wall[i];
            u.openingType[i] = rSp.opening_type[i];
            u.openingCurtain[i] = rSp.opening_curtain[i];
            u.openingT0[i] = rSp.opening_t0[i];
            u.openingT1[i] = rSp.opening_t1[i];
            u.openingOpen[i] = rSp.opening_open[i];
        }
        u.obsCount = juce::jlimit(0, 12, static_cast<int>(rSp.obs_count));
        for (int i = 0; i < u.obsCount; ++i) {
            u.obsShape[i] = rSp.obs_shape[i];
            u.obsMat[i] = rSp.obs_mat[i];
            u.obsX[i] = rSp.obs_x[i];
            u.obsZ[i] = rSp.obs_z[i];
            u.obsRx[i] = rSp.obs_rx[i];
            u.obsRz[i] = rSp.obs_rz[i];
            u.obsAngle[i] = rSp.obs_angle[i];
        }
        u.wallMat = rSp.wall_mat; u.floorMat = rSp.floor_mat; u.ceilMat = rSp.ceil_mat; u.ceilShape = rSp.ceil_shape;
        u.polyCount = rSp.poly_count;
        for (int i = 0; i < 16; ++i) { u.polyX[i] = rSp.poly_x[i]; u.polyZ[i] = rSp.poly_z[i]; }
        sandboxPanel_.applyRemoteParams(u);
    }
    const bool stateChanged = (processor_.getStateVersion() != lastStateVersion_);
    const bool meterNow = processor_.isMeterOnlyMode();
    if (meterButton_.getToggleState() != meterNow)
        meterButton_.setToggleState(meterNow, juce::dontSendNotification);
    const bool spkNow = processor_.isPhoneMonitorEnabled();
    if (spkButton_.getToggleState() != spkNow)
        spkButton_.setToggleState(spkNow, juce::dontSendNotification);
    const bool revNow = processor_.isSandboxEnabled();
    if (reverbButton_.getToggleState() != revNow)
        reverbButton_.setToggleState(revNow, juce::dontSendNotification);

    if (stateChanged)
    {
        syncUiFromProcessorState();
        updateEditorLayoutSize();
        resized();
    }
    const uint32_t rv = processor_.getRackVersion();
    if (rv != lastRackVersion_)
    {
        lastRackVersion_ = rv;
        const uint32_t curSubId = processor_.getActiveSlotSubId();
        if (curSubId != lastRenderedSubId_)
        {
            lastRenderedSubId_ = curSubId;
            if (processor_.isActiveSlotSandbox())
            {
                forceReverbView_ = true;
                gfxFx_.reset();
                hasGfx_ = false;
            }
            else
            {
                forceReverbView_ = false;
                reloadGfxEffect();
                rebuildParamRows();
            }
            updateEditorLayoutSize();
        }
        resized();
        rackChainBar_.repaint();
    }
    if (processor_.getScriptVersion() != lastScriptVersion_)
    {
        // v8.27: Reconcile view mode and force resized()/repaint() even when window dimensions are unchanged
        forceReverbView_ = processor_.isActiveSlotSandbox();
        if (!forceReverbView_)
            reloadGfxEffect();
        else
        {
            gfxFx_.reset();
            hasGfx_ = false;
        }
        lastRackVersion_ = processor_.getRackVersion();
        lastRenderedSubId_ = processor_.getActiveSlotSubId();
        rebuildParamRows();
        updateEditorLayoutSize();
        resized();
        repaint();
    }

    const bool locked = RemoteJSFXProcessor::isGlobalExportLocked();
    if (lockButton_.getToggleState() != locked)
        lockButton_.setToggleState(locked, juce::dontSendNotification);

    const int onP = processor_.getTracksOnPhone();
    const int totT = processor_.getTotalTracks();
    const int loadInt = juce::roundToInt(processor_.getPhoneLoadPct());
    const float bwMBs = processor_.getBandwidthMBs();
    const int compPct = processor_.getCompRatioPct();
    const int drops = remotejsfx::MultiplexedTransport::instance().getDropCount();
    juce::String fleetInfo = (totT > 0)
        ? (" [" + juce::String(onP) + "/" + juce::String(totT)
           + " " + juce::String(loadInt) + "% "
           + juce::String(bwMBs, 1) + "MB/s c" + juce::String(compPct) + "% d" + juce::String(drops) + "]")
        : juce::String();

    const bool isLan = remotejsfx::MultiplexedTransport::instance().isActiveLan();
    const bool isAoa = remotejsfx::MultiplexedTransport::instance().isActiveAoa();
    const juce::String selMode = remotejsfx::MultiplexedTransport::instance().getTransportMode();
    const int wantId = (selMode == "lan") ? 2 : 1;
    if (modeCombo_.getSelectedId() != wantId)
        modeCombo_.setSelectedId(wantId, juce::dontSendNotification);
    const juce::String linkTag = processor_.isConnected() ? (isAoa ? " AOA" : " WiFi")
                                                        : (selMode == "lan" ? " WiFi" : " AOA");
    juce::String mode;
    if (processor_.isUsingAndroid())
        mode = (processor_.isUsingDoubleTransport() ? "Android 64b [OFFLINE]" : ("Android 32b" + linkTag)) + fleetInfo;
    else if (processor_.isConnected())
        mode = "PC Local" + linkTag + fleetInfo;
    else
    {
        auto errTag = remotejsfx::MultiplexedTransport::instance().getLastErrorTag();
        mode = errTag.isNotEmpty() ? ("PC Local" + linkTag + " [" + errTag + "]") : ("PC Local" + linkTag);
    }

    if (locked)
        mode << " [LOCKED]";

    auto scriptName = processor_.getLoadedScriptName();
    statusLabel_.setText(mode + juce::String(" | ") + scriptName, juce::dontSendNotification);

    auto warn = processor_.getExportWarning();
    warningLabel_.setVisible(warn.isNotEmpty());
    if (warn.isNotEmpty())
        warningLabel_.setText(warn, juce::dontSendNotification);

    for (auto& row : paramRows_)
    {
        if (row->combo)
        {
            float raw = processor_.getSliderRawValue(row->sliderIndex);
            int sel = juce::jlimit(0, row->meta.enumLabels.size() - 1, juce::roundToInt(raw - row->meta.minVal));
            if (row->combo->getSelectedId() != sel + 1)
                row->combo->setSelectedId(sel + 1, juce::dontSendNotification);
        }
    }

    if (sandboxSendPending_ && (juce::Time::currentTimeMillis() - lastSandboxSendMs_) >= 60)
    {
        lastSandboxSendMs_ = juce::Time::currentTimeMillis();
        sandboxSendPending_ = false;
        remotejsfx::MultiplexedTransport::instance().sendSandboxParams(processor_.getInstanceId(), pendingSandboxParams_);
    }
    // v8.1: Allow @gfx canvas to keep animating while async PopupMenu is open (re-entry guarded inside gfx_showmenu)
    if (inGfxRun_)
        return;

    // Focus-aware @gfx FPS throttling (30fps when focused/visible, ~10fps when unfocused)
    ++gfxTickCounter_;
    if (!isShowing())
    {
        processor_.setGfxCaptureEnabled(false);
        return;
    }
    if (hasGfx_)
        processor_.setGfxCaptureEnabled(true);
    const bool isActiveWin = (juce::Process::isForegroundProcess());
    if (!isActiveWin && (gfxTickCounter_ % 3 != 0))
        return;

    if (hasGfx_ && gfxFx_ && gfxCanvas_.getWidth() > 0 && gfxCanvas_.getHeight() > 0)
    {
        const bool uiActive = gfxMouseDragging_ || (gfxMouseGraceTicks_ > 0);
        const uint32_t activeSubId = processor_.getActiveSlotSubId();
        const bool isPrimarySlot = (activeSubId == processor_.getInstanceId());
        bool activeSlotBypassed = false;
        for (const auto& sl : processor_.getRackSlotSummaries())
            if (sl.subInstanceId == activeSubId) { activeSlotBypassed = sl.bypassed; break; }
        if (gfxMouseGraceTicks_ > 0) --gfxMouseGraceTicks_;
        const auto sliderMetas = isPrimarySlot ? processor_.getSliderMetas() : processor_.getActiveSlotSliderMetas();
        std::array<ysfx_real, RemoteJSFXProcessor::kMaxSliders> preRunSliders{};
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
        {
            const ysfx_real curVal = ysfx_slider_get_value(gfxFx_.get(), static_cast<uint32_t>(i));
            preRunSliders[static_cast<size_t>(i)] = curVal;
            if (!uiActive)
            {
                const ysfx_real procVal = static_cast<ysfx_real>(
                    isPrimarySlot ? processor_.getSliderRawValue(i) : processor_.getActiveSlotSliderRawValue(i));
                const auto& sm = sliderMetas[static_cast<size_t>(i)];
                const double range = std::max(0.0, static_cast<double>(sm.maxVal - sm.minVal));
                const double tol = std::max(1e-4, range * 2e-4);
                if (std::abs(curVal - procVal) > tol)
                {
                    ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(i), procVal, true);
                    preRunSliders[static_cast<size_t>(i)] = procVal;
                }
            }
        }

        int nSamples = 0;
        int nCh = 0;
        // Never permanently stop the meter while open; only cap time spent per UI tick
        const double tickStartMs = juce::Time::getMillisecondCounterHiRes();
        int blocksFed = 0;
        while (blocksFed < 4 && processor_.popGfxAudioBlock(gfxInterleaved_, nSamples, nCh))
        {
            if (nSamples > 0 && nCh > 0)
            {
                gfxInL_.resize(static_cast<size_t>(nSamples));
                gfxInR_.resize(static_cast<size_t>(nSamples));
                gfxOutL_.resize(static_cast<size_t>(nSamples));
                gfxOutR_.resize(static_cast<size_t>(nSamples));
                const int procCh = (nCh > 2) ? 4 : 2;
                std::vector<float> gfxScL, gfxScR;
                if (procCh == 4)
                {
                    gfxScL.resize(static_cast<size_t>(nSamples), 0.0f);
                    gfxScR.resize(static_cast<size_t>(nSamples), 0.0f);
                }
                for (int i = 0; i < nSamples; ++i)
                {
                    gfxInL_[static_cast<size_t>(i)] = gfxInterleaved_[static_cast<size_t>(i * nCh)];
                    gfxInR_[static_cast<size_t>(i)] = (nCh > 1) ? gfxInterleaved_[static_cast<size_t>(i * nCh + 1)]
                                                                 : gfxInL_[static_cast<size_t>(i)];
                    if (procCh == 4)
                    {
                        gfxScL[static_cast<size_t>(i)] = (nCh > 2) ? gfxInterleaved_[static_cast<size_t>(i * nCh + 2)] : 0.0f;
                        gfxScR[static_cast<size_t>(i)] = (nCh > 3) ? gfxInterleaved_[static_cast<size_t>(i * nCh + 3)] : 0.0f;
                    }
                }
                const float* ins[4] = {
                    gfxInL_.data(),
                    gfxInR_.data(),
                    procCh == 4 ? gfxScL.data() : gfxInL_.data(),
                    procCh == 4 ? gfxScR.data() : gfxInR_.data()
                };
                float* outs[2] = { gfxOutL_.data(), gfxOutR_.data() };
                if (!activeSlotBypassed)
                    ysfx_process_float(gfxFx_.get(), ins, outs, static_cast<uint32_t>(procCh), 2, static_cast<uint32_t>(nSamples));
            }
            ++blocksFed;
            if (juce::Time::getMillisecondCounterHiRes() - tickStartMs > 12.0)
                break;
        }

        // Render @gfx at 1:1 logical size so plugins that manage their own Retina/HiDPI layout (e.g. ReEQ)
        // never overflow to a single corner on macOS Retina displays (also 4x lighter CPU rasterization).
        const double scale = 1.0;

        int pw = juce::jmax(1, static_cast<int>(gfxCanvas_.getWidth() * scale));
        int ph = juce::jmax(1, static_cast<int>(gfxCanvas_.getHeight() * scale));
        if (!gfxImage_.isValid() || gfxImage_.getWidth() != pw || gfxImage_.getHeight() != ph)
            gfxImage_ = juce::Image(juce::Image::ARGB, pw, ph, true);

        bool dirty = false;
        {
            juce::Image::BitmapData bd(gfxImage_, juce::Image::BitmapData::readWrite);
            ysfx_gfx_config_t gc{};
            gc.user_data = this;
            gc.pixel_width = static_cast<uint32_t>(pw);
            gc.pixel_height = static_cast<uint32_t>(ph);
            gc.pixel_stride = static_cast<uint32_t>(bd.lineStride);
            gc.pixels = bd.data;
            gc.scale_factor = scale;
            gc.show_menu = &RemoteJSFXEditor::onShowMenu;

            ysfx_gfx_setup(gfxFx_.get(), &gc);
            const bool doMenuReplay = replayMenuClick_ && (pendingMenuResult_ != 0);
            inGfxRun_ = true;
            if (doMenuReplay)
            {
                replayMenuClick_ = false;
                // v8.9: Emit a clean 0 -> 1 -> 0 click edge so scripts using edge-detection
                // (e.g. SumChannel S2: mouseClick = mouseHold - lastCap) always re-enter gfx_showmenu()
                // and consume pendingMenuResult_ immediately.
                ysfx_gfx_update_mouse(gfxFx_.get(), 0, menuClickX_, menuClickY_, 0, 0, 0);
                dirty = ysfx_gfx_run(gfxFx_.get()) || dirty;
                ysfx_gfx_update_mouse(gfxFx_.get(), menuClickMods_, menuClickX_, menuClickY_, menuClickButtons_, 0, 0);
            }
            dirty = ysfx_gfx_run(gfxFx_.get()) || dirty;
            if (doMenuReplay)
            {
                // Release simulated click immediately and redraw so switched module panel appears instantaneously
                ysfx_gfx_update_mouse(gfxFx_.get(), 0, menuClickX_, menuClickY_, 0, 0, 0);
                dirty = ysfx_gfx_run(gfxFx_.get()) || dirty;
                pendingMenuResult_ = 0;
            }
            inGfxRun_ = false;
        }

        const uint64_t changed0 = ysfx_fetch_slider_changes(gfxFx_.get(), 0) | ysfx_fetch_slider_automations(gfxFx_.get(), 0);
        const uint64_t changed1 = ysfx_fetch_slider_changes(gfxFx_.get(), 1) | ysfx_fetch_slider_automations(gfxFx_.get(), 1);
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
        {
            const ysfx_real val = ysfx_slider_get_value(gfxFx_.get(), static_cast<uint32_t>(i));
            const auto& sm = sliderMetas[static_cast<size_t>(i)];
            const double range = std::max(0.0, static_cast<double>(sm.maxVal - sm.minVal));
            const double tol = std::max(1e-4, range * 2e-4);
            const bool directMoved = uiActive && (std::abs(val - preRunSliders[static_cast<size_t>(i)]) > tol);
            const uint64_t groupMask = (i < 64) ? changed0 : changed1;
            const bool bitChanged = (i < 128) && ((groupMask & (uint64_t(1) << (i & 63))) != 0);
            if (bitChanged || directMoved)
            {
                processor_.setActiveSlotSliderFromUi(i, static_cast<float>(val));
            }
        }

        if (dirty)
            gfxCanvas_.repaint();
    }
}

void RemoteJSFXEditor::paint(juce::Graphics& g)
{
    // Deep studio slate background
    g.fillAll(juce::Colour(0xff27313f));

    // Rounded top toolbar container card
    if (!toolbarRect_.isEmpty())
    {
        auto tb = toolbarRect_.toFloat();
        g.setColour(juce::Colour(0xff313d4f));
        g.fillRoundedRectangle(tb, 8.0f);
        g.setColour(juce::Colour(0xff4b5b73));
        g.drawRoundedRectangle(tb, 8.0f, 1.0f);

        // Inset status pill backing behind statusLabel_
        auto sb = statusLabel_.getBounds().toFloat().expanded(3.0f, 0.0f);
        if (sb.getWidth() > 24.0f)
        {
            g.setColour(juce::Colour(0xff242d3b));
            g.fillRoundedRectangle(sb, 6.0f);
            g.setColour(juce::Colour(0xff445369));
            g.drawRoundedRectangle(sb, 6.0f, 1.0f);
        }
    }

    // Bottom status bar matching preview aesthetic
    if (!footerRect_.isEmpty())
    {
        auto fb = footerRect_.toFloat();
        g.setColour(juce::Colour(0xff202834));
        g.fillRect(fb);
        g.setColour(juce::Colour(0xff3d4b60));
        g.drawHorizontalLine(footerRect_.getY(), fb.getX(), fb.getRight());

        const double sr = processor_.getSampleRate();
        const int latSamples = processor_.getLatencySamples();
        const double latMs = (sr > 0.0) ? (static_cast<double>(latSamples) * 1000.0 / sr) : 0.0;
        const juce::String leftTxt = "Latency: " + juce::String(latMs, 1) + " ms    "
                                   + "32-bit float / " + juce::String(sr > 0.0 ? static_cast<int>(sr / 1000.0) : 48) + " kHz";
        g.setColour(juce::Colour(0xff94a3b8));
        g.setFont(juce::Font(juce::FontOptions(11.5f)));
        g.drawText(leftTxt, footerRect_.reduced(16, 0), juce::Justification::centredLeft, true);
        const auto uState = autoUpdater_.getState();
        juce::String verTxt = "v8.40";
        if (uState == remotejsfx::AutoUpdater::State::Checking)
        {
            g.setColour(juce::Colour(0xff94a3b8));
            verTxt = "Checking update... | v8.40";
        }
        else if (uState == remotejsfx::AutoUpdater::State::UpdateAvailable)
        {
            g.setColour(juce::Colour(0xff3fb950));
            verTxt = "Update to v" + autoUpdater_.getLatestVersion() + " | v8.40";
        }
        else if (uState == remotejsfx::AutoUpdater::State::Downloading)
        {
            g.setColour(juce::Colour(0xff58a6ff));
            verTxt = "Downloading update... | v8.40";
        }
        else if (uState == remotejsfx::AutoUpdater::State::ReadyRestart)
        {
            g.setColour(juce::Colour(0xffd29922));
            verTxt = "Ready (restart REAPER) | v8.40";
        }
        g.drawText(verTxt, footerRect_.reduced(16, 0), juce::Justification::centredRight, true);
    }

    // Sleek centered Welcome Card when no JSFX is loaded and Reverb view is off
    const int rowCount = static_cast<int>(paramRows_.size());
    const bool showWelcome = !forceReverbView_ && (rowCount == 0 && !hasGfx_);
    if (showWelcome && !contentRect_.isEmpty())
    {
        auto card = contentRect_.toFloat();
        g.setColour(juce::Colour(0xff2e394a));
        g.fillRoundedRectangle(card, 12.0f);
        g.setColour(juce::Colour(0xff495970));
        g.drawRoundedRectangle(card, 12.0f, 1.0f);

        const float cx = card.getCentreX();
        const float topY = card.getY() + juce::jmax(22.0f, (card.getHeight() - 260.0f) * 0.5f);

        // v8.0 (#8): Unified Android App icon on PC welcome screen
        juce::Rectangle<float> badge(cx - 26.0f, topY - 4.0f, 52.0f, 52.0f);
        auto appIcon = juce::ImageCache::getFromMemory(remotejsfx::kAppIconPngData, remotejsfx::kAppIconPngSize);
        if (appIcon.isValid())
        {
            juce::Path clip;
            clip.addRoundedRectangle(badge, 11.0f);
            g.saveState();
            g.reduceClipRegion(clip);
            g.drawImageWithin(appIcon, static_cast<int>(badge.getX()), static_cast<int>(badge.getY()),
                              static_cast<int>(badge.getWidth()), static_cast<int>(badge.getHeight()),
                              juce::RectanglePlacement::centred | juce::RectanglePlacement::fillDestination);
            g.restoreState();
            g.setColour(juce::Colour(0xff586c87));
            g.drawRoundedRectangle(badge, 11.0f, 1.0f);
        }
        else
        {
            g.setColour(juce::Colour(0xff38465a));
            g.fillRoundedRectangle(badge, 10.0f);
            g.setColour(juce::Colour(0xff586c87));
            g.drawRoundedRectangle(badge, 10.0f, 1.0f);
            drawLinkGlyph(g, badge.reduced(8.0f), juce::Colour(0xffb4c2d1));
        }

        // Title & subtitle
        g.setColour(juce::Colour(0xfff1f5f9));
        g.setFont(juce::Font(juce::FontOptions(22.0f).withStyle("Bold")));
        g.drawText(juce::String::fromUTF8("RemoteJSFX — 手机 DSP 运算器"),
                   juce::Rectangle<float>(card.getX() + 24.0f, topY + 60.0f, card.getWidth() - 48.0f, 32.0f),
                   juce::Justification::centred, true);

        g.setColour(juce::Colour(0xffb4c2d1));
        g.setFont(juce::Font(juce::FontOptions(13.0f)));
        g.drawText(juce::String::fromUTF8("把 REAPER JSFX 效果器与混响室小模型卸载到安卓手机实时运算（全程 32-bit float 无损音质）"),
                   juce::Rectangle<float>(card.getX() + 24.0f, topY + 94.0f, card.getWidth() - 48.0f, 22.0f),
                   juce::Justification::centred, true);

        // Subtle divider hairline
        const float divY = topY + 128.0f;
        g.setColour(juce::Colour(0xff46556b));
        g.drawLine(card.getX() + 48.0f, divY, card.getRight() - 48.0f, divY, 1.0f);

        // 5-line numbered guide with cyan keyword highlights
        const juce::Colour txtCol(0xffdce4ee);
        const juce::Colour accCol(0xff38bdf8);
        const juce::Font bodyFont(juce::FontOptions(13.0f));
        const float textW = juce::jmin(560.0f, card.getWidth() - 80.0f);
        const float startX = cx - textW * 0.5f;
        float lineY = divY + 20.0f;

        auto drawStep = [&](std::initializer_list<std::pair<const char*, bool>> segs) {
            juce::AttributedString as;
            as.setJustification(juce::Justification::centredLeft);
            for (const auto& s : segs)
                as.append(juce::String::fromUTF8(s.first), bodyFont, s.second ? accCol : txtCol);
            juce::TextLayout tl;
            tl.createLayout(as, textW);
            tl.draw(g, juce::Rectangle<float>(startX, lineY, textW, 24.0f));
            lineY += 25.0f;
        };

        drawStep({{"1. 连接手机：USB 直连自动走 ", false}, {"AOA", true}, {" 通道，或同一 Wi-Fi 填 IP 点 ", false}, {"Apply", true}});
        drawStep({{"2. 加载效果器：点击 ", false}, {"Add Path", true}, {" 添加目录，点 ", false}, {"+", true}, {" 打开预览窗选插件", false}});
        drawStep({{"3. 混响室小模型：勾选 ", false}, {"Reverb", true}, {" 打开房间建模，基于真实脉冲数据训练的小模型在手机端实时算出空间衰减", false}});
        drawStep({{"4. 频谱与响度：勾选 ", false}, {"Meter", true}, {" 零延迟直通，在手机查看实时频谱与 LUFS", false}});
        drawStep({{"5. 手机监听：勾选 ", false}, {"Spk", true}, {" 一键将音轨推流到手机扬声器试听", false}});
    }
}

// --- v8.2: Ultra-slim 28px Rack Chain Bar (left-click drag-and-drop reorder) ---
std::vector<RemoteJSFXEditor::RackChainBar::ChipRect> RemoteJSFXEditor::RackChainBar::computeChips() const
{
    std::vector<ChipRect> out;
    auto slots = owner_.processor_.getRackSlotSummaries();
    if (slots.empty()) return out;
    juce::Font font(juce::FontOptions(11.0f));
    int x = 4;
    const int h = getHeight() - 4;
    const int y = 2;
    for (int i = 0; i < static_cast<int>(slots.size()); ++i)
    {
        juce::String nm = slots[static_cast<size_t>(i)].name;
        if (nm.length() > 14) nm = nm.substring(0, 13) + juce::String::fromUTF8(u8"…");
        if (nm.isEmpty()) nm = "Slot " + juce::String(i + 1);
        const int textW = juce::jlimit(34, 118, static_cast<int>(juce::GlyphArrangement::getStringWidth(font, nm)) + 6);
        const int chipW = 16 + textW + 16; // bypass dot + name + close 'x'
        ChipRect cr;
        cr.idx = i;
        cr.bounds = juce::Rectangle<int>(x, y, chipW, h);
        cr.bypassHit = juce::Rectangle<int>(x, y, 18, h);
        cr.closeHit = juce::Rectangle<int>(x + chipW - 18, y, 18, h);
        out.push_back(cr);
        x += chipW + 14; // space for '->' arrow
    }
    return out;
}

int RemoteJSFXEditor::RackChainBar::computeDropIndex(int x, const std::vector<ChipRect>& chips) const
{
    if (chips.empty()) return 0;
    for (int i = 0; i < static_cast<int>(chips.size()); ++i)
    {
        if (x < chips[static_cast<size_t>(i)].bounds.getCentreX())
            return i;
    }
    return static_cast<int>(chips.size()) - 1;
}

void RemoteJSFXEditor::RackChainBar::paint(juce::Graphics& g)
{
    auto slots = owner_.processor_.getRackSlotSummaries();
    if (slots.size() <= 1) return;
    const int selIdx = owner_.processor_.getSelectedRackSlot();
    auto chips = computeChips();

    g.setColour(juce::Colour(0xff13171d));
    g.fillRoundedRectangle(getLocalBounds().toFloat(), 6.0f);
    g.setColour(juce::Colour(0xff262e3a));
    g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(0.5f), 6.0f, 1.0f);

    juce::Font font(juce::FontOptions(11.0f));
    g.setFont(font);

    for (size_t i = 0; i < chips.size(); ++i)
    {
        const auto& cr = chips[i];
        const auto& sl = slots[i];
        const bool isSel = (static_cast<int>(i) == selIdx);
        const bool isDragSrc = (isDragging_ && static_cast<int>(i) == dragFromIdx_);

        auto rf = cr.bounds.toFloat();
        g.setColour(isDragSrc ? juce::Colour(0xff1e293b).withAlpha(0.5f)
                              : (isSel ? juce::Colour(0xff1c2d3f) : juce::Colour(0xff1e242e)));
        g.fillRoundedRectangle(rf, 5.0f);
        g.setColour(isSel ? juce::Colour(0xff38bdf8) : juce::Colour(0xff334155));
        g.drawRoundedRectangle(rf.reduced(0.5f), 5.0f, isSel ? 1.4f : 1.0f);

        // Bypass power dot (amber warning when original JSFX file is missing)
        const float dotX = static_cast<float>(cr.bounds.getX() + 9);
        const float dotY = rf.getCentreY();
        const juce::Colour dotCol = sl.sourceMissing ? juce::Colour(0xfff59e0b)
                                  : (sl.bypassed ? juce::Colour(0xff64748b) : juce::Colour(0xff34d399));
        g.setColour(dotCol);
        g.fillEllipse(dotX - 3.2f, dotY - 3.2f, 6.4f, 6.4f);

        // Short plugin name
        juce::String nm = sl.name;
        if (nm.length() > 14) nm = nm.substring(0, 13) + juce::String::fromUTF8(u8"…");
        if (nm.isEmpty()) nm = "Slot " + juce::String(static_cast<int>(i) + 1);
        g.setColour(sl.bypassed ? juce::Colour(0xff94a3b8)
                                : (isSel ? juce::Colour(0xffe2f2ff) : juce::Colour(0xffcbd5e1)));
        g.drawText(nm, cr.bounds.getX() + 16, cr.bounds.getY(),
                   cr.bounds.getWidth() - 32, cr.bounds.getHeight(),
                   juce::Justification::centredLeft, true);

        // Close 'x'
        g.setColour(juce::Colour(0xff64748b));
        g.drawText(juce::String::fromUTF8(u8"×"), cr.closeHit, juce::Justification::centred, false);

        // Thin arrow to next slot
        if (i + 1 < chips.size())
        {
            const float ax0 = rf.getRight() + 3.0f;
            const float ax1 = static_cast<float>(chips[i + 1].bounds.getX()) - 3.0f;
            const float ay = rf.getCentreY();
            g.setColour(juce::Colour(0xff475569));
            g.drawLine(ax0, ay, ax1, ay, 1.1f);
            g.drawLine(ax1 - 3.0f, ay - 2.6f, ax1, ay, 1.1f);
            g.drawLine(ax1 - 3.0f, ay + 2.6f, ax1, ay, 1.1f);
        }
    }

    // Insertion line indicator during left-click drag-and-drop reorder
    if (isDragging_ && dragInsertIdx_ >= 0 && !chips.empty())
    {
        int insX = (dragInsertIdx_ < static_cast<int>(chips.size()))
                       ? chips[static_cast<size_t>(dragInsertIdx_)].bounds.getX() - 4
                       : chips.back().bounds.getRight() + 4;
        g.setColour(juce::Colour(0xff38bdf8));
        g.fillRect(insX, 2, 2, getHeight() - 4);
    }

    // Right compact badge: "N in 1 · 1x BW"
    juce::String badge = juce::String(static_cast<int>(slots.size())) + " in 1 · 1x BW";
    auto badgeRect = juce::Rectangle<int>(getWidth() - 96, 3, 90, getHeight() - 6);
    g.setColour(juce::Colour(0xff1e293b));
    g.fillRoundedRectangle(badgeRect.toFloat(), 4.0f);
    g.setColour(juce::Colour(0xff38bdf8).withAlpha(0.75f));
    g.setFont(juce::Font(juce::FontOptions(10.0f)));
    g.drawText(badge, badgeRect, juce::Justification::centred, true);
}

void RemoteJSFXEditor::RackChainBar::mouseDown(const juce::MouseEvent& e)
{
    if (!e.mods.isLeftButtonDown()) return;
    auto chips = computeChips();
    dragFromIdx_ = -1;
    dragInsertIdx_ = -1;
    isDragging_ = false;
    dragStartX_ = e.x;
    for (const auto& cr : chips)
    {
        if (cr.bounds.contains(e.getPosition()))
        {
            if (cr.bypassHit.contains(e.getPosition()))
            {
                owner_.processor_.toggleRackSlotBypass(cr.idx);
                repaint();
                return;
            }
            if (cr.closeHit.contains(e.getPosition()))
            {
                owner_.processor_.removeRackSlot(cr.idx);
                owner_.resized();
                repaint();
                return;
            }
            dragFromIdx_ = cr.idx;
            return;
        }
    }
}

void RemoteJSFXEditor::RackChainBar::mouseDrag(const juce::MouseEvent& e)
{
    if (dragFromIdx_ < 0) return;
    if (std::abs(e.x - dragStartX_) > 5)
    {
        isDragging_ = true;
        auto chips = computeChips();
        dragInsertIdx_ = computeDropIndex(e.x, chips);
        repaint();
    }
}

void RemoteJSFXEditor::RackChainBar::mouseUp(const juce::MouseEvent&)
{
    if (dragFromIdx_ >= 0)
    {
        if (isDragging_ && dragInsertIdx_ >= 0 && dragInsertIdx_ != dragFromIdx_)
            owner_.processor_.moveRackSlot(dragFromIdx_, dragInsertIdx_);
        else if (!isDragging_)
            owner_.processor_.selectRackSlot(dragFromIdx_);
    }
    dragFromIdx_ = -1;
    dragInsertIdx_ = -1;
    isDragging_ = false;
    owner_.repaint();
    repaint();
}

void RemoteJSFXEditor::mouseDown(const juce::MouseEvent& e)
{
    if (!footerRect_.isEmpty() && footerRect_.contains(e.getPosition())
        && e.getPosition().x >= footerRect_.getRight() - 220)
    {
        const auto st = autoUpdater_.getState();
        if (st == remotejsfx::AutoUpdater::State::UpdateAvailable)
            autoUpdater_.downloadAndInstallAsync();
        else if (st == remotejsfx::AutoUpdater::State::Idle || st == remotejsfx::AutoUpdater::State::Error)
            autoUpdater_.checkAsync("0.8.40");
        repaint(footerRect_);
        return;
    }
    juce::AudioProcessorEditor::mouseDown(e);
}

void RemoteJSFXEditor::resized()
{
    auto full = getLocalBounds();
    footerRect_ = full.removeFromBottom(26);

    auto area = full.reduced(14, 12);
    toolbarRect_ = area.removeFromTop(42);
    auto top = toolbarRect_.reduced(8, 7);

    loadButton_.setBounds(top.removeFromLeft(86));
    top.removeFromLeft(4);
    addSlotButton_.setBounds(top.removeFromLeft(26));
    top.removeFromLeft(6);
    if (lockButton_.isVisible())
    {
        lockButton_.setBounds(top.removeFromRight(96));
        top.removeFromRight(6);
    }
    reportButton_.setBounds(top.removeFromRight(38));
    top.removeFromRight(6);
    reverbButton_.setBounds(top.removeFromRight(66));
    top.removeFromRight(4);
    spkButton_.setBounds(top.removeFromRight(48));
    top.removeFromRight(4);
    meterButton_.setBounds(top.removeFromRight(60));
    top.removeFromRight(8);
    awayButton_.setBounds(top.removeFromRight(52));
    top.removeFromRight(4);
    codecCombo_.setBounds(top.removeFromRight(64));
    top.removeFromRight(6);
    applyHostButton_.setBounds(top.removeFromRight(54));
    top.removeFromRight(4);
    targetHostEditor_.setBounds(top.removeFromRight(82));
    top.removeFromRight(6);
    modeCombo_.setBounds(top.removeFromRight(66));
    top.removeFromRight(8);
    statusLabel_.setBounds(top.reduced(4, 0));

    if (warningLabel_.isVisible())
    {
        area.removeFromTop(6);
        warningLabel_.setBounds(area.removeFromTop(18));
    }

    if (processor_.getRackSlotCount() > 1)
    {
        area.removeFromTop(5);
        rackChainBar_.setVisible(true);
        rackChainBar_.setBounds(area.removeFromTop(28));
        area.removeFromTop(5);
    }
    else
    {
        rackChainBar_.setVisible(false);
        area.removeFromTop(10);
    }
    contentRect_ = area;
    if (jsfxBrowser_.isVisible()) jsfxBrowser_.setBounds(area);

    int rowCount = static_cast<int>(paramRows_.size());
    const bool showSandbox = forceReverbView_;
    const bool showWelcome = !showSandbox && (rowCount == 0 && !hasGfx_);
    if (showSandbox)
    {
        paramViewport_.setVisible(false);
        gfxCanvas_.setVisible(false);
        sandboxPanel_.setVisible(true);
        sandboxPanel_.setBounds(area);
        return;
    }
    sandboxPanel_.setVisible(false);
    if (showWelcome)
    {
        paramViewport_.setVisible(false);
        gfxCanvas_.setVisible(false);
        repaint();
        return;
    }
    if (rowCount > 0)
    {
        paramViewport_.setVisible(true);
        int contentH = rowCount * 30 + 12;
        int paramHeight = hasGfx_ ? juce::jmin(450, contentH) : area.getHeight();
        auto vpArea = area.removeFromTop(paramHeight);
        paramViewport_.setBounds(vpArea);

        int contentW = vpArea.getWidth() - (contentH > paramHeight ? 14 : 0);
        paramContainer_.setSize(juce::jmax(360, contentW), contentH);

        int y = 4;
        for (auto& row : paramRows_)
        {
            auto r = juce::Rectangle<int>(0, y, paramContainer_.getWidth(), 26);
            row->label->setBounds(r.removeFromLeft(210));
            r.removeFromLeft(8);
            if (row->combo)
                row->combo->setBounds(r);
            else if (row->slider)
                row->slider->setBounds(r);
            y += 30;
        }
    }
    else
    {
        paramViewport_.setVisible(false);
    }

    if (hasGfx_)
    {
        if (rowCount > 0)
            area.removeFromTop(10);
        gfxCanvas_.setVisible(true);
        gfxCanvas_.setBounds(area);
    }
    else
    {
        gfxCanvas_.setVisible(false);
    }
}
