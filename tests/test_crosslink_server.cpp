#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "audio/personal_monitor_bus.hpp"
#include "audio/shm_audio_bridge.hpp"
#include "platform/app_paths.hpp"
#include "server/audio_server_engine.hpp"
#include "server/json_util.hpp"
#include "server/state_store.hpp"

#if defined(__APPLE__) && defined(CROSSLINK_HAL_DRIVER_BIN)
#include <CoreAudio/AudioServerPlugIn.h>
#include <dlfcn.h>
#elif defined(_WIN32) && defined(CROSSLINK_ASIO_DLL_PATH)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <unknwn.h>
#include "audio/iasio_minimal.h"
#endif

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

    // Escaped input: BMP Cyrillic + an astral emoji written as a UTF-16 surrogate pair.
    cls::JsonValue esc;
    CHECK(cls::json_parse("{\"n\":\"\\u0412\\u043e\\u043a\\u0430\\u043b \\ud83c\\udfa4\"}", esc));
    CHECK(esc.get_string("n") == "Вокал \xF0\x9F\x8E\xA4");

    // Deeply nested garbage must be rejected instead of overflowing the stack.
    std::string deep(100000, '[');
    cls::JsonValue deep_v;
    CHECK(!cls::json_parse(deep, deep_v));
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
    const std::string rem = eng.add_remote_host("Studio-Win", "198.51.100.50", 5004, 5005, "Windows", 8);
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

    // Start real UDP loopback encode/decode test and exercise all 6 format modes (including FLAC 24)!
    auto cfg = eng.settings();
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

