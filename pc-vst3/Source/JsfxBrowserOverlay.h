#pragma once
#include <JuceHeader.h>
#include <vector>
#include <unordered_map>
#include <set>
#include <unordered_set>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <functional>

namespace remotejsfx {

struct JsfxLibraryEntry
{
    juce::String path;
    juce::String name;       // desc: or filename
    juce::String category;   // EQ, Comp, Strip, Reverb, Drive, Meter, Other
    juce::String vendor;
    juce::String relFolder;
    int sliderCount = 0;
    int64_t modTimeMs = 0;
    bool isNew = false;
    bool isFavorite = false;
};

class JsfxLibraryIndex
{
public:
    static JsfxLibraryIndex& instance()
    {
        static JsfxLibraryIndex inst;
        return inst;
    }

    juce::File getConfigDir() const
    {
        auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                       .getChildFile("RemoteJSFX");
        if (!dir.exists()) dir.createDirectory();
        return dir;
    }

    juce::File getThumbsDir() const
    {
        // v8.39: Fresh thumbs_v2 cache to replace pre-v8.34 stretched/letterboxed thumbnails
        auto dir = getConfigDir().getChildFile("thumbs_v2");
        if (!dir.exists()) dir.createDirectory();
        return dir;
    }

    juce::File getIndexFile() const { return getConfigDir().getChildFile("jsfx_browser.json"); }

    juce::File getDefaultReaperEffectsDir() const
    {
#if JUCE_MAC
        auto d = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                     .getChildFile("Library/Application Support/REAPER/Effects");
        if (d.isDirectory()) return d;
#elif JUCE_WINDOWS
        auto d = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                     .getChildFile("REAPER/Effects");
        if (d.isDirectory()) return d;
#endif
        return juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);
    }

    juce::String getRootFolder() const
    {
        std::lock_guard<std::mutex> lk(mutex_);
        return rootFolder_;
    }

