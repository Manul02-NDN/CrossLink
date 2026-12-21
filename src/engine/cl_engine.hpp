/*
 * CrossLinkEngine — the ULAC-256 v1.8.1-eth network audio engine of CrossLink.
 *
 *   sources (TX):  CrossLink Virtual Driver (SHM direct) | physical OS device (CoreAudio / WASAPI / ASIO) |
 *                  WASAPI loopback (Windows) | test signal generator
 *   sinks (RX):    CrossLink Virtual Driver (SHM direct) | physical OS device | none (meters only)
 *   network:       ULAC-256 v3 superframes (1472 B Ethernet / 1200 B Wi-Fi + anti-PSM keep-alive / 8900 B jumbo),
 *                  FEC off / RAID-6 4-lane / K-lane Cauchy 12..33 % / Ghost (v2 container), dual-path NIC,
 *                  LOCKED (+ Auto-Calibrate 3 s) or ADAPTIVE playout with the PI-PLL + ASRC of libulac256,
 *                  persistent LINK_GAP wait (v1.8.1), CLNK discovery beacons, RTT pings, ChronoFeedback for ADAPTIVE AIMD.
 *
 * Threads: one TX thread (frame clock), one RX thread (socket + playout pulls), one discovery thread, the audio
 * device callback (physical I/O), and libulac256 worker pools (TX / RX threads 1..4). The audio paths are lock-free:
 * SPSC rings between the device callback and the engine threads, SeqLock snapshots for status and meters.
 */
#ifndef CROSSLINK_ENGINE_HPP
#define CROSSLINK_ENGINE_HPP

#include "cl_meter.hpp"
#include "cl_patchbay.hpp"
#include "cl_seqlock.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace crosslink {

enum class Mode : uint8_t { TX = 0, RX = 1, Duplex = 2 };
enum class AudioSource : uint8_t { VirtualDriver = 0, Physical = 1, TestGenerator = 2, Loopback = 3 };
enum class AudioSink : uint8_t { VirtualDriver = 0, Physical = 1, None = 2 };
enum class TestSignal : uint8_t { Silence = 0, Sine1k = 1, StudioHarmonicMix = 2, ChannelIdImpulse = 3 };
enum class Quality : uint8_t { L0 = 0, L1 = 1, L2 = 2, L3 = 3, Adaptive = 4 };
enum class Transport : uint8_t { Eth1472 = 0, WiFi1200 = 1, Jumbo8900 = 2 };
enum class Fec : uint8_t { Off = 0, Raid6 = 1, Cauchy12 = 2, Cauchy25 = 3, Cauchy33 = 4, Ghost = 5 };
enum class BufferMode : uint8_t { Locked = 0, Adaptive = 1 };
enum class AsrcMode : uint8_t { AutoPll = 0, Bypass = 1 };

enum class EngineState : uint8_t {
    Idle = 0,
    Starting,
    WaitingForStream,   /* RX: socket open, no stream yet */
    Calibrating,        /* Auto-Calibrate 3 s */
    LiveL0BitExact,     /* RX L0: every frame of the last second complete and verified / lossless */
    Live,               /* streaming (TX, or RX in L1..L3) */
    FecHealing,         /* RX: FEC repaired datagrams in the last second */
    Concealing,         /* RX: PLC frames in the last second */
    LinkGap,            /* RX: LINK_GAP - waiting for the link */
    Error
};
const char *state_name(EngineState s);

