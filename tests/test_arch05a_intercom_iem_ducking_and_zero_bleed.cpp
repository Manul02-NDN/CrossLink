/*
 * ARCH-05A Test: CrossLink Intercom -> IEM Monitor Bus -14 dB Ducking (8 ms Attack / 180 ms Release),
 *                Zero Bleed into PGM / Broadcast Tap / RF64 (max_bleed_err == 0.0f), and rt_alloc == 0.
 * Copyright (c) 2026 CrossLink / LanVid Contributors. Licensed under the MIT License.
 */
#include "cl_engine.hpp"
#include "lanvid/intercom_iem_ducker.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

namespace {

std::atomic<bool> g_rt_guard{false};
std::atomic<uint64_t> g_rt_allocs{0u};

} /* namespace */

void *operator new(std::size_t n) {
    if (g_rt_guard.load(std::memory_order_relaxed)) {
        g_rt_allocs.fetch_add(1u, std::memory_order_relaxed);
    }
    void *p = std::malloc(n ? n : 1u);
    if (!p) throw std::bad_alloc();
    return p;
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

int main() {
    constexpr uint32_t kSr = 48000u;
    constexpr uint32_t kBlock = 48u; /* 1 ms */
    constexpr float kTwoPi = 6.28318530717958647692f;

    LvIntercomIemShm shm{};
    lv_ic_iem_init(&shm, kSr);

    crosslink::Engine eng;
    eng.set_intercom_shm_for_test(&shm);
    eng.intercom_ducker().prepare(kSr);

    /* Preallocate all test buffers BEFORE enabling RT allocation guard */
    std::vector<float> iem_l(kBlock), iem_r(kBlock);
    std::vector<float> pgm_l(kBlock), pgm_r(kBlock);
    std::vector<float> tap_l(kBlock), tap_r(kBlock);
    std::vector<float> rf64_l(kBlock), rf64_r(kBlock);
    std::vector<float> pgm_ref_l(kBlock), pgm_ref_r(kBlock);
    std::vector<float> tap_ref_l(kBlock), tap_ref_r(kBlock);
    std::vector<float> rf64_ref_l(kBlock), rf64_ref_r(kBlock);
    std::vector<int32_t> tap_i32_l(kBlock), tap_i32_r(kBlock);
    std::vector<int32_t> tap_i32_ref_l(kBlock), tap_i32_ref_r(kBlock);
    std::vector<float> tb_zero(kBlock, 0.0f);
    std::vector<float> tb_tone(kBlock, 0.0f);

    for (uint32_t i = 0u; i < kBlock; ++i) {
        const float s = 0.40f * std::sin(kTwoPi * 440.0f * static_cast<float>(i) / static_cast<float>(kSr));
        pgm_l[i] = pgm_ref_l[i] = s;
        pgm_r[i] = pgm_ref_r[i] = -s;
        tap_l[i] = tap_ref_l[i] = 0.7f * s;
        tap_r[i] = tap_ref_r[i] = -0.7f * s;
        rf64_l[i] = rf64_ref_l[i] = 0.5f * s;
        rf64_r[i] = rf64_ref_r[i] = -0.5f * s;
        tap_i32_l[i] = tap_i32_ref_l[i] = static_cast<int32_t>(s * 8388607.0f);
        tap_i32_r[i] = tap_i32_ref_r[i] = static_cast<int32_t>(-s * 8388607.0f);
        tb_tone[i] = 0.30f * std::sin(kTwoPi * 1000.0f * static_cast<float>(i) / static_cast<float>(kSr));
    }

    uint64_t now_ns = 30000000000ULL;
    LvIntercomIemMeta meta{};
    meta.heartbeat_ns = now_ns;
    meta.sample_rate = kSr;
    meta.active_flags = LV_IC_BUS_TALK_TO_STAGE | LV_IC_BUS_PARTYLINE;
    meta.stage_bus_mask = (1u << 1);
    meta.partyline_bus_mask = (1u << 3);
    meta.duck_db_tenths = -140; /* -14.0 dB */
    meta.attack_ms = 8u;
    meta.release_ms = 180u;
    meta.forbid_pgm_rf64_bleed = 1u;
    lv_ic_iem_publish_meta(&shm, &meta);

    /* Enable RT allocation guard */
    g_rt_allocs.store(0u, std::memory_order_relaxed);
    g_rt_guard.store(true, std::memory_order_release);

    float gain_8ms = 1.0f;
    float gain_steady = 1.0f;
    float max_bleed_err = 0.0f;
    int32_t max_i32_bleed = 0;

    for (int blk = 0; blk < 60; ++blk) {
        meta.heartbeat_ns = now_ns;
        lv_ic_iem_publish_meta(&shm, &meta);
        lv_ic_iem_push_mono(&shm, (blk < 55) ? tb_zero.data() : tb_tone.data(), kBlock);
        for (uint32_t i = 0u; i < kBlock; ++i) { iem_l[i] = 0.5f; iem_r[i] = 0.5f; }

        eng.process_iem_monitor_bus_rt(lanvid::audio::AudioBusKind::IemMonitor, 1u, iem_l.data(), iem_r.data(), kBlock, now_ns);
        eng.intercom_ducker().apply_bus_stereo_rt(lanvid::audio::AudioBusKind::PgmBroadcast, 1u, pgm_l.data(), pgm_r.data(), kBlock);
        eng.intercom_ducker().apply_bus_stereo_rt(lanvid::audio::AudioBusKind::BroadcastTap, 1u, tap_l.data(), tap_r.data(), kBlock);
        eng.intercom_ducker().apply_bus_stereo_rt(lanvid::audio::AudioBusKind::Rf64Record, 3u, rf64_l.data(), rf64_r.data(), kBlock);
        eng.intercom_ducker().apply_bus_i32_rt(lanvid::audio::AudioBusKind::BroadcastTap, 1u, tap_i32_l.data(), tap_i32_r.data(), kBlock);

        for (uint32_t i = 0u; i < kBlock; ++i) {
            max_bleed_err = std::max(max_bleed_err, std::fabs(pgm_l[i] - pgm_ref_l[i]));
            max_bleed_err = std::max(max_bleed_err, std::fabs(pgm_r[i] - pgm_ref_r[i]));
            max_bleed_err = std::max(max_bleed_err, std::fabs(tap_l[i] - tap_ref_l[i]));
            max_bleed_err = std::max(max_bleed_err, std::fabs(tap_r[i] - tap_ref_r[i]));
            max_bleed_err = std::max(max_bleed_err, std::fabs(rf64_l[i] - rf64_ref_l[i]));
            max_bleed_err = std::max(max_bleed_err, std::fabs(rf64_r[i] - rf64_ref_r[i]));
            max_i32_bleed = std::max(max_i32_bleed, std::abs(tap_i32_l[i] - tap_i32_ref_l[i]));
            max_i32_bleed = std::max(max_i32_bleed, std::abs(tap_i32_r[i] - tap_i32_ref_r[i]));
        }

        if (blk == 7)  gain_8ms = eng.intercom_ducker().bus_duck_gain(1u);
        if (blk == 54) gain_steady = eng.intercom_ducker().bus_duck_gain(1u);
        now_ns += 1000000ULL;
    }

    float tb_peak = 0.0f;
    for (uint32_t i = 0u; i < kBlock; ++i) tb_peak = std::max(tb_peak, std::fabs(iem_l[i]));

    /* Release and verify smooth 180 ms release curve */
    meta.active_flags = 0u;
    float gain_rel_180ms = 0.0f;
    float gain_rel_900ms = 0.0f;
    for (int blk = 0; blk < 900; ++blk) {
        meta.heartbeat_ns = now_ns;
        lv_ic_iem_publish_meta(&shm, &meta);
        for (uint32_t i = 0u; i < kBlock; ++i) { iem_l[i] = 0.5f; iem_r[i] = 0.5f; }
        eng.process_iem_monitor_bus_rt(lanvid::audio::AudioBusKind::IemMonitor, 1u, iem_l.data(), iem_r.data(), kBlock, now_ns);
        if (blk == 179) gain_rel_180ms = eng.intercom_ducker().bus_duck_gain(1u);
        if (blk == 899) gain_rel_900ms = eng.intercom_ducker().bus_duck_gain(1u);
        now_ns += 1000000ULL;
    }

    g_rt_guard.store(false, std::memory_order_release);
    const uint64_t rt_allocs = g_rt_allocs.load(std::memory_order_relaxed);
    const float steady_db = 20.0f * std::log10(std::max(1e-6f, gain_steady));

    std::printf("[ARCH-05A CrossLink IEM] gain_8ms=%.4f steady=%.4f (%.2f dB) rel_180ms=%.4f rel_900ms=%.4f "
                "tb_peak=%.3f max_bleed_err=%.6f max_i32_bleed=%d rt_alloc=%llu\n",
                gain_8ms, gain_steady, steady_db, gain_rel_180ms, gain_rel_900ms,
                tb_peak, max_bleed_err, max_i32_bleed, static_cast<unsigned long long>(rt_allocs));

    if (std::fabs(gain_8ms - 0.494f) > 0.03f) return 1;
    if (std::fabs(steady_db - (-14.0f)) > 0.25f) return 1;
    if (tb_peak < 0.30f) return 1;
    if (std::fabs(gain_rel_180ms - 0.705f) > 0.04f) return 1;
    if (gain_rel_900ms < 0.99f) return 1;
    if (max_bleed_err != 0.0f || max_i32_bleed != 0) return 1;
    if (rt_allocs != 0u) return 1;

    std::printf("PASS: test_arch05a_intercom_iem_ducking_and_zero_bleed\n");
    return 0;
}
