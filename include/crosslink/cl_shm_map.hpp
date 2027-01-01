/*
 * Maps the CrossLink Unified SHM Bus v2.1 (cl_virtual_shm.h):
 *   1. ShmMapping       — Slot 1 (CrossLink_Virtual_System) & Slot 2 (CrossLink_DAW_Direct) SPSC 256x256 Int32LSB
 *   2. TapMapping       — Slot 3 (CrossLink_Broadcast_Tap) SPMC Lock-Free 256-ch Int32LSB Broadcast Tap
 *   3. LegacyBusMirror  — Dormant 0%-CPU backward-compatible mirror of CrossLinkAudioBus_v1 (64-ch float32, AVX2),
 *                         with Win32 live-bus safety (never memsets an active bus) & permissive cross-elevation DACL.
 *
 * Header-only so macOS HAL, Windows ASIO bridge, CrossLinkEngine, obs-lanvid, and tests share one implementation.
 */
#ifndef CROSSLINK_CL_SHM_MAP_HPP
#define CROSSLINK_CL_SHM_MAP_HPP

#include "crosslink/cl_virtual_shm.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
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

#if defined(_M_X64) || defined(_M_AMD64) || defined(__SSE2__)
#include <emmintrin.h>
#define CL_SHM_SSE2 1
#endif

namespace crosslink {

#if defined(_WIN32)
/*
 * Permissive session-local DACL granting FILE_MAP_ALL_ACCESS / GENERIC_ALL to Authenticated Users (S-1-5-11),
 * Administrators (S-1-5-32-544), and Local System (S-1-5-18). Prevents ERROR_ACCESS_DENIED when OBS Studio runs
 * elevated (Admin) while CrossLinkStudio / BroadcastDAW / REAPER runs as a standard user.
 * Uses only Win32 advapi32.dll (0 extra DLL dependencies).
 */
struct WinPermissiveSa {
    SECURITY_ATTRIBUTES sa{};
    SECURITY_DESCRIPTOR sd{};
    alignas(8) uint8_t acl_buf[256]{};
    alignas(8) uint8_t sid_auth[SECURITY_MAX_SID_SIZE]{};
    alignas(8) uint8_t sid_adm[SECURITY_MAX_SID_SIZE]{};
    alignas(8) uint8_t sid_sys[SECURITY_MAX_SID_SIZE]{};
    bool ok = false;

    WinPermissiveSa() {
        if (!InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION)) return;
        auto *acl = reinterpret_cast<PACL>(acl_buf);
        if (!InitializeAcl(acl, sizeof(acl_buf), ACL_REVISION)) return;
        DWORD sz1 = sizeof(sid_auth), sz2 = sizeof(sid_adm), sz3 = sizeof(sid_sys);
        if (CreateWellKnownSid(WinAuthenticatedUserSid, nullptr, sid_auth, &sz1))
            (void)AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL | FILE_MAP_ALL_ACCESS, sid_auth);
        if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid_adm, &sz2))
            (void)AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL | FILE_MAP_ALL_ACCESS, sid_adm);
        if (CreateWellKnownSid(WinLocalSystemSid, nullptr, sid_sys, &sz3))
            (void)AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL | FILE_MAP_ALL_ACCESS, sid_sys);
        if (!SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE)) return;
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = &sd;
        sa.bInheritHandle = FALSE;
        ok = true;
    }

    SECURITY_ATTRIBUTES *ptr() { return ok ? &sa : nullptr; }
};
#endif

/* =================================================================================================== */
/* 1. SPSC Bus Mapping (Slot 1: CrossLink_Virtual_System, Slot 2: CrossLink_DAW_Direct)                */

class ShmMapping {
public:
    ShmMapping() = default;
    ShmMapping(const ShmMapping &) = delete;
    ShmMapping &operator=(const ShmMapping &) = delete;
    ~ShmMapping() { close(); }

