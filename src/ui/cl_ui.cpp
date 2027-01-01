#include "cl_ui.hpp"
#include "cl_matrix_canvas.hpp"

#include "cl_audio_io.hpp"
#include "cl_net_util.hpp"
#include "cl_preset.hpp"
#include "crosslink/cl_virtual_shm.h"
#include "lanvid/lv_diag_flight_recorder.h"
#include <lanvid/fs_utf8.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

#if defined(_WIN32)
#include <windows.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#endif

namespace crosslink::ui {

namespace {

constexpr Color hex(uint32_t rgb, float a = 1.0f) noexcept {
    return {
        static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
        static_cast<float>((rgb >> 8)  & 0xFFu) / 255.0f,
        static_cast<float>( rgb        & 0xFFu) / 255.0f,
        a
    };
}

std::string fmt(const char *f, double v) {
    char b[64];
    std::snprintf(b, sizeof(b), f, v);
    return b;
}

std::vector<std::string> list_presets() {
    std::vector<std::string> v;
    const std::string d = preset_dir();
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(lanvid::fs::utf8_to_path(d), ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::string ext = lanvid::fs::path_to_utf8(entry.path().extension());
        for (char &ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (ext == ".clscene" || ext == ".clnk" || ext == ".json") {
            v.push_back(lanvid::fs::path_to_utf8(entry.path().filename()));
        }
    }
    std::sort(v.begin(), v.end());
    return v;
}

Color meter_color(int16_t db10, const ThemePalette &p) {
    if (db10 >= -10) return p.red;
    if (db10 >= -120) return p.amber;
    return p.green;
}

} /* namespace */

ThemePalette dark_studio_palette() noexcept {
    return ThemePalette{
        hex(0x141416), hex(0x19191C), hex(0x1E1E22), hex(0x27272C), hex(0x121215),
        hex(0x222226), hex(0x36363C), hex(0x2B2B31), hex(0x232328),
        hex(0xF2F2F7), hex(0xA4A4AC), hex(0x6E6E78),
        hex(0xF2F2F5), hex(0xFFFFFF), hex(0x141416),
        hex(0x232328), hex(0x2F2F36), hex(0x36363E),
        hex(0x5288F2), hex(0x1D2B42), hex(0x88B2FF),
        hex(0x4CD964), hex(0x182E1E),
        hex(0xE89F38), hex(0x362815),
        hex(0xEF4F52), hex(0x381E20),
        hex(0x9E6CF5), hex(0x2A203E)
    };
}

ThemePalette light_studio_palette() noexcept {
    return ThemePalette{
        hex(0xF3F3F6), hex(0xFAFAFC), hex(0xFFFFFF), hex(0xF7F7FA), hex(0xEFEFF4),
        hex(0xE6E6EC), hex(0xFFFFFF), hex(0xDCDCE2), hex(0xE8E8EE),
        hex(0x1C1C1E), hex(0x525258), hex(0x84848C),
        hex(0x1C1C1E), hex(0x2F2F34), hex(0xFFFFFF),
        hex(0xE8E8EE), hex(0xDDDDE5), hex(0xCBCBD4),
        hex(0x3478F6), hex(0xE5EFFD), hex(0x2362D6),
        hex(0x2AA844), hex(0xE2F6E7),
        hex(0xC97D16), hex(0xFDF0DC),
        hex(0xDF3F3B), hex(0xFDE6E6),
        hex(0x8647E5), hex(0xEFE7FC)
    };
}

StudioUi::StudioUi(Engine &e) : e_(e), matrix_pro_(std::make_unique<ClMatrixCanvas>()) {
    matrix_pro_->set_show_toolbar(false);
    matrix_pro_->set_lan_fabric_mode(true);
    matrix_pro_->set_demo_mode(false);
    routing_fabric_scope_ = true;
    demo_mode_ = false;
    cfg_ = e_.config();
    if (cfg_.source == AudioSource::TestGenerator) {
        cfg_.source = AudioSource::VirtualDriver;
        e_.set_config(cfg_);
    }
    peer_text_ = cfg_.peer_ip.empty() ? std::string() : cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
    simple_ip_text_ = cfg_.peer_ip;
    name_text_ = cfg_.node_name;
    refresh_lists();
    refresh_physical_outputs();
    if (cfg_.listen_port != 50298u) {
        load_simple_air_prefs();
    }
    layout(raw_w_, raw_h_);
}

StudioUi::~StudioUi() = default;

void StudioUi::refresh_physical_outputs() {
    phys_outputs_ = AudioIo::list_physical_outputs();
    if (phys_outputs_.empty()) {
        phys_outputs_.push_back(PhysicalOutputOption{ "Системний вихід за замовчуванням", "wasapi-shared", "", true });
    }
    /* Match current cfg_.physical_device / physical_backend if already chosen */
    size_t matched = 0u;
    for (size_t i = 0u; i < phys_outputs_.size(); ++i) {
        if (phys_outputs_[i].device == cfg_.physical_device &&
            (cfg_.physical_backend.empty() || phys_outputs_[i].backend == cfg_.physical_backend)) {
            matched = i;
            break;
        }
    }
    simple_phys_idx_ = matched;
}

void StudioUi::load_simple_air_prefs() {
    const std::string dir = lanvid::fs::user_appdata_dir("LanVid/CrossLink");
    auto f = lanvid::fs::open_ifstream_utf8(dir + "/simple_air.cfg", std::ios::binary);
    if (!f) return;
    std::string line;
    std::string want_dev, want_be, want_ip;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1u);
        if (k == "physical_device") want_dev = v;
        else if (k == "physical_backend") want_be = v;
        else if (k == "daw_return_ch_l") simple_ret_l_ = static_cast<uint16_t>(std::clamp(std::atoi(v.c_str()), 0, 255));
        else if (k == "daw_return_ch_r") simple_ret_r_ = static_cast<uint16_t>(std::clamp(std::atoi(v.c_str()), 0, 255));
        else if (k == "last_server_ip") want_ip = v;
    }
    for (size_t i = 0u; i < phys_outputs_.size(); ++i) {
        if (phys_outputs_[i].device == want_dev && (want_be.empty() || phys_outputs_[i].backend == want_be)) {
            simple_phys_idx_ = i;
            cfg_.physical_device  = phys_outputs_[i].device;
            cfg_.physical_backend = phys_outputs_[i].backend;
            break;
        }
    }
    cfg_.daw_return_ch_l = simple_ret_l_;
    cfg_.daw_return_ch_r = simple_ret_r_;
    if (!want_ip.empty() && cfg_.peer_ip.empty()) {
        simple_ip_text_ = want_ip;
        cfg_.peer_ip = want_ip;
        peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
    }
    e_.set_config(cfg_);
    e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
}

void StudioUi::save_simple_air_prefs() const {
    if (cfg_.listen_port == 50298u) return; /* Do not touch user prefs from unit tests */
    const std::string dir = lanvid::fs::user_appdata_dir("LanVid/CrossLink");
    auto f = lanvid::fs::open_ofstream_utf8(dir + "/simple_air.cfg", std::ios::binary | std::ios::trunc);
    if (!f) return;
    const std::string dev = (simple_phys_idx_ < phys_outputs_.size()) ? phys_outputs_[simple_phys_idx_].device : cfg_.physical_device;
    const std::string be  = (simple_phys_idx_ < phys_outputs_.size()) ? phys_outputs_[simple_phys_idx_].backend : cfg_.physical_backend;
    f << "physical_device=" << dev << "\n";
    f << "physical_backend=" << be << "\n";
    f << "daw_return_ch_l=" << simple_ret_l_ << "\n";
    f << "daw_return_ch_r=" << simple_ret_r_ << "\n";
    f << "last_server_ip=" << cfg_.peer_ip << "\n";
}

void StudioUi::start_simple_on_air() {
    /* Stop any competing local MultiDeviceRack slots or background headless crosslink_node.exe
       so only this CrossLinkStudio.exe owns UDP :50210, CrossLink_Virtual_System, and physical DAC! */
    for (uint8_t s = 0u; s < kMaxLocalSlots; ++s) {
        e_.rack().detach_slot(s);
    }
#if defined(_WIN32)
    if (cfg_.listen_port == 50210u) {
        const DWORD self_pid = GetCurrentProcessId();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (pe.th32ProcessID != self_pid && _wcsicmp(pe.szExeFile, L"crosslink_node.exe") == 0) {
                        if (HANDLE hp = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID)) {
                            (void)TerminateProcess(hp, 0u);
                            (void)WaitForSingleObject(hp, 250u);
                            CloseHandle(hp);
                        }
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }
#endif

    /* Auto-pick discovered ChronoOS server if peer_ip is empty */
    if (cfg_.peer_ip.empty() || simple_auto_server_) {
        peers_ = e_.peers();
        const PeerInfo *best = nullptr;
        for (const auto &p : peers_) {
            if (p.on_air_streaming) { best = &p; break; }
            if (!best && (p.mode == 2u || p.channels >= 8u)) best = &p;
        }
        if (best != nullptr && cfg_.listen_port != 50298u) {
            cfg_.peer_ip   = best->ip;
            cfg_.peer_port = best->port != 0u ? best->port : 50210u;
            simple_ip_text_ = cfg_.peer_ip;
            peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
        }
    }
    if (!simple_ip_text_.empty() && cfg_.peer_ip.empty()) {
        cfg_.peer_ip = simple_ip_text_;
    }
    if (simple_phys_idx_ < phys_outputs_.size()) {
        cfg_.physical_device  = phys_outputs_[simple_phys_idx_].device;
        cfg_.physical_backend = phys_outputs_[simple_phys_idx_].backend;
    }
    cfg_.simple_on_air          = true;
    cfg_.mode                   = Mode::RX;
    cfg_.channels               = 256u;
    cfg_.quality                = Quality::L0;
    cfg_.fec                    = Fec::Raid6;
    cfg_.buffer                 = BufferMode::Locked;
    cfg_.buffer_ms              = 16.0; /* Smooth 16 ms LAN jitter cushion with PI-PLL + PolyphaseAsrc */
    cfg_.asrc                   = AsrcMode::AutoPll;
    cfg_.sink                   = (cfg_.listen_port == 50298u) ? AudioSink::None : AudioSink::VirtualDriver;
    cfg_.shm_name.clear();
    cfg_.direct_stagebox        = true;
    cfg_.cspl2_sync             = true;
    cfg_.enable_daw_direct_slot = true;
    cfg_.enable_broadcast_tap   = true;
    cfg_.daw_return_ch_l        = simple_ret_l_;
    cfg_.daw_return_ch_r        = simple_ret_r_;
    cfg_.direct_server_preview  = simple_direct_preview_;

    /* Guarantee 1:1 clean RX patch map 0..255 into DAW inputs */
    PatchMap id_rx{};
    for (uint32_t d = 0u; d < kPatchCh; ++d) id_rx.src[d] = static_cast<int16_t>(d);
    e_.rx_patch().load(id_rx);

    save_simple_air_prefs();
    if (!e_.start(cfg_)) {
        say(std::string(tr("Помилка запуску: ", "Start failed: ")) + e_.status().message);
    } else {
        e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
        say(tr("Простий Ефір запущено (256 кан. у DAW + Майстер на звукову карту)",
               "Simple On-Air active (256 ch to DAW + Master return to soundcard)"));
    }
    ++ui_op_epoch_;
}

void StudioUi::refresh_lists() {
    peers_ = e_.peers();
    nics_.clear();
    for (const auto &n : list_nics()) nics_.push_back(n.ip);
    presets_ = list_presets();
    devices_ = AudioIo::list_devices();
    if (devices_.empty()) devices_.push_back("System default");
    midi_ins_ = LanMidiBridge::list_inputs();
    midi_outs_ = LanMidiBridge::list_outputs();
}

void StudioUi::say(const std::string &s) {
    toast_ = s;
    toast_ticks_ = 240;
}

void StudioUi::apply() {
    e_.set_config(cfg_);
    cfg_ = e_.config();
}

void StudioUi::set_system_light(bool light) {
    system_light_ = light;
    ++ui_op_epoch_;
}

void StudioUi::set_theme_mode(ThemeMode m) {
    theme_mode_ = m;
    ++ui_op_epoch_;
}

bool StudioUi::is_light_active() const noexcept {
    if (theme_mode_ == ThemeMode::Light) return true;
    if (theme_mode_ == ThemeMode::Dark) return false;
    return system_light_;
}

void StudioUi::set_ui_scale(float s) {
    ui_scale_ = std::clamp(s, 0.75f, 1.50f);
    layout(raw_w_, raw_h_);
    ++ui_op_epoch_;
}

void StudioUi::set_lang(UiLang l) {
    lang_ = l;
    build();
    ++ui_op_epoch_;
}

void StudioUi::add(const std::string &id, const std::string &label, Kind k, int zone, Rect r,
                   std::function<void()> act, std::function<bool()> active,
                   std::function<bool()> enabled, float radius) {
    Control c;
    c.id = id;
    c.label = label;
    c.kind = k;
    c.zone = zone;
    c.radius = radius;
    c.rect = r;
    c.action = std::move(act);
    c.active = std::move(active);
    c.enabled = std::move(enabled);
    controls_.push_back(std::move(c));
}

void StudioUi::open_dropdown(const std::string &owner_id, Rect anchor, std::vector<std::string> items,
                             int selected, std::function<void(int)> on_select) {
    if (popup_.open && popup_.owner_id == owner_id) { close_dropdown(); return; }
    popup_.open = true;
    popup_.owner_id = owner_id;
    popup_.items = std::move(items);
    popup_.selected_index = std::clamp(selected, 0, std::max(0, static_cast<int>(popup_.items.size()) - 1));
    const int max_sc = std::max(0, static_cast<int>(popup_.items.size()) - DropdownPopup::kMaxVisible);
    popup_.scroll_offset = std::clamp(popup_.selected_index - DropdownPopup::kMaxVisible / 2, 0, max_sc);
    const float ih = anchor.h > 10.f ? anchor.h : 26.f;
    const int vis = std::min<int>(static_cast<int>(popup_.items.size()), DropdownPopup::kMaxVisible);
    const float box_h = ih * static_cast<float>(vis) + 8.f;
    if (anchor.y + box_h > h_ - 38.f) {
        anchor.y = std::max(56.f, h_ - 38.f - box_h);
    }
    if (anchor.x + anchor.w > w_ - 10.f) {
        anchor.x = std::max(10.f, w_ - 10.f - anchor.w);
    }
    popup_.anchor = anchor;
    popup_.on_select = std::move(on_select);
    ++ui_op_epoch_;
}

void StudioUi::close_dropdown() {
    if (!popup_.open) return;
    popup_.open = false;
    popup_.owner_id.clear();
    popup_.items.clear();
    popup_.on_select = nullptr;
    ++ui_op_epoch_;
}

void StudioUi::layout(float w, float h) {
    raw_w_ = w;
    raw_h_ = h;
    w_ = std::max(w / ui_scale_, 1120.f);
    h_ = std::max(h / ui_scale_, 720.f);
    build();
}

void StudioUi::build() {
    controls_.clear();
    build_topbar();
    switch (tab_) {
    case StudioTab::SimpleAir: build_tab_simple(); break;
    case StudioTab::Routing:   build_tab_routing(); break;
    case StudioTab::Devices:   build_tab_devices(); break;
    case StudioTab::Server:    build_tab_server(); break;
    case StudioTab::Transport: build_tab_transport(); break;
    }
}

/* ============================ TOPBAR (54px) ============================ */
void StudioUi::build_topbar() {
    const float y = 11.f, h = 30.f;

    /* Centered 5-tab segmented pill: ⚡ Простий Ефір | Маршрути | Пристрої | Сервер | Мережа */
    const float tab_gap = 2.f;
    const float tx0 = 154.f;
    const float tab_ws[5] = { 122.f, 60.f, 58.f, 52.f, 54.f };
    const char *ua_tabs[5] = { "⚡ Простий Ефір", "Маршрути", "Пристрої", "Сервер", "Мережа" };
    const char *en_tabs[5] = { "⚡ Simple Air", "Routing", "Devices", "Server", "Network" };
    const char *tab_ids[5] = { "tab.simple", "tab.routing", "tab.devices", "tab.server", "tab.transport" };
    float cur_tx = tx0;
    for (int i = 0; i < 5; ++i) {
        add(tab_ids[i], tr(ua_tabs[i], en_tabs[i]), Kind::Segment, 1,
            { cur_tx, y + 1.f, tab_ws[i], h - 2.f },
            [this, i]() { close_dropdown(); tab_ = static_cast<StudioTab>(i); build(); ++ui_op_epoch_; },
            [this, i]() { return tab_ == static_cast<StudioTab>(i); }, nullptr, 7.0f);
        cur_tx += tab_ws[i] + tab_gap;
    }
    topbar_tabs_w_ = (cur_tx - tab_gap) - tx0;

    /* Visible Scene / File Menu dropdown right next to tabs */
    const float sc_x = cur_tx + 4.f;
    const float sc_w = 62.f;
    add("topbar.scene", tr("Сцена", "Scene"), Kind::Dropdown, 1, { sc_x, y, sc_w, h }, [this, sc_x, y, h]() {
        std::vector<std::string> items{
            tr("Нова / Очистити матрицю (Ctrl+N)", "New / Clear Matrix (Ctrl+N)"),
            tr("Відкрити сцену… (Ctrl+O)", "Open Scene… (Ctrl+O)"),
            tr("Зберегти сцену (Ctrl+S)", "Save Scene (Ctrl+S)"),
            tr("Зберегти сцену як… (Ctrl+Shift+S)", "Save Scene As… (Ctrl+Shift+S)"),
            tr("Відкрити папку сцен у Провіднику", "Open Scenes Folder in Explorer")
        };
        open_dropdown("topbar.scene", { sc_x, y + h + 4.f, 260.f, 28.f }, items, 0, [this](int idx) {
            if (idx == 0) action_scene_new();
            else if (idx == 1) action_scene_open();
            else if (idx == 2) action_scene_save(false);
            else if (idx == 3) action_scene_save(true);
            else if (idx == 4) {
                const std::string dir = lanvid::fs::user_documents_dir("CrossLink/Scenes");
                if (open_explorer_) open_explorer_(dir);
                say(std::string(tr("Папка сцен: ", "Scenes folder: ")) + dir);
            }
        });
    }, nullptr, nullptr, 7.0f);
    topbar_scene_end_x_ = sc_x + sc_w + 6.f;

    /* Right utilities: Вихід ПК | M | Вікно | Блок. макет | - + | Авто | UA | Upd | СТАРТ/СТОП */
    float rx = w_ - 12.f;
    const float cta_w = 74.f; rx -= cta_w;
    add("session.startstop", e_.running() ? tr("СТОП", "STOP") : tr("СТАРТ", "START"), Kind::Cta, 1, { rx, y, cta_w, h }, [this]() {
        if (e_.running()) { e_.stop(); say(tr("Зупинено", "Stopped")); }
        else {
            cfg_ = e_.config();
            if (!e_.start(cfg_)) say(std::string("Start failed: ") + e_.status().message);
            else say(tr("Запущено", "Started"));
        }
    }, [this]() { return e_.running(); });

    rx -= 4.f + 38.f;
    add("suite.update.check", "Upd", Kind::Button, 1, { rx, y, 38.f, h }, [this]() {
        const auto st = suite_upd_.status();
        ++ui_op_epoch_;
        if (e_.server().session().on_air_locked) say(tr("Режим ефіру ON AIR: оновлення на паузі", "Quiet Show Mode: paused while ON AIR"));
        else if (st.update_available) say("Suite v" + st.latest_version + " (Ed25519 OK)");
        else say("Suite v" + st.current_version + " OK");
    });

    rx -= 4.f + 28.f;
    add("ui.lang.toggle", lang_ == UiLang::UA ? "UA" : "EN", Kind::Button, 1, { rx, y, 28.f, h }, [this]() {
        set_lang(lang_ == UiLang::UA ? UiLang::EN : UiLang::UA);
        say(lang_ == UiLang::UA ? "Мова: Українська" : "Language: English");
    });

    rx -= 4.f + 42.f;
    const char *th_lbl = theme_mode_ == ThemeMode::Auto ? tr("Авто", "Auto") : (theme_mode_ == ThemeMode::Light ? tr("Світл", "Light") : tr("Темн", "Dark"));
    add("ui.theme.cycle", th_lbl, Kind::Button, 1, { rx, y, 42.f, h }, [this]() {
        theme_mode_ = static_cast<ThemeMode>((static_cast<int>(theme_mode_) + 1) % 3);
        build();
        ++ui_op_epoch_;
        say(theme_mode_ == ThemeMode::Auto ? tr("Тема: Системна", "Theme: Auto") : (theme_mode_ == ThemeMode::Light ? tr("Тема: Світла", "Theme: Light") : tr("Тема: Темна", "Theme: Dark")));
    });

    rx -= 4.f + 22.f;
    add("ui.scale.plus", "+", Kind::Button, 1, { rx, y, 22.f, h }, [this]() { set_ui_scale(ui_scale_ + 0.125f); });
    rx -= 2.f + 22.f;
    add("ui.scale.minus", "-", Kind::Button, 1, { rx, y, 22.f, h }, [this]() { set_ui_scale(ui_scale_ - 0.125f); });

    rx -= 4.f + 78.f;
    add("ui.layout.lock", layout_locked_ ? tr("Блок.", "Locked") : tr("Блок. макет", "Lock UI"), Kind::Toggle, 1, { rx, y, 78.f, h }, [this]() {
        layout_locked_ = !layout_locked_;
        ++ui_op_epoch_;
        say(layout_locked_ ? tr("Макет заблоковано від випадкового зсуву", "UI Layout Locked")
                           : tr("Макет розблоковано (можна тягнути кордони)", "UI Layout Unlocked"));
    }, [this]() { return layout_locked_; });
    controls_.back().icon = layout_locked_ ? Icon::Lock : Icon::Unlock;

    rx -= 4.f + 64.f;
    add("ui.monitor.detach", tr("Вікно", "Window"), Kind::Button, 1, { rx, y, 64.f, h }, [this]() {
        ++ui_op_epoch_;
        if (on_detach_window_) {
            on_detach_window_(tab_);
            say(tr("Відкрито окреме вікно для іншого монітора", "Opened detached window for another monitor"));
        } else {
            say(tr("Мультимоніторне вікно готове", "Multi-monitor window ready"));
        }
    });
    controls_.back().icon = Icon::Detach;

    /* Monitor Output Dropdown + Mute neatly placed in Topbar left of utility buttons */
    rx -= 5.f + 26.f;
    add("topbar.mon_mute", "M", Kind::Toggle, 1, { rx, y, 26.f, h }, [this]() {
        mon_muted_ = !mon_muted_;
        e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
        ++ui_op_epoch_;
        say(mon_muted_ ? tr("Монітор вимкнено", "Monitor muted") : tr("Монітор увімкнено", "Monitor active"));
    }, [this]() { return mon_muted_; });

    const float out_w = 104.f;
    rx -= 3.f + out_w;
    topbar_right_start_x_ = rx;
    add("topbar.primary_out", tr("Вихід ПК", "PC Output"), Kind::Dropdown, 1, { rx, y, out_w, h }, [this, rx, y, h]() {
        if (devices_.empty()) devices_ = AudioIo::list_devices();
        if (devices_.empty()) devices_.push_back("System default");
        open_dropdown("topbar.primary_out", { rx, y + h + 4.f, 220.f, 28.f }, devices_,
                      static_cast<int>(primary_out_idx_), [this](int idx) {
            primary_out_idx_ = static_cast<size_t>(idx);
            const std::string dev = devices_[primary_out_idx_];
            if (tab_ == StudioTab::SimpleAir || (e_.running() && e_.config().simple_on_air)) {
                for (size_t i = 0u; i < phys_outputs_.size(); ++i) {
                    if (phys_outputs_[i].device == dev) { simple_phys_idx_ = i; break; }
                }
                cfg_.physical_device = dev;
                apply();
                save_simple_air_prefs();
            } else {
                std::string err;
                (void)e_.rack().set_primary_output(dev, cfg_.physical_backend, 2u, cfg_.sample_rate, err);
                e_.rack().patchbay().set_monitor_pair(kDevIdLanTrunk, 0u, 1u, e_.rack().primary_output_slot());
            }
            ++ui_op_epoch_;
            say(std::string(tr("Вихід звуку: ", "Primary Output: ")) + dev);
        });
    });
}

