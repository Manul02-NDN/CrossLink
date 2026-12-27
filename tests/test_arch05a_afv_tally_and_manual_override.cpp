/*
 * ARCH-05A Test: CrossLink Audio-Follows-Video (AFV) via LanVidTallyArb_v1
 *                Smooth Open/Close + Instant Manual Override + rt_alloc == 0.
 * Copyright (c) 2026 CrossLink / LanVid Contributors. Licensed under the MIT License.
 */
#include "cl_engine.hpp"
#include "lanvid/afv_tally_controller.hpp"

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

    LvTallyArbShm shm{};
    shm.magic = LV_TALLY_ARB_MAGIC;
    shm.version = LV_TALLY_ARB_VERSION;
    shm.struct_size = static_cast<uint32_t>(sizeof(LvTallyArbShm));
    lv_tally_atomic_store_u64_rel(&shm.seq, 2ULL);

    crosslink::Engine eng;
    eng.afv_tally().prepare(kSr);
    eng.set_afv_tally_master_enabled(true);

    lanvid::audio::AfvGroupConfig g0{};
    g0.afv_enabled = true;
    g0.camera_slot = 0u;
    g0.off_floor_db = -24.0f;
    g0.attack_ms = 20.0f;
    g0.release_ms = 100.0f;
    eng.set_afv_tally_group(0u, g0);

    lanvid::audio::AfvGroupConfig g1 = g0;
    g1.camera_slot = 1u;
    eng.set_afv_tally_group(1u, g1);

    std::vector<int32_t> ch0(kBlock, 4000000);
    std::vector<int32_t> ch1(kBlock, 4000000);

    uint64_t now_ns = 40000000000ULL;
    uint8_t tallies[LV_TALLY_MAX_STREAMS]{};

    /* Enable RT allocation guard */
    g_rt_allocs.store(0u, std::memory_order_relaxed);
    g_rt_guard.store(true, std::memory_order_release);

    /* Phase A: Slot 0 = STANDBY, Slot 1 = PROGRAM */
    tallies[0] = static_cast<uint8_t>(LV_TALLY_STANDBY);
    tallies[1] = static_cast<uint8_t>(LV_TALLY_PROGRAM);

    float g0_mid = 1.0f;
    for (int blk = 0; blk < 600; ++blk) {
        now_ns += 1000000ULL;
        lv_tally_arb_write_controller(&shm, LV_TALLY_CTRL_OBS, static_cast<uint64_t>(blk + 1), now_ns, 2002u, tallies);
        eng.poll_tally_arb_afv_from(&shm, now_ns);
        std::fill(ch0.begin(), ch0.end(), 4000000);
        std::fill(ch1.begin(), ch1.end(), 4000000);
        eng.afv_tally().process_group_i32_rt(0u, ch0.data(), nullptr, kBlock);
        eng.afv_tally().process_group_i32_rt(1u, ch1.data(), nullptr, kBlock);
        if (blk == 99) g0_mid = eng.afv_tally().group_gain(0u);
    }
    const float g0_closed = eng.afv_tally().group_gain(0u);
    const int32_t ch1_unity_sample = ch1[0];

    /* Phase B: Slot 0 enters PROGRAM -> smoothly opens to 0 dB */
    tallies[0] = static_cast<uint8_t>(LV_TALLY_PROGRAM);
    tallies[1] = static_cast<uint8_t>(LV_TALLY_STANDBY);
    for (int blk = 0; blk < 150; ++blk) {
        now_ns += 1000000ULL;
        lv_tally_arb_write_controller(&shm, LV_TALLY_CTRL_OBS, static_cast<uint64_t>(700 + blk), now_ns, 2002u, tallies);
        eng.poll_tally_arb_afv_from(&shm, now_ns);
        eng.afv_tally().process_group_i32_rt(0u, ch0.data(), nullptr, kBlock);
        eng.afv_tally().process_group_i32_rt(1u, ch1.data(), nullptr, kBlock);
    }
    const float g0_reopen = eng.afv_tally().group_gain(0u);

    /* Phase C: Slot 0 leaves PROGRAM, then engineer moves fader -> INSTANT MANUAL OVERRIDE */
    tallies[0] = static_cast<uint8_t>(LV_TALLY_STANDBY);
    for (int blk = 0; blk < 200; ++blk) {
        now_ns += 1000000ULL;
        lv_tally_arb_write_controller(&shm, LV_TALLY_CTRL_OBS, static_cast<uint64_t>(900 + blk), now_ns, 2002u, tallies);
        eng.poll_tally_arb_afv_from(&shm, now_ns);
        eng.afv_tally().process_group_i32_rt(0u, ch0.data(), nullptr, kBlock);
    }
    const float g0_pre_ov = eng.afv_tally().group_gain(0u);

    eng.notify_manual_fader_move(0u);
    std::fill(ch0.begin(), ch0.end(), 4000000);
    eng.afv_tally().process_group_i32_rt(0u, ch0.data(), nullptr, kBlock);
    const bool ov = eng.is_afv_manual_override(0u);
    const float g0_post_ov = eng.afv_tally().group_gain(0u);
    const int32_t ch0_post_ov_sample = ch0[0];

    g_rt_guard.store(false, std::memory_order_release);
    const uint64_t rt_allocs = g_rt_allocs.load(std::memory_order_relaxed);

    const float closed_db = 20.0f * std::log10(std::max(1e-6f, g0_closed));
    std::printf("[ARCH-05A CrossLink AFV] g0_mid=%.4f g0_closed=%.4f (%.2f dB) ch1_unity=%d "
                "g0_reopen=%.4f g0_pre_ov=%.4f ov=%d g0_post_ov=%.4f ch0_post_ov=%d rt_alloc=%llu\n",
                g0_mid, g0_closed, closed_db, ch1_unity_sample, g0_reopen, g0_pre_ov,
                ov ? 1 : 0, g0_post_ov, ch0_post_ov_sample, static_cast<unsigned long long>(rt_allocs));

    if (!(g0_mid < 0.85f && g0_mid > 0.15f)) return 1;
    if (std::fabs(closed_db - (-24.0f)) > 0.5f) return 1;
    if (ch1_unity_sample != 4000000) return 1; /* bit-exact 0 dB unity when PGM */
    if (g0_reopen < 0.99f) return 1;
    if (!(g0_pre_ov < 0.35f)) return 1;
    if (!ov || std::fabs(g0_post_ov - 1.0f) > 1e-6f || ch0_post_ov_sample != 4000000) return 1;
    if (rt_allocs != 0u) return 1;

    std::printf("PASS: test_arch05a_afv_tally_and_manual_override\n");
    return 0;
}
