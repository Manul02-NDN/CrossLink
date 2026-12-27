/*
 * LanVid ARCH-05A — Sovereign Audio-Follows-Video (AFV) Tally Controller
 * Copyright (c) 2026 LanVid Project Contributors
 * SPDX-License-Identifier: MIT (Licensed under the MIT License)
 *
 * Hard-RT Zero-Allocation (rt_alloc == 0, 0 mutexes on RT audio thread) AFV controller:
 *   - Reads PGM state per camera slot (0..31) from LanVidTallyArb_v1 SHM via SeqLock.
 *   - When AFV is enabled for a channel/mic group bound to a camera slot, smoothly opens
 *     the group gain (0.0 dB) when that slot enters PGM and smoothly attenuates to the
 *     configured floor (default -24.0 dB) when it leaves PGM.
 *   - INSTANT MANUAL OVERRIDE: The moment the sound engineer manually moves that
 *     channel/group fader, AFV auto-fade for that group immediately disengages
 *     (manual_override = true) so the engineer always retains 100% control.
 *   - Fail-safe open: if SHM is absent or stale (> 1.5 s), all groups smoothly open to 0.0 dB.
 *
 * Zero GPU/video linkage. Pure C++20 + standalone C99 SeqLock SHM header.
 */
#ifndef LANVID_AFV_TALLY_CONTROLLER_HPP
#define LANVID_AFV_TALLY_CONTROLLER_HPP

#include "lanvid/lv_tally_arb_shm.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace lanvid::audio {

struct AfvGroupConfig {
    bool     afv_enabled  = false;
    uint32_t camera_slot  = 0u;      /* 0..LV_TALLY_MAX_STREAMS-1 */
    float    off_floor_db = -24.0f;  /* attenuation when camera slot is NOT in PGM */
    float    attack_ms    = 25.0f;   /* smooth open time constant when entering PGM */
    float    release_ms   = 120.0f;  /* smooth close time constant when leaving PGM */
};

struct AfvTallyStatus {
    bool     master_enabled       = false;
    bool     shm_fresh            = false;
    uint32_t pgm_slot_mask        = 0u;
    uint64_t afv_enabled_mask     = 0u;
    uint64_t manual_override_mask = 0u;
};

class AfvTallyController {
public:
    static constexpr uint32_t kMaxGroups = 64u;
    static constexpr float    kDefaultFloorDb = -24.0f;

    AfvTallyController() noexcept {
        prepare(48000u);
    }

    ~AfvTallyController() {
        close_system_shm();
    }

    AfvTallyController(const AfvTallyController &) = delete;
    AfvTallyController &operator=(const AfvTallyController &) = delete;

    void prepare(uint32_t sample_rate) noexcept {
        sr_ = (sample_rate >= 8000u) ? sample_rate : 48000u;
        for (uint32_t g = 0u; g < kMaxGroups; ++g) {
            cur_gain_[g] = 1.0f;
            recompute_group_coeffs(g);
        }
    }

    void reset() noexcept {
        for (uint32_t g = 0u; g < kMaxGroups; ++g) {
            cur_gain_[g] = 1.0f;
            manual_override_[g].store(false, std::memory_order_release);
        }
        pgm_slot_mask_.store(0u, std::memory_order_release);
        shm_fresh_.store(false, std::memory_order_release);
    }

    /* ---- Lock-Free Control Surface ---- */

    void set_master_enabled(bool on) noexcept {
        master_enabled_.store(on, std::memory_order_release);
    }

    bool master_enabled() const noexcept {
        return master_enabled_.load(std::memory_order_acquire);
    }

    void set_group_config(uint32_t group, const AfvGroupConfig &cfg) noexcept {
        if (group >= kMaxGroups) return;
        AfvGroupConfig c = cfg;
        c.camera_slot  = std::min(c.camera_slot, static_cast<uint32_t>(LV_TALLY_MAX_STREAMS - 1u));
        c.off_floor_db = std::clamp(c.off_floor_db, -90.0f, 0.0f);
        c.attack_ms    = std::clamp(c.attack_ms, 1.0f, 2000.0f);
        c.release_ms   = std::clamp(c.release_ms, 1.0f, 5000.0f);
        group_enabled_[group].store(c.afv_enabled, std::memory_order_release);
        group_cam_slot_[group].store(c.camera_slot, std::memory_order_release);
        group_floor_db_[group].store(c.off_floor_db, std::memory_order_release);
        group_atk_ms_[group].store(c.attack_ms, std::memory_order_release);
        group_rel_ms_[group].store(c.release_ms, std::memory_order_release);
        /* Re-arming AFV clears previous manual override so explicit user re-enable takes effect */
        if (c.afv_enabled) {
            manual_override_[group].store(false, std::memory_order_release);
        }
        recompute_group_coeffs(group);
    }

