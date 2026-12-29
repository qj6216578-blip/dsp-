#include "MacUsbAoa.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <AvailabilityMacros.h>
#include <algorithm>
#include <unistd.h>
#include <cstring>

namespace remotejsfx {
namespace {

constexpr uint16_t kGoogleVid = 0x18D1;
constexpr uint16_t kAoaPid0   = 0x2D00;
constexpr uint16_t kAoaPid1   = 0x2D01;
constexpr uint16_t kAoaPid4   = 0x2D04;
constexpr uint16_t kAoaPid5   = 0x2D05;
constexpr int kChunkBytes     = 16384;

inline mach_port_t mainIoPort()
{
#if defined(MAC_OS_VERSION_12_0) && defined(MAC_OS_X_VERSION_MIN_REQUIRED) && MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_VERSION_12_0
    return kIOMainPortDefault;
#else
    return kIOMasterPortDefault;
#endif
}

bool isAoaPid(uint16_t pid)
{
    return pid == kAoaPid0 || pid == kAoaPid1 || pid == kAoaPid4 || pid == kAoaPid5;
}

bool getUsbId(IOUSBDeviceInterface** dev, uint16_t& vid, uint16_t& pid)
{
    UInt16 v = 0, p = 0;
    if ((*dev)->GetDeviceVendor(dev, &v) != kIOReturnSuccess) return false;
    if ((*dev)->GetDeviceProduct(dev, &p) != kIOReturnSuccess) return false;
    vid = static_cast<uint16_t>(v);
    pid = static_cast<uint16_t>(p);
    return true;
}

IOUSBDeviceInterface** queryDeviceInterface(io_service_t svc)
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

bool sendAoaString(IOUSBDeviceInterface** dev, uint16_t index, const char* str)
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

bool openBulkInterfaceOnDevice(IOUSBDeviceInterface** dev, void*& outIface, uint8_t& outInPipe, uint8_t& outOutPipe)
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
                        (*intf)->AbortPipe(intf, foundIn);
                        (*intf)->AbortPipe(intf, foundOut);
                        (*intf)->ClearPipeStall(intf, foundIn);
                        (*intf)->ClearPipeStall(intf, foundOut);
                        // Drain any stale leftover bytes from a previous session (e.g. LAN->AOA switchback)
                        uint8_t drainBuf[4096];
                        for (int d = 0; d < 16; ++d)
                        {
                            UInt32 drainSz = sizeof(drainBuf);
                            IOReturn dkr = (*intf)->ReadPipeTO(intf, foundIn, drainBuf, &drainSz, 5, 5);
                            if (dkr != kIOReturnSuccess || drainSz == 0) break;
                        }
                        outIface = reinterpret_cast<void*>(intf);
                        outInPipe = static_cast<uint8_t>(foundIn);
                        outOutPipe = static_cast<uint8_t>(foundOut);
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

bool tryOpenAoaDevice(void*& outIface, uint8_t& outInPipe, uint8_t& outOutPipe)
{
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) return false;
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(mainIoPort(), match, &iter) != kIOReturnSuccess)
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
                UInt8 curCfg = 0;
                if ((*dev)->GetConfiguration(dev, &curCfg) != kIOReturnSuccess || curCfg != 1)
                    (*dev)->SetConfiguration(dev, 1);
                if (openBulkInterfaceOnDevice(dev, outIface, outInPipe, outOutPipe))
                    opened = true;
                (*dev)->USBDeviceClose(dev);
            }
        }
        (*dev)->Release(dev);
    }
    IOObjectRelease(iter);
    return opened;
}

bool trySwitchAndroidToAoa()
{
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) return false;
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(mainIoPort(), match, &iter) != kIOReturnSuccess)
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
        if (devClass == 0x09)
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

} // namespace

MacUsbAoa::MacUsbAoa() = default;
MacUsbAoa::~MacUsbAoa() { close(); }

int MacUsbAoa::openOrSwitch()
{
    close();
    if (tryOpenAoaDevice(iface_, inPipe_, outPipe_))
    {
        open_.store(true, std::memory_order_release);
        return 1;
    }
    if (trySwitchAndroidToAoa())
        return 0;
    return -1;
}

void MacUsbAoa::close()
{
    open_.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lk(closeMutex_);
    if (iface_)
    {
        auto** intf = reinterpret_cast<IOUSBInterfaceInterface182**>(iface_);
        (*intf)->AbortPipe(intf, inPipe_);
        (*intf)->AbortPipe(intf, outPipe_);
        (*intf)->ClearPipeStall(intf, inPipe_);
        (*intf)->ClearPipeStall(intf, outPipe_);
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        iface_ = nullptr;
    }
    inPipe_ = 0;
    outPipe_ = 0;
}

int MacUsbAoa::readSome(void* dst, int maxBytes, uint32_t timeoutMs)
{
    if (!open_.load(std::memory_order_acquire) || !iface_ || inPipe_ == 0 || maxBytes <= 0)
        return -1;
    auto** intf = reinterpret_cast<IOUSBInterfaceInterface182**>(iface_);
    UInt32 size = static_cast<UInt32>(maxBytes);
    IOReturn kr = (*intf)->ReadPipeTO(intf, inPipe_, dst, &size, timeoutMs, timeoutMs);
    if (kr == kIOReturnSuccess)
        return static_cast<int>(size);
    if (kr == kIOUSBTransactionTimeout)
        return 0;
    lastKr_.store(static_cast<int>(kr), std::memory_order_relaxed);
    return -1;
}

bool MacUsbAoa::writeAll(const void* src, int bytes, uint32_t timeoutMs)
{
    std::lock_guard<std::mutex> wl(writeMutex_);
    if (!open_.load(std::memory_order_acquire) || !iface_ || outPipe_ == 0)
        return false;
    auto** intf = reinterpret_cast<IOUSBInterfaceInterface182**>(iface_);
    const auto* ptr = static_cast<const uint8_t*>(src);
    int sent = 0;
    while (sent < bytes && open_.load(std::memory_order_acquire))
    {
        const int chunk = std::min(bytes - sent, kChunkBytes);
        IOReturn kr = (*intf)->WritePipeTO(intf, outPipe_,
                                           const_cast<uint8_t*>(ptr + sent),
                                           static_cast<UInt32>(chunk),
                                           timeoutMs, timeoutMs);
        // v8.16: Single in-place retry on transient USB timeout/not-ready/stall without altering byte framing
        if (kr == kIOUSBTransactionTimeout || kr == kIOReturnNotReady || kr == kIOUSBPipeStalled)
        {
            (*intf)->ClearPipeStall(intf, outPipe_);
            usleep(10000);
            if (open_.load(std::memory_order_acquire))
            {
                kr = (*intf)->WritePipeTO(intf, outPipe_,
                                          const_cast<uint8_t*>(ptr + sent),
                                          static_cast<UInt32>(chunk),
                                          timeoutMs, timeoutMs);
            }
        }
        if (kr != kIOReturnSuccess)
        {
            lastKr_.store(static_cast<int>(kr), std::memory_order_relaxed);
            return false;
        }
        sent += chunk;
    }
    return sent == bytes;
}

} // namespace remotejsfx

#else
namespace remotejsfx {
MacUsbAoa::MacUsbAoa() = default;
MacUsbAoa::~MacUsbAoa() = default;
int MacUsbAoa::openOrSwitch() { return -1; }
void MacUsbAoa::close() {}
int MacUsbAoa::readSome(void*, int, uint32_t) { return -1; }
bool MacUsbAoa::writeAll(const void*, int, uint32_t) { return false; }
} // namespace remotejsfx
#endif
