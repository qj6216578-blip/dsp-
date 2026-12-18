#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>

namespace remotejsfx {

// Minimal dependency-free macOS IOKit USB AOA v1 (Android Open Accessory) host.
// IOKit headers are isolated in MacUsbAoa.cpp so MacTypes.h (Point/Component)
// never collides with JUCE headers in PluginProcessor.cpp / PluginEditor.cpp.
class MacUsbAoa
{
public:
    MacUsbAoa();
    ~MacUsbAoa();

    bool isOpen() const { return open_.load(std::memory_order_acquire); }

    // Returns: 1 = opened AOA bulk pipes, 0 = sent switch command (re-enumerating), -1 = no Android device found
    int openOrSwitch();

    void close();

    // Returns >0 bytes read, 0 on timeout, -1 on fatal error / disconnect
    int readSome(void* dst, int maxBytes, uint32_t timeoutMs);

    bool writeAll(const void* src, int bytes, uint32_t timeoutMs);

    // Optional debug tag from last open/read/write error
    int lastKr() const { return lastKr_.load(std::memory_order_relaxed); }

private:
    std::mutex closeMutex_;
    std::mutex writeMutex_;
    std::atomic<bool> open_{ false };
    std::atomic<int> lastKr_{ 0 };
    void* iface_ = nullptr; // opaque IOUSBInterfaceInterface182**
    uint8_t inPipe_ = 0;
    uint8_t outPipe_ = 0;
};

} // namespace remotejsfx
