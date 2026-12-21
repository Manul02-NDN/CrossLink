/*
 * CrossLinkEngine implementation. The TX and RX paths follow the certified ULAC-256 v1.8.1-eth tool paths
 * (ulac_node run_tx_eth / run_rx_eth): same packetizers, FEC encoders, receive matrix, playout buffer, LINK_GAP
 * automaton and start margin. What is CrossLink's own: the session handshake (CLNK SESSION / BYE), the audio
 * sources and sinks (virtual driver SHM ring, physical devices, test generator), the patchbay, meters, discovery,
 * Auto-Calibrate and the status model.
 *
 * Frames: N = 32 / 48 / 96 / 192 samples at 48 or 96 kHz (default 1 ms: 48 / 96). Every time <-> frame conversion
 * in the engine uses the frame duration N / rate (TX frame clock, RX pull clock, warm-up, reorder depth, matrix
 * slots, LINK_GAP 25 ms, start-of-playout timing); nothing assumes 1 frame = 1 ms. libulac256 itself is 48 kHz-centric in four constants
 * (PlayoutBuffer spike window 4 x 48000 smp, peak-hold 4 x 48000 smp, elastic fall 800 * frame / 48000, RX matrix
 * stale window 48000 smp); at 96 kHz they act on half the time span (2 s / 0.5 s). The PI-PLL works per frame and
 * is rate independent (PiPll::configure ignores the rate). See docs/crosslink_architecture.md.
 */
#include "cl_engine.hpp"

#include "cl_audio_io.hpp"
#include "cl_net_util.hpp"
#include "cl_protocol.hpp"
#include "cl_testgen.hpp"
#include "crosslink/cl_shm_map.hpp"

#include "ulac/ulac.h"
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
#include <cstdarg>
#include <type_traits>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>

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
    if (c.frame_samples != 0u && c.frame_samples != 32u && c.frame_samples != 48u && c.frame_samples != 96u && c.frame_samples != 192u) { c.frame_samples = 0u; ++n; }
    if (c.prewarm_ms > 1000u) { c.prewarm_ms = 1000u; ++n; }
    {
        char nm[64];
        if (!c.shm_name.empty() && !shm_platform_name(c.shm_name.c_str(), nm, sizeof(nm))) { c.shm_name.clear(); ++n; }
    }
    return n;
}

namespace {

constexpr int64_t kGapNs = 25000000;
#if defined(_WIN32)
/*
 * Windows: the high-resolution waitable timer has periods (CPU power state / system timer state) in which it wakes the
 * thread up to ~0.5 ms late. Measured in a 0 ppm loopback: during such a period every frame left ~45 us late
 * (transit minimum 5-6 us -> ~50 us) and the PI-PLL read up to 11.6 ppm. The TX thread therefore sleeps until
 * 0.8 frame before the send time and spins from the end of the encode to the send time (cost: the spun remainder of
 * each frame, ~10-30 % of one core); elsewhere it sleeps until half a frame before and spins the last kSpinNs.
 */
constexpr int64_t kSendLeadNum = 4, kSendLeadDen = 5;
constexpr bool kSendSpinAll = true;
#else
constexpr int64_t kSendLeadNum = 1, kSendLeadDen = 2;
constexpr bool kSendSpinAll = false;
#endif
constexpr double kTransitTauNs = 10e9; /* low-pass of the PLL transit base, see media_phase_q8 */  /* v1.8.0 LINK_GAP threshold */
constexpr int64_t kWarmNs = 300000000LL; /* RX: the first 300 ms of a stream fill the matrix, not the playout */

/* frames of `frame_ns` each that cover `ns` (at least 1) */
uint32_t frames_for_ns(int64_t ns, int64_t frame_ns) { return static_cast<uint32_t>(std::max<int64_t>(1, (ns + frame_ns - 1) / frame_ns)); }

/* ns -> Q8 samples at `rate` (split so ns * rate * 256 cannot overflow) */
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
    /* median of the bucket minima in the window (INT64_MAX if empty): the minimum of each bucket rejects queueing
       delay, the median across buckets rejects the rare fast outlier that would set the plain minimum for a whole
       window and then drop out of it (steps of ~12 us on loopback, ~2 us for the median) */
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

/* media pkt_seq tracker: expected / unique / duplicates (8192-wide window) */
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

/* fixed-size text into a char array */
template <size_t K>
void set_msg(char (&d)[K], const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(d, K, fmt, ap);
    va_end(ap);
}

/*
 * Fill servo of a ring between the engine and an audio clock: feed-forward ppm of the audio clock + proportional fill
 * correction. The result is the rate (ppm vs the host clock) at which the engine side must run:
 *   consumer side (TX reads the source ring):   fill above the target -> run faster (+)
 *   producer side (RX writes the sink ring):    fill below the target -> run faster (+)
 */
/*
 * Burst size of the audio clock side of a ring (the device / driver moves its IO buffer at once: 32..2048 samples).
 * Peak-hold of the position step seen per frame period, with a slow decay (~10 s) so a smaller buffer is followed.
 */
struct BurstMeter {
    uint64_t last = 0u;
    int64_t last_ns = 0;
    bool have = false;
    double burst = 0.0;
    void observe(uint64_t pos, int64_t now_ns) {
        if (have && pos >= last) {
            const double dt = static_cast<double>(now_ns - last_ns) * 1e-9;
            const double decay = dt > 0.0 ? std::exp(-dt / 10.0) : 1.0; /* 10 s time constant, whatever the call rate */
            burst = std::max(burst * decay, static_cast<double>(pos - last));
        }
        last = pos;
        last_ns = now_ns;
        have = true;
    }
};

/*
 * Rate servo of a ring between the engine (one frame of N samples per frame period) and an audio clock that moves
 * whole IO buffers at once (driver / device side: 32..2048 samples per burst).
 *
 * The fill is a sawtooth one IO buffer high, so its instantaneous value (or its mean, which depends on where in the
 * sawtooth the stream started) says nothing about drift. The servo regulates the LOW POINT of the sawtooth: the
 * minimum fill over windows of max(2 * max(IO, 4N), 3 * IO) samples, seen by the engine just before its own read /
 * write (3 IO buffers: with N = 48 or 96 / 192 and IO = 2^k the burst phase against the frame clock repeats every
 * 3 bursts, so a shorter window would see a different low point each time).
 *   - target: min = 2N; dead band +/- N/2 (inside it the correction is 0);
 *   - outside: 20 ppm per frame of error beyond the band, at most +/-100 ppm, on top of the feed-forward ppm of the
 *     audio clock (driver / device clock vs the host clock). With a common clock the rate is exactly 0 ppm.
 *   consumer (TX reads the source ring): min above the target -> read faster (+)
 *   producer (RX writes the sink ring):  min below the target -> write faster (+)
 * The start levels (TX gate, RX sink priming) are chosen so that the first minimum is already 2N .. 3N: nothing is
 * moved into or out of the network playout buffer (D17 showed +IO/2 ms of RX fill creep with a mean-fill servo).
 */
constexpr double kMaxServoPpm = 5000.0;
struct RingServo {
    static constexpr double kGainPpmPerFrame = 20.0;
    static constexpr double kMaxCorrPpm = 100.0;
    bool producer = false;
    double target_frames = 2.0;
    double ppm = 0.0, corr = 0.0;
    double win_min = 1e18, last_min = -1.0; /* samples */
    uint64_t win_samples = 0u;
    void reset() { ppm = 0.0; corr = 0.0; win_min = 1e18; last_min = -1.0; win_samples = 0u; }
    /* once per frame period: fill in samples (before the engine's own read / write), io = burst size in samples */
    double update(double measured_ppm, double fill, uint64_t io, uint32_t n) {
        win_min = std::min(win_min, fill);
        win_samples += n;
        if (win_samples >= std::max<uint64_t>(2u * std::max<uint64_t>(io, 4u * static_cast<uint64_t>(n)), 3u * io)) {
            last_min = win_min;
            win_min = 1e18;
            win_samples = 0u;
            const double err = (last_min - target_frames * n) / n; /* frames */
            const double e = err > 0.5 ? err - 0.5 : (err < -0.5 ? err + 0.5 : 0.0);
            corr = std::clamp((producer ? -e : e) * kGainPpmPerFrame, -kMaxCorrPpm, kMaxCorrPpm);
        }
        /* +-5000 ppm = the DAC feed-forward range of the ULAC PI-PLL (PiPll::set_dac_ppm). Real consumers are not
           all crystals near the nominal rate: the HDMI output of the studio PC's AMD GPU runs at +1857 ppm against the
           host clock (WASAPI exclusive, IAudioClock); a +-1000 ppm rail left it short by 857 ppm (an xrun every ~5 s). */
        ppm = std::clamp(measured_ppm + corr, -kMaxServoPpm, kMaxServoPpm);
        return ppm;
    }
};


/* RTT: minimum of the last 16 PTP-lite exchanges (a frame of TX work can delay one reply) */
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
    int64_t tl_last_delta;
    int32_t  max_err;
    double   wire_mbps, pkt_s, fill_min_ms, fill_cur_ms, fill_target_ms, pll_ppm, sink_ppm, sink_servo_ppm, sink_fill_min_ms, rtt_us, calibrated_ms;
    uint8_t  pll_on;
    char     msg[96];
};