    bool open(const char *name, bool create) {
        close();
        const uint64_t size = cl_shm_total_bytes();
#if defined(_WIN32)
        const char *nm = name != nullptr ? name : CL_SHM_NAME_WIN32;
        WinPermissiveSa psa;
        HANDLE h = create ? CreateFileMappingA(INVALID_HANDLE_VALUE, psa.ptr(), PAGE_READWRITE,
                                               static_cast<DWORD>(size >> 32), static_cast<DWORD>(size & 0xFFFFFFFFu), nm)
                          : OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, nm);
        if (h == nullptr) return false;
        const bool existed = create && GetLastError() == ERROR_ALREADY_EXISTS;
        void *m = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(size));
        if (m == nullptr) { CloseHandle(h); return false; }
        handle_ = h;
        base_ = m;
        size_ = size;
        if (create && !existed) {
            shm_format(base_);
        } else if (existed) {
            /* Wait briefly if the creator is still stamping magic */
            const auto *hdr = static_cast<const ClShmHeader *>(base_);
            for (int w = 0; w < 25 && hdr->magic != CL_SHM_MAGIC; ++w) Sleep(1);
        }
        created_ = create && !existed;
#else
        const char *nm = name != nullptr ? name : CL_SHM_NAME_POSIX;
        std::snprintf(name_, sizeof(name_), "%s", nm);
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

/* =================================================================================================== */
/* 2. Slot 3: SPMC Lock-Free Broadcast Tap Mapping ("CrossLink_Broadcast_Tap")                         */

class TapMapping {
public:
    TapMapping() = default;
    TapMapping(const TapMapping &) = delete;
    TapMapping &operator=(const TapMapping &) = delete;
    ~TapMapping() { close(); }

    bool open_slot(const char *logical, bool create) {
        close();
        const char *slot = (logical != nullptr && logical[0] != '\0') ? logical : CL_SHM_BROADCAST_TAP;
        char nm[64];
        if (!shm_platform_name(slot, nm, sizeof(nm))) return false;
        const uint64_t size = cl_tap_total_bytes();
#if defined(_WIN32)
        WinPermissiveSa psa;
        HANDLE h = create ? CreateFileMappingA(INVALID_HANDLE_VALUE, psa.ptr(), PAGE_READWRITE,
                                               static_cast<DWORD>(size >> 32), static_cast<DWORD>(size & 0xFFFFFFFFu), nm)
                          : OpenFileMappingA(FILE_MAP_READ, FALSE, nm);
        if (h == nullptr && !create) h = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, nm);
        if (h == nullptr) return false;
        const bool existed = create && GetLastError() == ERROR_ALREADY_EXISTS;
        void *m = MapViewOfFile(h, create ? FILE_MAP_ALL_ACCESS : FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(size));
        if (m == nullptr) { CloseHandle(h); return false; }
        handle_ = h;
        block_ = static_cast<ClBroadcastTapBlock *>(m);
        size_ = size;
        if (create && !existed) {
            tap_format(block_);
        } else if (existed) {
            for (int w = 0; w < 25 && block_->magic != CL_TAP_MAGIC; ++w) Sleep(1);
            if (create && block_->magic != CL_TAP_MAGIC) tap_format(block_);
        }
        created_ = create && !existed;
#else
        std::snprintf(name_, sizeof(name_), "%s", nm);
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
        if (fd < 0) fd = shm_open(nm, create ? O_RDWR : O_RDONLY, 0666);
        if (fd < 0) return false;
        struct stat st {};
        if (fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_size) < size) {
            ::close(fd);
            return false;
        }
        void *m = mmap(nullptr, static_cast<size_t>(size), create ? (PROT_READ | PROT_WRITE) : PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        block_ = static_cast<ClBroadcastTapBlock *>(m);
        size_ = size;
        if (made) tap_format(block_);
        created_ = made;
#endif
        if (!tap_valid(block_, size_)) { close(); return false; }
        return true;
    }

    void close() {
#if defined(_WIN32)
        if (block_ != nullptr) UnmapViewOfFile(block_);
        if (handle_ != nullptr) CloseHandle(handle_);
        handle_ = nullptr;
#else
        if (block_ != nullptr) munmap(block_, static_cast<size_t>(size_));
#endif
        block_ = nullptr;
        size_ = 0u;
    }

    bool                 is_open() const { return block_ != nullptr; }
    bool                 created() const { return created_; }
    ClBroadcastTapBlock *block() const { return block_; }

