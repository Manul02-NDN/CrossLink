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

}  // namespace

bool toggle_switch(const char* id, bool* value, const StudioPalette& pal, float s) {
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

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 bg = *value ? pal.accent_blue : pal.toggle_off;
    if (hovered && !*value) bg = pal.border_strong;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, r);
    const float pad = 2.5f * s;
    const float kx = *value ? (p.x + w - r) : (p.x + r);
    dl->AddCircleFilled(ImVec2(kx, p.y + r), r - pad, pal.toggle_knob, 18);
    return changed;
}

float calc_segmented_width(const char* const* labels, int count, float s, const IconId* icons) {
    const float pad_x = 12.0f * s;
    const float inner_pad = 3.0f * s;
    const float icon_sz = 13.0f * s;
    const float icon_gap = 6.0f * s;
    float total_w = inner_pad * 2.0f;
    for (int i = 0; i < count && i < 16; ++i) {
        const ImVec2 ts = ImGui::CalcTextSize(labels[i]);
        const bool has_ic = icons && icons[i] != IconId::kNone;
        total_w += ts.x + pad_x * 2.0f + (has_ic ? (icon_sz + icon_gap) : 0.0f);
    }
    return total_w;
}

bool segmented_control(const char* id, const char* const* labels, int count, int* active_idx,
                       const StudioPalette& pal, float s, const IconId* icons, float height) {
    ImGui::PushID(id);
    const float h = height * s;
    const float pad_x = 12.0f * s;
    const float inner_pad = 3.0f * s;
    const float icon_sz = 13.0f * s;
    const float icon_gap = 6.0f * s;

    float item_ws[16]{};
    float total_w = inner_pad * 2.0f;
    for (int i = 0; i < count && i < 16; ++i) {
        const ImVec2 ts = ImGui::CalcTextSize(labels[i]);
        const bool has_ic = icons && icons[i] != IconId::kNone;
        item_ws[i] = ts.x + pad_x * 2.0f + (has_ic ? (icon_sz + icon_gap) : 0.0f);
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
        const ImVec2 ts = ImGui::CalcTextSize(labels[i]);
        const float content_w = ts.x + (has_ic ? (icon_sz + icon_gap) : 0.0f);
        float cx = x + (iw - content_w) * 0.5f;
        if (has_ic) {
            draw_icon(dl, icons[i], ImVec2(cx + icon_sz * 0.5f, p.y + h * 0.5f), icon_sz, fg, 1.4f);
            cx += icon_sz + icon_gap;
        }
        dl->AddText(ImVec2(cx, p.y + (h - ts.y) * 0.5f), fg, labels[i]);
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
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg_col, 5.5f * s);
    if (border_col != 0) {
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), border_col, 5.5f * s, 0, 1.0f);
    }
    dl->AddText(ImVec2(p.x + pad_x, p.y + (h - ts.y) * 0.5f), text_col, text);
    ImGui::Dummy(ImVec2(w, h));
    ImGui::PopFont();
}

bool studio_button(const char* id, const char* label, const StudioPalette& pal, float s, IconId icon,
                   bool primary_white, bool active_blue, float height, float min_width) {
    const float h = height * s;
    const float pad_x = 12.0f * s;
    const float icon_sz = 13.0f * s;
    const float icon_gap = (icon != IconId::kNone && label && *label) ? 6.0f * s : 0.0f;
    const ImVec2 ts = (label && *label) ? ImGui::CalcTextSize(label) : ImVec2(0, 0);
    float w = pad_x * 2.0f + ts.x + (icon != IconId::kNone ? icon_sz : 0.0f) + icon_gap;
    if (min_width > 0.0f) w = std::max(w, min_width * s);

    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 bg = pal.bg_pill;
    ImU32 brd = pal.border;
    ImU32 fg = pal.text_primary;
    if (primary_white) {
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

    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, 7.5f * s);
    if (brd != 0) dl->AddRect(p, ImVec2(p.x + w, p.y + h), brd, 7.5f * s, 0, 1.0f);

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
                  ImU32 text_col, float height) {
    const float h = height * s;
    const float pad_x = 8.0f * s;
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float w = ts.x + pad_x * 2.0f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), pal.bg_row_hover, 6.0f * s);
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
    if (hovered) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (tooltip && *tooltip) ImGui::SetTooltip("%s", tooltip);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (with_border) {
        dl->AddRectFilled(p, ImVec2(p.x + sz, p.y + sz),
                          hovered ? pal.bg_row_hover : pal.bg_pill, 7.0f * s);
        dl->AddRect(p, ImVec2(p.x + sz, p.y + sz), pal.border, 7.0f * s, 0, 1.0f);
    } else if (hovered) {
        dl->AddRectFilled(p, ImVec2(p.x + sz, p.y + sz), pal.bg_row_hover, 6.0f * s);
    }
    const ImU32 fg = hovered ? pal.text_primary : (icon_col ? icon_col : pal.text_secondary);
    draw_icon(dl, icon, ImVec2(p.x + sz * 0.5f, p.y + sz * 0.5f), sz * 0.50f, fg, 1.5f);
    return clicked;
}

