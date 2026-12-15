#include "cl_bus.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

namespace crosslink {

namespace {
/* CTL_CODE(DeviceType, Function, Method, Access) = (DeviceType << 16) | (Access << 14) | (Function << 2) | Method */
constexpr uint32_t ctl_code(uint32_t dev, uint32_t fn, uint32_t method, uint32_t access) { return (dev << 16) | (access << 14) | (fn << 2) | method; }
constexpr uint32_t kFileDeviceUnknown = 0x22u, kMethodBuffered = 0u, kFileReadWriteAccess = 0x1u | 0x2u;
} /* namespace */

uint32_t WinKernelWaveRtBridge::ioctl_map() { return ctl_code(kFileDeviceUnknown, 0x8C1u, kMethodBuffered, kFileReadWriteAccess); }
uint32_t WinKernelWaveRtBridge::ioctl_unmap() { return ctl_code(kFileDeviceUnknown, 0x8C2u, kMethodBuffered, kFileReadWriteAccess); }

const char *WinKernelWaveRtBridge::result_name(Result r) {
    switch (r) {
    case Result::Mapped: return "mapped";
    case Result::NotPresent: return "kernel bus device not present";
    case Result::Busy: return "kernel bus already mapped by another engine";
    case Result::Invalid: return "kernel bus has no valid SHM v2 layout";
    case Result::Failed: return "kernel bus open / map failed";
    }
    return "?";
}

#if defined(_WIN32)
static_assert(CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8C1, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS) == 0x0022E304u, "IOCTL_CROSSLINK_MAP_BUS");

bool WinKernelWaveRtBridge::device_present() {
    HANDLE h = CreateFileW(device_path(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

WinKernelWaveRtBridge::Result WinKernelWaveRtBridge::open() {
    close();
    HANDLE h = CreateFileW(device_path(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        os_error_ = GetLastError();
        return (os_error_ == ERROR_FILE_NOT_FOUND || os_error_ == ERROR_PATH_NOT_FOUND) ? Result::NotPresent : Result::Failed;
    }
    ULONG64 va = 0u;
    DWORD got = 0u;
    if (!DeviceIoControl(h, ioctl_map(), nullptr, 0u, &va, sizeof(va), &got, nullptr) || got != sizeof(va) || va == 0u) {
        os_error_ = GetLastError();
        CloseHandle(h);
        return os_error_ == ERROR_BUSY ? Result::Busy : Result::Failed;
    }
    void *base = reinterpret_cast<void *>(static_cast<uintptr_t>(va));
    if (!shm_valid(base, cl_shm_total_bytes())) {
        DWORD dummy = 0u;
        (void)DeviceIoControl(h, ioctl_unmap(), nullptr, 0u, nullptr, 0u, &dummy, nullptr);
        CloseHandle(h);
        os_error_ = 0u;
        return Result::Invalid;
    }
    dev_ = h;
    base_ = base;
    os_error_ = 0u;
    return Result::Mapped;
}

void WinKernelWaveRtBridge::close() {
    if (dev_ != nullptr) {
        DWORD dummy = 0u;
        (void)DeviceIoControl(static_cast<HANDLE>(dev_), ioctl_unmap(), nullptr, 0u, nullptr, 0u, &dummy, nullptr);
        CloseHandle(static_cast<HANDLE>(dev_)); /* IRP_MJ_CLEANUP unmaps as well */
    }
    dev_ = nullptr;
    base_ = nullptr;
}
#else
bool WinKernelWaveRtBridge::device_present() { return false; }
WinKernelWaveRtBridge::Result WinKernelWaveRtBridge::open() { os_error_ = 0u; return Result::NotPresent; }
void WinKernelWaveRtBridge::close() { dev_ = nullptr; base_ = nullptr; }
#endif

const char *BusMapping::backend_name(Backend b) {
    switch (b) {
    case Backend::KernelWaveRt: return "kernel WaveRT bus";
    case Backend::UserShm: return "SHM ring v2";
    case Backend::None: break;
    }
    return "none";
}

bool BusMapping::open(bool create, bool prefer_kernel) {
    close();
    kernel_result_ = prefer_kernel ? kernel_.open() : WinKernelWaveRtBridge::Result::NotPresent;
    if (kernel_result_ == WinKernelWaveRtBridge::Result::Mapped) {
        backend_ = Backend::KernelWaveRt;
        return true;
    }
    if (shm_.open(nullptr, create)) {
        backend_ = Backend::UserShm;
        return true;
    }
    return false;
}

void BusMapping::close() {
    kernel_.close();
    shm_.close();
    backend_ = Backend::None;
}

ClShmHeader *BusMapping::header() const {
    if (backend_ == Backend::KernelWaveRt) return kernel_.header();
    if (backend_ == Backend::UserShm) return const_cast<ShmMapping &>(shm_).header();
    return nullptr;
}

} /* namespace crosslink */