struct EngineConfig {
    Mode        mode = Mode::TX;
    uint16_t    channels = 256u;          /* 2..256 */
    uint32_t    sample_rate = 48000u;     /* 48000 / 96000 */
    uint8_t     bit_depth = 24u;          /* 16 / 24 */
    Quality     quality = Quality::L0;
    Transport   transport = Transport::Eth1472;
    Fec         fec = Fec::Raid6;
    BufferMode  buffer = BufferMode::Locked;
    double      buffer_ms = 12.0;         /* LOCKED 2..20 ms */
    AsrcMode    asrc = AsrcMode::AutoPll;
    uint8_t     tx_threads = 1u;          /* 1..4 */
    uint8_t     rx_threads = 1u;          /* 1..4 */
    uint32_t    av_delay_ms = 0u;         /* ChronoAnchor A/V delay 0..500 ms (added to the RX playout) */
    std::string peer_ip = "";             /* TX destination */
    uint16_t    peer_port = 50210u;
    uint16_t    listen_port = 50210u;     /* RX */
    std::string primary_nic = "";         /* local IPv4 of path A ("" = any) */
    std::string secondary_nic = "";       /* local IPv4 of path B ("" = no dual path) */
    std::string peer_ip_b = "";           /* path B destination ("" = same as peer_ip) */
    AudioSource source = AudioSource::TestGenerator;
    AudioSink   sink = AudioSink::VirtualDriver;
    TestSignal  test_signal = TestSignal::StudioHarmonicMix;
    std::string physical_device = "";     /* OS device / endpoint name substring ("" = system default) */
    std::string physical_backend = "";    /* Windows: "", "asio", "wasapi-shared", "wasapi-exclusive" */
    uint16_t    physical_channels = 2u;
    std::string node_name = "";           /* discovery name ("" = host name) */
    bool        verify = true;            /* RX: compare test-generator streams against the reference */
    uint32_t    duration_s = 0u;          /* headless runs: 0 = until stop() */
    uint32_t    rx_eof_timeout_ms = 0u;   /* v1.8.1: 0 = never leave on silence */
    uint32_t    tx_blackout_start_ms = 0u, tx_blackout_ms = 0u; /* test hook: suppress TX sends for a while */
    /* v1.0.2: after a LINK_GAP the playout resumes on the pre-gap timeline, to the sample (sample_seq_64), instead of
       at the media-phase estimate (which lands a few samples off, by the jitter of the first packet back) */
    bool        timeline_lock = true;
    uint16_t    frame_samples = 0u;       /* ULAC-256 frame N: 32 / 48 / 96 / 192 samples; 0 = 1 ms (48 or 96) */
    std::string shm_name = "";            /* virtual-driver bus slot: "" = system slot of the installed drivers,
                                             "CrossLink_DAW_Direct" = the DAW's direct slot (letters, digits, _ -) */
    uint32_t    prewarm_ms = 0u;          /* TX SESSION / PTP pre-warm before the first media: 0 = by transport
                                             (Ethernet / Jumbo 20 ms, Wi-Fi 1200 200 ms), else 1..1000 ms */

    uint16_t frame_size() const {
        if (frame_samples == 32u || frame_samples == 48u || frame_samples == 96u || frame_samples == 192u) return frame_samples;
        return static_cast<uint16_t>(sample_rate >= 96000u ? 96u : 48u); /* 1 ms */
    }
    /* duration of one frame (N / rate) */
    int64_t  frame_ns() const { return static_cast<int64_t>(frame_size()) * 1000000000LL / static_cast<int64_t>(sample_rate); }
    uint32_t prewarm_effective_ms() const { return prewarm_ms != 0u ? prewarm_ms : (transport == Transport::WiFi1200 ? 200u : 20u); }
    size_t   mtu_payload() const { return transport == Transport::Jumbo8900 ? 8900u : (transport == Transport::WiFi1200 ? 1200u : 1472u); }
    bool     tx_active() const { return mode == Mode::TX || mode == Mode::Duplex; }
    bool     rx_active() const { return mode == Mode::RX || mode == Mode::Duplex; }
};

/* Clamps every field into its legal range; returns the number of fields changed */
int sanitize(EngineConfig &c);

struct PeerInfo {
    std::string name;
    std::string ip;
    uint16_t    port = 0u;
    uint8_t     mode = 0u;
    uint16_t    channels = 0u;
    int64_t     last_seen_ns = 0;
};