/* ============================ TAB 1: ROUTING (VB-GRID) ============================ */
void StudioUi::build_tab_routing() {
    const float pad = 14.f;
    /* Row 1: Rich Spacious Device Slots Card (y = 60, h = 88) with drag-to-reorder */
    const float card_y = 60.f;
    const float rack_y = card_y + 30.f, rack_h = 52.f;
    static const char *kSlotNames[6] = { "Карта 1", "Система", "ASIO 256", "DAW", "OBS Tap", "Сцена" };
    static const uint8_t kSlotDevIds[6] = { 3u, 4u, 0u, 1u, 2u, kDevIdLanTrunk };
    const float clk_w = 146.f;
    const float clk_x = w_ - pad - clk_w - 8.f;
    add("vb.clock.master", tr("★ Годинник: Авто", "★ Clock: Auto"), Kind::Dropdown, 2, { clk_x, card_y + 4.f, clk_w, 20.f }, [this, clk_x, card_y]() {
        std::vector<std::string> opts{
            tr("Авто / Основний вихід", "Auto / Primary"),
            "ASIO1 (HW)", "WDM1 (WASAPI)", "LAN PI-PLL (Xeon)",
            tr("Внутрішній клок", "Internal Steady")
        };
        int cur = 0;
        const uint8_t m = e_.rack().master_clock_slot();
        if (m == 0u) cur = 1;
        else if (m == 1u) cur = 2;
        else if (m == kDevIdLanTrunk) cur = 3;
        else if (m == 254u) cur = 4;
        open_dropdown("vb.clock.master", { clk_x - 24.f, card_y + 28.f, 170.f, 26.f }, opts, cur, [this, opts](int idx) {
            uint8_t sel = 255u;
            if (idx == 1) sel = 0u;
            else if (idx == 2) sel = 1u;
            else if (idx == 3) sel = kDevIdLanTrunk;
            else if (idx == 4) sel = 254u;
            e_.rack().set_master_clock_slot(sel);
            build();
            ++ui_op_epoch_;
            say("Master Clock: " + opts[static_cast<size_t>(idx)]);
        });
    }, nullptr, nullptr, 5.0f);

    const float rack_avail = w_ - pad * 2.f - 20.f;
    const float slot_gap = 10.f;
    const float slot_w = std::floor((rack_avail - 5.f * slot_gap) / 6.f);
    for (int pos = 0; pos < 6; ++pos) {
        const int i = slot_order_[pos];
        (void)kSlotDevIds[i];
        add("vb.slot." + std::to_string(i), "", Kind::Toggle, 2,
            { pad + 10.f + static_cast<float>(pos) * (slot_w + slot_gap), rack_y, slot_w, rack_h },
            [this, i]() {
                slot_collapsed_[i] = !slot_collapsed_[i];
                build();
                ++ui_op_epoch_;
                say(std::string(kSlotNames[i]) + (slot_collapsed_[i] ? tr(" згорнуто", " collapsed") : tr(" розгорнуто", " expanded")));
            },
            [this, i]() { return !slot_collapsed_[i]; }, nullptr, 8.0f);
    }

    /* Row 2: Matrix Toolbar (y = 156, h = 26) — clean UA/EN labels */
    const float top = 156.f, bh = 26.f;
    float x = pad;
    add("route.scope.local", tr("Цей ПК", "This PC"), Kind::Segment, 2, { x, top, 62.f, bh },
        [this]() { routing_fabric_scope_ = false; if (matrix_pro_) matrix_pro_->set_lan_fabric_mode(false); ++ui_op_epoch_; }, [this]() { return !routing_fabric_scope_; });
    x += 65.f;
    add("route.scope.fabric", tr("LAN", "LAN"), Kind::Segment, 2, { x, top, 46.f, bh },
        [this]() { routing_fabric_scope_ = true; if (matrix_pro_) matrix_pro_->set_lan_fabric_mode(true); ++ui_op_epoch_; }, [this]() { return routing_fabric_scope_; });
    x += 51.f;

    add("vb.mode.grid", "Matrix Pro", Kind::Segment, 2, { x, top, 68.f, bh },
        [this]() { vb_grid_mode_ = true; build(); ++ui_op_epoch_; }, [this]() { return vb_grid_mode_; });
    x += 71.f;
    add("vb.mode.pair", tr("Блоки", "Blocks"), Kind::Segment, 2, { x, top, 48.f, bh },
        [this]() { vb_grid_mode_ = false; build(); ++ui_op_epoch_; }, [this]() { return !vb_grid_mode_; });
    x += 52.f;

    add("vb.expand_all", tr("Розгорнути", "Expand All"), Kind::Button, 2, { x, top, 76.f, bh }, [this]() {
        for (int i = 0; i < 6; ++i) slot_collapsed_[i] = false;
        if (matrix_pro_) matrix_pro_->press("clmx.expand");
        build(); ++ui_op_epoch_; say(tr("Усі групи розгорнуто", "All slot groups expanded"));
    });
    x += 79.f;
    add("vb.collapse_all", tr("Згорнути", "Collapse All"), Kind::Button, 2, { x, top, 66.f, bh }, [this]() {
        for (int i = 0; i < 6; ++i) slot_collapsed_[i] = true;
        if (matrix_pro_) matrix_pro_->press("clmx.collapse");
        build(); ++ui_op_epoch_; say(tr("Усі групи згорнуто", "All slot groups collapsed"));
    });
    x += 70.f;

    /* Quick Matrix Snapshots A / B / C / D + Save */
    static const char *kScNames[4] = { "A", "B", "C", "D" };
    for (int s = 0; s < 4; ++s) {
        add("vb.scene." + std::to_string(s), kScNames[s], Kind::Toggle, 2, { x, top, 24.f, bh }, [this, s]() {
            if (quick_scene_save_armed_) {
                e_.rack().patchbay().save_quick_scene(static_cast<uint8_t>(s));
                quick_scene_save_armed_ = false;
                active_quick_scene_ = s;
                say(std::string(tr("Сцену збережено: ", "Saved Quick Scene ")) + kScNames[s]);
            } else {
                if (e_.rack().patchbay().recall_quick_scene(static_cast<uint8_t>(s))) {
                    active_quick_scene_ = s;
                    say(std::string(tr("Сцена матриці: ", "Recalled Scene ")) + kScNames[s]);
                } else {
                    e_.rack().patchbay().save_quick_scene(static_cast<uint8_t>(s));
                    active_quick_scene_ = s;
                    say(std::string(tr("Збережено сцену ", "Saved empty scene ")) + kScNames[s]);
                }
            }
            ++ui_op_epoch_;
        }, [this, s]() { return active_quick_scene_ == s; }, nullptr, 6.0f);
        x += 26.f;
    }
    add("vb.scene.save", tr("Зберегти", "Save"), Kind::Toggle, 2, { x + 1.f, top, 78.f, bh }, [this]() {
        quick_scene_save_armed_ = !quick_scene_save_armed_;
        ++ui_op_epoch_;
        say(quick_scene_save_armed_ ? tr("Натисніть A/B/C/D для збереження", "Click A/B/C/D to save snapshot")
                                    : tr("Режим збереження скасовано", "Scene save cancelled"));
    }, [this]() { return quick_scene_save_armed_; });
    x += 82.f;

    add("vb.loop_guard", tr("Захист петель", "Loop Guard"), Kind::Toggle, 2, { x, top, 102.f, bh }, [this]() {
        const bool next = !e_.rack().patchbay().loop_guard_enabled();
        e_.rack().patchbay().set_loop_guard(next);
        ++ui_op_epoch_;
        say(next ? tr("Захист від петель УВІМК", "Feedback Loop Guard ON")
                 : tr("Захист від петель ВИМК", "Feedback Loop Guard OFF"));
    }, [this]() { return e_.rack().patchbay().loop_guard_enabled(); });
    x += 105.f;

    add("vb.clear_solo", tr("Скинути Solo", "Clear Solo"), Kind::Toggle, 2, { x, top, 98.f, bh }, [this]() {
        e_.rack().patchbay().clear_pfl_solo();
        e_.tx_patch().clear_mute_solo();
        e_.rx_patch().clear_mute_solo();
        ++ui_op_epoch_;
        say(tr("PFL Solo скинуто", "PFL Solo cleared"));
    }, [this]() { return e_.rack().patchbay().snapshot().pfl_active != 0u; });
    x += 102.f;

    add("patch.side.TX", "TX", Kind::Segment, 2, { x, top, 24.f, bh }, [this]() { patch_rx_ = false; ++ui_op_epoch_; }, [this]() { return !patch_rx_; });
    x += 26.f;
    add("patch.side.RX", "RX", Kind::Segment, 2, { x, top, 24.f, bh }, [this]() { patch_rx_ = true; ++ui_op_epoch_; }, [this]() { return patch_rx_; });
    x += 27.f;

    for (int i = 0; i < 3; ++i) {
        const uint32_t bval = 8u << i;
        add("patch.bank." + std::to_string(bval), std::to_string(bval), Kind::Segment, 2, { x, top, 22.f, bh },
            [this, bval]() { bank_ = bval; dst_page_ = std::min(dst_page_, 256u / bank_ - 1u); build(); ++ui_op_epoch_; },
            [this, bval]() { return bank_ == bval; });
        x += 24.f;
    }
    x += 2.f;
    add("patch.identity", tr("1:1", "1:1"), Kind::Button, 2, { x, top, 36.f, bh }, [this]() {
        (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).identity(256u);
        say(tr("Матриця 1:1", "Identity 1:1"));
    });
    x += 39.f;
    add("patch.headphones", tr("Монітор", "Monitor"), Kind::Button, 2, { x, top, 62.f, bh }, [this]() {
        e_.rack().patchbay().set_monitor_pair(kDevIdLanTrunk, static_cast<uint16_t>(dst_page_ * bank_), static_cast<uint16_t>(dst_page_ * bank_ + 1u), e_.rack().primary_output_slot());
        ++ui_op_epoch_;
        say(tr("Пару виведено на основний вихід", "Routed pair to Primary Out"));
    });
    x += 65.f;
    add("patch.clear", tr("Очист.", "Clear"), Kind::Button, 2, { x, top, 52.f, bh }, [this]() {
        (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).clear();
        e_.rack().patchbay().clear();
        say(tr("Матрицю очищено", "Patch cleared"));
    });

    /* Matrix area (left) & Draggable Splitter & Inspector card (right) */
    insp_w_ = std::clamp(insp_w_, 286.f, std::max(304.f, w_ * 0.40f));
    const float insp_w = insp_w_;
    const float mat_w = w_ - pad * 3.f - insp_w;
    const float mat_y = top + bh + 10.f;
    const float mat_h = h_ - mat_y - 44.f;
    splitter_rect_ = { pad + mat_w + 2.f, mat_y, pad - 4.f, mat_h };

    if (vb_grid_mode_) {
        /* Embedded 60 FPS HiDPI Channel Matrix Pro Canvas (45-deg headers, Mini-Map Radar, Click Pulse Rings, Glow) */
        matrix_rect_ = { pad + 6.f, mat_y + 52.f, mat_w - 12.f, std::max(140.f, mat_h - 144.f) };
        if (matrix_pro_) {
            matrix_pro_->set_lang(lang_);
            matrix_pro_->set_lan_fabric_mode(routing_fabric_scope_);
            matrix_pro_->set_loop_guard(e_.rack().patchbay().loop_guard_enabled());
            matrix_pro_->layout(matrix_rect_);
        }
        add("vb.matrix.canvas", "", Kind::Cell, 2, matrix_rect_, [this]() {
            if (matrix_pro_) {
                matrix_pro_->toggle_route(sel_src_ch_ % 32u, sel_dst_ch_ % 32u);
            }
            ++ui_op_epoch_;
            say(tr("Матриця Pro: маршрут оновлено", "Matrix Pro: route updated"));
        }, nullptr, nullptr, 6.0f);
    } else {
        /* Classic 256x256 Block Matrix with full-width cell layout */
        const uint32_t nb = 256u / bank_;
        const float mx = pad + 44.f, my = mat_y + 44.f;
        const float avail_w = mat_w - 56.f;
        const float avail_h = mat_h - 138.f;
        const float cw = std::floor(avail_w / static_cast<float>(nb));
        const float chh = std::floor(avail_h / static_cast<float>(nb));
        for (uint32_t r = 0; r < nb; ++r) {
            for (uint32_t c = 0; c < nb; ++c) {
                add("patch.cell.b" + std::to_string(bank_) + "." + std::to_string(r) + "." + std::to_string(c), "", Kind::Cell, 2,
                    { mx + c * cw, my + r * chh, std::max(4.f, cw - 2.f), std::max(4.f, chh - 2.f) },
                    [this, r, c]() {
                        sel_dst_ch_ = static_cast<uint16_t>(r * bank_);
                        sel_src_ch_ = static_cast<uint16_t>(c * bank_);
                        Patchbay &p = patch_rx_ ? e_.rx_patch() : e_.tx_patch();
                        const PatchMap m = p.snapshot();
                        if (m.src[r * bank_] == static_cast<int16_t>(c * bank_)) {
                            for (uint32_t k = 0; k < bank_; ++k) p.set(r * bank_ + k, -1);
                        } else {
                            p.route_block(r * bank_, c * bank_, bank_);
                        }
                        dst_page_ = r;
                        ++ui_op_epoch_;
                    },
                    [this, r, c]() { return (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).snapshot().src[r * bank_] == static_cast<int16_t>(c * bank_); },
                    nullptr, 3.0f);
            }
        }
    }

    /* Bank channel strip (M/S buttons + non-destructive PFL Solo) */
    const float sy = mat_y + mat_h - 86.f;
    add("patch.page.prev", "<", Kind::Button, 2, { pad + 12.f, sy, 28.f, 24.f }, [this]() { dst_page_ = (dst_page_ + 256u / bank_ - 1u) % (256u / bank_); build(); });
    add("patch.page.next", ">", Kind::Button, 2, { pad + 44.f, sy, 28.f, 24.f }, [this]() { dst_page_ = (dst_page_ + 1u) % (256u / bank_); build(); });
    add("patch.bank.mute", "Bank M", Kind::Toggle, 2, { pad + 78.f, sy, 68.f, 24.f }, [this]() {
        Patchbay &p = patch_rx_ ? e_.rx_patch() : e_.tx_patch();
        p.set_bank_mute(dst_page_ * bank_, bank_, !p.snapshot().muted(dst_page_ * bank_));
    });
    add("patch.bank.solo", "Bank S", Kind::Toggle, 2, { pad + 150.f, sy, 68.f, 24.f }, [this]() {
        Patchbay &p = patch_rx_ ? e_.rx_patch() : e_.tx_patch();
        p.set_bank_solo(dst_page_ * bank_, bank_, !p.snapshot().soloed(dst_page_ * bank_));
    });
    add("patch.unmute", "Reset M/S", Kind::Button, 2, { pad + 224.f, sy, 76.f, 24.f }, [this]() {
        (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).clear_mute_solo();
        e_.rack().patchbay().clear_pfl_solo();
        say(tr("Mute/Solo скинуто", "Mute/Solo cleared"));
    });

    const uint32_t shown_ch = std::min<uint32_t>(bank_, 16u);
    const float sw = std::max(24.f, std::floor((mat_w - 24.f) / static_cast<float>(shown_ch)));
    for (uint32_t k = 0; k < shown_ch; ++k) {
        const uint32_t ch = dst_page_ * bank_ + k;
        add("patch.mute." + std::to_string(ch), "M", Kind::Toggle, 2, { pad + 12.f + k * sw, sy + 28.f, sw - 3.f, 22.f },
            [this, ch]() { (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).toggle_mute(ch); },
            [this, ch]() { return (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).snapshot().muted(ch); }, nullptr, 5.0f);
        add("patch.solo." + std::to_string(ch), "S", Kind::Toggle, 2, { pad + 12.f + k * sw, sy + 54.f, sw - 3.f, 22.f },
            [this, ch]() {
                const auto snap = e_.rack().patchbay().snapshot();
                if (snap.pfl_active && snap.pfl_src_ch == static_cast<uint16_t>(ch)) e_.rack().patchbay().clear_pfl_solo();
                else e_.rack().patchbay().set_pfl_solo(true, kDevIdLanTrunk, static_cast<uint16_t>(ch), e_.rack().primary_output_slot());
                (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).toggle_solo(ch);
                ++ui_op_epoch_;
            },
            [this, ch]() { return (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).snapshot().soloed(ch); }, nullptr, 5.0f);
    }

    /* Right Inspector Card — spacious modern vertical rhythm, ZERO overlapping text */
    const float ix = pad * 2.f + mat_w + 14.f;
    const float iw = insp_w - 28.f;
    const float w3 = (iw - 10.f) / 3.f;
    const float w2 = (iw - 8.f) * 0.5f;
    float iy = mat_y + 96.f;
    add("insp.trim.minus", "-1 дБ", Kind::Button, 2, { ix, iy, w3, 28.f }, [this]() {
        insp_trim_db_ = std::max(-60.0, insp_trim_db_ - 1.0);
        (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, static_cast<int16_t>(insp_trim_db_ * 10.0));
        ++ui_op_epoch_;
    });
    add("insp.trim.zero", "0.0 дБ", Kind::Toggle, 2, { ix + w3 + 5.f, iy, w3, 28.f }, [this]() {
        insp_trim_db_ = 0.0;
        (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, 0);
        ++ui_op_epoch_; say("0.0 dB Bit-Exact Unity");
    }, [this]() { return std::fabs(insp_trim_db_) < 0.05; });
    add("insp.trim.plus", "+1 дБ", Kind::Button, 2, { ix + (w3 + 5.f) * 2.f, iy, w3, 28.f }, [this]() {
        insp_trim_db_ = std::min(12.0, insp_trim_db_ + 1.0);
        (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, static_cast<int16_t>(insp_trim_db_ * 10.0));
        ++ui_op_epoch_;
    });
    iy += 34.f;
    add("insp.phase", tr("Фаза Ø", "Phase Ø"), Kind::Toggle, 2, { ix, iy, w2, 28.f }, [this]() {
        insp_phase_inv_ = !insp_phase_inv_;
        (void)e_.rack().patchbay().toggle_route_phase(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_);
        ++ui_op_epoch_;
    }, [this]() { return insp_phase_inv_; });
    add("insp.mute_ch", tr("Вимкнути", "Mute Ch"), Kind::Toggle, 2, { ix + w2 + 8.f, iy, w2, 28.f }, [this]() {
        const uint32_t ch = dst_page_ * bank_;
        (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).toggle_mute(ch);
    }, [this]() { return (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).snapshot().muted(dst_page_ * bank_); });

    /* PFL Safe Listen section (header + subtitle sit cleanly above y = mat_y + 218) */
    iy = mat_y + 218.f;
    add("insp.pfl_solo", tr("Прослухати цю лінію", "Safe PFL Listen"), Kind::Toggle, 2, { ix, iy, iw, 28.f }, [this]() {
        const auto snap = e_.rack().patchbay().snapshot();
        if (snap.pfl_active && snap.pfl_src_ch == sel_src_ch_) e_.rack().patchbay().clear_pfl_solo();
        else e_.rack().patchbay().set_pfl_solo(true, kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot());
        ++ui_op_epoch_;
    }, [this]() { return e_.rack().patchbay().snapshot().pfl_active != 0u; });
    controls_.back().icon = Icon::Headphones;
    iy += 34.f;
    add("insp.diag4", tr("Діагональ 1:1 (4 кан.)", "Diagonal 1:1 (4 ch)"), Kind::Button, 2, { ix, iy, iw, 26.f }, [this]() {
        e_.rack().patchbay().paint_diagonal(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, 4u, false, false);
        ++ui_op_epoch_;
        say("Diagonal 1:1 patched: 4 ch");
    });

    /* Custom Channel Name section (header sits cleanly at mat_y + 298) */
    iy = mat_y + 320.f;
    add("insp.label.field", tr("Назва каналу", "Channel Label"), Kind::Field, 2, { ix, iy, iw - 56.f, 28.f }, [this]() {
        focus_ = "insp.label.field";
    });
    add("insp.label.apply", "OK", Kind::Button, 2, { ix + iw - 50.f, iy, 50.f, 28.f }, [this]() {
        if (!label_edit_text_.empty()) {
            e_.rack().patchbay().set_channel_label(kDevIdLanTrunk, sel_src_ch_, label_edit_text_);
            say("Label Ch " + std::to_string(sel_src_ch_ + 1u) + ": " + label_edit_text_);
        }
        focus_.clear();
        ++ui_op_epoch_;
    });
    iy += 36.f;
    add("suite.update.later", tr("Пізніше", "Later"), Kind::Button, 2, { ix, iy, w2, 26.f }, [this]() {
        suite_upd_.dismiss_later(); ++ui_op_epoch_; say(tr("Нагадування відкладено", "Postponed for session"));
    });
    add("suite.update.skip", tr("Пропустити", "Skip Ver"), Kind::Button, 2, { ix + w2 + 8.f, iy, w2, 26.f }, [this]() {
        suite_upd_.skip_version(); ++ui_op_epoch_; say(tr("Версію пропущено", "Version skipped"));
    });
}

