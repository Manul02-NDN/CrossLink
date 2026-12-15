/*
 * cl_shm_host — test tool that plays the driver side of the CrossLink SHM bus v2 (as the macOS HAL plug-in or the
 * ASIO bridge do), so the live two-machine test runs through the real bus without installing a driver:
 *
 *   --role out   "an application plays into CrossLink Multitrack": every IO cycle writes B frames of
 *                StudioHarmonicMix (channels 1..255) plus a sample-index ramp (channel 256) into the tx ring.
 *   --role in    "an application records from CrossLink Multitrack": every IO cycle reads B frames from the rx ring,
 *                locks onto the ramp and compares channels 1..255 sample by sample with the reference.
 *   --role duplex both in one IO cycle on one clock (a DAW that plays and records through the driver at once).
 *
 * Usage: cl_shm_host --role out|in|duplex [--buffer B (32..2048, default 256)] [--seconds S (default 30)] [--log-ms 1000]
 * Output: one CL_SHM_HOST line per log period and a CL_SHM_HOST_FINAL line; exit code 0 = no error (in: max_err 0
 * no ramp discontinuity and no rx underrun while audio flowed; out: no tx overrun after the engine started reading).
 * Gaps (stream stopped: ramp and all channels 0) are counted apart from errors.
 */
#include "crosslink/cl_shm_map.hpp"
#include "test_signals.hpp"
#include "ulac_precise_timer.hpp"
#include "ulac_rt_thread.hpp"
#include "ulac_udp_engine.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace crosslink;
using ulac::net::monotonic_time_ns;

namespace {
constexpr uint32_t F = 48u;
constexpr uint32_t kCh = 256u;
std::atomic<bool> g_stop{ false };
void on_sig(int) { g_stop.store(true); }
}

