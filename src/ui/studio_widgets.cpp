#include "ui/studio_widgets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace cls::ui {

namespace {

float db_to_meter_norm(float db) {
    if (db <= -60.0f) return 0.0f;
    if (db >= 6.0f) return 1.0f;
    return (db + 60.0f) / 66.0f;
}

float db_to_fader_norm(float db) {
    const float clamped = std::clamp(db, -60.0f, 6.0f);
    if (clamped >= 0.0f) {
        return 0.84f + (clamped / 6.0f) * 0.16f;
    }
    return 0.84f * std::pow((clamped + 60.0f) / 60.0f, 1.35f);
}

float fader_norm_to_db(float norm) {
    const float n = std::clamp(norm, 0.0f, 1.0f);
    if (n >= 0.84f) {
        return ((n - 0.84f) / 0.16f) * 6.0f;
    }
    if (n <= 0.001f) return -60.0f;
    return -60.0f + 60.0f * std::pow(n / 0.84f, 1.0f / 1.35f);
}

}  // namespace

void studio_tooltip(const char* text, const StudioPalette& pal, float s) {
    if (!text || !*text) return;
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_NoSharedDelay)) return;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * s, 7.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(pal.tooltip_bg));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(pal.tooltip_fg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(pal.border_strong));
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(290.0f * s);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
}

bool toggle_switch(const char* id, bool* value, const StudioPalette& pal, float s,
                   const char* tooltip) {
    const float w = 36.0f * s;
    const float h = 20.0f * s;
    const float r = h * 0.5f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(w, h));
    bool changed = false;
    if (ImGui::IsItemClicked()) {
        *value = !(*value);
        changed = true;
    }
    const bool hovered = ImGui::IsItemHovered();
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (tooltip) studio_tooltip(tooltip, pal, s);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 bg = *value ? pal.accent_blue : pal.toggle_off;
    if (hovered && !*value) bg = pal.border_strong;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, r);
    const float pad = 2.5f * s;
    const float kx = *value ? (p.x + w - r) : (p.x + r);
    dl->AddCircleFilled(ImVec2(kx, p.y + r), r - pad, pal.toggle_knob, 18);
    return changed;
}

float calc_segmented_width(const char* const* labels, int count, float s, const IconId* icons,
                           bool icon_only) {
    const float pad_x = icon_only ? (10.0f * s) : (12.0f * s);
    const float inner_pad = 3.0f * s;
    const float icon_sz = 13.0f * s;
    const float icon_gap = 6.0f * s;
    float total_w = inner_pad * 2.0f;
    for (int i = 0; i < count && i < 16; ++i) {
        const bool has_ic = icons && icons[i] != IconId::kNone;
        if (icon_only && has_ic) {
            total_w += icon_sz + pad_x * 2.0f;
        } else {
            const ImVec2 ts = ImGui::CalcTextSize(labels[i]);
            total_w += ts.x + pad_x * 2.0f + (has_ic ? (icon_sz + icon_gap) : 0.0f);
        }
    }
    return total_w;
}

bool segmented_control(const char* id, const char* const* labels, int count, int* active_idx,
                       const StudioPalette& pal, float s, const IconId* icons, float height,
                       bool icon_only) {
    ImGui::PushID(id);
    const float h = height * s;
    const float pad_x = icon_only ? (10.0f * s) : (12.0f * s);
    const float inner_pad = 3.0f * s;
    const float icon_sz = 13.0f * s;
    const float icon_gap = 6.0f * s;

    float item_ws[16]{};
    float total_w = inner_pad * 2.0f;
    for (int i = 0; i < count && i < 16; ++i) {
        const bool has_ic = icons && icons[i] != IconId::kNone;
        if (icon_only && has_ic) {
            item_ws[i] = icon_sz + pad_x * 2.0f;
        } else {
            const ImVec2 ts = ImGui::CalcTextSize(labels[i]);
            item_ws[i] = ts.x + pad_x * 2.0f + (has_ic ? (icon_sz + icon_gap) : 0.0f);
        }
        total_w += item_ws[i];
    }

    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + total_w, p.y + h), pal.bg_pill, 9.0f * s);
    dl->AddRect(p, ImVec2(p.x + total_w, p.y + h), pal.border, 9.0f * s, 0, 1.0f);

    bool changed = false;
    float x = p.x + inner_pad;
    for (int i = 0; i < count && i < 16; ++i) {
        ImGui::SetCursorScreenPos(ImVec2(x, p.y + inner_pad));
        ImGui::PushID(i);
        const float iw = item_ws[i];
        const float ih = h - inner_pad * 2.0f;
        if (ImGui::InvisibleButton("##seg", ImVec2(iw, ih))) {
            if (*active_idx != i) {
                *active_idx = i;
                changed = true;
            }
        }
        const bool active = (*active_idx == i);
        const bool hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (icon_only) studio_tooltip(labels[i], pal, s);

        if (active) {
            dl->AddRectFilled(ImVec2(x, p.y + inner_pad), ImVec2(x + iw, p.y + h - inner_pad),
                              pal.bg_pill_active, 6.5f * s);
            dl->AddRect(ImVec2(x, p.y + inner_pad), ImVec2(x + iw, p.y + h - inner_pad),
                        pal.border_strong, 6.5f * s, 0, 1.0f);
        } else if (hovered) {
            dl->AddRectFilled(ImVec2(x, p.y + inner_pad), ImVec2(x + iw, p.y + h - inner_pad),
                              pal.bg_row_hover, 6.5f * s);
        }

        const ImU32 fg = active ? pal.text_primary : pal.text_secondary;
        const bool has_ic = icons && icons[i] != IconId::kNone;
        if (icon_only && has_ic) {
            draw_icon(dl, icons[i], ImVec2(x + iw * 0.5f, p.y + h * 0.5f), icon_sz, fg, 1.5f);
        } else {
            const ImVec2 ts = ImGui::CalcTextSize(labels[i]);
            const float content_w = ts.x + (has_ic ? (icon_sz + icon_gap) : 0.0f);
            float cx = x + (iw - content_w) * 0.5f;
            if (has_ic) {
                draw_icon(dl, icons[i], ImVec2(cx + icon_sz * 0.5f, p.y + h * 0.5f), icon_sz, fg, 1.4f);
                cx += icon_sz + icon_gap;
            }
            dl->AddText(ImVec2(cx, p.y + (h - ts.y) * 0.5f), fg, labels[i]);
        }
        ImGui::PopID();
        x += iw;
    }

    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y));
    ImGui::Dummy(ImVec2(total_w, h));
    ImGui::PopID();
    return changed;
}

