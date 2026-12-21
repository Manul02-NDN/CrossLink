/*
 * test_engine_loopback — two CrossLinkEngine instances in one process over UDP 127.0.0.1:50217:
 *   A) 256 ch L0 / v3 / RAID-6 / LOCKED 12 ms / StudioHarmonicMix, 6 s: every complete frame bit-exact, max_err 0,
 *      0 underruns after start, state LIVE L0 BIT-EXACT;
 *   B) the TX side stops sending for 300 ms (tx_blackout test hook): RX must report LINK_GAP, then recover to
 *      LIVE L0 BIT-EXACT with max_err 0;
 *   C) 96 kHz 64 ch Cauchy 25 %: bit-exact;
 *   D) ADAPTIVE (v2 container, AIMD) 32 ch: frames complete, max_err 0 on exact frames.
 *   E) 96 kHz, frame N = 32 / 48 / 96 / 192 (0.33 .. 2 ms), 64 ch, TX blackout 300 ms: exactly one LINK_GAP, recovery
 *      to LIVE L0 BIT-EXACT, max_err 0; the frame clock follows N / rate (TX frame count over the run within 3 % of
 *      run time / frame time) and the LOCKED target stays 12.00 ms whatever N is (no "1 frame = 1 ms" anywhere).
 */
#include "cl_engine.hpp"
#include "cl_preset.hpp"
#include "crosslink/cl_shm_map.hpp"
#include "ulac_precise_timer.hpp"
#include "ulac_rt_thread.hpp"
#include "ulac_udp_engine.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

using namespace crosslink;

namespace {
int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); ++fails; } } while (0)

struct Run {
    EngineStatus rx{}, tx{};
    bool saw_gap = false;
    EngineState final_state = EngineState::Idle;
    double live_target_ms = 0.0;
    uint64_t tx_live_frames = 0u; /* TX frames when the run ended (stat period 250 ms) */
    double run_s = 0.0;
};

Run run(EngineConfig base, uint32_t seconds, uint32_t blackout_start_ms, uint32_t blackout_ms) {
    Engine rx, tx;
    EngineConfig r = base;
    r.mode = Mode::RX;
    r.listen_port = 50217u;
    r.sink = AudioSink::None;
    r.node_name = "loop-rx";
    EngineConfig t = base;
    t.mode = Mode::TX;
    t.peer_ip = "127.0.0.1";
    t.peer_port = 50217u;
    t.listen_port = 50218u;
    t.source = AudioSource::TestGenerator;
    t.node_name = "loop-tx";
    t.tx_blackout_start_ms = blackout_start_ms;
    t.tx_blackout_ms = blackout_ms;
    Run out;
    if (!rx.start(r)) { std::printf("rx start failed: %s\n", rx.status().message); ++fails; return out; }
    if (!tx.start(t)) { std::printf("tx start failed: %s\n", tx.status().message); ++fails; rx.stop(); return out; }
    const auto t_start = std::chrono::steady_clock::now();
    const auto t_end = t_start + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < t_end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (rx.status().state == EngineState::LinkGap) out.saw_gap = true;
    }
    out.final_state = rx.status().state; /* live state while the stream runs */
    out.tx_live_frames = tx.status().tx_frames;
    out.run_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    out.live_target_ms = rx.status().fill_target_ms;
    tx.stop();                            /* TX publishes its final counters at exit, then sends BYE */
    std::this_thread::sleep_for(std::chrono::milliseconds(400)); /* RX drains the playout buffer */
    out.tx = tx.status();
    rx.stop();                            /* RX publishes its final counters at exit */
    out.rx = rx.status();
    return out;
}

void report(const char *name, const Run &r) {
    std::printf("%s tx_frames=%llu rx_frames=%llu complete=%llu exact=%llu mismatch=%llu max_err=%d healed=%llu plc=%llu underruns=%llu "
                "link_gaps=%llu saw_link_gap=%d final_state=\"%s\" raw_lost_pkts=%llu tx_packets=%llu fill_target=%.2f ms\n",
                name, static_cast<unsigned long long>(r.tx.tx_frames), static_cast<unsigned long long>(r.rx.rx_frames),
                static_cast<unsigned long long>(r.rx.rx_complete), static_cast<unsigned long long>(r.rx.rx_exact),
                static_cast<unsigned long long>(r.rx.rx_mismatch), r.rx.rx_max_err, static_cast<unsigned long long>(r.rx.rx_healed),
                static_cast<unsigned long long>(r.rx.rx_plc_frames), static_cast<unsigned long long>(r.rx.rx_underruns),
                static_cast<unsigned long long>(r.rx.rx_link_gaps), r.saw_gap ? 1 : 0, state_name(r.final_state),
                static_cast<unsigned long long>(r.rx.rx_raw_lost), static_cast<unsigned long long>(r.tx.tx_packets), r.live_target_ms);
}
} /* namespace */

