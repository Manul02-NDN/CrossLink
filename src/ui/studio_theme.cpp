#include "ui/studio_theme.hpp"

#include <algorithm>
#include <filesystem>

#include "platform/app_paths.hpp"

namespace cls::ui {

namespace {

ImFont* try_load_first(ImGuiIO& io, const std::vector<std::string>& candidates, float base_size,
                       float raster_density) {
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.PixelSnapH = true;
    cfg.RasterizerDensity = std::clamp(raster_density, 1.0f, 3.0f);
    for (const auto& p : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(p.c_str(), base_size, &cfg)) {
#if defined(_WIN32)
                // Merge Segoe UI Symbol so studio glyphs (↔, →, ←, ▾, ▸, ●, −) render cleanly on Windows.
                const std::string sym_path = "C:/Windows/Fonts/seguisym.ttf";
                if (std::filesystem::exists(sym_path, ec)) {
                    ImFontConfig mcfg = cfg;
                    mcfg.MergeMode = true;
                    io.Fonts->AddFontFromFileTTF(sym_path.c_str(), base_size, &mcfg);
                }
#endif
                return f;
            }
        }
    }
    return nullptr;
}

StudioPalette make_dark_palette() {
    StudioPalette p{};
    p.is_dark = true;
    // Exact styles.css [data-theme="dark"] tokens
    p.bg_window        = IM_COL32(31, 31, 31, 255);     // #1f1f1f
    p.bg_topbar        = IM_COL32(24, 24, 24, 255);     // #181818
    p.bg_card          = IM_COL32(38, 38, 38, 255);     // #262626
    p.bg_card_elevated = IM_COL32(44, 44, 44, 255);     // #2c2c2c
    p.bg_row           = IM_COL32(38, 38, 38, 255);     // #262626
    p.bg_row_hover     = IM_COL32(48, 48, 50, 255);     // #303032
    p.bg_pill          = IM_COL32(46, 46, 46, 255);     // #2e2e2e
    p.bg_pill_active   = IM_COL32(68, 68, 70, 255);     // #444446
    p.bg_input         = IM_COL32(34, 34, 36, 255);     // #222224
    p.bg_canvas        = IM_COL32(26, 26, 26, 255);     // #1a1a1a
    p.canvas_dot       = IM_COL32(58, 58, 60, 255);     // rgba(255,255,255,.08)

    p.border           = IM_COL32(52, 52, 55, 255);     // rgba(255,255,255,.085)
    p.border_subtle    = IM_COL32(44, 44, 47, 255);
    p.border_strong    = IM_COL32(72, 72, 76, 255);     // rgba(255,255,255,.14)

    p.text_primary     = IM_COL32(236, 236, 236, 255);  // #ececec
    p.text_secondary   = IM_COL32(168, 168, 173, 255);  // #a8a8ad
    p.text_muted       = IM_COL32(118, 118, 123, 255);  // #76767b

    p.accent_blue        = IM_COL32(10, 132, 255, 255);   // #0a84ff
    p.accent_blue_bg     = IM_COL32(10, 132, 255, 42);    // rgba(10,132,255,.16)
    p.accent_blue_border = IM_COL32(10, 132, 255, 150);
    p.accent_green       = IM_COL32(48, 209, 88, 255);    // #30d158
    p.accent_green_bg    = IM_COL32(48, 209, 88, 42);
    p.accent_amber       = IM_COL32(255, 159, 10, 255);   // #ff9f0a
    p.accent_amber_bg    = IM_COL32(255, 159, 10, 44);
    p.accent_purple      = IM_COL32(191, 90, 242, 255);   // #bf5af2
    p.accent_purple_bg   = IM_COL32(191, 90, 242, 42);
    p.accent_teal        = IM_COL32(20, 184, 166, 255);   // #14b8a6
    p.accent_yellow      = IM_COL32(255, 214, 10, 255);   // #ffd60a
    p.accent_red         = IM_COL32(255, 69, 58, 255);    // #ff453a
    p.accent_red_bg      = IM_COL32(255, 69, 58, 46);

    p.btn_primary_bg    = IM_COL32(236, 236, 236, 255);  // #ececec
    p.btn_primary_hover = IM_COL32(216, 216, 220, 255);
    p.btn_primary_text  = IM_COL32(18, 18, 18, 255);     // #121212

    p.tooltip_bg = IM_COL32(58, 58, 60, 248);            // #3a3a3c
    p.tooltip_fg = IM_COL32(245, 245, 247, 255);         // #f5f5f7

    p.toggle_off  = IM_COL32(66, 66, 70, 255);
    p.toggle_knob = IM_COL32(250, 250, 252, 255);
    p.meter_track = IM_COL32(46, 46, 50, 255);
    p.fader_track = IM_COL32(54, 54, 58, 255);
    p.fader_knob  = IM_COL32(244, 244, 246, 255);
    return p;
}

