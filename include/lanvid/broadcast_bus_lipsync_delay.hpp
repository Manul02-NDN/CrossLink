/*
 * LanVid ARCH-03 — Sovereign Broadcast/Stream Bus Auto A/V Lip-Sync Delay Engine
 * Copyright (c) 2026 LanVid Project Contributors
 * SPDX-License-Identifier: MIT
 *
 * Hard-RT Zero-Allocation (rt_alloc == 0) preallocated ring-buffer delay line (0..120 ms)
 * driven lock-free via atomic target updates polled from LanVidTallyArb_v1 v3 SHM.
 *
 * Strict Bus Separation Law:
 *   - Apply ONLY to Broadcast / Stream output buses (PGM / Clean / Broadcast Tap).
 *   - Stage / FOH / ChronoIEM / Cue buses MUST NEVER pass through this delay line
 *     (strictly 0 samples added, bit-exact unity).
 *
 * Zero GPU/video dependencies. Pure C++20 + standalone C99 SeqLock SHM header.
 */

#ifndef LANVID_BROADCAST_BUS_LIPSYNC_DELAY_HPP
#define LANVID_BROADCAST_BUS_LIPSYNC_DELAY_HPP

#include "lanvid/lv_tally_arb_shm.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace lanvid::audio {

struct LipSyncStatus {
    bool     auto_enabled            = false;
    bool     shm_fresh               = false;
    bool     crossfading             = false;
    uint8_t  video_profile_mode      = LV_PROFILE_STAGE_ULL; /* 0=STAGE_ULL, 1=BROADCAST_HQ */
    uint32_t video_delay_us          = 0u;
    uint32_t target_delay_samples    = 0u;
    uint32_t effective_delay_samples = 0u;
    float    effective_delay_ms      = 0.0f;
    float    stage_iem_delay_ms      = 0.0f; /* Always 0.0f by architectural invariant */
};

class BroadcastBusLipSyncDelay {
public:
    static constexpr uint32_t kMaxDelayUs = 120000u; /* 120 ms */
    static constexpr float    kMaxDelayMs = 120.0f;

    BroadcastBusLipSyncDelay() = default;

    /* Non-RT preparation: allocates ring buffer ONCE for up to 120 ms at sample_rate. */
    void prepare_f32(uint32_t sample_rate, uint32_t channels, uint32_t xfade_ms = 10u) {
        init_geometry(sample_rate, channels, xfade_ms);
        ring_f32_.assign(static_cast<size_t>(channels_) * cap_, 0.0f);
        ring_i32_.clear();
        reset_rt_state();
    }

    void prepare_i32(uint32_t sample_rate, uint32_t channels, uint32_t xfade_ms = 10u) {
        init_geometry(sample_rate, channels, xfade_ms);
        ring_i32_.assign(static_cast<size_t>(channels_) * cap_, 0);
        ring_f32_.clear();
        reset_rt_state();
    }

    void prepare(uint32_t sample_rate, uint32_t channels, uint32_t xfade_ms = 10u) {
        prepare_f32(sample_rate, channels, xfade_ms);
    }

    /* Zero-allocation reset of ring history and crossfade state. */
    void reset() noexcept {
        if (!ring_f32_.empty()) {
            std::memset(ring_f32_.data(), 0, ring_f32_.size() * sizeof(float));
        }
        if (!ring_i32_.empty()) {
            std::memset(ring_i32_.data(), 0, ring_i32_.size() * sizeof(int32_t));
        }
        reset_rt_state();
    }

    /* ---- Lock-Free Control Surface (UI / Non-RT Timer) ---- */

    void set_auto_enabled(bool on) noexcept {
        auto_enabled_.store(on, std::memory_order_release);
        recompute_target_samples();
    }

    bool auto_enabled() const noexcept {
        return auto_enabled_.load(std::memory_order_acquire);
    }

    void set_manual_delay_ms(float ms) noexcept {
        const float clamped = std::clamp(ms, 0.0f, kMaxDelayMs);
        manual_delay_us_.store(static_cast<uint32_t>(std::llround(static_cast<double>(clamped) * 1000.0)),
                               std::memory_order_release);
        recompute_target_samples();
    }

