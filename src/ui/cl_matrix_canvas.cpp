/*
 * CrossLink Studio v1.6.0 — Unified Channel Matrix Pro Canvas Implementation (ClMatrixCanvas)
 * 100% Sovereign MIT C++20. Zero third-party SDKs.
 * Copyright (c) 2026 CrossLink / ChronoOS Contributors. Licensed under the MIT License.
 */
#include "cl_matrix_canvas.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace crosslink::ui {

namespace {

bool icontains(const std::string &hay, const std::string &needle) {
    if (needle.empty()) return true;
    auto low = [](std::string s) {
        for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    return low(hay).find(low(needle)) != std::string::npos;
}

uint64_t fnv_mix(uint64_t h, uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ull;
    return h;
}

} /* namespace */

ClMatrixCanvas::ClMatrixCanvas() {
    populate_topology();
    rebuild_axes();
    update_status(0, 0);
}

void ClMatrixCanvas::set_lan_fabric_mode(bool lan_mode) {
    if (lan_mode_ == lan_mode) return;
    lan_mode_ = lan_mode;
    populate_topology();
    rebuild_axes();
    scroll_x_ = 0.0f;
    scroll_y_ = 0.0f;
}

void ClMatrixCanvas::populate_topology() {
    src_groups_.clear();
    dst_groups_.clear();
    src_names_.clear();
    dst_names_.clear();
    routes_.clear();

    const Color c_green{ 0.220f, 0.757f, 0.447f, 1.0f };
    const Color c_blue { 0.294f, 0.553f, 0.973f, 1.0f };
    const Color c_cyan { 0.200f, 0.780f, 0.850f, 1.0f };
    const Color c_gold { 0.920f, 0.700f, 0.220f, 1.0f };
    const Color c_purp { 0.639f, 0.443f, 0.969f, 1.0f };

    if (!lan_mode_) {
        /* Local PC Matrix: Physical Audio I/O + 3 Virtual Buses + LAN Trunk */
        src_groups_.push_back({ "This PC", "Physical I/O (ASIO/WASAPI)", 0u,  8u, c_green, false });
        src_groups_.push_back({ "This PC", "CrossLink ASIO/HAL In",      8u,  8u, c_blue,  false });
        src_groups_.push_back({ "This PC", "BroadcastDAW Direct",       16u,  8u, c_purp,  false });
        src_groups_.push_back({ "This PC", "LAN Trunk RX (ULAC-256)",   24u,  8u, c_cyan,  false });

        dst_groups_.push_back({ "This PC", "Physical Out (Monitor)",     0u,  8u, c_green, false });
        dst_groups_.push_back({ "This PC", "CrossLink ASIO/HAL Out",     8u,  8u, c_blue,  false });
        dst_groups_.push_back({ "This PC", "OBS Studio Broadcast Tap",  16u,  8u, c_gold,  false });
        dst_groups_.push_back({ "This PC", "LAN Trunk TX (ULAC-256)",   24u,  8u, c_cyan,  false });

        src_names_.resize(32u);
        dst_names_.resize(32u);
        for (uint32_t i = 0u; i < 8u; ++i) {
            src_names_[i]      = "Phys In " + std::to_string(i + 1u);
            src_names_[8u + i] = "ASIO Ch " + std::to_string(i + 1u);
            src_names_[16u + i]= "DAW Bus " + std::to_string(i + 1u);
            src_names_[24u + i]= "LAN RX "  + std::to_string(i + 1u);

            dst_names_[i]      = "Phys Out " + std::to_string(i + 1u);
            dst_names_[8u + i] = "ASIO Out " + std::to_string(i + 1u);
            dst_names_[16u + i]= "OBS Tap "  + std::to_string(i + 1u);
            dst_names_[24u + i]= "LAN TX "   + std::to_string(i + 1u);
        }
        src_muted_.assign(32u, false);
        src_pfl_.assign(32u, false);
        paint_diagonal(0u, 0u, 2u, true);
        paint_diagonal(16u, 16u, 2u, true);
        paint_diagonal(8u, 24u, 8u, true);
    } else {
        /* Global LAN Fabric Matrix (ChronoFabric): All LAN PCs + Xeon Stage Server */
        src_groups_.push_back({ "Xeon Stage",  "ChronoOS Stagebox (ULAC-256)", 0u,  16u, c_cyan,  false });
        src_groups_.push_back({ "Studio-PC",   "Fireface USB / BroadcastDAW", 16u,   8u, c_green, false });
        src_groups_.push_back({ "ManulPC",     "CrossLink Studio / OBS",      24u,   8u, c_gold,  false });

        dst_groups_.push_back({ "Xeon Stage",  "Stage PA & IEM 1..16",         0u,  16u, c_cyan,  false });
        dst_groups_.push_back({ "Studio-PC",   "BroadcastDAW 256-ch RX",      16u,   8u, c_green, false });
        dst_groups_.push_back({ "ManulPC",     "Monitor / OBS Broadcast Tap", 24u,   8u, c_gold,  false });

        src_names_.resize(32u);
        dst_names_.resize(32u);
        for (uint32_t i = 0u; i < 16u; ++i) {
            src_names_[i] = "Xeon In " + std::to_string(i + 1u);
            dst_names_[i] = "Xeon Out " + std::to_string(i + 1u);
        }
        for (uint32_t i = 0u; i < 8u; ++i) {
            src_names_[16u + i] = "Studio Ch " + std::to_string(i + 1u);
            src_names_[24u + i] = "Manul Ch "  + std::to_string(i + 1u);
            dst_names_[16u + i] = "Studio In " + std::to_string(i + 1u);
            dst_names_[24u + i] = "Manul Out " + std::to_string(i + 1u);
        }
        src_muted_.assign(32u, false);
        src_pfl_.assign(32u, false);
        /* Stage Xeon -> Studio-PC (Cyan), Studio-PC -> ManulPC transit (Gold), Local (Green) */
        paint_diagonal(0u, 16u, 8u, true);
        paint_diagonal(16u, 24u, 2u, true);
        paint_diagonal(24u, 24u, 2u, true);
    }

    for (uint32_t s = 0u; s < 4u; ++s) scenes_[s] = routes_;
}

ClRouteScopeColor ClMatrixCanvas::classify_route_scope(uint32_t s, uint32_t d) const noexcept {
    if (!lan_mode_) {
        if (s >= 24u || d >= 24u) return ClRouteScopeColor::StageCyan;
        return ClRouteScopeColor::LocalGreen;
    }
    auto node_of = [](uint32_t idx) -> int { return (idx < 16u) ? 0 : (idx < 24u ? 1 : 2); };
    const int ns = node_of(s), nd = node_of(d);
    if (ns == nd) return ClRouteScopeColor::LocalGreen;
    if (ns == 0 || nd == 0) return ClRouteScopeColor::StageCyan;
    return ClRouteScopeColor::TransitGold;
}

void ClMatrixCanvas::rebuild_axes() {
    rows_.clear();
    cols_.clear();
    const uint32_t step = stereo_pairs_ ? 2u : 1u;

    for (uint32_t gi = 0u; gi < src_groups_.size(); ++gi) {
        const auto &g = src_groups_[gi];
        const std::string g_title = g.node_name + " · " + g.dev_name;
        if (g.collapsed) {
            if (icontains(g_title, src_filter_)) {
                rows_.push_back({ true, gi, g.start_ch, g.count, g_title + " (" + std::to_string(g.count) + " ch)", g.accent });
            }
            continue;
        }
        for (uint32_t c = g.start_ch; c < g.start_ch + g.count; c += step) {
            const uint32_t span = std::min(step, g.start_ch + g.count - c);
            if (active_only_ && count_routes_between(c, span, 0u, static_cast<uint32_t>(dst_names_.size())) == 0u) continue;
            const std::string lbl = std::to_string(c + 1u) + " · " + src_names_[c];
            if (!icontains(lbl, src_filter_) && !icontains(g_title, src_filter_)) continue;
            rows_.push_back({ false, gi, c, span, lbl, g.accent });
        }
    }

    for (uint32_t gi = 0u; gi < dst_groups_.size(); ++gi) {
        const auto &g = dst_groups_[gi];
        const std::string g_title = g.node_name + " · " + g.dev_name;
        if (g.collapsed) {
            if (icontains(g_title, dst_filter_)) {
                cols_.push_back({ true, gi, g.start_ch, g.count, g_title, g.accent });
            }
            continue;
        }
        for (uint32_t c = g.start_ch; c < g.start_ch + g.count; c += step) {
            const uint32_t span = std::min(step, g.start_ch + g.count - c);
            if (active_only_ && count_routes_between(0u, static_cast<uint32_t>(src_names_.size()), c, span) == 0u) continue;
            const std::string lbl = std::to_string(c + 1u) + " · " + dst_names_[c];
            if (!icontains(lbl, dst_filter_) && !icontains(g_title, dst_filter_)) continue;
            cols_.push_back({ false, gi, c, span, lbl, g.accent });
        }
    }
}

const ClMatrixPoint *ClMatrixCanvas::find_route(uint32_t s, uint32_t d) const noexcept {
    for (const auto &r : routes_) {
        if (r.active && r.src_ch == s && r.dst_ch == d) return &r;
    }
    return nullptr;
}

uint32_t ClMatrixCanvas::count_routes_between(uint32_t s0, uint32_t sn, uint32_t d0, uint32_t dn) const noexcept {
    uint32_t cnt = 0u;
    for (const auto &r : routes_) {
        if (r.active && r.src_ch >= s0 && r.src_ch < s0 + sn && r.dst_ch >= d0 && r.dst_ch < d0 + dn) ++cnt;
    }
    return cnt;
}

bool ClMatrixCanvas::set_route(uint32_t s, uint32_t d, bool enable, float gain_db, bool phase, bool muted) {
    if (s >= src_names_.size() || d >= dst_names_.size()) return false;
    /* Loop Guard: prevent feeding LAN Trunk RX directly back to same-channel LAN Trunk TX */
    if (enable && loop_guard_ && !lan_mode_ && s >= 24u && d >= 24u && s == d) return false;
    for (auto it = routes_.begin(); it != routes_.end(); ++it) {
        if (it->src_ch == s && it->dst_ch == d) {
            if (!enable) routes_.erase(it);
            else {
                it->gain_db = std::clamp(gain_db, -60.0f, 12.0f);
                it->phase_invert = phase;
                it->muted = muted;
                it->active = true;
            }
            return true;
        }
    }
    if (enable) {
        routes_.push_back({ s, d, std::clamp(gain_db, -60.0f, 12.0f), muted, phase, true, classify_route_scope(s, d) });
    }
    return true;
}

bool ClMatrixCanvas::toggle_route(uint32_t s, uint32_t d) {
    return set_route(s, d, find_route(s, d) == nullptr);
}

bool ClMatrixCanvas::adjust_trim_db(uint32_t s, uint32_t d, float delta_db) {
    for (auto &r : routes_) {
        if (r.active && r.src_ch == s && r.dst_ch == d) {
            r.gain_db = std::clamp(r.gain_db + delta_db, -60.0f, 12.0f);
            return true;
        }
    }
    return false;
}

bool ClMatrixCanvas::reset_unity(uint32_t s, uint32_t d) {
    for (auto &r : routes_) {
        if (r.active && r.src_ch == s && r.dst_ch == d) { r.gain_db = 0.0f; return true; }
    }
    return false;
}

bool ClMatrixCanvas::toggle_mute(uint32_t s, uint32_t d) {
    for (auto &r : routes_) {
        if (r.active && r.src_ch == s && r.dst_ch == d) { r.muted = !r.muted; return true; }
    }
    return false;
}

bool ClMatrixCanvas::toggle_phase(uint32_t s, uint32_t d) {
    for (auto &r : routes_) {
        if (r.active && r.src_ch == s && r.dst_ch == d) { r.phase_invert = !r.phase_invert; return true; }
    }
    return false;
}

void ClMatrixCanvas::paint_diagonal(uint32_t s0, uint32_t d0, uint32_t count, bool enable) {
    for (uint32_t k = 0u; k < count; ++k) set_route(s0 + k, d0 + k, enable);
}

void ClMatrixCanvas::clear_routes() { routes_.clear(); }

void ClMatrixCanvas::set_src_pfl(uint32_t s, bool on) {
    if (s < src_pfl_.size()) src_pfl_[s] = on;
}

void ClMatrixCanvas::clear_all_pfl() {
    std::fill(src_pfl_.begin(), src_pfl_.end(), false);
}

bool ClMatrixCanvas::any_pfl() const noexcept {
    for (bool b : src_pfl_) if (b) return true;
    return false;
}

void ClMatrixCanvas::store_scene(uint32_t slot0_3) {
    if (slot0_3 < 4u) { scenes_[slot0_3] = routes_; active_scene_ = slot0_3; }
}

bool ClMatrixCanvas::recall_scene(uint32_t slot0_3) {
    if (slot0_3 >= 4u) return false;
    routes_ = scenes_[slot0_3];
    active_scene_ = slot0_3;
    return true;
}

void ClMatrixCanvas::layout(const Rect &bounds) {
    bounds_ = bounds;
    controls_.clear();

    const bool ua = (lang_ == UiLang::UA);
    const float pad = 6.0f;
    const float bh  = 28.0f;
    float x = bounds.x + pad;
    const float y = bounds.y + pad;

    auto add_btn = [&](const std::string &id, const std::string &lbl, float bw, bool act) {
        Control c{};
        c.id = id; c.label = lbl; c.kind = Kind::Button; c.zone = 2; c.radius = 6.0f;
        c.rect = { x, y, bw, bh };
        c.active = [act]() { return act; };
        controls_.push_back(std::move(c));
        x += bw + 4.0f;
    };

    add_btn("clmx.scope.local", ua ? "Цей ПК" : "This PC", 68.0f, !lan_mode_);
    add_btn("clmx.scope.lan",   ua ? "LAN Fabric" : "LAN Fabric", 82.0f, lan_mode_);
    add_btn("clmx.active_only", ua ? "Активні" : "Active", 66.0f, active_only_);
    add_btn("clmx.stereo",      stereo_pairs_ ? "1-2" : "1,2,3", 46.0f, stereo_pairs_);
    const char *dl = (density_ == ClMatrixDensity::Compact) ? "18px" : (density_ == ClMatrixDensity::Standard ? "26px" : "34px");
    add_btn("clmx.density",     dl, 44.0f, false);
    add_btn("clmx.expand",      ua ? "Розгорн." : "Expand", 64.0f, false);
    add_btn("clmx.collapse",    ua ? "Згорн." : "Collapse", 60.0f, false);
    add_btn("clmx.diag",        "1:1 Diag", 62.0f, false);
    add_btn("clmx.clear",       ua ? "Очист." : "Clear", 54.0f, false);
    for (uint32_t s = 0u; s < 4u; ++s) {
        add_btn("clmx.scene." + std::to_string(s), std::string(1, static_cast<char>('A' + s)), 26.0f, active_scene_ == s);
    }
    add_btn("clmx.scene.save",  ua ? "Збер." : "Save", 46.0f, false);
    add_btn("clmx.loop_guard",  "LoopGuard", 72.0f, loop_guard_);
    add_btn("clmx.clear_pfl",   "PFL", 40.0f, any_pfl());

    const float by = y + bh + 6.0f;
    const float bh_body = std::max(180.0f, bounds.h - (by - bounds.y) - 24.0f - pad);
    const float left_w = 196.0f;
    const float top_h  = 106.0f;

    minimap_rect_   = { bounds.x + pad, by, left_w, top_h };
    top_axis_rect_  = { bounds.x + pad + left_w + 4.0f, by, std::max(180.0f, bounds.w - left_w - pad * 2.0f - 4.0f), top_h };
    left_axis_rect_ = { bounds.x + pad, by + top_h + 4.0f, left_w, std::max(80.0f, bh_body - top_h - 4.0f) };
    grid_rect_      = { top_axis_rect_.x, left_axis_rect_.y, top_axis_rect_.w, left_axis_rect_.h };
}

void ClMatrixCanvas::draw(Canvas &c, const ThemePalette &p) {
    c.fill(bounds_, p.bg_canvas);

    for (const auto &ctrl : controls_) {
        const bool act = ctrl.active && ctrl.active();
        c.fill_rounded(ctrl.rect, 6.0f, act ? p.accent_blue : p.bg_card);
        c.stroke_rounded(ctrl.rect, 6.0f, p.border, 1.0f);
        c.text(ctrl.rect, ctrl.label, Font::Small, act ? Color{ 1, 1, 1, 1 } : p.text_primary, Align::Center);
    }

    /* Mini-Map Radar */
    c.fill_rounded(minimap_rect_, 8.0f, p.bg_inset);
    c.stroke_rounded(minimap_rect_, 8.0f, p.border, 1.0f);
    c.text({ minimap_rect_.x + 6.0f, minimap_rect_.y + 2.0f, minimap_rect_.w - 12.0f, 16.0f },
           lan_mode_ ? "LAN FABRIC MINI-MAP" : "LOCAL MINI-MAP", Font::Small, p.text_secondary, Align::Left);
    const Rect mm{ minimap_rect_.x + 6.0f, minimap_rect_.y + 20.0f, minimap_rect_.w - 12.0f, minimap_rect_.h - 26.0f };
    const float smax = static_cast<float>(std::max<size_t>(1u, src_names_.size()));
    const float dmax = static_cast<float>(std::max<size_t>(1u, dst_names_.size()));
    const Color c_cyan{ 0.20f, 0.78f, 0.85f, 1.0f };
    const Color c_gold{ 0.92f, 0.70f, 0.22f, 1.0f };
    for (const auto &pt : routes_) {
        if (!pt.active) continue;
        const Color col = (pt.scope == ClRouteScopeColor::LocalGreen) ? p.green
                        : (pt.scope == ClRouteScopeColor::StageCyan ? c_cyan : c_gold);
        c.fill({ mm.x + (static_cast<float>(pt.dst_ch) / dmax) * mm.w,
                 mm.y + (static_cast<float>(pt.src_ch) / smax) * mm.h, 3.0f, 3.0f }, col);
    }

    const float cp = cell_px();
    /* Top Sticky Axis with 45-degree angled labels */
    c.fill_rounded(top_axis_rect_, 6.0f, p.bg_card);
    c.stroke_rounded(top_axis_rect_, 6.0f, p.border, 1.0f);
    c.push_clip(top_axis_rect_);
    for (size_t ci = 0; ci < cols_.size(); ++ci) {
        const float cx = grid_rect_.x + static_cast<float>(ci) * cp - scroll_x_;
        if (cx + cp < top_axis_rect_.x || cx > top_axis_rect_.x + top_axis_rect_.w) continue;
        c.fill({ cx, top_axis_rect_.y, cp - 1.0f, 4.0f }, cols_[ci].accent);
        c.text_angled(cx + cp * 0.5f, top_axis_rect_.y + top_axis_rect_.h - 12.0f, -45.0f,
                      cols_[ci].label, Font::Small, (static_cast<int>(ci) == hover_c_) ? p.text_primary : p.text_secondary);
    }
    c.pop_clip();

    /* Left Sticky Axis */
    c.fill_rounded(left_axis_rect_, 6.0f, p.bg_card);
    c.stroke_rounded(left_axis_rect_, 6.0f, p.border, 1.0f);
    c.push_clip(left_axis_rect_);
    for (size_t ri = 0; ri < rows_.size(); ++ri) {
        const float ry = grid_rect_.y + static_cast<float>(ri) * cp - scroll_y_;
        if (ry + cp < left_axis_rect_.y || ry > left_axis_rect_.y + left_axis_rect_.h) continue;
        c.fill({ left_axis_rect_.x, ry, 4.0f, cp - 1.0f }, rows_[ri].accent);
        c.text({ left_axis_rect_.x + 8.0f, ry, left_axis_rect_.w - 16.0f, cp },
               rows_[ri].label, Font::Small, (static_cast<int>(ri) == hover_r_) ? p.text_primary : p.text_secondary, Align::Left);
    }
    c.pop_clip();

    /* Matrix Grid */
    c.fill_rounded(grid_rect_, 6.0f, p.bg_inset);
    c.stroke_rounded(grid_rect_, 6.0f, p.border, 1.0f);
    c.push_clip(grid_rect_);
    for (size_t ri = 0; ri < rows_.size(); ++ri) {
        const float ry = grid_rect_.y + static_cast<float>(ri) * cp - scroll_y_;
        if (ry + cp < grid_rect_.y || ry > grid_rect_.y + grid_rect_.h) continue;
        c.line(grid_rect_.x, ry, grid_rect_.x + grid_rect_.w, ry, p.border_subtle, 1.0f);
        for (size_t ci = 0; ci < cols_.size(); ++ci) {
            const float cx = grid_rect_.x + static_cast<float>(ci) * cp - scroll_x_;
            if (cx + cp < grid_rect_.x || cx > grid_rect_.x + grid_rect_.w) continue;
            if (ri == 0) c.line(cx, grid_rect_.y, cx, grid_rect_.y + grid_rect_.h, p.border_subtle, 1.0f);
            const Rect cell{ cx + 2.0f, ry + 2.0f, cp - 4.0f, cp - 4.0f };
            if (rows_[ri].is_summary || cols_[ci].is_summary) {
                const uint32_t cnt = count_routes_between(rows_[ri].ch_index, rows_[ri].ch_span, cols_[ci].ch_index, cols_[ci].ch_span);
                if (cnt > 0u) {
                    c.fill_rounded(cell, 4.0f, p.accent_blue);
                    c.text(cell, std::to_string(cnt), Font::Small, { 1, 1, 1, 1 }, Align::Center);
                }
                continue;
            }
            const auto *pt = find_route(rows_[ri].ch_index, cols_[ci].ch_index);
            if (!pt) continue;
            const Color base = pt->muted ? p.amber
                             : (pt->scope == ClRouteScopeColor::LocalGreen ? p.green
                             : (pt->scope == ClRouteScopeColor::StageCyan ? c_cyan : c_gold));
            c.fill_rounded(cell, 4.0f, base);
            c.text(cell, pt->muted ? "M" : (std::fabs(pt->gain_db) < 0.05f ? "0" : "dB"), Font::Small, { 0.08f, 0.08f, 0.1f, 1.0f }, Align::Center);
        }
    }
    c.pop_clip();

    c.text({ bounds_.x + 6.0f, bounds_.y + bounds_.h - 20.0f, bounds_.w - 12.0f, 18.0f },
           status_formula_, Font::Mono, p.text_secondary, Align::Left);
}

bool ClMatrixCanvas::cell_at(float x, float y, int &r, int &col) const noexcept {
    if (!grid_rect_.contains(x, y)) return false;
    const float cp = cell_px();
    const int rr = static_cast<int>((y - grid_rect_.y + scroll_y_) / cp);
    const int cc = static_cast<int>((x - grid_rect_.x + scroll_x_) / cp);
    if (rr < 0 || cc < 0 || static_cast<size_t>(rr) >= rows_.size() || static_cast<size_t>(cc) >= cols_.size()) return false;
    r = rr; col = cc;
    return true;
}

void ClMatrixCanvas::update_status(int r, int col) {
    if (r < 0 || col < 0 || static_cast<size_t>(r) >= rows_.size() || static_cast<size_t>(col) >= cols_.size()) return;
    const auto *pt = find_route(rows_[static_cast<size_t>(r)].ch_index, cols_[static_cast<size_t>(col)].ch_index);
    char buf[192];
    std::snprintf(buf, sizeof(buf), "[%s] -> [%s] · %s",
                  rows_[static_cast<size_t>(r)].label.c_str(),
                  cols_[static_cast<size_t>(col)].label.c_str(),
                  pt ? (pt->muted ? "MUTED" : "0.0 dB Active") : "Off");
    status_formula_ = buf;
}

void ClMatrixCanvas::scroll_to_norm(float nx01, float ny01) {
    const float cp = cell_px();
    const float mx = std::max(0.0f, static_cast<float>(cols_.size()) * cp - grid_rect_.w);
    const float my = std::max(0.0f, static_cast<float>(rows_.size()) * cp - grid_rect_.h);
    scroll_x_ = std::clamp(nx01, 0.0f, 1.0f) * mx;
    scroll_y_ = std::clamp(ny01, 0.0f, 1.0f) * my;
}

bool ClMatrixCanvas::pointer_down(float x, float y, int click_count, bool /*shift*/, bool right_btn) {
    for (const auto &ctrl : controls_) {
        if (ctrl.rect.contains(x, y)) return press(ctrl.id);
    }
    if (minimap_rect_.contains(x, y)) {
        dragging_minimap_ = true;
        scroll_to_norm((x - minimap_rect_.x) / std::max(1.0f, minimap_rect_.w),
                       (y - minimap_rect_.y) / std::max(1.0f, minimap_rect_.h));
        return true;
    }
    int r = -1, col = -1;
    if (cell_at(x, y, r, col)) {
        const auto &row = rows_[static_cast<size_t>(r)];
        const auto &dst = cols_[static_cast<size_t>(col)];
        if (row.is_summary || dst.is_summary) {
            if (row.is_summary) src_groups_[row.group_idx].collapsed = false;
            if (dst.is_summary) dst_groups_[dst.group_idx].collapsed = false;
            rebuild_axes();
            return true;
        }
        sel_s_ = row.ch_index; sel_d_ = dst.ch_index;
        hover_r_ = r; hover_c_ = col;
        if (right_btn) { ctx_open_ = true; update_status(r, col); return true; }
        ctx_open_ = false;
        if (click_count >= 2) reset_unity(sel_s_, sel_d_);
        else {
            drag_enable_ = (find_route(sel_s_, sel_d_) == nullptr);
            paint_diagonal(sel_s_, sel_d_, std::min(row.ch_span, dst.ch_span), drag_enable_);
            dragging_diag_ = true; drag_r0_ = r; drag_c0_ = col;
        }
        update_status(r, col);
        return true;
    }
    return false;
}

void ClMatrixCanvas::pointer_move(float x, float y, bool dragging, bool shift) {
    if (dragging && dragging_minimap_) {
        scroll_to_norm((x - minimap_rect_.x) / std::max(1.0f, minimap_rect_.w),
                       (y - minimap_rect_.y) / std::max(1.0f, minimap_rect_.h));
        return;
    }
    int r = -1, col = -1;
    if (cell_at(x, y, r, col)) {
        hover_r_ = r; hover_c_ = col; update_status(r, col);
        if (dragging && dragging_diag_) {
            if (shift) set_route(rows_[static_cast<size_t>(r)].ch_index, cols_[static_cast<size_t>(col)].ch_index, drag_enable_);
            else {
                const int steps = std::max(std::abs(r - drag_r0_), std::abs(col - drag_c0_));
                const int sr = (r > drag_r0_) ? 1 : (r < drag_r0_ ? -1 : 0);
                const int sc = (col > drag_c0_) ? 1 : (col < drag_c0_ ? -1 : 0);
                for (int k = 0; k <= steps; ++k) {
                    const int rr = drag_r0_ + k * sr, cc = drag_c0_ + k * sc;
                    if (rr >= 0 && cc >= 0 && static_cast<size_t>(rr) < rows_.size() && static_cast<size_t>(cc) < cols_.size()) {
                        set_route(rows_[static_cast<size_t>(rr)].ch_index, cols_[static_cast<size_t>(cc)].ch_index, drag_enable_);
                    }
                }
            }
        }
    }
}

void ClMatrixCanvas::pointer_up(float, float) { dragging_diag_ = false; dragging_minimap_ = false; }

void ClMatrixCanvas::wheel(float x, float y, float dy, bool alt, bool ctrl) {
    if (ctrl) {
        if (dy > 0.0f && density_ != ClMatrixDensity::Large) density_ = static_cast<ClMatrixDensity>(static_cast<int>(density_) + 1);
        else if (dy < 0.0f && density_ != ClMatrixDensity::Compact) density_ = static_cast<ClMatrixDensity>(static_cast<int>(density_) - 1);
        return;
    }
    int r = -1, col = -1;
    if (alt && cell_at(x, y, r, col)) {
        adjust_trim_db(rows_[static_cast<size_t>(r)].ch_index, cols_[static_cast<size_t>(col)].ch_index, dy > 0.0f ? 0.5f : -0.5f);
        return;
    }
    const float cp = cell_px();
    const float my = std::max(0.0f, static_cast<float>(rows_.size()) * cp - grid_rect_.h);
    scroll_y_ = std::clamp(scroll_y_ - dy * 28.0f, 0.0f, my);
}

bool ClMatrixCanvas::press(const std::string &id) {
    ++action_cnt_;
    if (id == "clmx.scope.local") { set_lan_fabric_mode(false); return true; }
    if (id == "clmx.scope.lan")   { set_lan_fabric_mode(true);  return true; }
    if (id == "clmx.active_only") { active_only_ = !active_only_; rebuild_axes(); return true; }
    if (id == "clmx.stereo")      { stereo_pairs_ = !stereo_pairs_; rebuild_axes(); return true; }
    if (id == "clmx.density")     { density_ = static_cast<ClMatrixDensity>((static_cast<int>(density_) + 1) % 3); return true; }
    if (id == "clmx.expand")      { for (auto &g : src_groups_) g.collapsed = false; for (auto &g : dst_groups_) g.collapsed = false; rebuild_axes(); return true; }
    if (id == "clmx.collapse")    { for (auto &g : src_groups_) g.collapsed = true;  for (auto &g : dst_groups_) g.collapsed = true;  rebuild_axes(); return true; }
    if (id == "clmx.diag")        { paint_diagonal(0u, 0u, 8u, true); return true; }
    if (id == "clmx.clear")       { clear_routes(); rebuild_axes(); return true; }
    if (id == "clmx.loop_guard")  { loop_guard_ = !loop_guard_; return true; }
    if (id == "clmx.clear_pfl")   { clear_all_pfl(); return true; }
    if (id == "clmx.scene.save")  { store_scene(active_scene_); return true; }
    if (id.rfind("clmx.scene.", 0) == 0) {
        const uint32_t s = static_cast<uint32_t>(std::strtoul(id.c_str() + 11, nullptr, 10));
        if (s < 4u) { recall_scene(s); rebuild_axes(); return true; }
    }
    return false;
}

int ClMatrixCanvas::verify_zero_overlaps() const {
    int ov = 0;
    for (size_t i = 0; i < controls_.size(); ++i) {
        for (size_t j = i + 1; j < controls_.size(); ++j) {
            if (controls_[i].rect.overlaps(controls_[j].rect)) ++ov;
        }
    }
    return ov;
}

uint64_t ClMatrixCanvas::state_fingerprint() const {
    uint64_t h = 14695981039346656037ull;
    h = fnv_mix(h, lan_mode_ ? 1ull : 0ull);
    h = fnv_mix(h, active_only_ ? 1ull : 0ull);
    h = fnv_mix(h, stereo_pairs_ ? 1ull : 0ull);
    h = fnv_mix(h, static_cast<uint64_t>(density_));
    h = fnv_mix(h, loop_guard_ ? 1ull : 0ull);
    h = fnv_mix(h, static_cast<uint64_t>(active_scene_));
    h = fnv_mix(h, static_cast<uint64_t>(routes_.size()));
    h = fnv_mix(h, static_cast<uint64_t>(action_cnt_));
    return h;
}

} /* namespace crosslink::ui */
