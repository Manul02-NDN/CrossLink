/*
 * test_clock_sync_0ppm — clock synchronisation on one machine (TX and RX on the same clock: the true rate offset is 0):
 *
 *   A) Duplex loopback, test generator, ASRC Auto PI-PLL, 64 ch: the PI-PLL integrator must settle to 0 ppm.
 *      Printed: the value at 10 s and the largest |ppm| from 10 s and from 14 s on; checked: |ppm| <= 0.5 from 14 s on.
 *      (Windows: before D18 the TX thread's late wake-ups in the timer's ~0.5 ms periods sent whole stretches of
 *      frames ~45 us late and the PLL read up to 11.6 ppm here; see kSendLeadNum in cl_engine.cpp.)
 *   B) Duplex loopback through the SHM bus v2 with a driver emulation thread on the same clock (as the HAL plug-in /
 *      ASIO bridge: whole IO buffers of 256 and 1024 samples, playing a ramp + per-channel offsets on 256 ch and
 *      recording what comes back), ASRC Bypass:
 *        - every received sample bit-exact (ramp continuity on all 256 channels), no SHM xruns, no RX underruns;
 *        - the RX playout fill does not creep (D17: +IO/2 ms over the first ~40 s): mean of the last 4 s minus mean
 *          of 5..9 s within +/-0.5 ms, max - min after 5 s <= 2 ms;
 *        - the ring servos stay at the clock rate: |TX servo| and |sink servo| <= 25 ppm after 5 s (D17: up to 100);
 *        - the low point of both rings sits at 2N .. 3N (1 .. 3.5 ms accepted).
 */
#include "cl_engine.hpp"
#include "crosslink/cl_shm_map.hpp"
#include "ulac_precise_timer.hpp"
#include "ulac_rt_thread.hpp"
#include "ulac_udp_engine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

using namespace crosslink;
using ulac::net::monotonic_time_ns;

namespace {
int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); ++fails; } } while (0)

struct Sample {
    double t, fill, pll, tx_servo, sink_servo, src_min, sink_min;
    uint64_t xruns, underruns;
};

std::vector<Sample> sample_run(Engine &e, double seconds) {
    std::vector<Sample> v;
    const auto t0 = std::chrono::steady_clock::now();
    for (int k = 1;; ++k) {
        std::this_thread::sleep_until(t0 + std::chrono::milliseconds(250 * k));
        const double t = 0.25 * k;
        const EngineStatus s = e.status();
        v.push_back({ t, s.fill_cur_ms, s.pll_ppm, s.tx_servo_ppm, s.rx_sink_servo_ppm, s.tx_src_fill_min_ms, s.rx_sink_fill_min_ms, s.xruns, s.rx_underruns });
        if (t >= seconds) break;
    }
    return v;
}

void part_a() {
    EngineConfig c;
    c.mode = Mode::Duplex;
    c.channels = 64u;
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50217u;
    c.listen_port = 50217u;
    c.source = AudioSource::TestGenerator;
    c.sink = AudioSink::None;
    c.asrc = AsrcMode::AutoPll;
    c.node_name = "sync-a";
    Engine e;
    if (!e.start(c)) { std::printf("FAIL A start: %s\n", e.status().message); ++fails; return; }
    const std::vector<Sample> v = sample_run(e, 18.0);
    e.stop();
    double at10 = 0.0, max10 = 0.0, max14 = 0.0, settled = -1.0; /* settled: start of the final run with |ppm| <= 0.5 */
    for (const Sample &s : v) {
        if (std::fabs(s.t - 10.0) < 0.01) at10 = s.pll;
        if (s.t >= 10.0) max10 = std::max(max10, std::fabs(s.pll));
        if (s.t >= 14.0) max14 = std::max(max14, std::fabs(s.pll));
    }
    for (size_t i = v.size(); i-- > 0;) {
        if (std::fabs(v[i].pll) > 0.5) break;
        settled = v[i].t;
    }
    std::printf("SYNC_A_DUPLEX_PLL pll_at_10s=%+.3f ppm max_abs_from_10s=%.3f ppm max_abs_from_14s=%.3f ppm within_0.5ppm_from=%.2f s samples=%zu\n",
                at10, max10, max14, settled, v.size());
    const double limit = 0.5;
    CHECK(max14 <= limit, "A |pll| %.3f ppm > %.1f after 14 s", max14, limit);
}

