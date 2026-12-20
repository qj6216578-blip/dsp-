#pragma once
#include <JuceHeader.h>
// Pure UI-only parameter state (ZERO DSP engine code in PC VST3!).
// All acoustic audio processing runs exclusively on the connected Android phone.
struct SandboxUiParams {
    float width = 5.5f, depth = 7.0f, height = 3.0f;
    float srcX = 2.75f, srcZ = 2.0f, srcY = 1.4f, srcWidth = 1.2f;
    float micX = 2.75f, micZ = 5.0f, micY = 1.5f, micYaw = 0.0f, srcYaw = 0.0f;
    float clutter = 0.20f, wet = 0.55f, dry = 0.85f;
    int sourceMode = 0; // 0=Mono, 1=Stereo L/R
    int micMode = 0;    // 0=Binaural, 1=ORTF, 2=AB, 3=XY, 4=MS, 5=Mono
    int wallMat = 2, floorMat = 3, ceilMat = 2, ceilShape = 0;
    int polyCount = 4;
    float polyX[16] = { 0.f, 1.f, 1.f, 0.f };
    float polyZ[16] = { 0.f, 0.f, 1.f, 1.f };
};
#include <cmath>
#include <memory>
#include <vector>

// Standalone 2.5D Indoor Acoustic Sandbox Reverb Panel (PC VST3 UI)
// Shown by default when no JSFX script is loaded so the plugin is immediately usable
// on open instead of showing an empty screen.
class SandboxReverbPanel : public juce::Component
{
public:
    struct Preset
    {
        const char* name;
        float w, d, h;
        int wallMat, floorMat, ceilMat, ceilShape;
        float clutter, wet;
    };

    std::function<void(const SandboxUiParams&)> onSendParams;
    void pushAudioEnergy(float envL, float envR) { if (canvas_) canvas_->pushAudioEnergy(envL, envR); }

    SandboxReverbPanel()
    {
        static const char* kMicNames[6] = { "Binaural", "ORTF", "AB", "XY", "MS", "Mono" };
        static const char* kPresetNames[6] = {
            u8"\u5C0F\u6D74\u5BA4", // 小浴室
            u8"\u5367\u5BA4",       // 卧室
            u8"\u5BA2\u5385",       // 客厅
            u8"\u8D70\u5ECA",       // 走廊
            u8"\u697C\u68AF\u4E95", // 楼梯井
            u8"\u7A7A\u5382\u623F"  // 空厂房
        };

        canvas_ = std::make_unique<BlueprintCanvas>(*this);
        addAndMakeVisible(*canvas_);

        // Metrics strip
        metricsLabel_.setColour(juce::Label::backgroundColourId, juce::Colour(0xff111a26));
        metricsLabel_.setColour(juce::Label::textColourId, juce::Colour(0xff7dd3fc));
        metricsLabel_.setFont(juce::Font(juce::FontOptions(11.5f)));
        metricsLabel_.setJustificationType(juce::Justification::centredLeft);
        addAndMakeVisible(metricsLabel_);

        // Section labels
        auto setupSec = [this](juce::Label& l, const char* utf8) {
            l.setText(juce::String::fromUTF8(utf8), juce::dontSendNotification);
            l.setColour(juce::Label::textColourId, juce::Colour(0xff64748b));
            l.setFont(juce::Font(juce::FontOptions(11.0f)));
            addAndMakeVisible(l);
        };
        setupSec(presetSecLabel_, u8"\u5BA4\u5185\u9884\u8BBE");
        setupSec(srcSecLabel_,    u8"\u58F0\u6E90\u6A21\u5F0F");
        setupSec(micSecLabel_,    u8"\u62FE\u97F3\u5236\u5F0F");
        setupSec(matSecLabel_,    u8"\u6750\u8D28\u4E0E\u9876\u578B (\u70B9\u51FB\u5207\u6362)");

        // 6 presets
        for (int i = 0; i < 6; ++i)
        {
            auto btn = std::make_unique<juce::TextButton>(juce::String::fromUTF8(kPresetNames[i]));
            btn->onClick = [this, i] { applyPreset(i); };
            addAndMakeVisible(*btn);
            presetBtns_.push_back(std::move(btn));
        }

        // Source mode buttons
        srcMonoBtn_.setButtonText("Mono");
        srcMonoBtn_.onClick = [this] { params_.sourceMode = 0; syncState(); };
        srcStereoBtn_.setButtonText("Stereo L/R");
        srcStereoBtn_.onClick = [this] { params_.sourceMode = 1; syncState(); };
        addAndMakeVisible(srcMonoBtn_);
        addAndMakeVisible(srcStereoBtn_);

        // Stereo width slider
        widthLabel_.setText(juce::String::fromUTF8(u8"L/R \u95F4\u8DDD"), juce::dontSendNotification);
        widthLabel_.setColour(juce::Label::textColourId, juce::Colour(0xff94a3b8));
        widthLabel_.setFont(juce::Font(juce::FontOptions(11.0f)));
        addAndMakeVisible(widthLabel_);
        widthSlider_.setRange(0.2, 6.0, 0.1);
        widthSlider_.setValue(params_.srcWidth, juce::dontSendNotification);
        widthSlider_.setTextBoxStyle(juce::Slider::TextBoxRight, false, 46, 20);
        widthSlider_.setTextValueSuffix("m");
        widthSlider_.onValueChange = [this] {
            params_.srcWidth = static_cast<float>(widthSlider_.getValue());
            syncState();
        };
        addAndMakeVisible(widthSlider_);

        // 6 mic mode buttons
        for (int i = 0; i < 6; ++i)
        {
            auto btn = std::make_unique<juce::TextButton>(kMicNames[i]);
            btn->onClick = [this, i] { params_.micMode = i; syncState(); };
            addAndMakeVisible(*btn);
            micBtns_.push_back(std::move(btn));
        }

        // Material & ceiling cycle buttons
        wallBtn_.onClick  = [this] { params_.wallMat   = (params_.wallMat + 1) % 6; syncState(); };
        floorBtn_.onClick = [this] { params_.floorMat  = (params_.floorMat + 1) % 6; syncState(); };
        ceilBtn_.onClick  = [this] { params_.ceilMat   = (params_.ceilMat + 1) % 6; syncState(); };
        shapeBtn_.onClick = [this] { params_.ceilShape = (params_.ceilShape + 1) % 4; syncState(); };
        addAndMakeVisible(wallBtn_);
        addAndMakeVisible(floorBtn_);
        addAndMakeVisible(ceilBtn_);
        addAndMakeVisible(shapeBtn_);

        // Clutter slider
        clutterLabel_.setText(juce::String::fromUTF8(u8"\u7269\u54C1\u590D\u6742\u5EA6"), juce::dontSendNotification);
        clutterLabel_.setColour(juce::Label::textColourId, juce::Colour(0xff94a3b8));
        clutterLabel_.setFont(juce::Font(juce::FontOptions(11.0f)));
        addAndMakeVisible(clutterLabel_);
        clutterSlider_.setRange(0.0, 100.0, 1.0);
        clutterSlider_.setValue(params_.clutter * 100.0f, juce::dontSendNotification);
        clutterSlider_.setTextBoxStyle(juce::Slider::TextBoxRight, false, 44, 20);
        clutterSlider_.setTextValueSuffix("%");
        clutterSlider_.onValueChange = [this] {
            params_.clutter = static_cast<float>(clutterSlider_.getValue()) * 0.01f;
            syncState();
        };
        addAndMakeVisible(clutterSlider_);

        // Wet slider
        wetLabel_.setText(juce::String::fromUTF8(u8"\u6E7F\u58F0\u6BD4\u4F8B"), juce::dontSendNotification);
        wetLabel_.setColour(juce::Label::textColourId, juce::Colour(0xff94a3b8));
        wetLabel_.setFont(juce::Font(juce::FontOptions(11.0f)));
        addAndMakeVisible(wetLabel_);
        wetSlider_.setRange(0.0, 100.0, 1.0);
        wetSlider_.setValue(params_.wet * 100.0f, juce::dontSendNotification);
        wetSlider_.setTextBoxStyle(juce::Slider::TextBoxRight, false, 44, 20);
        wetSlider_.setTextValueSuffix("%");
        wetSlider_.onValueChange = [this] {
            params_.wet = static_cast<float>(wetSlider_.getValue()) * 0.01f;
            syncState();
        };
        addAndMakeVisible(wetSlider_);

        // Footer hint
        hintLabel_.setText(juce::String::fromUTF8(
            u8"\u672C\u754C\u9762\u4EC5\u4E3A\u63A7\u5236\u5668 UI\uFF0C\u6DF7\u54CD DSP \u4EC5\u5728\u63A5\u5165\u624B\u673A\u540E\u4E8E\u624B\u673A\u7AEF\u539F\u751F\u8FD0\u884C\u3002"),
            juce::dontSendNotification);
        hintLabel_.setColour(juce::Label::textColourId, juce::Colour(0xff64748b));
        hintLabel_.setFont(juce::Font(juce::FontOptions(10.5f)));
        addAndMakeVisible(hintLabel_);

        applyPreset(2); // Default: 客厅
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff0b0f14));
        if (sidePanelBounds_.getWidth() > 0)
        {
            g.setColour(juce::Colour(0xff0f151d));
            g.fillRect(sidePanelBounds_);
            g.setColour(juce::Colour(0xff1e293b));
            g.drawVerticalLine(sidePanelBounds_.getX(), 0.0f, static_cast<float>(getHeight()));
        }
    }

    void resized() override
    {
        auto area = getLocalBounds();
        const int sideW = juce::jlimit(250, 320, static_cast<int>(area.getWidth() * 0.34f));
        sidePanelBounds_ = area.removeFromRight(sideW);
        canvas_->setBounds(area);

        auto p = sidePanelBounds_.reduced(10, 8);
        metricsLabel_.setBounds(p.removeFromTop(28));
        p.removeFromTop(6);

        presetSecLabel_.setBounds(p.removeFromTop(16));
        for (int r = 0; r < 2; ++r)
        {
            auto row = p.removeFromTop(26);
            int bw = (row.getWidth() - 8) / 3;
            for (int c = 0; c < 3; ++c)
            {
                presetBtns_[static_cast<size_t>(r * 3 + c)]->setBounds(row.removeFromLeft(bw));
                row.removeFromLeft(4);
            }
            p.removeFromTop(4);
        }

        p.removeFromTop(4);
        srcSecLabel_.setBounds(p.removeFromTop(16));
        {
            auto row = p.removeFromTop(24);
            int hw = (row.getWidth() - 4) / 2;
            srcMonoBtn_.setBounds(row.removeFromLeft(hw));
            row.removeFromLeft(4);
            srcStereoBtn_.setBounds(row);
        }
        p.removeFromTop(4);
        {
            auto row = p.removeFromTop(22);
            widthLabel_.setBounds(row.removeFromLeft(70));
            widthSlider_.setBounds(row);
        }

        p.removeFromTop(6);
        micSecLabel_.setBounds(p.removeFromTop(16));
        for (int r = 0; r < 2; ++r)
        {
            auto row = p.removeFromTop(24);
            int bw = (row.getWidth() - 8) / 3;
            for (int c = 0; c < 3; ++c)
            {
                micBtns_[static_cast<size_t>(r * 3 + c)]->setBounds(row.removeFromLeft(bw));
                row.removeFromLeft(4);
            }
            p.removeFromTop(4);
        }

        p.removeFromTop(4);
        matSecLabel_.setBounds(p.removeFromTop(16));
        {
            auto row = p.removeFromTop(24);
            int hw = (row.getWidth() - 4) / 2;
            wallBtn_.setBounds(row.removeFromLeft(hw));
            row.removeFromLeft(4);
            floorBtn_.setBounds(row);
        }
        p.removeFromTop(4);
        {
            auto row = p.removeFromTop(24);
            int hw = (row.getWidth() - 4) / 2;
            ceilBtn_.setBounds(row.removeFromLeft(hw));
            row.removeFromLeft(4);
            shapeBtn_.setBounds(row);
        }

        p.removeFromTop(8);
        {
            auto row = p.removeFromTop(22);
            clutterLabel_.setBounds(row.removeFromLeft(70));
            clutterSlider_.setBounds(row);
        }
        p.removeFromTop(4);
        {
            auto row = p.removeFromTop(22);
            wetLabel_.setBounds(row.removeFromLeft(70));
            wetSlider_.setBounds(row);
        }

        p.removeFromTop(8);
        hintLabel_.setBounds(p.removeFromBottom(36));
    }

