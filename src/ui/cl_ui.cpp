#include "cl_ui.hpp"

#include "cl_audio_io.hpp"
#include "cl_net_util.hpp"
#include "cl_preset.hpp"
#include "crosslink/cl_virtual_shm.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#if defined(_WIN32)
#include <windows.h>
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
#if defined(_WIN32)
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((d + "\\*.clnk").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { v.emplace_back(fd.cFileName); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    if (DIR *dp = opendir(d.c_str())) {
        while (dirent *e = readdir(dp)) {
            const std::string n = e->d_name;
            if (n.size() > 5u && n.compare(n.size() - 5u, 5u, ".clnk") == 0) v.push_back(n);
        }
        closedir(dp);
    }
#endif
    std::sort(v.begin(), v.end());
    return v;
}

Color state_color(EngineState s, const ThemePalette &p) {
    switch (s) {
    case EngineState::LiveL0BitExact:
    case EngineState::Live:       return p.green;
    case EngineState::FecHealing:
    case EngineState::Concealing: return p.amber;
    case EngineState::Calibrating:return p.accent_blue;
    case EngineState::LinkGap:
    case EngineState::Error:      return p.red;
    default:                      return p.text_muted;
    }
}

Color meter_color(int16_t db10, const ThemePalette &p) {
    if (db10 >= -10) return p.red;
    if (db10 >= -120) return p.amber;
    return p.green;
}

} /* namespace */

