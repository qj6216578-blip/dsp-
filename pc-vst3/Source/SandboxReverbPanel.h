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
    int qualityMode = 1; // Ultra-only (4096x10 GPU; ECO removed)
    uint8_t wallMats[16] = { 2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2 };
    int openingCount = 0;
    uint8_t openingWall[8]{};
    uint8_t openingType[8]{};    // 0=window, 1=sliding glass door, 2=open doorway
    uint8_t openingCurtain[8]{}; // 0=none, 1=half, 2=closed
    float openingT0[8]{};
    float openingT1[8]{};
    float openingOpen[8]{};
    int obsCount = 0;
    uint8_t obsShape[12]{};      // 0=circle, 1=rect, 2=triangle
    uint8_t obsMat[12]{};        // low bits: mat 0..6; 0x40=hasClutter; 0x80=isCeil
    float obsX[12]{};
    float obsZ[12]{};
    float obsRx[12]{};
    float obsRz[12]{};
    float obsAngle[12]{};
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
    std::function<void(int)> onPresetChanged;
    int getActivePreset() const { return activePreset_; }
    void pushAudioEnergy(float envL, float envR) { if (canvas_) canvas_->pushAudioEnergy(envL, envR); }

    void applyRemoteParams(const SandboxUiParams& sp, int presetIdx = -1)
    {
        params_.width = juce::jlimit(2.0f, 80.0f, sp.width);
        params_.depth = juce::jlimit(2.0f, 80.0f, sp.depth);
        params_.height = juce::jlimit(2.0f, 15.0f, sp.height);
        params_.srcX = juce::jlimit(0.25f, params_.width - 0.25f, sp.srcX);
        params_.srcZ = juce::jlimit(0.25f, params_.depth - 0.25f, sp.srcZ);
        params_.srcY = juce::jlimit(0.3f, params_.height - 0.25f, sp.srcY);
        params_.srcWidth = juce::jlimit(0.2f, 6.0f, sp.srcWidth);
        params_.micX = juce::jlimit(0.25f, params_.width - 0.25f, sp.micX);
        params_.micZ = juce::jlimit(0.25f, params_.depth - 0.25f, sp.micZ);
        params_.micY = juce::jlimit(0.3f, params_.height - 0.25f, sp.micY);
        params_.micYaw = sp.micYaw;
        params_.srcYaw = sp.srcYaw;
        params_.clutter = juce::jlimit(0.0f, 1.0f, sp.clutter);
        params_.wet = juce::jlimit(0.0f, 1.0f, sp.wet);
        params_.dry = juce::jlimit(0.0f, 1.0f, sp.dry);
        params_.sourceMode = juce::jlimit(0, 1, sp.sourceMode);
        params_.micMode = juce::jlimit(0, 5, sp.micMode);
        params_.wallMat = juce::jlimit(0, 6, sp.wallMat);
        params_.floorMat = juce::jlimit(0, 6, sp.floorMat);
        params_.ceilMat = juce::jlimit(0, 6, sp.ceilMat);
        params_.ceilShape = juce::jlimit(0, 2, sp.ceilShape);
        params_.qualityMode = 1;
        for (int i = 0; i < 16; ++i) params_.wallMats[i] = static_cast<uint8_t>(juce::jlimit(0, 6, static_cast<int>(sp.wallMats[i])));
        params_.openingCount = juce::jlimit(0, 8, sp.openingCount);
        for (int i = 0; i < params_.openingCount; ++i) {
            params_.openingWall[i] = sp.openingWall[i];
            params_.openingType[i] = sp.openingType[i];
            params_.openingCurtain[i] = sp.openingCurtain[i];
            params_.openingT0[i] = sp.openingT0[i];
            params_.openingT1[i] = sp.openingT1[i];
            params_.openingOpen[i] = sp.openingOpen[i];
        }
        params_.obsCount = juce::jlimit(0, 12, sp.obsCount);
        for (int i = 0; i < params_.obsCount; ++i) {
            params_.obsShape[i] = sp.obsShape[i];
            params_.obsMat[i] = sp.obsMat[i];
            params_.obsX[i] = sp.obsX[i];
            params_.obsZ[i] = sp.obsZ[i];
            params_.obsRx[i] = sp.obsRx[i];
            params_.obsRz[i] = sp.obsRz[i];
            params_.obsAngle[i] = sp.obsAngle[i];
        }
        if (sp.polyCount >= 3 && sp.polyCount <= 16)
        {
            polyPts_.clear();
            for (int i = 0; i < sp.polyCount; ++i)
                polyPts_.push_back({ juce::jlimit(-0.45f, 1.45f, sp.polyX[i]), juce::jlimit(-0.45f, 1.45f, sp.polyZ[i]) });
            if (canvas_) canvas_->invalidateClutter();
        }
        if (presetIdx >= 0 && presetIdx < 9)
        {
            activePreset_ = presetIdx;
        }
        else
        {
            // Fallback for older saved projects without sandboxPreset: infer from room dimensions
            static const float kDim[9][3] = {
                {2.6f, 3.0f, 2.5f}, {4.0f, 4.8f, 2.8f}, {6.0f, 8.2f, 3.0f},
                {2.4f, 16.0f, 2.9f}, {3.4f, 5.4f, 9.2f}, {18.0f, 28.0f, 10.5f},
                {6.5f, 7.5f, 2.8f}, {26.0f, 36.0f, 3.0f}, {18.0f, 24.0f, 9.0f}
            };
            int bestIdx = activePreset_;
            float bestErr = 1e9f;
            for (int i = 0; i < 9; ++i)
            {
                const float err = std::abs(params_.width - kDim[i][0])
                                + std::abs(params_.depth - kDim[i][1])
                                + std::abs(params_.height - kDim[i][2]);
                if (err < bestErr) { bestErr = err; bestIdx = i; }
            }
            if (bestErr < 0.75f)
                activePreset_ = bestIdx;
        }
        clutterSlider_.setValue(params_.clutter * 100.0, juce::dontSendNotification);
        wetSlider_.setValue(params_.wet * 100.0, juce::dontSendNotification);
        widthSlider_.setValue(params_.srcWidth, juce::dontSendNotification);
        suppressSend_ = true;
        syncState();
        suppressSend_ = false;
    }

    SandboxReverbPanel()
    {
        static const char* kMicNames[6] = { "Binaural", "ORTF", "AB", "XY", "MS", "Mono" };
        static const char* kPresetNames[9] = {
            u8"\u5C0F\u6D74\u5BA4",         // 小浴室
            u8"\u5367\u5BA4",               // 卧室
            u8"\u5BA2\u5385",               // 客厅
            u8"\u8D70\u5ECA",               // 走廊
            u8"\u697C\u68AF\u4E95",         // 楼梯井
            u8"\u5927\u5385",               // 大厅
            u8"\u8F66\u5E93",               // 车库
            u8"\u5730\u4E0B\u505C\u8F66\u573A", // 地下停车场
            u8"\u7A7A\u5382\u623F"          // 空厂房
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

        // 9 indoor presets
        for (int i = 0; i < 9; ++i)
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

        // Material & ceiling cycle buttons (7 canonical materials, 3 ceiling shapes)
        wallBtn_.onClick  = [this] {
            params_.wallMat = (params_.wallMat + 1) % 7;
            for (int i = 0; i < 16; ++i) params_.wallMats[i] = static_cast<uint8_t>(params_.wallMat);
            syncState();
        };
        floorBtn_.onClick = [this] { params_.floorMat  = (params_.floorMat + 1) % 7; syncState(); };
        ceilBtn_.onClick  = [this] { params_.ceilMat   = (params_.ceilMat + 1) % 7; syncState(); };
        shapeBtn_.onClick = [this] { params_.ceilShape = (params_.ceilShape + 1) % 3; syncState(); };
        addAndMakeVisible(wallBtn_);
        addAndMakeVisible(floorBtn_);
        addAndMakeVisible(ceilBtn_);
        addAndMakeVisible(shapeBtn_);

        // Ultra-only static badge (ECO mode removed)
        qualityBtn_.setEnabled(false);
        qualityBtn_.setInterceptsMouseClicks(false, false);
        addAndMakeVisible(qualityBtn_);

        // Bottom CAD toolbar: per-wall material, openings, scene-aware furniture
        selWallMatBtn_.onClick = [this] {
            const int w = juce::jlimit(0, juce::jmax(0, static_cast<int>(polyPts_.size()) - 1), selectedWall_);
            params_.wallMats[w] = static_cast<uint8_t>((params_.wallMats[w] + 1) % 7);
            syncState();
        };
        addWinBtn_.onClick = [this] { addOpeningOnSelectedWall(0); };
        addGlassDoorBtn_.onClick = [this] { addOpeningOnSelectedWall(1); };
        addDoorwayBtn_.onClick = [this] { addOpeningOnSelectedWall(2); };
        curtainBtn_.onClick = [this] { cycleSelectedOpeningCurtain(); };
        openRatioBtn_.onClick = [this] { stepSelectedOpeningRatio(); };
        delOpeningBtn_.onClick = [this] { deleteOpeningOnSelectedWall(); };
        delObsBtn_.onClick = [this] { deleteSelectedObstacle(); };
        resetSceneBtn_.onClick = [this] { applyPreset(activePreset_); };
        resetSceneBtn_.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff334155));
        for (auto* b : { &selWallMatBtn_, &addWinBtn_, &addGlassDoorBtn_, &addDoorwayBtn_, &curtainBtn_, &openRatioBtn_, &delOpeningBtn_, &delObsBtn_, &resetSceneBtn_ }) {
            addAndMakeVisible(*b);
        }
        for (int i = 0; i < kCatalogCount; ++i) {
            auto b = std::make_unique<juce::TextButton>(juce::String::fromUTF8(kItemCatalog[i].name));
            b->onClick = [this, i] { addCatalogItem(i); };
            addAndMakeVisible(*b);
            itemBtns_.push_back(std::move(b));
        }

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
        auto cadBar = area.removeFromBottom(58).reduced(6, 4);
        canvas_->setBounds(area);

        auto r1 = cadBar.removeFromTop(24);
        selWallMatBtn_.setBounds(r1.removeFromLeft(88)); r1.removeFromLeft(3);
        addWinBtn_.setBounds(r1.removeFromLeft(42)); r1.removeFromLeft(2);
        addGlassDoorBtn_.setBounds(r1.removeFromLeft(58)); r1.removeFromLeft(2);
        addDoorwayBtn_.setBounds(r1.removeFromLeft(48)); r1.removeFromLeft(2);
        curtainBtn_.setBounds(r1.removeFromLeft(58)); r1.removeFromLeft(2);
        openRatioBtn_.setBounds(r1.removeFromLeft(58)); r1.removeFromLeft(2);
        delOpeningBtn_.setBounds(r1.removeFromLeft(50)); r1.removeFromLeft(2);
        delObsBtn_.setBounds(r1.removeFromLeft(50)); r1.removeFromLeft(2);
        resetSceneBtn_.setBounds(r1.removeFromLeft(46));
        cadBar.removeFromTop(3);
        const int nItems = static_cast<int>(itemBtns_.size());
        if (nItems > 0) {
            const int iw = juce::jmax(34, (cadBar.getWidth() - (nItems - 1) * 2) / nItems);
            for (int i = 0; i < nItems; ++i) {
                itemBtns_[static_cast<size_t>(i)]->setBounds(cadBar.removeFromLeft(iw));
                cadBar.removeFromLeft(2);
            }
        }

        auto p = sidePanelBounds_.reduced(10, 6);
        metricsLabel_.setBounds(p.removeFromTop(26));
        p.removeFromTop(4);

        presetSecLabel_.setBounds(p.removeFromTop(15));
        for (int r = 0; r < 3; ++r)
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

        p.removeFromTop(6);
        qualityBtn_.setBounds(p.removeFromTop(26));
        hintLabel_.setBounds(p.removeFromBottom(34));
    }

