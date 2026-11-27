#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "audio/multi_device_matrix.hpp"
#include "audio/planar_ring.hpp"
#include "grid/grid_node.hpp"
#include "grid/l2_transport.hpp"
#include "net/audio_discovery.hpp"
#include "net/audio_receiver.hpp"
#include "net/audio_sender.hpp"
#include "platform/os_audio_bridge.hpp"
#include "server/server_types.hpp"
#include "server/state_store.hpp"

namespace cls {

// Pure C++20 CrossLink Physical-Audio-to-Protocol Server Engine.
//
// Core responsibilities:
//   1. Captures physical OS audio inputs (CoreAudio / WASAPI / ASIO / ALSA) and encodes them directly
//      into the native CrossLink protocol (CLAP v1 UDP or CrossLink Grid Layer-2 0x88B6), and decodes
//      incoming CrossLink streams directly onto physical OS audio outputs.
//   2. Exposes ONLY:
//        - Physical OS audio device enable/disable (automatic sequential TX/RX channel mapping)
//        - Transport mode (CLAP v1 UDP vs Grid L2 0x88B6)
//        - Network hardware selection (Primary/Secondary NICs for Dual-NIC 1+1, L2 Ethernet adapters)
//        - Codec & protocol settings (PCM16/24/32f, Opus LL, IMA-ADPCM, 48/96 kHz, bitrate, latency,
//          XOR FEC + NACK + 1+1 Wi-Fi, Atomic Frame Lock, Underrun Prefill, MasterClock / L2 Clock, SIMD)
//   3. Native wire-level integration with CrossLink Controller:
//        - LAN Auto-Discovery Responder & Scanner (UDP 5021) advertising real physical channel count & names
//        - Mirrored default ports (Server RX 5004 / TX 5005 <-> Controller TX 5004 / RX 5005)
//        - Automatic return-link binding when a CrossLink Controller connects via IP or Discovery
//        - Bidirectional kControlSync (3x redundant) so Controller & Server stay synced live
//        - Native Grid L2 kStageboxIo role executing L2RouteRulePayload rules from CrossLink Controller L2
class AudioServerEngine {
public:
    explicit AudioServerEngine(std::filesystem::path state_path = {});
    ~AudioServerEngine();

    AudioServerEngine(const AudioServerEngine&) = delete;
    AudioServerEngine& operator=(const AudioServerEngine&) = delete;

    // Lifecycle
    bool start();
    void stop();
    bool is_running() const { return running_.load(std::memory_order_acquire); }

    // Host identity
    std::string local_host_name() const;
    std::string local_os_name() const;
    std::string local_primary_ip() const;

    // Physical OS audio hardware & Network hardware enumeration
    void refresh_hardware();
    std::vector<PhysicalAudioEndpoint> physical_devices() const;
    bool set_physical_device_enabled(const std::string& uid, bool enabled);
    std::vector<OsNetAdapter> network_adapters() const;
    std::vector<cl::grid::L2AdapterInfo> l2_adapters() const;

    // Settings (Transport, Network Hardware, Codec, Protocol, Controller Integration)
    ServerSettings settings() const;
    void apply_settings(const ServerSettings& next, bool broadcast_control_sync = true);

    UiPreferences ui_prefs() const;
    void set_ui_prefs(const UiPreferences& prefs);

    // Native CrossLink Controller Integration
    void scan_for_controllers_async();
    std::vector<ControllerNodeInfo> discovered_controllers() const;
    bool connect_controller(const std::string& ip, uint16_t rx_port, const std::string& name = "");
    void disconnect_controller();

    // Diagnostic UDP Loopback Channel Test (AudioSender -> UDP -> AudioReceiver)
    void toggle_channel_test();
    void start_channel_test();
    void stop_channel_test();
    bool is_channel_test_active() const { return test_active_.load(std::memory_order_acquire); }

    // Telemetry & Persistence
    TelemetrySnapshot telemetry() const;
    void reset_telemetry_counters();
    bool save_state();

