/*
 * CrossLinkEngine v1.1.0-ulac — the ULAC-256 v1.9.0-unified network audio & MIDI2 engine of CrossLink.
 *
 *   sources (TX):  CrossLink Virtual Driver (SHM Slot 1 + Slot 2 DAW Direct) | physical OS device (CoreAudio / WASAPI / ASIO) |
 *                  WASAPI loopback (Windows) | test signal generator
 *   sinks (RX):    CrossLink Virtual Driver (SHM Slot 1 + Slot 2 DAW Direct + Slot 3 SPMC Broadcast Tap + Dormant Legacy 64-ch Mirror) |
 *                  physical OS device (0 startup XRUNs via deferred WASAPI Exclusive DMA arming) | none (meters + Tap)
 *   network:       ULAC-256 v3 superframes (1472 B Ethernet / 1200 B Wi-Fi + anti-PSM keep-alive / 8900 B jumbo),
 *                  FEC off / RAID-6 4-lane / K-lane Cauchy 12..33 % / Ghost (v2 container), dual-path NIC,
 *                  LOCKED (+ Auto-Calibrate 3 s) or ADAPTIVE playout with PI-PLL + Q24 SIMD ASRC (0 RT heap allocations!),
 *                  Direct Stagebox Peer mode (accepts ChronoOS ULAC-256 v3 without blocking on legacy CLNK SESSION),
 *                  and canonical Network MIDI2 (ulac/ulac_midi.h: 'L','V' 0x8 + 'C','L' 0x5, 16-event redundancy, HMAC-64).
 */
#ifndef CROSSLINK_ENGINE_HPP
#define CROSSLINK_ENGINE_HPP

