#include "ui/studio_app.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "ui/studio_icons.hpp"
#include "ui/studio_widgets.hpp"
#include "ui/view_server.hpp"

namespace cls::ui {

StudioApp::StudioApp(AudioServerEngine& engine, std::string gpu_renderer_name) : engine_(engine) {
    ui_state_.gpu_renderer_name = std::move(gpu_renderer_name);
}

void StudioApp::init_fonts(float display_scale) {
    load_studio_fonts(fonts_, display_scale);
}

void StudioApp::set_zoom_pct(float pct) {
    auto p = engine_.ui_prefs();
    p.zoom_pct = std::clamp(pct, 75.0f, 150.0f);
    engine_.set_ui_prefs(p);
}

void StudioApp::render_top_bar(const TelemetrySnapshot& tel, const StudioPalette& pal, float s,
                               float win_w) {
    const float bar_h = 52.0f * s;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + win_w, p.y + bar_h), pal.bg_topbar);
    dl->AddLine(ImVec2(p.x, p.y + bar_h), ImVec2(p.x + win_w, p.y + bar_h), pal.border, 1.0f);

    const float cy = p.y + bar_h * 0.5f;

    // Left: Circular logo badge + "CrossLink Server" + "I/O Bridge" pill
    const float logo_x = p.x + 20.0f * s;
    const float logo_r = 12.0f * s;
    dl->AddCircleFilled(ImVec2(logo_x + logo_r, cy), logo_r,
                        pal.is_dark ? IM_COL32(246, 246, 250, 255) : IM_COL32(24, 24, 28, 255), 24);
    draw_icon(dl, IconId::kLogoWave, ImVec2(logo_x + logo_r, cy), 14.0f * s,
              pal.is_dark ? IM_COL32(18, 18, 22, 255) : IM_COL32(252, 252, 255, 255), 1.8f);
    ImGui::PushFont(fonts_.bold, 15.0f * s);
    const ImVec2 tsz = ImGui::CalcTextSize("CrossLink Server");
    dl->AddText(ImVec2(logo_x + logo_r * 2.0f + 9.0f * s, cy - tsz.y * 0.5f), pal.text_primary,
                "CrossLink Server");
    ImGui::PopFont();

    ImGui::SetCursorScreenPos(ImVec2(logo_x + logo_r * 2.0f + 9.0f * s + tsz.x + 10.0f * s, cy - 9.5f * s));
    draw_badge("Audio Bridge", pal.bg_pill_active, pal.text_secondary, pal.border_subtle, s);

    // Center: Native CrossLink Controller live integration status pill (click to rescan)
    char ctrl_lbl[140];
    if (tel.controller_connected) {
        if (tel.controller_name.empty()) {
            std::snprintf(ctrl_lbl, sizeof(ctrl_lbl), "CrossLink Controller · %s",
                          tel.controller_endpoint.c_str());
        } else {
            std::snprintf(ctrl_lbl, sizeof(ctrl_lbl), "%s · %s", tel.controller_name.c_str(),
                          tel.controller_endpoint.c_str());
        }
    } else {
        std::snprintf(ctrl_lbl, sizeof(ctrl_lbl), "Очікування CrossLink Controller (%s)",
                      tel.transport_short.c_str());
    }
    ImGui::PushFont(fonts_.regular, 12.0f * s);
    const ImVec2 csz = ImGui::CalcTextSize(ctrl_lbl);
    const float cpw = 24.0f * s + csz.x + 14.0f * s;
    const float cph = 28.0f * s;
    const ImVec2 cp{p.x + (win_w - cpw) * 0.5f, cy - cph * 0.5f};
    ImGui::SetCursorScreenPos(cp);
    if (ImGui::InvisibleButton("##top_ctrl_pill", ImVec2(cpw, cph))) {
        engine_.scan_for_controllers_async();
        ui_state_.show_toast("Пошук CrossLink Controller у мережі...");
    }
    const bool cp_hov = ImGui::IsItemHovered();
    if (cp_hov) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SetTooltip("Натисніть для повторного сканування CrossLink Controller");
    }
    dl->AddRectFilled(cp, ImVec2(cp.x + cpw, cp.y + cph),
                      tel.controller_connected ? pal.accent_green_bg : (cp_hov ? pal.bg_row_hover : pal.bg_pill),
                      14.0f * s);
    dl->AddRect(cp, ImVec2(cp.x + cpw, cp.y + cph),
                tel.controller_connected ? pal.accent_green : pal.border, 14.0f * s, 0, 1.0f);
    dl->AddCircleFilled(ImVec2(cp.x + 13.0f * s, cy), 3.6f * s,
                        tel.controller_connected ? pal.accent_green : pal.accent_blue, 10);
    dl->AddText(ImVec2(cp.x + 23.0f * s, cy - csz.y * 0.5f),
                tel.controller_connected ? pal.accent_green : pal.text_secondary, ctrl_lbl);
    ImGui::PopFont();

    // Right status & tools cluster
    UiPreferences prefs = engine_.ui_prefs();
    float rx = p.x + win_w - 16.0f * s;

    // 1. Theme toggle
    const float ib = 28.0f * s;
    rx -= ib;
    ImGui::SetCursorScreenPos(ImVec2(rx, cy - ib * 0.5f));
    if (icon_button("##top_theme", prefs.dark_theme ? IconId::kMoon : IconId::kSun, pal, s, 28.0f, false,
                    pal.text_secondary, "Перемкнути темну / світлу тему")) {
        prefs.dark_theme = !prefs.dark_theme;
        engine_.set_ui_prefs(prefs);
    }

    // 2. Zoom pill
    const float zw = 82.0f * s;
    const float zh = 26.0f * s;
    rx -= (zw + 8.0f * s);
    const ImVec2 zp{rx, cy - zh * 0.5f};
    dl->AddRectFilled(zp, ImVec2(zp.x + zw, zp.y + zh), pal.accent_blue_bg, 7.0f * s);
    dl->AddRect(zp, ImVec2(zp.x + zw, zp.y + zh), pal.accent_blue_border, 7.0f * s, 0, 1.0f);

    ImGui::SetCursorScreenPos(zp);
    if (ImGui::InvisibleButton("##zm_minus", ImVec2(22.0f * s, zh))) {
        prefs.zoom_pct = std::clamp(prefs.zoom_pct - 5.0f, 75.0f, 150.0f);
        engine_.set_ui_prefs(prefs);
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    ImGui::SetCursorScreenPos(ImVec2(zp.x + zw - 22.0f * s, zp.y));
    if (ImGui::InvisibleButton("##zm_plus", ImVec2(22.0f * s, zh))) {
        prefs.zoom_pct = std::clamp(prefs.zoom_pct + 5.0f, 75.0f, 150.0f);
        engine_.set_ui_prefs(prefs);
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    char zbuf[16];
    std::snprintf(zbuf, sizeof(zbuf), "%.0f%%", prefs.zoom_pct);
    ImGui::PushFont(fonts_.mono, 11.5f * s);
    const ImVec2 zts = ImGui::CalcTextSize(zbuf);
    dl->AddText(ImVec2(zp.x + 8.0f * s, zp.y + (zh - zts.y) * 0.5f), pal.accent_blue, "-");
    dl->AddText(ImVec2(zp.x + (zw - zts.x) * 0.5f, zp.y + (zh - zts.y) * 0.5f), pal.accent_blue, zbuf);
    dl->AddText(ImVec2(zp.x + zw - 15.0f * s, zp.y + (zh - zts.y) * 0.5f), pal.accent_blue, "+");
    ImGui::PopFont();

    // 3. Server online status pill
    char sbuf[96];
    std::snprintf(sbuf, sizeof(sbuf), "%d kHz · %.0f мс", tel.sample_rate / 1000,
                  tel.effective_latency_ms);
    const char* online_txt = tel.server_running ? "Онлайн" : "Зупинено";
    ImGui::PushFont(fonts_.regular, 12.0f * s);
    const ImVec2 on_sz = ImGui::CalcTextSize(online_txt);
    const ImVec2 st_sz = ImGui::CalcTextSize(sbuf);
    const float pw = 10.0f * s + 12.0f * s + on_sz.x + 8.0f * s + st_sz.x + 12.0f * s;
    rx -= (pw + 10.0f * s);
    const ImVec2 sp{rx, cy - zh * 0.5f};
    dl->AddRectFilled(sp, ImVec2(sp.x + pw, sp.y + zh), pal.bg_pill, 13.0f * s);
    dl->AddRect(sp, ImVec2(sp.x + pw, sp.y + zh), pal.border, 13.0f * s, 0, 1.0f);
    dl->AddCircleFilled(ImVec2(sp.x + 12.0f * s, cy), 3.6f * s,
                        tel.server_running ? pal.accent_green : pal.accent_red, 10);
    dl->AddText(ImVec2(sp.x + 21.0f * s, cy - on_sz.y * 0.5f), pal.text_primary, online_txt);
    dl->AddText(ImVec2(sp.x + 21.0f * s + on_sz.x + 8.0f * s, cy - st_sz.y * 0.5f), pal.text_muted,
                sbuf);
    ImGui::PopFont();

    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + bar_h));
}