struct ProcStat {
    double cpu_pct, ram_mb;
};

} /* namespace */

/* =================================================================================================== */

struct Engine::Impl {
    Engine *owner = nullptr;
    mutable std::mutex cfg_m;
    EngineConfig cfg;
    std::atomic<bool> stop{false};
    std::atomic<bool> calib_req{false};
    std::thread tx_th, rx_th, disc_th;
    int64_t t_start = 0;

    SeqLock<TxStat> tx_stat;
    SeqLock<RxStat> rx_stat;
    SeqLock<ProcStat> proc_stat;
    SeqLock<MeterSnapshot> tx_meter, rx_meter;
    std::atomic<bool> peak_reset_tx{false}, peak_reset_rx{false};

    ShmMapping shm; /* SHM ring v2: system slot or a named direct slot (EngineConfig::shm_name) */
    bool shm_ok = false;
    AudioIo io;
    std::string last_error;

    mutable std::mutex peers_m;
    std::vector<PeerInfo> peers;
    uint32_t node_id = 0u;

    /* live-changeable */
    std::atomic<uint32_t> av_delay_ms{0u};
    std::atomic<uint8_t> test_signal{2u};

    void tx_main();
    void rx_main();
    void disc_main();
    void publish_telemetry(const EngineConfig &c);
    EngineConfig snap() const { std::lock_guard<std::mutex> g(cfg_m); return cfg; }
    /* engine heartbeat for the virtual driver (it renders silence when the engine is gone) */
    void beat() {
        if (!shm_ok) return;
        ClShmHeader *h = shm.header();
        h->engine_heartbeat.fetch_add(1u, std::memory_order_relaxed);
        h->engine_heartbeat_ns.store(monotonic_time_ns(), std::memory_order_release);
    }
};

/* ------------------------------------------------------------------------------------------------- */
/* audio sources and sinks                                                                            */

namespace {

/* reads n frames of `ch` channels (planar, stride n) from the configured source */
struct Source {
    AudioSource kind = AudioSource::TestGenerator;
    ClShmHeader *shm = nullptr;
    LocalRing *ring = nullptr;
    AudioIo *io = nullptr;
    uint16_t ch = 0u, src_ch = 0u;
    uint32_t n = 48u;
    std::vector<int32_t> sys; /* "CrossLink System (2 ch)" output, summed into source channels 1-2 */
    bool gate_open = false;     /* start gate, see read() */
    bool gate_aligned = false;  /* the gate has opened at least once in this stream */
    uint64_t gate_closes = 0u;  /* shortfalls after the gate had opened */
    uint64_t burst_hint = 0u;   /* largest producer burst in samples (TX BurstMeter), for ring sources */
    uint64_t trimmed = 0u;      /* samples dropped when the gate opened (backlog above the start level) */
    uint64_t last_wpos = 0u;
    bool have_wpos = false;

