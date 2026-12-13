#include "ui/studio_app.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "ui/studio_icons.hpp"
#include "ui/studio_widgets.hpp"
#include "ui/view_devices.hpp"
#include "ui/view_mobile.hpp"
#include "ui/view_monitoring.hpp"
#include "ui/view_routing.hpp"

namespace cls::ui {

StudioApp::StudioApp(AudioServerEngine& engine, std::string gpu_renderer_name) : engine_(engine) {
    nav_.gpu_renderer_name = std::move(gpu_renderer_name);
}

void StudioApp::init_fonts(float display_scale) {
    load_studio_fonts(fonts_, display_scale);
}

void StudioApp::set_zoom_pct(float pct) {
    auto p = engine_.ui_prefs();
    p.auto_zoom = false;
    p.zoom_pct = std::clamp(pct, 70.0f, 200.0f);
    engine_.set_ui_prefs(p);
}

float StudioApp::compute_auto_zoom_pct(float win_w) const {
    if (win_w >= 2560.0f) return 135.0f;
    if (win_w >= 2160.0f) return 125.0f;
    if (win_w >= 1840.0f) return 115.0f;
    if (win_w >= 1560.0f) return 108.0f;
    if (win_w >= 1180.0f) return 100.0f;
    if (win_w >= 960.0f) return 95.0f;
    return 90.0f;
}

void StudioApp::handle_shortcuts(UiPreferences& prefs) {
    const ImGuiIO& io = ImGui::GetIO();
    const bool accel = io.KeyCtrl || io.KeySuper;
    if (!accel || io.WantTextInput) return;

    if (ImGui::IsKeyPressed(ImGuiKey_Equal, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd, false)) {
        prefs.auto_zoom = false;
        prefs.zoom_pct = std::clamp(std::round((prefs.zoom_pct + 10.0f) / 10.0f) * 10.0f, 70.0f, 200.0f);
        engine_.set_ui_prefs(prefs);
    } else if (ImGui::IsKeyPressed(ImGuiKey_Minus, false) ||
               ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract, false)) {
        prefs.auto_zoom = false;
        prefs.zoom_pct = std::clamp(std::round((prefs.zoom_pct - 10.0f) / 10.0f) * 10.0f, 70.0f, 200.0f);
        engine_.set_ui_prefs(prefs);
    } else if (ImGui::IsKeyPressed(ImGuiKey_0, false) || ImGui::IsKeyPressed(ImGuiKey_Keypad0, false)) {
        prefs.auto_zoom = true;
        engine_.set_ui_prefs(prefs);
        nav_.show_toast("Масштаб UI: Авто");
    }
}

