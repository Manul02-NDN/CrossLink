/*
 * CrossLinkEngine implementation. The TX and RX paths follow the certified ULAC-256 v1.8.1-eth tool paths
 * (ulac_node run_tx_eth / run_rx_eth): same packetizers, FEC encoders, receive matrix, playout buffer, LINK_GAP
 * automaton and start margin. What is CrossLink's own: the session handshake (CLNK SESSION / BYE), the audio
 * sources and sinks (virtual driver SHM ring, physical devices, test generator), the patchbay, meters, discovery,
 * Auto-Calibrate and the status model.
 *
 * Sample rate: ULAC-256 frames are 1 ms at both rates (N = 48 at 48 kHz, N = 96 at 96 kHz). The engine derives
 * every time <-> sample conversion from the stream rate. libulac256 itself is 48 kHz-centric in four constants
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
    return n;
}

namespace {

constexpr int64_t kFrameNs = 1000000; /* one ULAC-256 frame = 1 ms at 48 and 96 kHz */
constexpr int64_t kGapNs = 25000000;  /* v1.8.0 LINK_GAP threshold */
constexpr uint32_t kWarmFrames = 300u;

int64_t frames_ns(uint64_t f) { return static_cast<int64_t>(f) * kFrameNs; }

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
 * The fill seen by the engine swings by one burst; the servo keeps the mean fill at half a burst + 2 frames so the
 * minimum never reaches zero. Peak-hold with a slow decay (~10 s) so a smaller buffer is followed.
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
    double target_frames(uint32_t n) const { return std::max(4.0, burst / static_cast<double>(n) * 0.5 + 2.0); }
};

struct ClockServo {
    double ppm = 0.0;
    double target = 0.0;
    bool producer = false;
    double update(double measured_ppm, double fill_frames) {
        /* 1 frame off the target asks for 20 ppm; bounded to +/- 1000 ppm in total */
        const double err = producer ? (target - fill_frames) : (fill_frames - target);
        const double p = measured_ppm + 20.0 * err;
        ppm = std::clamp(p, -1000.0, 1000.0);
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
    double   source_ppm;
    double   rtt_us;
    char     msg[96];
};

struct RxStat {
    uint8_t  state;
    uint8_t  running;
    uint8_t  profile;
    uint16_t channels;
    uint64_t frames, complete, exact, mismatch, healed, plc_frames, raw_lost, underruns, overruns, link_gaps, xruns, sink_primes;
    int32_t  max_err;
    double   wire_mbps, pkt_s, fill_min_ms, fill_cur_ms, fill_target_ms, pll_ppm, sink_ppm, rtt_us, calibrated_ms;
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

    ShmMapping shm;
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
    uint64_t gate_closes = 0u;  /* shortfalls after the gate had opened */
    uint64_t burst_hint = 0u;   /* largest producer burst in frames (TX BurstMeter), for ring sources */