float calc_badge_width(const char* text, float s) {
    ImGui::PushFont(ImGui::GetFont(), 11.5f * s);
    const ImVec2 ts = ImGui::CalcTextSize(text);
    ImGui::PopFont();
    return ts.x + 14.0f * s;
}

void draw_badge(const char* text, ImU32 bg_col, ImU32 text_col, ImU32 border_col, float s) {
    ImGui::PushFont(ImGui::GetFont(), 11.5f * s);
    const ImVec2 ts = ImGui::CalcTextSize(text);
    const float pad_x = 7.0f * s;
    const float h = 19.0f * s;
    const float w = ts.x + pad_x * 2.0f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg_col, 6.0f * s);
    if (border_col != 0) {
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), border_col, 6.0f * s, 0, 1.0f);
    }
    dl->AddText(ImVec2(p.x + pad_x, p.y + (h - ts.y) * 0.5f), text_col, text);
    ImGui::Dummy(ImVec2(w, h));
    ImGui::PopFont();
}

bool studio_button(const char* id, const char* label, const StudioPalette& pal, float s, IconId icon,
                   bool primary_white, bool active_blue, float height, float min_width, bool disabled,
                   const char* tooltip) {
    const float h = height * s;
    const float pad_x = 12.0f * s;
    const float icon_sz = 13.0f * s;
    const float icon_gap = (icon != IconId::kNone && label && *label) ? 6.0f * s : 0.0f;
    const ImVec2 ts = (label && *label) ? ImGui::CalcTextSize(label) : ImVec2(0, 0);
    float w = pad_x * 2.0f + ts.x + (icon != IconId::kNone ? icon_sz : 0.0f) + icon_gap;
    if (min_width > 0.0f) w = std::max(w, min_width * s);

    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool raw_click = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool clicked = !disabled && raw_click;
    const bool hovered = !disabled && ImGui::IsItemHovered();
    const bool held = !disabled && ImGui::IsItemActive();
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (tooltip) studio_tooltip(tooltip, pal, s);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 bg = pal.bg_pill;
    ImU32 brd = pal.border;
    ImU32 fg = disabled ? pal.text_muted : pal.text_primary;
    if (disabled) {
        bg = pal.bg_row;
        brd = pal.border_subtle;
    } else if (primary_white) {
        bg = hovered ? pal.btn_primary_hover : pal.btn_primary_bg;
        brd = 0;
        fg = pal.btn_primary_text;
    } else if (active_blue) {
        bg = pal.accent_blue_bg;
        brd = pal.accent_blue_border;
        fg = pal.accent_blue;
    } else {
        if (held) bg = pal.bg_pill_active;
        else if (hovered) bg = pal.bg_row_hover;
    }

    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, 8.5f * s);
    if (brd != 0) dl->AddRect(p, ImVec2(p.x + w, p.y + h), brd, 8.5f * s, 0, 1.0f);

    const float content_w = ts.x + (icon != IconId::kNone ? icon_sz : 0.0f) + icon_gap;
    float cx = p.x + (w - content_w) * 0.5f;
    if (icon != IconId::kNone) {
        draw_icon(dl, icon, ImVec2(cx + icon_sz * 0.5f, p.y + h * 0.5f), icon_sz, fg, 1.5f);
        cx += icon_sz + icon_gap;
    }
    if (label && *label) {
        dl->AddText(ImVec2(cx, p.y + (h - ts.y) * 0.5f), fg, label);
    }
    return clicked;
}

bool ghost_button(const char* id, const char* label, const StudioPalette& pal, float s,
                  ImU32 text_col, float height, const char* tooltip) {
    const float h = height * s;
    const float pad_x = 8.0f * s;
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float w = ts.x + pad_x * 2.0f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (tooltip) studio_tooltip(tooltip, pal, s);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), pal.bg_row_hover, 7.0f * s);
    }
    const ImU32 fg = hovered ? pal.text_primary : (text_col ? text_col : pal.text_secondary);
    dl->AddText(ImVec2(p.x + pad_x, p.y + (h - ts.y) * 0.5f), fg, label);
    return clicked;
}

bool icon_button(const char* id, IconId icon, const StudioPalette& pal, float s, float box_size,
                 bool with_border, ImU32 icon_col, const char* tooltip) {
    const float sz = box_size * s;
    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(sz, sz));
    const bool hovered = ImGui::IsItemHovered();
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (tooltip) studio_tooltip(tooltip, pal, s);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (with_border) {
        dl->AddRectFilled(p, ImVec2(p.x + sz, p.y + sz),
                          hovered ? pal.bg_row_hover : pal.bg_pill, 8.0f * s);
        dl->AddRect(p, ImVec2(p.x + sz, p.y + sz), pal.border, 8.0f * s, 0, 1.0f);
    } else if (hovered) {
        dl->AddRectFilled(p, ImVec2(p.x + sz, p.y + sz), pal.bg_row_hover, 7.0f * s);
    }
    const ImU32 fg = hovered ? pal.text_primary : (icon_col ? icon_col : pal.text_secondary);
    draw_icon(dl, icon, ImVec2(p.x + sz * 0.5f, p.y + sz * 0.5f), sz * 0.50f, fg, 1.5f);
    return clicked;
}

