/*
 * test_daw_direct_slot — the DAW direct slot of the SHM bus v2 (crosslink_node --shm-name CrossLink_DAW_Direct):
 *   1. slot names: "" -> system slot, "CrossLink_DAW_Direct" -> "/CrossLink_DAW_Direct" | "Local\CrossLink_DAW_Direct",
 *      invalid names refused (sanitize() falls back to the system slot)
 *   2. isolation: an engine on a named slot never touches the system slot (positions, heartbeat, pid)
 *   3. full chain, 256 ch L0, RAID-6, LOCKED 12 ms, ASRC bypass, UDP loopback: a DAW emulation plays and records
 *      through the named slot; the telemetry block (read like the DAW's Link Pill at 60 Hz) must show
 *      LIVE L0 BIT-EXACT, the wire rate, fill ~12 ms, flags TX|RX|MASK; then
 *   4. Silent-Skip: the DAW publishes daw_active_tx_mask = channels 1..16 only -> channels 17..256 arrive as digital
 *      zero, channels 1..16 stay bit-exact, the wire rate drops;
 *   5. a 300 ms TX blackout -> the telemetry shows LINK_GAP, link_gaps = 1, then LIVE L0 BIT-EXACT again with
 *      bit-exact audio after the gap.
 */
#include "cl_engine.hpp"
#include "crosslink/cl_shm_map.hpp"
#include "ulac_precise_timer.hpp"
#include "ulac_rt_thread.hpp"
#include "ulac_udp_engine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace crosslink;
using ulac::net::monotonic_time_ns;

namespace {
int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); ++fails; } } while (0)

constexpr uint32_t kCh = 256u;
constexpr uint32_t kIo = 256u;
constexpr char kSlot[] = "CL_DawDirect_Test";

int32_t pattern(uint64_t s, uint32_t c) { return static_cast<int32_t>(((s + 1u + 4099u * c) & 0x7FFFFFu)) - 0x400000; }