    bool clocked() const {
        if (kind == AudioSource::VirtualDriver) return shm != nullptr && driver_alive(*shm, monotonic_time_ns());
        return kind == AudioSource::Physical || kind == AudioSource::Loopback;
    }
    double fill_frames() const {
        if (kind == AudioSource::VirtualDriver && shm != nullptr) return static_cast<double>(ring_available(shm->tx)) / n;
        if (ring != nullptr) return static_cast<double>(ring->available()) / n;
        return 0.0;
    }
    /* returns the frames that were really there (the rest is zero) */
    uint32_t read(int32_t *planar_src) {
        if (kind == AudioSource::VirtualDriver && shm != nullptr && !driver_alive(*shm, monotonic_time_ns())) {
            gate_open = false;
            std::memset(planar_src, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t)); /* driver idle: silence */
            return 0u;
        }
        if (kind == AudioSource::VirtualDriver && shm != nullptr) {
            /* start gate: the driver delivers whole IO buffers (up to 2048 frames) at once, the TX consumes one frame per
               frame period. Reading starts only once one IO buffer + 2 frames are queued, and never consumes a partial
               frame: on a shortfall the gate closes (one frame of silence, no samples lost) and reopens at the same
               level. The servo then holds the mean fill at half an IO buffer + 2 frames. */
            const uint64_t avail = ring_available(shm->tx);
            const uint64_t io = shm->driver_io_frames.load(std::memory_order_relaxed);
            const uint64_t start = std::max<uint64_t>(io, n) + 2u * n;
            if (!gate_open && avail >= start) gate_open = true;
            if (gate_open && avail < n) {
                gate_open = false;
                ++gate_closes;
                shm->tx.underruns.fetch_add(1u, std::memory_order_relaxed);
            }
            if (!gate_open) {
                std::memset(planar_src, 0, static_cast<size_t>(src_ch) * n * sizeof(int32_t));
                return 0u;
            }
            const uint32_t drv_ch = std::min<uint32_t>(shm->driver_channels.load(std::memory_order_acquire), CL_SHM_MAX_CH);
            const uint32_t c = std::min<uint32_t>(std::max<uint32_t>(drv_ch, 1u), src_ch);
            const uint32_t got = ring_read(shm, shm->tx, c, n, [planar_src, this](uint32_t k) { return planar_src + static_cast<size_t>(k) * n; });
            if (c < src_ch) std::memset(planar_src + static_cast<size_t>(c) * n, 0, static_cast<size_t>(src_ch - c) * n * sizeof(int32_t));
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
            const uint64_t avail = ring->available();
            /* before the BurstMeter has seen a burst, assume a 10 ms device period (WASAPI default, CoreAudio 512) */
            const uint64_t burst = burst_hint > 0u ? burst_hint : static_cast<uint64_t>(n) * 10u;
            const uint64_t start = std::max<uint64_t>(burst, n) + 2u * n;
            if (!gate_open && avail >= start) gate_open = true;
            if (gate_open && avail < n) { gate_open = false; ++gate_closes; }
            if (!gate_open) {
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

    /* pre-warm the RX: SESSION + PTP for 200 ms */
    for (int k = 0; k < 10 && !stop.load(); ++k) {
        send_session();
        ulac::net::PtpLitePacket q{};
        q.magic = ulac::net::kPtpMagic; q.type = 1u; q.seq = ptp_seq++; q.t1_ns = monotonic_time_ns();
        uint8_t b[ulac::net::kPtpBytes];
        ulac::net::serialize_ptp_packet(q, b);
        udp.send_to(peer, b, sizeof(b));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        drain(0);
    }

    ClockServo servo;
    servo.target = 4.0; /* keep 4 frames of source audio queued (more for bursty sources, see BurstMeter) */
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
                servo.target = src_burst.target_frames(N);
                if (src.kind == AudioSource::VirtualDriver && src.shm != nullptr)
                    servo.target = std::max(servo.target, static_cast<double>(src.shm->driver_io_frames.load(std::memory_order_relaxed)) / N * 0.5 + 2.0);
                ppm = servo.update(meas, src.fill_frames());
                st.source_ppm = meas;
            }
            next_deadline += static_cast<int64_t>(std::llround(static_cast<double>(kFrameNs) / (1.0 + ppm * 1e-6)));
        }
        const int64_t target = next_deadline;
        if (target >= t_end) break;
        drain(t0);
        ulac::hal::precise_wait_until(target, ulac::hal::kSpinNs);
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
        uint32_t rate = 48000u, reorder = 8u, target = 0u, start_margin = 0u;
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
        SlidingMin transit{ 20000000LL };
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
    };
    Session S;
    double buffer_ms = c.buffer_ms;
    bool had_session = false;
    uint64_t lifetime_gaps = 0u;

    /* sink */
    ClShmHeader *shm_h = (c.sink == AudioSink::VirtualDriver && shm_ok) ? shm.header() : nullptr;
    const uint64_t sink_ovr0 = shm_h != nullptr ? shm_h->rx.overruns.load() : 0u; /* bus counters outlive streams */
    LocalRing *play = c.sink == AudioSink::Physical ? &io.playback() : nullptr;
    const uint16_t sink_ch = c.sink == AudioSink::Physical ? io.channels() : static_cast<uint16_t>(CL_SHM_MAX_CH);
    ClockServo servo;
    servo.target = 4.0;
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
        S.locked = c.buffer == BufferMode::Locked;
        S.buffer_ms = buffer_ms + static_cast<double>(av_delay_ms.load());
        const uint32_t smp_ms = S.rate / 1000u;
        S.reorder = S.locked ? std::clamp(static_cast<uint32_t>(buffer_ms), 8u, 23u) - 3u : 40u;
        if (S.locked && s.transport == static_cast<uint8_t>(Transport::Jumbo8900)) S.reorder = std::min<uint32_t>(S.reorder, 10u);
        const uint32_t slots = std::max<uint32_t>(S.locked ? 16u : 48u, S.reorder + 3u);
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

