#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace cls {

constexpr int kMaxServerChannels = 64;
constexpr int kTelemetryHistorySize = 180;
constexpr int kWirePaletteCount = 12;

enum class TransportProtocol : int {
    kClapV1Udp = 0,         // Native: CrossLink CLAP v1 (64ch AoIP UDP 5004/5005 + MasterClock + MIDI2)
    kGridL2Ethernet = 1,    // Native: CrossLink Grid Layer-2 Ethernet (EtherType 0x88B6, 256ch + DSP, no IP)
    kPersonalMonitorBus = 2,// Native: Personal Monitor Bus (UDP 5020, up to 8 IEM clients + 16ch Flow)
    kAes67 = 3,             // Spec / Planned: AES67 / RTP + PTPv2 (UDP 5004)
    kSrtArq = 4,            // Spec / Planned: SRT / ARQ WAN/Wi-Fi (UDP 9000)
    kWebRtc = 5,            // Spec / Planned: WebRTC ICE / DTLS-SRTP (UDP 3478)
    kThunderboltDirect = 6  // Spec / Planned: Thunderbolt / USB Direct P2P (no IP)
};

enum class AudioFormatMode : int {
    kPcm16 = 0,    // Native: cl::AudioCodecProfile::kPcm16 (16-bit LE PCM)
    kPcm24 = 1,    // Native: cl::AudioCodecProfile::kPcm24 (24-bit packed PCM, studio lossless)
    kPcm32f = 2,   // Native: cl::AudioCodecProfile::kPcm32F (32-bit IEEE float)
    kOpusLL = 3,   // Native: libopus CELT 2.5 ms fullband (64..256 kbps/ch @ 48 kHz; 320 kbps spec)
    kImaAdpcm = 4, // Native: IMA-ADPCM 4/5-bit (64..256 kbps/ch, ultra-low CPU / 96 kHz fallback)
    kFlac24 = 5    // Spec / Planned: FLAC 24-bit lossless (~44% savings; native transport uses PCM 24)
};

enum class LatencyMode : int {
    kAdaptive = 0,  // Adaptive Wi-Fi jitter buffer [target..adaptive_max_ms]
    kFixed = 1      // Fixed Ethernet deterministic playout
};

enum class StreamTypeMode : int {
    kAudioOnly = 0,
    kMidiOnly = 1,  // CrossLink MIDI-only ultra-low-latency 1.5 ms dejitter mode
    kBoth = 2       // Audio + MIDI2 lockstep to MasterClock
};

enum class ClockSyncMode : int {
    kMasterClockKalman = 0,    // Native: 4-timestamp PING/PONG Kalman filter (offset + skew ppm)
    kDeterministicPlayout = 1, // Native: Strict target_latency_ms with +/-ppm micro-trim
    kOneWayClock = 2,          // Native: One-way min-delay envelope (for Monitor / Phone clients)
    kGridL2Master = 3,         // Native: CrossLink Grid L2 1 ms Clock Master
    kGridL2Slave = 4,          // Native: CrossLink Grid L2 Clock Slave
    kPtpv2Master = 5,          // Spec / Planned: IEEE 1588 PTPv2 Master
    kLocalWordClock = 6,       // Spec / Planned: Local Word Clock
    kAdaptivePll = 7           // Spec / Planned: Adaptive Stream PLL
};

enum class DeviceCategory : int {
    kLocalPhysical = 0,  // Фізичний (CoreAudio / WASAPI / ASIO / ALSA / CoreMIDI / WinMM)
    kLocalSystem = 1,    // Системний (CrossLinkAudioBus_v1 SHM DAW / CrossLink MIDI)
    kCombined = 2,       // Комбінований (Aggregate device with clock source)
    kVirtual = 3,        // Віртуальний (Virtual Audio/MIDI bus inside Host or NVA Hub)
    kReceived = 4        // Прийнятий з мережі (Incoming stream from another host/hub)
};