/* ============================ TAB 0: SIMPLE ON-AIR (⚡ Простий Ефір) ============================ */
void StudioUi::build_tab_simple() {
    const float pad = 16.f, top = 66.f;
    const float col_w = (w_ - pad * 3.f) * 0.5f;
    const float lx = pad + 14.f, iw = col_w - 28.f;

    /* Block 1: Server On-Air Auto-Discovery & Selection */
    std::string srv_dd_lbl = simple_auto_server_
        ? tr("Автопошук сервера ChronoOS у LAN", "Auto-discover ChronoOS in LAN")
        : (cfg_.peer_ip.empty() ? tr("Виберіть сервер...", "Select server...") : cfg_.peer_ip);
    for (const auto &pr : peers_) {
        if (pr.ip == cfg_.peer_ip || (simple_auto_server_ && pr.on_air_streaming)) {
            srv_dd_lbl = pr.name + " (" + pr.ip + ") • " + std::to_string(pr.channels) + tr(" кан.", " ch");
            break;
        }
    }
    const float b1_y1 = top + 114.f;
    add("simple.server.dd", srv_dd_lbl, Kind::Dropdown, 2, { lx, b1_y1, iw - 122.f, 30.f }, [this, lx, b1_y1, iw]() {
        peers_ = e_.peers();
        std::vector<std::string> opts;
        opts.push_back(tr("★ Автопошук активного сервера ChronoOS у LAN", "★ Auto-discover active ChronoOS in LAN"));
        int sel = 0;
        for (size_t i = 0u; i < peers_.size(); ++i) {
            const auto &pr = peers_[i];
            std::string item = (pr.on_air_streaming ? "● [В ЕФІРІ] " : "○ ") + pr.name + " (" + pr.ip + ") — " +
                               std::to_string(pr.channels) + tr(" кан.", " ch");
            if (!pr.source_title.empty()) item += " • " + pr.source_title;
            opts.push_back(item);
            if (!simple_auto_server_ && pr.ip == cfg_.peer_ip) sel = static_cast<int>(i + 1u);
        }
        open_dropdown("simple.server.dd", { lx, b1_y1 + 34.f, std::max(iw, 380.f), 28.f }, opts, sel, [this](int idx) {
            if (idx == 0) {
                simple_auto_server_ = true;
                for (const auto &pr : peers_) {
                    if (pr.on_air_streaming || pr.mode == 2u) {
                        cfg_.peer_ip = pr.ip;
                        cfg_.peer_port = pr.port != 0u ? pr.port : 50210u;
                        simple_ip_text_ = cfg_.peer_ip;
                        peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
                        break;
                    }
                }
            } else if (static_cast<size_t>(idx - 1) < peers_.size()) {
                simple_auto_server_ = false;
                const auto &pr = peers_[static_cast<size_t>(idx - 1)];
                cfg_.peer_ip = pr.ip;
                cfg_.peer_port = pr.port != 0u ? pr.port : 50210u;
                simple_ip_text_ = cfg_.peer_ip;
                peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
            }
            apply();
            save_simple_air_prefs();
            build();
            ++ui_op_epoch_;
        });
    });
    add("simple.server.scan", tr("Оновити LAN", "Scan LAN"), Kind::Button, 2, { lx + iw - 116.f, b1_y1, 116.f, 30.f }, [this]() {
        peers_ = e_.peers();
        for (const auto &pr : peers_) {
            if (simple_auto_server_ && (pr.on_air_streaming || pr.mode == 2u) && cfg_.listen_port != 50298u) {
                cfg_.peer_ip = pr.ip;
                cfg_.peer_port = pr.port != 0u ? pr.port : 50210u;
                simple_ip_text_ = cfg_.peer_ip;
                peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
                break;
            }
        }
        ++ui_op_epoch_;
        build();
        say(std::to_string(peers_.size()) + tr(" сервер(ів) знайдено в LAN", " server(s) found in LAN"));
    });

    const float b1_y2 = top + 152.f;
    add("simple.ip.field", tr("IP сервера", "Server IP"), Kind::Field, 2, { lx, b1_y2, iw - 138.f, 28.f }, [this]() {
        focus_ = "simple.ip.field";
        ++ui_op_epoch_;
    });
    add("simple.ip.apply", tr("Задати IP", "Apply IP"), Kind::Button, 2, { lx + iw - 132.f, b1_y2, 132.f, 28.f }, [this]() {
        if (!simple_ip_text_.empty()) {
            simple_auto_server_ = false;
            std::string ip = simple_ip_text_;
            uint16_t port = cfg_.peer_port != 0u ? cfg_.peer_port : 50210u;
            const size_t colon = ip.find(':');
            if (colon != std::string::npos) {
                port = static_cast<uint16_t>(std::atoi(ip.c_str() + colon + 1));
                ip.resize(colon);
            }
            cfg_.peer_ip = ip;
            cfg_.peer_port = port == 0u ? 50210u : port;
            peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
            apply();
            save_simple_air_prefs();
            say(std::string(tr("Сервер задано: ", "Server set: ")) + peer_text_);
        }
        focus_.clear();
        ++ui_op_epoch_;
        build();
    });

    /* Block 2: Physical Soundcard Output & DAW Return Stereo Pair */
    const float rx = pad * 2.f + col_w + 14.f;
    const float b2_y1 = top + 58.f;
    if (phys_outputs_.empty()) refresh_physical_outputs();
    const std::string out_lbl = (simple_phys_idx_ < phys_outputs_.size())
        ? phys_outputs_[simple_phys_idx_].label
        : tr("Системний вихід за замовчуванням", "System default output");
    add("simple.out_dev.dd", out_lbl, Kind::Dropdown, 2, { rx, b2_y1, iw - 98.f, 30.f }, [this, rx, b2_y1, iw]() {
        if (phys_outputs_.empty()) refresh_physical_outputs();
        std::vector<std::string> items;
        items.reserve(phys_outputs_.size());
        for (const auto &po : phys_outputs_) items.push_back(po.label);
        open_dropdown("simple.out_dev.dd", { rx, b2_y1 + 34.f, std::max(iw, 400.f), 28.f }, items,
                      static_cast<int>(simple_phys_idx_), [this](int idx) {
            if (idx >= 0 && static_cast<size_t>(idx) < phys_outputs_.size()) {
                simple_phys_idx_ = static_cast<size_t>(idx);
                cfg_.physical_device  = phys_outputs_[simple_phys_idx_].device;
                cfg_.physical_backend = phys_outputs_[simple_phys_idx_].backend;
                apply();
                save_simple_air_prefs();
                say(std::string(tr("Вихід звуку: ", "Audio output: ")) + phys_outputs_[simple_phys_idx_].label);
                build();
            }
            ++ui_op_epoch_;
        });
    });
    add("simple.out_dev.refresh", tr("Оновити", "Refresh"), Kind::Button, 2, { rx + iw - 92.f, b2_y1, 92.f, 30.f }, [this]() {
        refresh_physical_outputs();
        ++ui_op_epoch_;
        build();
        say(std::to_string(phys_outputs_.size()) + tr(" аудіовиходів доступно", " audio outputs ready"));
    });

    const float b2_y2 = top + 122.f;
    char pair_lbl[64];
    std::snprintf(pair_lbl, sizeof(pair_lbl), "%s %u–%u%s",
                  tr("Канали", "Channels"),
                  static_cast<unsigned>(simple_ret_l_ + 1u),
                  static_cast<unsigned>(simple_ret_r_ + 1u),
                  (simple_ret_l_ == 0u && simple_ret_r_ == 1u) ? tr(" (Майстер за замовч.)", " (Default Master)") : "");
    add("simple.ret_pair.dd", pair_lbl, Kind::Dropdown, 2, { rx, b2_y2, iw - 186.f, 30.f }, [this, rx, b2_y2]() {
        std::vector<std::string> pairs;
        pairs.reserve(128u);
        for (uint16_t p = 0u; p < 128u; ++p) {
            const unsigned c1 = p * 2u + 1u, c2 = p * 2u + 2u;
            char buf[64];
            if (p == 0u) std::snprintf(buf, sizeof(buf), "%s 1–2 (%s)", tr("Канали", "Channels"), tr("Майстер DAW за замовч.", "Default DAW Master"));
            else std::snprintf(buf, sizeof(buf), "%s %u–%u", tr("Канали", "Channels"), c1, c2);
            pairs.emplace_back(buf);
        }
        const int sel_pair = static_cast<int>(simple_ret_l_ / 2u);
        open_dropdown("simple.ret_pair.dd", { rx, b2_y2 + 34.f, 320.f, 26.f }, pairs, sel_pair, [this](int idx) {
            simple_ret_l_ = static_cast<uint16_t>(idx * 2);
            simple_ret_r_ = static_cast<uint16_t>(idx * 2 + 1);
            cfg_.daw_return_ch_l = simple_ret_l_;
            cfg_.daw_return_ch_r = simple_ret_r_;
            e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
            save_simple_air_prefs();
            ++ui_op_epoch_;
            build();
            say(std::string(tr("Повернення з DAW: Канали ", "DAW Return: Channels ")) +
                std::to_string(simple_ret_l_ + 1u) + "–" + std::to_string(simple_ret_r_ + 1u));
        });
    });

    /* Arbitrary custom L / R return channel steppers */
    add("simple.ret_l.prev", "L-", Kind::Button, 2, { rx + iw - 180.f, b2_y2, 42.f, 30.f }, [this]() {
        simple_ret_l_ = (simple_ret_l_ == 0u) ? 255u : static_cast<uint16_t>(simple_ret_l_ - 1u);
        cfg_.daw_return_ch_l = simple_ret_l_;
        e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
        save_simple_air_prefs(); ++ui_op_epoch_; build();
    });
    add("simple.ret_l.next", "L+", Kind::Button, 2, { rx + iw - 134.f, b2_y2, 42.f, 30.f }, [this]() {
        simple_ret_l_ = static_cast<uint16_t>((simple_ret_l_ + 1u) & 255u);
        cfg_.daw_return_ch_l = simple_ret_l_;
        e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
        save_simple_air_prefs(); ++ui_op_epoch_; build();
    });
    add("simple.ret_r.prev", "R-", Kind::Button, 2, { rx + iw - 88.f, b2_y2, 42.f, 30.f }, [this]() {
        simple_ret_r_ = (simple_ret_r_ == 0u) ? 255u : static_cast<uint16_t>(simple_ret_r_ - 1u);
        cfg_.daw_return_ch_r = simple_ret_r_;
        e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
        save_simple_air_prefs(); ++ui_op_epoch_; build();
    });
    add("simple.ret_r.next", "R+", Kind::Button, 2, { rx + iw - 42.f, b2_y2, 42.f, 30.f }, [this]() {
        simple_ret_r_ = static_cast<uint16_t>((simple_ret_r_ + 1u) & 255u);
        cfg_.daw_return_ch_r = simple_ret_r_;
        e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
        save_simple_air_prefs(); ++ui_op_epoch_; build();
    });

    const float b2_y3 = top + 186.f;
    add("simple.direct_preview",
        tr("Прослухати суму/пару напряму з сервера (тест карти до відкриття DAW)",
           "Listen to server mix directly (quick soundcard test before DAW)"),
        Kind::Toggle, 2, { rx, b2_y3, iw, 32.f }, [this]() {
        simple_direct_preview_ = !simple_direct_preview_;
        cfg_.direct_server_preview = simple_direct_preview_;
        e_.set_simple_return_routing(simple_ret_l_, simple_ret_r_, simple_direct_preview_, mon_muted_);
        ++ui_op_epoch_;
        say(simple_direct_preview_
                ? tr("Пряме прослуховування сервера УВІМК (для тесту звукової карти)", "Direct server preview ON")
                : tr("Пряме прослуховування ВИМК — виводиться чистий Майстер із DAW", "Direct preview OFF — playing DAW Master return"));
    }, [this]() { return simple_direct_preview_; });

    /* Block 3: Big 1-Click On-Air CTA */
    const bool live_simple = e_.running() && e_.config().simple_on_air;
    add("simple.startstop",
        live_simple ? tr("■ ЗУПИНИТИ ЕФІР", "■ STOP ON-AIR") : tr("▶ ЗАПУСТИТИ ЕФІР", "▶ START ON-AIR"),
        Kind::Cta, 2, { pad + 16.f, top + 286.f, 286.f, 52.f }, [this]() {
        if (e_.running() && e_.config().simple_on_air) {
            e_.stop();
            ++ui_op_epoch_;
            build();
            say(tr("Простий Ефір зупинено", "Simple On-Air stopped"));
        } else {
            start_simple_on_air();
            build();
        }
    }, [this]() { return e_.running() && e_.config().simple_on_air; }, nullptr, 10.0f);
}

/* ============================ TAB 1: ROUTING ============================ */
void StudioUi::build_tab_devices() {
    const float pad = 16.f, top = 68.f, col_w = (w_ - pad * 3.f) * 0.5f, bh = 28.f;
    /* Left column: Physical OS Devices */
    const float lx = pad + 14.f;
    float ly = top + 44.f;
    add("devices.refresh", tr("Оновити пристрої", "Refresh Devices"), Kind::Button, 2, { lx, ly, 150.f, bh }, [this]() {
        refresh_lists(); ++ui_op_epoch_; say(std::to_string(devices_.size()) + " OS devices found");
    });
    add("io.device", tr("Обрати карту", "Select Device"), Kind::Dropdown, 2, { lx + 158.f, ly, col_w - 186.f, bh }, [this, lx, ly, col_w, bh]() {
        devices_ = AudioIo::list_devices();
        if (devices_.empty()) devices_.push_back("System default");
        open_dropdown("io.device", { lx + 158.f, ly + bh + 4.f, col_w - 186.f, 26.f }, devices_,
                      static_cast<int>(device_idx_), [this](int idx) {
            device_idx_ = static_cast<size_t>(idx);
            cfg_.physical_device = (device_idx_ == 0u) ? std::string() : devices_[device_idx_];
            apply();
            say("Device: " + devices_[device_idx_]);
        });
    });
    ly += 42.f;
    add("io.devch.minus", "- Ch", Kind::Button, 2, { lx, ly, 60.f, bh }, [this]() {
        cfg_.physical_channels = static_cast<uint16_t>(std::max(1, cfg_.physical_channels / 2)); apply();
    });
    add("io.devch.plus", "+ Ch", Kind::Button, 2, { lx + 148.f, ly, 60.f, bh }, [this]() {
        cfg_.physical_channels = static_cast<uint16_t>(std::min(256, cfg_.physical_channels * 2)); apply();
    });
    add("driver.check", tr("Перевірити драйвер", "Check Driver"), Kind::Button, 2, { lx + 220.f, ly, 160.f, bh }, [this]() {
        const EngineStatus s = e_.status();
        say(s.driver_installed ? tr("Драйвер CrossLink готовий", "CrossLink driver registered") : tr("Драйвер не встановлено", "Driver not installed"));
    });

    /* ARCH-06 Tactile Control Surfaces (MCU MIDI / OSC :9000 / HID Panel) */
    ly += 52.f;
    const float sw = std::min(134.f, (col_w - 40.f) / 3.f);
    add("surface.mcu.toggle",
        mcu_surface_enabled_ ? tr("MCU MIDI: ВКЛ", "MCU MIDI: ON") : tr("MCU MIDI: ВИМК", "MCU MIDI: OFF"),
        Kind::Toggle, 2, { lx, ly, sw, bh },
        [this]() { mcu_surface_enabled_ = !mcu_surface_enabled_; ++ui_op_epoch_; build(); },
        [this]() { return mcu_surface_enabled_; });
    add("surface.osc.toggle",
        osc_surface_enabled_ ? tr("OSC :9000: ВКЛ", "OSC :9000: ON") : tr("OSC :9000: ВИМК", "OSC :9000: OFF"),
        Kind::Toggle, 2, { lx + sw + 6.f, ly, sw, bh },
        [this]() { osc_surface_enabled_ = !osc_surface_enabled_; ++ui_op_epoch_; build(); },
        [this]() { return osc_surface_enabled_; });
    add("surface.hid.toggle",
        hid_surface_enabled_ ? tr("HID Панель: ВКЛ", "HID Panel: ON") : tr("HID Панель: ВИМК", "HID Panel: OFF"),
        Kind::Toggle, 2, { lx + (sw + 6.f) * 2.f, ly, sw, bh },
        [this]() { hid_surface_enabled_ = !hid_surface_enabled_; ++ui_op_epoch_; build(); },
        [this]() { return hid_surface_enabled_; });

    /* Right column: Virtual App Buses & Test Signal */
    const float rx = pad * 2.f + col_w + 14.f;
    float ry = top + 44.f;
#if defined(_WIN32)
    const std::vector<std::string> ins{ "VIRTUAL", "DEVICE", "TEST GEN", "LOOPBACK" };
#else
    const std::vector<std::string> ins{ "VIRTUAL", "DEVICE", "TEST GEN" };
#endif
    for (size_t i = 0; i < ins.size(); ++i) {
        add("io.input." + std::to_string(i), ins[i], Kind::Segment, 2, { rx + static_cast<float>(i) * 102.f, ry, 98.f, bh },
            [this, i]() { cfg_.source = static_cast<AudioSource>(i); apply(); },
            [this, i]() { return cfg_.source == static_cast<AudioSource>(i); });
    }
    ry += 40.f;
    const std::vector<std::string> outs{ "VIRTUAL", "DEVICE", "NONE" };
    for (size_t i = 0; i < outs.size(); ++i) {
        add("io.output." + std::to_string(i), outs[i], Kind::Segment, 2, { rx + static_cast<float>(i) * 102.f, ry, 98.f, bh },
            [this, i]() { cfg_.sink = static_cast<AudioSink>(i); apply(); },
            [this, i]() { return cfg_.sink == static_cast<AudioSink>(i); });
    }
    ry += 40.f;
    add("io.bus.sys", "SYS BUS (ASIO/HAL)", Kind::Segment, 2, { rx, ry, 160.f, bh },
        [this]() { cfg_.shm_name.clear(); apply(); }, [this]() { return cfg_.shm_name.empty(); });
    add("io.bus.daw", "DAW DIRECT BUS", Kind::Segment, 2, { rx + 166.f, ry, 160.f, bh },
        [this]() { cfg_.shm_name = CL_SHM_DAW_DIRECT; apply(); }, [this]() { return !cfg_.shm_name.empty(); });
    ry += 44.f;
    add("io.signal.dd", tr("Тестовий сигнал", "Test Signal"), Kind::Dropdown, 2, { rx, ry, 240.f, bh }, [this, rx, ry, bh]() {
        std::vector<std::string> sigs{ "Silence", "Sine 1 kHz", "Studio Harmonic Mix", "Channel-ID Impulse" };
        open_dropdown("io.signal.dd", { rx, ry + bh + 4.f, 240.f, 26.f }, sigs, static_cast<int>(cfg_.test_signal), [this](int idx) {
            cfg_.test_signal = static_cast<TestSignal>(idx); apply();
        });
    });
}

