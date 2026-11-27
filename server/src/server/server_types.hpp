#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cls {

constexpr int kMaxBridgeChannels = 64;
constexpr int kMaxPhysicalBridgeDevices = 7;  // 8 matrix slots total: slot 0 = Network AoIP, slots 1..7 = physical I/O

// 1. Вид передачі (Transport mode)
enum class TransportMode : int {
    kClapV1Udp = 0,       // CrossLink CLAP v1 (UDP/IP, MasterClock Kalman, XOR FEC + NACK, ControlSync)
    kGridL2Ethernet = 1   // CrossLink Grid Layer-2 Ethernet (Raw 0x88B6, zero IP, 802.1Q/802.1p, Stagebox I/O)
};

// 2. Кодек аудіо (Native libcrosslink_core codecs)
enum class AudioCodecMode : int {
    kPcm16 = 0,    // cl::AudioCodecProfile::kPcm16
    kPcm24 = 1,    // cl::AudioCodecProfile::kPcm24
    kPcm32f = 2,   // cl::AudioCodecProfile::kPcm32F
    kOpusLL = 3,   // libopus CELT 2.5 ms fullband (64..256 kbps/ch @ 48 kHz)
    kImaAdpcm = 4  // IMA-ADPCM 4/5-bit (64..256 kbps/ch)
};

// 3. Режим затримки протоколу
enum class LatencyMode : int {
    kAdaptive = 0,  // Adaptive Wi-Fi jitter buffer
    kFixed = 1      // Fixed Ethernet playout
};

// 4. Синхронізація тактування протоколу
enum class ClockSyncMode : int {
    kMasterClockKalman = 0,     // 4-timestamp PING/PONG Kalman filter (offset + skew ppm)
    kDeterministicPlayout = 1,  // Deterministic playout +/-1000 ppm micro-trim
    kGridL2Master = 2,          // CrossLink Grid L2 1 ms Clock Master
    kGridL2Slave = 3            // CrossLink Grid L2 Clock Slave (follows CrossLink Controller L2)
};

// Strictly scoped CrossLink Server configuration:
//   - Вид передачі
//   - Вибір мережевого обладнання
//   - Налаштування кодека та протоколу CrossLink
//   - Нативна інтеграція з CrossLink Controller
struct ServerSettings {
    // Вид передачі
    TransportMode transport = TransportMode::kClapV1Udp;

    // Мережеве обладнання (CLAP v1 UDP)
    std::string primary_nic_ip;     // "" = Авто (маршрут ОС)
    std::string secondary_nic_ip;   // "" = Вимкнено (непорожнє = Dual-NIC 1+1 Failover)
    uint16_t aoip_rx_port = 5004;   // Mirror of CrossLink Controller default TX=5004
    uint16_t aoip_tx_port = 5005;   // Mirror of CrossLink Controller default RX=5005
    uint16_t discovery_port = 5021; // Native UDP LAN Discovery (CLDS_PRB / CLDS_RSP)
    int mtu = 1400;                 // 512..9000 bytes

    // Мережеве обладнання (CrossLink Grid Layer-2 0x88B6)
    std::string grid_adapter_name;  // "" = Автовибір Ethernet адаптера
    bool grid_vlan_enabled = false;
    int grid_vlan_id = 0;           // 0..4094
    int grid_pcp = 6;               // 0..7 (6 = Voice/Audio)
    bool grid_clock_master = false; // Default Slave: follows CrossLink Controller L2 Master
    int grid_clock_priority = 128;  // 0..255

    // Налаштування кодека
    AudioCodecMode codec = AudioCodecMode::kPcm24;
    int sample_rate = 48000;        // 48000 / 96000 Hz
    int bitrate_kbps_per_ch = 192;  // 64 / 96 / 128 / 192 / 256 kbps/ch (Opus LL / IMA-ADPCM)
    int io_buffer_frames = 256;     // 128 / 256 / 512 samples
    bool simd_enabled = true;       // CPU SIMD acceleration (NEON / AVX2 / SSE4.2)

    // Налаштування протоколу CrossLink
    LatencyMode latency_mode = LatencyMode::kAdaptive;
    int buffer_latency_ms = 12;     // 2..2000 ms (Reliability Ladder)
    bool wifi_redundancy = false;   // 1+1 Wi-Fi Staggered Redundancy (XOR FEC + NACK always active)
    uint32_t wifi_stagger_us = 1500;// 0..10000 us
    bool atomic_frame_lock = false; // AudioSyncMatrix::set_atomic_frame_lock
    bool underrun_prefill = true;   // AudioSyncMatrix::set_underrun_prefill
    int underrun_prefill_pct = 75;  // 10..100 %
    ClockSyncMode clock_sync_mode = ClockSyncMode::kMasterClockKalman;

