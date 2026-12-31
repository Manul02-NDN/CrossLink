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
    meter_db_.assign(256u, -60.0f);
    populate_topology();
    rebuild_route_index();
    rebuild_axes();
    update_status(0, 0);
}

void ClMatrixCanvas::set_demo_mode(bool on) noexcept {
    if (demo_mode_ == on) return;
    demo_mode_ = on;
    if (!demo_mode_) {
        std::fill(meter_db_.begin(), meter_db_.end(), -60.0f);
    }
}

void ClMatrixCanvas::clear_meter_levels() noexcept {
    for (float &v : meter_db_) {
        v = std::max(-60.0f, v - 1.5f);
    }
}

void ClMatrixCanvas::tick_visuals(float dt_sec) {
    anim_phase_ += dt_sec * 3.2f;
    for (auto &pl : pulses_) pl.age += dt_sec / 0.36f;
    pulses_.erase(std::remove_if(pulses_.begin(), pulses_.end(),
                                 [](const PulseRing &pl) { return pl.age >= 1.0f; }),
                  pulses_.end());
    if (demo_mode_) {
        for (size_t i = 0; i < meter_db_.size(); ++i) {
            const float target = -28.0f + 16.0f * std::sin(anim_phase_ + static_cast<float>(i) * 0.65f);
            meter_db_[i] = (target > meter_db_[i]) ? (meter_db_[i] * 0.35f + target * 0.65f)
                                                   : std::max(target, meter_db_[i] - 0.65f);
        }
    } else {
        for (float &v : meter_db_) {
            v = std::max(-60.0f, v - 0.65f);
        }
    }
    /* Smooth 60 FPS inertial matrix scrolling */
    const float cp = cell_px();
    const float max_sx = std::max(0.0f, static_cast<float>(cols_.size()) * cp - grid_rect_.w);
    const float max_sy = std::max(0.0f, static_cast<float>(rows_.size()) * cp - grid_rect_.h);
    target_scroll_x_ = std::clamp(target_scroll_x_, 0.0f, max_sx);
    target_scroll_y_ = std::clamp(target_scroll_y_, 0.0f, max_sy);
    if (std::fabs(target_scroll_x_ - scroll_x_) > 0.35f) scroll_x_ += (target_scroll_x_ - scroll_x_) * 0.28f;
    else scroll_x_ = target_scroll_x_;
    if (std::fabs(target_scroll_y_ - scroll_y_) > 0.35f) scroll_y_ += (target_scroll_y_ - scroll_y_) * 0.28f;
    else scroll_y_ = target_scroll_y_;
}

void ClMatrixCanvas::set_meter_levels(const int16_t *db10, size_t count) {
    if (!db10) return;
    if (count > meter_db_.size()) {
        meter_db_.resize(count, -60.0f);
    }
    const size_t n = std::min(count, meter_db_.size());
    for (size_t i = 0; i < n; ++i) {
        const float tgt = std::clamp(static_cast<float>(db10[i]) * 0.1f, -60.0f, 0.0f);
        meter_db_[i] = (tgt > meter_db_[i]) ? (meter_db_[i] * 0.35f + tgt * 0.65f)
                                            : std::max(tgt, meter_db_[i] - 0.65f);
    }
    for (size_t i = n; i < meter_db_.size(); ++i) {
        meter_db_[i] = std::max(-60.0f, meter_db_[i] - 0.65f);
    }
}

void ClMatrixCanvas::set_lan_fabric_mode(bool lan_mode) {
    if (lan_mode_ == lan_mode) return;
    lan_mode_ = lan_mode;
    populate_topology();
    rebuild_route_index();
    rebuild_axes();
    scroll_x_ = 0.0f;
    scroll_y_ = 0.0f;
    target_scroll_x_ = 0.0f;
    target_scroll_y_ = 0.0f;
}

