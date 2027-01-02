#pragma once
#include <juce_core/juce_core.h>
#include <atomic>
#include <functional>
#include <memory>

namespace remotejsfx {

// v8.38: Silent background PC VST3 auto-updater (ZERO audio-thread touch).
// Flow:
//   1. Fetches `manifest.json` from GitHub Releases `latest` on a background thread.
//   2. Strictly compares semantic version integers (major.minor.patch).
//   3. If newer AND user clicks Update: downloads zip to temp dir, verifies SHA-256 checksum,
//      extracts `RemoteJSFX.vst3`, backs up old bundle to `.bak`, and applies safely:
//        - macOS: atomic replace + `xattr -cr` (takes effect on next REAPER restart).
//        - Windows: spawns detached helper waiting for REAPER exit before replacing.
class AutoUpdater : private juce::Thread {
public:
    static constexpr const char* kManifestUrl =
        "https://github.com/qj6216578-blip/dsp-/releases/download/latest/manifest.json";

    enum class State { Idle, Checking, UpdateAvailable, Downloading, ReadyRestart, Error };

    AutoUpdater() : juce::Thread("RemoteJSFX-Updater") {}
    ~AutoUpdater() override { stopThread(2000); }

    void checkAsync(const juce::String& currentVersion) {
        if (isThreadRunning()) return;
        currentVersion_ = currentVersion;
        mode_ = Mode::Check;
        state_.store(State::Checking);
        startThread();
    }

    void downloadAndInstallAsync() {
        if (isThreadRunning()) return;
        if (state_.load() != State::UpdateAvailable) return;
        mode_ = Mode::Install;
        state_.store(State::Downloading);
        startThread();
    }

    State getState() const { return state_.load(); }
    juce::String getLatestVersion() const {
        const juce::ScopedLock sl(lock_);
        return latestVersion_;
    }

    static bool isNewerSemver(const juce::String& candidate, const juce::String& current) {
        auto parse = [](const juce::String& v) {
            auto parts = juce::StringArray::fromTokens(v.trimCharactersAtStart("vV"), ".", "");
            int a = parts.size() > 0 ? parts[0].getIntValue() : 0;
            int b = parts.size() > 1 ? parts[1].getIntValue() : 0;
            int c = parts.size() > 2 ? parts[2].getIntValue() : 0;
            return std::make_tuple(a, b, c);
        };
        return parse(candidate) > parse(current);
    }

private:
    enum class Mode { Check, Install };

    void run() override {
        if (mode_ == Mode::Check) runCheck();
        else runInstall();
    }

    void runCheck() {
        juce::URL url(kManifestUrl);
        auto opts = juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inAddress)
                        .withConnectionTimeoutMs(5000);
        std::unique_ptr<juce::InputStream> in(url.createInputStream(opts));
        if (!in) { state_.store(State::Idle); return; }

        const juce::String body = in->readEntireStreamAsString();
        auto parsed = juce::JSON::parse(body);
        if (!parsed.isObject()) { state_.store(State::Idle); return; }

        const juce::String ver = parsed.getProperty("version", "").toString();
        auto assets = parsed.getProperty("assets", juce::var());
        if (ver.isEmpty() || !assets.isObject()) { state_.store(State::Idle); return; }

       #if JUCE_MAC
        const juce::String plat = "macos";
       #elif JUCE_WINDOWS
        const juce::String plat = "windows";
       #else
        state_.store(State::Idle);
        return;
       #endif

        auto item = assets.getProperty(plat, juce::var());
        if (!item.isObject()) { state_.store(State::Idle); return; }

        const juce::String dlUrl  = item.getProperty("url", "").toString();
        const juce::String sha256 = item.getProperty("sha256", "").toString().toLowerCase();
        if (dlUrl.isEmpty() || sha256.length() != 64) { state_.store(State::Idle); return; }

        if (isNewerSemver(ver, currentVersion_)) {
            const juce::ScopedLock sl(lock_);
            latestVersion_ = ver;
            downloadUrl_   = dlUrl;
            expectedSha256_ = sha256;
            state_.store(State::UpdateAvailable);
        } else {
            state_.store(State::Idle);
        }
    }