void draw_kpi_card(const char* id, const char* title, const char* top_right, bool top_right_pill,
                   const char* value, const char* unit, const char* subtitle, float progress_01,
                   ImU32 bar_col, const StudioPalette& pal, const StudioFonts& fonts, float s,
                   float width, float height) {
    ImGui::PushID(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float r = 11.0f * s;
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), pal.bg_card, r);
    dl->AddRect(p, ImVec2(p.x + width, p.y + height), pal.border, r, 0, 1.0f);

    const float pad = 15.0f * s;
    ImGui::PushFont(fonts.regular, 12.0f * s);
    dl->AddText(ImVec2(p.x + pad, p.y + pad), pal.text_secondary, title);

    if (top_right && *top_right) {
        const ImVec2 trs = ImGui::CalcTextSize(top_right);
        if (top_right_pill) {
            const float px = 7.0f * s;
            const float ph = 19.0f * s;
            const float pw = trs.x + px * 2.0f;
            const ImVec2 bp{p.x + width - pad - pw, p.y + pad - 2.0f * s};
            dl->AddRectFilled(bp, ImVec2(bp.x + pw, bp.y + ph), pal.bg_pill_active, 5.0f * s);
            dl->AddText(ImVec2(bp.x + px, bp.y + (ph - trs.y) * 0.5f), pal.text_primary, top_right);
        } else {
            dl->AddText(ImVec2(p.x + width - pad - trs.x, p.y + pad), pal.text_muted, top_right);
        }
    }
    ImGui::PopFont();

    const float val_y = p.y + 39.0f * s;
    ImGui::PushFont(fonts.bold, 25.0f * s);
    const ImVec2 vs = ImGui::CalcTextSize(value);
    dl->AddText(ImVec2(p.x + pad, val_y), pal.text_primary, value);
    ImGui::PopFont();

    if (unit && *unit) {
        ImGui::PushFont(fonts.regular, 12.5f * s);
        const ImVec2 us = ImGui::CalcTextSize(unit);
        dl->AddText(ImVec2(p.x + pad + vs.x + 5.0f * s, val_y + vs.y - us.y - 2.5f * s),
                    pal.text_secondary, unit);
        ImGui::PopFont();
    }

    ImGui::PushFont(fonts.regular, 11.5f * s);
    dl->AddText(ImVec2(p.x + pad, p.y + height - 31.0f * s), pal.text_muted, subtitle);
    ImGui::PopFont();

    const float bar_y = p.y + height - 13.0f * s;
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
    ImGui::PopID();
}

void draw_horizontal_vu_bar(ImDrawList* dl, ImVec2 pos, float width, float height, float peak_db,
                            const StudioPalette& pal, float s) {
    const float r = height * 0.5f;
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), pal.meter_track, r);
    const float norm = db_to_meter_norm(peak_db);
    if (norm <= 0.01f) return;
    const float fw = norm * width;
    const float y_thresh = db_to_meter_norm(-6.0f) * width;
    const float r_thresh = db_to_meter_norm(-1.0f) * width;
    const float gw = std::min(fw, y_thresh);
    if (gw > 1.0f) {
        dl->AddRectFilled(pos, ImVec2(pos.x + gw, pos.y + height), pal.accent_green, r);
    }
    if (fw > y_thresh) {
        const float yw = std::min(fw, r_thresh);
        dl->AddRectFilled(ImVec2(pos.x + y_thresh, pos.y), ImVec2(pos.x + yw, pos.y + height),
                          pal.accent_amber, 1.0f * s);
    }
    if (fw > r_thresh) {
        dl->AddRectFilled(ImVec2(pos.x + r_thresh, pos.y), ImVec2(pos.x + fw, pos.y + height),
                          pal.accent_red, r);
    }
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

std::string truncate_utf8(const std::string& str, size_t max_codepoints) {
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
