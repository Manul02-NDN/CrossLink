#include "server/state_store.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

#include "server/json_util.hpp"

namespace cls {

namespace {

JsonValue serialize_channel_routes(const std::map<std::string, ChannelRoutePoint>& routes) {
    JsonValue o = JsonValue::make_object();
    for (const auto& [k, v] : routes) {
        JsonValue pt = JsonValue::make_object();
        pt["gain_db"] = JsonValue::make_number(v.gain_db);
        pt["mute"] = JsonValue::make_bool(v.mute);
        o[k] = std::move(pt);
    }
    return o;
}

std::map<std::string, ChannelRoutePoint> deserialize_channel_routes(const JsonValue* o) {
    std::map<std::string, ChannelRoutePoint> out;
    if (!o || !o->is_object()) return out;
    for (const auto& [k, v] : o->obj_val) {
        if (!v.is_object()) continue;
        ChannelRoutePoint pt;
        pt.gain_db = float(v.get_number("gain_db", 0.0));
        pt.mute = v.get_bool("mute", false);
        out[k] = pt;
    }
    return out;
}

JsonValue serialize_device(const DeviceItem& d) {
    JsonValue o = JsonValue::make_object();
    o["id"] = JsonValue::make_string(d.id);
    o["name"] = JsonValue::make_string(d.name);
    o["is_midi"] = JsonValue::make_bool(d.is_midi);
    o["category"] = JsonValue::make_number(int(d.category));
    o["icon"] = JsonValue::make_number(int(d.icon));
    o["custom_icon"] = JsonValue::make_string(d.custom_icon);
    o["channels"] = JsonValue::make_number(d.channels);
    o["enabled"] = JsonValue::make_bool(d.enabled);
    o["can_resample"] = JsonValue::make_bool(d.can_resample);
    o["remote_sample_rate"] = JsonValue::make_number(d.remote_sample_rate);
    o["os_uid"] = JsonValue::make_string(d.os_uid);
    o["backend_tag"] = JsonValue::make_string(d.backend_tag);
    o["clock_source"] = JsonValue::make_string(d.clock_source);
    o["source_host_id"] = JsonValue::make_string(d.source_host_id);
    o["source_host_name"] = JsonValue::make_string(d.source_host_name);
    o["source_device_id"] = JsonValue::make_string(d.source_device_id);

    JsonValue members = JsonValue::make_array();
    for (const auto& m : d.member_ids) members.push_back(JsonValue::make_string(m));
    o["member_ids"] = std::move(members);

    JsonValue rates = JsonValue::make_array();
    for (int r : d.supported_rates) rates.push_back(JsonValue::make_number(r));
    o["supported_rates"] = std::move(rates);

    JsonValue labels = JsonValue::make_array();
    for (const auto& l : d.channel_labels) labels.push_back(JsonValue::make_string(l));
    o["channel_labels"] = std::move(labels);

    o["channel_routes"] = serialize_channel_routes(d.channel_routes);
    return o;
}

DeviceItem deserialize_device(const JsonValue& o) {
    DeviceItem d;
    d.id = o.get_string("id");
    d.name = o.get_string("name");
    d.is_midi = o.get_bool("is_midi", false);
    d.category = DeviceCategory(o.get_int("category", int(DeviceCategory::kVirtual)));
    d.icon = DeviceIconKind(o.get_int("icon", int(DeviceIconKind::kVirtualBus)));
    d.custom_icon = o.get_string("custom_icon");
    d.channels = std::max(1, o.get_int("channels", 2));
    d.input_channels = d.channels;
    d.output_channels = d.channels;
    d.enabled = o.get_bool("enabled", true);
    d.can_resample = o.get_bool("can_resample", false);
    d.remote_sample_rate = o.get_int("remote_sample_rate", 0);
    d.os_uid = o.get_string("os_uid");
    d.backend_tag = o.get_string("backend_tag");
    d.clock_source = o.get_string("clock_source");
    d.source_host_id = o.get_string("source_host_id");
    d.source_host_name = o.get_string("source_host_name");
    d.source_device_id = o.get_string("source_device_id");

    if (const auto* mem = o.find("member_ids"); mem && mem->is_array()) {
        for (const auto& m : mem->arr_val) {
            if (m.type == JsonValue::Type::kString) d.member_ids.push_back(m.str_val);
        }
    }
    if (const auto* rates = o.find("supported_rates"); rates && rates->is_array()) {
        for (const auto& r : rates->arr_val) {
            if (r.type == JsonValue::Type::kNumber) d.supported_rates.push_back(int(r.num_val));
        }
    }
    if (const auto* labels = o.find("channel_labels"); labels && labels->is_array()) {
        for (const auto& l : labels->arr_val) {
            if (l.type == JsonValue::Type::kString) d.channel_labels.push_back(l.str_val);
        }
    }
    d.channel_routes = deserialize_channel_routes(o.find("channel_routes"));
    return d;
}

JsonValue serialize_route(const PatchRoute& r) {
    JsonValue o = JsonValue::make_object();
    o["id"] = JsonValue::make_string(r.id);
    o["src_host_id"] = JsonValue::make_string(r.src_host_id);
    o["src_device_id"] = JsonValue::make_string(r.src_device_id);
    o["dst_host_id"] = JsonValue::make_string(r.dst_host_id);
    o["dst_device_id"] = JsonValue::make_string(r.dst_device_id);
    o["is_block_link"] = JsonValue::make_bool(r.is_block_link || r.src_device_id.empty());
    o["bidirectional"] = JsonValue::make_bool(r.bidirectional);
    o["is_midi"] = JsonValue::make_bool(r.is_midi);
    o["channel_count"] = JsonValue::make_number(r.channel_count);
    o["src_ch_offset"] = JsonValue::make_number(r.src_ch_offset);
    o["dst_ch_offset"] = JsonValue::make_number(r.dst_ch_offset);
    o["gain_db"] = JsonValue::make_number(r.gain_db);
    o["mute"] = JsonValue::make_bool(r.mute);
    o["midi_channel_filter"] = JsonValue::make_number(r.midi_channel_filter);
    o["color_index"] = JsonValue::make_number(r.color_index);
    return o;
}

PatchRoute deserialize_route(const JsonValue& o) {
    PatchRoute r;
    r.id = o.get_string("id");
    r.src_host_id = o.get_string("src_host_id");
    r.src_device_id = o.get_string("src_device_id");
    r.dst_host_id = o.get_string("dst_host_id");
    r.dst_device_id = o.get_string("dst_device_id");
    r.is_block_link = o.get_bool("is_block_link", r.src_device_id.empty());
    r.bidirectional = o.get_bool("bidirectional", false);
    r.is_midi = o.get_bool("is_midi", false);
    r.channel_count = std::max(1, o.get_int("channel_count", 2));
    r.src_ch_offset = std::max(0, o.get_int("src_ch_offset", 0));
    r.dst_ch_offset = std::max(0, o.get_int("dst_ch_offset", 0));
    r.gain_db = float(o.get_number("gain_db", 0.0));
    r.mute = o.get_bool("mute", false);
    r.midi_channel_filter = o.get_int("midi_channel_filter", 0);
    r.color_index = o.get_int("color_index", 0);
    return r;
}

JsonValue serialize_mixer_channels(const std::vector<MixerChannel>& list) {
    JsonValue arr = JsonValue::make_array();
    for (const auto& c : list) {
        JsonValue co = JsonValue::make_object();
        co["name"] = JsonValue::make_string(c.name);
        co["gain_db"] = JsonValue::make_number(c.gain_db);
        co["pan"] = JsonValue::make_number(c.pan);
        co["mute"] = JsonValue::make_bool(c.mute);
        co["solo"] = JsonValue::make_bool(c.solo);
        arr.push_back(std::move(co));
    }
    return arr;
}

std::vector<MixerChannel> deserialize_mixer_channels(const JsonValue* arr) {
    std::vector<MixerChannel> out;
    if (!arr || !arr->is_array()) return out;
    for (const auto& co : arr->arr_val) {
        if (!co.is_object()) continue;
        MixerChannel c;
        c.name = co.get_string("name");
        c.gain_db = float(co.get_number("gain_db", 0.0));
        c.pan = float(co.get_number("pan", 0.0));
        c.mute = co.get_bool("mute", false);
        c.solo = co.get_bool("solo", false);
        out.push_back(std::move(c));
    }
    return out;
}

}  // namespace

bool save_persisted_state(const std::filesystem::path& path, const PersistedState& st) {
    JsonValue root = JsonValue::make_object();
    root["version"] = JsonValue::make_number(2);

    // Settings
    JsonValue s = JsonValue::make_object();
    s["transport"] = JsonValue::make_number(int(st.settings.transport));
    s["audio_format"] = JsonValue::make_number(int(st.settings.audio_format));
    s["sample_rate"] = JsonValue::make_number(st.settings.sample_rate);
    s["bitrate_kbps_per_ch"] = JsonValue::make_number(st.settings.bitrate_kbps_per_ch);
    s["stream_channels"] = JsonValue::make_number(st.settings.stream_channels);
    s["latency_mode"] = JsonValue::make_number(int(st.settings.latency_mode));
    s["buffer_latency_ms"] = JsonValue::make_number(st.settings.buffer_latency_ms);
    s["stream_type"] = JsonValue::make_number(int(st.settings.stream_type));
    s["feedback_loop_guard"] = JsonValue::make_bool(st.settings.feedback_loop_guard);
    s["fec_and_wifi_redundancy"] = JsonValue::make_bool(st.settings.fec_and_wifi_redundancy);
    s["wifi_stagger_us"] = JsonValue::make_number(st.settings.wifi_stagger_us);
    s["encryption_dtls_enabled"] = JsonValue::make_bool(st.settings.encryption_dtls_enabled);
    s["atomic_frame_lock"] = JsonValue::make_bool(st.settings.atomic_frame_lock);
    s["underrun_prefill"] = JsonValue::make_bool(st.settings.underrun_prefill);
    s["underrun_prefill_pct"] = JsonValue::make_number(st.settings.underrun_prefill_pct);
    s["adaptive_max_ms"] = JsonValue::make_number(st.settings.adaptive_max_ms);
    s["deterministic_playout"] = JsonValue::make_bool(st.settings.deterministic_playout);
    s["max_resample_ppm"] = JsonValue::make_number(st.settings.max_resample_ppm);
    s["control_sync_enabled"] = JsonValue::make_bool(st.settings.control_sync_enabled);
    s["clock_sync_mode"] = JsonValue::make_number(int(st.settings.clock_sync_mode));
    s["primary_nic_ip"] = JsonValue::make_string(st.settings.primary_nic_ip);
    s["secondary_nic_ip"] = JsonValue::make_string(st.settings.secondary_nic_ip);
    s["aoip_tx_port"] = JsonValue::make_number(st.settings.aoip_tx_port);
    s["aoip_rx_port"] = JsonValue::make_number(st.settings.aoip_rx_port);
    s["monitor_port"] = JsonValue::make_number(st.settings.monitor_port);
    s["discovery_port"] = JsonValue::make_number(st.settings.discovery_port);
    s["mtu"] = JsonValue::make_number(st.settings.mtu);
    s["matrix_buffer_frames"] = JsonValue::make_number(st.settings.matrix_buffer_frames);
    s["monitor_server_enabled"] = JsonValue::make_bool(st.settings.monitor_server_enabled);
    s["monitor_flow_enabled"] = JsonValue::make_bool(st.settings.monitor_flow_enabled);
    s["monitor_flow_channels"] = JsonValue::make_number(st.settings.monitor_flow_channels);
    s["studio_broadcast_name"] = JsonValue::make_string(st.settings.studio_broadcast_name);
    s["grid_adapter_name"] = JsonValue::make_string(st.settings.grid_adapter_name);
    s["grid_vlan_enabled"] = JsonValue::make_bool(st.settings.grid_vlan_enabled);
    s["grid_vlan_id"] = JsonValue::make_number(st.settings.grid_vlan_id);
    s["grid_pcp"] = JsonValue::make_number(st.settings.grid_pcp);
    s["grid_clock_master"] = JsonValue::make_bool(st.settings.grid_clock_master);
    s["grid_clock_priority"] = JsonValue::make_number(st.settings.grid_clock_priority);
    s["grid_backup_dsp_enabled"] = JsonValue::make_bool(st.settings.grid_backup_dsp_enabled);
    s["simd_enabled"] = JsonValue::make_bool(st.settings.simd_enabled);
    s["remote_server_mode"] = JsonValue::make_bool(st.settings.remote_server_mode);
    s["main_server_ip"] = JsonValue::make_string(st.settings.main_server_ip);
    s["main_server_port"] = JsonValue::make_number(st.settings.main_server_port);
    s["offload_dsp_to_server"] = JsonValue::make_bool(st.settings.offload_dsp_to_server);
    root["settings"] = std::move(s);

    // UI Prefs
    JsonValue ui = JsonValue::make_object();
    ui["auto_zoom"] = JsonValue::make_bool(st.ui.auto_zoom);
    ui["zoom_pct"] = JsonValue::make_number(st.ui.zoom_pct);
    ui["dark_theme"] = JsonValue::make_bool(st.ui.dark_theme);
    ui["smooth_cables"] = JsonValue::make_bool(st.ui.smooth_cables);
    ui["map_snap"] = JsonValue::make_bool(st.ui.map_snap);
    ui["canvas_zoom"] = JsonValue::make_number(st.ui.canvas_zoom);
    ui["matrix_zoom"] = JsonValue::make_number(st.ui.matrix_zoom);
    ui["matrix_mode"] = JsonValue::make_number(st.ui.matrix_mode);
    ui["matrix_block_id"] = JsonValue::make_string(st.ui.matrix_block_id);
    ui["matrix_out_filter"] = JsonValue::make_number(st.ui.matrix_out_filter);
    ui["stereo_pairs"] = JsonValue::make_bool(st.ui.stereo_pairs);
    ui["matrix_gain_db"] = JsonValue::make_number(st.ui.matrix_gain_db);
    ui["midi_filter"] = JsonValue::make_number(st.ui.midi_filter);
    ui["active_monitor_source"] = JsonValue::make_string(st.ui.active_monitor_source);
    ui["active_monitor_output_uid"] = JsonValue::make_string(st.ui.active_monitor_output_uid);
    root["ui"] = std::move(ui);

    // Custom hosts & NVA Hubs
    JsonValue hosts = JsonValue::make_array();
    for (const auto& h : st.custom_hosts) {
        JsonValue ho = JsonValue::make_object();
        ho["id"] = JsonValue::make_string(h.id);
        ho["name"] = JsonValue::make_string(h.name);
        ho["is_nva_hub"] = JsonValue::make_bool(h.is_nva_hub);
        ho["is_manual"] = JsonValue::make_bool(h.is_manual);
        ho["custom_icon"] = JsonValue::make_string(h.custom_icon);
        ho["os"] = JsonValue::make_string(h.os);
        ho["ip"] = JsonValue::make_string(h.ip);
        ho["rx_port"] = JsonValue::make_number(h.rx_port);
        ho["tx_port"] = JsonValue::make_number(h.tx_port);
        ho["enabled"] = JsonValue::make_bool(h.enabled);
        ho["canvas_x"] = JsonValue::make_number(h.canvas_x);
        ho["canvas_y"] = JsonValue::make_number(h.canvas_y);
        JsonValue devs = JsonValue::make_array();
        for (const auto& d : h.devices) {
            if (d.category != DeviceCategory::kReceived) devs.push_back(serialize_device(d));
        }
        ho["devices"] = std::move(devs);
        hosts.push_back(std::move(ho));
    }
    root["custom_hosts"] = std::move(hosts);

    // Local custom devices (combined / virtual / manually added)
    JsonValue ldevs = JsonValue::make_array();
    for (const auto& d : st.local_custom_devices) ldevs.push_back(serialize_device(d));
    root["local_custom_devices"] = std::move(ldevs);

    // Local OS device intra-block channel routes
    JsonValue ldr = JsonValue::make_object();
    for (const auto& [did, rmap] : st.local_device_routes) {
        if (!rmap.empty()) ldr[did] = serialize_channel_routes(rmap);
    }
    root["local_device_routes"] = std::move(ldr);

    // Routes
    JsonValue routes = JsonValue::make_array();
    for (const auto& r : st.routes) routes.push_back(serialize_route(r));
    root["routes"] = std::move(routes);

    // Mixer
    root["mixer_channels"] = serialize_mixer_channels(st.mixer_channels);
    JsonValue dms = JsonValue::make_object();
    for (const auto& [did, strips] : st.device_monitor_strips) {
        dms[did] = serialize_mixer_channels(strips);
    }
    root["device_monitor_strips"] = std::move(dms);
    root["master_gain_db"] = JsonValue::make_number(st.master_gain_db);
    root["master_mute"] = JsonValue::make_bool(st.master_mute);

    // Monitor DSP
    JsonValue dsp = JsonValue::make_object();
    dsp["hpf_enabled"] = JsonValue::make_bool(st.monitor_dsp.hpf_enabled);
    dsp["hpf_hz"] = JsonValue::make_number(st.monitor_dsp.hpf_hz);
    dsp["eq_enabled"] = JsonValue::make_bool(st.monitor_dsp.eq_enabled);
    dsp["eq_low_db"] = JsonValue::make_number(st.monitor_dsp.eq_low_db);
    dsp["eq_mid_hz"] = JsonValue::make_number(st.monitor_dsp.eq_mid_hz);
    dsp["eq_mid_db"] = JsonValue::make_number(st.monitor_dsp.eq_mid_db);
    dsp["eq_high_db"] = JsonValue::make_number(st.monitor_dsp.eq_high_db);
    dsp["comp_enabled"] = JsonValue::make_bool(st.monitor_dsp.comp_enabled);
    dsp["comp_thresh_db"] = JsonValue::make_number(st.monitor_dsp.comp_thresh_db);
    dsp["comp_ratio"] = JsonValue::make_number(st.monitor_dsp.comp_ratio);
    dsp["comp_attack_ms"] = JsonValue::make_number(st.monitor_dsp.comp_attack_ms);
    dsp["comp_release_ms"] = JsonValue::make_number(st.monitor_dsp.comp_release_ms);
    dsp["comp_makeup_db"] = JsonValue::make_number(st.monitor_dsp.comp_makeup_db);
    dsp["reverb_enabled"] = JsonValue::make_bool(st.monitor_dsp.reverb_enabled);
    dsp["reverb_mix_pct"] = JsonValue::make_number(st.monitor_dsp.reverb_mix_pct);
    root["monitor_dsp"] = std::move(dsp);

    // Presets
    JsonValue presets = JsonValue::make_array();
    for (const auto& p : st.latency_presets) {
        JsonValue po = JsonValue::make_object();
        po["id"] = JsonValue::make_string(p.id);
        po["name"] = JsonValue::make_string(p.name);
        po["latency_ms"] = JsonValue::make_number(p.latency_ms);
        po["mode"] = JsonValue::make_number(int(p.mode));
        po["wifi_redundancy"] = JsonValue::make_bool(p.wifi_redundancy);
        presets.push_back(std::move(po));
    }
    root["latency_presets"] = std::move(presets);

    // Scenes
    JsonValue scenes = JsonValue::make_array();
    for (const auto& sc : st.scenes) {
        JsonValue so = JsonValue::make_object();
        so["id"] = JsonValue::make_string(sc.id);
        so["name"] = JsonValue::make_string(sc.name);
        so["description"] = JsonValue::make_string(sc.description);
        so["icon"] = JsonValue::make_string(sc.icon);
        so["midi_domain"] = JsonValue::make_bool(sc.midi_domain);
        JsonValue sr = JsonValue::make_array();
        for (const auto& r : sc.routes) sr.push_back(serialize_route(r));
        so["routes"] = std::move(sr);
        scenes.push_back(std::move(so));
    }
    root["scenes"] = std::move(scenes);

    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp_path = path.string() + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs << json_stringify(root, true);
        if (!ofs.good()) return false;
    }
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, path, ec);
        return !ec;
    }
    return true;
}