enum class DeviceIconKind : int {
    kAudioInterface = 0,
    kVirtualBus = 1,
    kHeadphones = 2,
    kMicrophone = 3,
    kMidiKeyboard = 4,
    kMidiBus = 5,
    kCombined = 6,
    kMonitorBus = 7
};

struct ChannelRoutePoint {
    float gain_db = 0.0f;
    bool mute = false;
};

struct DeviceChannelInfo {
    int index = 0;
    std::string label;
    std::string src_text;
    bool empty = false;
};

struct ProtocolSettings {
    TransportProtocol transport = TransportProtocol::kClapV1Udp;
    AudioFormatMode audio_format = AudioFormatMode::kPcm24;
    int sample_rate = 48000;            // 44100 / 48000 / 96000 / 192000 (native core: 48000 / 96000)
    int bitrate_kbps_per_ch = 192;      // 64 / 96 / 128 / 192 / 256 / 320
    int stream_channels = 16;           // 2 / 8 / 16 / 32 / 64 (up to 256 in Grid L2)
    LatencyMode latency_mode = LatencyMode::kAdaptive;
    int buffer_latency_ms = 12;         // 1..2000 ms (native core clamps 2..2000 ms)
    StreamTypeMode stream_type = StreamTypeMode::kBoth;

    // Protection & Reliability (native CrossLink + spec future options)
    bool feedback_loop_guard = true;         // MultiDeviceAudioMatrix::set_feedback_guard
    bool fec_and_wifi_redundancy = false;    // 1+1 Wi-Fi Staggered Redundancy (XOR FEC + NACK always active)
    uint32_t wifi_stagger_us = 1500;         // 0..10000 us
    bool encryption_dtls_enabled = false;    // Spec / Planned: AES-128 / DTLS stream encryption
    bool atomic_frame_lock = false;          // AudioSyncMatrix::set_atomic_frame_lock
    bool underrun_prefill = true;            // AudioSyncMatrix::set_underrun_prefill
    int underrun_prefill_pct = 75;           // 10..100 %
    int adaptive_max_ms = 200;               // 20..500 ms (AudioSyncMatrix::set_adaptive_jitter)
    bool deterministic_playout = false;      // AudioSyncMatrix::set_deterministic_playout
    double max_resample_ppm = 1000.0;        // 50..5000 ppm (AudioSyncMatrix::set_max_resample_ppm)

    // Synchronization
    bool control_sync_enabled = true;        // kControlSync 3x redundant bidirectional sync
    ClockSyncMode clock_sync_mode = ClockSyncMode::kMasterClockKalman;

    // Network / Ports / Matrix
    std::string primary_nic_ip;              // "" = auto
    std::string secondary_nic_ip;            // "" = disabled (non-empty = Dual-NIC 1+1 Failover)
    uint16_t aoip_tx_port = 5004;
    uint16_t aoip_rx_port = 5005;
    uint16_t monitor_port = 5020;
    uint16_t discovery_port = 5021;
    int mtu = 1400;
    int matrix_buffer_frames = 256;          // 128 / 256 / 512

    // Personal Monitor Bus native options
    bool monitor_server_enabled = true;
    bool monitor_flow_enabled = true;
    int monitor_flow_channels = 2;           // 2..16
    std::string studio_broadcast_name = "CrossLink Controller";

    // CrossLink Grid Layer-2 native options
    std::string grid_adapter_name;
    bool grid_vlan_enabled = false;
    int grid_vlan_id = 0;                    // 0..4094
    int grid_pcp = 6;                        // 0..7 (6 = Voice/Audio)
    bool grid_clock_master = true;
    int grid_clock_priority = 128;
    bool grid_backup_dsp_enabled = false;

    // CPU SIMD
    bool simd_enabled = true;

