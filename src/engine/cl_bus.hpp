/*
 * CrossLink bus access for the engine: the kernel WaveRT bus when its driver is installed, else the user-mode SHM
 * ring v2.
 *
 *   WinKernelWaveRtBridge   Windows: opens \\.\CrossLinkBus (control device of driver/windows_wdm) and maps the
 *                           driver's non-paged bus into this process with IOCTL_CROSSLINK_MAP_BUS. The pages hold
 *                           exactly the SHM v2 layout (ClShmHeader + rings), so everything above this class is the
 *                           same code for both. The driver allows one mapping at a time (STATUS_DEVICE_BUSY).
 *                           Other systems: always NotPresent.
 *   BusMapping              what the engine holds: kernel bus first, clean fallback to ShmMapping (named mapping
 *                           "Local\CrossLinkShmV2" / POSIX shm) when the device is absent, busy or not a valid bus.
 *
 * The IOCTL codes are those of driver/windows_wdm/cl_kbus.h (CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8C1 / 0x8C2,
 * METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)); the user-mode side spells them out so that it needs no WDK
 * header.
 */
#ifndef CROSSLINK_BUS_HPP
#define CROSSLINK_BUS_HPP

#include "crosslink/cl_shm_map.hpp"

#include <cstdint>

namespace crosslink {

class WinKernelWaveRtBridge {
public:
    enum class Result : uint8_t { Mapped = 0, NotPresent = 1, Busy = 2, Invalid = 3, Failed = 4 };

    WinKernelWaveRtBridge() = default;
    WinKernelWaveRtBridge(const WinKernelWaveRtBridge &) = delete;
    WinKernelWaveRtBridge &operator=(const WinKernelWaveRtBridge &) = delete;
    ~WinKernelWaveRtBridge() { close(); }

    /* \\.\CrossLinkBus as a Win32 path */
    static const wchar_t *device_path() { return L"\\\\.\\CrossLinkBus"; }
    static uint32_t ioctl_map();
    static uint32_t ioctl_unmap();

    /* is the kernel bus device there (opens and closes a handle, maps nothing) */
    static bool device_present();

    Result open();
    void close();
    ClShmHeader *header() const { return static_cast<ClShmHeader *>(base_); }
    bool mapped() const { return base_ != nullptr; }
    uint32_t last_os_error() const { return os_error_; }
    static const char *result_name(Result r);

private:
    void *dev_ = nullptr; /* HANDLE */
    void *base_ = nullptr;
    uint32_t os_error_ = 0u;
};

class BusMapping {
public:
    enum class Backend : uint8_t { None = 0, KernelWaveRt = 1, UserShm = 2 };

    BusMapping() = default;
    BusMapping(const BusMapping &) = delete;
    BusMapping &operator=(const BusMapping &) = delete;
    ~BusMapping() { close(); }

    /* kernel bus first (unless prefer_kernel is false), else the user SHM bus (created if missing when create) */
    bool open(bool create, bool prefer_kernel = true);
    void close();
    ClShmHeader *header() const;
    Backend backend() const { return backend_; }
    /* why the kernel bus is not used (NotPresent on every system without the WaveRT driver) */
    WinKernelWaveRtBridge::Result kernel_result() const { return kernel_result_; }
    static const char *backend_name(Backend b);

private:
    WinKernelWaveRtBridge kernel_;
    ShmMapping shm_;
    Backend backend_ = Backend::None;
    WinKernelWaveRtBridge::Result kernel_result_ = WinKernelWaveRtBridge::Result::NotPresent;
};

} /* namespace crosslink */
#endif
