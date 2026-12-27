/*
 * LanVid ARCH-05A — Sovereign Intercom -> ChronoIEM & CrossLink Smooth Ducker
 * Copyright (c) 2026 LanVid Project Contributors
 * SPDX-License-Identifier: MIT (Licensed under the MIT License)
 *
 * Hard-RT Zero-Allocation (rt_alloc == 0, 0 mutexes on RT audio thread) bridge:
 *   - Reads LvIntercomIemShm ("Local\LanVidIntercomIem_v1" / "/lv_ic_iem_v1") lock-free.
 *   - When Talk to Stage, addressable IFB, or Partyline is active for monitor bus b
 *     (and heartbeat is fresh < 1.5 s), smoothly ducks artist monitor mix by -14.0 dB
 *     (8 ms attack / 180 ms release) and mixes director talkback strictly into bus b.
 *   - ZERO PGM & RF64 BLEED INVARIANT: Director talkback is structurally forbidden
 *     from entering PGM, Clean, Broadcast Tap, or RF64 recording streams (max_bleed_err == 0.0f).
 *
 * Zero GPU/video linkage. Pure C++20 + standalone C99 SeqLock SHM header.
 */
#ifndef LANVID_INTERCOM_IEM_DUCKER_HPP
#define LANVID_INTERCOM_IEM_DUCKER_HPP

#include "lanvid/lv_intercom_iem_shm.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#elif !defined(__ANDROID__)
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace lanvid::audio {

enum class AudioBusKind : uint8_t {
    IemMonitor     = 0u,
    StageMonitor   = 1u,
    PgmBroadcast   = 2u,
    CleanBroadcast = 3u,
    Rf64Record     = 4u,
    BroadcastTap   = 5u
};

/* Non-RT OS shared-memory handle for Local\LanVidIntercomIem_v1 / /lv_ic_iem_v1 */
class IntercomIemShmHandle {
public:
    IntercomIemShmHandle() = default;
    ~IntercomIemShmHandle() { close(); }

    IntercomIemShmHandle(const IntercomIemShmHandle &) = delete;
    IntercomIemShmHandle &operator=(const IntercomIemShmHandle &) = delete;

    bool open(bool create_if_missing = false, uint32_t sample_rate = 48000u) noexcept {
        if (view_) return true;
#if defined(_WIN32)
        if (create_if_missing) {
            map_handle_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                             0, static_cast<DWORD>(sizeof(LvIntercomIemShm)),
                                             LV_IC_IEM_SHM_NAME_WIN);
            if (!map_handle_) return false;
            const bool created = (GetLastError() != ERROR_ALREADY_EXISTS);
            view_ = static_cast<LvIntercomIemShm *>(
                MapViewOfFile(map_handle_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LvIntercomIemShm)));
            if (!view_) {
                CloseHandle(map_handle_);
                map_handle_ = nullptr;
                return false;
            }
            if (created || view_->magic != LV_IC_IEM_MAGIC || view_->version != LV_IC_IEM_VERSION) {
                lv_ic_iem_init(view_, sample_rate);
            }
            return true;
        } else {
            map_handle_ = OpenFileMappingA(FILE_MAP_READ, FALSE, LV_IC_IEM_SHM_NAME_WIN);
            if (!map_handle_) return false;
            view_ = static_cast<LvIntercomIemShm *>(
                MapViewOfFile(map_handle_, FILE_MAP_READ, 0, 0, sizeof(LvIntercomIemShm)));
            if (!view_) {
                CloseHandle(map_handle_);
                map_handle_ = nullptr;
                return false;
            }
            return true;
        }
#elif defined(__ANDROID__)
        (void)create_if_missing;
        (void)sample_rate;
        return false;
#else
        const int flags = create_if_missing ? (O_RDWR | O_CREAT) : O_RDONLY;
        fd_ = shm_open(LV_IC_IEM_SHM_NAME_POSIX, flags, 0666);
        if (fd_ < 0) return false;
        bool created = false;
        if (create_if_missing) {
            struct stat st{};
            if (fstat(fd_, &st) == 0 && static_cast<size_t>(st.st_size) < sizeof(LvIntercomIemShm)) {
                if (ftruncate(fd_, static_cast<off_t>(sizeof(LvIntercomIemShm))) != 0) {
                    (void)::close(fd_);
                    fd_ = -1;
                    return false;
                }
                created = true;
            }
        }
        const int prot = create_if_missing ? (PROT_READ | PROT_WRITE) : PROT_READ;
        void *p = mmap(nullptr, sizeof(LvIntercomIemShm), prot, MAP_SHARED, fd_, 0);
        if (p == MAP_FAILED) {
            (void)::close(fd_);
            fd_ = -1;
            return false;
        }
        view_ = static_cast<LvIntercomIemShm *>(p);
        if (create_if_missing &&
            (created || view_->magic != LV_IC_IEM_MAGIC || view_->version != LV_IC_IEM_VERSION)) {
            lv_ic_iem_init(view_, sample_rate);
        }
        return true;
#endif
    }

    void close() noexcept {
#if defined(_WIN32)
        if (view_) {
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (map_handle_) {
            CloseHandle(map_handle_);
            map_handle_ = nullptr;
        }
#elif !defined(__ANDROID__)
        if (view_) {
            (void)munmap(view_, sizeof(LvIntercomIemShm));
            view_ = nullptr;
        }
        if (fd_ >= 0) {
            (void)::close(fd_);
            fd_ = -1;
        }
#endif
    }

    const LvIntercomIemShm *view() const noexcept { return view_; }
    LvIntercomIemShm *mutable_view() noexcept { return view_; }
    bool is_open() const noexcept { return view_ != nullptr; }

private:
    LvIntercomIemShm *view_ = nullptr;
#if defined(_WIN32)
    HANDLE map_handle_ = nullptr;
#elif !defined(__ANDROID__)
    int fd_ = -1;
#endif
};