    // CrossLink Controller -> Main CrossLink Server offload architecture
    bool remote_server_mode = false;          // false = local lightweight engine, true = control remote Main Server
    std::string main_server_ip = "192.168.1.10";
    uint16_t main_server_port = 5004;
    bool offload_dsp_to_server = true;        // Heavy audio/DSP runs on Main CrossLink Server
};

struct DeviceItem {
    std::string id;
    std::string name;
    bool is_midi = false;
    DeviceCategory category = DeviceCategory::kLocalPhysical;
    DeviceIconKind icon = DeviceIconKind::kAudioInterface;
    std::string custom_icon;        // "" = Auto, or picker icon key ("mic", "headphones", "sliders", ...)
    int channels = 2;
    int input_channels = 2;
    int output_channels = 2;
    uint32_t sample_rate = 48000;
    bool enabled = true;
    bool expanded = false;

    // Remote Sample Rate Control (SRC — spec feature, preserved for control-plane implementation)
    bool can_resample = false;
    std::vector<int> supported_rates;  // e.g. {44100, 48000, 88200, 96000, 192000}
    int remote_sample_rate = 0;        // 0 = Auto (follow network sample_rate), >0 = fixed Hz

    // Channel labels & intra-block channel routing ("<srcDevId>:<srcCh>><dstCh>" -> gain/mute)
    std::vector<std::string> channel_labels;
    std::map<std::string, ChannelRoutePoint> channel_routes;

    std::string os_uid;             // CoreAudio UID / WASAPI ID / ASIO CLSID / ALSA name
    std::string backend_tag;        // CoreAudio / WASAPI / ASIO / ALSA / SHM / CoreMIDI / WinMM
    std::string clock_source;       // Clock source device ID or label for Combined devices
    std::vector<std::string> member_ids;  // Sub-devices for Combined devices

    // Derived metadata for kReceived devices
    std::string source_host_id;
    std::string source_host_name;
    std::string source_device_id;
    std::string received_link_id;
    bool received_via_block = false;
    bool link_muted = false;

    int matrix_slot_id = -1;        // Bound cl::MultiDeviceAudioMatrix slot (0..7)
    int midi_slot_id = -1;          // Bound MIDI matrix slot (0..15)
};

struct HostNode {
    std::string id;
    std::string name;
    bool is_local = false;
    bool is_nva_hub = false;
    bool is_mobile_monitor = false;
    bool is_manual = false;         // Manually connected via IP:Port (can be deleted)
    std::string custom_icon;        // "" = Auto, or picker icon key ("laptop", "desktop", "phone", "hub", ...)
    std::string os = "macOS";       // macOS / Windows / Linux / iOS / Android / NVA Hub
    std::string ip = "127.0.0.1";
    uint16_t rx_port = 5004;
    uint16_t tx_port = 5005;
    bool online = true;
    bool enabled = true;
    bool expanded = true;
    uint32_t rtt_ms = 0;
    int monitor_client_slot = -1;   // 0..7 if connected Personal Monitor Bus client

    // Canvas position in "Комутація -> Карта"
    float canvas_x = 80.0f;
    float canvas_y = 80.0f;
    bool received_expanded = true;

    std::vector<DeviceItem> devices;
};

struct PatchRoute {
    std::string id;
    std::string src_host_id;
    std::string src_device_id;      // empty => whole Block -> Block link
    std::string dst_host_id;
    std::string dst_device_id;      // always empty for strict network links (Device->Block / Block->Block)
    bool is_block_link = false;
    bool bidirectional = false;     // valid when is_block_link == true
    bool is_midi = false;           // ignored when is_block_link == true (covers Audio & MIDI)
    int channel_count = 2;
    int src_ch_offset = 0;
    int dst_ch_offset = 0;
    float gain_db = 0.0f;
    bool mute = false;
    int midi_channel_filter = 0;    // 0 = All, 1..16
    int color_index = 0;            // 0..11 (12-color WIRE_PALETTE)
};

