#pragma once

#include <imgui.h>

namespace cls::ui {

struct StudioPalette {
    ImU32 bg_window = 0;
    ImU32 bg_topbar = 0;
    ImU32 bg_card = 0;
    ImU32 bg_card_elevated = 0;
    ImU32 bg_row = 0;
    ImU32 bg_row_hover = 0;
    ImU32 bg_pill = 0;
    ImU32 bg_pill_active = 0;
    ImU32 bg_input = 0;
    ImU32 bg_canvas = 0;
    ImU32 canvas_dot = 0;

    ImU32 border = 0;
    ImU32 border_subtle = 0;
    ImU32 border_strong = 0;

    ImU32 text_primary = 0;
    ImU32 text_secondary = 0;
    ImU32 text_muted = 0;

    ImU32 accent_blue = 0;
    ImU32 accent_blue_bg = 0;
    ImU32 accent_blue_border = 0;
    ImU32 accent_green = 0;
    ImU32 accent_green_bg = 0;
    ImU32 accent_amber = 0;
    ImU32 accent_amber_bg = 0;
    ImU32 accent_purple = 0;
    ImU32 accent_purple_bg = 0;
    ImU32 accent_teal = 0;
    ImU32 accent_yellow = 0;
    ImU32 accent_red = 0;
    ImU32 accent_red_bg = 0;

    ImU32 btn_primary_bg = 0;
    ImU32 btn_primary_hover = 0;
    ImU32 btn_primary_text = 0;

    ImU32 tooltip_bg = 0;
    ImU32 tooltip_fg = 0;

    ImU32 toggle_off = 0;
    ImU32 toggle_knob = 0;
    ImU32 meter_track = 0;
    ImU32 fader_track = 0;
    ImU32 fader_knob = 0;

    bool is_dark = true;
};

struct StudioFonts {
    ImFont* regular = nullptr;
    ImFont* bold = nullptr;
    ImFont* mono = nullptr;
};

// Loads OS Cyrillic/Ukrainian fonts into ImGui's dynamic font atlas.
void load_studio_fonts(StudioFonts& fonts, float raster_density);

// Returns exact dark or light palette matching styles.css design tokens.
const StudioPalette& get_palette(bool dark_theme);

// 12-color high-contrast wire palette from app.js (WIRE_PALETTE).
ImU32 wire_palette_color(int index);

// Applies ImGui style colors, rounding, and spacing for the active theme and UI zoom factor (0.7..2.0).
void apply_studio_imgui_style(bool dark_theme, float ui_scale);

}  // namespace cls::ui