/* ============================ TAB 3: SERVER & LAN ============================ */
void StudioUi::build_tab_server() {
    const float pad = 16.f, top = 68.f, col_w = (w_ - pad * 3.f) * 0.5f, bh = 28.f;
    const float lx = pad + 14.f;
    float ly = top + 40.f;

    /* Discovered LAN peers + manual IP:Port */
    add("peer.field", "IP:Port", Kind::Field, 2, { lx, ly, 190.f, bh }, [this]() { focus_ = "peer.field"; });
    add("peers.scan", tr("Сканувати LAN", "Scan LAN"), Kind::Button, 2, { lx + 196.f, ly, 114.f, bh }, [this]() {
        refresh_lists(); say(std::to_string(peers_.size()) + " LAN node(s)");
    });
    add("name.field", tr("Ім'я ПК", "Node Name"), Kind::Field, 2, { lx + 316.f, ly, col_w - 344.f, bh }, [this]() { focus_ = "name.field"; });
    ly += 36.f;
    const float pw = std::floor((col_w - 36.f) / 3.f);
    for (size_t i = 0; i < 3u; ++i) {
        add("peers.node." + std::to_string(i), "-", Kind::ListItem, 2, { lx + static_cast<float>(i) * (pw + 4.f), ly, pw, bh }, [this, i]() {
            if (i >= peers_.size()) { say(tr("Порожній слот", "Empty peer slot")); return; }
            cfg_.peer_ip = peers_[i].ip; cfg_.peer_port = peers_[i].port;
            peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
            apply();
            say("Peer: " + peer_text_);
        }, [this, i]() { return i < peers_.size() && peers_[i].ip == cfg_.peer_ip; });
    }

    /* Simple Browser-Style Server Auth Card */
    ly += 48.f;
    add("auth.tab.signin", tr("Увійти", "Sign In"), Kind::Segment, 2, { lx, ly, 130.f, bh },
        [this]() { auth_req_tab_ = false; build(); }, [this]() { return !auth_req_tab_; });
    add("auth.tab.request", tr("Запит на роль", "Request Role"), Kind::Segment, 2, { lx + 134.f, ly, 140.f, bh },
        [this]() { auth_req_tab_ = true; build(); }, [this]() { return auth_req_tab_; });
    add("fabric.allow_central", tr("Центр. керування", "Central Ctrl"), Kind::Toggle, 2, { lx + 282.f, ly, col_w - 310.f, bh },
        [this]() { allow_central_ctrl_ = !allow_central_ctrl_; ++ui_op_epoch_; }, [this]() { return allow_central_ctrl_; });
    ly += 38.f;
    add("auth.server.field", "Server URL", Kind::Field, 2, { lx, ly, 260.f, bh }, [this]() { focus_ = "auth.server.field"; });
    add("auth.remember", tr("Запам'ятати", "Remember"), Kind::Toggle, 2, { lx + 266.f, ly, 130.f, bh },
        [this]() { auth_remember_ = !auth_remember_; ++ui_op_epoch_; }, [this]() { return auth_remember_; });
    ly += 36.f;
    add("auth.user.field", tr("Нік", "Username"), Kind::Field, 2, { lx, ly, 160.f, bh }, [this]() { focus_ = "auth.user.field"; });
    add("auth.pass.field", tr("Пароль", "Password"), Kind::Field, 2, { lx + 166.f, ly, 170.f, bh }, [this]() { focus_ = "auth.pass.field"; });
    add("auth.pass.eye", "EYE", Kind::Toggle, 2, { lx + 342.f, ly, 54.f, bh },
        [this]() { auth_show_pass_ = !auth_show_pass_; ++ui_op_epoch_; }, [this]() { return auth_show_pass_; });
    ly += 38.f;
    if (!auth_req_tab_) {
        add("auth.login.btn", tr("Увійти до сервера", "Sign In to Server"), Kind::Cta, 2, { lx, ly, 164.f, bh }, [this]() {
            std::string err;
            if (e_.server().login(auth_server_text_, auth_user_text_, auth_pass_text_, auth_remember_, err)) {
                const auto s = e_.server().session();
                if (!s.tandem_key_hex.empty()) { cfg_.tandem_key_hex = s.tandem_key_hex; apply(); }
                say("Signed in: " + s.username + " [" + s.role + "]");
            } else say("Auth: " + err);
            ++ui_op_epoch_;
        });
        add("auth.logout.btn", tr("Вийти", "Logout"), Kind::Button, 2, { lx + 170.f, ly, 84.f, bh }, [this]() {
            e_.server().logout(); ++ui_op_epoch_; say(tr("Вихід виконано", "Logged out"));
        });
        add("auth.nudge.dismiss", tr("Залишити admin", "Keep default"), Kind::Button, 2, { lx + 260.f, ly, 136.f, bh }, [this]() {
            nudge_hidden_ = true; std::string err; (void)e_.server().dismiss_default_creds_prompt(err); ++ui_op_epoch_;
        });
    } else {
        const std::vector<std::string> roles{ "Engineer", "Talent", "Observer", "Admin" };
        add("auth.req.role.dd", roles[auth_req_role_idx_ % roles.size()], Kind::Dropdown, 2, { lx, ly, 160.f, bh }, [this, lx, ly, bh, roles]() {
            open_dropdown("auth.req.role.dd", { lx, ly + bh + 4.f, 160.f, 26.f }, roles, auth_req_role_idx_, [this](int idx) {
                auth_req_role_idx_ = static_cast<uint8_t>(idx); ++ui_op_epoch_;
            });
        });
        add("auth.req.submit", tr("Надіслати запит", "Send Request"), Kind::Cta, 2, { lx + 166.f, ly, 160.f, bh }, [this, roles]() {
            std::string err;
            (void)e_.server().request_role(auth_server_text_, auth_user_text_, auth_pass_text_, roles[auth_req_role_idx_ % roles.size()], auth_req_aux_, auth_note_text_, err);
            ++ui_op_epoch_;
            say(tr("Запит надіслано", "Role request sent"));
        });
    }

    /* Right Column: ChronoOS Server Control Deck */
    const float rx = pad * 2.f + col_w + 14.f;
    float ry = top + 40.f;
    add("srv.on_air", "ON AIR LOCK", Kind::Toggle, 2, { rx, ry, 132.f, bh }, [this]() {
        std::string err; (void)e_.server().set_on_air(!e_.server().session().on_air_locked, err); ++ui_op_epoch_;
    }, [this]() { return e_.server().session().on_air_locked; });
    add("srv.rec", "SERVER REC 260ch", Kind::Toggle, 2, { rx + 138.f, ry, 146.f, bh }, [this]() {
        std::string err; (void)e_.server().set_recorder(!e_.server().session().rec_active, err); ++ui_op_epoch_;
    }, [this]() { return e_.server().session().rec_active; });
    add("srv.mt.play", "VSC Play", Kind::Button, 2, { rx + 290.f, ry, 80.f, bh }, [this]() {
        std::string err; (void)e_.server().set_multitrack_transport("play", "", err); ++ui_op_epoch_;
    });
    add("srv.mt.stop", "VSC Stop", Kind::Button, 2, { rx + 374.f, ry, 80.f, bh }, [this]() {
        std::string err; (void)e_.server().set_multitrack_transport("stop", "", err); ++ui_op_epoch_;
    });
    ry += 38.f;
    add("fabric.refresh", tr("Синхр. LAN", "Sync LAN"), Kind::Button, 2, { rx, ry, 110.f, bh }, [this]() {
        std::string err;
        (void)e_.server().register_local_node(cfg_.node_name.empty() ? host_name() : cfg_.node_name,
                                              cfg_.primary_nic.empty() ? std::string("127.0.0.1") : cfg_.primary_nic,
                                              allow_central_ctrl_, MultiDeviceRack::enumerate_audio_devices(), err);
        (void)e_.server().fetch_fabric_topology(fabric_nodes_, fabric_routes_, err);
        ++ui_op_epoch_;
        say("Fabric: " + std::to_string(fabric_nodes_.size()) + " nodes");
    });
    add("fabric.route.add", tr("Маршрут 1:1", "Patch 1:1"), Kind::Button, 2, { rx + 116.f, ry, 110.f, bh }, [this]() {
        std::string err; FabricRouteView rv{};
        rv.src_node = fabric_nodes_.empty() ? host_name() : fabric_nodes_.front().node_id;
        rv.dst_node = fabric_nodes_.size() > 1u ? fabric_nodes_.back().node_id : rv.src_node;
        (void)e_.server().set_fabric_route(rv, false, err); ++ui_op_epoch_;
    });
    add("fabric.scene.save", tr("Зберегти сцену", "Save Scene"), Kind::Button, 2, { rx + 232.f, ry, 112.f, bh }, [this]() {
        std::string err; (void)e_.server().save_fabric_scene("live_show", err); ++ui_op_epoch_;
    });
    add("fabric.scene.load", tr("Завантажити", "Load Scene"), Kind::Button, 2, { rx + 350.f, ry, 104.f, bh }, [this]() {
        std::string err; (void)e_.server().load_fabric_scene("live_show", err); ++ui_op_epoch_;
    });
    ry += 38.f;
    add("srv.preamp.minus", "Preamp -3 dB", Kind::Button, 2, { rx, ry, 110.f, bh }, [this]() {
        srv_preamp_db_ = std::max(0.0, srv_preamp_db_ - 3.0); std::string err; (void)e_.server().set_preamp(0u, srv_preamp_db_, err); ++ui_op_epoch_;
    });
    add("srv.preamp.plus", "Preamp +3 dB", Kind::Button, 2, { rx + 116.f, ry, 110.f, bh }, [this]() {
        srv_preamp_db_ = std::min(60.0, srv_preamp_db_ + 3.0); std::string err; (void)e_.server().set_preamp(0u, srv_preamp_db_, err); ++ui_op_epoch_;
    });
    add("auth.reqs.approve", tr("Схвалити запит", "Approve Req"), Kind::Button, 2, { rx + 232.f, ry, 112.f, bh }, [this]() {
        std::string err; if (!pending_reqs_.empty()) (void)e_.server().decide_role_request(pending_reqs_.front().username, true, err); ++ui_op_epoch_;
    });
    add("srv.gh_check", "OS Update", Kind::Button, 2, { rx + 350.f, ry, 104.f, bh }, [this]() {
        std::string st_o, err; (void)e_.server().check_github_update(st_o, err); ++ui_op_epoch_;
    });
    ry += 38.f;
    add("srv.web_open", tr("Вебпанель", "Open Web UI"), Kind::Button, 2, { rx, ry, 140.f, bh }, [this]() {
        ++ui_op_epoch_; say("Web UI: " + auth_server_text_);
    });
    add("srv.reboot", tr("Перезавантажити", "Safe Reboot"), Kind::Button, 2, { rx + 146.f, ry, 140.f, bh }, [this]() {
        std::string err; if (e_.server().can_manage_users()) (void)e_.server().request_server_power("reboot", err); ++ui_op_epoch_;
    });
    ry += 38.f;
    /* v1.7.0 Global LAN MIDI Matrix & Audio+MIDI Setlist Deck (CTRP1) */
    add("fabric.layer.AUDIO", tr("Аудіо-матриця", "Audio Matrix"), Kind::Segment, 2, { rx, ry, 110.f, bh }, [this]() {
        fabric_midi_layer_ = false; ++ui_op_epoch_; say(tr("Шар: Аудіо-матриця LAN", "Layer: LAN Audio Matrix"));
    }, [this]() { return !fabric_midi_layer_; });
    add("fabric.layer.MIDI", tr("MIDI-матриця", "MIDI Matrix"), Kind::Segment, 2, { rx + 114.f, ry, 110.f, bh }, [this]() {
        fabric_midi_layer_ = true; ++ui_op_epoch_; say(tr("Шар: Глобальна LAN MIDI-матриця", "Layer: Global LAN MIDI Matrix"));
    }, [this]() { return fabric_midi_layer_; });
    add("fabric.midi.route", tr("Патч MIDI", "Patch MIDI"), Kind::Button, 2, { rx + 230.f, ry, 86.f, bh }, [this]() {
        std::string err;
        (void)e_.server().set_fabric_midi_route(host_name(), 0u, "chrono-xeon", 1u, midi_ch_filter_, 0, "PC->XeonSynth", false, 0u, err);
        ++ui_op_epoch_;
        say(tr("MIDI-маршрут прокладено", "LAN MIDI route patched"));
    });
    add("fabric.midi.ch", "Ch Omni", Kind::Button, 2, { rx + 320.f, ry, 62.f, bh }, [this]() {
        midi_ch_filter_ = static_cast<uint8_t>((midi_ch_filter_ + 1u) % 17u);
        ++ui_op_epoch_;
        say("MIDI Ch: " + (midi_ch_filter_ == 0u ? std::string("Omni") : std::to_string(midi_ch_filter_)));
    });
    add("fabric.midi.panic", "PANIC", Kind::Button, 2, { rx + 386.f, ry, 68.f, bh }, [this]() {
        std::string err; (void)e_.server().trigger_midi_panic(err); ++ui_op_epoch_;
        say(tr("MIDI PANIC (All Notes Off)", "Global LAN MIDI PANIC sent"));
    });
    ry += 38.f;
    add("srv.setlist.prev", tr("< Маркер", "< Marker"), Kind::Button, 2, { rx, ry, 88.f, bh }, [this]() {
        if (setlist_marker_idx_ > 0u) --setlist_marker_idx_;
        std::string err; (void)e_.server().send_ctrp_cmd("jump_marker", setlist_marker_idx_, 12000u, 0u, err);
        ++ui_op_epoch_; say("CTRP1 Marker #" + std::to_string(setlist_marker_idx_ + 1u));
    });
    add("srv.setlist.next", tr("Маркер >", "Marker >"), Kind::Button, 2, { rx + 92.f, ry, 88.f, bh }, [this]() {
        ++setlist_marker_idx_;
        std::string err; (void)e_.server().send_ctrp_cmd("jump_marker", setlist_marker_idx_, 12000u, 0u, err);
        ++ui_op_epoch_; say("CTRP1 Marker #" + std::to_string(setlist_marker_idx_ + 1u));
    });
    add("srv.mt.mode", tr("Плейбек сцени", "Backing Mode"), Kind::Toggle, 2, { rx + 186.f, ry, 134.f, bh }, [this]() {
        mt_backing_mode_ = !mt_backing_mode_;
        std::string err; (void)e_.server().set_multitrack_mode(mt_backing_mode_ ? "STAGE_BACKING_PLAYBACK" : "VIRTUAL_SOUNDCHECK", err);
        ++ui_op_epoch_; say(mt_backing_mode_ ? "Stage Backing Playback" : "Virtual Soundcheck");
    }, [this]() { return mt_backing_mode_; });
    add("srv.usb_import", tr("USB Сетліст", "USB Setlist"), Kind::Button, 2, { rx + 324.f, ry, 130.f, bh }, [this]() {
        std::string err; (void)e_.server().trigger_usb_import("/mnt/usb/ChronoImport", err);
        ++ui_op_epoch_; say(tr("Імпорт сетліста з USB", "USB Setlist import triggered"));
    });
}

/* ============================ TAB 4: TRANSPORT & METERS ============================ */
void StudioUi::build_tab_transport() {
    const float pad = 16.f, top = 66.f, bh = 26.f;
    const float left_w = 590.f;
    const float lx = pad + 12.f;
    float y = top + 34.f;

    /* Mode + NIC A/B dropdowns */
    const char *ml[3] = { "TX", "RX", "DUPLEX" };
    for (int i = 0; i < 3; ++i) {
        add(std::string("mode.") + ml[i], ml[i], Kind::Segment, 2, { lx + static_cast<float>(i) * 72.f, y, 68.f, bh },
            [this, i]() { cfg_.mode = static_cast<Mode>(i); apply(); }, [this, i]() { return cfg_.mode == static_cast<Mode>(i); });
    }
    add("nic.primary", "NIC A", Kind::Dropdown, 2, { lx + 224.f, y, 168.f, bh }, [this, lx, y, bh]() {
        refresh_lists();
        std::vector<std::string> opts{ "Any NIC" }; opts.insert(opts.end(), nics_.begin(), nics_.end());
        open_dropdown("nic.primary", { lx + 224.f, y + bh + 4.f, 180.f, 24.f }, opts, 0, [this, opts](int idx) {
            cfg_.primary_nic = (idx == 0) ? std::string() : opts[static_cast<size_t>(idx)]; apply();
        });
    });
    add("nic.secondary", "NIC B", Kind::Dropdown, 2, { lx + 398.f, y, 168.f, bh }, [this, lx, y, bh]() {
        refresh_lists();
        std::vector<std::string> opts{ "Off (Single Path)" }; opts.insert(opts.end(), nics_.begin(), nics_.end());
        open_dropdown("nic.secondary", { lx + 398.f, y + bh + 4.f, 180.f, 24.f }, opts, 0, [this, opts](int idx) {
            cfg_.secondary_nic = (idx == 0) ? std::string() : opts[static_cast<size_t>(idx)]; apply();
        });
    });

    y += 34.f;
    const std::vector<std::string> chs{ "2", "8", "16", "32", "64", "128", "256" };
    for (size_t i = 0; i < chs.size(); ++i) {
        add("codec.channels." + chs[i], chs[i], Kind::Segment, 2, { lx + static_cast<float>(i) * 44.f, y, 40.f, bh },
            [this, chs, i]() { cfg_.channels = static_cast<uint16_t>(std::stoi(chs[i])); apply(); },
            [this, chs, i]() { return cfg_.channels == std::stoi(chs[i]); });
    }
    add("codec.rate.48", "48 kHz", Kind::Segment, 2, { lx + 318.f, y, 60.f, bh }, [this]() { cfg_.sample_rate = 48000u; apply(); }, [this]() { return cfg_.sample_rate == 48000u; });
    add("codec.rate.96", "96 kHz", Kind::Segment, 2, { lx + 382.f, y, 60.f, bh }, [this]() { cfg_.sample_rate = 96000u; apply(); }, [this]() { return cfg_.sample_rate == 96000u; });
    add("codec.depth.16", "16b", Kind::Segment, 2, { lx + 448.f, y, 44.f, bh }, [this]() { cfg_.bit_depth = 16u; apply(); }, [this]() { return cfg_.bit_depth == 16u; });
    add("codec.depth.24", "24b", Kind::Segment, 2, { lx + 496.f, y, 44.f, bh }, [this]() { cfg_.bit_depth = 24u; apply(); }, [this]() { return cfg_.bit_depth == 24u; });

    y += 34.f;
    const char *ql[5] = { "L0", "L1", "L2", "L3", "ADAPT" };
    for (int i = 0; i < 5; ++i) {
        add(std::string("codec.profile.") + ql[i], ql[i], Kind::Segment, 2, { lx + static_cast<float>(i) * 58.f, y, 54.f, bh },
            [this, i]() { cfg_.quality = static_cast<Quality>(i); apply(); }, [this, i]() { return cfg_.quality == static_cast<Quality>(i); });
    }
    const char *tl[3] = { "ETH", "WI-FI", "JUMBO" };
    for (int i = 0; i < 3; ++i) {
        add(std::string("codec.transport.") + tl[i], tl[i], Kind::Segment, 2, { lx + 298.f + static_cast<float>(i) * 64.f, y, 60.f, bh },
            [this, i]() { cfg_.transport = static_cast<Transport>(i); apply(); }, [this, i]() { return cfg_.transport == static_cast<Transport>(i); });
    }

    y += 34.f;
    const char *fl[6] = { "OFF", "RAID6", "K12%", "K25%", "K33%", "GHOST" };
    for (int i = 0; i < 6; ++i) {
        add(std::string("codec.fec.") + fl[i], fl[i], Kind::Segment, 2, { lx + static_cast<float>(i) * 62.f, y, 58.f, bh },
            [this, i]() { cfg_.fec = static_cast<Fec>(i); apply(); }, [this, i]() { return cfg_.fec == static_cast<Fec>(i); });
    }
    add("sync.asrc.pll", "PI-PLL", Kind::Segment, 2, { lx + 382.f, y, 68.f, bh }, [this]() { cfg_.asrc = AsrcMode::AutoPll; apply(); }, [this]() { return cfg_.asrc == AsrcMode::AutoPll; });
    add("sync.asrc.byp", "1:1", Kind::Segment, 2, { lx + 454.f, y, 48.f, bh }, [this]() { cfg_.asrc = AsrcMode::Bypass; apply(); }, [this]() { return cfg_.asrc == AsrcMode::Bypass; });

    y += 34.f;
    add("sync.buffer.locked", "LOCKED", Kind::Segment, 2, { lx, y, 74.f, bh }, [this]() { cfg_.buffer = BufferMode::Locked; apply(); }, [this]() { return cfg_.buffer == BufferMode::Locked; });
    add("sync.buffer.adapt", "ADAPT", Kind::Segment, 2, { lx + 78.f, y, 74.f, bh }, [this]() { cfg_.buffer = BufferMode::Adaptive; apply(); }, [this]() { return cfg_.buffer == BufferMode::Adaptive; });
    add("sync.buffer.minus", "-1ms", Kind::Button, 2, { lx + 158.f, y, 48.f, bh }, [this]() { cfg_.buffer_ms = std::max(2.0, cfg_.buffer_ms - 1.0); apply(); });
    add("sync.buffer.plus", "+1ms", Kind::Button, 2, { lx + 210.f, y, 48.f, bh }, [this]() { cfg_.buffer_ms = std::min(20.0, cfg_.buffer_ms + 1.0); apply(); });
    add("sync.autocal", "Auto-Cal 3s", Kind::Button, 2, { lx + 264.f, y, 100.f, bh }, [this]() { (void)e_.request_auto_calibrate(); ++ui_op_epoch_; });
    add("net.port.field", "Port", Kind::Field, 2, { lx + 370.f, y, 90.f, bh }, [this]() { focus_ = "net.port.field"; });

    /* Right top card: MIDI / CIEM2 / CSPL2 / Presets */
    const float rx = pad * 2.f + left_w + 12.f;
    float ry = top + 34.f;
    add("midi.bridge", "MIDI :50215", Kind::Toggle, 2, { rx, ry, 94.f, bh }, [this]() { cfg_.midi_bridge = !cfg_.midi_bridge; apply(); }, [this]() { return cfg_.midi_bridge; });
    add("midi.hmac", "HMAC", Kind::Toggle, 2, { rx + 98.f, ry, 58.f, bh }, [this]() { cfg_.midi_require_hmac = !cfg_.midi_require_hmac; apply(); }, [this]() { return cfg_.midi_require_hmac; });
    add("midi.mcast", "MCAST", Kind::Toggle, 2, { rx + 160.f, ry, 66.f, bh }, [this]() { cfg_.midi_multicast = !cfg_.midi_multicast; apply(); }, [this]() { return cfg_.midi_multicast; });
    add("cspl2.sync", "CSPL2 Names", Kind::Toggle, 2, { rx + 230.f, ry, 108.f, bh }, [this]() { cfg_.cspl2_sync = !cfg_.cspl2_sync; apply(); }, [this]() { return cfg_.cspl2_sync; });
    ry += 34.f;
    add("iem.enable", "CIEM2 :50212", Kind::Toggle, 2, { rx, ry, 104.f, bh }, [this]() { cfg_.iem_bus = cfg_.iem_bus == 0u ? 1u : 0u; apply(); }, [this]() { return cfg_.iem_bus > 0u; });
    add("iem.bus.minus", "-", Kind::Button, 2, { rx + 108.f, ry, 30.f, bh }, [this]() { cfg_.iem_bus = cfg_.iem_bus <= 1u ? 16u : static_cast<uint8_t>(cfg_.iem_bus - 1u); apply(); });
    add("iem.bus.plus", "+", Kind::Button, 2, { rx + 142.f, ry, 30.f, bh }, [this]() { cfg_.iem_bus = cfg_.iem_bus >= 16u ? 1u : static_cast<uint8_t>(cfg_.iem_bus + 1u); apply(); });
    add("midi.in", "MIDI IN", Kind::Dropdown, 2, { rx + 178.f, ry, 102.f, bh }, [this, rx, ry, bh]() {
        midi_ins_ = LanMidiBridge::list_inputs();
        std::vector<std::string> opts{ "auto", "off" }; opts.insert(opts.end(), midi_ins_.begin(), midi_ins_.end());
        open_dropdown("midi.in", { rx + 178.f, ry + bh + 4.f, 160.f, 24.f }, opts, static_cast<int>(midi_in_idx_), [this, opts](int idx) {
            midi_in_idx_ = static_cast<size_t>(idx); cfg_.midi_port_in = opts[midi_in_idx_]; apply();
        });
    });
    add("midi.out", "MIDI OUT", Kind::Dropdown, 2, { rx + 284.f, ry, 102.f, bh }, [this, rx, ry, bh]() {
        midi_outs_ = LanMidiBridge::list_outputs();
        std::vector<std::string> opts{ "auto", "off" }; opts.insert(opts.end(), midi_outs_.begin(), midi_outs_.end());
        open_dropdown("midi.out", { rx + 284.f, ry + bh + 4.f, 160.f, 24.f }, opts, static_cast<int>(midi_out_idx_), [this, opts](int idx) {
            midi_out_idx_ = static_cast<size_t>(idx); cfg_.midi_port_out = opts[midi_out_idx_]; apply();
        });
    });
    ry += 38.f;
    add("preset.save", tr("Зберегти .clnk", "Save .clnk"), Kind::Button, 2, { rx, ry, 110.f, bh }, [this]() {
        const std::string path = preset_dir() + "/CrossLink_Preset.clnk";
        std::string err;
        (void)preset_save(path, e_.config(), e_.tx_patch().snapshot(), e_.rx_patch().snapshot(), err);
        presets_ = list_presets(); ++ui_op_epoch_;
    });
    for (size_t i = 0; i < 3u; ++i) {
        add("preset.load." + std::to_string(i), "P" + std::to_string(i + 1u), Kind::ListItem, 2, { rx + 116.f + static_cast<float>(i) * 76.f, ry, 72.f, bh }, [this, i]() {
            presets_ = list_presets();
            if (i < presets_.size()) {
                EngineConfig c = cfg_; PatchMap tx{}, rxm{}; std::string err;
                if (preset_load(preset_dir() + "/" + presets_[presets_.size() - 1u - i], c, tx, rxm, err)) {
                    e_.tx_patch().load(tx); e_.rx_patch().load(rxm); cfg_ = c; apply();
                }
            }
            ++ui_op_epoch_;
        });
    }
    ry += 38.f;
    const bool diag_on = (lv_diag_is_enabled_fast() != 0);
    add("diag.policy",
        diag_on ? tr("Діагностика: ON", "Diagnostics: ON") : tr("Діагностика: OFF", "Diagnostics: OFF"),
        Kind::Toggle, 2, { rx, ry, 146.f, bh },
        [this]() {
            const int next = (lv_diag_is_enabled_fast() != 0) ? 0 : 1;
            (void)lv_diag_set_policy_enabled(next);
            ++ui_op_epoch_;
            say(next ? tr("Діагностика увімкнена", "Diagnostics enabled")
                     : tr("Діагностика вимкнена", "Diagnostics disabled"));
            build();
        },
        []() { return lv_diag_is_enabled_fast() != 0; });
    add("diag.export",
        tr("Експортувати діагностику (.lvdiag)", "Export Diagnostics (.lvdiag)"),
        Kind::Button, 2, { rx + 152.f, ry, 234.f, bh },
        [this]() {
            const std::string out_path = preset_dir() + "/CrossLink_diagnostics.lvdiag";
            const int ok = lv_diag_export_report(out_path.c_str(), "{\"app\":\"CrossLinkStudio\"}");
            ++ui_op_epoch_;
            say(ok ? tr("Діагностику збережено (.lvdiag)", "Diagnostics exported (.lvdiag)")
                   : tr("Помилка експорту діагностики", "Diagnostics export failed"));
        });
    add("av.lipsync.auto",
        tr("Авто A/V Lip-Sync", "Auto A/V Lip-Sync"),
        Kind::Toggle, 2, { rx, ry + 30.f, 152.f, 24.f },
        [this]() {
            cfg_.auto_av_lipsync = !cfg_.auto_av_lipsync;
            e_.set_auto_av_lipsync(cfg_.auto_av_lipsync);
            (void)e_.poll_tally_arb_lipsync();
            st_ = e_.status();
            ++ui_op_epoch_;
            say(cfg_.auto_av_lipsync
                    ? tr("Авто A/V Lip-Sync (Broadcast Tap): ON | Stage/IEM: 0.0 ms",
                         "Auto A/V Lip-Sync (Broadcast Tap): ON | Stage/IEM: 0.0 ms")
                    : tr("Авто A/V Lip-Sync: OFF", "Auto A/V Lip-Sync: OFF"));
            build();
        },
        [this]() { return cfg_.auto_av_lipsync; });
    add("afv.auto_mix",
        tr("AFV Автомікш", "AFV Auto-Mix"),
        Kind::Toggle, 2, { rx + 158.f, ry + 30.f, 134.f, 24.f },
        [this]() {
            cfg_.afv_auto_mix = !cfg_.afv_auto_mix;
            e_.set_afv_tally_master_enabled(cfg_.afv_auto_mix);
            (void)e_.poll_tally_arb_afv();
            st_ = e_.status();
            ++ui_op_epoch_;
            say(cfg_.afv_auto_mix
                    ? tr("AFV Автомікш (TallyArb): ON", "AFV Auto-Mix (TallyArb): ON")
                    : tr("AFV Автомікш: OFF", "AFV Auto-Mix: OFF"));
            build();
        },
        [this]() { return cfg_.afv_auto_mix; });

    /* Bottom full-width Meter Bridge controls */
    const float my = top + 214.f;
    add("meters.view.16x16", "16x16", Kind::Segment, 2, { pad + 130.f, my + 8.f, 62.f, 22.f }, [this]() { meter_view_ = 0; ++ui_op_epoch_; }, [this]() { return meter_view_ == 0; });
    add("meters.view.8x32", "8x32", Kind::Segment, 2, { pad + 196.f, my + 8.f, 62.f, 22.f }, [this]() { meter_view_ = 1; ++ui_op_epoch_; }, [this]() { return meter_view_ == 1; });
    add("meters.view.BANKS", "BANKS", Kind::Segment, 2, { pad + 262.f, my + 8.f, 66.f, 22.f }, [this]() { meter_view_ = 2; ++ui_op_epoch_; }, [this]() { return meter_view_ == 2; });
    add("meters.side.TX", "TX", Kind::Segment, 2, { pad + 340.f, my + 8.f, 50.f, 22.f }, [this]() { meters_tx_ = true; ++ui_op_epoch_; }, [this]() { return meters_tx_; });
    add("meters.side.RX", "RX", Kind::Segment, 2, { pad + 394.f, my + 8.f, 50.f, 22.f }, [this]() { meters_tx_ = false; ++ui_op_epoch_; }, [this]() { return !meters_tx_; });
    add("meters.peakreset", tr("Скинути піки", "Peak Reset"), Kind::Button, 2, { pad + 454.f, my + 8.f, 108.f, 22.f }, [this]() { e_.reset_peaks(); say("Peaks reset"); });
    add("meters.demo", tr("Демо", "Demo"), Kind::Toggle, 2, { pad + 572.f, my + 8.f, 78.f, 22.f },
        [this]() {
            set_demo_mode(!demo_mode_);
            ++ui_op_epoch_;
            say(demo_mode_ ? tr("Демо-індикація: УВІМК", "Demo meters: ON")
                           : tr("Демо-індикація: ВИМК (живий сигнал)", "Demo meters: OFF (live signal)"));
        },
        [this]() { return demo_mode_; });
}