    AfvGroupConfig group_config(uint32_t group) const noexcept {
        AfvGroupConfig c{};
        if (group >= kMaxGroups) return c;
        c.afv_enabled  = group_enabled_[group].load(std::memory_order_acquire);
        c.camera_slot  = group_cam_slot_[group].load(std::memory_order_acquire);
        c.off_floor_db = group_floor_db_[group].load(std::memory_order_acquire);
        c.attack_ms    = group_atk_ms_[group].load(std::memory_order_acquire);
        c.release_ms   = group_rel_ms_[group].load(std::memory_order_acquire);
        return c;
    }

    void set_group_enabled(uint32_t group, bool enabled, uint32_t camera_slot) noexcept {
        if (group >= kMaxGroups) return;
        AfvGroupConfig c = group_config(group);
        c.afv_enabled = enabled;
        c.camera_slot = std::min(camera_slot, static_cast<uint32_t>(LV_TALLY_MAX_STREAMS - 1u));
        set_group_config(group, c);
    }

    /*
     * INSTANT MANUAL OVERRIDE:
     * Called the instant the sound engineer manually moves the channel/group fader.
     * Immediately disengages AFV auto-fade for this group so the engineer has 100% control.
     */
    void notify_manual_fader_move(uint32_t group) noexcept {
        if (group >= kMaxGroups) return;
        manual_override_[group].store(true, std::memory_order_release);
    }

    void clear_manual_override(uint32_t group) noexcept {
        if (group >= kMaxGroups) return;
        manual_override_[group].store(false, std::memory_order_release);
    }

    bool is_manual_override(uint32_t group) const noexcept {
        return (group < kMaxGroups) ? manual_override_[group].load(std::memory_order_acquire) : false;
    }

    bool is_afv_active_for_group(uint32_t group) const noexcept {
        if (group >= kMaxGroups) return false;
        return master_enabled_.load(std::memory_order_acquire) &&
               group_enabled_[group].load(std::memory_order_acquire) &&
               !manual_override_[group].load(std::memory_order_acquire);
    }

    /* ---- Lock-Free SHM Polling (rt_alloc == 0) ---- */

    bool poll_tally_arb_snapshot(const LvTallyArbShm &snap, uint64_t now_ns) noexcept {
        bool any_fresh = false;
        for (uint32_t c = 0u; c < LV_TALLY_CTRL_COUNT; ++c) {
            if (lv_tally_ctrl_is_fresh(&snap.controllers[c], now_ns)) {
                any_fresh = true;
                break;
            }
        }
        if (!any_fresh) {
            shm_fresh_.store(false, std::memory_order_release);
            pgm_slot_mask_.store(0u, std::memory_order_release);
            return false;
        }

        uint32_t pgm_mask = 0u;
        for (uint32_t s = 0u; s < LV_TALLY_MAX_STREAMS; ++s) {
            if (lv_tally_arb_resolve_stream(&snap, s, now_ns) == static_cast<uint8_t>(LV_TALLY_PROGRAM)) {
                pgm_mask |= (1u << s);
            }
        }
        pgm_slot_mask_.store(pgm_mask, std::memory_order_release);
        shm_fresh_.store(true, std::memory_order_release);
        return true;
    }

    /* Hard-RT safe SeqLock read directly from mapped LanVidTallyArb_v1 SHM pointer (rt_alloc == 0). */
    bool poll_tally_arb_shm(const LvTallyArbShm *shm, uint64_t now_ns) noexcept {
        if (!shm) {
            shm_fresh_.store(false, std::memory_order_release);
            pgm_slot_mask_.store(0u, std::memory_order_release);
            return false;
        }
        LvTallyArbShm snap{};
        if (!lv_tally_arb_read_snapshot(shm, &snap)) {
            shm_fresh_.store(false, std::memory_order_release);
            pgm_slot_mask_.store(0u, std::memory_order_release);
            return false;
        }
        return poll_tally_arb_snapshot(snap, now_ns);
    }

