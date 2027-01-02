#pragma once
#include <juce_core/juce_core.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <tuple>

namespace remotejsfx {

// v8.38: Silent background PC VST3 auto-updater (ZERO audio-thread touch).
// Uses a self-contained pure-C++17 SHA-256 implementation (no juce_cryptography dependency).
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

    // Pure-C++17 FIPS 180-4 SHA-256 file digest (lowercase hex)
    static juce::String computeFileSha256(const juce::File& file) {
        static constexpr uint32_t k[64] = {
            0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
            0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
            0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
            0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
            0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
            0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
            0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
            0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
        };
        auto rotr = [](uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); };
        uint32_t h[8] = {
            0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
            0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
        };
        auto compress = [&](const uint8_t blk[64]) {
            uint32_t w[64];
            for (int i = 0; i < 16; ++i) {
                w[i] = (uint32_t(blk[i*4]) << 24) | (uint32_t(blk[i*4+1]) << 16)
                     | (uint32_t(blk[i*4+2]) << 8) | uint32_t(blk[i*4+3]);
            }
            for (int i = 16; i < 64; ++i) {
                uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
                uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
                w[i] = w[i-16] + s0 + w[i-7] + s1;
            }
            uint32_t a=h[0], b=h[1], c=h[2], d=h[3], e=h[4], f=h[5], g=h[6], hh=h[7];
            for (int i = 0; i < 64; ++i) {
                uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
                uint32_t ch = (e & f) ^ ((~e) & g);
                uint32_t t1 = hh + S1 + ch + k[i] + w[i];
                uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
                uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                uint32_t t2 = S0 + maj;
                hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
            }
            h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
        };

        std::unique_ptr<juce::FileInputStream> in(file.createInputStream());
        if (!in || !in->openedOk()) return {};

        uint8_t buf[64]{};
        size_t bufLen = 0;
        uint64_t totalBits = 0;
        uint8_t chunk[8192];
        while (true) {
            const int n = in->read(chunk, sizeof(chunk));
            if (n <= 0) break;
            totalBits += static_cast<uint64_t>(n) * 8u;
            int off = 0;
            while (off < n) {
                const size_t take = std::min<size_t>(64 - bufLen, static_cast<size_t>(n - off));
                std::memcpy(buf + bufLen, chunk + off, take);
                bufLen += take;
                off += static_cast<int>(take);
                if (bufLen == 64) { compress(buf); bufLen = 0; }
            }
        }
        buf[bufLen++] = 0x80u;
        if (bufLen > 56) {
            while (bufLen < 64) buf[bufLen++] = 0;
            compress(buf);
            bufLen = 0;
        }
        while (bufLen < 56) buf[bufLen++] = 0;
        for (int i = 0; i < 8; ++i) buf[56 + i] = static_cast<uint8_t>((totalBits >> (56 - i * 8)) & 0xFFu);
        compress(buf);

        uint8_t digest[32];
        for (int i = 0; i < 8; ++i) {
            digest[i*4]   = static_cast<uint8_t>((h[i] >> 24) & 0xFFu);
            digest[i*4+1] = static_cast<uint8_t>((h[i] >> 16) & 0xFFu);
            digest[i*4+2] = static_cast<uint8_t>((h[i] >> 8) & 0xFFu);
            digest[i*4+3] = static_cast<uint8_t>(h[i] & 0xFFu);
        }
        return juce::String::toHexString(digest, 32, 0).toLowerCase();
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
        const juce::String actualSha = computeFileSha256(zipFile);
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