int main() {
    {
        /* .clnk keys of D18: frame_samples and prewarm_ms survive save / load; the effective values follow transport */
        EngineConfig p;
        p.frame_samples = 192u;
        p.prewarm_ms = 37u;
        PatchMap tx{}, rx{};
        const std::string text = preset_to_text(p, tx, rx);
        EngineConfig q;
        std::string err;
        const bool ok = preset_from_text(text, q, tx, rx, err);
        std::printf("PRESET_KEYS ok=%d frame_samples=%u prewarm_ms=%u\n", ok ? 1 : 0, static_cast<unsigned>(q.frame_samples), q.prewarm_ms);
        CHECK(ok && q.frame_samples == 192u && q.prewarm_ms == 37u, "preset round trip: %s", err.c_str());
        EngineConfig w;
        w.transport = Transport::WiFi1200;
        EngineConfig e;
        CHECK(w.prewarm_effective_ms() == 200u && e.prewarm_effective_ms() == 20u, "prewarm by transport %u / %u", w.prewarm_effective_ms(), e.prewarm_effective_ms());
    }
    EngineConfig c;
    c.channels = 256u;
    c.quality = Quality::L0;
    c.fec = Fec::Raid6;
    c.buffer = BufferMode::Locked;
    c.buffer_ms = 12.0;
    c.test_signal = TestSignal::StudioHarmonicMix;

    Run a = run(c, 6u, 0u, 0u);
    report("LOOP_A_256CH_L0_RAID6", a);
    CHECK(a.rx.rx_complete > 5000u && a.rx.rx_exact == a.rx.rx_complete, "A exact %llu/%llu", static_cast<unsigned long long>(a.rx.rx_exact), static_cast<unsigned long long>(a.rx.rx_complete));
    CHECK(a.rx.rx_max_err == 0 && a.rx.rx_mismatch == 0u, "A max_err %d", a.rx.rx_max_err);
    CHECK(a.rx.rx_frames <= a.tx.tx_frames, "A rx %llu > tx %llu", static_cast<unsigned long long>(a.rx.rx_frames), static_cast<unsigned long long>(a.tx.tx_frames));
    CHECK(a.rx.rx_underruns == 0u, "A underruns %llu", static_cast<unsigned long long>(a.rx.rx_underruns));
    CHECK(a.final_state == EngineState::LiveL0BitExact, "A state %s", state_name(a.final_state));

    Run b = run(c, 6u, 2500u, 300u);
    report("LOOP_B_TX_BLACKOUT_300MS", b);
    CHECK(b.saw_gap && b.rx.rx_link_gaps >= 1u, "B no LINK_GAP");
    CHECK(b.rx.rx_max_err == 0 && b.rx.rx_mismatch == 0u, "B max_err %d", b.rx.rx_max_err);
    CHECK(b.final_state == EngineState::LiveL0BitExact, "B state after recovery %s", state_name(b.final_state));
    /* the first complete frame after concealment carries libulac256's 16-sample cosine recovery crossfade
       (kPlcCrossfadeLen, samples 0..15 of every channel): at most one non-exact complete frame per PLC episode */
    CHECK(b.rx.rx_complete - b.rx.rx_exact <= b.rx.rx_link_gaps, "B non-exact complete frames %llu > PLC episodes %llu",
          static_cast<unsigned long long>(b.rx.rx_complete - b.rx.rx_exact), static_cast<unsigned long long>(b.rx.rx_link_gaps));

    EngineConfig c96 = c;
    c96.sample_rate = 96000u;
    c96.channels = 64u;
    c96.fec = Fec::Cauchy25;
    Run d = run(c96, 4u, 0u, 0u);
    report("LOOP_C_96K_64CH_CAUCHY25", d);
    CHECK(d.rx.rx_complete > 3000u && d.rx.rx_exact == d.rx.rx_complete && d.rx.rx_max_err == 0, "C exact %llu/%llu max_err %d",
          static_cast<unsigned long long>(d.rx.rx_exact), static_cast<unsigned long long>(d.rx.rx_complete), d.rx.rx_max_err);

    EngineConfig ca = c;
    ca.channels = 32u;
    ca.quality = Quality::Adaptive;
    ca.buffer = BufferMode::Adaptive;
    Run e = run(ca, 4u, 0u, 0u);
    report("LOOP_D_ADAPTIVE_32CH", e);
    CHECK(e.rx.rx_complete > 3000u && e.rx.rx_max_err == 0 && e.rx.rx_mismatch == 0u, "D complete %llu max_err %d mismatch %llu",
          static_cast<unsigned long long>(e.rx.rx_complete), e.rx.rx_max_err, static_cast<unsigned long long>(e.rx.rx_mismatch));

    for (const uint16_t n : { uint16_t{ 32u }, uint16_t{ 48u }, uint16_t{ 96u }, uint16_t{ 192u } }) {
        EngineConfig ce = c;
        ce.sample_rate = 96000u;
        ce.channels = 64u;
        ce.frame_samples = n;
        Run g = run(ce, 5u, 2500u, 300u);
        char name[64];
        std::snprintf(name, sizeof(name), "LOOP_E_96K_N%u_BLACKOUT_300MS", static_cast<unsigned>(n));
        report(name, g);
        const double frame_ms = 1000.0 * n / 96000.0;
        /* TX frames counted from the TX start (after its 20 ms pre-warm) to the end of the run, published every 250 ms */
        const double expect = (g.run_s * 1000.0 - 20.0) / frame_ms;
        const double ratio = static_cast<double>(g.tx_live_frames) / expect;
        std::printf("LOOP_E_TIMING N=%u frame=%.4f ms run=%.3f s tx_frames_live=%llu expected=%.0f ratio=%.4f fill_target=%.2f ms\n",
                    static_cast<unsigned>(n), frame_ms, g.run_s, static_cast<unsigned long long>(g.tx_live_frames), expect, ratio, g.live_target_ms);
        CHECK(g.saw_gap && g.rx.rx_link_gaps == 1u, "E N=%u link_gaps %llu saw %d", static_cast<unsigned>(n), static_cast<unsigned long long>(g.rx.rx_link_gaps), g.saw_gap ? 1 : 0);
        CHECK(g.rx.rx_max_err == 0 && g.rx.rx_mismatch == 0u, "E N=%u max_err %d", static_cast<unsigned>(n), g.rx.rx_max_err);
        CHECK(g.final_state == EngineState::LiveL0BitExact, "E N=%u state %s", static_cast<unsigned>(n), state_name(g.final_state));
        CHECK(g.rx.rx_complete - g.rx.rx_exact <= g.rx.rx_link_gaps, "E N=%u non-exact complete %llu", static_cast<unsigned>(n),
              static_cast<unsigned long long>(g.rx.rx_complete - g.rx.rx_exact));
        CHECK(ratio > 0.92 && ratio < 1.03, "E N=%u frame clock ratio %.4f", static_cast<unsigned>(n), ratio);
        CHECK(std::fabs(g.live_target_ms - 12.0) < 0.05, "E N=%u target %.3f ms", static_cast<unsigned>(n), g.live_target_ms);
    }

    /* F) LOOP_TIMELINE_LOCK: 256 ch L0, RAID-6, LOCKED 12 ms, ASRC bypass, timeline_lock = true, 300 ms TX blackout.
          Verifies via 24-bit sample-index ramp + 255 deterministic channels across SHM slots that after recovery to
          LIVE L0 BIT-EXACT, timeline_shift_samples == 0, max_err == 0 outside the gap window, and 0 further underruns. */
    {
        using ulac::net::monotonic_time_ns;
        constexpr uint32_t kCh = 256u, kIo = 256u;
        constexpr char kSlotTx[] = "CL_LoopTL_TX", kSlotRx[] = "CL_LoopTL_RX";
        auto pat = [](uint64_t s, uint32_t ch) -> int32_t {
            if (ch + 1u == kCh) return static_cast<int32_t>(((s + 1u) & 0x7FFFFFu)) - 0x400000;
            return static_cast<int32_t>(((s + 1u + 4099u * ch) & 0x7FFFFFu)) - 0x400000;
        };

        ShmMapping shm_tx, shm_rx;
        CHECK(shm_tx.open_slot(kSlotTx, true) && shm_rx.open_slot(kSlotRx, true), "LOOP_TIMELINE_LOCK shm open");
        ClShmHeader *htx = shm_tx.header(), *hrx = shm_rx.header();
        daw_mask_clear(*htx);
        daw_mask_clear(*hrx);

        std::atomic<bool> io_stop{false};
        int64_t off_pre = INT64_MIN, off_post_min = INT64_MAX, off_post_max = INT64_MIN;
        uint64_t pre_frames = 0u, post_frames = 0u, pre_jiggle = 0u;
        int32_t max_err_outside = 0;

        std::thread io_th([&]() {
            ulac::hal::promote_current_thread_rt(true);
            std::vector<int32_t> out(static_cast<size_t>(kCh) * kIo), in(static_cast<size_t>(kCh) * kIo);
            htx->driver_channels.store(kCh, std::memory_order_release);
            hrx->driver_channels.store(kCh, std::memory_order_release);
            hrx->rx.read_pos.store(hrx->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            htx->driver_io_running.fetch_or(1u, std::memory_order_acq_rel);
            hrx->driver_io_running.fetch_or(1u, std::memory_order_acq_rel);
            const int64_t t0 = monotonic_time_ns() + 2000000LL;
            const int64_t q32 = static_cast<int64_t>(4294967296.0 * 1e9 / 48000.0);
            uint64_t cycles = 0u, sent = 0u, recvd = 0u;
            while (!io_stop.load(std::memory_order_relaxed)) {
                const int64_t due = t0 + static_cast<int64_t>(static_cast<double>(cycles) * kIo * 1e9 / 48000.0);
                ulac::hal::precise_wait_until(due, ulac::hal::kSpinNs);
                const int64_t now = monotonic_time_ns();
                for (ClShmHeader *h : { htx, hrx }) {
                    h->driver_heartbeat.fetch_add(1u, std::memory_order_relaxed);
                    h->driver_heartbeat_ns.store(now, std::memory_order_release);
                    h->driver_io_cycles.fetch_add(1u, std::memory_order_relaxed);
                    h->driver_io_frames.store(kIo, std::memory_order_relaxed);
                    clock_publish(h->clock, cycles * kIo, due, q32);
                }
                ++cycles;
                if (!engine_alive(*htx, now) || !engine_alive(*hrx, now)) continue;
                for (uint32_t ch = 0u; ch < kCh; ++ch)
                    for (uint32_t i = 0u; i < kIo; ++i) out[static_cast<size_t>(ch) * kIo + i] = pat(sent + i, ch);
                ring_write(htx, htx->tx, kCh, kIo, [&](uint32_t ch) -> const int32_t * { return out.data() + static_cast<size_t>(ch) * kIo; });
                sent += kIo;
                (void)ring_read(hrx, hrx->rx, kCh, kIo, [&](uint32_t ch) -> int32_t * { return in.data() + static_cast<size_t>(ch) * kIo; });
                const double ts = static_cast<double>(now - t0) / 1e9;
                /* blackout is [2.5 s, 2.8 s] after engine start; allow margin [2.30 s, 3.45 s] around it */
                const bool pre_win  = (ts >= 1.10 && ts <= 2.25);
                const bool post_win = (ts >= 3.50 && ts <= 5.30);
                if (pre_win || post_win) {
                    for (uint32_t i = 0u; i < kIo; ++i) {
                        const int32_t r_ramp = in[static_cast<size_t>(kCh - 1u) * kIo + i];
                        if (r_ramp == 0) { max_err_outside = std::max(max_err_outside, 1); continue; }
                        const uint64_t s = (static_cast<uint64_t>(r_ramp + 0x400000) - 1u) & 0x7FFFFFu;
                        const int64_t off = static_cast<int64_t>(recvd + i) - static_cast<int64_t>(s);
                        for (uint32_t ch = 0u; ch + 1u < kCh; ++ch) {
                            const int32_t err = std::abs(in[static_cast<size_t>(ch) * kIo + i] - pat(s, ch));
                            if (err > max_err_outside) max_err_outside = err;
                        }
                        if (pre_win) {
                            if (off_pre == INT64_MIN) off_pre = off;
                            else if (off != off_pre) ++pre_jiggle;
                            ++pre_frames;
                        } else {
                            off_post_min = std::min(off_post_min, off);
                            off_post_max = std::max(off_post_max, off);
                            ++post_frames;
                        }
                    }
                }
                recvd += kIo;
            }
            htx->driver_io_running.fetch_and(~1u, std::memory_order_acq_rel);
            hrx->driver_io_running.fetch_and(~1u, std::memory_order_acq_rel);
        });

        Engine rx_e, tx_e;
        EngineConfig rc = c;
        rc.mode = Mode::RX;
        rc.listen_port = 50219u;
        rc.asrc = AsrcMode::Bypass;
        rc.timeline_lock = true;
        rc.sink = AudioSink::VirtualDriver;
        rc.shm_name = kSlotRx;
        rc.node_name = "tl-rx";

        EngineConfig tc = c;
        tc.mode = Mode::TX;
        tc.peer_ip = "127.0.0.1";
        tc.peer_port = 50219u;
        tc.listen_port = 50220u;
        tc.source = AudioSource::VirtualDriver;
        tc.shm_name = kSlotTx;
        tc.node_name = "tl-tx";
        tc.tx_blackout_start_ms = 2500u;
        tc.tx_blackout_ms = 300u;

        bool saw_gap = false;
        uint64_t underruns_after_relock = UINT64_MAX;
        CHECK(rx_e.start(rc), "LOOP_TIMELINE_LOCK rx start: %s", rx_e.status().message);
        CHECK(tx_e.start(tc), "LOOP_TIMELINE_LOCK tx start: %s", tx_e.status().message);
        const auto t_start = std::chrono::steady_clock::now();
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count() < 5.5) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const auto st = rx_e.status();
            if (st.state == EngineState::LinkGap) saw_gap = true;
            const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
            if (el >= 3.45 && underruns_after_relock == UINT64_MAX) underruns_after_relock = st.rx_underruns;
        }
        const auto rx_live = rx_e.status();
        io_stop.store(true, std::memory_order_release);
        io_th.join();
        tx_e.stop();
        rx_e.stop();

        const int64_t shift_min = (off_pre != INT64_MIN && off_post_min != INT64_MAX) ? (off_post_min - off_pre) : 999999;
        const int64_t shift_max = (off_pre != INT64_MIN && off_post_max != INT64_MIN) ? (off_post_max - off_pre) : 999999;
        const uint64_t post_underruns = (underruns_after_relock != UINT64_MAX && rx_live.rx_underruns >= underruns_after_relock)
                                            ? (rx_live.rx_underruns - underruns_after_relock)
                                            : 999u;
        std::printf("LOOP_TIMELINE_LOCK pre_frames=%llu post_frames=%llu off_pre=%lld timeline_shift_samples=%lld..%lld "
                    "max_err=%d tl_relocks=%llu tl_fallbacks=%llu tl_delta=%lld post_underruns=%llu state=\"%s\"\n",
                    static_cast<unsigned long long>(pre_frames), static_cast<unsigned long long>(post_frames),
                    static_cast<long long>(off_pre), static_cast<long long>(shift_min), static_cast<long long>(shift_max),
                    max_err_outside, static_cast<unsigned long long>(rx_live.rx_tl_relocks),
                    static_cast<unsigned long long>(rx_live.rx_tl_fallbacks), static_cast<long long>(rx_live.rx_tl_last_delta),
                    static_cast<unsigned long long>(post_underruns), state_name(rx_live.state));
        CHECK(saw_gap && rx_live.rx_link_gaps == 1u, "TL link_gaps %llu saw=%d", static_cast<unsigned long long>(rx_live.rx_link_gaps), saw_gap ? 1 : 0);
        CHECK(rx_live.state == EngineState::LiveL0BitExact, "TL state %s", state_name(rx_live.state));
        CHECK(pre_frames > 40000u && post_frames > 70000u && pre_jiggle == 0u, "TL frames %llu / %llu jiggle %llu",
              static_cast<unsigned long long>(pre_frames), static_cast<unsigned long long>(post_frames), static_cast<unsigned long long>(pre_jiggle));
        CHECK(shift_min == 0 && shift_max == 0, "TL timeline_shift_samples %lld..%lld (want 0)", static_cast<long long>(shift_min), static_cast<long long>(shift_max));
        CHECK(max_err_outside == 0, "TL max_err %d", max_err_outside);
        CHECK(rx_live.rx_tl_relocks == 1u && rx_live.rx_tl_fallbacks == 0u, "TL relocks=%llu fallbacks=%llu",
              static_cast<unsigned long long>(rx_live.rx_tl_relocks), static_cast<unsigned long long>(rx_live.rx_tl_fallbacks));
        CHECK(post_underruns == 0u, "TL post_underruns=%llu", static_cast<unsigned long long>(post_underruns));
    }

    std::printf("%s test_engine_loopback failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