private:
    ClBroadcastTapBlock *block_ = nullptr;
    uint64_t             size_ = 0u;
    bool                 created_ = false;
#if defined(_WIN32)
    HANDLE handle_ = nullptr;
#else
    char name_[64] = {};
#endif
};

/* =================================================================================================== */
/* 2b. Multi-Host ASIO Client Lease & Secondary TX Subslot Mapping ("CrossLink_ASIO_MultiTx")          */

class MultiTxMapping {
public:
    MultiTxMapping() = default;
    MultiTxMapping(const MultiTxMapping &) = delete;
    MultiTxMapping &operator=(const MultiTxMapping &) = delete;
    ~MultiTxMapping() { close(); }

    bool open_slot(const char *logical = nullptr, bool create = true) {
        close();
        const char *slot = (logical != nullptr && logical[0] != '\0') ? logical : CL_SHM_ASIO_MULTI_TX;
        char nm[64];
        if (!shm_platform_name(slot, nm, sizeof(nm))) return false;
        const uint64_t size = cl_multi_tx_total_bytes();
#if defined(_WIN32)
        WinPermissiveSa psa;
        HANDLE h = create ? CreateFileMappingA(INVALID_HANDLE_VALUE, psa.ptr(), PAGE_READWRITE,
                                               static_cast<DWORD>(size >> 32), static_cast<DWORD>(size & 0xFFFFFFFFu), nm)
                          : OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, nm);
        if (h == nullptr) return false;
        const bool existed = create && GetLastError() == ERROR_ALREADY_EXISTS;
        void *m = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(size));
        if (m == nullptr) { CloseHandle(h); return false; }
        handle_ = h;
        block_ = static_cast<ClAsioMultiTxBlock *>(m);
        size_ = size;
        if (create && !existed) {
            multi_tx_format(block_);
        } else if (existed) {
            for (int w = 0; w < 25 && block_->magic != CL_MULTI_TX_MAGIC; ++w) Sleep(1);
            if (create && block_->magic != CL_MULTI_TX_MAGIC) multi_tx_format(block_);
        }
        created_ = create && !existed;
#else
        std::snprintf(name_, sizeof(name_), "%s", nm);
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
            ::close(fd);
            return false;
        }
        void *m = mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        block_ = static_cast<ClAsioMultiTxBlock *>(m);
        size_ = size;
        if (made) multi_tx_format(block_);
        created_ = made;
#endif
        if (!multi_tx_valid(block_, size_)) { close(); return false; }
        return true;
    }

    void close() {
#if defined(_WIN32)
        if (block_ != nullptr) UnmapViewOfFile(block_);
        if (handle_ != nullptr) CloseHandle(handle_);
        handle_ = nullptr;
#else
        if (block_ != nullptr) munmap(block_, static_cast<size_t>(size_));
#endif
        block_ = nullptr;
        size_ = 0u;
    }

    bool                is_open() const { return block_ != nullptr; }
    bool                created() const { return created_; }
    ClAsioMultiTxBlock *block() const { return block_; }

private:
    ClAsioMultiTxBlock *block_ = nullptr;
    uint64_t            size_ = 0u;
    bool                created_ = false;
#if defined(_WIN32)
    HANDLE handle_ = nullptr;
#else
    char name_[64] = {};
#endif
};

/* =================================================================================================== */
/* 3. Dormant Backward-Compatible Legacy 64-ch Bus Mirror ("CrossLinkAudioBus_v1", 0% CPU when idle)   */