bool render_icon_picker(const char* id, std::string& selected_key, const std::string& name_for_auto,
                        IconId fallback, const StudioPalette& pal, const StudioFonts& fonts, float s,
                        float avail_w) {
    bool changed = false;
    ImGui::PushID(id);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImGui::PushFont(fonts.regular, 12.0f * s);
    ImGui::TextUnformatted("Іконка");
    ImGui::SameLine();
    ImGui::TextDisabled("%s", selected_key.empty() ? "(Підбір автоматично)" : "(Обрано вручну)");
    ImGui::PopFont();

    const float cell_h = 30.0f * s;
    const float gap = 5.0f * s;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    float cx = p0.x;
    float cy = p0.y;

    // First button: "Авто" showing live auto-picked icon
    const IconId auto_ic = auto_pick_icon_id(name_for_auto, fallback);
    const float auto_w = 66.0f * s;
    {
        const bool active = selected_key.empty();
        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        if (ImGui::InvisibleButton("##ic_auto", ImVec2(auto_w, cell_h))) {
            selected_key.clear();
            changed = true;
        }
        const bool hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        studio_tooltip("Визначати іконку автоматично за назвою", pal, s);

        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + auto_w, cy + cell_h),
                          active ? pal.accent_blue_bg : (hov ? pal.bg_row_hover : pal.bg_pill), 7.5f * s);
        dl->AddRect(ImVec2(cx, cy), ImVec2(cx + auto_w, cy + cell_h),
                    active ? pal.accent_blue : pal.border, 7.5f * s, 0, 1.0f);
        draw_icon(dl, auto_ic, ImVec2(cx + 15.0f * s, cy + cell_h * 0.5f), 14.0f * s,
                  active ? pal.accent_blue : pal.text_primary, 1.5f);
        ImGui::PushFont(fonts.regular, 11.5f * s);
        dl->AddText(ImVec2(cx + 28.0f * s, cy + (cell_h - 13.0f * s) * 0.5f),
                    active ? pal.accent_blue : pal.text_secondary, "Авто");
        ImGui::PopFont();
        cx += auto_w + gap;
    }

    const auto* list = get_picker_icons();
    const float cell_w = 32.0f * s;
    for (int i = 0; i < kPickerIconCount; ++i) {
        if (cx + cell_w > p0.x + avail_w) {
            cx = p0.x;
            cy += cell_h + gap;
        }
        const bool active = (selected_key == list[i].key);
        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        if (ImGui::InvisibleButton("##ic_btn", ImVec2(cell_w, cell_h))) {
            selected_key = list[i].key;
            changed = true;
        }
        const bool hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        studio_tooltip(list[i].label, pal, s);

        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cell_w, cy + cell_h),
                          active ? pal.accent_blue_bg : (hov ? pal.bg_row_hover : pal.bg_pill), 7.5f * s);
        dl->AddRect(ImVec2(cx, cy), ImVec2(cx + cell_w, cy + cell_h),
                    active ? pal.accent_blue : pal.border, 7.5f * s, 0, 1.0f);
        draw_icon(dl, list[i].icon, ImVec2(cx + cell_w * 0.5f, cy + cell_h * 0.5f), 14.5f * s,
                  active ? pal.accent_blue : pal.text_primary, 1.5f);
        ImGui::PopID();
        cx += cell_w + gap;
    }

    ImGui::SetCursorScreenPos(p0);
    ImGui::Dummy(ImVec2(avail_w, (cy - p0.y) + cell_h + 4.0f * s));
    ImGui::PopID();
    return changed;
}

bool latency_stepper(const char* id, int* value, int min_v, int max_v, const StudioPalette& pal,
                     const StudioFonts& fonts, float s) {
    bool changed = false;
    ImGui::PushID(id);
    const float w = 88.0f * s;
    const float h = 30.0f * s;
    const float btn_w = 22.0f * s;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), pal.bg_pill, 8.0f * s);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), pal.border, 8.0f * s, 0, 1.0f);
    dl->AddLine(ImVec2(p.x + w - btn_w, p.y + 1), ImVec2(p.x + w - btn_w, p.y + h - 1),
                pal.border_subtle, 1.0f);
    dl->AddLine(ImVec2(p.x + w - btn_w, p.y + h * 0.5f), ImVec2(p.x + w - 1, p.y + h * 0.5f),
                pal.border_subtle, 1.0f);

    // Drag/click numeric region
    ImGui::SetCursorScreenPos(p);
    ImGui::InvisibleButton("##val_drag", ImVec2(w - btn_w, h));
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f)) {
        const float dx = ImGui::GetIO().MouseDelta.x;
        if (std::fabs(dx) > 0.5f) {
            const int nv = std::clamp(*value + (dx > 0 ? 1 : -1), min_v, max_v);
            if (nv != *value) {
                *value = nv;
                changed = true;
            }
        }
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);

    char vbuf[24];
    std::snprintf(vbuf, sizeof(vbuf), "%d мс", *value);
    ImGui::PushFont(fonts.mono, 12.0f * s);
    const ImVec2 vs = ImGui::CalcTextSize(vbuf);
    dl->AddText(ImVec2(p.x + ((w - btn_w) - vs.x) * 0.5f, p.y + (h - vs.y) * 0.5f), pal.text_primary,
                vbuf);
    ImGui::PopFont();

    // Up button (+1 ms)
    ImGui::SetCursorScreenPos(ImVec2(p.x + w - btn_w, p.y));
    if (ImGui::InvisibleButton("##up", ImVec2(btn_w, h * 0.5f))) {
        const int nv = std::clamp(*value + 1, min_v, max_v);
        if (nv != *value) {
            *value = nv;
            changed = true;
        }
    }
    const bool hov_u = ImGui::IsItemHovered();
    if (hov_u) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    studio_tooltip("Збільшити затримку на 1 мс", pal, s);
    if (hov_u) {
        dl->AddRectFilled(ImVec2(p.x + w - btn_w + 1, p.y + 1),
                          ImVec2(p.x + w - 1, p.y + h * 0.5f), pal.bg_row_hover, 4.0f * s);
    }
    draw_icon(dl, IconId::kChevronUp, ImVec2(p.x + w - btn_w * 0.5f, p.y + h * 0.27f), 8.0f * s,
              hov_u ? pal.text_primary : pal.text_secondary, 1.5f);

    // Down button (-1 ms)
    ImGui::SetCursorScreenPos(ImVec2(p.x + w - btn_w, p.y + h * 0.5f));
    if (ImGui::InvisibleButton("##dn", ImVec2(btn_w, h * 0.5f))) {
        const int nv = std::clamp(*value - 1, min_v, max_v);
        if (nv != *value) {
            *value = nv;
            changed = true;
        }
    }
    const bool hov_d = ImGui::IsItemHovered();
    if (hov_d) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    studio_tooltip("Зменшити затримку на 1 мс", pal, s);
    if (hov_d) {
        dl->AddRectFilled(ImVec2(p.x + w - btn_w + 1, p.y + h * 0.5f),
                          ImVec2(p.x + w - 1, p.y + h - 1), pal.bg_row_hover, 4.0f * s);
    }
    draw_icon(dl, IconId::kChevronDown, ImVec2(p.x + w - btn_w * 0.5f, p.y + h * 0.74f), 8.0f * s,
              hov_d ? pal.text_primary : pal.text_secondary, 1.5f);

    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy(ImVec2(w, h));
    ImGui::PopID();
    return changed;
}

