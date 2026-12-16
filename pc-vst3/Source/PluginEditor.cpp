#include "PluginEditor.h"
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

    auto scale = 1.0;
    if (ysfx_gfx_wants_retina(owner_.gfxFx_.get()))
    {
        if (auto* disp = juce::Desktop::getInstance().getDisplays().getDisplayForRect(getScreenBounds()))
            scale = disp->scale;
    }

    int32_t x = static_cast<int32_t>(e.position.x * scale);
    int32_t y = static_cast<int32_t>(e.position.y * scale);
    ysfx_gfx_update_mouse(
        owner_.gfxFx_.get(),
        toYsfxMods(e.mods),
        x, y,
        toYsfxButtons(e.mods),
        static_cast<ysfx_real>(wheelY),
        static_cast<ysfx_real>(wheelX)
    );
}

void RemoteJSFXEditor::GfxCanvas::mouseMove(const juce::MouseEvent& e) { forwardMouse(e, 0.0f, 0.0f); }
void RemoteJSFXEditor::GfxCanvas::mouseDown(const juce::MouseEvent& e) { grabKeyboardFocus(); forwardMouse(e, 0.0f, 0.0f); }
void RemoteJSFXEditor::GfxCanvas::mouseDrag(const juce::MouseEvent& e) { forwardMouse(e, 0.0f, 0.0f); }
void RemoteJSFXEditor::GfxCanvas::mouseUp(const juce::MouseEvent& e)   { forwardMouse(e, 0.0f, 0.0f); }

void RemoteJSFXEditor::GfxCanvas::mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel)
{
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

    auto screenPos = self->gfxCanvas_.localPointToGlobal(juce::Point<int>(xpos, ypos));
    return static_cast<int32_t>(stack.front().first.showMenu(juce::PopupMenu::Options().withTargetScreenArea(juce::Rectangle<int>(screenPos.x, screenPos.y, 1, 1))));
}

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
                    safeThis->reloadGfxEffect();
                    safeThis->refreshLabels();
                }
            });
    };

    addAndMakeVisible(statusLabel_);
    addChildComponent(gfxCanvas_);

    for (int i = 0; i < 8; ++i)
    {
        auto* s = sliders_.add(new juce::Slider(juce::Slider::RotaryHorizontalVerticalDrag,
                                                juce::Slider::TextBoxBelow));
        addAndMakeVisible(s);
        attachments_.add(new juce::AudioProcessorValueTreeState::SliderAttachment(
            processor_.apvts, "slider_" + juce::String(i), *s));

        auto* lbl = sliderLabels_.add(new juce::Label());
        lbl->setJustificationType(juce::Justification::centred);
        lbl->setFont(juce::Font(juce::FontOptions(12.0f)));
        lbl->setText("Slider " + juce::String(i + 1), juce::dontSendNotification);
        addAndMakeVisible(lbl);
    }

    reloadGfxEffect();
    refreshLabels();
    startTimerHz(30);
}

void RemoteJSFXEditor::reloadGfxEffect()
{
    lastScriptVersion_ = processor_.getScriptVersion();
    auto scriptPath = processor_.getLoadedScriptPath();
    auto scriptSource = processor_.getLoadedScriptSource();

    gfxFx_.reset();
    gfxConfig_.reset();
    hasGfx_ = false;

    if (scriptSource.isEmpty())
    {
        gfxCanvas_.setVisible(false);
        setSize(580, 310);
        return;
    }

    gfxConfig_.reset(ysfx_config_new());
    ysfx_register_builtin_audio_formats(gfxConfig_.get());

    juce::File targetFile(scriptPath);
    if (!targetFile.existsAsFile())
    {
        targetFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                         .getChildFile("remotejsfx_ui_tmp.jsfx");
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

    if (ysfx_load_file(gfxFx_.get(), targetFile.getFullPathName().toRawUTF8(), 0) &&
        ysfx_compile(gfxFx_.get(), ysfx_compile_no_serialize))
    {
        ysfx_init(gfxFx_.get());
        hasGfx_ = ysfx_has_section(gfxFx_.get(), ysfx_section_gfx);
    }

    if (hasGfx_)
    {
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
            ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(i),
                                  static_cast<ysfx_real>(processor_.getSliderRawValue(i)));

        uint32_t dim[2] = { 0, 0 };
        ysfx_get_gfx_dim(gfxFx_.get(), dim);
        int w = (dim[0] > 0) ? juce::jlimit(480, 1100, static_cast<int>(dim[0])) : 640;
        int h = (dim[1] > 0) ? juce::jlimit(320, 760, static_cast<int>(dim[1])) : 420;

        gfxCanvas_.setVisible(true);
        for (int i = 0; i < sliders_.size(); ++i)
        {
            sliders_[i]->setVisible(false);
            sliderLabels_[i]->setVisible(false);
        }
        setSize(w + 24, h + 66);
    }
    else
    {
        gfxCanvas_.setVisible(false);
        setSize(580, 310);
    }
}

void RemoteJSFXEditor::refreshLabels()
{
    if (hasGfx_)
        return;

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
    if (processor_.getScriptVersion() != lastScriptVersion_)
    {
        reloadGfxEffect();
        refreshLabels();
    }

    auto scriptName = processor_.getLoadedScriptName();
    auto conn = processor_.isConnected() ? "Android Connected" : "Auto-connecting ADB (127.0.0.1:19876)";
    statusLabel_.setText(conn + juce::String(" | Script: ") + scriptName,
                         juce::dontSendNotification);

    if (hasGfx_ && gfxFx_ && gfxCanvas_.getWidth() > 0 && gfxCanvas_.getHeight() > 0)
    {
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
        {
            ysfx_real procVal = static_cast<ysfx_real>(processor_.getSliderRawValue(i));
            if (std::abs(ysfx_slider_get_value(gfxFx_.get(), static_cast<uint32_t>(i)) - procVal) > 1e-5)
                ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(i), procVal);
        }

        double scale = 1.0;
        if (ysfx_gfx_wants_retina(gfxFx_.get()))
        {
            if (auto* disp = juce::Desktop::getInstance().getDisplays().getDisplayForRect(gfxCanvas_.getScreenBounds()))
                scale = disp->scale;
        }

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
            dirty = ysfx_gfx_run(gfxFx_.get());
        }

        uint64_t changed = ysfx_fetch_slider_changes(gfxFx_.get()) | ysfx_fetch_slider_automations(gfxFx_.get());
        if (changed != 0)
        {
            for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
            {
                if ((changed & (uint64_t(1) << i)) != 0)
                {
                    ysfx_real val = ysfx_slider_get_value(gfxFx_.get(), static_cast<uint32_t>(i));
                    processor_.setSliderRawValueFromUi(i, static_cast<float>(val));
                }
            }
        }

        if (dirty)
            gfxCanvas_.repaint();
    }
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
    if (hasGfx_)
    {
        gfxCanvas_.setBounds(area);
        return;
    }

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