struct IntercomIemStatus {
    bool     shm_fresh            = false;
    uint32_t active_bus_mask      = 0u;
    int32_t  duck_db_tenths       = -140;
    uint32_t attack_ms            = 8u;
    uint32_t release_ms           = 180u;
    uint64_t blocked_bleed_guards = 0u;
};

/* Hard-RT Lock-Free Intercom -> IEM/Stage Monitor Ducker (rt_alloc == 0, 0 mutexes) */
class IntercomIemDucker {
public:
    static constexpr uint32_t kMaxBuses       = LV_IC_IEM_MAX_BUSES;
    static constexpr uint32_t kMaxBlockFrames = 4096u;
    static constexpr int32_t  kDefaultDuckDbTenths = -140; /* -14.0 dB (~0.199526 linear) */
    static constexpr uint32_t kDefaultAttackMs     = 8u;
    static constexpr uint32_t kDefaultReleaseMs    = 180u;

    IntercomIemDucker() noexcept {
        prepare(48000u);
    }

    static constexpr bool is_bus_allowed(AudioBusKind kind) noexcept {
        return kind == AudioBusKind::IemMonitor || kind == AudioBusKind::StageMonitor;
    }

    void prepare(uint32_t sample_rate) noexcept {
        sr_ = (sample_rate >= 8000u) ? sample_rate : 48000u;
        recompute_coeffs(kDefaultDuckDbTenths, kDefaultAttackMs, kDefaultReleaseMs);
        reset();
    }

    void reset() noexcept {
        duck_env_.fill(1.0f);
        tb_scratch_.fill(0.0f);
        ring_cursor_ = 0u;
        ring_cursor_synced_ = false;
        cur_active_mask_ = 0u;
        cur_frames_ = 0u;
        shm_fresh_.store(false, std::memory_order_relaxed);
        active_bus_mask_.store(0u, std::memory_order_relaxed);
    }

