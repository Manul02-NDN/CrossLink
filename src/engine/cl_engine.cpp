/*
 * CrossLinkEngine v1.1.0-ulac implementation (powered by libulac256 v1.9.0-unified).
 *
 * Key v1.1.0-ulac architectural upgrades:
 *   1. Zero-RT-Allocation Guarantee (0 heap allocations in tx_main / rx_main / audio callbacks).
 *   2. Zero-XRUN WASAPI Exclusive Startup (deferred hardware DMA start after LocalRing pre-fill).
 *   3. Unified 3-Slot SHM Bus v2.1:
 *        - Slot 1: CrossLink_Virtual_System (SPSC 256x256 Int32LSB for CrossLinkAsioV2 / CoreAudio HAL)
 *        - Slot 2: CrossLink_DAW_Direct     (SPSC 256x256 Int32LSB direct BroadcastDAW slot, parallel with Slot 1)
 *        - Slot 3: CrossLink_Broadcast_Tap  (SPMC lock-free 256-ch Int32LSB tap for obs-lanvid & Monitor, 0 steal)
 *        + Dormant LegacyBusMirror (CrossLinkAudioBus_v1 64-ch float32 AVX2 mirror, 0% CPU when idle).
 *   4. Direct Stagebox Peer Mode (accepts ChronoOS ULAC-256 Container v3 without blocking on CLNK SESSION).
 *   5. Canonical Network MIDI2 (ulac/ulac_midi.h: 'L','V' 0x8 + 'C','L' 0x5, 16-event redundancy, HMAC-64).
 */
#include "cl_engine.hpp"

#include "cl_audio_io.hpp"
#include "cl_net_util.hpp"
#include "cl_protocol.hpp"
#include "cl_testgen.hpp"
#include "crosslink/cl_shm_map.hpp"
#include "lanvid/lv_diag_flight_recorder.h"

#include "ulac/ulac.h"
#include "ulac/ulac_midi.h"
#include "ulac_abr.hpp"
#include "ulac_fec.hpp"
#include "ulac_packet.hpp"
#include "ulac_playout.hpp"
#include "ulac_precise_timer.hpp"
#include "ulac_proc_stats.hpp"
#include "ulac_rt_thread.hpp"
#include "ulac_rx_matrix.hpp"
#include "ulac_time_math.hpp"
#include "ulac_udp_engine.hpp"
#include "ulac_worker_pool.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
#include <type_traits>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#endif

namespace crosslink {

using namespace ulac::transport;
using ulac::net::RxDatagram;
using ulac::net::TxIov;
using ulac::net::UdpDest;
using ulac::net::UdpEndpoint;
using ulac::net::UdpEngine;
using ulac::net::UdpEngineConfig;
using ulac::net::monotonic_time_ns;
using ulac::sync::AbrController;
using ulac::sync::AbrDecision;
using ulac::sync::ChronoFeedback;
using ulac::sync::PlayoutBuffer;

const char *state_name(EngineState s) {
    switch (s) {
    case EngineState::Idle: return "IDLE";
    case EngineState::Starting: return "STARTING";
    case EngineState::WaitingForStream: return "WAITING FOR STREAM";
    case EngineState::Calibrating: return "CALIBRATING";
    case EngineState::LiveL0BitExact: return "LIVE L0 BIT-EXACT";
    case EngineState::Live: return "LIVE";
    case EngineState::FecHealing: return "FEC HEALING";
    case EngineState::Concealing: return "PLC CONCEALING";
    case EngineState::LinkGap: return "LINK_GAP \xE2\x80\x94 WAITING";
    case EngineState::Error: return "ERROR";
    }
    return "?";
}

int sanitize(EngineConfig &c) {
    int n = 0;
    auto fix = [&n](auto &v, auto lo, auto hi) {
        using T = std::remove_reference_t<decltype(v)>;
        const T a = static_cast<T>(lo), b = static_cast<T>(hi);
        if (v < a) { v = a; ++n; }
        if (v > b) { v = b; ++n; }
    };
    fix(c.channels, 2, 256);
    if (c.sample_rate != 48000u && c.sample_rate != 96000u) { c.sample_rate = 48000u; ++n; }
    if (c.bit_depth != 16u && c.bit_depth != 24u) { c.bit_depth = 24u; ++n; }
    if (static_cast<uint8_t>(c.quality) > 4u) { c.quality = Quality::L0; ++n; }
    if (static_cast<uint8_t>(c.transport) > 2u) { c.transport = Transport::Eth1472; ++n; }
    if (static_cast<uint8_t>(c.fec) > 5u) { c.fec = Fec::Raid6; ++n; }
    if (!(c.buffer_ms >= 2.0)) { c.buffer_ms = 2.0; ++n; }
    if (c.buffer_ms > 20.0) { c.buffer_ms = 20.0; ++n; }
    fix(c.tx_threads, 1, 4);
    fix(c.rx_threads, 1, 4);
    fix(c.av_delay_ms, 0, 500);
    fix(c.physical_channels, 1, 256);
    if (c.peer_port == 0u) { c.peer_port = 50210u; ++n; }
    if (c.listen_port == 0u) { c.listen_port = 50210u; ++n; }
    if (c.frame_samples != 0u && c.frame_samples != 24u && c.frame_samples != 32u &&
        c.frame_samples != 48u && c.frame_samples != 96u && c.frame_samples != 192u) {
        c.frame_samples = 0u; ++n;
    }
    if (c.prewarm_ms > 1000u) { c.prewarm_ms = 1000u; ++n; }
    if (c.cspl2_port == 0u) { c.cspl2_port = CHRONO_PORT_MANIFEST; ++n; }
    if (c.midi_port == 0u) { c.midi_port = ULAC_MIDI_DEFAULT_PORT; ++n; }
    if (static_cast<uint8_t>(c.midi_mode) > 1u) { c.midi_mode = MidiBridgeMode::Direct; ++n; }
    if (c.iem_bus > 16u) { c.iem_bus = 0u; ++n; }
    if (c.iem_port == 0u) { c.iem_port = CHRONO_PORT_ULAC_IEM; ++n; }
    fix(c.daw_return_ch_l, 0, 255);
    fix(c.daw_return_ch_r, 0, 255);
    {
        char nm[64];
        if (!c.shm_name.empty() && !shm_platform_name(c.shm_name.c_str(), nm, sizeof(nm))) { c.shm_name.clear(); ++n; }
    }
    return n;
}

namespace {

constexpr int64_t kGapNs = 25000000;
#if defined(_WIN32)
constexpr int64_t kSendLeadNum = 4, kSendLeadDen = 5;
constexpr bool kSendSpinAll = true;
#else
constexpr int64_t kSendLeadNum = 1, kSendLeadDen = 2;
constexpr bool kSendSpinAll = false;
#endif
constexpr double kTransitTauNs = 10e9;
constexpr int64_t kWarmNs = 300000000LL;

uint16_t host_to_be16(uint16_t v) noexcept {
    uint16_t out = 0u;
    auto *p = reinterpret_cast<uint8_t *>(&out);
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
    return out;
}

bool is_midi_wire_datagram(const uint8_t *buf, size_t len) noexcept {
    if (buf == nullptr || len < ULAC_MIDI_CL_HEADER_BYTES + ULAC_MIDI_FRAME_HDR_BYTES) return false;
    if (buf[0] == ULAC_MIDI_LVSP_MAGIC0 && buf[1] == ULAC_MIDI_LVSP_MAGIC1) {
        return ((buf[2] >> 4) == ULAC_MIDI_LVSP_VERSION) && ((buf[2] & 0x0Fu) == ULAC_MIDI_LVSP_TYPE_MIDI2);
    }
    if (buf[0] == ULAC_MIDI_CL_MAGIC0 && buf[1] == ULAC_MIDI_CL_MAGIC1) {
        return ((buf[2] >> 4) == ULAC_MIDI_CL_VERSION) && ((buf[2] & 0x0Fu) == ULAC_MIDI_CL_TYPE_MIDI2);
    }
    return false;
}

/* Lock-free fixed-capacity SPSC ring for RT MIDI events (0 heap allocations) */
template <typename T, size_t Cap>
class FixedSpscQueue {
    static_assert((Cap & (Cap - 1u)) == 0u, "Cap must be power of two");
public:
    bool push(const T &item) noexcept {
        const uint32_t w = w_.load(std::memory_order_relaxed);
        const uint32_t r = r_.load(std::memory_order_acquire);
        if (w - r >= Cap) return false;
        buf_[w & (Cap - 1u)] = item;
        w_.store(w + 1u, std::memory_order_release);
        return true;
    }
    bool pop(T &out) noexcept {
        const uint32_t r = r_.load(std::memory_order_relaxed);
        const uint32_t w = w_.load(std::memory_order_acquire);
        if (r == w) return false;
        out = buf_[r & (Cap - 1u)];
        r_.store(r + 1u, std::memory_order_release);
        return true;
    }
    void clear() noexcept {
        r_.store(w_.load(std::memory_order_acquire), std::memory_order_release);
    }
private:
    alignas(64) std::atomic<uint32_t> w_{0u};
    alignas(64) std::atomic<uint32_t> r_{0u};
    std::array<T, Cap> buf_{};
};

struct MidiOutCmd {
    uint64_t media_ts_us = 0u;
    uint8_t  status = 0u;
    uint8_t  data1 = 0u;
    uint8_t  data2 = 0u;
    uint8_t  port_index = 0u;
};

uint32_t frames_for_ns(int64_t ns, int64_t frame_ns) { return static_cast<uint32_t>(std::max<int64_t>(1, (ns + frame_ns - 1) / frame_ns)); }

int64_t ns_to_q8(int64_t ns, uint32_t rate) {
    const int64_t s = ns / 1000000000LL, r = ns % 1000000000LL;
    return s * static_cast<int64_t>(rate) * 256LL + r * static_cast<int64_t>(rate) * 256LL / 1000000000LL;
}
int64_t q8_to_ns(int64_t q8, uint32_t rate) { return q8 * 1000000000LL / (static_cast<int64_t>(rate) * 256LL); }

struct SlidingMin {
    static constexpr int kB = 20;
    int64_t bucket_ns;
    int64_t mn[kB], id[kB];
    explicit SlidingMin(int64_t b) : bucket_ns(b) { reset(); }
    void reset() { for (int i = 0; i < kB; ++i) { mn[i] = INT64_MAX; id[i] = -1; } }
    void add(int64_t t, int64_t v) {
        const int64_t b = t / bucket_ns;
        const int i = static_cast<int>(b % kB);
        if (id[i] != b) { id[i] = b; mn[i] = INT64_MAX; }
        mn[i] = std::min(mn[i], v);
    }
    int64_t get(int64_t t) const {
        const int64_t b = t / bucket_ns;
        int64_t m = INT64_MAX;
        for (int i = 0; i < kB; ++i) if (id[i] >= 0 && b - id[i] < kB) m = std::min(m, mn[i]);
        return m;
    }
    int64_t median(int64_t t) const {
        const int64_t b = t / bucket_ns;
        int64_t v[kB];
        int k = 0;
        for (int i = 0; i < kB; ++i) if (id[i] >= 0 && b - id[i] < kB && mn[i] != INT64_MAX) v[k++] = mn[i];
        if (k == 0) return INT64_MAX;
        std::nth_element(v, v + k / 2, v + k);
        return v[k / 2];
    }
};

class SeqTrack {
public:
    void reset() { *this = SeqTrack(); }
    bool add(uint32_t s) {
        if (!any_) { any_ = true; hi_ = s; expected_ = 1u; set(s); uniq_ = 1u; return true; }
        const int32_t d = static_cast<int32_t>(s - hi_);
        if (d > 0) {
            if (d >= static_cast<int32_t>(kBits)) std::memset(bits_, 0, sizeof(bits_));
            else for (int32_t k = 1; k <= d; ++k) clr(hi_ + static_cast<uint32_t>(k));
            expected_ += static_cast<uint64_t>(d);
            hi_ = s;
            set(s);
            ++uniq_;
            return true;
        }
        if (d <= -static_cast<int32_t>(kBits)) return false;
        if (test(s)) return false;
        set(s);
        ++uniq_;
        return true;
    }
    uint64_t expected() const { return expected_; }
    uint64_t uniq() const { return uniq_; }
    uint64_t lost() const { return expected_ > uniq_ ? expected_ - uniq_ : 0u; }

private:
    static constexpr uint32_t kBits = 8192u;
    void set(uint32_t s) { bits_[(s & (kBits - 1u)) >> 6] |= 1ull << (s & 63u); }
    void clr(uint32_t s) { bits_[(s & (kBits - 1u)) >> 6] &= ~(1ull << (s & 63u)); }
    bool test(uint32_t s) const { return (bits_[(s & (kBits - 1u)) >> 6] & (1ull << (s & 63u))) != 0u; }
    uint64_t bits_[kBits / 64u] = {};
    bool any_ = false;
    uint32_t hi_ = 0u;
    uint64_t expected_ = 0u, uniq_ = 0u;
};

uint8_t fec_pct_of(Fec f) {
    switch (f) {
    case Fec::Raid6: return 6u;
    case Fec::Cauchy12: return 12u;
    case Fec::Cauchy25: return 25u;
    case Fec::Cauchy33: return 33u;
    default: return 0u;
    }
}

int16_t peak_i32_to_db10(int32_t max_abs) noexcept {
    if (max_abs <= 8) return -1200;
    const double db = 20.0 * std::log10(static_cast<double>(max_abs) / 8388608.0);
    return static_cast<int16_t>(std::clamp(std::lround(db * 10.0), -1200L, 60L));
}

template <size_t K>
void set_msg(char (&d)[K], const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(d, K, fmt, ap);
    va_end(ap);
}

struct BurstMeter {
    uint64_t last = 0u;
    int64_t last_ns = 0;
    bool have = false;
    double burst = 0.0;
    void observe(uint64_t pos, int64_t now_ns) {
        if (have && pos >= last) {
            const double dt = static_cast<double>(now_ns - last_ns) * 1e-9;
            const double decay = dt > 0.0 ? std::exp(-dt / 10.0) : 1.0;
            burst = std::max(burst * decay, static_cast<double>(pos - last));
        }
        last = pos;
        last_ns = now_ns;
        have = true;
    }
};

constexpr double kMaxServoPpm = 5000.0;

uint64_t elastic_shm_cushion(uint64_t io, uint32_t n, uint64_t hw_period = 0u) noexcept {
    const uint64_t b = std::max<uint64_t>(io, 128ULL);
    const uint64_t want = std::max<uint64_t>(2ULL * b + hw_period,
                                             std::max<uint64_t>(960ULL, b + 6ULL * static_cast<uint64_t>(n)));
    return std::min<uint64_t>(want, 3072ULL);
}

const std::array<int32_t, 240> &engine_cos_xfade_q15() {
    static const std::array<int32_t, 240> tbl = [] {
        std::array<int32_t, 240> a{};
        constexpr double kPi = 3.14159265358979323846;
        for (size_t i = 0u; i < 240u; ++i) {
            const double t = (static_cast<double>(i) + 0.5) / 240.0;
            const double w_new = 0.5 * (1.0 - std::cos(kPi * t));
            a[i] = static_cast<int32_t>(std::clamp(std::lround(w_new * 32768.0), 0L, 32768L));
        }
        return a;
    }();
    return tbl;
}

struct RingServo {
    static constexpr double kGainPpmPerFrame = 20.0;
    static constexpr double kMaxCorrPpm = 100.0;
    bool producer = false;
    bool elastic_broadcast = false;
    double target_frames = 2.0;
    double ppm = 0.0, corr = 0.0;
    double win_min = 1e18, last_min = -1.0;
    uint64_t win_samples = 0u;
    void reset() { ppm = 0.0; corr = 0.0; win_min = 1e18; last_min = -1.0; win_samples = 0u; }
    double update(double measured_ppm, double fill, uint64_t io, uint32_t n, uint64_t hw_period = 0u) {
        win_min = std::min(win_min, fill);
        win_samples += n;
        if (win_samples >= std::max<uint64_t>(2u * std::max<uint64_t>(io, 4u * static_cast<uint64_t>(n)), 3u * io)) {
            last_min = win_min;
            win_min = 1e18;
            win_samples = 0u;
            const double tf = (io >= 512u) ? std::max(target_frames, 4.0) : target_frames;
            double target_min = tf * n;
            if (elastic_broadcast) {
                const uint64_t cush = elastic_shm_cushion(io, n, hw_period);
                if (cush > io) target_min = static_cast<double>(cush - io);
            }
            const double err = (last_min - target_min) / std::max<uint32_t>(1u, n);
            const double e = err > 0.5 ? err - 0.5 : (err < -0.5 ? err + 0.5 : 0.0);
            corr = std::clamp((producer ? -e : e) * kGainPpmPerFrame, -kMaxCorrPpm, kMaxCorrPpm);
        }
        ppm = std::clamp(measured_ppm + corr, -kMaxServoPpm, kMaxServoPpm);
        return ppm;
    }
};

struct RttMin {
    uint32_t v[16] = {};
    uint32_t n = 0u, i = 0u;
    void add(int64_t rtt_ns) {
        v[i] = static_cast<uint32_t>(std::min<int64_t>(rtt_ns / 1000, 0xFFFFFFFFLL));
        i = (i + 1u) % 16u;
        n = std::min(n + 1u, 16u);
    }
    double us() const {
        if (n == 0u) return 0.0;
        uint32_t m = 0xFFFFFFFFu;
        for (uint32_t k = 0u; k < n; ++k) m = std::min(m, v[k]);
        return m;
    }
};

struct TxStat {
    uint64_t frames, packets, repairs, send_fail, xruns;
    double   wire_mbps, pkt_s;
    uint8_t  profile, fec_pct, link_down, running;
    double   source_ppm, servo_ppm, src_fill_min_ms;
    uint64_t src_trimmed, late_sends;
    double   rtt_us;
    char     msg[96];
};

struct RxStat {
    uint8_t  state;
    uint8_t  running;
    uint8_t  profile;
    uint16_t channels;
    uint64_t frames, complete, exact, mismatch, healed, plc_frames, raw_lost, underruns, overruns, link_gaps, xruns, sink_primes, sink_align_skips;
    uint64_t tl_relocks, tl_fallbacks;
    int64_t  tl_last_delta;
    int32_t  max_err;
    double   wire_mbps, pkt_s, fill_min_ms, fill_cur_ms, fill_target_ms, pll_ppm, sink_ppm, sink_servo_ppm, sink_fill_min_ms, rtt_us, calibrated_ms;
    uint8_t  pll_on;
    char     msg[96];
};

struct ProcStat {
    double cpu_pct, ram_mb;
};

struct RingGateState {
    bool     gate_open = false;
    bool     gate_aligned = false;
    uint64_t gate_closes = 0u;
    uint64_t trimmed = 0u;
    uint64_t last_wpos = 0u;
    bool     have_wpos = false;

    void reset_for_idle() {
        gate_open = false;
        gate_aligned = false;
    }

    static uint64_t start_level(uint64_t io, uint32_t n) {
        const uint64_t margin = (io >= 512u) ? 4u : 2u;
        return io + margin * static_cast<uint64_t>(n);
    }

    bool gate(ClShmRing &r, uint64_t io_n, uint32_t n) {
        const uint64_t w = r.write_pos.load(std::memory_order_acquire);
        const bool burst_now = have_wpos && w != last_wpos;
        last_wpos = w;
        have_wpos = true;
        uint64_t rd = r.read_pos.load(std::memory_order_acquire);
        uint64_t avail = w >= rd ? w - rd : 0u;
        const uint64_t level = start_level(io_n, n);
        if (!gate_open && burst_now && avail >= level) {
            gate_open = true;
            const uint64_t nr = w - level;
            while (rd < nr && !r.read_pos.compare_exchange_weak(rd, nr, std::memory_order_acq_rel)) {}
            trimmed += avail - level;
            avail = level;
            gate_aligned = true;
        }
        if (gate_open && avail < n) {
            gate_open = false;
            ++gate_closes;
            return false;
        }
        return gate_open;
    }
};

} /* namespace */

/* =================================================================================================== */

struct Engine::Impl {
    Engine *owner = nullptr;
    mutable std::mutex cfg_m;
    EngineConfig cfg;
    std::atomic<bool> stop{false};
    std::atomic<bool> passive_disc{false};
    std::atomic<bool> calib_req{false};
    std::thread tx_th, rx_th, disc_th;
    int64_t t_start = 0;

    SeqLock<TxStat> tx_stat;
    SeqLock<RxStat> rx_stat;
    SeqLock<ProcStat> proc_stat;
    SeqLock<MeterSnapshot> tx_meter, rx_meter;
    std::atomic<bool> peak_reset_tx{false}, peak_reset_rx{false};

    /* Unified 3-Slot SHM Bus v2.1 + Multi-Host ASIO Subslot + Dormant Legacy 64-ch Mirror */
    ShmMapping      shm;          /* Slot 1: CrossLink_Virtual_System (or explicit named slot) */
    ShmMapping      shm_daw;      /* Slot 2: CrossLink_DAW_Direct (parallel when shm_name == "") */
    MultiTxMapping  multi_tx;     /* Multi-host ASIO client lease table + isolated TX subslot 1 */
    TapMapping      tap;          /* Slot 3: CrossLink_Broadcast_Tap (SPMC 256-ch for OBS / Monitor) */
    LegacyBusMirror legacy_bus;   /* Dormant CrossLinkAudioBus_v1 64-ch float32 AVX2 mirror */
    bool shm_ok = false;
    bool shm_daw_ok = false;
    bool multi_tx_ok = false;
    bool tap_ok = false;
    bool legacy_ok = false;

    /* Throttled non-blocking UI status caches (prevents 60 Hz RegOpenKeyExA & MapViewOfFile AppHangB1!) */
    mutable std::atomic<int64_t>  drv_inst_next_ns{0};
    mutable std::atomic<bool>     drv_inst_cached{false};
    mutable std::atomic<int64_t>  idle_probe_next_ns{0};
    mutable std::atomic<bool>     idle_probe_ready{false};
    mutable std::atomic<uint32_t> idle_probe_clients{0u};

    AudioIo io;
    std::string last_error;

    /* v1.2.0-unified Built-in LAN MIDI2 (:50215) Bridge & CSPL2 (:50211) / CIEM2 (:50212) Stagebox Sync */
    LanMidiBridge      midi_bridge_eng;
    StageboxSyncClient stagebox_sync;

    /* Lock-free Network MIDI2 queues (0 RT heap allocations) */
    FixedSpscQueue<MidiOutCmd, 512>                  tx_midi_q;
    FixedSpscQueue<ulac::midi::UlacMidiEvent, 1024>  rx_midi_q;
    uint8_t               midi_key[ULAC_MIDI_KEY_BYTES]{};
    std::atomic<bool>     midi_has_key{false};
    std::atomic<bool>     midi_req_auth{false};
    std::atomic<uint32_t> midi_key_epoch{0u};
    std::atomic<uint64_t> midi_tx_cnt{0u};
    std::atomic<uint64_t> midi_rx_cnt{0u};
    std::atomic<uint64_t> midi_dedup_cnt{0u};
    std::atomic<uint64_t> midi_auth_fail_cnt{0u};

    mutable std::mutex peers_m;
    std::array<PeerInfo, 32> peer_slots{};
    uint32_t peer_count = 0u;
    uint32_t node_id = 0u;

