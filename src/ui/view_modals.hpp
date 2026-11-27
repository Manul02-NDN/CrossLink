#pragma once

#include <string>

#include "server/audio_server_engine.hpp"
#include "ui/studio_theme.hpp"

namespace cls::ui {

enum class ActiveTab : int {
    kDevices = 0,
    kRouting = 1,
    kMonitoring = 2
};

struct UiNavigationState {
    ActiveTab tab = ActiveTab::kDevices;
    bool mobile_preview_mode = false;
    int mobile_tab = 0;         // 0 = Мережа, 1 = Мікшер, 2 = Обробка, 3 = Якість

    int routing_view_mode = 0;  // 0 = Карта, 1 = Матриця
    int routing_media_mode = 0; // 0 = Аудіо, 1 = MIDI
    int mixer_bank = 0;         // 0..7 (8 channels per bank -> 64ch)

    bool show_monitor_dsp = false;
    bool show_protection_section = true;
    bool show_sync_section = true;
    bool show_server_offload_section = true;
    bool show_network_section = false;
    bool show_monitor_bus_section = false;
    bool show_grid_l2_section = false;
    bool show_system_section = false;

    // Effective viewport dimensions & responsive breakpoints (LANVID_FULL_SPEC §9.2)
    float eff_w = 1480.0f;
    float eff_h = 920.0f;
    bool bp_gt_1520 = false;
    bool bp_lt_1160 = false;
    bool bp_lt_920 = false;
    bool bp_lt_680 = false;
    bool bp_lt_540 = false;
    bool bp_short = false;

    std::string toast_text;
    double toast_until_time = 0.0;
    bool toast_is_error = false;

    std::string gpu_renderer_name = "SDL3";

    void show_toast(const std::string& msg, bool is_err = false, double duration_s = 3.2);
    void open_block_matrix(AudioServerEngine& engine, const std::string& block_id);
};

struct ModalRequests {
    bool open_connect_ip = false;
    bool open_add_local_device = false;
    bool open_add_hub = false;
    std::string edit_hub_id;

    bool open_edit_host = false;
    std::string edit_host_id;

    bool open_add_preset = false;
    bool open_save_scene = false;
    bool open_rename_scene = false;
    std::string rename_scene_id;

    bool open_help = false;
    bool open_clear_routes = false;
    bool open_monitor_clients = false;
    bool open_advanced_network = false;

    bool open_combined = false;
    std::string combined_host_id;
    std::string combined_edit_device_id;

    bool open_virtual = false;
    std::string virtual_host_id;
    std::string virtual_edit_device_id;

    bool open_send_device = false;
    std::string send_src_host_id;
    std::string send_src_device_id;  // empty => send entire host block

    bool open_rename_channel = false;
    int rename_channel_idx = -1;
};

// Renders all 11+ studio modal dialogs.
void render_modals(AudioServerEngine& engine, ModalRequests& req, UiNavigationState& nav,
                   const StudioPalette& pal, const StudioFonts& fonts, float s);

}  // namespace cls::ui