    void setRootFolder(const juce::String& folder)
    {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            rootFolder_ = folder;
        }
        save();
    }

    void load()
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (loaded_) return;
        loaded_ = true;

        auto f = getIndexFile();
        if (!f.existsAsFile()) return;
        auto parsed = juce::JSON::parse(f);
        if (!parsed.isObject()) return;
        rootFolder_ = parsed.getProperty("rootFolder", "").toString();

        favorites_.clear();
        if (auto* favArr = parsed.getProperty("favorites", {}).getArray())
            for (const auto& v : *favArr) favorites_.insert(v.toString());

        recent_.clear();
        if (auto* recArr = parsed.getProperty("recent", {}).getArray())
            for (const auto& v : *recArr) recent_.push_back(v.toString());

        entries_.clear();
        if (auto* arr = parsed.getProperty("entries", {}).getArray())
        {
            for (const auto& v : *arr)
            {
                if (!v.isObject()) continue;
                JsfxLibraryEntry e;
                e.path = v.getProperty("path", "").toString();
                e.name = v.getProperty("name", "").toString();
                e.category = v.getProperty("category", "Other").toString();
                e.relFolder = v.getProperty("relFolder", "").toString();
                e.vendor = v.getProperty("vendor", "").toString();
                if (e.vendor.isEmpty()) e.vendor = classifyVendor(e.name, e.relFolder);
                if (e.category != "Strip" && classifyCategory(e.name, e.relFolder) == "Strip")
                    e.category = "Strip";
                e.sliderCount = static_cast<int>(v.getProperty("sliderCount", 0));
                e.modTimeMs = static_cast<int64_t>(v.getProperty("modTimeMs", 0));
                e.isFavorite = favorites_.count(e.path) > 0;
                if (e.path.isNotEmpty()) entries_.push_back(std::move(e));
            }
        }
    }

    void save()
    {
        juce::DynamicObject::Ptr obj = new juce::DynamicObject();
        {
            std::lock_guard<std::mutex> lk(mutex_);
            obj->setProperty("rootFolder", rootFolder_);

            juce::Array<juce::var> favArr;
            for (const auto& p : favorites_) favArr.add(p);
            obj->setProperty("favorites", favArr);

            juce::Array<juce::var> recArr;
            for (const auto& p : recent_) recArr.add(p);
            obj->setProperty("recent", recArr);

            juce::Array<juce::var> arr;
            for (const auto& e : entries_)
            {
                juce::DynamicObject::Ptr eo = new juce::DynamicObject();
                eo->setProperty("path", e.path);
                eo->setProperty("name", e.name);
                eo->setProperty("category", e.category);
                eo->setProperty("vendor", e.vendor);
                eo->setProperty("relFolder", e.relFolder);
                eo->setProperty("sliderCount", e.sliderCount);
                eo->setProperty("modTimeMs", static_cast<double>(e.modTimeMs));
                arr.add(eo.get());
            }
            obj->setProperty("entries", arr);
        }
        getIndexFile().replaceWithText(juce::JSON::toString(juce::var(obj.get()), true));
    }

    void markRecent(const juce::String& path)
    {
        if (path.isEmpty()) return;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            recent_.erase(std::remove(recent_.begin(), recent_.end(), path), recent_.end());
            recent_.insert(recent_.begin(), path);
            if (recent_.size() > 24) recent_.resize(24);
        }
        save();
    }

    void toggleFavorite(const juce::String& path)
    {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (favorites_.count(path) > 0) favorites_.erase(path);
            else favorites_.insert(path);
            for (auto& e : entries_)
                if (e.path == path) e.isFavorite = (favorites_.count(path) > 0);
        }
        save();
    }

    bool isRecent(const juce::String& path) const
    {
        std::lock_guard<std::mutex> lk(mutex_);
        return std::find(recent_.begin(), recent_.end(), path) != recent_.end();
    }

    juce::File getThumbFileForScript(const juce::String& scriptPath) const
    {
        // Prefer sidecar <script>.png if present
        juce::File sf(scriptPath);
        if (sf.existsAsFile())
        {
            auto sidecar = sf.withFileExtension(".png");
            if (sidecar.existsAsFile()) return sidecar;
        }
        const auto hash = juce::String::toHexString(scriptPath.hashCode64());
        return getThumbsDir().getChildFile(hash + ".png");
    }

    void saveSnapshotIfMissing(const juce::String& scriptPath, const juce::Image& img)
    {
        if (scriptPath.isEmpty() || !img.isValid() || img.getWidth() < 32 || img.getHeight() < 24) return;
        auto thumbFile = getThumbFileForScript(scriptPath);
        // Only write to our cache dir, never overwrite a user sidecar PNG
        if (!thumbFile.isAChildOf(getThumbsDir())) return;
        if (thumbFile.existsAsFile()) return;

        // v8.34: Trim near-black letterbox margins and preserve aspect ratio within 320x200
        int minX = img.getWidth(), minY = img.getHeight(), maxX = -1, maxY = -1;
        {
            juce::Image::BitmapData bm(img, juce::Image::BitmapData::readOnly);
            const int step = juce::jmax(1, juce::jmin(img.getWidth(), img.getHeight()) / 120);
            for (int y = 0; y < img.getHeight(); y += step)
            {
                for (int x = 0; x < img.getWidth(); x += step)
                {
                    auto c = bm.getPixelColour(x, y);
                    if (c.getAlpha() > 16 && (c.getRed() + c.getGreen() + c.getBlue()) > 18)
                    {
                        if (x < minX) minX = x;
                        if (y < minY) minY = y;
                        if (x > maxX) maxX = x;
                        if (y > maxY) maxY = y;
                    }
                }
            }
        }
        juce::Image src = img;
        if (maxX > minX + 32 && maxY > minY + 24)
        {
            const int pad = 4;
            const int cx = juce::jmax(0, minX - pad);
            const int cy = juce::jmax(0, minY - pad);
            const int cw = juce::jmin(img.getWidth() - cx, (maxX - minX) + pad * 2);
            const int ch = juce::jmin(img.getHeight() - cy, (maxY - minY) + pad * 2);
            src = img.getClippedImage(juce::Rectangle<int>(cx, cy, cw, ch));
        }
        const float maxW = 320.0f, maxH = 200.0f;
        const float scale = juce::jmin(maxW / static_cast<float>(src.getWidth()),
                                       maxH / static_cast<float>(src.getHeight()));
        const int dstW = juce::jmax(1, juce::roundToInt(src.getWidth() * scale));
        const int dstH = juce::jmax(1, juce::roundToInt(src.getHeight() * scale));
        auto scaled = (dstW != src.getWidth() || dstH != src.getHeight())
            ? src.rescaled(dstW, dstH, juce::Graphics::highResamplingQuality)
            : src;
        juce::FileOutputStream os(thumbFile);
        if (os.openedOk())
        {
            juce::PNGImageFormat png;
            png.writeImageToStream(scaled, os);
        }
    }

    // Incremental scan of the selected root folder (safe to call from background thread)
    int scanIncremental()
    {
        juce::String root;
        std::unordered_map<juce::String, JsfxLibraryEntry> prevMap;
        std::unordered_set<juce::String> favCopy;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            root = rootFolder_;
            favCopy = favorites_;
            for (const auto& e : entries_) prevMap[e.path] = e;
        }

        juce::File rootDir(root);
        if (!rootDir.isDirectory()) return 0;

        std::vector<JsfxLibraryEntry> next;
        int newlyAdded = 0;

        juce::Array<juce::File> files;
        rootDir.findChildFiles(files, juce::File::findFiles, true, "*");
        for (const auto& f : files)
        {
            const auto ext = f.getFileExtension().toLowerCase();
            if (ext == ".jsfx-inc" || ext == ".png" || ext == ".jpg" || ext == ".jpeg"
                || ext == ".txt" || ext == ".md" || ext == ".rpl" || ext == ".dll" || ext == ".vst3")
                continue;
            if (f.getFileName().startsWith(".")) continue;

            const auto fullPath = f.getFullPathName();
            const int64_t mtime = f.getLastModificationTime().toMilliseconds();
            auto pit = prevMap.find(fullPath);
            if (pit != prevMap.end() && pit->second.modTimeMs == mtime)
            {
                auto e = pit->second;
                e.isNew = false;
                e.isFavorite = favCopy.count(fullPath) > 0;
                next.push_back(std::move(e));
                continue;
            }

            const bool isJsfxExt = (ext == ".jsfx");
            // Read header lines to verify desc: (for extensionless JSFX) and count sliders
            juce::String desc;
            int sliderCnt = 0;
            bool hasDesc = false;
            juce::FileInputStream is(f);
            if (!is.openedOk()) continue;
            for (int ln = 0; ln < 60 && !is.isExhausted(); ++ln)
            {
                auto line = is.readNextLine().trim();
                if (line.startsWithIgnoreCase("desc:"))
                {
                    desc = line.substring(5).trim();
                    hasDesc = true;
                }
                else if (line.startsWithIgnoreCase("slider") && line.containsChar(':'))
                {
                    ++sliderCnt;
                }
                else if (line.startsWith("@init") || line.startsWith("@sample") || line.startsWith("@block"))
                {
                    break;
                }
            }
            if (!isJsfxExt && !hasDesc) continue;

            JsfxLibraryEntry e;
            e.path = fullPath;
            e.name = desc.isNotEmpty() ? desc : f.getFileNameWithoutExtension();
            e.relFolder = f.getParentDirectory().getRelativePathFrom(rootDir);
            e.vendor = classifyVendor(e.name, e.relFolder);
            e.category = classifyCategory(e.name, e.relFolder);
            e.sliderCount = sliderCnt;
            e.modTimeMs = mtime;
            e.isNew = (pit == prevMap.end() && !prevMap.empty());
            e.isFavorite = favCopy.count(fullPath) > 0;
            if (e.isNew) ++newlyAdded;
            next.push_back(std::move(e));
        }

        std::sort(next.begin(), next.end(), [](const JsfxLibraryEntry& a, const JsfxLibraryEntry& b) {
            if (a.isFavorite != b.isFavorite) return a.isFavorite > b.isFavorite;
            return a.name.compareIgnoreCase(b.name) < 0;
        });

        {
            std::lock_guard<std::mutex> lk(mutex_);
            entries_ = std::move(next);
            lastNewCount_ = newlyAdded;
        }
        save();
        return newlyAdded;
    }

    std::vector<JsfxLibraryEntry> getEntriesSnapshot() const
    {
        std::lock_guard<std::mutex> lk(mutex_);
        return entries_;
    }

    int getLastNewCount() const
    {
        std::lock_guard<std::mutex> lk(mutex_);
        return lastNewCount_;
    }

    static juce::String classifyVendor(const juce::String& name, const juce::String& folder)
    {
        const auto nf = folder.replaceCharacter('\\', '/').upToFirstOccurrenceOf("/", false, false).trim();
        const auto sl = (name + " " + folder).toLowerCase();
        if (sl.contains("tukan")) return "Tukan";
        if (sl.contains("iron age") || sl.contains("lh95")) return "Iron Age";
        if (sl.contains("bl la2a") || sl.contains("bl_la2a") || sl.contains("bl-")) return "BL";
        if (sl.contains("geraint")) return "Geraint";
        if (sl.contains("saike") || sl.contains("sai'ke")) return "Saike";
        if (sl.contains("reeq")) return "ReEQ";
        if (sl.contains("cockos") || sl.contains("loser")) return "Cockos";
        if (sl.contains("stilwell") || sl.contains("schwa")) return "Stilwell";
        if (sl.contains("airwindows")) return "Airwindows";
        if (nf.isNotEmpty() && nf != ".") return nf;
        return "Other";
    }

    static juce::String classifyCategory(const juce::String& name, const juce::String& folder)
    {
        const auto s = (name + " " + folder).toLowerCase();
        if (s.contains("channel strip") || s.contains("channelstrip") || s.contains("chan strip")
            || s.contains("console strip") || s.contains("ssl") || s.contains("strip")
            || s.contains("nv-1073") || s.contains("ch-strip"))
            return "Strip";
        if (s.contains("eq") || s.contains("1073") || s.contains("pultec") || s.contains("filter")
            || s.contains("shelf") || s.contains("console") || s.contains("lh95"))
            return "EQ";
        if (s.contains("comp") || s.contains("1175") || s.contains("1176") || s.contains("la2a")
            || s.contains("la-2a") || s.contains("limit") || s.contains("dyn") || s.contains("leveler"))
            return "Comp";
        if (s.contains("reverb") || s.contains("verb") || s.contains("room") || s.contains("hall")
            || s.contains("plate") || s.contains("spring") || s.contains("delay"))
            return "Reverb";
        if (s.contains("drive") || s.contains("sat") || s.contains("tube") || s.contains("tape")
            || s.contains("dist") || s.contains("warm") || s.contains("exciter"))
            return "Drive";
        if (s.contains("meter") || s.contains("spec") || s.contains("analyz") || s.contains("lufs")
            || s.contains("scope") || s.contains("vu"))
            return "Meter";
        return "Other";
    }