void StudioApp::render_overflow_menu(UiPreferences& prefs, const StudioPalette& pal, float s) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * s, 10.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 12.0f * s);
    if (ImGui::BeginPopup("##app_overflow_menu")) {
        // 1. UI Zoom Row: [Масштаб UI]  [ - 100% + ]  [Авто]
        ImGui::PushFont(fonts_.regular, 12.5f * s);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Масштаб UI");
        ImGui::SameLine(0, 12.0f * s);
        if (studio_button("##m_zm_dn", "−", pal, s, IconId::kNone, false, false, 24.0f, 24.0f)) {
            prefs.auto_zoom = false;
            prefs.zoom_pct = std::clamp(prefs.zoom_pct - 10.0f, 70.0f, 200.0f);
            engine_.set_ui_prefs(prefs);
        }
        ImGui::SameLine(0, 4.0f * s);
        char ztxt[16];
        std::snprintf(ztxt, sizeof(ztxt), "%.0f%%", prefs.zoom_pct);
        if (ghost_button("##m_zm_val", ztxt, pal, s,
                         prefs.auto_zoom ? pal.accent_blue : pal.text_primary, 24.0f,
                         "Клік — повернути авто-масштаб")) {
            prefs.auto_zoom = true;
            engine_.set_ui_prefs(prefs);
        }
        ImGui::SameLine(0, 4.0f * s);
        if (studio_button("##m_zm_up", "+", pal, s, IconId::kNone, false, false, 24.0f, 24.0f)) {
            prefs.auto_zoom = false;
            prefs.zoom_pct = std::clamp(prefs.zoom_pct + 10.0f, 70.0f, 200.0f);
            engine_.set_ui_prefs(prefs);
        }
        ImGui::SameLine(0, 6.0f * s);
        if (studio_button("##m_zm_auto", "Авто", pal, s, IconId::kNone, false, prefs.auto_zoom, 24.0f)) {
            prefs.auto_zoom = true;
            engine_.set_ui_prefs(prefs);
        }
        ImGui::PopFont();

        ImGui::Separator();

        // 2. Checkbox: Вирівнювання і залипання (Map snap & collision)
        bool snap = prefs.map_snap;
        if (ImGui::Checkbox("Вирівнювання і залипання", &snap)) {
            prefs.map_snap = snap;
            engine_.set_ui_prefs(prefs);
            nav_.show_toast(snap ? "Карта: вирівнювання і залипання увімкнено"
                                 : "Карта: вільне розміщення блоків");
        }
        ImGui::TextDisabled("   Магнітне прилипання блоків у режимі карти");

        ImGui::Separator();

        // 3. MIDI Panic (danger red item)
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(pal.accent_red));
        if (ImGui::MenuItem("MIDI Panic (All Notes Off)")) {
            engine_.send_midi_panic();
            nav_.show_toast("MIDI Panic: All Notes Off надіслано на всі пристрої");
        }
        ImGui::PopStyleColor();

        ImGui::Separator();

        // 4. CrossLink Controller / Network / Grid L2 / IEM
        if (ImGui::MenuItem("Мережа (Dual-NIC), Grid L2 та Система…")) {
            modals_.open_advanced_network = true;
        }
        if (ImGui::MenuItem("Personal Monitor Bus (IEM-сервер UDP 5020)…")) {
            modals_.open_monitor_clients = true;
        }
        if (ImGui::MenuItem("Завантажити демо-студію (хости і маршрути)")) {
            engine_.load_demo_studio_topology();
            nav_.show_toast("Завантажено студійну демо-топологію");
        }
        if (ImGui::MenuItem("Очистити всю комутацію…")) {
            modals_.open_clear_routes = true;
        }

        ImGui::Separator();

        // 5. Help, Theme, Mobile Preview
        if (ImGui::MenuItem("Як користуватися")) {
            modals_.open_help = true;
        }
        if (ImGui::MenuItem(prefs.dark_theme ? "Світла тема" : "Темна тема")) {
            prefs.dark_theme = !prefs.dark_theme;
            engine_.set_ui_prefs(prefs);
        }
        if (ImGui::MenuItem("Мобільна версія (iOS / Android прев'ю)")) {
            nav_.mobile_preview_mode = true;
        }

        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
}

