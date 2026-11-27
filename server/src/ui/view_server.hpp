#pragma once

#include <string>

#include "server/audio_server_engine.hpp"
#include "ui/studio_theme.hpp"

namespace cls::ui {

struct ServerUiState {
    std::string toast_text;
    double toast_until_time = 0.0;
    bool toast_is_error = false;
    std::string gpu_renderer_name = "SDL3";

    void show_toast(const std::string& msg, bool is_err = false, double duration_s = 3.0);
};

// Renders the single focused CrossLink Server view:
//   - Live KPI telemetry bar
//   - Physical OS Audio Devices (signal -> CrossLink protocol I/O)
//   - Native CrossLink Controller Integration
//   - Transport mode & Network hardware selection
//   - Codec settings
//   - CrossLink protocol settings
void render_server_view(AudioServerEngine& engine, ServerUiState& ui_state,
                        const StudioPalette& pal, const StudioFonts& fonts, float s);

}  // namespace cls::ui