struct MixerChannel {
    std::string name;
    float gain_db = 0.0f;   // -60.0 .. +6.0 dB
    float pan = 0.0f;       // -1.0 (L) .. +1.0 (R)
    bool mute = false;
    bool solo = false;
};

struct MonitorDspState {
    bool hpf_enabled = false;
    float hpf_hz = 80.0f;
    bool eq_enabled = false;
    float eq_low_db = 0.0f;
    float eq_mid_hz = 1200.0f;
    float eq_mid_db = 0.0f;
    float eq_high_db = 0.0f;
    bool comp_enabled = false;
    float comp_thresh_db = -18.0f;
    float comp_ratio = 3.0f;
    float comp_attack_ms = 5.0f;
    float comp_release_ms = 80.0f;
    float comp_makeup_db = 0.0f;
    // Spec / Planned mobile FX reverb (preserved in UI for future DSP implementation)
    bool reverb_enabled = false;
    float reverb_mix_pct = 15.0f;
};

struct LatencyPreset {
    std::string id;
    std::string name;
    int latency_ms = 12;
    LatencyMode mode = LatencyMode::kAdaptive;
    bool wifi_redundancy = false;
};

struct RoutingScene {
    std::string id;
    std::string name;
    std::string description;
    std::string icon;
    bool midi_domain = false;
    std::vector<PatchRoute> routes;
};

struct MonitorClientSnapshot {
    int slot = -1;
    uint32_t client_id = 0;
    std::string name;
    std::string address;
    uint16_t bitrate_kbps = 256;
    uint16_t latency_ms = 20;
    bool muted = false;
    bool connected = false;
    uint64_t packets_tx = 0;
    bool flow_enabled = false;
};

struct GridNodeSnapshot {
    std::string mac;
    std::string name;
    uint16_t max_channels = 256;
    uint32_t sample_rate = 48000;
    float cpu_load_pct = 0.0f;
    bool is_clock_master = false;
    bool is_backup_dsp = false;
};

struct TelemetrySnapshot {
    bool server_running = true;
    bool streaming_paused = false;
    bool is_native_protocol = true;
    bool protocol_uses_ip = true;
    int sample_rate = 48000;
    int native_sample_rate = 48000;
    double effective_latency_ms = 12.0;
    double midi_latency_ms = 12.0;
    int target_latency_ms = 12;
    bool adaptive_mode = true;
    std::string codec_short_label = "PCM 24";
    std::string transport_badge = "CLAP v1 / UDP · Порт 5004";
    std::string transport_short = "CLAP v1 (UDP)";
    std::string simd_info = "NEON";

    // KPI 1: Network Traffic
    double tx_mbps = 0.0;
    double rx_mbps = 0.0;
    double total_mbps = 0.0;
    uint64_t packets_per_sec = 0;

    // KPI 2: Latency & Jitter
    double rtt_ms = 0.0;
    double jitter_ms = 0.0;

    // KPI 3: Loss & Dropouts
    double loss_pct = 0.0;
    uint64_t packets_total = 0;
    uint64_t packets_lost = 0;
    uint64_t packets_recovered = 0;  // FEC + NACK + 1+1 duplicates recovered
    uint64_t xruns = 0;
    std::string last_dropout_text = "Не зафіксовано";
    int buffer_headroom_pct = 100;

    // KPI 4: Protocol-specific / MasterClock / Grid Clock
    bool clock_synced = false;
    double clock_sigma_us = 0.0;
    double clock_skew_ppm = 0.0;
    std::string clock_status_line = "MasterClock Ready · 48 kHz";
    std::string clock_chip_label = "MasterClock Kalman";
    std::string protection_chip_label = "XOR FEC + NACK";

    // Channel & Master VU Meters (dBFS, -120..+6)
    std::array<float, kMaxServerChannels> ch_peak_l{};
    std::array<float, kMaxServerChannels> ch_peak_r{};
    std::array<bool, kMaxServerChannels> ch_active{};
    float master_peak_l = -120.0f;
    float master_peak_r = -120.0f;
    float monitor_comp_gr_db = 0.0f;