    float manual_delay_ms() const noexcept {
        return static_cast<float>(manual_delay_us_.load(std::memory_order_acquire)) * 0.001f;
    }

    void set_base_audio_latency_us(uint32_t us) noexcept {
        base_audio_latency_us_.store(us, std::memory_order_release);
        recompute_target_samples();
    }

    /* Non-RT poll from a decoded LvTallyArbShm snapshot. */
    void poll_tally_arb_snapshot(const LvTallyArbShm &snap, uint64_t now_ns) noexcept {
        const bool fresh = (snap.video_delay_heartbeat_ns != 0ULL) &&
                           !(now_ns > snap.video_delay_heartbeat_ns &&
                             (now_ns - snap.video_delay_heartbeat_ns) > LV_TALLY_STALE_TIMEOUT_NS);
        if (!fresh) {
            shm_fresh_.store(false, std::memory_order_release);
            video_delay_us_.store(0u, std::memory_order_release);
            video_profile_mode_.store(static_cast<uint8_t>(LV_PROFILE_STAGE_ULL), std::memory_order_release);
            recompute_target_samples();
            return;
        }

        const uint32_t d_us = std::min(lv_tally_arb_resolve_pgm_video_delay_us(&snap, now_ns), kMaxDelayUs);

        /* Resolve active profile mode from PGM stream (or max-delay stream). */
        uint8_t prof = static_cast<uint8_t>(LV_PROFILE_STAGE_ULL);
        uint32_t best_pgm_us = 0u;
        uint32_t best_any_us = 0u;
        uint8_t best_any_prof = static_cast<uint8_t>(LV_PROFILE_STAGE_ULL);
        for (uint32_t i = 0u; i < LV_TALLY_MAX_STREAMS; ++i) {
            const uint32_t di = snap.effective_video_delay_us[i];
            if (di > best_any_us) {
                best_any_us = di;
                best_any_prof = snap.video_profile_mode[i];
            }
            if (di > 0u && lv_tally_arb_resolve_stream(&snap, i, now_ns) == static_cast<uint8_t>(LV_TALLY_PROGRAM)) {
                if (di >= best_pgm_us) {
                    best_pgm_us = di;
                    prof = snap.video_profile_mode[i];
                }
            }
        }
        if (best_pgm_us == 0u) {
            prof = best_any_prof;
        }

        shm_fresh_.store(true, std::memory_order_release);
        video_delay_us_.store(d_us, std::memory_order_release);
        video_profile_mode_.store(prof != 0u ? static_cast<uint8_t>(LV_PROFILE_BROADCAST_HQ)
                                             : static_cast<uint8_t>(LV_PROFILE_STAGE_ULL),
                                  std::memory_order_release);
        recompute_target_samples();
    }

    /* Non-RT poll directly from mapped LanVidTallyArb_v1 SHM pointer (SeqLock read). */
    bool poll_tally_arb_shm(const LvTallyArbShm *shm, uint64_t now_ns) noexcept {
        if (!shm) {
            mark_shm_stale();
            return false;
        }
        LvTallyArbShm snap{};
        if (!lv_tally_arb_read_snapshot(shm, &snap)) {
            mark_shm_stale();
            return false;
        }
        poll_tally_arb_snapshot(snap, now_ns);
        return shm_fresh_.load(std::memory_order_acquire);
    }

    void mark_shm_stale() noexcept {
        shm_fresh_.store(false, std::memory_order_release);
        video_delay_us_.store(0u, std::memory_order_release);
        video_profile_mode_.store(static_cast<uint8_t>(LV_PROFILE_STAGE_ULL), std::memory_order_release);
        recompute_target_samples();
    }

    /* ---- Hard-RT Zero-Allocation Processing (rt_alloc == 0) ---- */