    /*
     * Hard-RT Block Header: lock-free read of LvIntercomIemShm metadata + mono talkback ring.
     * Call once per audio block before applying to monitor buses 0..15.
     * Strictly rt_alloc == 0, 0 mutexes, 0 syscalls.
     */
    uint32_t begin_block_rt(const LvIntercomIemShm *shm, uint64_t now_ns, uint32_t frames) noexcept {
        const uint32_t n = std::min(frames, kMaxBlockFrames);
        cur_frames_ = n;
        cur_active_mask_ = 0u;

        if (!shm || n == 0u) {
            shm_fresh_.store(false, std::memory_order_relaxed);
            active_bus_mask_.store(0u, std::memory_order_relaxed);
            return 0u;
        }

        LvIntercomIemMeta meta{};
        if (!lv_ic_iem_read_meta(shm, &meta)) {
            shm_fresh_.store(false, std::memory_order_relaxed);
            active_bus_mask_.store(0u, std::memory_order_relaxed);
            return 0u;
        }

        const bool fresh = (meta.heartbeat_ns != 0ULL) &&
                           !(now_ns > meta.heartbeat_ns &&
                             (now_ns - meta.heartbeat_ns) > LV_IC_IEM_STALE_NS);
        shm_fresh_.store(fresh, std::memory_order_relaxed);

        if (!fresh) {
            ring_cursor_ = LV_IC_LOAD_ACQ(&shm->write_pos);
            ring_cursor_synced_ = true;
            active_bus_mask_.store(0u, std::memory_order_relaxed);
            return 0u;
        }

        /* Recompute 1-pole attack/release/duck coeffs only if metadata parameters changed */
        const int32_t duck_t = (meta.duck_db_tenths < 0)
            ? std::clamp(meta.duck_db_tenths, -400, 0)
            : kDefaultDuckDbTenths;
        const uint32_t atk_ms = (meta.attack_ms > 0u)
            ? std::clamp(meta.attack_ms, 1u, 500u)
            : kDefaultAttackMs;
        const uint32_t rel_ms = (meta.release_ms > 0u)
            ? std::clamp(meta.release_ms, 1u, 2000u)
            : kDefaultReleaseMs;
        if (duck_t != cached_duck_db_tenths_ || atk_ms != cached_attack_ms_ || rel_ms != cached_release_ms_) {
            recompute_coeffs(duck_t, atk_ms, rel_ms);
        }

        uint32_t mask = 0u;
        if ((meta.active_flags & LV_IC_BUS_TALK_TO_STAGE) != 0u) {
            mask |= (meta.stage_bus_mask & 0xFFFFu);
        }
        if ((meta.active_flags & LV_IC_BUS_IFB) != 0u) {
            mask |= (meta.ifb_bus_mask & 0xFFFFu);
        }
        if ((meta.active_flags & LV_IC_BUS_PARTYLINE) != 0u) {
            mask |= (meta.partyline_bus_mask & 0xFFFFu);
        }

        cur_active_mask_ = mask;
        active_bus_mask_.store(mask, std::memory_order_relaxed);

        if (mask != 0u) {
            if (!ring_cursor_synced_) {
                const uint32_t wp = LV_IC_LOAD_ACQ(&shm->write_pos);
                ring_cursor_ = (wp >= n) ? (wp - n) : 0u;
                ring_cursor_synced_ = true;
            }
            (void)lv_ic_iem_pop_mono(shm, &ring_cursor_, tb_scratch_.data(), n);
        } else {
            ring_cursor_ = LV_IC_LOAD_ACQ(&shm->write_pos);
            ring_cursor_synced_ = true;
        }
        return mask;
    }