void draw_kpi_card(const char* id, const char* title, const char* top_right, bool top_right_pill,
                   const char* value, const char* unit, const char* subtitle, float progress_01,
                   ImU32 bar_col, const StudioPalette& pal, const StudioFonts& fonts, float s,
                   float width, float height, const char* tooltip) {
    ImGui::PushID(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float r = 13.0f * s;
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), pal.bg_card, r);
    dl->AddRect(p, ImVec2(p.x + width, p.y + height), pal.border, r, 0, 1.0f);

    const float pad = 16.0f * s;
    ImGui::PushFont(fonts.regular, 12.5f * s);
    dl->AddText(ImVec2(p.x + pad, p.y + pad), pal.text_secondary, title);

    if (top_right && *top_right) {
        const ImVec2 trs = ImGui::CalcTextSize(top_right);
        if (top_right_pill) {
            const float px = 8.0f * s;
            const float ph = 20.0f * s;
            const float pw = trs.x + px * 2.0f;
            const ImVec2 bp{p.x + width - pad - pw, p.y + pad - 2.0f * s};
            dl->AddRectFilled(bp, ImVec2(bp.x + pw, bp.y + ph), pal.bg_pill_active, 6.0f * s);
            dl->AddText(ImVec2(bp.x + px, bp.y + (ph - trs.y) * 0.5f), pal.text_primary, top_right);
        } else {
            dl->AddText(ImVec2(p.x + width - pad - trs.x, p.y + pad), pal.text_muted, top_right);
        }
    }
    ImGui::PopFont();

    const float val_y = p.y + 42.0f * s;
    ImGui::PushFont(fonts.bold, 28.0f * s);
    const ImVec2 vs = ImGui::CalcTextSize(value);
    dl->AddText(ImVec2(p.x + pad, val_y), pal.text_primary, value);
    ImGui::PopFont();

    if (unit && *unit) {
        ImGui::PushFont(fonts.regular, 13.0f * s);
        const ImVec2 us = ImGui::CalcTextSize(unit);
        dl->AddText(ImVec2(p.x + pad + vs.x + 5.0f * s, val_y + vs.y - us.y - 3.0f * s),
                    pal.text_secondary, unit);
        ImGui::PopFont();
    }

    ImGui::PushFont(fonts.regular, 11.5f * s);
    const std::string sub_tr = truncate_utf8(subtitle ? subtitle : "", size_t(std::max(18.0f, (width - pad * 2.0f) / (6.3f * s))));
    dl->AddText(ImVec2(p.x + pad, p.y + height - 34.0f * s), pal.text_muted, sub_tr.c_str());
    ImGui::PopFont();

    const float bar_y = p.y + height - 14.0f * s;
    const float bar_h = 3.5f * s;
    const float bar_w = width - pad * 2.0f;
    dl->AddRectFilled(ImVec2(p.x + pad, bar_y), ImVec2(p.x + pad + bar_w, bar_y + bar_h),
                      pal.meter_track, bar_h * 0.5f);
    const float fill_w = std::clamp(progress_01, 0.0f, 1.0f) * bar_w;
    if (fill_w > 1.0f) {
        dl->AddRectFilled(ImVec2(p.x + pad, bar_y), ImVec2(p.x + pad + fill_w, bar_y + bar_h),
                          bar_col, bar_h * 0.5f);
    }

    ImGui::Dummy(ImVec2(width, height));
    if (tooltip) studio_tooltip(tooltip, pal, s);
    ImGui::PopID();
}

