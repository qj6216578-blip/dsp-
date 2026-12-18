#pragma once
#include <JuceHeader.h>
#include "DiagnosticLog.h"

#if JUCE_MAC
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace remotejsfx {

// Minimal dependency-free macOS IOKit USB AOA v1 (Android Open Accessory) host.
// Uses Bulk IN/OUT pipes with IOUSBInterfaceInterface182 timed transfers so it never
// hangs the host thread and compiles cleanly on macOS 11+ Universal (arm64;x86_64).
class MacUsbAoa
{
public:
    static constexpr uint16_t kGoogleVid = 0x18D1;
    static constexpr uint16_t kAoaPid0   = 0x2D00;
    static constexpr uint16_t kAoaPid1   = 0x2D01;
    static constexpr uint16_t kAoaPid4   = 0x2D04;
    static constexpr uint16_t kAoaPid5   = 0x2D05;

    static constexpr int kChunkBytes = 16384;

    MacUsbAoa() = default;
    ~MacUsbAoa() { close(); }

    bool isOpen() const { return open_.load(std::memory_order_acquire); }

    // Returns: 1 = opened AOA bulk pipes, 0 = sent switch command (re-enumerating), -1 = no Android device found
    int openOrSwitch()
    {
        close();

        // 1) Try opening an already-enumerated AOA device
        if (tryOpenAoaDevice())
        {
            open_.store(true, std::memory_order_release);
            RJ_LOG("AOA_OK", "opened_bulk_pipes in=" + juce::String(inPipe_) + " out=" + juce::String(outPipe_));
            return 1;
        }

        // 2) Otherwise probe connected USB devices and switch the Android phone into AOA mode
        if (trySwitchAndroidToAoa())
        {
            RJ_LOG("AOA_SWITCH", "start_accessory_sent_waiting_reenum");
            return 0;
        }

        return -1;
    }

    void close()
    {
        open_.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(closeMutex_);
        if (iface_)
        {
            (*iface_)->AbortPipe(iface_, inPipe_);
            (*iface_)->AbortPipe(iface_, outPipe_);
            (*iface_)->USBInterfaceClose(iface_);
            (*iface_)->Release(iface_);
            iface_ = nullptr;
        }
        inPipe_ = 0;
        outPipe_ = 0;
    }

    // Returns >0 bytes read, 0 on timeout, -1 on fatal error / disconnect
    int readSome(void* dst, int maxBytes, uint32_t timeoutMs)
    {
        if (!open_.load(std::memory_order_acquire) || !iface_ || inPipe_ == 0 || maxBytes <= 0)
            return -1;
        UInt32 size = static_cast<UInt32>(maxBytes);
        IOReturn kr = (*iface_)->ReadPipeTO(iface_, inPipe_, dst, &size, timeoutMs, timeoutMs);
        if (kr == kIOReturnSuccess)
            return static_cast<int>(size);
        if (kr == kIOUSBTransactionTimeout)
            return 0;
        if (kr == kIOReturnAborted && !open_.load(std::memory_order_acquire))
            return -1;
        RJ_LOG("AOA_ERR", "read_kr=0x" + juce::String::toHexString(static_cast<int>(kr)));
        return -1;
    }

    bool writeAll(const void* src, int bytes, uint32_t timeoutMs)
    {
        std::lock_guard<std::mutex> wl(writeMutex_);
        if (!open_.load(std::memory_order_acquire) || !iface_ || outPipe_ == 0)
            return false;
        const auto* ptr = static_cast<const uint8_t*>(src);
        int sent = 0;
        while (sent < bytes && open_.load(std::memory_order_acquire))
        {
            const int chunk = std::min(bytes - sent, kChunkBytes);
            IOReturn kr = (*iface_)->WritePipeTO(iface_, outPipe_,
                                                 const_cast<uint8_t*>(ptr + sent),
                                                 static_cast<UInt32>(chunk),
                                                 timeoutMs, timeoutMs);
            if (kr != kIOReturnSuccess)
            {
                RJ_LOG("AOA_ERR", "write_kr=0x" + juce::String::toHexString(static_cast<int>(kr)));
                return false;
            }
            sent += chunk;
        }
        return sent == bytes;
    }

private:
    static bool isAoaPid(uint16_t pid)
    {
        return pid == kAoaPid0 || pid == kAoaPid1 || pid == kAoaPid4 || pid == kAoaPid5;
    }

    static bool getUsbId(IOUSBDeviceInterface** dev, uint16_t& vid, uint16_t& pid)
    {
        UInt16 v = 0, p = 0;
        if ((*dev)->GetDeviceVendor(dev, &v) != kIOReturnSuccess) return false;
        if ((*dev)->GetDeviceProduct(dev, &p) != kIOReturnSuccess) return false;
        vid = static_cast<uint16_t>(v);
        pid = static_cast<uint16_t>(p);
        return true;
    }

    static IOUSBDeviceInterface** queryDeviceInterface(io_service_t svc)
    {
        IOCFPlugInInterface** plugIn = nullptr;
        SInt32 score = 0;
        if (IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID,
                                              kIOCFPlugInInterfaceID, &plugIn, &score) != kIOReturnSuccess || !plugIn)
            return nullptr;
        IOUSBDeviceInterface** dev = nullptr;
        HRESULT res = (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID),
                                                reinterpret_cast<LPVOID*>(&dev));
        (*plugIn)->Release(plugIn);
        if (res != S_OK || !dev) return nullptr;
        return dev;
    }

    static bool sendAoaString(IOUSBDeviceInterface** dev, uint16_t index, const char* str)
    {
        IOUSBDevRequest req{};
        req.bmRequestType = USBmakebmRequestType(kUSBOut, kUSBVendor, kUSBDevice);
        req.bRequest = 52;
        req.wValue = 0;
        req.wIndex = index;
        req.wLength = static_cast<UInt16>(std::strlen(str) + 1);
        req.pData = const_cast<char*>(str);
        return (*dev)->DeviceRequest(dev, &req) == kIOReturnSuccess;
    }

    bool tryOpenAoaDevice()
    {
        CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
        if (!match) return false;
        io_iterator_t iter = 0;
        if (IOServiceGetMatchingServices(kIOMasterPortDefault, match, &iter) != kIOReturnSuccess)
            return false;

        bool opened = false;
        io_service_t svc = 0;
        while ((svc = IOIteratorNext(iter)) != 0 && !opened)
        {
            IOUSBDeviceInterface** dev = queryDeviceInterface(svc);
            IOObjectRelease(svc);
            if (!dev) continue;

            uint16_t vid = 0, pid = 0;
            if (getUsbId(dev, vid, pid) && vid == kGoogleVid && isAoaPid(pid))
            {
                if ((*dev)->USBDeviceOpen(dev) == kIOReturnSuccess || (*dev)->USBDeviceOpenSeize(dev) == kIOReturnSuccess)
                {
                    (*dev)->SetConfiguration(dev, 1);
                    if (openBulkInterface(dev))
                        opened = true;
                    (*dev)->USBDeviceClose(dev);
                }
            }
            (*dev)->Release(dev);
        }
        IOObjectRelease(iter);
        return opened;
    }

    bool openBulkInterface(IOUSBDeviceInterface** dev)
    {
        IOUSBFindInterfaceRequest req{};
        req.bInterfaceClass = 0xFF;
        req.bInterfaceSubClass = 0xFF;
        req.bInterfaceProtocol = 0x00;
        req.bAlternateSetting = kIOUSBFindInterfaceDontCare;

        io_iterator_t iter = 0;
        if ((*dev)->CreateInterfaceIterator(dev, &req, &iter) != kIOReturnSuccess)
            return false;

        bool ok = false;
        io_service_t usbIface = 0;
        while ((usbIface = IOIteratorNext(iter)) != 0 && !ok)
        {
            IOCFPlugInInterface** plugIn = nullptr;
            SInt32 score = 0;
            if (IOCreatePlugInInterfaceForService(usbIface, kIOUSBInterfaceUserClientTypeID,
                                                  kIOCFPlugInInterfaceID, &plugIn, &score) == kIOReturnSuccess && plugIn)
            {
                IOUSBInterfaceInterface182** intf = nullptr;
                HRESULT res = (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID182),
                                                        reinterpret_cast<LPVOID*>(&intf));
                (*plugIn)->Release(plugIn);
                if (res == S_OK && intf)
                {
                    if ((*intf)->USBInterfaceOpen(intf) == kIOReturnSuccess)
                    {
                        UInt8 numEp = 0;
                        UInt8 foundIn = 0, foundOut = 0;
                        if ((*intf)->GetNumEndpoints(intf, &numEp) == kIOReturnSuccess)
                        {
                            for (UInt8 p = 1; p <= numEp; ++p)
                            {
                                UInt8 dir = 0, num = 0, xfer = 0, ivl = 0;
                                UInt16 maxPkt = 0;
                                if ((*intf)->GetPipeProperties(intf, p, &dir, &num, &xfer, &maxPkt, &ivl) == kIOReturnSuccess)
                                {
                                    if (xfer == kUSBBulk)
                                    {
                                        if (dir == kUSBIn && foundIn == 0) foundIn = p;
                                        else if (dir == kUSBOut && foundOut == 0) foundOut = p;
                                    }
                                }
                            }
                        }
                        if (foundIn != 0 && foundOut != 0)
                        {
                            iface_ = intf;
                            inPipe_ = foundIn;
                            outPipe_ = foundOut;
                            ok = true;
                        }
                        else
                        {
                            (*intf)->USBInterfaceClose(intf);
                            (*intf)->Release(intf);
                        }
                    }
                    else
                    {
                        (*intf)->Release(intf);
                    }
                }
            }
            IOObjectRelease(usbIface);
        }
        IOObjectRelease(iter);
        return ok;
    }

    bool trySwitchAndroidToAoa()
    {
        CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
        if (!match) return false;
        io_iterator_t iter = 0;
        if (IOServiceGetMatchingServices(kIOMasterPortDefault, match, &iter) != kIOReturnSuccess)
            return false;

        bool switched = false;
        io_service_t svc = 0;
        while ((svc = IOIteratorNext(iter)) != 0 && !switched)
        {
            IOUSBDeviceInterface** dev = queryDeviceInterface(svc);
            IOObjectRelease(svc);
            if (!dev) continue;

            uint16_t vid = 0, pid = 0;
            if (!getUsbId(dev, vid, pid) || vid == 0x05AC || vid == 0x1D6B || (vid == kGoogleVid && isAoaPid(pid)))
            {
                (*dev)->Release(dev);
                continue;
            }
            UInt8 devClass = 0;
            (*dev)->GetDeviceClass(dev, &devClass);
            if (devClass == 0x09) // hub
            {
                (*dev)->Release(dev);
                continue;
            }

            if ((*dev)->USBDeviceOpen(dev) == kIOReturnSuccess)
            {
                uint16_t proto = 0;
                IOUSBDevRequest getProto{};
                getProto.bmRequestType = USBmakebmRequestType(kUSBIn, kUSBVendor, kUSBDevice);
                getProto.bRequest = 51;
                getProto.wValue = 0;
                getProto.wIndex = 0;
                getProto.wLength = 2;
                getProto.pData = &proto;

                if ((*dev)->DeviceRequest(dev, &getProto) == kIOReturnSuccess && proto >= 1)
                {
                    bool sOk = sendAoaString(dev, 0, "RemoteJSFX")
                            && sendAoaString(dev, 1, "RemoteJSFX-DSP")
                            && sendAoaString(dev, 2, "RemoteJSFX Audio DSP Host")
                            && sendAoaString(dev, 3, "6.0")
                            && sendAoaString(dev, 4, "https://github.com/qj6216578-blip/dsp-")
                            && sendAoaString(dev, 5, "RJFX60");
                    if (sOk)
                    {
                        IOUSBDevRequest startReq{};
                        startReq.bmRequestType = USBmakebmRequestType(kUSBOut, kUSBVendor, kUSBDevice);
                        startReq.bRequest = 53;
                        startReq.wValue = 0;
                        startReq.wIndex = 0;
                        startReq.wLength = 0;
                        startReq.pData = nullptr;
                        if ((*dev)->DeviceRequest(dev, &startReq) == kIOReturnSuccess)
                            switched = true;
                    }
                }
                (*dev)->USBDeviceClose(dev);
            }
            (*dev)->Release(dev);
        }
        IOObjectRelease(iter);
        return switched;
    }

    std::mutex closeMutex_;
    std::mutex writeMutex_;
    std::atomic<bool> open_{ false };
    IOUSBInterfaceInterface182** iface_ = nullptr;
    UInt8 inPipe_ = 0;
    UInt8 outPipe_ = 0;
};

} // namespace remotejsfx

#else
// Non-macOS stub so Windows x64 VST3 CI stays green cleanly.
namespace remotejsfx {
class MacUsbAoa
{
public:
    bool isOpen() const { return false; }
    int openOrSwitch() { return -1; }
    void close() {}
    int readSome(void*, int, uint32_t) { return -1; }
    bool writeAll(const void*, int, uint32_t) { return false; }
};
} // namespace remotejsfx
#endif