/* the DAW side: one IO callback per kIo samples on a monotonic clock, plays all 256 outputs, records all 256 inputs */
struct DawEmu {
    std::atomic<bool> stop{false};
    std::atomic<int64_t> mask_from_ns{0}; /* after this time channels >= 16 must arrive as zero */
    int64_t t0 = 0;
    uint64_t compared = 0u, errors_active = 0u, errors_skipped = 0u, skipped_checked = 0u, jumps = 0u, gap_samples = 0u;
    uint64_t exact_after_gap = 0u, concealed = 0u;
    bool synced = false, in_gap = false, had_gap = false;
    void run(ClShmHeader *h) {
        ulac::hal::promote_current_thread_rt(true);
        std::vector<int32_t> out(static_cast<size_t>(kCh) * kIo), in(static_cast<size_t>(kCh) * kIo);
        h->driver_channels.store(kCh, std::memory_order_release);
        h->rx.read_pos.store(h->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        h->driver_io_running.fetch_or(1u, std::memory_order_acq_rel);
        t0 = monotonic_time_ns() + 2000000LL;
        uint64_t cycles = 0u, sent = 0u, expect = 0u;
        while (!stop.load(std::memory_order_relaxed)) {
            const int64_t due = t0 + static_cast<int64_t>(static_cast<double>(cycles) * kIo * 1e9 / 48000.0);
            ulac::hal::precise_wait_until(due, ulac::hal::kSpinNs);
            const int64_t now = monotonic_time_ns();
            h->driver_heartbeat.fetch_add(1u, std::memory_order_relaxed);
            h->driver_heartbeat_ns.store(now, std::memory_order_release);
            h->driver_io_cycles.fetch_add(1u, std::memory_order_relaxed);
            h->driver_io_frames.store(kIo, std::memory_order_relaxed);
            clock_publish(h->clock, cycles * kIo, due, static_cast<int64_t>(4294967296.0 * 1e9 / 48000.0));
            ++cycles;
            if (!engine_alive(*h, now)) continue;
            for (uint32_t c = 0u; c < kCh; ++c)
                for (uint32_t i = 0u; i < kIo; ++i) out[static_cast<size_t>(c) * kIo + i] = pattern(sent + i, c);
            ring_write(h, h->tx, kCh, kIo, [&](uint32_t c) -> const int32_t * { return out.data() + static_cast<size_t>(c) * kIo; });
            sent += kIo;
            (void)ring_read(h, h->rx, kCh, kIo, [&](uint32_t c) -> int32_t * { return in.data() + static_cast<size_t>(c) * kIo; });
            const int64_t mf = mask_from_ns.load(std::memory_order_relaxed);
            const bool check_skip = mf != 0 && now >= mf;
            for (uint32_t i = 0u; i < kIo; ++i) {
                const int32_t r0 = in[i];
                if (r0 == 0) {
                    bool silent = true;
                    for (uint32_t c = 1u; c < 16u && silent; ++c) silent = in[static_cast<size_t>(c) * kIo + i] == 0;
                    if (synced && silent) {
                        ++gap_samples;
                        if (!in_gap) { in_gap = true; had_gap = true; }
                    }
                    continue;
                }
                const uint64_t s = (static_cast<uint64_t>(r0 + 0x400000) - 1u) & 0x7FFFFFu;
                /* the blackout starts 11 s after the engine: around it the receiver conceals (PLC) before it declares
                   LINK_GAP, so frames in [10.9, 11.9] s are concealment, counted apart from errors */
                const double ts = static_cast<double>(now - t0) / 1e9;
                const bool gap_window = ts >= 10.9 && ts <= 11.9;
                if (synced && !in_gap && s != expect) { if (gap_window) ++concealed; else ++jumps; }
                synced = true;
                in_gap = false;
                expect = (s + 1u) & 0x7FFFFFu;
                bool bad = false;
                for (uint32_t c = 1u; c < 16u; ++c)
                    if (in[static_cast<size_t>(c) * kIo + i] != pattern(s, c)) { bad = true; }
                if (bad) { if (gap_window) ++concealed; else ++errors_active; }
                if (check_skip) {
                    ++skipped_checked;
                    for (uint32_t c = 16u; c < kCh; ++c)
                        if (in[static_cast<size_t>(c) * kIo + i] != 0) { ++errors_skipped; bad = true; }
                } else {
                    for (uint32_t c = 16u; c < kCh; ++c) {
                        const int32_t v = in[static_cast<size_t>(c) * kIo + i];
                        if (v != pattern(s, c) && v != 0) { if (gap_window) ++concealed; else ++errors_active; bad = true; break; }
                    }
                }
                ++compared;
                if (had_gap && !bad) ++exact_after_gap;
            }
        }
        h->driver_io_running.fetch_and(~1u, std::memory_order_acq_rel);
    }
};

void part_names() {
    char nm[64];
    CHECK(shm_platform_name(nullptr, nm, sizeof(nm)), "null name");
#if defined(_WIN32)
    CHECK(std::strcmp(nm, CL_SHM_NAME_WIN32) == 0, "system slot %s", nm);
    CHECK(shm_platform_name(CL_SHM_DAW_DIRECT, nm, sizeof(nm)) && std::strcmp(nm, "Local\\CrossLink_DAW_Direct") == 0, "daw slot %s", nm);
#else
    CHECK(std::strcmp(nm, CL_SHM_NAME_POSIX) == 0, "system slot %s", nm);
    CHECK(shm_platform_name(CL_SHM_DAW_DIRECT, nm, sizeof(nm)) && std::strcmp(nm, "/CrossLink_DAW_Direct") == 0, "daw slot %s", nm);
#endif
    CHECK(!shm_platform_name("bad/name", nm, sizeof(nm)) && !shm_platform_name("a b", nm, sizeof(nm)) &&
          !shm_platform_name("0123456789012345678901234567890", nm, sizeof(nm)), "invalid names must be refused");
    EngineConfig c;
    c.shm_name = "../../etc";
    CHECK(sanitize(c) >= 1 && c.shm_name.empty(), "sanitize must drop an invalid slot name");
    c.shm_name = CL_SHM_DAW_DIRECT;
    (void)sanitize(c);
    CHECK(c.shm_name == CL_SHM_DAW_DIRECT, "sanitize keeps a valid slot name");
    std::printf("DAW_SLOT_NAMES system=%s daw=%s invalid_refused=1 header_bytes=%u telemetry_at=%u mask_at=%u\n",
#if defined(_WIN32)
                CL_SHM_NAME_WIN32, "Local\\CrossLink_DAW_Direct",
#else
                CL_SHM_NAME_POSIX, "/CrossLink_DAW_Direct",
#endif
                static_cast<unsigned>(sizeof(ClShmHeader)), static_cast<unsigned>(offsetof(ClShmHeader, telem_seq)),
                static_cast<unsigned>(offsetof(ClShmHeader, daw_active_tx_mask)));
}

void part_chain() {
    ShmMapping sys;
    const bool sys_ok = sys.open_slot(nullptr, true);
    CHECK(sys_ok, "system slot open");
    uint64_t sys_tx_w = 0u, sys_tx_r = 0u, sys_rx_w = 0u;
    int64_t sys_hb = 0;
    if (sys_ok) {
        sys_tx_w = sys.header()->tx.write_pos.load(); sys_tx_r = sys.header()->tx.read_pos.load();
        sys_rx_w = sys.header()->rx.write_pos.load(); sys_hb = sys.header()->engine_heartbeat_ns.load();
    }
    ShmMapping daw; /* the DAW's mapping (audio + UI) */
    if (!daw.open_slot(kSlot, true)) { std::printf("FAIL slot open\n"); ++fails; return; }
    ClShmHeader *h = daw.header();
    daw_mask_clear(*h);
    DawEmu emu;
    std::thread th([&]() { emu.run(h); });

    EngineConfig c;
    c.mode = Mode::Duplex;
    c.channels = 256u;
    c.quality = Quality::L0;
    c.fec = Fec::Raid6;
    c.buffer = BufferMode::Locked;
    c.buffer_ms = 12.0;
    c.asrc = AsrcMode::Bypass;
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50218u;
    c.listen_port = 50218u;
    c.source = AudioSource::VirtualDriver;
    c.sink = AudioSink::VirtualDriver;
    c.shm_name = kSlot;
    c.node_name = "daw-slot-test";
    c.tx_blackout_start_ms = 11000u; /* 300 ms LINK_GAP at t = 11 s */
    c.tx_blackout_ms = 300u;
    Engine e;
    if (!e.start(c)) { std::printf("FAIL engine start: %s\n", e.status().message); ++fails; emu.stop = true; th.join(); return; }

    /* the Link Pill: 60 reads per second from the header only */
    const int64_t t_start = monotonic_time_ns();
    uint64_t reads = 0u, offline_reads = 0u;
    bool seen_exact_before = false, seen_gap = false, seen_exact_after = false;
    double mbps_all = 0.0, mbps_masked = 0.0, fill_at_6s = 0.0;
    uint32_t flags = 0u, gaps_end = 0u, peers = 0u;
    bool mask_sent = false;
    int64_t max_read_ns = 0;
    for (;;) {
        const int64_t now = monotonic_time_ns();
        const double t = static_cast<double>(now - t_start) / 1e9;
        if (t > 16.0) break;
        LinkTelemetry v;
        const int64_t r0 = monotonic_time_ns();
        const bool ok = telemetry_read(*h, now, v);
        max_read_ns = std::max(max_read_ns, monotonic_time_ns() - r0);
        ++reads;
        if (!ok) ++offline_reads;
        if (ok) {
            flags = v.flags;
            peers = std::max(peers, v.peer_count);
            if (t > 4.0 && t < 5.0 && v.engine_state == CL_LINK_LIVE_L0_EXACT) { seen_exact_before = true; mbps_all = std::max(mbps_all, v.wire_mbps); }
            if (t > 5.9 && t < 6.1) fill_at_6s = v.fill_ms;
            if (t > 9.0 && t < 10.5) mbps_masked = std::max(mbps_masked, v.wire_mbps);
            if (v.engine_state == CL_LINK_GAP) seen_gap = true;
            if (seen_gap && t > 14.0 && v.engine_state == CL_LINK_LIVE_L0_EXACT) seen_exact_after = true;
            gaps_end = v.link_gaps;
        }
        if (!mask_sent && t > 6.5) {
            uint64_t m[4] = { 0xFFFFull, 0u, 0u, 0u }; /* DAW outputs 1..16 assigned and not muted */
            daw_mask_publish(*h, m);
            emu.mask_from_ns.store(now + 500000000LL); /* 0.5 s for the masked frames to cross the 12 ms buffer */
            mask_sent = true;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(16667));
    }
    const EngineStatus st = e.status();
    emu.stop = true;
    th.join();
    e.stop();
    daw.close();
    daw.unlink();

    std::printf("DAW_SLOT_CHAIN slot=%s compared=%llu x 256 ch errors_active=%llu errors_skipped=%llu skipped_frames_checked=%llu ramp_jumps=%llu "
                "gap_samples=%llu concealed_in_gap_window=%llu plc_frames=%llu exact_after_gap=%llu rx_underruns=%llu bus=%s\n",
                kSlot, static_cast<unsigned long long>(emu.compared), static_cast<unsigned long long>(emu.errors_active),
                static_cast<unsigned long long>(emu.errors_skipped), static_cast<unsigned long long>(emu.skipped_checked),
                static_cast<unsigned long long>(emu.jumps), static_cast<unsigned long long>(emu.gap_samples),
                static_cast<unsigned long long>(emu.concealed), static_cast<unsigned long long>(st.rx_plc_frames), static_cast<unsigned long long>(emu.exact_after_gap), static_cast<unsigned long long>(st.rx_underruns), st.bus_name);
    std::printf("DAW_SLOT_TELEMETRY reads=%llu (60/s) offline_reads=%llu max_read=%.2f us flags=0x%x live_l0_exact_before=%d wire_all_256=%.2f Mbps "
                "wire_masked_16=%.2f Mbps fill_6s=%.3f ms link_gap_seen=%d link_gaps=%u live_l0_exact_after=%d peers=%u\n",
                static_cast<unsigned long long>(reads), static_cast<unsigned long long>(offline_reads), static_cast<double>(max_read_ns) / 1e3, flags,
                seen_exact_before ? 1 : 0, mbps_all, mbps_masked, fill_at_6s, seen_gap ? 1 : 0, gaps_end, seen_exact_after ? 1 : 0, peers);
    CHECK(emu.compared > 48000u * 10u, "compared %llu", static_cast<unsigned long long>(emu.compared));
    CHECK(emu.errors_active == 0u && emu.jumps == 0u, "active channels errors %llu jumps %llu", static_cast<unsigned long long>(emu.errors_active),
          static_cast<unsigned long long>(emu.jumps));
    CHECK(emu.skipped_checked > 48000u * 4u && emu.errors_skipped == 0u, "Silent-Skip: checked %llu, non-zero %llu",
          static_cast<unsigned long long>(emu.skipped_checked), static_cast<unsigned long long>(emu.errors_skipped));
    CHECK(emu.had_gap && emu.exact_after_gap > 48000u * 2u, "bit-exact after the gap: %llu", static_cast<unsigned long long>(emu.exact_after_gap));
    CHECK(seen_exact_before && seen_gap && seen_exact_after && gaps_end == 1u, "telemetry states before %d gap %d after %d gaps %u",
          seen_exact_before ? 1 : 0, seen_gap ? 1 : 0, seen_exact_after ? 1 : 0, gaps_end);
    CHECK(flags == (CL_TELEM_TX | CL_TELEM_RX | CL_TELEM_MASK_APPLIED), "flags 0x%x", flags);
    CHECK(fill_at_6s > 9.0 && fill_at_6s < 15.0, "fill %.3f ms", fill_at_6s);
    CHECK(mbps_all > 50.0 && mbps_masked > 0.0 && mbps_masked < mbps_all * 0.5, "wire all %.2f masked %.2f Mbps", mbps_all, mbps_masked);
    CHECK(offline_reads < 40u, "offline reads %llu", static_cast<unsigned long long>(offline_reads));
    CHECK(std::strcmp(st.bus_name, kSlot) == 0, "bus name %s", st.bus_name);

    if (sys_ok) {
        ClShmHeader *s = sys.header();
        const bool untouched = s->tx.write_pos.load() == sys_tx_w && s->tx.read_pos.load() == sys_tx_r && s->rx.write_pos.load() == sys_rx_w &&
                               s->engine_heartbeat_ns.load() == sys_hb;
        std::printf("DAW_SLOT_ISOLATION system_slot_untouched=%d\n", untouched ? 1 : 0);
        CHECK(untouched, "the engine on a named slot changed the system slot");
        sys.close();
    }
}
} /* namespace */

int main() {
    part_names();
    part_chain();
    std::printf("%s test_daw_direct_slot failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