void draw_realtime_telemetry_graph(const TelemetrySnapshot& tel, const StudioPalette& pal,
                                   const StudioFonts& fonts, float s, float width,
                                   float chart_h_override) {
    const float chart_h = chart_h_override > 40.0f ? chart_h_override : (146.0f * s);
    const float card_h = chart_h + 86.0f * s;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float r = 13.0f * s;
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + card_h), pal.bg_card, r);
    dl->AddRect(p, ImVec2(p.x + width, p.y + card_h), pal.border, r, 0, 1.0f);

    const float pad = 16.0f * s;

    ImGui::PushFont(fonts.regular, 13.0f * s);
    dl->AddText(ImVec2(p.x + pad, p.y + 13.0f * s), pal.text_secondary,
                "Трафік, затримка і провали потоку в реальному часі");

    struct Leg {
        const char* label;
        ImU32 col;
    };
    const Leg legs[3] = {
        {"Провал / втрата", pal.accent_red},
        {"Затримка (мс)", pal.accent_purple},
        {"Трафік (Мбіт/с)", pal.accent_blue},
    };
    float lx = p.x + width - pad;
    ImGui::PushFont(fonts.regular, 11.5f * s);
    for (int i = 0; i < 3; ++i) {
        const ImVec2 ls = ImGui::CalcTextSize(legs[i].label);
        lx -= ls.x;
        if (lx > p.x + 280.0f * s) {
            dl->AddText(ImVec2(lx, p.y + 14.0f * s), pal.text_secondary, legs[i].label);
            lx -= 12.0f * s;
            dl->AddCircleFilled(ImVec2(lx + 4.0f * s, p.y + 14.0f * s + ls.y * 0.5f), 3.5f * s,
                                legs[i].col, 10);
            lx -= 14.0f * s;
        }
    }
    ImGui::PopFont();
    ImGui::PopFont();

    const ImVec2 g0{p.x + pad, p.y + 40.0f * s};
    const ImVec2 g1{p.x + width - pad, p.y + 40.0f * s + chart_h};
    const float gw = std::max(10.0f, g1.x - g0.x);
    const float gh = std::max(10.0f, g1.y - g0.y);
    dl->AddRectFilled(g0, g1, pal.bg_canvas, 8.0f * s);
    dl->AddRect(g0, g1, pal.border_subtle, 8.0f * s, 0, 1.0f);

    float max_mbps = 25.0f;
    float max_lat = 20.0f;
    for (int i = 0; i < tel.hist_count; ++i) {
        max_mbps = std::max(max_mbps, tel.hist_mbps[size_t(i)] * 1.25f);
        max_lat = std::max(max_lat, tel.hist_latency_ms[size_t(i)] * 1.35f);
    }
    max_mbps = std::ceil(max_mbps / 5.0f) * 5.0f;
    max_lat = std::ceil(max_lat / 10.0f) * 10.0f;

    for (int i = 1; i <= 3; ++i) {
        const float gy = g0.y + gh * (float(i) / 4.0f);
        dl->AddLine(ImVec2(g0.x + 1, gy), ImVec2(g1.x - 1, gy), pal.border_subtle, 1.0f);
    }

    char scale_buf[96];
    std::snprintf(scale_buf, sizeof(scale_buf), "Масштаб: до %.0f Мбіт/с · %.0f мс", max_mbps, max_lat);
    ImGui::PushFont(fonts.regular, 10.5f * s);
    dl->AddText(ImVec2(g0.x + 10.0f * s, g0.y + 6.0f * s), pal.text_muted, scale_buf);
    ImGui::PopFont();

    const int n = tel.hist_count;
    if (n >= 2) {
        const int start = (tel.hist_head - n + kTelemetryHistorySize) % kTelemetryHistorySize;
        ImVec2 prev_b{}, prev_l{};
        const ImU32 fill_top = (pal.accent_blue & 0x00FFFFFFu) | (42u << 24);
        const ImU32 fill_bot = (pal.accent_blue & 0x00FFFFFFu) | (4u << 24);
        for (int i = 0; i < n; ++i) {
            const int idx = (start + i) % kTelemetryHistorySize;
            const float x = g0.x + (float(i) / float(kTelemetryHistorySize - 1)) * gw;
            const float nb = std::clamp(tel.hist_mbps[size_t(idx)] / max_mbps, 0.0f, 1.0f);
            const float nl = std::clamp(tel.hist_latency_ms[size_t(idx)] / max_lat, 0.0f, 1.0f);
            const ImVec2 pb{x, g1.y - 4.0f * s - nb * (gh - 12.0f * s)};
            const ImVec2 pl{x, g1.y - 4.0f * s - nl * (gh - 12.0f * s)};

            if (i > 0) {
                dl->AddQuadFilled(prev_b, pb, ImVec2(pb.x, g1.y - 1), ImVec2(prev_b.x, g1.y - 1), fill_top);
                dl->AddQuadFilled(ImVec2(prev_b.x, (prev_b.y + g1.y) * 0.5f),
                                  ImVec2(pb.x, (pb.y + g1.y) * 0.5f),
                                  ImVec2(pb.x, g1.y - 1), ImVec2(prev_b.x, g1.y - 1), fill_bot);
                dl->AddLine(prev_b, pb, pal.accent_blue, 1.8f * s);
                dl->AddLine(prev_l, pl, pal.accent_purple, 1.6f * s);
            }
            if (tel.hist_dropout[size_t(idx)]) {
                dl->AddLine(ImVec2(x, g0.y + 5.0f * s), ImVec2(x, g1.y - 3.0f * s), pal.accent_red,
                            2.0f * s);
                dl->AddCircleFilled(ImVec2(x, g0.y + 9.0f * s), 3.0f * s, pal.accent_red, 10);
            }
            prev_b = pb;
            prev_l = pl;
        }
    }

    const float chip_y = g1.y + 10.0f * s;
    const float chip_h = 24.0f * s;
    float cx = p.x + pad;

    auto draw_chip = [&](const char* k, const char* v, ImU32 val_col) {
        ImGui::PushFont(fonts.regular, 11.2f * s);
        const ImVec2 ks = ImGui::CalcTextSize(k);
        const ImVec2 vs = ImGui::CalcTextSize(v);
        const float px = 8.0f * s;
        const float cw = px * 2.0f + ks.x + 5.0f * s + vs.x;
        if (cx + cw > p.x + width - pad) {
            ImGui::PopFont();
            return;
        }
        dl->AddRectFilled(ImVec2(cx, chip_y), ImVec2(cx + cw, chip_y + chip_h), pal.bg_pill, 6.5f * s);
        dl->AddRect(ImVec2(cx, chip_y), ImVec2(cx + cw, chip_y + chip_h), pal.border_subtle, 6.5f * s, 0,
                    1.0f);
        dl->AddText(ImVec2(cx + px, chip_y + (chip_h - ks.y) * 0.5f), pal.text_muted, k);
        dl->AddText(ImVec2(cx + px + ks.x + 5.0f * s, chip_y + (chip_h - vs.y) * 0.5f), val_col, v);
        cx += cw + 7.0f * s;
        ImGui::PopFont();
    };

    char b1[32], b2[32];
    std::snprintf(b1, sizeof(b1), "%d%%", tel.buffer_headroom_pct);
    std::snprintf(b2, sizeof(b2), "%llu", static_cast<unsigned long long>(tel.xruns));
    draw_chip("Запас буфера:", b1, tel.buffer_headroom_pct >= 70 ? pal.accent_green : pal.accent_amber);
    draw_chip("Провали (XRuns):", b2, tel.xruns == 0 ? pal.accent_green : pal.accent_red);
    draw_chip("Останній провал:", tel.last_dropout_text.c_str(), pal.text_primary);
    draw_chip("Захист:", tel.protection_chip_label.c_str(), pal.text_primary);
    draw_chip("Тактування:", tel.clock_chip_label.c_str(), pal.text_primary);
    if (!tel.simd_info.empty()) {
        draw_chip("SIMD:", tel.simd_info.c_str(), pal.accent_blue);
    }
    if (tel.dual_nic_active) {
        draw_chip("Dual-NIC:", "1+1 Активно", pal.accent_green);
    }
    if (tel.remote_server_mode) {
        draw_chip("Сервер:", tel.main_server_label.c_str(),
                  tel.main_server_connected ? pal.accent_green : pal.accent_amber);
    }

    ImGui::Dummy(ImVec2(width, card_h));
}

