/*
 * test_u2_zero_alloc_3slot_midi — Phase U2 certification suite for CrossLink v1.1.0-ulac:
 *   1. Global operator new / new[] zero-allocation guard across active 256-ch Duplex TX + RX + Auto-Calibrate +
 *      3-Slot SHM v2.1 + Dormant Legacy 64-ch Bus Mirror + Network MIDI2 (ulac_midi.h HMAC-SHA256-64) + 60 Hz UI status;
 *   2. Concurrent 3-slot SHM v2.1 + LegacyBusMirror zero-sample-stealing:
 *      - Slot 1 (CrossLink_Virtual_System): 256x256 SPSC client + sys_tx stereo loopback mixing;
 *      - Slot 2 (CrossLink_DAW_Direct): 256x256 SPSC DAW client with daw_active_tx_mask[2..3] mixing Ch 129..256;
 *      - Slot 3 (CrossLink_Broadcast_Tap): TWO independent parallel cursorless SPMC readers (Ch 1-2 & Ch 251-252 + 256-ch int32);
 *      - LegacyBusMirror (CrossLinkAudioBus_v1): dormant 0%-CPU proof before heartbeat -> wake-up -> AVX2 float32 verification;
 *   3. Direct Stagebox Peer mode (direct_stagebox = true): auto-bootstrap 256-ch Container v3 + RAID-6 stream without
 *      any legacy CLNK SESSION packet -> LiveL0BitExact, max_err == 0;
 *   4. Clean-room Windows ASIO multi-CLSID factory check on CrossLinkAsioV2.dll:
 *      - Primary {3CB10CA0-...} -> "CrossLink ASIO (ULAC-256)" (256x256)
 *      - Legacy  {9C4E2A1B-...} -> "CrossLink Virtual ASIO"    (64x64 proxy)
 *      - Legacy  {8B9F1C2D-...} -> "LanVid Virtual ASIO"       (64x64 proxy)
 */

#include "cl_engine.hpp"
#include "crosslink/cl_shm_map.hpp"
#include "ulac_fec.hpp"
#include "ulac_packet.hpp"
#include "ulac_precise_timer.hpp"
#include "ulac_rt_thread.hpp"
#include "ulac_udp_engine.hpp"

#if defined(_WIN32)
#include "../driver/windows_asio_bridge/cl_iasio.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>
#include <vector>

/* =================================================================================================== */
/* Global Heap Allocation Interceptor                                                                  */

namespace {
std::atomic<bool>     g_alloc_guard{false};
std::atomic<uint64_t> g_alloc_count{0u};
std::atomic<uint64_t> g_alloc_bytes{0u};
thread_local bool     g_thread_exempt = false;
} // namespace

void *operator new(std::size_t sz) {
    if (g_alloc_guard.load(std::memory_order_relaxed) && !g_thread_exempt) {
        g_alloc_count.fetch_add(1u, std::memory_order_relaxed);
        g_alloc_bytes.fetch_add(static_cast<uint64_t>(sz), std::memory_order_relaxed);
    }
    void *p = std::malloc(sz == 0u ? 1u : sz);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}

void *operator new[](std::size_t sz) {
    if (g_alloc_guard.load(std::memory_order_relaxed) && !g_thread_exempt) {
        g_alloc_count.fetch_add(1u, std::memory_order_relaxed);
        g_alloc_bytes.fetch_add(static_cast<uint64_t>(sz), std::memory_order_relaxed);
    }
    void *p = std::malloc(sz == 0u ? 1u : sz);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}

void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

using namespace crosslink;
using ulac::net::monotonic_time_ns;

namespace {

int g_fails = 0;
#define CHECK(cond, ...)                                                                 \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::printf("FAIL %s:%d ", __FILE__, __LINE__);                              \
            std::printf(__VA_ARGS__);                                                    \
            std::printf("\n");                                                           \
            ++g_fails;                                                                   \
        }                                                                                \
    } while (0)

constexpr uint32_t kCh = 256u;
constexpr uint32_t kIo = 128u;

/* Deterministic 24-bit sample generator: channel 0 carries 22-bit frame counter for exact alignment */
inline int32_t make_sample(uint64_t frame_idx, uint32_t ch) {
    if (ch == 0u) {
        return static_cast<int32_t>((frame_idx & 0x3FFFFFu) + 1u); /* strictly non-zero positive [1 .. 4194304] */
    }
    const uint32_t mix = static_cast<uint32_t>((frame_idx * 131u + ch * 8191u + 17u) & 0x3FFFFFu);
    return static_cast<int32_t>(mix) - 0x200000;
}

struct DualSlotHarness {
    std::atomic<bool> stop{false};
    std::atomic<bool> wake_legacy{false};