    // Нативна інтеграція з CrossLink Controller
    bool control_sync_enabled = true;    // Bidirectional kControlSync (3x redundant)
    bool auto_connect_controller = true; // Auto-link to discovered or incoming CrossLink Controller
    std::string manual_controller_ip;    // Optional direct IPv4 (e.g. "127.0.0.1" or "192.168.1.10")
    uint16_t manual_controller_port = 5005;
};

// Physical OS audio device exposed to the CrossLink protocol
struct PhysicalAudioEndpoint {
    std::string uid;
    std::string name;
    std::string backend;  // CoreAudio / WASAPI / ASIO / ALSA
    int input_channels = 0;
    int output_channels = 0;
    uint32_t sample_rate = 48000;
    bool is_asio = false;
    bool is_default_in = false;
    bool is_default_out = false;

    // Runtime bridge state
    bool enabled = false;
    int matrix_slot_id = -1;  // 1..7 when active in MultiDeviceAudioMatrix
    int tx_ch_start = -1;     // 0-based CrossLink TX channel index (-1 if no inputs)
    int tx_ch_count = 0;
    int rx_ch_start = -1;     // 0-based CrossLink RX channel index (-1 if no outputs)
    int rx_ch_count = 0;
    bool connected = false;
    float peak_in_dbfs = -120.0f;
    float peak_out_dbfs = -120.0f;
    uint64_t xruns = 0;
    std::string status_text;
};

// Discovered or linked CrossLink Controller instance (UDP 5021 / incoming AoIP / Grid L2)
struct ControllerNodeInfo {
    std::string id;
    std::string name;
    std::string os;
    std::string ip;          // IPv4 (for CLAP v1)
    std::string mac;         // MAC address (for Grid L2)
    uint16_t rx_port = 5005; // Port Controller listens on (Server sends here)
    uint16_t tx_port = 5004; // Port Controller sends to (Server listens here)
    uint32_t rtt_ms = 0;
    bool is_l2 = false;
    bool is_controller = false;
    bool connected = false;
    bool manual = false;
};

struct TelemetrySnapshot {
    bool server_running = true;
    int sample_rate = 48000;
    int active_physical_devices = 0;
    int mapped_tx_channels = 0;
    int mapped_rx_channels = 0;

    // Active transport & codec
    std::string transport_short = "CLAP v1 (UDP)";
    std::string transport_badge = "CLAP v1 · RX 5004 / TX 5005";
    std::string codec_short_label = "PCM 24";
    std::string simd_info = "Scalar";
    bool adaptive_mode = true;

    // KPI 1: Traffic
    double tx_mbps = 0.0;
    double rx_mbps = 0.0;
    double total_mbps = 0.0;
    uint64_t packets_per_sec = 0;

    // KPI 2: Latency & Jitter
    double effective_latency_ms = 12.0;
    double rtt_ms = 0.0;
    double jitter_ms = 0.0;

    // KPI 3: Loss & Dropouts
    double loss_pct = 0.0;
    uint64_t packets_total = 0;
    uint64_t packets_lost = 0;
    uint64_t packets_recovered = 0;
    uint64_t xruns = 0;

    // KPI 4: Clock & Controller Sync
    bool clock_synced = false;
    double clock_sigma_us = 0.0;
    double clock_skew_ppm = 0.0;
    std::string clock_status_line = "MasterClock Ready · 48 kHz";

    // Native CrossLink Controller Integration Status
    bool controller_connected = false;
    std::string controller_name;
    std::string controller_endpoint;  // "IP:port" or "MAC (Grid L2)"
    uint64_t control_sync_tx = 0;
    uint64_t control_sync_rx = 0;
    uint64_t last_control_sync_rev = 0;
    std::string controller_sync_status = "Очікування CrossLink Controller";

    // Dual-NIC & Grid L2 details
    bool dual_nic_active = false;
    uint64_t dual_nic_failover_pkts = 0;
    bool grid_native_available = false;
    std::string grid_status_text;
    std::string grid_local_mac;
    int grid_active_routes = 0;
    uint64_t grid_tx_frames = 0;
    uint64_t grid_rx_frames = 0;

    // Diagnostic loopback test
    bool channel_test_active = false;
};

struct UiPreferences {
    float zoom_pct = 100.0f;  // 75..150%
    bool dark_theme = true;
};

}  // namespace cls