#include "cl_meter.hpp"
#include "cl_midi_bridge.hpp"
#include "cl_multi_device.hpp"
#include "cl_patchbay.hpp"
#include "cl_seqlock.hpp"
#include "cl_server_ctrl.hpp"
#include "cl_stagebox_sync.hpp"
#include "lanvid/afv_tally_controller.hpp"
#include "lanvid/broadcast_bus_lipsync_delay.hpp"
#include "lanvid/intercom_iem_ducker.hpp"
#include "ulac/ulac_midi.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#define CROSSLINK_VERSION_STRING "1.5.1-unified"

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
    bool        auto_av_lipsync = false;  /* ARCH-03 Auto A/V Lip-Sync (0..120 ms on Broadcast Tap ONLY; Stage/FOH/IEM = 0 samples) */
    bool        afv_auto_mix = false;     /* ARCH-05A Audio-Follows-Video (AFV) via LanVidTallyArb_v1 with Manual Override */
    std::string peer_ip = "";             /* TX destination (and Direct Stagebox Peer filter) */
    uint16_t    peer_port = 50210u;       /* TX destination UDP port (--tx-port) */
    uint16_t    listen_port = 50210u;     /* RX listen UDP port (--rx-port / --port) */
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
    bool        timeline_lock = true;     /* v1.0.2: 0-sample phase lock across LINK_GAP */
    uint16_t    frame_samples = 0u;       /* ULAC-256 frame N: 24 / 32 / 48 / 96 / 192 samples; 0 = 1 ms (48 or 96) */
    std::string shm_name = "";            /* primary SPSC bus slot: "" = system slot, or "CrossLink_DAW_Direct" */
    uint32_t    prewarm_ms = 0u;          /* TX SESSION / PTP pre-warm before first media: 0 = 20 ms Eth / 200 ms Wi-Fi */

    /* v1.1.0 / v1.2.0-unified ecosystem options */
    bool        direct_stagebox = false;       /* auto-accept ULAC-256 Container v3 without waiting for CLNK SESSION */
    bool        enable_daw_direct_slot = true; /* when shm_name=="", also serve Slot 2 CrossLink_DAW_Direct in parallel */
    bool        enable_broadcast_tap = true;   /* publish Slot 3 CrossLink_Broadcast_Tap (256-ch SPMC for OBS/Monitor) */
    bool        enable_legacy_mirror = true;   /* dormant CrossLinkAudioBus_v1 64-ch float32 AVX2 mirror (0% CPU idle) */

    /* v1.2.0-unified Stagebox CSPL2 (:50211) Name Sync, Built-in LAN MIDI2 (:50215) Bridge & CIEM2 (:50212) Stage IEM */
    bool           cspl2_sync        = true;
    uint16_t       cspl2_port        = CHRONO_PORT_MANIFEST; /* 50211 */
    bool           midi_bridge       = false;
    MidiBridgeMode midi_mode         = MidiBridgeMode::Direct;
    bool           midi_multicast    = false;
    bool           midi_require_hmac = true;
    uint16_t       midi_port         = ULAC_MIDI_DEFAULT_PORT; /* 50215 */
    std::string    midi_stagebox_ip  = "";
    std::string    midi_port_in      = "auto";
    std::string    midi_port_out     = "auto";
    uint8_t        iem_bus           = 0u; /* 0 = OFF, 1..16 = Aux/IEM 1..16 (:50212, 0.50 ms 24-sample + Twin-Tail) */
    uint16_t       iem_port          = CHRONO_PORT_ULAC_IEM; /* 50212 */
    std::string    tandem_key_hex    = ""; /* optional 64-hex shared HMAC-SHA256-64 key */

    /* Simple On-Air 3-Step Workflow: Split Loop-Free 256 RX->DAW + DAW Return Pair X-Y -> Physical Out */
    bool           simple_on_air         = false;
    uint16_t       daw_return_ch_l       = 0u;    /* 0..255 (default 0 = Ch 1) */
    uint16_t       daw_return_ch_r       = 1u;    /* 0..255 (default 1 = Ch 2) */
    bool           direct_server_preview = false; /* Quick soundcard check before opening DAW */

    uint16_t frame_size() const {
        if (frame_samples == 24u || frame_samples == 32u || frame_samples == 48u || frame_samples == 96u || frame_samples == 192u)
            return frame_samples;
        return static_cast<uint16_t>(sample_rate >= 96000u ? 96u : 48u); /* 1 ms */
    }
    int64_t  frame_ns() const { return static_cast<int64_t>(frame_size()) * 1000000000LL / static_cast<int64_t>(sample_rate); }
    uint32_t prewarm_effective_ms() const { return prewarm_ms != 0u ? prewarm_ms : (transport == Transport::WiFi1200 ? 200u : 20u); }
    size_t   mtu_payload() const { return transport == Transport::Jumbo8900 ? 8900u : (transport == Transport::WiFi1200 ? 1200u : 1472u); }
    bool     tx_active() const { return mode == Mode::TX || mode == Mode::Duplex; }
    bool     rx_active() const { return mode == Mode::RX || mode == Mode::Duplex; }
};

int sanitize(EngineConfig &c);

struct PeerInfo {
    std::string name;
    std::string ip;
    uint16_t    port = 0u;
    uint8_t     mode = 0u;
    uint16_t    channels = 0u;
    int64_t     last_seen_ns = 0;
    bool        on_air_streaming = false;
    uint8_t     source_kind = 0u;
    std::string source_title;
};

