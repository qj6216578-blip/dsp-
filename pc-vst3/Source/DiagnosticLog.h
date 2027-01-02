#pragma once
#include <JuceHeader.h>
#include <deque>
#include <mutex>
#include <vector>

#ifndef REMOTEJSFX_DIAG_LOG
#define REMOTEJSFX_DIAG_LOG 1
#endif

namespace remotejsfx {

#if REMOTEJSFX_DIAG_LOG
class DiagnosticLog
{
public:
    struct Entry {
        int64_t      tsMs = 0;
        juce::String tag;
        juce::String line;
    };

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

        const int64_t nowMs = juce::Time::currentTimeMillis();
        auto ts = juce::Time::getCurrentTime().formatted("%H:%M:%S");
        auto ms = juce::String(nowMs % 1000).paddedLeft('0', 3);
        juce::String line;
        line << ts << "." << ms << " [" << tag << "] " << detail;
        logFile_.appendText(line + "\n");

        ring_.push_back(Entry{ nowMs, juce::String(tag), line });
        while (ring_.size() > 300)
            ring_.pop_front();
    }

    // Objective, deterministic Anomaly Digest Exporter (no guessing/hallucination):
    // Scans verifiable events in the ring buffer and writes compact ±5s context to Desktop/RemoteJSFX_report.txt.
    juce::File exportAnomalyReport()
    {
        std::vector<Entry> snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap.assign(ring_.begin(), ring_.end());
        }

        int nResync = 0, nShed = 0, nBackoff = 0, nDropLearn = 0, nConnErr = 0, nAoaErr = 0;
        int nSbxClip = 0, nSbxNan = 0, nSbxErr = 0, nSbxParam = 0, nSbxRemote = 0;
        std::vector<size_t> anomalyIdx;
        for (size_t i = 0; i < snap.size(); ++i)
        {
            const auto& t = snap[i].tag;
            bool isAnomaly = false;
            if (t == "RX_RESYNC")         { ++nResync; isAnomaly = true; }
            else if (t == "AI_SHED")      { ++nShed; isAnomaly = true; }
            else if (t == "AI_BW_BACKOFF"){ ++nBackoff; isAnomaly = true; }
            else if (t == "AI_DROP_LEARN"){ ++nDropLearn; isAnomaly = true; }
            else if (t == "CONN_ERR")     { ++nConnErr; isAnomaly = true; }
            else if (t == "AOA_ERR")      { ++nAoaErr; isAnomaly = true; }
            else if (t == "SBX_CLIP")     { ++nSbxClip; isAnomaly = true; }
            else if (t == "SBX_NAN")      { ++nSbxNan; isAnomaly = true; }
            else if (t == "SBX_ERR")      { ++nSbxErr; isAnomaly = true; }
            else if (t == "SBX_PARAM")    { ++nSbxParam; }
            else if (t == "SBX_REMOTE")   { ++nSbxRemote; }
            if (isAnomaly)
                anomalyIdx.push_back(i);
        }

        juce::String out;
        out << "=== RemoteJSFX v8.40 Objective Anomaly Digest ===\n"
            << "Generated: " << juce::Time::getCurrentTime().formatted("%Y-%m-%d %H:%M:%S") << "\n"
            << "Buffered Events: " << juce::String(static_cast<int>(snap.size())) << "\n"
            << "Summary Counts:\n"
            << "  RX_RESYNC     : " << nResync << "\n"
            << "  AI_SHED       : " << nShed << "\n"
            << "  AI_BW_BACKOFF : " << nBackoff << "\n"
            << "  AI_DROP_LEARN : " << nDropLearn << "\n"
            << "  CONN_ERR      : " << nConnErr << "\n"
            << "  AOA_ERR       : " << nAoaErr << "\n"
            << "  SBX_CLIP      : " << nSbxClip << "\n"
            << "  SBX_NAN       : " << nSbxNan << "\n"
            << "  SBX_ERR       : " << nSbxErr << "\n"
            << "  SBX_PARAM     : " << nSbxParam << "\n"
            << "  SBX_REMOTE    : " << nSbxRemote << "\n\n";

        if (anomalyIdx.empty())
        {
            out << "No verifiable anomalies recorded in current session buffer.\n";
        }
        else
        {
            out << "Anomaly Windows (+-5s context):\n";
            int64_t lastPrintedTs = -1;
            const size_t maxEvents = std::min<size_t>(anomalyIdx.size(), 40);
            for (size_t k = 0; k < maxEvents; ++k)
            {
                const size_t idx = anomalyIdx[k];
                const int64_t centerTs = snap[idx].tsMs;
                if (lastPrintedTs >= 0 && centerTs - lastPrintedTs < 2000)
                    continue; // Merge overlapping windows
                lastPrintedTs = centerTs;
                out << "--- Window around " << snap[idx].line << " ---\n";
                for (size_t j = 0; j < snap.size(); ++j)
                {
                    if (snap[j].tsMs >= centerTs - 5000 && snap[j].tsMs <= centerTs + 5000)
                        out << (j == idx ? "* " : "  ") << snap[j].line << "\n";
                }
            }
        }

        auto reportFile = juce::File::getSpecialLocation(juce::File::userDesktopDirectory)
                              .getChildFile("RemoteJSFX_report.txt");
        reportFile.replaceWithText(out);
        log("REPORT_OK", reportFile.getFileName() + " anomalies=" + juce::String(static_cast<int>(anomalyIdx.size())));
        return reportFile;
    }

private:
    DiagnosticLog()
    {
        logFile_ = juce::File::getSpecialLocation(juce::File::userDesktopDirectory)
                       .getChildFile("RemoteJSFX_diag.log");
        auto ts = juce::Time::getCurrentTime().formatted("%Y-%m-%d %H:%M:%S");
        logFile_.appendText("\n=== RemoteJSFX v8.40 Diag Session " + ts + " ===\n");
    }

    std::mutex mutex_;
    juce::File logFile_;
    std::deque<Entry> ring_;
};

#define RJ_LOG(tag, msg) ::remotejsfx::DiagnosticLog::instance().log(tag, msg)
#else
#define RJ_LOG(tag, msg) do {} while (0)
#endif

} // namespace remotejsfx