/* ============================ INPUT & FINGERPRINT ============================ */
bool StudioUi::click(float x, float y) {
    /* Overlay DropdownPopup intercepts clicks FIRST so clicks never leak through to matrix! */
    if (popup_.open) {
        const float item_h = popup_.anchor.h > 10.f ? popup_.anchor.h : 26.f;
        const int vis = std::min<int>(static_cast<int>(popup_.items.size()), DropdownPopup::kMaxVisible);
        const Rect box{ popup_.anchor.x, popup_.anchor.y, popup_.anchor.w, item_h * static_cast<float>(vis) + 8.f };
        if (box.contains(x, y)) {
            const int row = static_cast<int>((y - box.y - 4.f) / item_h);
            const int idx = popup_.scroll_offset + row;
            if (row >= 0 && row < vis && idx >= 0 && idx < static_cast<int>(popup_.items.size()) && popup_.on_select) {
                auto cb = popup_.on_select;
                close_dropdown();
                cb(idx);
                return true;
            }
        }
        close_dropdown();
        return true;
    }

    for (auto &c : controls_) {
        if (!c.rect.contains(x, y)) continue;
        if (c.kind != Kind::Field) focus_.clear();
        if (c.id == "vb.matrix.canvas" && matrix_pro_) {
            if (matrix_pro_->pointer_down(x, y, 1, false, false)) {
                ++ui_op_epoch_;
                return true;
            }
        }
        ripples_.push_back({ x, y, 0.0f, std::max(c.rect.w, c.rect.h) * 0.65f });
        const std::function<void()> act = c.action;
        if (act) act();
        return true;
    }
    focus_.clear();
    return false;
}

bool StudioUi::right_click(float x, float y) {
    if (tab_ != StudioTab::Routing) { close_dropdown(); return false; }
    for (const auto &c : controls_) {
        if (c.kind != Kind::Cell || !c.rect.contains(x, y)) continue;
        std::vector<std::string> items{
            tr("Скинути 0.0 дБ (Bit-Exact)", "Reset 0.0 dB (Bit-Exact)"),
            tr("Послабити -3.0 дБ", "Trim -3.0 dB"),
            tr("Підсилити +3.0 дБ", "Trim +3.0 dB"),
            tr("Інверсія фази (Ø)", "Toggle Phase (Ø)"),
            tr("Прослуховування (PFL Solo)", "PFL Solo Bus"),
            tr("Видалити маршрут", "Delete Route")
        };
        const float px = std::min(x, w_ - 210.f);
        const float py = std::min(y, h_ - 180.f);
        open_dropdown("vb.context." + c.id, { px, py, 200.f, 24.f }, items, 0, [this](int idx) {
            if (idx == 0) {
                insp_trim_db_ = 0.0;
                (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, 0);
                say("0.0 dB Bit-Exact Unity");
            } else if (idx == 1) {
                insp_trim_db_ = std::max(-60.0, insp_trim_db_ - 3.0);
                (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, static_cast<int16_t>(insp_trim_db_ * 10.0));
                say("Trim: " + fmt("%+.1f dB", insp_trim_db_));
            } else if (idx == 2) {
                insp_trim_db_ = std::min(12.0, insp_trim_db_ + 3.0);
                (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, static_cast<int16_t>(insp_trim_db_ * 10.0));
                say("Trim: " + fmt("%+.1f dB", insp_trim_db_));
            } else if (idx == 3) {
                insp_phase_inv_ = !insp_phase_inv_;
                (void)e_.rack().patchbay().toggle_route_phase(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_);
                say(insp_phase_inv_ ? "Phase Inverted (Ø)" : "Phase Normal");
            } else if (idx == 4) {
                e_.rack().patchbay().set_pfl_solo(true, kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot());
                say("PFL Solo Ch " + std::to_string(sel_src_ch_ + 1u));
            } else if (idx == 5) {
                (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).set(sel_dst_ch_, -1);
                say(tr("Маршрут видалено", "Route removed"));
            }
            ++ui_op_epoch_;
        });
        return true;
    }
    close_dropdown();
    return false;
}

bool StudioUi::scroll_wheel(float x, float y, float delta) {
    if (delta == 0.f) return false;
    if (popup_.open && static_cast<int>(popup_.items.size()) > DropdownPopup::kMaxVisible) {
        const int max_sc = static_cast<int>(popup_.items.size()) - DropdownPopup::kMaxVisible;
        const int step = (delta > 0.f) ? -3 : 3;
        popup_.scroll_offset = std::clamp(popup_.scroll_offset + step, 0, max_sc);
        ++ui_op_epoch_;
        return true;
    }
    if (tab_ != StudioTab::Routing) return false;
    if (vb_grid_mode_ && matrix_pro_ && matrix_rect_.contains(x, y)) {
#if defined(_WIN32)
        const bool alt  = (GetKeyState(VK_MENU) & 0x8000) != 0;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
#else
        const bool alt = false, ctrl = false;
#endif
        matrix_pro_->wheel(x, y, delta, alt, ctrl);
        ++ui_op_epoch_;
        return true;
    }
    const double step = (delta > 0.f) ? 0.5 : -0.5;
    insp_trim_db_ = std::clamp(insp_trim_db_ + step, -60.0, 12.0);
    (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, static_cast<int16_t>(insp_trim_db_ * 10.0));
    ++ui_op_epoch_;
    say("Wheel Trim: " + fmt("%+.1f dB", insp_trim_db_));
    return true;
}

bool StudioUi::pointer_move(float x, float y) {
    cursor_shape_ = CursorShape::Arrow;
    hover_x_ = x;
    hover_y_ = y;
    if (drag_slot_pos_ >= 0 && !layout_locked_ && pointer_is_down_) {
        if (!drag_slot_active_) {
            const float dx = x - drag_slot_start_x_;
            const float dy = y - drag_slot_start_y_;
            if (dx * dx + dy * dy >= 36.f) drag_slot_active_ = true;
        }
        if (drag_slot_active_) {
            const float pad = 14.f;
            const float rack_avail = w_ - pad * 2.f - 20.f;
            const float slot_gap = 10.f;
            const float slot_w = std::floor((rack_avail - 5.f * slot_gap) / 6.f);
            int ins = 6;
            for (int pos = 0; pos < 6; ++pos) {
                const float cx = pad + 10.f + static_cast<float>(pos) * (slot_w + slot_gap) + slot_w * 0.5f;
                if (x < cx) { ins = pos; break; }
            }
            drag_slot_insert_ = ins;
            drag_slot_insert_x_ = pad + 10.f + static_cast<float>(ins) * (slot_w + slot_gap) - slot_gap * 0.5f;
            cursor_shape_ = CursorShape::Hand;
            return true;
        }
    }
    if (dragging_splitter_ && !layout_locked_) {
        cursor_shape_ = CursorShape::SizeWE;
        insp_w_ = std::clamp(w_ - x - 14.f, 264.f, std::max(280.f, w_ * 0.40f));
        build();
        return true;
    }
    if (tab_ == StudioTab::Routing && !layout_locked_ && splitter_rect_.contains(x, y)) {
        cursor_shape_ = CursorShape::SizeWE;
        hover_id_.clear();
        return true;
    }
    if (tab_ == StudioTab::Routing && vb_grid_mode_ && matrix_pro_ && matrix_rect_.contains(x, y)) {
        matrix_pro_->pointer_move(x, y, pointer_is_down_, false);
        hover_id_ = "vb.matrix.canvas";
        cursor_shape_ = CursorShape::Hand;
        return true;
    }
    hover_id_.clear();
    if (popup_.open) {
        const float item_h = popup_.anchor.h > 10.f ? popup_.anchor.h : 26.f;
        const int vis = std::min<int>(static_cast<int>(popup_.items.size()), DropdownPopup::kMaxVisible);
        const Rect box{ popup_.anchor.x, popup_.anchor.y, popup_.anchor.w, item_h * static_cast<float>(vis) + 8.f };
        if (box.contains(x, y)) {
            const int row = static_cast<int>((y - box.y - 4.f) / item_h);
            const int idx = popup_.scroll_offset + row;
            if (row >= 0 && row < vis && idx >= 0 && idx < static_cast<int>(popup_.items.size())) popup_.selected_index = idx;
            cursor_shape_ = CursorShape::Hand;
            return true;
        }
        return false;
    }
    for (const auto &c : controls_) {
        if (c.rect.contains(x, y)) {
            hover_id_ = c.id;
            cursor_shape_ = CursorShape::Hand;
            return true;
        }
    }
    return false;
}

void StudioUi::pointer_down(float x, float y) {
    pointer_is_down_ = true;
    hover_x_ = x;
    hover_y_ = y;
    pressed_id_.clear();
    drag_slot_pos_ = -1;
    drag_slot_active_ = false;
    drag_slot_insert_ = -1;
    if (tab_ == StudioTab::Routing && !layout_locked_ && splitter_rect_.contains(x, y)) {
        dragging_splitter_ = true;
        return;
    }
    for (const auto &c : controls_) {
        if (c.rect.contains(x, y)) {
            pressed_id_ = c.id;
            if (tab_ == StudioTab::Routing && !layout_locked_ && c.id.rfind("vb.slot.", 0) == 0) {
                const int sid = std::atoi(c.id.c_str() + 8);
                for (int pos = 0; pos < 6; ++pos) {
                    if (slot_order_[pos] == sid) {
                        drag_slot_pos_ = pos;
                        drag_slot_start_x_ = x;
                        drag_slot_start_y_ = y;
                        break;
                    }
                }
            }
            return;
        }
    }
}

void StudioUi::pointer_up(float x, float y) {
    pointer_is_down_ = false;
    dragging_splitter_ = false;
    if (drag_slot_pos_ >= 0 && drag_slot_active_ && drag_slot_insert_ >= 0) {
        const int moved = slot_order_[drag_slot_pos_];
        int tmp[6];
        int k = 0;
        for (int p = 0; p < 6; ++p) if (p != drag_slot_pos_) tmp[k++] = slot_order_[p];
        int target = drag_slot_insert_;
        if (target > drag_slot_pos_) --target;
        target = std::clamp(target, 0, 5);
        int out_k = 0;
        for (int p = 0; p < 6; ++p) {
            if (p == target) slot_order_[p] = moved;
            else slot_order_[p] = tmp[out_k++];
        }
        ++ui_op_epoch_;
        build();
    }
    drag_slot_pos_ = -1;
    drag_slot_active_ = false;
    drag_slot_insert_ = -1;
    if (matrix_pro_) matrix_pro_->pointer_up(x, y);
    pressed_id_.clear();
}

void StudioUi::pointer_leave() {
    hover_id_.clear();
    pressed_id_.clear();
}

bool StudioUi::press(const std::string &id) {
    for (const auto &c : controls_)
        if (c.id == id) return click(c.rect.x + c.rect.w * 0.5f, c.rect.y + c.rect.h * 0.5f);
    return false;
}

void StudioUi::key_text(const std::string &t) {
    if (focus_ == "peer.field") peer_text_ += t;
    else if (focus_ == "simple.ip.field") simple_ip_text_ += t;
    else if (focus_ == "name.field") name_text_ += t;
    else if (focus_ == "auth.server.field") auth_server_text_ += t;
    else if (focus_ == "auth.user.field") auth_user_text_ += t;
    else if (focus_ == "auth.pass.field") auth_pass_text_ += t;
    else if (focus_ == "insp.label.field") label_edit_text_ += t;
    else if (focus_ == "net.port.field") {
        std::string s = std::to_string(cfg_.listen_port);
        for (char ch : t) if (ch >= '0' && ch <= '9') s += ch;
        if (s.size() > 5u) s = s.substr(s.size() - 5u);
        const long v = std::strtol(s.c_str(), nullptr, 10);
        if (v > 0 && v < 65536) cfg_.listen_port = static_cast<uint16_t>(v);
    }
}

void StudioUi::key_backspace() {
    if (focus_ == "peer.field" && !peer_text_.empty()) peer_text_.pop_back();
    else if (focus_ == "simple.ip.field" && !simple_ip_text_.empty()) simple_ip_text_.pop_back();
    else if (focus_ == "name.field" && !name_text_.empty()) name_text_.pop_back();
    else if (focus_ == "auth.server.field" && !auth_server_text_.empty()) auth_server_text_.pop_back();
    else if (focus_ == "auth.user.field" && !auth_user_text_.empty()) auth_user_text_.pop_back();
    else if (focus_ == "auth.pass.field" && !auth_pass_text_.empty()) auth_pass_text_.pop_back();
    else if (focus_ == "insp.label.field" && !label_edit_text_.empty()) label_edit_text_.pop_back();
    else if (focus_ == "net.port.field") cfg_.listen_port = static_cast<uint16_t>(cfg_.listen_port / 10u);
}

void StudioUi::key_enter() {
    if (focus_ == "peer.field") {
        std::string ip = peer_text_;
        uint16_t port = cfg_.peer_port;
        const size_t colon = ip.find(':');
        if (colon != std::string::npos) { port = static_cast<uint16_t>(std::atoi(ip.c_str() + colon + 1)); ip.resize(colon); }
        cfg_.peer_ip = ip; cfg_.peer_port = port == 0u ? 50210u : port;
        simple_ip_text_ = cfg_.peer_ip;
    } else if (focus_ == "simple.ip.field") {
        simple_auto_server_ = false;
        std::string ip = simple_ip_text_;
        uint16_t port = cfg_.peer_port != 0u ? cfg_.peer_port : 50210u;
        const size_t colon = ip.find(':');
        if (colon != std::string::npos) { port = static_cast<uint16_t>(std::atoi(ip.c_str() + colon + 1)); ip.resize(colon); }
        cfg_.peer_ip = ip; cfg_.peer_port = port == 0u ? 50210u : port;
        peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
        save_simple_air_prefs();
    } else if (focus_ == "name.field") {
        cfg_.node_name = name_text_;
    }
    if (!focus_.empty()) apply();
    focus_.clear();
}

void StudioUi::key_escape() {
    focus_.clear();
    close_dropdown();
}

std::string StudioUi::fingerprint() const {
    std::string f = preset_to_text(e_.config(), e_.tx_patch().snapshot(), e_.rx_patch().snapshot());
    f += "|ui " + preset_to_text(cfg_, PatchMap{}, PatchMap{});
    f += "|epoch " + std::to_string(e_.control_epoch()) + " run " + std::to_string(e_.running() ? 1 : 0);
    f += "|txrev " + std::to_string(e_.tx_patch().revision()) + " rxrev " + std::to_string(e_.rx_patch().revision());
    f += "|tab " + std::to_string(static_cast<int>(tab_)) + " th " + std::to_string(static_cast<int>(theme_mode_)) +
         " lg " + std::to_string(static_cast<int>(lang_)) + " sc " + fmt("%.3f", ui_scale_);
    f += "|focus " + focus_ + "|toast " + toast_ + "|pop " + (popup_.open ? popup_.owner_id : "0");
    f += "|view " + std::to_string(meter_view_) + " side " + std::to_string(meters_tx_ ? 1 : 0);
    f += "|bank " + std::to_string(bank_) + " page " + std::to_string(dst_page_) + " prx " + std::to_string(patch_rx_ ? 1 : 0);
    f += "|op " + std::to_string(ui_op_epoch_) + " diag " + std::to_string(lv_diag_is_enabled_fast()) +
         " surf " + std::to_string(mcu_surface_enabled_ ? 1 : 0) +
         std::to_string(osc_surface_enabled_ ? 1 : 0) +
         std::to_string(hid_surface_enabled_ ? 1 : 0) +
         " avls " + std::to_string(cfg_.auto_av_lipsync ? 1 : 0) +
         " afv " + std::to_string(cfg_.afv_auto_mix ? 1 : 0) +
         " rt " + std::to_string(auth_req_tab_ ? 1 : 0) +
         " dm " + std::to_string(demo_mode_ ? 1 : 0) +
         " au " + auth_user_text_ + " as " + auth_server_text_ + " ap " + std::to_string(auth_pass_text_.size());
    return f;
}

void StudioUi::set_demo_mode(bool on) noexcept {
    demo_mode_ = on;
    if (matrix_pro_) matrix_pro_->set_demo_mode(on);
}

void StudioUi::tick() {
    ++frames_;
    lv_diag_ui_heartbeat();
    (void)e_.poll_tally_arb_lipsync();
    (void)e_.poll_tally_arb_afv();
    st_ = e_.status();
    e_.meters(meters_, meters_tx_);
    if (matrix_pro_) {
        matrix_pro_->set_demo_mode(demo_mode_);
        matrix_pro_->tick_visuals(1.0f / 60.0f);
        if (!demo_mode_) {
            if (meters_.channels > 0u) matrix_pro_->set_meter_levels(meters_.peak_db10, meters_.channels);
            else matrix_pro_->clear_meter_levels();
        }
    }
    for (auto &rp : ripples_) rp.age += 1.0f / 22.0f;
    ripples_.erase(std::remove_if(ripples_.begin(), ripples_.end(),
                                  [](const UiRipple &r) { return r.age >= 1.0f; }),
                   ripples_.end());
    for (auto it = anim_hover_.begin(); it != anim_hover_.end(); ) {
        const float tgt = (it->first == hover_id_) ? 1.0f : 0.0f;
        it->second += (tgt - it->second) * 0.26f;
        if (tgt == 0.0f && it->second < 0.01f) it = anim_hover_.erase(it);
        else ++it;
    }
    if (!hover_id_.empty() && anim_hover_.find(hover_id_) == anim_hover_.end()) anim_hover_[hover_id_] = 0.26f;
    for (const auto &k : controls_) {
        const float tgt = (k.active && k.active()) ? 1.0f : 0.0f;
        auto it = anim_active_.find(k.id);
        if (it == anim_active_.end()) {
            if (tgt > 0.5f) anim_active_[k.id] = 1.0f;
        } else {
            it->second += (tgt - it->second) * 0.24f;
            if (tgt == 0.0f && it->second < 0.01f) anim_active_.erase(it);
        }
        if (k.id.rfind("tab.", 0) == 0 && tgt > 0.5f) {
            if (tab_pill_w_ < 1.0f) { tab_pill_x_ = k.rect.x; tab_pill_w_ = k.rect.w; }
            else {
                tab_pill_x_ += (k.rect.x - tab_pill_x_) * 0.28f;
                tab_pill_w_ += (k.rect.w - tab_pill_w_) * 0.28f;
            }
        }
    }
    if (toast_ticks_ > 0 && --toast_ticks_ == 0) toast_.clear();
    if (++list_ticks_ >= 20) {
        list_ticks_ = 0;
        const size_t prev_cnt = peers_.size();
        bool prev_air = false;
        uint16_t prev_ch = 0u;
        for (const auto &p0 : peers_) { if (p0.on_air_streaming) { prev_air = true; prev_ch = p0.channels; break; } }
        peers_ = e_.peers();
        bool cur_air = false;
        uint16_t cur_ch = 0u;
        for (const auto &p1 : peers_) { if (p1.on_air_streaming) { cur_air = true; cur_ch = p1.channels; break; } }
        bool need_rebuild = (tab_ == StudioTab::SimpleAir) && (peers_.size() != prev_cnt || cur_air != prev_air || cur_ch != prev_ch);
        if (simple_auto_server_ && cfg_.listen_port != 50298u) {
            for (const auto &pr : peers_) {
                if ((pr.on_air_streaming || (cfg_.peer_ip.empty() && pr.mode == 2u)) && cfg_.peer_ip != pr.ip) {
                    cfg_.peer_ip = pr.ip;
                    cfg_.peer_port = pr.port != 0u ? pr.port : 50210u;
                    simple_ip_text_ = cfg_.peer_ip;
                    peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
                    /* Never call blocking Engine::set_config() -> start()/join() inside 60 Hz UI tick! */
                    if (!e_.running()) e_.set_config(cfg_);
                    need_rebuild = true;
                    break;
                }
            }
        }
        if (need_rebuild) build();
    }
    if (focus_.empty()) cfg_.buffer_ms = e_.config().buffer_ms;
}