/* the driver side of the bus on the same clock: plays ramp + offsets, records and checks what comes back */
struct DriverEmu {
    std::atomic<bool> stop{ false };
    uint32_t io = 256u;
    uint64_t compared = 0u, errors = 0u, jumps = 0u;
    bool synced = false;
    double sync_s = 0.0, first_err_s = -1.0, last_err_s = -1.0; /* since the emulation started */
    uint64_t tx_xr_at_sync = 0u, rx_xr_at_sync = 0u, tx_xr_end = 0u, rx_xr_end = 0u;
    void run(ClShmHeader *h) {
        constexpr uint32_t kCh = 256u;
        std::vector<int32_t> buf(static_cast<size_t>(kCh) * io), in(static_cast<size_t>(kCh) * io);
        h->driver_channels.store(kCh, std::memory_order_release);
        h->rx.read_pos.store(h->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        h->driver_io_running.fetch_or(1u, std::memory_order_acq_rel);
        ulac::hal::promote_current_thread_rt(true);
        const int64_t t0 = monotonic_time_ns() + 2000000LL;
        uint64_t pos = 0u, sent = 0u, expect = 0u;
        for (uint32_t c = 0u; c < kCh; ++c)
            for (uint32_t i = 0u; i < io; ++i) buf[static_cast<size_t>(c) * io + i] = static_cast<int32_t>(((i + 1u + 4099u * c) & 0x7FFFFFu)) - 0x400000;
        for (uint64_t cyc = 0u; !stop.load(); ++cyc) {
            const int64_t due = t0 + static_cast<int64_t>(static_cast<double>(cyc) * io * 1e9 / 48000.0);
            ulac::hal::precise_wait_until(due, ulac::hal::kSpinNs);
            const int64_t now = monotonic_time_ns();
            h->driver_heartbeat.fetch_add(1u, std::memory_order_relaxed);
            h->driver_heartbeat_ns.store(now, std::memory_order_release);
            h->driver_io_cycles.fetch_add(1u, std::memory_order_relaxed);
            h->driver_io_frames.store(io, std::memory_order_relaxed);
            clock_publish(h->clock, pos, due, static_cast<int64_t>(4294967296.0 * 1e9 / 48000.0));
            pos += io;
            if (!engine_alive(*h, now)) { h->rx.read_pos.store(h->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release); continue; }
            /* play the buffer prepared during the previous cycle (a driver copies a ready buffer at its IO time) */
            ring_write(h, h->tx, kCh, io, [&](uint32_t c) -> const int32_t * { return buf.data() + static_cast<size_t>(c) * io; });
            sent += io;
            /* record */
            (void)ring_read(h, h->rx, kCh, io, [&](uint32_t c) -> int32_t * { return in.data() + static_cast<size_t>(c) * io; });
            /* next play buffer: channel c = (index + 1 + 4099 * c) mod 2^23 - 2^22 (never 0 on channel 1 inside a stream) */
            for (uint32_t c = 0u; c < kCh; ++c)
                for (uint32_t i = 0u; i < io; ++i)
                    buf[static_cast<size_t>(c) * io + i] = static_cast<int32_t>(((sent + i + 1u + 4099u * c) & 0x7FFFFFu)) - 0x400000;
            for (uint32_t i = 0u; i < io; ++i) {
                const int32_t r0 = in[i];
                if (!synced) {
                    if (r0 == 0) continue;
                    synced = true;
                    sync_s = static_cast<double>(now - t0) / 1e9;
                    tx_xr_at_sync = h->tx.underruns.load() + h->tx.overruns.load();
                    rx_xr_at_sync = h->rx.underruns.load() + h->rx.overruns.load();
                    expect = static_cast<uint64_t>(r0 + 0x400000) & 0x7FFFFFu;
                }
                const uint64_t s = static_cast<uint64_t>(r0 + 0x400000) & 0x7FFFFFu;
                bool bad = s != expect;
                if (bad) ++jumps;
                expect = (s + 1u) & 0x7FFFFFu;
                for (uint32_t c = 1u; c < kCh; ++c) {
                    const int32_t want = static_cast<int32_t>(((s + 4099u * c) & 0x7FFFFFu)) - 0x400000;
                    if (in[static_cast<size_t>(c) * io + i] != want) { ++errors; bad = true; }
                }
                if (bad) {
                    const double ts = static_cast<double>(now - t0) / 1e9;
                    if (first_err_s < 0.0) first_err_s = ts;
                    last_err_s = ts;
                }
                ++compared;
            }
        }
        tx_xr_end = h->tx.underruns.load() + h->tx.overruns.load();
        rx_xr_end = h->rx.underruns.load() + h->rx.overruns.load();
        h->driver_io_running.fetch_and(~1u, std::memory_order_acq_rel);
    }
};

void part_b(uint32_t io) {
    ShmMapping bus;
    if (!bus.open(nullptr, true)) { std::printf("FAIL B bus open\n"); ++fails; return; }
    ClShmHeader *h = bus.header();
    DriverEmu drv;
    drv.io = io;
    std::thread th([&]() { drv.run(h); });
    EngineConfig c;
    c.mode = Mode::Duplex;
    c.channels = 256u;
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50217u;
    c.listen_port = 50217u;
    c.source = AudioSource::VirtualDriver;
    c.sink = AudioSink::VirtualDriver;
    c.asrc = AsrcMode::Bypass;
    c.node_name = "sync-b";
    Engine e;
    if (!e.start(c)) { std::printf("FAIL B start: %s\n", e.status().message); ++fails; drv.stop = true; th.join(); return; }
    const std::vector<Sample> v = sample_run(e, 25.0);
    const EngineStatus last = e.status();
    drv.stop = true;
    th.join();
    /* bus xruns while audio flowed: from the first received sample to the moment the emulation stopped (the engine
       still runs then, so the end of the stream is not counted) */
    const uint64_t txu_live = drv.tx_xr_end - drv.tx_xr_at_sync, rxu_live = drv.rx_xr_end - drv.rx_xr_at_sync;
    e.stop();
    bus.close();
    double a = 0.0, b = 0.0, mn = 1e9, mx = -1e9, servo = 0.0, smin_lo = 1e9, smin_hi = 0.0, kmin_lo = 1e9, kmin_hi = 0.0;
    int na = 0, nb = 0;
    for (const Sample &s : v) {
        if (s.t < 5.0) continue;
        if (s.t < 9.0) { a += s.fill; ++na; }
        if (s.t > 21.0) { b += s.fill; ++nb; }
        mn = std::min(mn, s.fill);
        mx = std::max(mx, s.fill);
        servo = std::max({ servo, std::fabs(s.tx_servo), std::fabs(s.sink_servo) });
        smin_lo = std::min(smin_lo, s.src_min); smin_hi = std::max(smin_hi, s.src_min);
        kmin_lo = std::min(kmin_lo, s.sink_min); kmin_hi = std::max(kmin_hi, s.sink_min);
    }
    a /= std::max(na, 1);
    b /= std::max(nb, 1);
    std::printf("SYNC_B_SHM_CHAIN io=%u compared=%llu x 256 ch errors=%llu ramp_jumps=%llu shm_xruns_tx=%llu shm_xruns_rx=%llu rx_underruns=%llu "
                "fill_5_9s=%.3f ms fill_21_25s=%.3f ms creep=%+.3f ms fill_range=%.2f..%.2f ms max_abs_servo=%.2f ppm src_min=%.2f..%.2f ms "
                "sink_min=%.2f..%.2f ms trimmed=%llu align_skips=%llu late_sends=%llu first_audio=%.3f s first_error=%.3f s last_error=%.3f s\n",
                io, static_cast<unsigned long long>(drv.compared), static_cast<unsigned long long>(drv.errors), static_cast<unsigned long long>(drv.jumps),
                static_cast<unsigned long long>(txu_live), static_cast<unsigned long long>(rxu_live), static_cast<unsigned long long>(last.rx_underruns),
                a, b, b - a, mn, mx, servo, smin_lo, smin_hi, kmin_lo, kmin_hi, static_cast<unsigned long long>(last.tx_src_trimmed),
                static_cast<unsigned long long>(last.rx_sink_align_skips), static_cast<unsigned long long>(last.tx_late_sends), drv.sync_s, drv.first_err_s, drv.last_err_s);
    CHECK(drv.synced && drv.compared > 48000u * 20u, "B io=%u compared %llu", io, static_cast<unsigned long long>(drv.compared));
    CHECK(drv.errors == 0u && drv.jumps == 0u, "B io=%u errors %llu jumps %llu", io, static_cast<unsigned long long>(drv.errors), static_cast<unsigned long long>(drv.jumps));
    CHECK(txu_live == 0u && rxu_live == 0u && last.rx_underruns == 0u, "B io=%u xruns tx %llu rx %llu underruns %llu", io,
          static_cast<unsigned long long>(txu_live), static_cast<unsigned long long>(rxu_live), static_cast<unsigned long long>(last.rx_underruns));
    CHECK(std::fabs(b - a) <= 0.5, "B io=%u fill creep %+.3f ms", io, b - a);
    CHECK(mx - mn <= 2.0, "B io=%u fill range %.2f ms", io, mx - mn);
    CHECK(servo <= 25.0, "B io=%u servo %.2f ppm", io, servo);
    CHECK(smin_lo >= 1.0 && smin_hi <= 3.5 && kmin_lo >= 1.0 && kmin_hi <= 3.5, "B io=%u ring minima src %.2f..%.2f sink %.2f..%.2f ms", io, smin_lo, smin_hi, kmin_lo, kmin_hi);
}
} /* namespace */

int main() {
    part_a();
    part_b(256u);
    part_b(1024u);
    std::printf("%s test_clock_sync_0ppm failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