    std::atomic<uint32_t> av_delay_ms{0u};
    std::atomic<uint8_t> test_signal{2u};
    lanvid::audio::BroadcastBusLipSyncDelay broadcast_lipsync;
    lanvid::audio::TallyArbDelayPoller      tally_poller;
    std::vector<int32_t>                    tap_delay_buf;
    /* ARCH-05A Intercom -> IEM Ducker & AFV Tally Controller */
    lanvid::audio::IntercomIemDucker        intercom_ducker;
    lanvid::audio::IntercomIemShmHandle     intercom_shm_handle;
    std::atomic<const LvIntercomIemShm *>   intercom_shm_override{nullptr};
    lanvid::audio::AfvTallyController       afv_tally;

    /* Simple On-Air 3-Step Workflow State (0 RT allocations) */
    std::atomic<uint16_t> simple_ret_l{0u};
    std::atomic<uint16_t> simple_ret_r{1u};
    std::atomic<bool>     simple_direct_preview{false};
    std::atomic<bool>     simple_mon_mute{false};
    std::atomic<bool>     simple_daw_ret_active{false};
    std::atomic<int16_t>  simple_daw_pk_l{-1200};
    std::atomic<int16_t>  simple_daw_pk_r{-1200};
    std::atomic<int16_t>  simple_phys_pk_l{-1200};
    std::atomic<int16_t>  simple_phys_pk_r{-1200};
    LocalRing             simple_mon_tap;

    struct PodRuntimeCfg {
        uint16_t    listen_port = 50210u;
        Mode        mode = Mode::TX;
        uint16_t    channels = 256u;
        uint32_t    sample_rate = 48000u;
        AudioSource source = AudioSource::TestGenerator;
        BufferMode  buffer = BufferMode::Locked;
        bool        tx_on = false;
        bool        rx_on = false;
        bool        simple_on_air = false;
        bool        is_loopback_peer = false;
        bool        peer_ip_empty = true;
        bool        midi_ip_empty = true;
        uint16_t    midi_port = 50215u;
        char        node_name[64]{};
        char        shm_name[40]{};
    };

    void tx_main();
    void rx_main();
    void disc_main();
    void publish_telemetry(const PodRuntimeCfg &c);
    EngineConfig snap() const { std::lock_guard<std::mutex> g(cfg_m); return cfg; }
    PodRuntimeCfg snap_pod() const {
        std::lock_guard<std::mutex> g(cfg_m);
        PodRuntimeCfg p{};
        p.listen_port = cfg.listen_port;
        p.mode = cfg.mode;
        p.channels = cfg.channels;
        p.sample_rate = cfg.sample_rate;
        p.source = cfg.source;
        p.buffer = cfg.buffer;
        p.tx_on = cfg.tx_active();
        p.rx_on = cfg.rx_active();
        p.simple_on_air = cfg.simple_on_air;
        p.is_loopback_peer = (cfg.peer_ip == "127.0.0.1");
        p.peer_ip_empty = cfg.peer_ip.empty();
        p.midi_ip_empty = cfg.midi_stagebox_ip.empty();
        p.midi_port = cfg.midi_port;
        std::snprintf(p.node_name, sizeof(p.node_name), "%s", cfg.node_name.c_str());
        std::snprintf(p.shm_name, sizeof(p.shm_name), "%s", cfg.shm_name.c_str());
        return p;
    }

    void beat() {
        const int64_t now = monotonic_time_ns();
        if (shm_ok) {
            ClShmHeader *h = shm.header();
            h->engine_heartbeat.fetch_add(1u, std::memory_order_relaxed);
            h->engine_heartbeat_ns.store(now, std::memory_order_release);
        }
        if (shm_daw_ok) {
            ClShmHeader *hd = shm_daw.header();
            hd->engine_heartbeat.fetch_add(1u, std::memory_order_relaxed);
            hd->engine_heartbeat_ns.store(now, std::memory_order_release);
        }
        if (tap_ok) {
            ClBroadcastTapBlock *tb = tap.block();
            tb->host_heartbeat.fetch_add(1u, std::memory_order_relaxed);
            tb->host_heartbeat_ns.store(now, std::memory_order_release);
        }
    }

    void ingest_rx_midi(ulac::midi::UlacMidiRx &mrx, uint32_t &local_epoch, const uint8_t *buf, size_t len) {
        const uint32_t ep = midi_key_epoch.load(std::memory_order_acquire);
        if (ep != local_epoch) {
            local_epoch = ep;
            if (midi_has_key.load(std::memory_order_acquire))
                mrx.set_auth_key(midi_key, midi_req_auth.load(std::memory_order_relaxed));
            else
                mrx.clear_auth_key();
        }
        ulac::midi::UlacMidiEvent evs[ULAC_MIDI_MAX_EVENTS_PER_PKT];
        uint16_t n_new = 0u;
        if (mrx.ingest_datagram(buf, len, evs, ULAC_MIDI_MAX_EVENTS_PER_PKT, n_new)) {
            for (uint16_t i = 0u; i < n_new; ++i) (void)rx_midi_q.push(evs[i]);
            if (n_new > 0u) midi_rx_cnt.fetch_add(n_new, std::memory_order_relaxed);
        }
        midi_dedup_cnt.store(mrx.duplicates(), std::memory_order_relaxed);
        midi_auth_fail_cnt.store(mrx.auth_failures(), std::memory_order_relaxed);
    }
};

/* ------------------------------------------------------------------------------------------------- */
/* audio sources (0 RT allocations: sys & daw_scratch pre-allocated in init_buffers)                  */

namespace {

struct Source {
    AudioSource kind = AudioSource::TestGenerator;
    ClShmHeader *shm = nullptr;          /* Slot 1 (or explicit named slot) */
    ClShmHeader *shm_daw = nullptr;      /* Slot 2 (parallel CrossLink_DAW_Direct when Slot 1 is system) */
    ClAsioMultiTxBlock *multi = nullptr; /* Multi-host ASIO lease + isolated TX subslot 1 */
    LocalRing *ring = nullptr;
    AudioIo *io = nullptr;
    uint16_t ch = 0u, src_ch = 0u;
    uint32_t n = 48u;
    std::vector<int32_t> sys;          /* Pre-allocated in init_buffers(): 0 RT heap allocs! */
    std::vector<int32_t> daw_scratch;  /* Pre-allocated in init_buffers(): 0 RT heap allocs! */
    std::vector<int32_t> sub1_scratch; /* Pre-allocated in init_buffers(): 0 RT heap allocs! */
    RingGateState gate_primary;
    RingGateState gate_daw;
    RingGateState gate_sub1;
    uint64_t burst_hint = 0u;
    uint64_t burst_hint_daw = 0u;

    void init_buffers() {
        sys.assign(static_cast<size_t>(CL_SHM_SYS_CH) * n, 0);
        if (shm_daw != nullptr) {
            daw_scratch.assign(static_cast<size_t>(CL_SHM_MAX_CH) * n, 0);
        }
        if (multi != nullptr) {
            sub1_scratch.assign(static_cast<size_t>(CL_SHM_MAX_CH) * n, 0);
        }
    }

    ClShmHeader *active_clock_shm(int64_t now) const {
        if (shm != nullptr && driver_alive(*shm, now)) return shm;
        if (shm_daw != nullptr && driver_alive(*shm_daw, now)) return shm_daw;
        return nullptr;
    }

    bool clocked() const {
        if (kind == AudioSource::VirtualDriver) return active_clock_shm(monotonic_time_ns()) != nullptr;
        return kind == AudioSource::Physical || kind == AudioSource::Loopback;
    }

    bool any_gate_open() const { return gate_primary.gate_open || gate_daw.gate_open; }
    uint64_t total_trimmed() const { return gate_primary.trimmed + gate_daw.trimmed; }
    uint64_t total_closes() const { return gate_primary.gate_closes + gate_daw.gate_closes; }

    double fill_samples() const {
        const int64_t now = monotonic_time_ns();
        if (kind == AudioSource::VirtualDriver) {
            if (shm != nullptr && driver_alive(*shm, now)) return static_cast<double>(ring_available(shm->tx));
            if (shm_daw != nullptr && driver_alive(*shm_daw, now)) return static_cast<double>(ring_available(shm_daw->tx));
            return 0.0;
        }
        if (ring != nullptr) return static_cast<double>(ring->available());
        return 0.0;
    }

    uint64_t io_samples_for(const ClShmHeader *h, uint64_t hint) const {
        uint64_t io_n = (h != nullptr) ? h->driver_io_frames.load(std::memory_order_relaxed) : 0u;
        io_n = std::max(io_n, hint);
        return io_n > 0u ? io_n : static_cast<uint64_t>(n) * 10u;
    }

    uint32_t read_one_shm(ClShmHeader *h, RingGateState &gs, uint64_t hint, int32_t *dst) {
        const uint64_t closes0 = gs.gate_closes;
        const bool open = gs.gate(h->tx, io_samples_for(h, hint), n);
        if (gs.gate_closes != closes0) h->tx.underruns.fetch_add(1u, std::memory_order_relaxed);
        if (!open) {
            std::memset(dst, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t));
            return 0u;
        }
        const uint32_t drv_ch = std::min<uint32_t>(h->driver_channels.load(std::memory_order_acquire), CL_SHM_MAX_CH);
        const uint32_t c = std::min<uint32_t>(std::max<uint32_t>(drv_ch, 1u), src_ch);
        const uint32_t got = ring_read(h, h->tx, c, n, [dst, this](uint32_t k) { return dst + static_cast<size_t>(k) * n; });
        if (c < src_ch) std::memset(dst + static_cast<size_t>(c) * n, 0, static_cast<size_t>(src_ch - c) * n * sizeof(int32_t));
        if (h->daw_mask_valid.load(std::memory_order_acquire) != 0u) {
            for (uint32_t k = 0u; k < c; ++k) {
                const uint64_t bit = h->daw_active_tx_mask[k >> 6u].load(std::memory_order_relaxed) >> (k & 63u);
                if ((bit & 1u) == 0u) std::memset(dst + static_cast<size_t>(k) * n, 0, static_cast<size_t>(n) * sizeof(int32_t));
            }
        }
        if (ring_available(h->sys_tx) > 0u && sys.size() >= static_cast<size_t>(CL_SHM_SYS_CH) * n) {
            (void)ring_read(h, h->sys_tx, CL_SHM_SYS_CH, n, [this](uint32_t k) { return sys.data() + static_cast<size_t>(k) * n; });
            for (uint32_t k = 0u; k < CL_SHM_SYS_CH && k < src_ch; ++k)
                for (uint32_t i = 0u; i < n; ++i) {
                    const int64_t v = static_cast<int64_t>(dst[static_cast<size_t>(k) * n + i]) + sys[static_cast<size_t>(k) * n + i];
                    dst[static_cast<size_t>(k) * n + i] = static_cast<int32_t>(std::clamp<int64_t>(v, -8388608, 8388607));
                }
        }
        return got;
    }

    uint32_t read_sub1(int64_t now, int32_t *dst) {
        if (multi == nullptr || sub1_scratch.empty()) return 0u;
        const ClShmClientLease &L1 = multi->leases[1];
        if (!client_lease_alive(L1, now)) {
            gate_sub1.reset_for_idle();
            return 0u;
        }
        const uint64_t io1 = std::max<uint64_t>(L1.io_frames.load(std::memory_order_relaxed), 128u);
        if (!gate_sub1.gate(multi->sub1_ring, io1, n)) return 0u;
        const uint32_t c1 = std::min<uint32_t>(std::max<uint32_t>(L1.channels.load(std::memory_order_relaxed), 1u), src_ch);
        const uint32_t got = ring_read(multi, multi->sub1_ring, c1, n, [dst, this](uint32_t k) { return dst + static_cast<size_t>(k) * n; });
        if (c1 < src_ch) std::memset(dst + static_cast<size_t>(c1) * n, 0, static_cast<size_t>(src_ch - c1) * n * sizeof(int32_t));
        if (L1.mask_valid.load(std::memory_order_acquire) != 0u) {
            for (uint32_t k = 0u; k < c1; ++k) {
                const uint64_t bit = L1.active_tx_mask[k >> 6u].load(std::memory_order_relaxed) >> (k & 63u);
                if ((bit & 1u) == 0u) std::memset(dst + static_cast<size_t>(k) * n, 0, static_cast<size_t>(n) * sizeof(int32_t));
            }
        }
        return got;
    }

    uint32_t read(int32_t *planar_src) {
        if (kind == AudioSource::VirtualDriver) {
            const int64_t now = monotonic_time_ns();
            const bool p_alive = (shm != nullptr) && driver_alive(*shm, now);
            const bool d_alive = (shm_daw != nullptr) && driver_alive(*shm_daw, now);
            if (!p_alive) { gate_primary.reset_for_idle(); gate_sub1.reset_for_idle(); }
            if (!d_alive) gate_daw.reset_for_idle();
            if (!p_alive && !d_alive) {
                std::memset(planar_src, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t));
                return 0u;
            }
            uint32_t g_max = 0u;
            if (p_alive) {
                g_max = read_one_shm(shm, gate_primary, burst_hint, planar_src);
                const uint32_t gs1 = read_sub1(now, sub1_scratch.data());
                if (gs1 > 0u) {
                    const size_t tot = static_cast<size_t>(src_ch) * n;
                    for (size_t i = 0u; i < tot; ++i) {
                        const int64_t v = static_cast<int64_t>(planar_src[i]) + sub1_scratch[i];
                        planar_src[i] = static_cast<int32_t>(std::clamp<int64_t>(v, -8388608, 8388607));
                    }
                    g_max = std::max(g_max, gs1);
                }
            } else {
                std::memset(planar_src, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t));
            }
            if (d_alive) {
                const uint32_t g2 = read_one_shm(shm_daw, gate_daw, burst_hint_daw, daw_scratch.data());
                if (g2 > 0u) {
                    const size_t tot = static_cast<size_t>(src_ch) * n;
                    for (size_t i = 0u; i < tot; ++i) {
                        const int64_t v = static_cast<int64_t>(planar_src[i]) + daw_scratch[i];
                        planar_src[i] = static_cast<int32_t>(std::clamp<int64_t>(v, -8388608, 8388607));
                    }
                    g_max = std::max(g_max, g2);
                }
            }
            return g_max;
        }
        if (ring != nullptr && ring->ready()) {
            if (!gate_primary.gate(ring->ring(), io_samples_for(nullptr, burst_hint), n)) {
                std::memset(planar_src, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t));
                return 0u;
            }
            return ring_read(ring->base(), ring->ring(), src_ch, n, [planar_src, this](uint32_t k) { return planar_src + static_cast<size_t>(k) * n; });
        }
        std::memset(planar_src, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t));
        return 0u;
    }
};

} /* namespace */

/* =================================================================================================== */
/* TX                                                                                                  */