/* ============================ DRAWING ============================ */
void StudioUi::draw_control(Canvas &c, const ThemePalette &p, const Control &k) {
    const bool on = k.active ? k.active() : false;
    const bool foc = !focus_.empty() && focus_ == k.id;
    const bool hov = !hover_id_.empty() && hover_id_ == k.id;
    const bool prs = !pressed_id_.empty() && pressed_id_ == k.id;
    const bool light = is_light_active();
    const bool is_tab = (k.id.rfind("tab.", 0) == 0);
    float ht = hov ? 1.0f : 0.0f;
    if (auto it_h = anim_hover_.find(k.id); it_h != anim_hover_.end()) ht = it_h->second;
    float at = on ? 1.0f : 0.0f;
    if (auto it_a = anim_active_.find(k.id); it_a != anim_active_.end()) at = it_a->second;

    const Color quiet_bd{ 1.0f, 1.0f, 1.0f, light ? (0.10f + ht * 0.14f) : (0.06f + ht * 0.14f) };
    Color bg{ 1.0f, 1.0f, 1.0f, light ? (0.04f + ht * 0.05f) : (0.045f + ht * 0.065f) };
    Color fg = p.text_primary;
    Color bd = (foc || prs) ? p.accent_blue : quiet_bd;

    if (k.kind == Kind::Cta) {
        const bool is_stop_cta = ((k.id == "session.startstop" || k.id == "simple.startstop") && on);
        bg = is_stop_cta ? p.red : (hov ? p.cta_hover : p.cta_bg);
        fg = is_stop_cta ? hex(0xFFFFFF) : p.cta_text;
        bd = { 0, 0, 0, 0 };
    } else if (k.kind == Kind::Segment) {
        if (is_tab) {
            bg = (ht > 0.01f && !on) ? Color{ 1.0f, 1.0f, 1.0f, ht * 0.06f } : Color{ 0, 0, 0, 0 };
            bd = { 0, 0, 0, 0 };
            fg = on ? (light ? p.accent_blue_txt : hex(0xFFFFFF)) : (ht > 0.3f ? p.text_primary : p.text_secondary);
        } else {
            bg = (at > 0.01f) ? Color{ p.accent_blue.r, p.accent_blue.g, p.accent_blue.b, (light ? 0.16f : 0.22f) * at }
                              : Color{ 1.0f, 1.0f, 1.0f, 0.03f + ht * 0.06f };
            bd = (at > 0.01f) ? Color{ p.accent_blue.r, p.accent_blue.g, p.accent_blue.b, 0.38f * at } : quiet_bd;
            fg = on ? (light ? p.accent_blue_txt : hex(0xFFFFFF)) : (ht > 0.3f ? p.text_primary : p.text_secondary);
        }
    } else if (k.kind == Kind::Toggle) {
        const bool is_slot = (k.id.rfind("vb.slot.", 0) == 0);
        const bool is_warn = (k.id == "vb.clear_solo" || k.id == "vb.scene.save");
        const bool is_ok   = (k.id == "vb.loop_guard" || k.id == "insp.trim.zero");
        if (is_slot) {
            bg = { 1.0f, 1.0f, 1.0f, light ? (0.04f + ht * 0.05f) : (0.03f + ht * 0.05f) };
            fg = p.text_primary;
            bd = on ? Color{ p.accent_blue.r, p.accent_blue.g, p.accent_blue.b, 0.38f + ht * 0.25f } : quiet_bd;
        } else if (at > 0.01f) {
            const Color acc = is_warn ? p.amber : (is_ok ? p.green : p.accent_blue);
            bg = { acc.r, acc.g, acc.b, (light ? 0.14f : 0.18f) * at + ht * 0.05f };
            fg = is_warn ? p.amber : (is_ok ? p.green : (light ? p.accent_blue_txt : hex(0xFFFFFF)));
            bd = { acc.r, acc.g, acc.b, 0.34f * at + ht * 0.16f };
        } else {
            bg = { 1.0f, 1.0f, 1.0f, light ? (0.04f + ht * 0.05f) : (0.04f + ht * 0.06f) };
            fg = ht > 0.3f ? p.text_primary : p.text_secondary;
            bd = quiet_bd;
        }
    } else if (k.kind == Kind::Field) {
        bg = p.bg_inset;
        fg = p.text_primary;
    } else if (k.kind == Kind::Cell) {
        const bool is_lg = (!on && k.label == "LG");
        bg = on ? p.green : (is_lg ? p.amber_soft : (hov ? p.bg_card_hover : p.bg_inset));
        c.fill_rounded(k.rect, k.radius, bg);
        c.stroke_rounded(k.rect, k.radius, on ? p.green : (hov ? p.accent_blue : p.border_subtle), hov ? 1.5f : 1.0f);
        if (on && k.rect.w >= 20.f) {
            c.text(k.rect, "0.0", Font::Mono, hex(0x101812), Align::Center);
        } else if (is_lg && k.rect.w >= 20.f) {
            c.text(k.rect, "LG", Font::Small, p.amber, Align::Center);
        }
        return;
    }

    Rect r = k.rect;
    if (prs) { r.x += 1.f; r.y += 1.f; r.w -= 2.f; r.h -= 2.f; }
    if (bg.a > 0.005f) c.fill_rounded(r, k.radius, bg);
    if (bd.a > 0.005f) c.stroke_rounded(r, k.radius, bd, (foc || prs) ? 1.4f : 1.0f);

    /* Unmistakable active LED dot on Toggle buttons (when width >= 54px, skip rich device slot cards & icon buttons) */
    if (k.kind == Kind::Toggle && r.w >= 54.f && k.icon == Icon::None && k.id.rfind("vb.slot.", 0) != 0) {
        const Color led = on ? bd : p.toggle_off;
        c.fill_circle(r.x + 9.f, r.y + r.h * 0.5f, 2.5f, led);
    }

    std::string lbl = k.label;
    if (k.id == "session.startstop") lbl = e_.running() ? tr("СТОП", "STOP") : tr("СТАРТ", "START");
    else if (k.id == "simple.startstop") lbl = (e_.running() && e_.config().simple_on_air)
        ? tr("■ ЗУПИНИТИ ЕФІР", "■ STOP ON-AIR") : tr("▶ ЗАПУСТИТИ ЕФІР", "▶ START ON-AIR");
    else if (k.id == "peer.field") lbl = peer_text_.empty() ? "IP:Port" : peer_text_;
    else if (k.id == "simple.ip.field") lbl = simple_ip_text_.empty() ? tr("IP сервера (напр. chrono.local)", "Server IP (e.g. chrono.local)") : simple_ip_text_;
    else if (k.id == "name.field") lbl = name_text_.empty() ? host_name() : name_text_;
    else if (k.id == "net.port.field") lbl = "Port " + std::to_string(cfg_.listen_port);
    else if (k.id == "auth.server.field") lbl = auth_server_text_;
    else if (k.id == "auth.user.field") lbl = auth_user_text_.empty() ? "admin" : auth_user_text_;
    else if (k.id == "auth.pass.field") lbl = auth_show_pass_ ? auth_pass_text_ : std::string(auth_pass_text_.size(), '*');
    else if (k.id == "insp.label.field") lbl = label_edit_text_.empty() ? tr("Назва каналу", "Channel Label") : label_edit_text_;
    else if (k.kind == Kind::Dropdown) lbl += " v";
    if (foc) lbl += "|";
    Rect trc = r;
    if (k.icon != Icon::None) {
        const float ic_w = std::min(16.f, r.h - 2.f);
        c.draw_icon(k.icon, { r.x + 5.f, r.y, ic_w, r.h }, fg);
        trc.x += ic_w + 2.f;
        trc.w -= ic_w + 4.f;
    } else if (k.kind == Kind::Toggle && r.w >= 54.f && k.id.rfind("vb.slot.", 0) != 0) {
        trc.x += 10.f; trc.w -= 10.f;
    }
    c.text(trc, lbl, (k.kind == Kind::Cta || (k.kind == Kind::Segment && on)) ? Font::Bold : Font::Small, fg, Align::Center);
}

void StudioUi::draw_topbar(Canvas &c, const ThemePalette &p) {
    c.fill({ 0, 0, w_, 54.f }, p.bg_topbar);
    c.line(0, 53.5f, w_, 53.5f, p.border, 1.0f);

    /* Left: Circular monochrome CrossLink emblem + CrossLink + [Студія] badge matching web prototype */
    const Rect emb{ 14.f, 14.f, 24.f, 24.f };
    c.fill_rounded(emb, 12.f, p.cta_bg);
    const float bars[5] = { 5.f, 11.f, 7.f, 12.f, 4.f };
    for (int i = 0; i < 5; ++i) {
        const float bx = emb.x + 5.f + static_cast<float>(i) * 3.5f;
        const float bh = bars[i];
        c.line(bx, emb.y + 12.f - bh * 0.5f, bx, emb.y + 12.f + bh * 0.5f, p.cta_text, 1.8f);
    }
    c.text({ 44.f, 13.f, 76.f, 26.f }, "CrossLink", Font::Bold, p.text_primary);
    const Rect stag{ 118.f, 17.f, 48.f, 18.f };
    c.fill_rounded(stag, 5.f, p.bg_pill_track);
    c.stroke_rounded(stag, 5.f, p.border, 0.8f);
    c.text(stag, tr("Студія", "Studio"), Font::Small, p.text_secondary, Align::Center);

    /* Dark segmented capsule track + 60 FPS sliding active tab pill */
    const Rect tab_track{ 168.f, 9.f, topbar_tabs_w_ + 4.f, 34.f };
    c.fill_rounded(tab_track, 9.f, p.bg_pill_track);
    c.stroke_rounded(tab_track, 9.f, { 1.0f, 1.0f, 1.0f, 0.06f }, 1.0f);
    if (tab_pill_w_ > 10.f) {
        const Rect pill{ tab_pill_x_, 12.f, tab_pill_w_, 28.f };
        c.fill_gradient_v(pill, 7.f, { p.accent_blue.r, p.accent_blue.g, p.accent_blue.b, 0.28f },
                          { p.accent_blue.r, p.accent_blue.g, p.accent_blue.b, 0.16f });
        c.stroke_rounded(pill, 7.f, { p.accent_blue.r, p.accent_blue.g, p.accent_blue.b, 0.45f }, 1.0f);
    }

    /* Active scene badge (<Name>.clscene[*]) when topbar has room */
    const float gap_w = topbar_right_start_x_ - topbar_scene_end_x_ - 6.f;
    if (gap_w >= 100.f) {
        const float bw = std::min(gap_w, 210.f);
        const Rect sr{ topbar_scene_end_x_, 12.f, bw, 28.f };
        c.fill_rounded(sr, 7.f, p.bg_pill_track);
        c.stroke_rounded(sr, 7.f, scene_dirty_ ? p.amber : p.border, 0.9f);
        const std::string lbl = scene_name_ + ".clscene" + (scene_dirty_ ? "*" : "");
        c.text({ sr.x + 8.f, sr.y, sr.w - 16.f, sr.h }, lbl, Font::Small,
               scene_dirty_ ? p.amber : p.text_secondary, Align::Center);
    }

    for (const auto &k : controls_) if (k.zone == 1) draw_control(c, p, k);
}

void StudioUi::draw_tab_simple(Canvas &c, const ThemePalette &p) {
    const float pad = 16.f, top = 66.f;
    const float col_w = (w_ - pad * 3.f) * 0.5f;
    const float card_h = 266.f;

    /* ---- BLOCK 1: Server On-Air LAN Auto-Discovery ---- */
    const Rect b1{ pad, top, col_w, card_h };
    c.fill_shadow(b1, 12.f, 6.f, 2.f, 0.35f);
    c.fill_rounded(b1, 12.f, p.bg_card);
    c.stroke_rounded(b1, 12.f, p.border, 1.0f);
    c.text({ b1.x + 14.f, b1.y + 10.f, b1.w - 140.f, 20.f },
           tr("1. ДЖЕРЕЛО В ЕФІРІ (СЕРВЕР CHRONOOS)", "1. ON-AIR SOURCE (CHRONOOS SERVER)"),
           Font::Bold, p.text_secondary);

    /* Find best discovered server */
    const PeerInfo *srv = nullptr;
    for (const auto &pr : peers_) {
        if (pr.ip == cfg_.peer_ip) { srv = &pr; break; }
        if (!srv && pr.on_air_streaming) srv = &pr;
        if (!srv && pr.mode == 2u) srv = &pr;
    }
    const bool stream_live = (e_.running() && st_.rx_channels > 0u &&
                              (st_.state == EngineState::LiveL0BitExact || st_.state == EngineState::Live || st_.state == EngineState::Calibrating));
    const bool srv_on_air  = stream_live || (srv != nullptr && srv->on_air_streaming);

    const Rect badge{ b1.x + b1.w - 122.f, b1.y + 9.f, 108.f, 22.f };
    c.fill_rounded(badge, 6.f, srv_on_air ? p.green_soft : p.amber_soft);
    c.stroke_rounded(badge, 6.f, srv_on_air ? p.green : p.amber, 1.0f);
    c.text(badge, srv_on_air ? tr("● В ЕФІРІ", "● ON AIR") : tr("○ ОЧІКУВАННЯ", "○ STANDBY"),
           Font::Bold, srv_on_air ? p.green : p.amber, Align::Center);

    /* Discovered server summary banner */
    const Rect info_box{ b1.x + 14.f, b1.y + 38.f, b1.w - 28.f, 66.f };
    c.fill_rounded(info_box, 8.f, p.bg_inset);
    c.stroke_rounded(info_box, 8.f, srv_on_air ? p.green : p.border_subtle, 1.0f);

    std::string srv_title = tr("Пошук сервера ChronoOS у локальній мережі...", "Searching for ChronoOS server on LAN...");
    std::string srv_sub   = tr("Натисніть «ПУСК В ЕФІР» у вебпанелі :8080 або ChronoControl", "Press START ON-AIR in ChronoOS :8080 or ChronoControl");
    uint32_t disp_ch = st_.rx_channels > 0u ? st_.rx_channels : (srv != nullptr && srv->channels > 0u ? srv->channels : 64u);
    if (srv != nullptr) {
        srv_title = srv->name + " (" + srv->ip + ")";
        srv_sub   = (!srv->source_title.empty() ? srv->source_title : tr("Сервер готовий", "Server ready")) +
                    "  •  " + std::to_string(disp_ch) + tr(" каналів (ULAC-256 L0 24-біт)", " channels (ULAC-256 L0 24-bit)");
    } else if (!cfg_.peer_ip.empty()) {
        srv_title = tr("Сервер: ", "Server: ") + cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
        if (stream_live) {
            srv_sub = tr("Активний прийом потоку: ", "Receiving live stream: ") + std::to_string(st_.rx_channels) +
                      tr(" кан. • CSPL2 назв: ", " ch • CSPL2 names: ") + std::to_string(st_.stagebox.synced_names_count);
        }
    }
    c.text({ info_box.x + 12.f, info_box.y + 9.f, info_box.w - 24.f, 22.f }, srv_title, Font::Bold, p.text_primary);
    c.text({ info_box.x + 12.f, info_box.y + 34.f, info_box.w - 24.f, 20.f }, srv_sub, Font::Small, srv_on_air ? p.green : p.text_secondary);

    /* Compact live 1..N incoming channel activity bar at bottom of Block 1 */
    const Rect act_box{ b1.x + 14.f, b1.y + 190.f, b1.w - 28.f, 64.f };
    c.fill_rounded(act_box, 8.f, p.bg_inset);
    c.stroke_rounded(act_box, 8.f, p.border_subtle, 0.8f);
    const uint32_t bar_n = std::clamp<uint32_t>(disp_ch, 8u, 256u);
    char act_hdr[128];
    std::snprintf(act_hdr, sizeof(act_hdr), "%s 1..%u  |  %s: %u",
                  tr("Живі вхідні канали із сервера:", "Live incoming server channels:"),
                  static_cast<unsigned>(bar_n),
                  tr("Назви треків (CSPL2)", "Track names (CSPL2)"),
                  static_cast<unsigned>(st_.stagebox.synced_names_count));
    c.text({ act_box.x + 10.f, act_box.y + 4.f, act_box.w - 20.f, 16.f }, act_hdr, Font::Small, p.text_secondary);
    const float bars_x = act_box.x + 10.f, bars_y = act_box.y + 23.f, bars_w = act_box.w - 20.f, bars_h = 33.f;
    const uint32_t vis_bars = std::min<uint32_t>(bar_n, 64u);
    const uint32_t group_sz = std::max<uint32_t>(1u, bar_n / vis_bars);
    const float bw = bars_w / static_cast<float>(vis_bars);
    for (uint32_t bi = 0u; bi < vis_bars; ++bi) {
        const Rect bg_r{ bars_x + static_cast<float>(bi) * bw + 0.8f, bars_y, std::max(1.5f, bw - 1.6f), bars_h };
        c.fill(bg_r, p.bg_card);
        int16_t pk10 = -1200;
        if (!demo_mode_ && meters_.channels > 0u) {
            for (uint32_t g = 0u; g < group_sz; ++g) {
                const uint32_t ch = bi * group_sz + g;
                if (ch < meters_.channels && !(meters_.flags[ch] & kFlagGatedSilent)) {
                    pk10 = std::max(pk10, meters_.peak_db10[ch]);
                }
            }
        }
        const float fr = std::clamp((static_cast<float>(pk10) + 600.f) / 600.f, 0.f, 1.f);
        if (fr > 0.01f) {
            const float fh = bars_h * fr;
            c.fill({ bg_r.x, bars_y + bars_h - fh, bg_r.w, fh }, meter_color(pk10, p));
        }
    }

    /* ---- BLOCK 2: Physical Soundcard Output & DAW Return Stereo Pair ---- */
    const float rx = pad * 2.f + col_w;
    const Rect b2{ rx, top, col_w, card_h };
    c.fill_shadow(b2, 12.f, 6.f, 2.f, 0.35f);
    c.fill_rounded(b2, 12.f, p.bg_card);
    c.stroke_rounded(b2, 12.f, p.border, 1.0f);
    c.text({ b2.x + 14.f, b2.y + 10.f, b2.w - 28.f, 20.f },
           tr("2. ВИВІД ЗВУКУ НА КАРТУ ПК ТА ПОВЕРНЕННЯ З DAW", "2. PC SOUNDCARD OUTPUT & DAW MASTER RETURN"),
           Font::Bold, p.text_secondary);
    c.text({ b2.x + 14.f, b2.y + 36.f, b2.w - 28.f, 18.f },
           tr("Пристрій фізичного виводу звуку (колонки / навушники ПК):", "Physical audio output device (PC speakers / headphones):"),
           Font::Small, p.text_primary);
    c.text({ b2.x + 14.f, b2.y + 100.f, b2.w - 28.f, 18.f },
           tr("Брати звук для виводу з вихідних каналів DAW (CrossLink Out):", "Take audio for soundcard from DAW output channels (CrossLink Out):"),
           Font::Small, p.text_primary);
    c.text({ b2.x + 14.f, b2.y + 160.f, b2.w - 28.f, 18.f },
           tr("Вхідні шини DAW (1..256) і вихідні шини DAW (1..256) повністю розділені — 0% петлі!",
              "DAW Input (1..256) and DAW Output (1..256) buses are 100% split — ZERO feedback loop!"),
           Font::Small, p.green);
    c.text({ b2.x + 14.f, b2.y + 228.f, b2.w - 28.f, 18.f },
           tr("Налаштування карти й пари каналів автоматично зберігаються для наступних запусків.",
              "Selected soundcard & return channel pair are saved automatically across restarts."),
           Font::Small, p.text_muted);

    /* ---- BLOCK 3: Big CTA Banner + 3-Stage Live Signal Flow ---- */
    const Rect cta_card{ pad, top + 276.f, w_ - pad * 2.f, 72.f };
    c.fill_rounded(cta_card, 12.f, p.bg_card);
    c.stroke_rounded(cta_card, 12.f, st_.simple_on_air_active ? p.green : p.border, st_.simple_on_air_active ? 1.5f : 1.0f);
    c.text({ cta_card.x + 318.f, cta_card.y + 12.f, cta_card.w - 334.f, 22.f },
           st_.simple_on_air_active
               ? tr("ЕФІР АКТИВНИЙ: відкрийте BroadcastDAW -> Пристрій «CrossLink (256×256)» -> «+ Доріжки з ефіру»",
                    "ON-AIR ACTIVE: open BroadcastDAW -> Device 'CrossLink (256x256)' -> '+ Tracks from CrossLink'")
               : tr("Крок 2 із 3: натисніть «▶ ЗАПУСТИТИ ЕФІР», щоб прийняти всі канали в DAW і вивести Майстер на карту",
                    "Step 2 of 3: press '▶ START ON-AIR' to feed all channels into DAW and play Master on your soundcard"),
           Font::Bold, st_.simple_on_air_active ? p.green : p.text_primary);
    c.text({ cta_card.x + 318.f, cta_card.y + 38.f, cta_card.w - 334.f, 20.f },
           tr("Паралельно працює і для BroadcastDAW (Direct SHM 256×256), і для сторонніх ASIO DAW (CrossLink ASIO ULAC-256).",
              "Feeds both BroadcastDAW (Direct SHM 256x256) and third-party ASIO DAWs (CrossLink ASIO ULAC-256) simultaneously."),
           Font::Small, p.text_secondary);

    /* Bottom 3-Stage Live Signal-Flow Diagram */
    const float fy = top + 360.f;
    const float fh = std::max(140.f, h_ - fy - 44.f);
    const Rect flow_card{ pad, fy, w_ - pad * 2.f, fh };
    c.fill_rounded(flow_card, 12.f, p.bg_card);
    c.stroke_rounded(flow_card, 12.f, p.border, 1.0f);
    c.text({ flow_card.x + 14.f, flow_card.y + 8.f, flow_card.w - 28.f, 20.f },
           tr("НАСКРІЗНИЙ МОНІТОРИНГ ТРАКТУ (БЕЗ ПЕТЛІ ЗВОРОТНОГО ЗВ'ЯЗКУ)", "END-TO-END LOOP-FREE SIGNAL FLOW MONITOR"),
           Font::Bold, p.text_secondary);

    const float arrow_w = 34.f;
    const float stg_w = (flow_card.w - 28.f - arrow_w * 2.f) / 3.f;
    const float stg_y = flow_card.y + 34.f;
    const float stg_h = flow_card.h - 46.f;

    auto draw_lr_vu = [&](float vx, float vy, float vw, int16_t l_db10, int16_t r_db10) {
        const char *ch_nm[2] = { "L", "R" };
        const int16_t dbs[2] = { l_db10, r_db10 };
        for (int i = 0; i < 2; ++i) {
            const float ry_bar = vy + static_cast<float>(i) * 20.f;
            c.text({ vx, ry_bar, 16.f, 16.f }, ch_nm[i], Font::Mono, p.text_secondary);
            const Rect trk{ vx + 20.f, ry_bar + 3.f, vw - 78.f, 10.f };
            c.fill_rounded(trk, 3.f, p.bg_card);
            const float fr = std::clamp((static_cast<float>(dbs[i]) + 600.f) / 600.f, 0.f, 1.f);
            if (fr > 0.005f) {
                c.fill_rounded({ trk.x, trk.y, trk.w * fr, trk.h }, 3.f, meter_color(dbs[i], p));
            }
            char dbs_txt[24];
            if (dbs[i] <= -1100) std::snprintf(dbs_txt, sizeof(dbs_txt), "-inf dB");
            else std::snprintf(dbs_txt, sizeof(dbs_txt), "%.1f dB", static_cast<double>(dbs[i]) * 0.1);
            c.text({ vx + vw - 54.f, ry_bar, 54.f, 16.f }, dbs_txt, Font::Mono, p.text_secondary, Align::Right);
        }
    };

    /* Stage 1: Server -> DAW Inputs (1..N) */
    const Rect s1{ flow_card.x + 14.f, stg_y, stg_w, stg_h };
    c.fill_rounded(s1, 10.f, p.bg_inset);
    c.stroke_rounded(s1, 10.f, stream_live ? p.green : p.border_subtle, 1.2f);
    c.text({ s1.x + 12.f, s1.y + 8.f, s1.w - 24.f, 20.f },
           tr("1. Із сервера в DAW (Входи RX)", "1. Server -> DAW Inputs (RX)"), Font::Bold, p.text_primary);
    char s1_sub[128];
    std::snprintf(s1_sub, sizeof(s1_sub), "%s: %u %s  |  %.2f Мбіт/с",
                  tr("Активні", "Active"),
                  static_cast<unsigned>(stream_live ? st_.rx_channels : 0u),
                  tr("кан.", "ch"), st_.rx_wire_mbps);
    c.text({ s1.x + 12.f, s1.y + 30.f, s1.w - 24.f, 18.f }, s1_sub, Font::Small, stream_live ? p.green : p.text_muted);
    const int16_t s1_l = (!demo_mode_ && meters_.channels > 0u) ? meters_.peak_db10[0] : -1200;
    const int16_t s1_r = (!demo_mode_ && meters_.channels > 1u) ? meters_.peak_db10[1] : s1_l;
    draw_lr_vu(s1.x + 12.f, s1.y + stg_h - 48.f, s1.w - 24.f, s1_l, s1_r);

    c.text({ s1.x + s1.w, stg_y + stg_h * 0.42f, arrow_w, 24.f }, "──►", Font::Bold, p.accent_blue_txt, Align::Center);

    /* Stage 2: DAW Master Output (Channels X-Y) */
    const Rect s2{ s1.x + s1.w + arrow_w, stg_y, stg_w, stg_h };
    c.fill_rounded(s2, 10.f, p.bg_inset);
    c.stroke_rounded(s2, 10.f, (st_.daw_return_active || simple_direct_preview_) ? p.accent_blue : p.border_subtle, 1.2f);
    char s2_hdr[96];
    std::snprintf(s2_hdr, sizeof(s2_hdr), "%s (%s %u–%u)",
                  tr("2. Вихід Майстра з DAW", "2. DAW Master Return"),
                  tr("Кан", "Ch"),
                  static_cast<unsigned>(simple_ret_l_ + 1u),
                  static_cast<unsigned>(simple_ret_r_ + 1u));
    c.text({ s2.x + 12.f, s2.y + 8.f, s2.w - 24.f, 20.f }, s2_hdr, Font::Bold, p.text_primary);
    const std::string s2_sub = simple_direct_preview_
        ? tr("Режим тесту: пряме прослуховування сервера", "Test mode: direct server preview")
        : (st_.daw_return_active
               ? (st_.daw_direct_ready ? tr("Підключено: BroadcastDAW (256×256)", "Connected: BroadcastDAW (256x256)")
                                       : tr("Підключено: CrossLink ASIO DAW", "Connected: CrossLink ASIO DAW"))
               : tr("Очікування DAW (CrossLink 256×256 / ASIO)", "Waiting for DAW (CrossLink 256x256 / ASIO)"));
    c.text({ s2.x + 12.f, s2.y + 30.f, s2.w - 24.f, 18.f }, s2_sub, Font::Small,
           (st_.daw_return_active || simple_direct_preview_) ? p.accent_blue_txt : p.text_muted);
    draw_lr_vu(s2.x + 12.f, s2.y + stg_h - 48.f, s2.w - 24.f, st_.daw_return_peak_l_db10, st_.daw_return_peak_r_db10);

    c.text({ s2.x + s2.w, stg_y + stg_h * 0.42f, arrow_w, 24.f }, "──►", Font::Bold, p.green, Align::Center);

    /* Stage 3: Physical Soundcard Output */
    const Rect s3{ s2.x + s2.w + arrow_w, stg_y, stg_w, stg_h };
    c.fill_rounded(s3, 10.f, p.bg_inset);
    c.stroke_rounded(s3, 10.f, st_.simple_on_air_active ? p.green : p.border_subtle, 1.2f);
    c.text({ s3.x + 12.f, s3.y + 8.f, s3.w - 24.f, 20.f },
           tr("3. Фізичний вихід звукової карти", "3. Physical Soundcard Output"), Font::Bold, p.text_primary);
    const std::string dev_desc = (st_.device_info[0] != '\0' && std::strcmp(st_.device_info, "closed") != 0)
        ? std::string(st_.device_info)
        : ((simple_phys_idx_ < phys_outputs_.size()) ? phys_outputs_[simple_phys_idx_].label : std::string("Default"));
    c.text({ s3.x + 12.f, s3.y + 30.f, s3.w - 24.f, 18.f }, dev_desc, Font::Small,
           st_.simple_on_air_active ? p.green : p.text_muted);
    draw_lr_vu(s3.x + 12.f, s3.y + stg_h - 48.f, s3.w - 24.f, st_.phys_out_peak_l_db10, st_.phys_out_peak_r_db10);

    for (const auto &k : controls_) if (k.zone == 2) draw_control(c, p, k);
}

