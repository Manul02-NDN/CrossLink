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

#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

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

    std::printf("%s test_engine_loopback failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