void test_two_node_cross_platform_aoip_and_control_sync() {
    const auto tmp_mac = std::filesystem::temp_directory_path() / "crosslink_test_mac_node.json";
    const auto tmp_win = std::filesystem::temp_directory_path() / "crosslink_test_win_node.json";
    std::error_code ec;
    std::filesystem::remove(tmp_mac, ec);
    std::filesystem::remove(tmp_win, ec);

    cls::AudioServerEngine mac_node(tmp_mac);
    cls::AudioServerEngine win_node(tmp_win);
    CHECK(mac_node.start());
    CHECK(win_node.start());

    // Bind two distinct local UDP ports simulating macOS Controller <-> Windows Controller
    auto mac_cfg = mac_node.settings();
    mac_cfg.primary_nic_ip = "127.0.0.1";
    mac_cfg.aoip_rx_port = 15004;
    mac_cfg.aoip_tx_port = 15005;
    mac_cfg.monitor_port = 15020;
    mac_cfg.discovery_port = 15021;
    mac_cfg.stream_channels = 4;
    mac_cfg.buffer_latency_ms = 12;
    mac_cfg.studio_broadcast_name = "macOS-Controller";
    mac_node.apply_settings(mac_cfg, false);

    auto win_cfg = win_node.settings();
    win_cfg.primary_nic_ip = "127.0.0.1";
    win_cfg.aoip_rx_port = 15005;
    win_cfg.aoip_tx_port = 15004;
    win_cfg.monitor_port = 15022;
    win_cfg.discovery_port = 15023;
    win_cfg.stream_channels = 4;
    win_cfg.buffer_latency_ms = 12;
    win_cfg.studio_broadcast_name = "Windows-Studio-PC";
    win_node.apply_settings(win_cfg, false);

    const uint16_t mac_rx = mac_node.bound_aoip_rx_port();
    const uint16_t win_rx = win_node.bound_aoip_rx_port();
    CHECK(mac_rx > 0 && win_rx > 0 && mac_rx != win_rx);

    // Connect each node to its peer manually (as in "За IP і портом")
    const std::string peer_win =
        mac_node.add_remote_host("Windows-Studio-PC", "127.0.0.1", win_rx, mac_rx, "Windows", 4);
    const std::string peer_mac =
        win_node.add_remote_host("macOS-Controller", "127.0.0.1", mac_rx, win_rx, "macOS", 4);
    CHECK(!peer_win.empty() && !peer_mac.empty());

    // Without outgoing routes, peer links must NOT flood idle UDP traffic!
    CHECK(mac_node.active_peer_link_count() == 0);
    CHECK(win_node.active_peer_link_count() == 0);

    // Establish bidirectional Block <-> Block routes on both sides
    CHECK(mac_node.send_host_block(mac_node.local_host_id(), peer_win, nullptr, true));
    CHECK(win_node.send_host_block(win_node.local_host_id(), peer_mac, nullptr, true));
    CHECK(mac_node.active_peer_link_count() == 1);
    CHECK(win_node.active_peer_link_count() == 1);

    // Stream real 4-channel 48 kHz sine waves + MIDI 2.0 events bidirectionally over real UDP sockets
    constexpr uint32_t kFrames = 240;  // 5 ms @ 48 kHz
    std::vector<std::vector<float>> mac_buf(4, std::vector<float>(kFrames, 0.0f));
    std::vector<std::vector<float>> win_buf(4, std::vector<float>(kFrames, 0.0f));
    const float* mac_ptrs[4] = {mac_buf[0].data(), mac_buf[1].data(), mac_buf[2].data(), mac_buf[3].data()};
    const float* win_ptrs[4] = {win_buf[0].data(), win_buf[1].data(), win_buf[2].data(), win_buf[3].data()};

    double ph = 0.0;
    for (int blk = 0; blk < 90; ++blk) {
        for (int c = 0; c < 4; ++c) {
            const double inc = 6.283185307179586 * (220.0 * (c + 1)) / 48000.0;
            for (uint32_t i = 0; i < kFrames; ++i) {
                const float v = 0.25f * float(std::sin(ph + double(i) * inc));
                mac_buf[size_t(c)][i] = v;
                win_buf[size_t(c)][i] = -v;
            }
        }
        ph += double(kFrames) * 6.283185307179586 * 220.0 / 48000.0;
        mac_node.push_network_audio_to_peers(mac_ptrs, 4, kFrames);
        win_node.push_network_audio_to_peers(win_ptrs, 4, kFrames);
        if (blk % 15 == 0) {
            mac_node.push_network_midi_to_peers(0x90, uint8_t(60 + (blk / 15)), 100, 0);
            win_node.push_network_midi_to_peers(0x90, uint8_t(72 + (blk / 15)), 90, 0);
        }
        if (blk == 30) {
            // Test live ControlSync 3x propagation from macOS -> Windows!
            auto updated = mac_node.settings();
            updated.buffer_latency_ms = 18;
            updated.stream_channels = 8;
            mac_node.apply_settings(updated, true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // Allow telemetry sampler (100 ms tick) to observe packets & meters
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    const auto mac_tel = mac_node.telemetry();
    const auto win_tel = win_node.telemetry();

    CHECK(mac_tel.packets_total > 40);
    CHECK(win_tel.packets_total > 40);
    CHECK(win_tel.control_sync_rx > 0);
    CHECK(win_node.settings().buffer_latency_ms == 18);
    CHECK(win_node.settings().stream_channels == 8);
    CHECK(win_tel.midi_rx_events > 0);
    CHECK(mac_tel.midi_rx_events > 0);

    mac_node.stop();
    win_node.stop();
    std::filesystem::remove(tmp_mac, ec);
    std::filesystem::remove(tmp_win, ec);
}

void test_personal_monitor_bus_live_client() {
    const auto tmp = std::filesystem::temp_directory_path() / "crosslink_test_mon_client.json";
    std::error_code ec;
    std::filesystem::remove(tmp, ec);

    cls::AudioServerEngine eng(tmp);
    CHECK(eng.start());

    auto cfg = eng.settings();
    cfg.primary_nic_ip = "127.0.0.1";
    cfg.monitor_server_enabled = true;
    cfg.monitor_port = 15040;
    cfg.monitor_flow_enabled = true;
    cfg.monitor_flow_channels = 4;
    cfg.stream_channels = 4;
    eng.apply_settings(cfg, false);

    const uint16_t mon_port = eng.bound_monitor_port();
    CHECK(mon_port > 0);

    cl::PersonalMonitorClient client(48000);
    CHECK(client.connect("127.0.0.1", mon_port, "Win-IEM-Test", 256, 20));
    CHECK(client.request_meta());

    eng.start_channel_test();
    for (int i = 0; i < 65; ++i) {
        client.poll();
        if (i % 15 == 0) client.keepalive();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const auto tel = eng.telemetry();
    bool saw_client = false;
    for (const auto& mc : tel.monitor_clients) {
        if (mc.connected && mc.name == "Win-IEM-Test") saw_client = true;
    }
    CHECK(saw_client);
    bool saw_host = false;
    for (const auto& h : eng.hosts()) {
        if (h.is_mobile_monitor && h.name == "Win-IEM-Test" && h.online) saw_host = true;
    }
    CHECK(saw_host);
    CHECK(client.meta_packets_rx() > 0);
    CHECK((client.audio_packets_rx() + client.flow_packets_rx()) > 0);

    client.disconnect();
    eng.stop_channel_test();
    eng.stop();
    std::filesystem::remove(tmp, ec);
}

void test_concurrency_unicode_and_debounced_persistence_perf() {
    // 1. Unicode / Cyrillic directory & filename path test (critical for Windows C:\Users\Паша\...)
    const auto uni_dir = std::filesystem::temp_directory_path() / "crosslink_тест_кирилиця";
    const auto uni_path = uni_dir / "стан_контролера.json";
    std::error_code ec;
    std::filesystem::remove_all(uni_dir, ec);

    {
        cls::AudioServerEngine eng(uni_path);
        CHECK(eng.start());
        eng.start_channel_test();

        // 2. Concurrency stress test: rapidly restart monitor_server_, aoip_rx_, discovery_responder_,
        // and switch codecs/rates while channel_test_loop() & concurrent telemetry() reader run!
        std::atomic<bool> stop_reader{false};
        std::thread tel_reader([&]() {
            while (!stop_reader.load(std::memory_order_acquire)) {
                (void)eng.telemetry();
                (void)eng.hosts();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });

        auto cfg = eng.settings();
        cfg.primary_nic_ip = "127.0.0.1";
        for (int i = 0; i < 12; ++i) {
            cfg.monitor_server_enabled = (i % 2 == 0);
            cfg.monitor_port = uint16_t(15100 + i);
            cfg.aoip_rx_port = uint16_t(15200 + i);
            cfg.discovery_port = uint16_t(15300 + i);
            cfg.sample_rate = (i % 3 == 0) ? 96000 : 48000;
            cfg.buffer_latency_ms = 6 + (i % 10);
            eng.apply_settings(cfg, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }

        stop_reader.store(true, std::memory_order_release);
        tel_reader.join();
        eng.stop_channel_test();

        // 3. UI-thread debounced persistence latency benchmark: 100 rapid slider drags must NOT stall on disk!
        auto prefs = eng.ui_prefs();
        auto dsp = eng.monitor_dsp();
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 100; ++i) {
            prefs.matrix_gain_db = -12.0f + float(i) * 0.15f;
            eng.set_ui_prefs(prefs);
            dsp.eq_low_db = -6.0f + float(i) * 0.1f;
            eng.set_monitor_dsp(dsp);
        }
        const auto dt_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
                .count();
        std::printf("[PERF] 200 rapid UI/DSP mutations (debounced): %lld ms\n",
                    static_cast<long long>(dt_ms));
        CHECK(dt_ms < 50);

        eng.stop();  // Must flush pending dirty state cleanly to Unicode path!
    }

    // Reload from Unicode/Cyrillic path and verify final debounced values were flushed on stop()!
    cls::PersistedState reloaded;
    CHECK(cls::load_persisted_state(uni_path, reloaded));
    CHECK(std::fabs(reloaded.ui.matrix_gain_db - (-12.0f + 99.0f * 0.15f)) < 0.05f);
    CHECK(std::fabs(reloaded.monitor_dsp.eq_low_db - (-6.0f + 99.0f * 0.1f)) < 0.05f);

    std::filesystem::remove_all(uni_dir, ec);
}

void test_virtual_audio_driver_plugin() {
#if defined(__APPLE__) && defined(CROSSLINK_HAL_DRIVER_BIN)
    // Dynamically load the freshly compiled CrossLinkAudio.driver CoreAudio HAL bundle and verify
    // factory export, device identity ("CrossLink Virtual 64ch" / "CrossLinkVirtual64ch_UID"),
    // 64ch Float32 streams, and live SHM audio roundtrip over CrossLinkAudioBus_v1!
    void* lib = dlopen(CROSSLINK_HAL_DRIVER_BIN, RTLD_NOW | RTLD_LOCAL);
    CHECK(lib != nullptr);
    if (!lib) return;

    using FactoryFn = void* (*)(CFAllocatorRef, CFUUIDRef);
    auto factory = reinterpret_cast<FactoryFn>(dlsym(lib, "CrossLinkAudioDriverFactory"));
    CHECK(factory != nullptr);
    if (!factory) {
        dlclose(lib);
        return;
    }

    auto drv = static_cast<AudioServerPlugInDriverRef>(factory(nullptr, kAudioServerPlugInTypeUUID));
    CHECK(drv != nullptr && *drv != nullptr);
    if (!drv || !*drv) {
        dlclose(lib);
        return;
    }

    AudioServerPlugInDriverInterface* iface = *drv;
    AudioServerPlugInHostInterface dummy_host{};
    CHECK(iface->Initialize(drv, &dummy_host) == kAudioHardwareNoError);

    auto read_cfstr = [&](AudioObjectID obj, AudioObjectPropertySelector sel) -> std::string {
        AudioObjectPropertyAddress a{sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        CFStringRef s = nullptr;
        UInt32 used = 0;
        if (iface->GetPropertyData(drv, obj, 0, &a, 0, nullptr, sizeof(s), &used, &s) != kAudioHardwareNoError || !s) {
            return {};
        }
        char buf[128] = {};
        CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
        CFRelease(s);
        return buf;
    };

    CHECK(read_cfstr(2, kAudioObjectPropertyName) == "CrossLink Virtual 64ch");
    CHECK(read_cfstr(2, kAudioDevicePropertyDeviceUID) == "CrossLinkVirtual64ch_UID");
    CHECK(read_cfstr(2, kAudioObjectPropertyManufacturer) == "CrossLink");

    // Verify 64-channel Float32 48 kHz stream format on both Input (3) and Output (4)
    AudioObjectPropertyAddress fmt_addr{kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain};
    AudioStreamBasicDescription asbd{};
    UInt32 used = 0;
    CHECK(iface->GetPropertyData(drv, 3, 0, &fmt_addr, 0, nullptr, sizeof(asbd), &used, &asbd) ==
          kAudioHardwareNoError);
    CHECK(asbd.mChannelsPerFrame == 64 && asbd.mBitsPerChannel == 32 && asbd.mSampleRate == 48000.0);

    // Exercise StartIO + DoIOOperation (WriteMix) -> verify host ShmAudioBus sees live DAW connection & audio!
    cl::ShmAudioBus host_bus;
    CHECK(host_bus.open(nullptr, false));
    host_bus.host_drop_stale_tx();

    CHECK(iface->StartIO(drv, 2, 1) == kAudioHardwareNoError);
    constexpr UInt32 kFrames = 128;
    std::vector<float> inter(size_t(kFrames) * 64, 0.0f);
    for (UInt32 i = 0; i < kFrames; ++i) inter[size_t(i) * 64 + 0] = 0.5f;
    AudioServerPlugInIOCycleInfo cycle_info{};
    CHECK(iface->DoIOOperation(drv, 2, 4, 1, kAudioServerPlugInIOOperationWriteMix, kFrames, &cycle_info,
                               inter.data(), nullptr) == kAudioHardwareNoError);

    CHECK(host_bus.driver_connected(1000));
    CHECK(host_bus.host_tx_available() >= kFrames);
    std::vector<float> rx_ch0(kFrames, 0.0f);
    float* rx_planes[64] = {};
    rx_planes[0] = rx_ch0.data();
    CHECK(host_bus.host_read_tx(rx_planes, 64, kFrames) == kFrames);
    CHECK(std::fabs(rx_ch0[0] - 0.5f) < 1e-4f);

    CHECK(iface->StopIO(drv, 2, 1) == kAudioHardwareNoError);
    host_bus.close();
    dlclose(lib);
#elif defined(_WIN32) && defined(CROSSLINK_ASIO_DLL_PATH)
    // Dynamically load freshly compiled CrossLinkASIO.dll and verify COM CLSID, IASIO vtable,
    // 64 In / 64 Out channels, 48/96 kHz sample rates, and DllRegisterServer export!
    HMODULE mod = LoadLibraryA(CROSSLINK_ASIO_DLL_PATH);
    CHECK(mod != nullptr);
    if (!mod) return;

    using GetClassObjFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    auto get_cls = reinterpret_cast<GetClassObjFn>(GetProcAddress(mod, "DllGetClassObject"));
    CHECK(get_cls != nullptr);
    CHECK(GetProcAddress(mod, "DllRegisterServer") != nullptr);
    CHECK(GetProcAddress(mod, "DllUnregisterServer") != nullptr);
    if (!get_cls) {
        FreeLibrary(mod);
        return;
    }

    const CLSID kAsioClsid = {
        0x9c4e2a1b, 0x7d3f, 0x4e8a, {0xb1, 0x5c, 0x2d, 0x8e, 0x4f, 0x6a, 0x7b, 0x90}};
    IClassFactory* factory = nullptr;
    CHECK(SUCCEEDED(get_cls(kAsioClsid, IID_IClassFactory, reinterpret_cast<void**>(&factory))));
    CHECK(factory != nullptr);
    if (factory) {
        IASIO* asio = nullptr;
        CHECK(SUCCEEDED(factory->CreateInstance(nullptr, kAsioClsid, reinterpret_cast<void**>(&asio))));
        CHECK(asio != nullptr);
        if (asio) {
            char name[32] = {};
            asio->getDriverName(name);
            CHECK(std::string(name) == "CrossLink Virtual ASIO");
            CHECK(asio->init(nullptr) == ASIOTrue);
            long in_ch = 0, out_ch = 0;
            CHECK(asio->getChannels(&in_ch, &out_ch) == ASE_OK);
            CHECK(in_ch == 64 && out_ch == 64);
            CHECK(asio->canSampleRate(48000.0) == ASE_OK);
            CHECK(asio->canSampleRate(96000.0) == ASE_OK);
            long mn = 0, mx = 0, pref = 0, gran = 0;
            CHECK(asio->getBufferSize(&mn, &mx, &pref, &gran) == ASE_OK);
            CHECK(mn == 64 && mx == 1024 && pref == 256 && gran == 64);
            ASIOChannelInfo ci{};
            ci.channel = 0;
            ci.isInput = ASIOTrue;
            CHECK(asio->getChannelInfo(&ci) == ASE_OK);
            CHECK(std::string(ci.name) == "CrossLink In 1");
            asio->Release();
        }
        factory->Release();
    }
    FreeLibrary(mod);
#endif
}

}  // namespace

int main() {
    test_json_utf8_roundtrip();
    test_state_persistence_v2();
    test_engine_strict_routing_and_features();
    test_two_node_cross_platform_aoip_and_control_sync();
    test_personal_monitor_bus_live_client();
    test_concurrency_unicode_and_debounced_persistence_perf();
    test_virtual_audio_driver_plugin();

    if (g_failed == 0) {
        std::printf("ALL CROSSLINK CONTROLLER TESTS PASSED!\n");
        return 0;
    }
    std::fprintf(stderr, "%d test check(s) failed.\n", g_failed);
    return 1;
}