    /*
     * Hard-RT Stereo Float32 Bus Duck + Talkback Mix.
     * STRICT ZERO BLEED: If kind is PgmBroadcast / CleanBroadcast / Rf64Record / BroadcastTap,
     * returns immediately without touching l or r (bit-exact max_bleed_err == 0.0f).
     */
    void apply_bus_stereo_rt(AudioBusKind kind, uint32_t bus_idx,
                             float *l, float *r, uint32_t frames) noexcept {
        if (!is_bus_allowed(kind)) {
            blocked_bleed_guards_.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        if (bus_idx >= kMaxBuses || !l || frames == 0u) return;

        const uint32_t n = std::min(frames, kMaxBlockFrames);
        const bool active = ((cur_active_mask_ & (1u << bus_idx)) != 0u);
        float env = duck_env_[bus_idx];

        /* Fast bit-exact unity bypass when inactive and fully released */
        if (!active && env >= 0.999999f) {
            duck_env_[bus_idx] = 1.0f;
            return;
        }

        const float tgt = active ? duck_lin_ : 1.0f;
        const float coeff = active ? alpha_atk_ : alpha_rel_;
        const float *tb = (active && n <= cur_frames_) ? tb_scratch_.data() : nullptr;

        for (uint32_t i = 0u; i < n; ++i) {
            env += (tgt - env) * coeff;
            const float talk = tb ? tb[i] : 0.0f;
            l[i] = l[i] * env + talk;
            if (r) {
                r[i] = r[i] * env + talk;
            }
        }
        if (!active && env >= 0.999999f) {
            env = 1.0f;
        }
        duck_env_[bus_idx] = env;
    }

    /*
     * Hard-RT Stereo Int32 (24-bit Q23 signed) Bus Duck + Talkback Mix (for CrossLink audio plane).
     * STRICT ZERO BLEED: Non-monitor buses return immediately untouched (bit-exact max_bleed_err == 0).
     */
    void apply_bus_i32_rt(AudioBusKind kind, uint32_t bus_idx,
                          int32_t *l, int32_t *r, uint32_t frames) noexcept {
        if (!is_bus_allowed(kind)) {
            blocked_bleed_guards_.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        if (bus_idx >= kMaxBuses || !l || frames == 0u) return;

        const uint32_t n = std::min(frames, kMaxBlockFrames);
        const bool active = ((cur_active_mask_ & (1u << bus_idx)) != 0u);
        float env = duck_env_[bus_idx];

        /* Bit-exact 0.0 dB unity bypass when inactive and fully released */
        if (!active && env >= 0.999999f) {
            duck_env_[bus_idx] = 1.0f;
            return;
        }

        const float tgt = active ? duck_lin_ : 1.0f;
        const float coeff = active ? alpha_atk_ : alpha_rel_;
        const float *tb = (active && n <= cur_frames_) ? tb_scratch_.data() : nullptr;
        constexpr float kScale24 = 8388607.0f;
        constexpr float kInvScale24 = 1.0f / 8388608.0f;

        for (uint32_t i = 0u; i < n; ++i) {
            env += (tgt - env) * coeff;
            const float talk = tb ? tb[i] : 0.0f;
            const float fl = std::clamp(static_cast<float>(l[i]) * kInvScale24 * env + talk, -1.0f, 1.0f);
            l[i] = static_cast<int32_t>(std::lrintf(fl * kScale24));
            if (r) {
                const float fr = std::clamp(static_cast<float>(r[i]) * kInvScale24 * env + talk, -1.0f, 1.0f);
                r[i] = static_cast<int32_t>(std::lrintf(fr * kScale24));
            }
        }
        if (!active && env >= 0.999999f) {
            env = 1.0f;
        }
        duck_env_[bus_idx] = env;
    }

    float bus_duck_gain(uint32_t bus_idx) const noexcept {
        return (bus_idx < kMaxBuses) ? duck_env_[bus_idx] : 1.0f;
    }

    bool bus_active(uint32_t bus_idx) const noexcept {
        return (bus_idx < kMaxBuses) && ((cur_active_mask_ & (1u << bus_idx)) != 0u);
    }

    uint32_t active_bus_mask() const noexcept {
        return active_bus_mask_.load(std::memory_order_relaxed);
    }

    bool shm_fresh() const noexcept {
        return shm_fresh_.load(std::memory_order_relaxed);
    }

    const float *talkback_scratch() const noexcept {
        return tb_scratch_.data();
    }

    float duck_lin_target() const noexcept { return duck_lin_; }
    float attack_coeff() const noexcept { return alpha_atk_; }
    float release_coeff() const noexcept { return alpha_rel_; }
    uint32_t sample_rate() const noexcept { return sr_; }

    IntercomIemStatus status() const noexcept {
        IntercomIemStatus st{};
        st.shm_fresh            = shm_fresh_.load(std::memory_order_relaxed);
        st.active_bus_mask      = active_bus_mask_.load(std::memory_order_relaxed);
        st.duck_db_tenths       = cached_duck_db_tenths_;
        st.attack_ms            = cached_attack_ms_;
        st.release_ms           = cached_release_ms_;
        st.blocked_bleed_guards = blocked_bleed_guards_.load(std::memory_order_relaxed);
        return st;
    }

private:
    void recompute_coeffs(int32_t duck_db_tenths, uint32_t attack_ms, uint32_t release_ms) noexcept {
        cached_duck_db_tenths_ = duck_db_tenths;
        cached_attack_ms_      = attack_ms;
        cached_release_ms_     = release_ms;
        const float db = static_cast<float>(duck_db_tenths) * 0.1f;
        duck_lin_  = std::pow(10.0f, db * 0.05f);
        const float sr_f = static_cast<float>(sr_);
        alpha_atk_ = 1.0f - std::exp(-1.0f / std::max(1.0f, static_cast<float>(attack_ms) * 0.001f * sr_f));
        alpha_rel_ = 1.0f - std::exp(-1.0f / std::max(1.0f, static_cast<float>(release_ms) * 0.001f * sr_f));
    }

    uint32_t sr_ = 48000u;
    int32_t  cached_duck_db_tenths_ = kDefaultDuckDbTenths;
    uint32_t cached_attack_ms_      = kDefaultAttackMs;
    uint32_t cached_release_ms_     = kDefaultReleaseMs;
    float    duck_lin_              = 0.19952623f; /* -14.0 dB */
    float    alpha_atk_             = 0.00260078f; /* 8 ms @ 48 kHz */
    float    alpha_rel_             = 0.00011573f; /* 180 ms @ 48 kHz */

    uint32_t ring_cursor_        = 0u;
    bool     ring_cursor_synced_ = false;
    uint32_t cur_active_mask_    = 0u;
    uint32_t cur_frames_         = 0u;

    std::array<float, kMaxBuses>       duck_env_{};
    std::array<float, kMaxBlockFrames> tb_scratch_{};

    std::atomic<bool>     shm_fresh_{false};
    std::atomic<uint32_t> active_bus_mask_{0u};
    std::atomic<uint64_t> blocked_bleed_guards_{0u};
};

} /* namespace lanvid::audio */

#endif /* LANVID_INTERCOM_IEM_DUCKER_HPP */
