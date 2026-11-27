#pragma once

#include <string>

#include "server/audio_server_engine.hpp"
#include "ui/studio_theme.hpp"
#include "ui/view_server.hpp"

namespace cls::ui {

class StudioApp {
public:
    StudioApp(AudioServerEngine& engine, std::string gpu_renderer_name);

    void init_fonts(float display_scale);
    void render_frame();
    void set_scroll_y(float y) { pending_scroll_y_ = y; }
    void set_zoom_pct(float pct);

private:
    void render_top_bar(const TelemetrySnapshot& tel, const StudioPalette& pal, float s, float win_w);
    void render_toast(const StudioPalette& pal, float s, float win_w, float win_h);

    AudioServerEngine& engine_;
    StudioFonts fonts_{};
    ServerUiState ui_state_{};
    float last_applied_scale_ = -1.0f;
    bool last_applied_dark_ = true;
    float pending_scroll_y_ = -1.0f;
};

}  // namespace cls::ui
