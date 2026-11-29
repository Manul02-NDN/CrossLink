#pragma once

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/channel_patchbay.hpp"
#include "audio/multi_device_matrix.hpp"
#include "audio/personal_monitor_bus.hpp"
#include "grid/dsp_server.hpp"
#include "grid/grid_node.hpp"
#include "grid/l2_transport.hpp"
#include "net/audio_discovery.hpp"
#include "net/audio_receiver.hpp"
#include "net/audio_sender.hpp"
#include "platform/os_audio_bridge.hpp"
#include "server/server_types.hpp"
#include "server/state_store.hpp"

namespace cls {

// Pure C++20 CrossLink Controller / Audio Server Engine.
// Owns all real-time audio encoding/decoding, MultiDeviceAudioMatrix, AoIP UDP peers,
// PersonalMonitorServer, MIDI 2.0 routing, AudioDiscovery, Layer-2 Grid, ControlSync,
// NVA Hub virtual routing, strict network links (Device->Block & Block<->Block),
// intra-block channel routing, and telemetry collection — 100% decoupled from the UI thread.
class AudioServerEngine {
public:
    explicit AudioServerEngine(std::filesystem::path state_path = {});
    ~AudioServerEngine();

    AudioServerEngine(const AudioServerEngine&) = delete;
    AudioServerEngine& operator=(const AudioServerEngine&) = delete;

    // Lifecycle & Streaming Pause/Resume
    bool start();
    void stop();
    bool is_running() const { return running_.load(std::memory_order_acquire); }
    void set_streaming_paused(bool paused);
    bool is_streaming_paused() const { return streaming_paused_.load(std::memory_order_acquire); }

    // Discovery & OS hardware refresh
    void refresh_os_devices();
    void trigger_lan_discovery_async();
    void trigger_grid_l2_discovery();
    void load_demo_studio_topology();
    std::vector<OsAudioDevice> os_audio_devices() const;
    std::vector<OsMidiDevice> os_midi_devices() const;
    std::vector<OsNetAdapter> network_adapters() const;
    std::vector<cl::grid::L2AdapterInfo> l2_adapters() const;

    // Protocol settings (applied live to CrossLink Sender/Receiver/Matrix/Monitor/Grid/ControlSync)
    ProtocolSettings settings() const;
    void apply_settings(const ProtocolSettings& next, bool broadcast_control_sync = true);

    // Dual-NIC failover test helper
    void set_primary_link_down(bool down);
    bool is_primary_link_down() const { return primary_link_down_sim_.load(std::memory_order_acquire); }

    // UI preferences
    UiPreferences ui_prefs() const;
    void set_ui_prefs(const UiPreferences& prefs);

    // Hosts & NVA Hubs
    std::vector<HostNode> hosts() const;
    std::string local_host_id() const;
    std::string add_nva_hub(const std::string& name, const std::string& custom_icon = "",
                            const std::vector<std::string>& initial_source_host_ids = {});
    bool edit_host(const std::string& host_id, const std::string& new_name,
                   const std::string& custom_icon, const std::string& new_ip = "",
                   uint16_t new_rx_port = 0, uint16_t new_tx_port = 0);
    bool remove_host(const std::string& host_id);
    bool set_host_enabled(const std::string& host_id, bool enabled);
    bool set_host_expanded(const std::string& host_id, bool expanded);
    bool set_host_received_expanded(const std::string& host_id, bool expanded);
    bool set_host_canvas_pos(const std::string& host_id, float x, float y);
    void auto_layout_canvas();

    // Manual remote CrossLink node ("За IP і портом")
    std::string add_remote_host(const std::string& name, const std::string& ip, uint16_t rx_port,
                                uint16_t tx_port, const std::string& os = "Windows", int channels = 8,
                                const std::string& custom_icon = "");