FaderStripResult vertical_fader_strip(const char* id, const char* label, float* gain_db, float* pan,
                                      bool* mute, bool* solo, float peak_l_db, float peak_r_db,
                                      bool is_master, const StudioPalette& pal,
                                      const StudioFonts& fonts, float s, float strip_w, float meter_h) {
    FaderStripResult res{};
    ImGui::PushID(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const bool has_pan = (!is_master && pan != nullptr);
    const float total_h = meter_h + (has_pan ? 96.0f : 76.0f) * s;

    // Channel name centered at top (clickable to rename)
    ImGui::PushFont(is_master ? fonts.bold : fonts.regular, 12.2f * s);
    const std::string lbl_tr = truncate_utf8(label ? label : "", size_t(std::max(6.0f, strip_w / (7.5f * s))));
    const ImVec2 ls = ImGui::CalcTextSize(lbl_tr.c_str());
    const float label_x = p.x + (strip_w - std::min(ls.x, strip_w - 4.0f * s)) * 0.5f;
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y));
    if (ImGui::InvisibleButton("##lbl", ImVec2(strip_w, 22.0f * s))) {
        res.name_clicked = true;
    }
    const ImU32 lbl_col = ImGui::IsItemHovered() ? pal.accent_blue : pal.text_primary;
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    dl->AddText(ImVec2(label_x, p.y + 2.0f * s), lbl_col, lbl_tr.c_str());
    ImGui::PopFont();

    const float area_y0 = p.y + 26.0f * s;
    const float area_y1 = area_y0 + meter_h;

    const float meter_center_x = p.x + strip_w * (is_master ? 0.48f : 0.36f);
    const float fader_center_x = p.x + strip_w * (is_master ? 0.72f : 0.62f);

    if (is_master) {
        const float tick_dbs[5] = {6.0f, 0.0f, -12.0f, -24.0f, -48.0f};
        const char* tick_lbls[5] = {"+6", "0", "-12", "-24", "-48"};
        ImGui::PushFont(fonts.mono, 10.0f * s);
        for (int i = 0; i < 5; ++i) {
            const float n = db_to_fader_norm(tick_dbs[i]);
            const float ty = area_y1 - n * meter_h;
            const ImVec2 ts = ImGui::CalcTextSize(tick_lbls[i]);
            dl->AddText(ImVec2(p.x + 2.0f * s, ty - ts.y * 0.5f), pal.text_muted, tick_lbls[i]);
        }
        ImGui::PopFont();
    }

    // Dual stereo vertical peak meter bars
    const float bar_w = 4.0f * s;
    const float bar_gap = 2.0f * s;
    auto draw_meter_bar = [&](float bx, float db) {
        dl->AddRectFilled(ImVec2(bx, area_y0), ImVec2(bx + bar_w, area_y1), pal.meter_track, 2.0f * s);
        const float norm = db_to_meter_norm(db);
        if (norm > 0.005f) {
            const float fill_h = norm * meter_h;
            const float y_top = area_y1 - fill_h;
            const float yellow_y = area_y1 - db_to_meter_norm(-6.0f) * meter_h;
            const float red_y = area_y1 - db_to_meter_norm(-1.0f) * meter_h;

            const float g_top = std::max(y_top, yellow_y);
            if (g_top < area_y1) {
                dl->AddRectFilled(ImVec2(bx, g_top), ImVec2(bx + bar_w, area_y1), pal.accent_green,
                                  1.5f * s);
            }
            if (y_top < yellow_y) {
                const float y_hi = std::max(y_top, red_y);
                dl->AddRectFilled(ImVec2(bx, y_hi), ImVec2(bx + bar_w, yellow_y), pal.accent_amber,
                                  1.5f * s);
            }
            if (y_top < red_y) {
                dl->AddRectFilled(ImVec2(bx, y_top), ImVec2(bx + bar_w, red_y), pal.accent_red,
                                  1.5f * s);
            }
        }
    };
    draw_meter_bar(meter_center_x - bar_w - bar_gap * 0.5f, *mute ? -120.0f : peak_l_db);
    draw_meter_bar(meter_center_x + bar_gap * 0.5f, *mute ? -120.0f : peak_r_db);

    // Fader rail + 0 dB tick + interactive vertical drag with magnetic zero
    const float rail_w = 3.0f * s;
    dl->AddRectFilled(ImVec2(fader_center_x - rail_w * 0.5f, area_y0),
                      ImVec2(fader_center_x + rail_w * 0.5f, area_y1), pal.fader_track, 1.5f * s);
    const float zero_y = area_y1 - db_to_fader_norm(0.0f) * meter_h;
    dl->AddLine(ImVec2(fader_center_x - 8.0f * s, zero_y),
                ImVec2(fader_center_x + 8.0f * s, zero_y), pal.border_strong, 1.0f);

    const float hit_w = 26.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(fader_center_x - hit_w * 0.5f, area_y0 - 4.0f * s));
    ImGui::InvisibleButton("##fader", ImVec2(hit_w, meter_h + 8.0f * s));
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        *gain_db = 0.0f;
        res.gain_changed = true;
    } else if (ImGui::IsItemActive()) {
        const float my = ImGui::GetIO().MousePos.y;
        const float norm = std::clamp((area_y1 - my) / meter_h, 0.0f, 1.0f);
        float new_db = std::round(fader_norm_to_db(norm) * 2.0f) * 0.5f;
        // Magnetic zero snap around 0.0 dB (matching LANVID_FULL_SPEC §6.1)
        if (std::fabs(new_db) <= 0.6f) new_db = 0.0f;
        if (std::fabs(new_db - *gain_db) > 0.01f) {
            *gain_db = new_db;
            res.gain_changed = true;
        }
    }

    const float knob_y = area_y1 - db_to_fader_norm(*gain_db) * meter_h;
    const float kw = 20.0f * s;
    const float kh = 9.0f * s;
    dl->AddRectFilled(ImVec2(fader_center_x - kw * 0.5f, knob_y - kh * 0.5f),
                      ImVec2(fader_center_x + kw * 0.5f, knob_y + kh * 0.5f), pal.fader_knob,
                      kh * 0.5f);
    dl->AddRect(ImVec2(fader_center_x - kw * 0.5f, knob_y - kh * 0.5f),
                ImVec2(fader_center_x + kw * 0.5f, knob_y + kh * 0.5f), pal.border_strong,
                kh * 0.5f, 0, 1.0f);
    dl->AddLine(ImVec2(fader_center_x - kw * 0.25f, knob_y),
                ImVec2(fader_center_x + kw * 0.25f, knob_y), pal.text_muted, 1.2f);

    // Numeric dB readout
    char db_buf[24];
    if (*gain_db <= -59.5f) std::snprintf(db_buf, sizeof(db_buf), "-inf");
    else std::snprintf(db_buf, sizeof(db_buf), "%.1f", *gain_db);
    ImGui::PushFont(fonts.mono, 11.0f * s);
    const ImVec2 dbs = ImGui::CalcTextSize(db_buf);
    dl->AddText(ImVec2(p.x + (strip_w - dbs.x) * 0.5f, area_y1 + 6.0f * s), pal.text_secondary, db_buf);
    ImGui::PopFont();

    float cur_y = area_y1 + 23.0f * s;

    // Compact interactive Pan bar (L · C · R) for native CrossLink PersonalMonitorChannelMix::pan
    if (has_pan) {
        const float pw = std::min(strip_w - 14.0f * s, 54.0f * s);
        const float ph = 14.0f * s;
        const float px = p.x + (strip_w - pw) * 0.5f;
        ImGui::SetCursorScreenPos(ImVec2(px, cur_y));
        ImGui::InvisibleButton("##pan", ImVec2(pw, ph));
        if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        }
        studio_tooltip("Панорама L/R (подвійний клік — центр)", pal, s);
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            *pan = 0.0f;
            res.pan_changed = true;
        } else if (ImGui::IsItemActive()) {
            const float norm = std::clamp((ImGui::GetIO().MousePos.x - px) / std::max(1.0f, pw), 0.0f, 1.0f);
            float np = std::round((norm * 2.0f - 1.0f) * 20.0f) / 20.0f;
            if (std::fabs(np) < 0.08f) np = 0.0f;
            if (std::fabs(np - *pan) > 0.01f) {
                *pan = np;
                res.pan_changed = true;
            }
        }
        const float track_y = cur_y + ph * 0.5f;
        dl->AddRectFilled(ImVec2(px, track_y - 2.0f * s), ImVec2(px + pw, track_y + 2.0f * s),
                          pal.fader_track, 2.0f * s);
        const float mid_x = px + pw * 0.5f;
        const float knob_x = px + (*pan * 0.5f + 0.5f) * pw;
        if (std::fabs(*pan) > 0.02f) {
            dl->AddRectFilled(ImVec2(std::min(mid_x, knob_x), track_y - 2.0f * s),
                              ImVec2(std::max(mid_x, knob_x), track_y + 2.0f * s),
                              pal.accent_blue, 2.0f * s);
        }
        dl->AddCircleFilled(ImVec2(knob_x, track_y), 4.2f * s, pal.fader_knob, 12);
        dl->AddCircle(ImVec2(knob_x, track_y), 4.2f * s, pal.border_strong, 12, 1.0f);
        cur_y += 20.0f * s;
    }

    // M & S square toggle buttons
    const float btn_sz = 20.0f * s;
    const float btn_y = cur_y + 2.0f * s;
    auto draw_ms_btn = [&](const char* bid, const char* txt, float bx, bool active, ImU32 active_bg,
                           ImU32 active_fg) -> bool {
        ImGui::SetCursorScreenPos(ImVec2(bx, btn_y));
        const bool clk = ImGui::InvisibleButton(bid, ImVec2(btn_sz, btn_sz));
        const bool hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const ImU32 bg = active ? active_bg : (hov ? pal.bg_row_hover : pal.bg_pill);
        const ImU32 fg = active ? active_fg : pal.text_secondary;
        dl->AddRectFilled(ImVec2(bx, btn_y), ImVec2(bx + btn_sz, btn_y + btn_sz), bg, 5.0f * s);
        dl->AddRect(ImVec2(bx, btn_y), ImVec2(bx + btn_sz, btn_y + btn_sz),
                    active ? active_fg : pal.border_subtle, 5.0f * s, 0, 1.0f);
        ImGui::PushFont(fonts.bold, 10.5f * s);
        const ImVec2 ts = ImGui::CalcTextSize(txt);
        dl->AddText(ImVec2(bx + (btn_sz - ts.x) * 0.5f, btn_y + (btn_sz - ts.y) * 0.5f), fg, txt);
        ImGui::PopFont();
        return clk;
    };

    if (is_master || !solo) {
        const float mx = p.x + (strip_w - btn_sz) * 0.5f;
        if (draw_ms_btn("##m", "M", mx, *mute, pal.accent_red_bg, pal.accent_red)) {
            *mute = !(*mute);
            res.mute_toggled = true;
        }
    } else {
        const float gap = 5.0f * s;
        const float sx0 = p.x + (strip_w - btn_sz * 2.0f - gap) * 0.5f;
        if (draw_ms_btn("##m", "M", sx0, *mute, pal.accent_red_bg, pal.accent_red)) {
            *mute = !(*mute);
            res.mute_toggled = true;
        }
        if (draw_ms_btn("##s", "S", sx0 + btn_sz + gap, *solo, pal.accent_amber_bg, pal.accent_amber)) {
            *solo = !(*solo);
            res.solo_toggled = true;
        }
    }

    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy(ImVec2(strip_w, total_h));
    ImGui::PopID();
    return res;
}