constexpr uint32_t kLegacyBusMagic    = 0x42414C43u; /* "CLAB" */
constexpr uint32_t kLegacyBusVersion  = 2u;
constexpr uint32_t kLegacyBusChannels = 64u;
constexpr uint32_t kLegacyBusFrames   = 16384u;
constexpr const char *kLegacyBusName  = "CrossLinkAudioBus_v1";

struct CL_ALIGN64 ClLegacyRing {
    CL_ALIGN64 std::atomic<uint64_t> write_pos;
    CL_ALIGN64 std::atomic<uint64_t> read_pos;
    CL_ALIGN64 std::atomic<uint64_t> overruns;
    std::atomic<uint64_t> underruns;
    float data[kLegacyBusChannels][kLegacyBusFrames];
};

struct ClLegacyBusHeader {
    std::atomic<uint32_t> magic;
    uint32_t version;
    uint32_t channels;
    uint32_t frames;
    std::atomic<uint32_t> sample_rate;
    std::atomic<uint32_t> buffer_size;
    std::atomic<uint32_t> active_channels;
    std::atomic<uint32_t> driver_running;
    std::atomic<uint64_t> driver_heartbeat_ms;
    std::atomic<uint64_t> host_heartbeat_ms;
    std::atomic<uint32_t> target_latency_ms;
    std::atomic<uint32_t> clock_synced;
    std::atomic<int32_t>  clock_skew_ppb;
    uint32_t reserved;
    char driver_name[64];
};

struct ClLegacyBusLayout {
    ClLegacyBusHeader hdr;
    ClLegacyRing      tx;
    ClLegacyRing      rx;
};

inline uint64_t legacy_bus_now_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

class LegacyBusMirror {
public:
    LegacyBusMirror() = default;
    LegacyBusMirror(const LegacyBusMirror &) = delete;
    LegacyBusMirror &operator=(const LegacyBusMirror &) = delete;
    ~LegacyBusMirror() { close(); }

    /*
     * Safe attach/create for CrossLinkAudioBus_v1:
     * Fixes audit bug in shm_audio_bridge.cpp:41-127 — NEVER memsets over an already-open live bus!
     */
    bool open(const char *logical = nullptr, bool create = true) {
        close();
        const char *nm = (logical != nullptr && logical[0] != '\0') ? logical : kLegacyBusName;
        constexpr size_t kSize = sizeof(ClLegacyBusLayout);
        bool created = false;
#if defined(_WIN32)
        char full[96];
        std::snprintf(full, sizeof(full), "Local\\%s", nm);
        WinPermissiveSa psa;
        HANDLE h = create ? CreateFileMappingA(INVALID_HANDLE_VALUE, psa.ptr(), PAGE_READWRITE, 0, static_cast<DWORD>(kSize), full)
                          : OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, full);
        if (h == nullptr) return false;
        created = create && (GetLastError() != ERROR_ALREADY_EXISTS);
        void *mem = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, kSize);
        if (mem == nullptr) { CloseHandle(h); return false; }
        handle_ = h;
        bus_ = static_cast<ClLegacyBusLayout *>(mem);
        if (!created) {
            for (int w = 0; w < 25 && bus_->hdr.magic.load(std::memory_order_acquire) != kLegacyBusMagic; ++w) Sleep(1);
        }
#else
        char full[96];
        std::snprintf(full, sizeof(full), "/%s", nm);
        int fd = -1;
        if (create) {
            fd = shm_open(full, O_RDWR | O_CREAT | O_EXCL, 0666);
            if (fd >= 0) {
                created = true;
                (void)fchmod(fd, 0666);
                if (ftruncate(fd, static_cast<off_t>(kSize)) != 0) { ::close(fd); shm_unlink(full); return false; }
            }
        }
        if (fd < 0) fd = shm_open(full, O_RDWR, 0666);
        if (fd < 0) return false;
        struct stat st {};
        if (fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < kSize) { ::close(fd); return false; }
        void *mem = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (mem == MAP_FAILED) return false;
        bus_ = static_cast<ClLegacyBusLayout *>(mem);