    // Devices inside hosts / NVA Hubs
    std::string add_local_device(const std::string& name, bool is_midi, DeviceCategory category,
                                 int channels, const std::string& custom_icon = "",
                                 const std::string& os_uid = "", const std::string& backend_tag = "");
    std::string add_virtual_device(const std::string& host_id, const std::string& name, bool is_midi,
                                   int channels, const std::string& custom_icon = "",
                                   const std::map<std::string, ChannelRoutePoint>& initial_routes = {});
    std::string add_combined_device(const std::string& host_id, const std::string& name,
                                    const std::vector<std::string>& member_device_ids,
                                    const std::string& clock_source, int channels,
                                    bool is_midi = false, const std::string& custom_icon = "");
    bool edit_device(const std::string& host_id, const std::string& device_id, const std::string& new_name,
                     int new_channels, const std::string& new_clock_source = "",
                     const std::string& custom_icon = "__keep__",
                     const std::vector<std::string>* new_member_ids = nullptr,
                     const std::map<std::string, ChannelRoutePoint>* new_routes = nullptr);
    bool remove_device(const std::string& host_id, const std::string& device_id);
    bool set_device_enabled(const std::string& host_id, const std::string& device_id, bool enabled);
    bool set_device_expanded(const std::string& host_id, const std::string& device_id, bool expanded);
    bool set_remote_device_sample_rate(const std::string& host_id, const std::string& device_id,
                                       int rate_hz);  // 0 = Auto

    // Channel list resolution, cycle protection & intra-block routing
    bool combined_would_cycle(const std::string& host_id, const std::string& target_dev_id,
                              const std::string& candidate_dev_id) const;
    std::vector<DeviceChannelInfo> resolve_device_channels(const std::string& host_id,
                                                           const std::string& device_id) const;
    int resolve_device_channel_count(const std::string& host_id, const std::string& device_id) const;
    bool set_device_channel_route(const std::string& host_id, const std::string& dst_dev_id,
                                  const std::string& src_dev_id, int src_ch, int dst_ch,
                                  float gain_db, bool mute, std::string* out_error = nullptr);
    bool remove_device_channel_route(const std::string& host_id, const std::string& dst_dev_id,
                                     const std::string& src_dev_id, int src_ch, int dst_ch);
    bool toggle_device_channel_route_mute(const std::string& host_id, const std::string& dst_dev_id,
                                          const std::string& src_dev_id, int src_ch, int dst_ch);
    bool add_virtual_channel_slot(const std::string& host_id, const std::string& virt_dev_id);

    // Strict Network Routing ("Комутація": Карта & Матриця, "Надіслати ->", "Надіслати блок")
    // Enforces: ONLY Device -> Block or Block -> Block (optional bidirectional <->); forbids Device -> Device.
    std::vector<PatchRoute> routes() const;
    std::string add_route(const std::string& src_host_id, const std::string& src_device_id,
                          const std::string& dst_host_id, const std::string& dst_device_id,
                          bool is_midi, int channel_count = 0, std::string* out_error = nullptr,
                          bool bidirectional = false);
    bool send_host_block(const std::string& src_host_id, const std::string& dst_host_id,
                         std::string* out_error = nullptr, bool bidirectional = false);
    bool update_route(const std::string& route_id, float gain_db, bool mute, int midi_ch_filter = 0);
    bool set_route_bidirectional(const std::string& route_id, bool bidirectional);
    bool reverse_route_direction(const std::string& route_id);
    bool set_route_color(const std::string& route_id, int color_index);
    bool remove_route(const std::string& route_id);
    void clear_routes(bool midi_only_filter = false, bool audio_only_filter = false);

    // Channel-level 64x64 Matrix & MIDI crosspoints (native MultiDeviceAudioMatrix)
    bool set_matrix_crosspoint(int src_slot, int src_ch, int dst_slot, int dst_ch, float gain_db,
                               bool mute, std::string* out_error = nullptr);
    bool remove_matrix_crosspoint(int src_slot, int src_ch, int dst_slot, int dst_ch);
    std::vector<cl::MatrixCrosspoint> matrix_crosspoints() const;
    std::vector<cl::MatrixSlotConfig> matrix_slots() const;
    std::vector<cl::MidiSlotConfig> midi_slots() const;
    std::vector<cl::MidiCrosspoint> midi_crosspoints() const;
    bool set_midi_crosspoint(int src_slot, int dst_slot, int channel_filter, bool mute);
    bool remove_midi_crosspoint(int src_slot, int dst_slot);
    void send_midi_panic();

    // Control Mixer (Main Mix + per-device strip persistence) & Personal Monitor Bus
    std::vector<MixerChannel> mixer_channels() const;
    void set_mixer_channel(int ch, const MixerChannel& val);
    std::vector<MixerChannel> device_mixer_strips(const std::string& device_id, int channel_count);
    void set_device_mixer_strip(const std::string& device_id, int ch, const MixerChannel& val);
    void reset_device_mixer_strips(const std::string& device_id);
    float master_gain_db() const;
    bool master_mute() const;
    void set_master_gain_mute(float gain_db, bool mute);
    void reset_mixer();
    MonitorDspState monitor_dsp() const;
    void set_monitor_dsp(const MonitorDspState& dsp);
    void set_monitor_client_mute(int slot, bool muted);
    void set_monitor_client_bitrate(int slot, uint16_t kbps);