void StudioApp::render_top_bar(const TelemetrySnapshot& tel, UiPreferences& prefs,
                               const StudioPalette& pal, float s, float win_w) {
    const float bar_h = (nav_.bp_short ? 42.0f : 52.0f) * s;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + win_w, p.y + bar_h), pal.bg_topbar);
    dl->AddLine(ImVec2(p.x, p.y + bar_h), ImVec2(p.x + win_w, p.y + bar_h), pal.border, 1.0f);

    const float cy = p.y + bar_h * 0.5f;

    // Left: Circular studio waveform mark + "CrossLink Controller" (hidden on ultra-narrow bp_lt_680)
    float left_end = p.x + 12.0f * s;
    if (!nav_.bp_lt_680) {
        const float logo_x = p.x + 18.0f * s;
        const float logo_r = 12.0f * s;
        dl->AddCircleFilled(ImVec2(logo_x + logo_r, cy), logo_r,
                            pal.is_dark ? IM_COL32(236, 236, 240, 255) : IM_COL32(18, 18, 22, 255), 24);
        draw_icon(dl, IconId::kLogoWave, ImVec2(logo_x + logo_r, cy), 14.0f * s,
                  pal.is_dark ? IM_COL32(18, 18, 22, 255) : IM_COL32(252, 252, 255, 255), 1.8f);
        ImGui::PushFont(fonts_.bold, 14.5f * s);
        const char* brand = nav_.bp_lt_1160 ? "CrossLink" : "CrossLink Controller";
        const ImVec2 bsz = ImGui::CalcTextSize(brand);
        const float brand_x = logo_x + logo_r * 2.0f + 9.0f * s;
        dl->AddText(ImVec2(brand_x, cy - bsz.y * 0.5f), pal.text_primary, brand);
        left_end = brand_x + bsz.x;
        ImGui::PopFont();
    }

    // Right status & tools cluster (right-to-left) — rendered before center nav so we know exact right_start!
    float rx = p.x + win_w - 14.0f * s;
    const float ib = 28.0f * s;

    // 1. Overflow menu (•••)
    rx -= ib;
    ImGui::SetCursorScreenPos(ImVec2(rx, cy - ib * 0.5f));
    if (icon_button("##top_more", IconId::kDotsMore, pal, s, 28.0f, false, pal.text_secondary, "Ще")) {
        ImGui::OpenPopup("##app_overflow_menu");
    }
    render_overflow_menu(prefs, pal, s);

    // 2. Theme toggle (☾ / ☀)
    rx -= (ib + 4.0f * s);
    ImGui::SetCursorScreenPos(ImVec2(rx, cy - ib * 0.5f));
    if (icon_button("##top_theme", prefs.dark_theme ? IconId::kMoon : IconId::kSun, pal, s, 28.0f, false,
                    pal.text_secondary, "Світла / темна тема")) {
        prefs.dark_theme = !prefs.dark_theme;
        engine_.set_ui_prefs(prefs);
    }

    // 3. Mobile Preview + Personal Monitor Bus button (📱)
    rx -= (ib + 4.0f * s);
    ImGui::SetCursorScreenPos(ImVec2(rx, cy - ib * 0.5f));
    if (icon_button("##top_mob", IconId::kMobileDevice, pal, s, 28.0f, false, pal.text_secondary,
                    "Мобільна версія (iOS / Android) та Personal Monitor Bus (UDP 5020)")) {
        nav_.mobile_preview_mode = true;
    }

    // 4. Global UI Zoom pill: [ − 100% + ] (hidden into ••• menu when bp_lt_540)
    const float zh = 26.0f * s;
    if (!nav_.bp_lt_540) {
        const float zw = 86.0f * s;
        rx -= (zw + 8.0f * s);
        const ImVec2 zp{rx, cy - zh * 0.5f};
        dl->AddRectFilled(zp, ImVec2(zp.x + zw, zp.y + zh), pal.bg_pill, 8.0f * s);
        dl->AddRect(zp, ImVec2(zp.x + zw, zp.y + zh),
                    prefs.auto_zoom ? pal.accent_blue_border : pal.border, 8.0f * s, 0, 1.0f);

        ImGui::SetCursorScreenPos(zp);
        if (ImGui::InvisibleButton("##zm_minus", ImVec2(22.0f * s, zh))) {
            prefs.auto_zoom = false;
            prefs.zoom_pct = std::clamp(std::round((prefs.zoom_pct - 10.0f) / 10.0f) * 10.0f, 70.0f, 200.0f);
            engine_.set_ui_prefs(prefs);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        studio_tooltip("Зменшити масштаб UI (Cmd/Ctrl −)", pal, s);

        ImGui::SetCursorScreenPos(ImVec2(zp.x + 22.0f * s, zp.y));
        if (ImGui::InvisibleButton("##zm_auto", ImVec2(zw - 44.0f * s, zh))) {
            prefs.auto_zoom = true;
            engine_.set_ui_prefs(prefs);
            nav_.show_toast("Масштаб UI: Авто");
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        studio_tooltip("Глобальний масштаб інтерфейсу (70–200%). Клік по відсотках повертає Авто (Cmd/Ctrl 0).",
                       pal, s);

        ImGui::SetCursorScreenPos(ImVec2(zp.x + zw - 22.0f * s, zp.y));
        if (ImGui::InvisibleButton("##zm_plus", ImVec2(22.0f * s, zh))) {
            prefs.auto_zoom = false;
            prefs.zoom_pct = std::clamp(std::round((prefs.zoom_pct + 10.0f) / 10.0f) * 10.0f, 70.0f, 200.0f);
            engine_.set_ui_prefs(prefs);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        studio_tooltip("Збільшити масштаб UI (Cmd/Ctrl +)", pal, s);

        char zbuf[16];
        std::snprintf(zbuf, sizeof(zbuf), "%.0f%%", prefs.zoom_pct);
        ImGui::PushFont(fonts_.mono, 11.2f * s);
        const ImVec2 zts = ImGui::CalcTextSize(zbuf);
        dl->AddText(ImVec2(zp.x + 8.0f * s, zp.y + (zh - zts.y) * 0.5f), pal.text_secondary, "−");
        dl->AddText(ImVec2(zp.x + (zw - zts.x) * 0.5f, zp.y + (zh - zts.y) * 0.5f),
                    prefs.auto_zoom ? pal.accent_blue : pal.text_primary, zbuf);
        dl->AddText(ImVec2(zp.x + zw - 15.0f * s, zp.y + (zh - zts.y) * 0.5f), pal.text_secondary, "+");
        ImGui::PopFont();
    }

    // 5. Clickable Status Pill: [ ● Онлайн · 48 kHz · 12 мс ] or [ ● Пауза ]
    char sbuf[96];
    if (tel.sample_rate % 1000 != 0) {
        std::snprintf(sbuf, sizeof(sbuf), "%.1f kHz · %.0f мс", double(tel.sample_rate) / 1000.0,
                      tel.streaming_paused ? 0.0 : tel.effective_latency_ms);
    } else {
        std::snprintf(sbuf, sizeof(sbuf), "%d kHz · %.0f мс", tel.sample_rate / 1000,
                      tel.streaming_paused ? 0.0 : tel.effective_latency_ms);
    }
    const char* online_txt = tel.streaming_paused ? "Пауза" : (tel.server_running ? "Онлайн" : "Стоп");
    const bool show_detail = !nav_.bp_lt_680 && !tel.streaming_paused;
    ImGui::PushFont(fonts_.regular, 12.0f * s);
    const ImVec2 on_sz = ImGui::CalcTextSize(online_txt);
    const ImVec2 st_sz = show_detail ? ImGui::CalcTextSize(sbuf) : ImVec2(0, 0);
    const float pw = 21.0f * s + on_sz.x + (show_detail ? (8.0f * s + st_sz.x) : 0.0f) + 12.0f * s;
    rx -= (pw + 10.0f * s);
    const ImVec2 sp{rx, cy - zh * 0.5f};

    ImGui::SetCursorScreenPos(sp);
    if (ImGui::InvisibleButton("##global_power_btn", ImVec2(pw, zh))) {
        const bool next_paused = !engine_.is_streaming_paused();
        engine_.set_streaming_paused(next_paused);
        nav_.show_toast(next_paused ? "Передачу потоку призупинено (Пауза)"
                                    : "Передачу потоку відновлено (Онлайн)");
    }
    const bool p_hov = ImGui::IsItemHovered();
    if (p_hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    studio_tooltip("Стан мережевого потоку. Натисніть, щоб призупинити або відновити передачу.", pal, s);

    dl->AddRectFilled(sp, ImVec2(sp.x + pw, sp.y + zh), p_hov ? pal.bg_row_hover : pal.bg_pill,
                      13.0f * s);
    dl->AddRect(sp, ImVec2(sp.x + pw, sp.y + zh), pal.border, 13.0f * s, 0, 1.0f);
    dl->AddCircleFilled(ImVec2(sp.x + 12.0f * s, cy), 3.6f * s,
                        tel.streaming_paused ? pal.accent_amber
                                             : (tel.server_running ? pal.accent_green : pal.accent_red),
                        10);
    dl->AddText(ImVec2(sp.x + 21.0f * s, cy - on_sz.y * 0.5f), pal.text_primary, online_txt);
    if (show_detail) {
        dl->AddText(ImVec2(sp.x + 21.0f * s + on_sz.x + 8.0f * s, cy - st_sz.y * 0.5f), pal.text_muted,
                    sbuf);
    }
    ImGui::PopFont();

    // Center: Segmented Navigation [Пристрої | Комутація | Моніторинг] with collision-free clamping!
    static const char* kTabLabels[3] = {"Пристрої", "Комутація", "Моніторинг"};
    static const IconId kTabIcons[3] = {IconId::kDevicesTab, IconId::kRoutingTab, IconId::kMonitoringTab};
    const float full_nav_w = calc_segmented_width(kTabLabels, 3, s, kTabIcons, false);
    const float avail_mid = rx - left_end - 20.0f * s;
    const bool icon_only_tabs = nav_.bp_lt_920 || (avail_mid < full_nav_w);
    const float nav_w = icon_only_tabs ? calc_segmented_width(kTabLabels, 3, s, kTabIcons, true) : full_nav_w;
    const float nav_h = nav_.bp_short ? 28.0f : 32.0f;
    const float ideal_nav_x = p.x + (win_w - nav_w) * 0.5f;
    const float min_nav_x = left_end + 10.0f * s;
    const float max_nav_x = std::max(min_nav_x, rx - nav_w - 10.0f * s);
    const float nav_x = std::clamp(ideal_nav_x, min_nav_x, max_nav_x);
    ImGui::SetCursorScreenPos(ImVec2(nav_x, cy - nav_h * s * 0.5f));
    int tab_i = int(nav_.tab);
    if (segmented_control("##top_nav", kTabLabels, 3, &tab_i, pal, s, kTabIcons, nav_h, icon_only_tabs)) {
        nav_.tab = ActiveTab(tab_i);
    }

    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + bar_h));
}

void StudioApp::render_toast(const StudioPalette& pal, float s, float win_w, float win_h) {
    if (nav_.toast_text.empty() || ImGui::GetTime() > nav_.toast_until_time) return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImGui::PushFont(fonts_.regular, 13.0f * s);
    const ImVec2 ts = ImGui::CalcTextSize(nav_.toast_text.c_str());
    const float px = 16.0f * s;
    const float py = 10.0f * s;
    const float tw = ts.x + px * 2.0f;
    const float th = ts.y + py * 2.0f;
    const ImVec2 pos{(win_w - tw) * 0.5f, win_h - th - 22.0f * s};
    dl->AddRectFilled(pos, ImVec2(pos.x + tw, pos.y + th),
                      nav_.toast_is_error ? pal.accent_red_bg : pal.bg_card_elevated, 10.0f * s);
    dl->AddRect(pos, ImVec2(pos.x + tw, pos.y + th),
                nav_.toast_is_error ? pal.accent_red : pal.accent_blue_border, 10.0f * s, 0, 1.2f);
    dl->AddText(ImVec2(pos.x + px, pos.y + py),
                nav_.toast_is_error ? pal.accent_red : pal.text_primary, nav_.toast_text.c_str());
    ImGui::PopFont();
}

void StudioApp::render_frame() {
    UiPreferences prefs = engine_.ui_prefs();
    const ImGuiViewport* vp = ImGui::GetMainViewport();

    handle_shortcuts(prefs);

    if (prefs.auto_zoom) {
        prefs.zoom_pct = compute_auto_zoom_pct(vp->WorkSize.x);
    }
    const float s = std::clamp(prefs.zoom_pct / 100.0f, 0.70f, 2.00f);

    // Update effective responsive breakpoints (LANVID_FULL_SPEC §9.2)
    nav_.eff_w = vp->WorkSize.x / s;
    nav_.eff_h = vp->WorkSize.y / s;
    nav_.bp_gt_1520 = (nav_.eff_w >= 1520.0f);
    nav_.bp_lt_1160 = (nav_.eff_w < 1160.0f);
    nav_.bp_lt_920 = (nav_.eff_w < 920.0f);
    nav_.bp_lt_680 = (nav_.eff_w < 680.0f);
    nav_.bp_lt_540 = (nav_.eff_w < 540.0f);
    nav_.bp_short = (nav_.eff_h <= 500.0f);

    if (std::fabs(s - last_applied_scale_) > 0.005f || prefs.dark_theme != last_applied_dark_) {
        apply_studio_imgui_style(prefs.dark_theme, s);
        last_applied_scale_ = s;
        last_applied_dark_ = prefs.dark_theme;
    }

    const auto& pal = get_palette(prefs.dark_theme);
    const auto tel = engine_.telemetry();

    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushFont(fonts_.regular, 13.5f * s);

    ImGui::Begin("##CrossLinkControllerRoot", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);

    if (nav_.mobile_preview_mode) {
        ImGui::BeginChild("##mobile_stage_body", vp->WorkSize, false,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        render_mobile_view(engine_, nav_, modals_, pal, fonts_, s);
        ImGui::EndChild();
    } else {
        render_top_bar(tel, prefs, pal, s, vp->WorkSize.x);

        const float bar_h = (nav_.bp_short ? 42.0f : 52.0f) * s;
        const float body_h = std::max(100.0f, vp->WorkSize.y - bar_h);
        const bool allow_scroll = (nav_.tab != ActiveTab::kRouting);
        ImGui::BeginChild(
            "##main_body", ImVec2(vp->WorkSize.x, body_h), false,
            allow_scroll ? 0 : (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse));
        if (pending_scroll_y_ >= 0.0f) {
            ImGui::SetScrollY(pending_scroll_y_);
            pending_scroll_y_ = -1.0f;
        }

        switch (nav_.tab) {
            case ActiveTab::kDevices:
                render_devices_view(engine_, nav_, modals_, pal, fonts_, s);
                break;
            case ActiveTab::kRouting:
                render_routing_view(engine_, nav_, modals_, pal, fonts_, s);
                break;
            case ActiveTab::kMonitoring:
                render_monitoring_view(engine_, nav_, modals_, pal, fonts_, s);
                break;
        }
        ImGui::EndChild();
    }

    render_modals(engine_, modals_, nav_, pal, fonts_, s);
    render_toast(pal, s, vp->WorkSize.x, vp->WorkSize.y);

    ImGui::End();
    ImGui::PopFont();
    ImGui::PopStyleVar(3);
}

}  // namespace cls::ui