    /* Counters verified after stop */
    uint64_t slot1_compared = 0u, slot1_err = 0u;
    uint64_t slot2_compared = 0u, slot2_err = 0u;
    uint64_t tapA_frames = 0u, tapA_err = 0u, tapA_steal_gaps = 0u;
    uint64_t tapB_frames = 0u, tapB_err = 0u, tapB_steal_gaps = 0u;
    uint64_t tapInt_compared = 0u;
    int32_t  tapInt_max_err = 0;
    uint64_t legacy_frames = 0u, legacy_err = 0u;
    float    tap_max_f32_err = 0.0f;
    float    legacy_max_f32_err = 0.0f;

    /* Pre-allocated buffers (allocated before g_alloc_guard = true) */
    std::vector<int32_t> s1_tx, s1_rx, s2_tx, s2_rx, sys_tx_buf;
    std::vector<int32_t> tap_int_buf;
    std::vector<float>   tapA_l, tapA_r, tapB_l, tapB_r, leg_0, leg_1, leg_62, leg_63;

    void prealloc() {
        s1_tx.assign(static_cast<size_t>(kCh) * kIo, 0);
        s1_rx.assign(static_cast<size_t>(kCh) * kIo, 0);
        s2_tx.assign(static_cast<size_t>(kCh) * kIo, 0);
        s2_rx.assign(static_cast<size_t>(kCh) * kIo, 0);
        sys_tx_buf.assign(2u * kIo, 0);
        tap_int_buf.assign(static_cast<size_t>(kCh) * 512u, 0);
        tapA_l.assign(512u, 0.0f); tapA_r.assign(512u, 0.0f);
        tapB_l.assign(512u, 0.0f); tapB_r.assign(512u, 0.0f);
        leg_0.assign(512u, 0.0f);  leg_1.assign(512u, 0.0f);
        leg_62.assign(512u, 0.0f); leg_63.assign(512u, 0.0f);
    }

