#include "DiagnosticLog.h"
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

    // Keep ysfx @gfx at 1:1 logical scale to prevent oversized/cropped corner rendering on macOS Retina
    // (e.g. ReEQ.jsfx) and keep mouse hit-testing aligned with drawn pixels.
    const double scale = 1.0;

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

    auto screenPos = self->gfxCanvas_.localPointToGlobal(juce::Point<int>(xpos, ypos));
    return static_cast<int32_t>(stack.front().first.showMenu(
        juce::PopupMenu::Options().withTargetScreenArea(juce::Rectangle<int>(screenPos.x, screenPos.y, 1, 1))));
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
                    safeThis->forceReverbView_ = false;
                    safeThis->reverbButton_.setToggleState(false, juce::dontSendNotification);
                    safeThis->processor_.setSandboxEnabled(false);
                    safeThis->processor_.loadJsfxFile(file);
                    safeThis->reloadGfxEffect();
                    safeThis->rebuildParamRows();
                    safeThis->updateEditorLayoutSize();
                }
            });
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

    addAndMakeVisible(statusLabel_);
    warningLabel_.setColour(juce::Label::textColourId, juce::Colour(0xffff5252));
    warningLabel_.setFont(juce::Font(juce::FontOptions(12.0f)));
    addChildComponent(warningLabel_);

    paramViewport_.setViewedComponent(&paramContainer_, false);
    paramViewport_.setScrollBarsShown(true, false);
    addAndMakeVisible(paramViewport_);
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
        processor_.setSavedSandboxParams(p);
        remotejsfx::MultiplexedTransport::instance().sendSandboxParams(processor_.getInstanceId(), p);
    };
    sandboxPanel_.onPresetChanged = [this](int idx) {
        processor_.setSavedSandboxPreset(idx);
    };
    addChildComponent(sandboxPanel_);
    syncUiFromProcessorState();

    setResizable(true, false);
    reloadGfxEffect();
    rebuildParamRows();
    updateEditorLayoutSize();
    startTimerHz(30);
}

RemoteJSFXEditor::~RemoteJSFXEditor()
{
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
    forceReverbView_ = revOn;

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
    auto scriptPath = processor_.getLoadedScriptPath();
    auto scriptSource = processor_.getLoadedScriptSource();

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

    bool gfxOk = ysfx_load_file(gfxFx_.get(), targetFile.getFullPathName().toRawUTF8(), 0) &&
                 ysfx_compile(gfxFx_.get(), ysfx_compile_no_serialize);
    if (!gfxOk && scriptSource.contains("slider_automate"))
    {
        // Fallback for REAPER 6.74+ 2-arg slider_automate(mask, 1) rejected by jpcima/ysfx
        juce::String sanitized;
        int pos = 0;
        const int slen = scriptSource.length();
        while (pos < slen)
        {
            const int idx = scriptSource.indexOf(pos, "slider_automate");
            if (idx < 0) { sanitized += scriptSource.substring(pos); break; }
            sanitized += scriptSource.substring(pos, idx);
            int p = idx + 15;
            while (p < slen && (scriptSource[p] == ' ' || scriptSource[p] == '\t')) ++p;
            if (p < slen && scriptSource[p] == '(')
            {
                int depth = 0, commaIdx = -1, closeIdx = -1;
                for (int j = p; j < slen; ++j)
                {
                    const juce::juce_wchar ch = scriptSource[j];
                    if (ch == '(') ++depth;
                    else if (ch == ')') { --depth; if (depth == 0) { closeIdx = j; break; } }
                    else if (ch == ',' && depth == 1 && commaIdx < 0) commaIdx = j;
                }
                if (closeIdx > p && commaIdx > p)
                {
                    sanitized += "slider_automate" + scriptSource.substring(idx + 15, commaIdx) + ")";
                    pos = closeIdx + 1;
                    continue;
                }
            }
            sanitized += "slider_automate";
            pos = idx + 15;
        }
        if (sanitized != scriptSource)
        {
            // Write compat file directly inside origDir so jpcima/ysfx resolves relative filename:N,*.png
            // sprites natively against the original script directory (no spaces/absolute-path issues),
            // then remove the temporary hidden file right after loading.
            const juce::File origDir = juce::File(scriptPath).getParentDirectory();
            juce::File compatFile = origDir.isDirectory()
                ? origDir.getChildFile(".remotejsfx_ui_compat.jsfx")
                : juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("remotejsfx_ui_compat.jsfx");
            bool wroteCompat = compatFile.replaceWithText(sanitized);
            if (!wroteCompat && origDir.isDirectory())
            {
                compatFile = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("remotejsfx_ui_compat.jsfx");
                wroteCompat = compatFile.replaceWithText(sanitized);
            }
            if (wroteCompat)
            {
                gfxFx_.reset(ysfx_new(gfxConfig_.get()));
                ysfx_set_sample_rate(gfxFx_.get(), sr > 0.0 ? sr : 48000.0);
                ysfx_set_block_size(gfxFx_.get(), bs > 0 ? static_cast<uint32_t>(bs) : 2048);
                gfxOk = ysfx_load_file(gfxFx_.get(), compatFile.getFullPathName().toRawUTF8(), 0) &&
                        ysfx_compile(gfxFx_.get(), ysfx_compile_no_serialize);
                if (gfxOk)
                {
                    for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
                        ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(i),
                                              static_cast<ysfx_real>(processor_.getSliderRawValue(i)));
                    ysfx_init(gfxFx_.get());
                    hasGfx_ = ysfx_has_section(gfxFx_.get(), ysfx_section_gfx);
                }
                compatFile.deleteFile();
            }
        }
    }
    else if (gfxOk)
    {
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
            ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(i),
                                  static_cast<ysfx_real>(processor_.getSliderRawValue(i)));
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
        targetGfxW_ = (dim[0] > 0) ? juce::jlimit(560, 1100, static_cast<int>(dim[0])) : 640;
        targetGfxH_ = (dim[1] > 0) ? juce::jlimit(120, 920, static_cast<int>(dim[1])) : 260;

        gfxCanvas_.setVisible(true);
        processor_.setGfxCaptureEnabled(true);
    }
    else
    {
        gfxCanvas_.setVisible(false);
    }
}