    // Real-time graph ring buffer
    std::array<float, kTelemetryHistorySize> hist_mbps{};
    std::array<float, kTelemetryHistorySize> hist_latency_ms{};
    std::array<uint8_t, kTelemetryHistorySize> hist_dropout{};
    int hist_head = 0;
    int hist_count = 0;

    // Diagnostic channel test state
    bool channel_test_active = false;
    std::string channel_test_status;

    // Personal Monitor Bus & L2 Grid telemetry
    std::vector<MonitorClientSnapshot> monitor_clients;
    uint64_t monitor_paced_chunks = 0;
    uint64_t monitor_flow_pkts_tx = 0;
    uint64_t monitor_dup_pkts_tx = 0;

    bool grid_native_available = false;
    std::string grid_status_text;
    int grid_discovered_nodes = 0;
    bool grid_clock_locked = false;
    uint64_t grid_tx_frames = 0;
    uint64_t grid_rx_frames = 0;
    std::vector<GridNodeSnapshot> grid_nodes;

    uint64_t midi_tx_events = 0;
    uint64_t midi_rx_events = 0;
    uint64_t control_sync_tx = 0;
    uint64_t control_sync_rx = 0;
    uint64_t dual_nic_failover_pkts = 0;
    bool dual_nic_active = false;
    bool primary_link_down_sim = false;
    bool shm_driver_connected = false;
    std::string shm_driver_name;

    // Main CrossLink Server connection status (Controller offload telemetry)
    bool remote_server_mode = false;
    bool main_server_connected = false;
    std::string main_server_label = "Локальний рушій";
    float main_server_cpu_pct = 0.0f;
};

struct UiPreferences {
    bool auto_zoom = true;
    float zoom_pct = 100.0f;       // 70..200%
    bool dark_theme = true;
    bool smooth_cables = false;    // false = "Схема" (orthogonal r=11), true = "Плавні" (r=28)
    bool map_snap = true;          // Magnetic card snapping & collision resolution
    float canvas_zoom = 1.0f;      // 0.5..1.6
    float canvas_pan_x = 0.0f;
    float canvas_pan_y = 0.0f;
    float matrix_zoom = 1.0f;      // 0.7..1.5
    int matrix_mode = 0;           // 0 = Мережа, 1 = Усередині блоку
    std::string matrix_block_id;
    int matrix_out_filter = 0;     // 0 = Усі, 1 = Фіз./Сист., 2 = Віртуальні
    bool stereo_pairs = false;
    float matrix_gain_db = 0.0f;
    int midi_filter = 0;
    std::string active_monitor_source = "main_mix";
    std::string active_monitor_output_uid;
};

// Static protocol metadata helpers
inline bool is_native_protocol(TransportProtocol p) {
    return p == TransportProtocol::kClapV1Udp ||
           p == TransportProtocol::kGridL2Ethernet ||
           p == TransportProtocol::kPersonalMonitorBus;
}

inline bool protocol_uses_ip(TransportProtocol p) {
    return p != TransportProtocol::kGridL2Ethernet &&
           p != TransportProtocol::kThunderboltDirect;
}

inline uint16_t protocol_default_port(TransportProtocol p) {
    switch (p) {
        case TransportProtocol::kClapV1Udp: return 5004;
        case TransportProtocol::kPersonalMonitorBus: return 5020;
        case TransportProtocol::kAes67: return 5004;
        case TransportProtocol::kSrtArq: return 9000;
        case TransportProtocol::kWebRtc: return 3478;
        case TransportProtocol::kGridL2Ethernet:
        case TransportProtocol::kThunderboltDirect: return 0;
    }
    return 5004;
}

inline bool is_native_clock_mode(ClockSyncMode m) {
    return int(m) <= int(ClockSyncMode::kGridL2Slave);
}

}  // namespace cls