StudioPalette make_light_palette() {
    StudioPalette p{};
    p.is_dark = false;
    // Exact styles.css [data-theme="light"] tokens
    p.bg_window        = IM_COL32(255, 255, 255, 255);  // #ffffff
    p.bg_topbar        = IM_COL32(249, 249, 249, 255);  // #f9f9f9
    p.bg_card          = IM_COL32(255, 255, 255, 255);  // #ffffff
    p.bg_card_elevated = IM_COL32(255, 255, 255, 255);  // #ffffff
    p.bg_row           = IM_COL32(255, 255, 255, 255);
    p.bg_row_hover     = IM_COL32(242, 242, 245, 255);
    p.bg_pill          = IM_COL32(243, 243, 244, 255);  // #f3f3f4
    p.bg_pill_active   = IM_COL32(255, 255, 255, 255);  // #ffffff
    p.bg_input         = IM_COL32(252, 252, 253, 255);
    p.bg_canvas        = IM_COL32(250, 250, 250, 255);  // #fafafa
    p.canvas_dot       = IM_COL32(224, 224, 228, 255);

    p.border           = IM_COL32(226, 226, 230, 255);
    p.border_subtle    = IM_COL32(236, 236, 240, 255);
    p.border_strong    = IM_COL32(204, 204, 212, 255);

    p.text_primary     = IM_COL32(13, 13, 13, 255);     // #0d0d0d
    p.text_secondary   = IM_COL32(93, 93, 98, 255);     // #5d5d62
    p.text_muted       = IM_COL32(143, 143, 148, 255);  // #8f8f94

    p.accent_blue        = IM_COL32(0, 122, 255, 255);    // #007aff
    p.accent_blue_bg     = IM_COL32(0, 122, 255, 25);
    p.accent_blue_border = IM_COL32(0, 122, 255, 120);
    p.accent_green       = IM_COL32(40, 180, 74, 255);    // #28b44a
    p.accent_green_bg    = IM_COL32(40, 180, 74, 28);
    p.accent_amber       = IM_COL32(224, 134, 0, 255);
    p.accent_amber_bg    = IM_COL32(255, 159, 10, 34);
    p.accent_purple      = IM_COL32(165, 80, 214, 255);   // #a550d6
    p.accent_purple_bg   = IM_COL32(165, 80, 214, 28);
    p.accent_teal        = IM_COL32(13, 148, 136, 255);
    p.accent_yellow      = IM_COL32(202, 138, 4, 255);
    p.accent_red         = IM_COL32(229, 55, 44, 255);    // #e5372c
    p.accent_red_bg      = IM_COL32(229, 55, 44, 28);

    p.btn_primary_bg    = IM_COL32(13, 13, 13, 255);      // #0d0d0d
    p.btn_primary_hover = IM_COL32(42, 42, 46, 255);
    p.btn_primary_text  = IM_COL32(255, 255, 255, 255);

    p.tooltip_bg = IM_COL32(29, 29, 31, 248);             // #1d1d1f
    p.tooltip_fg = IM_COL32(245, 245, 247, 255);

    p.toggle_off  = IM_COL32(206, 206, 212, 255);
    p.toggle_knob = IM_COL32(255, 255, 255, 255);
    p.meter_track = IM_COL32(232, 232, 236, 255);
    p.fader_track = IM_COL32(218, 218, 224, 255);
    p.fader_knob  = IM_COL32(255, 255, 255, 255);
    return p;
}

}  // namespace

void load_studio_fonts(StudioFonts& fonts, float raster_density) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    fonts.regular = try_load_first(io, get_ui_font_candidates(), 15.0f, raster_density);
    fonts.bold = try_load_first(io, get_ui_bold_font_candidates(), 15.0f, raster_density);
    fonts.mono = try_load_first(io, get_mono_font_candidates(), 14.0f, raster_density);

    if (!fonts.regular) fonts.regular = io.Fonts->AddFontDefault();
    if (!fonts.bold) fonts.bold = fonts.regular;
    if (!fonts.mono) fonts.mono = fonts.regular;
    io.FontDefault = fonts.regular;
}

const StudioPalette& get_palette(bool dark_theme) {
    static const StudioPalette kDark = make_dark_palette();
    static const StudioPalette kLight = make_light_palette();
    return dark_theme ? kDark : kLight;
}