    // Native Codec / Bandwidth / Ladder Helpers
    static cl::AudioCodecProfile to_crosslink_codec(AudioCodecMode mode, int bitrate_kbps);
    static double estimate_bandwidth_mbps(const ServerSettings& s, int active_channels);
    static std::string codec_display_name(AudioCodecMode mode);
    static std::string codec_subtitle(AudioCodecMode mode, int bitrate_kbps, int sample_rate);
    static std::string reliability_ladder_desc(int latency_ms);

private:
    void rebuild_physical_bridge_locked();
    void restart_aoip_receiver_locked();
    void restart_controller_sender_locked(const std::string& ip, uint16_t rx_port,
                                          const std::string& name);
    void restart_grid_node_locked();
    void restart_discovery_responder(const ServerSettings& s);
    void broadcast_control_sync_locked();
    void enqueue_incoming_control_sync(const cl::ControlSyncPayload& cs);
    void process_pending_control_sync();

    void server_loop();
    void channel_test_loop();
    void sample_telemetry(uint64_t now_us);

    std::filesystem::path state_path_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_req_{false};
    std::atomic<int> active_transport_{int(TransportMode::kClapV1Udp)};

    // Leaf queue for incoming ControlSync (never locks state_mu_ from network RX thread!)
    std::mutex cs_in_mu_;
    cl::ControlSyncPayload pending_cs_{};
    std::atomic<bool> pending_cs_flag_{false};

    mutable std::mutex state_mu_;
    ServerSettings settings_{};
    UiPreferences ui_prefs_{};
    std::set<std::string> enabled_uids_;
    bool has_saved_device_selection_ = false;
    std::vector<PhysicalAudioEndpoint> phys_devices_;
    int mapped_tx_channels_ = 0;
    int mapped_rx_channels_ = 0;

    std::vector<OsNetAdapter> os_nics_;
    std::vector<cl::grid::L2AdapterInfo> l2_adapters_;
    std::vector<ControllerNodeInfo> controllers_;

    // Active linked CrossLink Controller state
    std::string active_ctrl_ip_;
    uint16_t active_ctrl_rx_port_ = 5005;
    std::string active_ctrl_name_;
    bool active_ctrl_linked_ = false;
    uint64_t last_ctrl_sync_rev_ = 0;

    // Native CrossLink Physical I/O Matrix (Slot 0 = Network AoIP, Slots 1..7 = OS Physical Devices)
    cl::MultiDeviceAudioMatrix matrix_;
    std::unique_ptr<cl::AudioDiscoveryResponder> discovery_responder_;

    // Native CLAP v1 UDP transport
    std::mutex net_mu_;
    std::unique_ptr<cl::AudioReceiver> aoip_rx_;
    std::thread aoip_rx_thread_;
    std::atomic<bool> aoip_rx_stop_{false};
    std::unique_ptr<cl::AudioSender> ctrl_sender_;

    // Native CrossLink Grid Layer-2 transport (EtherType 0x88B6, Role: kStageboxIo)
    mutable std::mutex grid_mu_;
    std::shared_ptr<cl::grid::L2LoopbackSwitch> grid_loopback_sw_;
    std::unique_ptr<cl::grid::GridNode> grid_node_;
    cl::grid::MacAddress grid_controller_mac_{};
    bool grid_native_ok_ = false;
    std::string grid_status_msg_;
    cl::LockFreePlanarRing grid_rx_ring_;

    // Diagnostic UDP loopback channel test
    std::atomic<bool> test_active_{false};
    std::atomic<bool> test_stop_{false};
    std::thread test_thread_;
    std::mutex test_mu_;
    std::unique_ptr<cl::AudioSender> test_tx_;
    std::unique_ptr<cl::AudioReceiver> test_rx_;

    // Background service & discovery threads
    std::thread service_thread_;
    std::thread disc_thread_;
    std::atomic<bool> disc_busy_{false};

    // Telemetry state
    mutable std::mutex tel_mu_;
    TelemetrySnapshot tel_{};
    uint64_t prev_tel_us_ = 0;
    uint64_t prev_tx_bytes_ = 0;
    uint64_t prev_rx_bytes_ = 0;
    uint64_t prev_pkts_ = 0;
    uint64_t counter_base_lost_ = 0;
    uint64_t counter_base_rec_ = 0;
    uint64_t counter_base_total_ = 0;
    uint64_t counter_base_xruns_ = 0;
    uint64_t control_sync_rev_ = 1;
    uint32_t local_origin_id_ = 0x434C5302u;
};

}  // namespace cls