private:
    static juce::String matName(int idx)
    {
        static const char* kNames[6] = {
            u8"\u74F7\u7816", u8"\u6DF7\u51DD\u571F", u8"\u77F3\u818F\u677F",
            u8"\u6728\u677F", u8"\u5438\u97F3\u68C9", u8"\u5730\u6BEF\u5E18"
        };
        return juce::String::fromUTF8(kNames[juce::jlimit(0, 5, idx)]);
    }

    static juce::String ceilName(int idx)
    {
        static const char* kNames[4] = {
            u8"\u5E73\u9876", u8"\u4EBA\u5B57\u9876", u8"\u5355\u5761\u9876", u8"\u5706\u62F1\u9876"
        };
        return juce::String::fromUTF8(kNames[juce::jlimit(0, 3, idx)]);
    }

    static juce::String micName(int idx)
    {
        static const char* kNames[6] = { "Binaural", "ORTF", "AB", "XY", "MS", "Mono" };
        return kNames[juce::jlimit(0, 5, idx)];
    }

    void applyPreset(int idx)
    {
        static const Preset kPresets[6] = {
            { "bath",   2.4f,  2.8f, 2.5f, 0, 0, 0, 0, 0.08f, 0.65f },
            { "bed",    4.0f,  4.8f, 2.8f, 2, 3, 2, 0, 0.38f, 0.45f },
            { "living", 6.0f,  8.2f, 3.0f, 2, 3, 2, 0, 0.32f, 0.50f },
            { "hall",   2.2f, 18.0f, 2.9f, 1, 0, 2, 0, 0.05f, 0.62f },
            { "stair",  3.2f,  5.2f, 9.5f, 1, 1, 1, 2, 0.12f, 0.72f },
            { "fact",  18.0f, 24.0f, 9.0f, 1, 1, 1, 1, 0.06f, 0.78f }
        };
        const auto& pr = kPresets[juce::jlimit(0, 5, idx)];
        activePreset_ = idx;
        params_.width = pr.w;
        params_.depth = pr.d;
        params_.height = pr.h;
        params_.srcX = pr.w * 0.5f;
        params_.srcZ = pr.d * 0.28f;
        params_.srcY = std::min(1.5f, pr.h - 0.5f);
        params_.micX = pr.w * 0.5f;
        params_.micZ = pr.d * 0.72f;
        params_.micY = std::min(1.5f, pr.h - 0.5f);
        params_.srcWidth = juce::jlimit(0.4f, 6.0f, pr.w * 0.42f);
        params_.wallMat = pr.wallMat;
        params_.floorMat = pr.floorMat;
        params_.ceilMat = pr.ceilMat;
        params_.ceilShape = pr.ceilShape;
        params_.clutter = pr.clutter;
        params_.wet = pr.wet;

        widthSlider_.setValue(params_.srcWidth, juce::dontSendNotification);
        clutterSlider_.setValue(params_.clutter * 100.0f, juce::dontSendNotification);
        wetSlider_.setValue(params_.wet * 100.0f, juce::dontSendNotification);
        syncState();
    }

    void syncState()
    {
        // Lightweight UI-only Eyring estimate (no DSP audio engine on PC)
        static constexpr float kAlphaL[6] = { 0.015f, 0.020f, 0.100f, 0.150f, 0.320f, 0.180f };
        static constexpr float kAlphaH[6] = { 0.025f, 0.045f, 0.080f, 0.120f, 0.860f, 0.580f };
        const float W = params_.width, D = params_.depth, H = params_.height;
        const int pc = juce::jlimit(3, 16, static_cast<int>(polyPts_.size()));
        params_.polyCount = pc;
        float area2 = 0.0f, perim = 0.0f;
        for (int i = 0; i < pc; ++i)
        {
            const int j = (i + 1) % pc;
            const auto& a = polyPts_[static_cast<size_t>(i)];
            const auto& b = polyPts_[static_cast<size_t>(j)];
            params_.polyX[i] = a.x;
            params_.polyZ[i] = a.y;
            area2 += (a.x * W) * (b.y * D) - (b.x * W) * (a.y * D);
            perim += std::hypot((b.x - a.x) * W, (b.y - a.y) * D);
        }
        const float areaFloor = juce::jmax(1.0f, std::fabs(area2) * 0.5f);
        const float cVol = (params_.ceilShape == 0) ? 1.0f : (params_.ceilShape == 1 ? 1.25f : (params_.ceilShape == 2 ? 1.15f : 1.32f));
        const float V = areaFloor * H * cVol;
        const float aw = juce::jmax(4.0f, perim) * H, af = areaFloor, ac = areaFloor * ((params_.ceilShape == 0) ? 1.0f : 1.18f);
        const float S = aw + af + ac;
        const int wm = juce::jlimit(0, 5, params_.wallMat), fm = juce::jlimit(0, 5, params_.floorMat), cm = juce::jlimit(0, 5, params_.ceilMat);
        const float aL = juce::jlimit(0.015f, 0.92f, (aw * kAlphaL[wm] + af * kAlphaL[fm] + ac * kAlphaL[cm]) / S + params_.clutter * 0.16f);
        const float aH = juce::jlimit(0.020f, 0.96f, (aw * kAlphaH[wm] + af * kAlphaH[fm] + ac * kAlphaH[cm]) / S + params_.clutter * 0.34f);
        const float rtL = juce::jlimit(0.08f, 12.0f, 0.161f * V / (-S * std::log(1.0f - aL)));
        const float rtH = juce::jlimit(0.06f, 10.0f, 0.161f * V / (-S * std::log(1.0f - aH)));
        const float dMin = juce::jmin(params_.srcX, W - params_.srcX, params_.srcZ, D - params_.srcZ);
        const float erMs = (std::hypot(params_.srcX - params_.micX, params_.srcZ - params_.micZ) + dMin * 0.5f) / 343.0f * 1000.0f;

        metricsLabel_.setText(
            juce::String(W, 1) + "x" + juce::String(D, 1) + "x" + juce::String(H, 1) + "m"
            + " | " + juce::String(V, 0) + "m3"
            + " | RT60 " + juce::String(rtL, 2) + "/" + juce::String(rtH, 2) + "s"
            + " | ER ~" + juce::String(erMs, 1) + "ms",
            juce::dontSendNotification);

        wallBtn_.setButtonText(juce::String::fromUTF8(u8"\u5899: ") + matName(params_.wallMat));
        floorBtn_.setButtonText(juce::String::fromUTF8(u8"\u5730: ") + matName(params_.floorMat));
        ceilBtn_.setButtonText(juce::String::fromUTF8(u8"\u9876: ") + matName(params_.ceilMat));
        shapeBtn_.setButtonText(juce::String::fromUTF8(u8"\u5F62: ") + ceilName(params_.ceilShape));

        const juce::Colour activeBg(0xff0284c7);
        const juce::Colour idleBg(0xff1e293b);

        for (int i = 0; i < static_cast<int>(presetBtns_.size()); ++i)
            presetBtns_[static_cast<size_t>(i)]->setColour(juce::TextButton::buttonColourId, i == activePreset_ ? activeBg : idleBg);

        srcMonoBtn_.setColour(juce::TextButton::buttonColourId, params_.sourceMode == 0 ? activeBg : idleBg);
        srcStereoBtn_.setColour(juce::TextButton::buttonColourId, params_.sourceMode == 1 ? activeBg : idleBg);
        widthLabel_.setEnabled(params_.sourceMode == 1);
        widthSlider_.setEnabled(params_.sourceMode == 1);

        for (int i = 0; i < static_cast<int>(micBtns_.size()); ++i)
            micBtns_[static_cast<size_t>(i)]->setColour(juce::TextButton::buttonColourId, i == params_.micMode ? activeBg : idleBg);

        if (onSendParams) onSendParams(params_);
        if (canvas_) canvas_->repaint();
    }

    class BlueprintCanvas : public juce::Component, private juce::Timer
    {
    public:
        explicit BlueprintCanvas(SandboxReverbPanel& owner) : owner_(owner)
        {
            startTimerHz(30);
        }
        ~BlueprintCanvas() override { stopTimer(); }

        void reseedClutter() { lastClutterCount_ = -1; }

        void pushAudioEnergy(float envL, float envR)
        {
            const auto& p = owner_.params_;
            const float roomSpan = juce::jmax(p.width, p.depth);
            const float maxDist = juce::jlimit(6.0f, 36.0f, roomSpan * 2.35f);
            auto toIntensity = [](float peak) -> float {
                if (peak < 0.008f) return 0.0f; // below -42 dBFS: silent
                const float db = 20.0f * std::log10(peak);
                return juce::jlimit(0.08f, 1.0f, (db + 42.0f) / 42.0f);
            };
            const float iL = (p.sourceMode == 1) ? toIntensity(envL) : toIntensity(juce::jmax(envL, envR));
            const float iR = (p.sourceMode == 1) ? toIntensity(envR) : 0.0f;

            if (iL > 0.0f && ((iL > prevIL_ * 1.25f + 0.08f) || coolL_ <= 0))
            {
                if (pulses_.size() < 28) pulses_.push_back({ 0.0f, iL, false, maxDist });
                coolL_ = (iL > 0.65f) ? 3 : 5;
            }
            if (iR > 0.0f && ((iR > prevIR_ * 1.25f + 0.08f) || coolR_ <= 0))
            {
                if (pulses_.size() < 28) pulses_.push_back({ 0.0f, iR, true, maxDist });
                coolR_ = (iR > 0.65f) ? 3 : 5;
            }
            prevIL_ = iL;
            prevIR_ = iR;
            if (coolL_ > 0) --coolL_;
            if (coolR_ > 0) --coolR_;
        }

        void timerCallback() override
        {
            if (!isShowing() || pulses_.empty()) return;
            const float step = 0.28f; // meters per 30Hz tick (~8.4 m/s visual speed)
            for (auto& pl : pulses_) pl.dist += step;
            pulses_.erase(
                std::remove_if(pulses_.begin(), pulses_.end(),
                               [](const RayPulse& pl) { return pl.dist > pl.maxDist * 1.15f; }),
                pulses_.end());
            repaint();
        }

        void paint(juce::Graphics& g) override
        {
            const auto& p = owner_.params_;
            const float w = static_cast<float>(getWidth());
            const float h = static_cast<float>(getHeight());
            g.fillAll(juce::Colour(0xff0b0f14));

            // Engineering grid
            g.setColour(juce::Colour(0xff132030));
            const float step = juce::jmax(24.0f, juce::jmin(w, h) / 14.0f);
            for (float gx = 0.0f; gx < w; gx += step) g.drawVerticalLine(static_cast<int>(gx), 0.0f, h);
            for (float gy = 0.0f; gy < h; gy += step) g.drawHorizontalLine(static_cast<int>(gy), 0.0f, w);

            computeTransform(w, h);

            // Room interior tint
            static const juce::uint32 kTints[6] = { 0xff102838, 0xff161e29, 0xff132234, 0xff241b14, 0xff14241e, 0xff211926 };
            g.setColour(juce::Colour(kTints[juce::jlimit(0, 5, p.wallMat)]));
            juce::Path roomPoly;
            if (owner_.polyPts_.size() >= 3) {
                for (size_t i = 0; i < owner_.polyPts_.size(); ++i) {
                    const auto& pt = owner_.polyPts_[i];
                    const float px = roomRect_.getX() + pt.x * roomRect_.getWidth();
                    const float pz = roomRect_.getY() + pt.y * roomRect_.getHeight();
                    if (i == 0) roomPoly.startNewSubPath(px, pz); else roomPoly.lineTo(px, pz);
                }
                roomPoly.closeSubPath();
                g.fillPath(roomPoly);
            } else { g.fillRect(roomRect_); }

            // Randomized organic clutter obstacles (also act as real ray scatterers!)
            rebuildClutterIfNeeded();
            for (const auto& ob : clutterItems_)
            {
                const float ox = wx(ob.x * p.width);
                const float oz = wz(ob.z * p.depth);
                const float rr = juce::jmax(4.0f, ob.rM * scale_);
                g.setColour(juce::Colour(0x4d475569));
                g.fillEllipse(ox - rr, oz - rr, rr * 2.0f, rr * 2.0f);
                g.setColour(juce::Colour(0x6694a3b8));
                g.drawEllipse(ox - rr, oz - rr, rr * 2.0f, rr * 2.0f, 1.0f);
            }

            // Room blueprint border
            g.setColour(juce::Colour(0xff38bdf8));
            if (owner_.polyPts_.size() >= 3) {
                g.strokePath(roomPoly, juce::PathStrokeType(2.2f));
                for (const auto& pt : owner_.polyPts_) {
                    const float px = roomRect_.getX() + pt.x * roomRect_.getWidth();
                    const float pz = roomRect_.getY() + pt.y * roomRect_.getHeight();
                    g.fillEllipse(px - 5.0f, pz - 5.0f, 10.0f, 10.0f);
                }
            } else { g.drawRect(roomRect_, 2.2f); }

            // Emitters & 1st-order dashed specular reflections
            const float mx = wx(p.micX);
            const float mz = wz(p.micZ);
            struct Em { float x, z; const char* tag; bool isR; };
            std::vector<Em> ems;
            if (p.sourceMode == 1)
            {
                const float hw = p.srcWidth * 0.5f;
                ems.push_back({ juce::jlimit(0.2f, p.width - 0.2f, p.srcX - hw), p.srcZ, "L", false });
                ems.push_back({ juce::jlimit(0.2f, p.width - 0.2f, p.srcX + hw), p.srcZ, "R", true });
            }
            else
            {
                ems.push_back({ p.srcX, p.srcZ, "S", false });
            }

            for (const auto& em : ems)
            {
                const float sx = wx(em.x);
                const float sz = wz(em.z);
                g.setColour(juce::Colour(0x55e2e8f0));
                g.drawLine(sx, sz, mx, mz, 1.1f);

                // Source directional emission fan + rotation handle
                {
                    const float dirAng = std::atan2(std::cos(p.srcYaw), std::sin(p.srcYaw));
                    drawSector(g, sx, sz, dirAng, juce::degreesToRadians(52.0f), 46.0f,
                               juce::Colour(em.isR ? 0xfffb7185 : 0xfff59e0b), 0.24f);
                    if (!em.isR)
                    {
                        const float hx = sx + std::cos(dirAng) * 46.0f;
                        const float hz = sz + std::sin(dirAng) * 46.0f;
                        g.setColour(juce::Colour(0xfff59e0b));
                        g.fillEllipse(hx - 5.5f, hz - 5.5f, 11.0f, 11.0f);
                        g.setColour(juce::Colour(0xff0b0f14));
                        g.fillEllipse(hx - 2.2f, hz - 2.2f, 4.4f, 4.4f);
                    }
                }
                g.setColour(juce::Colour(em.isR ? 0xfffb7185 : 0xfff59e0b));
                g.fillEllipse(sx - 11.0f, sz - 11.0f, 22.0f, 22.0f);
                g.setColour(juce::Colour(0xff0b0f14));
                g.setFont(juce::Font(juce::FontOptions(12.0f, juce::Font::bold)));
                g.drawText(em.tag, static_cast<int>(sx - 11), static_cast<int>(sz - 11), 22, 22, juce::Justification::centred);
            }

            // Real-time animated ray dots with fading tails bouncing off polygon walls
            drawAnimatedRays(g, ems);

            // Mic pickup pattern sectors (accurate per micMode) + rotation handle
            drawMicPattern(g, mx, mz, p.micYaw, p.micMode);

            // Mic pin
            g.setColour(juce::Colour(0xff10b981));
            g.fillEllipse(mx - 12.0f, mz - 12.0f, 24.0f, 24.0f);
            g.setColour(juce::Colour(0xff0b0f14));
            g.setFont(juce::Font(juce::FontOptions(12.0f, juce::Font::bold)));
            g.drawText("M", static_cast<int>(mx - 12), static_cast<int>(mz - 12), 24, 24, juce::Justification::centred);

            // Resize handle (diagonal grip + live WxD badge while dragging)
            {
                const float rx = roomRect_.getRight(), ry = roomRect_.getBottom();
                g.setColour(dragMode_ == 3 ? juce::Colour(0xff7dd3fc) : juce::Colour(0xff38bdf8));
                g.fillRoundedRectangle(rx - 9.0f, ry - 9.0f, 18.0f, 18.0f, 4.0f);
                g.setColour(juce::Colour(0xff0b0f14));
                g.drawLine(rx - 3.5f, ry + 4.5f, rx + 4.5f, ry - 3.5f, 1.8f);
                g.drawLine(rx + 0.5f, ry + 4.5f, rx + 4.5f, ry + 0.5f, 1.8f);
                if (dragMode_ == 3)
                {
                    const juce::String szTxt = juce::String(p.width, 1) + " x " + juce::String(p.depth, 1) + " m";
                    g.setColour(juce::Colour(0xe60f172a));
                    g.fillRoundedRectangle(rx + 12.0f, ry - 12.0f, 92.0f, 24.0f, 5.0f);
                    g.setColour(juce::Colour(0xff38bdf8));
                    g.drawRoundedRectangle(rx + 12.0f, ry - 12.0f, 92.0f, 24.0f, 5.0f, 1.2f);
                    g.setColour(juce::Colour(0xffe2e8f0));
                    g.setFont(juce::Font(juce::FontOptions(11.5f, juce::Font::bold)));
                    g.drawText(szTxt, static_cast<int>(rx + 12), static_cast<int>(ry - 12), 92, 24, juce::Justification::centred);
                }
            }

            // Top-left blueprint header
            g.setColour(juce::Colour(0xff7dd3fc));
            g.setFont(juce::Font(juce::FontOptions(12.5f)));
            g.drawText(juce::String::fromUTF8(u8"2D \u4FEF\u89C6\u84DD\u56FE  ")
                       + juce::String(p.width, 1) + "m x " + juce::String(p.depth, 1) + "m"
                       + juce::String::fromUTF8(u8"  (\u62D6\u52A8 S / M / \u53F3\u4E0B\u89D2\u7F29\u653E)"),
                       14, 10, static_cast<int>(w - 28), 20, juce::Justification::centredLeft);

            const float dist = std::hypot(p.srcX - p.micX, p.srcZ - p.micZ);
            g.setColour(juce::Colour(0xff94a3b8));
            g.setFont(juce::Font(juce::FontOptions(11.0f)));
            g.drawText(juce::String::fromUTF8(u8"\u76F4\u8FBE\u8DDD ") + juce::String(dist, 2) + "m  |  "
                       + micName(p.micMode) + juce::String::fromUTF8(u8"  |  \u5899: ") + matName(p.wallMat),
                       14, 30, static_cast<int>(w - 28), 18, juce::Justification::centredLeft);

            // Bottom-left mini Z cross-section
            drawCrossSection(g, 14.0f, h - 88.0f, juce::jmin(190.0f, w * 0.36f), 74.0f);
        }

        void mouseDown(const juce::MouseEvent& e) override
        {
            const auto& p = owner_.params_;
            const float tx = e.position.x;
            const float ty = e.position.y;

            // Hit test polygon vertices
            int hitVert = -1;
            for (int i = 0; i < static_cast<int>(owner_.polyPts_.size()); ++i)
            {
                const auto& pt = owner_.polyPts_[static_cast<size_t>(i)];
                const float px = roomRect_.getX() + pt.x * roomRect_.getWidth();
                const float pz = roomRect_.getY() + pt.y * roomRect_.getHeight();
                if (std::hypot(tx - px, ty - pz) < 16.0f) { hitVert = i; break; }
            }

            // Right-click on a vertex deletes it (keep minimum triangle)
            if (e.mods.isRightButtonDown() && hitVert >= 0 && owner_.polyPts_.size() > 3)
            {
                owner_.polyPts_.erase(owner_.polyPts_.begin() + hitVert);
                invalidateClutter();
                owner_.syncState();
                return;
            }

            const float srcAng = std::atan2(std::cos(p.srcYaw), std::sin(p.srcYaw));
            const float sBaseX = (p.sourceMode == 1) ? juce::jlimit(0.2f, p.width - 0.2f, p.srcX - p.srcWidth * 0.5f) : p.srcX;
            const float sHx = wx(sBaseX) + std::cos(srcAng) * 46.0f;
            const float sHz = wz(p.srcZ) + std::sin(srcAng) * 46.0f;
            const float micAng = std::atan2(-std::cos(p.micYaw), -std::sin(p.micYaw));
            const float mHx = wx(p.micX) + std::cos(micAng) * 48.0f;
            const float mHz = wz(p.micZ) + std::sin(micAng) * 48.0f;

            const float dSrcHandle = std::hypot(tx - sHx, ty - sHz);
            const float dMicHandle = std::hypot(tx - mHx, ty - mHz);
            const float dCorner = std::hypot(tx - roomRect_.getRight(), ty - roomRect_.getBottom());
            float dSrcL = 1e9f, dSrcR = 1e9f;
            if (p.sourceMode == 1)
            {
                const float hw = p.srcWidth * 0.5f;
                dSrcL = std::hypot(tx - wx(juce::jlimit(0.2f, p.width - 0.2f, p.srcX - hw)), ty - wz(p.srcZ));
                dSrcR = std::hypot(tx - wx(juce::jlimit(0.2f, p.width - 0.2f, p.srcX + hw)), ty - wz(p.srcZ));
            }
            const float dSrc = std::hypot(tx - wx(p.srcX), ty - wz(p.srcZ));
            const float dMic = std::hypot(tx - wx(p.micX), ty - wz(p.micZ));
            if (dSrcHandle < 18.0f) dragMode_ = 5;
            else if (dMicHandle < 18.0f) dragMode_ = 6;
            else if (dCorner < 26.0f)
            {
                dragMode_ = 3;
                resizeStartX_ = e.position.x;
                resizeStartY_ = e.position.y;
                resizeStartW_ = p.width;
                resizeStartD_ = p.depth;
                resizeStartScale_ = juce::jmax(16.0f, scale_);
            }
            else if (p.sourceMode == 1 && (dSrcL < 24.0f || dSrcR < 24.0f)) dragMode_ = (dSrcL <= dSrcR) ? 7 : 8;
            else if (dSrc < 26.0f) dragMode_ = 1;
            else if (dMic < 26.0f) dragMode_ = 2;
            else if (hitVert >= 0) { dragVertex_ = hitVert; dragMode_ = 4; }
            else dragMode_ = 0;
        }

        void mouseDoubleClick(const juce::MouseEvent& e) override
        {
            if (owner_.polyPts_.size() >= 16 || roomRect_.getWidth() < 20.0f || roomRect_.getHeight() < 20.0f) return;
            const float nx = juce::jlimit(-0.45f, 1.45f, (e.position.x - roomRect_.getX()) / roomRect_.getWidth());
            const float nz = juce::jlimit(-0.45f, 1.45f, (e.position.y - roomRect_.getY()) / roomRect_.getHeight());
            int bestEdge = -1;
            float bestDist = 0.14f;
            for (int i = 0; i < static_cast<int>(owner_.polyPts_.size()); ++i)
            {
                const auto& a = owner_.polyPts_[static_cast<size_t>(i)];
                const auto& b = owner_.polyPts_[static_cast<size_t>((i + 1) % owner_.polyPts_.size())];
                const float abx = b.x - a.x, abz = b.y - a.y;
                const float len2 = abx * abx + abz * abz;
                const float t = (len2 > 1e-5f) ? juce::jlimit(0.0f, 1.0f, ((nx - a.x) * abx + (nz - a.y) * abz) / len2) : 0.0f;
                const float d = std::hypot(nx - (a.x + abx * t), nz - (a.y + abz * t));
                if (d < bestDist) { bestDist = d; bestEdge = i; }
            }
            if (bestEdge >= 0)
            {
                owner_.polyPts_.insert(owner_.polyPts_.begin() + bestEdge + 1, { nx, nz });
                invalidateClutter();
                owner_.syncState();
            }
        }

        void mouseDrag(const juce::MouseEvent& e) override
        {
            auto& p = owner_.params_;
            if (dragMode_ == 1)
            {
                p.srcX = juce::jlimit(0.3f, p.width - 0.3f, (e.position.x - roomRect_.getX()) / scale_);
                p.srcZ = juce::jlimit(0.3f, p.depth - 0.3f, (e.position.y - roomRect_.getY()) / scale_);
                owner_.syncState();
            }
            else if (dragMode_ == 7 || dragMode_ == 8)
            {
                const float curX = (e.position.x - roomRect_.getX()) / scale_;
                const float distFromMid = std::fabs(curX - p.srcX);
                p.srcWidth = juce::jlimit(0.2f, juce::jmin(6.0f, p.width - 0.4f), distFromMid * 2.0f);
                p.srcZ = juce::jlimit(0.3f, p.depth - 0.3f, (e.position.y - roomRect_.getY()) / scale_);
                owner_.widthSlider_.setValue(p.srcWidth, juce::dontSendNotification);
                owner_.syncState();
            }
            else if (dragMode_ == 2)
            {
                p.micX = juce::jlimit(0.3f, p.width - 0.3f, (e.position.x - roomRect_.getX()) / scale_);
                p.micZ = juce::jlimit(0.3f, p.depth - 0.3f, (e.position.y - roomRect_.getY()) / scale_);
                owner_.syncState();
            }
            else if (dragMode_ == 3)
            {
                // Proportional scaling keeps S & M visually anchored in the room!
                const float oldW = juce::jmax(0.5f, p.width);
                const float oldD = juce::jmax(0.5f, p.depth);
                const float dxM = (e.position.x - resizeStartX_) / resizeStartScale_;
                const float dyM = (e.position.y - resizeStartY_) / resizeStartScale_;
                const float nw = juce::jlimit(2.0f, 30.0f, resizeStartW_ + dxM);
                const float nd = juce::jlimit(2.0f, 30.0f, resizeStartD_ + dyM);
                const float rx = nw / oldW, rz = nd / oldD;
                p.width = nw;
                p.depth = nd;
                p.srcX = juce::jlimit(0.3f, p.width - 0.3f, p.srcX * rx);
                p.srcZ = juce::jlimit(0.3f, p.depth - 0.3f, p.srcZ * rz);
                p.micX = juce::jlimit(0.3f, p.width - 0.3f, p.micX * rx);
                p.micZ = juce::jlimit(0.3f, p.depth - 0.3f, p.micZ * rz);
                owner_.syncState();
            }
            else if (dragMode_ == 5)
            {
                const float sBaseX = (p.sourceMode == 1) ? juce::jlimit(0.2f, p.width - 0.2f, p.srcX - p.srcWidth * 0.5f) : p.srcX;
                p.srcYaw = std::atan2(e.position.x - wx(sBaseX), e.position.y - wz(p.srcZ));
                owner_.syncState();
            }
            else if (dragMode_ == 6)
            {
                p.micYaw = std::atan2(-(e.position.x - wx(p.micX)), -(e.position.y - wz(p.micZ)));
                owner_.syncState();
            }
            else if (dragMode_ == 4 && dragVertex_ >= 0 && dragVertex_ < static_cast<int>(owner_.polyPts_.size()))
            {
                owner_.polyPts_[static_cast<size_t>(dragVertex_)].x = juce::jlimit(-0.45f, 1.45f, (e.position.x - roomRect_.getX()) / roomRect_.getWidth());
                owner_.polyPts_[static_cast<size_t>(dragVertex_)].y = juce::jlimit(-0.45f, 1.45f, (e.position.y - roomRect_.getY()) / roomRect_.getHeight());
                invalidateClutter();
                owner_.syncState();
            }
        }

        void mouseUp(const juce::MouseEvent&) override { dragMode_ = 0; dragVertex_ = -1; repaint(); }

    private:
        struct ClutterItem { float x, z, rM; };

        bool isPointInsidePolygon(float px, float pz) const
        {
            const int n = static_cast<int>(owner_.polyPts_.size());
            if (n < 3) return px >= 0.0f && px <= 1.0f && pz >= 0.0f && pz <= 1.0f;
            bool inside = false;
            for (int i = 0, j = n - 1; i < n; j = i++)
            {
                const float xi = owner_.polyPts_[static_cast<size_t>(i)].x;
                const float zi = owner_.polyPts_[static_cast<size_t>(i)].y;
                const float xj = owner_.polyPts_[static_cast<size_t>(j)].x;
                const float zj = owner_.polyPts_[static_cast<size_t>(j)].y;
                const bool intersect = ((zi > pz) != (zj > pz))
                    && (px < (xj - xi) * (pz - zi) / ((zj - zi) + 1e-6f) + xi);
                if (intersect) inside = !inside;
            }
            return inside;
        }

        float distToPolygonEdgeMeters(float nx, float nz, float W, float D) const
        {
            const int n = static_cast<int>(owner_.polyPts_.size());
            if (n < 3) return 10.0f;
            const float px = nx * W, pz = nz * D;
            float best = 1e9f;
            for (int i = 0; i < n; ++i)
            {
                const int j = (i + 1) % n;
                const float ax = owner_.polyPts_[static_cast<size_t>(i)].x * W;
                const float az = owner_.polyPts_[static_cast<size_t>(i)].y * D;
                const float bx = owner_.polyPts_[static_cast<size_t>(j)].x * W;
                const float bz = owner_.polyPts_[static_cast<size_t>(j)].y * D;
                const float ex = bx - ax, ez = bz - az;
                const float len2 = ex * ex + ez * ez;
                const float t = (len2 > 1e-5f) ? juce::jlimit(0.0f, 1.0f, ((px - ax) * ex + (pz - az) * ez) / len2) : 0.0f;
                const float d = std::hypot(px - (ax + ex * t), pz - (az + ez * t));
                if (d < best) best = d;
            }
            return best;
        }

        void invalidateClutter() { lastClutterCount_ = -1; }

        void rebuildClutterIfNeeded()
        {
            const auto& p = owner_.params_;
            const int targetCount = (p.clutter > 0.04f) ? juce::jlimit(1, 24, static_cast<int>(p.clutter * 24.0f + 0.5f)) : 0;
            if (targetCount == lastClutterCount_ && std::fabs(p.width - lastClutterW_) < 0.05f && std::fabs(p.depth - lastClutterD_) < 0.05f)
                return;
            lastClutterCount_ = targetCount;
            lastClutterW_ = p.width;
            lastClutterD_ = p.depth;
            clutterItems_.clear();
            if (targetCount == 0) return;

            // Compute actual polygon bounding box so outward alcoves also get clutter
            float minX = 0.0f, maxX = 1.0f, minZ = 0.0f, maxZ = 1.0f;
            if (owner_.polyPts_.size() >= 3)
            {
                minX = maxX = owner_.polyPts_[0].x;
                minZ = maxZ = owner_.polyPts_[0].y;
                for (const auto& pt : owner_.polyPts_)
                {
                    minX = juce::jmin(minX, pt.x); maxX = juce::jmax(maxX, pt.x);
                    minZ = juce::jmin(minZ, pt.y); maxZ = juce::jmax(maxZ, pt.y);
                }
            }

            uint32_t rng = clutterSeed_ ^ static_cast<uint32_t>(targetCount * 2654435761u);
            auto nextF = [&rng]() -> float {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                return static_cast<float>(rng & 0xFFFFFFu) / static_cast<float>(0x1000000u);
            };
            const float minClearM = 0.55f;
            for (int i = 0; i < targetCount * 16 && static_cast<int>(clutterItems_.size()) < targetCount; ++i)
            {
                const float nx = minX + nextF() * (maxX - minX);
                const float nz = minZ + nextF() * (maxZ - minZ);
                const float rM = 0.16f + nextF() * 0.34f;
                if (!isPointInsidePolygon(nx, nz)) continue;
                if (distToPolygonEdgeMeters(nx, nz, p.width, p.depth) < rM + 0.12f) continue;
                const float xm = nx * p.width, zm = nz * p.depth;
                if (std::hypot(xm - p.srcX, zm - p.srcZ) < minClearM + rM) continue;
                if (std::hypot(xm - p.micX, zm - p.micZ) < minClearM + rM) continue;
                clutterItems_.push_back({ nx, nz, rM });
            }
        }

        static void drawSector(juce::Graphics& g, float cx, float cy, float centerAng, float halfSpread,
                               float radius, juce::Colour col, float fillAlpha)
        {
            juce::Path path;
            path.startNewSubPath(cx, cy);
            const int segs = 16;
            for (int i = 0; i <= segs; ++i)
            {
                const float a = centerAng - halfSpread + (2.0f * halfSpread * static_cast<float>(i) / segs);
                path.lineTo(cx + std::cos(a) * radius, cy + std::sin(a) * radius);
            }
            path.closeSubPath();
            g.setColour(col.withAlpha(fillAlpha));
            g.fillPath(path);
            g.setColour(col.withAlpha(juce::jmin(1.0f, fillAlpha * 2.8f)));
            g.strokePath(path, juce::PathStrokeType(1.3f));
        }

        static void drawMicPattern(juce::Graphics& g, float mx, float mz, float micYaw, int mode)
        {
            // micYaw = 0 points upward (-Z)
            const float fwd = std::atan2(-std::cos(micYaw), -std::sin(micYaw));
            const float right = fwd + juce::MathConstants<float>::halfPi;
            const juce::Colour colL(0xff22d3ee); // cyan
            const juce::Colour colR(0xff10b981); // emerald
            const juce::Colour colMid(0xff34d399);
            const float R = 48.0f;

            switch (mode)
            {
                case 0: // Binaural: dual opposing side ear lobes (±90°)
                    drawSector(g, mx, mz, fwd - juce::MathConstants<float>::halfPi, juce::degreesToRadians(52.0f), R * 0.85f, colL, 0.22f);
                    drawSector(g, mx, mz, fwd + juce::MathConstants<float>::halfPi, juce::degreesToRadians(52.0f), R * 0.85f, colR, 0.22f);
                    break;
                case 1: // ORTF: spaced cardioids angled ±55°
                {
                    const float off = 8.0f;
                    drawSector(g, mx - std::cos(right) * off, mz - std::sin(right) * off, fwd - juce::degreesToRadians(55.0f), juce::degreesToRadians(48.0f), R * 0.92f, colL, 0.22f);
                    drawSector(g, mx + std::cos(right) * off, mz + std::sin(right) * off, fwd + juce::degreesToRadians(55.0f), juce::degreesToRadians(48.0f), R * 0.92f, colR, 0.22f);
                    break;
                }
                case 2: // AB: spaced omni circles
                {
                    const float off = 14.0f, orad = 26.0f;
                    g.setColour(colL.withAlpha(0.18f));
                    g.fillEllipse(mx - std::cos(right) * off - orad, mz - std::sin(right) * off - orad, orad * 2.0f, orad * 2.0f);
                    g.setColour(colL.withAlpha(0.65f));
                    g.drawEllipse(mx - std::cos(right) * off - orad, mz - std::sin(right) * off - orad, orad * 2.0f, orad * 2.0f, 1.3f);
                    g.setColour(colR.withAlpha(0.18f));
                    g.fillEllipse(mx + std::cos(right) * off - orad, mz + std::sin(right) * off - orad, orad * 2.0f, orad * 2.0f);
                    g.setColour(colR.withAlpha(0.65f));
                    g.drawEllipse(mx + std::cos(right) * off - orad, mz + std::sin(right) * off - orad, orad * 2.0f, orad * 2.0f, 1.3f);
                    break;
                }
                case 3: // XY: crossed coincident cardioids (±45°, 90° crossed!)
                    drawSector(g, mx, mz, fwd - juce::degreesToRadians(45.0f), juce::degreesToRadians(46.0f), R, colL, 0.24f);
                    drawSector(g, mx, mz, fwd + juce::degreesToRadians(45.0f), juce::degreesToRadians(46.0f), R, colR, 0.24f);
                    break;
                case 4: // MS: forward cardioid Mid + side figure-8 lobes
                    drawSector(g, mx, mz, fwd, juce::degreesToRadians(52.0f), R, colMid, 0.24f);
                    drawSector(g, mx, mz, fwd - juce::MathConstants<float>::halfPi, juce::degreesToRadians(34.0f), R * 0.78f, colL, 0.19f);
                    drawSector(g, mx, mz, fwd + juce::MathConstants<float>::halfPi, juce::degreesToRadians(34.0f), R * 0.78f, colR, 0.19f);
                    break;
                default: // Mono: single forward cardioid
                    drawSector(g, mx, mz, fwd, juce::degreesToRadians(58.0f), R, colMid, 0.26f);
                    break;
            }

            // Forward rotation handle dot
            const float hx = mx + std::cos(fwd) * R;
            const float hz = mz + std::sin(fwd) * R;
            g.setColour(colMid);
            g.fillEllipse(hx - 5.5f, hz - 5.5f, 11.0f, 11.0f);
            g.setColour(juce::Colour(0xff0b0f14));
            g.fillEllipse(hx - 2.2f, hz - 2.2f, 4.4f, 4.4f);
        }

        template <typename EmVec>
        void drawAnimatedRays(juce::Graphics& g, const EmVec& ems)
        {
            if (pulses_.empty()) return;
            const auto& p = owner_.params_;
            const int nPoly = static_cast<int>(owner_.polyPts_.size());
            if (nPoly < 3 || roomRect_.getWidth() < 10.0f || roomRect_.getHeight() < 10.0f) return;

            const float W = p.width, D = p.depth;
            const float roomSpan = juce::jmax(W, D);
            const float baseTail = juce::jlimit(1.2f, 5.2f, roomSpan * 0.42f);

            for (const auto& pl : pulses_)
            {
                const int emIdx = (pl.isR && ems.size() > 1) ? 1 : 0;
                if (emIdx >= static_cast<int>(ems.size())) continue;
                const auto& em = ems[static_cast<size_t>(emIdx)];

                const float inten = pl.intensity; // 0.08..1.0 from real audio volume
                const int numRays = (inten > 0.65f) ? 12 : ((inten > 0.35f) ? 8 : 5);
                const float tailLen = baseTail * (0.55f + 0.65f * inten);
                const float sHead = pl.dist;
                const float sTail = sHead - tailLen;

                // Loudness -> color depth: quiet=pale soft, loud=deep vivid saturated
                const juce::Colour paleDir = em.isR ? juce::Colour(0xfffecdd3) : juce::Colour(0xfffef08a);
                const juce::Colour deepDir = em.isR ? juce::Colour(0xffe11d48) : juce::Colour(0xffd97706);
                const juce::Colour dirCol = paleDir.interpolatedWith(deepDir, inten);
                const juce::Colour refCol = juce::Colour(0xffbae6fd).interpolatedWith(juce::Colour(0xff0284c7), inten);
                const float alphaGain = 0.30f + 0.70f * inten;

                for (int r = 0; r < numRays; ++r)
                {
                    const float baseAim = std::atan2(std::cos(p.srcYaw), std::sin(p.srcYaw));
                    const float spread = juce::degreesToRadians(52.0f);
                    const float frac = (numRays > 1) ? (static_cast<float>(r) / static_cast<float>(numRays - 1) - 0.5f) : 0.0f;
                    const float angle = (r % 4 == 0)
                        ? baseAim + frac * juce::MathConstants<float>::twoPi
                        : baseAim + frac * spread * 2.0f;
                    float ox = em.x, oz = em.z;
                    float dx = std::cos(angle), dz = std::sin(angle);
                    float distSoFar = 0.0f;
                    const int maxBounces = (inten > 0.45f) ? 3 : 2;

                    for (int bounce = 0; bounce < maxBounces && distSoFar < pl.maxDist; ++bounce)
                    {
                        float bestT = 1e9f;
                        float hitNx = 0.0f, hitNz = 0.0f;
                        for (int i = 0; i < nPoly; ++i)
                        {
                            const int j = (i + 1) % nPoly;
                            const float ax = owner_.polyPts_[static_cast<size_t>(i)].x * W;
                            const float az = owner_.polyPts_[static_cast<size_t>(i)].y * D;
                            const float bx = owner_.polyPts_[static_cast<size_t>(j)].x * W;
                            const float bz = owner_.polyPts_[static_cast<size_t>(j)].y * D;
                            const float ex = bx - ax, ez = bz - az;
                            const float denom = dx * ez - dz * ex;
                            if (std::fabs(denom) < 1e-5f) continue;
                            const float qx = ax - ox, qz = az - oz;
                            const float t = (qx * ez - qz * ex) / denom;
                            const float u = (qx * dz - qz * dx) / denom;
                            if (t > 1e-3f && t < bestT && u >= 0.0f && u <= 1.0f)
                            {
                                bestT = t;
                                const float elen = std::hypot(ex, ez);
                                if (elen > 1e-5f) { hitNx = -ez / elen; hitNz = ex / elen; }
                            }
                        }
                        // Check ray-circle intersections with clutter obstacles
                        bool hitClutter = false;
                        for (const auto& ob : clutterItems_)
                        {
                            const float cx = ob.x * W;
                            const float cz = ob.z * D;
                            const float rad = ob.rM;
                            const float lx = ox - cx;
                            const float lz = oz - cz;
                            const float b = lx * dx + lz * dz;
                            const float c = lx * lx + lz * lz - rad * rad;
                            const float disc = b * b - c;
                            if (disc <= 0.0f) continue;
                            const float t = -b - std::sqrt(disc);
                            if (t > 1e-3f && t < bestT)
                            {
                                bestT = t;
                                const float hx = ox + dx * t;
                                const float hz = oz + dz * t;
                                const float inv = 1.0f / juce::jmax(1e-4f, std::hypot(hx - cx, hz - cz));
                                hitNx = (hx - cx) * inv;
                                hitNz = (hz - cz) * inv;
                                hitClutter = true;
                            }
                        }
                        if (bestT > 1e8f) break;

                        const float nx = ox + dx * bestT;
                        const float nz = oz + dz * bestT;
                        const float d0 = distSoFar;
                        const float d1 = distSoFar + bestT;

                        if (bounce < maxBounces - 1 && sHead >= d1 && sHead <= d1 + tailLen * 0.45f)
                        {
                            const float k = (sHead - d1) / (tailLen * 0.45f);
                            const float rad = (2.5f + 2.0f * inten) + k * (7.0f + 7.0f * inten);
                            g.setColour(refCol.withAlpha((1.0f - k) * 0.72f * alphaGain));
                            g.drawEllipse(wx(nx) - rad, wz(nz) - rad, rad * 2.0f, rad * 2.0f, 1.0f + 0.9f * inten);
                        }

                        const float ov0 = juce::jmax(d0, sTail);
                        const float ov1 = juce::jmin(d1, sHead);
                        if (ov1 > ov0 && bestT > 1e-4f)
                        {
                            const juce::Colour baseCol = (bounce == 0) ? dirCol : refCol;
                            const int steps = 5;
                            for (int st = 0; st < steps; ++st)
                            {
                                const float sa = ov0 + (ov1 - ov0) * (static_cast<float>(st) / steps);
                                const float sb = ov0 + (ov1 - ov0) * (static_cast<float>(st + 1) / steps);
                                const float fa = (sa - d0) / bestT;
                                const float fb = (sb - d0) / bestT;
                                const float life = juce::jlimit(0.0f, 1.0f, (sb - sTail) / tailLen);
                                const float bounceAtt = (bounce == 0) ? 1.0f : (bounce == 1 ? 0.78f : 0.50f);
                                g.setColour(baseCol.withAlpha(life * life * bounceAtt * 0.90f * alphaGain));
                                g.drawLine(wx(ox + (nx - ox) * fa), wz(oz + (nz - oz) * fa),
                                           wx(ox + (nx - ox) * fb), wz(oz + (nz - oz) * fb),
                                           (0.8f + 0.9f * inten) + life * (1.2f + 1.4f * inten));
                            }
                        }

                        if (sHead >= d0 && sHead <= d1 && bestT > 1e-4f)
                        {
                            const float fh = (sHead - d0) / bestT;
                            const float hx = wx(ox + (nx - ox) * fh);
                            const float hz = wz(oz + (nz - oz) * fh);
                            const juce::Colour headCol = (bounce == 0) ? dirCol : refCol;
                            const float bounceAtt = (bounce == 0) ? 1.0f : (bounce == 1 ? 0.84f : 0.56f);
                            const float haloR = 4.0f + 5.5f * inten;
                            const float coreR = 1.6f + 2.0f * inten;
                            g.setColour(headCol.withAlpha(0.42f * bounceAtt * alphaGain));
                            g.fillEllipse(hx - haloR, hz - haloR, haloR * 2.0f, haloR * 2.0f);
                            g.setColour(headCol.interpolatedWith(juce::Colours::white, 0.35f + 0.35f * (1.0f - inten)).withAlpha(0.95f * bounceAtt * alphaGain));
                            g.fillEllipse(hx - coreR, hz - coreR, coreR * 2.0f, coreR * 2.0f);
                        }

                        const float dot = dx * hitNx + dz * hitNz;
                        if (dot > 0.0f) { hitNx = -hitNx; hitNz = -hitNz; }
                        const float ndot = dx * hitNx + dz * hitNz;
                        dx = dx - 2.0f * ndot * hitNx;
                        dz = dz - 2.0f * ndot * hitNz;
                        if (hitClutter)
                        {
                            // Subtle organic diffusion scatter on furniture/clutter hit
                            const float jitter = (((r * 37 + bounce * 19) % 11) - 5) * 0.065f;
                            const float cj = std::cos(jitter), sj = std::sin(jitter);
                            const float tx = dx * cj - dz * sj;
                            const float tz = dx * sj + dz * cj;
                            dx = tx; dz = tz;
                        }
                        ox = nx + hitNx * 1e-3f;
                        oz = nz + hitNz * 1e-3f;
                        distSoFar = d1;
                    }
                }
            }
        }

        void computeTransform(float w, float h)
        {
            const auto& p = owner_.params_;
            const float padL = w * 0.14f, padR = w * 0.14f, padT = 74.0f, padB = 112.0f;
            const float availW = juce::jmax(80.0f, w - padL - padR);
            const float availH = juce::jmax(80.0f, h - padT - padB);
            scale_ = juce::jmin(availW / p.width, availH / p.depth);
            const float rw = p.width * scale_;
            const float rd = p.depth * scale_;
            roomRect_.setBounds(padL + (availW - rw) * 0.5f, padT + (availH - rd) * 0.5f, rw, rd);
        }

        float wx(float x) const { return roomRect_.getX() + x * scale_; }
        float wz(float z) const { return roomRect_.getY() + z * scale_; }

        bool intersectWall(float ix, float iz, float mx, float mz, float& hx, float& hz) const
        {
            const auto& p = owner_.params_;
            const float dx = mx - ix, dz = mz - iz;
            if (ix < 0.0f && dx > 0.001f) { hx = 0.0f; hz = juce::jlimit(0.0f, p.depth, iz + dz * (-ix / dx)); return true; }
            if (ix > p.width && dx < -0.001f) { hx = p.width; hz = juce::jlimit(0.0f, p.depth, iz + dz * ((p.width - ix) / dx)); return true; }
            if (iz < 0.0f && dz > 0.001f) { hx = juce::jlimit(0.0f, p.width, ix + dx * (-iz / dz)); hz = 0.0f; return true; }
            if (iz > p.depth && dz < -0.001f) { hx = juce::jlimit(0.0f, p.width, ix + dx * ((p.depth - iz) / dz)); hz = p.depth; return true; }
            return false;
        }

        void drawCrossSection(juce::Graphics& g, float x, float y, float pw, float ph) const
        {
            const auto& p = owner_.params_;
            g.setColour(juce::Colour(0xdd0f172a));
            g.fillRect(x, y, pw, ph);
            g.setColour(juce::Colour(0xff475569));
            g.drawRect(x, y, pw, ph, 1.0f);

            const float ix = x + 10.0f, iw = pw - 20.0f;
            const float baseY = y + ph - 18.0f, wallTopY = y + 22.0f, peakY = y + 10.0f;
            juce::Path path;
            path.startNewSubPath(ix, baseY);
            if (p.ceilShape == 0) { path.lineTo(ix, wallTopY); path.lineTo(ix + iw, wallTopY); }
            else if (p.ceilShape == 1) { path.lineTo(ix, wallTopY + 4); path.lineTo(ix + iw * 0.5f, peakY); path.lineTo(ix + iw, wallTopY + 4); }
            else if (p.ceilShape == 2) { path.lineTo(ix, peakY); path.lineTo(ix + iw, wallTopY + 8); }
            else { path.lineTo(ix, wallTopY + 8); path.quadraticTo(ix + iw * 0.5f, peakY - 5, ix + iw, wallTopY + 8); }
            path.lineTo(ix + iw, baseY);
            path.closeSubPath();
            g.setColour(juce::Colour(0xff38bdf8));
            g.strokePath(path, juce::PathStrokeType(1.5f));

            const float sy = baseY - juce::jlimit(0.1f, 0.85f, p.srcY / p.height) * (baseY - wallTopY);
            const float my = baseY - juce::jlimit(0.1f, 0.85f, p.micY / p.height) * (baseY - wallTopY);
            g.setColour(juce::Colour(0xfff59e0b));
            g.fillEllipse(ix + juce::jlimit(0.08f, 0.92f, p.srcZ / p.depth) * iw - 3.0f, sy - 3.0f, 6.0f, 6.0f);
            g.setColour(juce::Colour(0xff10b981));
            g.fillEllipse(ix + juce::jlimit(0.08f, 0.92f, p.micZ / p.depth) * iw - 3.0f, my - 3.0f, 6.0f, 6.0f);

            g.setColour(juce::Colour(0xffcbd5e1));
            g.setFont(juce::Font(juce::FontOptions(10.0f)));
            g.drawText(juce::String::fromUTF8(u8"Z \u5256\u9762 ") + juce::String(p.height, 1) + "m " + ceilName(p.ceilShape),
                       static_cast<int>(x + 6), static_cast<int>(y + ph - 16), static_cast<int>(pw - 12), 14, juce::Justification::centredLeft);
        }

        SandboxReverbPanel& owner_;
        juce::Rectangle<float> roomRect_;
        float scale_ = 1.0f;
        int dragMode_ = 0;
        float resizeStartX_ = 0.0f, resizeStartY_ = 0.0f;
        float resizeStartW_ = 5.5f, resizeStartD_ = 7.0f;
        float resizeStartScale_ = 32.0f;
        struct RayPulse { float dist; float intensity; bool isR; float maxDist; };
        std::vector<RayPulse> pulses_;
        float prevIL_ = 0.0f, prevIR_ = 0.0f;
        int coolL_ = 0, coolR_ = 0;
        std::vector<ClutterItem> clutterItems_;
        int lastClutterCount_ = -1;
        float lastClutterW_ = -1.0f, lastClutterD_ = -1.0f;
        uint32_t clutterSeed_ = 0xA341316Cu;
        int dragVertex_ = -1;
    };

    SandboxUiParams params_{};
    std::vector<juce::Point<float>> polyPts_{ {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f} };
    int activePreset_ = 2;

    std::unique_ptr<BlueprintCanvas> canvas_;
    juce::Rectangle<int> sidePanelBounds_;

    juce::Label metricsLabel_;
    juce::Label presetSecLabel_, srcSecLabel_, micSecLabel_, matSecLabel_;
    std::vector<std::unique_ptr<juce::TextButton>> presetBtns_;
    juce::TextButton srcMonoBtn_, srcStereoBtn_;
    juce::Label widthLabel_;
    juce::Slider widthSlider_;
    std::vector<std::unique_ptr<juce::TextButton>> micBtns_;
    juce::TextButton wallBtn_, floorBtn_, ceilBtn_, shapeBtn_;
    juce::Label clutterLabel_, wetLabel_, hintLabel_;
    juce::Slider clutterSlider_, wetSlider_;
};