bool studio_slider_int(const char* id, int* value, int min_v, int max_v, const StudioPalette& pal,
                       float s, float width) {
    const float h = 22.0f * s;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(width, h));
    const bool hov = ImGui::IsItemHovered();
    const bool act = ImGui::IsItemActive();
    if (hov || act) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    bool changed = false;
    const float pad_x = 8.0f * s;
    const float track_w = std::max(10.0f, width - pad_x * 2.0f);
    auto val_to_t = [&](int v) -> float {
        const double lo = std::log(double(std::max(1, min_v)));
        const double hi = std::log(double(std::max(min_v + 1, max_v)));
        const double cur = std::log(double(std::clamp(v, min_v, max_v)));
        return float(std::clamp((cur - lo) / (hi - lo), 0.0, 1.0));
    };
    auto t_to_val = [&](float t) -> int {
        const double lo = std::log(double(std::max(1, min_v)));
        const double hi = std::log(double(std::max(min_v + 1, max_v)));
        const double raw = std::exp(lo + double(std::clamp(t, 0.0f, 1.0f)) * (hi - lo));
        return std::clamp(int(std::lrint(raw)), min_v, max_v);
    };

    if (act) {
        const float t = (ImGui::GetIO().MousePos.x - (p.x + pad_x)) / track_w;
        const int nv = t_to_val(t);
        if (nv != *value) {
            *value = nv;
            changed = true;
        }
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = p.y + h * 0.5f;
    const float th = 4.0f * s;
    const float kx = p.x + pad_x + val_to_t(*value) * track_w;
    dl->AddRectFilled(ImVec2(p.x + pad_x, cy - th * 0.5f),
                      ImVec2(p.x + pad_x + track_w, cy + th * 0.5f), pal.fader_track, th * 0.5f);
    dl->AddRectFilled(ImVec2(p.x + pad_x, cy - th * 0.5f), ImVec2(kx, cy + th * 0.5f),
                      pal.accent_blue, th * 0.5f);
    dl->AddCircleFilled(ImVec2(kx, cy), 7.5f * s, pal.fader_knob, 20);
    dl->AddCircle(ImVec2(kx, cy), 7.5f * s, pal.border_strong, 20, 1.0f);
    return changed;
}