private:
    mutable std::mutex mutex_;
    bool loaded_ = false;
    juce::String rootFolder_;
    std::vector<JsfxLibraryEntry> entries_;
    std::unordered_set<juce::String> favorites_;
    std::vector<juce::String> recent_;
    int lastNewCount_ = 0;
};

class JsfxBrowserOverlay : public juce::Component,
                           private juce::TextEditor::Listener
{
public:
    std::function<void(const juce::File&)> onSelectLoad;
    std::function<void(const juce::File&)> onSelectAddToRack;
    std::function<void()> onAddSandbox;
    std::function<void()> onClose;

    JsfxBrowserOverlay()
    {
        JsfxLibraryIndex::instance().load();

        folderBtn_.setButtonText("Change");
        folderBtn_.onClick = [this] { chooseLibraryFolder(); };
        addAndMakeVisible(folderBtn_);

        rescanBtn_.setButtonText("Rescan");
        rescanBtn_.onClick = [this] { triggerScanAsync(); };
        addAndMakeVisible(rescanBtn_);

        closeBtn_.setButtonText("X");
        closeBtn_.onClick = [this] { if (onClose) onClose(); };
        addAndMakeVisible(closeBtn_);

        searchEditor_.setTextToShowWhenEmpty("Search JSFX...", juce::Colour(0xff7d8ea6));
        searchEditor_.setColour(juce::TextEditor::backgroundColourId, juce::Colour(0xff252c3a));
        searchEditor_.setColour(juce::TextEditor::outlineColourId, juce::Colour(0xff364152));
        searchEditor_.setColour(juce::TextEditor::textColourId, juce::Colour(0xffdce4ee));
        searchEditor_.addListener(this);
        addAndMakeVisible(searchEditor_);

        static const char* kTabs[] = { "All", "Recent", "EQ", "Comp", "Strip", "Reverb", "Drive", "Meter" };
        for (int i = 0; i < 8; ++i)
        {
            auto b = std::make_unique<juce::TextButton>(kTabs[i]);
            b->setClickingTogglesState(false);
            b->onClick = [this, tab = juce::String(kTabs[i])] {
                activeTab_ = tab;
                refreshFiltered();
            };
            addAndMakeVisible(*b);
            tabBtns_.push_back(std::move(b));
        }

        vendorCombo_.addItem("All Vendors", 1);
        vendorCombo_.setSelectedId(1, juce::dontSendNotification);
        vendorCombo_.onChange = [this] {
            activeVendor_ = (vendorCombo_.getSelectedId() <= 1) ? juce::String("All") : vendorCombo_.getText();
            refreshFiltered();
        };
        addAndMakeVisible(vendorCombo_);

        addSandboxBtn_.setButtonText("+ Sandbox");
        addSandboxBtn_.setTooltip("Add built-in Sandbox Reverb to Rack chain");
        addSandboxBtn_.onClick = [this] {
            if (onAddSandbox) onAddSandbox();
        };
        addAndMakeVisible(addSandboxBtn_);

        grid_.setOwner(this);
        viewport_.setViewedComponent(&grid_, false);
        viewport_.setScrollBarsShown(true, false);
        addAndMakeVisible(viewport_);

        refreshFiltered();
    }

    void openFolderPicker() { setVisible(true); toFront(true); chooseLibraryFolder(); }

    void openAndRefresh(bool addToRackMode = false)
    {
        addToRackMode_ = addToRackMode;
        if (addToRackMode_)
            statusLabel_.setText("Add mode: click a plugin to append to chain", juce::dontSendNotification);
        setVisible(true);
        toFront(true);
        if (JsfxLibraryIndex::instance().getRootFolder().isEmpty())
            chooseLibraryFolder();
        else
            triggerScanAsync();
    }

    void triggerScanAsync()
    {
        if (scanning_.exchange(true)) return;
        juce::Component::SafePointer<JsfxBrowserOverlay> safeThis(this);
        std::thread([safeThis] {
            JsfxLibraryIndex::instance().scanIncremental();
            juce::MessageManager::callAsync([safeThis] {
                if (safeThis == nullptr) return;
                safeThis->scanning_.store(false);
                safeThis->refreshFiltered();
            });
        }).detach();
    }

    void chooseLibraryFolder()
    {
        juce::Component::SafePointer<JsfxBrowserOverlay> safeThis(this);
        auto startDir = JsfxLibraryIndex::instance().getDefaultReaperEffectsDir();
        chooser_ = std::make_unique<juce::FileChooser>("Select JSFX Library Folder", startDir);
        chooser_->launchAsync(
            juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
            [safeThis](const juce::FileChooser& fc) {
                if (safeThis == nullptr) return;
                auto dir = fc.getResult();
                if (dir.isDirectory())
                {
                    JsfxLibraryIndex::instance().setRootFolder(dir.getFullPathName());
                    safeThis->triggerScanAsync();
                }
            });
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff1e2430));
        auto b = getLocalBounds().toFloat().reduced(1.0f);
        g.setColour(juce::Colour(0xff364152));
        g.drawRoundedRectangle(b, 8.0f, 1.0f);

        // Folder path pill
        g.setColour(juce::Colour(0xff252c3a));
        g.fillRoundedRectangle(folderPill_.toFloat(), 5.0f);
        g.setColour(juce::Colour(0xff364152));
        g.drawRoundedRectangle(folderPill_.toFloat(), 5.0f, 1.0f);
        auto folderTxt = JsfxLibraryIndex::instance().getRootFolder();
        if (folderTxt.isEmpty()) folderTxt = "No folder selected";
        g.setColour(juce::Colour(0xffb5c2d4));
        g.setFont(juce::Font(juce::FontOptions(12.0f)));
        g.drawFittedText(folderTxt, folderPill_.reduced(8, 0), juce::Justification::centredLeft, 1);

        // Footer bar
        g.setColour(juce::Colour(0xff181d27));
        g.fillRect(footerBounds_);
        g.setColour(juce::Colour(0xff364152));
        g.drawLine(0.0f, static_cast<float>(footerBounds_.getY()),
                   static_cast<float>(getWidth()), static_cast<float>(footerBounds_.getY()), 1.0f);

        juce::String leftInfo;
        if (scanning_.load())
            leftInfo = "Scanning library...";
        else
            leftInfo = juce::String(filtered_.size()) + juce::String::fromUTF8(" scripts \xc2\xb7 ")
                     + juce::String(JsfxLibraryIndex::instance().getLastNewCount()) + " newly added";
        g.setColour(juce::Colour(0xff8e9eb4));
        g.setFont(juce::Font(juce::FontOptions(11.5f)));
        g.drawText(leftInfo, footerBounds_.reduced(12, 0), juce::Justification::centredLeft);
        g.drawText(juce::String::fromUTF8("Click to load \xc2\xb7 Double-click to add to Rack"),
                   footerBounds_.reduced(12, 0), juce::Justification::centredRight);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(12);
        auto top = area.removeFromTop(30);
        closeBtn_.setBounds(top.removeFromRight(28));
        top.removeFromRight(6);
        rescanBtn_.setBounds(top.removeFromRight(62));
        top.removeFromRight(8);
        searchEditor_.setBounds(top.removeFromRight(200));
        top.removeFromRight(10);
        folderBtn_.setBounds(top.removeFromRight(60));
        top.removeFromRight(6);
        folderPill_ = top;

        area.removeFromTop(8);
        auto tabRow = area.removeFromTop(26);
        addSandboxBtn_.setBounds(tabRow.removeFromRight(84));
        tabRow.removeFromRight(6);
        vendorCombo_.setBounds(tabRow.removeFromRight(128));
        tabRow.removeFromRight(6);
        for (auto& b : tabBtns_)
        {
            b->setBounds(tabRow.removeFromLeft(56));
            tabRow.removeFromLeft(3);
        }

        area.removeFromTop(8);
        footerBounds_ = area.removeFromBottom(24);
        viewport_.setBounds(area);
        grid_.layoutForWidth(area.getWidth() - 12);
    }

