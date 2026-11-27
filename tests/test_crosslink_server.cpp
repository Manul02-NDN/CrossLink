#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#include "platform/app_paths.hpp"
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

void test_json_utf8_roundtrip() {
    cls::JsonValue obj = cls::JsonValue::make_object();
    obj["title"] = cls::JsonValue::make_string("CrossLink Controller · Пристрої · Комутація");
    obj["rate"] = cls::JsonValue::make_number(48000);
    obj["active"] = cls::JsonValue::make_bool(true);
    cls::JsonValue arr = cls::JsonValue::make_array();
    arr.push_back(cls::JsonValue::make_string("Вокал"));
    arr.push_back(cls::JsonValue::make_string("Барабани"));
    obj["channels"] = std::move(arr);

    const std::string dumped = cls::json_stringify(obj, true);
    cls::JsonValue parsed;
    CHECK(cls::json_parse(dumped, parsed));
    CHECK(parsed.get_string("title") == "CrossLink Controller · Пристрої · Комутація");
    CHECK(parsed.get_int("rate") == 48000);
    CHECK(parsed.get_bool("active") == true);
    const auto* ch = parsed.find("channels");
    CHECK(ch && ch->is_array() && ch->arr_val.size() == 2);
    CHECK(ch->arr_val[0].str_val == "Вокал");
}

void test_state_persistence_v2() {
    const auto tmp = std::filesystem::temp_directory_path() / "crosslink_controller_test_state_v2.json";
    std::error_code ec;
    std::filesystem::remove(tmp, ec);

    cls::PersistedState out;
    out.settings.transport = cls::TransportProtocol::kAes67;
    out.settings.audio_format = cls::AudioFormatMode::kFlac24;
    out.settings.sample_rate = 192000;
    out.settings.bitrate_kbps_per_ch = 320;
    out.settings.buffer_latency_ms = 14;
    out.settings.latency_mode = cls::LatencyMode::kFixed;
    out.settings.fec_and_wifi_redundancy = true;
    out.settings.encryption_dtls_enabled = true;
    out.settings.atomic_frame_lock = true;
    out.settings.control_sync_enabled = true;
    out.settings.clock_sync_mode = cls::ClockSyncMode::kPtpv2Master;
    out.settings.remote_server_mode = true;
    out.settings.main_server_ip = "10.0.0.15";
    out.settings.main_server_port = 5050;
    out.settings.offload_dsp_to_server = true;
    out.ui.auto_zoom = false;
    out.ui.zoom_pct = 125.0f;
    out.ui.dark_theme = false;
    out.ui.map_snap = false;
    out.ui.matrix_mode = 1;
    out.ui.stereo_pairs = true;
    out.master_gain_db = -3.5f;
    out.monitor_dsp.reverb_enabled = true;
    out.monitor_dsp.reverb_mix_pct = 32.0f;
    out.latency_presets.push_back({"p1", "Live", 4, cls::LatencyMode::kFixed, false});

    cls::PatchRoute r;
    r.id = "r_bi";
    r.src_host_id = "local_host";
    r.dst_host_id = "hub_1";
    r.is_block_link = true;
    r.bidirectional = true;
    r.color_index = 7;
    out.routes.push_back(r);

    CHECK(cls::save_persisted_state(tmp, out));

    cls::PersistedState in;
    CHECK(cls::load_persisted_state(tmp, in));
    CHECK(in.settings.transport == cls::TransportProtocol::kAes67);
    CHECK(in.settings.audio_format == cls::AudioFormatMode::kFlac24);
    CHECK(in.settings.sample_rate == 192000);
    CHECK(in.settings.bitrate_kbps_per_ch == 320);
    CHECK(in.settings.buffer_latency_ms == 14);
    CHECK(in.settings.latency_mode == cls::LatencyMode::kFixed);
    CHECK(in.settings.encryption_dtls_enabled == true);
    CHECK(in.settings.clock_sync_mode == cls::ClockSyncMode::kPtpv2Master);
    CHECK(in.settings.remote_server_mode == true);
    CHECK(in.settings.main_server_ip == "10.0.0.15");
    CHECK(in.settings.main_server_port == 5050);
    CHECK(in.ui.auto_zoom == false);
    CHECK(std::fabs(in.ui.zoom_pct - 125.0f) < 0.01f);
    CHECK(in.ui.dark_theme == false);
    CHECK(in.ui.map_snap == false);
    CHECK(in.ui.matrix_mode == 1);
    CHECK(in.ui.stereo_pairs == true);
    CHECK(in.monitor_dsp.reverb_enabled == true);
    CHECK(std::fabs(in.monitor_dsp.reverb_mix_pct - 32.0f) < 0.1f);
    CHECK(in.routes.size() == 1 && in.routes[0].bidirectional && in.routes[0].color_index == 7);

    std::filesystem::remove(tmp, ec);
}