float calc_preset_chip_width(const char* name, int ms, float s) {
    char full[96];
    std::snprintf(full, sizeof(full), "%s  %d мс", name, ms);
    ImGui::PushFont(ImGui::GetFont(), 12.0f * s);
    const ImVec2 ts = ImGui::CalcTextSize(full);
    ImGui::PopFont();
    return 10.0f * s + ts.x + 6.0f * s + 20.0f * s;
}

float preset_chip(const char* id, const char* name, int ms, bool selected, const StudioPalette& pal,
                  float s, bool* out_clicked, bool* out_delete) {
    *out_clicked = false;
    *out_delete = false;
    ImGui::PushID(id);
    char full[96];
    std::snprintf(full, sizeof(full), "%s  %d мс", name, ms);

    ImGui::PushFont(ImGui::GetFont(), 12.0f * s);
    const ImVec2 ts = ImGui::CalcTextSize(full);
    const float h = 28.0f * s;
    const float pad_l = 10.0f * s;
    const float del_w = 20.0f * s;
    const float w = pad_l + ts.x + 6.0f * s + del_w;

    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImGui::SetCursorScreenPos(p);
    if (ImGui::InvisibleButton("##sel", ImVec2(w - del_w, h))) *out_clicked = true;
    const bool hov_sel = ImGui::IsItemHovered();
    if (hov_sel) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    ImGui::SetCursorScreenPos(ImVec2(p.x + w - del_w, p.y));
    if (ImGui::InvisibleButton("##del", ImVec2(del_w, h))) *out_delete = true;
    const bool hov_del = ImGui::IsItemHovered();
    if (hov_del) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    const ImU32 bg = selected ? pal.accent_blue_bg : (hov_sel ? pal.bg_row_hover : pal.bg_pill);
    const ImU32 brd = selected ? pal.accent_blue_border : pal.border;
    const ImU32 fg = selected ? pal.accent_blue : pal.text_primary;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, 8.0f * s);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), brd, 8.0f * s, 0, 1.0f);
    dl->AddText(ImVec2(p.x + pad_l, p.y + (h - ts.y) * 0.5f), fg, full);
    draw_icon(dl, IconId::kCloseX, ImVec2(p.x + w - del_w * 0.55f, p.y + h * 0.5f), 8.5f * s,
              hov_del ? pal.accent_red : pal.text_muted, 1.3f);

    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy(ImVec2(w, h));
    ImGui::PopFont();
    ImGui::PopID();
    return w;
}

void add_rotated_text_ccw90(ImDrawList* dl, ImFont* font, float font_size, ImVec2 bottom_left,
                            ImU32 col, const char* text) {
    if (!dl || !font || !text || !*text) return;
    const int vtx_start = dl->VtxBuffer.Size;
    dl->AddText(font, font_size, bottom_left, col, text);
    const int vtx_end = dl->VtxBuffer.Size;
    for (int i = vtx_start; i < vtx_end; ++i) {
        ImVec2& pos = dl->VtxBuffer[i].pos;
        const float dx = pos.x - bottom_left.x;
        const float dy = pos.y - bottom_left.y;
        // Rotate 90 degrees CCW around bottom_left: (dx, dy) -> (dy, -dx)
        pos.x = bottom_left.x + dy;
        pos.y = bottom_left.y - dx;
    }
}

std::string truncate_utf8(const std::string& str, size_t max_codepoints) {
    if (max_codepoints == 0) return {};
    size_t count = 0;
    size_t i = 0;
    size_t cut_pos = 0;
    while (i < str.size()) {
        const unsigned char c = static_cast<unsigned char>(str[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > str.size()) break;
        if (count == max_codepoints - 1) cut_pos = i;
        ++count;
        i += len;
        if (count > max_codepoints) {
            return str.substr(0, cut_pos) + "…";
        }
    }
    return str;
}

}  // namespace cls::ui