    void process_f32_rt(float *const *ch_ptrs, uint32_t ch_count, uint32_t frames) noexcept {
        if (cap_ == 0u || frames == 0u || ch_count == 0u || ring_f32_.empty()) return;
        const uint32_t nch = std::min(ch_count, channels_);
        const uint32_t want = std::min(target_delay_samples_.load(std::memory_order_acquire), max_delay_samples_);

        if (want != cur_delay_ && xfade_left_ == 0u) {
            prev_delay_ = cur_delay_;
            cur_delay_ = want;
            xfade_left_ = xfade_len_;
        }

        const uint32_t m = mask_;
        const uint32_t cap = cap_;

        if (cur_delay_ == 0u && xfade_left_ == 0u) {
            /* Bit-exact 0-sample bypass while keeping ring buffer history warm. */
            uint32_t wp = wp_;
            for (uint32_t c = 0u; c < nch; ++c) {
                float *dst = ch_ptrs[c];
                if (!dst) continue;
                float *rb = ring_f32_.data() + static_cast<size_t>(c) * cap;
                uint32_t w = wp;
                for (uint32_t i = 0u; i < frames; ++i) {
                    rb[w] = dst[i];
                    w = (w + 1u) & m;
                }
            }
            wp_ = (wp + frames) & m;
            effective_delay_samples_.store(0u, std::memory_order_relaxed);
            crossfading_.store(false, std::memory_order_relaxed);
            return;
        }

        constexpr float kPi = 3.14159265358979323846f;
        const uint32_t cd = cur_delay_;
        const uint32_t pd = prev_delay_;
        const uint32_t xlen = xfade_len_;

        uint32_t wp = wp_;
        uint32_t xf = xfade_left_;
        for (uint32_t i = 0u; i < frames; ++i) {
            const uint32_t rp_c = (wp + cap - cd) & m;
            if (xf > 0u) {
                const uint32_t rp_o = (wp + cap - pd) & m;
                const float t = 1.0f - static_cast<float>(xf - 1u) / static_cast<float>(xlen);
                const float w = 0.5f - 0.5f * std::cos(kPi * t);
                const float iw = 1.0f - w;
                for (uint32_t c = 0u; c < nch; ++c) {
                    float *p = ch_ptrs[c];
                    if (!p) continue;
                    float *rb = ring_f32_.data() + static_cast<size_t>(c) * cap;
                    rb[wp] = p[i];
                    p[i] = rb[rp_o] * iw + rb[rp_c] * w;
                }
                --xf;
            } else {
                for (uint32_t c = 0u; c < nch; ++c) {
                    float *p = ch_ptrs[c];
                    if (!p) continue;
                    float *rb = ring_f32_.data() + static_cast<size_t>(c) * cap;
                    rb[wp] = p[i];
                    p[i] = rb[rp_c];
                }
            }
            wp = (wp + 1u) & m;
        }
        wp_ = wp;
        xfade_left_ = xf;
        effective_delay_samples_.store(cur_delay_, std::memory_order_relaxed);
        crossfading_.store(xf > 0u, std::memory_order_relaxed);
    }

    void process_stereo_f32_rt(float *l, float *r, uint32_t frames) noexcept {
        float *ptrs[2] = { l, r };
        process_f32_rt(ptrs, 2u, frames);
    }