    // Presets & Routing Scenes
    std::vector<LatencyPreset> latency_presets() const;
    std::string add_latency_preset(const std::string& name, int latency_ms, LatencyMode mode,
                                   bool wifi_redundancy);
    bool remove_latency_preset(const std::string& id);
    void apply_latency_preset(const std::string& id);

    std::vector<RoutingScene> scenes() const;
    std::string save_current_scene(const std::string& name, const std::string& desc = "",
                                   const std::string& icon = "", bool midi_domain = false);
    bool rename_scene(const std::string& id, const std::string& name, const std::string& desc,
                      const std::string& icon);
    bool load_scene(const std::string& id);
    bool remove_scene(const std::string& id);
    void apply_builtin_matrix_preset(int preset_index);

    // Live Channel Test (real UDP loopback AudioSender -> AudioReceiver + optional spike injection)
    void toggle_channel_test();
    void start_channel_test();
    void stop_channel_test();
    bool is_channel_test_active() const { return test_active_.load(std::memory_order_acquire); }
    void simulate_network_spike();

    // Telemetry & Counters
    TelemetrySnapshot telemetry() const;
    void reset_telemetry_counters();
    uint16_t bound_aoip_rx_port() const;
    uint16_t bound_monitor_port() const;
    size_t active_peer_link_count() const;
    void push_network_audio_to_peers(const float* const* planes, uint32_t channels, uint32_t frames);
    void push_network_midi_to_peers(uint8_t status, uint8_t d1, uint8_t d2, uint8_t port = 0);

    // Persistence
    bool save_state();
    void flush_pending_state();
    bool export_state_to(const std::filesystem::path& path);
    bool import_state_from(const std::filesystem::path& path);

    // Helpers for UI calculations
    static cl::AudioCodecProfile to_crosslink_codec(AudioFormatMode mode, int bitrate_kbps);
    static int to_native_sample_rate(int requested_hz);
    static double estimate_bandwidth_mbps(const ProtocolSettings& s);
    static std::string codec_display_name(AudioFormatMode mode);
    static std::string codec_subtitle(AudioFormatMode mode, int bitrate_kbps, int sample_rate);
    static std::string transport_display_name(TransportProtocol p);
    static std::string transport_short_name(TransportProtocol p);
    static std::string transport_subtitle(TransportProtocol p);
    static std::string clock_mode_display_name(ClockSyncMode m);
    static std::string reliability_ladder_desc(int latency_ms);

private:
    struct PeerLink {
        std::string host_id;
        std::string ip;
        uint16_t port = 5004;
        std::unique_ptr<cl::AudioSender> sender;
        bool audio_routed = false;
        bool active = false;
        uint64_t last_seen_us = 0;
    };

    void init_default_topology_locked();
    void init_default_scenes_locked();
    void sync_received_device_badges_locked();
    void sync_local_channel_routes_to_matrix_locked();
    bool has_outgoing_route_to_locked(const std::string& dst_host_id) const;
    std::string monitor_device_id_for_matrix_locked(bool& out_is_asio) const;
    void rebuild_matrix_slots_locked();
    void rebuild_peer_links_locked();
    void stop_aoip_receiver_unlocked();
    void start_aoip_receiver_with_config(const ProtocolSettings& cfg);
    std::shared_ptr<cl::PersonalMonitorServer> get_monitor_server() const;
    std::shared_ptr<cl::PersonalMonitorServer> swap_monitor_server_locked();
    void restart_discovery_responder(const ProtocolSettings& cfg);
    void restart_grid_node_locked();
    void broadcast_control_sync_locked();
    void handle_incoming_control_sync(const cl::ControlSyncPayload& cs);
    void process_pending_control_sync();
    void mark_state_dirty();
    void flush_dirty_state_if_due(uint64_t now_us, bool force = false);
    void sync_rt_mixer_atomics_locked(int ch);
    void sync_all_rt_atomics_locked();