struct EngineStatus {
    EngineState state = EngineState::Idle;
    bool        running = false;
    bool        driver_ready = false;      /* Slot 1 virtual driver heartbeat is live */
    bool        daw_direct_ready = false;  /* Slot 2 CrossLink_DAW_Direct client heartbeat is live */
    bool        broadcast_tap_active = false; /* Slot 3 CrossLink_Broadcast_Tap mapped */
    bool        legacy_mirror_active = false; /* Legacy CrossLinkAudioBus_v1 reader currently awake */
    bool        driver_installed = false;
    uint32_t    driver_io_clients = 0u;
    char        bus_name[40] = {};
    double      driver_clock_ppm = 0.0;
    double      device_clock_ppm = 0.0;
    char        device_info[96] = {};
    uint64_t    xruns = 0u;
    /* TX */
    uint64_t tx_frames = 0u, tx_packets = 0u, tx_repairs = 0u, tx_send_fail = 0u;
    double   tx_wire_mbps = 0.0, tx_pkt_s = 0.0;
    uint8_t  tx_profile = 0u;
    uint8_t  tx_fec_pct = 0u;
    bool     tx_link_down = false;
    /* RX */
    uint64_t rx_frames = 0u, rx_complete = 0u, rx_exact = 0u, rx_mismatch = 0u, rx_healed = 0u, rx_plc_frames = 0u;
    uint64_t rx_raw_lost = 0u, rx_underruns = 0u, rx_overruns = 0u, rx_link_gaps = 0u;
    uint64_t rx_sink_primes = 0u;
    int32_t  rx_max_err = 0;
    double   rx_wire_mbps = 0.0, rx_pkt_s = 0.0;
    double   fill_min_ms = 0.0, fill_cur_ms = 0.0, fill_target_ms = 0.0;
    double   pll_ppm = 0.0;
    bool     pll_active = false;
    double   tx_servo_ppm = 0.0, tx_src_fill_min_ms = 0.0;
    double   rx_sink_servo_ppm = 0.0, rx_sink_fill_min_ms = 0.0;
    uint64_t tx_late_sends = 0u;
    uint64_t tx_src_trimmed = 0u;
    uint64_t rx_sink_align_skips = 0u;
    uint64_t rx_tl_relocks = 0u;
    int64_t  rx_tl_last_delta = 0;
    uint64_t rx_tl_fallbacks = 0u;
    double   rtt_us = 0.0;
    double   calibrated_ms = 0.0;
    uint16_t rx_channels = 0u;
    uint8_t  rx_profile = 0u;
    /* Network MIDI2 (ulac/ulac_midi.h) + v1.2.0 Built-in LAN MIDI2 Bridge (:50215), CSPL2 (:50211) & CIEM2 (:50212) */
    uint64_t midi_tx_events = 0u, midi_rx_events = 0u, midi_rx_dedup = 0u, midi_auth_failures = 0u;
    MidiBridgeStats   midi_bridge;
    StageboxSyncStats stagebox;
    /* ARCH-03 Broadcast Bus Auto A/V Lip-Sync telemetry (Stage/FOH/IEM always 0.0 ms) */
    lanvid::audio::LipSyncStatus lipsync{};
    /* ARCH-05A Intercom -> IEM Ducker & AFV Tally Controller telemetry */
    lanvid::audio::IntercomIemStatus intercom_iem{};
    lanvid::audio::AfvTallyStatus    afv_tally{};
    /* Simple On-Air 3-Step Workflow Telemetry */
    bool     simple_on_air_active   = false;
    bool     daw_return_active      = false;
    int16_t  daw_return_peak_l_db10 = -1200;
    int16_t  daw_return_peak_r_db10 = -1200;
    int16_t  phys_out_peak_l_db10   = -1200;
    int16_t  phys_out_peak_r_db10   = -1200;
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
    void start_passive_discovery();
    bool running() const { return running_.load(std::memory_order_acquire); }

    EngineConfig config() const;
    void         set_config(const EngineConfig &cfg);

    bool request_auto_calibrate();

    EngineStatus status() const;
    void         meters(MeterSnapshot &out, bool tx_side) const;
    void         reset_peaks();

    /* Canonical Network MIDI2 (ulac/ulac_midi.h): lock-free, 0 RT heap allocations */
    bool   send_midi(uint8_t status, uint8_t data1, uint8_t data2, uint8_t port_index = 0u, uint64_t media_ts_us = 0u) noexcept;
    size_t poll_midi(ulac::midi::UlacMidiEvent *out_events, size_t max_events) noexcept;
    void   set_midi_auth_key(const uint8_t *key32, bool require_rx_auth = false) noexcept;

    /* v1.2.0-unified Built-in LAN MIDI2 (:50215) Bridge & CSPL2 (:50211) / CIEM2 (:50212) accessors */
    bool   send_bridge_midi(uint8_t status, uint8_t data1, uint8_t data2, uint8_t port_index = 0u, uint64_t media_ts_us = 0u) noexcept;
    size_t poll_bridge_midi(ulac::midi::UlacMidiEvent *out_events, size_t max_events) noexcept;
    std::string channel_name(uint32_t ch) const;