    void process_i32_planar_rt(int32_t *planar, uint32_t ch_count, uint32_t frames, uint32_t stride) noexcept {
        if (cap_ == 0u || frames == 0u || ch_count == 0u || !planar || ring_i32_.empty()) return;
        const uint32_t nch = std::min(ch_count, channels_);
        const uint32_t want = std::min(target_delay_samples_.load(std::memory_order_acquire), max_delay_samples_);

        if (want != cur_delay_ && xfade_left_ == 0u) {
            prev_delay_ = cur_delay_;
            cur_delay_ = want;
            xfade_left_ = xfade_len_;
        }

        const uint32_t m = mask_;
        const uint32_t cap = cap_;

        if (cur_delay_ == 0u && xfade_left_ == 0u) {
            /* Bit-exact 0-sample bypass while keeping ring buffer history warm. */
            uint32_t wp = wp_;
            for (uint32_t c = 0u; c < nch; ++c) {
                const int32_t *src = planar + static_cast<size_t>(c) * stride;
                int32_t *rb = ring_i32_.data() + static_cast<size_t>(c) * cap;
                uint32_t w = wp;
                for (uint32_t i = 0u; i < frames; ++i) {
                    rb[w] = src[i];
                    w = (w + 1u) & m;
                }
            }
            wp_ = (wp + frames) & m;
            effective_delay_samples_.store(0u, std::memory_order_relaxed);
            crossfading_.store(false, std::memory_order_relaxed);
            return;
        }

        constexpr double kPi = 3.14159265358979323846;
        const uint32_t cd = cur_delay_;
        const uint32_t pd = prev_delay_;
        const uint32_t xlen = xfade_len_;

        uint32_t wp = wp_;
        uint32_t xf = xfade_left_;
        for (uint32_t i = 0u; i < frames; ++i) {
            const uint32_t rp_c = (wp + cap - cd) & m;
            if (xf > 0u) {
                const uint32_t rp_o = (wp + cap - pd) & m;
                const double t = 1.0 - static_cast<double>(xf - 1u) / static_cast<double>(xlen);
                const double w = 0.5 - 0.5 * std::cos(kPi * t);
                const double iw = 1.0 - w;
                for (uint32_t c = 0u; c < nch; ++c) {
                    int32_t *p = planar + static_cast<size_t>(c) * stride;
                    int32_t *rb = ring_i32_.data() + static_cast<size_t>(c) * cap;
                    rb[wp] = p[i];
                    const double y = static_cast<double>(rb[rp_o]) * iw + static_cast<double>(rb[rp_c]) * w;
                    p[i] = static_cast<int32_t>(std::llround(y));
                }
                --xf;
            } else {
                for (uint32_t c = 0u; c < nch; ++c) {
                    int32_t *p = planar + static_cast<size_t>(c) * stride;
                    int32_t *rb = ring_i32_.data() + static_cast<size_t>(c) * cap;
                    rb[wp] = p[i];
                    p[i] = rb[rp_c];
                }
            }
            wp = (wp + 1u) & m;
        }
        wp_ = wp;
        xfade_left_ = xf;
        effective_delay_samples_.store(cur_delay_, std::memory_order_relaxed);
        crossfading_.store(xf > 0u, std::memory_order_relaxed);
    }

    /* ---- Telemetry ---- */

    uint32_t sample_rate() const noexcept { return sr_; }
    uint32_t max_delay_samples() const noexcept { return max_delay_samples_; }
    uint32_t target_delay_samples() const noexcept { return target_delay_samples_.load(std::memory_order_acquire); }
    uint32_t effective_delay_samples() const noexcept { return effective_delay_samples_.load(std::memory_order_relaxed); }
    float    effective_delay_ms() const noexcept {
        return sr_ != 0u ? (1000.0f * static_cast<float>(effective_delay_samples()) / static_cast<float>(sr_)) : 0.0f;
    }
    uint32_t video_delay_us() const noexcept { return video_delay_us_.load(std::memory_order_acquire); }
    uint8_t  video_profile_mode() const noexcept { return video_profile_mode_.load(std::memory_order_acquire); }
    bool     shm_fresh() const noexcept { return shm_fresh_.load(std::memory_order_acquire); }
    bool     is_crossfading() const noexcept { return crossfading_.load(std::memory_order_relaxed); }

    LipSyncStatus status() const noexcept {
        LipSyncStatus s{};
        s.auto_enabled = auto_enabled();
        s.shm_fresh = shm_fresh();
        s.crossfading = is_crossfading();
        s.video_profile_mode = video_profile_mode();
        s.video_delay_us = video_delay_us();
        s.target_delay_samples = target_delay_samples();
        s.effective_delay_samples = effective_delay_samples();
        s.effective_delay_ms = effective_delay_ms();
        s.stage_iem_delay_ms = 0.0f;
        return s;
    }

private:
    void init_geometry(uint32_t sample_rate, uint32_t channels, uint32_t xfade_ms) {
        sr_ = std::max<uint32_t>(8000u, sample_rate);
        channels_ = std::max<uint32_t>(1u, channels);
        max_delay_samples_ = static_cast<uint32_t>((static_cast<uint64_t>(sr_) * kMaxDelayUs + 999999ULL) / 1000000ULL);
        uint32_t cap = 64u;
        while (cap < max_delay_samples_ + 64u) cap <<= 1u;
        cap_ = cap;
        mask_ = cap - 1u;
        xfade_len_ = std::max<uint32_t>(32u, (sr_ * std::max<uint32_t>(1u, xfade_ms)) / 1000u);
    }

