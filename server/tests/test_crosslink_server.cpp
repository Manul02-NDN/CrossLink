#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#include "net/audio_discovery.hpp"
#include "net/audio_receiver.hpp"
#include "net/audio_sender.hpp"
#include "server/audio_server_engine.hpp"
#include "server/json_util.hpp"
#include "server/state_store.hpp"

namespace {

int g_failed = 0;

#define CHECK(expr)                                                                     \
    do {                                                                                \
        if (!(expr)) {                                                                  \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);      \
            ++g_failed;                                                                 \
        }                                                                               \
    } while (0)

void test_json_and_state_v3() {
    const auto tmp = std::filesystem::temp_directory_path() / "crosslink_server_v3_state.json";
    std::error_code ec;
    std::filesystem::remove(tmp, ec);

    cls::PersistedState out;
    out.settings.transport = cls::TransportMode::kGridL2Ethernet;
    out.settings.primary_nic_ip = "192.168.1.50";
    out.settings.secondary_nic_ip = "10.0.0.50";
    out.settings.aoip_rx_port = 5004;
    out.settings.aoip_tx_port = 5005;
    out.settings.codec = cls::AudioCodecMode::kOpusLL;
    out.settings.bitrate_kbps_per_ch = 256;
    out.settings.buffer_latency_ms = 18;
    out.settings.latency_mode = cls::LatencyMode::kFixed;
    out.settings.wifi_redundancy = true;
    out.settings.atomic_frame_lock = true;
    out.settings.control_sync_enabled = true;
    out.settings.manual_controller_ip = "192.168.1.10";
    out.settings.manual_controller_port = 5005;
    out.ui.zoom_pct = 115.0f;
    out.ui.dark_theme = false;
    out.has_saved_device_selection = true;
    out.enabled_device_uids = {"dev_uid_1", "dev_uid_2"};

    CHECK(cls::save_persisted_state(tmp, out));

    cls::PersistedState in;
    CHECK(cls::load_persisted_state(tmp, in));
    CHECK(in.settings.transport == cls::TransportMode::kGridL2Ethernet);
    CHECK(in.settings.primary_nic_ip == "192.168.1.50");
    CHECK(in.settings.secondary_nic_ip == "10.0.0.50");
    CHECK(in.settings.codec == cls::AudioCodecMode::kOpusLL);
    CHECK(in.settings.bitrate_kbps_per_ch == 256);
    CHECK(in.settings.buffer_latency_ms == 18);
    CHECK(in.settings.wifi_redundancy == true);
    CHECK(in.settings.atomic_frame_lock == true);
    CHECK(in.settings.manual_controller_ip == "192.168.1.10");
    CHECK(std::fabs(in.ui.zoom_pct - 115.0f) < 0.01f);
    CHECK(in.ui.dark_theme == false);
    CHECK(in.has_saved_device_selection == true);
    CHECK(in.enabled_device_uids.size() == 2 && in.enabled_device_uids[0] == "dev_uid_1");

    std::filesystem::remove(tmp, ec);
}