private:
    static juce::String matName(int idx)
    {
        static const char* kNames[7] = {
            u8"\u6DF7\u51DD\u571F", u8"\u74F7\u7816", u8"\u77F3\u818F\u677F",
            u8"\u6728\u677F", u8"\u73BB\u7483", u8"\u5438\u97F3\u68C9", u8"\u539A\u7A97\u5E18"
        };
        return juce::String::fromUTF8(kNames[juce::jlimit(0, 6, idx)]);
    }

    static juce::Colour matColour(int idx)
    {
        static const uint32_t kCols[7] = {
            0xff64748b, 0xff22d3ee, 0xffcbd5e1, 0xffd97706, 0xff38bdf8, 0xff34d399, 0xffc084fc
        };
        return juce::Colour(kCols[juce::jlimit(0, 6, idx)]);
    }

    static juce::String ceilName(int idx)
    {
        static const char* kNames[3] = {
            u8"\u5E73\u9876", u8"\u4EBA\u5B57\u9876", u8"\u5706\u62F1\u9876"
        };
        return juce::String::fromUTF8(kNames[juce::jlimit(0, 2, idx)]);
    }

    struct ItemDef {
        const char* name;
        uint8_t shape; // 0=circle, 1=rect, 2=triangle
        uint8_t mat;   // 0..6
        bool isCeil;
        bool hasClutter;
        bool wallMount;
        bool wallSnap;
        float defRx, defRz;
        float minRx, maxRx, minRz, maxRz;
        uint16_t sceneMask;
    };
    static constexpr int kCatalogCount = 12;
    // Presets: 0=小浴室, 1=卧室, 2=客厅, 3=走廊, 4=楼梯井, 5=大厅, 6=车库, 7=地下停车场, 8=空厂房
    static inline const ItemDef kItemCatalog[kCatalogCount] = {
        { u8"\u9A6C\u6876",     1, 1, false, false, true,  false, 0.21f, 0.34f, 0.18f, 0.24f, 0.30f, 0.39f, 0x0001 },
        { u8"\u6D17\u6F31\u53F0", 1, 1, false, false, true,  false, 0.45f, 0.27f, 0.30f, 0.75f, 0.22f, 0.32f, 0x0001 },
        { u8"\u6D74\u7F38",     1, 1, false, false, false, true,  0.85f, 0.40f, 0.65f, 0.95f, 0.35f, 0.45f, 0x0001 },
        { u8"\u73BB\u7483\u9694", 1, 4, false, false, false, true,  0.55f, 0.04f, 0.35f, 1.20f, 0.03f, 0.06f, 0x0029 },
        { u8"\u7535\u89C6",     1, 4, false, false, true,  false, 0.68f, 0.05f, 0.42f, 1.45f, 0.04f, 0.08f, 0x0026 },
        { u8"\u6C99\u53D1",     1, 6, false, false, false, true,  1.05f, 0.45f, 0.65f, 1.65f, 0.38f, 0.55f, 0x002E },
        { u8"\u5E8A",           1, 6, false, false, false, true,  0.90f, 1.00f, 0.60f, 1.10f, 0.95f, 1.10f, 0x0002 },
        { u8"\u8336\u51E0",     1, 3, false, true,  false, false, 0.60f, 0.35f, 0.35f, 0.95f, 0.25f, 0.55f, 0x0026 },
        { u8"\u67DC\u5B50",     1, 3, false, false, false, true,  0.75f, 0.28f, 0.40f, 1.40f, 0.20f, 0.38f, 0x01EE },
        { u8"\u540A\u706F",     0, 4, true,  false, false, false, 0.38f, 0.38f, 0.15f, 0.80f, 0.15f, 0.80f, 0x01FF },
        { u8"\u67F1\u5B50",     0, 0, false, false, false, false, 0.45f, 0.45f, 0.18f, 2.00f, 0.18f, 2.00f, 0x01E8 },
        { u8"\u6C7D\u8F66",     1, 0, false, false, false, false, 0.92f, 2.30f, 0.85f, 1.05f, 2.00f, 2.65f, 0x00C0 }
    };

    // Physically realistic [yBot, yTop] meters per catalog item for Z-Y elevation & ray collisions
    static void getItemHeightRange(int catIdx, bool isCeil, int shape, float ceilH, float& yBot, float& yTop) {
        if (isCeil) {
            yBot = juce::jmax(0.5f, ceilH - 0.75f);
            yTop = ceilH;
            return;
        }
        if (shape == 0 && catIdx != 9) { // Pillar / column spans floor to ceiling
            yBot = 0.0f; yTop = ceilH; return;
        }
        switch (catIdx) {
            case 0:  yBot = 0.0f;  yTop = 0.72f; break; // Toilet
            case 1:  yBot = 0.0f;  yTop = 0.85f; break; // Sink/Vanity
            case 2:  yBot = 0.0f;  yTop = 0.58f; break; // Bathtub
            case 3:  yBot = 0.0f;  yTop = 2.00f; break; // Glass partition
            case 4:  yBot = 0.85f; yTop = 1.65f; break; // Wall-mounted TV
            case 5:  yBot = 0.0f;  yTop = 0.82f; break; // Sofa
            case 6:  yBot = 0.0f;  yTop = 0.58f; break; // Bed
            case 7:  yBot = 0.0f;  yTop = 0.45f; break; // Coffee table
            case 8:  yBot = 0.0f;  yTop = 1.85f; break; // Cabinet
            case 9:  yBot = juce::jmax(0.5f, ceilH - 0.75f); yTop = ceilH; break; // Chandelier
            case 10: yBot = 0.0f;  yTop = ceilH; break; // Pillar
            case 11: yBot = 0.0f;  yTop = 1.48f; break; // Car (realistic sedan height, not 2.2m!)
            default: yBot = 0.0f;  yTop = 1.10f; break;
        }
        yTop = juce::jmin(yTop, ceilH);
        yBot = juce::jlimit(0.0f, juce::jmax(0.0f, yTop - 0.1f), yBot);
    }

    void snapObsToWallIfNeeded(int idx, bool forceWallMount, bool allowWallSnap)
    {
        if (idx < 0 || idx >= params_.obsCount || polyPts_.size() < 3) return;
        float ox = params_.obsX[idx], oz = params_.obsZ[idx];
        float bestD = 1e9f, bestTx = ox, bestTz = oz, bestNx = 0.0f, bestNz = 1.0f, bestAng = 0.0f;
        const int n = static_cast<int>(polyPts_.size());
        for (int i = 0; i < n; ++i) {
            const int j = (i + 1) % n;
            const float ax = polyPts_[static_cast<size_t>(i)].x * params_.width;
            const float az = polyPts_[static_cast<size_t>(i)].y * params_.depth;
            const float bx = polyPts_[static_cast<size_t>(j)].x * params_.width;
            const float bz = polyPts_[static_cast<size_t>(j)].y * params_.depth;
            const float ex = bx - ax, ez = bz - az;
            const float l2 = ex * ex + ez * ez;
            if (l2 < 1e-4f) continue;
            const float t = juce::jlimit(0.0f, 1.0f, ((ox - ax) * ex + (oz - az) * ez) / l2);
            const float px = ax + ex * t, pz = az + ez * t;
            const float d = std::hypot(ox - px, oz - pz);
            if (d < bestD) {
                bestD = d;
                bestTx = px; bestTz = pz;
                const float el = std::sqrt(l2);
                float nx = -(bz - az) / el, nz = (bx - ax) / el;
                const float cx = params_.width * 0.5f, cz = params_.depth * 0.5f;
                if ((cx - px) * nx + (cz - pz) * nz < 0.0f) { nx = -nx; nz = -nz; }
                bestNx = nx; bestNz = nz;
                bestAng = std::atan2(ez, ex);
            }
        }
        if (forceWallMount || (allowWallSnap && bestD < 0.55f)) {
            const float pad = params_.obsRz[idx] + 0.02f;
            params_.obsX[idx] = bestTx + bestNx * pad;
            params_.obsZ[idx] = bestTz + bestNz * pad;
            params_.obsAngle[idx] = bestAng;
        }
    }

    void separateSolidObstacle(int idx)
    {
        if (idx < 0 || idx >= params_.obsCount) return;
        if ((params_.obsMat[idx] & 0x80) != 0) return;
        const float r1 = juce::jmax(params_.obsRx[idx], params_.obsRz[idx]) * 0.72f;
        for (int it = 0; it < 4; ++it) {
            for (int j = 0; j < params_.obsCount; ++j) {
                if (j == idx || (params_.obsMat[j] & 0x80) != 0) continue;
                const float r2 = juce::jmax(params_.obsRx[j], params_.obsRz[j]) * 0.72f;
                const float dx = params_.obsX[idx] - params_.obsX[j];
                const float dz = params_.obsZ[idx] - params_.obsZ[j];
                const float d = std::hypot(dx, dz);
                const float minD = r1 + r2 + 0.06f;
                if (d < minD) {
                    const float nx = (d > 1e-4f) ? (dx / d) : 1.0f;
                    const float nz = (d > 1e-4f) ? (dz / d) : 0.0f;
                    params_.obsX[idx] += nx * (minD - d + 0.02f);
                    params_.obsZ[idx] += nz * (minD - d + 0.02f);
                }
            }
        }
        params_.obsX[idx] = juce::jlimit(0.2f, params_.width - 0.2f, params_.obsX[idx]);
        params_.obsZ[idx] = juce::jlimit(0.2f, params_.depth - 0.2f, params_.obsZ[idx]);
    }

    void addCatalogItem(int catIdx)
    {
        if (catIdx < 0 || catIdx >= kCatalogCount || params_.obsCount >= 12) return;
        const auto& def = kItemCatalog[catIdx];
        if ((def.sceneMask & (1u << juce::jlimit(0, 8, activePreset_))) == 0) return;
        const float roomArea = juce::jmax(1.0f, params_.width * params_.depth);
        float rx = juce::jlimit(def.minRx, def.maxRx, def.defRx);
        float rz = juce::jlimit(def.minRz, def.maxRz, def.defRz);
        if (catIdx == 10) {
            const float roomSpan = juce::jmax(params_.width, params_.depth);
            const float pr = juce::jlimit(def.minRx, def.maxRx, juce::jmax(def.defRx, roomSpan * 0.032f));
            rx = rz = pr;
        }
        const float itemArea = (def.shape == 0) ? (3.14159f * rx * rx) : (4.0f * rx * rz);
        if (!def.isCeil && itemArea > roomArea * 0.30f) {
            const float s = std::sqrt((roomArea * 0.28f) / juce::jmax(0.01f, itemArea));
            rx = juce::jmax(def.minRx, rx * s);
            rz = juce::jmax(def.minRz, rz * s);
        }
        const int idx = params_.obsCount++;
        params_.obsShape[idx] = def.shape;
        params_.obsMat[idx] = static_cast<uint8_t>((def.mat & 0x0F) | (def.hasClutter ? 0x40 : 0) | (def.isCeil ? 0x80 : 0));
        params_.obsX[idx] = juce::jlimit(0.3f, params_.width - 0.3f, params_.width * 0.5f + (idx % 3 - 1) * 0.65f);
        params_.obsZ[idx] = def.wallMount ? 0.35f : juce::jlimit(0.3f, params_.depth - 0.3f, params_.depth * 0.5f + ((idx / 3) % 3 - 1) * 0.65f);
        params_.obsRx[idx] = rx;
        params_.obsRz[idx] = rz;
        params_.obsAngle[idx] = 0.0f;
        obsCat_[idx] = catIdx;
        if (def.wallMount || def.wallSnap) snapObsToWallIfNeeded(idx, def.wallMount, def.wallSnap);
        separateSolidObstacle(idx);
        selectedObs_ = idx;
        syncState();
    }

    void deleteSelectedObstacle()
    {
        if (selectedObs_ < 0 || selectedObs_ >= params_.obsCount) return;
        for (int i = selectedObs_; i < params_.obsCount - 1; ++i) {
            params_.obsShape[i] = params_.obsShape[i + 1];
            params_.obsMat[i] = params_.obsMat[i + 1];
            params_.obsX[i] = params_.obsX[i + 1];
            params_.obsZ[i] = params_.obsZ[i + 1];
            params_.obsRx[i] = params_.obsRx[i + 1];
            params_.obsRz[i] = params_.obsRz[i + 1];
            params_.obsAngle[i] = params_.obsAngle[i + 1];
            obsCat_[i] = obsCat_[i + 1];
        }
        --params_.obsCount;
        selectedObs_ = (params_.obsCount > 0) ? juce::jmin(selectedObs_, params_.obsCount - 1) : -1;
        syncState();
    }

    int findOpeningOnWall(int wallIdx) const
    {
        for (int i = 0; i < params_.openingCount; ++i)
            if (params_.openingWall[i] == wallIdx) return i;
        return -1;
    }

    void addOpeningOnSelectedWall(uint8_t type)
    {
        const int w = juce::jlimit(0, juce::jmax(0, static_cast<int>(polyPts_.size()) - 1), selectedWall_);
        int idx = findOpeningOnWall(w);
        if (idx < 0) {
            if (params_.openingCount >= 8) return;
            idx = params_.openingCount++;
        }
        params_.openingWall[idx] = static_cast<uint8_t>(w);
        params_.openingType[idx] = type;
        params_.openingCurtain[idx] = 0;
        params_.openingT0[idx] = 0.30f;
        params_.openingT1[idx] = (type == 0) ? 0.68f : 0.72f;
        params_.openingOpen[idx] = (type == 2) ? 1.0f : 0.0f;
        syncState();
    }

    void cycleSelectedOpeningCurtain()
    {
        const int idx = findOpeningOnWall(selectedWall_);
        if (idx < 0) return;
        params_.openingCurtain[idx] = static_cast<uint8_t>((params_.openingCurtain[idx] + 1) % 3);
        syncState();
    }

    void stepSelectedOpeningRatio()
    {
        const int idx = findOpeningOnWall(selectedWall_);
        if (idx < 0) return;
        float r = params_.openingOpen[idx] + 0.25f;
        if (r > 1.01f) r = 0.0f;
        params_.openingOpen[idx] = r;
        syncState();
    }

    void deleteOpeningOnSelectedWall()
    {
        const int idx = findOpeningOnWall(selectedWall_);
        if (idx < 0) return;
        for (int i = idx; i < params_.openingCount - 1; ++i) {
            params_.openingWall[i] = params_.openingWall[i + 1];
            params_.openingType[i] = params_.openingType[i + 1];
            params_.openingCurtain[i] = params_.openingCurtain[i + 1];
            params_.openingT0[i] = params_.openingT0[i + 1];
            params_.openingT1[i] = params_.openingT1[i + 1];
            params_.openingOpen[i] = params_.openingOpen[i + 1];
        }
        --params_.openingCount;
        syncState();
    }

    static juce::String micName(int idx)
    {
        static const char* kNames[6] = { "Binaural", "ORTF", "AB", "XY", "MS", "Mono" };
        return kNames[juce::jlimit(0, 5, idx)];
    }

    void applyPreset(int idx)
    {
        static const Preset kPresets[9] = {
            { "bath",    2.6f,  3.0f,  2.5f, 1, 1, 1, 0, 0.18f, 0.52f },
            { "bed",     4.0f,  4.8f,  2.8f, 2, 3, 2, 0, 0.45f, 0.38f },
            { "living",  6.0f,  8.2f,  3.0f, 2, 3, 2, 0, 0.32f, 0.46f },
            { "hall",    2.4f, 16.0f,  2.9f, 2, 1, 2, 0, 0.12f, 0.56f },
            { "stair",   3.4f,  5.4f,  9.2f, 0, 0, 0, 2, 0.10f, 0.66f },
            { "lobby",  18.0f, 28.0f, 10.5f, 3, 1, 2, 1, 0.20f, 0.68f },
            { "garage",  6.5f,  7.5f,  2.8f, 0, 0, 0, 0, 0.22f, 0.60f },
            { "park",   26.0f, 36.0f,  3.0f, 0, 0, 0, 0, 0.28f, 0.68f },
            { "fact",   18.0f, 24.0f,  9.0f, 0, 0, 0, 1, 0.24f, 0.72f }
        };
        const auto& pr = kPresets[juce::jlimit(0, 8, idx)];
        activePreset_ = idx;
        if (onPresetChanged) onPresetChanged(activePreset_);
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
        for (int i = 0; i < 16; ++i) params_.wallMats[i] = static_cast<uint8_t>(pr.wallMat);
        params_.floorMat = pr.floorMat;
        params_.ceilMat = pr.ceilMat;
        params_.ceilShape = pr.ceilShape;
        polyPts_ = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
        params_.polyCount = 4;
        params_.srcYaw = 0.0f;
        params_.micYaw = 0.0f;
        params_.openingCount = 0;
        params_.obsCount = 0;
        selectedObs_ = -1;
        selectedWall_ = 0;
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
        // Synced 1:1 with Android 7-material table
        static constexpr float kAlphaL[7] = { 0.045f, 0.055f, 0.140f, 0.150f, 0.240f, 0.320f, 0.160f };
        static constexpr float kAlphaH[7] = { 0.090f, 0.075f, 0.095f, 0.120f, 0.055f, 0.840f, 0.700f };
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
        qualityBtn_.setButtonText(juce::String::fromUTF8(u8"\u97F3\u8D28: \u6EE1\u8840 Ultra (4096\u00D710 GPU)"));
        qualityBtn_.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0284c7));
        const int sw = juce::jlimit(0, juce::jmax(0, static_cast<int>(polyPts_.size()) - 1), selectedWall_);
        selWallMatBtn_.setButtonText(juce::String::fromUTF8(u8"\u5899#") + juce::String(sw + 1) + ":" + matName(params_.wallMats[sw]));
        const int opIdx = findOpeningOnWall(sw);
        static const char* kCurtNames[3] = { u8"\u65E0", u8"\u534A", u8"\u5168" };
        curtainBtn_.setButtonText(opIdx >= 0
            ? (juce::String::fromUTF8(u8"\u5E18:") + juce::String::fromUTF8(kCurtNames[params_.openingCurtain[opIdx] % 3]))
            : juce::String::fromUTF8(u8"\u5E18:-"));
        openRatioBtn_.setButtonText(opIdx >= 0
            ? (juce::String::fromUTF8(u8"\u5F00:") + juce::String(static_cast<int>(params_.openingOpen[opIdx] * 100.0f)) + "%")
            : juce::String::fromUTF8(u8"\u5F00:-"));
        curtainBtn_.setEnabled(opIdx >= 0);
        openRatioBtn_.setEnabled(opIdx >= 0);
        delOpeningBtn_.setEnabled(opIdx >= 0);
        delObsBtn_.setEnabled(selectedObs_ >= 0 && selectedObs_ < params_.obsCount);
        for (int i = 0; i < static_cast<int>(itemBtns_.size()); ++i) {
            const bool ok = (kItemCatalog[i].sceneMask & (1u << juce::jlimit(0, 8, activePreset_))) != 0;
            itemBtns_[static_cast<size_t>(i)]->setEnabled(ok && params_.obsCount < 12);
        }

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

        if (!suppressSend_ && onSendParams) onSendParams(params_);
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

        void invalidateClutter() { lastClutterCount_ = -1; }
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

            if (iL > 0.0f && ((iL > prevIL_ * 1.45f + 0.14f) || coolL_ <= 0))
            {
                if (pulses_.size() < 7) pulses_.push_back({ 0.0f, iL, false, maxDist });
                coolL_ = (iL > 0.65f) ? 9 : 13;
            }
            if (iR > 0.0f && ((iR > prevIR_ * 1.45f + 0.14f) || coolR_ <= 0))
            {
                if (pulses_.size() < 7) pulses_.push_back({ 0.0f, iR, true, maxDist });
                coolR_ = (iR > 0.65f) ? 9 : 13;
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

            insetRect_.setBounds(14.0f, h - 84.0f, 178.0f, 70.0f);
            if (zViewMode_)
            {
                drawFullElevation(g, w, h);
                drawMiniTopDown(g, insetRect_.getX(), insetRect_.getY(), insetRect_.getWidth(), insetRect_.getHeight());
                return;
            }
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
                for (size_t i = 0; i < owner_.polyPts_.size(); ++i) {
                    const size_t j = (i + 1) % owner_.polyPts_.size();
                    const float ax = roomRect_.getX() + owner_.polyPts_[i].x * roomRect_.getWidth();
                    const float az = roomRect_.getY() + owner_.polyPts_[i].y * roomRect_.getHeight();
                    const float bx = roomRect_.getX() + owner_.polyPts_[j].x * roomRect_.getWidth();
                    const float bz = roomRect_.getY() + owner_.polyPts_[j].y * roomRect_.getHeight();
                    const bool isSel = (static_cast<int>(i) == owner_.selectedWall_);
                    g.setColour(isSel ? juce::Colour(0xfffde047) : matColour(p.wallMats[i]));
                    g.drawLine(ax, az, bx, bz, isSel ? 4.2f : 2.6f);
                }
                for (int oi = 0; oi < p.openingCount; ++oi) {
                    const int wi = p.openingWall[oi];
                    if (wi < 0 || wi >= static_cast<int>(owner_.polyPts_.size())) continue;
                    const int wj = (wi + 1) % static_cast<int>(owner_.polyPts_.size());
                    const float ax = roomRect_.getX() + owner_.polyPts_[static_cast<size_t>(wi)].x * roomRect_.getWidth();
                    const float az = roomRect_.getY() + owner_.polyPts_[static_cast<size_t>(wi)].y * roomRect_.getHeight();
                    const float bx = roomRect_.getX() + owner_.polyPts_[static_cast<size_t>(wj)].x * roomRect_.getWidth();
                    const float bz = roomRect_.getY() + owner_.polyPts_[static_cast<size_t>(wj)].y * roomRect_.getHeight();
                    const float x0 = ax + (bx - ax) * p.openingT0[oi], z0 = az + (bz - az) * p.openingT0[oi];
                    const float x1 = ax + (bx - ax) * p.openingT1[oi], z1 = az + (bz - az) * p.openingT1[oi];
                    const float el = std::hypot(bx - ax, bz - az);
                    const float nx = (el > 1.0f) ? -(bz - az) / el : 0.0f;
                    const float nz = (el > 1.0f) ? (bx - ax) / el : 1.0f;
                    g.setColour(juce::Colour(0xff0b0f14));
                    g.drawLine(x0, z0, x1, z1, 6.0f);
                    if (p.openingType[oi] == 0 || p.openingType[oi] == 1) {
                        const float openT = p.openingOpen[oi];
                        const float mx = x0 + (x1 - x0) * (1.0f - openT), mz = z0 + (z1 - z0) * (1.0f - openT);
                        g.setColour(p.openingType[oi] == 0 ? juce::Colour(0xff38bdf8) : juce::Colour(0xff2dd4bf));
                        g.drawLine(x0 + nx * 2.0f, z0 + nz * 2.0f, mx + nx * 2.0f, mz + nz * 2.0f, 1.8f);
                        g.drawLine(x0 - nx * 2.0f, z0 - nz * 2.0f, mx - nx * 2.0f, mz - nz * 2.0f, 1.8f);
                    }
                    if (p.openingCurtain[oi] > 0) {
                        const float cFrac = (p.openingCurtain[oi] == 1) ? 0.5f : 1.0f;
                        g.setColour(juce::Colour(0xffc084fc));
                        g.drawLine(x0 + nx * 5.0f, z0 + nz * 5.0f,
                                   x0 + (x1 - x0) * cFrac + nx * 5.0f, z0 + (z1 - z0) * cFrac + nz * 5.0f, 2.2f);
                    }
                }
                for (int oi = 0; oi < p.obsCount; ++oi) {
                    const bool isCeil = (p.obsMat[oi] & 0x80) != 0;
                    const bool isSel = (oi == owner_.selectedObs_);
                    const float cx = roomRect_.getX() + p.obsX[oi] * scale_;
                    const float cz = roomRect_.getY() + p.obsZ[oi] * scale_;
                    const float rw = p.obsRx[oi] * scale_ * 2.0f;
                    const float rd = p.obsRz[oi] * scale_ * 2.0f;
                    juce::Graphics::ScopedSaveState ss(g);
                    g.addTransform(juce::AffineTransform::rotation(p.obsAngle[oi], cx, cz));
                    const juce::Colour mc = matColour(p.obsMat[oi] & 0x0F);
                    g.setColour(isCeil ? mc.withAlpha(0.18f) : mc.withAlpha(0.45f));
                    if (p.obsShape[oi] == 0) g.fillEllipse(cx - rw * 0.5f, cz - rd * 0.5f, rw, rd);
                    else g.fillRect(cx - rw * 0.5f, cz - rd * 0.5f, rw, rd);
                    g.setColour(isSel ? juce::Colour(0xfffde047) : mc);
                    if (p.obsShape[oi] == 0) g.drawEllipse(cx - rw * 0.5f, cz - rd * 0.5f, rw, rd, isSel ? 2.6f : 1.5f);
                    else g.drawRect(cx - rw * 0.5f, cz - rd * 0.5f, rw, rd, isSel ? 2.6f : 1.5f);
                    if (isSel) {
                        const int ci = owner_.obsCat_[oi];
                        const bool isWm = (ci >= 0 && ci < kCatalogCount) && kItemCatalog[ci].wallMount;
                        if (!isWm) {
                            const float hOff = juce::jmax(rw, rd) * 0.5f + 18.0f;
                            g.setColour(juce::Colour(0xff38bdf8));
                            g.drawLine(cx, cz, cx + hOff, cz, 1.6f);
                            g.setColour(juce::Colour(0xff0b1220));
                            g.fillEllipse(cx + hOff - 6.0f, cz - 6.0f, 12.0f, 12.0f);
                            g.setColour(juce::Colour(0xff38bdf8));
                            g.drawEllipse(cx + hOff - 6.0f, cz - 6.0f, 12.0f, 12.0f, 2.0f);
                        }
                    }
                }
                g.setColour(juce::Colour(0xff38bdf8));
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

            // Draw rays UNDERNEATH source/mic pins so S/L/R/M are always crystal clear on top
            drawAnimatedRays(g, ems);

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
                if (dragMode_ == 9 && dragEdge_ >= 0)
                {
                    const int nPoly = static_cast<int>(owner_.polyPts_.size());
                    const int i0 = dragEdge_, i1 = (dragEdge_ + 1) % nPoly;
                    const float ax = roomRect_.getX() + owner_.polyPts_[static_cast<size_t>(i0)].x * roomRect_.getWidth();
                    const float az = roomRect_.getY() + owner_.polyPts_[static_cast<size_t>(i0)].y * roomRect_.getHeight();
                    const float bx = roomRect_.getX() + owner_.polyPts_[static_cast<size_t>(i1)].x * roomRect_.getWidth();
                    const float bz = roomRect_.getY() + owner_.polyPts_[static_cast<size_t>(i1)].y * roomRect_.getHeight();
                    const float emx = 0.5f * (ax + bx), emz = 0.5f * (az + bz);
                    const float lenM = std::hypot((owner_.polyPts_[static_cast<size_t>(i1)].x - owner_.polyPts_[static_cast<size_t>(i0)].x) * p.width,
                                                  (owner_.polyPts_[static_cast<size_t>(i1)].y - owner_.polyPts_[static_cast<size_t>(i0)].y) * p.depth);
                    const juce::String eTxt = (edgeDeltaM_ >= 0.0f ? "+" : "") + juce::String(edgeDeltaM_, 1) + "m | " + juce::String(lenM, 1) + "m";
                    g.setColour(juce::Colour(0xe60f172a));
                    g.fillRoundedRectangle(emx - 48.0f, emz - 24.0f, 96.0f, 20.0f, 4.0f);
                    g.setColour(juce::Colour(0xff38bdf8));
                    g.drawRoundedRectangle(emx - 48.0f, emz - 24.0f, 96.0f, 20.0f, 4.0f, 1.0f);
                    g.setColour(juce::Colour(0xffe0f2fe));
                    g.setFont(juce::Font(juce::FontOptions(10.5f).withStyle("Bold")));
                    g.drawText(eTxt, static_cast<int>(emx - 48.0f), static_cast<int>(emz - 24.0f), 96, 20, juce::Justification::centred);
                }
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
            if (insetRect_.contains(tx, ty))
            {
                zViewMode_ = !zViewMode_;
                dragMode_ = 0;
                repaint();
                return;
            }
            if (zViewMode_)
            {
                const float iw = juce::jmax(40.0f, zRect_.getWidth());
                const float ih = juce::jmax(40.0f, zRect_.getHeight());
                const float sx = zRect_.getX() + juce::jlimit(0.05f, 0.95f, p.srcZ / p.depth) * iw;
                const float sy = zRect_.getBottom() - juce::jlimit(0.05f, 0.92f, p.srcY / p.height) * ih;
                const float mx = zRect_.getX() + juce::jlimit(0.05f, 0.95f, p.micZ / p.depth) * iw;
                const float my = zRect_.getBottom() - juce::jlimit(0.05f, 0.92f, p.micY / p.height) * ih;
                if (std::hypot(tx - sx, ty - sy) < 26.0f) { dragMode_ = 10; return; }
                if (std::hypot(tx - mx, ty - my) < 26.0f) { dragMode_ = 11; return; }
                if (std::fabs(ty - zRect_.getY()) < 20.0f && tx >= zRect_.getX() && tx <= zRect_.getRight()) { dragMode_ = 12; return; }
                dragMode_ = 0;
                return;
            }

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
            float lxM = p.srcX, rxM = p.srcX;
            float dSrcMid = 1e9f;
            if (p.sourceMode == 1)
            {
                const float hw = p.srcWidth * 0.5f;
                lxM = juce::jlimit(0.2f, p.width - 0.2f, p.srcX - hw);
                rxM = juce::jlimit(0.2f, p.width - 0.2f, p.srcX + hw);
                dSrcL = std::hypot(tx - wx(lxM), ty - wz(p.srcZ));
                dSrcR = std::hypot(tx - wx(rxM), ty - wz(p.srcZ));
                dSrcMid = std::hypot(tx - 0.5f * (wx(lxM) + wx(rxM)), ty - wz(p.srcZ));
            }
            const float dSrc = std::hypot(tx - wx(p.srcX), ty - wz(p.srcZ));
            const float dMic = std::hypot(tx - wx(p.micX), ty - wz(p.micZ));
            // Wall edge hit check (Prison Architect-style push/pull)
            int hitEdge = -1;
            float bestEdgeD = 12.0f;
            const int nPoly = static_cast<int>(owner_.polyPts_.size());
            for (int i = 0; i < nPoly; ++i)
            {
                const int j = (i + 1) % nPoly;
                const float ax = roomRect_.getX() + owner_.polyPts_[static_cast<size_t>(i)].x * roomRect_.getWidth();
                const float az = roomRect_.getY() + owner_.polyPts_[static_cast<size_t>(i)].y * roomRect_.getHeight();
                const float bx = roomRect_.getX() + owner_.polyPts_[static_cast<size_t>(j)].x * roomRect_.getWidth();
                const float bz = roomRect_.getY() + owner_.polyPts_[static_cast<size_t>(j)].y * roomRect_.getHeight();
                const float ex = bx - ax, ez = bz - az;
                const float l2 = ex * ex + ez * ez;
                const float t = (l2 > 1e-5f) ? juce::jlimit(0.0f, 1.0f, ((tx - ax) * ex + (ty - az) * ez) / l2) : 0.0f;
                const float ed = std::hypot(tx - (ax + ex * t), ty - (az + ez * t));
                if (ed < bestEdgeD) { bestEdgeD = ed; hitEdge = i; }
            }

            if (dSrcHandle < 18.0f) dragMode_ = 5;
            else if (dMicHandle < 18.0f) dragMode_ = 6;
            else if (dCorner < 26.0f)
            {
                dragMode_ = 3;
                resizeStartX_ = e.position.x;
                resizeStartY_ = e.position.y;
                resizeStartW_ = p.width;
                resizeStartD_ = p.depth;
                resizeStartScale_ = juce::jmax(8.0f, scale_);
                resizeOriginX_ = roomRect_.getX();
                resizeOriginY_ = roomRect_.getY();
                resizeLocked_ = true;
            }
            else if (p.sourceMode == 1 && dSrcMid < 18.0f) dragMode_ = 1;
            else if (p.sourceMode == 1 && (dSrcL < 22.0f || dSrcR < 22.0f))
            {
                dragMode_ = (dSrcL <= dSrcR) ? 7 : 8;
                stereoFixedX_ = (dragMode_ == 7) ? rxM : lxM;
            }
            else if (dSrc < 26.0f) dragMode_ = 1;
            else if (dMic < 26.0f) dragMode_ = 2;
            else if ([&]() {
                if (owner_.selectedObs_ >= 0 && owner_.selectedObs_ < p.obsCount) {
                    const int soi = owner_.selectedObs_;
                    const int sci = owner_.obsCat_[soi];
                    const bool isWm = (sci >= 0 && sci < kCatalogCount) && kItemCatalog[sci].wallMount;
                    if (!isWm) {
                        const float ocx = roomRect_.getX() + p.obsX[soi] * scale_;
                        const float ocz = roomRect_.getY() + p.obsZ[soi] * scale_;
                        const float hOff = juce::jmax(p.obsRx[soi], p.obsRz[soi]) * scale_ + 18.0f;
                        const float hx = ocx + std::cos(p.obsAngle[soi]) * hOff;
                        const float hz = ocz + std::sin(p.obsAngle[soi]) * hOff;
                        if (std::hypot(e.position.x - hx, e.position.y - hz) < 16.0f) {
                            dragMode_ = 14;
                            return true;
                        }
                    }
                }
                for (int oi = p.obsCount - 1; oi >= 0; --oi) {
                    const float ocx = roomRect_.getX() + p.obsX[oi] * scale_;
                    const float ocz = roomRect_.getY() + p.obsZ[oi] * scale_;
                    if (std::hypot(e.position.x - ocx, e.position.y - ocz) < juce::jmax(14.0f, juce::jmax(p.obsRx[oi], p.obsRz[oi]) * scale_)) {
                        owner_.selectedObs_ = oi;
                        dragMode_ = 13;
                        owner_.syncState();
                        return true;
                    }
                }
                return false;
            }()) {}
            else if (hitVert >= 0) { dragVertex_ = hitVert; dragMode_ = 4; }
            else if (hitEdge >= 0)
            {
                owner_.selectedWall_ = hitEdge;
                owner_.syncState();
                dragMode_ = 9;
                dragEdge_ = hitEdge;
                edgeOrigPts_ = owner_.polyPts_;
                edgeStartX_ = (tx - roomRect_.getX()) / scale_;
                edgeStartZ_ = (ty - roomRect_.getY()) / scale_;
                const int j = (hitEdge + 1) % nPoly;
                const float ax = edgeOrigPts_[static_cast<size_t>(hitEdge)].x * p.width;
                const float az = edgeOrigPts_[static_cast<size_t>(hitEdge)].y * p.depth;
                const float bx = edgeOrigPts_[static_cast<size_t>(j)].x * p.width;
                const float bz = edgeOrigPts_[static_cast<size_t>(j)].y * p.depth;
                const float elen = std::max(1e-4f, std::hypot(bx - ax, bz - az));
                edgeNx_ = -(bz - az) / elen;
                edgeNz_ =  (bx - ax) / elen;
                edgeDeltaM_ = 0.0f;
            }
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
            if (dragMode_ == 10 && zRect_.getWidth() > 20.0f && zRect_.getHeight() > 20.0f)
            {
                p.srcZ = juce::jlimit(0.3f, p.depth - 0.3f, ((e.position.x - zRect_.getX()) / zRect_.getWidth()) * p.depth);
                p.srcY = juce::jlimit(0.3f, p.height - 0.25f, ((zRect_.getBottom() - e.position.y) / zRect_.getHeight()) * p.height);
                owner_.syncState();
                return;
            }
            if (dragMode_ == 11 && zRect_.getWidth() > 20.0f && zRect_.getHeight() > 20.0f)
            {
                p.micZ = juce::jlimit(0.3f, p.depth - 0.3f, ((e.position.x - zRect_.getX()) / zRect_.getWidth()) * p.depth);
                p.micY = juce::jlimit(0.3f, p.height - 0.25f, ((zRect_.getBottom() - e.position.y) / zRect_.getHeight()) * p.height);
                owner_.syncState();
                return;
            }
            if (dragMode_ == 12)
            {
                const float availH = juce::jmax(100.0f, static_cast<float>(getHeight()) - 180.0f);
                const float frac = juce::jlimit(0.18f, 1.0f, (zRect_.getBottom() - e.position.y) / availH);
                p.height = juce::jlimit(2.0f, 18.0f, frac * 12.0f);
                p.srcY = juce::jlimit(0.3f, p.height - 0.25f, p.srcY);
                p.micY = juce::jlimit(0.3f, p.height - 0.25f, p.micY);
                owner_.syncState();
                return;
            }
            if (dragMode_ == 1)
            {
                p.srcX = juce::jlimit(0.3f, p.width - 0.3f, (e.position.x - roomRect_.getX()) / scale_);
                p.srcZ = juce::jlimit(0.3f, p.depth - 0.3f, (e.position.y - roomRect_.getY()) / scale_);
                owner_.syncState();
            }
            else if (dragMode_ == 7)
            {
                const float curX = juce::jlimit(0.2f, stereoFixedX_ - 0.2f, (e.position.x - roomRect_.getX()) / scale_);
                p.srcX = 0.5f * (curX + stereoFixedX_);
                p.srcWidth = juce::jlimit(0.2f, juce::jmin(6.0f, p.width - 0.4f), stereoFixedX_ - curX);
                p.srcZ = juce::jlimit(0.3f, p.depth - 0.3f, (e.position.y - roomRect_.getY()) / scale_);
                owner_.widthSlider_.setValue(p.srcWidth, juce::dontSendNotification);
                owner_.syncState();
            }
            else if (dragMode_ == 8)
            {
                const float curX = juce::jlimit(stereoFixedX_ + 0.2f, p.width - 0.2f, (e.position.x - roomRect_.getX()) / scale_);
                p.srcX = 0.5f * (stereoFixedX_ + curX);
                p.srcWidth = juce::jlimit(0.2f, juce::jmin(6.0f, p.width - 0.4f), curX - stereoFixedX_);
                p.srcZ = juce::jlimit(0.3f, p.depth - 0.3f, (e.position.y - roomRect_.getY()) / scale_);
                owner_.widthSlider_.setValue(p.srcWidth, juce::dontSendNotification);
                owner_.syncState();
            }
            else if (dragMode_ == 13 && owner_.selectedObs_ >= 0 && owner_.selectedObs_ < p.obsCount)
            {
                const int oi = owner_.selectedObs_;
                p.obsX[oi] = juce::jlimit(0.2f, p.width - 0.2f, (e.position.x - roomRect_.getX()) / scale_);
                p.obsZ[oi] = juce::jlimit(0.2f, p.depth - 0.2f, (e.position.y - roomRect_.getY()) / scale_);
                const int ci = owner_.obsCat_[oi];
                if (ci >= 0 && ci < kCatalogCount) {
                    const auto& def = kItemCatalog[ci];
                    if (def.wallMount || def.wallSnap) owner_.snapObsToWallIfNeeded(oi, def.wallMount, def.wallSnap);
                }
                owner_.separateSolidObstacle(oi);
                owner_.syncState();
            }
            else if (dragMode_ == 14 && owner_.selectedObs_ >= 0 && owner_.selectedObs_ < p.obsCount)
            {
                const int oi = owner_.selectedObs_;
                const float ocx = roomRect_.getX() + p.obsX[oi] * scale_;
                const float ocz = roomRect_.getY() + p.obsZ[oi] * scale_;
                if (p.obsShape[oi] == 0) {
                    const int ci = owner_.obsCat_[oi];
                    const float minR = (ci >= 0 && ci < kCatalogCount) ? kItemCatalog[ci].minRx : 0.15f;
                    const float maxR = (ci >= 0 && ci < kCatalogCount) ? kItemCatalog[ci].maxRx : 2.00f;
                    const float rM = juce::jlimit(minR, maxR, (std::hypot(e.position.x - ocx, e.position.y - ocz) - 18.0f) / juce::jmax(1.0f, scale_));
                    p.obsRx[oi] = rM;
                    p.obsRz[oi] = rM;
                } else {
                    p.obsAngle[oi] = std::atan2(e.position.y - ocz, e.position.x - ocx);
                }
                owner_.syncState();
            }
            else if (dragMode_ == 9 && dragEdge_ >= 0 && !edgeOrigPts_.empty())
            {
                const float curX = (e.position.x - roomRect_.getX()) / scale_;
                const float curZ = (e.position.y - roomRect_.getY()) / scale_;
                const float rawDelta = (curX - edgeStartX_) * edgeNx_ + (curZ - edgeStartZ_) * edgeNz_;
                edgeDeltaM_ = std::round(rawDelta * 10.0f) * 0.1f; // 0.1m magnetic snap
                const int nPoly = static_cast<int>(owner_.polyPts_.size());
                const int i0 = dragEdge_;
                const int i1 = (dragEdge_ + 1) % nPoly;
                const float offX = edgeNx_ * edgeDeltaM_ / std::max(0.5f, p.width);
                const float offZ = edgeNz_ * edgeDeltaM_ / std::max(0.5f, p.depth);
                owner_.polyPts_[static_cast<size_t>(i0)].x = juce::jlimit(-0.45f, 1.45f, edgeOrigPts_[static_cast<size_t>(i0)].x + offX);
                owner_.polyPts_[static_cast<size_t>(i0)].y = juce::jlimit(-0.45f, 1.45f, edgeOrigPts_[static_cast<size_t>(i0)].y + offZ);
                owner_.polyPts_[static_cast<size_t>(i1)].x = juce::jlimit(-0.45f, 1.45f, edgeOrigPts_[static_cast<size_t>(i1)].x + offX);
                owner_.polyPts_[static_cast<size_t>(i1)].y = juce::jlimit(-0.45f, 1.45f, edgeOrigPts_[static_cast<size_t>(i1)].y + offZ);
                invalidateClutter();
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
                const float nw = juce::jlimit(2.0f, 80.0f, resizeStartW_ + dxM);
                const float nd = juce::jlimit(2.0f, 80.0f, resizeStartD_ + dyM);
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

        void mouseUp(const juce::MouseEvent&) override { dragMode_ = 0; dragVertex_ = -1; dragEdge_ = -1; resizeLocked_ = false; repaint(); }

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


        void rebuildClutterIfNeeded()
        {
            // Fixed pseudo-random clutter dots removed; only user-added customObs bounce particles.
            clutterItems_.clear();
            lastClutterCount_ = 0;
            return;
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
                const int numRays = (inten > 0.65f) ? 6 : ((inten > 0.35f) ? 4 : 3);
                const float tailLen = baseTail * (0.55f + 0.65f * inten);
                const float sHead = pl.dist;
                const float sTail = sHead - tailLen;

                // Loudness -> color depth: quiet=pale soft, loud=deep vivid saturated
                const juce::Colour paleDir = em.isR ? juce::Colour(0xfffecdd3) : juce::Colour(0xfffef08a);
                const juce::Colour deepDir = em.isR ? juce::Colour(0xffe11d48) : juce::Colour(0xffd97706);
                const juce::Colour dirCol = paleDir.interpolatedWith(deepDir, inten);
                const juce::Colour refCol = juce::Colour(0xffbae6fd).interpolatedWith(juce::Colour(0xff0284c7), inten);
                const float distFade = std::pow(juce::jlimit(0.0f, 1.0f, 1.0f - (sHead / pl.maxDist)), 1.65f);
                const float alphaGain = (0.18f + 0.34f * inten) * distFade;
                if (alphaGain < 0.02f) continue;

                for (int r = 0; r < numRays; ++r)
                {
                    const float baseAim = std::atan2(std::cos(p.srcYaw), std::sin(p.srcYaw));
                    const float spread = juce::degreesToRadians(52.0f);
                    // Symmetric ray pattern: forward fan plus evenly balanced side/rear rays
                    float angle = baseAim;
                    if (numRays >= 6) {
                        static constexpr float kSymOffsets[6] = { -1.0f, -0.52f, -0.17f, 0.17f, 0.52f, 1.0f };
                        const float o = kSymOffsets[r % 6];
                        angle = (std::fabs(o) >= 0.99f)
                            ? baseAim + (o > 0.0f ? 1.0f : -1.0f) * juce::degreesToRadians(128.0f)
                            : baseAim + o * spread * 1.8f;
                    } else {
                        const float frac = (numRays > 1) ? (static_cast<float>(r) / static_cast<float>(numRays - 1) - 0.5f) : 0.0f;
                        angle = baseAim + frac * spread * 2.0f;
                    }
                    float ox = em.x, oz = em.z;
                    float dx = std::cos(angle), dz = std::sin(angle);
                    float distSoFar = 0.0f;
                    const int maxBounces = (inten > 0.45f) ? 3 : 2;

                    for (int bounce = 0; bounce < maxBounces && distSoFar < pl.maxDist; ++bounce)
                    {
                        float bestT = 1e9f;
                        float hitNx = 0.0f, hitNz = 0.0f;
                        int hitWallIdx = -1;
                        float hitWallU = 0.0f;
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
                                hitWallIdx = i;
                                hitWallU = u;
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
                        // Check ray intersections with user-added custom obstacles (circle & rotated OBB)
                        for (int oi = 0; oi < p.obsCount; ++oi)
                        {
                            if ((p.obsMat[oi] & 0x80) != 0) continue; // skip ceiling lamps
                            const float cx = p.obsX[oi], cz = p.obsZ[oi];
                            if (p.obsShape[oi] == 0)
                            {
                                const float rad = juce::jmax(0.08f, juce::jmax(p.obsRx[oi], p.obsRz[oi]));
                                const float lx = ox - cx, lz = oz - cz;
                                const float b = lx * dx + lz * dz;
                                const float c = lx * lx + lz * lz - rad * rad;
                                const float disc = b * b - c;
                                if (disc <= 0.0f) continue;
                                const float t = -b - std::sqrt(disc);
                                if (t > 1e-3f && t < bestT)
                                {
                                    bestT = t;
                                    const float hx = ox + dx * t, hz = oz + dz * t;
                                    const float inv = 1.0f / juce::jmax(1e-4f, std::hypot(hx - cx, hz - cz));
                                    hitNx = (hx - cx) * inv; hitNz = (hz - cz) * inv;
                                    hitClutter = true;
                                }
                            }
                            else
                            {
                                const float ca = std::cos(p.obsAngle[oi]), sa = std::sin(p.obsAngle[oi]);
                                const float rx = juce::jmax(0.05f, p.obsRx[oi]), rz = juce::jmax(0.05f, p.obsRz[oi]);
                                const float relX = ox - cx, relZ = oz - cz;
                                const float loX = relX * ca + relZ * sa;
                                const float loZ = -relX * sa + relZ * ca;
                                const float ldX = dx * ca + dz * sa;
                                const float ldZ = -dx * sa + dz * ca;
                                float tMin = -1e9f, tMax = 1e9f, nLocX = 0.0f, nLocZ = 0.0f;
                                if (std::fabs(ldX) > 1e-6f) {
                                    float tx1 = (-rx - loX) / ldX, tx2 = (rx - loX) / ldX;
                                    float n1 = -1.0f;
                                    if (tx1 > tx2) { std::swap(tx1, tx2); n1 = 1.0f; }
                                    if (tx1 > tMin) { tMin = tx1; nLocX = n1; nLocZ = 0.0f; }
                                    tMax = juce::jmin(tMax, tx2);
                                } else if (loX < -rx || loX > rx) continue;
                                if (std::fabs(ldZ) > 1e-6f) {
                                    float tz1 = (-rz - loZ) / ldZ, tz2 = (rz - loZ) / ldZ;
                                    float n1 = -1.0f;
                                    if (tz1 > tz2) { std::swap(tz1, tz2); n1 = 1.0f; }
                                    if (tz1 > tMin) { tMin = tz1; nLocX = 0.0f; nLocZ = n1; }
                                    tMax = juce::jmin(tMax, tz2);
                                } else if (loZ < -rz || loZ > rz) continue;
                                if (tMax >= tMin && tMin > 1e-3f && tMin < bestT)
                                {
                                    bestT = tMin;
                                    hitNx = nLocX * ca - nLocZ * sa;
                                    hitNz = nLocX * sa + nLocZ * ca;
                                    hitClutter = true;
                                }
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
                            g.setColour(refCol.withAlpha((1.0f - k) * 0.50f * alphaGain));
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
                                const float bounceAtt = (bounce == 0) ? 1.0f : (bounce == 1 ? 0.52f : 0.24f);
                                g.setColour(baseCol.withAlpha(life * life * bounceAtt * 0.85f * alphaGain));
                                g.drawLine(wx(ox + (nx - ox) * fa), wz(oz + (nz - oz) * fa),
                                           wx(ox + (nx - ox) * fb), wz(oz + (nz - oz) * fb),
                                           (0.6f + 0.5f * inten) * (0.5f + 0.5f * distFade) + life * (0.7f + 0.6f * inten));
                            }
                        }

                        if (sHead >= d0 && sHead <= d1 && bestT > 1e-4f)
                        {
                            const float fh = (sHead - d0) / bestT;
                            const float hx = wx(ox + (nx - ox) * fh);
                            const float hz = wz(oz + (nz - oz) * fh);
                            const juce::Colour headCol = (bounce == 0) ? dirCol : refCol;
                            const float bounceAtt = (bounce == 0) ? 1.0f : (bounce == 1 ? 0.56f : 0.28f);
                            const float szScale = (0.55f + 0.45f * distFade) * (0.65f + 0.35f * bounceAtt);
                            const float haloR = (3.2f + 3.2f * inten) * szScale;
                            const float coreR = (1.3f + 1.2f * inten) * szScale;
                            g.setColour(headCol.withAlpha(0.42f * bounceAtt * alphaGain));
                            g.fillEllipse(hx - haloR, hz - haloR, haloR * 2.0f, haloR * 2.0f);
                            g.setColour(headCol.interpolatedWith(juce::Colours::white, 0.35f + 0.35f * (1.0f - inten)).withAlpha(0.95f * bounceAtt * alphaGain));
                            g.fillEllipse(hx - coreR, hz - coreR, coreR * 2.0f, coreR * 2.0f);
                        }

                        // Open doorway / window escape: particle exits cleanly instead of bouncing off empty air
                        if (!hitClutter && hitWallIdx >= 0)
                        {
                            bool escapedOut = false;
                            for (int k = 0; k < p.openingCount; ++k)
                            {
                                if (static_cast<int>(p.openingWall[k]) == hitWallIdx
                                    && hitWallU >= p.openingT0[k] && hitWallU <= p.openingT1[k])
                                {
                                    const uint8_t curt = p.openingCurtain[k];
                                    const float orat = juce::jlimit(0.0f, 1.0f, p.openingOpen[k]);
                                    if (curt != 2 && orat * (curt == 1 ? 0.55f : 1.0f) >= 0.45f)
                                    {
                                        escapedOut = true;
                                        break;
                                    }
                                }
                            }
                            if (escapedOut) break;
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
            if (resizeLocked_)
            {
                scale_ = resizeStartScale_;
                roomRect_.setBounds(resizeOriginX_, resizeOriginY_, p.width * scale_, p.depth * scale_);
                return;
            }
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

        void drawFullElevation(juce::Graphics& g, float w, float h)
        {
            const auto& p = owner_.params_;
            g.setColour(juce::Colour(0xff0b0f14));
            g.fillAll();
            const float padL = w * 0.12f, padR = w * 0.12f, padT = 74.0f, padB = 110.0f;
            const float availW = juce::jmax(120.0f, w - padL - padR);
            const float availH = juce::jmax(100.0f, h - padT - padB);
            const float sc = juce::jmin(availW / p.depth, availH / juce::jmax(3.5f, p.height * 1.15f));
            const float aspect = p.depth / juce::jmax(1.0f, p.height);
            const float yExag = (aspect > 5.0f) ? juce::jmin(2.2f, aspect / 4.2f) : 1.0f;
            const float rw = p.depth * sc;
            const float rh = juce::jmin(availH * 0.72f, p.height * sc * yExag);
            zRect_.setBounds(padL + (availW - rw) * 0.5f, padT + (availH - rh) * 0.55f, rw, rh);

            g.setColour(juce::Colour(0x1694a3b8));
            const float step = juce::jmax(18.0f, sc);
            for (float gx = std::fmod(zRect_.getX(), step); gx < w; gx += step)
                g.drawVerticalLine(static_cast<int>(gx), 0.0f, h);
            for (float gy = std::fmod(zRect_.getY(), step); gy < h; gy += step)
                g.drawHorizontalLine(static_cast<int>(gy), 0.0f, w);

            const float lx = zRect_.getX(), rx = zRect_.getRight();
            const float by = zRect_.getBottom(), ty = zRect_.getY();
            const float peakY = ty - juce::jmin(26.0f, rh * 0.16f);
            juce::Path path;
            path.startNewSubPath(lx, by);
            path.lineTo(lx, ty);
            if (p.ceilShape == 1) { path.lineTo(0.5f * (lx + rx), peakY); path.lineTo(rx, ty); }
            else if (p.ceilShape == 2) { path.quadraticTo(0.5f * (lx + rx), peakY - 10.0f, rx, ty); }
            else { path.lineTo(rx, ty); }
            path.lineTo(rx, by);
            path.closeSubPath();
            g.setColour(juce::Colour(0x660f172a));
            g.fillPath(path);
            g.setColour(juce::Colour(0xff38bdf8));
            g.strokePath(path, juce::PathStrokeType(2.2f));

            const float sx = lx + juce::jlimit(0.05f, 0.95f, p.srcZ / p.depth) * rw;
            const float sy = by - juce::jlimit(0.05f, 0.92f, p.srcY / p.height) * rh;
            const float mx = lx + juce::jlimit(0.05f, 0.95f, p.micZ / p.depth) * rw;
            const float my = by - juce::jlimit(0.05f, 0.92f, p.micY / p.height) * rh;

            // Match ceiling height model with mini PIP (0=flat, 1=gable, 2=arch)
            auto ceilAtZ = [&](float zm) -> float {
                const float u = juce::jlimit(0.0f, 1.0f, zm / juce::jmax(0.5f, p.depth));
                if (p.ceilShape == 1) return p.height * (0.88f + 0.24f * (1.0f - std::fabs(u - 0.5f) * 2.0f));
                if (p.ceilShape == 2) return p.height * (0.92f + 0.22f * std::sin(u * 3.14159265f));
                return p.height;
            };
            auto toZx = [&](float zm) { return lx + juce::jlimit(0.0f, 1.0f, zm / juce::jmax(0.5f, p.depth)) * rw; };
            auto toZy = [&](float ym) { return by - juce::jlimit(0.0f, 1.25f, ym / juce::jmax(0.5f, p.height)) * rh; };

            // Draw user-added obstacles projected onto Z-Y cross section (matches mini PIP)
            for (int oi = 0; oi < p.obsCount; ++oi) {
                const bool isCeil = (p.obsMat[oi] & 0x80u) != 0;
                const float ox0 = toZx(p.obsZ[oi] - p.obsRz[oi]);
                const float ox1 = toZx(p.obsZ[oi] + p.obsRz[oi]);
                const float ow = juce::jmax(4.0f, ox1 - ox0);
                const float ch = ceilAtZ(p.obsZ[oi]);
                float ybM = 0.0f, ytM = 1.0f;
                SandboxReverbPanel::getItemHeightRange(owner_.obsCat_[oi], isCeil, p.obsShape[oi], ch, ybM, ytM);
                const float oyTop = toZy(ytM);
                const float oyBot = toZy(ybM);
                const juce::Colour mc = matColour(p.obsMat[oi] & 0x0F);
                g.setColour(mc.withAlpha(0.28f));
                g.fillRect(ox0, oyTop, ow, juce::jmax(3.0f, oyBot - oyTop));
                g.setColour(mc.withAlpha(0.68f));
                g.drawRect(ox0, oyTop, ow, juce::jmax(3.0f, oyBot - oyTop), 1.0f);
            }

            // Full 10-ray multi-bounce Z-Y tracing + live animated particle pulses (matching floorplan!)
            constexpr int kNumZRays = 10;
            constexpr int kMaxZBounces = 4;
            const float zMaxSpan = juce::jmax(6.0f, p.depth + p.height) * 2.1f;
            for (int r = 0; r < kNumZRays; ++r) {
                const float frac = (static_cast<float>(r) + 0.5f) / static_cast<float>(kNumZRays);
                const float ang = (frac - 0.5f) * 2.0f * juce::MathConstants<float>::pi;
                float oz = juce::jlimit(0.1f, p.depth - 0.1f, p.srcZ);
                float oy = juce::jlimit(0.1f, ceilAtZ(oz) - 0.1f, p.srcY);
                float dz = std::cos(ang), dy = std::sin(ang);
                float distSoFar = 0.0f;
                float segAlpha = 0.58f;

                for (int b = 0; b < kMaxZBounces && distSoFar < zMaxSpan; ++b) {
                    float bestT = 1e9f, nz = 0.0f, ny = 0.0f;
                    if (dz < -1e-4f) { float t = -oz / dz; if (t > 1e-3f && t < bestT) { bestT = t; nz = 1.0f; ny = 0.0f; } }
                    if (dz >  1e-4f) { float t = (p.depth - oz) / dz; if (t > 1e-3f && t < bestT) { bestT = t; nz = -1.0f; ny = 0.0f; } }
                    if (dy < -1e-4f) { float t = -oy / dy; if (t > 1e-3f && t < bestT) { bestT = t; nz = 0.0f; ny = 1.0f; } }
                    // Ceiling hit (supports flat / gable / arch)
                    if (dy > 1e-4f || p.ceilShape != 0) {
                        const float hHere = ceilAtZ(oz);
                        float tCeil = (dy > 1e-4f) ? (hHere - oy) / dy : 1e9f;
                        if (tCeil > 1e-3f && tCeil < bestT) {
                            const float hzTest = juce::jlimit(0.0f, p.depth, oz + dz * tCeil);
                            const float hAt = ceilAtZ(hzTest);
                            if (dy > 1e-4f) {
                                float t2 = (hAt - oy) / dy;
                                if (t2 > 1e-3f && t2 < bestT) {
                                    bestT = t2;
                                    const float dh = ceilAtZ(juce::jlimit(0.0f, p.depth, hzTest + 0.08f))
                                                   - ceilAtZ(juce::jlimit(0.0f, p.depth, hzTest - 0.08f));
                                    const float inv = 1.0f / std::hypot(dh, 0.16f);
                                    nz = dh * inv; ny = -0.16f * inv;
                                }
                            }
                        }
                    }
                    // Exact ray-AABB collision with projected obstacles in Z-Y (no pass-through!)
                    for (int oi = 0; oi < p.obsCount; ++oi) {
                        const bool isCeil = (p.obsMat[oi] & 0x80u) != 0;
                        const float zMin = p.obsZ[oi] - p.obsRz[oi];
                        const float zMax = p.obsZ[oi] + p.obsRz[oi];
                        const float ch = ceilAtZ(p.obsZ[oi]);
                        float yBot = 0.0f, yTop = 1.0f;
                        SandboxReverbPanel::getItemHeightRange(owner_.obsCat_[oi], isCeil, p.obsShape[oi], ch, yBot, yTop);
                        float tMin = 0.0f, tMax = bestT;
                        float hitNz = 0.0f, hitNy = 0.0f;
                        if (std::fabs(dz) < 1e-6f) {
                            if (oz < zMin || oz > zMax) continue;
                        } else {
                            const float invD = 1.0f / dz;
                            float t1 = (zMin - oz) * invD, t2 = (zMax - oz) * invD;
                            float n1 = -1.0f;
                            if (t1 > t2) { std::swap(t1, t2); n1 = 1.0f; }
                            if (t1 > tMin) { tMin = t1; hitNz = n1; hitNy = 0.0f; }
                            tMax = std::min(tMax, t2);
                            if (tMin > tMax) continue;
                        }
                        if (std::fabs(dy) < 1e-6f) {
                            if (oy < yBot || oy > yTop) continue;
                        } else {
                            const float invD = 1.0f / dy;
                            float t1 = (yBot - oy) * invD, t2 = (yTop - oy) * invD;
                            float n1 = -1.0f;
                            if (t1 > t2) { std::swap(t1, t2); n1 = 1.0f; }
                            if (t1 > tMin) { tMin = t1; hitNz = 0.0f; hitNy = n1; }
                            tMax = std::min(tMax, t2);
                            if (tMin > tMax) continue;
                        }
                        if (tMin > 1e-3f && tMin < bestT) {
                            bestT = tMin;
                            nz = hitNz;
                            ny = hitNy;
                        }
                    }
                    if (bestT > 1e5f) break;
                    const float hz = juce::jlimit(0.0f, p.depth, oz + dz * bestT);
                    const float hy = juce::jlimit(0.0f, ceilAtZ(hz), oy + dy * bestT);
                    const float d1 = distSoFar + bestT;

                    // Static ray lines intentionally removed in expanded Z view — draw unified comet-tail particles matching floorplan!
                    const float roomSpan = juce::jmax(p.width, p.depth);
                    const float baseTail = juce::jlimit(1.2f, 5.2f, roomSpan * 0.42f);
                    const float d0 = distSoFar;
                    for (const auto& pl : pulses_) {
                        const float inten = juce::jlimit(0.08f, 1.0f, pl.intensity);
                        const float tailLen = baseTail * (0.55f + 0.65f * inten);
                        const float sHead = pl.dist;
                        const float sTail = sHead - tailLen;
                        if (sHead < d0 || sTail > d1) continue;

                        const juce::Colour paleDir = pl.isR ? juce::Colour(0xfffecdd3) : juce::Colour(0xfffef08a);
                        const juce::Colour deepDir = pl.isR ? juce::Colour(0xffe11d48) : juce::Colour(0xffd97706);
                        const juce::Colour dirCol = paleDir.interpolatedWith(deepDir, inten);
                        const juce::Colour refCol = juce::Colour(0xffbae6fd).interpolatedWith(juce::Colour(0xff0284c7), inten);
                        const float distFade = std::pow(juce::jlimit(0.0f, 1.0f, 1.0f - (sHead / juce::jmax(0.1f, pl.maxDist))), 1.65f);
                        const float alphaGain = (0.18f + 0.34f * inten) * distFade;
                        if (alphaGain < 0.02f) continue;

                        // Bounce ripple ring (matching floorplan)
                        if (b < 3 && sHead >= d1 && sHead <= d1 + tailLen * 0.45f) {
                            const float k = (sHead - d1) / (tailLen * 0.45f);
                            const float rad = (2.5f + 2.0f * inten) + k * (7.0f + 7.0f * inten);
                            g.setColour(refCol.withAlpha((1.0f - k) * 0.50f * alphaGain));
                            g.drawEllipse(toZx(hz) - rad, toZy(hy) - rad, rad * 2.0f, rad * 2.0f, 1.0f + 0.9f * inten);
                        }

                        // 5-step tapered comet tail (matching floorplan)
                        const float ov0 = juce::jmax(d0, sTail);
                        const float ov1 = juce::jmin(d1, sHead);
                        const juce::Colour baseCol = (b == 0) ? dirCol : refCol;
                        if (ov1 > ov0 && bestT > 1e-4f) {
                            const float bounceAtt = (b == 0) ? 1.0f : (b == 1 ? 0.52f : 0.24f);
                            const int steps = 5;
                            for (int st = 0; st < steps; ++st) {
                                const float sa = ov0 + (ov1 - ov0) * (static_cast<float>(st) / steps);
                                const float sb = ov0 + (ov1 - ov0) * (static_cast<float>(st + 1) / steps);
                                const float fa = (sa - d0) / bestT;
                                const float fb = (sb - d0) / bestT;
                                const float life = juce::jlimit(0.0f, 1.0f, (sb - sTail) / tailLen);
                                g.setColour(baseCol.withAlpha(life * life * bounceAtt * 0.85f * alphaGain));
                                g.drawLine(toZx(oz + (hz - oz) * fa), toZy(oy + (hy - oy) * fa),
                                           toZx(oz + (hz - oz) * fb), toZy(oy + (hy - oy) * fb),
                                           (0.6f + 0.5f * inten) * (0.5f + 0.5f * distFade) + life * (0.7f + 0.6f * inten));
                            }
                        }

                        // Glowing halo + bright white-tinted head core (matching floorplan)
                        if (sHead >= d0 && sHead <= d1 && bestT > 1e-4f) {
                            const float fh = (sHead - d0) / bestT;
                            const float px = toZx(oz + (hz - oz) * fh);
                            const float py = toZy(oy + (hy - oy) * fh);
                            const float bounceAtt = (b == 0) ? 1.0f : (b == 1 ? 0.56f : 0.28f);
                            const float szScale = (0.55f + 0.45f * distFade) * (0.65f + 0.35f * bounceAtt);
                            const float haloR = (3.2f + 3.2f * inten) * szScale;
                            const float coreR = (1.3f + 1.2f * inten) * szScale;
                            g.setColour(baseCol.withAlpha(0.42f * bounceAtt * alphaGain));
                            g.fillEllipse(px - haloR, py - haloR, haloR * 2.0f, haloR * 2.0f);
                            g.setColour(baseCol.interpolatedWith(juce::Colours::white, 0.35f + 0.35f * (1.0f - inten)).withAlpha(0.95f * bounceAtt * alphaGain));
                            g.fillEllipse(px - coreR, py - coreR, coreR * 2.0f, coreR * 2.0f);
                        }
                    }

                    const float nd = dz * nz + dy * ny;
                    dz -= 2.0f * nd * nz; dy -= 2.0f * nd * ny;
                    oz = hz + nz * 1e-3f; oy = hy + ny * 1e-3f;
                    distSoFar = d1;
                    segAlpha *= 0.62f;
                }
            }

            // Direct S->M static line removed so only particles fly through the space.

            g.setColour(juce::Colour(0xfff59e0b));
            g.fillEllipse(sx - 10.0f, sy - 10.0f, 20.0f, 20.0f);
            g.setColour(juce::Colour(0xff10b981));
            g.fillEllipse(mx - 10.0f, my - 10.0f, 20.0f, 20.0f);
            g.setColour(juce::Colour(0xff0b0f14));
            g.setFont(juce::Font(juce::FontOptions(10.5f).withStyle("Bold")));
            g.drawText("S", static_cast<int>(sx - 10), static_cast<int>(sy - 10), 20, 20, juce::Justification::centred);
            g.drawText("M", static_cast<int>(mx - 10), static_cast<int>(my - 10), 20, 20, juce::Justification::centred);

            g.setColour(juce::Colour(0xff38bdf8));
            g.setFont(juce::Font(juce::FontOptions(13.0f).withStyle("Bold")));
            g.drawText(juce::String::fromUTF8(u8"Z \u7EB5\u5411\u5256\u9762  ") + juce::String(p.depth, 1) + "m x " + juce::String(p.height, 1) + "m (" + ceilName(p.ceilShape) + u8" \u00B7 \u62D6 S/M \u8C03\u9AD8\u5EA6\u4E0E\u524D\u540E)",
                       14, 10, static_cast<int>(w - 28), 20, juce::Justification::centredLeft);
            g.setColour(juce::Colour(0xff94a3b8));
            g.setFont(juce::Font(juce::FontOptions(11.0f)));
            g.drawText("S Y=" + juce::String(p.srcY, 1) + "m  |  M Y=" + juce::String(p.micY, 1) + juce::String::fromUTF8(u8"m  |  \u70B9\u5DE6\u4E0B\u89D2\u56DE\u4FEF\u89C6\u56FE"),
                       14, 30, static_cast<int>(w - 28), 18, juce::Justification::centredLeft);
        }

        void drawMiniTopDown(juce::Graphics& g, float x, float y, float pw, float ph) const
        {
            const auto& p = owner_.params_;
            g.setColour(juce::Colour(0xdd0f172a));
            g.fillRect(x, y, pw, ph);
            g.setColour(juce::Colour(0xff38bdf8));
            g.drawRect(x, y, pw, ph, 1.2f);
            const float pad = 10.0f;
            const float sc = juce::jmin((pw - pad * 2.0f) / p.width, (ph - 26.0f) / p.depth);
            const float rw = p.width * sc, rd = p.depth * sc;
            const float ox = x + (pw - rw) * 0.5f, oy = y + 8.0f + ((ph - 26.0f) - rd) * 0.5f;
            g.setColour(juce::Colour(0xff38bdf8));
            g.drawRect(ox, oy, rw, rd, 1.2f);
            g.setColour(juce::Colour(0xfff59e0b));
            g.fillEllipse(ox + (p.srcX / p.width) * rw - 3.0f, oy + (p.srcZ / p.depth) * rd - 3.0f, 6.0f, 6.0f);
            g.setColour(juce::Colour(0xff10b981));
            g.fillEllipse(ox + (p.micX / p.width) * rw - 3.0f, oy + (p.micZ / p.depth) * rd - 3.0f, 6.0f, 6.0f);
            g.setColour(juce::Colour(0xffcbd5e1));
            g.setFont(juce::Font(juce::FontOptions(9.5f)));
            g.drawText(juce::String::fromUTF8(u8"\u4FEF\u89C6\u56FE (\u70B9\u51FB\u5207\u56DE)"), static_cast<int>(x + 6), static_cast<int>(y + ph - 16), static_cast<int>(pw - 12), 14, juce::Justification::centredLeft);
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
            else if (p.ceilShape == 2) { path.lineTo(ix, wallTopY + 8); path.quadraticTo(ix + iw * 0.5f, peakY - 5, ix + iw, wallTopY + 8); }
            else { path.lineTo(ix, peakY); path.lineTo(ix + iw, wallTopY + 8); }
            path.lineTo(ix + iw, baseY);
            path.closeSubPath();
            g.setColour(juce::Colour(0xff38bdf8));
            g.strokePath(path, juce::PathStrokeType(1.5f));

            const float ih = baseY - wallTopY;
            auto ceilAtZ = [&](float zm) -> float {
                const float u = juce::jlimit(0.0f, 1.0f, zm / juce::jmax(0.5f, p.depth));
                if (p.ceilShape == 1) return p.height * (0.80f + 0.35f * (1.0f - std::fabs(u - 0.5f) * 2.0f));
                if (p.ceilShape == 2) return p.height * (0.82f + 0.32f * std::sin(u * 3.14159265f));
                if (p.ceilShape == 3) return p.height * (1.15f - 0.35f * u);
                return p.height;
            };
            auto toZx = [&](float zm) { return ix + juce::jlimit(0.0f, 1.0f, zm / juce::jmax(0.5f, p.depth)) * iw; };
            auto toZy = [&](float ym) { return baseY - juce::jlimit(0.0f, 1.25f, ym / juce::jmax(0.5f, p.height)) * ih; };

            // Draw all user-added obstacles projected onto Z-Y cross section
            for (int oi = 0; oi < p.obsCount; ++oi) {
                const bool isCeil = (p.obsMat[oi] & 0x80u) != 0;
                const float ox0 = toZx(p.obsZ[oi] - p.obsRz[oi]);
                const float ox1 = toZx(p.obsZ[oi] + p.obsRz[oi]);
                const float ow = juce::jmax(3.0f, ox1 - ox0);
                const float ch = ceilAtZ(p.obsZ[oi]);
                float ybM = 0.0f, ytM = 1.0f;
                SandboxReverbPanel::getItemHeightRange(owner_.obsCat_[oi], isCeil, p.obsShape[oi], ch, ybM, ytM);
                const float oyTop = toZy(ytM);
                const float oyBot = toZy(ybM);
                const juce::Colour mc = matColour(p.obsMat[oi] & 0x0F);
                g.setColour(isCeil ? mc.withAlpha(0.35f) : mc.withAlpha(0.55f));
                g.fillRect(ox0, oyTop, ow, juce::jmax(2.0f, oyBot - oyTop));
                g.setColour(mc.withAlpha(0.90f));
                g.drawRect(ox0, oyTop, ow, juce::jmax(2.0f, oyBot - oyTop), 0.9f);
            }

            // 1:1 vertical Y-Z particle reflection paths (floor + ceiling + walls + customObs)
            constexpr int kNumZRays = 10;
            constexpr float kGolden = 2.39996323f;
            for (int r = 0; r < kNumZRays; ++r) {
                const float yFrac = 1.0f - (2.0f * (static_cast<float>(r) + 0.5f) / static_cast<float>(kNumZRays));
                const float radXZ = std::sqrt(juce::jmax(0.0f, 1.0f - yFrac * yFrac));
                const float th = kGolden * static_cast<float>(r) + p.srcYaw;
                float oz = p.srcZ, oy = juce::jlimit(0.15f, p.height - 0.15f, p.srcY);
                float dz = std::sin(th) * radXZ, dy = yFrac;
                const float norm = std::hypot(dz, dy);
                if (norm < 1e-4f) continue;
                dz /= norm; dy /= norm;
                float alpha = 0.42f;
                for (int b = 0; b < 4; ++b) {
                    float bestT = 1e9f, nz = 0.0f, ny = 0.0f;
                    if (dy < -1e-4f) { const float t = -oy / dy; if (t > 1e-3f && t < bestT) { bestT = t; nz = 0.0f; ny = 1.0f; } }
                    if (dy >  1e-4f) {
                        const float tc = (ceilAtZ(oz) - oy) / dy;
                        if (tc > 1e-3f && tc < bestT) {
                            const float tc2 = (ceilAtZ(oz + dz * tc) - oy) / dy;
                            if (tc2 > 1e-3f && tc2 < bestT) { bestT = tc2; nz = 0.0f; ny = -1.0f; }
                        }
                    }
                    if (dz < -1e-4f) { const float t = -oz / dz; if (t > 1e-3f && t < bestT) { bestT = t; nz = 1.0f; ny = 0.0f; } }
                    if (dz >  1e-4f) { const float t = (p.depth - oz) / dz; if (t > 1e-3f && t < bestT) { bestT = t; nz = -1.0f; ny = 0.0f; } }
                    for (int oi = 0; oi < p.obsCount; ++oi) {
                        if ((p.obsMat[oi] & 0x80u) != 0) continue;
                        const float zMin = p.obsZ[oi] - p.obsRz[oi], zMax = p.obsZ[oi] + p.obsRz[oi];
                        const float yTop = (p.obsShape[oi] == 0) ? ceilAtZ(p.obsZ[oi]) : juce::jmin(ceilAtZ(p.obsZ[oi]) * 0.65f, 2.2f);
                        if (dz > 1e-4f && oz < zMin) {
                            const float t = (zMin - oz) / dz, hy = oy + dy * t;
                            if (t > 1e-3f && t < bestT && hy >= 0.0f && hy <= yTop) { bestT = t; nz = -1.0f; ny = 0.0f; }
                        } else if (dz < -1e-4f && oz > zMax) {
                            const float t = (zMax - oz) / dz, hy = oy + dy * t;
                            if (t > 1e-3f && t < bestT && hy >= 0.0f && hy <= yTop) { bestT = t; nz = 1.0f; ny = 0.0f; }
                        }
                    }
                    // Exact ray-AABB collision with projected obstacles in Z-Y (no pass-through!)
                    for (int oi = 0; oi < p.obsCount; ++oi) {
                        const bool isCeil = (p.obsMat[oi] & 0x80u) != 0;
                        const float zMin = p.obsZ[oi] - p.obsRz[oi];
                        const float zMax = p.obsZ[oi] + p.obsRz[oi];
                        const float ch = ceilAtZ(p.obsZ[oi]);
                        float yBot = 0.0f, yTop = 1.0f;
                        SandboxReverbPanel::getItemHeightRange(owner_.obsCat_[oi], isCeil, p.obsShape[oi], ch, yBot, yTop);
                        float tMin = 0.0f, tMax = bestT;
                        float hitNz = 0.0f, hitNy = 0.0f;
                        if (std::fabs(dz) < 1e-6f) {
                            if (oz < zMin || oz > zMax) continue;
                        } else {
                            const float invD = 1.0f / dz;
                            float t1 = (zMin - oz) * invD, t2 = (zMax - oz) * invD;
                            float n1 = -1.0f;
                            if (t1 > t2) { std::swap(t1, t2); n1 = 1.0f; }
                            if (t1 > tMin) { tMin = t1; hitNz = n1; hitNy = 0.0f; }
                            tMax = std::min(tMax, t2);
                            if (tMin > tMax) continue;
                        }
                        if (std::fabs(dy) < 1e-6f) {
                            if (oy < yBot || oy > yTop) continue;
                        } else {
                            const float invD = 1.0f / dy;
                            float t1 = (yBot - oy) * invD, t2 = (yTop - oy) * invD;
                            float n1 = -1.0f;
                            if (t1 > t2) { std::swap(t1, t2); n1 = 1.0f; }
                            if (t1 > tMin) { tMin = t1; hitNz = 0.0f; hitNy = n1; }
                            tMax = std::min(tMax, t2);
                            if (tMin > tMax) continue;
                        }
                        if (tMin > 1e-3f && tMin < bestT) {
                            bestT = tMin;
                            nz = hitNz;
                            ny = hitNy;
                        }
                    }
                    if (bestT > 1e8f) break;
                    const float hz = oz + dz * bestT, hy = oy + dy * bestT;
                    g.setColour((b == 0 ? juce::Colour(0xfff59e0b) : juce::Colour(0xff38bdf8)).withAlpha(alpha));
                    g.drawLine(toZx(oz), toZy(oy), toZx(hz), toZy(hy), b == 0 ? 1.0f : 0.75f);
                    const float nd = dz * nz + dy * ny;
                    dz -= 2.0f * nd * nz; dy -= 2.0f * nd * ny;
                    oz = hz + nz * 1e-3f; oy = hy + ny * 1e-3f;
                    alpha *= 0.62f;
                }
            }

            const float sy = baseY - juce::jlimit(0.1f, 0.85f, p.srcY / p.height) * ih;
            const float my = baseY - juce::jlimit(0.1f, 0.85f, p.micY / p.height) * ih;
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
        float resizeOriginX_ = 0.0f, resizeOriginY_ = 0.0f;
        bool  resizeLocked_ = false;
        float stereoFixedX_ = 2.75f;
        int   dragEdge_ = -1;
        float edgeStartX_ = 0.0f, edgeStartZ_ = 0.0f;
        float edgeNx_ = 0.0f, edgeNz_ = 1.0f, edgeDeltaM_ = 0.0f;
        std::vector<juce::Point<float>> edgeOrigPts_;
        bool zViewMode_ = false;
        juce::Rectangle<float> insetRect_;
        juce::Rectangle<float> zRect_;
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
    bool suppressSend_ = false;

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
    juce::TextButton qualityBtn_;
    juce::TextButton selWallMatBtn_, addWinBtn_{juce::String::fromUTF8(u8"+\u7A97")}, addGlassDoorBtn_{juce::String::fromUTF8(u8"+\u73BB\u7483\u95E8")}, addDoorwayBtn_{juce::String::fromUTF8(u8"+\u95E8\u6D1E")};
    juce::TextButton curtainBtn_, openRatioBtn_, delOpeningBtn_{juce::String::fromUTF8(u8"\u5220\u5F00\u53E3")}, delObsBtn_{juce::String::fromUTF8(u8"\u5220\u5BB6\u5177")}, resetSceneBtn_{juce::String::fromUTF8(u8"\u590D\u539F")};
    std::vector<std::unique_ptr<juce::TextButton>> itemBtns_;
    int selectedWall_ = 0;
    int selectedObs_ = -1;
    int obsCat_[12] = { 0 };
};