    auto ref_index = [&](uint64_t f) -> size_t {
        /* the TX numbers generator frames from its seq_base: frame index = f - seq_base / N */
        const uint64_t g = f - S.s.seq_base / S.N;
        return static_cast<size_t>(g % S.ref_hash.size());
    };

    auto media_phase_q8 = [&](int64_t t) {
        const int64_t m = S.transit.get(t);
        if (m != INT64_MAX) S.held_transit = m;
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
        if (S.next_pop >= S.first_f + kWarmFrames) {
            S.pb->push_frame(S.pcm.data(), 0u, 0);
            if (S.pb->in_link_gap() && full) {
                int32_t ph_next = 0;
                if (S.dac_on) { ++S.next_pop; ph_next = media_phase_q8(S.dac0 + frames_ns(S.pulls)); --S.next_pop; }
                if (ph_next > 2 * S.N_q8 || ph_next < -2 * S.N_q8) ph_next = 0;
                S.pb->recenter_after_gap(ph_next, S.start_margin);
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

    int64_t pull_period_ns = kFrameNs;
    int64_t next_pull_t = 0;
    /*
     * Sink ring priming: the audio clock side consumes a whole IO buffer at once. When the playout starts, and after
     * every consumer underrun, the ring is topped up with silence to the servo target (half an IO buffer + 2 frames
     * above one buffer) so the first bursts find a full buffer; the servo then holds it there.
     */
    bool sink_primed = false;
    uint64_t sink_under_seen = 0u;
    std::vector<int32_t> zero_frame(96u, 0); /* one lane of the largest frame (96 samples at 96 kHz) */
    uint64_t sink_primes = 0u;
    auto prime_sink = [&](void *base, ClShmRing &R, uint32_t chans) {
        const uint64_t u = R.underruns.load(std::memory_order_relaxed);
        if (sink_primed && u == sink_under_seen) return;
        uint64_t io = shm_h != nullptr ? shm_h->driver_io_frames.load(std::memory_order_relaxed) : 0u;
        if (io == 0u) io = static_cast<uint64_t>(sink_burst.burst);
        const uint64_t want = io + static_cast<uint64_t>(std::max(servo.target, 4.0) * S.N);
        uint64_t have = ring_available(R);
        while (have + S.N <= want) {
            ring_write(base, R, chans, S.N, [&](uint32_t) -> const int32_t * { return zero_frame.data(); });
            have += S.N;
            ++sink_primes;
        }
        sink_primed = true;
        sink_under_seen = R.underruns.load(std::memory_order_relaxed);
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
            if (shm_h->driver_io_running.load(std::memory_order_acquire) != 0u) {
                prime_sink(shm_h, shm_h->rx, dch);
                ring_write(shm_h, shm_h->rx, dch, S.N, [&](uint32_t k) -> const int32_t * { return S.out.data() + static_cast<size_t>(k) * S.N; });
            } else {
                sink_primed = false;
            }
        } else if (play != nullptr && play->ready()) {
            prime_sink(play->base(), play->ring(), oc);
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
        if (!S.in_gap && S.started && S.pb->fill_samples() < S.N + 8u && S.next_pop >= S.max_f && t_nominal - S.last_rx_ns > kFrameNs) {
            pop_one();
            S.max_f = std::max(S.max_f, S.next_pop - 1u);
        }
        S.pb->set_media_phase_q8(media_phase_q8(t_nominal));
        S.pb->pull_frame(S.dac.data());
        ++S.pulls;
        S.fill_min = std::min(S.fill_min, S.pb->fill_samples());
        sink_write();
    };

    auto sink_ppm_update = [&]() {
        double meas = 0.0, fill = 4.0;
        if (shm_h != nullptr && driver_alive(*shm_h, monotonic_time_ns())) {
            uint64_t a = 0u;
            int64_t b = 0, q32 = 0;
            if (clock_read(shm_h->clock, a, b, q32) && q32 > 0) meas = (1e9 / S.rate / (static_cast<double>(q32) / 4294967296.0) - 1.0) * 1e6;
            fill = static_cast<double>(ring_available(shm_h->rx)) / S.N;
            sink_burst.observe(shm_h->rx.read_pos.load(std::memory_order_acquire), monotonic_time_ns());
        } else if (play != nullptr) {
            meas = io.device_clock_ppm();
            fill = static_cast<double>(play->available()) / S.N;
            sink_burst.observe(play->ring().read_pos.load(std::memory_order_acquire), monotonic_time_ns());
        } else {
            return 0.0;
        }
        servo.target = sink_burst.target_frames(S.N);
        if (shm_h != nullptr) servo.target = std::max(servo.target, static_cast<double>(shm_h->driver_io_frames.load(std::memory_order_relaxed)) / S.N * 0.5 + 2.0);
        const double p = servo.update(meas, fill);
        S.pb->set_dac_ppm(static_cast<int32_t>(std::lround(p)));
        return meas;
    };

    auto pump_dac = [&](int64_t now) {
        if (!S.on) return;
        if (S.start_pending && now >= S.dac0) { S.start_pending = false; S.dac_on = true; next_pull_t = S.dac0; }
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
        fb.buffer_pressure_pct = static_cast<uint16_t>(S.pops < 2u * kWarmFrames ? 0u : std::min<uint32_t>(100u, S.pb->target_delay_samples() * 100u / std::max<uint32_t>(1u, static_cast<uint32_t>(75u * S.rate / 1000u))));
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
        if (S.on && S.dac_on && now - next_pull_t > kFrameNs) {
            /* held up: read the socket before catching up on pulls (v1.8.0) */
            for (;;) {
                const uint32_t n = udp.recv_batch(dg, kBatch, storage, kSlot);
                for (uint32_t i = 0u; i < n; ++i) process(dg[i].data, dg[i].len, UdpEndpoint{ UdpEngine::ip_string(dg[i].src_ip), dg[i].src_port }, dg[i].rx_ns);
                if (n < kBatch) break;
            }
        }
        if (S.on) {
            const double sp = sink_ppm_update();
            pull_period_ns = static_cast<int64_t>(std::llround(static_cast<double>(kFrameNs) / (1.0 + servo.ppm * 1e-6)));
            st.sink_ppm = sp;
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
                st.pll_ppm = static_cast<double>(S.pb->pll_integrator_q32()) * 1e6 / 4294967296.0;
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
                const int r = ds.recv(buf, sizeof(buf), ip, 50);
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
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        beat();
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
        I.shm_ok = I.shm.open(nullptr, true);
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
                      old.duration_s == c.duration_s && old.tx_blackout_ms == c.tx_blackout_ms;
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
    ClShmHeader *h = I.shm_ok ? const_cast<ShmMapping &>(I.shm).header() : nullptr;
    if (h == nullptr) {
        /* probe without creating: the driver may be running with the engine stopped */
        ShmMapping probe;
        if (probe.open(nullptr, false)) {
            s.driver_ready = driver_alive(*probe.header(), monotonic_time_ns());
            s.driver_io_clients = probe.header()->driver_io_running.load();
            probe.close();
        }
    } else {
        s.driver_ready = driver_alive(*h, monotonic_time_ns());
        s.driver_io_clients = h->driver_io_running.load();
        uint64_t a = 0u;
        int64_t b = 0, q32 = 0;
        if (clock_read(h->clock, a, b, q32) && q32 > 0) s.driver_clock_ppm = (1e9 / c.sample_rate / (static_cast<double>(q32) / 4294967296.0) - 1.0) * 1e6;
    }
    s.device_clock_ppm = I.io.is_open() ? I.io.device_clock_ppm() : 0.0;
    /* capture / playback rings are already in t.xruns / r.xruns (per stream); add only device-level glitches */
    s.xruns = t.xruns + r.xruns + (I.io.is_open() ? I.io.device_xruns() : 0u);
    s.tx_frames = t.frames; s.tx_packets = t.packets; s.tx_repairs = t.repairs; s.tx_send_fail = t.send_fail;
    s.tx_wire_mbps = t.wire_mbps; s.tx_pkt_s = t.pkt_s; s.tx_profile = t.profile; s.tx_fec_pct = t.fec_pct; s.tx_link_down = t.link_down != 0u;
    s.rx_frames = r.frames; s.rx_complete = r.complete; s.rx_exact = r.exact; s.rx_mismatch = r.mismatch; s.rx_healed = r.healed;
    s.rx_plc_frames = r.plc_frames; s.rx_raw_lost = r.raw_lost; s.rx_sink_primes = r.sink_primes; s.rx_underruns = r.underruns; s.rx_overruns = r.overruns;
    s.rx_link_gaps = r.link_gaps; s.rx_max_err = r.max_err; s.rx_wire_mbps = r.wire_mbps; s.rx_pkt_s = r.pkt_s;
    s.fill_min_ms = r.fill_min_ms; s.fill_cur_ms = r.fill_cur_ms; s.fill_target_ms = r.fill_target_ms; s.pll_ppm = r.pll_ppm;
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