    /*
     * Start level of the gate, taken in the frame period right after a burst arrived. Bursts of IO samples then land
     * every P = IO/N frame periods while one frame is read per period. Over the whole burst-phase cycle (q bursts for
     * P = p/q) and with one frame period of timing jitter, at most floor(k * P) reads come before the k-th burst, and
     * max_k (floor(k * P) - (k - 1) * P) = P (k = q). Starting at IO + 2N therefore leaves a minimum of 2N .. 3N before
     * every burst: the RingServo target.
     */
    static uint64_t start_level(uint64_t io, uint32_t n) { return io + 2u * static_cast<uint64_t>(n); }
    /* gate logic shared by the driver ring and the device rings; returns false while closed */
    bool gate(ClShmRing &r, uint64_t io_n) {
        const uint64_t w = r.write_pos.load(std::memory_order_acquire);
        const bool burst_now = have_wpos && w != last_wpos;
        last_wpos = w;
        have_wpos = true;
        uint64_t rd = r.read_pos.load(std::memory_order_acquire);
        uint64_t avail = w >= rd ? w - rd : 0u;
        const uint64_t level = start_level(io_n, n);
        if (!gate_open && burst_now && avail >= level) {
            /* every opening starts exactly at the start level: the first one drops audio queued before the stream
               began; a re-opening after a shortfall drops what arrived late for the frames already sent as silence
               (as the LOCKED playout skips late audio), so the latency stays constant instead of growing by an IO
               buffer that the servo would then push into the receiver's playout buffer */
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

    bool clocked() const {
        if (kind == AudioSource::VirtualDriver) return shm != nullptr && driver_alive(*shm, monotonic_time_ns());
        return kind == AudioSource::Physical || kind == AudioSource::Loopback;
    }
    double fill_samples() const {
        if (kind == AudioSource::VirtualDriver && shm != nullptr) return static_cast<double>(ring_available(shm->tx));
        if (ring != nullptr) return static_cast<double>(ring->available());
        return 0.0;
    }
    /* burst size of the producer: the driver's IO buffer, else the measured burst (10 frames before the first one) */
    uint64_t io_samples() const {
        uint64_t io_n = 0u;
        if (kind == AudioSource::VirtualDriver && shm != nullptr) io_n = shm->driver_io_frames.load(std::memory_order_relaxed);
        io_n = std::max(io_n, burst_hint);
        return io_n > 0u ? io_n : static_cast<uint64_t>(n) * 10u;
    }
    /* returns the frames that were really there (the rest is zero) */
    uint32_t read(int32_t *planar_src) {
        if (kind == AudioSource::VirtualDriver && shm != nullptr && !driver_alive(*shm, monotonic_time_ns())) {
            gate_open = false;
            gate_aligned = false; /* a restarted driver is a new start */
            std::memset(planar_src, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t)); /* driver idle: silence */
            return 0u;
        }
        if (kind == AudioSource::VirtualDriver && shm != nullptr) {
            /* start gate: the driver delivers whole IO buffers (up to 2048 samples) at once, the TX consumes one frame
               per frame period. Reading starts at the start level (see start_level()) and never consumes a partial
               frame: on a shortfall the gate closes (one frame of silence, no samples lost) and reopens at the same
               level. The RingServo then holds the low point of the fill at 2N. */
            const uint64_t closes0 = gate_closes;
            const bool open = gate(shm->tx, io_samples());
            if (gate_closes != closes0) shm->tx.underruns.fetch_add(1u, std::memory_order_relaxed);
            if (!open) {
                std::memset(planar_src, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t));
                return 0u;
            }
            const uint32_t drv_ch = std::min<uint32_t>(shm->driver_channels.load(std::memory_order_acquire), CL_SHM_MAX_CH);
            const uint32_t c = std::min<uint32_t>(std::max<uint32_t>(drv_ch, 1u), src_ch);
            const uint32_t got = ring_read(shm, shm->tx, c, n, [planar_src, this](uint32_t k) { return planar_src + static_cast<size_t>(k) * n; });
            if (c < src_ch) std::memset(planar_src + static_cast<size_t>(c) * n, 0, static_cast<size_t>(src_ch - c) * n * sizeof(int32_t));
            /* Silent-Skip: a DAW on its direct slot publishes which outputs are assigned and not muted; every other
               channel goes out as digital zero, which ULAC-256 codes at 0 bps */
            if (shm->daw_mask_valid.load(std::memory_order_acquire) != 0u) {
                for (uint32_t k = 0u; k < c; ++k) {
                    const uint64_t bit = shm->daw_active_tx_mask[k >> 6u].load(std::memory_order_relaxed) >> (k & 63u);
                    if ((bit & 1u) == 0u) std::memset(planar_src + static_cast<size_t>(k) * n, 0, static_cast<size_t>(n) * sizeof(int32_t));
                }
            }
            if (ring_available(shm->sys_tx) > 0u) {
                sys.resize(static_cast<size_t>(CL_SHM_SYS_CH) * n);
                (void)ring_read(shm, shm->sys_tx, CL_SHM_SYS_CH, n, [this](uint32_t k) { return sys.data() + static_cast<size_t>(k) * n; });
                for (uint32_t k = 0u; k < CL_SHM_SYS_CH && k < src_ch; ++k)
                    for (uint32_t i = 0u; i < n; ++i) {
                        const int64_t v = static_cast<int64_t>(planar_src[static_cast<size_t>(k) * n + i]) + sys[static_cast<size_t>(k) * n + i];
                        planar_src[static_cast<size_t>(k) * n + i] = static_cast<int32_t>(std::clamp<int64_t>(v, -8388608, 8388607));
                    }
            }
            return got;
        }
        if (ring != nullptr && ring->ready()) {
            /* same start gate for device / loopback captures, which also arrive in bursts (WASAPI: one device period,
               typically 10 ms; CoreAudio: one IO buffer). The burst size comes from the TX loop's BurstMeter. */
            /* before the BurstMeter has seen a burst: 10 frames (10 ms, the WASAPI default period) */
            if (!gate(ring->ring(), io_samples())) {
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
    const int64_t FNS = c.frame_ns(); /* one frame: N / RATE */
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

    const bool adaptive = c.quality == Quality::Adaptive;
    const bool ghost = c.fec == Fec::Ghost;
    const bool v3 = !adaptive && !ghost; /* ADAPTIVE (live profile changes) and Ghost use the v2 container */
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
    if (adaptive) abr.begin_stream(); /* Startup Umbrella */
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

    /* source */
    Source src;
    src.kind = c.source;
    src.n = N;
    src.ch = CH;
    src.src_ch = c.source == AudioSource::TestGenerator ? CH : static_cast<uint16_t>(kPatchCh);
    if (c.source == AudioSource::VirtualDriver) { src.shm = shm_ok ? shm.header() : nullptr; src.src_ch = CH; }
    if (c.source == AudioSource::Physical || c.source == AudioSource::Loopback) {
        src.ring = &io.capture();
        src.io = &io;
        src.src_ch = io.channels();
    }
    TestGenerator gen;
    uint8_t gen_sig = test_signal.load();
    gen.configure(gen_sig, CH, N, RATE);
    std::vector<int32_t> raw(static_cast<size_t>(kPatchCh) * N, 0), pcm(static_cast<size_t>(CH) * N, 0);
    Meter meter;
    meter.reset(CH);
    MeterSnapshot msnap{};

    ulac::hal::promote_current_thread_rt(true);
    (void)ulac::hal::disable_power_throttling_current_thread();

    auto send_session = [&]() {
        proto::Session s{};
        s.channels = CH;
        s.frame_size = N;
        s.sample_rate = RATE;
        s.profile = adaptive ? 0xFFu : fixed_profile;
        s.fec = static_cast<uint8_t>(c.fec);
        s.transport = static_cast<uint8_t>(c.transport);
        s.test_signal = gen_sig;
        /* the stream can be verified when it is the unmodified generator: identity patch, no mute / solo */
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
        udp.send_to(peer, b, len, dual ? &peer_b : nullptr);
    };

    /* PTP-lite RTT probe + feedback / reply drain */
    uint32_t ptp_seq = 0u;
    RttMin rtt;
    std::vector<uint8_t> rstore(16u * 2048u);
    RxDatagram rd[16];
    int64_t last_fb = 0;
    auto drain = [&](int64_t t0) {
        for (;;) {
            const uint32_t n = udp.recv_batch(rd, 16u, rstore.data(), 2048u);
            for (uint32_t i = 0u; i < n; ++i) {
                ulac::net::PtpLitePacket p{};
                if (ulac::net::parse_ptp_packet(rd[i].data, rd[i].len, p) && p.type == 1u) {
                    /* the receiver measures the RTT too */
                    p.type = 2u; p.t2_ns = rd[i].rx_ns; p.t3_ns = monotonic_time_ns();
                    uint8_t rep[ulac::net::kPtpBytes];
                    ulac::net::serialize_ptp_packet(p, rep);
                    (void)udp.send_to(UdpEndpoint{ UdpEngine::ip_string(rd[i].src_ip), rd[i].src_port }, rep, sizeof(rep));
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
        (void)t0;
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

    /* pre-warm the RX: SESSION + PTP every 10 ms (at least twice) for prewarm_ms: by default 20 ms on Ethernet / Jumbo
       (the RX sets the session up on the first SESSION datagram), 200 ms on Wi-Fi 1200 (wakes a power-saving radio) */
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
            udp.send_to(peer, b, sizeof(b));
            drain(0);
        }
        ulac::hal::precise_wait_until(std::max(monotonic_time_ns(), pw0 + pw_ns), ulac::hal::kSpinNs);
        drain(0);
    }

    RingServo servo; /* consumer of the source ring */
    BurstMeter src_burst;
    /* drop what the source queued before the stream starts (pre-warm): start at the producer's position */
    if (src.shm != nullptr) src.shm->tx.read_pos.store(src.shm->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
    if (src.shm != nullptr) src.shm->sys_tx.read_pos.store(src.shm->sys_tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
    if (src.ring != nullptr && src.ring->ready()) src.ring->ring().read_pos.store(src.ring->ring().write_pos.load());
    /* the bus counters live as long as the shared memory does (all processes, all streams): report this stream's share */
    const uint64_t src_xr0 = (src.shm != nullptr ? src.shm->tx.underruns.load() + src.shm->tx.overruns.load() : 0u) + (src.ring != nullptr ? src.ring->xruns() : 0u);
    const int64_t t0 = monotonic_time_ns() + 5000000LL;
    int64_t next_deadline = t0;
    uint64_t pkts = 0u, bytes = 0u, repairs = 0u, send_fail = 0u;
    uint64_t l_pkts = 0u, l_bytes = 0u;
    int64_t w_prev = t0, next_stat = t0 + 250000000LL, next_meter = t0 + 16666667LL, next_session = t0, last_meter = t0;
    const int64_t bl0 = c.tx_blackout_ms > 0u ? t0 + static_cast<int64_t>(c.tx_blackout_start_ms) * 1000000LL : 0;
    const int64_t bl1 = bl0 + static_cast<int64_t>(c.tx_blackout_ms) * 1000000LL;
    const int64_t t_end = c.duration_s > 0u ? t0 + static_cast<int64_t>(c.duration_s) * 1000000000LL : INT64_MAX;
    uint64_t f = 0u;
    double src_fill_min = 1e18; /* source ring, samples, per stat period */
    const int64_t send_lead_ns = FNS * kSendLeadNum / kSendLeadDen;
    const int64_t send_spin_ns = kSendSpinAll ? FNS : ulac::hal::kSpinNs;
    uint64_t late_sends = 0u;
    set_msg(st.msg, "TX %u ch %u Hz %u-bit -> %s:%u", CH, RATE, c.bit_depth, c.peer_ip.c_str(), c.peer_port);

    for (; !stop.load(std::memory_order_acquire); ++f) {
        /* frame clock: monotonic, steered by the source clock (feed-forward ppm + ring fill) when the source has one */
        if (f > 0u) {
            double ppm = 0.0;
            if (src.clocked()) {
                double meas = 0.0;
                if (src.kind == AudioSource::VirtualDriver && src.shm != nullptr) {
                    uint64_t sample_time = 0u;
                    int64_t host = 0, q32 = 0;
                    if (clock_read(src.shm->clock, sample_time, host, q32) && q32 > 0) {
                        const double nominal = 1e9 / RATE;
                        const double actual = static_cast<double>(q32) / 4294967296.0;
                        meas = (nominal / actual - 1.0) * 1e6;
                    }
                } else if (src.io != nullptr) {
                    meas = src.io->device_clock_ppm();
                }
                if (src.kind == AudioSource::VirtualDriver && src.shm != nullptr) src_burst.observe(src.shm->tx.write_pos.load(std::memory_order_acquire), monotonic_time_ns());
                else if (src.ring != nullptr && src.ring->ready()) src_burst.observe(src.ring->ring().write_pos.load(std::memory_order_acquire), monotonic_time_ns());
                src.burst_hint = static_cast<uint64_t>(src_burst.burst);
                if (src.gate_open) {
                    const double fill = src.fill_samples();
                    ppm = servo.update(meas, fill, src.io_samples(), N);
                    src_fill_min = std::min(src_fill_min, fill);
                } else {
                    servo.reset(); /* waiting for the start level: run on the audio clock alone */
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
        /* deterministic egress: wake half a frame early (kernel timer only), read and encode, then send exactly at the
           frame deadline (spin). The receiver's transit base (arrival - capture pts) then no longer contains the
           encode time, which depends on the content (silence encodes in ~50 us, 256 ch of audio in ~200 us) and
           would reach the PI-PLL as phase steps whenever the music starts or stops. */
        ulac::hal::precise_wait_until(target - send_lead_ns, 0);
        const int64_t now0 = monotonic_time_ns();
        beat();

        /* live test-signal switch */
        const uint8_t want_sig = test_signal.load(std::memory_order_relaxed);
        if (want_sig != gen_sig && c.source == AudioSource::TestGenerator) { gen_sig = want_sig; gen.configure(gen_sig, CH, N, RATE); next_session = now0; }

        /* source -> patchbay -> pcm */
        const uint64_t sseq = seq_base + f * N;
        if (c.source == AudioSource::TestGenerator) {
            gen.frame(f, raw.data());
        } else {
            const uint32_t got = src.read(raw.data());
            /* shortfalls are counted by the start gate (gate_closes; for the driver also tx.underruns); waiting for the
               gate to open is not an xrun */
            (void)got;
        }
        const PatchMap pm = owner->tx_patch().snapshot();
        Patchbay::apply(pm, raw.data(), src.src_ch, pcm.data(), CH, N, N);
        if (c.bit_depth == 16u) for (auto &v : pcm) v >>= 8; /* 24-bit audio -> 16-bit stream */
        if (peak_reset_tx.exchange(false)) meter.reset_peaks();
        if (c.bit_depth == 16u) {
            /* meter in 24-bit scale */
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
        if (monotonic_time_ns() > target + 50000LL) ++late_sends; /* encode took more than the lead (+50 us) */
        ulac::hal::precise_wait_until(target, send_spin_ns);
        const bool blackout = bl0 != 0 && now0 >= bl0 && now0 < bl1;
        uint32_t sent = 0u;
        if (!blackout) {
            /* bursts of at most 32 datagrams, 75 us apart (v1.7.2 v3 pacing) */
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
            udp.send_to(peer, b, sizeof(b));
            next_session = now + 250000000LL;
        }
        if (c.transport == Transport::WiFi1200) (void)udp.send_keepalive_if_idle(peer, now, 4u, true); /* anti-PSM */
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
                const uint64_t xr = (src.shm != nullptr ? src.shm->tx.underruns.load() + src.shm->tx.overruns.load() : 0u) + (src.ring != nullptr ? src.ring->xruns() : 0u);
                st.xruns = (src.kind != AudioSource::VirtualDriver ? src.gate_closes : 0u) + (xr >= src_xr0 ? xr - src_xr0 : xr); /* a re-created ring restarts at 0 */
            }
            st.pkt_s = static_cast<double>(pkts - l_pkts) / dt;
            st.wire_mbps = static_cast<double>((bytes - l_bytes) + (pkts - l_pkts) * 66u) * 8.0 / dt / 1e6;
            st.profile = adaptive ? static_cast<uint8_t>(cur.profile) : fixed_profile;
            st.fec_pct = adaptive ? cur.fec_overhead_pct : fec_pct_of(c.fec);
            st.link_down = link_down ? 1u : 0u;
            st.rtt_us = rtt.us();
            st.src_fill_min_ms = src_fill_min < 1e17 ? src_fill_min / (RATE / 1000.0) : 0.0;
            st.src_trimmed = src.trimmed;
            st.late_sends = late_sends;
            src_fill_min = 1e18;
            set_msg(st.msg, "TX %u ch L%u -> %s:%u%s", CH, st.profile, c.peer_ip.c_str(), c.peer_port, blackout ? " (blackout test)" : "");
            tx_stat.store(st);
            w_prev = now; l_pkts = pkts; l_bytes = bytes;
            next_stat = now + 250000000LL;
        }
        (void)now0;
    }
    /* flush RAID-6 repair rows of the last block, then BYE */
    if (raid6 && !zc) {
        wire.clear();
        EncodedUdpPacket rep{};
        const uint64_t ls = seq_base + (f > 0u ? f - 1u : 0u) * N;
        while (r6->pop_repair_packet(stream_id, ls, 0u, N, rep, true)) wire.push_back(rep);
        if (!wire.empty()) (void)udp.send_batch(dst, wire.data(), static_cast<uint32_t>(wire.size()));
    }
    uint8_t bb[16];
    const size_t bl = proto::write_bye(bb, session_id);
    for (int i = 0; i < 3; ++i) { udp.send_to(peer, bb, bl, dual ? &peer_b : nullptr); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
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
    const size_t big_mtu = std::max<size_t>(rx_mtu, 8900u); /* receive slots fit any transport the TX may choose */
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
    ulac::hal::promote_current_thread_rt(true);
    (void)ulac::hal::disable_power_throttling_current_thread();

    ulac::sync::WorkerPool pool;
    if (c.rx_threads > 1u) pool.start(c.rx_threads, 200u);

    constexpr uint32_t kBatch = 64u;
    const size_t kSlot = u.rio_slot_bytes;
    std::vector<uint8_t> store(kBatch * kSlot + 64u);
    uint8_t *storage = store.data() + ((64u - (reinterpret_cast<uintptr_t>(store.data()) & 63u)) & 63u);
    RxDatagram dg[kBatch];
    std::vector<uint8_t> one(big_mtu + 64u);

    /* the session (configured from the TX's SESSION datagram) */
    struct Session {
        bool on = false;
        proto::Session s{};
        UdpEndpoint peer{ "", 0u };
        std::unique_ptr<ChronoRxMatrix> rx;
        std::unique_ptr<PlayoutBuffer> pb;
        uint16_t ch = 0u, N = 48u;
        uint32_t rate = 48000u, reorder = 8u, target = 0u, start_margin = 0u, warm_frames = 300u;
        int64_t frame_ns = 1000000LL;
        int64_t N_q8 = 0;
        bool locked = true, verify = false;
        TestGenerator gen;
        std::vector<uint64_t> ref_hash;
        std::vector<int32_t> pcm, dac, out, refbuf;
        /* stream state */
        bool started = false, dac_on = false, start_pending = false, in_gap = false, gap_media_seen = false, prev_incomplete = false;
        int64_t t0 = 0, last_rx_ns = 0, dac0 = 0, pts0 = 0, held_transit = 0, complete_offset = 0, complete_min = INT64_MAX;
        uint64_t first_f = 0u, next_pop = 0u, max_f = 0u, pops = 0u, complete = 0u, exact = 0u, mismatch = 0u, pulls = 0u;
        uint64_t win_complete = 0u, win_exact = 0u, win_mismatch = 0u, win_healed_mark = 0u, win_plc_mark = 0u, plc_frames = 0u;
        int32_t max_err = 0;
        SeqTrack seq;
        SlidingMin transit{ 100000000LL }; /* (arrival - capture pts): 100 ms bucket minima over 2 s */
        double transit_lp = 0.0;           /* the same, low-passed (tau kTransitTauNs) */
        int64_t transit_lp_t = 0;
        uint32_t fill_min = 0xFFFFFFFFu;
        int64_t last_first_ns = 0, last_first_pts = 0;
        /* Auto-Calibrate */
        bool calibrating = false;
        int64_t calib_t0 = 0;
        std::vector<uint32_t> calib_iat;
        double calibrated_ms = 0.0;
        double buffer_ms = 12.0;
        /* feedback (ADAPTIVE TX) */
        int64_t next_fb = 0;
        uint64_t fb_exp = 0u, fb_uniq = 0u, fb_plc = 0u, fb_tot = 0u;
        uint32_t win_iat_max = 0u;
        /* timeline lock (v1.0.2): source sample index one past the last pushed sample, and the offset
           source index - output index of the playout read position measured while no gap is active */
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

    /* sink */
    ClShmHeader *shm_h = (c.sink == AudioSink::VirtualDriver && shm_ok) ? shm.header() : nullptr;
    const uint64_t sink_ovr0 = shm_h != nullptr ? shm_h->rx.overruns.load() : 0u; /* bus counters outlive streams */
    LocalRing *play = c.sink == AudioSink::Physical ? &io.playback() : nullptr;
    const uint16_t sink_ch = c.sink == AudioSink::Physical ? io.channels() : static_cast<uint16_t>(CL_SHM_MAX_CH);
    RingServo servo; /* producer of the sink ring */
    servo.producer = true;
    BurstMeter sink_burst;
    Meter meter;
    MeterSnapshot msnap{};
    uint64_t sink_xruns = 0u;

    auto setup = [&](const proto::Session &s, const UdpEndpoint &peer) {
        S = Session{};
        S.on = true;
        S.s = s;
        S.peer = peer;
        S.ch = s.channels;
        S.N = s.frame_size;
        S.rate = s.sample_rate;
        S.N_q8 = static_cast<int64_t>(S.N) * 256LL;
        S.frame_ns = static_cast<int64_t>(S.N) * 1000000000LL / static_cast<int64_t>(S.rate);
        S.warm_frames = frames_for_ns(kWarmNs, S.frame_ns);
        S.locked = c.buffer == BufferMode::Locked;
        S.buffer_ms = buffer_ms + static_cast<double>(av_delay_ms.load());
        const uint32_t smp_ms = S.rate / 1000u;
        /* reorder depth and matrix slots are time spans (v1.8.1: LOCKED buffer - 3 ms within 5..20 ms, Jumbo <= 10 ms,
           ADAPTIVE 40 ms; slots >= 16 / 48 ms), converted to frames of this stream */
        const auto ms_frames = [&](uint32_t ms) { return frames_for_ns(static_cast<int64_t>(ms) * 1000000LL, S.frame_ns); };
        uint32_t reorder_ms = S.locked ? std::clamp(static_cast<uint32_t>(buffer_ms), 8u, 23u) - 3u : 40u;
        if (S.locked && s.transport == static_cast<uint8_t>(Transport::Jumbo8900)) reorder_ms = std::min<uint32_t>(reorder_ms, 10u);
        S.reorder = ms_frames(reorder_ms);
        const uint32_t slots = std::max<uint32_t>(ms_frames(S.locked ? 16u : 48u), S.reorder + 3u);
        const size_t mtu = s.transport == static_cast<uint8_t>(Transport::Jumbo8900) ? 8900u : (s.transport == static_cast<uint8_t>(Transport::WiFi1200) ? 1200u : 1472u);
        const bool ghost = s.fec == static_cast<uint8_t>(Fec::Ghost) || s.profile == 0xFFu;
        S.rx = std::make_unique<ChronoRxMatrix>();
        S.rx->configure(S.ch, S.N, s.bit_depth, true, ghost, true, slots, 256u, fec_sym_stride_for(mtu));
        S.pb = std::make_unique<PlayoutBuffer>();
        const uint32_t ring = S.locked ? (S.rate >= 96000u ? 4096u : 2048u) : (S.rate >= 96000u ? 32768u : PlayoutBuffer::kDefaultRingCapacity);
        const uint32_t av_extra = av_delay_ms.load() * smp_ms;
        uint32_t ring_av = ring;
        while (ring_av < static_cast<uint32_t>(S.buffer_ms * smp_ms) + 2u * S.N + 64u) ring_av <<= 1u; /* A/V delay needs room */
        S.target = static_cast<uint32_t>(S.buffer_ms * smp_ms + 0.5);
        S.ring_cap = ring_av;
        const uint32_t max_dly = std::min<uint32_t>(static_cast<uint32_t>(75.0 * smp_ms) + av_extra, ring_av - S.N - 8u);
        const bool bypass = c.asrc == AsrcMode::Bypass;
        if (S.locked) S.pb->configure(S.ch, S.N, s.bit_depth, ULAC_BUFFER_LOCKED, S.target, 2u * S.N, max_dly, bypass, ring_av);
        else S.pb->configure(S.ch, S.N, s.bit_depth, ULAC_BUFFER_ADAPTIVE, S.target, 3u * S.N, max_dly, bypass, ring_av);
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
        meter.reset(S.ch);
        S.calibrating = calib_req.exchange(false) && S.locked;
        had_session = true;
    };

    auto frames_ns = [&](uint64_t f) { return static_cast<int64_t>(f) * S.frame_ns; };

    auto ref_index = [&](uint64_t f) -> size_t {
        /* the TX numbers generator frames from its seq_base: frame index = f - seq_base / N */
        const uint64_t g = f - S.s.seq_base / S.N;
        return static_cast<size_t>(g % S.ref_hash.size());
    };

    /*
     * Media phase for the PI-PLL. The transit base is the median of the 100 ms minima of (arrival - capture pts) over
     * 2 s (the TX sends each frame exactly at its deadline, so this is the network path alone). A constant clock offset
     * between the machines appears as a slope (followed with a constant lag, which is no frequency error); noise
     * appears as small steps. The PLL's tracking gear (wn ~ 0.6 rad/s) turns a 5 us step into ~3 ppm, so the base is
     * also low-passed (first order, tau 10 s): a step becomes a slope of step / tau (2 us -> 0.2 ppm), drift tracking
     * is unchanged.
     */
    auto media_phase_q8 = [&](int64_t t) {
        const int64_t m = S.transit.median(t);
        if (m != INT64_MAX) {
            if (S.transit_lp_t == 0) S.transit_lp = static_cast<double>(m);
            else if (t > S.transit_lp_t) {
                /* while the PLL is in its wide acquisition gear (first 2.5..3.5 s) the base settles fast (tau 0.5 s);
                   from 4 s on it is smoothed with tau 10 s */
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
                    /* the next pull reads output sample pulls * N; on the pre-gap timeline that is source sample
                       pulls * N + tl_off, so the playout must hold exactly tl_end - that many samples. recenter_after_gap
                       sets level = target + N + extra - phase: give it the phase that lands there (whole samples,
                       no start margin), padding silence or dropping concealed samples as needed. */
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

    int64_t pull_period_ns = 1000000LL; /* set per session: one frame */
    int64_t next_pull_t = 0;
    /*
     * Sink ring priming: the audio clock side consumes a whole IO buffer at once. When the playout starts, and after
     * every consumer underrun, the ring is topped up with silence in the frame period right after a consumption.
     * Consumptions of IO = P * N samples then come every P frame periods while one frame is written per period; over
     * the burst-phase cycle and with one frame period of timing jitter, the k-th consumption finds at least
     * floor(k * P) - 1 writes, i.e. at most one frame less than it takes. Topping up to 3N leaves a minimum of 2N .. 3N
     * after every consumption: the RingServo target, nothing to correct. Until the first consumption is seen the playout
     * frames are not written (the consumer plays nothing yet; at most one IO buffer at the start of a stream).
     */
    bool sink_primed = false;
    uint64_t sink_rd_seen = 0u, sink_under_seen = 0u;
    bool sink_seen = false;
    std::vector<int32_t> zero_frame(192u, 0); /* one lane of the largest frame (N = 192) */
    double sink_fill_min = 1e18; /* sink ring, samples, per stat period */
    uint64_t sink_primes = 0u, sink_align_skips = 0u;
    double sink_meas = 0.0;
    auto sink_io = [&]() -> uint64_t {
        uint64_t v = shm_h != nullptr ? shm_h->driver_io_frames.load(std::memory_order_relaxed) : 0u;
        v = std::max<uint64_t>(v, static_cast<uint64_t>(sink_burst.burst));
        return v > 0u ? v : static_cast<uint64_t>(S.N) * 10u;
    };
    /* returns false when this frame must not be written (waiting for the consumer's phase) */
    auto sink_prepare = [&](void *base, ClShmRing &R, uint32_t chans) {
        const uint64_t rd = R.read_pos.load(std::memory_order_acquire), u = R.underruns.load(std::memory_order_relaxed);
        const bool consumed = sink_seen && (rd != sink_rd_seen || u != sink_under_seen);
        const bool underrun = sink_seen && u != sink_under_seen;
        sink_seen = true;
        sink_rd_seen = rd;
        sink_under_seen = u;
        if (underrun) sink_primed = false;
        const uint64_t iob = sink_io();
        const double fill = static_cast<double>(ring_available(R));
        if (sink_primed) {
            const double p = servo.update(sink_meas, fill, iob, S.N);
            sink_fill_min = std::min(sink_fill_min, fill);
            S.pb->set_dac_ppm(static_cast<int32_t>(std::lround(p)));
            return true;
        }
        if (!consumed) { ++sink_align_skips; return false; }
        const uint64_t want = 3u * static_cast<uint64_t>(S.N);
        uint64_t have = ring_available(R);
        while (have + S.N <= want) {
            ring_write(base, R, chans, S.N, [&](uint32_t) -> const int32_t * { return zero_frame.data(); });
            have += S.N;
            ++sink_primes;
        }
        sink_primed = true;
        servo.reset();
        return true;
    };
    /* clock of the sink's consumer (feed-forward of the sink RingServo) and its burst size; per frame period */
    auto sink_clock_update = [&]() {
        double meas = 0.0;
        if (shm_h != nullptr && driver_alive(*shm_h, monotonic_time_ns())) {
            uint64_t a = 0u;
            int64_t b = 0, q32 = 0;
            if (clock_read(shm_h->clock, a, b, q32) && q32 > 0) meas = (1e9 / S.rate / (static_cast<double>(q32) / 4294967296.0) - 1.0) * 1e6;
            sink_burst.observe(shm_h->rx.read_pos.load(std::memory_order_acquire), monotonic_time_ns());
        } else if (play != nullptr) {
            meas = io.device_clock_ppm();
            sink_burst.observe(play->ring().read_pos.load(std::memory_order_acquire), monotonic_time_ns());
        }
        sink_meas = meas;
    };

    auto sink_write = [&]() {
        /* playout -> patchbay -> sink */
        const PatchMap pm = owner->rx_patch().snapshot();
        const uint32_t oc = std::min<uint32_t>(sink_ch, kPatchCh);
        Patchbay::apply(pm, S.dac.data(), S.ch, S.out.data(), oc, S.N, S.N);
        if (S.s.bit_depth == 16u) for (uint32_t i = 0u; i < oc * S.N; ++i) S.out[i] *= 256;
        if (peak_reset_rx.exchange(false)) meter.reset_peaks();
        meter.add_block(S.out.data(), S.N, S.N, S.prev_incomplete);
        if (shm_h != nullptr) {
            /* only while a virtual device does IO (nobody consumes otherwise: no overrun counting) */
            const uint32_t dch = std::min<uint32_t>(oc, CL_SHM_MAX_CH);
            if (shm_h->driver_io_running.load(std::memory_order_acquire) != 0u && driver_alive(*shm_h, monotonic_time_ns())) {
                if (sink_prepare(shm_h, shm_h->rx, dch))
                    ring_write(shm_h, shm_h->rx, dch, S.N, [&](uint32_t k) -> const int32_t * { return S.out.data() + static_cast<size_t>(k) * S.N; });
            } else {
                sink_primed = false;
                sink_seen = false;
                servo.reset();
            }
        } else if (play != nullptr && play->ready()) {
            if (sink_prepare(play->base(), play->ring(), oc))
                ring_write(play->base(), play->ring(), oc, S.N, [&](uint32_t k) -> const int32_t * { return S.out.data() + static_cast<size_t>(k) * S.N; });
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
            /* the read position's source index (newest pushed - level) against the output index of this pull */
            S.tl_off = static_cast<int64_t>(S.tl_end) - static_cast<int64_t>(S.pb->fill_samples()) - static_cast<int64_t>(S.pulls) * S.N;
            S.tl_valid = true;
        }
        S.pb->pull_frame(S.dac.data());
        ++S.pulls;
        S.fill_min = std::min(S.fill_min, S.pb->fill_samples());
        sink_write();
    };

    auto pump_dac = [&](int64_t now) {
        if (!S.on) return;
        if (S.start_pending && now >= S.dac0) { S.start_pending = false; S.dac_on = true; next_pull_t = S.dac0; pull_period_ns = S.frame_ns; }
        if (!S.dac_on) return;
        while (now >= next_pull_t) { do_pull(next_pull_t); next_pull_t += pull_period_ns; }
    };

    auto send_feedback = [&](int64_t now) {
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
        udp.send_to(S.peer, w, sizeof(w));
        S.fb_exp = S.seq.expected(); S.fb_uniq = S.seq.uniq(); S.fb_plc = rs.ch_frames_plc; S.fb_tot = tot;
        S.win_iat_max = 0u;
        S.next_fb = now + 100000000LL;
    };

    uint64_t bytes = 0u, dgrams = 0u, l_bytes = 0u, l_dgrams = 0u;
    int64_t w_prev = monotonic_time_ns();
    RttMin rtt;
    /* copies the session's cumulative counters into the published status (periodically, at session end, at exit) */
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

    auto process = [&](const uint8_t *buf, size_t len, const UdpEndpoint &src, int64_t rx_ns) {
        bytes += len;
        ++dgrams;
        pump_dac(rx_ns);
        if (proto::is_clnk(buf, len)) {
            proto::Session s{};
            uint32_t sid = 0u;
            if (proto::read_session(buf, len, s)) {
                if (!S.on || S.s.session_id != s.session_id || S.s.stream_id != s.stream_id) {
                    setup(s, src);
                    st.state = static_cast<uint8_t>(S.calibrating ? EngineState::Calibrating : EngineState::Live);
                    set_msg(st.msg, "session from %s: %u ch %u Hz %u-bit", src.ip.c_str(), s.channels, s.sample_rate, s.bit_depth);
                }
                S.peer = src;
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
                (void)udp.send_to(src, rep, sizeof(rep));
            } else if (ptp.type == 2u) {
                const int64_t rtt_ns = (rx_ns - ptp.t1_ns) - (ptp.t3_ns - ptp.t2_ns);
                if (rtt_ns > 0 && rtt_ns < 2000000000LL) rtt.add(rtt_ns);
            }
            return;
        }
        if (!S.on) return;
        ChronoHeader h{};
        if (!parse_chrono_header(buf, len, h) || h.stream_id != S.s.stream_id) return;
        const bool is_fec = (h.version_flags & kFlagIsFec) != 0u;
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
                    if (S.calibrating) S.calib_iat.push_back(ju);
                }
                S.last_first_ns = rx_ns;
                S.last_first_pts = pts;
                S.max_f = std::max(S.max_f, f);
            }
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
            /* held up: read the socket before catching up on pulls (v1.8.0) */
            for (;;) {
                const uint32_t n = udp.recv_batch(dg, kBatch, storage, kSlot);
                for (uint32_t i = 0u; i < n; ++i) process(dg[i].data, dg[i].len, UdpEndpoint{ UdpEngine::ip_string(dg[i].src_ip), dg[i].src_port }, dg[i].rx_ns);
                if (n < kBatch) break;
            }
        }
        if (S.on) {
            pull_period_ns = static_cast<int64_t>(std::llround(static_cast<double>(S.frame_ns) / (1.0 + servo.ppm * 1e-6)));
            st.sink_ppm = sink_meas;
        }
        pump_dac(now);
        /* wait: until the next pull or 1 ms */
        int64_t next_pull = now + 1000000LL;
        if (S.on && S.start_pending) next_pull = std::min(next_pull, S.dac0);
        else if (S.on && S.dac_on) next_pull = std::min(next_pull, next_pull_t);
        (void)udp.wait_readable_until(next_pull);
        /* drain */
        if (dual) {
            for (int k = 0; k < 256; ++k) {
                UdpEndpoint src{};
                int64_t rx_ns = 0;
                int path = 0;
                const int r = udp.recv_nonblocking(one.data(), one.size(), &src, &rx_ns, &path);
                if (r <= 0) break;
                process(one.data(), static_cast<size_t>(r), src, rx_ns);
            }
        } else {
            for (;;) {
                const uint32_t n = udp.recv_batch(dg, kBatch, storage, kSlot);
                for (uint32_t i = 0u; i < n; ++i) process(dg[i].data, dg[i].len, UdpEndpoint{ UdpEngine::ip_string(dg[i].src_ip), dg[i].src_port }, dg[i].rx_ns);
                if (n < kBatch) break;
            }
        }
        const int64_t t = monotonic_time_ns();
        beat();
        if (S.on && !S.peer.ip.empty() && t >= next_probe) {
            ulac::net::PtpLitePacket q{};
            q.magic = ulac::net::kPtpMagic; q.type = 1u; q.seq = probe_seq++; q.t1_ns = t;
            uint8_t b[ulac::net::kPtpBytes];
            ulac::net::serialize_ptp_packet(q, b);
            (void)udp.send_to(S.peer, b, sizeof(b));
            next_probe = t + 250000000LL;
        }
        if (S.on && S.s.profile == 0xFFu && S.started && t >= S.next_fb) send_feedback(t);
        if (S.on && c.transport == Transport::WiFi1200 && !S.peer.ip.empty()) (void)udp.send_keepalive_if_idle(S.peer, t, 4u, true);
        /* Auto-Calibrate: 3 s of arrival jitter -> buffer = p99.9 + 2 frames + 1 ms, 2..20 ms */
        if (!S.on && calib_req.load()) { /* stays requested until a stream arrives */ }
        if (S.on && !S.calibrating && calib_req.exchange(false) && S.locked) { S.calibrating = true; S.calib_t0 = t; S.calib_iat.clear(); }
        if (S.on && S.calibrating && S.started && t - S.calib_t0 >= 3000000000LL) {
            std::vector<uint32_t> v = S.calib_iat;
            uint32_t p999 = 0u;
            if (!v.empty()) {
                const size_t k = std::min(v.size() - 1u, v.size() * 999u / 1000u);
                std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
                p999 = v[k];
            }
            const double ms = std::clamp(std::ceil(static_cast<double>(p999) / 1000.0 + 2.0 + 1.0), 2.0, 20.0);
            buffer_ms = ms;
            {
                std::lock_guard<std::mutex> g(cfg_m);
                cfg.buffer_ms = ms;
            }
            const proto::Session s = S.s;
            const UdpEndpoint peer = S.peer;
            setup(s, peer); /* restart the playout with the calibrated buffer */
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
                /* ASRC Bypass plays 1:1: the PI-PLL step is not applied, its integrator runs open-loop (saturates) and
                   means nothing; it is reported as 0 with pll_on = 0 */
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
                st.xruns = sink_xruns + (shm_h != nullptr ? shm_h->rx.overruns.load() - sink_ovr0 : 0u) + (play != nullptr ? play->xruns() : 0u);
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
                        st.state = static_cast<uint8_t>(EngineState::LiveL0BitExact); /* L0 is lossless by construction: every frame complete */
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
    auto s_prev = ulac::hal::proc_sample();
    int64_t w_prev = monotonic_time_ns(), next_beacon = 0, next_proc = w_prev + 500000000LL;
    while (!stop.load(std::memory_order_acquire)) {
        const int64_t now = monotonic_time_ns();
        const EngineConfig c = snap();
        if (ok && now >= next_beacon) {
            proto::Beacon b{};
            std::string name = c.node_name.empty() ? host_name() : c.node_name;
            std::snprintf(b.name, sizeof(b.name), "%s", name.c_str());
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
            std::string ip;
            for (int k = 0; k < 32; ++k) {
                const int r = ds.recv(buf, sizeof(buf), ip, 10); /* 10 ms: the loop also publishes the SHM telemetry */
                if (r <= 0) break;
                proto::Beacon b{};
                if (!proto::read_beacon(buf, static_cast<size_t>(r), b) || b.node_id == node_id) continue;
                std::lock_guard<std::mutex> g(peers_m);
                bool found = false;
                for (auto &p : peers) {
                    if (p.ip == ip && p.port == b.port) {
                        p.name = b.name; p.mode = b.mode; p.channels = b.channels; p.last_seen_ns = monotonic_time_ns(); found = true;
                    }
                }
                if (!found) peers.push_back(PeerInfo{ b.name, ip, b.port, b.mode, b.channels, monotonic_time_ns() });
            }
            std::lock_guard<std::mutex> g(peers_m);
            const int64_t t = monotonic_time_ns();
            peers.erase(std::remove_if(peers.begin(), peers.end(), [t](const PeerInfo &p) { return t - p.last_seen_ns > 5000000000LL; }), peers.end());
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        beat();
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

/* link telemetry in the bus header for a DAW on the slot (O(1) read, no sockets); same state logic as status() */
void Engine::Impl::publish_telemetry(const EngineConfig &c) {
    if (!shm_ok) return;
    TxStat t{};
    RxStat r{};
    (void)tx_stat.load(t);
    (void)rx_stat.load(r);
    LinkTelemetry v{};
    if (c.rx_active()) v.engine_state = r.state;
    else if (t.running) v.engine_state = t.link_down ? CL_LINK_GAP : CL_LINK_LIVE;
    else v.engine_state = t.frames > 0u ? CL_LINK_IDLE : CL_LINK_STARTING;
    v.wire_mbps = (c.tx_active() ? t.wire_mbps : 0.0) + (c.rx_active() ? r.wire_mbps : 0.0);
    v.fill_ms = c.rx_active() ? r.fill_cur_ms : 0.0;
    v.pll_ppm = c.rx_active() ? r.pll_ppm : 0.0;
    v.fec_healed = static_cast<uint32_t>(r.healed);
    v.plc_frames = static_cast<uint32_t>(r.plc_frames);
    v.underruns = static_cast<uint32_t>(r.underruns + t.xruns + r.xruns);
    v.link_gaps = static_cast<uint32_t>(r.link_gaps);
    {
        std::lock_guard<std::mutex> g(peers_m);
        v.peer_count = static_cast<uint32_t>(peers.size());
    }
    v.flags = (c.tx_active() ? CL_TELEM_TX : 0u) | (c.rx_active() ? CL_TELEM_RX : 0u) | (c.tx_active() && c.source == AudioSource::VirtualDriver ? CL_TELEM_MASK_APPLIED : 0u);
    telemetry_publish(*shm.header(), v);
}

/* =================================================================================================== */

Engine::Engine() : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    std::random_device rd;
    impl_->node_id = rd() | 1u;
    sanitize(impl_->cfg);
    impl_->test_signal.store(static_cast<uint8_t>(impl_->cfg.test_signal));
}

Engine::~Engine() { stop(); }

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

    /* virtual driver bus: created by whoever comes first (engine or driver) */
    const bool want_shm = (c.tx_active() && c.source == AudioSource::VirtualDriver) || (c.rx_active() && c.sink == AudioSink::VirtualDriver);
    I.shm_ok = false;
    if (want_shm) {
        I.shm_ok = I.shm.open_slot(c.shm_name.c_str(), true);
        if (I.shm_ok) {
            ClShmHeader *h = I.shm.header();
            h->sample_rate.store(c.sample_rate, std::memory_order_release);
            h->active_channels.store(c.channels, std::memory_order_release);
            h->engine_pid.store(static_cast<uint32_t>(current_pid()), std::memory_order_release);
            h->engine_heartbeat_ns.store(monotonic_time_ns(), std::memory_order_release);
            /* the engine owns the read side of tx and the write side of rx: start from the producers' current positions */
            h->tx.read_pos.store(h->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        }
    }
    /* physical device */
    const bool want_io = (c.tx_active() && (c.source == AudioSource::Physical || c.source == AudioSource::Loopback)) || (c.rx_active() && c.sink == AudioSink::Physical);
    if (want_io) {
        AudioIoConfig a{};
        a.sample_rate = c.sample_rate;
        a.channels = c.physical_channels;
        a.frames_per_callback = c.frame_size();
        a.input = c.tx_active() && c.source == AudioSource::Physical;
        a.output = c.rx_active() && c.sink == AudioSink::Physical;
        a.loopback = c.tx_active() && c.source == AudioSource::Loopback;
        a.backend = c.physical_backend;
        a.device = c.physical_device;
        std::string err;
        if (!I.io.open(a, err)) {
            I.last_error = err;
            RxStat r{};
            r.state = static_cast<uint8_t>(EngineState::Error);
            set_msg(r.msg, "%s", err.c_str());
            I.rx_stat.store(r);
            return false;
        }
    }
    running_.store(true, std::memory_order_release);
    if (c.tx_active()) I.tx_th = std::thread([&I]() { I.tx_main(); });
    if (c.rx_active()) I.rx_th = std::thread([&I]() { I.rx_main(); });
    if (!I.disc_th.joinable()) I.disc_th = std::thread([&I]() { I.disc_main(); });
    /* engine heartbeat for the driver */
    return true;
}

void Engine::stop() {
    Impl &I = *impl_;
    if (!running_.load() && !I.tx_th.joinable() && !I.rx_th.joinable() && !I.disc_th.joinable()) return;
    I.stop.store(true, std::memory_order_release);
    if (I.tx_th.joinable()) I.tx_th.join();
    if (I.rx_th.joinable()) I.rx_th.join();
    if (I.disc_th.joinable()) I.disc_th.join();
    I.io.close();
    if (I.shm_ok) {
        I.shm.header()->engine_pid.store(0u, std::memory_order_release);
        I.shm.close();
        I.shm_ok = false;
    }
    running_.store(false, std::memory_order_release);
    control_epoch_.fetch_add(1u);
}

EngineConfig Engine::config() const { return impl_->snap(); }

void Engine::set_config(const EngineConfig &in) {
    EngineConfig c = in;
    sanitize(c);
    EngineConfig old = impl_->snap();
    control_epoch_.fetch_add(1u);
    /* live fields */
    impl_->av_delay_ms.store(c.av_delay_ms);
    impl_->test_signal.store(static_cast<uint8_t>(c.test_signal));
    const bool same = old.mode == c.mode && old.channels == c.channels && old.sample_rate == c.sample_rate && old.bit_depth == c.bit_depth &&
                      old.quality == c.quality && old.transport == c.transport && old.fec == c.fec && old.buffer == c.buffer &&
                      old.buffer_ms == c.buffer_ms && old.asrc == c.asrc && old.tx_threads == c.tx_threads && old.rx_threads == c.rx_threads &&
                      old.peer_ip == c.peer_ip && old.peer_port == c.peer_port && old.listen_port == c.listen_port &&
                      old.primary_nic == c.primary_nic && old.secondary_nic == c.secondary_nic && old.peer_ip_b == c.peer_ip_b &&
                      old.source == c.source && old.sink == c.sink && old.physical_device == c.physical_device &&
                      old.physical_backend == c.physical_backend && old.physical_channels == c.physical_channels &&
                      old.duration_s == c.duration_s && old.tx_blackout_ms == c.tx_blackout_ms && old.timeline_lock == c.timeline_lock &&
                      old.frame_samples == c.frame_samples && old.prewarm_ms == c.prewarm_ms && old.shm_name == c.shm_name;
    {
        std::lock_guard<std::mutex> g(impl_->cfg_m);
        impl_->cfg = c;
    }
    if (running() && !same) start(c); /* structural change: restart the session */
}

bool Engine::request_auto_calibrate() {
    control_epoch_.fetch_add(1u);
    const EngineConfig c = impl_->snap();
    if (!c.rx_active() || c.buffer != BufferMode::Locked) return false;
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
    const EngineConfig c = I.snap();
    s.running = running();
    s.driver_installed = virtual_driver_installed();
    ClShmHeader *h = I.shm_ok ? I.shm.header() : nullptr;
    if (h == nullptr) {
        /* probe without creating: the driver may be running with the engine stopped */
        ShmMapping probe;
        if (probe.open_slot(c.shm_name.c_str(), false)) {
            s.driver_ready = driver_alive(*probe.header(), monotonic_time_ns());
            s.driver_io_clients = probe.header()->driver_io_running.load();
            probe.close();
        }
    } else {
        std::snprintf(s.bus_name, sizeof(s.bus_name), "%s", c.shm_name.empty() ? "system" : c.shm_name.c_str());
        s.driver_ready = driver_alive(*h, monotonic_time_ns());
        s.driver_io_clients = h->driver_io_running.load();
        uint64_t a = 0u;
        int64_t b = 0, q32 = 0;
        if (clock_read(h->clock, a, b, q32) && q32 > 0) s.driver_clock_ppm = (1e9 / c.sample_rate / (static_cast<double>(q32) / 4294967296.0) - 1.0) * 1e6;
    }
    s.device_clock_ppm = I.io.is_open() ? I.io.device_clock_ppm() : 0.0;
    if (I.io.is_open()) std::snprintf(s.device_info, sizeof(s.device_info), "%s", I.io.describe().c_str());
    /* capture / playback rings are already in t.xruns / r.xruns (per stream); add only device-level glitches */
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
    s.cpu_pct = p.cpu_pct;
    s.ram_mb = p.ram_mb;
    s.uptime_s = running() ? static_cast<double>(monotonic_time_ns() - I.t_start) / 1e9 : 0.0;
    if (!running()) {
        s.state = I.last_error.empty() ? EngineState::Idle : EngineState::Error;
        set_msg(s.message, "%s", I.last_error.empty() ? "idle" : I.last_error.c_str());
    } else if (c.rx_active()) {
        s.state = static_cast<EngineState>(r.state);
        set_msg(s.message, "%s", r.msg);
        if (c.tx_active() && t.msg[0] != '\0' && r.state == static_cast<uint8_t>(EngineState::WaitingForStream)) set_msg(s.message, "%s", t.msg);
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
    return impl_->peers;
}

bool Engine::connect_peer(size_t index) {
    PeerInfo p;
    {
        std::lock_guard<std::mutex> g(impl_->peers_m);
        if (index >= impl_->peers.size()) return false;
        p = impl_->peers[index];
    }
    EngineConfig c = impl_->snap();
    c.peer_ip = p.ip;
    c.peer_port = p.port;
    control_epoch_.fetch_add(1u);
    std::lock_guard<std::mutex> g(impl_->cfg_m);
    impl_->cfg = c;
    return true;
}

} /* namespace crosslink */