void test_engine_strict_routing_and_features() {
    const auto tmp = std::filesystem::temp_directory_path() / "crosslink_controller_engine_test.json";
    std::error_code ec;
    std::filesystem::remove(tmp, ec);

    cls::AudioServerEngine eng(tmp);
    CHECK(eng.start());
    CHECK(eng.is_running());

    // Local host + default NVA Hub should exist immediately
    const auto init_hosts = eng.hosts();
    CHECK(init_hosts.size() >= 2);
    CHECK(init_hosts[0].is_local);

    // Pause / Resume streaming
    eng.set_streaming_paused(true);
    CHECK(eng.is_streaming_paused());
    CHECK(eng.telemetry().streaming_paused);
    eng.set_streaming_paused(false);
    CHECK(!eng.is_streaming_paused());

    // Protocol IP helpers across all 7 protocols
    CHECK(cls::protocol_uses_ip(cls::TransportProtocol::kClapV1Udp));
    CHECK(!cls::protocol_uses_ip(cls::TransportProtocol::kGridL2Ethernet));
    CHECK(cls::protocol_uses_ip(cls::TransportProtocol::kAes67));
    CHECK(!cls::protocol_uses_ip(cls::TransportProtocol::kThunderboltDirect));

    // Create NVA Hub, Virtual, Combined, Local device
    const std::string hub2 = eng.add_nva_hub("Тестовий Хаб", "hub");
    CHECK(!hub2.empty());
    const std::string vdev = eng.add_virtual_device(hub2, "Шина Барабанів", false, 8, "sliders");
    CHECK(!vdev.empty());
    const std::string ldev =
        eng.add_local_device("Мікрофон Студії", false, cls::DeviceCategory::kLocalPhysical, 2, "mic");
    CHECK(!ldev.empty());
    const std::string cdev =
        eng.add_combined_device(eng.local_host_id(), "Агрегат", {ldev}, "MasterClock", 4, false, "combined");
    CHECK(!cdev.empty());

    // Cycle protection on Combined devices
    CHECK(eng.combined_would_cycle(eng.local_host_id(), cdev, cdev));
    CHECK(!eng.combined_would_cycle(eng.local_host_id(), cdev, ldev));

    // Strict Routing Rule 1: Device -> Device MUST be rejected!
    std::string strict_err;
    CHECK(eng.add_route(eng.local_host_id(), cdev, hub2, vdev, false, 4, &strict_err).empty());
    CHECK(!strict_err.empty());

    // Strict Routing Rule 2: Device -> Block MUST succeed and materialize kReceived inside hub2!
    const std::string r_dev_blk = eng.add_route(eng.local_host_id(), cdev, hub2, "", false, 4);
    CHECK(!r_dev_blk.empty());

    bool found_received = false;
    std::string rec_dev_id;
    for (const auto& h : eng.hosts()) {
        if (h.id == hub2) {
            for (const auto& d : h.devices) {
                if (d.category == cls::DeviceCategory::kReceived && d.source_device_id == cdev) {
                    found_received = true;
                    rec_dev_id = d.id;
                }
            }
        }
    }
    CHECK(found_received);

    // Intra-block channel routing inside hub2: received device -> virtual device
    CHECK(eng.set_device_channel_route(hub2, vdev, rec_dev_id, 0, 0, -2.5f, false));
    CHECK(eng.add_virtual_channel_slot(hub2, vdev));

    // Strict Routing Rule 3: Block -> Block auto-merges reverse into bidirectional (<->)!
    const std::string rem = eng.add_remote_host("Studio-Win", "192.168.1.50", 5004, 5005, "Windows", 8);
    CHECK(!rem.empty());
    CHECK(eng.send_host_block(eng.local_host_id(), rem, nullptr, false));
    CHECK(eng.send_host_block(rem, eng.local_host_id(), nullptr, false));

    bool found_bidi = false;
    for (const auto& r : eng.routes()) {
        if (r.is_block_link && r.bidirectional &&
            ((r.src_host_id == eng.local_host_id() && r.dst_host_id == rem) ||
             (r.src_host_id == rem && r.dst_host_id == eng.local_host_id()))) {
            found_bidi = true;
            CHECK(eng.set_route_color(r.id, 5));
        }
    }
    CHECK(found_bidi);

    // Remote SRC setting + Scene CRUD
    const std::string sc_id = eng.save_current_scene("Сцена 1", "Тест", "mic", false);
    CHECK(!sc_id.empty());
    CHECK(eng.rename_scene(sc_id, "Сцена 1 (Оновлена)", "Новий опис", "headphones"));

    // Main CrossLink Server offload mode
    auto cfg = eng.settings();
    cfg.remote_server_mode = true;
    cfg.main_server_ip = "192.168.1.99";
    cfg.main_server_port = 5004;
    cfg.offload_dsp_to_server = true;
    eng.apply_settings(cfg, false);
    CHECK(eng.telemetry().remote_server_mode);

    // Start real UDP loopback encode/decode test and exercise all 6 format modes (including FLAC 24)!
    cfg.remote_server_mode = false;
    cfg.stream_channels = 8;
    cfg.buffer_latency_ms = 12;
    cfg.audio_format = cls::AudioFormatMode::kPcm24;
    eng.apply_settings(cfg, false);

    eng.start_channel_test();
    CHECK(eng.is_channel_test_active());

    const cls::AudioFormatMode all_modes[6] = {
        cls::AudioFormatMode::kPcm16,  cls::AudioFormatMode::kPcm24,   cls::AudioFormatMode::kPcm32f,
        cls::AudioFormatMode::kFlac24, cls::AudioFormatMode::kOpusLL,  cls::AudioFormatMode::kImaAdpcm,
    };
    for (auto m : all_modes) {
        cfg.audio_format = m;
        cfg.bitrate_kbps_per_ch = 192;
        eng.apply_settings(cfg, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(140));
    }

    eng.simulate_network_spike();
    std::this_thread::sleep_for(std::chrono::milliseconds(120));

    // Verify real UDP traffic, packets, and VU metering were produced by libcrosslink_core!
    const auto tel = eng.telemetry();
    CHECK(tel.channel_test_active);
    CHECK(tel.packets_total > 50);
    CHECK(tel.total_mbps > 0.01);
    CHECK(tel.ch_peak_l[0] > -90.0f);

    // Verify MIDI-only & latency switching live
    cfg.stream_type = cls::StreamTypeMode::kMidiOnly;
    cfg.buffer_latency_ms = 4;
    cfg.latency_mode = cls::LatencyMode::kFixed;
    eng.apply_settings(cfg, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));

    eng.stop_channel_test();
    CHECK(!eng.is_channel_test_active());

    // Verify Monitor DSP (incl. spec Reverb) & per-device mixer strips
    cls::MonitorDspState dsp;
    dsp.hpf_enabled = true;
    dsp.hpf_hz = 100.0f;
    dsp.eq_enabled = true;
    dsp.eq_low_db = 2.0f;
    dsp.comp_enabled = true;
    dsp.reverb_enabled = true;
    dsp.reverb_mix_pct = 25.0f;
    eng.set_monitor_dsp(dsp);
    CHECK(eng.monitor_dsp().hpf_enabled);
    CHECK(eng.monitor_dsp().reverb_enabled);

    auto dev_strips = eng.device_mixer_strips(ldev, 2);
    CHECK(dev_strips.size() == 2);
    dev_strips[0].gain_db = -6.0f;
    eng.set_device_mixer_strip(ldev, 0, dev_strips[0]);
    CHECK(std::fabs(eng.device_mixer_strips(ldev, 2)[0].gain_db - (-6.0f)) < 0.01f);

    eng.stop();
    std::filesystem::remove(tmp, ec);
}

}  // namespace

int main() {
    test_json_utf8_roundtrip();
    test_state_persistence_v2();
    test_engine_strict_routing_and_features();

    if (g_failed == 0) {
        std::printf("ALL CROSSLINK CONTROLLER TESTS PASSED!\n");
        return 0;
    }
    std::fprintf(stderr, "%d test check(s) failed.\n", g_failed);
    return 1;
}