bool load_persisted_state(const std::filesystem::path& path, PersistedState& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    JsonValue root;
    if (!json_parse(ss.str(), root) || !root.is_object()) return false;

    if (const auto* s = root.find("settings"); s && s->is_object()) {
        out.settings.transport = TransportProtocol(std::clamp(s->get_int("transport", 0), 0, 6));
        out.settings.audio_format =
            AudioFormatMode(std::clamp(s->get_int("audio_format", int(AudioFormatMode::kPcm24)), 0, 5));
        out.settings.sample_rate = s->get_int("sample_rate", 48000);
        out.settings.bitrate_kbps_per_ch = s->get_int("bitrate_kbps_per_ch", 192);
        out.settings.stream_channels = s->get_int("stream_channels", 16);
        out.settings.latency_mode = LatencyMode(std::clamp(s->get_int("latency_mode", 0), 0, 1));
        out.settings.buffer_latency_ms = s->get_int("buffer_latency_ms", 12);
        out.settings.stream_type = StreamTypeMode(std::clamp(s->get_int("stream_type", int(StreamTypeMode::kBoth)), 0, 2));
        out.settings.feedback_loop_guard = s->get_bool("feedback_loop_guard", true);
        out.settings.fec_and_wifi_redundancy = s->get_bool("fec_and_wifi_redundancy", false);
        out.settings.wifi_stagger_us = uint32_t(std::clamp(s->get_int("wifi_stagger_us", 1500), 0, 10000));
        out.settings.encryption_dtls_enabled = s->get_bool("encryption_dtls_enabled", false);
        out.settings.atomic_frame_lock = s->get_bool("atomic_frame_lock", false);
        out.settings.underrun_prefill = s->get_bool("underrun_prefill", true);
        out.settings.underrun_prefill_pct = s->get_int("underrun_prefill_pct", 75);
        out.settings.adaptive_max_ms = s->get_int("adaptive_max_ms", 200);
        out.settings.deterministic_playout = s->get_bool("deterministic_playout", false);
        out.settings.max_resample_ppm = s->get_number("max_resample_ppm", 1000.0);
        out.settings.control_sync_enabled = s->get_bool("control_sync_enabled", true);
        out.settings.clock_sync_mode = ClockSyncMode(std::clamp(s->get_int("clock_sync_mode", 0), 0, 7));
        out.settings.primary_nic_ip = s->get_string("primary_nic_ip");
        out.settings.secondary_nic_ip = s->get_string("secondary_nic_ip");
        out.settings.aoip_tx_port = uint16_t(s->get_int("aoip_tx_port", 5004));
        out.settings.aoip_rx_port = uint16_t(s->get_int("aoip_rx_port", 5005));
        out.settings.monitor_port = uint16_t(s->get_int("monitor_port", 5020));
        out.settings.discovery_port = uint16_t(s->get_int("discovery_port", 5021));
        out.settings.mtu = s->get_int("mtu", 1400);
        out.settings.matrix_buffer_frames = s->get_int("matrix_buffer_frames", 256);
        out.settings.monitor_server_enabled = s->get_bool("monitor_server_enabled", true);
        out.settings.monitor_flow_enabled = s->get_bool("monitor_flow_enabled", true);
        out.settings.monitor_flow_channels = s->get_int("monitor_flow_channels", 2);
        out.settings.studio_broadcast_name =
            s->get_string("studio_broadcast_name", "CrossLink Controller");
        out.settings.grid_adapter_name = s->get_string("grid_adapter_name");
        out.settings.grid_vlan_enabled = s->get_bool("grid_vlan_enabled", false);
        out.settings.grid_vlan_id = s->get_int("grid_vlan_id", 0);
        out.settings.grid_pcp = s->get_int("grid_pcp", 6);
        out.settings.grid_clock_master = s->get_bool("grid_clock_master", true);
        out.settings.grid_clock_priority = s->get_int("grid_clock_priority", 128);
        out.settings.grid_backup_dsp_enabled = s->get_bool("grid_backup_dsp_enabled", false);
        out.settings.simd_enabled = s->get_bool("simd_enabled", true);
        out.settings.remote_server_mode = s->get_bool("remote_server_mode", false);
        out.settings.main_server_ip = s->get_string("main_server_ip", "192.168.1.10");
        out.settings.main_server_port = uint16_t(std::clamp(s->get_int("main_server_port", 5004), 1, 65535));
        out.settings.offload_dsp_to_server = s->get_bool("offload_dsp_to_server", true);
    }

    if (const auto* ui = root.find("ui"); ui && ui->is_object()) {
        out.ui.auto_zoom = ui->get_bool("auto_zoom", true);
        out.ui.zoom_pct = float(ui->get_number("zoom_pct", 100.0));
        out.ui.dark_theme = ui->get_bool("dark_theme", true);
        out.ui.smooth_cables = ui->get_bool("smooth_cables", false);
        out.ui.map_snap = ui->get_bool("map_snap", true);
        out.ui.canvas_zoom = float(ui->get_number("canvas_zoom", 1.0));
        out.ui.matrix_zoom = float(ui->get_number("matrix_zoom", 1.0));
        out.ui.matrix_mode = ui->get_int("matrix_mode", 0);
        out.ui.matrix_block_id = ui->get_string("matrix_block_id");
        out.ui.matrix_out_filter = ui->get_int("matrix_out_filter", 0);
        out.ui.stereo_pairs = ui->get_bool("stereo_pairs", false);
        out.ui.matrix_gain_db = float(ui->get_number("matrix_gain_db", 0.0));
        out.ui.midi_filter = ui->get_int("midi_filter", 0);
        out.ui.active_monitor_source = ui->get_string("active_monitor_source", "main_mix");
        out.ui.active_monitor_output_uid = ui->get_string("active_monitor_output_uid");
    }

    out.custom_hosts.clear();
    if (const auto* hosts = root.find("custom_hosts"); hosts && hosts->is_array()) {
        for (const auto& ho : hosts->arr_val) {
            if (!ho.is_object()) continue;
            HostNode h;
            h.id = ho.get_string("id");
            h.name = ho.get_string("name");
            h.is_nva_hub = ho.get_bool("is_nva_hub", false);
            h.is_manual = ho.get_bool("is_manual", !h.is_nva_hub);
            h.custom_icon = ho.get_string("custom_icon");
            h.os = ho.get_string("os", h.is_nva_hub ? "NVA Hub" : "Unknown");
            h.ip = ho.get_string("ip", "127.0.0.1");
            h.rx_port = uint16_t(ho.get_int("rx_port", 5004));
            h.tx_port = uint16_t(ho.get_int("tx_port", 5005));
            h.enabled = ho.get_bool("enabled", true);
            h.canvas_x = float(ho.get_number("canvas_x", 100.0));
            h.canvas_y = float(ho.get_number("canvas_y", 100.0));
            if (const auto* devs = ho.find("devices"); devs && devs->is_array()) {
                for (const auto& d : devs->arr_val) {
                    if (d.is_object()) h.devices.push_back(deserialize_device(d));
                }
            }
            out.custom_hosts.push_back(std::move(h));
        }
    }

    out.local_custom_devices.clear();
    if (const auto* ldevs = root.find("local_custom_devices"); ldevs && ldevs->is_array()) {
        for (const auto& d : ldevs->arr_val) {
            if (d.is_object()) out.local_custom_devices.push_back(deserialize_device(d));
        }
    }

    out.local_device_routes.clear();
    if (const auto* ldr = root.find("local_device_routes"); ldr && ldr->is_object()) {
        for (const auto& [did, obj] : ldr->obj_val) {
            out.local_device_routes[did] = deserialize_channel_routes(&obj);
        }
    }

    out.routes.clear();
    if (const auto* routes = root.find("routes"); routes && routes->is_array()) {
        for (const auto& r : routes->arr_val) {
            if (r.is_object()) out.routes.push_back(deserialize_route(r));
        }
    }

    out.mixer_channels = deserialize_mixer_channels(root.find("mixer_channels"));
    out.device_monitor_strips.clear();
    if (const auto* dms = root.find("device_monitor_strips"); dms && dms->is_object()) {
        for (const auto& [did, arr] : dms->obj_val) {
            out.device_monitor_strips[did] = deserialize_mixer_channels(&arr);
        }
    }
    out.master_gain_db = float(root.get_number("master_gain_db", 0.0));
    out.master_mute = root.get_bool("master_mute", false);

    if (const auto* dsp = root.find("monitor_dsp"); dsp && dsp->is_object()) {
        out.monitor_dsp.hpf_enabled = dsp->get_bool("hpf_enabled", false);
        out.monitor_dsp.hpf_hz = float(dsp->get_number("hpf_hz", 80.0));
        out.monitor_dsp.eq_enabled = dsp->get_bool("eq_enabled", false);
        out.monitor_dsp.eq_low_db = float(dsp->get_number("eq_low_db", 0.0));
        out.monitor_dsp.eq_mid_hz = float(dsp->get_number("eq_mid_hz", 1200.0));
        out.monitor_dsp.eq_mid_db = float(dsp->get_number("eq_mid_db", 0.0));
        out.monitor_dsp.eq_high_db = float(dsp->get_number("eq_high_db", 0.0));
        out.monitor_dsp.comp_enabled = dsp->get_bool("comp_enabled", false);
        out.monitor_dsp.comp_thresh_db = float(dsp->get_number("comp_thresh_db", -18.0));
        out.monitor_dsp.comp_ratio = float(dsp->get_number("comp_ratio", 3.0));
        out.monitor_dsp.comp_attack_ms = float(dsp->get_number("comp_attack_ms", 5.0));
        out.monitor_dsp.comp_release_ms = float(dsp->get_number("comp_release_ms", 80.0));
        out.monitor_dsp.comp_makeup_db = float(dsp->get_number("comp_makeup_db", 0.0));
        out.monitor_dsp.reverb_enabled = dsp->get_bool("reverb_enabled", false);
        out.monitor_dsp.reverb_mix_pct = float(dsp->get_number("reverb_mix_pct", 15.0));
    }

    out.latency_presets.clear();
    if (const auto* presets = root.find("latency_presets"); presets && presets->is_array()) {
        for (const auto& po : presets->arr_val) {
            if (!po.is_object()) continue;
            LatencyPreset p;
            p.id = po.get_string("id");
            p.name = po.get_string("name");
            p.latency_ms = po.get_int("latency_ms", 12);
            p.mode = LatencyMode(po.get_int("mode", 0));
            p.wifi_redundancy = po.get_bool("wifi_redundancy", false);
            out.latency_presets.push_back(std::move(p));
        }
    }

    out.scenes.clear();
    if (const auto* scenes = root.find("scenes"); scenes && scenes->is_array()) {
        for (const auto& so : scenes->arr_val) {
            if (!so.is_object()) continue;
            RoutingScene sc;
            sc.id = so.get_string("id");
            sc.name = so.get_string("name");
            sc.description = so.get_string("description");
            sc.icon = so.get_string("icon");
            sc.midi_domain = so.get_bool("midi_domain", false);
            if (const auto* sr = so.find("routes"); sr && sr->is_array()) {
                for (const auto& r : sr->arr_val) {
                    if (r.is_object()) sc.routes.push_back(deserialize_route(r));
                }
            }
            out.scenes.push_back(std::move(sc));
        }
    }
    return true;
}

}  // namespace cls
