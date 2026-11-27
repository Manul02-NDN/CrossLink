#pragma once

#include <imgui.h>

#include <string>

#include "ui/studio_icons.hpp"
#include "ui/studio_theme.hpp"

namespace cls::ui {

// Apple/macOS-style pill toggle switch.
bool toggle_switch(const char* id, bool* value, const StudioPalette& pal, float s);

// Segmented pill control.
float calc_segmented_width(const char* const* labels, int count, float s,
                           const IconId* icons = nullptr);
bool segmented_control(const char* id, const char* const* labels, int count, int* active_idx,
                       const StudioPalette& pal, float s, const IconId* icons = nullptr,
                       float height = 30.0f);

// Compact rounded badge pill.
float calc_badge_width(const char* text, float s);
void draw_badge(const char* text, ImU32 bg_col, ImU32 text_col, ImU32 border_col, float s);

// Studio pill button with optional vector icon.
bool studio_button(const char* id, const char* label, const StudioPalette& pal, float s,
                   IconId icon = IconId::kNone, bool primary_white = false, bool active_blue = false,
                   float height = 30.0f, float min_width = 0.0f);

// Subtle borderless action button.
bool ghost_button(const char* id, const char* label, const StudioPalette& pal, float s,
                  ImU32 text_col = 0, float height = 24.0f);

// Compact square icon-only button.
bool icon_button(const char* id, IconId icon, const StudioPalette& pal, float s, float box_size = 28.0f,
                 bool with_border = true, ImU32 icon_col = 0, const char* tooltip = nullptr);

// Studio KPI telemetry card.
void draw_kpi_card(const char* id, const char* title, const char* top_right, bool top_right_pill,
                   const char* value, const char* unit, const char* subtitle, float progress_01,
                   ImU32 bar_col, const StudioPalette& pal, const StudioFonts& fonts, float s,
                   float width, float height);

// Compact inline horizontal peak VU meter bar (-60 .. +6 dBFS).
void draw_horizontal_vu_bar(ImDrawList* dl, ImVec2 pos, float width, float height, float peak_db,
                            const StudioPalette& pal, float s);

// Sleek horizontal slider with white circular thumb (log-ergonomic scale for 2..2000 ms).
bool studio_slider_int(const char* id, int* value, int min_v, int max_v, const StudioPalette& pal,
                       float s, float width);

// UTF-8 codepoint-safe string truncation.
std::string truncate_utf8(const std::string& str, size_t max_codepoints);

}  // namespace cls::ui