void RemoteJSFXEditor::rebuildParamRows()
{
    paramRows_.clear();
    paramContainer_.removeAllChildren();

    auto metas = processor_.getSliderMetas();
    bool anyActive = false;
    for (const auto& m : metas)
    {
        if (m.active)
        {
            anyActive = true;
            break;
        }
    }

    int countLimit = anyActive ? RemoteJSFXProcessor::kMaxSliders : 8;
    for (int i = 0; i < countLimit; ++i)
    {
        const auto& m = metas[static_cast<size_t>(i)];
        if (anyActive && (!m.active || m.hidden))
            continue;

        auto row = std::make_unique<ParamRow>();
        row->sliderIndex = i;
        row->meta = m;
        if (!anyActive)
        {
            row->meta.active = true;
            row->meta.name = "Slider " + juce::String(i + 1);
            row->meta.minVal = 0.0f;
            row->meta.maxVal = 1.0f;
            row->meta.step = 0.01f;
        }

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

            float raw = processor_.getSliderRawValue(i);
            int sel = juce::jlimit(0, row->meta.enumLabels.size() - 1, juce::roundToInt(raw - row->meta.minVal));
            row->combo->setSelectedId(sel + 1, juce::dontSendNotification);

            int idx = i;
            SliderMeta metaCopy = row->meta;
            juce::ComboBox* cbPtr = row->combo.get();
            row->combo->onChange = [this, idx, metaCopy, cbPtr] {
                int sIdx = cbPtr->getSelectedId() - 1;
                if (sIdx < 0)
                    return;
                float denom = juce::jmax(1.0f, metaCopy.maxVal - metaCopy.minVal);
                float norm = juce::jlimit(0.0f, 1.0f, static_cast<float>(sIdx) / denom);
                if (auto* p = processor_.apvts.getParameter("slider_" + juce::String(idx)))
                    p->setValueNotifyingHost(norm);
            };
            paramContainer_.addAndMakeVisible(row->combo.get());
        }
        else
        {
            row->slider = std::make_unique<juce::Slider>(juce::Slider::LinearHorizontal,
                                                         juce::Slider::TextBoxRight);
            row->slider->setTextBoxStyle(juce::Slider::TextBoxRight, false, 82, 22);
            paramContainer_.addAndMakeVisible(row->slider.get());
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

        paramRows_.push_back(std::move(row));
    }

    resized();
}

void RemoteJSFXEditor::updateEditorLayoutSize()
{
    int rowCount = static_cast<int>(paramRows_.size());
    const bool showSandbox = forceReverbView_ || (rowCount == 0 && !hasGfx_);
    if (showSandbox)
    {
        setSize(880, 540);
        return;
    }
    int paramHeight = (rowCount > 0) ? juce::jmin(450, rowCount * 30 + 16) : 0;
    int w = hasGfx_ ? juce::jmax(760, targetGfxW_ + 24) : 760;
    int h = 64 + paramHeight + (hasGfx_ ? (targetGfxH_ + 12) : 0);
    setSize(w, juce::jmax(200, h));
}