    void runInstall() {
        juce::String dlUrl, expectedSha, ver;
        {
            const juce::ScopedLock sl(lock_);
            dlUrl = downloadUrl_;
            expectedSha = expectedSha256_;
            ver = latestVersion_;
        }
        if (dlUrl.isEmpty() || expectedSha.isEmpty()) { state_.store(State::Error); return; }

        const juce::File tmpDir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                                      .getChildFile("RemoteJSFX_Update_" + ver);
        tmpDir.deleteRecursively();
        tmpDir.createDirectory();
        const juce::File zipFile = tmpDir.getChildFile("update.zip");

        juce::URL url(dlUrl);
        auto opts = juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inAddress)
                        .withConnectionTimeoutMs(15000);
        std::unique_ptr<juce::InputStream> in(url.createInputStream(opts));
        if (!in) { tmpDir.deleteRecursively(); state_.store(State::Error); return; }
        {
            juce::FileOutputStream fos(zipFile);
            if (!fos.openedOk()) { tmpDir.deleteRecursively(); state_.store(State::Error); return; }
            fos.writeFromInputStream(*in, -1);
            fos.flush();
        }

        // Strict SHA-256 verification before touching anything installed!
        const juce::String actualSha = juce::SHA256(zipFile).toHexString().toLowerCase();
        if (actualSha != expectedSha) {
            tmpDir.deleteRecursively();
            state_.store(State::Error);
            return;
        }

        const juce::File extractDir = tmpDir.getChildFile("extracted");
        extractDir.createDirectory();
        juce::ZipFile zf(zipFile);
        auto res = zf.uncompressTo(extractDir, true);
        if (res.failed()) {
            tmpDir.deleteRecursively();
            state_.store(State::Error);
            return;
        }

        // Locate extracted RemoteJSFX.vst3 bundle
        juce::Array<juce::File> found;
        extractDir.findChildFiles(found, juce::File::findDirectories, true, "RemoteJSFX.vst3");
        if (found.isEmpty()) {
            tmpDir.deleteRecursively();
            state_.store(State::Error);
            return;
        }
        const juce::File newBundle = found[0];
        const juce::File selfBundle = juce::File::getSpecialLocation(juce::File::currentExecutableFile)
                                          .getParentDirectory().getParentDirectory().getParentDirectory();
        if (!selfBundle.getFileName().endsWithIgnoreCase(".vst3")) {
            tmpDir.deleteRecursively();
            state_.store(State::Error);
            return;
        }

       #if JUCE_MAC
        const juce::File bakBundle = selfBundle.getSiblingFile("RemoteJSFX.vst3.bak");
        bakBundle.deleteRecursively();
        if (selfBundle.moveFileTo(bakBundle)) {
            if (newBundle.copyDirectoryTo(selfBundle)) {
                juce::ChildProcess cp;
                cp.start("/usr/bin/xattr -cr \"" + selfBundle.getFullPathName() + "\"");
                cp.waitForProcessToFinish(4000);
                bakBundle.deleteRecursively();
                tmpDir.deleteRecursively();
                state_.store(State::ReadyRestart);
                return;
            }
            bakBundle.moveFileTo(selfBundle); // rollback
        }
        tmpDir.deleteRecursively();
        state_.store(State::Error);
       #elif JUCE_WINDOWS
        const juce::File helper = tmpDir.getChildFile("apply_update.bat");
        const juce::String bat =
            "@echo off\r\n"
            ":waitloop\r\n"
            "timeout /t 2 /nobreak >nul\r\n"
            "tasklist /FI \"IMAGENAME eq reaper.exe\" 2>NUL | find /I \"reaper.exe\" >NUL\r\n"
            "if \"%ERRORLEVEL%\"==\"0\" goto waitloop\r\n"
            "rmdir /S /Q \"" + selfBundle.getFullPathName() + ".bak\" 2>NUL\r\n"
            "move \"" + selfBundle.getFullPathName() + "\" \"" + selfBundle.getFullPathName() + ".bak\"\r\n"
            "xcopy /E /I /Y \"" + newBundle.getFullPathName() + "\" \"" + selfBundle.getFullPathName() + "\" >NUL\r\n"
            "if errorlevel 1 (move \"" + selfBundle.getFullPathName() + ".bak\" \"" + selfBundle.getFullPathName() + "\")\r\n"
            "rmdir /S /Q \"" + selfBundle.getFullPathName() + ".bak\" 2>NUL\r\n"
            "rmdir /S /Q \"" + tmpDir.getFullPathName() + "\" 2>NUL\r\n";
        helper.replaceWithText(bat);
        juce::ChildProcess cp;
        cp.start("cmd.exe /c start \"\" /min \"" + helper.getFullPathName() + "\"");
        state_.store(State::ReadyRestart);
       #endif
    }

    Mode mode_ = Mode::Check;
    std::atomic<State> state_{State::Idle};
    juce::CriticalSection lock_;
    juce::String currentVersion_;
    juce::String latestVersion_;
    juce::String downloadUrl_;
    juce::String expectedSha256_;
};

} // namespace remotejsfx