    /* Non-RT helper: lazily opens Local\LanVidTallyArb_v1 / /LanVidTallyArb_v1 and polls it. */
    bool poll_system_shm(uint64_t now_ns = 0ULL) noexcept {
        if (now_ns == 0ULL) {
            now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
        }
        if (!sys_handle_.view) {
            if (!lv_tally_arb_open(&sys_handle_, 0)) {
                shm_fresh_.store(false, std::memory_order_release);
                pgm_slot_mask_.store(0u, std::memory_order_release);
                return false;
            }
        }
        return poll_tally_arb_shm(sys_handle_.view, now_ns);
    }

    void close_system_shm() noexcept {
        if (sys_handle_.view) {
            lv_tally_arb_close(&sys_handle_);
        }
    }

    /* ---- Hard-RT Zero-Allocation Gain & Audio Processing (rt_alloc == 0) ---- */

    float target_gain_for_group_rt(uint32_t group) const noexcept {
        if (group >= kMaxGroups) return 1.0f;
        if (!master_enabled_.load(std::memory_order_acquire)) return 1.0f;
        if (!group_enabled_[group].load(std::memory_order_acquire)) return 1.0f;
        if (manual_override_[group].load(std::memory_order_acquire)) return 1.0f;
        if (!shm_fresh_.load(std::memory_order_acquire)) return 1.0f; /* fail-safe open */
        const uint32_t slot = group_cam_slot_[group].load(std::memory_order_acquire);
        const uint32_t pgm  = pgm_slot_mask_.load(std::memory_order_acquire);
        const bool in_pgm   = (slot < LV_TALLY_MAX_STREAMS) && ((pgm & (1u << slot)) != 0u);
        return in_pgm ? 1.0f : floor_lin_[group].load(std::memory_order_relaxed);
    }

    /*
     * Advance group's smooth AFV envelope by `frames` samples (rt_alloc == 0) and return final gain.
     * If manual_override is active, immediately disengages and returns 1.0f (unity bypass).
     */
    float advance_group_gain_rt(uint32_t group, uint32_t frames) noexcept {
        if (group >= kMaxGroups) return 1.0f;
        if (manual_override_[group].load(std::memory_order_acquire)) {
            cur_gain_[group] = 1.0f;
            return 1.0f;
        }
        const float tgt = target_gain_for_group_rt(group);
        float g = cur_gain_[group];
        if (frames == 0u || std::fabs(tgt - g) <= 1e-6f) {
            cur_gain_[group] = tgt;
            return tgt;
        }
        const float coeff = (tgt > g)
            ? alpha_atk_[group].load(std::memory_order_relaxed)
            : alpha_rel_[group].load(std::memory_order_relaxed);
        for (uint32_t i = 0u; i < frames; ++i) {
            g += (tgt - g) * coeff;
        }
        if (std::fabs(tgt - g) <= 1e-6f) g = tgt;
        cur_gain_[group] = g;
        return g;
    }

    /*
     * Hard-RT Stereo/Mono Float32 in-place AFV scaling (rt_alloc == 0).
     * Bit-exact 0.0 dB bypass when AFV is disengaged, manually overridden, or already at 1.0f.
     */
    void process_group_f32_rt(uint32_t group, float *l, float *r, uint32_t frames) noexcept {
        if (group >= kMaxGroups || !l || frames == 0u) return;
        if (manual_override_[group].load(std::memory_order_acquire)) {
            cur_gain_[group] = 1.0f;
            return; /* instant manual override: bit-exact unity bypass */
        }
        const float tgt = target_gain_for_group_rt(group);
        float g = cur_gain_[group];
        if (tgt >= 0.999999f && g >= 0.999999f) {
            cur_gain_[group] = 1.0f;
            return; /* bit-exact 0.0 dB unity bypass */
        }
        const float coeff = (tgt > g)
            ? alpha_atk_[group].load(std::memory_order_relaxed)
            : alpha_rel_[group].load(std::memory_order_relaxed);
        for (uint32_t i = 0u; i < frames; ++i) {
            g += (tgt - g) * coeff;
            l[i] *= g;
            if (r) r[i] *= g;
        }
        if (std::fabs(tgt - g) <= 1e-6f) g = tgt;
        cur_gain_[group] = g;
    }