void StudioApp::render_toast(const StudioPalette& pal, float s, float win_w, float win_h) {
    if (ui_state_.toast_text.empty() || ImGui::GetTime() > ui_state_.toast_until_time) return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImGui::PushFont(fonts_.regular, 13.0f * s);
    const ImVec2 ts = ImGui::CalcTextSize(ui_state_.toast_text.c_str());
    const float px = 16.0f * s;
    const float py = 10.0f * s;
    const float tw = ts.x + px * 2.0f;
    const float th = ts.y + py * 2.0f;
    const ImVec2 pos{(win_w - tw) * 0.5f, win_h - th - 22.0f * s};
    dl->AddRectFilled(pos, ImVec2(pos.x + tw, pos.y + th),
                      ui_state_.toast_is_error ? pal.accent_red_bg : pal.bg_card_elevated, 9.0f * s);
    dl->AddRect(pos, ImVec2(pos.x + tw, pos.y + th),
                ui_state_.toast_is_error ? pal.accent_red : pal.accent_blue_border, 9.0f * s, 0, 1.2f);
    dl->AddText(ImVec2(pos.x + px, pos.y + py),
                ui_state_.toast_is_error ? pal.accent_red : pal.text_primary,
                ui_state_.toast_text.c_str());
    ImGui::PopFont();
}