/* A status snapshot (published by the engine threads, read by the UI at 60 FPS) */
struct EngineStatus {
    EngineState state = EngineState::Idle;
    bool        running = false;
    bool        driver_ready = false;      /* the virtual driver's heartbeat is live */
    bool        driver_installed = false;  /* the driver bundle / ASIO registration exists */
    uint32_t    driver_io_clients = 0u;
    char        bus_name[40] = {};         /* mapped SHM slot ("" = none) */
    double      driver_clock_ppm = 0.0;    /* driver sample clock vs host monotonic */
    double      device_clock_ppm = 0.0;    /* physical device clock vs host monotonic */
    char        device_info[96] = {};      /* physical device: backend, sharing mode, rate, burst */
    uint64_t    xruns = 0u;                /* device + SHM ring under/overruns */
    /* TX */
    uint64_t tx_frames = 0u, tx_packets = 0u, tx_repairs = 0u, tx_send_fail = 0u;
    double   tx_wire_mbps = 0.0, tx_pkt_s = 0.0;
    uint8_t  tx_profile = 0u;               /* current profile (ADAPTIVE moves it) */
    uint8_t  tx_fec_pct = 0u;
    bool     tx_link_down = false;
    /* RX */
    uint64_t rx_frames = 0u, rx_complete = 0u, rx_exact = 0u, rx_mismatch = 0u, rx_healed = 0u, rx_plc_frames = 0u;
    uint64_t rx_raw_lost = 0u, rx_underruns = 0u, rx_overruns = 0u, rx_link_gaps = 0u;
    uint64_t rx_sink_primes = 0u;          /* silence frames written to top up the sink ring (playout start + after a consumer underrun) */
    int32_t  rx_max_err = 0;
    double   rx_wire_mbps = 0.0, rx_pkt_s = 0.0;
    double   fill_min_ms = 0.0, fill_cur_ms = 0.0, fill_target_ms = 0.0;
    double   pll_ppm = 0.0;
    bool     pll_active = false;           /* RX with ASRC Auto PI-PLL (Bypass: no PLL, pll_ppm = 0) */
    /* ring servos: rate vs the host clock and the lowest ring fill of the last stat period (source ring for TX,
       sink ring for RX; ms) */
    double   tx_servo_ppm = 0.0, tx_src_fill_min_ms = 0.0;
    double   rx_sink_servo_ppm = 0.0, rx_sink_fill_min_ms = 0.0;
    uint64_t tx_late_sends = 0u;           /* frames whose read + encode took longer than half a frame (sent late) */
    uint64_t tx_src_trimmed = 0u;          /* source samples dropped when the TX gate first opened (backlog above the start level) */
    uint64_t rx_sink_align_skips = 0u;     /* playout frames not written while waiting for the sink consumer's phase */
    uint64_t rx_tl_relocks = 0u;           /* LINK_GAP returns placed on the pre-gap timeline (timeline lock) */
    int64_t  rx_tl_last_delta = 0;         /* samples between the media-phase recentre and the timeline-lock recentre (last gap) */
    uint64_t rx_tl_fallbacks = 0u;         /* gaps where the lock could not hold (level outside the playout ring) */
    double   rtt_us = 0.0;
    double   calibrated_ms = 0.0;
    uint16_t rx_channels = 0u;
    uint8_t  rx_profile = 0u;
    /* process */
    double   cpu_pct = 0.0;
    double   ram_mb = 0.0;
    double   uptime_s = 0.0;
    char     message[160] = {};
};

class Engine {
public:
    Engine();
    ~Engine();
    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;

    bool start(const EngineConfig &cfg);
    void stop();
    bool running() const { return running_.load(std::memory_order_acquire); }

    /* Configuration: fields that can change live are applied at once, the rest restart the session if running */
    EngineConfig config() const;
    void         set_config(const EngineConfig &cfg);

    /* Auto-Calibrate 3 s (RX, LOCKED): measures the arrival jitter, then sets buffer_ms */
    bool request_auto_calibrate();

    EngineStatus status() const;
    void         meters(MeterSnapshot &out, bool tx_side) const;
    void         reset_peaks();

    Patchbay &tx_patch() { return tx_patch_; }
    Patchbay &rx_patch() { return rx_patch_; }

    std::vector<PeerInfo> peers() const;
    bool connect_peer(size_t index); /* copies the peer's address into the config (one click) */

    /* Driver state probes (no side effects) */
    static bool virtual_driver_installed();

    /* counters for the UI test: how many control actions reached the engine */
    uint64_t control_epoch() const { return control_epoch_.load(std::memory_order_relaxed); }

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
    std::atomic<bool>     running_{false};
    std::atomic<uint64_t> control_epoch_{0u};
    Patchbay              tx_patch_;
    Patchbay              rx_patch_;
};

} /* namespace crosslink */
#endif
