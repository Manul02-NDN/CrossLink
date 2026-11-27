#pragma once

#include "server/audio_server_engine.hpp"
#include "ui/studio_theme.hpp"
#include "ui/view_modals.hpp"

namespace cls::ui {

void render_monitoring_view(AudioServerEngine& engine, UiNavigationState& nav, ModalRequests& modals,
                            const StudioPalette& pal, const StudioFonts& fonts, float s);

}  // namespace cls::ui