void StudioApp::render_frame() {
    const UiPreferences prefs = engine_.ui_prefs();
    const float s = std::clamp(prefs.zoom_pct / 100.0f, 0.75f, 1.5f);
    if (std::fabs(s - last_applied_scale_) > 0.005f || prefs.dark_theme != last_applied_dark_) {
        apply_studio_imgui_style(prefs.dark_theme, s);
        last_applied_scale_ = s;
        last_applied_dark_ = prefs.dark_theme;
    }

    const auto& pal = get_palette(prefs.dark_theme);
    const auto tel = engine_.telemetry();
    const ImGuiViewport* vp = ImGui::GetMainViewport();

    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushFont(fonts_.regular, 13.5f * s);

    ImGui::Begin("##CrossLinkServerRoot", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);

    render_top_bar(tel, pal, s, vp->WorkSize.x);

    const float body_h = std::max(100.0f, vp->WorkSize.y - 52.0f * s);
    ImGui::BeginChild("##main_body", ImVec2(vp->WorkSize.x, body_h), false);
    if (pending_scroll_y_ >= 0.0f) {
        ImGui::SetScrollY(pending_scroll_y_);
        pending_scroll_y_ = -1.0f;
    }

    render_server_view(engine_, ui_state_, pal, fonts_, s);

    ImGui::EndChild();

    render_toast(pal, s, vp->WorkSize.x, vp->WorkSize.y);

    ImGui::End();
    ImGui::PopFont();
    ImGui::PopStyleVar(3);
}

}  // namespace cls::ui
