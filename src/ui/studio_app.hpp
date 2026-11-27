#pragma once

#include <string>

#include "server/audio_server_engine.hpp"
#include "ui/studio_theme.hpp"
#include "ui/view_modals.hpp"

namespace cls::ui {

class StudioApp {
public:
    StudioApp(AudioServerEngine& engine, std::string gpu_renderer_name);

    void init_fonts(float display_scale);
    void render_frame();

    // Used by automated verification screenshot capture
    void set_active_tab(ActiveTab tab) {
        nav_.mobile_preview_mode = false;
        nav_.tab = tab;
    }
    void set_routing_view(int view_mode, int matrix_mode = 0) {
        nav_.mobile_preview_mode = false;
        nav_.tab = ActiveTab::kRouting;
        nav_.routing_view_mode = view_mode;
        auto p = engine_.ui_prefs();
        p.matrix_mode = matrix_mode;
        engine_.set_ui_prefs(p);
    }
    void set_mobile_preview(bool on, int mobile_tab = 0) {
        nav_.mobile_preview_mode = on;
        nav_.mobile_tab = mobile_tab;
    }
    void set_scroll_y(float y) { pending_scroll_y_ = y; }
    void set_zoom_pct(float pct);

private:
    float compute_auto_zoom_pct(float win_w) const;
    void handle_shortcuts(UiPreferences& prefs);
    void render_top_bar(const TelemetrySnapshot& tel, UiPreferences& prefs, const StudioPalette& pal,
                        float s, float win_w);
    void render_overflow_menu(UiPreferences& prefs, const StudioPalette& pal, float s);
    void render_toast(const StudioPalette& pal, float s, float win_w, float win_h);

    AudioServerEngine& engine_;
    StudioFonts fonts_{};
    UiNavigationState nav_{};
    ModalRequests modals_{};
    float last_applied_scale_ = -1.0f;
    bool last_applied_dark_ = true;
    float pending_scroll_y_ = -1.0f;
};

}  // namespace cls::ui
