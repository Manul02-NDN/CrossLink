#pragma once

#include <imgui.h>

#include <string>

#include "server/server_types.hpp"
#include "ui/studio_icons.hpp"
#include "ui/studio_theme.hpp"

namespace cls::ui {

// Styled studio hover tooltip (data-help equivalent). Call immediately after any ImGui item.
void studio_tooltip(const char* text, const StudioPalette& pal, float s);

// Apple/macOS-style pill toggle switch.
bool toggle_switch(const char* id, bool* value, const StudioPalette& pal, float s,
                   const char* tooltip = nullptr);

// Segmented pill control (supports optional icon-only compact mode for narrow breakpoints).
float calc_segmented_width(const char* const* labels, int count, float s,
                           const IconId* icons = nullptr, bool icon_only = false);
bool segmented_control(const char* id, const char* const* labels, int count, int* active_idx,
                       const StudioPalette& pal, float s, const IconId* icons = nullptr,
                       float height = 30.0f, bool icon_only = false);

// Compact rounded badge pill.
void draw_badge(const char* text, ImU32 bg_col, ImU32 text_col, ImU32 border_col, float s);
float calc_badge_width(const char* text, float s);

// Studio pill button with optional vector icon, disabled state, primary/active styles.
bool studio_button(const char* id, const char* label, const StudioPalette& pal, float s,
                   IconId icon = IconId::kNone, bool primary_white = false, bool active_blue = false,
                   float height = 30.0f, float min_width = 0.0f, bool disabled = false,
                   const char* tooltip = nullptr);

// Subtle borderless action link/button.
bool ghost_button(const char* id, const char* label, const StudioPalette& pal, float s,
                  ImU32 text_col = 0, float height = 24.0f, const char* tooltip = nullptr);

// Compact square icon-only button.
bool icon_button(const char* id, IconId icon, const StudioPalette& pal, float s, float box_size = 28.0f,
                 bool with_border = true, ImU32 icon_col = 0, const char* tooltip = nullptr);

// 14-icon picker grid with live "Авто" preview matching LANVID_FULL_SPEC §2.4.
bool render_icon_picker(const char* id, std::string& selected_key, const std::string& name_for_auto,
                        IconId fallback, const StudioPalette& pal, const StudioFonts& fonts, float s,
                        float avail_w);

// Exact 1 ms ▲/▼ stepper matching .lat-stepper in LANVID_FULL_SPEC §6.3.
bool latency_stepper(const char* id, int* value, int min_v, int max_v, const StudioPalette& pal,
                     const StudioFonts& fonts, float s);

// KPI telemetry card.
void draw_kpi_card(const char* id, const char* title, const char* top_right, bool top_right_pill,
                   const char* value, const char* unit, const char* subtitle, float progress_01,
                   ImU32 bar_col, const StudioPalette& pal, const StudioFonts& fonts, float s,
                   float width, float height, const char* tooltip = nullptr);

// Real-time multi-series telemetry graph + diagnostic chip strip.
void draw_realtime_telemetry_graph(const TelemetrySnapshot& tel, const StudioPalette& pal,
                                   const StudioFonts& fonts, float s, float width,
                                   float chart_h_override = 0.0f);

// Vertical studio mixer channel strip with dual animated peak meter, fader (magnetic 0 dB), Pan, dB, M/S.
struct FaderStripResult {
    bool gain_changed = false;
    bool pan_changed = false;
    bool mute_toggled = false;
    bool solo_toggled = false;
    bool name_clicked = false;
};
FaderStripResult vertical_fader_strip(const char* id, const char* label, float* gain_db, float* pan,
                                      bool* mute, bool* solo, float peak_l_db, float peak_r_db,
                                      bool is_master, const StudioPalette& pal,
                                      const StudioFonts& fonts, float s, float strip_w, float meter_h);

// Sleek horizontal slider with white circular thumb (ergonomic log scale for 1..2000 ms).
bool studio_slider_int(const char* id, int* value, int min_v, int max_v, const StudioPalette& pal,
                       float s, float width);

// Latency preset chip with inline 'x' delete button.
float preset_chip(const char* id, const char* name, int ms, bool selected, const StudioPalette& pal,
                  float s, bool* out_clicked, bool* out_delete);
float calc_preset_chip_width(const char* name, int ms, float s);

// Rotated 90-degree CCW vertical text (for Matrix axes and vertical column headers!).
void add_rotated_text_ccw90(ImDrawList* dl, ImFont* font, float font_size, ImVec2 bottom_left,
                            ImU32 col, const char* text);

// UTF-8 codepoint-safe string truncation.
std::string truncate_utf8(const std::string& str, size_t max_codepoints);

}  // namespace cls::ui