    const DeviceItem* find_device_locked(const std::string& dev_id,
                                         const HostNode** out_host = nullptr) const;
    bool combined_would_cycle_locked(const std::string& target_dev_id,
                                     const std::string& candidate_dev_id,
                                     std::vector<std::string>& visited) const;
    std::vector<DeviceChannelInfo> resolve_device_channels_locked(
        const DeviceItem& dev, std::vector<std::string>& visited) const;
    int next_wire_color_locked() const;

    void server_loop();
    void channel_test_loop();
    void sample_telemetry(uint64_t now_us);

    std::string gen_id(const std::string& prefix);

    std::filesystem::path state_path_;
    std::atomic<bool> running_{false};
    std::atomic<bool> streaming_paused_{false};
    std::atomic<bool> primary_link_down_sim_{false};
    std::atomic<int> spike_ticks_{0};
    std::atomic<bool> stop_req_{false};
    std::atomic<uint64_t> id_counter_{1};

    mutable std::mutex state_mu_;
    ProtocolSettings settings_{};
    UiPreferences ui_prefs_{};
    std::vector<HostNode> hosts_;
    std::vector<PatchRoute> routes_;
    std::vector<MixerChannel> mixer_channels_;
    std::map<std::string, std::vector<MixerChannel>> device_monitor_strips_;
    float master_gain_db_ = 0.0f;
    bool master_mute_ = false;
    MonitorDspState monitor_dsp_{};
    std::vector<LatencyPreset> latency_presets_;
    std::vector<RoutingScene> scenes_;

    std::vector<OsAudioDevice> os_audio_;
    std::vector<OsMidiDevice> os_midi_;
    std::vector<OsNetAdapter> os_nics_;
    std::vector<cl::grid::L2AdapterInfo> l2_adapters_;

    // Native CrossLink protocol components
    cl::MultiDeviceAudioMatrix matrix_;
    cl::ChannelPatchbay patchbay_{48000};
    cl::PersonalMonitorBus local_monitor_bus_{48000};
    mutable std::mutex mon_mu_;
    std::shared_ptr<cl::PersonalMonitorServer> monitor_server_;
    mutable std::mutex disc_mu_;
    std::unique_ptr<cl::AudioDiscoveryResponder> discovery_responder_;

    mutable std::mutex net_mu_;
    std::unique_ptr<cl::AudioReceiver> aoip_rx_;
    std::thread aoip_rx_thread_;
    std::atomic<bool> aoip_rx_stop_{false};
    std::vector<PeerLink> peer_links_;

    // Async mailbox for incoming ControlSync (avoids re-entrant net_mu_ deadlock & RT stalls)
    std::mutex cs_pending_mu_;
    bool cs_pending_ = false;
    cl::ControlSyncPayload cs_pending_payload_{};

    // Debounced disk persistence & zero-contention RT audio shadow atomics
    std::atomic<bool> state_dirty_{false};
    std::atomic<uint64_t> state_dirty_us_{0};
    std::atomic<int> rt_stream_channels_{16};
    std::atomic<int> rt_stream_type_{int(StreamTypeMode::kBoth)};
    std::array<std::atomic<float>, kMaxServerChannels> rt_mix_gain_lin_{};
    std::array<std::atomic<float>, kMaxServerChannels> rt_mix_pan_l_{};
    std::array<std::atomic<float>, kMaxServerChannels> rt_mix_pan_r_{};

    // Optional CrossLink Grid L2 subsystem
    std::mutex grid_mu_;
    std::shared_ptr<cl::grid::L2LoopbackSwitch> grid_loopback_sw_;
    std::unique_ptr<cl::grid::GridNode> grid_node_;
    std::unique_ptr<cl::grid::GridDspServer> grid_dsp_server_;
    bool grid_native_ok_ = false;
    std::string grid_status_msg_;

    // Live Channel Test (genuine UDP AudioSender <-> AudioReceiver encode/decode loopback)
    std::atomic<bool> test_active_{false};
    std::atomic<bool> test_stop_{false};
    std::thread test_thread_;
    std::mutex test_mu_;
    std::unique_ptr<cl::AudioSender> test_tx_;
    std::unique_ptr<cl::AudioReceiver> test_rx_;
    std::atomic<uint64_t> test_frames_pushed_{0};

    // Main background service & telemetry thread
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
    uint64_t sim_lost_bonus_ = 0;
    uint64_t sim_rec_bonus_ = 0;
    uint64_t sim_xrun_bonus_ = 0;
    uint64_t control_sync_rev_ = 1;
    uint32_t local_origin_id_ = 0x434C5301u;
};

}  // namespace cls
