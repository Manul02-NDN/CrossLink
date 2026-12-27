/*
 * test_arch03_audio_lipsync_buses — DIRECTIVE ARCH-03 Stream 2B Verification (CrossLink):
 *   1) Local LvTallyArbShm v3 instance with effective_video_delay_us transitions:
 *      0 -> 18500 (STAGE_ULL) -> 78000 (BROADCAST_HQ) -> 16000 (STAGE_ULL) us;
 *   2) Verifies CrossLink Broadcast/Stream Bus (Slot 2 CrossLink_Broadcast_Tap) tracks exact
 *      impulse delay in samples (<= 2 samples in steady state) with smooth click-free transition
 *      and rt_alloc == 0;
 *   3) Verifies Stage / FOH / ChronoIEM bus (Slot 3) routed via LocalPatchbay::apply_rt has
 *      STRICTLY 0 samples added (max_err == 0 bit-exact int32_t unity);
 *   4) Verifies 0 stale delay when SHM heartbeat expires (> LV_TALLY_STALE_TIMEOUT_NS).
 */
#include "cl_engine.hpp"
#include "cl_multi_device.hpp"
#include "lanvid/broadcast_bus_lipsync_delay.hpp"
#include "lanvid/lv_tally_arb_shm.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

thread_local bool g_rt_thread = false;
std::atomic<uint64_t> g_rt_allocs{0u};

} /* namespace */

void *operator new(std::size_t sz) {
    if (g_rt_thread) g_rt_allocs.fetch_add(1u, std::memory_order_relaxed);
    void *p = std::malloc(sz ? sz : 1u);
    if (!p) throw std::bad_alloc();
    return p;
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

using namespace crosslink;
using namespace lanvid::audio;

namespace {

int g_fail = 0;

void check(bool ok, const std::string &msg) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", msg.c_str());
    if (!ok) ++g_fail;
}

void init_test_tally_shm(LvTallyArbShm &shm) {
    std::memset(&shm, 0, sizeof(shm));
    shm.magic = LV_TALLY_ARB_MAGIC;
    shm.version = LV_TALLY_ARB_VERSION;
    shm.struct_size = static_cast<uint32_t>(sizeof(LvTallyArbShm));
    shm.stream_count = 1u;
    shm.streams[0].stream_id = 1u;
    shm.streams[0].slot_idx = 0u;
    lv_tally_atomic_store_u64_rel(&shm.seq, 2ULL);
}

void set_pgm_video_delay(LvTallyArbShm &shm, uint32_t delay_us, uint8_t profile, uint64_t now_ns) {
    uint8_t tallies[LV_TALLY_MAX_STREAMS]{};
    tallies[0] = static_cast<uint8_t>(LV_TALLY_PROGRAM);
    lv_tally_arb_write_controller(&shm, LV_TALLY_CTRL_OBS, 1ULL, now_ns, 5151u, tallies);
    lv_tally_arb_write_video_delay(&shm, 0u, delay_us, profile, now_ns);
}

} /* namespace */