void test_hardware_bridge_and_all_codecs() {
    const auto tmp = std::filesystem::temp_directory_path() / "crosslink_server_v3_codecs.json";
    std::error_code ec;
    std::filesystem::remove(tmp, ec);

    cls::AudioServerEngine eng(tmp);
    CHECK(eng.start());
    CHECK(eng.is_running());

    // Physical OS devices should enumerate cleanly without any CrossLink Virtual loopback device
    const auto devs = eng.physical_devices();
    for (const auto& d : devs) {
        CHECK(d.name.find("CrossLink Virtual") == std::string::npos);
    }
    if (!devs.empty()) {
        CHECK(eng.set_physical_device_enabled(devs[0].uid, false));
        CHECK(eng.set_physical_device_enabled(devs[0].uid, true));
    }

    // Exercise ALL 5 native CrossLink codecs over real UDP loopback
    auto cfg = eng.settings();
    cfg.buffer_latency_ms = 12;
    eng.apply_settings(cfg, false);

    eng.start_channel_test();
    CHECK(eng.is_channel_test_active());

    const cls::AudioCodecMode modes[5] = {
        cls::AudioCodecMode::kPcm16,
        cls::AudioCodecMode::kPcm24,
        cls::AudioCodecMode::kPcm32f,
        cls::AudioCodecMode::kOpusLL,
        cls::AudioCodecMode::kImaAdpcm,
    };
    for (auto m : modes) {
        cfg.codec = m;
        cfg.bitrate_kbps_per_ch = 192;
        eng.apply_settings(cfg, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(140));
    }

    const auto tel = eng.telemetry();
    CHECK(tel.channel_test_active);
    CHECK(tel.packets_total > 40);
    CHECK(tel.total_mbps > 0.01);

    eng.stop_channel_test();
    CHECK(!eng.is_channel_test_active());

    // Switch live to CrossLink Grid Layer-2 0x88B6 (kStageboxIo) and verify cleanly
    cfg.transport = cls::TransportMode::kGridL2Ethernet;
    cfg.grid_vlan_enabled = true;
    cfg.grid_vlan_id = 100;
    cfg.grid_pcp = 6;
    eng.apply_settings(cfg, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(eng.telemetry().transport_short == "Grid L2 (0x88B6)");
    CHECK(!eng.telemetry().grid_local_mac.empty());

    eng.stop();
    std::filesystem::remove(tmp, ec);
}

void test_native_controller_integration_wire_compat() {
    const auto tmp = std::filesystem::temp_directory_path() / "crosslink_server_v3_ctrl.json";
    std::error_code ec;
    std::filesystem::remove(tmp, ec);

    // Use isolated high ports so test never collides with a running app
    cls::PersistedState init;
    init.settings.aoip_rx_port = 5144;
    init.settings.aoip_tx_port = 5145;
    init.settings.discovery_port = 5161;
    init.settings.control_sync_enabled = true;
    init.settings.auto_connect_controller = true;
    init.settings.codec = cls::AudioCodecMode::kPcm24;
    init.settings.buffer_latency_ms = 12;
    CHECK(cls::save_persisted_state(tmp, init));

    cls::AudioServerEngine server(tmp);
    CHECK(server.start());

    // 1. Verify simulated CrossLink Controller discovers CrossLink Server via native UDP Discovery!
    const auto found = cl::audio_discovery_scan(250, 5161);
    bool saw_server = false;
    for (const auto& n : found) {
        if (n.aoip_rx_port == 5144 && n.device_name.find("CrossLink Server") != std::string::npos) {
            saw_server = true;
            CHECK(n.duplex == true);
            CHECK(n.audio_channels >= 2);
            break;
        }
    }
    CHECK(saw_server);

    // 2. Spin up simulated CrossLink Controller Receiver (port 5145) + Sender (targeting Server RX 5144)
    cl::AudioReceiverConfig ctrl_rx_cfg;
    ctrl_rx_cfg.bind_ip = "127.0.0.1";
    ctrl_rx_cfg.bind_port = 5145;
    ctrl_rx_cfg.sample_rate = 48000;
    ctrl_rx_cfg.latency_ms = 12;
    cl::AudioReceiver ctrl_rx(ctrl_rx_cfg);
    CHECK(ctrl_rx.init());

    std::atomic<bool> rx_stop{false};
    std::atomic<uint64_t> ctrl_received_sync{0};
    ctrl_rx.set_control_sync_callback([&](const cl::ControlSyncPayload&) {
        ctrl_received_sync.fetch_add(1, std::memory_order_relaxed);
    });
    std::thread ctrl_rx_thr([&]() { ctrl_rx.run(rx_stop); });

    cl::AudioSenderConfig ctrl_tx_cfg;
    ctrl_tx_cfg.dest_ip = "127.0.0.1";
    ctrl_tx_cfg.dest_port = 5144;
    ctrl_tx_cfg.sample_rate = 48000;
    ctrl_tx_cfg.latency_ms = 12;
    cl::AudioSender ctrl_tx(ctrl_tx_cfg);
    CHECK(ctrl_tx.init());

    // Simulated CrossLink Controller sends a ControlSync command switching Server to Opus 128 kbps & 24 ms Fixed!
    cl::ControlSyncPayload cmd{};
    cmd.revision = 42;
    cmd.origin_id = 0xCAFEBABEu;
    cmd.audio_channels = 8;
    cmd.audio_bitrate_kbps = 128;
    cmd.target_buffer_ms = 24;
    cmd.latency_mode = 0;  // Fixed
    cmd.audio_codec = uint8_t(cl::audio_codec_profile_from_bitrate(128));
    CHECK(ctrl_tx.send_control_sync(cmd));

    // Wait briefly for Server to receive ControlSync, auto-link back to Controller, and apply settings!
    bool applied = false;
    bool auto_linked = false;
    for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        const auto st = server.settings();
        const auto tel = server.telemetry();
        if (st.codec == cls::AudioCodecMode::kOpusLL && st.bitrate_kbps_per_ch == 128 &&
            st.buffer_latency_ms == 24 && st.latency_mode == cls::LatencyMode::kFixed) {
            applied = true;
        }
        if (tel.controller_connected) auto_linked = true;
        if (applied && auto_linked && ctrl_received_sync.load() > 0) break;
    }

    CHECK(applied);
    CHECK(auto_linked);
    CHECK(server.telemetry().last_control_sync_rev == 42);
    CHECK(ctrl_received_sync.load() > 0);

    rx_stop.store(true, std::memory_order_release);
    if (ctrl_rx_thr.joinable()) ctrl_rx_thr.join();
    server.stop();
    std::filesystem::remove(tmp, ec);
}

}  // namespace

int main() {
    test_json_and_state_v3();
    test_hardware_bridge_and_all_codecs();
    test_native_controller_integration_wire_compat();

    if (g_failed == 0) {
        std::printf("ALL CROSSLINK SERVER + CONTROLLER INTEGRATION TESTS PASSED!\n");
        return 0;
    }
    std::fprintf(stderr, "%d test check(s) failed.\n", g_failed);
    return 1;
}