ThemePalette dark_studio_palette() noexcept {
    return ThemePalette{
        hex(0x1F1F1F), hex(0x1F1F1F), hex(0x262626), hex(0x2D2D30), hex(0x18181A),
        hex(0x2B2B2E), hex(0x434446), hex(0x343438), hex(0x2D2D31),
        hex(0xF2F2F7), hex(0xA8A8AC), hex(0x78787E),
        hex(0xECECEC), hex(0xFFFFFF), hex(0x18181A),
        hex(0x2B2B2E), hex(0x36363A), hex(0x3B3B40),
        hex(0x6490E2), hex(0x27344A), hex(0x88B2FF),
        hex(0x68CE67), hex(0x1F3524),
        hex(0xE5A043), hex(0x3D2E1B),
        hex(0xF25F5C), hex(0x3D2223),
        hex(0xA46CF5), hex(0x312445)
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

StudioUi::StudioUi(Engine &e) : e_(e) {
    cfg_ = e_.config();
    peer_text_ = cfg_.peer_ip.empty() ? std::string() : cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
    name_text_ = cfg_.node_name;
    refresh_lists();
    layout(raw_w_, raw_h_);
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
    popup_.anchor = anchor;
    popup_.items = std::move(items);
    popup_.selected_index = selected;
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
    case StudioTab::Routing:   build_tab_routing(); break;
    case StudioTab::Devices:   build_tab_devices(); break;
    case StudioTab::Server:    build_tab_server(); break;
    case StudioTab::Transport: build_tab_transport(); break;
    }
}

/* ============================ TOPBAR (54px) ============================ */
void StudioUi::build_topbar() {
    const float y = 10.f, h = 34.f;
    /* Primary Output Dropdown + Monitor Mute (left of center tabs) */
    const float out_x = 186.f, out_w = 136.f;
    add("topbar.primary_out", tr("Вихід ПК", "PC Output"), Kind::Dropdown, 1, { out_x, y, out_w, h }, [this, out_x, y, h]() {
        devices_ = AudioIo::list_devices();
        if (devices_.empty()) devices_.push_back("System default");
        open_dropdown("topbar.primary_out", { out_x, y + h + 4.f, 220.f, 28.f }, devices_,
                      static_cast<int>(primary_out_idx_), [this](int idx) {
            primary_out_idx_ = static_cast<size_t>(idx);
            const std::string dev = devices_[primary_out_idx_];
            std::string err;
            (void)e_.rack().set_primary_output(dev, cfg_.physical_backend, 2u, cfg_.sample_rate, err);
            e_.rack().patchbay().set_monitor_pair(kDevIdLanTrunk, 0u, 1u, e_.rack().primary_output_slot());
            ++ui_op_epoch_;
            say(std::string(tr("Вихід звуку: ", "Primary Output: ")) + dev);
        });
    });
    add("topbar.mon_mute", "M", Kind::Toggle, 1, { out_x + out_w + 4.f, y, 28.f, h }, [this]() {
        mon_muted_ = !mon_muted_;
        ++ui_op_epoch_;
        say(mon_muted_ ? tr("Монітор вимкнено", "Monitor muted") : tr("Монітор увімкнено", "Monitor active"));
    }, [this]() { return mon_muted_; });

    /* Centered 4-tab segmented pill (h=34px) */
    const float tab_w = 106.f, tab_gap = 4.f;
    const float total_tw = 4.f * tab_w + 3.f * tab_gap;
    const float tx0 = std::max(366.f, (w_ - total_tw) * 0.5f - 28.f);
    const char *ua_tabs[4] = { "Маршрути", "Пристрої ПК", "Сервер і LAN", "Мережа/Рівні" };
    const char *en_tabs[4] = { "Routing", "Devices", "Server & LAN", "Transport" };
    const char *tab_ids[4] = { "tab.routing", "tab.devices", "tab.server", "tab.transport" };
    for (int i = 0; i < 4; ++i) {
        add(tab_ids[i], tr(ua_tabs[i], en_tabs[i]), Kind::Segment, 1,
            { tx0 + static_cast<float>(i) * (tab_w + tab_gap), y + 2.f, tab_w, h - 4.f },
            [this, i]() { close_dropdown(); tab_ = static_cast<StudioTab>(i); build(); ++ui_op_epoch_; },
            [this, i]() { return tab_ == static_cast<StudioTab>(i); }, nullptr, 7.0f);
    }

    /* Right utilities: Scale (-/+), Theme, Lang, Update, CTA START/STOP */
    float rx = w_ - 12.f;
    const float cta_w = 88.f; rx -= cta_w;
    add("session.startstop", e_.running() ? tr("СТОП", "STOP") : tr("СТАРТ", "START"), Kind::Cta, 1, { rx, y, cta_w, h }, [this]() {
        if (e_.running()) { e_.stop(); say(tr("Зупинено", "Stopped")); }
        else {
            cfg_ = e_.config();
            if (!e_.start(cfg_)) say(std::string("Start failed: ") + e_.status().message);
            else say(tr("Запущено", "Started"));
        }
    }, [this]() { return e_.running(); });

    rx -= 4.f + 56.f;
    add("suite.update.check", "Upd", Kind::Button, 1, { rx, y, 56.f, h }, [this]() {
        const auto st = suite_upd_.status();
        ++ui_op_epoch_;
        if (e_.server().session().on_air_locked) say(tr("Режим ефіру ON AIR: оновлення на паузі", "Quiet Show Mode: paused while ON AIR"));
        else if (st.update_available) say("Suite v" + st.latest_version + " (Ed25519 OK)");
        else say("Suite v" + st.current_version + " OK");
    });

    rx -= 4.f + 36.f;
    add("ui.lang.toggle", lang_ == UiLang::UA ? "UA" : "EN", Kind::Button, 1, { rx, y, 36.f, h }, [this]() {
        set_lang(lang_ == UiLang::UA ? UiLang::EN : UiLang::UA);
        say(lang_ == UiLang::UA ? "Мова: Українська" : "Language: English");
    });

    rx -= 4.f + 54.f;
    const char *th_lbl = theme_mode_ == ThemeMode::Auto ? tr("Авто", "Auto") : (theme_mode_ == ThemeMode::Light ? tr("Світл", "Light") : tr("Темн", "Dark"));
    add("ui.theme.cycle", th_lbl, Kind::Button, 1, { rx, y, 54.f, h }, [this]() {
        theme_mode_ = static_cast<ThemeMode>((static_cast<int>(theme_mode_) + 1) % 3);
        build();
        ++ui_op_epoch_;
        say(theme_mode_ == ThemeMode::Auto ? tr("Тема: Системна", "Theme: Auto") : (theme_mode_ == ThemeMode::Light ? tr("Тема: Світла", "Theme: Light") : tr("Тема: Темна", "Theme: Dark")));
    });

    rx -= 4.f + 26.f;
    add("ui.scale.plus", "+", Kind::Button, 1, { rx, y, 26.f, h }, [this]() { set_ui_scale(ui_scale_ + 0.125f); });
    rx -= 2.f + 26.f;
    add("ui.scale.minus", "-", Kind::Button, 1, { rx, y, 26.f, h }, [this]() { set_ui_scale(ui_scale_ - 0.125f); });
}

/* ============================ TAB 1: ROUTING (VB-GRID) ============================ */
void StudioUi::build_tab_routing() {
    const float pad = 14.f;
    /* Row 1: Slot Rack Bar (y = 60, h = 30) — 6 hardware/virtual slots + MASTER CLOCK selector */
    const float rack_y = 60.f, rack_h = 30.f;
    static const char *kSlotNames[6] = { "ASIO1 16ch", "WDM1 2ch", "VASIO 64ch", "DAW 64ch", "OBS 256ch", "LAN1 Xeon" };
    static const uint8_t kSlotDevIds[6] = { 3u, 4u, 0u, 1u, 2u, kDevIdLanTrunk };
    const float clk_w = 132.f;
    const float rack_avail = w_ - pad * 2.f - clk_w - 8.f;
    const float slot_gap = 6.f;
    const float slot_w = std::floor((rack_avail - 5.f * slot_gap) / 6.f);
    const uint8_t master_slot = e_.rack().master_clock_slot();
    for (int i = 0; i < 6; ++i) {
        const uint8_t did = kSlotDevIds[i];
        std::string slbl = std::string(slot_collapsed_[i] ? "[+] " : "[-] ") + kSlotNames[i];
        if (master_slot == did) slbl = "* " + slbl;
        add("vb.slot." + std::to_string(i), slbl, Kind::Toggle, 2,
            { pad + static_cast<float>(i) * (slot_w + slot_gap), rack_y, slot_w, rack_h },
            [this, i]() {
                slot_collapsed_[i] = !slot_collapsed_[i];
                build();
                ++ui_op_epoch_;
                say(std::string(kSlotNames[i]) + (slot_collapsed_[i] ? tr(" згорнуто", " collapsed") : tr(" розгорнуто", " expanded")));
            },
            [this, i]() { return !slot_collapsed_[i]; }, nullptr, 7.0f);
    }
    const float clk_x = w_ - pad - clk_w;
    add("vb.clock.master", tr("★ МАЙСТЕР", "★ MASTER CLK"), Kind::Dropdown, 2, { clk_x, rack_y, clk_w, rack_h }, [this, clk_x, rack_y, rack_h]() {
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
        open_dropdown("vb.clock.master", { clk_x - 38.f, rack_y + rack_h + 4.f, 170.f, 26.f }, opts, cur, [this, opts](int idx) {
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
    }, nullptr, nullptr, 7.0f);

    /* Row 2: VB-Grid Matrix Toolbar (y = 96, h = 26) — clean UA/EN labels, fits cleanly within 1092px */
    const float top = 96.f, bh = 26.f;
    float x = pad;
    add("route.scope.local", tr("Цей ПК", "This PC"), Kind::Segment, 2, { x, top, 62.f, bh },
        [this]() { routing_fabric_scope_ = false; ++ui_op_epoch_; }, [this]() { return !routing_fabric_scope_; });
    x += 65.f;
    add("route.scope.fabric", tr("LAN", "LAN"), Kind::Segment, 2, { x, top, 46.f, bh },
        [this]() { routing_fabric_scope_ = true; ++ui_op_epoch_; }, [this]() { return routing_fabric_scope_; });
    x += 51.f;

    add("vb.mode.grid", "VB-Grid", Kind::Segment, 2, { x, top, 62.f, bh },
        [this]() { vb_grid_mode_ = true; build(); ++ui_op_epoch_; }, [this]() { return vb_grid_mode_; });
    x += 65.f;
    add("vb.mode.pair", tr("Блоки", "Blocks"), Kind::Segment, 2, { x, top, 50.f, bh },
        [this]() { vb_grid_mode_ = false; build(); ++ui_op_epoch_; }, [this]() { return !vb_grid_mode_; });
    x += 55.f;

    add("vb.expand_all", tr("Розгорнути", "Expand All"), Kind::Button, 2, { x, top, 78.f, bh }, [this]() {
        for (int i = 0; i < 6; ++i) slot_collapsed_[i] = false;
        build(); ++ui_op_epoch_; say(tr("Усі групи розгорнуто", "All slot groups expanded"));
    });
    x += 81.f;
    add("vb.collapse_all", tr("Згорнути", "Collapse All"), Kind::Button, 2, { x, top, 68.f, bh }, [this]() {
        for (int i = 0; i < 6; ++i) slot_collapsed_[i] = true;
        build(); ++ui_op_epoch_; say(tr("Усі групи згорнуто", "All slot groups collapsed"));
    });
    x += 73.f;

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

    /* Matrix area (left) & Inspector card (right, w=280) */
    const float insp_w = 280.f;
    const float mat_w = w_ - pad * 3.f - insp_w;
    const float mat_y = top + bh + 10.f;
    const float mat_h = h_ - mat_y - 44.f;

    if (vb_grid_mode_) {
        /* Real Full-Width Labeled Multi-Slot VB-Grid Matrix (collapsing/expanding slots LIVE!) */
        struct VbEntry { uint8_t dev; uint16_t ch; int slot_idx; bool collapsed; std::string lbl; };
        static const char *kShortSlot[6] = { "ASIO", "WDM", "VASIO", "DAW", "OBS", "LAN" };
        static const uint16_t kSlotChVis[6] = { 2u, 2u, 2u, 2u, 2u, 4u };
        std::vector<VbEntry> entries;
        for (int s = 0; s < 6; ++s) {
            if (slot_collapsed_[s]) {
                entries.push_back({ kSlotDevIds[s], 0u, s, true, std::string(kShortSlot[s]) + " [+]" });
            } else {
                for (uint16_t ch = 0u; ch < kSlotChVis[s]; ++ch) {
                    entries.push_back({ kSlotDevIds[s], ch, s, false, std::string(kShortSlot[s]) + " " + std::to_string(ch + 1u) });
                }
            }
        }
        const size_t n = entries.size();
        const float hdr_x = 84.f, hdr_y = 28.f;
        const float gx = pad + 10.f + hdr_x;
        const float gy = mat_y + 30.f + hdr_y;
        const float gw = mat_w - hdr_x - 20.f;
        const float gh = mat_h - hdr_y - 122.f;
        const float cw = std::max(24.f, std::floor(gw / static_cast<float>(n)));
        const float chh = std::max(18.f, std::floor(gh / static_cast<float>(n)));
        for (size_t r = 0; r < n; ++r) {
            for (size_t c = 0; c < n; ++c) {
                const uint8_t sdev = entries[r].dev;
                const uint16_t sch = entries[r].ch;
                const uint8_t ddev = entries[c].dev;
                const uint16_t dch = entries[c].ch;
                const bool is_self = (sdev == ddev && (sdev >= 3u || sch == dch) && sdev != kDevIdLanTrunk);
                add("vb.cell." + std::to_string(r) + "." + std::to_string(c),
                    is_self ? "LG" : "", Kind::Cell, 2,
                    { gx + static_cast<float>(c) * cw, gy + static_cast<float>(r) * chh, cw - 2.f, chh - 2.f },
                    [this, sdev, sch, ddev, dch]() {
                        sel_src_dev_ = sdev; sel_src_ch_ = sch;
                        sel_dst_dev_ = ddev; sel_dst_ch_ = dch;
                        const auto snap = e_.rack().patchbay().snapshot();
                        bool exists = false;
                        for (uint32_t i = 0u; i < snap.count; ++i) {
                            const auto &rt = snap.routes[i];
                            if (rt.src_dev_id == sdev && rt.src_ch == sch && rt.dst_dev_id == ddev && rt.dst_ch == dch) {
                                exists = true; break;
                            }
                        }
                        if (exists) {
                            (void)e_.rack().patchbay().remove_route(sdev, sch, ddev, dch);
                            say(tr("Маршрут видалено", "Route removed"));
                        } else {
                            LocalRouteEntry nr{};
                            nr.src_dev_id = sdev; nr.src_ch = sch;
                            nr.dst_dev_id = ddev; nr.dst_ch = dch;
                            nr.gain_db_x10 = 0; nr.flags = CHRONO_ROUTE_FLAG_ACTIVE;
                            if (e_.rack().patchbay().add_route(nr, false)) {
                                say(tr("З'єднано 0.0 дБ (Bit-Exact)", "Patched 0.0 dB (Bit-Exact)"));
                            } else {
                                say(tr("Заблоковано Захистом петель!", "Blocked by Feedback Loop Guard!"));
                            }
                        }
                        ++ui_op_epoch_;
                    },
                    [this, sdev, sch, ddev, dch]() {
                        const auto snap = e_.rack().patchbay().snapshot();
                        for (uint32_t i = 0u; i < snap.count; ++i) {
                            const auto &rt = snap.routes[i];
                            if (rt.src_dev_id == sdev && rt.src_ch == sch && rt.dst_dev_id == ddev && rt.dst_ch == dch) return true;
                        }
                        return false;
                    }, nullptr, 4.0f);
            }
        }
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

    /* Right Inspector Card */
    const float ix = pad * 2.f + mat_w + 14.f;
    float iy = mat_y + 42.f;
    add("insp.trim.minus", "-1.0 dB", Kind::Button, 2, { ix, iy, 78.f, 28.f }, [this]() {
        insp_trim_db_ = std::max(-60.0, insp_trim_db_ - 1.0);
        (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, static_cast<int16_t>(insp_trim_db_ * 10.0));
        ++ui_op_epoch_;
    });
    add("insp.trim.zero", "0.0 dB", Kind::Button, 2, { ix + 84.f, iy, 84.f, 28.f }, [this]() {
        insp_trim_db_ = 0.0;
        (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, 0);
        ++ui_op_epoch_; say("0.0 dB Bit-Exact Unity");
    });
    add("insp.trim.plus", "+1.0 dB", Kind::Button, 2, { ix + 174.f, iy, 78.f, 28.f }, [this]() {
        insp_trim_db_ = std::min(12.0, insp_trim_db_ + 1.0);
        (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, static_cast<int16_t>(insp_trim_db_ * 10.0));
        ++ui_op_epoch_;
    });
    iy += 36.f;
    add("insp.phase", tr("Фаза Ø", "Phase Ø"), Kind::Toggle, 2, { ix, iy, 122.f, 28.f }, [this]() {
        insp_phase_inv_ = !insp_phase_inv_;
        (void)e_.rack().patchbay().toggle_route_phase(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_);
        ++ui_op_epoch_;
    }, [this]() { return insp_phase_inv_; });
    add("insp.mute_ch", tr("Вимкнути", "Mute Ch"), Kind::Toggle, 2, { ix + 128.f, iy, 124.f, 28.f }, [this]() {
        const uint32_t ch = dst_page_ * bank_;
        (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).toggle_mute(ch);
    }, [this]() { return (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).snapshot().muted(dst_page_ * bank_); });
    iy += 36.f;
    add("insp.pfl_solo", tr("PFL Прослух.", "PFL Solo Bus"), Kind::Toggle, 2, { ix, iy, 122.f, 28.f }, [this]() {
        const auto snap = e_.rack().patchbay().snapshot();
        if (snap.pfl_active && snap.pfl_src_ch == sel_src_ch_) e_.rack().patchbay().clear_pfl_solo();
        else e_.rack().patchbay().set_pfl_solo(true, kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot());
        ++ui_op_epoch_;
    }, [this]() { return e_.rack().patchbay().snapshot().pfl_active != 0u; });
    add("insp.diag4", tr("Діаг. 1:1 (4)", "Diag 1:1 (4)"), Kind::Button, 2, { ix + 128.f, iy, 124.f, 28.f }, [this]() {
        e_.rack().patchbay().paint_diagonal(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, 4u, false, false);
        ++ui_op_epoch_;
        say("Diagonal 1:1 patched: 4 ch");
    });
    iy += 38.f;
    add("insp.label.field", tr("Назва каналу", "Channel Label"), Kind::Field, 2, { ix, iy, 176.f, 26.f }, [this]() {
        focus_ = "insp.label.field";
    });
    add("insp.label.apply", "OK", Kind::Button, 2, { ix + 182.f, iy, 70.f, 26.f }, [this]() {
        if (!label_edit_text_.empty()) {
            e_.rack().patchbay().set_channel_label(kDevIdLanTrunk, sel_src_ch_, label_edit_text_);
            say("Label Ch " + std::to_string(sel_src_ch_ + 1u) + ": " + label_edit_text_);
        }
        focus_.clear();
        ++ui_op_epoch_;
    });
    iy += 42.f;
    add("suite.update.later", tr("Пізніше", "Later"), Kind::Button, 2, { ix, iy, 122.f, 28.f }, [this]() {
        suite_upd_.dismiss_later(); ++ui_op_epoch_; say(tr("Нагадування відкладено", "Postponed for session"));
    });
    add("suite.update.skip", tr("Пропустити", "Skip Ver"), Kind::Button, 2, { ix + 128.f, iy, 124.f, 28.f }, [this]() {
        suite_upd_.skip_version(); ++ui_op_epoch_; say(tr("Версію пропущено", "Version skipped"));
    });
}

/* ============================ TAB 2: DEVICES ============================ */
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

    /* Bottom full-width Meter Bridge controls */
    const float my = top + 214.f;
    add("meters.view.16x16", "16x16", Kind::Segment, 2, { pad + 130.f, my + 8.f, 62.f, 22.f }, [this]() { meter_view_ = 0; ++ui_op_epoch_; }, [this]() { return meter_view_ == 0; });
    add("meters.view.8x32", "8x32", Kind::Segment, 2, { pad + 196.f, my + 8.f, 62.f, 22.f }, [this]() { meter_view_ = 1; ++ui_op_epoch_; }, [this]() { return meter_view_ == 1; });
    add("meters.view.BANKS", "BANKS", Kind::Segment, 2, { pad + 262.f, my + 8.f, 66.f, 22.f }, [this]() { meter_view_ = 2; ++ui_op_epoch_; }, [this]() { return meter_view_ == 2; });
    add("meters.side.TX", "TX", Kind::Segment, 2, { pad + 340.f, my + 8.f, 50.f, 22.f }, [this]() { meters_tx_ = true; ++ui_op_epoch_; }, [this]() { return meters_tx_; });
    add("meters.side.RX", "RX", Kind::Segment, 2, { pad + 394.f, my + 8.f, 50.f, 22.f }, [this]() { meters_tx_ = false; ++ui_op_epoch_; }, [this]() { return !meters_tx_; });
    add("meters.peakreset", tr("Скинути піки", "Peak Reset"), Kind::Button, 2, { pad + 454.f, my + 8.f, 108.f, 22.f }, [this]() { e_.reset_peaks(); say("Peaks reset"); });
}

/* ============================ INPUT & FINGERPRINT ============================ */
bool StudioUi::click(float x, float y) {
    /* Overlay DropdownPopup intercepts clicks FIRST so clicks never leak through to matrix! */
    if (popup_.open) {
        const float item_h = popup_.anchor.h > 10.f ? popup_.anchor.h : 26.f;
        const Rect box{ popup_.anchor.x, popup_.anchor.y, popup_.anchor.w, item_h * static_cast<float>(popup_.items.size()) + 8.f };
        if (box.contains(x, y)) {
            const int idx = static_cast<int>((y - box.y - 4.f) / item_h);
            if (idx >= 0 && idx < static_cast<int>(popup_.items.size()) && popup_.on_select) {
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
    (void)x; (void)y;
    if (tab_ != StudioTab::Routing || delta == 0.f) return false;
    const double step = (delta > 0.f) ? 0.5 : -0.5;
    insp_trim_db_ = std::clamp(insp_trim_db_ + step, -60.0, 12.0);
    (void)e_.rack().patchbay().set_route_trim(kDevIdLanTrunk, sel_src_ch_, e_.rack().primary_output_slot(), sel_dst_ch_, static_cast<int16_t>(insp_trim_db_ * 10.0));
    ++ui_op_epoch_;
    say("Wheel Trim: " + fmt("%+.1f dB", insp_trim_db_));
    return true;
}

bool StudioUi::pointer_move(float x, float y) {
    hover_id_.clear();
    if (popup_.open) {
        const float item_h = popup_.anchor.h > 10.f ? popup_.anchor.h : 26.f;
        const Rect box{ popup_.anchor.x, popup_.anchor.y, popup_.anchor.w, item_h * static_cast<float>(popup_.items.size()) + 8.f };
        if (box.contains(x, y)) {
            const int idx = static_cast<int>((y - box.y - 4.f) / item_h);
            if (idx >= 0 && idx < static_cast<int>(popup_.items.size())) popup_.selected_index = idx;
            return true;
        }
        return false;
    }
    for (const auto &c : controls_) {
        if (c.rect.contains(x, y)) {
            hover_id_ = c.id;
            return true;
        }
    }
    return false;
}

void StudioUi::pointer_down(float x, float y) {
    pressed_id_.clear();
    for (const auto &c : controls_) {
        if (c.rect.contains(x, y)) { pressed_id_ = c.id; return; }
    }
}

void StudioUi::pointer_up(float x, float y) {
    (void)x; (void)y;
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
    f += "|op " + std::to_string(ui_op_epoch_) + " rt " + std::to_string(auth_req_tab_ ? 1 : 0) +
         " au " + auth_user_text_ + " as " + auth_server_text_ + " ap " + std::to_string(auth_pass_text_.size());
    return f;
}

void StudioUi::tick() {
    ++frames_;
    st_ = e_.status();
    e_.meters(meters_, meters_tx_);
    if (toast_ticks_ > 0 && --toast_ticks_ == 0) toast_.clear();
    if (++list_ticks_ >= 60) { list_ticks_ = 0; peers_ = e_.peers(); }
    if (focus_.empty()) cfg_.buffer_ms = e_.config().buffer_ms;
}

/* ============================ DRAWING ============================ */
void StudioUi::draw_control(Canvas &c, const ThemePalette &p, const Control &k) {
    const bool on = k.active ? k.active() : false;
    const bool foc = !focus_.empty() && focus_ == k.id;
    const bool hov = !hover_id_.empty() && hover_id_ == k.id;
    const bool prs = !pressed_id_.empty() && pressed_id_ == k.id;
    const bool light = is_light_active();
    Color bg = hov ? p.btn_sec_hover : p.btn_sec;
    Color fg = p.text_primary;
    Color bd = (foc || prs) ? p.accent_blue : (hov ? p.text_secondary : p.border);

    if (k.kind == Kind::Cta) {
        bg = (k.id == "session.startstop" && on) ? p.red : (hov ? p.cta_hover : p.cta_bg);
        fg = (k.id == "session.startstop" && on) ? hex(0xFFFFFF) : p.cta_text;
        bd = bg;
    } else if (k.kind == Kind::Segment) {
        if (on) {
            bg = p.accent_blue_soft;
            fg = light ? p.accent_blue_txt : hex(0xFFFFFF);
            bd = p.accent_blue;
        } else {
            bg = hov ? p.btn_sec_hover : p.bg_pill_track;
            fg = hov ? p.text_primary : p.text_secondary;
            bd = hov ? p.border : p.border_subtle;
        }
    } else if (k.kind == Kind::Toggle) {
        const bool is_warn = (k.id == "vb.clear_solo" || k.id == "vb.scene.save" || k.id == "insp.pfl_solo");
        const bool is_ok   = (k.id == "vb.loop_guard");
        if (on) {
            bg = is_warn ? p.amber_soft : (is_ok ? p.green_soft : p.accent_blue_soft);
            fg = is_warn ? p.amber : (is_ok ? p.green : (light ? p.accent_blue_txt : hex(0xFFFFFF)));
            bd = is_warn ? p.amber : (is_ok ? p.green : p.accent_blue);
        } else {
            bg = hov ? p.btn_sec_hover : p.btn_sec;
            fg = hov ? p.text_primary : p.text_secondary;
            bd = hov ? p.text_muted : p.border;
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
    c.fill_rounded(r, k.radius, bg);
    c.stroke_rounded(r, k.radius, bd, (foc || on || prs) ? 1.5f : 1.0f);

    /* Unmistakable active LED dot on Toggle buttons (when width >= 54px) */
    if (k.kind == Kind::Toggle && r.w >= 54.f) {
        const Color led = on ? bd : p.toggle_off;
        c.fill_rounded({ r.x + 6.f, r.y + r.h * 0.5f - 3.f, 6.f, 6.f }, 3.f, led);
    }
    /* Crisp bottom accent bar on active Segment buttons */
    if (k.kind == Kind::Segment && on && r.w >= 24.f) {
        c.fill({ r.x + 4.f, r.y + r.h - 2.5f, r.w - 8.f, 2.f }, p.accent_blue);
    }

    std::string lbl = k.label;
    if (k.id == "session.startstop") lbl = e_.running() ? tr("СТОП", "STOP") : tr("СТАРТ", "START");
    else if (k.id == "peer.field") lbl = peer_text_.empty() ? "IP:Port" : peer_text_;
    else if (k.id == "name.field") lbl = name_text_.empty() ? host_name() : name_text_;
    else if (k.id == "net.port.field") lbl = "Port " + std::to_string(cfg_.listen_port);
    else if (k.id == "auth.server.field") lbl = auth_server_text_;
    else if (k.id == "auth.user.field") lbl = auth_user_text_.empty() ? "admin" : auth_user_text_;
    else if (k.id == "auth.pass.field") lbl = auth_show_pass_ ? auth_pass_text_ : std::string(auth_pass_text_.size(), '*');
    else if (k.id == "insp.label.field") lbl = label_edit_text_.empty() ? tr("Назва каналу", "Channel Label") : label_edit_text_;
    else if (k.kind == Kind::Dropdown) lbl += " v";
    if (foc) lbl += "|";
    Rect trc = r;
    if (k.kind == Kind::Toggle && r.w >= 54.f) { trc.x += 10.f; trc.w -= 10.f; }
    c.text(trc, lbl, (k.kind == Kind::Cta || (k.kind == Kind::Segment && on)) ? Font::Bold : Font::Small, fg, Align::Center);
}

void StudioUi::draw_topbar(Canvas &c, const ThemePalette &p) {
    c.fill({ 0, 0, w_, 54.f }, p.bg_topbar);
    c.line(0, 53.5f, w_, 53.5f, p.border, 1.0f);
    /* Brand logo circle + title */
    c.fill_rounded({ 12.f, 11.f, 32.f, 32.f }, 16.f, p.accent_blue_soft);
    c.stroke_rounded({ 12.f, 11.f, 32.f, 32.f }, 16.f, p.accent_blue, 1.5f);
    c.text({ 12.f, 11.f, 32.f, 32.f }, "~", Font::Big, p.accent_blue_txt, Align::Center);
    c.text({ 50.f, 8.f, 136.f, 22.f }, "CrossLink Studio", Font::Bold, p.text_primary);
    c.text({ 50.f, 28.f, 136.f, 16.f }, std::string("v1.6.0 · ") + state_name(st_.state), Font::Small, state_color(st_.state, p));
    for (const auto &k : controls_) if (k.zone == 1) draw_control(c, p, k);
}

void StudioUi::draw_tab_routing(Canvas &c, const ThemePalette &p) {
    const float pad = 14.f, mat_y = 132.f, insp_w = 280.f, mat_w = w_ - pad * 3.f - insp_w, mat_h = h_ - mat_y - 44.f;
    c.fill_rounded({ pad, mat_y, mat_w, mat_h }, 12.f, p.bg_card);
    c.stroke_rounded({ pad, mat_y, mat_w, mat_h }, 12.f, p.border, 1.0f);
    c.text({ pad + 14.f, mat_y + 6.f, mat_w - 28.f, 22.f },
           routing_fabric_scope_ ? tr("ЦЕНТРАЛЬНА LAN-МАТРИЦЯ (VB-GRID / CHRONOFABRIC)", "CENTRAL LAN FABRIC MATRIX (VB-GRID)")
                                 : (vb_grid_mode_ ? tr("МУЛЬТИ-СЛОТ МАТРИЦЯ VB-GRID (Клік = патч · ПКМ = меню · Колесо = дБ)", "MULTI-SLOT VB-GRID MATRIX (Click = patch · Right-Click = menu · Wheel = dB)")
                                                  : tr("БЛОЧНА МАТРИЦЯ ПРИСТРОЇВ (256x256)", "BLOCK DEVICE MATRIX (256x256)")),
           Font::Bold, p.text_secondary);

    if (vb_grid_mode_) {
        static const char *kShortSlot[6] = { "ASIO", "WDM", "VASIO", "DAW", "OBS", "LAN" };
        static const uint16_t kSlotChVis[6] = { 2u, 2u, 2u, 2u, 2u, 4u };
        std::vector<std::string> lbls;
        for (int s = 0; s < 6; ++s) {
            if (slot_collapsed_[s]) lbls.push_back(std::string(kShortSlot[s]) + " [+]");
            else for (uint16_t ch = 0u; ch < kSlotChVis[s]; ++ch) lbls.push_back(std::string(kShortSlot[s]) + " " + std::to_string(ch + 1u));
        }
        const size_t n = lbls.size();
        const float hdr_x = 84.f, hdr_y = 28.f;
        const float gx = pad + 10.f + hdr_x, gy = mat_y + 30.f + hdr_y;
        const float cw = std::max(24.f, std::floor((mat_w - hdr_x - 20.f) / static_cast<float>(n)));
        const float chh = std::max(18.f, std::floor((mat_h - hdr_y - 122.f) / static_cast<float>(n)));
        c.text({ pad + 10.f, mat_y + 30.f, hdr_x - 4.f, hdr_y - 2.f }, tr("ВХІД \\ ВИХІД", "IN \\ OUT"), Font::Small, p.text_muted, Align::Center);
        for (size_t i = 0; i < n; ++i) {
            c.text({ gx + static_cast<float>(i) * cw, mat_y + 30.f, cw - 2.f, hdr_y - 2.f }, lbls[i], Font::Small, p.text_secondary, Align::Center);
            c.text({ pad + 10.f, gy + static_cast<float>(i) * chh, hdr_x - 6.f, chh - 2.f }, lbls[i], Font::Small, p.text_secondary, Align::Right);
        }
    } else {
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

    const float ix = pad * 2.f + mat_w;
    c.fill_rounded({ ix, mat_y, insp_w, mat_h }, 12.f, p.bg_card);
    c.stroke_rounded({ ix, mat_y, insp_w, mat_h }, 12.f, p.border, 1.0f);
    c.text({ ix + 14.f, mat_y + 12.f, insp_w - 28.f, 20.f }, tr("ІНСПЕКТОР КРОСПОІНТА", "CROSSPOINT INSPECTOR"), Font::Bold, p.text_secondary);
    const std::string ch_lbl = e_.rack().patchbay().get_channel_label(sel_src_dev_, sel_src_ch_);
    c.text({ ix + 14.f, mat_y + 236.f, insp_w - 28.f, 20.f },
           "Trim: " + fmt("%+.1f dB", insp_trim_db_) + (insp_phase_inv_ ? " [Ø]" : " [0]"), Font::Mono, p.text_primary);
    c.text({ ix + 14.f, mat_y + 258.f, insp_w - 28.f, 18.f },
           "Ch " + std::to_string(sel_src_ch_ + 1u) + " -> " + std::to_string(sel_dst_ch_ + 1u) + (ch_lbl.empty() ? "" : (" · " + ch_lbl)),
           Font::Small, p.text_secondary);
    const auto psnap = e_.rack().patchbay().snapshot();
    c.text({ ix + 14.f, mat_y + 278.f, insp_w - 28.f, 18.f },
           psnap.pfl_active ? (std::string("PFL SOLO: Ch ") + std::to_string(psnap.pfl_src_ch + 1u) + " (Non-Destructive)")
                            : std::string(tr("Захист петель: ", "Loop Guard: ")) + (e_.rack().patchbay().loop_guard_enabled() ? "ON" : "OFF"),
           Font::Small, psnap.pfl_active ? p.amber : p.green);
    c.text({ ix + 14.f, mat_y + 300.f, insp_w - 28.f, 18.f },
           std::string(tr("Активних маршрутів: ", "Active Routes: ")) + std::to_string(psnap.count),
           Font::Small, p.text_secondary);
    for (const auto &k : controls_) if (k.zone == 2) draw_control(c, p, k);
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
    const Rect box{ popup_.anchor.x, popup_.anchor.y, popup_.anchor.w, ih * static_cast<float>(popup_.items.size()) + 8.f };
    c.fill_rounded(box, 10.f, p.bg_card);
    c.stroke_rounded(box, 10.f, p.accent_blue, 1.5f);
    for (size_t i = 0; i < popup_.items.size(); ++i) {
        const Rect ir{ box.x + 4.f, box.y + 4.f + static_cast<float>(i) * ih, box.w - 8.f, ih - 2.f };
        if (static_cast<int>(i) == popup_.selected_index) c.fill_rounded(ir, 6.f, p.accent_blue_soft);
        c.text(ir, popup_.items[i], Font::Small, static_cast<int>(i) == popup_.selected_index ? p.accent_blue_txt : p.text_primary, Align::Left);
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
    case StudioTab::Routing:   draw_tab_routing(c, p); break;
    case StudioTab::Devices:   draw_tab_devices(c, p); break;
    case StudioTab::Server:    draw_tab_server(c, p); break;
    case StudioTab::Transport: draw_tab_transport(c, p); break;
    }
    draw_footer(c, p);
    draw_popup(c, p);
}

} /* namespace crosslink::ui */
