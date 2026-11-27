#pragma once

#include "server/audio_server_engine.hpp"
#include "ui/studio_theme.hpp"
#include "ui/view_modals.hpp"

namespace cls::ui {

// Renders the Mobile Preview (iOS / Android 4-tab simulator from LANVID_FULL_SPEC §8)
// paired with the live CrossLink Personal Monitor Bus Server (UDP 5020, up to 8 IEM clients).
void render_mobile_view(AudioServerEngine& engine, UiNavigationState& nav, ModalRequests& modals,
                        const StudioPalette& pal, const StudioFonts& fonts, float s);

}  // namespace cls::ui