int main(int argc, char **argv) {
    bool out = true, in = false;
    long B = 256;
    double seconds = 30.0;
    int log_ms = 1000;
    for (int i = 1; i < argc; ++i) {
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
        if (std::strcmp(argv[i], "--role") == 0) {
            const char *r = next();
            out = std::strcmp(r, "in") != 0;
            in = std::strcmp(r, "out") != 0;
        }
        else if (std::strcmp(argv[i], "--buffer") == 0) B = std::max(32L, std::min(2048L, std::atol(next())));
        else if (std::strcmp(argv[i], "--seconds") == 0) seconds = std::atof(next());
        else if (std::strcmp(argv[i], "--log-ms") == 0) log_ms = std::max(100, std::atoi(next()));
        else { std::printf("usage: cl_shm_host --role out|in|duplex [--buffer B] [--seconds S] [--log-ms MS]\n"); return 2; }
    }
    const char *role = out && in ? "duplex" : (out ? "out" : "in");
    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);

    std::vector<std::vector<int32_t>> loop;
    for (uint32_t f = 0u; f < 9600u / F; ++f) loop.push_back(ulac::test::generate_signal(ulac::test::SignalType::StudioHarmonicMix, kCh, F, 24u, f));
    std::vector<int32_t> buf(static_cast<size_t>(kCh) * static_cast<size_t>(B));

    ShmMapping bus;
    if (!bus.open(nullptr, true)) { std::printf("CL_SHM_HOST error: bus open failed\n"); return 2; }
    ClShmHeader *h = bus.header();
    const uint32_t bit = 1u; /* multitrack IO */
    h->driver_channels.store(kCh, std::memory_order_release);
    if (in) h->rx.read_pos.store(h->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
    h->driver_io_running.fetch_or(bit, std::memory_order_acq_rel);
    ulac::hal::promote_current_thread_rt(true);

    const uint32_t rate = 48000u;
    const int64_t t0 = monotonic_time_ns() + 2000000LL;
    const int64_t t_end = t0 + static_cast<int64_t>(seconds * 1e9);
    uint64_t pos = 0u, cycles = 0u, sent = 0u;
    bool synced = false, engine_seen = false;
    uint64_t compared = 0u, mism_samples = 0u, first_audio_cycle = 0u, late_cycles = 0u;
    int32_t max_err = 0;
    uint64_t rxu0 = 0u, txo0 = 0u, rxu_last_audio = 0u;
    uint64_t gap_samples = 0u, gaps = 0u, ramp_jumps = 0u, prev_s = 0u;
    bool in_gap = false, have_prev = false;
    uint64_t first_index = 0u; /* sender's sample index of the first sample received (0 = nothing lost at the start) */
    uint64_t last_err_cycle = 0u, clean_since = 0u; /* last cycle with an error / exact frames compared after it */
    int64_t worst_late_ns = 0, next_log = t0 + static_cast<int64_t>(log_ms) * 1000000LL;
    const uint64_t txo_start = h->tx.overruns.load(), rxu_start = h->rx.underruns.load();

    while (!g_stop.load()) {
        const int64_t due = t0 + static_cast<int64_t>(static_cast<double>(cycles) * static_cast<double>(B) * 1e9 / rate);
        if (due >= t_end) break;
        ulac::hal::precise_wait_until(due, ulac::hal::kSpinNs);
        const int64_t now = monotonic_time_ns();
        if (now - due > 2000000LL) ++late_cycles;
        worst_late_ns = std::max(worst_late_ns, now - due);
        h->driver_heartbeat.fetch_add(1u, std::memory_order_relaxed);
        h->driver_heartbeat_ns.store(now, std::memory_order_release);
        h->driver_io_cycles.fetch_add(1u, std::memory_order_relaxed);
        h->driver_io_frames.store(static_cast<uint32_t>(B), std::memory_order_relaxed);
        clock_publish(h->clock, pos, due, static_cast<int64_t>(4294967296.0 * 1e9 / rate));
        const bool engine = engine_alive(*h, now);
        if (engine && !engine_seen) { engine_seen = true; txo0 = h->tx.overruns.load(); }

        if (out) {
            if (engine) {
                for (long i = 0; i < B; ++i) {
                    const uint64_t sa = sent + static_cast<uint64_t>(i);
                    const std::vector<int32_t> &L = loop[(sa / F) % loop.size()];
                    const uint32_t k = static_cast<uint32_t>(sa % F);
                    for (uint32_t c = 0u; c < 255u; ++c) buf[static_cast<size_t>(c) * B + i] = L[static_cast<size_t>(c) * F + k];
                    buf[static_cast<size_t>(255u) * B + i] = static_cast<int32_t>(sa & 0x7FFFFFu) - 0x400000;
                }
                ring_write(h, h->tx, kCh, static_cast<uint32_t>(B), [&](uint32_t c) -> const int32_t * { return buf.data() + static_cast<size_t>(c) * B; });
                sent += static_cast<uint64_t>(B);
            }
        }
        if (in && engine) {
            (void)ring_read(h, h->rx, kCh, static_cast<uint32_t>(B), [&](uint32_t c) -> int32_t * { return buf.data() + static_cast<size_t>(c) * B; });
            const int32_t *ramp = buf.data() + static_cast<size_t>(255u) * B;
            bool audio_in_cycle = false;
            for (long i = 0; i < B; ++i) {
                const int32_t r = ramp[i];
                if (!synced) {
                    if (r == 0) continue;
                    synced = true;
                    first_audio_cycle = cycles;
                    first_index = static_cast<uint64_t>(r + 0x400000) & 0x7FFFFFu;
                    rxu0 = h->rx.underruns.load();
                }
                /* the ramp channel is never 0 inside a stream except once per 2^23 samples: a 0 sample on the ramp with
                   all other channels silent is a gap (stream stopped / not yet resumed), reported apart from errors */
                if (r == 0) {
                    bool silent = true;
                    for (uint32_t c = 0u; c < 255u && silent; ++c) silent = buf[static_cast<size_t>(c) * B + i] == 0;
                    if (silent) {
                        ++gap_samples;
                        if (!in_gap) { in_gap = true; ++gaps; }
                        continue;
                    }
                }
                const uint64_t s = static_cast<uint64_t>(r + 0x400000) & 0x7FFFFFu;
                bool err_frame = false;
                const bool jump = have_prev && !in_gap && s != ((prev_s + 1u) & 0x7FFFFFu);
                if (jump) ++ramp_jumps;
                in_gap = false;
                have_prev = true;
                prev_s = s;
                audio_in_cycle = true;
                const std::vector<int32_t> &R = loop[(s / F) % loop.size()];
                const uint32_t k = static_cast<uint32_t>(s % F);
                for (uint32_t c = 0u; c < 255u; ++c) {
                    const int32_t e = std::abs(buf[static_cast<size_t>(c) * B + i] - R[static_cast<size_t>(c) * F + k]);
                    if (e != 0) { ++mism_samples; err_frame = true; }
                    max_err = std::max(max_err, e);
                }
                ++compared;
                if (err_frame || jump) { last_err_cycle = cycles; clean_since = 0u; } else ++clean_since;
            }
            if (audio_in_cycle) rxu_last_audio = h->rx.underruns.load();
        } else if (in) {
            h->rx.read_pos.store(h->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        }
        pos += static_cast<uint64_t>(B);
        ++cycles;
        if (now >= next_log) {
            next_log += static_cast<int64_t>(log_ms) * 1000000LL;
            std::printf("CL_SHM_HOST role=%s t=%.1f s cycles=%llu engine=%d %s=%llu max_err=%d mismatched_samples=%llu rx_underruns=%llu tx_overruns=%llu "
                        "late_cycles=%llu worst_late=%.3f ms\n",
                        role, static_cast<double>(now - t0) / 1e9, static_cast<unsigned long long>(cycles), engine ? 1 : 0,
                        in ? "compared_frames" : "sent_frames", static_cast<unsigned long long>(in ? compared : sent), max_err,
                        static_cast<unsigned long long>(mism_samples), static_cast<unsigned long long>(h->rx.underruns.load() - rxu_start),
                        static_cast<unsigned long long>(h->tx.overruns.load() - txo_start), static_cast<unsigned long long>(late_cycles),
                        static_cast<double>(worst_late_ns) / 1e6);
            std::fflush(stdout);
        }
    }
    h->driver_io_running.fetch_and(~bit, std::memory_order_acq_rel);
    /* underruns while audio flowed (those after the last audio cycle belong to the end of the stream) */
    const uint64_t rxu = synced && rxu_last_audio >= rxu0 ? rxu_last_audio - rxu0 : 0u;
    const uint64_t txo = engine_seen ? h->tx.overruns.load() - txo0 : 0u;
    const bool ok_out = engine_seen && txo == 0u, ok_in = synced && max_err == 0 && rxu == 0u && ramp_jumps == 0u;
    const bool ok = (!out || ok_out) && (!in || ok_in);
    std::printf("CL_SHM_HOST_FINAL role=%s buffer=%ld cycles=%llu sent_frames=%llu compared_frames=%llu first_audio_at=%.1f ms max_err=%d mismatched_samples=%llu "
                "rx_underruns_while_audio=%llu ramp_jumps=%llu gaps=%llu gap_samples=%llu tx_overruns_after_engine=%llu late_cycles=%llu worst_late=%.3f ms last_error_at=%.3f s exact_frames_after_last_error=%llu first_index=%llu last_index=%llu result=%s\n",
                role, B, static_cast<unsigned long long>(cycles), static_cast<unsigned long long>(sent),
                static_cast<unsigned long long>(compared), static_cast<double>(first_audio_cycle) * static_cast<double>(B) / 48.0, max_err,
                static_cast<unsigned long long>(mism_samples), static_cast<unsigned long long>(rxu), static_cast<unsigned long long>(ramp_jumps),
                static_cast<unsigned long long>(gaps), static_cast<unsigned long long>(gap_samples), static_cast<unsigned long long>(txo),
                static_cast<unsigned long long>(late_cycles), static_cast<double>(worst_late_ns) / 1e6,
                static_cast<double>(last_err_cycle) * static_cast<double>(B) / 48000.0, static_cast<unsigned long long>(clean_since),
                static_cast<unsigned long long>(first_index), static_cast<unsigned long long>(prev_s), ok ? "PASS" : "FAIL");
    bus.close();
    return ok ? 0 : 1;
}