void RemoteJSFXEditor::timerCallback()
{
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
    if (processor_.getScriptVersion() != lastScriptVersion_)
    {
        reloadGfxEffect();
        rebuildParamRows();
        updateEditorLayoutSize();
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
        if (gfxMouseGraceTicks_ > 0) --gfxMouseGraceTicks_;
        const auto sliderMetas = processor_.getSliderMetas();
        std::array<ysfx_real, RemoteJSFXProcessor::kMaxSliders> preRunSliders{};
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
        {
            const ysfx_real curVal = ysfx_slider_get_value(gfxFx_.get(), static_cast<uint32_t>(i));
            preRunSliders[static_cast<size_t>(i)] = curVal;
            if (!uiActive)
            {
                const ysfx_real procVal = static_cast<ysfx_real>(processor_.getSliderRawValue(i));
                const auto& sm = sliderMetas[static_cast<size_t>(i)];
                const double range = std::max(0.0, static_cast<double>(sm.maxVal - sm.minVal));
                const double tol = std::max(1e-4, range * 2e-4);
                if (std::abs(curVal - procVal) > tol)
                {
                    ysfx_slider_set_value(gfxFx_.get(), static_cast<uint32_t>(i), procVal);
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
                for (int i = 0; i < nSamples; ++i)
                {
                    gfxInL_[static_cast<size_t>(i)] = gfxInterleaved_[static_cast<size_t>(i * nCh)];
                    gfxInR_[static_cast<size_t>(i)] = (nCh > 1) ? gfxInterleaved_[static_cast<size_t>(i * nCh + 1)]
                                                                 : gfxInL_[static_cast<size_t>(i)];
                }
                const float* ins[2] = { gfxInL_.data(), gfxInR_.data() };
                float* outs[2] = { gfxOutL_.data(), gfxOutR_.data() };
                ysfx_process_float(gfxFx_.get(), ins, outs, 2, 2, static_cast<uint32_t>(nSamples));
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
            dirty = ysfx_gfx_run(gfxFx_.get());
        }

        uint64_t changed = ysfx_fetch_slider_changes(gfxFx_.get()) | ysfx_fetch_slider_automations(gfxFx_.get());
        for (int i = 0; i < RemoteJSFXProcessor::kMaxSliders; ++i)
        {
            const ysfx_real val = ysfx_slider_get_value(gfxFx_.get(), static_cast<uint32_t>(i));
            const auto& sm = sliderMetas[static_cast<size_t>(i)];
            const double range = std::max(0.0, static_cast<double>(sm.maxVal - sm.minVal));
            const double tol = std::max(1e-4, range * 2e-4);
            const bool directMoved = uiActive && (std::abs(val - preRunSliders[static_cast<size_t>(i)]) > tol);
            if (((changed & (uint64_t(1) << i)) != 0) || directMoved)
            {
                processor_.setSliderRawValueFromUi(i, static_cast<float>(val));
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
    top.removeFromLeft(8);
    if (lockButton_.isVisible())
    {
        lockButton_.setBounds(top.removeFromRight(105));
        top.removeFromRight(8);
    }
    reportButton_.setBounds(top.removeFromRight(36));
    top.removeFromRight(3);
    reverbButton_.setBounds(top.removeFromRight(62));
    top.removeFromRight(3);
    spkButton_.setBounds(top.removeFromRight(46));
    top.removeFromRight(3);
    meterButton_.setBounds(top.removeFromRight(58));
    top.removeFromRight(3);
    codecCombo_.setBounds(top.removeFromRight(58));
    top.removeFromRight(3);
    applyHostButton_.setBounds(top.removeFromRight(44));
    top.removeFromRight(3);
    targetHostEditor_.setBounds(top.removeFromRight(78));
    top.removeFromRight(3);
    modeCombo_.setBounds(top.removeFromRight(58));
    top.removeFromRight(6);
    statusLabel_.setBounds(top);

    if (warningLabel_.isVisible())
    {
        area.removeFromTop(4);
        warningLabel_.setBounds(area.removeFromTop(18));
    }

    area.removeFromTop(10);

    int rowCount = static_cast<int>(paramRows_.size());
    const bool showSandbox = forceReverbView_ || (rowCount == 0 && !hasGfx_);
    if (showSandbox)
    {
        paramViewport_.setVisible(false);
        gfxCanvas_.setVisible(false);
        sandboxPanel_.setVisible(true);
        sandboxPanel_.setBounds(area);
        return;
    }
    sandboxPanel_.setVisible(false);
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
        gfxCanvas_.setBounds(area);
    }
}
