#pragma once
#include <JuceHeader.h>
#include <mutex>

#ifndef REMOTEJSFX_DIAG_LOG
#define REMOTEJSFX_DIAG_LOG 1
#endif

namespace remotejsfx {

#if REMOTEJSFX_DIAG_LOG
class DiagnosticLog
{
public:
    static DiagnosticLog& instance()
    {
        static DiagnosticLog g;
        return g;
    }

    void log(const char* tag, const juce::String& detail)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!logFile_.exists())
            logFile_ = juce::File::getSpecialLocation(juce::File::userDesktopDirectory)
                           .getChildFile("RemoteJSFX_diag.log");

        // Auto-trim if file grows beyond 512 KB so it stays lightweight
        if (logFile_.existsAsFile() && logFile_.getSize() > 512 * 1024)
            logFile_.replaceWithText("[log rotated]\n");

        auto ts = juce::Time::getCurrentTime().formatted("%H:%M:%S");
        auto ms = juce::String(juce::Time::currentTimeMillis() % 1000).paddedLeft('0', 3);
        juce::String line;
        line << ts << "." << ms << " [" << tag << "] " << detail << "\n";
        logFile_.appendText(line);
    }

private:
    DiagnosticLog()
    {
        logFile_ = juce::File::getSpecialLocation(juce::File::userDesktopDirectory)
                       .getChildFile("RemoteJSFX_diag.log");
        auto ts = juce::Time::getCurrentTime().formatted("%Y-%m-%d %H:%M:%S");
        logFile_.appendText("\n=== RemoteJSFX v6.3.1 Diag Session " + ts + " ===\n");
    }

    std::mutex mutex_;
    juce::File logFile_;
};

#define RJ_LOG(tag, msg) ::remotejsfx::DiagnosticLog::instance().log(tag, msg)
#else
#define RJ_LOG(tag, msg) do {} while (0)
#endif

} // namespace remotejsfx