    void reset_rt_state() noexcept {
        wp_ = 0u;
        cur_delay_ = 0u;
        prev_delay_ = 0u;
        xfade_left_ = 0u;
        effective_delay_samples_.store(0u, std::memory_order_relaxed);
        crossfading_.store(false, std::memory_order_relaxed);
        recompute_target_samples();
    }

    void recompute_target_samples() noexcept {
        uint32_t want_us = 0u;
        if (auto_enabled_.load(std::memory_order_acquire)) {
            if (shm_fresh_.load(std::memory_order_acquire)) {
                const uint32_t v_us = video_delay_us_.load(std::memory_order_acquire);
                const uint32_t base_us = base_audio_latency_us_.load(std::memory_order_acquire);
                want_us = (v_us > base_us) ? (v_us - base_us) : 0u;
            } else {
                want_us = 0u;
            }
        } else {
            want_us = manual_delay_us_.load(std::memory_order_acquire);
        }
        want_us = std::min(want_us, kMaxDelayUs);
        const uint32_t samps = static_cast<uint32_t>(
            std::llround(static_cast<double>(want_us) * static_cast<double>(sr_) * 1e-6));
        target_delay_samples_.store(std::min(samps, max_delay_samples_), std::memory_order_release);
    }

    uint32_t sr_ = 48000u;
    uint32_t channels_ = 2u;
    uint32_t max_delay_samples_ = 5760u;
    uint32_t cap_ = 0u;
    uint32_t mask_ = 0u;
    uint32_t xfade_len_ = 480u;

    /* RT-owned state (touched strictly on the RT audio thread) */
    uint32_t wp_ = 0u;
    uint32_t cur_delay_ = 0u;
    uint32_t prev_delay_ = 0u;
    uint32_t xfade_left_ = 0u;
    std::vector<float>   ring_f32_;
    std::vector<int32_t> ring_i32_;

    /* Lock-free atomics bridging non-RT SHM poller / UI and RT audio thread */
    std::atomic<bool>     auto_enabled_{false};
    std::atomic<bool>     shm_fresh_{false};
    std::atomic<uint8_t>  video_profile_mode_{static_cast<uint8_t>(LV_PROFILE_STAGE_ULL)};
    std::atomic<uint32_t> video_delay_us_{0u};
    std::atomic<uint32_t> manual_delay_us_{0u};
    std::atomic<uint32_t> base_audio_latency_us_{0u};
    std::atomic<uint32_t> target_delay_samples_{0u};
    std::atomic<uint32_t> effective_delay_samples_{0u};
    std::atomic<bool>     crossfading_{false};
};

/* Non-RT helper that manages the OS shared-memory handle to LanVidTallyArb_v1. */
class TallyArbDelayPoller {
public:
    TallyArbDelayPoller() { std::memset(&h_, 0, sizeof(h_)); }
    ~TallyArbDelayPoller() { close(); }
    TallyArbDelayPoller(const TallyArbDelayPoller &) = delete;
    TallyArbDelayPoller &operator=(const TallyArbDelayPoller &) = delete;

    bool is_open() const noexcept { return h_.view != nullptr; }

    bool open_existing() noexcept {
        if (h_.view) return true;
        return lv_tally_arb_open(&h_, 0) != 0;
    }

    void close() noexcept {
        if (h_.view) {
            lv_tally_arb_close(&h_);
            std::memset(&h_, 0, sizeof(h_));
        }
    }

    /* Call from UI timer or non-RT housekeeping thread (NEVER from RT audio callback). */
    bool poll(BroadcastBusLipSyncDelay &delay, uint64_t now_ns) noexcept {
        if (!h_.view) {
            (void)lv_tally_arb_open(&h_, 0);
        }
        return delay.poll_tally_arb_shm(h_.view, now_ns);
    }

    const LvTallyArbShm *view() const noexcept { return h_.view; }

private:
    LvTallyArbHandle h_{};
};

} /* namespace lanvid::audio */

#endif /* LANVID_BROADCAST_BUS_LIPSYNC_DELAY_HPP */