    /*
     * Hard-RT Stereo/Mono Int32 (24-bit Q23) in-place AFV scaling for CrossLink (rt_alloc == 0).
     * Bit-exact 0.0 dB bypass when disengaged, manually overridden, or already at 1.0f.
     */
    void process_group_i32_rt(uint32_t group, int32_t *l, int32_t *r, uint32_t frames) noexcept {
        if (group >= kMaxGroups || !l || frames == 0u) return;
        if (manual_override_[group].load(std::memory_order_acquire)) {
            cur_gain_[group] = 1.0f;
            return;
        }
        const float tgt = target_gain_for_group_rt(group);
        float g = cur_gain_[group];
        if (tgt >= 0.999999f && g >= 0.999999f) {
            cur_gain_[group] = 1.0f;
            return;
        }
        const float coeff = (tgt > g)
            ? alpha_atk_[group].load(std::memory_order_relaxed)
            : alpha_rel_[group].load(std::memory_order_relaxed);
        for (uint32_t i = 0u; i < frames; ++i) {
            g += (tgt - g) * coeff;
            l[i] = static_cast<int32_t>(std::lrintf(static_cast<float>(l[i]) * g));
            if (r) {
                r[i] = static_cast<int32_t>(std::lrintf(static_cast<float>(r[i]) * g));
            }
        }
        if (std::fabs(tgt - g) <= 1e-6f) g = tgt;
        cur_gain_[group] = g;
    }

    float group_gain(uint32_t group) const noexcept {
        return (group < kMaxGroups) ? cur_gain_[group] : 1.0f;
    }

    bool slot_in_pgm(uint32_t slot) const noexcept {
        if (slot >= LV_TALLY_MAX_STREAMS) return false;
        return shm_fresh_.load(std::memory_order_acquire) &&
               ((pgm_slot_mask_.load(std::memory_order_acquire) & (1u << slot)) != 0u);
    }

    AfvTallyStatus status() const noexcept {
        AfvTallyStatus st{};
        st.master_enabled = master_enabled_.load(std::memory_order_acquire);
        st.shm_fresh      = shm_fresh_.load(std::memory_order_acquire);
        st.pgm_slot_mask  = pgm_slot_mask_.load(std::memory_order_acquire);
        uint64_t en_mask  = 0u;
        uint64_t ov_mask  = 0u;
        for (uint32_t g = 0u; g < kMaxGroups; ++g) {
            if (group_enabled_[g].load(std::memory_order_relaxed)) en_mask |= (uint64_t(1) << g);
            if (manual_override_[g].load(std::memory_order_relaxed)) ov_mask |= (uint64_t(1) << g);
        }
        st.afv_enabled_mask     = en_mask;
        st.manual_override_mask = ov_mask;
        return st;
    }

private:
    void recompute_group_coeffs(uint32_t g) noexcept {
        const float db  = group_floor_db_[g].load(std::memory_order_relaxed);
        const float atk = group_atk_ms_[g].load(std::memory_order_relaxed);
        const float rel = group_rel_ms_[g].load(std::memory_order_relaxed);
        const float lin = (db <= -89.5f) ? 0.0f : std::pow(10.0f, db * 0.05f);
        const float sr_f = static_cast<float>(sr_);
        const float ca = 1.0f - std::exp(-1.0f / std::max(1.0f, atk * 0.001f * sr_f));
        const float cr = 1.0f - std::exp(-1.0f / std::max(1.0f, rel * 0.001f * sr_f));
        floor_lin_[g].store(lin, std::memory_order_relaxed);
        alpha_atk_[g].store(ca, std::memory_order_relaxed);
        alpha_rel_[g].store(cr, std::memory_order_relaxed);
    }

    uint32_t sr_ = 48000u;
    std::atomic<bool>     master_enabled_{false};
    std::atomic<bool>     shm_fresh_{false};
    std::atomic<uint32_t> pgm_slot_mask_{0u};

    std::array<std::atomic<bool>, kMaxGroups>     group_enabled_{};
    std::array<std::atomic<uint32_t>, kMaxGroups> group_cam_slot_{};
    std::array<std::atomic<float>, kMaxGroups>    group_floor_db_{};
    std::array<std::atomic<float>, kMaxGroups>    group_atk_ms_{};
    std::array<std::atomic<float>, kMaxGroups>    group_rel_ms_{};
    std::array<std::atomic<bool>, kMaxGroups>     manual_override_{};
    std::array<std::atomic<float>, kMaxGroups>    floor_lin_{};
    std::array<std::atomic<float>, kMaxGroups>    alpha_atk_{};
    std::array<std::atomic<float>, kMaxGroups>    alpha_rel_{};
    std::array<float, kMaxGroups>                 cur_gain_{};

    LvTallyArbHandle sys_handle_{};
};

} /* namespace lanvid::audio */

#endif /* LANVID_AFV_TALLY_CONTROLLER_HPP */