private:
    void textEditorTextChanged(juce::TextEditor&) override { refreshFiltered(); }

    void refreshFiltered()
    {
        const auto query = searchEditor_.getText().trim().toLowerCase();
        const auto all = JsfxLibraryIndex::instance().getEntriesSnapshot();
        std::set<juce::String> vendors;
        for (const auto& e : all)
            if (e.vendor.isNotEmpty()) vendors.insert(e.vendor);
        vendorCombo_.clear(juce::dontSendNotification);
        vendorCombo_.addItem("All Vendors", 1);
        int vid = 2;
        int selId = 1;
        for (const auto& v : vendors)
        {
            vendorCombo_.addItem(v, vid);
            if (v == activeVendor_) selId = vid;
            ++vid;
        }
        if (selId == 1) activeVendor_ = "All";
        vendorCombo_.setSelectedId(selId, juce::dontSendNotification);

        filtered_.clear();
        for (const auto& e : all)
        {
            if (activeTab_ == "Recent" && !JsfxLibraryIndex::instance().isRecent(e.path)) continue;
            if (activeTab_ != "All" && activeTab_ != "Recent" && e.category != activeTab_) continue;
            if (activeVendor_ != "All" && e.vendor != activeVendor_) continue;
            if (query.isNotEmpty()
                && !e.name.toLowerCase().contains(query)
                && !e.relFolder.toLowerCase().contains(query)
                && !e.vendor.toLowerCase().contains(query))
                continue;
            filtered_.push_back(e);
        }
        for (auto& b : tabBtns_)
        {
            const bool active = (b->getButtonText() == activeTab_);
            b->setColour(juce::TextButton::buttonColourId, active ? juce::Colour(0xff45b8f0) : juce::Colour(0xff252c3a));
            b->setColour(juce::TextButton::textColourOffId, active ? juce::Colour(0xff0d1520) : juce::Colour(0xffb5c2d4));
        }
        grid_.layoutForWidth(juce::jmax(320, viewport_.getWidth() - 12));
        repaint();
    }

    class CardGrid : public juce::Component
    {
    public:
        void setOwner(JsfxBrowserOverlay* o) { owner_ = o; }

        void layoutForWidth(int w)
        {
            cols_ = juce::jmax(2, juce::jmin(4, w / 165));
            const int gap = 10;
            cardW_ = (w - gap * (cols_ - 1)) / cols_;
            cardH_ = static_cast<int>(cardW_ * 0.625f) + 38;
            const int n = owner_ ? static_cast<int>(owner_->filtered_.size()) : 0;
            const int rows = (n + cols_ - 1) / cols_;
            setSize(w, juce::jmax(160, rows * (cardH_ + gap)));
            repaint();
        }

        void paint(juce::Graphics& g) override
        {
            if (!owner_) return;
            const int gap = 10;
            for (int i = 0; i < static_cast<int>(owner_->filtered_.size()); ++i)
            {
                const auto& e = owner_->filtered_[static_cast<size_t>(i)];
                const int r = i / cols_, c = i % cols_;
                juce::Rectangle<int> card(c * (cardW_ + gap), r * (cardH_ + gap), cardW_, cardH_);
                const bool hovered = (i == hoverIdx_);

                g.setColour(juce::Colour(0xff252c3a));
                g.fillRoundedRectangle(card.toFloat(), 6.0f);
                g.setColour(hovered ? juce::Colour(0xff45b8f0) : juce::Colour(0xff364152));
                g.drawRoundedRectangle(card.toFloat(), 6.0f, hovered ? 1.5f : 1.0f);

                auto thumbRect = card.withHeight(cardH_ - 38).reduced(4, 4);
                auto thumbFile = JsfxLibraryIndex::instance().getThumbFileForScript(e.path);
                if (thumbFile.existsAsFile())
                {
                    auto img = getCachedImage(thumbFile);
                    if (img.isValid())
                    {
                        g.setColour(juce::Colour(0xff161b24));
                        g.fillRoundedRectangle(thumbRect.toFloat(), 4.0f);
                        g.drawImage(img, thumbRect.toFloat().reduced(2.0f),
                                    juce::RectanglePlacement::centred | juce::RectanglePlacement::onlyReduceInSize);
                    }
                    else
                        drawFallbackCard(g, thumbRect, e);
                }
                else
                {
                    drawFallbackCard(g, thumbRect, e);
                }

                // Title + category tag + star
                auto info = card.withTop(card.getBottom() - 36).reduced(6, 2);
                g.setColour(juce::Colour(0xffdce4ee));
                g.setFont(juce::Font(juce::FontOptions(12.0f)));
                g.drawFittedText(e.name, info.withWidth(info.getWidth() - 18).withHeight(17), juce::Justification::centredLeft, 1);

                {
                    auto sr = info.withLeft(info.getRight() - 16).withHeight(17).toFloat();
                    juce::Path star;
                    star.addStar(sr.getCentre(), 5, 2.8f, 6.2f, 0.0f);
                    g.setColour(e.isFavorite ? juce::Colour(0xffffc857) : juce::Colour(0xff6b7a90));
                    if (e.isFavorite)
                        g.fillPath(star);
                    else
                        g.strokePath(star, juce::PathStrokeType(1.2f));
                }

                g.setColour(categoryAccent(e.category).withAlpha(0.22f));
                auto pill = juce::Rectangle<int>(info.getX(), info.getY() + 18, 46, 13);
                g.fillRoundedRectangle(pill.toFloat(), 3.0f);
                g.setColour(categoryAccent(e.category));
                g.setFont(juce::Font(juce::FontOptions(9.5f)));
                g.drawText(e.category.toUpperCase(), pill, juce::Justification::centred);
            }
        }

        void mouseMove(const juce::MouseEvent& ev) override
        {
            const int idx = hitIndex(ev.getPosition());
            if (idx != hoverIdx_) { hoverIdx_ = idx; repaint(); }
        }

        void mouseExit(const juce::MouseEvent&) override
        {
            hoverIdx_ = -1;
            repaint();
        }

        void mouseDown(const juce::MouseEvent& ev) override
        {
            if (!owner_) return;
            const int idx = hitIndex(ev.getPosition());
            if (idx < 0 || idx >= static_cast<int>(owner_->filtered_.size())) return;
            const auto& e = owner_->filtered_[static_cast<size_t>(idx)];
            const int gap = 10;
            const int r = idx / cols_, c = idx % cols_;
            juce::Rectangle<int> card(c * (cardW_ + gap), r * (cardH_ + gap), cardW_, cardH_);
            if (ev.x >= card.getRight() - 22 && ev.y >= card.getBottom() - 36)
            {
                JsfxLibraryIndex::instance().toggleFavorite(e.path);
                owner_->refreshFiltered();
                return;
            }
            if (owner_->addToRackMode_ || ev.getNumberOfClicks() >= 2)
            {
                JsfxLibraryIndex::instance().markRecent(e.path);
                if (owner_->onSelectAddToRack) owner_->onSelectAddToRack(juce::File(e.path));
            }
            else
            {
                JsfxLibraryIndex::instance().markRecent(e.path);
                if (owner_->onSelectLoad) owner_->onSelectLoad(juce::File(e.path));
            }
        }

    private:
        int hitIndex(juce::Point<int> pt) const
        {
            if (!owner_) return -1;
            const int gap = 10;
            const int c = pt.x / (cardW_ + gap);
            const int r = pt.y / (cardH_ + gap);
            if (c < 0 || c >= cols_ || r < 0) return -1;
            const int idx = r * cols_ + c;
            if (idx < 0 || idx >= static_cast<int>(owner_->filtered_.size())) return -1;
            return idx;
        }

        juce::Image getCachedImage(const juce::File& f)
        {
            const auto key = f.getFullPathName();
            auto it = imgCache_.find(key);
            if (it != imgCache_.end()) return it->second;
            auto img = juce::ImageFileFormat::loadFrom(f);
            if (imgCache_.size() > 256) imgCache_.clear();
            imgCache_[key] = img;
            return img;
        }

        static juce::Colour categoryAccent(const juce::String& cat)
        {
            if (cat == "EQ")     return juce::Colour(0xff45b8f0);
            if (cat == "Comp")   return juce::Colour(0xff52d1a0);
            if (cat == "Strip")  return juce::Colour(0xfff0c050);
            if (cat == "Reverb") return juce::Colour(0xff9a8cff);
            if (cat == "Drive")  return juce::Colour(0xffff9f5a);
            if (cat == "Meter")  return juce::Colour(0xff38d9e8);
            return juce::Colour(0xff8e9eb4);
        }

        static void drawFallbackCard(juce::Graphics& g, juce::Rectangle<int> r, const JsfxLibraryEntry& e)
        {
            const auto acc = categoryAccent(e.category);
            g.setColour(juce::Colour(0xff1a202c));
            g.fillRoundedRectangle(r.toFloat(), 4.0f);
            g.setColour(acc.withAlpha(0.16f));
            g.drawRoundedRectangle(r.toFloat(), 4.0f, 1.0f);

            // Minimalist vector waveform / curve hint
            juce::Path p;
            const float x0 = static_cast<float>(r.getX() + 10);
            const float w  = static_cast<float>(r.getWidth() - 20);
            const float cy = static_cast<float>(r.getCentreY());
            p.startNewSubPath(x0, cy);
            for (int k = 1; k <= 16; ++k)
            {
                const float t = k / 16.0f;
                const float amp = (e.category == "EQ" ? 0.28f : 0.22f) * r.getHeight();
                const float y = cy - std::sin(t * juce::MathConstants<float>::twoPi * (e.category == "Reverb" ? 2.5f : 1.5f)) * amp * (1.0f - 0.35f * t);
                p.lineTo(x0 + t * w, y);
            }
            g.setColour(acc.withAlpha(0.75f));
            g.strokePath(p, juce::PathStrokeType(1.6f));

            if (e.sliderCount > 0)
            {
                auto badge = juce::Rectangle<int>(r.getRight() - 56, r.getBottom() - 18, 52, 14);
                g.setColour(juce::Colour(0xcc121721));
                g.fillRoundedRectangle(badge.toFloat(), 3.0f);
                g.setColour(juce::Colour(0xffb5c2d4));
                g.setFont(juce::Font(juce::FontOptions(9.5f)));
                g.drawText(juce::String(e.sliderCount) + " sliders", badge, juce::Justification::centred);
            }
        }

        JsfxBrowserOverlay* owner_ = nullptr;
        int cols_ = 4;
        int cardW_ = 160;
        int cardH_ = 138;
        int hoverIdx_ = -1;
        std::unordered_map<juce::String, juce::Image> imgCache_;
    };

    juce::TextButton folderBtn_, rescanBtn_, closeBtn_, addSandboxBtn_;
    juce::ComboBox vendorCombo_;
    juce::TextEditor searchEditor_;
    std::vector<std::unique_ptr<juce::TextButton>> tabBtns_;
    juce::String activeTab_{ "All" };
    juce::String activeVendor_{ "All" };
    juce::Rectangle<int> folderPill_, footerBounds_;
    juce::Viewport viewport_;
    CardGrid grid_;
    std::vector<JsfxLibraryEntry> filtered_;
    std::unique_ptr<juce::FileChooser> chooser_;
    std::atomic<bool> scanning_{ false };
    bool addToRackMode_ = false;
};

} // namespace remotejsfx