#endif
        ClLegacyBusHeader &h0 = bus_->hdr;
        const bool valid_existing = !created &&
                                    h0.magic.load(std::memory_order_acquire) == kLegacyBusMagic &&
                                    h0.version == kLegacyBusVersion &&
                                    h0.channels == kLegacyBusChannels &&
                                    h0.frames == kLegacyBusFrames;
        if (!valid_existing) {
            if (!create) { close(); return false; }
            /* Only format if newly created OR stale (no live host/driver heartbeat within 2 s) */
            if (!created) {
                const uint64_t now = legacy_bus_now_ms();
                const uint64_t hhb = h0.host_heartbeat_ms.load(std::memory_order_acquire);
                const uint64_t dhb = h0.driver_heartbeat_ms.load(std::memory_order_acquire);
                if ((hhb != 0u && now - hhb < 2000u) || (dhb != 0u && now - dhb < 2000u)) {
                    close();
                    return false;
                }
            }
            std::memset(static_cast<void *>(bus_), 0, kSize);
            h0.version  = kLegacyBusVersion;
            h0.channels = kLegacyBusChannels;
            h0.frames   = kLegacyBusFrames;
            h0.sample_rate.store(48000u, std::memory_order_relaxed);
            h0.target_latency_ms.store(12u, std::memory_order_relaxed);
            h0.magic.store(kLegacyBusMagic, std::memory_order_release);
        }
        return true;
    }

    void close() {
        if (bus_ == nullptr) return;
#if defined(_WIN32)
        UnmapViewOfFile(bus_);
        if (handle_ != nullptr) CloseHandle(handle_);
        handle_ = nullptr;
#else
        munmap(bus_, sizeof(ClLegacyBusLayout));
#endif
        bus_ = nullptr;
    }

    bool               is_open() const { return bus_ != nullptr; }
    ClLegacyBusLayout *layout() const { return bus_; }

    void host_heartbeat(uint32_t sample_rate, uint32_t active_ch) {
        if (bus_ == nullptr) return;
        bus_->hdr.sample_rate.store(sample_rate, std::memory_order_relaxed);
        bus_->hdr.active_channels.store(std::min<uint32_t>(active_ch, kLegacyBusChannels), std::memory_order_relaxed);
        bus_->hdr.clock_synced.store(1u, std::memory_order_relaxed);
        bus_->hdr.host_heartbeat_ms.store(legacy_bus_now_ms(), std::memory_order_release);
    }

    /* True ONLY when an external legacy client updated driver_heartbeat_ms within the last 1000 ms */
    bool reader_active(uint64_t now_ms) const {
        if (bus_ == nullptr) return false;
        const uint64_t dhb = bus_->hdr.driver_heartbeat_ms.load(std::memory_order_acquire);
        return dhb != 0u && now_ms >= dhb && (now_ms - dhb) < 1000u;
    }

    /*
     * Dormant AVX2 Int32_24 -> float32 mirror:
     * Costs 0% CPU when no legacy reader is active! When a legacy reader polls driver_heartbeat_ms,
     * converts channels 0..min(channels, 64)-1 via AVX2 and publishes into bus_->rx.
     */
    bool mirror_rx_from_int32_24(const int32_t *planar_24,
                                 uint32_t channels,
                                 uint32_t frames,
                                 uint32_t planar_stride,
                                 uint64_t now_ms) {
        if (bus_ == nullptr || frames == 0u || !reader_active(now_ms)) return false;
        ClLegacyRing &r = bus_->rx;
        const uint32_t ch_n = std::min<uint32_t>(channels, kLegacyBusChannels);
        const uint64_t w = r.write_pos.load(std::memory_order_relaxed);
        const uint64_t rd = r.read_pos.load(std::memory_order_acquire);
        if (w >= rd && (w - rd) + frames > kLegacyBusFrames) {
            /* Advance read_pos if a peek-only legacy reader doesn't move read_pos, preventing false stall */
            r.read_pos.store((w + frames) - (kLegacyBusFrames / 2u), std::memory_order_release);
        }

        constexpr float kScale24 = 1.0f / 8388608.0f;
#if defined(CL_SHM_SSE2)
        const __m128 vscale = _mm_set1_ps(kScale24);
#endif
        const uint32_t mask = kLegacyBusFrames - 1u;
        for (uint32_t c = 0u; c < ch_n; ++c) {
            const int32_t *src = planar_24 + static_cast<size_t>(c) * planar_stride;
            float *dst_ring = r.data[c];
            const uint32_t pos0 = static_cast<uint32_t>(w & mask);
            if (pos0 + frames <= kLegacyBusFrames) {
                float *dst = dst_ring + pos0;
                uint32_t i = 0u;
#if defined(CL_SHM_SSE2)
                for (; i + 4u <= frames; i += 4u) {
                    const __m128i vi = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
                    const __m128  vf = _mm_mul_ps(_mm_cvtepi32_ps(vi), vscale);
                    _mm_storeu_ps(dst + i, vf);
                }
#endif
                for (; i < frames; ++i) dst[i] = static_cast<float>(src[i]) * kScale24;
            } else {
                for (uint32_t i = 0u; i < frames; ++i) {
                    dst_ring[(w + i) & mask] = static_cast<float>(src[i]) * kScale24;
                }
            }
        }
        for (uint32_t c = ch_n; c < kLegacyBusChannels; ++c) {
            float *dst_ring = r.data[c];
            for (uint32_t i = 0u; i < frames; ++i) dst_ring[(w + i) & mask] = 0.0f;
        }
        r.write_pos.store(w + frames, std::memory_order_release);
        return true;
    }

    /* Non-destructive reader for OBS / Legacy clients (wakes dormant mirror via driver_heartbeat_ms) */
    uint32_t read_rx_non_destructive(uint64_t &local_cursor,
                                     bool &cursor_init,
                                     uint32_t first_ch,
                                     uint32_t num_ch,
                                     float * const *out_planes,
                                     uint32_t max_frames) {
        if (bus_ == nullptr || out_planes == nullptr || max_frames == 0u || num_ch == 0u) return 0u;
        const uint64_t now = legacy_bus_now_ms();
        const uint64_t hhb = bus_->hdr.host_heartbeat_ms.load(std::memory_order_acquire);
        /* Wake up the host's dormant LegacyBusMirror */
        bus_->hdr.driver_running.store(1u, std::memory_order_relaxed);
        bus_->hdr.driver_heartbeat_ms.store(now, std::memory_order_release);
        if (hhb == 0u || (now > hhb && now - hhb > 1500u)) {
            cursor_init = false;
            return 0u;
        }
        const uint64_t w = bus_->rx.write_pos.load(std::memory_order_acquire);
        if (!cursor_init || w < local_cursor || (w - local_cursor) > (kLegacyBusFrames - 512u)) {
            local_cursor = (w > max_frames) ? (w - max_frames) : 0u;
            cursor_init = true;
        }
        const uint64_t avail = w - local_cursor;
        if (avail == 0u) return 0u;
        const uint32_t got = avail > max_frames ? max_frames : static_cast<uint32_t>(avail);
        const uint32_t mask = kLegacyBusFrames - 1u;
        for (uint32_t k = 0u; k < num_ch; ++k) {
            float *dst = out_planes[k];
            if (dst == nullptr) continue;
            const uint32_t sc = first_ch + k;
            if (sc >= kLegacyBusChannels) {
                std::memset(dst, 0, static_cast<size_t>(got) * sizeof(float));
            } else {
                const float *lane = bus_->rx.data[sc];
                for (uint32_t i = 0u; i < got; ++i) dst[i] = lane[(local_cursor + i) & mask];
            }
        }
        local_cursor += got;
        return got;
    }

private:
    ClLegacyBusLayout *bus_ = nullptr;
#if defined(_WIN32)
    HANDLE handle_ = nullptr;
#endif
};

} /* namespace crosslink */
#endif /* CROSSLINK_CL_SHM_MAP_HPP */