void StudioUi::draw_tab_routing(Canvas &c, const ThemePalette &p) {
    const float pad = 14.f, mat_y = 192.f, insp_w = insp_w_, mat_w = w_ - pad * 3.f - insp_w, mat_h = h_ - mat_y - 44.f;

    /* 1. Rich Spacious Device Slots & Clock Card (y = 60..148) with shadow, gradient & vector grip */
    const Rect slots_card{ pad, 60.f, w_ - pad * 2.f, 88.f };
    c.fill_shadow(slots_card, 10.f, 6.f, 2.f, 0.35f);
    c.fill_gradient_v(slots_card, 10.f, { p.bg_card.r + 0.02f, p.bg_card.g + 0.02f, p.bg_card.b + 0.025f, 1.0f }, p.bg_card);
    c.stroke_rounded(slots_card, 10.f, p.border, 1.0f);
    c.draw_icon(Icon::Grip, { slots_card.x + 6.f, slots_card.y + 4.f, 14.f, 20.f }, p.text_muted);
    c.text({ slots_card.x + 22.f, slots_card.y + 4.f, 260.f, 20.f },
           tr("Слоти пристроїв (6) і Годинник", "Device Slots (6) & Clock"), Font::Bold, p.text_primary);

    /* 2. Matrix Pro Card */
    const Rect mat_card{ pad, mat_y, mat_w, mat_h };
    c.fill_shadow(mat_card, 12.f, 6.f, 2.f, 0.35f);
    c.fill_gradient_v(mat_card, 12.f, { p.bg_card.r + 0.02f, p.bg_card.g + 0.02f, p.bg_card.b + 0.025f, 1.0f }, p.bg_card);
    c.stroke_rounded(mat_card, 12.f, p.border, 1.0f);
    c.draw_icon(Icon::Grip, { pad + 6.f, mat_y + 5.f, 14.f, 18.f }, p.text_muted);
    c.text({ pad + 22.f, mat_y + 5.f, mat_w - 34.f, 18.f },
           routing_fabric_scope_ ? tr("Поканальна Матриця Pro (512×512 · 60 FPS Canvas)", "Channel Matrix Pro (512×512 · 60 FPS Canvas)")
                                 : (vb_grid_mode_ ? tr("Поканальна Матриця Pro · Локальний ПК", "Channel Matrix Pro · Local PC")
                                                  : tr("Блочна матриця пристроїв (256×256)", "Block Device Matrix (256×256)")),
           Font::Bold, p.text_primary);

    /* LAN Fabric Node Topology Bar directly above the Matrix Canvas (guarded against right badge overlap) */
    if (vb_grid_mode_) {
        const Rect lan_bar{ pad + 6.f, mat_y + 26.f, mat_w - 12.f, 22.f };
        c.fill_rounded(lan_bar, 6.f, p.bg_inset);
        c.stroke_rounded(lan_bar, 6.f, p.border_subtle, 0.8f);
        const float avail_w = lan_bar.w - 104.f;
        if (avail_w > 180.f) {
            c.fill_rounded({ lan_bar.x + 8.f, lan_bar.y + 7.f, 7.f, 7.f }, 3.5f, p.green);
            c.text({ lan_bar.x + 18.f, lan_bar.y + 2.f, std::min(198.f, avail_w - 20.f), 18.f },
                   tr("chrono-xeon (.local) · 3 прис", "chrono-xeon (.local) · 3 dev"), Font::Small, p.text_primary);
        }
        if (avail_w > 416.f) {
            c.fill_rounded({ lan_bar.x + 224.f, lan_bar.y + 7.f, 7.f, 7.f }, 3.5f, p.accent_blue);
            c.text({ lan_bar.x + 234.f, lan_bar.y + 2.f, std::min(180.f, avail_w - 236.f), 18.f },
                   tr("studio-node (.local) · 4 прис", "studio-node (.local) · 4 dev"), Font::Small, p.text_secondary);
        }
        if (avail_w > 608.f) {
            c.fill_rounded({ lan_bar.x + 420.f, lan_bar.y + 7.f, 7.f, 7.f }, 3.5f, p.amber);
            c.text({ lan_bar.x + 430.f, lan_bar.y + 2.f, std::min(175.f, avail_w - 432.f), 18.f },
                   tr("obs-video-pc (.local) · 1 прис", "obs-video-pc (.local) · 1 dev"), Font::Small, p.text_secondary);
        }
        const Rect rcnt{ lan_bar.x + lan_bar.w - 94.f, lan_bar.y + 2.f, 88.f, 18.f };
        c.fill_rounded(rcnt, 5.f, p.green_soft);
        c.stroke_rounded(rcnt, 5.f, p.green, 0.8f);
        const size_t nroutes = matrix_pro_ ? matrix_pro_->routes().size() : e_.rack().patchbay().snapshot().count;
        c.text(rcnt, std::string(tr("Маршрутів: ", "Routes: ")) + std::to_string(nroutes), Font::Small, p.green, Align::Center);
    }

    /* Draggable border splitter indicator between Matrix and Inspector */
    if (!layout_locked_) {
        const float sx = splitter_rect_.x + splitter_rect_.w * 0.5f - 1.5f;
        const float sy = splitter_rect_.y + splitter_rect_.h * 0.5f - 24.f;
        c.fill_rounded({ sx, sy, 3.f, 48.f }, 1.5f, dragging_splitter_ ? p.accent_blue : p.border);
    }

    if (!vb_grid_mode_) {
        const uint32_t nb = 256u / bank_;
        const float mx = pad + 44.f, my = mat_y + 44.f;
        const float cw = std::floor((mat_w - 56.f) / static_cast<float>(nb));
        const float chh = std::floor((mat_h - 138.f) / static_cast<float>(nb));
        for (uint32_t i = 0; i < nb; ++i) {
            const std::string bl = std::to_string(i * bank_ + 1u);
            c.text({ mx + i * cw, mat_y + 26.f, cw - 2.f, 16.f }, bl, Font::Small, p.text_muted, Align::Center);
            c.text({ pad + 6.f, my + i * chh, 34.f, chh - 2.f }, bl, Font::Small, p.text_muted, Align::Right);
        }
    }

    /* 3. Right Inspector Card with shadow, gradient & vector icons */
    const float ix = pad * 2.f + mat_w;
    const Rect insp_card{ ix, mat_y, insp_w, mat_h };
    c.fill_shadow(insp_card, 12.f, 6.f, 2.f, 0.35f);
    c.fill_gradient_v(insp_card, 12.f, { p.bg_card.r + 0.02f, p.bg_card.g + 0.02f, p.bg_card.b + 0.025f, 1.0f }, p.bg_card);
    c.stroke_rounded(insp_card, 12.f, p.border, 1.0f);
    c.draw_icon(Icon::Grip, { ix + 6.f, mat_y + 10.f, 14.f, 20.f }, p.text_muted);
    c.text({ ix + 22.f, mat_y + 10.f, insp_w - 32.f, 20.f }, tr("Інспектор з'єднання та PFL", "Crosspoint Inspector & PFL"), Font::Bold, p.text_primary);
    c.line(ix + 10.f, mat_y + 34.f, ix + insp_w - 10.f, mat_y + 34.f, p.border_subtle, 1.0f);

    /* Selected Connection header + full non-clipped route chip */
    c.text({ ix + 14.f, mat_y + 42.f, insp_w - 124.f, 18.f }, tr("Вибране з'єднання", "Selected Route"), Font::Bold, p.text_primary);
    const Rect rchip{ ix + insp_w - 110.f, mat_y + 41.f, 96.f, 20.f };
    c.fill_rounded(rchip, 5.f, { p.accent_blue.r, p.accent_blue.g, p.accent_blue.b, 0.16f });
    c.text(rchip, "lan:" + std::to_string(sel_src_ch_) + " → daw:" + std::to_string(sel_dst_ch_), Font::Mono, p.accent_blue_txt, Align::Center);

    /* Trim slider readout + bar */
    c.text({ ix + 14.f, mat_y + 66.f, insp_w * 0.48f, 16.f }, tr("Гучність передачі:", "Route Trim:"), Font::Small, p.text_secondary);
    c.text({ ix + insp_w * 0.48f, mat_y + 66.f, insp_w * 0.52f - 14.f, 16.f },
           fmt("%+.1f дБ", insp_trim_db_) + (std::fabs(insp_trim_db_) < 0.05 ? " (Bit-Exact)" : ""), Font::Mono, p.text_primary, Align::Right);
    const Rect sbar{ ix + 14.f, mat_y + 85.f, insp_w - 28.f, 4.f };
    c.fill_rounded(sbar, 2.f, p.bg_inset);
    const float sfr = std::clamp(static_cast<float>((insp_trim_db_ + 60.0) / 72.0), 0.f, 1.f);
    c.fill_rounded({ sbar.x, sbar.y, sbar.w * sfr, sbar.h }, 2.f, p.accent_blue);

    /* PFL Safe Listen block (generous vertical spacing, ZERO overlap with buttons at mat_y + 218) */
    const float pfl_y = mat_y + 170.f;
    c.line(ix + 12.f, pfl_y, ix + insp_w - 12.f, pfl_y, p.border_subtle, 1.0f);
    c.draw_icon(Icon::Headphones, { ix + 12.f, pfl_y + 10.f, 16.f, 16.f }, p.accent_blue_txt);
    c.text({ ix + 32.f, pfl_y + 10.f, insp_w - 44.f, 16.f }, tr("Безпечне прослуховування (PFL)", "Safe PFL Listen"), Font::Bold, p.text_primary);
    c.text({ ix + 14.f, pfl_y + 28.f, insp_w - 28.f, 15.f }, tr("Тільки навушники ПК (без розриву ефіру)", "Headphones only — never interrupts broadcast"), Font::Small, p.text_muted);

    /* Custom Channel Name block (generous spacing, ZERO overlap with field at mat_y + 320) */
    const float lbl_y = mat_y + 290.f;
    c.line(ix + 12.f, lbl_y, ix + insp_w - 12.f, lbl_y, p.border_subtle, 1.0f);
    c.text({ ix + 14.f, lbl_y + 10.f, insp_w - 28.f, 16.f }, tr("Кастомна назва каналу (ASIO/OBS)", "Custom Channel Name (ASIO/OBS)"), Font::Small, p.text_secondary);

    /* Render all zone-2 controls */
    for (const auto &k : controls_) {
        if (k.zone != 2) continue;
        if (k.id == "vb.matrix.canvas") continue;
        draw_control(c, p, k);
        /* Overlay rich device slot content inside vb.slot.0..5 cards */
        if (k.id.rfind("vb.slot.", 0) == 0) {
            const int si = std::atoi(k.id.c_str() + 8);
            if (si >= 0 && si < 6) {
                static const char *kTitles[6] = { "Карта 1", "Система", "ASIO 256", "DAW", "OBS Tap", "Сцена" };
                static const char *kSubs[6]   = { "Аудіопристрій ОС", "Звук програм Windows", "CrossLink ASIO (DAW)", "Міст у CrossLink DAW", "Трансляція OBS Studio", "Мікрофони сцени (LAN)" };
                static const char *kFmts[6]   = { "ST 16", "ST 2", "ST 256", "ST 256", "ST 256", "M 256" };
                const Rect &r = k.rect;
                const std::string t = std::string(slot_collapsed_[si] ? "[+] " : "[-] ") + kTitles[si];
                c.text({ r.x + 10.f, r.y + 7.f, r.w - 62.f, 16.f }, t, Font::Bold, p.text_primary, Align::Left);
                const Rect fbg{ r.x + r.w - 50.f, r.y + 6.f, 42.f, 16.f };
                c.fill_rounded(fbg, 4.f, p.accent_blue_soft);
                c.text(fbg, kFmts[si], Font::Small, p.accent_blue_txt, Align::Center);
                const std::string sub = (si == 0 && !cfg_.physical_device.empty())
                                            ? cfg_.physical_device
                                            : ((si == 0 && !devices_.empty()) ? devices_[0] : std::string(kSubs[si]));
                c.text({ r.x + 10.f, r.y + 26.f, r.w - 20.f, 15.f }, sub, Font::Small, p.text_muted, Align::Left);
                /* Live horizontal green VU bar at bottom of slot card (honest real meters when demo_mode_ == false) */
                const Rect vu_bg{ r.x + 10.f, r.y + r.h - 8.f, r.w - 20.f, 3.5f };
                c.fill_rounded(vu_bg, 1.5f, p.bg_inset);
                float vu_fr = 0.0f;
                if (demo_mode_) {
                    vu_fr = 0.25f + 0.35f * (0.5f + 0.5f * std::sin(static_cast<float>(frames_) * 0.08f + static_cast<float>(si) * 1.1f));
                } else if (meters_.channels > 0u) {
                    const uint32_t ch_idx = static_cast<uint32_t>(si) * 2u;
                    int16_t pk10 = -600;
                    if (ch_idx < meters_.channels) pk10 = std::max(pk10, meters_.peak_db10[ch_idx]);
                    if (ch_idx + 1u < meters_.channels) pk10 = std::max(pk10, meters_.peak_db10[ch_idx + 1u]);
                    vu_fr = std::clamp((static_cast<float>(pk10) + 600.0f) / 600.0f, 0.0f, 1.0f);
                }
                if (vu_fr > 0.005f) {
                    c.fill_rounded({ vu_bg.x, vu_bg.y, vu_bg.w * vu_fr, vu_bg.h }, 1.5f, p.green);
                }
            }
        }
    }
    if (vb_grid_mode_ && matrix_pro_) {
        matrix_pro_->draw(c, p);
    }
    /* Live Drag-and-Drop Insertion Bar & Ghost Card when reordering Device Slots */
    if (drag_slot_pos_ >= 0 && drag_slot_active_ && drag_slot_insert_ >= 0) {
        static const char *kTitles[6] = { "Карта 1", "Система", "ASIO 256", "DAW", "OBS Tap", "Сцена" };
        const int si = slot_order_[drag_slot_pos_];
        const float ix_line = std::clamp(drag_slot_insert_x_, pad + 6.f, w_ - pad - 6.f);
        c.fill_rounded({ ix_line - 1.5f, 88.f, 3.f, 56.f }, 1.5f, p.accent_blue);
        c.fill_circle(ix_line, 88.f, 4.5f, p.accent_blue);
        c.fill_circle(ix_line, 144.f, 4.5f, p.accent_blue);
        const Rect ghost{ hover_x_ - 72.f, hover_y_ - 22.f, 144.f, 44.f };
        c.fill_shadow(ghost, 8.f, 10.f, 4.f, 0.55f);
        c.fill_rounded(ghost, 8.f, p.bg_card);
        c.stroke_rounded(ghost, 8.f, p.accent_blue, 1.8f);
        c.draw_icon(Icon::Grip, { ghost.x + 8.f, ghost.y + 13.f, 14.f, 18.f }, p.accent_blue);
        c.text({ ghost.x + 26.f, ghost.y + 12.f, ghost.w - 34.f, 20.f }, kTitles[si], Font::Bold, p.text_primary);
    }
}

void StudioUi::draw_tab_devices(Canvas &c, const ThemePalette &p) {
    const float pad = 16.f, top = 68.f, col_w = (w_ - pad * 3.f) * 0.5f, ch = h_ - top - 44.f;
    c.fill_rounded({ pad, top, col_w, ch }, 12.f, p.bg_card);
    c.stroke_rounded({ pad, top, col_w, ch }, 12.f, p.border, 1.0f);
    c.text({ pad + 14.f, top + 12.f, col_w - 28.f, 22.f }, tr("ФІЗИЧНІ АУДІОПРИСТРОЇ ПК", "PHYSICAL OS AUDIO DEVICES"), Font::Bold, p.text_secondary);
    c.text({ pad + 82.f, top + 86.f, 70.f, 28.f }, std::to_string(cfg_.physical_channels) + " ch", Font::Bold, p.text_primary, Align::Center);

    const float rx = pad * 2.f + col_w;
    c.fill_rounded({ rx, top, col_w, ch }, 12.f, p.bg_card);
    c.stroke_rounded({ rx, top, col_w, ch }, 12.f, p.border, 1.0f);
    c.text({ rx + 14.f, top + 12.f, col_w - 28.f, 22.f }, tr("ВІРТУАЛЬНІ ШИНИ ПРОГРАМ (SHM v2.1)", "VIRTUAL APP BUSES (SHM v2.1)"), Font::Bold, p.text_secondary);
    for (const auto &k : controls_) if (k.zone == 2) draw_control(c, p, k);
}

void StudioUi::draw_tab_server(Canvas &c, const ThemePalette &p) {
    const float pad = 16.f, top = 68.f, col_w = (w_ - pad * 3.f) * 0.5f, ch = h_ - top - 44.f;
    c.fill_rounded({ pad, top, col_w, ch }, 12.f, p.bg_card);
    c.stroke_rounded({ pad, top, col_w, ch }, 12.f, p.border, 1.0f);
    c.text({ pad + 14.f, top + 12.f, col_w - 28.f, 22.f }, tr("ВУЗЛИ LAN ТА АВТОРИЗАЦІЯ CHRONOOS", "LAN NODES & CHRONOOS SERVER AUTH"), Font::Bold, p.text_secondary);

    const float rx = pad * 2.f + col_w;
    c.fill_rounded({ rx, top, col_w, ch }, 12.f, p.bg_card);
    c.stroke_rounded({ rx, top, col_w, ch }, 12.f, p.border, 1.0f);
    const auto ss = e_.server().session();
    c.text({ rx + 14.f, top + 12.f, col_w - 28.f, 22.f },
           ss.connected ? ("CHRONOOS: " + ss.username + " [" + ss.role + "]") : tr("ПУЛЬТ КЕРУВАННЯ СЕРВЕРОМ", "CHRONOOS SERVER CONTROL"),
           Font::Bold, ss.connected ? p.green : p.text_secondary);
    for (const auto &k : controls_) if (k.zone == 2) draw_control(c, p, k);
}

void StudioUi::draw_tab_transport(Canvas &c, const ThemePalette &p) {
    const float pad = 16.f, top = 66.f, left_w = 590.f, top_h = 204.f;
    c.fill_rounded({ pad, top, left_w, top_h }, 12.f, p.bg_card);
    c.stroke_rounded({ pad, top, left_w, top_h }, 12.f, p.border, 1.0f);
    c.text({ pad + 12.f, top + 8.f, 300.f, 20.f }, tr("ПОТІК ULAC-256 ТА СИНХРОНІЗАЦІЯ", "ULAC-256 STREAM & SYNC"), Font::Bold, p.text_secondary);

    const float rx = pad * 2.f + left_w, rw = w_ - rx - pad;
    c.fill_rounded({ rx, top, rw, top_h }, 12.f, p.bg_card);
    c.stroke_rounded({ rx, top, rw, top_h }, 12.f, p.border, 1.0f);
    c.text({ rx + 12.f, top + 8.f, rw - 24.f, 20.f }, tr("MIDI HUB, CIEM2 ТА ПРЕСЕТИ", "MIDI HUB, CIEM2 & PRESETS"), Font::Bold, p.text_secondary);
    {
        const auto &ls = st_.lipsync;
        const char *prof = ls.shm_fresh
            ? (ls.video_profile_mode == LV_PROFILE_BROADCAST_HQ ? "HQ" : "ULL")
            : "IDLE";
        char ls_buf[96]{};
        std::snprintf(ls_buf, sizeof(ls_buf), "Bcast:%.1fms IEM:%.1fms [%s] AFV:%s",
                      static_cast<double>(ls.effective_delay_ms),
                      static_cast<double>(ls.stage_iem_delay_ms),
                      prof,
                      st_.afv_tally.master_enabled ? "ON" : "OFF");
        c.text({ rx + 302.f, top + 176.f, std::max(140.f, rw - 314.f), 20.f },
               ls_buf, Font::Mono, ls.auto_enabled ? p.green : p.text_muted, Align::Left);
    }

    const float my = top + top_h + 10.f, mh = h_ - my - 44.f;
    draw_meters_card(c, p, { pad, my, w_ - pad * 2.f, mh });
    for (const auto &k : controls_) if (k.zone == 2) draw_control(c, p, k);
}