ImU32 wire_palette_color(int index) {
    static const ImU32 kPalette[12] = {
        IM_COL32(10, 132, 255, 255),   // #0a84ff blue
        IM_COL32(48, 209, 88, 255),    // #30d158 green
        IM_COL32(255, 159, 10, 255),   // #ff9f0a amber
        IM_COL32(191, 90, 242, 255),   // #bf5af2 violet
        IM_COL32(255, 55, 95, 255),    // #ff375f rose
        IM_COL32(20, 184, 166, 255),   // #14b8a6 teal
        IM_COL32(249, 115, 22, 255),   // #f97316 orange
        IM_COL32(99, 102, 241, 255),   // #6366f1 indigo
        IM_COL32(234, 179, 8, 255),    // #eab308 yellow
        IM_COL32(6, 182, 212, 255),    // #06b6d4 cyan
        IM_COL32(236, 72, 153, 255),   // #ec4899 pink
        IM_COL32(132, 204, 22, 255),   // #84cc16 lime
    };
    const int i = ((index % 12) + 12) % 12;
    return kPalette[i];
}

void apply_studio_imgui_style(bool dark_theme, float ui_scale) {
    const auto& pal = get_palette(dark_theme);
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    if (dark_theme) ImGui::StyleColorsDark(&st);
    else ImGui::StyleColorsLight(&st);

    const float s = std::clamp(ui_scale, 0.70f, 2.00f);
    st.WindowPadding = ImVec2(16.0f * s, 16.0f * s);
    st.FramePadding = ImVec2(10.0f * s, 6.0f * s);
    st.ItemSpacing = ImVec2(8.0f * s, 8.0f * s);
    st.ItemInnerSpacing = ImVec2(6.0f * s, 4.0f * s);
    st.ScrollbarSize = 10.0f * s;
    st.WindowRounding = 16.0f * s;
    st.ChildRounding = 12.0f * s;
    st.FrameRounding = 8.5f * s;
    st.PopupRounding = 13.0f * s;
    st.ScrollbarRounding = 6.0f * s;
    st.GrabRounding = 6.0f * s;
    st.WindowBorderSize = 1.0f;
    st.ChildBorderSize = 1.0f;
    st.PopupBorderSize = 1.0f;
    st.FrameBorderSize = 1.0f;

    auto& c = st.Colors;
    c[ImGuiCol_WindowBg] = ImGui::ColorConvertU32ToFloat4(pal.bg_window);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImGui::ColorConvertU32ToFloat4(pal.bg_card_elevated);
    c[ImGuiCol_Border] = ImGui::ColorConvertU32ToFloat4(pal.border);
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Text] = ImGui::ColorConvertU32ToFloat4(pal.text_primary);
    c[ImGuiCol_TextDisabled] = ImGui::ColorConvertU32ToFloat4(pal.text_muted);
    c[ImGuiCol_FrameBg] = ImGui::ColorConvertU32ToFloat4(pal.bg_input);
    c[ImGuiCol_FrameBgHovered] = ImGui::ColorConvertU32ToFloat4(pal.bg_row_hover);
    c[ImGuiCol_FrameBgActive] = ImGui::ColorConvertU32ToFloat4(pal.bg_pill_active);
    c[ImGuiCol_Button] = ImGui::ColorConvertU32ToFloat4(pal.bg_pill);
    c[ImGuiCol_ButtonHovered] = ImGui::ColorConvertU32ToFloat4(pal.bg_row_hover);
    c[ImGuiCol_ButtonActive] = ImGui::ColorConvertU32ToFloat4(pal.bg_pill_active);
    c[ImGuiCol_Header] = ImGui::ColorConvertU32ToFloat4(pal.bg_pill_active);
    c[ImGuiCol_HeaderHovered] = ImGui::ColorConvertU32ToFloat4(pal.bg_row_hover);
    c[ImGuiCol_HeaderActive] = ImGui::ColorConvertU32ToFloat4(pal.accent_blue_bg);
    c[ImGuiCol_CheckMark] = ImGui::ColorConvertU32ToFloat4(pal.accent_blue);
    c[ImGuiCol_SliderGrab] = ImGui::ColorConvertU32ToFloat4(pal.fader_knob);
    c[ImGuiCol_SliderGrabActive] = ImGui::ColorConvertU32ToFloat4(pal.accent_blue);
    c[ImGuiCol_Separator] = ImGui::ColorConvertU32ToFloat4(pal.border_subtle);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImGui::ColorConvertU32ToFloat4(pal.border_strong);
    c[ImGuiCol_ScrollbarGrabHovered] = ImGui::ColorConvertU32ToFloat4(pal.text_muted);
    c[ImGuiCol_ScrollbarGrabActive] = ImGui::ColorConvertU32ToFloat4(pal.text_secondary);
    c[ImGuiCol_TitleBg] = ImGui::ColorConvertU32ToFloat4(pal.bg_topbar);
    c[ImGuiCol_TitleBgActive] = ImGui::ColorConvertU32ToFloat4(pal.bg_topbar);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, dark_theme ? 0.62f : 0.32f);
}

}  // namespace cls::ui