    void run_spsc_clients(ClShmHeader *h1, ClShmHeader *h2) {
        ulac::hal::promote_current_thread_rt(true);
        h1->driver_channels.store(kCh, std::memory_order_release);
        h1->rx.read_pos.store(h1->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        h1->driver_io_running.fetch_or(1u, std::memory_order_acq_rel);

        h2->driver_channels.store(kCh, std::memory_order_release);
        h2->rx.read_pos.store(h2->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        /* Slot 2 DAW sends channels 128..255 via daw_active_tx_mask; Slot 1 sends channels 0..127 */
        const uint64_t daw_mask[4] = { 0ULL, 0ULL, ~0ULL, ~0ULL };
        daw_mask_publish(*h2, daw_mask);
        h2->driver_io_running.fetch_or(1u, std::memory_order_acq_rel);

        const int64_t t0 = monotonic_time_ns() + 2000000LL;
        uint64_t cycles = 0u, sent = 0u;
        bool s1_sync = false, s2_sync = false;
        uint64_t s1_exp = 0u, s2_exp = 0u;

        while (!stop.load(std::memory_order_relaxed)) {
            const int64_t due = t0 + static_cast<int64_t>(static_cast<double>(cycles) * kIo * 1e9 / 48000.0);
            ulac::hal::precise_wait_until(due, ulac::hal::kSpinNs);
            const int64_t now = monotonic_time_ns();
            const int64_t q32 = static_cast<int64_t>(4294967296.0 * 1e9 / 48000.0);

            for (ClShmHeader *h : { h1, h2 }) {
                h->driver_heartbeat.fetch_add(1u, std::memory_order_relaxed);
                h->driver_heartbeat_ns.store(now, std::memory_order_release);
                h->driver_io_cycles.fetch_add(1u, std::memory_order_relaxed);
                h->driver_io_frames.store(kIo, std::memory_order_relaxed);
                clock_publish(h->clock, cycles * kIo, due, q32);
            }
            ++cycles;
            if (!engine_alive(*h1, now)) continue;

            /* Slot 1 feeds Ch 0..127 (Ch 128..255 zero); Slot 2 feeds Ch 128..255; sys_tx is zero so sum stays exact */
            for (uint32_t c = 0u; c < 128u; ++c) {
                for (uint32_t i = 0u; i < kIo; ++i) s1_tx[static_cast<size_t>(c) * kIo + i] = make_sample(sent + i, c);
            }
            for (uint32_t c = 128u; c < kCh; ++c) {
                for (uint32_t i = 0u; i < kIo; ++i) s2_tx[static_cast<size_t>(c) * kIo + i] = make_sample(sent + i, c);
            }
            ring_write(h1, h1->tx, kCh, kIo, [&](uint32_t c) -> const int32_t * { return s1_tx.data() + static_cast<size_t>(c) * kIo; });
            ring_write(h1, h1->sys_tx, 2u, kIo, [&](uint32_t c) -> const int32_t * { return sys_tx_buf.data() + static_cast<size_t>(c) * kIo; });
            ring_write(h2, h2->tx, kCh, kIo, [&](uint32_t c) -> const int32_t * { return s2_tx.data() + static_cast<size_t>(c) * kIo; });
            sent += kIo;

            /* Read & verify Slot 1 RX (all 256 mixed channels must arrive bit-exact!) */
            const uint32_t g1 = ring_read(h1, h1->rx, kCh, kIo, [&](uint32_t c) -> int32_t * { return s1_rx.data() + static_cast<size_t>(c) * kIo; });
            for (uint32_t i = 0u; i < g1; ++i) {
                const int32_t v0 = s1_rx[i];
                if (v0 == 0) continue;
                const uint64_t idx = static_cast<uint64_t>(v0 - 1) & 0x3FFFFFu;
                if (s1_sync && idx != s1_exp) ++slot1_err;
                s1_sync = true;
                s1_exp = (idx + 1u) & 0x3FFFFFu;
                for (uint32_t c = 1u; c < kCh; ++c) {
                    if (s1_rx[static_cast<size_t>(c) * kIo + i] != make_sample(idx, c)) { ++slot1_err; break; }
                }
                ++slot1_compared;
            }

            /* Read & verify Slot 2 RX (simultaneous parallel SPSC delivery to BroadcastDAW!) */
            const uint32_t g2 = ring_read(h2, h2->rx, kCh, kIo, [&](uint32_t c) -> int32_t * { return s2_rx.data() + static_cast<size_t>(c) * kIo; });
            for (uint32_t i = 0u; i < g2; ++i) {
                const int32_t v0 = s2_rx[i];
                if (v0 == 0) continue;
                const uint64_t idx = static_cast<uint64_t>(v0 - 1) & 0x3FFFFFu;
                if (s2_sync && idx != s2_exp) ++slot2_err;
                s2_sync = true;
                s2_exp = (idx + 1u) & 0x3FFFFFu;
                for (uint32_t c = 1u; c < kCh; ++c) {
                    if (s2_rx[static_cast<size_t>(c) * kIo + i] != make_sample(idx, c)) { ++slot2_err; break; }
                }
                ++slot2_compared;
            }
        }
        daw_mask_clear(*h2);
        h1->driver_io_running.fetch_and(~1u, std::memory_order_acq_rel);
        h2->driver_io_running.fetch_and(~1u, std::memory_order_acq_rel);
    }

    void run_tap_and_legacy_readers(const ClBroadcastTapBlock *tap_blk, LegacyBusMirror *leg_client) {
        TapReaderCursor curA{}, curB{}, curInt{};
        uint64_t leg_cur = 0u;
        bool leg_init = false;
        uint64_t seqA_prev = 0u, seqB_prev = 0u;
        bool hasA = false, hasB = false, int_sync = false;
        uint64_t int_exp = 0u;
        constexpr float kScale24 = 1.0f / 8388608.0f;

        while (!stop.load(std::memory_order_relaxed)) {
            const int64_t now = monotonic_time_ns();
            /* Reader A: OBS Pair Ch 1-2 (first_ch = 0) */
            {
                float *planes[2] = { tapA_l.data(), tapA_r.data() };
                const uint64_t before = curA.read_seq;
                const bool was_init = curA.initialized;
                const uint32_t got = tap_read_planar_f32(*tap_blk, curA, 0u, 2u, planes, 256u, now);
                if (got > 0u) {
                    if (was_init && hasA && curA.read_seq != before + got) ++tapA_steal_gaps;
                    hasA = true;
                    seqA_prev = curA.read_seq;
                    (void)seqA_prev;
                    for (uint32_t i = 0u; i < got; ++i) {
                        const int32_t v0 = static_cast<int32_t>(std::lround(tapA_l[i] * 8388608.0f));
                        if (v0 <= 0) continue;
                        const uint64_t idx = static_cast<uint64_t>(v0 - 1) & 0x3FFFFFu;
                        const float exp1 = static_cast<float>(make_sample(idx, 1u)) * kScale24;
                        const float err = std::fabs(tapA_r[i] - exp1);
                        if (err > tap_max_f32_err) tap_max_f32_err = err;
                        if (err > 1e-6f) ++tapA_err;
                        ++tapA_frames;
                    }
                }
            }
            /* Reader B: Second concurrent OBS/Monitor reader on Ch 251-252 (first_ch = 250) + full 256-ch int32 tap */
            {
                float *planesB[2] = { tapB_l.data(), tapB_r.data() };
                const uint64_t beforeB = curB.read_seq;
                const bool was_initB = curB.initialized;
                const uint32_t gotB = tap_read_planar_f32(*tap_blk, curB, 250u, 2u, planesB, 256u, now);
                if (gotB > 0u) {
                    if (was_initB && hasB && curB.read_seq != beforeB + gotB) ++tapB_steal_gaps;
                    hasB = true;
                    seqB_prev = curB.read_seq;
                    (void)seqB_prev;
                }
                const uint32_t gotI = tap_read_planar_int32(*tap_blk, curInt, 0u, kCh, tap_int_buf.data(), 256u, 512u, now);
                for (uint32_t i = 0u; i < gotI; ++i) {
                    const int32_t v0 = tap_int_buf[i];
                    if (v0 == 0) continue;
                    const uint64_t idx = static_cast<uint64_t>(v0 - 1) & 0x3FFFFFu;
                    if (int_sync && idx != int_exp) ++tapB_err;
                    int_sync = true;
                    int_exp = (idx + 1u) & 0x3FFFFFu;
                    /* Check Ch 251 & 252 (indices 250, 251) and all 256 channels bit-exact! */
                    for (uint32_t c = 1u; c < kCh; ++c) {
                        const int32_t diff = std::abs(tap_int_buf[static_cast<size_t>(c) * 512u + i] - make_sample(idx, c));
                        if (diff > tapInt_max_err) tapInt_max_err = diff;
                        if (diff != 0) ++tapB_err;
                    }
                    ++tapInt_compared;
                    ++tapB_frames;
                }
            }
            /* Legacy reader on CrossLinkAudioBus_v1 (wakes dormant mirror ONLY after wake_legacy == true!) */
            if (wake_legacy.load(std::memory_order_acquire) && leg_client != nullptr) {
                float *p01[2] = { leg_0.data(), leg_1.data() };
                const uint32_t gotL = leg_client->read_rx_non_destructive(leg_cur, leg_init, 0u, 2u, p01, 256u);
                for (uint32_t i = 0u; i < gotL; ++i) {
                    const int32_t v0 = static_cast<int32_t>(std::lround(leg_0[i] * 8388608.0f));
                    if (v0 <= 0) continue;
                    const uint64_t idx = static_cast<uint64_t>(v0 - 1) & 0x3FFFFFu;
                    const float exp1 = static_cast<float>(make_sample(idx, 1u)) * kScale24;
                    const float err = std::fabs(leg_1[i] - exp1);
                    if (err > legacy_max_f32_err) legacy_max_f32_err = err;
                    if (err > 1e-6f) ++legacy_err;
                    ++legacy_frames;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    }
};

void test_part1_zero_alloc_3slot_and_midi() {
    ShmMapping slot1, slot2;
    TapMapping tap3;
    LegacyBusMirror leg_client;

    CHECK(slot1.open_slot(CL_SHM_VIRTUAL_SYSTEM, true), "open Slot 1 CrossLink_Virtual_System");
    CHECK(slot2.open_slot(CL_SHM_DAW_DIRECT, true), "open Slot 2 CrossLink_DAW_Direct");
    /* Reset legacy heartbeat before starting so dormant mirror starts asleep */
    if (leg_client.open(nullptr, true) && leg_client.layout() != nullptr) {
        leg_client.layout()->hdr.driver_heartbeat_ms.store(0u, std::memory_order_release);
        leg_client.layout()->hdr.driver_running.store(0u, std::memory_order_release);
    }

    EngineConfig c{};
    c.mode = Mode::Duplex;
    c.channels = kCh;
    c.sample_rate = 48000u;
    c.bit_depth = 24u;
    c.quality = Quality::L0;
    c.fec = Fec::Raid6;
    c.buffer = BufferMode::Locked;
    c.buffer_ms = 12.0;
    c.asrc = AsrcMode::Bypass;
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50226u;
    c.listen_port = 50226u;
    c.source = AudioSource::VirtualDriver;
    c.sink = AudioSink::VirtualDriver;
    c.shm_name = ""; /* system slot -> automatically serves Slot 1 + Slot 2 + Slot 3 + LegacyMirror */
    c.enable_daw_direct_slot = true;
    c.enable_broadcast_tap = true;
    c.enable_legacy_mirror = true;
    c.node_name = "u2-cert-node";

    Engine eng;
    uint8_t midi_key[32]{};
    for (uint8_t i = 0u; i < 32u; ++i) midi_key[i] = static_cast<uint8_t>(0xA5u ^ (i * 7u));
    eng.set_midi_auth_key(midi_key, /*require_rx_auth=*/true);

    CHECK(eng.start(c), "engine start: %s", eng.status().message);
    CHECK(tap3.open_slot(CL_SHM_BROADCAST_TAP, false), "open Slot 3 CrossLink_Broadcast_Tap");

    DualSlotHarness h;
    h.prealloc();
    std::thread th_spsc([&]() { h.run_spsc_clients(slot1.header(), slot2.header()); });
    std::thread th_tap([&]() { h.run_tap_and_legacy_readers(tap3.block(), &leg_client); });

    /* Warm up for 600 ms until stream locks, before arming the global zero-allocation guard */
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    const EngineStatus st_pre = eng.status();
    const bool dormant_before_wake = !st_pre.legacy_mirror_active;

    /* ARM GLOBAL PROCESS-WIDE ZERO-ALLOCATION GUARD! */
    g_alloc_count.store(0u, std::memory_order_relaxed);
    g_alloc_bytes.store(0u, std::memory_order_relaxed);
    g_alloc_guard.store(true, std::memory_order_seq_cst);

    /* Trigger 3-second Auto-Calibrate during the active zero-alloc window */
    const bool calib_ok = eng.request_auto_calibrate();

    constexpr uint32_t kMidiToSend = 100u;
    uint32_t midi_sent = 0u;
    uint32_t midi_rcvd = 0u;
    uint32_t midi_order_err = 0u;
    ulac::midi::UlacMidiEvent rx_ev[32]{};
    MeterSnapshot m_tx{}, m_rx{};
    bool active_after_wake = false;

    const int64_t t_guard0 = monotonic_time_ns();
    for (uint32_t tick = 0u; tick < 150u; ++tick) { /* ~2.5 s @ 60 Hz (active Auto-Calibrate IAT recording + 256-ch Duplex + 3-Slot SHM) */
        if (midi_sent < kMidiToSend && (tick % 1u == 0u)) {
            const uint8_t note = static_cast<uint8_t>(24u + (midi_sent % 84u));
            const uint8_t vel  = static_cast<uint8_t>(1u + (midi_sent % 127u));
            const uint8_t port = static_cast<uint8_t>(midi_sent & 3u);
            if (eng.send_midi(0x90u, note, vel, port, static_cast<uint64_t>((monotonic_time_ns() - t_guard0) / 1000LL))) {
                ++midi_sent;
            }
        }
        const size_t got_m = eng.poll_midi(rx_ev, 32u);
        for (size_t k = 0u; k < got_m; ++k) {
            const uint8_t exp_note = static_cast<uint8_t>(24u + (midi_rcvd % 84u));
            const uint8_t exp_vel  = static_cast<uint8_t>(1u + (midi_rcvd % 127u));
            const uint8_t exp_port = static_cast<uint8_t>(midi_rcvd & 3u);
            if (rx_ev[k].status != 0x90u || rx_ev[k].data1 != exp_note || rx_ev[k].data2 != exp_vel || rx_ev[k].port_index != exp_port) {
                ++midi_order_err;
            }
            ++midi_rcvd;
        }

        if (tick == 50u) {
            /* Wake up the dormant LegacyBusMirror at t = 0.8 s */
            h.wake_legacy.store(true, std::memory_order_release);
        }

        const EngineStatus st = eng.status();
        if (tick > 80u && st.legacy_mirror_active) active_after_wake = true;
        eng.meters(m_tx, true);
        eng.meters(m_rx, false);

        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    const uint64_t rt_allocs = g_alloc_count.load(std::memory_order_seq_cst);
    const uint64_t rt_bytes  = g_alloc_bytes.load(std::memory_order_seq_cst);
    g_alloc_guard.store(false, std::memory_order_seq_cst);

    /* Stop continuous sequence harness before Auto-Calibrate intentionally retargets playout buffer from 12 ms -> 4 ms at t = 3.0 s */
    h.stop.store(true, std::memory_order_release);
    th_spsc.join();
    th_tap.join();

    /* Let Auto-Calibrate complete its 3.0 s measurement window and verify calibrated_ms */
    for (int w = 0; w < 60 && eng.status().calibrated_ms < 2.0; ++w) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const EngineStatus st_end = eng.status();
    eng.stop();

    std::printf("U2_ZERO_ALLOC rt_alloc_count=%llu rt_alloc_bytes=%llu auto_calib_triggered=%d calibrated_ms=%.2f\n",
                static_cast<unsigned long long>(rt_allocs), static_cast<unsigned long long>(rt_bytes),
                calib_ok ? 1 : 0, st_end.calibrated_ms);
    std::printf("U2_3SLOT_SHM slot1_frames=%llu slot1_err=%llu slot2_daw_frames=%llu slot2_err=%llu "
                "tapA_ch1_2_frames=%llu tapA_err=%llu tapA_gaps=%llu tapB_256ch_frames=%llu tapB_err=%llu tapB_gaps=%llu tap_int_max_err=%d "
                "legacy_dormant_before=%d legacy_active_after=%d legacy_frames=%llu legacy_err=%llu\n",
                static_cast<unsigned long long>(h.slot1_compared), static_cast<unsigned long long>(h.slot1_err),
                static_cast<unsigned long long>(h.slot2_compared), static_cast<unsigned long long>(h.slot2_err),
                static_cast<unsigned long long>(h.tapA_frames), static_cast<unsigned long long>(h.tapA_err),
                static_cast<unsigned long long>(h.tapA_steal_gaps),
                static_cast<unsigned long long>(h.tapInt_compared), static_cast<unsigned long long>(h.tapB_err),
                static_cast<unsigned long long>(h.tapB_steal_gaps), h.tapInt_max_err,
                dormant_before_wake ? 1 : 0, active_after_wake ? 1 : 0,
                static_cast<unsigned long long>(h.legacy_frames), static_cast<unsigned long long>(h.legacy_err));
    std::printf("U2_MIDI2_HMAC sent=%u rcvd=%u order_err=%u dedup_dropped=%llu auth_fail=%llu\n",
                midi_sent, midi_rcvd, midi_order_err,
                static_cast<unsigned long long>(st_end.midi_rx_dedup),
                static_cast<unsigned long long>(st_end.midi_auth_failures));

    CHECK(rt_allocs == 0u && rt_bytes == 0u, "heap allocations during active RT window: %llu (%llu B)",
          static_cast<unsigned long long>(rt_allocs), static_cast<unsigned long long>(rt_bytes));
    CHECK(calib_ok && st_end.calibrated_ms >= 2.0, "Auto-Calibrate did not complete (%.2f ms)", st_end.calibrated_ms);
    CHECK(h.slot1_compared > 48000u * 2u && h.slot1_err == 0u, "Slot 1 errors=%llu frames=%llu",
          static_cast<unsigned long long>(h.slot1_err), static_cast<unsigned long long>(h.slot1_compared));
    CHECK(h.slot2_compared > 48000u * 2u && h.slot2_err == 0u, "Slot 2 DAW Direct errors=%llu frames=%llu",
          static_cast<unsigned long long>(h.slot2_err), static_cast<unsigned long long>(h.slot2_compared));
    CHECK(h.tapA_frames > 48000u * 2u && h.tapA_err == 0u && h.tapA_steal_gaps == 0u, "Tap Reader A err=%llu gaps=%llu frames=%llu",
          static_cast<unsigned long long>(h.tapA_err), static_cast<unsigned long long>(h.tapA_steal_gaps),
          static_cast<unsigned long long>(h.tapA_frames));
    CHECK(h.tapInt_compared > 48000u * 2u && h.tapB_err == 0u && h.tapInt_max_err == 0 && h.tapB_steal_gaps == 0u,
          "Tap Reader B err=%llu max_err=%d gaps=%llu frames=%llu",
          static_cast<unsigned long long>(h.tapB_err), h.tapInt_max_err,
          static_cast<unsigned long long>(h.tapB_steal_gaps), static_cast<unsigned long long>(h.tapInt_compared));
    CHECK(dormant_before_wake && active_after_wake && h.legacy_frames > 48000u && h.legacy_err == 0u,
          "LegacyBusMirror dormant=%d active=%d frames=%llu err=%llu",
          dormant_before_wake ? 1 : 0, active_after_wake ? 1 : 0,
          static_cast<unsigned long long>(h.legacy_frames), static_cast<unsigned long long>(h.legacy_err));
    CHECK(midi_sent == kMidiToSend && midi_rcvd == kMidiToSend && midi_order_err == 0u && st_end.midi_auth_failures == 0u,
          "MIDI2 sent=%u rcvd=%u order_err=%u auth_fail=%llu",
          midi_sent, midi_rcvd, midi_order_err, static_cast<unsigned long long>(st_end.midi_auth_failures));
}

void test_part2_direct_stagebox_peer() {
    /* Start CrossLinkEngine RX in Direct Stagebox mode: NO CLNK SESSION packets will ever be sent! */
    EngineConfig rx_cfg{};
    rx_cfg.mode = Mode::RX;
    rx_cfg.channels = kCh;
    rx_cfg.sample_rate = 48000u;
    rx_cfg.bit_depth = 24u;
    rx_cfg.quality = Quality::L0;
    rx_cfg.fec = Fec::Raid6;
    rx_cfg.buffer = BufferMode::Locked;
    rx_cfg.buffer_ms = 10.0;
    rx_cfg.asrc = AsrcMode::Bypass;
    rx_cfg.listen_port = 50229u;
    rx_cfg.sink = AudioSink::VirtualDriver;
    rx_cfg.direct_stagebox = true;
    rx_cfg.enable_broadcast_tap = true;
    rx_cfg.enable_daw_direct_slot = false;
    rx_cfg.enable_legacy_mirror = false;

    Engine rx_eng;
    CHECK(rx_eng.start(rx_cfg), "Direct Stagebox RX start: %s", rx_eng.status().message);

    TapMapping tap;
    CHECK(tap.open_slot(CL_SHM_BROADCAST_TAP, false), "open Broadcast Tap for Stagebox RX");

    /* Raw ULAC-256 Container v3 + 4-Lane RAID-6 sender (mimics ChronoOS chrono_audiod on port 50229) */
    std::atomic<bool> tx_done{false};
    std::thread raw_stagebox([&]() {
        ulac::net::UdpEngine udp;
        ulac::net::UdpEngineConfig uc{};
        uc.local_port = 0u;
        uc.socket_buf_bytes = 2 * 1024 * 1024;
        if (!udp.open(uc)) return;
        const auto dst = ulac::net::UdpEngine::resolve(ulac::net::UdpEndpoint{ "127.0.0.1", 50229u });

        ulac_config_t cfg{};
        cfg.num_channels = kCh;
        cfg.frame_size = 48u;
        cfg.bit_depth = 24u;
        cfg.tile_size = 16u;
        cfg.qmode = ULAC_QMODE_PROFILE;
        cfg.profile = 0u;
        cfg.noise_shaping = ULAC_NS_LPC_WEIGHTED;
        cfg.num_threads = 1u;

        constexpr size_t kMtu = 1472u;
        const size_t media_max = ulac::transport::fec_media_bytes_for(kMtu);
        const size_t sym_stride = ulac::transport::fec_sym_stride_for(kMtu);
        ulac::transport::SfPacketizer sfp;
        sfp.configure(cfg, 0x53544742u, media_max);
        ulac::transport::Raid6Encoder r6(sym_stride, ulac::transport::raid6_geometry_for(kMtu));

        std::vector<int32_t> pcm(static_cast<size_t>(kCh) * 48u);
        std::vector<ulac::transport::EncodedUdpPacket> media, wire;
        uint32_t pkt_seq = 100u;
        const int64_t t0 = monotonic_time_ns() + 2000000LL;
        for (uint64_t f = 0u; f < 1500u; ++f) { /* 1.5 s of 1-ms superframes */
            const int64_t target = t0 + static_cast<int64_t>(f) * 1000000LL;
            const uint64_t sseq = f * 48u;
            for (uint32_t c = 0u; c < kCh; ++c) {
                for (uint32_t i = 0u; i < 48u; ++i) pcm[static_cast<size_t>(c) * 48u + i] = make_sample(sseq + i, c);
            }
            media.clear();
            wire.clear();
            sfp.packetize_superframe(pcm.data(), sseq, static_cast<uint64_t>(target), media);
            for (auto &pkt : media) {
                pkt.pkt_seq = pkt_seq++;
                for (unsigned b = 0u; b < 4u; ++b) pkt.bytes[12u + b] = static_cast<uint8_t>(pkt.pkt_seq >> (8u * b));
                wire.push_back(pkt);
                if (r6.push_media_packet(pkt.pkt_seq, pkt.bytes, pkt.len)) {
                    ulac::transport::EncodedUdpPacket rep{};
                    while (r6.pop_repair_packet(0x53544742u, sseq, static_cast<uint64_t>(target), 48u, rep)) wire.push_back(rep);
                }
            }
            ulac::hal::precise_wait_until(target, ulac::hal::kSpinNs);
            (void)udp.send_batch(dst, wire.data(), static_cast<uint32_t>(wire.size()));
        }
        udp.close();
        tx_done.store(true, std::memory_order_release);
    });

    TapReaderCursor cur{};
    std::vector<int32_t> rx_buf(static_cast<size_t>(kCh) * 512u, 0);
    uint64_t compared = 0u, errs = 0u;
    int32_t max_err = 0;
    bool saw_l0_exact = false;

    while (!tx_done.load(std::memory_order_acquire)) {
        const EngineStatus st = rx_eng.status();
        if (st.state == EngineState::LiveL0BitExact) saw_l0_exact = true;
        const uint32_t got = tap_read_planar_int32(*tap.block(), cur, 0u, kCh, rx_buf.data(), 256u, 512u, monotonic_time_ns());
        for (uint32_t i = 0u; i < got; ++i) {
            const int32_t v0 = rx_buf[i];
            if (v0 == 0) continue;
            const uint64_t idx = static_cast<uint64_t>(v0 - 1) & 0x3FFFFFu;
            for (uint32_t c = 1u; c < kCh; ++c) {
                const int32_t d = std::abs(rx_buf[static_cast<size_t>(c) * 512u + i] - make_sample(idx, c));
                if (d > max_err) max_err = d;
                if (d != 0) ++errs;
            }
            ++compared;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    raw_stagebox.join();
    const EngineStatus st_final = rx_eng.status();
    if (st_final.state == EngineState::LiveL0BitExact) saw_l0_exact = true;
    rx_eng.stop();

    std::printf("U2_DIRECT_STAGEBOX auto_bootstrapped=%d rx_complete=%llu compared_tap_frames=%llu x 256 ch max_err=%d errs=%llu\n",
                saw_l0_exact ? 1 : 0, static_cast<unsigned long long>(st_final.rx_complete),
                static_cast<unsigned long long>(compared), max_err, static_cast<unsigned long long>(errs));
    CHECK(saw_l0_exact && st_final.rx_complete > 1000u && compared > 40000u && max_err == 0 && errs == 0u,
          "Direct Stagebox bootstrap=%d complete=%llu compared=%llu max_err=%d",
          saw_l0_exact ? 1 : 0, static_cast<unsigned long long>(st_final.rx_complete),
          static_cast<unsigned long long>(compared), max_err);
}

#if defined(_WIN32)
void test_part3_asio_legacy_clsid_proxies(const char *dll_path) {
    if (dll_path == nullptr || dll_path[0] == '\0') return;
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HMODULE dll = LoadLibraryA(dll_path);
    CHECK(dll != nullptr, "LoadLibrary(%s)", dll_path);
    if (dll == nullptr) return;

    using GetCoFn = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, LPVOID *);
    auto get_co = reinterpret_cast<GetCoFn>(reinterpret_cast<void *>(GetProcAddress(dll, "DllGetClassObject")));
    CHECK(get_co != nullptr, "DllGetClassObject export");
    if (get_co == nullptr) { FreeLibrary(dll); return; }

    struct Case {
        CLSID       clsid;
        long        expected_ch;
        const char *expected_name;
    };
    const Case cases[3] = {
        { { 0x3cb10ca0, 0x2abf, 0x4844, { 0x96, 0xd9, 0x44, 0xe9, 0x8e, 0xcc, 0x55, 0xd5 } }, 256, "CrossLink ASIO (ULAC-256)" },
        { { 0x9c4e2a1b, 0x7d3f, 0x4e8a, { 0xb1, 0x5c, 0x2d, 0x8e, 0x4f, 0x6a, 0x7b, 0x90 } },  64, "CrossLink ASIO 64 (Matrix)" },
        { { 0x8b9f1c2d, 0x4e5a, 0x4b7c, { 0x9d, 0x1e, 0x6f, 0x2a, 0x3b, 0x4c, 0x5d, 0x6e } },  64, "LanVid Virtual ASIO" },
    };

    for (const auto &tc : cases) {
        IClassFactory *cf = nullptr;
        const HRESULT hr1 = get_co(tc.clsid, IID_IClassFactory, reinterpret_cast<void **>(&cf));
        CHECK(SUCCEEDED(hr1) && cf != nullptr, "DllGetClassObject for %s", tc.expected_name);
        if (cf == nullptr) continue;
        IASIO *drv = nullptr;
        const HRESULT hr2 = cf->CreateInstance(nullptr, tc.clsid, reinterpret_cast<void **>(&drv));
        CHECK(SUCCEEDED(hr2) && drv != nullptr, "CreateInstance for %s", tc.expected_name);
        if (drv != nullptr) {
            CHECK(drv->init(nullptr) == ASIOTrue, "IASIO::init for %s", tc.expected_name);
            char nm[32]{};
            drv->getDriverName(nm);
            long ni = 0, no = 0;
            drv->getChannels(&ni, &no);
            std::printf("U2_ASIO_CLSID name=\"%s\" in=%ld out=%ld expected=%ld\n", nm, ni, no, tc.expected_ch);
            CHECK(ni == tc.expected_ch && no == tc.expected_ch && std::strcmp(nm, tc.expected_name) == 0,
                  "ASIO identity mismatch got \"%s\" (%ld/%ld), expected \"%s\" (%ld)",
                  nm, ni, no, tc.expected_name, tc.expected_ch);
            drv->Release();
        }
        cf->Release();
    }
    FreeLibrary(dll);
}
#endif

} // namespace

int main(int argc, char **argv) {
    test_part1_zero_alloc_3slot_and_midi();
    test_part2_direct_stagebox_peer();
#if defined(_WIN32)
    if (argc >= 2) test_part3_asio_legacy_clsid_proxies(argv[1]);
#else
    (void)argc;
    (void)argv;
#endif
    std::printf("%s test_u2_zero_alloc_3slot_midi failures=%d\n", g_fails == 0 ? "PASS" : "FAIL", g_fails);
    return g_fails == 0 ? 0 : 1;
}
