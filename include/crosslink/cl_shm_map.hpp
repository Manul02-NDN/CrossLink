/*
 * Maps the CrossLink SHM Ring (cl_virtual_shm.h): POSIX shm_open (macOS / Linux) or a named file mapping (Windows).
 * Header-only so the macOS driver, the Windows ASIO bridge, the engine and the tests share one implementation.
 */
#ifndef CROSSLINK_CL_SHM_MAP_HPP
#define CROSSLINK_CL_SHM_MAP_HPP

#include "crosslink/cl_virtual_shm.h"

#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crosslink {

class ShmMapping {
public:
    ShmMapping() = default;
    ShmMapping(const ShmMapping &) = delete;
    ShmMapping &operator=(const ShmMapping &) = delete;
    ~ShmMapping() { close(); }

    /*
     * Opens the bus, creating and formatting it if it does not exist yet (create = true). The creator makes it
     * world-read/writable (macOS: coreaudiod's driver service runs as another user). name = nullptr: default name.
     */
    bool open(const char *name, bool create) {
        close();
        const uint64_t size = cl_shm_total_bytes();
#if defined(_WIN32)
        const char *nm = name != nullptr ? name : CL_SHM_NAME_WIN32;
        HANDLE h = create ? CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(size >> 32),
                                               static_cast<DWORD>(size & 0xFFFFFFFFu), nm)
                          : OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, nm);
        if (h == nullptr) return false;
        const bool existed = create && GetLastError() == ERROR_ALREADY_EXISTS;
        void *m = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(size));
        if (m == nullptr) { CloseHandle(h); return false; }
        handle_ = h;
        base_ = m;
        size_ = size;
        if (create && !existed) shm_format(base_);
        created_ = create && !existed;
#else
        const char *nm = name != nullptr ? name : CL_SHM_NAME_POSIX;
        std::strncpy(name_, nm, sizeof(name_) - 1u);
        bool made = false;
        int fd = -1;
        if (create) {
            fd = shm_open(nm, O_RDWR | O_CREAT | O_EXCL, 0666);
            if (fd >= 0) {
                made = true;
                (void)fchmod(fd, 0666);
                if (ftruncate(fd, static_cast<off_t>(size)) != 0) { ::close(fd); shm_unlink(nm); return false; }
            }
        }
        if (fd < 0) fd = shm_open(nm, O_RDWR, 0666);
        if (fd < 0) return false;
        struct stat st {};
        if (fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_size) < size) {
            /* an older / foreign object under this name: never resize what someone else created */
            ::close(fd);
            return false;
        }
        void *m = mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        base_ = m;
        size_ = size;
        if (made) shm_format(base_);
        created_ = made;
#endif
        if (!shm_valid(base_, size_)) { close(); return false; }
        return true;
    }

    /* opens a logical slot: "" / nullptr = the system slot of the installed drivers, else e.g. "CrossLink_DAW_Direct" */
    bool open_slot(const char *logical, bool create) {
        char nm[64];
        if (!shm_platform_name(logical, nm, sizeof(nm))) return false;
        return open(nm, create);
    }

    void close() {
#if defined(_WIN32)
        if (base_ != nullptr) UnmapViewOfFile(base_);
        if (handle_ != nullptr) CloseHandle(handle_);
        handle_ = nullptr;
#else
        if (base_ != nullptr) munmap(base_, static_cast<size_t>(size_));
#endif
        base_ = nullptr;
        size_ = 0u;
    }

    /* POSIX only: removes the name (the mapping stays valid for whoever has it open) */
    void unlink() {
#if !defined(_WIN32)
        if (name_[0] != '\0') shm_unlink(name_);
#endif
    }

    bool         is_open() const { return base_ != nullptr; }
    bool         created() const { return created_; }
    void        *base() const { return base_; }
    uint64_t     size() const { return size_; }
    ClShmHeader *header() const { return static_cast<ClShmHeader *>(base_); }

private:
    void    *base_ = nullptr;
    uint64_t size_ = 0u;
    bool     created_ = false;
#if defined(_WIN32)
    HANDLE handle_ = nullptr;
#else
    char name_[64] = {};
#endif
};

} /* namespace crosslink */
#endif /* CROSSLINK_CL_SHM_MAP_HPP */
