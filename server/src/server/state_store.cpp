#include "server/state_store.hpp"

#include <fstream>
#include <sstream>

#include "server/json_util.hpp"

namespace cls {

bool save_persisted_state(const std::filesystem::path& path, const PersistedState& st) {
    JsonValue root = JsonValue::make_object();
    root["version"] = JsonValue::make_number(3);

    JsonValue s = JsonValue::make_object();
    s["transport"] = JsonValue::make_number(int(st.settings.transport));
    s["primary_nic_ip"] = JsonValue::make_string(st.settings.primary_nic_ip);
    s["secondary_nic_ip"] = JsonValue::make_string(st.settings.secondary_nic_ip);
    s["aoip_rx_port"] = JsonValue::make_number(st.settings.aoip_rx_port);
    s["aoip_tx_port"] = JsonValue::make_number(st.settings.aoip_tx_port);
    s["discovery_port"] = JsonValue::make_number(st.settings.discovery_port);
    s["mtu"] = JsonValue::make_number(st.settings.mtu);

    s["grid_adapter_name"] = JsonValue::make_string(st.settings.grid_adapter_name);
    s["grid_vlan_enabled"] = JsonValue::make_bool(st.settings.grid_vlan_enabled);
    s["grid_vlan_id"] = JsonValue::make_number(st.settings.grid_vlan_id);
    s["grid_pcp"] = JsonValue::make_number(st.settings.grid_pcp);
    s["grid_clock_master"] = JsonValue::make_bool(st.settings.grid_clock_master);
    s["grid_clock_priority"] = JsonValue::make_number(st.settings.grid_clock_priority);

    s["codec"] = JsonValue::make_number(int(st.settings.codec));
    s["sample_rate"] = JsonValue::make_number(st.settings.sample_rate);
    s["bitrate_kbps_per_ch"] = JsonValue::make_number(st.settings.bitrate_kbps_per_ch);
    s["io_buffer_frames"] = JsonValue::make_number(st.settings.io_buffer_frames);
    s["simd_enabled"] = JsonValue::make_bool(st.settings.simd_enabled);

    s["latency_mode"] = JsonValue::make_number(int(st.settings.latency_mode));
    s["buffer_latency_ms"] = JsonValue::make_number(st.settings.buffer_latency_ms);
    s["wifi_redundancy"] = JsonValue::make_bool(st.settings.wifi_redundancy);
    s["wifi_stagger_us"] = JsonValue::make_number(st.settings.wifi_stagger_us);
    s["atomic_frame_lock"] = JsonValue::make_bool(st.settings.atomic_frame_lock);
    s["underrun_prefill"] = JsonValue::make_bool(st.settings.underrun_prefill);
    s["underrun_prefill_pct"] = JsonValue::make_number(st.settings.underrun_prefill_pct);
    s["clock_sync_mode"] = JsonValue::make_number(int(st.settings.clock_sync_mode));

    s["control_sync_enabled"] = JsonValue::make_bool(st.settings.control_sync_enabled);
    s["auto_connect_controller"] = JsonValue::make_bool(st.settings.auto_connect_controller);
    s["manual_controller_ip"] = JsonValue::make_string(st.settings.manual_controller_ip);
    s["manual_controller_port"] = JsonValue::make_number(st.settings.manual_controller_port);
    root["settings"] = std::move(s);

    JsonValue ui = JsonValue::make_object();
    ui["zoom_pct"] = JsonValue::make_number(st.ui.zoom_pct);
    ui["dark_theme"] = JsonValue::make_bool(st.ui.dark_theme);
    root["ui"] = std::move(ui);

    JsonValue devs = JsonValue::make_array();
    for (const auto& uid : st.enabled_device_uids) {
        devs.push_back(JsonValue::make_string(uid));
    }
    root["enabled_device_uids"] = std::move(devs);
    root["has_saved_device_selection"] = JsonValue::make_bool(st.has_saved_device_selection);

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
    if (root.get_int("version", 0) < 3) return false;

    if (const auto* s = root.find("settings"); s && s->is_object()) {
        out.settings.transport = TransportMode(s->get_int("transport", 0));
        out.settings.primary_nic_ip = s->get_string("primary_nic_ip");
        out.settings.secondary_nic_ip = s->get_string("secondary_nic_ip");
        out.settings.aoip_rx_port = uint16_t(s->get_int("aoip_rx_port", 5004));
        out.settings.aoip_tx_port = uint16_t(s->get_int("aoip_tx_port", 5005));
        out.settings.discovery_port = uint16_t(s->get_int("discovery_port", 5021));
        out.settings.mtu = s->get_int("mtu", 1400);

        out.settings.grid_adapter_name = s->get_string("grid_adapter_name");
        out.settings.grid_vlan_enabled = s->get_bool("grid_vlan_enabled", false);
        out.settings.grid_vlan_id = s->get_int("grid_vlan_id", 0);
        out.settings.grid_pcp = s->get_int("grid_pcp", 6);
        out.settings.grid_clock_master = s->get_bool("grid_clock_master", false);
        out.settings.grid_clock_priority = s->get_int("grid_clock_priority", 128);

        out.settings.codec = AudioCodecMode(s->get_int("codec", int(AudioCodecMode::kPcm24)));
        out.settings.sample_rate = s->get_int("sample_rate", 48000);
        out.settings.bitrate_kbps_per_ch = s->get_int("bitrate_kbps_per_ch", 192);
        out.settings.io_buffer_frames = s->get_int("io_buffer_frames", 256);
        out.settings.simd_enabled = s->get_bool("simd_enabled", true);

        out.settings.latency_mode = LatencyMode(s->get_int("latency_mode", 0));
        out.settings.buffer_latency_ms = s->get_int("buffer_latency_ms", 12);
        out.settings.wifi_redundancy = s->get_bool("wifi_redundancy", false);
        out.settings.wifi_stagger_us = uint32_t(s->get_int("wifi_stagger_us", 1500));
        out.settings.atomic_frame_lock = s->get_bool("atomic_frame_lock", false);
        out.settings.underrun_prefill = s->get_bool("underrun_prefill", true);
        out.settings.underrun_prefill_pct = s->get_int("underrun_prefill_pct", 75);
        out.settings.clock_sync_mode = ClockSyncMode(s->get_int("clock_sync_mode", 0));

        out.settings.control_sync_enabled = s->get_bool("control_sync_enabled", true);
        out.settings.auto_connect_controller = s->get_bool("auto_connect_controller", true);
        out.settings.manual_controller_ip = s->get_string("manual_controller_ip");
        out.settings.manual_controller_port = uint16_t(s->get_int("manual_controller_port", 5005));
    }

    if (const auto* ui = root.find("ui"); ui && ui->is_object()) {
        out.ui.zoom_pct = float(ui->get_number("zoom_pct", 100.0));
        out.ui.dark_theme = ui->get_bool("dark_theme", true);
    }

    out.enabled_device_uids.clear();
    if (const auto* devs = root.find("enabled_device_uids"); devs && devs->is_array()) {
        for (const auto& d : devs->arr_val) {
            if (d.type == JsonValue::Type::kString) out.enabled_device_uids.push_back(d.str_val);
        }
    }
    out.has_saved_device_selection = root.get_bool("has_saved_device_selection", false);
    return true;
}

}  // namespace cls