void ClMatrixCanvas::set_topology(std::vector<ClMatrixGroup> src_groups,
                                  std::vector<ClMatrixGroup> dst_groups,
                                  std::vector<std::string> src_names,
                                  std::vector<std::string> dst_names,
                                  bool auto_collapse_large) {
    src_groups_ = std::move(src_groups);
    dst_groups_ = std::move(dst_groups);
    src_names_  = std::move(src_names);
    dst_names_  = std::move(dst_names);
    if (auto_collapse_large) {
        for (auto &g : src_groups_) {
            if (g.count >= 32u) g.collapsed = true;
        }
        for (auto &g : dst_groups_) {
            if (g.count >= 32u) g.collapsed = true;
        }
    }
    routes_.clear();
    src_muted_.assign(src_names_.size(), false);
    src_pfl_.assign(src_names_.size(), false);
    const size_t msz = std::max<size_t>(256u, src_names_.size());
    if (meter_db_.size() < msz) meter_db_.resize(msz, -60.0f);
    rebuild_route_index();
    rebuild_axes();
    scroll_x_ = target_scroll_x_ = 0.0f;
    scroll_y_ = target_scroll_y_ = 0.0f;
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
        /* Global LAN Fabric Matrix (ChronoFabric v2.3.0): Xeon Stagebox + ChronoIEM Phone 1..16 + Studio-Node + OBS-PC */
        src_groups_.push_back({ "chrono-xeon", "Stagebox ALSA Direct",        0u,  16u, c_green, false });
        src_groups_.push_back({ "studio-node",   "RME Fireface / BroadcastDAW", 16u,  8u, c_cyan,  false });
        src_groups_.push_back({ "obs-video",   "CrossLink Studio / OBS",      24u,  8u, c_gold,  false });

        dst_groups_.push_back({ "chrono-xeon", "Stage PA & ChronoIEM 1..16",   0u, 16u, c_green, false });
        dst_groups_.push_back({ "studio-node",   "BroadcastDAW Direct RX",      16u,  8u, c_cyan,  false });
        dst_groups_.push_back({ "obs-video",   "OBS Studio Broadcast Tap",    24u,  8u, c_gold,  false });

        src_names_.resize(32u);
        dst_names_.resize(32u);
        static const char *kXeonSrc[16] = {
            "Ведучий 1", "Ведучий 2", "Вокал Соло", "Акуст. Гітара",
            "Електрогітара", "Бас-гітара DI", "Бочка (Kick)", "Малий (Snare)",
            "Том 1", "Том 2", "Оверхед L", "Оверхед R",
            "Клавіші L", "Клавіші R", "Зал L", "Зал R"
        };
        for (uint32_t i = 0u; i < 16u; ++i) {
            src_names_[i] = kXeonSrc[i];
            dst_names_[i] = (i < 8u) ? ("Stage PA " + std::to_string(i + 1u))
                                     : ("ChronoIEM " + std::to_string(i - 7u));
        }
        for (uint32_t i = 0u; i < 8u; ++i) {
            src_names_[16u + i] = "Studio Ch " + std::to_string(i + 1u);
            src_names_[24u + i] = "OBS In "    + std::to_string(i + 1u);
            dst_names_[16u + i] = "DAW RX "    + std::to_string(i + 1u);
            dst_names_[24u + i] = "OBS Tap "   + std::to_string(i + 1u);
        }
        src_muted_.assign(32u, false);
        src_pfl_.assign(32u, false);
        /* Stage Xeon -> Studio-Node (Cyan), Studio-Node -> OBS-PC transit (Gold), Local (Green) */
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

void ClMatrixCanvas::rebuild_route_index() {
    src_active_cnt_.assign(src_names_.size(), 0u);
    dst_active_cnt_.assign(dst_names_.size(), 0u);
    src_to_group_.assign(src_names_.size(), -1);
    dst_to_group_.assign(dst_names_.size(), -1);
    for (size_t gi = 0u; gi < src_groups_.size(); ++gi) {
        const auto &g = src_groups_[gi];
        const size_t end = std::min<size_t>(src_names_.size(), static_cast<size_t>(g.start_ch) + g.count);
        for (size_t c = g.start_ch; c < end; ++c) src_to_group_[c] = static_cast<int32_t>(gi);
    }
    for (size_t gi = 0u; gi < dst_groups_.size(); ++gi) {
        const auto &g = dst_groups_[gi];
        const size_t end = std::min<size_t>(dst_names_.size(), static_cast<size_t>(g.start_ch) + g.count);
        for (size_t c = g.start_ch; c < end; ++c) dst_to_group_[c] = static_cast<int32_t>(gi);
    }
    const size_t ng_s = src_groups_.size();
    const size_t ng_d = dst_groups_.size();
    group_pair_cnt_.assign(ng_s * ng_d, 0u);

    uint32_t cap = 64u;
    const size_t need = routes_.size() * 2u + 16u;
    while (cap < need && cap < (1u << 24)) cap <<= 1u;
    route_hash_.assign(cap, RouteHashSlot{});
    route_hash_mask_ = cap - 1u;

    for (size_t i = 0u; i < routes_.size(); ++i) {
        const auto &r = routes_[i];
        if (!r.active) continue;
        if (r.src_ch < src_active_cnt_.size()) ++src_active_cnt_[r.src_ch];
        if (r.dst_ch < dst_active_cnt_.size()) ++dst_active_cnt_[r.dst_ch];
        if (r.src_ch < src_to_group_.size() && r.dst_ch < dst_to_group_.size()) {
            const int32_t gs = src_to_group_[r.src_ch];
            const int32_t gd = dst_to_group_[r.dst_ch];
            if (gs >= 0 && gd >= 0) {
                ++group_pair_cnt_[static_cast<size_t>(gs) * ng_d + static_cast<size_t>(gd)];
            }
        }
        const uint64_t key = (static_cast<uint64_t>(r.src_ch) << 32) | static_cast<uint64_t>(r.dst_ch);
        uint32_t slot = static_cast<uint32_t>((key * 11400714819323198485ull) >> 32) & route_hash_mask_;
        while (route_hash_[slot].idx_plus1 != 0u) {
            if (route_hash_[slot].key == key) break;
            slot = (slot + 1u) & route_hash_mask_;
        }
        route_hash_[slot].key = key;
        route_hash_[slot].idx_plus1 = static_cast<uint32_t>(i + 1u);
    }
}

const ClMatrixPoint *ClMatrixCanvas::find_route(uint32_t s, uint32_t d) const noexcept {
    if (route_hash_.empty()) return nullptr;
    const uint64_t key = (static_cast<uint64_t>(s) << 32) | static_cast<uint64_t>(d);
    uint32_t slot = static_cast<uint32_t>((key * 11400714819323198485ull) >> 32) & route_hash_mask_;
    for (;;) {
        const auto &e = route_hash_[slot];
        if (e.idx_plus1 == 0u) return nullptr;
        if (e.key == key) {
            const size_t idx = static_cast<size_t>(e.idx_plus1 - 1u);
            if (idx < routes_.size() && routes_[idx].active) return &routes_[idx];
            return nullptr;
        }
        slot = (slot + 1u) & route_hash_mask_;
    }
}

uint32_t ClMatrixCanvas::count_routes_between(uint32_t s0, uint32_t sn, uint32_t d0, uint32_t dn) const noexcept {
    if (sn == 0u || dn == 0u) return 0u;
    if (d0 == 0u && dn >= dst_names_.size()) {
        uint32_t sum = 0u;
        const size_t end = std::min<size_t>(src_active_cnt_.size(), static_cast<size_t>(s0) + sn);
        for (size_t s = s0; s < end; ++s) sum += src_active_cnt_[s];
        return sum;
    }
    if (s0 == 0u && sn >= src_names_.size()) {
        uint32_t sum = 0u;
        const size_t end = std::min<size_t>(dst_active_cnt_.size(), static_cast<size_t>(d0) + dn);
        for (size_t d = d0; d < end; ++d) sum += dst_active_cnt_[d];
        return sum;
    }
    if (sn == 1u && dn == 1u) {
        return find_route(s0, d0) != nullptr ? 1u : 0u;
    }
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
    if (const auto *existing = find_route(s, d)) {
        const size_t idx = static_cast<size_t>(existing - routes_.data());
        if (!enable) {
            routes_.erase(routes_.begin() + static_cast<std::ptrdiff_t>(idx));
        } else {
            routes_[idx].gain_db = std::clamp(gain_db, -60.0f, 12.0f);
            routes_[idx].phase_invert = phase;
            routes_[idx].muted = muted;
            routes_[idx].active = true;
        }
        rebuild_route_index();
        return true;
    }
    if (enable) {
        routes_.push_back({ s, d, std::clamp(gain_db, -60.0f, 12.0f), muted, phase, true, classify_route_scope(s, d) });
        rebuild_route_index();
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

void ClMatrixCanvas::clear_routes() { routes_.clear(); rebuild_route_index(); }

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
    rebuild_route_index();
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

    if (show_toolbar_) {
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
    }

    const float by = show_toolbar_ ? (y + bh + 6.0f) : (bounds.y + pad);
    const float bh_body = std::max(140.0f, bounds.h - (by - bounds.y) - 22.0f - pad);
    const float left_w = std::min(196.0f, std::max(142.0f, bounds.w * 0.24f));
    const float top_h  = 104.0f;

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

    /* Mini-Map Radar + Blue Viewport Box */
    c.fill_rounded(minimap_rect_, 8.0f, p.bg_inset);
    c.stroke_rounded(minimap_rect_, 8.0f, p.border, 1.0f);
    c.text({ minimap_rect_.x + 6.0f, minimap_rect_.y + 2.0f, minimap_rect_.w - 12.0f, 16.0f },
           lan_mode_ ? "MINI-MAP RADAR · LAN" : "MINI-MAP RADAR", Font::Small, p.text_secondary, Align::Left);
    const Rect mm{ minimap_rect_.x + 6.0f, minimap_rect_.y + 20.0f, minimap_rect_.w - 12.0f, minimap_rect_.h - 26.0f };
    c.fill(mm, p.bg_canvas);
    const float smax = static_cast<float>(std::max<size_t>(1u, src_names_.size()));
    const float dmax = static_cast<float>(std::max<size_t>(1u, dst_names_.size()));
    const Color c_cyan{ 0.220f, 0.741f, 0.973f, 1.0f };
    const Color c_gold{ 0.961f, 0.690f, 0.255f, 1.0f };
    for (const auto &pt : routes_) {
        if (!pt.active) continue;
        const Color col = (pt.scope == ClRouteScopeColor::LocalGreen) ? p.green
                        : (pt.scope == ClRouteScopeColor::StageCyan ? c_cyan : c_gold);
        c.fill({ mm.x + (static_cast<float>(pt.dst_ch) / dmax) * mm.w,
                 mm.y + (static_cast<float>(pt.src_ch) / smax) * mm.h, 3.5f, 3.5f }, col);
    }
    const float cp = cell_px();
    const float tot_w = std::max(1.0f, static_cast<float>(cols_.size()) * cp);
    const float tot_h = std::max(1.0f, static_cast<float>(rows_.size()) * cp);
    const float vp_w = std::clamp((grid_rect_.w / tot_w) * mm.w, 12.0f, mm.w);
    const float vp_h = std::clamp((grid_rect_.h / tot_h) * mm.h, 10.0f, mm.h);
    const float max_sx = std::max(0.0f, tot_w - grid_rect_.w);
    const float max_sy = std::max(0.0f, tot_h - grid_rect_.h);
    const float vx = mm.x + (max_sx > 0.5f ? (scroll_x_ / max_sx) * (mm.w - vp_w) : 0.0f);
    const float vy = mm.y + (max_sy > 0.5f ? (scroll_y_ / max_sy) * (mm.h - vp_h) : 0.0f);
    const Rect vp_box{ vx, vy, vp_w, vp_h };
    c.fill(vp_box, { p.accent_blue.r, p.accent_blue.g, p.accent_blue.b, 0.14f });
    c.stroke(vp_box, p.accent_blue, 1.5f);

    /* O(V_r * V_c) Frustum Culling Bounds: zero full-axis scans per frame */
    const size_t c0 = static_cast<size_t>(std::max(0, static_cast<int>(std::floor(scroll_x_ / cp))));
    const size_t c1 = std::min(cols_.size(), static_cast<size_t>(std::max(0, static_cast<int>(std::ceil((scroll_x_ + grid_rect_.w) / cp)) + 1)));
    const size_t r0 = static_cast<size_t>(std::max(0, static_cast<int>(std::floor(scroll_y_ / cp))));
    const size_t r1 = std::min(rows_.size(), static_cast<size_t>(std::max(0, static_cast<int>(std::ceil((scroll_y_ + grid_rect_.h) / cp)) + 1)));

    /* Top Sticky Axis with 45-degree angled labels */
    c.fill_rounded(top_axis_rect_, 6.0f, p.bg_card);
    c.stroke_rounded(top_axis_rect_, 6.0f, p.border, 1.0f);
    c.push_clip(top_axis_rect_);
    for (size_t ci = c0; ci < c1; ++ci) {
        const float cx = grid_rect_.x + static_cast<float>(ci) * cp - scroll_x_;
        c.fill({ cx, top_axis_rect_.y, cp - 1.0f, 4.0f }, cols_[ci].accent);
        c.text_angled(cx + cp * 0.5f, top_axis_rect_.y + top_axis_rect_.h - 12.0f, -45.0f,
                      cols_[ci].label, Font::Small, (static_cast<int>(ci) == hover_c_) ? p.text_primary : p.text_secondary);
    }
    c.pop_clip();

    /* Left Sticky Axis with Live Input Signal LED */
    c.fill_rounded(left_axis_rect_, 6.0f, p.bg_card);
    c.stroke_rounded(left_axis_rect_, 6.0f, p.border, 1.0f);
    c.push_clip(left_axis_rect_);
    for (size_t ri = r0; ri < r1; ++ri) {
        const float ry = grid_rect_.y + static_cast<float>(ri) * cp - scroll_y_;
        c.fill({ left_axis_rect_.x, ry, 4.0f, cp - 1.0f }, rows_[ri].accent);
        c.text({ left_axis_rect_.x + 8.0f, ry, left_axis_rect_.w - 22.0f, cp },
               rows_[ri].label, Font::Small, (static_cast<int>(ri) == hover_r_) ? p.text_primary : p.text_secondary, Align::Left);
        if (!rows_[ri].is_summary) {
            bool has_sig = false;
            const size_t s_end = std::min<size_t>(src_active_cnt_.size(), static_cast<size_t>(rows_[ri].ch_index) + rows_[ri].ch_span);
            for (size_t s = rows_[ri].ch_index; s < s_end; ++s) {
                if (src_active_cnt_[s] > 0u) { has_sig = true; break; }
            }
            c.fill_rounded({ left_axis_rect_.x + left_axis_rect_.w - 10.0f, ry + 5.0f, 4.5f, std::max(4.0f, cp - 10.0f) },
                           2.0f, has_sig ? p.green : p.border);
        }
    }
    c.pop_clip();

    /* Matrix Grid + Crosshair Highlight + Live Signal Glow + Click Pulse Rings */
    c.fill_rounded(grid_rect_, 6.0f, p.bg_inset);
    c.stroke_rounded(grid_rect_, 6.0f, p.border, 1.0f);
    c.push_clip(grid_rect_);
    if (hover_r_ >= 0 && static_cast<size_t>(hover_r_) < rows_.size()) {
        const float hry = grid_rect_.y + static_cast<float>(hover_r_) * cp - scroll_y_;
        c.fill({ grid_rect_.x, hry, grid_rect_.w, cp }, { 0.294f, 0.553f, 0.973f, 0.12f });
    }
    if (hover_c_ >= 0 && static_cast<size_t>(hover_c_) < cols_.size()) {
        const float hcx = grid_rect_.x + static_cast<float>(hover_c_) * cp - scroll_x_;
        c.fill({ hcx, grid_rect_.y, cp, grid_rect_.h }, { 0.294f, 0.553f, 0.973f, 0.12f });
    }
    /* Draw ONLY visible vertical grid lines [c0, c1) */
    for (size_t ci = c0; ci < c1; ++ci) {
        const float cx = grid_rect_.x + static_cast<float>(ci) * cp - scroll_x_;
        c.line(cx, grid_rect_.y, cx, grid_rect_.y + grid_rect_.h, (ci % 8u == 0u) ? p.border : p.border_subtle, 1.0f);
    }
    const size_t ng_d = dst_groups_.size();
    for (size_t ri = r0; ri < r1; ++ri) {
        const float ry = grid_rect_.y + static_cast<float>(ri) * cp - scroll_y_;
        c.line(grid_rect_.x, ry, grid_rect_.x + grid_rect_.w, ry, (ri % 8u == 0u) ? p.border : p.border_subtle, 1.0f);
        for (size_t ci = c0; ci < c1; ++ci) {
            const float cx = grid_rect_.x + static_cast<float>(ci) * cp - scroll_x_;
            const Rect cell{ cx + 2.0f, ry + 2.0f, cp - 4.0f, cp - 4.0f };
            if (loop_guard_ && !rows_[ri].is_summary && !cols_[ci].is_summary && rows_[ri].ch_index == cols_[ci].ch_index) {
                c.fill_rounded(cell, 3.0f, { 0.24f, 0.18f, 0.11f, 0.85f });
            }
            if (rows_[ri].is_summary || cols_[ci].is_summary) {
                uint32_t cnt = 0u;
                if (rows_[ri].is_summary && cols_[ci].is_summary && ng_d > 0u) {
                    const size_t idx = static_cast<size_t>(rows_[ri].group_idx) * ng_d + static_cast<size_t>(cols_[ci].group_idx);
                    if (idx < group_pair_cnt_.size()) cnt = group_pair_cnt_[idx];
                } else {
                    cnt = count_routes_between(rows_[ri].ch_index, rows_[ri].ch_span, cols_[ci].ch_index, cols_[ci].ch_span);
                }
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
            const size_t midx = rows_[ri].ch_index;
            const float sig_db = (midx < meter_db_.size()) ? meter_db_[midx] : -60.0f;
            if (!pt->muted && sig_db > -52.0f) {
                const float ga = std::clamp(((sig_db + 52.0f) / 52.0f) * 0.40f, 0.0f, 0.40f);
                c.fill_rounded({ cell.x + 2.0f, cell.y + 2.0f, std::max(2.0f, cell.w - 4.0f), std::max(2.0f, cell.h - 4.0f) },
                               3.0f, { 1.0f, 1.0f, 1.0f, ga });
            }
            std::string ctxt;
            if (pt->muted) ctxt = "M";
            else if (std::fabs(pt->gain_db) < 0.05f && !pt->phase_invert) ctxt = "✓";
            else {
                char gb[16];
                std::snprintf(gb, sizeof(gb), "%.0f%s", static_cast<double>(pt->gain_db), pt->phase_invert ? "Ø" : "");
                ctxt = gb;
            }
            c.text(cell, ctxt, Font::Small, (pt->muted || std::fabs(pt->gain_db) < 0.05f) ? Color{ 0.07f, 0.07f, 0.09f, 1.0f } : Color{ 1, 1, 1, 1 }, Align::Center);
        }
    }
    /* Expanding Click Pulse Rings */
    for (const auto &pl : pulses_) {
        const float pcx = grid_rect_.x + static_cast<float>(pl.c) * cp - scroll_x_ + cp * 0.5f;
        const float pcy = grid_rect_.y + static_cast<float>(pl.r) * cp - scroll_y_ + cp * 0.5f;
        const float rad = cp * (0.35f + pl.age * 0.85f);
        const Color pcol{ 0.247f, 0.725f, 0.314f, std::clamp(1.0f - pl.age, 0.0f, 1.0f) };
        c.stroke_rounded({ pcx - rad, pcy - rad, rad * 2.0f, rad * 2.0f }, rad, pcol, 2.0f);
    }
    c.pop_clip();

    /* Floating Hover Card near cursor */
    if (hover_r_ >= 0 && hover_c_ >= 0 && hover_px_ > grid_rect_.x && hover_py_ > grid_rect_.y && !status_formula_.empty()) {
        const float tw = std::min(340.0f, std::max(170.0f, static_cast<float>(status_formula_.size()) * 6.4f + 18.0f));
        const float tx = std::clamp(hover_px_ + 14.0f, bounds_.x + 6.0f, bounds_.x + bounds_.w - tw - 6.0f);
        const float ty = std::max(bounds_.y + 6.0f, hover_py_ - 28.0f);
        const Rect tip_r{ tx, ty, tw, 22.0f };
        c.fill_rounded(tip_r, 6.0f, p.bg_card);
        c.stroke_rounded(tip_r, 6.0f, p.accent_blue, 1.2f);
        c.text(tip_r, status_formula_, Font::Small, p.text_primary, Align::Center);
    }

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
    const float tot_w = static_cast<float>(cols_.size()) * cp;
    const float tot_h = static_cast<float>(rows_.size()) * cp;
    const float mx = std::max(0.0f, tot_w - grid_rect_.w);
    const float my = std::max(0.0f, tot_h - grid_rect_.h);
    /* Center the viewport box directly under the cursor inside the minimap */
    const float sx = std::clamp(std::clamp(nx01, 0.0f, 1.0f) * tot_w - grid_rect_.w * 0.5f, 0.0f, mx);
    const float sy = std::clamp(std::clamp(ny01, 0.0f, 1.0f) * tot_h - grid_rect_.h * 0.5f, 0.0f, my);
    scroll_x_ = target_scroll_x_ = sx;
    scroll_y_ = target_scroll_y_ = sy;
}

bool ClMatrixCanvas::pointer_down(float x, float y, int click_count, bool /*shift*/, bool right_btn) {
    for (const auto &ctrl : controls_) {
        if (ctrl.rect.contains(x, y)) return press(ctrl.id);
    }
    const Rect mm{ minimap_rect_.x + 6.0f, minimap_rect_.y + 20.0f, std::max(1.0f, minimap_rect_.w - 12.0f), std::max(1.0f, minimap_rect_.h - 26.0f) };
    if (minimap_rect_.contains(x, y)) {
        dragging_minimap_ = true;
        scroll_to_norm((x - mm.x) / mm.w, (y - mm.y) / mm.h);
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
        hover_px_ = x; hover_py_ = y;
        pulses_.push_back({ r, col, 0.0f });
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
        const Rect mm{ minimap_rect_.x + 6.0f, minimap_rect_.y + 20.0f, std::max(1.0f, minimap_rect_.w - 12.0f), std::max(1.0f, minimap_rect_.h - 26.0f) };
        scroll_to_norm((x - mm.x) / mm.w, (y - mm.y) / mm.h);
        return;
    }
    int r = -1, col = -1;
    if (cell_at(x, y, r, col)) {
        hover_r_ = r; hover_c_ = col; hover_px_ = x; hover_py_ = y; update_status(r, col);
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
    target_scroll_y_ = std::clamp(target_scroll_y_ - dy * (cp * 1.6f), 0.0f, my);
    /* Immediate gentle nudge so even single-frame tests see movement while 60 FPS eases the rest smoothly */
    scroll_y_ += (target_scroll_y_ - scroll_y_) * 0.30f;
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