    /* ARCH-03 Separate Auto A/V Lip-Sync (Broadcast Tap ONLY; Stage/FOH/IEM strictly 0 samples added) */
    void set_auto_av_lipsync(bool on) noexcept;
    bool auto_av_lipsync() const noexcept;
    bool poll_tally_arb_lipsync(uint64_t now_ns = 0u) noexcept;
    bool poll_tally_arb_lipsync_from(const LvTallyArbShm *shm, uint64_t now_ns) noexcept;
    lanvid::audio::LipSyncStatus lipsync_status() const noexcept;
    lanvid::audio::BroadcastBusLipSyncDelay &broadcast_lipsync() noexcept;

    /* ARCH-05A Intercom -> IEM Monitor Bus Ducker (-14 dB, 8 ms atk / 180 ms rel, ZERO PGM/RF64/Tap bleed) */
    bool open_intercom_shm(bool create_if_missing = false) noexcept;
    void close_intercom_shm() noexcept;
    void set_intercom_shm_for_test(const LvIntercomIemShm *shm) noexcept;
    void process_iem_monitor_bus_rt(lanvid::audio::AudioBusKind kind, uint32_t bus_idx,
                                    float *l, float *r, uint32_t frames, uint64_t now_ns = 0ULL) noexcept;
    void process_iem_monitor_bus_i32_rt(lanvid::audio::AudioBusKind kind, uint32_t bus_idx,
                                        int32_t *l, int32_t *r, uint32_t frames, uint64_t now_ns = 0ULL) noexcept;
    lanvid::audio::IntercomIemDucker &intercom_ducker() noexcept;
    lanvid::audio::IntercomIemStatus intercom_iem_status() const noexcept;

    /* ARCH-05A Audio-Follows-Video (AFV) via LanVidTallyArb_v1 with Instant Manual Override */
    void set_afv_tally_master_enabled(bool on) noexcept;
    bool afv_tally_master_enabled() const noexcept;
    void set_afv_tally_group(uint32_t group, const lanvid::audio::AfvGroupConfig &cfg) noexcept;
    lanvid::audio::AfvGroupConfig afv_tally_group(uint32_t group) const noexcept;
    void notify_manual_fader_move(uint32_t group) noexcept;
    bool is_afv_manual_override(uint32_t group) const noexcept;
    bool poll_tally_arb_afv(uint64_t now_ns = 0ULL) noexcept;
    bool poll_tally_arb_afv_from(const LvTallyArbShm *shm, uint64_t now_ns) noexcept;
    lanvid::audio::AfvTallyStatus afv_tally_status() const noexcept;
    lanvid::audio::AfvTallyController &afv_tally() noexcept;

    Patchbay &tx_patch() { return tx_patch_; }
    Patchbay &rx_patch() { return rx_patch_; }
    MultiDeviceRack &rack() { return rack_; }
    const MultiDeviceRack &rack() const { return rack_; }
    ChronoServerController &server() { return server_; }
    const ChronoServerController &server() const { return server_; }

    std::vector<PeerInfo> peers() const;
    bool connect_peer(size_t index);

    /* Simple On-Air live return pair / preview hot-update (0 stream restarts) & lock-free monitor tap */
    void set_simple_return_routing(uint16_t ch_l, uint16_t ch_r, bool direct_preview, bool muted) noexcept;
    uint32_t pull_simple_monitor_tap(int32_t *out_l, int32_t *out_r, uint32_t max_frames) noexcept;

    static bool virtual_driver_installed();

    uint64_t control_epoch() const { return control_epoch_.load(std::memory_order_relaxed); }

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
    std::atomic<bool>     running_{false};
    std::atomic<uint64_t> control_epoch_{0u};
    Patchbay               tx_patch_;
    Patchbay               rx_patch_;
    MultiDeviceRack        rack_;
    ChronoServerController server_;
};

} /* namespace crosslink */
#endif