int main() {
    constexpr uint32_t kSr = 48000u;
    constexpr uint32_t kBlk = 128u;
    constexpr uint32_t kCh = 2u;
    constexpr double kPi = 3.14159265358979323846;

    Engine eng;
    eng.broadcast_lipsync().prepare_i32(kSr, kCh, 10u);
    eng.set_auto_av_lipsync(true);

    /* Configure LocalPatchbay: Slot 0 (Source) -> Slot 2 (Broadcast Tap) AND Slot 3 (Stage/FOH/IEM) */
    LocalPatchbay pb;
    pb.paint_diagonal(0u, 0u, 2u, 0u, static_cast<uint16_t>(kCh), false);
    pb.paint_diagonal(0u, 0u, 3u, 0u, static_cast<uint16_t>(kCh), false);
    const LocalPatchSnapshot snap = pb.snapshot();

    std::vector<int32_t> slot0_in(kCh * kBlk, 0);
    std::vector<int32_t> slot2_bcast(kCh * kBlk, 0);
    std::vector<int32_t> slot3_stage(kCh * kBlk, 0);
    const int32_t *in_ptrs[4]  = { slot0_in.data(), nullptr, nullptr, nullptr };
    int32_t       *out_ptrs[4] = { nullptr, nullptr, slot2_bcast.data(), slot3_stage.data() };
    const uint16_t in_ch[4]    = { static_cast<uint16_t>(kCh), 0u, 0u, 0u };
    const uint16_t out_ch[4]   = { 0u, 0u, static_cast<uint16_t>(kCh), static_cast<uint16_t>(kCh) };

    LvTallyArbShm shm{};
    init_test_tally_shm(shm);
    uint64_t now_ns = 30'000'000'000ULL;

    int32_t stage_max_err = 0;

    auto run_step = [&](uint32_t delay_us, uint8_t profile, bool expire_shm, const char *label) {
        if (!expire_shm) {
            now_ns += 50'000'000ULL;
            set_pgm_video_delay(shm, delay_us, profile, now_ns);
            (void)eng.poll_tally_arb_lipsync_from(&shm, now_ns);
        } else {
            const uint64_t stale_ns = now_ns + LV_TALLY_STALE_TIMEOUT_NS + 200'000'000ULL;
            (void)eng.poll_tally_arb_lipsync_from(&shm, stale_ns);
        }

        g_rt_thread = true;
        /* Settle crossfade (25 ms) */
        for (uint32_t b = 0u; b < 12u; ++b) {
            std::fill(slot0_in.begin(), slot0_in.end(), 0);
            LocalPatchbay::apply_rt(snap, in_ptrs, in_ch, out_ptrs, out_ch, 4u, nullptr, 0u, nullptr, 0u, kBlk, kBlk);
            eng.broadcast_lipsync().process_i32_planar_rt(slot2_bcast.data(), kCh, kBlk, kBlk);
        }

        /* Inject 24-bit impulse at sample 0 and measure Broadcast Tap vs Stage/FOH/IEM */
        constexpr int32_t kImp = 4194304;
        int32_t peak_idx = -1, peak_val = 0;
        const uint32_t scan_blocks = (kSr * 125u / 1000u) / kBlk + 2u;
        for (uint32_t b = 0u; b < scan_blocks; ++b) {
            std::fill(slot0_in.begin(), slot0_in.end(), 0);
            if (b == 0u) {
                slot0_in[0] = kImp;
                slot0_in[kBlk] = kImp;
            }
            LocalPatchbay::apply_rt(snap, in_ptrs, in_ch, out_ptrs, out_ch, 4u, nullptr, 0u, nullptr, 0u, kBlk, kBlk);
            /* Apply Lip-Sync delay STRICTLY ONLY to Slot 2 (Broadcast Tap), NEVER to Slot 3 (Stage/FOH/IEM) */
            eng.broadcast_lipsync().process_i32_planar_rt(slot2_bcast.data(), kCh, kBlk, kBlk);

            for (uint32_t i = 0u; i < kBlk; ++i) {
                const int32_t expect_unity = (b == 0u && i == 0u) ? kImp : 0;
                stage_max_err = std::max(stage_max_err, std::abs(slot3_stage[i] - expect_unity));
                stage_max_err = std::max(stage_max_err, std::abs(slot3_stage[kBlk + i] - expect_unity));
                if (slot2_bcast[i] > peak_val) {
                    peak_val = slot2_bcast[i];
                    peak_idx = static_cast<int32_t>(b * kBlk + i);
                }
            }
        }
        g_rt_thread = false;

        const int32_t expected = expire_shm ? 0 : static_cast<int32_t>(
            std::llround(static_cast<double>(delay_us) * static_cast<double>(kSr) * 1e-6));
        const int32_t err = std::abs(peak_idx - expected);
        const auto ls = eng.lipsync_status();
        check(err <= 2 && ls.stage_iem_delay_ms == 0.0f &&
              (expire_shm ? !ls.shm_fresh : (ls.shm_fresh && ls.video_profile_mode == profile)),
              std::string("CrossLink Broadcast Tap ") + label +
              ": expected=" + std::to_string(expected) + " smp, measured=" +
              std::to_string(peak_idx) + " smp (err=" + std::to_string(err) + ")");
    };

    g_rt_allocs.store(0u, std::memory_order_relaxed);
    run_step(    0u, LV_PROFILE_STAGE_ULL,    false, "0 us (STAGE_ULL)");
    run_step(18500u, LV_PROFILE_STAGE_ULL,    false, "18500 us (STAGE_ULL)");
    run_step(78000u, LV_PROFILE_BROADCAST_HQ, false, "78000 us (BROADCAST_HQ)");
    run_step(16000u, LV_PROFILE_STAGE_ULL,    false, "16000 us (STAGE_ULL)");

    /* Click-free transition check on continuous 440 Hz 24-bit sine during 16.0 -> 78.0 -> 18.5 ms */
    {
        double phase = 0.0;
        const double dphi = 2.0 * kPi * 440.0 / static_cast<double>(kSr);
        int32_t prev_s = 0;
        double max_step_norm = 0.0;
        for (uint32_t b = 0u; b < 60u; ++b) {
            if (b == 10u) {
                now_ns += 50'000'000ULL;
                set_pgm_video_delay(shm, 78000u, LV_PROFILE_BROADCAST_HQ, now_ns);
                (void)eng.poll_tally_arb_lipsync_from(&shm, now_ns);
            } else if (b == 35u) {
                now_ns += 50'000'000ULL;
                set_pgm_video_delay(shm, 18500u, LV_PROFILE_STAGE_ULL, now_ns);
                (void)eng.poll_tally_arb_lipsync_from(&shm, now_ns);
            }
            for (uint32_t i = 0u; i < kBlk; ++i) {
                const int32_t v = static_cast<int32_t>(std::llround(4194304.0 * std::sin(phase)));
                phase += dphi;
                slot0_in[i] = v;
                slot0_in[kBlk + i] = v;
            }
            g_rt_thread = true;
            LocalPatchbay::apply_rt(snap, in_ptrs, in_ch, out_ptrs, out_ch, 4u, nullptr, 0u, nullptr, 0u, kBlk, kBlk);
            eng.broadcast_lipsync().process_i32_planar_rt(slot2_bcast.data(), kCh, kBlk, kBlk);
            g_rt_thread = false;
            for (uint32_t i = 0u; i < kBlk; ++i) {
                if (b > 2u) {
                    const double dn = std::fabs(static_cast<double>(slot2_bcast[i] - prev_s)) / 8388608.0;
                    max_step_norm = std::max(max_step_norm, dn);
                }
                prev_s = slot2_bcast[i];
            }
        }
        check(max_step_norm < 0.08,
              "Click-free raised-cosine transition (16.0->78.0->18.5 ms): max_step_norm=" +
              std::to_string(max_step_norm));
    }

    /* Stale heartbeat expiry -> 0 stale delay */
    run_step(0u, LV_PROFILE_STAGE_ULL, true, "STALE -> 0 us fallback");

    check(stage_max_err == 0,
          "Strict Bus Separation: Stage/FOH/IEM Slot 3 max_err=" + std::to_string(stage_max_err) +
          " (strictly 0 samples added, bit-exact int32 unity)");
    check(g_rt_allocs.load() == 0u,
          "CrossLink BroadcastBusLipSyncDelay + LocalPatchbay RT zero allocations: rt_alloc=" +
          std::to_string(g_rt_allocs.load()));

    std::printf("%s test_arch03_audio_lipsync_buses failures=%d\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return g_fail == 0 ? 0 : 1;
}