void StudioUi::draw_meters_card(Canvas &c, const ThemePalette &p, Rect card) {
    c.fill_rounded(card, 12.f, p.bg_card);
    c.stroke_rounded(card, 12.f, p.border, 1.0f);
    c.text({ card.x + 12.f, card.y + 8.f, 120.f, 22.f }, tr("МІСТ РІВНІВ", "METER BRIDGE"), Font::Bold, p.text_secondary);
    const Rect area{ card.x + 12.f, card.y + 38.f, card.w - 24.f, card.h - 48.f };
    if (area.h < 20.f) return;
    int cols = 16, rows = 16;
    if (meter_view_ == 1) { cols = 32; rows = 8; }
    if (meter_view_ == 2) { cols = 256 / static_cast<int>(bank_); rows = static_cast<int>(bank_); }
    const float cw = area.w / cols, chh = area.h / rows;
    static std::vector<Rect> bg, green, amber, red;
    bg.clear(); green.clear(); amber.clear(); red.clear();
    for (uint32_t i = 0; i < 256u; ++i) {
        const int col = meter_view_ == 2 ? static_cast<int>(i / bank_) : static_cast<int>(i % cols);
        const int row = meter_view_ == 2 ? static_cast<int>(i % bank_) : static_cast<int>(i / cols);
        const Rect cell{ area.x + col * cw + 1.f, area.y + row * chh + 1.f, cw - 2.f, chh - 2.f };
        bg.push_back(cell);
        if (i < meters_.channels && !(meters_.flags[i] & kFlagGatedSilent)) {
            const float fr = std::clamp((static_cast<float>(meters_.peak_db10[i]) + 600.f) / 600.f, 0.f, 1.f);
            const Rect bar{ cell.x, cell.y + cell.h * 0.25f, cell.w * fr, cell.h * 0.75f };
            const Color mc = meter_color(meters_.peak_db10[i], p);
            (mc.r == p.red.r ? red : (mc.r == p.amber.r ? amber : green)).push_back(bar);
        }
    }
    c.fill_many(bg.data(), bg.size(), p.bg_inset);
    c.fill_many(green.data(), green.size(), p.green);
    c.fill_many(amber.data(), amber.size(), p.amber);
    c.fill_many(red.data(), red.size(), p.red);
}

void StudioUi::draw_popup(Canvas &c, const ThemePalette &p) {
    if (!popup_.open || popup_.items.empty()) return;
    const float ih = popup_.anchor.h > 10.f ? popup_.anchor.h : 26.f;
    const int total = static_cast<int>(popup_.items.size());
    const int vis = std::min<int>(total, DropdownPopup::kMaxVisible);
    const bool has_sb = total > vis;
    const Rect box{ popup_.anchor.x, popup_.anchor.y, popup_.anchor.w, ih * static_cast<float>(vis) + 8.f };
    c.fill_shadow(box, 10.f, 10.f, 4.f, 0.55f);
    c.fill_rounded(box, 10.f, p.bg_card);
    c.stroke_rounded(box, 10.f, p.accent_blue, 1.5f);
    const float item_w = box.w - (has_sb ? 16.f : 8.f);
    for (int row = 0; row < vis; ++row) {
        const int idx = popup_.scroll_offset + row;
        if (idx < 0 || idx >= total) break;
        const Rect ir{ box.x + 4.f, box.y + 4.f + static_cast<float>(row) * ih, item_w, ih - 2.f };
        if (idx == popup_.selected_index) c.fill_rounded(ir, 6.f, p.accent_blue_soft);
        c.text({ ir.x + 6.f, ir.y, ir.w - 10.f, ir.h }, popup_.items[static_cast<size_t>(idx)], Font::Small,
               idx == popup_.selected_index ? p.accent_blue_txt : p.text_primary, Align::Left);
    }
    if (has_sb) {
        const Rect sb_trk{ box.x + box.w - 9.f, box.y + 6.f, 5.f, box.h - 12.f };
        c.fill_rounded(sb_trk, 2.5f, p.bg_inset);
        const float th_h = std::max(18.f, sb_trk.h * static_cast<float>(vis) / static_cast<float>(total));
        const int max_sc = std::max(1, total - vis);
        const float th_y = sb_trk.y + (sb_trk.h - th_h) * (static_cast<float>(popup_.scroll_offset) / static_cast<float>(max_sc));
        c.fill_rounded({ sb_trk.x, th_y, sb_trk.w, th_h }, 2.5f, p.accent_blue);
    }
}

void StudioUi::draw_footer(Canvas &c, const ThemePalette &p) {
    const Rect hs{ 0, h_ - 34.f, w_, 34.f };
    c.fill(hs, p.bg_topbar);
    c.line(0, hs.y + 0.5f, w_, hs.y + 0.5f, p.border, 1.0f);
    char b[256];
    std::snprintf(b, sizeof(b), "Wire %.2f Mbps  |  Fill %.1f ms  |  RTT %.0f us  |  XRUN %llu  |  Scale %.0f%%",
                  st_.rx_wire_mbps > 0 ? st_.rx_wire_mbps : st_.tx_wire_mbps,
                  st_.fill_cur_ms, st_.rtt_us, static_cast<unsigned long long>(st_.xruns), ui_scale_ * 100.f);
    c.text({ 14.f, hs.y, 560.f, 34.f }, b, Font::Mono, p.text_secondary);
    c.text({ 580.f, hs.y, w_ - 594.f, 34.f }, toast_.empty() ? std::string(st_.message) : toast_, Font::Small, p.accent_blue_txt, Align::Right);
}

void StudioUi::draw(Canvas &c) {
    const ThemePalette p = pal();
    c.fill({ 0, 0, w_, h_ }, p.bg_canvas);
    draw_topbar(c, p);
    switch (tab_) {
    case StudioTab::SimpleAir: draw_tab_simple(c, p); break;
    case StudioTab::Routing:   draw_tab_routing(c, p); break;
    case StudioTab::Devices:   draw_tab_devices(c, p); break;
    case StudioTab::Server:    draw_tab_server(c, p); break;
    case StudioTab::Transport: draw_tab_transport(c, p); break;
    }
    /* Tactile Click Ripple Waves */
    for (const auto &rp : ripples_) {
        const float r = rp.max_r * (0.25f + rp.age * 0.95f);
        const Color rc{ 1.0f, 1.0f, 1.0f, std::clamp((1.0f - rp.age) * 0.28f, 0.0f, 0.28f) };
        c.stroke_rounded({ rp.x - r, rp.y - r, r * 2.f, r * 2.f }, r, rc, 1.5f);
    }
    draw_footer(c, p);
    /* Tactile Floating Toast Card with Countdown Progress Bar */
    if (!toast_.empty() && toast_ticks_ > 0) {
        const float tw = std::min(360.f, std::max(190.f, static_cast<float>(toast_.size()) * 6.8f + 28.f));
        const Rect trc{ w_ - tw - 16.f, h_ - 78.f, tw, 36.f };
        c.fill_rounded(trc, 9.f, p.bg_card);
        c.stroke_rounded(trc, 9.f, p.border, 1.0f);
        c.fill_rounded({ trc.x, trc.y + 2.f, 4.f, trc.h - 4.f }, 2.f, p.green);
        c.text({ trc.x + 12.f, trc.y + 4.f, trc.w - 18.f, trc.h - 10.f }, toast_, Font::Small, p.text_primary, Align::Left);
        const float frac = std::clamp(static_cast<float>(toast_ticks_) / 240.f, 0.f, 1.f);
        c.fill({ trc.x + 4.f, trc.y + trc.h - 3.f, (trc.w - 8.f) * frac, 2.5f }, p.accent_blue);
    }
    draw_popup(c, p);
}

/* ============================ SCENE FILE MANAGEMENT (.clscene) ============================ */
std::string StudioUi::window_title_utf8() const {
    return "CrossLink Studio — " + scene_name_ + (scene_dirty_ ? "*" : "");
}

bool StudioUi::key_shortcut(char ch, bool cmd_or_ctrl, bool shift) {
    if (!cmd_or_ctrl || !focus_.empty()) return false;
    const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (up == 'N') { action_scene_new(); return true; }
    if (up == 'O') { action_scene_open(); return true; }
    if (up == 'S') { action_scene_save(shift); return true; }
    return false;
}

void StudioUi::new_scene_reset() {
    e_.tx_patch().clear();
    e_.rx_patch().clear();
    e_.rack().patchbay().clear();
    if (matrix_pro_) matrix_pro_->clear_routes();
    for (int i = 0; i < 6; ++i) {
        slot_order_[i] = i;
        slot_collapsed_[i] = false;
    }
    scene_name_ = tr("Без назви", "Untitled");
    scene_path_.clear();
    scene_dirty_ = false;
    demo_mode_ = false;
    if (matrix_pro_) matrix_pro_->set_demo_mode(false);
    ++ui_op_epoch_;
    say(tr("Нова чиста сцена (матрицю очищено)", "New clean scene (matrix cleared)"));
    build();
}

bool StudioUi::save_scene_to(const std::string &utf8_path, std::string &err) {
    namespace fs = std::filesystem;
    if (utf8_path.empty()) { err = "empty scene path"; return false; }
    const fs::path dst = lanvid::fs::utf8_to_path(utf8_path);
    std::error_code ec;
    if (!dst.parent_path().empty()) fs::create_directories(dst.parent_path(), ec);

    std::ostringstream o;
    o << std::setprecision(7);
    o << "# CrossLink Scene v2 (.clscene)\n";
    o << "MASTER_CLOCK\t" << static_cast<uint32_t>(e_.rack().master_clock_slot()) << "\n";
    o << "LOOP_GUARD\t" << (e_.rack().patchbay().loop_guard_enabled() ? 1 : 0) << "\n";
    o << "SLOTS_ORDER";
    for (int i = 0; i < 6; ++i) o << "\t" << slot_order_[i];
    o << "\nSLOTS_COLLAPSED";
    for (int i = 0; i < 6; ++i) o << "\t" << (slot_collapsed_[i] ? 1 : 0);
    o << "\n";

    /* Full 256-ch TX & RX PatchMaps */
    const auto tx = e_.tx_patch().snapshot();
    const auto rx = e_.rx_patch().snapshot();
    for (uint32_t d = 0u; d < kPatchCh; ++d) {
        if (tx.src[d] != -1) o << "TX_PATCH\t" << d << "\t" << tx.src[d] << "\n";
        if (rx.src[d] != -1) o << "RX_PATCH\t" << d << "\t" << rx.src[d] << "\n";
    }
    for (uint32_t w = 0u; w < kPatchCh / 64u; ++w) {
        if (tx.mute[w] != 0u) o << "TX_MUTE\t" << w << "\t" << tx.mute[w] << "\n";
        if (tx.solo[w] != 0u) o << "TX_SOLO\t" << w << "\t" << tx.solo[w] << "\n";
        if (rx.mute[w] != 0u) o << "RX_MUTE\t" << w << "\t" << rx.mute[w] << "\n";
        if (rx.solo[w] != 0u) o << "RX_SOLO\t" << w << "\t" << rx.solo[w] << "\n";
    }

    /* LocalPatchbay routes (with trim dB & flags/phase) */
    const auto pb = e_.rack().patchbay().snapshot();
    for (uint32_t i = 0u; i < pb.count; ++i) {
        const auto &rt = pb.routes[i];
        o << "PB_ROUTE\t" << static_cast<uint32_t>(rt.src_dev_id)
          << "\t" << rt.src_ch
          << "\t" << static_cast<uint32_t>(rt.dst_dev_id)
          << "\t" << rt.dst_ch
          << "\t" << static_cast<int>(rt.gain_db_x10)
          << "\t" << static_cast<uint32_t>(rt.flags) << "\n";
    }

    /* ClMatrixCanvas 256x256 routes & channel names */
    if (matrix_pro_) {
        for (const auto &r : matrix_pro_->routes()) {
            if (!r.active) continue;
            o << "MX_ROUTE\t" << r.src_ch
              << "\t" << r.dst_ch
              << "\t" << r.gain_db
              << "\t" << (r.muted ? 1 : 0)
              << "\t" << (r.phase_invert ? 1 : 0) << "\n";
        }
        const auto &sn = matrix_pro_->src_names();
        for (size_t i = 0u; i < sn.size(); ++i) {
            if (!sn[i].empty()) o << "SRC_NAME\t" << i << "\t" << sn[i] << "\n";
        }
        const auto &dn = matrix_pro_->dst_names();
        for (size_t i = 0u; i < dn.size(); ++i) {
            if (!dn[i].empty()) o << "DST_NAME\t" << i << "\t" << dn[i] << "\n";
        }
    }

    /* Embedded EngineConfig section */
    o << "BEGIN_PRESET\n" << preset_to_text(e_.config(), tx, rx) << "END_PRESET\n";

    const fs::path tmp = lanvid::fs::utf8_to_path(utf8_path + ".tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) { err = "cannot write scene file: " + utf8_path; return false; }
        const std::string data = o.str();
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.flush();
        if (!f.good()) { err = "flush failed"; return false; }
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(dst, ec);
        ec.clear();
        fs::rename(tmp, dst, ec);
        if (ec) { err = "atomic rename failed: " + ec.message(); return false; }
    }

    scene_path_ = utf8_path;
    const std::string stem = lanvid::fs::path_to_utf8(dst.stem());
    scene_name_ = stem.empty() ? "Scene" : stem;
    scene_dirty_ = false;
    ++ui_op_epoch_;
    return true;
}

bool StudioUi::load_scene_from(const std::string &utf8_path, std::string &err) {
    namespace fs = std::filesystem;
    if (utf8_path.empty()) { err = "empty scene path"; return false; }
    auto f = lanvid::fs::open_ifstream_utf8(utf8_path, std::ios::binary);
    if (!f) { err = "cannot open scene: " + utf8_path; return false; }
    std::ostringstream ss;
    ss << f.rdbuf();
    const std::string raw = ss.str();

    /* Support legacy .clnk preset files transparently */
    if (raw.rfind("# CrossLink preset v2", 0) == 0) {
        EngineConfig nc = e_.config();
        PatchMap tx{}, rx{};
        if (!preset_from_text(raw, nc, tx, rx, err)) return false;
        e_.set_config(nc);
        cfg_ = e_.config();
        e_.tx_patch().load(tx);
        e_.rx_patch().load(rx);
        scene_path_ = utf8_path;
        scene_name_ = lanvid::fs::path_to_utf8(lanvid::fs::utf8_to_path(utf8_path).stem());
        scene_dirty_ = false;
        demo_mode_ = false;
        if (matrix_pro_) matrix_pro_->set_demo_mode(false);
        ++ui_op_epoch_;
        build();
        return true;
    }

    if (raw.rfind("# CrossLink Scene v2", 0) != 0) {
        err = "unrecognized scene format";
        return false;
    }

    auto split_t = [](const std::string &ln) {
        std::vector<std::string> cols;
        size_t s = 0u;
        while (s <= ln.size()) {
            const size_t t = ln.find('\t', s);
            if (t == std::string::npos) { cols.push_back(ln.substr(s)); break; }
            cols.push_back(ln.substr(s, t - s));
            s = t + 1u;
        }
        return cols;
    };

    PatchMap tx{}, rx{};
    for (uint32_t d = 0u; d < kPatchCh; ++d) { tx.src[d] = -1; rx.src[d] = -1; }
    e_.rack().patchbay().clear();
    if (matrix_pro_) matrix_pro_->clear_routes();

    std::istringstream iss(raw);
    std::string line;
    bool in_preset = false;
    std::ostringstream preset_buf;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "BEGIN_PRESET") { in_preset = true; continue; }
        if (line == "END_PRESET") { in_preset = false; continue; }
        if (in_preset) { preset_buf << line << "\n"; continue; }
        if (line.empty() || line[0] == '#') continue;
        const auto cols = split_t(line);
        if (cols[0] == "MASTER_CLOCK" && cols.size() >= 2u) {
            e_.rack().set_master_clock_slot(static_cast<uint8_t>(std::strtoul(cols[1].c_str(), nullptr, 10)));
        } else if (cols[0] == "LOOP_GUARD" && cols.size() >= 2u) {
            const bool lg = (std::strtoul(cols[1].c_str(), nullptr, 10) != 0u);
            e_.rack().patchbay().set_loop_guard(lg);
            if (matrix_pro_) matrix_pro_->set_loop_guard(lg);
        } else if (cols[0] == "SLOTS_ORDER" && cols.size() >= 7u) {
            for (int i = 0; i < 6; ++i) slot_order_[i] = std::clamp(std::atoi(cols[static_cast<size_t>(i + 1)].c_str()), 0, 5);
        } else if (cols[0] == "SLOTS_COLLAPSED" && cols.size() >= 7u) {
            for (int i = 0; i < 6; ++i) slot_collapsed_[i] = (std::atoi(cols[static_cast<size_t>(i + 1)].c_str()) != 0);
        } else if (cols[0] == "TX_PATCH" && cols.size() >= 3u) {
            const uint32_t d = static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10));
            if (d < kPatchCh) tx.src[d] = static_cast<int16_t>(std::strtol(cols[2].c_str(), nullptr, 10));
        } else if (cols[0] == "RX_PATCH" && cols.size() >= 3u) {
            const uint32_t d = static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10));
            if (d < kPatchCh) rx.src[d] = static_cast<int16_t>(std::strtol(cols[2].c_str(), nullptr, 10));
        } else if (cols[0] == "TX_MUTE" && cols.size() >= 3u) {
            const uint32_t w = static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10));
            if (w < kPatchCh / 64u) tx.mute[w] = std::strtoull(cols[2].c_str(), nullptr, 10);
        } else if (cols[0] == "TX_SOLO" && cols.size() >= 3u) {
            const uint32_t w = static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10));
            if (w < kPatchCh / 64u) tx.solo[w] = std::strtoull(cols[2].c_str(), nullptr, 10);
        } else if (cols[0] == "RX_MUTE" && cols.size() >= 3u) {
            const uint32_t w = static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10));
            if (w < kPatchCh / 64u) rx.mute[w] = std::strtoull(cols[2].c_str(), nullptr, 10);
        } else if (cols[0] == "RX_SOLO" && cols.size() >= 3u) {
            const uint32_t w = static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10));
            if (w < kPatchCh / 64u) rx.solo[w] = std::strtoull(cols[2].c_str(), nullptr, 10);
        } else if (cols[0] == "PB_ROUTE" && cols.size() >= 7u) {
            LocalRouteEntry ent{};
            ent.src_dev_id  = static_cast<uint8_t>(std::strtoul(cols[1].c_str(), nullptr, 10));
            ent.src_ch      = static_cast<uint16_t>(std::strtoul(cols[2].c_str(), nullptr, 10));
            ent.dst_dev_id  = static_cast<uint8_t>(std::strtoul(cols[3].c_str(), nullptr, 10));
            ent.dst_ch      = static_cast<uint16_t>(std::strtoul(cols[4].c_str(), nullptr, 10));
            ent.gain_db_x10 = static_cast<int16_t>(std::strtol(cols[5].c_str(), nullptr, 10));
            ent.flags       = static_cast<uint8_t>(std::strtoul(cols[6].c_str(), nullptr, 10));
            (void)e_.rack().patchbay().add_route(ent, true);
        } else if (cols[0] == "MX_ROUTE" && cols.size() >= 6u && matrix_pro_) {
            const uint32_t s = static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10));
            const uint32_t d = static_cast<uint32_t>(std::strtoul(cols[2].c_str(), nullptr, 10));
            const float g = std::strtof(cols[3].c_str(), nullptr);
            const bool m = (std::strtoul(cols[4].c_str(), nullptr, 10) != 0u);
            const bool ph = (std::strtoul(cols[5].c_str(), nullptr, 10) != 0u);
            (void)matrix_pro_->set_route(s, d, true, g, ph, m);
        } else if (cols[0] == "SRC_NAME" && cols.size() >= 3u && matrix_pro_) {
            matrix_pro_->set_src_name(static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10)), cols[2]);
        } else if (cols[0] == "DST_NAME" && cols.size() >= 3u && matrix_pro_) {
            matrix_pro_->set_dst_name(static_cast<uint32_t>(std::strtoul(cols[1].c_str(), nullptr, 10)), cols[2]);
        }
    }

    e_.tx_patch().load(tx);
    e_.rx_patch().load(rx);
    const std::string ptxt = preset_buf.str();
    if (!ptxt.empty()) {
        EngineConfig nc = e_.config();
        PatchMap dummy_tx{}, dummy_rx{};
        std::string perr;
        if (preset_from_text(ptxt, nc, dummy_tx, dummy_rx, perr)) {
            if (nc.source == AudioSource::TestGenerator) nc.source = AudioSource::VirtualDriver;
            e_.set_config(nc);
            cfg_ = e_.config();
        }
    }

    scene_path_ = utf8_path;
    const std::string stem = lanvid::fs::path_to_utf8(lanvid::fs::utf8_to_path(utf8_path).stem());
    scene_name_ = stem.empty() ? "Scene" : stem;
    scene_dirty_ = false;
    demo_mode_ = false;
    if (matrix_pro_) matrix_pro_->set_demo_mode(false);
    ++ui_op_epoch_;
    build();
    return true;
}

void StudioUi::handle_dropped_files(const std::vector<std::string> &utf8_paths) {
    for (const auto &p : utf8_paths) {
        if (p.empty()) continue;
        std::string ext = lanvid::fs::path_to_utf8(lanvid::fs::utf8_to_path(p).extension());
        for (char &ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (ext == ".clscene" || ext == ".json" || ext == ".clnk") {
            std::string err;
            if (load_scene_from(p, err)) {
                say(std::string(tr("Сцену завантажено: ", "Loaded scene: ")) + scene_name_);
                return;
            }
            say(std::string(tr("Помилка сцени: ", "Scene error: ")) + err);
        }
    }
}

void StudioUi::action_scene_new() {
    close_dropdown();
    new_scene_reset();
}

void StudioUi::action_scene_open() {
    close_dropdown();
    if (!open_file_picker_) return;
    const std::string init_dir = lanvid::fs::user_documents_dir("CrossLink/Scenes");
    const std::string chosen = open_file_picker_(
        tr("Відкрити сцену CrossLink", "Open CrossLink Scene"),
        "CrossLink Scene (*.clscene;*.json;*.clnk)", "*.clscene;*.json;*.clnk", init_dir.c_str());
    if (!chosen.empty()) {
        std::string err;
        if (load_scene_from(chosen, err)) say(std::string(tr("Сцену відкрито: ", "Opened scene: ")) + scene_name_);
        else say(std::string(tr("Помилка відкриття: ", "Open failed: ")) + err);
    }
}

void StudioUi::action_scene_save(bool force_save_as) {
    close_dropdown();
    std::string dst = (!force_save_as && !scene_path_.empty()) ? scene_path_ : std::string{};
    if (dst.empty() && save_file_picker_) {
        const std::string init_dir = lanvid::fs::user_documents_dir("CrossLink/Scenes");
        const std::string def_name = (scene_name_.empty() || scene_name_ == "Без назви" || scene_name_ == "Untitled")
            ? "StudioScene.clscene" : (scene_name_ + ".clscene");
        dst = save_file_picker_(
            tr("Зберегти сцену CrossLink", "Save CrossLink Scene"), def_name.c_str(),
            "CrossLink Scene (*.clscene;*.json)", "*.clscene;*.json", "clscene", init_dir.c_str());
    }
    if (!dst.empty()) {
        std::string err;
        if (save_scene_to(dst, err)) say(std::string(tr("Сцену збережено: ", "Saved scene: ")) + scene_name_ + ".clscene");
        else say(std::string(tr("Помилка збереження: ", "Save failed: ")) + err);
    }
}

} /* namespace crosslink::ui */