void Engine::Impl::tx_main() {
    const EngineConfig c = snap();
    const uint16_t CH = c.channels;
    const uint16_t N = c.frame_size();
    const int64_t FNS = c.frame_ns();
    const uint32_t RATE = c.sample_rate;
    const size_t P = c.mtu_payload();
    TxStat st{};
    st.running = 1u;
    auto fail = [&](const char *m) {
        set_msg(st.msg, "%s", m);
        st.running = 0u;
        tx_stat.store(st);
    };

    UdpEngine udp;
    UdpEngineConfig u{};
    u.local_port = 0u;
    u.dscp = 46u;
    u.socket_buf_bytes = 4 * 1024 * 1024;
    u.bind_ip = c.primary_nic;
    u.enable_dual_path = !c.secondary_nic.empty();
    u.bind_ip_b = c.secondary_nic;
    u.secondary_local_port = 0u;
    if (c.peer_ip.empty()) { fail("TX: no peer address (pick a node or type IP:port)"); return; }
    if (!udp.open(u)) { fail("TX: the UDP socket did not open on the selected NIC"); return; }
    const UdpEndpoint peer{ c.peer_ip, c.peer_port };
    const UdpEndpoint peer_b{ c.peer_ip_b.empty() ? c.peer_ip : c.peer_ip_b, c.peer_port };
    const UdpDest dst = UdpEngine::resolve(peer);
    if (!dst.valid) { fail("TX: the peer address is not a valid IPv4 address"); udp.close(); return; }
    const bool dual = udp.is_dual_path();

    std::mt19937 rng(static_cast<uint32_t>(monotonic_time_ns()) ^ node_id);
    const uint32_t stream_id = rng() | 1u;
    const uint32_t session_id = rng();
    const uint64_t seq_base = static_cast<uint64_t>(rng() & 0xFFFFu) * N;
    uint32_t pkt_seq = rng() & 0x0FFFFFFFu;

    /* Canonical Network MIDI2 (ulac/ulac_midi.h) encoder & reply receiver (0 heap allocs) */
    ulac::midi::UlacMidiTx midi_tx(stream_id ^ 0x4D494449u);
    ulac::midi::UlacMidiRx midi_rx_on_tx;
    uint32_t midi_tx_epoch = 0u, midi_rx_epoch = 0u;
    bool midi_ever_sent = false;
    int64_t next_midi_hb = 0;
    uint8_t midi_dgram[1500];

    const bool adaptive = c.quality == Quality::Adaptive;
    const bool ghost = c.fec == Fec::Ghost;
    const bool v3 = !adaptive && !ghost;
    const uint8_t fixed_profile = adaptive ? 0u : static_cast<uint8_t>(c.quality);

    ulac_config_t uc{};
    uc.num_channels = CH;
    uc.frame_size = N;
    uc.bit_depth = c.bit_depth;
    uc.tile_size = 16u;
    uc.qmode = ULAC_QMODE_PROFILE;
    uc.profile = fixed_profile;
    uc.noise_shaping = ULAC_NS_LPC_WEIGHTED;
    uc.num_threads = c.tx_threads;

    AbrController abr;
    abr.configure(adaptive ? ULAC_QUALITY_ADAPTIVE : ULAC_QUALITY_FIXED, static_cast<ulac_profile_t>(fixed_profile), fec_pct_of(c.fec), ghost);
    if (adaptive) abr.begin_stream();
    AbrDecision cur = abr.current();

    const bool raid6 = c.fec == Fec::Raid6 && !adaptive;
    const size_t media_max = (c.fec != Fec::Off || adaptive) ? fec_media_bytes_for(P) : P;
    const size_t sym_stride = fec_sym_stride_for(P);
    SfPacketizer sfp;
    ChronoPacketizer cp;
    if (v3) sfp.configure(uc, stream_id, media_max);
    else {
        cp.configure(uc, stream_id, adaptive ? cur.enable_ghost : ghost, adaptive ? cur.ghost_delay : 3u);
        cp.set_max_packet_bytes(media_max);
    }
    auto r6 = std::make_unique<Raid6Encoder>(sym_stride, raid6_geometry_for(P));
    auto gfec = std::make_unique<EwRlcLaneEncoder>(8u, 32u, sym_stride);
    std::vector<SfTxSeg> zsegs(kSfMaxSegments);
    std::vector<FecRepairIov> zreps(128u);
    std::vector<TxIov> ziov;
    ziov.reserve(kSfMaxSegments + 128u);
    std::vector<EncodedUdpPacket> media, wire;
    media.reserve(256u);
    wire.reserve(320u);
    const bool zc = v3 && !dual && (raid6 || c.fec == Fec::Off);

    Source src;
    src.kind = c.source;
    src.n = N;
    src.ch = CH;
    src.src_ch = c.source == AudioSource::TestGenerator ? CH : static_cast<uint16_t>(kPatchCh);
    if (c.source == AudioSource::VirtualDriver) {
        src.shm = shm_ok ? shm.header() : nullptr;
        src.shm_daw = shm_daw_ok ? shm_daw.header() : nullptr;
        src.multi = multi_tx_ok ? multi_tx.block() : nullptr;
        src.src_ch = CH;
    }
    if (c.source == AudioSource::Physical || c.source == AudioSource::Loopback) {
        src.ring = &io.capture();
        src.io = &io;
        src.src_ch = io.channels();
    }
    src.init_buffers(); /* Pre-allocate sys & daw_scratch before RT loop! */

    TestGenerator gen;
    uint8_t gen_sig = test_signal.load();
    gen.configure(gen_sig, CH, N, RATE);
    std::vector<int32_t> raw(static_cast<size_t>(kPatchCh) * N, 0), pcm(static_cast<size_t>(CH) * N, 0);
    Meter meter;
    meter.reset(CH);
    MeterSnapshot msnap{};

    ulac::hal::promote_current_thread_rt(true);
    (void)ulac::hal::disable_power_throttling_current_thread();

    auto send_raw_peer = [&](const uint8_t *bytes_ptr, uint16_t blen) {
        TxIov iov{ bytes_ptr, blen, nullptr, 0u };
        (void)udp.send_batch_iov(dst, &iov, 1u);
        if (dual) (void)udp.send_on_path(1, peer_b, bytes_ptr, blen);
    };

    auto send_session = [&]() {
        proto::Session s{};
        s.channels = CH;
        s.frame_size = N;
        s.sample_rate = RATE;
        s.profile = adaptive ? 0xFFu : fixed_profile;
        s.fec = static_cast<uint8_t>(c.fec);
        s.transport = static_cast<uint8_t>(c.transport);
        s.test_signal = gen_sig;
        const PatchMap pm = owner->tx_patch().snapshot();
        bool ident = !pm.any_solo();
        for (uint32_t d = 0u; d < CH && ident; ++d) ident = pm.src[d] == static_cast<int16_t>(d) && !pm.muted(d);
        s.verify_ok = (c.source == AudioSource::TestGenerator && ident) ? 1u : 0u;
        s.bit_depth = c.bit_depth;
        s.stream_id = stream_id;
        s.session_id = session_id;
        s.seq_base = seq_base;
        uint8_t b[64];
        const size_t len = proto::write_session(b, s);
        send_raw_peer(b, static_cast<uint16_t>(len));
    };

    uint32_t ptp_seq = 0u;
    RttMin rtt;
    std::vector<uint8_t> rstore(16u * 2048u);
    RxDatagram rd[16];
    int64_t last_fb = 0;
    auto drain = [&](int64_t) {
        for (;;) {
            const uint32_t n = udp.recv_batch(rd, 16u, rstore.data(), 2048u);
            for (uint32_t i = 0u; i < n; ++i) {
                if (!c.rx_active() && is_midi_wire_datagram(rd[i].data, rd[i].len)) {
                    ingest_rx_midi(midi_rx_on_tx, midi_rx_epoch, rd[i].data, rd[i].len);
                    continue;
                }
                ulac::net::PtpLitePacket p{};
                if (ulac::net::parse_ptp_packet(rd[i].data, rd[i].len, p) && p.type == 1u) {
                    p.type = 2u; p.t2_ns = rd[i].rx_ns; p.t3_ns = monotonic_time_ns();
                    uint8_t rep[ulac::net::kPtpBytes];
                    ulac::net::serialize_ptp_packet(p, rep);
                    TxIov iov{ rep, static_cast<uint16_t>(sizeof(rep)), nullptr, 0u };
                    (void)udp.send_batch_iov(UdpDest{ rd[i].src_ip, host_to_be16(rd[i].src_port), true }, &iov, 1u);
                    continue;
                }
                if (ulac::net::parse_ptp_packet(rd[i].data, rd[i].len, p) && p.type == 2u) {
                    const int64_t rtt_ns = (rd[i].rx_ns - p.t1_ns) - (p.t3_ns - p.t2_ns);
                    if (rtt_ns > 0 && rtt_ns < 2000000000LL) rtt.add(rtt_ns);
                    continue;
                }
                ChronoFeedback fb{};
                if (adaptive && ulac::sync::parse_feedback(rd[i].data, rd[i].len, fb)) {
                    last_fb = rd[i].rx_ns;
                    const AbrDecision d = abr.on_feedback(fb);
                    if (d.state_level != cur.state_level || d.fec_overhead_pct != cur.fec_overhead_pct || d.enable_ghost != cur.enable_ghost) {
                        cp.set_profile(static_cast<uint8_t>(d.profile), d.enable_ghost, d.ghost_delay);
                        cur = d;
                    }
                }
            }
            if (n < 16u) break;
        }
    };

    bool link_down = false;
    int64_t next_probe = 0;
    auto send_list = [&](const TxIov *zv, const EncodedUdpPacket *pv, uint32_t k) -> uint32_t {
        const int64_t now = monotonic_time_ns();
        auto raw_send = [&](uint32_t off, uint32_t cnt) -> uint32_t {
            uint32_t r = zv != nullptr ? udp.send_batch_iov(dst, zv + off, cnt) : udp.send_batch(dst, pv + off, cnt);
            if (dual && pv != nullptr) for (uint32_t i = 0u; i < cnt; ++i) (void)udp.send_on_path(1, peer_b, pv[off + i].bytes, pv[off + i].len);
            return r;
        };
        if (!link_down) {
            const uint32_t r = raw_send(0u, k);
            if (r < k && (ulac::net::is_link_down_error(udp.last_send_error()) || !udp.path_a_open())) { link_down = true; next_probe = now + 5000000LL; }
            return r;
        }
        if (now < next_probe) return 0u;
        next_probe = now + 5000000LL;
        if (!udp.path_a_open() || ulac::net::is_addr_missing_error(udp.last_send_error())) (void)udp.rebind();
        const uint32_t r1 = udp.path_a_open() ? raw_send(0u, 1u) : 0u;
        if (r1 == 0u) return 0u;
        link_down = false;
        return 1u + (k > 1u ? raw_send(1u, k - 1u) : 0u);
    };

    {
        const int64_t pw_ns = static_cast<int64_t>(c.prewarm_effective_ms()) * 1000000LL;
        const int64_t pw0 = monotonic_time_ns();
        for (int k = 0; !stop.load(); ++k) {
            const int64_t due = pw0 + static_cast<int64_t>(k) * 10000000LL;
            if (k >= 2 && due >= pw0 + pw_ns) break;
            ulac::hal::precise_wait_until(due, ulac::hal::kSpinNs);
            send_session();
            ulac::net::PtpLitePacket q{};
            q.magic = ulac::net::kPtpMagic; q.type = 1u; q.seq = ptp_seq++; q.t1_ns = monotonic_time_ns();
            uint8_t b[ulac::net::kPtpBytes];
            ulac::net::serialize_ptp_packet(q, b);
            send_raw_peer(b, static_cast<uint16_t>(sizeof(b)));
            drain(0);
        }
        ulac::hal::precise_wait_until(std::max(monotonic_time_ns(), pw0 + pw_ns), ulac::hal::kSpinNs);
        drain(0);
    }

    RingServo servo;
    BurstMeter src_burst, src_burst_daw;
    if (src.shm != nullptr) {
        src.shm->tx.read_pos.store(src.shm->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        src.shm->sys_tx.read_pos.store(src.shm->sys_tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
    }
    if (src.shm_daw != nullptr) {
        src.shm_daw->tx.read_pos.store(src.shm_daw->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        src.shm_daw->sys_tx.read_pos.store(src.shm_daw->sys_tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
    }
    if (src.ring != nullptr && src.ring->ready()) src.ring->ring().read_pos.store(src.ring->ring().write_pos.load());
    const uint64_t src_xr0 = (src.shm != nullptr ? src.shm->tx.underruns.load() + src.shm->tx.overruns.load() : 0u) +
                             (src.shm_daw != nullptr ? src.shm_daw->tx.underruns.load() + src.shm_daw->tx.overruns.load() : 0u) +
                             (src.ring != nullptr ? src.ring->xruns() : 0u);

    const int64_t t0 = monotonic_time_ns() + 5000000LL;
    int64_t next_deadline = t0;
    uint64_t pkts = 0u, bytes = 0u, repairs = 0u, send_fail = 0u;
    uint64_t l_pkts = 0u, l_bytes = 0u;
    int64_t w_prev = t0, next_stat = t0 + 250000000LL, next_meter = t0 + 16666667LL, next_session = t0, last_meter = t0;
    const int64_t bl0 = c.tx_blackout_ms > 0u ? t0 + static_cast<int64_t>(c.tx_blackout_start_ms) * 1000000LL : 0;
    const int64_t bl1 = bl0 + static_cast<int64_t>(c.tx_blackout_ms) * 1000000LL;
    const int64_t t_end = c.duration_s > 0u ? t0 + static_cast<int64_t>(c.duration_s) * 1000000000LL : INT64_MAX;
    uint64_t f = 0u;
    double src_fill_min = 1e18;
    const int64_t send_lead_ns = FNS * kSendLeadNum / kSendLeadDen;
    const int64_t send_spin_ns = kSendSpinAll ? FNS : ulac::hal::kSpinNs;
    uint64_t late_sends = 0u;
    set_msg(st.msg, "TX %u ch %u Hz %u-bit -> %s:%u", CH, RATE, c.bit_depth, c.peer_ip.c_str(), c.peer_port);

    for (; !stop.load(std::memory_order_acquire); ++f) {
        if (f > 0u) {
            double ppm = 0.0;
            if (src.clocked()) {
                const int64_t cnow = monotonic_time_ns();
                double meas = 0.0;
                ClShmHeader *clk_h = (src.kind == AudioSource::VirtualDriver) ? src.active_clock_shm(cnow) : nullptr;
                if (clk_h != nullptr) {
                    uint64_t sample_time = 0u;
                    int64_t host = 0, q32 = 0;
                    if (clock_read(clk_h->clock, sample_time, host, q32) && q32 > 0) {
                        const double nominal = 1e9 / RATE;
                        const double actual = static_cast<double>(q32) / 4294967296.0;
                        meas = (nominal / actual - 1.0) * 1e6;
                    }
                } else if (src.io != nullptr) {
                    meas = src.io->device_clock_ppm();
                }
                if (src.kind == AudioSource::VirtualDriver) {
                    if (src.shm != nullptr) { src_burst.observe(src.shm->tx.write_pos.load(std::memory_order_acquire), cnow); src.burst_hint = static_cast<uint64_t>(src_burst.burst); }
                    if (src.shm_daw != nullptr) { src_burst_daw.observe(src.shm_daw->tx.write_pos.load(std::memory_order_acquire), cnow); src.burst_hint_daw = static_cast<uint64_t>(src_burst_daw.burst); }
                } else if (src.ring != nullptr && src.ring->ready()) {
                    src_burst.observe(src.ring->ring().write_pos.load(std::memory_order_acquire), cnow);
                    src.burst_hint = static_cast<uint64_t>(src_burst.burst);
                }
                if (src.any_gate_open()) {
                    const double fill = src.fill_samples();
                    const uint64_t io_s = (clk_h == src.shm_daw && src.shm_daw != nullptr)
                                              ? src.io_samples_for(src.shm_daw, src.burst_hint_daw)
                                              : src.io_samples_for(src.shm, src.burst_hint);
                    ppm = servo.update(meas, fill, io_s, N);
                    src_fill_min = std::min(src_fill_min, fill);
                } else {
                    servo.reset();
                    ppm = meas;
                }
                st.source_ppm = meas;
                st.servo_ppm = ppm;
            }
            next_deadline += static_cast<int64_t>(std::llround(static_cast<double>(FNS) / (1.0 + ppm * 1e-6)));
        }
        const int64_t target = next_deadline;
        if (target >= t_end) break;
        drain(t0);
        ulac::hal::precise_wait_until(target - send_lead_ns, 0);
        const int64_t now0 = monotonic_time_ns();
        beat();

        const uint8_t want_sig = test_signal.load(std::memory_order_relaxed);
        if (want_sig != gen_sig && c.source == AudioSource::TestGenerator) { gen_sig = want_sig; gen.configure(gen_sig, CH, N, RATE); next_session = now0; }

        const uint64_t sseq = seq_base + f * N;
        if (c.source == AudioSource::TestGenerator) {
            gen.frame(f, raw.data());
        } else {
            /* Zero-Silence Guarantee: always clear raw before reading so unused channels never hold stale samples */
            std::memset(raw.data(), 0, raw.size() * sizeof(int32_t));
            (void)src.read(raw.data());
        }
        const PatchMap pm = owner->tx_patch().snapshot();
        Patchbay::apply(pm, raw.data(), src.src_ch, pcm.data(), CH, N, N);
        for (auto &v : pcm) v = std::clamp<int32_t>(v, -8388608, 8388607);
        if (c.bit_depth == 16u) for (auto &v : pcm) v >>= 8;
        if (peak_reset_tx.exchange(false)) meter.reset_peaks();
        if (c.bit_depth == 16u) {
            for (auto &v : pcm) v *= 256;
            meter.add_block(pcm.data(), N, N, false);
            for (auto &v : pcm) v /= 256;
        } else {
            meter.add_block(pcm.data(), N, N, false);
        }

        media.clear();
        wire.clear();
        ziov.clear();
        if (zc) {
            const uint32_t K = sfp.packetize_superframe_iov(pcm.data(), sseq, static_cast<uint64_t>(target), zsegs.data(), static_cast<uint32_t>(zsegs.size()));
            uint32_t nr = 0u;
            for (uint32_t k = 0u; k < K; ++k) {
                SfTxSeg &sg = zsegs[k];
                const uint32_t ps = pkt_seq++;
                for (unsigned b = 0u; b < 4u; ++b) sg.hdr[12u + b] = static_cast<uint8_t>(ps >> (8u * b));
                ziov.push_back(TxIov{ sg.hdr, static_cast<uint16_t>(kSfTxHdrBytes), sg.data, sg.len });
                if (raid6 && r6->push_media_iov(ps, sg.hdr, static_cast<uint16_t>(kSfTxHdrBytes), sg.data, sg.len)) {
                    while (nr < zreps.size() && r6->pop_repair_iov(stream_id, sseq, static_cast<uint64_t>(target), N, zreps[nr])) {
                        ziov.push_back(TxIov{ zreps[nr].hdr, static_cast<uint16_t>(sizeof(zreps[nr].hdr)), zreps[nr].sym, zreps[nr].sym_len });
                        ++nr; ++repairs;
                    }
                }
            }
        } else {
            if (v3) sfp.packetize_superframe(pcm.data(), sseq, static_cast<uint64_t>(target), media);
            else cp.packetize_superframe(pcm.data(), sseq, static_cast<uint64_t>(target), nullptr, media);
            const uint8_t pct = adaptive ? cur.fec_overhead_pct : fec_pct_of(c.fec);
            const bool gf = (adaptive || c.fec >= Fec::Cauchy12) && pct >= 12u && c.fec != Fec::Ghost;
            const uint32_t gf_every = gf ? 100u / pct : 0u;
            for (EncodedUdpPacket &k : media) {
                if (v3) {
                    k.pkt_seq = pkt_seq++;
                    for (unsigned b = 0u; b < 4u; ++b) k.bytes[12u + b] = static_cast<uint8_t>(k.pkt_seq >> (8u * b));
                }
                wire.push_back(k);
                if (raid6) {
                    if (r6->push_media_packet(k.pkt_seq, k.bytes, k.len)) {
                        EncodedUdpPacket rep{};
                        while (r6->pop_repair_packet(stream_id, sseq, static_cast<uint64_t>(target), N, rep)) { wire.push_back(rep); ++repairs; }
                    }
                } else if (gf) {
                    gfec->push_media_packet(k.pkt_seq, k.bytes, k.len);
                    if ((k.pkt_seq + 1u) % gf_every == 0u) {
                        EncodedUdpPacket rep{};
                        if (gfec->generate_repair_packet(stream_id, sseq, static_cast<uint64_t>(target), N, rep)) { wire.push_back(rep); ++repairs; }
                    }
                }
            }
        }
        const uint32_t n_wire = static_cast<uint32_t>(zc ? ziov.size() : wire.size());
        if (monotonic_time_ns() > target + 50000LL) ++late_sends;
        ulac::hal::precise_wait_until(target, send_spin_ns);
        const bool blackout = bl0 != 0 && now0 >= bl0 && now0 < bl1;
        uint32_t sent = 0u;
        if (!blackout) {
            const uint32_t bmax = 32u, nb = (n_wire + bmax - 1u) / bmax, chunk = nb > 0u ? (n_wire + nb - 1u) / nb : 0u;
            const int64_t tb0 = monotonic_time_ns();
            for (uint32_t b = 0u, off = 0u; off < n_wire; ++b) {
                if (b > 0u) ulac::hal::precise_wait_until(tb0 + static_cast<int64_t>(b) * 75000LL, ulac::hal::kSpinNs);
                const uint32_t k = std::min(chunk, n_wire - off);
                sent += send_list(zc ? ziov.data() + off : nullptr, zc ? nullptr : wire.data() + off, k);
                off += k;
            }
            send_fail += n_wire - sent;
        }
        pkts += sent;
        if (zc) { for (const auto &w : ziov) bytes += static_cast<uint64_t>(w.hlen) + w.blen; }
        else { for (const auto &w : wire) bytes += w.len; }

        const int64_t now = monotonic_time_ns();

        /* Drain lock-free TX MIDI2 queue + 16-event redundancy retransmits + 25 ms heartbeats (0 allocs) */
        {
            const uint32_t mep = midi_key_epoch.load(std::memory_order_acquire);
            if (mep != midi_tx_epoch) {
                midi_tx_epoch = mep;
                if (midi_has_key.load(std::memory_order_acquire)) midi_tx.set_auth_key(midi_key);
                else midi_tx.clear_auth_key();
            }
            const uint64_t now_us = static_cast<uint64_t>(now / 1000LL);
            MidiOutCmd mcmd{};
            uint32_t mpushed = 0u;
            while (mpushed < 16u && tx_midi_q.pop(mcmd)) {
                const uint64_t mts = mcmd.media_ts_us != 0u ? mcmd.media_ts_us : now_us;
                (void)midi_tx.push_event(mts, mcmd.status, mcmd.data1, mcmd.data2, mcmd.port_index);
                ++mpushed;
            }
            if (mpushed > 0u) {
                midi_ever_sent = true;
                midi_tx_cnt.fetch_add(mpushed, std::memory_order_relaxed);
            }
            if (!blackout && (mpushed > 0u || midi_tx.has_pending_retransmit() || (midi_ever_sent && now >= next_midi_hb))) {
                const bool hb = (mpushed == 0u && !midi_tx.has_pending_retransmit());
                const size_t mlen = midi_tx.build_datagram(midi_dgram, sizeof(midi_dgram), now_us, hb, /*use_cl_v1=*/false);
                if (mlen > 0u) send_raw_peer(midi_dgram, static_cast<uint16_t>(mlen));
                next_midi_hb = now + static_cast<int64_t>(ULAC_MIDI_HEARTBEAT_MS) * 1000000LL;
            }
        }

        if (adaptive) {
            (void)abr.on_stream_time(static_cast<uint32_t>(std::max<int64_t>(now - t0, 0) / 1000000LL));
            const AbrDecision d = abr.on_silence(static_cast<uint32_t>(std::max<int64_t>(now - std::max(last_fb, t0), 0) / 1000000LL));
            if (d.state_level != cur.state_level || d.fec_overhead_pct != cur.fec_overhead_pct || d.enable_ghost != cur.enable_ghost) {
                cp.set_profile(static_cast<uint8_t>(d.profile), d.enable_ghost, d.ghost_delay);
                cur = d;
            }
        }
        if (!blackout && now >= next_session) {
            send_session();
            ulac::net::PtpLitePacket q{};
            q.magic = ulac::net::kPtpMagic; q.type = 1u; q.seq = ptp_seq++; q.t1_ns = monotonic_time_ns();
            uint8_t b[ulac::net::kPtpBytes];
            ulac::net::serialize_ptp_packet(q, b);
            send_raw_peer(b, static_cast<uint16_t>(sizeof(b)));
            next_session = now + 250000000LL;
        }
        if (c.transport == Transport::WiFi1200) (void)udp.send_keepalive_if_idle(peer, now, 4u, true);
        if (now >= next_meter) {
            meter.publish(msnap, static_cast<uint32_t>((now - last_meter) / 1000000LL));
            ++msnap.seq;
            tx_meter.store(msnap);
            last_meter = now;
            next_meter = now + 16666667LL;
        }
        if (now >= next_stat) {
            const double dt = static_cast<double>(now - w_prev) / 1e9;
            st.frames = f + 1u;
            st.packets = pkts;
            st.repairs = repairs;
            st.send_fail = send_fail;
            {
                const uint64_t xr = (src.shm != nullptr ? src.shm->tx.underruns.load() + src.shm->tx.overruns.load() : 0u) +
                                    (src.shm_daw != nullptr ? src.shm_daw->tx.underruns.load() + src.shm_daw->tx.overruns.load() : 0u) +
                                    (src.ring != nullptr ? src.ring->xruns() : 0u);
                st.xruns = (src.kind != AudioSource::VirtualDriver ? src.total_closes() : 0u) + (xr >= src_xr0 ? xr - src_xr0 : xr);
            }
            st.pkt_s = static_cast<double>(pkts - l_pkts) / dt;
            st.wire_mbps = static_cast<double>((bytes - l_bytes) + (pkts - l_pkts) * 66u) * 8.0 / dt / 1e6;
            st.profile = adaptive ? static_cast<uint8_t>(cur.profile) : fixed_profile;
            st.fec_pct = adaptive ? cur.fec_overhead_pct : fec_pct_of(c.fec);
            st.link_down = link_down ? 1u : 0u;
            st.rtt_us = rtt.us();
            st.src_fill_min_ms = src_fill_min < 1e17 ? src_fill_min / (RATE / 1000.0) : 0.0;
            st.src_trimmed = src.total_trimmed();
            st.late_sends = late_sends;
            src_fill_min = 1e18;
            set_msg(st.msg, "TX %u ch L%u -> %s:%u%s", CH, st.profile, c.peer_ip.c_str(), c.peer_port, blackout ? " (blackout test)" : "");
            tx_stat.store(st);
            w_prev = now; l_pkts = pkts; l_bytes = bytes;
            next_stat = now + 250000000LL;
        }
    }
    if (raid6 && !zc) {
        wire.clear();
        EncodedUdpPacket rep{};
        const uint64_t ls = seq_base + (f > 0u ? f - 1u : 0u) * N;
        while (r6->pop_repair_packet(stream_id, ls, 0u, N, rep, true)) wire.push_back(rep);
        if (!wire.empty()) (void)udp.send_batch(dst, wire.data(), static_cast<uint32_t>(wire.size()));
    }
    uint8_t bb[16];
    const size_t bl = proto::write_bye(bb, session_id);
    for (int i = 0; i < 3; ++i) { send_raw_peer(bb, static_cast<uint16_t>(bl)); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    udp.close();
    st.running = 0u;
    st.frames = f;
    set_msg(st.msg, "TX stopped after %llu frames", static_cast<unsigned long long>(f));
    tx_stat.store(st);
}

/* =================================================================================================== */
/* RX                                                                                                  */

void Engine::Impl::rx_main() {
    const EngineConfig c = snap();
    RxStat st{};
    st.running = 1u;
    st.state = static_cast<uint8_t>(EngineState::WaitingForStream);
    UdpEngine udp;
    UdpEngineConfig u{};
    u.local_port = c.listen_port;
    u.dscp = 46u;
    u.socket_buf_bytes = 4 * 1024 * 1024;
    u.bind_ip = c.primary_nic;
    u.enable_dual_path = !c.secondary_nic.empty();
    u.bind_ip_b = c.secondary_nic;
    u.secondary_local_port = c.listen_port;
    const size_t rx_mtu = std::max<size_t>(c.mtu_payload(), kChronoStdUdpBytes);
    const size_t big_mtu = std::max<size_t>(rx_mtu, 8900u);
    u.rio_slot_bytes = static_cast<uint32_t>((big_mtu + 64u + 63u) & ~static_cast<size_t>(63u));
    if (!udp.open(u)) {
        set_msg(st.msg, "RX: UDP port %u is busy or the NIC address is wrong", c.listen_port);
        st.state = static_cast<uint8_t>(EngineState::Error);
        st.running = 0u;
        rx_stat.store(st);
        return;
    }
    const bool dual = udp.is_dual_path();
    set_msg(st.msg, "RX listening on UDP %u%s", c.listen_port, dual ? " (dual path)" : "");
    rx_stat.store(st);
#if defined(_WIN32)
    struct WinRtTimerAndPowerGuard {
        bool timer_on = false;
        explicit WinRtTimerAndPowerGuard(bool hold_1ms_timer) : timer_on(hold_1ms_timer) {
            if (timer_on) timeBeginPeriod(1);
            struct LocalPowerThrottlingState {
                 ULONG Version;
                 ULONG ControlMask;
                 ULONG StateMask;
            } pts{ 1u, 0x3u /* EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION */, 0u };
            using SetProcInfoFn = BOOL(WINAPI *)(HANDLE, int, void *, DWORD);
            if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
                if (auto fn = reinterpret_cast<SetProcInfoFn>(reinterpret_cast<void *>(GetProcAddress(k32, "SetProcessInformation")))) {
                    (void)fn(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &pts, sizeof(pts));
                }
            }
        }
        ~WinRtTimerAndPowerGuard() { if (timer_on) timeEndPeriod(1); }
    } win_rt_guard(c.simple_on_air);
#endif
    ulac::hal::promote_current_thread_rt(true);
    (void)ulac::hal::disable_power_throttling_current_thread();

    const UdpDest configured_peer_dst = !c.peer_ip.empty() ? UdpEngine::resolve(UdpEndpoint{ c.peer_ip, c.peer_port }) : UdpDest{};

    ulac::sync::WorkerPool pool;
    if (c.rx_threads > 1u) pool.start(c.rx_threads, 200u);

    ulac::midi::UlacMidiRx midi_rx;
    uint32_t midi_rx_epoch = 0u;

    constexpr uint32_t kBatch = 64u;
    const size_t kSlot = u.rio_slot_bytes;
    std::vector<uint8_t> store(kBatch * kSlot + 64u);
    uint8_t *storage = store.data() + ((64u - (reinterpret_cast<uintptr_t>(store.data()) & 63u)) & 63u);
    RxDatagram dg[kBatch];
    std::vector<uint8_t> one(big_mtu + 64u);

    struct Session {
        bool on = false;
        proto::Session s{};
        UdpEndpoint peer{ "", 0u };
        UdpDest peer_dst{};
        std::unique_ptr<ChronoRxMatrix> rx;
        std::unique_ptr<PlayoutBuffer> pb;
        uint16_t ch = 0u, N = 48u;
        uint32_t rate = 48000u, reorder = 8u, rx_slots = 64u, target = 0u, start_margin = 0u, warm_frames = 300u;
        int64_t frame_ns = 1000000LL;
        int64_t N_q8 = 0;
        bool locked = true, verify = false;
        TestGenerator gen;
        std::vector<uint64_t> ref_hash;
        std::vector<int32_t> pcm, dac, out, refbuf;
        bool started = false, dac_on = false, start_pending = false, in_gap = false, gap_media_seen = false, prev_incomplete = false;
        int64_t t0 = 0, last_rx_ns = 0, dac0 = 0, pts0 = 0, held_transit = 0, complete_offset = 0, complete_min = INT64_MAX;
        uint64_t first_f = 0u, next_pop = 0u, max_f = 0u, pops = 0u, complete = 0u, exact = 0u, mismatch = 0u, pulls = 0u;
        uint64_t win_complete = 0u, win_exact = 0u, win_mismatch = 0u, win_healed_mark = 0u, win_plc_mark = 0u, plc_frames = 0u;
        int32_t max_err = 0;
        SeqTrack seq;
        SlidingMin transit{ 100000000LL };
        double transit_lp = 0.0;
        int64_t transit_lp_t = 0;
        uint32_t fill_min = 0xFFFFFFFFu;
        int64_t last_first_ns = 0, last_first_pts = 0;
        /* Auto-Calibrate (pre-reserved to 16384 in setup(): 0 RT heap allocations!) */
        bool calibrating = false;
        int64_t calib_t0 = 0;
        std::vector<uint32_t> calib_iat;
        std::vector<uint32_t> calib_scratch;
        double calibrated_ms = 0.0;
        double buffer_ms = 12.0;
        int64_t next_fb = 0;
        uint64_t fb_exp = 0u, fb_uniq = 0u, fb_plc = 0u, fb_tot = 0u;
        uint32_t win_iat_max = 0u;
        uint64_t tl_end = 0u;
        uint32_t ring_cap = 0u;
        int64_t tl_off = 0;
        bool tl_valid = false;
    };
    Session S;
    uint64_t tl_relocks = 0u, tl_fallbacks = 0u;
    int64_t tl_last_delta = 0;
    double buffer_ms = c.buffer_ms;
    bool had_session = false;
    uint64_t lifetime_gaps = 0u;

    /* Sinks: Slot 1 (primary), Slot 2 (DAW Direct), Multi-Host ASIO Subslot, Slot 3 (Broadcast Tap), Legacy Mirror, or Physical */
    ClShmHeader *shm_h = ((c.sink == AudioSink::VirtualDriver || c.simple_on_air) && shm_ok) ? shm.header() : nullptr;
    ClShmHeader *shm_daw_h = ((c.sink == AudioSink::VirtualDriver || c.simple_on_air) && shm_daw_ok) ? shm_daw.header() : nullptr;
    ClAsioMultiTxBlock *multi_tx_b = ((c.sink == AudioSink::VirtualDriver || c.simple_on_air) && multi_tx_ok) ? multi_tx.block() : nullptr;
    const uint64_t sink_ovr0 = (shm_h != nullptr ? shm_h->rx.overruns.load() : 0u) +
                               (shm_daw_h != nullptr ? shm_daw_h->rx.overruns.load() : 0u);
    LocalRing *play = ((c.sink == AudioSink::Physical || c.simple_on_air) && io.is_open()) ? &io.playback() : nullptr;
    const uint16_t sink_ch = (c.sink == AudioSink::Physical && !c.simple_on_air) ? io.channels() : static_cast<uint16_t>(CL_SHM_MAX_CH);
    const uint32_t hw_period_frames = io.is_open() ? io.burst_frames() : 0u;
    if (shm_h != nullptr) shm_h->engine_hw_period_frames.store(hw_period_frames, std::memory_order_relaxed);
    if (shm_daw_h != nullptr) shm_daw_h->engine_hw_period_frames.store(hw_period_frames, std::memory_order_relaxed);
    (void)engine_cos_xfade_q15(); /* materialize 5 ms cosine table before RT loop */

    RingServo servo;
    servo.producer = true;
    servo.elastic_broadcast = c.simple_on_air;
    BurstMeter sink_burst, sink_burst_daw;
    Meter meter;
    MeterSnapshot msnap{};
    uint64_t sink_xruns = 0u;

    /* Full-ring active-channel holdoff so inactive RX lanes (e.g. 65..256 on 64-ch stream) cost 0 SHM bandwidth
       after sweeping the 8192-sample ring once! */
    std::array<uint16_t, CL_SHM_MAX_CH> rx_lane_hold{};
    rx_lane_hold.fill(static_cast<uint16_t>((CL_SHM_RING_FRAMES / std::max<uint32_t>(1u, c.frame_size())) + 4u));
    uint64_t rx_mask_sweep_samples = 0u;

    /* Pre-allocated Simple On-Air DAW Return -> Physical Output state & PI-PLL Clock Servo (0 RT heap allocations!) */
    struct ReturnSubslotState {
        bool     primed = false;
        uint64_t xfade_old_rd = 0u;
        uint32_t xfade_pos = 240u;
        bool     xfade_from_ring = false;
        int32_t  last_l = 0;
        int32_t  last_r = 0;
        double   fill_lp = 0.0;
        BurstMeter bm;

        void reset() {
            primed = false;
            xfade_pos = 240u;
            xfade_from_ring = false;
            last_l = 0;
            last_r = 0;
            fill_lp = 0.0;
            bm = BurstMeter{};
        }
    };
    ReturnSubslotState ret_sub0, ret_sub1, ret_daw_st;
    std::vector<int32_t> ret_l_buf(196u, 0), ret_r_buf(196u, 0);
    std::vector<int32_t> phys_l_buf(196u, 0), phys_r_buf(196u, 0);
    int32_t prev_phys_l = 0, prev_phys_r = 0;
    uint32_t play_xfade_pos = 240u;
    double play_fill_lp = 0.0;
    double pi_play_int = 0.0;
    double simple_hw_ppm = 0.0;
    bool simple_pi_init = false;
    int64_t next_idle_ret_t = monotonic_time_ns() + c.frame_ns();

    auto setup = [&](const proto::Session &s, const UdpEndpoint &peer, const UdpDest &peer_dst_in) {
        /* Preserve pre-allocated heap arenas across session / Auto-Calibrate reconfigurations */
        auto prev_rx      = std::move(S.rx);
        auto prev_pb      = std::move(S.pb);
        auto prev_pcm     = std::move(S.pcm);
        auto prev_dac     = std::move(S.dac);
        auto prev_out     = std::move(S.out);
        auto prev_iat     = std::move(S.calib_iat);
        auto prev_scratch = std::move(S.calib_scratch);
        auto prev_rhash   = std::move(S.ref_hash);
        auto prev_rbuf    = std::move(S.refbuf);
        S = Session{};
        S.rx            = prev_rx ? std::move(prev_rx) : std::make_unique<ChronoRxMatrix>();
        S.pb            = prev_pb ? std::move(prev_pb) : std::make_unique<PlayoutBuffer>();
        S.pcm           = std::move(prev_pcm);
        S.dac           = std::move(prev_dac);
        S.out           = std::move(prev_out);
        S.calib_iat     = std::move(prev_iat);
        S.calib_scratch = std::move(prev_scratch);
        S.ref_hash      = std::move(prev_rhash);
        S.refbuf        = std::move(prev_rbuf);

        S.on = true;
        S.s = s;
        S.peer = peer;
        S.peer_dst = peer_dst_in.valid ? peer_dst_in : UdpEngine::resolve(peer);
        S.ch = s.channels;
        S.N = s.frame_size;
        S.rate = s.sample_rate;
        S.N_q8 = static_cast<int64_t>(S.N) * 256LL;
        S.frame_ns = static_cast<int64_t>(S.N) * 1000000000LL / static_cast<int64_t>(S.rate);
        S.warm_frames = frames_for_ns(kWarmNs, S.frame_ns);
        S.locked = c.buffer == BufferMode::Locked;
        S.buffer_ms = buffer_ms + static_cast<double>(av_delay_ms.load());
        const uint32_t smp_ms = S.rate / 1000u;
        const auto ms_frames = [&](uint32_t ms) { return frames_for_ns(static_cast<int64_t>(ms) * 1000000LL, S.frame_ns); };
        uint32_t reorder_ms = S.locked ? std::clamp(static_cast<uint32_t>(buffer_ms), 8u, 23u) - 3u : 40u;
        if (S.locked && s.transport == static_cast<uint8_t>(Transport::Jumbo8900)) reorder_ms = std::min<uint32_t>(reorder_ms, 10u);
        S.reorder = ms_frames(reorder_ms);
        const uint32_t locked_slot_ms = c.simple_on_air ? 32u : 16u;
        const uint32_t slots = std::max<uint32_t>(ms_frames(S.locked ? locked_slot_ms : 48u), S.reorder + (c.simple_on_air ? 8u : 3u));
        S.rx_slots = slots;
        const size_t mtu = s.transport == static_cast<uint8_t>(Transport::Jumbo8900) ? 8900u : (s.transport == static_cast<uint8_t>(Transport::WiFi1200) ? 1200u : 1472u);
        const bool ghost = s.fec == static_cast<uint8_t>(Fec::Ghost) || s.profile == 0xFFu;
        S.rx->configure(S.ch, S.N, s.bit_depth, true, ghost, true, slots, 256u, fec_sym_stride_for(mtu), S.rate);
        const uint32_t ring = S.locked ? (S.rate >= 96000u ? 4096u : 2048u) : (S.rate >= 96000u ? 32768u : PlayoutBuffer::kDefaultRingCapacity);
        const uint32_t av_extra = av_delay_ms.load() * smp_ms;
        uint32_t ring_av = ring;
        while (ring_av < static_cast<uint32_t>(S.buffer_ms * smp_ms) + 2u * S.N + 64u) ring_av <<= 1u;
        S.target = static_cast<uint32_t>(S.buffer_ms * smp_ms + 0.5);
        S.ring_cap = ring_av;
        const uint32_t max_dly = std::min<uint32_t>(static_cast<uint32_t>(75.0 * smp_ms) + av_extra, ring_av - S.N - 8u);
        const bool bypass = c.asrc == AsrcMode::Bypass;
        if (S.locked) S.pb->configure(S.ch, S.N, s.bit_depth, ULAC_BUFFER_LOCKED, S.target, 2u * S.N, max_dly, bypass, ring_av, S.rate);
        else S.pb->configure(S.ch, S.N, s.bit_depth, ULAC_BUFFER_ADAPTIVE, S.target, 3u * S.N, max_dly, bypass, ring_av, S.rate);
        if (pool.threads() > 1u) { S.rx->set_worker_pool(&pool); S.pb->set_worker_pool(&pool); }
        S.start_margin = S.locked ? ulac::sync::locked_start_margin_samples(S.N) : 0u;
        S.verify = c.verify && s.verify_ok != 0u;
        if (S.verify) {
            S.gen.configure(s.test_signal, S.ch, S.N, S.rate);
            const uint32_t period = s.test_signal == 2u ? 9600u / S.N : (s.test_signal == 1u ? 1u : (s.test_signal == 3u ? S.rate / S.N : 1u));
            S.ref_hash.resize(period);
            S.refbuf.assign(static_cast<size_t>(S.ch) * S.N, 0);
            for (uint32_t f = 0u; f < period; ++f) {
                S.gen.frame(f, S.refbuf.data());
                if (s.bit_depth == 16u) for (auto &v : S.refbuf) v >>= 8;
                S.ref_hash[f] = TestGenerator::hash(S.refbuf.data(), S.refbuf.size());
            }
        }
        S.pcm.assign(static_cast<size_t>(S.ch) * S.N, 0);
        S.dac.assign(static_cast<size_t>(S.ch) * S.N, 0);
        S.out.assign(static_cast<size_t>(kPatchCh) * S.N, 0);
        broadcast_lipsync.prepare_i32(S.rate, kPatchCh, 10u);
        intercom_ducker.prepare(S.rate);
        afv_tally.prepare(S.rate);
        tap_delay_buf.assign(S.out.size(), 0);
        S.calib_iat.reserve(16384u);
        S.calib_scratch.reserve(16384u);
        if (shm_h != nullptr) { shm_h->sample_rate.store(S.rate, std::memory_order_release); shm_h->active_channels.store(S.ch, std::memory_order_release); }
        if (shm_daw_h != nullptr) { shm_daw_h->sample_rate.store(S.rate, std::memory_order_release); shm_daw_h->active_channels.store(S.ch, std::memory_order_release); }
        meter.reset(S.ch);
        S.calibrating = calib_req.exchange(false) && S.locked;
        had_session = true;
    };

    auto frames_ns = [&](uint64_t f) { return static_cast<int64_t>(f) * S.frame_ns; };
    auto ref_index = [&](uint64_t f) -> size_t {
        const uint64_t g = f - S.s.seq_base / S.N;
        return static_cast<size_t>(g % S.ref_hash.size());
    };

    auto media_phase_q8 = [&](int64_t t) {
        const int64_t m = S.transit.median(t);
        if (m != INT64_MAX) {
            if (S.transit_lp_t == 0) S.transit_lp = static_cast<double>(m);
            else if (t > S.transit_lp_t) {
                const double tau = t - S.t0 < 4000000000LL ? 0.5e9 : kTransitTauNs;
                S.transit_lp += (static_cast<double>(m) - S.transit_lp) * (1.0 - std::exp(-static_cast<double>(t - S.transit_lp_t) / tau));
            }
            S.transit_lp_t = std::max(S.transit_lp_t, t);
            S.held_transit = static_cast<int64_t>(std::llround(S.transit_lp));
        }
        const int64_t media_ns = t - S.held_transit - S.complete_offset - S.pts0;
        const int64_t v = ns_to_q8(media_ns, S.rate) - static_cast<int64_t>(S.next_pop - S.first_f - 1u) * S.N_q8;
        return static_cast<int32_t>(std::clamp<int64_t>(v, -4000000LL, 4000000LL));
    };

    auto pop_one = [&]() {
        const int64_t now = monotonic_time_ns();
        const bool full = S.rx->frame_complete(S.next_pop * S.N);
        S.rx->pop_frame(S.next_pop * S.N, S.pcm.data());
        ++S.pops;
        if (full) { ++S.complete; ++S.win_complete; }
        if (full && !S.dac_on && !S.start_pending) S.complete_min = std::min(S.complete_min, now - (S.pts0 + frames_ns(S.next_pop - S.first_f)));
        if (full && S.verify) {
            const size_t ri = ref_index(S.next_pop);
            if (TestGenerator::hash(S.pcm.data(), S.pcm.size()) == S.ref_hash[ri]) { ++S.exact; ++S.win_exact; }
            else if (!S.prev_incomplete) {
                ++S.mismatch; ++S.win_mismatch;
                S.gen.frame(S.next_pop - S.s.seq_base / S.N, S.refbuf.data());
                if (S.s.bit_depth == 16u) for (auto &v : S.refbuf) v >>= 8;
                for (size_t i = 0u; i < S.refbuf.size(); ++i) S.max_err = std::max(S.max_err, std::abs(S.refbuf[i] - S.pcm[i]));
            }
        }
        if (!full) ++S.plc_frames;
        S.prev_incomplete = !full;
        if (S.next_pop >= S.first_f + S.warm_frames) {
            S.pb->push_frame(S.pcm.data(), 0u, 0);
            S.tl_end = (S.next_pop + 1u) * S.N;
            if (S.pb->in_link_gap() && full) {
                int32_t ph_next = 0;
                if (S.dac_on) { ++S.next_pop; ph_next = media_phase_q8(S.dac0 + frames_ns(S.pulls)); --S.next_pop; }
                if (ph_next > 2 * S.N_q8 || ph_next < -2 * S.N_q8) ph_next = 0;
                bool locked_tl = false;
                if (c.timeline_lock && S.tl_valid && S.dac_on) {
                    const int64_t want = static_cast<int64_t>(S.tl_end) - (static_cast<int64_t>(S.pulls) * S.N + S.tl_off);
                    const int64_t lo = static_cast<int64_t>(S.N) + 4, hi = static_cast<int64_t>(S.ring_cap) - S.N - 8;
                    if (want >= lo && want <= hi) {
                        const int64_t ph_smp = static_cast<int64_t>(S.pb->target_delay_samples()) + S.N - want;
                        if (ph_smp > -8000000 && ph_smp < 8000000) {
                            const int64_t ph_media = (static_cast<int64_t>(ph_next) + 128) >> 8;
                            tl_last_delta = (static_cast<int64_t>(S.pb->target_delay_samples()) + S.N + S.start_margin - ph_media) - want;
                            S.pb->recenter_after_gap(static_cast<int32_t>(ph_smp * 256), 0u);
                            locked_tl = true;
                            ++tl_relocks;
                        }
                    }
                    if (!locked_tl) ++tl_fallbacks;
                }
                if (!locked_tl) S.pb->recenter_after_gap(ph_next, S.start_margin);
                S.in_gap = false;
            }
            const uint32_t tgt = S.pb->target_delay_samples();
            if (!S.dac_on && !S.start_pending && S.pb->fill_samples() >= tgt + S.N / 2u) {
                const int64_t base = S.transit.get(now);
                if (base != INT64_MAX && S.complete_min != INT64_MAX) S.complete_offset = std::max<int64_t>(0, S.complete_min - base);
                const int64_t ph = media_phase_q8(now) - S.N_q8;
                const int64_t err_q8 = (static_cast<int64_t>(tgt) + S.N + S.start_margin - S.pb->fill_samples()) * 256LL - ph;
                S.dac0 = now + q8_to_ns(err_q8, S.rate);
                S.pb->set_start_margin(S.start_margin);
                S.start_pending = true;
            }
        }
        ++S.next_pop;
    };

    int64_t pull_period_ns = 1000000LL;
    int64_t next_pull_t = 0;

    struct SinkPrimingState {
        bool     primed = false;
        uint64_t rd_seen = 0u;
        uint64_t under_seen = 0u;
        bool     seen = false;

        void reset() { primed = false; seen = false; }
    };
    SinkPrimingState sink_sys, sink_daw_st, sink_phys_st;
    std::vector<int32_t> zero_frame(192u, 0);
    double sink_fill_min = 1e18;
    uint64_t sink_primes = 0u, sink_align_skips = 0u;
    double sink_meas = 0.0;

    auto sink_io_for = [&](const ClShmHeader *h, double b_est) -> uint64_t {
        uint64_t v = h != nullptr ? h->driver_io_frames.load(std::memory_order_relaxed) : 0u;
        v = std::max<uint64_t>(v, static_cast<uint64_t>(b_est));
        return v > 0u ? v : static_cast<uint64_t>(S.N) * 10u;
    };

    auto sink_prepare_slot = [&](void *base, ClShmRing &R, uint32_t chans, SinkPrimingState &ps, uint64_t iob, bool drive_servo, bool reader_self_heals) {
        const uint64_t rd = R.read_pos.load(std::memory_order_acquire), u = R.underruns.load(std::memory_order_relaxed);
        const bool consumed = ps.seen && (rd != ps.rd_seen || u != ps.under_seen);
        const bool underrun = ps.seen && u != ps.under_seen;
        ps.seen = true;
        ps.rd_seen = rd;
        ps.under_seen = u;
        if (underrun) {
            /* Only re-stuff zeros if reader does NOT self-heal its own cursorless read_seq! */
            if (!reader_self_heals) ps.primed = false;
            LV_DIAG_RECORD(chans, LV_DIAG_DOM_AUDIO_RT, LV_DIAG_EVT_XRUN, static_cast<int64_t>(u), 0);
            LV_DIAG_COUNTER_INC(LV_DIAG_CTR_AUDIO_XRUNS);
        }
        /* Keep rx.read_pos bounded if all active ASIO hosts are non-primary cursorless observers */
        const uint64_t w_now = R.write_pos.load(std::memory_order_relaxed);
        if (reader_self_heals && w_now > rd + (R.frames - 512u)) {
            const uint64_t safe_rd = w_now - elastic_shm_cushion(iob, S.N, hw_period_frames);
            R.read_pos.store(safe_rd, std::memory_order_release);
        }
        const double fill = static_cast<double>(ring_available(R));
        if (ps.primed) {
            if (drive_servo) {
                const double p = (c.simple_on_air && play != nullptr && play->ready() && io.is_playback_armed())
                                     ? simple_hw_ppm
                                     : servo.update(sink_meas, fill, iob, S.N, hw_period_frames);
                if (c.simple_on_air && play != nullptr && play->ready() && io.is_playback_armed()) {
                    servo.ppm = p;
                }
                sink_fill_min = std::min(sink_fill_min, fill);
                S.pb->set_dac_ppm(static_cast<int32_t>(std::lround(p)));
            }
            return true;
        }
        if (!consumed) { if (drive_servo) ++sink_align_skips; return false; }
        const uint64_t want = c.simple_on_air
            ? elastic_shm_cushion(iob, S.N, hw_period_frames)
            : (((iob >= 512u) ? 5u : 3u) * static_cast<uint64_t>(S.N));
        uint64_t have = ring_available(R);
        while (have + S.N <= want) {
            ring_write(base, R, chans, S.N, [&](uint32_t) -> const int32_t * { return zero_frame.data(); });
            have += S.N;
            ++sink_primes;
        }
        ps.primed = true;
        if (drive_servo) servo.reset();
        return true;
    };

    auto sink_clock_update = [&]() {
        const int64_t now = monotonic_time_ns();
        double meas = 0.0;
        if (c.simple_on_air && play != nullptr && play->ready() && io.is_playback_armed()) {
            /* In Simple On-Air, the physical soundcard (e.g. RME Fireface UCX) is the single Master Clock! */
            meas = simple_hw_ppm;
            if (shm_h != nullptr && driver_alive(*shm_h, now)) {
                sink_burst.observe(shm_h->rx.read_pos.load(std::memory_order_acquire), now);
            }
        } else if (shm_h != nullptr && driver_alive(*shm_h, now)) {
            uint64_t a = 0u; int64_t b = 0, q32 = 0;
            if (clock_read(shm_h->clock, a, b, q32) && q32 > 0) meas = (1e9 / S.rate / (static_cast<double>(q32) / 4294967296.0) - 1.0) * 1e6;
            sink_burst.observe(shm_h->rx.read_pos.load(std::memory_order_acquire), now);
        } else if (shm_daw_h != nullptr && driver_alive(*shm_daw_h, now)) {
            uint64_t a = 0u; int64_t b = 0, q32 = 0;
            if (clock_read(shm_daw_h->clock, a, b, q32) && q32 > 0) meas = (1e9 / S.rate / (static_cast<double>(q32) / 4294967296.0) - 1.0) * 1e6;
            sink_burst_daw.observe(shm_daw_h->rx.read_pos.load(std::memory_order_acquire), now);
        } else if (play != nullptr) {
            meas = io.device_clock_ppm();
            sink_burst.observe(play->ring().read_pos.load(std::memory_order_acquire), now);
        }
        if (shm_daw_h != nullptr && shm_h != nullptr && driver_alive(*shm_h, now) && driver_alive(*shm_daw_h, now)) {
            sink_burst_daw.observe(shm_daw_h->rx.read_pos.load(std::memory_order_acquire), now);
        }
        sink_meas = meas;
    };

    auto pump_simple_return = [&](uint32_t fn, const int32_t *srv_planar, uint32_t srv_ch, int64_t now) {
        if (!c.simple_on_air || fn == 0u || fn > 192u) return;
        const uint16_t ch_l = std::min<uint16_t>(simple_ret_l.load(std::memory_order_relaxed), 255u);
        const uint16_t ch_r = std::min<uint16_t>(simple_ret_r.load(std::memory_order_relaxed), 255u);
        const bool preview  = simple_direct_preview.load(std::memory_order_relaxed);
        const bool muted    = simple_mon_mute.load(std::memory_order_relaxed);

        const bool lease0_alive = (multi_tx_b != nullptr) && client_lease_alive(multi_tx_b->leases[0], now);
        const bool lease1_alive = (multi_tx_b != nullptr) && client_lease_alive(multi_tx_b->leases[1], now);
        const bool sys_hdr_alive = (shm_h != nullptr) && driver_alive(*shm_h, now);
        const bool sub0_alive = (shm_h != nullptr) && (lease0_alive || (sys_hdr_alive && !lease1_alive));
        const bool sub1_alive = (shm_h != nullptr) && (multi_tx_b != nullptr) && lease1_alive;
        const bool daw_alive  = (shm_daw_h != nullptr) && driver_alive(*shm_daw_h, now);
        simple_daw_ret_active.store(sub0_alive || sub1_alive || daw_alive, std::memory_order_relaxed);

        std::memset(ret_l_buf.data(), 0, fn * sizeof(int32_t));
        std::memset(ret_r_buf.data(), 0, fn * sizeof(int32_t));
        const auto &ftbl = engine_cos_xfade_q15();

        /* Direct 2-lane stereo return reader with elastic cushion + 5 ms cosine crossfade (128x less SHM traffic, 0 races!) */
        double primary_tx_err_samples = 0.0;
        bool have_primary_tx_err = false;
        auto drain_stereo_ring = [&](void *base,
                                     ClShmRing &ring,
                                     uint32_t drv_ch,
                                     uint32_t io_frames_hint,
                                     bool mask_on,
                                     const CL_ATOMIC(uint64_t) *tx_mask_arr,
                                     ReturnSubslotState &rs,
                                     bool track_servo_err) {
            const uint64_t wpos = ring.write_pos.load(std::memory_order_acquire);
            rs.bm.observe(wpos, now);
            const uint64_t io_n = std::max<uint64_t>(io_frames_hint,
                                                     std::max<uint64_t>(static_cast<uint64_t>(rs.bm.burst), 128ULL));
            const uint64_t target_cush = elastic_shm_cushion(io_n, fn, hw_period_frames);
            uint64_t rd = ring.read_pos.load(std::memory_order_acquire);
            uint64_t avail = (wpos >= rd) ? (wpos - rd) : 0ULL;

            if (!rs.primed) {
                if (avail < target_cush) return;
                rd = wpos - target_cush;
                ring.read_pos.store(rd, std::memory_order_release);
                avail = target_cush;
                rs.primed = true;
                rs.fill_lp = static_cast<double>(avail);
                rs.xfade_pos = 240u;
                rs.xfade_from_ring = false;
                rs.last_l = 0;
                rs.last_r = 0;
            }

            const uint64_t max_keep = std::min<uint64_t>(static_cast<uint64_t>(ring.frames) - 256ULL,
                                                         target_cush + 2ULL * io_n + 1024ULL);
            if (avail < fn || avail > max_keep || wpos < rd) {
                /* Self-healing recenter to cushion midpoint with 5 ms (240-sample) cosine crossfade! */
                if (wpos < target_cush) {
                    rs.primed = false;
                    return;
                }
                rs.xfade_old_rd = rd;
                rs.xfade_from_ring = (wpos >= rd) && ((wpos - rd) + 240ULL <= ring.frames) && (avail >= fn);
                rd = wpos - target_cush;
                ring.read_pos.store(rd, std::memory_order_release);
                avail = target_cush;
                rs.xfade_pos = 0u;
            }

            rs.fill_lp += 0.02 * (static_cast<double>(avail) - rs.fill_lp);
            if (track_servo_err && !have_primary_tx_err) {
                /* Post-burst average fill is target_cush - 0.5 * io_n */
                const double mid_fill = static_cast<double>(target_cush) - 0.5 * static_cast<double>(io_n);
                primary_tx_err_samples = mid_fill - rs.fill_lp;
                have_primary_tx_err = true;
            }

            auto ch_allowed = [&](uint16_t ch_idx) -> bool {
                if (ch_idx >= drv_ch || ch_idx >= ring.channels) return false;
                if (!mask_on || tx_mask_arr == nullptr) return true;
                return ((tx_mask_arr[ch_idx >> 6u].load(std::memory_order_relaxed) >> (ch_idx & 63u)) & 1ULL) != 0ULL;
            };
            const bool allow_l = ch_allowed(ch_l);
            const bool allow_r = ch_allowed(ch_r);
            const int32_t *lane_l = allow_l ? cl_shm_lane(base, &ring, ch_l) : nullptr;
            const int32_t *lane_r = allow_r ? cl_shm_lane(base, &ring, ch_r) : nullptr;
            const uint32_t rmask = ring.frames - 1u;

            for (uint32_t i = 0u; i < fn; ++i) {
                int32_t vl = (lane_l != nullptr) ? lane_l[(rd + i) & rmask] : 0;
                int32_t vr = (lane_r != nullptr) ? lane_r[(rd + i) & rmask] : 0;
                if (rs.xfade_pos < 240u) {
                    const int32_t w_new = ftbl[rs.xfade_pos];
                    const int32_t ol = (rs.xfade_from_ring && lane_l != nullptr) ? lane_l[(rs.xfade_old_rd + i) & rmask] : rs.last_l;
                    const int32_t or_ = (rs.xfade_from_ring && lane_r != nullptr) ? lane_r[(rs.xfade_old_rd + i) & rmask] : rs.last_r;
                    vl = static_cast<int32_t>((static_cast<int64_t>(ol) * (32768 - w_new) + static_cast<int64_t>(vl) * w_new) >> 15);
                    vr = static_cast<int32_t>((static_cast<int64_t>(or_) * (32768 - w_new) + static_cast<int64_t>(vr) * w_new) >> 15);
                    ++rs.xfade_pos;
                }
                ret_l_buf[i] = static_cast<int32_t>(std::clamp<int64_t>(static_cast<int64_t>(ret_l_buf[i]) + vl, -8388608, 8388607));
                ret_r_buf[i] = static_cast<int32_t>(std::clamp<int64_t>(static_cast<int64_t>(ret_r_buf[i]) + vr, -8388608, 8388607));
                if (i + 1u == fn) {
                    rs.last_l = vl;
                    rs.last_r = vr;
                }
            }
            ring.read_pos.store(rd + fn, std::memory_order_release);
        };

        if (daw_alive) {
            const uint32_t dch = std::min<uint32_t>(std::max<uint32_t>(shm_daw_h->driver_channels.load(std::memory_order_acquire), 2u), CL_SHM_MAX_CH);
            const uint32_t dio = shm_daw_h->driver_io_frames.load(std::memory_order_relaxed);
            const bool m_on = (shm_daw_h->daw_mask_valid.load(std::memory_order_acquire) != 0u);
            drain_stereo_ring(shm_daw_h, shm_daw_h->tx, dch, dio, m_on, shm_daw_h->daw_active_tx_mask, ret_daw_st, !sub0_alive);
        } else {
            ret_daw_st.reset();
        }

        if (sub0_alive) {
            uint32_t dch = std::min<uint32_t>(std::max<uint32_t>(shm_h->driver_channels.load(std::memory_order_acquire), 2u), CL_SHM_MAX_CH);
            uint32_t dio = shm_h->driver_io_frames.load(std::memory_order_relaxed);
            bool m_on = (shm_h->daw_mask_valid.load(std::memory_order_acquire) != 0u);
            const CL_ATOMIC(uint64_t) *m_ptr = shm_h->daw_active_tx_mask;
            if (lease0_alive) {
                const ClShmClientLease &L0 = multi_tx_b->leases[0];
                dch = std::min<uint32_t>(std::max<uint32_t>(L0.channels.load(std::memory_order_relaxed), 2u), CL_SHM_MAX_CH);
                dio = L0.io_frames.load(std::memory_order_relaxed);
                m_on = (L0.mask_valid.load(std::memory_order_acquire) != 0u);
                m_ptr = L0.active_tx_mask;
            }
            drain_stereo_ring(shm_h, shm_h->tx, dch, dio, m_on, m_ptr, ret_sub0, true);
        } else {
            ret_sub0.reset();
        }

        if (sub1_alive) {
            const ClShmClientLease &L1 = multi_tx_b->leases[1];
            const uint32_t dch = std::min<uint32_t>(std::max<uint32_t>(L1.channels.load(std::memory_order_relaxed), 2u), CL_SHM_MAX_CH);
            const uint32_t dio = L1.io_frames.load(std::memory_order_relaxed);
            const bool m_on = (L1.mask_valid.load(std::memory_order_acquire) != 0u);
            drain_stereo_ring(multi_tx_b, multi_tx_b->sub1_ring, dch, dio, m_on, L1.active_tx_mask, ret_sub1, !sub0_alive);
        } else {
            ret_sub1.reset();
        }

        int32_t daw_max_l = 0, daw_max_r = 0;
        for (uint32_t i = 0u; i < fn; ++i) {
            daw_max_l = std::max(daw_max_l, std::abs(ret_l_buf[i]));
            daw_max_r = std::max(daw_max_r, std::abs(ret_r_buf[i]));
        }
        simple_daw_pk_l.store(peak_i32_to_db10(daw_max_l), std::memory_order_relaxed);
        simple_daw_pk_r.store(peak_i32_to_db10(daw_max_r), std::memory_order_relaxed);

        if (preview) {
            std::memset(ret_l_buf.data(), 0, fn * sizeof(int32_t));
            std::memset(ret_r_buf.data(), 0, fn * sizeof(int32_t));
            if (srv_planar != nullptr && srv_ch > 0u) {
                if (srv_ch <= 2u || ch_l >= 2u || ch_r >= 2u) {
                    if (ch_l < srv_ch) std::memcpy(ret_l_buf.data(), srv_planar + static_cast<size_t>(ch_l) * fn, fn * sizeof(int32_t));
                    if (ch_r < srv_ch) std::memcpy(ret_r_buf.data(), srv_planar + static_cast<size_t>(ch_r) * fn, fn * sizeof(int32_t));
                } else {
                    const uint32_t fold_n = std::min<uint32_t>(srv_ch, 64u);
                    for (uint32_t ch = 0u; ch < fold_n; ++ch) {
                        const int32_t *sc = srv_planar + static_cast<size_t>(ch) * fn;
                        const int32_t wl = ((ch & 1u) == 0u) ? 72 : 40;
                        const int32_t wr = ((ch & 1u) == 0u) ? 40 : 72;
                        for (uint32_t i = 0u; i < fn; ++i) {
                            ret_l_buf[i] = static_cast<int32_t>(std::clamp<int64_t>(ret_l_buf[i] + ((static_cast<int64_t>(sc[i]) * wl) >> 9), -8388608, 8388607));
                            ret_r_buf[i] = static_cast<int32_t>(std::clamp<int64_t>(ret_r_buf[i] + ((static_cast<int64_t>(sc[i]) * wr) >> 9), -8388608, 8388607));
                        }
                    }
                }
            }
        }

        if (muted) {
            std::memset(ret_l_buf.data(), 0, fn * sizeof(int32_t));
            std::memset(ret_r_buf.data(), 0, fn * sizeof(int32_t));
        }

        int32_t phys_max_l = 0, phys_max_r = 0;
        for (uint32_t i = 0u; i < fn; ++i) {
            phys_max_l = std::max(phys_max_l, std::abs(ret_l_buf[i]));
            phys_max_r = std::max(phys_max_r, std::abs(ret_r_buf[i]));
        }
        simple_phys_pk_l.store(peak_i32_to_db10(phys_max_l), std::memory_order_relaxed);
        simple_phys_pk_r.store(peak_i32_to_db10(phys_max_r), std::memory_order_relaxed);

        if (simple_mon_tap.ready()) {
            ClShmRing &tr = simple_mon_tap.ring();
            if (ring_available(tr) + fn >= tr.frames) {
                tr.read_pos.fetch_add(fn, std::memory_order_acq_rel);
            }
            ring_write(simple_mon_tap.base(), tr, 2u, fn, [&](uint32_t k) -> const int32_t * {
                return k == 0u ? ret_l_buf.data() : ret_r_buf.data();
            });
        }

        if (play != nullptr && play->ready()) {
            const uint32_t pch = std::max<uint32_t>(1u, io.channels());
            const uint32_t hw_burst = hw_period_frames > 0u ? hw_period_frames : io.burst_frames();
            const uint64_t want = std::max<uint64_t>(960ULL,
                                                     2ULL * static_cast<uint64_t>(hw_burst) + 6ULL * static_cast<uint64_t>(fn));
            if (!io.is_playback_armed()) {
                uint64_t have = ring_available(play->ring());
                while (have + fn <= want) {
                    ring_write(play->base(), play->ring(), pch, fn, [&](uint32_t) -> const int32_t * { return zero_frame.data(); });
                    have += fn;
                    ++sink_primes;
                }
                ring_write(play->base(), play->ring(), pch, fn, [&](uint32_t k) -> const int32_t * {
                    return k == 0u ? ret_l_buf.data() : (k == 1u ? ret_r_buf.data() : zero_frame.data());
                });
                (void)io.arm_playback();
                play_fill_lp = static_cast<double>(ring_available(play->ring()));
                pi_play_int = 0.0;
                simple_hw_ppm = 0.0;
                simple_pi_init = true;
                play_xfade_pos = 240u;
            } else {
                /* PI-PLL Clock Servo locking CrossLink RX Playout + CrossLinkAsioV2.dll directly to RME Fireface UCX!
                   ZERO 47/48/49 step micro-ASRC jumps: every pull writes exact fn continuous samples! */
                uint64_t have = ring_available(play->ring());
                if (!simple_pi_init) {
                    play_fill_lp = static_cast<double>(have);
                    simple_pi_init = true;
                }
                const uint64_t max_play_keep = std::min<uint64_t>(static_cast<uint64_t>(play->ring().frames) - 256ULL,
                                                                  want + 3ULL * std::max<uint64_t>(hw_burst, 480ULL));
                if (have < fn) {
                    /* Extreme OS scheduling stall underflow recovery: pad back to want with 5 ms cosine fade */
                    while (have + fn <= want) {
                        ring_write(play->base(), play->ring(), pch, fn, [&](uint32_t k) -> const int32_t * {
                            if (k == 0u) { std::fill(phys_l_buf.begin(), phys_l_buf.begin() + fn, prev_phys_l); return phys_l_buf.data(); }
                            if (k == 1u) { std::fill(phys_r_buf.begin(), phys_r_buf.begin() + fn, prev_phys_r); return phys_r_buf.data(); }
                            return zero_frame.data();
                        });
                        have += fn;
                    }
                    play_fill_lp = static_cast<double>(have);
                    play_xfade_pos = 0u;
                } else if (have > max_play_keep) {
                    const uint64_t w_pl = play->ring().write_pos.load(std::memory_order_relaxed);
                    uint64_t rd_pl = play->ring().read_pos.load(std::memory_order_acquire);
                    const uint64_t target_rd = (w_pl > want) ? (w_pl - want) : 0ULL;
                    while (rd_pl < target_rd && !play->ring().read_pos.compare_exchange_weak(rd_pl, target_rd, std::memory_order_acq_rel)) {}
                    have = want;
                    play_fill_lp = static_cast<double>(want);
                    play_xfade_pos = 0u;
                }

                play_fill_lp += 0.025 * (static_cast<double>(have) - play_fill_lp);
                const double dt_s = static_cast<double>(fn) / static_cast<double>(std::max<uint32_t>(1u, S.on ? S.rate : c.sample_rate));
                /* Post-DMA average fill is want - 0.5 * burst_frames */
                const double target_avg = static_cast<double>(want) - 0.5 * static_cast<double>(hw_burst);
                const double err_play = target_avg - play_fill_lp;
                pi_play_int = std::clamp(pi_play_int + err_play * 0.018 * dt_s, -250.0, 250.0);
                simple_hw_ppm = std::clamp(io.device_clock_ppm() + 0.055 * err_play + pi_play_int, -300.0, 300.0);

                /* Fine trim (+-25 ppm) keeps DAW ASIO TX return ring centered at target cushion */
                const double tx_fine_ppm = have_primary_tx_err ? std::clamp(primary_tx_err_samples * 0.04, -25.0, 25.0) : 0.0;
                const double driver_trim_ppm = std::clamp(simple_hw_ppm + tx_fine_ppm, -300.0, 300.0);
                const int32_t trim_q16 = static_cast<int32_t>(std::clamp<int64_t>(
                    std::llround(driver_trim_ppm * 65536.0), -19660800LL, 19660800LL));
                if (shm_h != nullptr) shm_h->clock_trim_ppm_q16.store(trim_q16, std::memory_order_relaxed);
                if (shm_daw_h != nullptr) shm_daw_h->clock_trim_ppm_q16.store(trim_q16, std::memory_order_relaxed);

                for (uint32_t i = 0u; i < fn; ++i) {
                    int32_t vl = ret_l_buf[i];
                    int32_t vr = ret_r_buf[i];
                    if (play_xfade_pos < 240u) {
                        const int32_t w_new = ftbl[play_xfade_pos++];
                        vl = static_cast<int32_t>((static_cast<int64_t>(prev_phys_l) * (32768 - w_new) + static_cast<int64_t>(vl) * w_new) >> 15);
                        vr = static_cast<int32_t>((static_cast<int64_t>(prev_phys_r) * (32768 - w_new) + static_cast<int64_t>(vr) * w_new) >> 15);
                    }
                    phys_l_buf[i] = vl;
                    phys_r_buf[i] = vr;
                }
                ring_write(play->base(), play->ring(), pch, fn, [&](uint32_t k) -> const int32_t * {
                    return k == 0u ? phys_l_buf.data() : (k == 1u ? phys_r_buf.data() : zero_frame.data());
                });
            }
            prev_phys_l = ret_l_buf[fn - 1u];
            prev_phys_r = ret_r_buf[fn - 1u];
        }
    };

    auto sink_write = [&](int64_t pull_anchor_ns) {
        const PatchMap pm = owner->rx_patch().snapshot();
        const uint32_t oc = std::min<uint32_t>(sink_ch, kPatchCh);
        Patchbay::apply(pm, S.dac.data(), S.ch, S.out.data(), oc, S.N, S.N);
        if (S.s.bit_depth == 16u) for (uint32_t i = 0u; i < oc * S.N; ++i) S.out[i] *= 256;
        if (afv_tally.master_enabled()) {
            const uint32_t afv_n = std::min<uint32_t>(oc, lanvid::audio::AfvTallyController::kMaxGroups);
            for (uint32_t ch = 0u; ch < afv_n; ++ch) {
                afv_tally.process_group_i32_rt(ch, S.out.data() + static_cast<size_t>(ch) * S.N, nullptr, S.N);
            }
        }
        if (peak_reset_rx.exchange(false)) meter.reset_peaks();
        meter.add_block(S.out.data(), S.N, S.N, S.prev_incomplete);

        const int64_t now = monotonic_time_ns();

        /* Slot 3: SPMC Lock-Free Broadcast Tap ("CrossLink_Broadcast_Tap") — always live for OBS & Monitor.
         * ARCH-03: Apply Auto A/V Lip-Sync delay STRICTLY ONLY to Broadcast Tap (never to Stage/FOH/IEM/DAW)! */
        if (tap_ok) {
            const uint32_t tap_samps = static_cast<uint32_t>(oc) * S.N;
            if (broadcast_lipsync.auto_enabled() && tap_samps <= tap_delay_buf.size()) {
                std::memcpy(tap_delay_buf.data(), S.out.data(), static_cast<size_t>(tap_samps) * sizeof(int32_t));
                broadcast_lipsync.process_i32_planar_rt(tap_delay_buf.data(), oc, S.N, S.N);
                tap_publish_planar(*tap.block(), tap_delay_buf.data(), oc, S.N, S.N, S.rate, pull_anchor_ns, now);
            } else {
                tap_publish_planar(*tap.block(), S.out.data(), oc, S.N, S.N, S.rate, pull_anchor_ns, now);
            }
        }
        /* Dormant Legacy 64-ch Bus Mirror ("CrossLinkAudioBus_v1") — 0% CPU when no legacy reader is polling */
        if (legacy_ok) {
            (void)legacy_bus.mirror_rx_from_int32_24(S.out.data(), oc, S.N, S.N, legacy_bus_now_ms());
        }

        const bool sys_live = shm_h != nullptr && shm_h->driver_io_running.load(std::memory_order_acquire) != 0u && driver_alive(*shm_h, now);
        const bool daw_live = shm_daw_h != nullptr && shm_daw_h->driver_io_running.load(std::memory_order_acquire) != 0u && driver_alive(*shm_daw_h, now);

        /* Update full-ring active-channel holdoff mask for active-channel skip in CrossLinkAsioV2.dll */
        const uint16_t hold_frames = static_cast<uint16_t>((CL_SHM_RING_FRAMES + S.N - 1u) / std::max<uint32_t>(1u, S.N) + 2u);
        uint64_t rx_ch_mask[4] = {};
        const uint32_t dch_max = std::min<uint32_t>(oc, CL_SHM_MAX_CH);
        for (uint32_t k = 0u; k < dch_max; ++k) {
            const int32_t *lane_s = S.out.data() + static_cast<size_t>(k) * S.N;
            int32_t or_acc = 0;
            for (uint32_t i = 0u; i < S.N; ++i) or_acc |= lane_s[i];
            if (or_acc != 0) {
                rx_lane_hold[k] = hold_frames;
                rx_ch_mask[k >> 6u] |= (1ULL << (k & 63u));
            } else if (rx_lane_hold[k] > 0u) {
                --rx_lane_hold[k];
                if (rx_lane_hold[k] > 0u) rx_ch_mask[k >> 6u] |= (1ULL << (k & 63u));
            }
        }

        if (shm_h != nullptr) {
            for (uint32_t g = 0u; g < 4u; ++g) shm_h->channel_mask[g].store(rx_ch_mask[g], std::memory_order_relaxed);
            if (sys_live) {
                const bool self_heal_mode = c.simple_on_air && (multi_tx_b != nullptr) && (shm_h->active_client_mask.load(std::memory_order_relaxed) != 0u);
                if (sink_prepare_slot(shm_h, shm_h->rx, dch_max, sink_sys, sink_io_for(shm_h, sink_burst.burst), true, self_heal_mode)) {
                    /* Write only active/holdoff lanes into the 8 MB SHM ring; already-wiped zero lanes stay untouched! */
                    ClShmRing &R = shm_h->rx;
                    const uint64_t w = R.write_pos.load(std::memory_order_relaxed);
                    uint64_t rd = R.read_pos.load(std::memory_order_acquire);
                    if (w + S.N - rd > R.frames) {
                        const uint64_t nr = w + S.N - R.frames;
                        while (rd < nr && !R.read_pos.compare_exchange_weak(rd, nr, std::memory_order_acq_rel)) {}
                        R.overruns.fetch_add(1u, std::memory_order_relaxed);
                    }
                    const uint32_t rmask = R.frames - 1u;
                    for (uint32_t k = 0u; k < dch_max; ++k) {
                        if (((rx_ch_mask[k >> 6u] >> (k & 63u)) & 1ULL) == 0ULL && rx_mask_sweep_samples >= CL_SHM_RING_FRAMES) {
                            continue;
                        }
                        int32_t *dst_lane = cl_shm_lane(shm_h, &R, k);
                        const int32_t *src_lane = S.out.data() + static_cast<size_t>(k) * S.N;
                        for (uint32_t i = 0u; i < S.N; ++i) dst_lane[(w + i) & rmask] = src_lane[i];
                    }
                    R.write_pos.store(w + S.N, std::memory_order_release);
                    rx_mask_sweep_samples += S.N;
                    if (multi_tx_b != nullptr && rx_mask_sweep_samples >= CL_SHM_RING_FRAMES) {
                        multi_tx_b->rx_mask_ready.store(1u, std::memory_order_release);
                    }
                }
            } else {
                sink_sys.reset();
                rx_mask_sweep_samples = 0u;
                rx_lane_hold.fill(hold_frames);
                if (multi_tx_b != nullptr) multi_tx_b->rx_mask_ready.store(0u, std::memory_order_relaxed);
                if (!daw_live && !(c.simple_on_air && play != nullptr)) servo.reset();
            }
        }
        if (shm_daw_h != nullptr) {
            for (uint32_t g = 0u; g < 4u; ++g) shm_daw_h->channel_mask[g].store(rx_ch_mask[g], std::memory_order_relaxed);
            if (daw_live) {
                if (sink_prepare_slot(shm_daw_h, shm_daw_h->rx, dch_max, sink_daw_st, sink_io_for(shm_daw_h, sink_burst_daw.burst), !sys_live, false))
                    ring_write(shm_daw_h, shm_daw_h->rx, dch_max, S.N, [&](uint32_t k) -> const int32_t * { return S.out.data() + static_cast<size_t>(k) * S.N; });
            } else {
                sink_daw_st.reset();
            }
        }
        if (c.simple_on_air) {
            pump_simple_return(S.N, S.out.data(), oc, now);
        } else if (play != nullptr && play->ready()) {
            /* ARCH-05A: Apply Intercom -> IEM smooth -14 dB ducking + director talkback STRICTLY ONLY
             * to the physical IEM monitor output bus AFTER Broadcast Tap and DAW/RF64 have been published
             * (guarantees bit-exact 0.0f bleed into CrossLink_Broadcast_Tap, PGM, and RF64!). */
            if (c.iem_bus > 0u && oc >= 1u) {
                const LvIntercomIemShm *ic_shm = intercom_shm_override.load(std::memory_order_acquire);
                if (!ic_shm) ic_shm = intercom_shm_handle.view();
                if (ic_shm) {
                    (void)intercom_ducker.begin_block_rt(ic_shm, static_cast<uint64_t>(std::max<int64_t>(0, now)), S.N);
                    const uint32_t bus_idx = static_cast<uint32_t>(c.iem_bus - 1u);
                    int32_t *ol = S.out.data();
                    int32_t *or_ = (oc >= 2u) ? (S.out.data() + S.N) : nullptr;
                    intercom_ducker.apply_bus_i32_rt(lanvid::audio::AudioBusKind::IemMonitor, bus_idx, ol, or_, S.N);
                }
            }
            if (!io.is_playback_armed()) {
                /* Pre-fill LocalRing to 3*burst_frames + 3*N, write first decoded frame, then arm WASAPI Exclusive DMA (0 startup XRUNs!) */
                const uint64_t want = std::max<uint64_t>(4u * static_cast<uint64_t>(S.N),
                                                         3u * static_cast<uint64_t>(io.burst_frames()) + 3u * static_cast<uint64_t>(S.N));
                uint64_t have = ring_available(play->ring());
                while (have + S.N <= want) {
                    ring_write(play->base(), play->ring(), oc, S.N, [&](uint32_t) -> const int32_t * { return zero_frame.data(); });
                    have += S.N;
                    ++sink_primes;
                }
                ring_write(play->base(), play->ring(), oc, S.N, [&](uint32_t k) -> const int32_t * { return S.out.data() + static_cast<size_t>(k) * S.N; });
                (void)io.arm_playback();
                sink_phys_st.primed = true;
                sink_phys_st.seen = true;
                sink_phys_st.rd_seen = play->ring().read_pos.load(std::memory_order_acquire);
                sink_phys_st.under_seen = play->ring().underruns.load(std::memory_order_relaxed);
                servo.reset();
            } else if (sink_prepare_slot(play->base(), play->ring(), oc, sink_phys_st, sink_io_for(nullptr, std::max<double>(sink_burst.burst, io.burst_frames())), true, false)) {
                ring_write(play->base(), play->ring(), oc, S.N, [&](uint32_t k) -> const int32_t * { return S.out.data() + static_cast<size_t>(k) * S.N; });
            }
        }
    };

    auto do_pull = [&](int64_t t_nominal) {
        while (S.pb->fill_samples() < S.N + 8u && S.next_pop < S.max_f) pop_one();
        if (S.started && S.last_rx_ns > 0 && t_nominal - S.last_rx_ns > kGapNs && !S.in_gap) {
            S.in_gap = true;
            S.gap_media_seen = false;
            ++lifetime_gaps;
            S.pb->enter_link_gap();
        }
        if (!S.in_gap && S.started && S.pb->fill_samples() < S.N + 8u && S.next_pop >= S.max_f && t_nominal - S.last_rx_ns > S.frame_ns) {
            pop_one();
            S.max_f = std::max(S.max_f, S.next_pop - 1u);
        }
        S.pb->set_media_phase_q8(media_phase_q8(t_nominal));
        sink_clock_update();
        if (!S.in_gap && !S.pb->in_link_gap() && !S.prev_incomplete && S.pb->fill_samples() >= S.N + 4u) {
            S.tl_off = static_cast<int64_t>(S.tl_end) - static_cast<int64_t>(S.pb->fill_samples()) - static_cast<int64_t>(S.pulls) * S.N;
            S.tl_valid = true;
        }
        S.pb->pull_frame(S.dac.data());
        ++S.pulls;
        S.fill_min = std::min(S.fill_min, S.pb->fill_samples());
        sink_write(t_nominal);
    };

    auto pump_dac = [&](int64_t now) {
        if (!S.on) return;
        if (S.start_pending && now >= S.dac0) { S.start_pending = false; S.dac_on = true; next_pull_t = S.dac0; pull_period_ns = S.frame_ns; }
        if (!S.dac_on) return;
        while (now >= next_pull_t) { do_pull(next_pull_t); next_pull_t += pull_period_ns; }
    };

    auto send_feedback = [&](int64_t now) {
        if (!S.peer_dst.valid) return;
        ChronoFeedback fb{};
        const uint64_t exp = S.seq.expected() - S.fb_exp, got = S.seq.uniq() - S.fb_uniq;
        const uint64_t lost = exp > got ? exp - got : 0u;
        fb.pre_fec_loss_q16 = static_cast<uint16_t>(exp > 0u ? std::min<uint64_t>(65535u, lost * 65536u / exp) : 0u);
        const auto &rs = S.rx->stats();
        const uint64_t tot = rs.ch_frames_plc + rs.ch_frames_ghost + rs.ch_frames_primary + rs.ch_frames_fec;
        const uint64_t dt = tot - S.fb_tot;
        fb.post_fec_loss_q16 = static_cast<uint16_t>(dt > 0u ? std::min<uint64_t>(65535u, (rs.ch_frames_plc - S.fb_plc) * 65536u / dt) : 0u);
        fb.max_burst_len = static_cast<uint16_t>(std::min<uint64_t>(lost, 65535u));
        fb.jitter_p99_us = static_cast<uint16_t>(std::min<uint32_t>(S.win_iat_max, 65535u));
        fb.buffer_headroom_samples = static_cast<int32_t>(S.pb->fill_samples());
        fb.buffer_pressure_pct = static_cast<uint16_t>(S.pops < 2u * S.warm_frames ? 0u : std::min<uint32_t>(100u, S.pb->target_delay_samples() * 100u / std::max<uint32_t>(1u, static_cast<uint32_t>(75u * S.rate / 1000u))));
        uint8_t w[ulac::sync::kFeedbackBytes];
        ulac::sync::serialize_feedback(fb, w);
        TxIov iov{ w, static_cast<uint16_t>(sizeof(w)), nullptr, 0u };
        (void)udp.send_batch_iov(S.peer_dst, &iov, 1u);
        S.fb_exp = S.seq.expected(); S.fb_uniq = S.seq.uniq(); S.fb_plc = rs.ch_frames_plc; S.fb_tot = tot;
        S.win_iat_max = 0u;
        S.next_fb = now + 100000000LL;
    };

    uint64_t bytes = 0u, dgrams = 0u, l_bytes = 0u, l_dgrams = 0u;
    int64_t w_prev = monotonic_time_ns();
    RttMin rtt;
    auto snap_counters = [&]() {
        if (!S.on) return;
        const auto &rs = S.rx->stats();
        const auto &ps = S.pb->stats();
        st.channels = S.ch;
        st.profile = S.s.profile;
        st.frames = S.pops;
        st.complete = S.complete;
        st.exact = S.exact;
        st.mismatch = S.mismatch;
        st.healed = rs.packets_fec_recovered;
        st.plc_frames = S.plc_frames;
        st.raw_lost = S.seq.lost();
        st.underruns = ps.underruns;
        st.overruns = ps.overruns;
        st.max_err = S.max_err;
        st.link_gaps = lifetime_gaps;
        st.sink_primes = sink_primes;
    };
    auto end_session = [&](bool bye) {
        if (S.on) {
            snap_counters();
            S.on = false;
            st.state = static_cast<uint8_t>(bye || had_session ? EngineState::LinkGap : EngineState::WaitingForStream);
            set_msg(st.msg, "%s", bye ? "stream ended (BYE) - waiting for the sender" : "no stream - waiting");
        }
    };

    /* Zero-string hot-path packet processor (src_ip_be & src_port are plain integers!) */
    auto process = [&](const uint8_t *buf, size_t len, uint32_t src_ip_be, uint16_t src_port, int64_t rx_ns) {
        if (configured_peer_dst.valid && src_ip_be != configured_peer_dst.ip_be) {
            return;
        }
        bytes += len;
        ++dgrams;
        pump_dac(rx_ns);

        if (is_midi_wire_datagram(buf, len)) {
            ingest_rx_midi(midi_rx, midi_rx_epoch, buf, len);
            return;
        }
        if (proto::is_clnk(buf, len)) {
            proto::Session s{};
            uint32_t sid = 0u;
            if (proto::read_session(buf, len, s)) {
                const UdpDest pd{ src_ip_be, host_to_be16(src_port), true };
                if (!S.on || S.s.session_id != s.session_id || S.s.stream_id != s.stream_id) {
                    const UdpEndpoint ep{ UdpEngine::ip_string(src_ip_be), src_port };
                    setup(s, ep, pd);
                    st.state = static_cast<uint8_t>(S.calibrating ? EngineState::Calibrating : EngineState::Live);
                    set_msg(st.msg, "session from %s: %u ch %u Hz %u-bit", ep.ip.c_str(), s.channels, s.sample_rate, s.bit_depth);
                } else {
                    S.peer_dst = pd;
                    S.peer.port = src_port;
                }
            } else if (proto::read_bye(buf, len, sid)) {
                if (S.on && S.s.session_id == sid) end_session(true);
            }
            return;
        }
        ulac::net::PtpLitePacket ptp{};
        if (ulac::net::parse_ptp_packet(buf, len, ptp)) {
            if (ptp.type == 1u) {
                ptp.type = 2u; ptp.t2_ns = rx_ns; ptp.t3_ns = monotonic_time_ns();
                uint8_t rep[ulac::net::kPtpBytes];
                ulac::net::serialize_ptp_packet(ptp, rep);
                TxIov iov{ rep, static_cast<uint16_t>(sizeof(rep)), nullptr, 0u };
                (void)udp.send_batch_iov(UdpDest{ src_ip_be, host_to_be16(src_port), true }, &iov, 1u);
            } else if (ptp.type == 2u) {
                const int64_t rtt_ns = (rx_ns - ptp.t1_ns) - (ptp.t3_ns - ptp.t2_ns);
                if (rtt_ns > 0 && rtt_ns < 2000000000LL) rtt.add(rtt_ns);
            }
            return;
        }

        ChronoHeader h{};
        if (!parse_chrono_header(buf, len, h)) return;
        const bool is_fec = (h.version_flags & kFlagIsFec) != 0u;

        /* Direct Stagebox Peer auto-bootstrap (ChronoOS Container v3 / v1 / v2 without legacy CLNK SESSION) */
        if (!S.on) {
            const bool match_peer = configured_peer_dst.valid && (src_ip_be == configured_peer_dst.ip_be);
            if (!is_fec && (c.direct_stagebox || match_peer)) {
                proto::Session s{};
                const uint8_t pv = chrono_proto(h);
                s.channels = (pv == kChronoProtoVerSf && h.tile_ch_count > 0u)
                                 ? static_cast<uint16_t>(std::min<uint32_t>(256u, static_cast<uint32_t>(h.tile_ch_count) * kSfTileChannels))
                                 : c.channels;
                s.frame_size = h.frame_samples;
                s.sample_rate = c.sample_rate;
                s.profile = (c.quality == Quality::Adaptive) ? 0xFFu : static_cast<uint8_t>(c.quality);
                s.fec = static_cast<uint8_t>(c.fec);
                s.transport = static_cast<uint8_t>(c.transport);
                s.test_signal = static_cast<uint8_t>(c.test_signal);
                s.verify_ok = 0u;
                s.bit_depth = (h.version_flags & kFlagBitDepth24) != 0u ? 24u : 16u;
                s.stream_id = h.stream_id;
                s.session_id = h.stream_id;
                s.seq_base = h.sample_seq_64;
                const UdpDest pd{ src_ip_be, host_to_be16(src_port), true };
                const UdpEndpoint ep{ UdpEngine::ip_string(src_ip_be), src_port };
                setup(s, ep, pd);
                st.state = static_cast<uint8_t>(S.calibrating ? EngineState::Calibrating : EngineState::Live);
                set_msg(st.msg, "stagebox direct from %s: %u ch %u Hz %u-bit", ep.ip.c_str(), s.channels, s.sample_rate, s.bit_depth);
            } else {
                return;
            }
        }

        if (h.stream_id != S.s.stream_id) {
            /* Stream epoch change from the same Direct Stagebox peer */
            const bool match_peer = configured_peer_dst.valid && (src_ip_be == configured_peer_dst.ip_be);
            if (!is_fec && (c.direct_stagebox || match_peer)) {
                proto::Session s = S.s;
                s.stream_id = h.stream_id;
                s.session_id = h.stream_id;
                s.seq_base = h.sample_seq_64;
                setup(s, S.peer, UdpDest{ src_ip_be, host_to_be16(src_port), true });
            } else {
                return;
            }
        }

        S.last_rx_ns = rx_ns;
        const uint64_t f = h.sample_seq_64 / S.N;
        if (!S.started) {
            if (is_fec) return;
            S.started = true;
            S.t0 = rx_ns;
            S.pts0 = static_cast<int64_t>(h.capture_pts_ns);
            S.first_f = S.next_pop = S.max_f = f;
            if (S.calibrating) S.calib_t0 = rx_ns;
        }
        if (!is_fec) {
            if (!S.seq.add(h.pkt_seq)) return;
            if (S.in_gap && !S.gap_media_seen) S.gap_media_seen = true;
            if (S.in_gap && f > S.max_f && f > S.next_pop) { S.next_pop = f; S.max_f = f; S.last_first_ns = 0; }
            if (f > S.max_f || S.last_first_ns == 0) {
                const int64_t pts = static_cast<int64_t>(h.capture_pts_ns);
                S.transit.add(rx_ns, rx_ns - pts);
                if (S.last_first_ns != 0) {
                    const int64_t j = std::llabs((rx_ns - S.last_first_ns) - (pts - S.last_first_pts)) / 1000LL;
                    const uint32_t ju = static_cast<uint32_t>(std::min<int64_t>(j, 2000000000LL));
                    S.win_iat_max = std::max(S.win_iat_max, ju);
                    /* Strictly bounded to pre-reserved capacity (16384): 0 RT heap allocations! */
                    if (S.calibrating && S.calib_iat.size() < S.calib_iat.capacity()) S.calib_iat.push_back(ju);
                }
                S.last_first_ns = rx_ns;
                S.last_first_pts = pts;
                S.max_f = std::max(S.max_f, f);
            }
        }
        if (S.max_f > S.next_pop + S.rx_slots) {
            S.next_pop = S.max_f - S.reorder;
        }
        while (S.max_f >= S.next_pop + S.reorder) pop_one();
        S.rx->ingest_packet(buf, static_cast<uint16_t>(len));
        while (S.next_pop <= S.max_f && S.rx->frame_complete(S.next_pop * S.N)) pop_one();
    };

    int64_t next_probe = 0;
    uint32_t probe_seq = 0u;
    int64_t next_stat = monotonic_time_ns() + 250000000LL, next_meter = monotonic_time_ns() + 16666667LL, last_meter = monotonic_time_ns();
    uint64_t healed_mark = 0u, plc_mark = 0u;
    while (!stop.load(std::memory_order_acquire)) {
        const int64_t now = monotonic_time_ns();
        if (S.on && S.started && ulac::sync::rx_eof_expired(now - S.last_rx_ns, c.rx_eof_timeout_ms)) end_session(false);
        if (S.on && S.started && now - S.last_rx_ns > kGapNs) st.state = static_cast<uint8_t>(EngineState::LinkGap);
        if (S.on && S.dac_on && now - next_pull_t > S.frame_ns) {
            for (;;) {
                const uint32_t n = udp.recv_batch(dg, kBatch, storage, kSlot);
                for (uint32_t i = 0u; i < n; ++i) process(dg[i].data, dg[i].len, dg[i].src_ip, dg[i].src_port, dg[i].rx_ns);
                if (n < kBatch) break;
            }
        }
        if (S.on) {
            pull_period_ns = static_cast<int64_t>(std::llround(static_cast<double>(S.frame_ns) / (1.0 + servo.ppm * 1e-6)));
            st.sink_ppm = sink_meas;
        }
        pump_dac(now);
        if (c.simple_on_air && (!S.on || !S.dac_on)) {
            if (now - next_idle_ret_t > 20 * c.frame_ns()) next_idle_ret_t = now;
            while (now >= next_idle_ret_t) {
                pump_simple_return(c.frame_size(), nullptr, 0u, next_idle_ret_t);
                next_idle_ret_t += c.frame_ns();
            }
        } else if (c.simple_on_air) {
            next_idle_ret_t = now + c.frame_ns();
        }
        int64_t next_pull = now + 1000000LL;
        if (S.on && S.start_pending) next_pull = std::min(next_pull, S.dac0);
        else if (S.on && S.dac_on) next_pull = std::min(next_pull, next_pull_t);
        (void)udp.wait_readable_until(next_pull);
        if (dual) {
            for (int k = 0; k < 256; ++k) {
                UdpEndpoint src{};
                int64_t rx_ns = 0;
                int path = 0;
                const int r = udp.recv_nonblocking(one.data(), one.size(), &src, &rx_ns, &path);
                if (r <= 0) break;
                const UdpDest sd = UdpEngine::resolve(src);
                process(one.data(), static_cast<size_t>(r), sd.ip_be, src.port, rx_ns);
            }
        } else {
            for (;;) {
                const uint32_t n = udp.recv_batch(dg, kBatch, storage, kSlot);
                for (uint32_t i = 0u; i < n; ++i) process(dg[i].data, dg[i].len, dg[i].src_ip, dg[i].src_port, dg[i].rx_ns);
                if (n < kBatch) break;
            }
        }
        const int64_t t = monotonic_time_ns();
        beat();
        const bool allow_pre_probe = (c.simple_on_air || c.direct_stagebox) && !c.tx_active();
        const UdpDest probe_dst = (S.on && S.peer_dst.valid) ? S.peer_dst : (allow_pre_probe ? configured_peer_dst : UdpDest{});
        if (probe_dst.valid && t >= next_probe) {
            ulac::net::PtpLitePacket q{};
            q.magic = ulac::net::kPtpMagic; q.type = 1u; q.seq = probe_seq++; q.t1_ns = t;
            uint8_t b[ulac::net::kPtpBytes];
            ulac::net::serialize_ptp_packet(q, b);
            TxIov iov{ b, static_cast<uint16_t>(sizeof(b)), nullptr, 0u };
            (void)udp.send_batch_iov(probe_dst, &iov, 1u);
            next_probe = t + 250000000LL;
        }
        if (S.on && S.s.profile == 0xFFu && S.started && t >= S.next_fb) send_feedback(t);
        if (S.on && c.transport == Transport::WiFi1200 && !S.peer.ip.empty()) (void)udp.send_keepalive_if_idle(S.peer, t, 4u, true);
        if (!S.on && calib_req.load()) {}
        if (S.on && !S.calibrating && calib_req.exchange(false) && S.locked) { S.calibrating = true; S.calib_t0 = t; S.calib_iat.clear(); }
        if (S.on && S.calibrating && S.started && t - S.calib_t0 >= 3000000000LL) {
            /* Reuse pre-reserved calib_scratch (capacity 16384): 0 heap allocations! */
            S.calib_scratch.assign(S.calib_iat.begin(), S.calib_iat.end());
            uint32_t p999 = 0u;
            if (!S.calib_scratch.empty()) {
                const size_t k = std::min(S.calib_scratch.size() - 1u, S.calib_scratch.size() * 999u / 1000u);
                std::nth_element(S.calib_scratch.begin(), S.calib_scratch.begin() + static_cast<std::ptrdiff_t>(k), S.calib_scratch.end());
                p999 = S.calib_scratch[k];
            }
            const double ms = std::clamp(std::ceil(static_cast<double>(p999) / 1000.0 + 2.0 + 1.0), 2.0, 20.0);
            buffer_ms = ms;
            {
                std::lock_guard<std::mutex> g(cfg_m);
                cfg.buffer_ms = ms;
            }
            const proto::Session s = S.s;
            const UdpEndpoint peer = S.peer;
            const UdpDest pd = S.peer_dst;
            setup(s, peer, pd);
            S.calibrated_ms = ms;
            st.calibrated_ms = ms;
            st.state = static_cast<uint8_t>(EngineState::Live);
            set_msg(st.msg, "Auto-Calibrate: jitter p99.9 %.2f ms -> LOCKED %.0f ms", p999 / 1000.0, ms);
        }
        if (t >= next_meter) {
            meter.publish(msnap, static_cast<uint32_t>((t - last_meter) / 1000000LL));
            ++msnap.seq;
            rx_meter.store(msnap);
            last_meter = t;
            next_meter = t + 16666667LL;
        }
        if (t >= next_stat) {
            const double dt = static_cast<double>(t - w_prev) / 1e9;
            st.wire_mbps = static_cast<double>((bytes - l_bytes) + (dgrams - l_dgrams) * 66u) * 8.0 / dt / 1e6;
            st.pkt_s = static_cast<double>(dgrams - l_dgrams) / dt;
            w_prev = t; l_bytes = bytes; l_dgrams = dgrams;
            st.link_gaps = lifetime_gaps;
            if (S.on) {
                const double smp_ms = S.rate / 1000.0;
                snap_counters();
                st.fill_cur_ms = S.pb->fill_samples() / smp_ms;
                st.fill_min_ms = S.fill_min == 0xFFFFFFFFu ? 0.0 : S.fill_min / smp_ms;
                st.fill_target_ms = S.pb->target_delay_samples() / smp_ms;
                st.pll_on = c.asrc == AsrcMode::AutoPll ? 1u : 0u;
                st.pll_ppm = st.pll_on != 0u ? static_cast<double>(S.pb->pll_integrator_q32()) * 1e6 / 4294967296.0 : 0.0;
                st.sink_servo_ppm = servo.ppm;
                st.sink_fill_min_ms = sink_fill_min < 1e17 ? sink_fill_min / smp_ms : 0.0;
                st.sink_align_skips = sink_align_skips;
                st.tl_relocks = tl_relocks;
                st.tl_fallbacks = tl_fallbacks;
                st.tl_last_delta = tl_last_delta;
                sink_fill_min = 1e18;
                st.rtt_us = rtt.us();
                const uint64_t cur_ovr = (shm_h != nullptr ? shm_h->rx.overruns.load() : 0u) +
                                         (shm_daw_h != nullptr ? shm_daw_h->rx.overruns.load() : 0u);
                st.xruns = sink_xruns + (cur_ovr >= sink_ovr0 ? cur_ovr - sink_ovr0 : cur_ovr) + (play != nullptr ? play->xruns() : 0u);
                S.fill_min = 0xFFFFFFFFu;
                if (S.calibrating) st.state = static_cast<uint8_t>(EngineState::Calibrating);
                else if (S.started && t - S.last_rx_ns > kGapNs) st.state = static_cast<uint8_t>(EngineState::LinkGap);
                else if (S.started) {
                    const bool healed = st.healed != healed_mark;
                    const bool plc = st.plc_frames != plc_mark && S.dac_on;
                    if (plc) st.state = static_cast<uint8_t>(EngineState::Concealing);
                    else if (healed) st.state = static_cast<uint8_t>(EngineState::FecHealing);
                    else if (S.s.profile == 0u && S.verify && S.win_mismatch == 0u && S.win_complete > 0u && S.win_exact == S.win_complete)
                        st.state = static_cast<uint8_t>(EngineState::LiveL0BitExact);
                    else if (S.s.profile == 0u && !S.verify && S.win_complete > 0u)
                        st.state = static_cast<uint8_t>(EngineState::LiveL0BitExact);
                    else st.state = static_cast<uint8_t>(EngineState::Live);
                    set_msg(st.msg, "RX %u ch L%u from %s", S.ch, S.s.profile == 0xFFu ? 9u : S.s.profile, S.peer.ip.c_str());
                }
                healed_mark = st.healed;
                plc_mark = st.plc_frames;
                S.win_complete = S.win_exact = S.win_mismatch = 0u;
            }
            rx_stat.store(st);
            next_stat = t + 250000000LL;
        }
    }
    if ((c.simple_on_air || c.direct_stagebox) && !c.tx_active()) {
        const UdpDest bye_dst = (S.on && S.peer_dst.valid) ? S.peer_dst : configured_peer_dst;
        if (bye_dst.valid) {
            uint8_t bye_pkt[16]{};
            const size_t blen = proto::write_bye(bye_pkt, S.on ? S.s.session_id : 0u);
            TxIov iov{ bye_pkt, static_cast<uint16_t>(blen), nullptr, 0u };
            (void)udp.send_batch_iov(bye_dst, &iov, 1u);
        }
    }
    snap_counters();
    pool.stop();
    udp.close();
    st.running = 0u;
    st.state = static_cast<uint8_t>(EngineState::Idle);
    rx_stat.store(st);
}

/* =================================================================================================== */
/* discovery + process statistics                                                                      */

void Engine::Impl::disc_main() {
    DiscoverySocket ds;
    const bool ok = ds.open(proto::kDiscoveryPort);
    char host_nm[64]{};
    {
        const std::string hn = host_name();
        std::snprintf(host_nm, sizeof(host_nm), "%s", hn.c_str());
    }
    std::string rx_ip;
    rx_ip.reserve(64u);
    auto s_prev = ulac::hal::proc_sample();
    int64_t w_prev = monotonic_time_ns(), next_beacon = 0, next_proc = w_prev + 500000000LL;
    while (!stop.load(std::memory_order_acquire)) {
        const int64_t now = monotonic_time_ns();
        const PodRuntimeCfg c = snap_pod();
        const bool is_running = (owner != nullptr) && owner->running();
        if (ok && is_running && !c.is_loopback_peer && now >= next_beacon) {
            proto::Beacon b{};
            std::snprintf(b.name, sizeof(b.name), "%s", c.node_name[0] != '\0' ? c.node_name : host_nm);
            b.port = c.listen_port;
            b.mode = static_cast<uint8_t>(c.mode);
            b.channels = c.channels;
            b.node_id = node_id;
            uint8_t buf[64];
            const size_t n = proto::write_beacon(buf, b);
            ds.broadcast(buf, n, proto::kDiscoveryPort);
            next_beacon = now + 1000000000LL;
        }
        if (ok) {
            uint8_t buf[256];
            for (int k = 0; k < 32; ++k) {
                const int r = ds.recv(buf, sizeof(buf), rx_ip, 10);
                if (r <= 0) break;
                proto::Beacon b{};
                if (!proto::read_beacon(buf, static_cast<size_t>(r), b) || b.node_id == node_id) continue;
                if (b.mode == 2u && b.channels >= 64u) {
                    if (c.peer_ip_empty) stagebox_sync.update_stagebox_ip(rx_ip);
                    if (c.midi_ip_empty && c.peer_ip_empty) midi_bridge_eng.update_stagebox_ip(rx_ip, c.midi_port);
                }
                std::lock_guard<std::mutex> g(peers_m);
                bool found = false;
                for (uint32_t pi_idx = 0u; pi_idx < peer_count; ++pi_idx) {
                    PeerInfo &p = peer_slots[pi_idx];
                    if (p.ip == rx_ip && p.port == b.port) {
                        p.name.assign(b.name);
                        p.mode = b.mode;
                        p.channels = b.channels;
                        p.last_seen_ns = monotonic_time_ns();
                        p.on_air_streaming = (b.on_air_streaming != 0u);
                        p.source_kind = b.source_kind;
                        p.source_title.assign(b.source_title);
                        found = true;
                        break;
                    }
                }
                if (!found && peer_count < peer_slots.size()) {
                    PeerInfo &pi = peer_slots[peer_count];
                    pi.name.assign(b.name);
                    pi.ip.assign(rx_ip);
                    pi.port = b.port;
                    pi.mode = b.mode;
                    pi.channels = b.channels;
                    pi.last_seen_ns = monotonic_time_ns();
                    pi.on_air_streaming = (b.on_air_streaming != 0u);
                    pi.source_kind = b.source_kind;
                    pi.source_title.assign(b.source_title);
                    ++peer_count;
                }
            }
            std::lock_guard<std::mutex> g(peers_m);
            const int64_t t = monotonic_time_ns();
            uint32_t w_idx = 0u;
            for (uint32_t r_idx = 0u; r_idx < peer_count; ++r_idx) {
                if (t - peer_slots[r_idx].last_seen_ns <= 5000000000LL) {
                    if (w_idx != r_idx) std::swap(peer_slots[w_idx], peer_slots[r_idx]);
                    ++w_idx;
                }
            }
            peer_count = w_idx;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        beat();
        if (legacy_ok) legacy_bus.host_heartbeat(c.sample_rate, c.channels);
        publish_telemetry(c);
        if (now >= next_proc) {
            const auto s = ulac::hal::proc_sample();
            ProcStat p{};
            p.cpu_pct = ulac::hal::proc_cpu_pct(s_prev, s, now - w_prev);
            p.ram_mb = static_cast<double>(s.footprint_bytes) / (1024.0 * 1024.0);
            proc_stat.store(p);
            s_prev = s;
            w_prev = now;
            next_proc = now + 500000000LL;
        }
    }
    ds.close();
}

void Engine::Impl::publish_telemetry(const PodRuntimeCfg &c) {
    if (!shm_ok && !shm_daw_ok) return;
    TxStat t{};
    RxStat r{};
    (void)tx_stat.load(t);
    (void)rx_stat.load(r);
    LinkTelemetry v{};
    if (c.rx_on) v.engine_state = r.state;
    else if (t.running) v.engine_state = t.link_down ? CL_LINK_GAP : CL_LINK_LIVE;
    else v.engine_state = t.frames > 0u ? CL_LINK_IDLE : CL_LINK_STARTING;
    v.wire_mbps = (c.tx_on ? t.wire_mbps : 0.0) + (c.rx_on ? r.wire_mbps : 0.0);
    v.fill_ms = c.rx_on ? r.fill_cur_ms : 0.0;
    v.pll_ppm = c.rx_on ? r.pll_ppm : 0.0;
    v.fec_healed = static_cast<uint32_t>(r.healed);
    v.plc_frames = static_cast<uint32_t>(r.plc_frames);
    v.underruns = static_cast<uint32_t>(r.underruns + t.xruns + r.xruns);
    v.link_gaps = static_cast<uint32_t>(r.link_gaps);
    {
        std::lock_guard<std::mutex> g(peers_m);
        v.peer_count = peer_count;
    }
    const bool accept_daw_tx = c.tx_on || c.simple_on_air;
    v.flags = (accept_daw_tx ? CL_TELEM_TX : 0u) | (c.rx_on ? CL_TELEM_RX : 0u) |
              (c.tx_on && c.source == AudioSource::VirtualDriver ? CL_TELEM_MASK_APPLIED : 0u) |
              (c.simple_on_air ? CL_TELEM_SIMPLE_AIR : 0u);
    if (shm_ok) telemetry_publish(*shm.header(), v);
    if (shm_daw_ok) telemetry_publish(*shm_daw.header(), v);
}

/* =================================================================================================== */

Engine::Engine() : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    for (auto &ps : impl_->peer_slots) {
        ps.name.reserve(64u);
        ps.ip.reserve(64u);
        ps.source_title.reserve(64u);
    }
    std::random_device rd;
    impl_->node_id = rd() | 1u;
    sanitize(impl_->cfg);
    impl_->test_signal.store(static_cast<uint8_t>(impl_->cfg.test_signal));
}

Engine::~Engine() {
    impl_->passive_disc.store(false, std::memory_order_release);
    stop();
}

void Engine::start_passive_discovery() {
    Impl &I = *impl_;
    I.passive_disc.store(true, std::memory_order_release);
    if (!I.disc_th.joinable()) {
        I.stop.store(false, std::memory_order_release);
        I.disc_th = std::thread([&I]() { I.disc_main(); });
    }
}

bool Engine::virtual_driver_installed() {
#if defined(__APPLE__)
    FILE *fp = std::fopen("/Library/Audio/Plug-Ins/HAL/CrossLinkAudio.driver/Contents/Info.plist", "rb");
    if (fp == nullptr) return false;
    char buf[8192];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1u, fp);
    std::fclose(fp);
    buf[n] = '\0';
    return std::strstr(buf, "CrossLink Virtual Audio") != nullptr || std::strstr(buf, "com.crosslink.audio.v2") != nullptr;
#elif defined(_WIN32)
    return windows_driver_registered();
#else
    return false;
#endif
}

bool Engine::send_midi(uint8_t status, uint8_t data1, uint8_t data2, uint8_t port_index, uint64_t media_ts_us) noexcept {
    bool ok_br = false;
    if (impl_->midi_bridge_eng.running()) {
        ok_br = impl_->midi_bridge_eng.inject_event(status, data1, data2, port_index, media_ts_us);
    }
    MidiOutCmd cmd{};
    cmd.media_ts_us = media_ts_us;
    cmd.status = status;
    cmd.data1 = data1;
    cmd.data2 = data2;
    cmd.port_index = static_cast<uint8_t>(port_index & 0x0Fu);
    const bool ok_q = impl_->tx_midi_q.push(cmd);
    return ok_br || ok_q;
}

size_t Engine::poll_midi(ulac::midi::UlacMidiEvent *out_events, size_t max_events) noexcept {
    if (out_events == nullptr || max_events == 0u) return 0u;
    size_t n = 0u;
    while (n < max_events && impl_->rx_midi_q.pop(out_events[n])) ++n;
    if (n < max_events && impl_->midi_bridge_eng.running()) {
        n += impl_->midi_bridge_eng.poll_events(out_events + n, max_events - n);
    }
    return n;
}

void Engine::set_midi_auth_key(const uint8_t *key32, bool require_rx_auth) noexcept {
    if (key32 != nullptr) {
        std::memcpy(impl_->midi_key, key32, ULAC_MIDI_KEY_BYTES);
        impl_->midi_req_auth.store(require_rx_auth, std::memory_order_relaxed);
        impl_->midi_has_key.store(true, std::memory_order_release);
    } else {
        std::memset(impl_->midi_key, 0, ULAC_MIDI_KEY_BYTES);
        impl_->midi_req_auth.store(false, std::memory_order_relaxed);
        impl_->midi_has_key.store(false, std::memory_order_release);
    }
    impl_->midi_key_epoch.fetch_add(1u, std::memory_order_acq_rel);
    impl_->midi_bridge_eng.set_auth_key(key32, require_rx_auth);
    impl_->stagebox_sync.set_auth_key(key32, require_rx_auth);
}

bool Engine::send_bridge_midi(uint8_t status, uint8_t data1, uint8_t data2, uint8_t port_index, uint64_t media_ts_us) noexcept {
    return impl_->midi_bridge_eng.inject_event(status, data1, data2, port_index, media_ts_us);
}

size_t Engine::poll_bridge_midi(ulac::midi::UlacMidiEvent *out_events, size_t max_events) noexcept {
    return impl_->midi_bridge_eng.poll_events(out_events, max_events);
}

std::string Engine::channel_name(uint32_t ch) const {
    char nm[16]{};
    if (impl_->stagebox_sync.get_channel_name(ch, nm)) return std::string(nm);
    return std::string();
}

bool Engine::start(const EngineConfig &cfg_in) {
    stop();
    EngineConfig c = cfg_in;
    sanitize(c);
    {
        std::lock_guard<std::mutex> g(impl_->cfg_m);
        impl_->cfg = c;
    }
    control_epoch_.fetch_add(1u);
    Impl &I = *impl_;
    I.stop.store(false);
    I.av_delay_ms.store(c.av_delay_ms);
    I.test_signal.store(static_cast<uint8_t>(c.test_signal));
    I.last_error.clear();
    I.t_start = monotonic_time_ns();
    I.tx_stat.store(TxStat{});
    I.rx_stat.store(RxStat{});
    I.tx_midi_q.clear();
    I.rx_midi_q.clear();
    I.midi_tx_cnt.store(0u, std::memory_order_relaxed);
    I.midi_rx_cnt.store(0u, std::memory_order_relaxed);
    I.midi_dedup_cnt.store(0u, std::memory_order_relaxed);
    I.midi_auth_fail_cnt.store(0u, std::memory_order_relaxed);
    I.simple_ret_l.store(c.daw_return_ch_l, std::memory_order_relaxed);
    I.simple_ret_r.store(c.daw_return_ch_r, std::memory_order_relaxed);
    I.simple_direct_preview.store(c.direct_server_preview, std::memory_order_relaxed);
    I.simple_daw_ret_active.store(false, std::memory_order_relaxed);
    I.simple_daw_pk_l.store(-1200, std::memory_order_relaxed);
    I.simple_daw_pk_r.store(-1200, std::memory_order_relaxed);
    I.simple_phys_pk_l.store(-1200, std::memory_order_relaxed);
    I.simple_phys_pk_r.store(-1200, std::memory_order_relaxed);
    if (c.simple_on_air) {
        I.simple_mon_tap.init(2u, 16384u);
    }

    const uint32_t pid = static_cast<uint32_t>(current_pid());
    const int64_t now = monotonic_time_ns();
    I.drv_inst_cached.store(virtual_driver_installed(), std::memory_order_relaxed);
    I.drv_inst_next_ns.store(now + 60000000000LL, std::memory_order_relaxed);

    /* Slot 1 (System or custom named slot) + Slot 2 (parallel CrossLink_DAW_Direct when using System slot) */
    const bool want_shm = (c.tx_active() && c.source == AudioSource::VirtualDriver) ||
                          (c.rx_active() && (c.sink == AudioSink::VirtualDriver || c.simple_on_air));
    I.shm_ok = false;
    I.shm_daw_ok = false;
    I.multi_tx_ok = false;
    if (want_shm) {
        I.shm_ok = I.shm.open_slot(c.shm_name.c_str(), true);
        if (I.shm_ok) {
            ClShmHeader *h = I.shm.header();
            h->sample_rate.store(c.sample_rate, std::memory_order_release);
            h->active_channels.store(c.channels, std::memory_order_release);
            h->clock_trim_ppm_q16.store(0, std::memory_order_relaxed);
            h->engine_hw_period_frames.store(0u, std::memory_order_relaxed);
            if (c.simple_on_air) h->telem_flags.fetch_or(CL_TELEM_SIMPLE_AIR, std::memory_order_relaxed);
            else                 h->telem_flags.fetch_and(~CL_TELEM_SIMPLE_AIR, std::memory_order_relaxed);
            h->engine_pid.store(pid, std::memory_order_release);
            h->engine_heartbeat_ns.store(now, std::memory_order_release);
            if (c.tx_active() || c.simple_on_air) {
                h->tx.read_pos.store(h->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
                h->sys_tx.read_pos.store(h->sys_tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            }
        }
        const bool is_system_slot = c.shm_name.empty() || c.shm_name == CL_SHM_VIRTUAL_SYSTEM;
        if (is_system_slot) {
            I.multi_tx_ok = I.multi_tx.open_slot(CL_SHM_ASIO_MULTI_TX, true);
            if (I.multi_tx_ok) {
                ClAsioMultiTxBlock *mb = I.multi_tx.block();
                mb->rx_mask_ready.store(0u, std::memory_order_relaxed);
                if (c.tx_active() || c.simple_on_air) {
                    mb->sub1_ring.read_pos.store(mb->sub1_ring.write_pos.load(std::memory_order_acquire), std::memory_order_release);
                }
            }
        }
        if (is_system_slot && c.enable_daw_direct_slot) {
            I.shm_daw_ok = I.shm_daw.open_slot(CL_SHM_DAW_DIRECT, true);
            if (I.shm_daw_ok) {
                ClShmHeader *hd = I.shm_daw.header();
                hd->sample_rate.store(c.sample_rate, std::memory_order_release);
                hd->active_channels.store(c.channels, std::memory_order_release);
                hd->clock_trim_ppm_q16.store(0, std::memory_order_relaxed);
                hd->engine_hw_period_frames.store(0u, std::memory_order_relaxed);
                hd->engine_pid.store(pid, std::memory_order_release);
                hd->engine_heartbeat_ns.store(now, std::memory_order_release);
                if (c.tx_active() || c.simple_on_air) {
                    hd->tx.read_pos.store(hd->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
                    hd->sys_tx.read_pos.store(hd->sys_tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
                }
            }
        }
    }

    /* Slot 3 (SPMC Broadcast Tap) & Dormant Legacy 64-ch Bus Mirror: published by RX / Duplex / CIEM2 engines */
    I.tap_ok = false;
    I.legacy_ok = false;
    if (c.rx_active() || c.iem_bus > 0u) {
        if (c.enable_broadcast_tap) {
            I.tap_ok = I.tap.open_slot(CL_SHM_BROADCAST_TAP, true);
            if (I.tap_ok) {
                ClBroadcastTapBlock *tb = I.tap.block();
                /* Zero-Silence Guarantee on Slot 3 Broadcast Tap: reset write_frame_seq before publishing
                   host_pid/heartbeat so live readers (e.g. obs-lanvid) keeping the mapping open never replay
                   stale frames from a previous Engine session. */
                tb->host_heartbeat_ns.store(0, std::memory_order_release);
                tb->write_frame_seq.store(0u, std::memory_order_release);
                for (uint32_t g = 0u; g < CL_TAP_MAX_CH / 64u; ++g) {
                    tb->active_ch_mask[g].store(0ULL, std::memory_order_relaxed);
                }
                tb->sample_rate.store(c.sample_rate, std::memory_order_relaxed);
                tb->active_channels.store(c.rx_active() ? c.channels : 2u, std::memory_order_relaxed);
                tb->host_pid.store(pid, std::memory_order_release);
                tb->host_heartbeat_ns.store(now, std::memory_order_release);
            }
        }
        if (c.rx_active() && c.enable_legacy_mirror) {
            I.legacy_ok = I.legacy_bus.open(nullptr, true);
            if (I.legacy_ok) I.legacy_bus.host_heartbeat(c.sample_rate, c.channels);
        }
    }

    /* physical device */
    const bool iem_only_phys = (!c.rx_active() && c.iem_bus > 0u && c.sink == AudioSink::Physical);
    const bool simple_phys   = (c.simple_on_air && c.rx_active() && c.sink != AudioSink::None);
    const bool want_io = (c.tx_active() && (c.source == AudioSource::Physical || c.source == AudioSource::Loopback)) ||
                         (c.rx_active() && c.sink == AudioSink::Physical) || iem_only_phys || simple_phys;
    if (want_io) {
        AudioIoConfig a{};
        a.sample_rate = c.sample_rate;
        a.channels = (iem_only_phys || simple_phys) ? std::max<uint16_t>(2u, c.physical_channels) : c.physical_channels;
        if (simple_phys) a.channels = 2u;
        a.frames_per_callback = iem_only_phys ? 24u : c.frame_size();
        a.input = !simple_phys && c.tx_active() && c.source == AudioSource::Physical;
        /* Feedback Loop Guard: in Duplex mode, capturing Windows default render Loopback while simultaneously
           playing RX into the same default render device causes instant 0 dBFS digital feedback screech! */
        const bool loopback_self_loop = (!simple_phys && c.tx_active() && c.source == AudioSource::Loopback &&
                                         c.rx_active() && c.sink == AudioSink::Physical && !iem_only_phys &&
                                         c.physical_device.empty());
        a.output = ((c.rx_active() && c.sink == AudioSink::Physical) || iem_only_phys || simple_phys) && !loopback_self_loop;
        a.loopback = !simple_phys && c.tx_active() && c.source == AudioSource::Loopback;
        a.defer_output_dma = true;
        a.backend = c.physical_backend;
        a.device = c.physical_device;
        std::string err;
        bool io_ok = I.io.open(a, err);
        if (!io_ok && simple_phys && a.backend == "wasapi-exclusive") {
            a.backend = "wasapi-shared";
            io_ok = I.io.open(a, err);
        }
        if (!io_ok && !simple_phys) {
            I.last_error = err;
            RxStat r{};
            r.state = static_cast<uint8_t>(EngineState::Error);
            set_msg(r.msg, "%s", err.c_str());
            I.rx_stat.store(r);
            return false;
        }
        if (!io_ok && simple_phys) {
            I.last_error = err;
        }
    }

    /* Resolve shared Tandem HMAC-SHA256-64 key (explicit hex -> set_midi_auth_key -> env -> bootstrap seed) */
    uint8_t shared_key[CHRONO_TANDEM_KEY_BYTES]{};
    bool have_shared_key = true;
    chrono::tandem::derive_default_tandem_key(shared_key);
    if (const char *env_hex = std::getenv("CHRONO_TANDEM_KEY_HEX")) {
        (void)chrono::tandem::parse_key_hex32(env_hex, shared_key);
    }
    if (I.midi_has_key.load(std::memory_order_acquire)) {
        std::memcpy(shared_key, I.midi_key, CHRONO_TANDEM_KEY_BYTES);
    }
    if (!c.tandem_key_hex.empty()) {
        (void)chrono::tandem::parse_key_hex32(c.tandem_key_hex.c_str(), shared_key);
    }

    /* Start v1.2.0-unified Stagebox CSPL2 (:50211) Name Sync & CIEM2 (:50212) Personal Stage Monitor */
    const bool is_local_loopback_test = (c.peer_ip == "127.0.0.1" && c.peer_port != CHRONO_PORT_SPLIT_TX_A &&
                                         c.cspl2_port == CHRONO_PORT_MANIFEST && c.iem_bus == 0u && !c.direct_stagebox);
    if ((c.cspl2_sync || c.iem_bus > 0u) && !is_local_loopback_test) {
        StageboxSyncConfig sc{};
        sc.cspl2_enabled     = c.cspl2_sync;
        sc.require_hmac      = c.midi_require_hmac;
        sc.cspl2_port        = c.cspl2_port;
        sc.iem_bus           = c.iem_bus;
        sc.iem_frame_samples = 24u;
        sc.iem_profile       = static_cast<uint8_t>(std::min<uint8_t>(static_cast<uint8_t>(c.quality), 2u));
        sc.iem_port          = c.iem_port;
        sc.stagebox_ip       = !c.peer_ip.empty() ? c.peer_ip : c.midi_stagebox_ip;
        std::memcpy(sc.key32, shared_key, CHRONO_TANDEM_KEY_BYTES);
        sc.has_key           = have_shared_key;
        sc.tap_block         = I.tap_ok ? I.tap.block() : nullptr;
        const uint32_t iem_sr = c.sample_rate;
        const bool feed_iem_out = !c.rx_active();
        if (feed_iem_out) {
            sc.on_iem_stereo = [&I, iem_sr, iem_only_phys](const int32_t *l, const int32_t *r, uint32_t frames) {
                const int64_t t_now = monotonic_time_ns();
                if (I.tap_ok && frames <= 192u) {
                    int32_t planar[2 * 192];
                    std::memcpy(&planar[0], l, frames * sizeof(int32_t));
                    std::memcpy(&planar[frames], r, frames * sizeof(int32_t));
                    tap_publish_planar(*I.tap.block(), planar, 2u, frames, frames, iem_sr, t_now, t_now);
                }
                if (iem_only_phys && I.io.is_open() && I.io.playback().ready()) {
                    LocalRing &pr = I.io.playback();
                    const uint32_t pch = std::max<uint32_t>(2u, I.io.channels());
                    ring_write(pr.base(), pr.ring(), pch, frames, [&](uint32_t ch) -> const int32_t * {
                        return ch == 0u ? l : (ch == 1u ? r : nullptr);
                    });
                    if (!I.io.is_playback_armed()) {
                        const uint64_t want = std::max<uint64_t>(96u, 3u * static_cast<uint64_t>(I.io.burst_frames()));
                        if (ring_available(pr.ring()) >= want) (void)I.io.arm_playback();
                    }
                }
            };
        }
        (void)I.stagebox_sync.start(sc);
    }

    /* Start v1.2.0-unified Built-in Virtual MIDI Loopback <-> LAN MIDI2 (:50215) Hub Bridge */
    if (c.midi_bridge) {
        MidiBridgeConfig mc{};
        mc.enabled      = true;
        mc.mode         = c.midi_mode;
        mc.multicast    = c.midi_multicast;
        mc.require_hmac = c.midi_require_hmac;
        mc.hub_port     = c.midi_port;
        mc.sample_rate  = c.sample_rate;
        mc.buffer_ms    = c.buffer_ms;
        mc.stagebox_ip  = !c.midi_stagebox_ip.empty() ? c.midi_stagebox_ip : c.peer_ip;
        mc.local_nic_ip = c.primary_nic;
        mc.port_in      = c.midi_port_in;
        mc.port_out     = c.midi_port_out;
        mc.node_name    = c.node_name.empty() ? "CrossLink" : c.node_name;
        std::memcpy(mc.key32, shared_key, ULAC_MIDI_KEY_BYTES);
        mc.has_key      = have_shared_key;
        (void)I.midi_bridge_eng.start(mc);
    }
    running_.store(true, std::memory_order_release);
    if (c.tx_active()) I.tx_th = std::thread([&I]() { I.tx_main(); });
    if (c.rx_active()) I.rx_th = std::thread([&I]() { I.rx_main(); });
    if (!I.disc_th.joinable()) I.disc_th = std::thread([&I]() { I.disc_main(); });
    return true;
}

void Engine::stop() {
    Impl &I = *impl_;
    if (!running_.load() && !I.tx_th.joinable() && !I.rx_th.joinable() && !I.disc_th.joinable()) return;
    I.stop.store(true, std::memory_order_release);
    I.midi_bridge_eng.stop();
    I.stagebox_sync.stop();
    if (I.tx_th.joinable()) I.tx_th.join();
    if (I.rx_th.joinable()) I.rx_th.join();
    if (I.disc_th.joinable()) I.disc_th.join();
    I.io.close();
    if (I.shm_ok) {
        I.shm.header()->clock_trim_ppm_q16.store(0, std::memory_order_relaxed);
        I.shm.header()->engine_hw_period_frames.store(0u, std::memory_order_relaxed);
        I.shm.header()->engine_pid.store(0u, std::memory_order_release);
        I.shm.close();
        I.shm_ok = false;
    }
    if (I.shm_daw_ok) {
        I.shm_daw.header()->clock_trim_ppm_q16.store(0, std::memory_order_relaxed);
        I.shm_daw.header()->engine_hw_period_frames.store(0u, std::memory_order_relaxed);
        I.shm_daw.header()->engine_pid.store(0u, std::memory_order_release);
        I.shm_daw.close();
        I.shm_daw_ok = false;
    }
    if (I.multi_tx_ok) {
        I.multi_tx.block()->rx_mask_ready.store(0u, std::memory_order_release);
        I.multi_tx.close();
        I.multi_tx_ok = false;
    }
    if (I.tap_ok) {
        I.tap.block()->host_pid.store(0u, std::memory_order_release);
        I.tap.close();
        I.tap_ok = false;
    }
    I.tally_poller.close();
    I.intercom_shm_handle.close();
    I.afv_tally.close_system_shm();
    if (I.legacy_ok) {
        I.legacy_bus.close();
        I.legacy_ok = false;
    }
    running_.store(false, std::memory_order_release);
    control_epoch_.fetch_add(1u);
    if (I.passive_disc.load(std::memory_order_acquire)) {
        I.stop.store(false, std::memory_order_release);
        I.disc_th = std::thread([&I]() { I.disc_main(); });
    }
}

EngineConfig Engine::config() const { return impl_->snap(); }

void Engine::set_config(const EngineConfig &in) {
    EngineConfig c = in;
    sanitize(c);
    EngineConfig old = impl_->snap();
    control_epoch_.fetch_add(1u);
    impl_->av_delay_ms.store(c.av_delay_ms);
    impl_->broadcast_lipsync.set_auto_enabled(c.auto_av_lipsync);
    impl_->afv_tally.set_master_enabled(c.afv_auto_mix);
    impl_->test_signal.store(static_cast<uint8_t>(c.test_signal));
    impl_->simple_ret_l.store(c.daw_return_ch_l, std::memory_order_relaxed);
    impl_->simple_ret_r.store(c.daw_return_ch_r, std::memory_order_relaxed);
    impl_->simple_direct_preview.store(c.direct_server_preview, std::memory_order_relaxed);
    const bool same = old.mode == c.mode && old.channels == c.channels && old.sample_rate == c.sample_rate && old.bit_depth == c.bit_depth &&
                      old.simple_on_air == c.simple_on_air &&
                      old.quality == c.quality && old.transport == c.transport && old.fec == c.fec && old.buffer == c.buffer &&
                      old.buffer_ms == c.buffer_ms && old.asrc == c.asrc && old.tx_threads == c.tx_threads && old.rx_threads == c.rx_threads &&
                      old.peer_ip == c.peer_ip && old.peer_port == c.peer_port && old.listen_port == c.listen_port &&
                      old.primary_nic == c.primary_nic && old.secondary_nic == c.secondary_nic && old.peer_ip_b == c.peer_ip_b &&
                      old.source == c.source && old.sink == c.sink && old.physical_device == c.physical_device &&
                      old.physical_backend == c.physical_backend && old.physical_channels == c.physical_channels &&
                      old.duration_s == c.duration_s && old.tx_blackout_ms == c.tx_blackout_ms && old.timeline_lock == c.timeline_lock &&
                      old.frame_samples == c.frame_samples && old.prewarm_ms == c.prewarm_ms && old.shm_name == c.shm_name &&
                      old.direct_stagebox == c.direct_stagebox && old.enable_daw_direct_slot == c.enable_daw_direct_slot &&
                      old.enable_broadcast_tap == c.enable_broadcast_tap && old.enable_legacy_mirror == c.enable_legacy_mirror &&
                      old.cspl2_sync == c.cspl2_sync && old.cspl2_port == c.cspl2_port &&
                      old.midi_bridge == c.midi_bridge && old.midi_mode == c.midi_mode &&
                      old.midi_multicast == c.midi_multicast && old.midi_require_hmac == c.midi_require_hmac &&
                      old.midi_port == c.midi_port && old.midi_stagebox_ip == c.midi_stagebox_ip &&
                      old.midi_port_in == c.midi_port_in && old.midi_port_out == c.midi_port_out &&
                      old.iem_bus == c.iem_bus && old.iem_port == c.iem_port && old.tandem_key_hex == c.tandem_key_hex;
    {
        std::lock_guard<std::mutex> g(impl_->cfg_m);
        impl_->cfg = c;
    }
    if (running() && !same) start(c);
}

bool Engine::request_auto_calibrate() {
    control_epoch_.fetch_add(1u);
    const Impl::PodRuntimeCfg c = impl_->snap_pod();
    if (!c.rx_on || c.buffer != BufferMode::Locked) return false;
    impl_->calib_req.store(true);
    return true;
}

EngineStatus Engine::status() const {
    const Impl &I = *impl_;
    EngineStatus s{};
    TxStat t{};
    RxStat r{};
    ProcStat p{};
    (void)I.tx_stat.load(t);
    (void)I.rx_stat.load(r);
    (void)I.proc_stat.load(p);
    const Impl::PodRuntimeCfg c = I.snap_pod();
    const int64_t now = monotonic_time_ns();
    s.running = running();
    if (now >= I.drv_inst_next_ns.load(std::memory_order_relaxed)) {
        I.drv_inst_cached.store(virtual_driver_installed(), std::memory_order_relaxed);
        I.drv_inst_next_ns.store(now + 5000000000LL, std::memory_order_relaxed);
    }
    s.driver_installed = I.drv_inst_cached.load(std::memory_order_relaxed);
    s.broadcast_tap_active = I.tap_ok;
    s.legacy_mirror_active = I.legacy_ok && I.legacy_bus.reader_active(legacy_bus_now_ms());
    s.lipsync = I.broadcast_lipsync.status();
    s.intercom_iem = I.intercom_ducker.status();
    s.afv_tally = I.afv_tally.status();
    s.simple_on_air_active   = s.running && c.simple_on_air;
    s.daw_return_active      = I.simple_daw_ret_active.load(std::memory_order_relaxed);
    s.daw_return_peak_l_db10 = I.simple_daw_pk_l.load(std::memory_order_relaxed);
    s.daw_return_peak_r_db10 = I.simple_daw_pk_r.load(std::memory_order_relaxed);
    s.phys_out_peak_l_db10   = I.simple_phys_pk_l.load(std::memory_order_relaxed);
    s.phys_out_peak_r_db10   = I.simple_phys_pk_r.load(std::memory_order_relaxed);

    ClShmHeader *h = I.shm_ok ? I.shm.header() : nullptr;
    if (h == nullptr) {
        if (now >= I.idle_probe_next_ns.load(std::memory_order_relaxed)) {
            bool rdy = false;
            uint32_t cli = 0u;
            ShmMapping probe;
            if (probe.open_slot(c.shm_name, false)) {
                rdy = driver_alive(*probe.header(), now);
                cli = probe.header()->driver_io_running.load(std::memory_order_relaxed);
                probe.close();
            }
            I.idle_probe_ready.store(rdy, std::memory_order_relaxed);
            I.idle_probe_clients.store(cli, std::memory_order_relaxed);
            I.idle_probe_next_ns.store(now + 500000000LL, std::memory_order_relaxed);
        }
        s.driver_ready = I.idle_probe_ready.load(std::memory_order_relaxed);
        s.driver_io_clients = I.idle_probe_clients.load(std::memory_order_relaxed);
    } else {
        std::snprintf(s.bus_name, sizeof(s.bus_name), "%s", c.shm_name[0] == '\0' ? "system" : c.shm_name);
        s.driver_ready = driver_alive(*h, now);
        s.driver_io_clients = h->driver_io_running.load();
        uint64_t a = 0u;
        int64_t b = 0, q32 = 0;
        if (clock_read(h->clock, a, b, q32) && q32 > 0) s.driver_clock_ppm = (1e9 / c.sample_rate / (static_cast<double>(q32) / 4294967296.0) - 1.0) * 1e6;
    }
    if (I.shm_daw_ok) {
        s.daw_direct_ready = driver_alive(*I.shm_daw.header(), now);
    }
    s.device_clock_ppm = I.io.is_open() ? I.io.device_clock_ppm() : 0.0;
    if (I.io.is_open()) std::snprintf(s.device_info, sizeof(s.device_info), "%s", I.io.describe_cstr());
    s.xruns = t.xruns + r.xruns + (I.io.is_open() ? I.io.device_xruns() : 0u);
    s.tx_frames = t.frames; s.tx_packets = t.packets; s.tx_repairs = t.repairs; s.tx_send_fail = t.send_fail;
    s.tx_wire_mbps = t.wire_mbps; s.tx_pkt_s = t.pkt_s; s.tx_profile = t.profile; s.tx_fec_pct = t.fec_pct; s.tx_link_down = t.link_down != 0u;
    s.rx_frames = r.frames; s.rx_complete = r.complete; s.rx_exact = r.exact; s.rx_mismatch = r.mismatch; s.rx_healed = r.healed;
    s.rx_plc_frames = r.plc_frames; s.rx_raw_lost = r.raw_lost; s.rx_sink_primes = r.sink_primes; s.rx_underruns = r.underruns; s.rx_overruns = r.overruns;
    s.rx_link_gaps = r.link_gaps; s.rx_max_err = r.max_err; s.rx_wire_mbps = r.wire_mbps; s.rx_pkt_s = r.pkt_s;
    s.fill_min_ms = r.fill_min_ms; s.fill_cur_ms = r.fill_cur_ms; s.fill_target_ms = r.fill_target_ms; s.pll_ppm = r.pll_ppm; s.pll_active = r.pll_on != 0u;
    s.tx_servo_ppm = t.servo_ppm; s.tx_src_fill_min_ms = t.src_fill_min_ms; s.rx_sink_servo_ppm = r.sink_servo_ppm; s.rx_sink_fill_min_ms = r.sink_fill_min_ms;
    s.tx_src_trimmed = t.src_trimmed; s.tx_late_sends = t.late_sends; s.rx_sink_align_skips = r.sink_align_skips;
    s.rx_tl_relocks = r.tl_relocks; s.rx_tl_fallbacks = r.tl_fallbacks; s.rx_tl_last_delta = r.tl_last_delta;
    s.rtt_us = r.rtt_us; s.calibrated_ms = r.calibrated_ms; s.rx_channels = r.channels; s.rx_profile = r.profile;
    s.midi_tx_events = I.midi_tx_cnt.load(std::memory_order_relaxed);
    s.midi_rx_events = I.midi_rx_cnt.load(std::memory_order_relaxed);
    s.midi_rx_dedup = I.midi_dedup_cnt.load(std::memory_order_relaxed);
    s.midi_auth_failures = I.midi_auth_fail_cnt.load(std::memory_order_relaxed);
    s.midi_bridge = I.midi_bridge_eng.stats();
    s.stagebox = I.stagebox_sync.stats();
    s.cpu_pct = p.cpu_pct;
    s.ram_mb = p.ram_mb;
    s.uptime_s = running() ? static_cast<double>(now - I.t_start) / 1e9 : 0.0;
    if (!running()) {
        s.state = I.last_error.empty() ? EngineState::Idle : EngineState::Error;
        set_msg(s.message, "%s", I.last_error.empty() ? "idle" : I.last_error.c_str());
    } else if (c.rx_on) {
        s.state = static_cast<EngineState>(r.state);
        set_msg(s.message, "%s", r.msg);
        if (c.tx_on && t.msg[0] != '\0' && r.state == static_cast<uint8_t>(EngineState::WaitingForStream)) set_msg(s.message, "%s", t.msg);
    } else {
        if (t.running) s.state = t.link_down ? EngineState::LinkGap : EngineState::Live;
        else if (t.frames > 0u) s.state = EngineState::Idle;
        else s.state = t.msg[0] != '\0' ? EngineState::Error : EngineState::Starting;
        set_msg(s.message, "%s", t.msg);
        s.rtt_us = t.rtt_us;
    }
    return s;
}

void Engine::meters(MeterSnapshot &out, bool tx_side) const {
    if (!(tx_side ? impl_->tx_meter : impl_->rx_meter).load(out)) out.channels = 0u;
}

void Engine::reset_peaks() {
    control_epoch_.fetch_add(1u);
    impl_->peak_reset_tx.store(true);
    impl_->peak_reset_rx.store(true);
}

std::vector<PeerInfo> Engine::peers() const {
    std::lock_guard<std::mutex> g(impl_->peers_m);
    return std::vector<PeerInfo>(impl_->peer_slots.begin(), impl_->peer_slots.begin() + impl_->peer_count);
}

bool Engine::connect_peer(size_t index) {
    PeerInfo p;
    {
        std::lock_guard<std::mutex> g(impl_->peers_m);
        if (index >= impl_->peer_count) return false;
        p = impl_->peer_slots[index];
    }
    EngineConfig c = impl_->snap();
    c.peer_ip = p.ip;
    c.peer_port = p.port;
    control_epoch_.fetch_add(1u);
    std::lock_guard<std::mutex> g(impl_->cfg_m);
    impl_->cfg = c;
    return true;
}

void Engine::set_simple_return_routing(uint16_t ch_l, uint16_t ch_r, bool direct_preview, bool muted) noexcept {
    const uint16_t cl = std::min<uint16_t>(ch_l, 255u);
    const uint16_t cr = std::min<uint16_t>(ch_r, 255u);
    impl_->simple_ret_l.store(cl, std::memory_order_relaxed);
    impl_->simple_ret_r.store(cr, std::memory_order_relaxed);
    impl_->simple_direct_preview.store(direct_preview, std::memory_order_relaxed);
    impl_->simple_mon_mute.store(muted, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> g(impl_->cfg_m);
        impl_->cfg.daw_return_ch_l = cl;
        impl_->cfg.daw_return_ch_r = cr;
        impl_->cfg.direct_server_preview = direct_preview;
    }
    control_epoch_.fetch_add(1u, std::memory_order_relaxed);
}

uint32_t Engine::pull_simple_monitor_tap(int32_t *out_l, int32_t *out_r, uint32_t max_frames) noexcept {
    if (!impl_->simple_mon_tap.ready() || max_frames == 0u) return 0u;
    return ring_read(impl_->simple_mon_tap.base(), impl_->simple_mon_tap.ring(), 2u, max_frames,
                     [out_l, out_r](uint32_t k) { return k == 0u ? out_l : out_r; });
}

void Engine::set_auto_av_lipsync(bool on) noexcept {
    control_epoch_.fetch_add(1u, std::memory_order_relaxed);
    impl_->broadcast_lipsync.set_auto_enabled(on);
    std::lock_guard<std::mutex> g(impl_->cfg_m);
    impl_->cfg.auto_av_lipsync = on;
}

bool Engine::auto_av_lipsync() const noexcept {
    return impl_->broadcast_lipsync.auto_enabled();
}

bool Engine::poll_tally_arb_lipsync(uint64_t now_ns) noexcept {
    const uint64_t t_ns = (now_ns != 0u) ? now_ns : static_cast<uint64_t>(std::max<int64_t>(0, monotonic_time_ns()));
    return impl_->tally_poller.poll(impl_->broadcast_lipsync, t_ns);
}

bool Engine::poll_tally_arb_lipsync_from(const LvTallyArbShm *shm, uint64_t now_ns) noexcept {
    return impl_->broadcast_lipsync.poll_tally_arb_shm(shm, now_ns);
}

lanvid::audio::LipSyncStatus Engine::lipsync_status() const noexcept {
    return impl_->broadcast_lipsync.status();
}

lanvid::audio::BroadcastBusLipSyncDelay &Engine::broadcast_lipsync() noexcept {
    return impl_->broadcast_lipsync;
}

bool Engine::open_intercom_shm(bool create_if_missing) noexcept {
    const uint32_t sr = impl_->snap_pod().sample_rate;
    return impl_->intercom_shm_handle.open(create_if_missing, sr ? sr : 48000u);
}

void Engine::close_intercom_shm() noexcept {
    impl_->intercom_shm_handle.close();
}

void Engine::set_intercom_shm_for_test(const LvIntercomIemShm *shm) noexcept {
    impl_->intercom_shm_override.store(shm, std::memory_order_release);
}

void Engine::process_iem_monitor_bus_rt(lanvid::audio::AudioBusKind kind, uint32_t bus_idx,
                                        float *l, float *r, uint32_t frames, uint64_t now_ns) noexcept {
    const LvIntercomIemShm *ic_shm = impl_->intercom_shm_override.load(std::memory_order_acquire);
    if (!ic_shm) ic_shm = impl_->intercom_shm_handle.view();
    if (!ic_shm) return;
    const uint64_t ts = (now_ns != 0ULL) ? now_ns : static_cast<uint64_t>(std::max<int64_t>(0, monotonic_time_ns()));
    (void)impl_->intercom_ducker.begin_block_rt(ic_shm, ts, frames);
    impl_->intercom_ducker.apply_bus_stereo_rt(kind, bus_idx, l, r, frames);
}

void Engine::process_iem_monitor_bus_i32_rt(lanvid::audio::AudioBusKind kind, uint32_t bus_idx,
                                            int32_t *l, int32_t *r, uint32_t frames, uint64_t now_ns) noexcept {
    const LvIntercomIemShm *ic_shm = impl_->intercom_shm_override.load(std::memory_order_acquire);
    if (!ic_shm) ic_shm = impl_->intercom_shm_handle.view();
    if (!ic_shm) return;
    const uint64_t ts = (now_ns != 0ULL) ? now_ns : static_cast<uint64_t>(std::max<int64_t>(0, monotonic_time_ns()));
    (void)impl_->intercom_ducker.begin_block_rt(ic_shm, ts, frames);
    impl_->intercom_ducker.apply_bus_i32_rt(kind, bus_idx, l, r, frames);
}

lanvid::audio::IntercomIemDucker &Engine::intercom_ducker() noexcept {
    return impl_->intercom_ducker;
}

lanvid::audio::IntercomIemStatus Engine::intercom_iem_status() const noexcept {
    return impl_->intercom_ducker.status();
}

void Engine::set_afv_tally_master_enabled(bool on) noexcept {
    control_epoch_.fetch_add(1u, std::memory_order_relaxed);
    impl_->afv_tally.set_master_enabled(on);
    std::lock_guard<std::mutex> g(impl_->cfg_m);
    impl_->cfg.afv_auto_mix = on;
}

bool Engine::afv_tally_master_enabled() const noexcept {
    return impl_->afv_tally.master_enabled();
}

void Engine::set_afv_tally_group(uint32_t group, const lanvid::audio::AfvGroupConfig &cfg) noexcept {
    control_epoch_.fetch_add(1u, std::memory_order_relaxed);
    impl_->afv_tally.set_group_config(group, cfg);
}

lanvid::audio::AfvGroupConfig Engine::afv_tally_group(uint32_t group) const noexcept {
    return impl_->afv_tally.group_config(group);
}

void Engine::notify_manual_fader_move(uint32_t group) noexcept {
    impl_->afv_tally.notify_manual_fader_move(group);
}

bool Engine::is_afv_manual_override(uint32_t group) const noexcept {
    return impl_->afv_tally.is_manual_override(group);
}

bool Engine::poll_tally_arb_afv(uint64_t now_ns) noexcept {
    const uint64_t t_ns = (now_ns != 0ULL) ? now_ns : static_cast<uint64_t>(std::max<int64_t>(0, monotonic_time_ns()));
    return impl_->afv_tally.poll_system_shm(t_ns);
}

bool Engine::poll_tally_arb_afv_from(const LvTallyArbShm *shm, uint64_t now_ns) noexcept {
    return impl_->afv_tally.poll_tally_arb_shm(shm, now_ns);
}

lanvid::audio::AfvTallyStatus Engine::afv_tally_status() const noexcept {
    return impl_->afv_tally.status();
}

lanvid::audio::AfvTallyController &Engine::afv_tally() noexcept {
    return impl_->afv_tally;
}

} /* namespace crosslink */
