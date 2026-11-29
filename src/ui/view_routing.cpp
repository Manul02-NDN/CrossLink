#include "ui/view_routing.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "ui/studio_icons.hpp"
#include "ui/studio_widgets.hpp"

namespace cls::ui {

namespace {

constexpr float kCardGap = 10.0f;
constexpr float kSnapThresh = 10.0f;

struct SnapGuide {
    bool vertical = true;
    float pos = 0.0f;
    float a = 0.0f;
    float b = 0.0f;
};

struct PortRef {
    bool valid = false;
    std::string host_id;
    std::string device_id;  // empty => whole block header port
    bool is_midi = false;
    bool is_left = false;
    ImVec2 screen_pos{};
};

struct CachedWireDraw {
    std::string route_id;
    std::vector<ImVec2> poly;
    ImVec2 mid_pt{};
    ImVec2 p1{}, p2{};
    float rim_tip_x = 0.0f;
    float start_rim_x = 0.0f;
    float dir1 = 1.0f;
    float dir2 = 1.0f;
};

struct WireRouteCache {
    uint64_t signature = 0;
    bool valid = false;
    std::vector<CachedWireDraw> wires;
};

struct RoutingCanvasState {
    bool dragging_node = false;
    bool drag_moved = false;
    std::string dragged_host_id;
    ImVec2 drag_node_start_pos{};
    ImVec2 drag_mouse_start{};
    std::vector<SnapGuide> active_guides;

    bool dragging_wire = false;
    PortRef wire_src{};
    PortRef armed_port{};

    bool panning = false;
    ImVec2 pan_start{};
    ImVec2 pan_mouse_start{};

    std::string focused_block_id;
    std::string selected_route_id;
    std::string hovered_route_id;
    double last_wire_click_time = 0.0;
    std::string last_wire_click_id;

    // Expanded states for map device rows and matrix rows/cols
    std::map<std::string, bool> map_dev_ch_open;
    std::map<std::string, bool> mx_net_blk_open;
    std::map<std::string, bool> mx_net_dev_open;
    std::map<std::string, bool> mx_blk_src_open;
    std::map<std::string, bool> mx_blk_dst_open;
    int mx_ch_bank = 0;  // 0..3 for 64ch paging in inside-block matrix
    int mx_hover_r = -1;
    int mx_hover_c = -1;

    // Cached routed wire polylines (invalidated only on layout/route/zoom/pan changes)
    WireRouteCache wire_cache;
};

RoutingCanvasState& rstate() {
    static RoutingCanvasState st;
    return st;
}

std::string fmt_khz_short(int hz) {
    if (hz <= 0) hz = 48000;
    char buf[24];
    if (hz % 1000 != 0) std::snprintf(buf, sizeof(buf), "%.1f кГц", double(hz) / 1000.0);
    else std::snprintf(buf, sizeof(buf), "%d кГц", hz / 1000);
    return buf;
}

struct NodeBox {
    std::string id;
    float left = 0, top = 0, right = 0, bottom = 0;
    float width() const { return right - left; }
    float height() const { return bottom - top; }
};

struct OrthoSeg {
    bool horiz = true;
    float x = 0, y = 0;
    float x_min = 0, x_max = 0, y_min = 0, y_max = 0;
    float len = 0;
};

size_t pts_to_segs_buf(const ImVec2* pts, size_t n_pts, OrthoSeg* out_segs) {
    if (n_pts < 2) return 0;
    const size_t n_segs = n_pts - 1;
    for (size_t i = 0; i < n_segs; ++i) {
        const ImVec2 a = pts[i], b = pts[i + 1];
        OrthoSeg& seg = out_segs[i];
        seg.horiz = std::fabs(a.y - b.y) <= std::fabs(a.x - b.x);
        seg.x = seg.horiz ? 0.0f : a.x;
        seg.y = seg.horiz ? a.y : 0.0f;
        seg.x_min = std::min(a.x, b.x);
        seg.x_max = std::max(a.x, b.x);
        seg.y_min = std::min(a.y, b.y);
        seg.y_max = std::max(a.y, b.y);
        seg.len = std::hypot(b.x - a.x, b.y - a.y);
    }
    return n_segs;
}

double eval_candidate_segs(const OrthoSeg* segs, size_t n_segs, const std::vector<OrthoSeg>& placed,
                           const std::vector<NodeBox>& all_boxes, const std::string& ex_a,
                           const std::string& ex_b, float scale) {
    int crossings = 0, overlaps = 0, near_touch = 0, card_hits = 0;
    double total_len = 0.0;
    const float pad = 7.0f * scale;
    const float sep = 9.5f * scale;
    const float near_d = 7.0f * scale;

    for (size_t si = 0; si < n_segs; ++si) {
        const auto& s = segs[si];
        total_len += s.len;
        for (const auto& b : all_boxes) {
            if (b.id == ex_a || b.id == ex_b) continue;
            if (s.horiz) {
                if (s.y > b.top - pad && s.y < b.bottom + pad &&
                    s.x_max > b.left - pad && s.x_min < b.right + pad) {
                    ++card_hits;
                }
            } else {
                if (s.x > b.left - pad && s.x < b.right + pad &&
                    s.y_max > b.top - pad && s.y_min < b.bottom + pad) {
                    ++card_hits;
                }
            }
        }
        for (const auto& p : placed) {
            if (s.horiz != p.horiz) {
                const auto& h = s.horiz ? s : p;
                const auto& v = s.horiz ? p : s;
                if (v.x > h.x_min + 1.0f && v.x < h.x_max - 1.0f &&
                    h.y > v.y_min + 1.0f && h.y < v.y_max - 1.0f) {
                    ++crossings;
                } else if (v.x >= h.x_min - near_d && v.x <= h.x_max + near_d &&
                           h.y >= v.y_min - near_d && h.y <= v.y_max + near_d) {
                    ++near_touch;
                }
            } else if (s.horiz) {
                if (std::fabs(s.y - p.y) < sep &&
                    std::min(s.x_max, p.x_max) - std::max(s.x_min, p.x_min) > -4.0f * scale) {
                    ++overlaps;
                }
            } else {
                if (std::fabs(s.x - p.x) < sep &&
                    std::min(s.y_max, p.y_max) - std::max(s.y_min, p.y_min) > -4.0f * scale) {
                    ++overlaps;
                }
            }
        }
    }
    return double(crossings) * 120000.0 + double(overlaps) * 90000.0 + double(near_touch) * 12000.0 +
           double(card_hits) * 250000.0 + total_len + double(n_segs) * 14.0;
}

inline uint64_t fnv_mix_u64(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ull;
    return h;
}

inline uint64_t fnv_mix_str(uint64_t h, const std::string& s) {
    for (unsigned char c : s) {
        h ^= uint64_t(c);
        h *= 1099511628211ull;
    }
    return fnv_mix_u64(h, 0xFFull);
}

// Builds rounded polyline points (quadratic corner fillets matching roundedPolyPath in app.js)
std::vector<ImVec2> build_rounded_polyline(const std::vector<ImVec2>& raw_pts, float radius) {
    // Deduplicate adjacent nearly-identical points
    std::vector<ImVec2> pts;
    for (const auto& p : raw_pts) {
        if (pts.empty() || std::hypot(p.x - pts.back().x, p.y - pts.back().y) > 0.5f) {
            pts.push_back(p);
        }
    }
    if (pts.size() < 3) return pts;

    std::vector<ImVec2> out;
    out.push_back(pts.front());
    for (size_t i = 1; i + 1 < pts.size(); ++i) {
        const ImVec2 prev = pts[i - 1];
        const ImVec2 cur = pts[i];
        const ImVec2 next = pts[i + 1];
        const float d1 = std::hypot(cur.x - prev.x, cur.y - prev.y);
        const float d2 = std::hypot(next.x - cur.x, next.y - cur.y);
        if (d1 < 1.0f || d2 < 1.0f) {
            out.push_back(cur);
            continue;
        }
        const float r = std::min({radius, d1 * 0.45f, d2 * 0.45f});
        const ImVec2 p_in{cur.x - ((cur.x - prev.x) / d1) * r, cur.y - ((cur.y - prev.y) / d1) * r};
        const ImVec2 p_out{cur.x + ((next.x - cur.x) / d2) * r, cur.y + ((next.y - cur.y) / d2) * r};
        out.push_back(p_in);
        // Quadratic Bezier fillet (4 steps)
        for (int k = 1; k <= 4; ++k) {
            const float t = float(k) / 4.0f;
            const float u = 1.0f - t;
            out.push_back(ImVec2(u * u * p_in.x + 2.0f * u * t * cur.x + t * t * p_out.x,
                                 u * u * p_in.y + 2.0f * u * t * cur.y + t * t * p_out.y));
        }
    }
    out.push_back(pts.back());
    return out;
}

float polyline_hit_dist(const std::vector<ImVec2>& pts, ImVec2 mp) {
    float best = 1e9f;
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        const ImVec2 a = pts[i], b = pts[i + 1];
        const float vx = b.x - a.x, vy = b.y - a.y;
        const float wx = mp.x - a.x, wy = mp.y - a.y;
        const float l2 = vx * vx + vy * vy;
        const float t = (l2 > 1e-4f) ? std::clamp((wx * vx + wy * vy) / l2, 0.0f, 1.0f) : 0.0f;
        best = std::min(best, std::hypot(mp.x - (a.x + t * vx), mp.y - (a.y + t * vy)));
    }
    return best;
}

void draw_dashed_polyline(ImDrawList* dl, const std::vector<ImVec2>& pts, ImU32 col, float thick,
                          float dash_len, float gap_len) {
    if (pts.size() < 2) return;
    bool draw = true;
    float rem = dash_len;
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        ImVec2 a = pts[i], b = pts[i + 1];
        float seg_len = std::hypot(b.x - a.x, b.y - a.y);
        if (seg_len < 0.1f) continue;
        const float ux = (b.x - a.x) / seg_len, uy = (b.y - a.y) / seg_len;
        float pos = 0.0f;
        while (pos < seg_len) {
            const float step = std::min(rem, seg_len - pos);
            ImVec2 p0{a.x + ux * pos, a.y + uy * pos};
            ImVec2 p1{a.x + ux * (pos + step), a.y + uy * (pos + step)};
            if (draw) dl->AddLine(p0, p1, col, thick);
            pos += step;
            rem -= step;
            if (rem <= 0.01f) {
                draw = !draw;
                rem = draw ? dash_len : gap_len;
            }
        }
    }
}

void draw_arrow_head(ImDrawList* dl, ImVec2 tip, ImVec2 dir, float len, float half_w, ImU32 col) {
    const float d = std::hypot(dir.x, dir.y);
    if (d < 1e-4f) return;
    const float ux = dir.x / d, uy = dir.y / d;
    const ImVec2 l{tip.x - ux * len - uy * half_w, tip.y - uy * len + ux * half_w};
    const ImVec2 r{tip.x - ux * len + uy * half_w, tip.y - uy * len - ux * half_w};
    dl->AddTriangleFilled(tip, l, r, col);
}

ImU32 with_alpha(ImU32 col, uint8_t alpha) {
    return (col & 0x00FFFFFFu) | (uint32_t(alpha) << 24);
}

// =========================================================================
// MATRIX SUBVIEWS (MODE 1: NETWORK, MODE 2: INSIDE BLOCK)
// =========================================================================

void render_network_matrix(AudioServerEngine& engine, UiNavigationState& nav, const StudioPalette& pal,
                           const StudioFonts& fonts, float s, float mz, float avail_w, float avail_h) {
    auto& st = rstate();
    const auto hosts = engine.hosts();
    const auto routes = engine.routes();
    const bool midi_dom = (nav.routing_media_mode == 1);

    const float cell = 34.0f * s * mz;
    const float axis_w = 24.0f * s * mz;
    const float lbl_w = std::clamp(220.0f * s * mz, 140.0f * s, 280.0f * s);
    const float top_axis_h = 24.0f * s * mz;
    const float col_hdr_h = 112.0f * s * mz;

    // Default expand first 3 blocks
    if (st.mx_net_blk_open.empty()) {
        for (size_t i = 0; i < std::min<size_t>(3, hosts.size()); ++i) {
            st.mx_net_blk_open[hosts[i].id] = true;
        }
    }

    auto find_block_link = [&](const std::string& from_id, const std::string& to_id) -> const PatchRoute* {
        for (const auto& r : routes) {
            if (!r.is_block_link) continue;
            if (r.src_host_id == from_id && r.dst_host_id == to_id) return &r;
            if (r.bidirectional && r.dst_host_id == from_id && r.src_host_id == to_id) return &r;
        }
        return nullptr;
    };
    auto find_dev_link = [&](const std::string& dev_id, const std::string& dst_id) -> const PatchRoute* {
        for (const auto& r : routes) {
            if (!r.is_block_link && r.src_device_id == dev_id && r.dst_host_id == dst_id) return &r;
        }
        return nullptr;
    };

    struct RowEntry {
        enum Kind { kBlock, kDevice, kChannel } kind = kBlock;
        std::string host_id;
        std::string dev_id;
        std::string title;
        std::string sub;
        bool dev_enabled = true;
        bool expanded = false;
        DeviceCategory dev_cat = DeviceCategory::kLocalPhysical;
    };
    std::vector<RowEntry> rows;
    for (const auto& h : hosts) {
        std::vector<const DeviceItem*> devs;
        for (const auto& d : h.devices) {
            if (d.category != DeviceCategory::kReceived && d.is_midi == midi_dom) devs.push_back(&d);
        }
        const bool blk_open = st.mx_net_blk_open[h.id];
        rows.push_back({RowEntry::kBlock, h.id, "", h.name,
                        "Весь блок · " + std::to_string(devs.size()) + " пристр.", h.enabled, blk_open});
        if (!blk_open) continue;
        for (const auto* d : devs) {
            const bool dev_open = st.mx_net_dev_open[d->id];
            std::vector<DeviceChannelInfo> chs;
            int ch_n = std::max(1, d->channels);
            if (dev_open || d->category == DeviceCategory::kCombined) {
                chs = engine.resolve_device_channels(h.id, d->id);
                ch_n = std::max(1, int(chs.size()));
            }
            rows.push_back({RowEntry::kDevice, h.id, d->id, d->name,
                            std::to_string(ch_n) + " кан.", h.enabled && d->enabled, dev_open,
                            d->category});
            if (dev_open) {
                const int lim = std::min(int(chs.size()), 16);
                for (int ci = 0; ci < lim; ++ci) {
                    rows.push_back({RowEntry::kChannel, h.id, d->id,
                                    std::to_string(ci + 1) + " · " + chs[size_t(ci)].label,
                                    chs[size_t(ci)].src_text, h.enabled && d->enabled, false});
                }
            }
        }
    }

    const float table_w = axis_w + lbl_w + float(hosts.size()) * cell + 2.0f;
    const float table_h = top_axis_h + col_hdr_h + float(rows.size()) * cell + 2.0f;

    // Rounded matrix card container
    const ImVec2 card_p = ImGui::GetCursorScreenPos();
    ImDrawList* pdl = ImGui::GetWindowDrawList();
    pdl->AddRectFilled(card_p, ImVec2(card_p.x + avail_w, card_p.y + avail_h), pal.bg_card, 13.0f * s);
    pdl->AddRect(card_p, ImVec2(card_p.x + avail_w, card_p.y + avail_h), pal.border, 13.0f * s, 0, 1.0f);

    ImGui::SetCursorScreenPos(ImVec2(card_p.x + 1.0f, card_p.y + 1.0f));
    ImGui::BeginChild("##net_mx_scroll", ImVec2(avail_w - 2.0f, avail_h - 2.0f), false,
                      ImGuiWindowFlags_HorizontalScrollbar);

    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    int next_hov_r = -1, next_hov_c = -1;

    // Corner cell
    dl->AddRectFilled(p0, ImVec2(p0.x + axis_w + lbl_w, p0.y + top_axis_h + col_hdr_h), pal.bg_topbar);
    dl->AddRect(p0, ImVec2(p0.x + axis_w + lbl_w, p0.y + top_axis_h + col_hdr_h), pal.border_subtle);
    ImGui::PushFont(fonts.bold, 12.5f * s * mz);
    dl->AddText(ImVec2(p0.x + 12.0f * s * mz, p0.y + 16.0f * s * mz), pal.text_primary,
                midi_dom ? "Мережева матриця (MIDI)" : "Мережева матриця (Аудіо)");
    ImGui::PopFont();
    ImGui::PushFont(fonts.regular, 10.5f * s * mz);
    dl->AddText(ImVec2(p0.x + 12.0f * s * mz, p0.y + 36.0f * s * mz), pal.text_muted,
                "Рядки: Джерела ↓");
    dl->AddText(ImVec2(p0.x + 12.0f * s * mz, p0.y + 52.0f * s * mz), pal.text_muted,
                "Стовпці: Блоки →");
    ImGui::PopFont();

    // Top horizontal axis header: "Входи блоків (Куди) →"
    const float cols_x0 = p0.x + axis_w + lbl_w;
    dl->AddRectFilled(ImVec2(cols_x0, p0.y), ImVec2(cols_x0 + float(hosts.size()) * cell, p0.y + top_axis_h),
                      pal.bg_topbar);
    dl->AddRect(ImVec2(cols_x0, p0.y), ImVec2(cols_x0 + float(hosts.size()) * cell, p0.y + top_axis_h),
                pal.border_subtle);
    ImGui::PushFont(fonts.bold, 10.5f * s * mz);
    dl->AddText(ImVec2(cols_x0 + 8.0f * s * mz, p0.y + 5.0f * s * mz), pal.text_secondary,
                "Входи блоків (Куди) →");
    ImGui::PopFont();

    // Vertical column headers (Blocks ONLY, clickable to jump into block matrix!)
    for (size_t ci = 0; ci < hosts.size(); ++ci) {
        const auto& dst = hosts[ci];
        const float cx = cols_x0 + float(ci) * cell;
        const float cy = p0.y + top_axis_h;
        const bool is_hl = (int(ci) == st.mx_hover_c);

        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        ImGui::PushID(int(ci));
        const bool clicked = ImGui::InvisibleButton("##col_hdr", ImVec2(cell, col_hdr_h));
        const bool hov = ImGui::IsItemHovered();
        if (hov) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            next_hov_c = int(ci);
        }
        studio_tooltip(("Блок-призначення «" + dst.name + "». Клік відкриває канали всередині блоку.").c_str(),
                       pal, s);
        ImGui::PopID();

        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cell, cy + col_hdr_h),
                          (is_hl || hov) ? pal.bg_row_hover : pal.bg_card_elevated);
        dl->AddRect(ImVec2(cx, cy), ImVec2(cx + cell, cy + col_hdr_h), pal.border_subtle);
        draw_icon(dl, IconId::kMatrixGrid, ImVec2(cx + cell * 0.5f, cy + 12.0f * s * mz), 10.5f * s * mz,
                  dst.is_nva_hub ? pal.accent_amber : pal.text_muted, 1.3f);

        const std::string cname = truncate_utf8(dst.name, 14);
        add_rotated_text_ccw90(dl, fonts.bold, 11.5f * s * mz,
                               ImVec2(cx + cell * 0.5f - 6.0f * s * mz, cy + col_hdr_h - 8.0f * s * mz),
                               pal.text_primary, cname.c_str());

        if (clicked) {
            nav.open_block_matrix(engine, dst.id);
        }
    }

    // Left vertical axis rail: "Виходи (Звідки) ↓"
    const float body_y0 = p0.y + top_axis_h + col_hdr_h;
    if (!rows.empty()) {
        dl->AddRectFilled(ImVec2(p0.x, body_y0), ImVec2(p0.x + axis_w, body_y0 + float(rows.size()) * cell),
                          pal.bg_topbar);
        dl->AddRect(ImVec2(p0.x, body_y0), ImVec2(p0.x + axis_w, body_y0 + float(rows.size()) * cell),
                    pal.border_subtle);
        const float axis_ty = std::min(body_y0 + float(rows.size()) * cell - 12.0f * s * mz,
                                       body_y0 + 160.0f * s * mz);
        add_rotated_text_ccw90(dl, fonts.bold, 10.5f * s * mz,
                               ImVec2(p0.x + 5.0f * s * mz, axis_ty), pal.text_secondary,
                               "Входи (Звідки) ↓");
    }

    // Rows & Cells
    for (size_t ri = 0; ri < rows.size(); ++ri) {
        const auto& row = rows[ri];
        const float ry = body_y0 + float(ri) * cell;
        const bool is_hl_r = (int(ri) == st.mx_hover_r);

        // Row label cell
        const ImVec2 lp{p0.x + axis_w, ry};
        ImU32 lbg = (row.kind == RowEntry::kBlock) ? pal.bg_card_elevated : pal.bg_card;
        if (is_hl_r) lbg = pal.bg_row_hover;
        dl->AddRectFilled(lp, ImVec2(lp.x + lbl_w, ry + cell), lbg);
        dl->AddRect(lp, ImVec2(lp.x + lbl_w, ry + cell), pal.border_subtle);

        ImGui::SetCursorScreenPos(lp);
        ImGui::PushID(int(ri) + 10000);
        if (row.kind != RowEntry::kChannel && ImGui::InvisibleButton("##rlbl", ImVec2(lbl_w, cell))) {
            if (row.kind == RowEntry::kBlock) st.mx_net_blk_open[row.host_id] = !row.expanded;
            else st.mx_net_dev_open[row.dev_id] = !row.expanded;
        }
        if (ImGui::IsItemHovered() && row.kind != RowEntry::kChannel) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }

        const float indent = (row.kind == RowEntry::kBlock) ? 8.0f : (row.kind == RowEntry::kDevice ? 22.0f : 38.0f);
        float tx = lp.x + indent * s * mz;
        if (row.kind != RowEntry::kChannel) {
            draw_icon(dl, row.expanded ? IconId::kChevronDown : IconId::kChevronRight,
                      ImVec2(tx + 4.0f * s * mz, ry + cell * 0.5f), 8.5f * s * mz, pal.text_muted, 1.3f);
            tx += 13.0f * s * mz;
        }
        ImGui::PushFont(row.kind == RowEntry::kBlock ? fonts.bold : fonts.regular,
                        (row.kind == RowEntry::kChannel ? 10.5f : 11.8f) * s * mz);
        const std::string ttr = truncate_utf8(row.title, 18);
        dl->AddText(ImVec2(tx, ry + (cell - 13.0f * s * mz) * 0.5f),
                    row.kind == RowEntry::kChannel ? pal.text_secondary : pal.text_primary, ttr.c_str());
        ImGui::PopFont();
        if (!row.sub.empty()) {
            ImGui::PushFont(fonts.regular, 10.0f * s * mz);
            const std::string str = truncate_utf8(row.sub, 14);
            const ImVec2 ss = ImGui::CalcTextSize(str.c_str());
            dl->AddText(ImVec2(lp.x + lbl_w - ss.x - 8.0f * s * mz, ry + (cell - ss.y) * 0.5f),
                        pal.text_muted, str.c_str());
            ImGui::PopFont();
        }

        // Crosspoint cells for every destination block
        for (size_t ci = 0; ci < hosts.size(); ++ci) {
            const auto& dst = hosts[ci];
            const float cx = cols_x0 + float(ci) * cell;
            const bool same = (row.host_id == dst.id);
            const bool hl = (int(ri) == st.mx_hover_r || int(ci) == st.mx_hover_c);

            ImGui::SetCursorScreenPos(ImVec2(cx, ry));
            ImGui::PushID(int(ci));
            const bool lclk = !same && ImGui::InvisibleButton("##c", ImVec2(cell, cell));
            const bool hov = ImGui::IsItemHovered();
            const bool rclk = !same && hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
            if (hov) {
                next_hov_r = int(ri);
                next_hov_c = int(ci);
                if (!same) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }

            ImU32 cbg = same ? pal.bg_canvas : (hl ? pal.bg_row_hover : pal.bg_card);
            dl->AddRectFilled(ImVec2(cx, ry), ImVec2(cx + cell, ry + cell), cbg);
            dl->AddRect(ImVec2(cx, ry), ImVec2(cx + cell, ry + cell), pal.border_subtle);

            const ImVec2 cc{cx + cell * 0.5f, ry + cell * 0.5f};
            if (same) {
                dl->AddLine(ImVec2(cx + 6, ry + cell - 6), ImVec2(cx + cell - 6, ry + 6),
                            pal.border_subtle, 1.0f);
            } else if (row.kind == RowEntry::kBlock) {
                const PatchRoute* blk_l = find_block_link(row.host_id, dst.id);
                if (blk_l) {
                    const ImU32 fill = blk_l->mute
                                           ? pal.accent_red
                                           : (blk_l->bidirectional ? pal.accent_green : pal.accent_blue);
                    dl->AddRectFilled(ImVec2(cx + 3, ry + 3), ImVec2(cx + cell - 3, ry + cell - 3), fill,
                                      5.0f * s * mz);
                    if (blk_l->mute) {
                        ImGui::PushFont(fonts.bold, 11.0f * s * mz);
                        const ImVec2 ms = ImGui::CalcTextSize("M");
                        dl->AddText(ImVec2(cc.x - ms.x * 0.5f, cc.y - ms.y * 0.5f), IM_COL32(255, 255, 255, 255), "M");
                        ImGui::PopFont();
                    } else if (blk_l->bidirectional) {
                        ImGui::PushFont(fonts.bold, 12.0f * s * mz);
                        const ImVec2 bs = ImGui::CalcTextSize("↔");
                        dl->AddText(ImVec2(cc.x - bs.x * 0.5f, cc.y - bs.y * 0.5f), IM_COL32(255, 255, 255, 255), "↔");
                        ImGui::PopFont();
                    } else {
                        draw_icon(dl, IconId::kCheck, cc, 13.0f * s * mz, IM_COL32(255, 255, 255, 255), 2.0f);
                    }
                    if (lclk) {
                        if (blk_l->bidirectional && blk_l->dst_host_id == row.host_id) {
                            engine.set_route_bidirectional(blk_l->id, false);
                        } else if (blk_l->bidirectional && blk_l->src_host_id == row.host_id) {
                            engine.reverse_route_direction(blk_l->id);
                            engine.set_route_bidirectional(blk_l->id, false);
                        } else {
                            engine.remove_route(blk_l->id);
                        }
                    } else if (rclk) {
                        engine.update_route(blk_l->id, blk_l->gain_db, !blk_l->mute, blk_l->midi_channel_filter);
                    }
                } else {
                    dl->AddCircleFilled(cc, 2.2f * s * mz, pal.border_strong, 8);
                    if (lclk) {
                        std::string err;
                        engine.send_host_block(row.host_id, dst.id, &err, false);
                    }
                }
            } else if (row.kind == RowEntry::kDevice) {
                const PatchRoute* dlk = find_dev_link(row.dev_id, dst.id);
                const PatchRoute* blk_l = find_block_link(row.host_id, dst.id);
                if (dlk) {
                    const ImU32 fill = dlk->mute ? pal.accent_red
                                                 : (midi_dom ? pal.accent_purple : pal.accent_blue);
                    dl->AddRectFilled(ImVec2(cx + 3, ry + 3), ImVec2(cx + cell - 3, ry + cell - 3), fill,
                                      5.0f * s * mz);
                    if (dlk->mute) {
                        ImGui::PushFont(fonts.bold, 11.0f * s * mz);
                        const ImVec2 ms = ImGui::CalcTextSize("M");
                        dl->AddText(ImVec2(cc.x - ms.x * 0.5f, cc.y - ms.y * 0.5f), IM_COL32(255, 255, 255, 255), "M");
                        ImGui::PopFont();
                    } else {
                        draw_icon(dl, IconId::kCheck, cc, 13.0f * s * mz, IM_COL32(255, 255, 255, 255), 2.0f);
                    }
                    if (lclk) engine.remove_route(dlk->id);
                    else if (rclk) engine.update_route(dlk->id, dlk->gain_db, !dlk->mute, dlk->midi_channel_filter);
                } else if (blk_l && row.dev_enabled) {
                    dl->AddRectFilled(ImVec2(cx + 5, ry + 5), ImVec2(cx + cell - 5, ry + cell - 5),
                                      blk_l->mute ? pal.accent_red_bg : pal.accent_green_bg, 4.0f * s * mz);
                    if (lclk) {
                        std::string err;
                        engine.add_route(row.host_id, row.dev_id, dst.id, "", midi_dom, 0, &err);
                    }
                } else {
                    dl->AddCircleFilled(cc, 2.2f * s * mz, pal.border_strong, 8);
                    if (lclk) {
                        std::string err;
                        engine.add_route(row.host_id, row.dev_id, dst.id, "", midi_dom, 0, &err);
                    }
                }
            } else {
                // Channel preview row: show flow indicator if received in dst block
                bool recv = false;
                for (const auto& rd : dst.devices) {
                    if (rd.category == DeviceCategory::kReceived && rd.source_device_id == row.dev_id &&
                        !rd.link_muted) {
                        recv = true;
                        break;
                    }
                }
                if (recv) {
                    dl->AddRectFilled(ImVec2(cx + 7, ry + 7), ImVec2(cx + cell - 7, ry + cell - 7),
                                      midi_dom ? pal.accent_purple_bg : pal.accent_blue_bg, 4.0f * s * mz);
                    if (lclk) nav.open_block_matrix(engine, dst.id);
                }
            }

            ImGui::PopID();
        }
        ImGui::PopID();
    }

    st.mx_hover_r = next_hov_r;
    st.mx_hover_c = next_hov_c;

    ImGui::SetCursorScreenPos(p0);
    ImGui::Dummy(ImVec2(table_w, table_h));
    ImGui::EndChild();
}

void render_block_matrix(AudioServerEngine& engine, UiNavigationState& nav, ModalRequests& modals,
                         UiPreferences& prefs, const StudioPalette& pal, const StudioFonts& fonts,
                         float s, float mz, float avail_w, float avail_h) {
    auto& st = rstate();
    const auto hosts = engine.hosts();
    const auto cfg = engine.settings();
    const bool midi_dom = (nav.routing_media_mode == 1);

    const HostNode* blk = nullptr;
    for (const auto& h : hosts) {
        if (h.id == prefs.matrix_block_id) {
            blk = &h;
            break;
        }
    }
    if (!blk && !hosts.empty()) {
        blk = &hosts[0];
        prefs.matrix_block_id = blk->id;
    }
    if (!blk) return;

    // Collect available input devices (own + received) and output devices (own) matching domain
    std::vector<const DeviceItem*> src_devs;
    std::vector<const DeviceItem*> all_dst_devs;
    std::vector<const DeviceItem*> dst_devs;
    std::vector<const DeviceItem*> comb_devs;
    for (const auto& d : blk->devices) {
        if (d.is_midi != midi_dom || !d.enabled) continue;
        src_devs.push_back(&d);
        if (d.category != DeviceCategory::kReceived) {
            all_dst_devs.push_back(&d);
            if (d.category == DeviceCategory::kCombined) comb_devs.push_back(&d);
            const bool keep = (prefs.matrix_out_filter == 0) ||
                              (prefs.matrix_out_filter == 1 && d.category != DeviceCategory::kVirtual) ||
                              (prefs.matrix_out_filter == 2 && d.category == DeviceCategory::kVirtual);
            if (keep) dst_devs.push_back(&d);
        }
    }

    // ---- Matrix Subbar (LANVID_FULL_SPEC §5.3) ----
    const float sub_h = 36.0f * s;
    const ImVec2 sp = ImGui::GetCursorScreenPos();
    ImDrawList* pdl = ImGui::GetWindowDrawList();
    pdl->AddRectFilled(sp, ImVec2(sp.x + avail_w, sp.y + sub_h), pal.bg_card, 10.0f * s);
    pdl->AddRect(sp, ImVec2(sp.x + avail_w, sp.y + sub_h), pal.border, 10.0f * s, 0, 1.0f);

    float sx = sp.x + 12.0f * s;
    const float sy = sp.y + (sub_h - 24.0f * s) * 0.5f;
    char sinfo[128];
    std::snprintf(sinfo, sizeof(sinfo), "Блок %s: %d входів · %d виходів", blk->name.c_str(),
                  int(src_devs.size()), int(all_dst_devs.size()));
    ImGui::PushFont(fonts.bold, 12.0f * s);
    pdl->AddText(ImVec2(sx, sy + 5.0f * s), pal.text_primary, sinfo);
    sx += ImGui::CalcTextSize(sinfo).x + 14.0f * s;
    ImGui::PopFont();

    ImGui::SetCursorScreenPos(ImVec2(sx, sy));
    static const char* kOutFlt[3] = {"Усі виходи", "Фіз. / Сист.", "Віртуальні"};
    if (segmented_control("##mx_out_flt", kOutFlt, 3, &prefs.matrix_out_filter, pal, s, nullptr, 24.0f)) {
        engine.set_ui_prefs(prefs);
    }
    sx += calc_segmented_width(kOutFlt, 3, s) + 12.0f * s;

    // Combined pills or "+ Об'єднати пристрої"
    if (sx + 150.0f * s < sp.x + avail_w) {
        if (!comb_devs.empty()) {
            for (const auto* cd : comb_devs) {
                if (sx + 120.0f * s > sp.x + avail_w - 190.0f * s) break;
                ImGui::SetCursorScreenPos(ImVec2(sx, sy));
                const std::string lbl = truncate_utf8(cd->name, 14) + " " + std::to_string(cd->channels) + "к";
                if (studio_button(("##cp_" + cd->id).c_str(), lbl.c_str(), pal, s, IconId::kCombined,
                                  false, false, 24.0f)) {
                    modals.open_combined = true;
                    modals.combined_host_id = blk->id;
                    modals.combined_edit_device_id = cd->id;
                }
                sx += ImGui::GetItemRectSize().x + 6.0f * s;
            }
        } else {
            ImGui::SetCursorScreenPos(ImVec2(sx, sy));
            if (studio_button("##add_comb_sb", "+ Об'єднати пристрої", pal, s, IconId::kCombined, false,
                              false, 24.0f)) {
                modals.open_combined = true;
                modals.combined_host_id = blk->id;
                modals.combined_edit_device_id.clear();
            }
            sx += ImGui::GetItemRectSize().x + 8.0f * s;
        }
    }

    // Right side of subbar: Channel Bank selector (for 64ch) + Patch 1:1 / MIDI Panic
    float srx = sp.x + avail_w - 10.0f * s;
    if (midi_dom) {
        const float mpw = 104.0f * s;
        srx -= mpw;
        ImGui::SetCursorScreenPos(ImVec2(srx, sy));
        if (studio_button("##mx_mpanic", "MIDI Panic", pal, s, IconId::kStop, false, false, 24.0f, 104.0f)) {
            engine.send_midi_panic();
            nav.show_toast("MIDI Panic: All Notes Off надіслано");
        }
    } else {
        const float p1w = 82.0f * s;
        srx -= p1w;
        ImGui::SetCursorScreenPos(ImVec2(srx, sy));
        if (studio_button("##mx_p11", "Патч 1:1", pal, s, IconId::kNone, false, false, 24.0f, 82.0f,
                          src_devs.empty() || dst_devs.empty(),
                          "Швидке 1:1 призначення першого входу на перший вихід")) {
            const auto* s0 = src_devs[0];
            const auto* d0 = dst_devs[0];
            const std::string s_key_id = (s0->category == DeviceCategory::kReceived) ? s0->source_device_id : s0->id;
            const int n = std::min({s0->channels, d0->channels, 16});
            std::string err;
            for (int i = 0; i < n; ++i) {
                const int ch = st.mx_ch_bank * 16 + i;
                if (ch < s0->channels && ch < d0->channels) {
                    engine.set_device_channel_route(blk->id, d0->id, s_key_id, ch, ch,
                                                    prefs.matrix_gain_db, false, &err);
                }
            }
            if (!err.empty()) nav.show_toast(err, true);
            else nav.show_toast("Застосовано Патч 1:1");
        }
        static const char* kBanks[4] = {"1–16", "17–32", "33–48", "49–64"};
        const float bw = calc_segmented_width(kBanks, 4, s);
        if (srx - bw - 8.0f * s > sx) {
            srx -= (bw + 8.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(srx, sy));
            segmented_control("##mx_bank", kBanks, 4, &st.mx_ch_bank, pal, s, nullptr, 24.0f);
        }
    }

    ImGui::SetCursorScreenPos(ImVec2(sp.x, sp.y + sub_h + 8.0f * s));
    const float card_h = std::max(120.0f * s, avail_h - sub_h - 8.0f * s);
    const ImVec2 card_p = ImGui::GetCursorScreenPos();
    pdl->AddRectFilled(card_p, ImVec2(card_p.x + avail_w, card_p.y + card_h), pal.bg_card, 13.0f * s);
    pdl->AddRect(card_p, ImVec2(card_p.x + avail_w, card_p.y + card_h), pal.border, 13.0f * s, 0, 1.0f);

    if (dst_devs.empty()) {
        ImGui::SetCursorScreenPos(ImVec2(card_p.x + 28.0f * s, card_p.y + 36.0f * s));
        ImGui::BeginGroup();
        ImGui::PushFont(fonts.bold, 14.5f * s);
        ImGui::Text("У блоці «%s» немає виходів за вибраним фільтром (%s)", blk->name.c_str(),
                    midi_dom ? "MIDI" : "Аудіо");
        ImGui::PopFont();
        ImGui::TextDisabled("Перемкніть фільтр на «Усі виходи» або створіть віртуальний / комбінований пристрій.");
        ImGui::Dummy(ImVec2(1, 8.0f * s));
        if (prefs.matrix_out_filter != 0) {
            if (studio_button("##show_all_out", "Показати всі виходи", pal, s)) {
                prefs.matrix_out_filter = 0;
                engine.set_ui_prefs(prefs);
            }
            ImGui::SameLine();
        }
        if (studio_button("##empty_new_v", "+ Створити віртуальний", pal, s, IconId::kNone, true)) {
            modals.open_virtual = true;
            modals.virtual_host_id = blk->id;
            modals.virtual_edit_device_id.clear();
        }
        ImGui::SameLine();
        if (studio_button("##empty_new_c", "+ Створити комбінований", pal, s, IconId::kCombined)) {
            modals.open_combined = true;
            modals.combined_host_id = blk->id;
            modals.combined_edit_device_id.clear();
        }
        ImGui::EndGroup();
        return;
    }

    // Default expand first two destination devices & first source device
    bool any_dst_init = false;
    for (const auto* d : dst_devs) {
        if (st.mx_blk_dst_open.count(d->id)) any_dst_init = true;
    }
    if (!any_dst_init) {
        for (size_t i = 0; i < dst_devs.size(); ++i) st.mx_blk_dst_open[dst_devs[i]->id] = (i < 2);
    }
    bool any_src_init = false;
    for (const auto* sd : src_devs) {
        if (st.mx_blk_src_open.count(blk->id + ":" + sd->id)) any_src_init = true;
    }
    if (!any_src_init && !src_devs.empty()) {
        st.mx_blk_src_open[blk->id + ":" + src_devs[0]->id] = true;
    }

    const bool pair_mode = (!midi_dom && prefs.stereo_pairs);
    const int step = pair_mode ? 2 : 1;
    const int bank_base = st.mx_ch_bank * 16;

    struct Slice {
        int ch = 0;
        bool pair = false;
        std::string lbl;
        std::string title;
    };
    auto get_slices = [&](const DeviceItem& d) -> std::vector<Slice> {
        const auto chs = engine.resolve_device_channels(blk->id, d.id);
        std::vector<Slice> out;
        const int total = int(chs.size());
        const int start = (total > 16 && bank_base < total) ? bank_base : 0;
        const int end = std::min(total, start + 16);
        for (int c = start; c < end; c += step) {
            const bool is_p = pair_mode && (c + 1 < end);
            out.push_back({c, is_p,
                           is_p ? (std::to_string(c + 1) + "–" + std::to_string(c + 2))
                                : std::to_string(c + 1),
                           chs[size_t(c)].label});
        }
        return out;
    };

    struct DstCol {
        const DeviceItem* dev = nullptr;
        int ch = 0;
        bool pair = false;
        bool summary = false;
        std::string ch_lbl;
    };
    struct DstGroup {
        const DeviceItem* dev = nullptr;
        bool expanded = false;
        size_t first_col = 0;
        size_t col_span = 1;
    };
    std::vector<DstCol> cols;
    std::vector<DstGroup> dst_groups;
    for (const auto* od : dst_devs) {
        const bool exp = st.mx_blk_dst_open[od->id];
        const size_t first = cols.size();
        if (exp) {
            const auto sls = get_slices(*od);
            for (const auto& sl : sls) cols.push_back({od, sl.ch, sl.pair, false, sl.lbl});
        }
        if (cols.size() == first) {
            cols.push_back({od, 0, false, true, "Σ"});
        }
        dst_groups.push_back({od, exp, first, cols.size() - first});
    }

    struct SrcRow {
        bool is_group = false;
        const DeviceItem* dev = nullptr;
        std::string src_route_id;
        int ch = 0;
        bool pair = false;
        std::string title;
        std::string sub;
        bool expanded = false;
    };
    std::vector<SrcRow> rows;
    for (const auto* sd : src_devs) {
        const std::string skey = blk->id + ":" + sd->id;
        const bool exp = st.mx_blk_src_open[skey];
        const std::string route_id =
            (sd->category == DeviceCategory::kReceived) ? sd->source_device_id : sd->id;
        const std::string tag =
            (sd->category == DeviceCategory::kReceived) ? ("← " + sd->source_host_name) : "Власний";
        rows.push_back({true, sd, route_id, 0, false, sd->name,
                        tag + " · " + std::to_string(sd->channels) + " к.", exp});
        if (exp) {
            for (const auto& sl : get_slices(*sd)) {
                rows.push_back({false, sd, route_id, sl.ch, sl.pair,
                                (midi_dom ? "Ch " : "Вхід ") + sl.lbl, sl.title, false});
            }
        }
    }

    const float cell = 32.0f * s * mz;
    const float axis_w = 24.0f * s * mz;
    const float lbl_w = std::clamp(220.0f * s * mz, 140.0f * s, 275.0f * s);
    const float top_axis_h = 22.0f * s * mz;
    const float dev_hdr_h = 114.0f * s * mz;
    const float sub_hdr_h = 24.0f * s * mz;
    const float table_w = axis_w + lbl_w + float(cols.size()) * cell + 2.0f;
    const float table_h = top_axis_h + dev_hdr_h + sub_hdr_h + float(rows.size()) * cell + 2.0f;

    ImGui::SetCursorScreenPos(ImVec2(card_p.x + 1.0f, card_p.y + 1.0f));
    ImGui::BeginChild("##blk_mx_scroll", ImVec2(avail_w - 2.0f, card_h - 2.0f), false,
                      ImGuiWindowFlags_HorizontalScrollbar);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    int next_hov_r = -1, next_hov_c = -1;

    // Corner
    const float hdr_total_h = top_axis_h + dev_hdr_h + sub_hdr_h;
    dl->AddRectFilled(p0, ImVec2(p0.x + axis_w + lbl_w, p0.y + hdr_total_h), pal.bg_topbar);
    dl->AddRect(p0, ImVec2(p0.x + axis_w + lbl_w, p0.y + hdr_total_h), pal.border_subtle);
    ImGui::PushFont(fonts.bold, 12.2f * s * mz);
    dl->AddText(ImVec2(p0.x + 12.0f * s * mz, p0.y + 20.0f * s * mz), pal.text_primary,
                (truncate_utf8(blk->name, 16) + (midi_dom ? " · MIDI" : " · Аудіо")).c_str());
    ImGui::PopFont();
    ImGui::PushFont(fonts.regular, 10.5f * s * mz);
    dl->AddText(ImVec2(p0.x + 12.0f * s * mz, p0.y + 42.0f * s * mz), pal.text_muted,
                "Рядки: Входи ↓ · Стовпці: Виходи →");
    ImGui::PopFont();

    // Top horizontal axis
    const float cols_x0 = p0.x + axis_w + lbl_w;
    dl->AddRectFilled(ImVec2(cols_x0, p0.y), ImVec2(cols_x0 + float(cols.size()) * cell, p0.y + top_axis_h),
                      pal.bg_topbar);
    dl->AddRect(ImVec2(cols_x0, p0.y), ImVec2(cols_x0 + float(cols.size()) * cell, p0.y + top_axis_h),
                pal.border_subtle);
    ImGui::PushFont(fonts.bold, 10.5f * s * mz);
    dl->AddText(ImVec2(cols_x0 + 8.0f * s * mz, p0.y + 4.0f * s * mz), pal.text_secondary,
                "Виходи (Куди) →");
    ImGui::PopFont();

    // Output Device Group Headers (vertical text + "+" add channel button for Virtual outputs!)
    for (size_t gi = 0; gi < dst_groups.size(); ++gi) {
        const auto& dg = dst_groups[gi];
        const float gx = cols_x0 + float(dg.first_col) * cell;
        const float gw = float(dg.col_span) * cell;
        const float gy = p0.y + top_axis_h;

        dl->AddRectFilled(ImVec2(gx, gy), ImVec2(gx + gw, gy + dev_hdr_h), pal.bg_card_elevated);
        dl->AddRect(ImVec2(gx, gy), ImVec2(gx + gw, gy + dev_hdr_h), pal.border_subtle);

        ImGui::PushID(int(gi) + 5000);
        // Virtual device "+" add slot button at top of column header
        if (dg.dev->category == DeviceCategory::kVirtual) {
            const float bsz = 18.0f * s * mz;
            ImGui::SetCursorScreenPos(ImVec2(gx + (gw - bsz) * 0.5f, gy + 4.0f * s * mz));
            if (icon_button("##add_ch", IconId::kPlus, pal, s * mz, 18.0f, true, pal.accent_blue,
                            ("Додати ще один канал у «" + dg.dev->name + "»").c_str())) {
                engine.add_virtual_channel_slot(blk->id, dg.dev->id);
                st.mx_blk_dst_open[dg.dev->id] = true;
                nav.show_toast(dg.dev->name + ": " + std::to_string(dg.dev->channels + 1) + " кан.");
            }
        }

        // Clickable body of header to toggle expand/collapse
        const float top_off = (dg.dev->category == DeviceCategory::kVirtual) ? 24.0f * s * mz : 2.0f;
        ImGui::SetCursorScreenPos(ImVec2(gx, gy + top_off));
        if (ImGui::InvisibleButton("##dhdr", ImVec2(gw, dev_hdr_h - top_off))) {
            st.mx_blk_dst_open[dg.dev->id] = !dg.expanded;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

        const std::string gname =
            truncate_utf8(dg.dev->name, dg.dev->category == DeviceCategory::kVirtual ? 9 : 12);
        add_rotated_text_ccw90(dl, fonts.bold, 11.0f * s * mz,
                               ImVec2(gx + gw * 0.5f - 6.0f * s * mz, gy + dev_hdr_h - 15.0f * s * mz),
                               dg.dev->category == DeviceCategory::kVirtual ? pal.accent_amber : pal.text_primary,
                               gname.c_str());
        draw_icon(dl, dg.expanded ? IconId::kChevronDown : IconId::kChevronRight,
                  ImVec2(gx + gw * 0.5f, gy + dev_hdr_h - 7.0f * s * mz), 8.0f * s * mz, pal.text_muted, 1.3f);
        ImGui::PopID();
    }

    // Channel number sub-header row
    for (size_t ci = 0; ci < cols.size(); ++ci) {
        const float cx = cols_x0 + float(ci) * cell;
        const float sy2 = p0.y + top_axis_h + dev_hdr_h;
        const bool hl = (int(ci) == st.mx_hover_c);
        dl->AddRectFilled(ImVec2(cx, sy2), ImVec2(cx + cell, sy2 + sub_hdr_h),
                          hl ? pal.bg_row_hover : pal.bg_topbar);
        dl->AddRect(ImVec2(cx, sy2), ImVec2(cx + cell, sy2 + sub_hdr_h), pal.border_subtle);
        ImGui::PushFont(fonts.mono, 10.5f * s * mz);
        const ImVec2 ts = ImGui::CalcTextSize(cols[ci].ch_lbl.c_str());
        dl->AddText(ImVec2(cx + (cell - ts.x) * 0.5f, sy2 + (sub_hdr_h - ts.y) * 0.5f),
                    pal.text_secondary, cols[ci].ch_lbl.c_str());
        ImGui::PopFont();
    }

    // Left vertical axis rail
    const float body_y0 = p0.y + hdr_total_h;
    if (!rows.empty()) {
        dl->AddRectFilled(ImVec2(p0.x, body_y0), ImVec2(p0.x + axis_w, body_y0 + float(rows.size()) * cell),
                          pal.bg_topbar);
        dl->AddRect(ImVec2(p0.x, body_y0), ImVec2(p0.x + axis_w, body_y0 + float(rows.size()) * cell),
                    pal.border_subtle);
        const float axis_ty = std::min(body_y0 + float(rows.size()) * cell - 12.0f * s * mz,
                                       body_y0 + 160.0f * s * mz);
        add_rotated_text_ccw90(dl, fonts.bold, 10.5f * s * mz, ImVec2(p0.x + 5.0f * s * mz, axis_ty),
                               pal.text_secondary, "Входи (Звідки) ↓");
    }

    // Rows & Crosspoint cells
    for (size_t ri = 0; ri < rows.size(); ++ri) {
        const auto& row = rows[ri];
        const float ry = body_y0 + float(ri) * cell;
        const bool is_hl_r = (int(ri) == st.mx_hover_r);

        const ImVec2 lp{p0.x + axis_w, ry};
        dl->AddRectFilled(lp, ImVec2(lp.x + lbl_w, ry + cell),
                          row.is_group ? pal.bg_card_elevated : (is_hl_r ? pal.bg_row_hover : pal.bg_card));
        dl->AddRect(lp, ImVec2(lp.x + lbl_w, ry + cell), pal.border_subtle);

        ImGui::PushID(int(ri) + 20000);
        if (row.is_group) {
            ImGui::SetCursorScreenPos(lp);
            if (ImGui::InvisibleButton("##sgrp", ImVec2(lbl_w, cell))) {
                st.mx_blk_src_open[blk->id + ":" + row.dev->id] = !row.expanded;
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            draw_icon(dl, row.expanded ? IconId::kChevronDown : IconId::kChevronRight,
                      ImVec2(lp.x + 12.0f * s * mz, ry + cell * 0.5f), 8.5f * s * mz, pal.text_muted, 1.3f);
            ImGui::PushFont(fonts.bold, 11.5f * s * mz);
            dl->AddText(ImVec2(lp.x + 24.0f * s * mz, ry + (cell - 13.0f * s * mz) * 0.5f),
                        pal.text_primary, truncate_utf8(row.title, 17).c_str());
            ImGui::PopFont();
            ImGui::PushFont(fonts.regular, 9.8f * s * mz);
            const std::string sb = truncate_utf8(row.sub, 14);
            const ImVec2 ss = ImGui::CalcTextSize(sb.c_str());
            dl->AddText(ImVec2(lp.x + lbl_w - ss.x - 6.0f * s * mz, ry + (cell - ss.y) * 0.5f),
                        pal.text_muted, sb.c_str());
            ImGui::PopFont();
        } else {
            ImGui::PushFont(fonts.mono, 10.8f * s * mz);
            dl->AddText(ImVec2(lp.x + 18.0f * s * mz, ry + (cell - 12.0f * s * mz) * 0.5f),
                        pal.text_primary, row.title.c_str());
            ImGui::PopFont();
            ImGui::PushFont(fonts.regular, 10.2f * s * mz);
            const std::string sb = truncate_utf8(row.sub, 15);
            const ImVec2 ss = ImGui::CalcTextSize(sb.c_str());
            dl->AddText(ImVec2(lp.x + lbl_w - ss.x - 8.0f * s * mz, ry + (cell - ss.y) * 0.5f),
                        pal.text_muted, sb.c_str());
            ImGui::PopFont();
        }

        for (size_t ci = 0; ci < cols.size(); ++ci) {
            const auto& dc = cols[ci];
            const float cx = cols_x0 + float(ci) * cell;
            const ImVec2 cc{cx + cell * 0.5f, ry + cell * 0.5f};

            if (row.is_group) {
                // Summary count for this source device -> dst column
                int cnt = 0;
                const std::string pref = row.src_route_id + ":";
                for (const auto& [k, _] : dc.dev->channel_routes) {
                    if (k.rfind(pref, 0) != 0) continue;
                    if (dc.summary) {
                        ++cnt;
                    } else {
                        const std::string suf0 = ">" + std::to_string(dc.ch);
                        const std::string suf1 = ">" + std::to_string(dc.ch + 1);
                        if (k.size() >= suf0.size() && k.compare(k.size() - suf0.size(), suf0.size(), suf0) == 0) ++cnt;
                        else if (dc.pair && k.size() >= suf1.size() &&
                                 k.compare(k.size() - suf1.size(), suf1.size(), suf1) == 0)
                            ++cnt;
                    }
                }
                dl->AddRectFilled(ImVec2(cx, ry), ImVec2(cx + cell, ry + cell), pal.bg_card_elevated);
                dl->AddRect(ImVec2(cx, ry), ImVec2(cx + cell, ry + cell), pal.border_subtle);
                if (cnt > 0) {
                    dl->AddCircleFilled(cc, 9.0f * s * mz, pal.accent_blue_bg, 14);
                    char cb[12];
                    std::snprintf(cb, sizeof(cb), "%d", cnt);
                    ImGui::PushFont(fonts.mono, 10.0f * s * mz);
                    const ImVec2 ts = ImGui::CalcTextSize(cb);
                    dl->AddText(ImVec2(cc.x - ts.x * 0.5f, cc.y - ts.y * 0.5f), pal.accent_blue, cb);
                    ImGui::PopFont();
                }
                continue;
            }

            const bool blocked = cfg.feedback_loop_guard && (row.src_route_id == dc.dev->id);
            const bool hl = (int(ri) == st.mx_hover_r || int(ci) == st.mx_hover_c);

            ImGui::SetCursorScreenPos(ImVec2(cx, ry));
            ImGui::PushID(int(ci));
            const bool lclk = !blocked && ImGui::InvisibleButton("##bc", ImVec2(cell, cell));
            const bool hov = ImGui::IsItemHovered();
            const bool rclk = !blocked && !dc.summary && hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
            if (hov) {
                next_hov_r = int(ri);
                next_hov_c = int(ci);
                if (!blocked) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }

            dl->AddRectFilled(ImVec2(cx, ry), ImVec2(cx + cell, ry + cell),
                              blocked ? pal.bg_canvas : (hl ? pal.bg_row_hover : pal.bg_card));
            dl->AddRect(ImVec2(cx, ry), ImVec2(cx + cell, ry + cell), pal.border_subtle);

            if (blocked) {
                dl->AddLine(ImVec2(cx + 6, ry + cell - 6), ImVec2(cx + cell - 6, ry + 6),
                            pal.border_subtle, 1.0f);
                studio_tooltip("Заблоковано захистом від зворотної петлі (Feedback Loop Guard)", pal, s);
            } else if (dc.summary) {
                int cnt = 0;
                const std::string pref = row.src_route_id + ":" + std::to_string(row.ch) + ">";
                for (const auto& [k, _] : dc.dev->channel_routes) {
                    if (k.rfind(pref, 0) == 0) ++cnt;
                }
                if (cnt > 0) {
                    dl->AddCircleFilled(cc, 8.5f * s * mz, pal.accent_blue_bg, 14);
                    char cb[12];
                    std::snprintf(cb, sizeof(cb), "%d", cnt);
                    ImGui::PushFont(fonts.mono, 10.0f * s * mz);
                    const ImVec2 ts = ImGui::CalcTextSize(cb);
                    dl->AddText(ImVec2(cc.x - ts.x * 0.5f, cc.y - ts.y * 0.5f), pal.accent_blue, cb);
                    ImGui::PopFont();
                } else {
                    dl->AddCircleFilled(cc, 2.0f * s * mz, pal.border_strong, 8);
                }
                if (lclk) st.mx_blk_dst_open[dc.dev->id] = true;
            } else {
                const std::string k0 = row.src_route_id + ":" + std::to_string(row.ch) + ">" + std::to_string(dc.ch);
                const auto it = dc.dev->channel_routes.find(k0);
                const bool active = (it != dc.dev->channel_routes.end());
                const bool muted = active && it->second.mute;
                if (active) {
                    const ImU32 fill = muted ? pal.accent_red : (midi_dom ? pal.accent_purple : pal.accent_blue);
                    dl->AddRectFilled(ImVec2(cx + 3, ry + 3), ImVec2(cx + cell - 3, ry + cell - 3), fill,
                                      5.0f * s * mz);
                    if (muted) {
                        ImGui::PushFont(fonts.bold, 11.0f * s * mz);
                        const ImVec2 ms = ImGui::CalcTextSize("M");
                        dl->AddText(ImVec2(cc.x - ms.x * 0.5f, cc.y - ms.y * 0.5f), IM_COL32(255, 255, 255, 255), "M");
                        ImGui::PopFont();
                    } else {
                        draw_icon(dl, IconId::kCheck, cc, 12.5f * s * mz, IM_COL32(255, 255, 255, 255), 2.0f);
                    }
                } else {
                    dl->AddCircleFilled(cc, 2.0f * s * mz, pal.border_strong, 8);
                }
                const bool do_pair = (row.pair && dc.pair);
                if (lclk) {
                    if (active) {
                        engine.remove_device_channel_route(blk->id, dc.dev->id, row.src_route_id, row.ch, dc.ch);
                        if (do_pair) {
                            engine.remove_device_channel_route(blk->id, dc.dev->id, row.src_route_id,
                                                               row.ch + 1, dc.ch + 1);
                        }
                    } else {
                        std::string err;
                        if (!engine.set_device_channel_route(blk->id, dc.dev->id, row.src_route_id, row.ch,
                                                             dc.ch, prefs.matrix_gain_db, false, &err) &&
                            !err.empty()) {
                            nav.show_toast(err, true);
                        } else if (do_pair) {
                            engine.set_device_channel_route(blk->id, dc.dev->id, row.src_route_id,
                                                            row.ch + 1, dc.ch + 1, prefs.matrix_gain_db,
                                                            false);
                        }
                    }
                } else if (rclk && active) {
                    engine.toggle_device_channel_route_mute(blk->id, dc.dev->id, row.src_route_id, row.ch, dc.ch);
                    if (do_pair) {
                        engine.toggle_device_channel_route_mute(blk->id, dc.dev->id, row.src_route_id,
                                                                row.ch + 1, dc.ch + 1);
                    }
                }
            }

            ImGui::PopID();
        }
        ImGui::PopID();
    }

    st.mx_hover_r = next_hov_r;
    st.mx_hover_c = next_hov_c;

    ImGui::SetCursorScreenPos(p0);
    ImGui::Dummy(ImVec2(table_w, table_h));
    ImGui::EndChild();
}

}  // namespace

void render_routing_view(AudioServerEngine& engine, UiNavigationState& nav, ModalRequests& modals,
                         const StudioPalette& pal, const StudioFonts& fonts, float s) {
    auto& st = rstate();
    UiPreferences prefs = engine.ui_prefs();
    const auto hosts = engine.hosts();
    const auto routes = engine.routes();
    const auto cfg = engine.settings();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float avail_h = ImGui::GetContentRegionAvail().y;

    // ---- Top Toolbar ----
    const float bar_h = 48.0f * s;
    const ImVec2 bar_pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(bar_pos, ImVec2(bar_pos.x + avail_w, bar_pos.y + bar_h), pal.bg_topbar);
    dl->AddLine(ImVec2(bar_pos.x, bar_pos.y + bar_h), ImVec2(bar_pos.x + avail_w, bar_pos.y + bar_h),
                pal.border_subtle, 1.0f);

    const float ty = bar_pos.y + (bar_h - 30.0f * s) * 0.5f;
    ImGui::SetCursorScreenPos(ImVec2(bar_pos.x + 14.0f * s, ty));
    static const char* kViewLbls[2] = {"Карта", "Матриця"};
    static const IconId kViewIcons[2] = {IconId::kNodeGraph, IconId::kMatrixGrid};
    segmented_control("##rt_view", kViewLbls, 2, &nav.routing_view_mode, pal, s, kViewIcons, 30.0f);

    ImGui::SameLine(0, 8.0f * s);
    static const char* kMediaLbls[2] = {"Аудіо", "MIDI"};
    segmented_control("##rt_media", kMediaLbls, 2, &nav.routing_media_mode, pal, s, nullptr, 30.0f);

    if (nav.routing_view_mode == 0) {
        ImGui::SameLine(0, 8.0f * s);
        if (studio_button("##rt_add_hub", "+ NVA Hub", pal, s, IconId::kNone, false, false, 30.0f)) {
            modals.open_add_hub = true;
            modals.edit_hub_id.clear();
        }
    } else {
        ImGui::SameLine(0, 8.0f * s);
        static const char* kMxModes[2] = {"Мережа", "Усередині блоку"};
        if (segmented_control("##mx_mode", kMxModes, 2, &prefs.matrix_mode, pal, s, nullptr, 30.0f)) {
            engine.set_ui_prefs(prefs);
        }
        if (prefs.matrix_mode == 0) {
            ImGui::SameLine(0, 8.0f * s);
            if (studio_button("##mx_add_hub", "+ NVA Hub", pal, s, IconId::kNone, false, false, 30.0f)) {
                modals.open_add_hub = true;
                modals.edit_hub_id.clear();
            }
        } else {
            // Inside Block Matrix toolbar controls
            ImGui::SameLine(0, 8.0f * s);
            std::string cur_blk_name = hosts.empty() ? "—" : hosts[0].name;
            for (const auto& h : hosts) {
                if (h.id == prefs.matrix_block_id) cur_blk_name = h.name;
            }
            ImGui::SetNextItemWidth(164.0f * s);
            if (ImGui::BeginCombo("##mx_blk_sel", cur_blk_name.c_str())) {
                ImGui::TextDisabled("Комп'ютери та телефони");
                for (const auto& h : hosts) {
                    if (h.is_nva_hub) continue;
                    if (ImGui::Selectable(h.name.c_str(), h.id == prefs.matrix_block_id)) {
                        prefs.matrix_block_id = h.id;
                        engine.set_ui_prefs(prefs);
                    }
                }
                ImGui::Separator();
                ImGui::TextDisabled("Віртуальні хаби (NVA Hub)");
                for (const auto& h : hosts) {
                    if (!h.is_nva_hub) continue;
                    if (ImGui::Selectable(h.name.c_str(), h.id == prefs.matrix_block_id)) {
                        prefs.matrix_block_id = h.id;
                        engine.set_ui_prefs(prefs);
                    }
                }
                ImGui::EndCombo();
            }

            if (nav.routing_media_mode == 0) {
                ImGui::SameLine(0, 6.0f * s);
                static const char* kPairs[2] = {"Моно", "Стерео"};
                int sp_i = prefs.stereo_pairs ? 1 : 0;
                if (segmented_control("##mx_pair", kPairs, 2, &sp_i, pal, s, nullptr, 30.0f)) {
                    prefs.stereo_pairs = (sp_i == 1);
                    engine.set_ui_prefs(prefs);
                }
                if (!nav.bp_lt_1160) {
                    ImGui::SameLine(0, 8.0f * s);
                    ImGui::SetNextItemWidth(104.0f * s);
                    if (ImGui::SliderFloat("##mx_gain", &prefs.matrix_gain_db, -24.0f, 6.0f, "%+.1f дБ")) {
                        engine.set_ui_prefs(prefs);
                    }
                    studio_tooltip("Рівень гучності для нових точок комутації", pal, s);
                }
            } else {
                ImGui::SameLine(0, 6.0f * s);
                static const char* kMidiFlt[5] = {"Усі кан.", "Канал 1", "Канал 2", "Канал 10", "Канал 16"};
                static const int kMidiVals[5] = {0, 1, 2, 10, 16};
                int mf_i = 0;
                for (int i = 0; i < 5; ++i) {
                    if (kMidiVals[i] == prefs.midi_filter) mf_i = i;
                }
                ImGui::SetNextItemWidth(96.0f * s);
                if (ImGui::Combo("##mx_mflt", &mf_i, kMidiFlt, 5)) {
                    prefs.midi_filter = kMidiVals[mf_i];
                    engine.set_ui_prefs(prefs);
                }
            }

            if (!nav.bp_lt_920) {
                ImGui::SameLine(0, 6.0f * s);
                if (studio_button("##mx_add_c", "+ Комб.", pal, s, IconId::kNone, false, false, 30.0f)) {
                    modals.open_combined = true;
                    modals.combined_host_id = prefs.matrix_block_id;
                    modals.combined_edit_device_id.clear();
                }
                ImGui::SameLine(0, 4.0f * s);
                if (studio_button("##mx_add_v", "+ Вірт.", pal, s, IconId::kNone, true, false, 30.0f)) {
                    modals.open_virtual = true;
                    modals.virtual_host_id = prefs.matrix_block_id;
                    modals.virtual_edit_device_id.clear();
                }
            }
        }
    }

    // Right: "≡ Сценарії ▾" dropdown menu
    const float sc_w = 118.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(bar_pos.x + avail_w - sc_w - 14.0f * s, ty));
    if (studio_button("##scenes_btn", "Сценарії ▾", pal, s, IconId::kMenuLines, false, false, 30.0f,
                      118.0f, false, "Схеми комутації: запуск, додавання, перейменування та видалення")) {
        ImGui::OpenPopup("##scenes_popup");
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * s, 10.0f * s));
    if (ImGui::BeginPopup("##scenes_popup")) {
        const auto scenes = engine.scenes();
        ImGui::PushFont(fonts.bold, 11.5f * s);
        ImGui::TextDisabled("Сценарії комутації");
        ImGui::PopFont();
        for (const auto& sc : scenes) {
            ImGui::PushID(sc.id.c_str());
            if (studio_button("##sc_apply", sc.name.c_str(), pal, s,
                              icon_from_key(sc.icon, IconId::kRoutingTab), false, false, 26.0f, 200.0f)) {
                engine.load_scene(sc.id);
                nav.routing_media_mode = sc.midi_domain ? 1 : 0;
                nav.show_toast("Застосовано сценарій: " + sc.name);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine(0, 4.0f * s);
            if (icon_button("##sc_ed", IconId::kEditPencil, pal, s, 26.0f, false, pal.text_muted,
                            "Перейменувати / іконка")) {
                modals.open_rename_scene = true;
                modals.rename_scene_id = sc.id;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine(0, 2.0f * s);
            if (icon_button("##sc_del", IconId::kTrash, pal, s, 26.0f, false, pal.accent_red,
                            "Видалити сценарій")) {
                engine.remove_scene(sc.id);
                nav.show_toast("Сценарій видалено");
            }
            ImGui::PopID();
        }
        ImGui::Separator();
        ImGui::PushFont(fonts.bold, 11.5f * s);
        ImGui::TextDisabled("Вбудовані пресети CrossLink Matrix (64×64)");
        ImGui::PopFont();
        if (ImGui::MenuItem("Mac/Net → DAW (64ch) + Навушники")) {
            engine.apply_builtin_matrix_preset(0);
            nav.show_toast("Застосовано пресет: DAW 64ch + Монітор");
        }
        if (ImGui::MenuItem("Full-Duplex 64×64 (DAW ↔ Net) + Монітор")) {
            engine.apply_builtin_matrix_preset(1);
            nav.show_toast("Застосовано пресет: Full-Duplex 64×64");
        }
        if (ImGui::MenuItem("1:1 Прямий патч")) {
            engine.apply_builtin_matrix_preset(2);
            nav.show_toast("Застосовано пресет: 1:1 Прямий патч");
        }
        ImGui::Separator();
        if (ImGui::MenuItem("+ Зберегти поточний як сценарій…")) {
            modals.open_save_scene = true;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(pal.accent_red));
        if (ImGui::MenuItem("Очистити всю комутацію…")) {
            modals.open_clear_routes = true;
        }
        ImGui::PopStyleColor();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();

    ImGui::SetCursorScreenPos(ImVec2(bar_pos.x, bar_pos.y + bar_h));

    // =========================================================================
    // MODE 2: MATRIX PANEL
    // =========================================================================
    if (nav.routing_view_mode == 1) {
        const float pad = 16.0f * s;
        const float foot_h = 38.0f * s;
        const float body_h = std::max(180.0f * s, avail_h - bar_h - foot_h - pad * 1.5f);
        const float mz = std::clamp(prefs.matrix_zoom, 0.7f, 1.5f);

        // Ctrl/Cmd + Wheel zoom on Matrix
        if (ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper) {
            const float w = ImGui::GetIO().MouseWheel;
            if (std::fabs(w) > 0.01f) {
                prefs.matrix_zoom = std::clamp(prefs.matrix_zoom + w * 0.1f, 0.7f, 1.5f);
                engine.set_ui_prefs(prefs);
            }
        }

        ImGui::SetCursorScreenPos(ImVec2(bar_pos.x + pad, bar_pos.y + bar_h + pad * 0.75f));
        if (prefs.matrix_mode == 0) {
            render_network_matrix(engine, nav, pal, fonts, s, mz, avail_w - pad * 2.0f, body_h);
        } else {
            render_block_matrix(engine, nav, modals, prefs, pal, fonts, s, mz, avail_w - pad * 2.0f, body_h);
        }

        // Matrix Footer (Help + Stats + Matrix Zoom)
        const float fy = bar_pos.y + avail_h - foot_h;
        dl->AddLine(ImVec2(bar_pos.x, fy), ImVec2(bar_pos.x + avail_w, fy), pal.border_subtle, 1.0f);
        if (!nav.bp_lt_680) {
            ImGui::PushFont(fonts.regular, 11.5f * s);
            dl->AddText(ImVec2(bar_pos.x + pad, fy + (foot_h - 13.0f * s) * 0.5f), pal.text_muted,
                        "Клік — з'єднати · Правий клік — заглушити · Клік по ▸ відкриває канали");
            ImGui::PopFont();
        }
        // Matrix Zoom pill on right
        const float zpw = 88.0f * s;
        const float zpx = bar_pos.x + avail_w - pad - zpw;
        const float zpy = fy + (foot_h - 24.0f * s) * 0.5f;
        ImGui::SetCursorScreenPos(ImVec2(zpx, zpy));
        if (ghost_button("##mz_m", "−", pal, s, pal.text_secondary, 24.0f)) {
            prefs.matrix_zoom = std::clamp(prefs.matrix_zoom - 0.1f, 0.7f, 1.5f);
            engine.set_ui_prefs(prefs);
        }
        ImGui::SameLine(0, 2.0f * s);
        char mzbuf[16];
        std::snprintf(mzbuf, sizeof(mzbuf), "%.0f%%", prefs.matrix_zoom * 100.0f);
        if (ghost_button("##mz_r", mzbuf, pal, s, pal.text_primary, 24.0f, "Скинути 100%")) {
            prefs.matrix_zoom = 1.0f;
            engine.set_ui_prefs(prefs);
        }
        ImGui::SameLine(0, 2.0f * s);
        if (ghost_button("##mz_p", "+", pal, s, pal.text_secondary, 24.0f)) {
            prefs.matrix_zoom = std::clamp(prefs.matrix_zoom + 0.1f, 0.7f, 1.5f);
            engine.set_ui_prefs(prefs);
        }
        return;
    }

    // =========================================================================
    // MODE 1: INTERACTIVE MAP CANVAS (Physics + Zero-Crossing Router + Inspector)
    // =========================================================================
    const float canvas_h = std::max(260.0f * s, avail_h - bar_h);
    ImGui::BeginChild("##routing_canvas", ImVec2(avail_w, canvas_h), false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const ImVec2 c0 = ImGui::GetCursorScreenPos();
    const ImVec2 c1{c0.x + avail_w, c0.y + canvas_h};
    ImDrawList* cdl = ImGui::GetWindowDrawList();
    cdl->AddRectFilled(c0, c1, pal.bg_canvas);

    const float z = std::clamp(prefs.canvas_zoom, 0.5f, 1.6f);
    const float sz = s * z;
    const float grid_step = 20.0f * sz;
    const float off_x = std::fmod(prefs.canvas_pan_x * sz, grid_step);
    const float off_y = std::fmod(prefs.canvas_pan_y * sz, grid_step);
    for (float gx = c0.x + off_x; gx < c1.x; gx += grid_step) {
        for (float gy = c0.y + off_y; gy < c1.y; gy += grid_step) {
            cdl->AddCircleFilled(ImVec2(gx, gy), 1.15f, pal.canvas_dot, 4);
        }
    }

    const bool filter_midi = (nav.routing_media_mode == 1);
    const ImVec2 mp = ImGui::GetIO().MousePos;

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        st.armed_port = {};
        st.dragging_wire = false;
        st.selected_route_id.clear();
        st.focused_block_id.clear();
    }

    auto world_to_screen = [&](float wx, float wy) -> ImVec2 {
        return ImVec2(c0.x + (wx + prefs.canvas_pan_x) * sz, c0.y + (wy + prefs.canvas_pan_y) * sz);
    };

    // Pin maps (LEFT and RIGHT pins for every block header, own device, and received device!)
    std::map<std::string, ImVec2> blk_left_pin, blk_right_pin;
    std::map<std::string, ImVec2> dev_left_pin, dev_right_pin;
    std::vector<NodeBox> node_boxes;
    std::vector<PortRef> target_block_ports;
    std::vector<std::pair<ImVec4, std::string>> device_row_rects;  // to detect forbidden Device->Device drops

    cdl->ChannelsSplit(4);  // 0=cables, 1=card bg, 2=card fg, 3=snap guides + drag wire + inspector + HUD

    const float node_w = 278.0f * sz;
    const float pad_n = 14.0f * sz;

    // Gentle non-overlapping layout guard when map_snap is enabled and user is not dragging
    auto hosts_draw = hosts;
    if (prefs.map_snap && !st.dragging_node && hosts_draw.size() > 1) {
        auto calc_world_h = [&](const HostNode& h) -> float {
            float bh = 10.0f;
            int rx_cnt = 0;
            for (const auto& d : h.devices) {
                if (d.is_midi != filter_midi) continue;
                if (d.category == DeviceCategory::kReceived) {
                    ++rx_cnt;
                    continue;
                }
                bh += 28.0f;
                if (st.map_dev_ch_open[h.id + ":" + d.id]) {
                    const int nch = std::min(d.channels, 8);
                    bh += 24.0f + float((nch + 1) / 2) * 20.0f;
                    if (!h.is_local && !h.is_nva_hub && !d.is_midi && d.can_resample) bh += 26.0f;
                }
            }
            if (rx_cnt > 0) {
                bh += 24.0f;
                if (h.received_expanded) bh += float(rx_cnt) * 28.0f;
            }
            return 44.0f + std::max(bh, 24.0f) + 40.0f;
        };

        std::vector<float> wh(hosts_draw.size());
        for (size_t i = 0; i < hosts_draw.size(); ++i) wh[i] = calc_world_h(hosts_draw[i]);
        constexpr float kW = 278.0f;
        constexpr float kGap = 24.0f;
        bool moved_any = false;
        for (int pass = 0; pass < 6; ++pass) {
            bool changed = false;
            for (size_t i = 0; i < hosts_draw.size(); ++i) {
                for (size_t j = i + 1; j < hosts_draw.size(); ++j) {
                    auto& a = hosts_draw[i];
                    auto& b = hosts_draw[j];
                    const float ox =
                        std::min(a.canvas_x + kW + kGap, b.canvas_x + kW + kGap) - std::max(a.canvas_x, b.canvas_x);
                    const float oy =
                        std::min(a.canvas_y + wh[i] + kGap, b.canvas_y + wh[j] + kGap) - std::max(a.canvas_y, b.canvas_y);
                    if (ox > 0.0f && oy > 0.0f) {
                        if (oy <= ox) {
                            if (b.canvas_y >= a.canvas_y) b.canvas_y = a.canvas_y + wh[i] + kGap;
                            else a.canvas_y = b.canvas_y + wh[j] + kGap;
                        } else {
                            if (b.canvas_x >= a.canvas_x) b.canvas_x = a.canvas_x + kW + kGap;
                            else a.canvas_x = b.canvas_x + kW + kGap;
                        }
                        changed = true;
                        moved_any = true;
                    }
                }
            }
            if (!changed) break;
        }
        if (moved_any) {
            for (const auto& hd : hosts_draw) {
                engine.set_host_canvas_pos(hd.id, hd.canvas_x, hd.canvas_y);
            }
        }
    }

    // Pass 1: Measure & render all node cards
    for (const auto& h : hosts_draw) {
        ImGui::PushID(h.id.c_str());
        const ImVec2 np = world_to_screen(h.canvas_x, h.canvas_y);
        const float hdr_h = 44.0f * sz;
        const float row_h = 28.0f * sz;
        const float foot_h = 40.0f * sz;

        std::vector<const DeviceItem*> own_devs, rx_devs;
        for (const auto& d : h.devices) {
            if (d.is_midi != filter_midi) continue;
            if (d.category == DeviceCategory::kReceived) rx_devs.push_back(&d);
            else own_devs.push_back(&d);
        }

        // Compute card height including any expanded device channel previews
        float body_h = 10.0f * sz;
        for (const auto* d : own_devs) {
            body_h += row_h;
            if (st.map_dev_ch_open[h.id + ":" + d->id]) {
                const int nch = std::min(d->channels, 8);
                body_h += (24.0f + float((nch + 1) / 2) * 20.0f) * sz;
                if (!h.is_local && !h.is_nva_hub && !d->is_midi && d->can_resample) body_h += 26.0f * sz;
            }
        }
        if (!rx_devs.empty()) {
            body_h += 24.0f * sz;
            if (h.received_expanded) body_h += float(rx_devs.size()) * row_h;
        }
        const float total_h = hdr_h + std::max(body_h, 24.0f * sz) + foot_h;
        node_boxes.push_back({h.id, np.x, np.y, np.x + node_w, np.y + total_h});

        const bool is_focused = (st.focused_block_id == h.id);
        const bool dim_card = (!st.focused_block_id.empty() && !is_focused);

        // Card Background (Channel 1)
        cdl->ChannelsSetCurrent(1);
        cdl->AddRectFilled(np, ImVec2(np.x + node_w, np.y + total_h), pal.bg_card, 12.0f * sz);
        const bool wire_active = st.dragging_wire || st.armed_port.valid;
        const PortRef& active_src = st.dragging_wire ? st.wire_src : st.armed_port;
        const bool can_drop_here = wire_active && active_src.host_id != h.id;
        const bool mouse_in_card = mp.x >= np.x && mp.x <= np.x + node_w && mp.y >= np.y && mp.y <= np.y + total_h;
        ImU32 brd_col = pal.border;
        float brd_w = 1.0f;
        if (can_drop_here && mouse_in_card) {
            brd_col = pal.accent_green;
            brd_w = 2.0f;
        } else if (is_focused) {
            brd_col = pal.accent_blue;
            brd_w = 1.8f;
        }
        cdl->AddRect(np, ImVec2(np.x + node_w, np.y + total_h), brd_col, 12.0f * sz, 0, brd_w);

        // Foreground (Channel 2)
        cdl->ChannelsSetCurrent(2);

        // Header drag handle + Focus toggle click
        ImGui::SetCursorScreenPos(ImVec2(np.x + 12.0f * sz, np.y + 4.0f * sz));
        ImGui::InvisibleButton("##drag_hdr", ImVec2(node_w - 66.0f * sz, hdr_h - 8.0f * sz));
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsItemActive()) {
            if (!st.dragging_node) {
                st.dragging_node = true;
                st.drag_moved = false;
                st.dragged_host_id = h.id;
                st.drag_node_start_pos = ImVec2(h.canvas_x, h.canvas_y);
                st.drag_mouse_start = mp;
            }
            if (st.dragged_host_id == h.id && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f)) {
                st.drag_moved = true;
                float raw_x = st.drag_node_start_pos.x + (mp.x - st.drag_mouse_start.x) / sz;
                float raw_y = st.drag_node_start_pos.y + (mp.y - st.drag_mouse_start.y) / sz;
                st.active_guides.clear();

                // Apply card physics & magnetic snapping when prefs.map_snap == true (LANVID_FULL_SPEC §5.2)
                if (prefs.map_snap) {
                    const float w_w = node_w / sz;
                    const float w_h = total_h / sz;
                    float best_dx = kSnapThresh + 1.0f, best_dy = kSnapThresh + 1.0f;
                    float snap_x = raw_x, snap_y = raw_y;
                    SnapGuide gx{}, gy{};
                    bool has_gx = false, has_gy = false;

                    for (const auto& oh : hosts) {
                        if (oh.id == h.id) continue;
                        const float ox = oh.canvas_x, oy = oh.canvas_y;
                        const float ow = 278.0f;
                        // Estimate other card height from node_boxes if already measured, else 180
                        float oh_h = 180.0f;
                        for (const auto& nb : node_boxes) {
                            if (nb.id == oh.id) oh_h = nb.height() / sz;
                        }
                        const float xs_cand[5] = {ox, ox + ow - w_w, ox + ow + kCardGap,
                                                  ox - w_w - kCardGap, ox + (ow - w_w) * 0.5f};
                        const float gx_line[5] = {ox, ox + ow, ox + ow + kCardGap * 0.5f,
                                                  ox - kCardGap * 0.5f, ox + ow * 0.5f};
                        for (int k = 0; k < 5; ++k) {
                            const float d = std::fabs(raw_x - xs_cand[k]);
                            if (d < best_dx) {
                                best_dx = d;
                                snap_x = xs_cand[k];
                                gx = {true, gx_line[k], std::min(raw_y, oy), std::max(raw_y + w_h, oy + oh_h)};
                                has_gx = true;
                            }
                        }
                        const float ys_cand[5] = {oy, oy + oh_h - w_h, oy + oh_h + kCardGap,
                                                  oy - w_h - kCardGap, oy + (oh_h - w_h) * 0.5f};
                        const float gy_line[5] = {oy, oy + oh_h, oy + oh_h + kCardGap * 0.5f,
                                                  oy - kCardGap * 0.5f, oy + oh_h * 0.5f};
                        for (int k = 0; k < 5; ++k) {
                            const float d = std::fabs(raw_y - ys_cand[k]);
                            if (d < best_dy) {
                                best_dy = d;
                                snap_y = ys_cand[k];
                                gy = {false, gy_line[k], std::min(raw_x, ox), std::max(raw_x + w_w, ox + ow)};
                                has_gy = true;
                            }
                        }
                    }
                    raw_x = snap_x;
                    raw_y = snap_y;
                    if (has_gx) st.active_guides.push_back(gx);
                    if (has_gy) st.active_guides.push_back(gy);

                    // Non-overlap collision push (CARD_GAP = 10px)
                    for (const auto& oh : hosts) {
                        if (oh.id == h.id) continue;
                        const float ox = oh.canvas_x, oy = oh.canvas_y, ow = 278.0f;
                        float oh_h = 180.0f;
                        for (const auto& nb : node_boxes) {
                            if (nb.id == oh.id) oh_h = nb.height() / sz;
                        }
                        if (raw_x < ox + ow + kCardGap && raw_x + w_w + kCardGap > ox &&
                            raw_y < oy + oh_h + kCardGap && raw_y + w_h + kCardGap > oy) {
                            const float pen_l = (raw_x + w_w + kCardGap) - ox;
                            const float pen_r = (ox + ow + kCardGap) - raw_x;
                            const float pen_t = (raw_y + w_h + kCardGap) - oy;
                            const float pen_b = (oy + oh_h + kCardGap) - raw_y;
                            const float m = std::min({pen_l, pen_r, pen_t, pen_b});
                            if (m == pen_l) raw_x -= pen_l;
                            else if (m == pen_r) raw_x += pen_r;
                            else if (m == pen_t) raw_y -= pen_t;
                            else raw_y += pen_b;
                        }
                    }
                }
                engine.set_host_canvas_pos(h.id, std::max(8.0f, raw_x), std::max(8.0f, raw_y));
            }
        } else if (ImGui::IsItemDeactivated() && !st.drag_moved && st.dragged_host_id == h.id) {
            st.focused_block_id = (st.focused_block_id == h.id) ? "" : h.id;
        }

        // Bilateral Block Header Ports (Left & Right)
        const ImVec2 lp_pin{np.x, np.y + hdr_h * 0.5f};
        const ImVec2 rp_pin{np.x + node_w, np.y + hdr_h * 0.5f};
        blk_left_pin[h.id] = lp_pin;
        blk_right_pin[h.id] = rp_pin;
        target_block_ports.push_back({true, h.id, "", filter_midi, true, lp_pin});
        target_block_ports.push_back({true, h.id, "", filter_midi, false, rp_pin});

        auto draw_block_port = [&](const char* pid, ImVec2 pos, bool is_left) {
            ImGui::SetCursorScreenPos(ImVec2(pos.x - 10.0f * sz, pos.y - 10.0f * sz));
            const bool clicked = ImGui::InvisibleButton(pid, ImVec2(20.0f * sz, 20.0f * sz));
            const bool hov = ImGui::IsItemHovered();
            if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

            const bool is_armed = st.armed_port.valid && st.armed_port.host_id == h.id &&
                                  st.armed_port.device_id.empty() && st.armed_port.is_left == is_left;
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f) && !st.dragging_wire) {
                st.dragging_wire = true;
                st.armed_port = {};
                st.wire_src = {true, h.id, "", filter_midi, is_left, pos};
            } else if (clicked) {
                if (st.armed_port.valid && st.armed_port.host_id != h.id) {
                    std::string err;
                    if (st.armed_port.device_id.empty()) {
                        engine.send_host_block(st.armed_port.host_id, h.id, &err);
                    } else {
                        engine.add_route(st.armed_port.host_id, st.armed_port.device_id, h.id, "",
                                         st.armed_port.is_midi, 0, &err);
                    }
                    if (!err.empty()) nav.show_toast(err, true);
                    else nav.show_toast("З'єднання створено");
                    st.armed_port = {};
                } else if (is_armed) {
                    st.armed_port = {};
                } else {
                    st.armed_port = {true, h.id, "", filter_midi, is_left, pos};
                }
            }

            const ImU32 base_col = h.is_nva_hub ? pal.accent_amber : pal.accent_green;
            const ImU32 ring_col = (can_drop_here && hov) ? pal.accent_green
                                                          : (can_drop_here ? pal.accent_blue : base_col);
            const float rad = (is_armed || (can_drop_here && hov)) ? 7.0f * sz : 5.5f * sz;
            cdl->AddCircleFilled(pos, rad, pal.bg_canvas, 14);
            cdl->AddCircle(pos, rad, ring_col, 14, 2.0f * z);
            cdl->AddCircleFilled(pos, rad * 0.52f, ring_col, 12);
        };
        draw_block_port("##bl_pin", lp_pin, true);
        draw_block_port("##br_pin", rp_pin, false);

        // Header icon, title & active switch
        const float hcy = np.y + hdr_h * 0.5f;
        draw_icon(cdl, resolve_host_icon(h), ImVec2(np.x + 22.0f * sz, hcy), 14.5f * sz,
                  h.is_nva_hub ? pal.accent_amber : pal.text_secondary, 1.5f);
        ImGui::PushFont(fonts.bold, 13.0f * sz);
        cdl->AddText(ImVec2(np.x + 36.0f * sz, hcy - 7.5f * sz),
                     dim_card ? pal.text_muted : pal.text_primary, truncate_utf8(h.name, 20).c_str());
        ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(np.x + node_w - 48.0f * sz, hcy - 9.0f * sz));
        bool hen = h.enabled;
        if (toggle_switch("##nh_en", &hen, pal, sz * 0.9f)) {
            engine.set_host_enabled(h.id, hen);
        }

        cdl->AddLine(ImVec2(np.x + 1, np.y + hdr_h), ImVec2(np.x + node_w - 1, np.y + hdr_h),
                     pal.border_subtle, 1.0f);

        // Own Device Rows (with bilateral Left + Right ports & expandable channels + Remote SRC!)
        float ry = np.y + hdr_h + 6.0f * sz;
        for (const auto* d : own_devs) {
            ImGui::PushID(d->id.c_str());
            const float dcy = ry + row_h * 0.5f;
            device_row_rects.push_back({ImVec4(np.x + 12.0f * sz, ry, np.x + node_w - 12.0f * sz, ry + row_h),
                                        h.id});

            const std::string exp_key = h.id + ":" + d->id;
            const bool is_exp = st.map_dev_ch_open[exp_key];

            ImGui::SetCursorScreenPos(ImVec2(np.x + pad_n - 2.0f * sz, ry + 4.0f * sz));
            if (ImGui::InvisibleButton("##mdev_exp", ImVec2(18.0f * sz, row_h - 8.0f * sz))) {
                st.map_dev_ch_open[exp_key] = !is_exp;
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

            draw_icon(cdl, is_exp ? IconId::kChevronDown : IconId::kChevronRight,
                      ImVec2(np.x + pad_n + 4.0f * sz, dcy), 8.5f * sz, pal.text_muted, 1.3f);
            draw_icon(cdl, resolve_device_icon(*d), ImVec2(np.x + pad_n + 20.0f * sz, dcy), 12.0f * sz,
                      d->is_midi ? pal.accent_purple : pal.accent_blue, 1.4f);

            ImGui::PushFont(fonts.regular, 12.0f * sz);
            cdl->AddText(ImVec2(np.x + pad_n + 32.0f * sz, dcy - 6.5f * sz),
                         (d->enabled && !dim_card) ? pal.text_primary : pal.text_muted,
                         truncate_utf8(d->name, 19).c_str());

            if (d->category == DeviceCategory::kCombined || d->category == DeviceCategory::kVirtual) {
                const char* bt = (d->category == DeviceCategory::kCombined) ? "Комб." : "Вірт.";
                ImGui::SetCursorScreenPos(ImVec2(np.x + node_w - 86.0f * sz, dcy - 9.0f * sz));
                draw_badge(bt,
                           d->category == DeviceCategory::kCombined ? pal.accent_blue_bg : pal.accent_amber_bg,
                           d->category == DeviceCategory::kCombined ? pal.accent_blue : pal.accent_amber,
                           0, sz * 0.85f);
            }

            char ch_txt[16];
            std::snprintf(ch_txt, sizeof(ch_txt), "%dк", d->channels);
            const ImVec2 cs_sz = ImGui::CalcTextSize(ch_txt);
            cdl->AddText(ImVec2(np.x + node_w - 20.0f * sz - cs_sz.x, dcy - 6.5f * sz),
                         pal.text_muted, ch_txt);
            ImGui::PopFont();

            // Bilateral Device Ports (Left & Right)
            const ImVec2 dl_pin{np.x, dcy};
            const ImVec2 dr_pin{np.x + node_w, dcy};
            dev_left_pin[h.id + ":" + d->id] = dl_pin;
            dev_right_pin[h.id + ":" + d->id] = dr_pin;

            auto draw_dev_port = [&](const char* pid, ImVec2 pos, bool is_left) {
                ImGui::SetCursorScreenPos(ImVec2(pos.x - 9.0f * sz, pos.y - 9.0f * sz));
                const bool clicked = ImGui::InvisibleButton(pid, ImVec2(18.0f * sz, 18.0f * sz));
                const bool hov = ImGui::IsItemHovered();
                if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

                const bool is_armed = st.armed_port.valid && st.armed_port.device_id == d->id &&
                                      st.armed_port.is_left == is_left;
                if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f) && !st.dragging_wire) {
                    st.dragging_wire = true;
                    st.armed_port = {};
                    st.wire_src = {true, h.id, d->id, d->is_midi, is_left, pos};
                } else if (clicked) {
                    if (st.armed_port.valid && st.armed_port.host_id != h.id) {
                        nav.show_toast("Підключати пристрій напряму до іншого пристрою заборонено — оберіть порт блоку",
                                       true);
                        st.armed_port = {};
                    } else if (is_armed) {
                        st.armed_port = {};
                    } else {
                        st.armed_port = {true, h.id, d->id, d->is_midi, is_left, pos};
                    }
                }
                const ImU32 pcol = d->is_midi ? pal.accent_purple : pal.accent_blue;
                const float rad = is_armed ? 6.0f * sz : 4.6f * sz;
                cdl->AddCircleFilled(pos, rad, pal.bg_canvas, 12);
                cdl->AddCircle(pos, rad, pcol, 12, 1.8f * z);
                if (is_armed) cdl->AddCircleFilled(pos, rad * 0.5f, pcol, 10);
            };
            draw_dev_port("##dl", dl_pin, true);
            draw_dev_port("##dr", dr_pin, false);

            ry += row_h;

            // Inline expanded channel list + compact Remote SRC on Map card (LANVID_FULL_SPEC §5.2)
            if (is_exp) {
                const auto chs = engine.resolve_device_channels(h.id, d->id);
                const int nch = std::min(int(chs.size()), 8);
                const float cw = (node_w - pad_n * 2.0f - 6.0f * sz) * 0.5f;
                ImGui::PushFont(fonts.regular, 10.0f * sz);
                for (int ci = 0; ci < nch; ++ci) {
                    const float cx = np.x + pad_n + float(ci % 2) * (cw + 6.0f * sz);
                    const float cy_c = ry + float(ci / 2) * 20.0f * sz;
                    cdl->AddRectFilled(ImVec2(cx, cy_c), ImVec2(cx + cw, cy_c + 17.0f * sz), pal.bg_pill,
                                       4.0f * sz);
                    const std::string ct = std::to_string(ci + 1) + " · " + truncate_utf8(chs[size_t(ci)].label, 12);
                    cdl->AddText(ImVec2(cx + 5.0f * sz, cy_c + 2.5f * sz), pal.text_secondary, ct.c_str());
                }
                ry += float((nch + 1) / 2) * 20.0f * sz + 4.0f * sz;

                if (!h.is_local && !h.is_nva_hub && !d->is_midi && d->can_resample) {
                    cdl->AddText(ImVec2(np.x + pad_n, ry + 5.0f * sz), pal.text_muted, "Частота (SRC):");
                    ImGui::SetCursorScreenPos(ImVec2(np.x + pad_n + 86.0f * sz, ry));
                    ImGui::SetNextItemWidth(node_w - pad_n * 2.0f - 86.0f * sz);
                    const std::string cur_sr = d->remote_sample_rate == 0
                                                   ? ("Авто (" + fmt_khz_short(cfg.sample_rate) + ")")
                                                   : fmt_khz_short(d->remote_sample_rate);
                    if (ImGui::BeginCombo("##map_src", cur_sr.c_str())) {
                        if (ImGui::Selectable(("Авто (" + fmt_khz_short(cfg.sample_rate) + ")").c_str(),
                                              d->remote_sample_rate == 0)) {
                            engine.set_remote_device_sample_rate(h.id, d->id, 0);
                        }
                        for (int r : d->supported_rates) {
                            if (ImGui::Selectable(fmt_khz_short(r).c_str(), d->remote_sample_rate == r)) {
                                engine.set_remote_device_sample_rate(h.id, d->id, r);
                            }
                        }
                        ImGui::EndCombo();
                    }
                    ry += 26.0f * sz;
                }
                ImGui::PopFont();
                ry += 20.0f * sz;
            }
            ImGui::PopID();
        }

        // Collapsible "Прийняті з мережі · N" section with bilateral forwarding ports
        if (!rx_devs.empty()) {
            ry += 4.0f * sz;
            char rx_hdr[64];
            std::snprintf(rx_hdr, sizeof(rx_hdr), "Прийняті з мережі · %d", int(rx_devs.size()));
            ImGui::SetCursorScreenPos(ImVec2(np.x + pad_n, ry));
            if (ImGui::InvisibleButton("##rx_exp", ImVec2(node_w - pad_n * 2.0f, 20.0f * sz))) {
                engine.set_host_received_expanded(h.id, !h.received_expanded);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            draw_icon(cdl, h.received_expanded ? IconId::kChevronDown : IconId::kChevronRight,
                      ImVec2(np.x + pad_n + 4.0f * sz, ry + 10.0f * sz), 8.5f * sz, pal.accent_green, 1.4f);
            ImGui::PushFont(fonts.regular, 11.2f * sz);
            cdl->AddText(ImVec2(np.x + pad_n + 14.0f * sz, ry + 3.0f * sz), pal.accent_green, rx_hdr);
            ImGui::PopFont();
            ry += 22.0f * sz;

            if (h.received_expanded) {
                for (const auto* rxd : rx_devs) {
                    const float dcy = ry + row_h * 0.5f;
                    ImGui::PushFont(fonts.regular, 11.2f * sz);
                    cdl->AddText(ImVec2(np.x + pad_n + 10.0f * sz, dcy - 6.0f * sz),
                                 pal.text_secondary, truncate_utf8(rxd->name, 14).c_str());
                    const std::string tag = "← " + truncate_utf8(rxd->source_host_name, 10);
                    ImGui::SetCursorScreenPos(ImVec2(np.x + node_w - 104.0f * sz, dcy - 9.0f * sz));
                    draw_badge(tag.c_str(), pal.accent_green_bg, pal.accent_green, 0, sz * 0.78f);
                    char ch_txt[16];
                    std::snprintf(ch_txt, sizeof(ch_txt), "%dк", rxd->channels);
                    const ImVec2 cs_sz = ImGui::CalcTextSize(ch_txt);
                    cdl->AddText(ImVec2(np.x + node_w - 14.0f * sz - cs_sz.x, dcy - 6.0f * sz),
                                 pal.text_muted, ch_txt);
                    ImGui::PopFont();

                    // Bilateral forwarding ports on received devices (LANVID_FULL_SPEC §5.2)
                    const ImVec2 rl_pin{np.x, dcy}, rr_pin{np.x + node_w, dcy};
                    auto draw_rx_port = [&](const char* pid, ImVec2 pos, bool is_left) {
                        ImGui::PushID(rxd->id.c_str());
                        ImGui::SetCursorScreenPos(ImVec2(pos.x - 8.0f * sz, pos.y - 8.0f * sz));
                        ImGui::InvisibleButton(pid, ImVec2(16.0f * sz, 16.0f * sz));
                        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f) &&
                            !st.dragging_wire) {
                            st.dragging_wire = true;
                            st.wire_src = {true, h.id, rxd->source_device_id, rxd->is_midi, is_left, pos};
                        }
                        cdl->AddCircleFilled(pos, 3.8f * sz, pal.bg_canvas, 10);
                        cdl->AddCircle(pos, 3.8f * sz, pal.accent_green, 10, 1.5f * z);
                        ImGui::PopID();
                    };
                    draw_rx_port("##rxl", rl_pin, true);
                    draw_rx_port("##rxr", rr_pin, false);
                    ry += row_h;
                }
            }
        }

        // Card Footer: [+ Комб.] [+ Вірт.] [⊞ Матриця]
        const float fy = np.y + total_h - foot_h;
        cdl->AddLine(ImVec2(np.x + 1, fy), ImVec2(np.x + node_w - 1, fy), pal.border_subtle, 1.0f);
        const float fby = fy + (foot_h - 25.0f * sz) * 0.5f;
        ImGui::PushFont(fonts.regular, 11.2f * sz);
        ImGui::SetCursorScreenPos(ImVec2(np.x + pad_n, fby));
        if (ghost_button("##f_comb", "+ Комб.", pal, sz, pal.text_secondary, 25.0f)) {
            modals.open_combined = true;
            modals.combined_host_id = h.id;
            modals.combined_edit_device_id.clear();
        }
        ImGui::SameLine(0, 6.0f * sz);
        if (ghost_button("##f_virt", "+ Вірт.", pal, sz, pal.text_secondary, 25.0f)) {
            modals.open_virtual = true;
            modals.virtual_host_id = h.id;
            modals.virtual_edit_device_id.clear();
        }
        ImGui::SetCursorScreenPos(ImVec2(np.x + node_w - 90.0f * sz - pad_n, fby));
        if (studio_button("##f_mat", "Матриця", pal, sz, IconId::kMatrixGrid, false, false, 25.0f, 86.0f)) {
            nav.open_block_matrix(engine, h.id);
        }
        ImGui::PopFont();

        ImGui::PopID();
    }

    // =========================================================================
    // ZERO-CROSSING & ZERO-OVERLAP CANDIDATE WIRE ROUTER (Channel 0)
    // =========================================================================
    cdl->ChannelsSetCurrent(0);

    auto find_box = [&](const std::string& hid) -> const NodeBox* {
        for (const auto& b : node_boxes) {
            if (b.id == hid) return &b;
        }
        return nullptr;
    };
    auto find_host_name = [&](const std::string& hid) -> std::string {
        for (const auto& h : hosts) {
            if (h.id == hid) return h.name;
        }
        return hid;
    };
    auto find_dev_name = [&](const std::string& hid, const std::string& did) -> std::string {
        for (const auto& h : hosts) {
            if (h.id != hid) continue;
            for (const auto& d : h.devices) {
                if (d.id == did) return d.name;
            }
        }
        return did;
    };

    struct WireItem {
        const PatchRoute* r = nullptr;
        const NodeBox* sb = nullptr;
        const NodeBox* db = nullptr;
        bool src_left = false;
        bool dst_left = true;
        ImVec2 p1{}, p2{};
        float src_r = 6.0f, dst_r = 7.0f;
        std::string arr_key, dep_key;
    };
    std::vector<WireItem> wire_items;
    for (const auto& r : routes) {
        if (!r.is_block_link && r.is_midi != filter_midi) continue;
        const NodeBox* sb = find_box(r.src_host_id);
        const NodeBox* db = find_box(r.dst_host_id);
        if (!sb || !db) continue;

        bool src_left = false, dst_left = true;
        if (db->left >= sb->right + 28.0f * sz) {
            src_left = false;
            dst_left = true;
        } else if (sb->left >= db->right + 28.0f * sz) {
            src_left = true;
            dst_left = false;
        } else {
            src_left = false;
            dst_left = false;
        }

        ImVec2 p1{}, p2{};
        bool ok1 = false, ok2 = false;
        if (r.is_block_link || r.src_device_id.empty()) {
            const auto& m = src_left ? blk_left_pin : blk_right_pin;
            if (auto it = m.find(r.src_host_id); it != m.end()) {
                p1 = it->second;
                ok1 = true;
            }
        } else {
            const auto& m = src_left ? dev_left_pin : dev_right_pin;
            if (auto it = m.find(r.src_host_id + ":" + r.src_device_id); it != m.end()) {
                p1 = it->second;
                ok1 = true;
            } else {
                const auto& bm = src_left ? blk_left_pin : blk_right_pin;
                if (auto bit = bm.find(r.src_host_id); bit != bm.end()) {
                    p1 = bit->second;
                    ok1 = true;
                }
            }
        }
        {
            const auto& m = dst_left ? blk_left_pin : blk_right_pin;
            if (auto it = m.find(r.dst_host_id); it != m.end()) {
                p2 = it->second;
                ok2 = true;
            }
        }
        if (!ok1 || !ok2) continue;

        WireItem wi;
        wi.r = &r;
        wi.sb = sb;
        wi.db = db;
        wi.src_left = src_left;
        wi.dst_left = dst_left;
        wi.p1 = p1;
        wi.p2 = p2;
        wi.src_r = (r.is_block_link ? 6.5f : 5.5f) * sz;
        wi.dst_r = 6.5f * sz;
        wi.arr_key = r.dst_host_id + (dst_left ? "|L" : "|R");
        wi.dep_key = r.is_block_link ? (r.src_host_id + (src_left ? "|L" : "|R")) : "";
        wire_items.push_back(std::move(wi));
    }

    // Spread multiple wires entering/leaving the same block port (groupSpread)
    auto group_spread = [&](bool arrival, float max_r) {
        std::map<std::string, std::vector<WireItem*>> by_key;
        for (auto& wi : wire_items) {
            const std::string& k = arrival ? wi.arr_key : wi.dep_key;
            if (!k.empty()) by_key[k].push_back(&wi);
        }
        for (auto& [_, list] : by_key) {
            if (list.size() < 2) continue;
            std::sort(list.begin(), list.end(), [&](WireItem* a, WireItem* b) {
                return arrival ? (a->p1.y < b->p1.y) : (a->p2.y < b->p2.y);
            });
            const float step = std::min(6.5f * sz, (max_r * 2.0f * sz) / float(list.size() - 1));
            for (size_t i = 0; i < list.size(); ++i) {
                const float off = (float(i) - float(list.size() - 1) * 0.5f) * step;
                if (arrival) list[i]->p2.y += off;
                else list[i]->p1.y += off;
            }
        }
    };
    group_spread(true, 12.0f);
    group_spread(false, 10.0f);

    // Sort shorter wires first (deterministic order before caching signature)
    std::sort(wire_items.begin(), wire_items.end(), [](const WireItem& a, const WireItem& b) {
        return (std::fabs(a.p1.x - a.p2.x) + std::fabs(a.p1.y - a.p2.y)) <
               (std::fabs(b.p1.x - b.p2.x) + std::fabs(b.p1.y - b.p2.y));
    });

    // Build geometry signature so steady-state 60/120 FPS rendering reuses cached routed polylines
    // with ZERO candidate routing and ZERO heap allocations per frame!
    uint64_t geo_sig = 14695981039346656037ull;
    geo_sig = fnv_mix_u64(geo_sig, uint64_t(filter_midi ? 1 : 0));
    geo_sig = fnv_mix_u64(geo_sig, uint64_t(prefs.smooth_cables ? 1 : 0));
    geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(sz * 1000.0f)));
    geo_sig = fnv_mix_u64(geo_sig, uint64_t(node_boxes.size()));
    geo_sig = fnv_mix_u64(geo_sig, uint64_t(wire_items.size()));
    for (const auto& b : node_boxes) {
        geo_sig = fnv_mix_str(geo_sig, b.id);
        geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(b.left * 4.0f)));
        geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(b.top * 4.0f)));
        geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(b.right * 4.0f)));
        geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(b.bottom * 4.0f)));
    }
    for (const auto& wi : wire_items) {
        geo_sig = fnv_mix_str(geo_sig, wi.r->id);
        geo_sig = fnv_mix_u64(geo_sig, uint64_t((wi.r->is_block_link ? 1 : 0) |
                                                (wi.r->bidirectional ? 2 : 0) |
                                                (wi.src_left ? 4 : 0) | (wi.dst_left ? 8 : 0)));
        geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(wi.p1.x * 4.0f)));
        geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(wi.p1.y * 4.0f)));
        geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(wi.p2.x * 4.0f)));
        geo_sig = fnv_mix_u64(geo_sig, uint64_t(std::lrint(wi.p2.y * 4.0f)));
    }

    const float fillet_r = (prefs.smooth_cables ? 28.0f : 11.0f) * sz;

    if (!st.wire_cache.valid || st.wire_cache.signature != geo_sig) {
        st.wire_cache.wires.clear();
        st.wire_cache.wires.reserve(wire_items.size());

        // Precompute open horizontal highways only on cache miss
        float global_top = c0.y + 40.0f * sz, global_bot = c0.y + 500.0f * sz;
        if (!node_boxes.empty()) {
            global_top = node_boxes[0].top;
            global_bot = node_boxes[0].bottom;
            for (const auto& b : node_boxes) {
                global_top = std::min(global_top, b.top);
                global_bot = std::max(global_bot, b.bottom);
            }
        }
        std::vector<float> highway_ys = {
            global_top - 16.0f * sz, global_top - 28.0f * sz, global_top - 40.0f * sz,
            global_bot + 16.0f * sz, global_bot + 28.0f * sz, global_bot + 40.0f * sz,
            global_bot + 52.0f * sz};
        auto sorted_boxes = node_boxes;
        std::sort(sorted_boxes.begin(), sorted_boxes.end(),
                  [](const NodeBox& a, const NodeBox& b) { return a.top < b.top; });
        for (size_t i = 0; i + 1 < sorted_boxes.size(); ++i) {
            const float gap = sorted_boxes[i + 1].top - sorted_boxes[i].bottom;
            if (gap >= 14.0f * sz) {
                const float mid = (sorted_boxes[i].bottom + sorted_boxes[i + 1].top) * 0.5f;
                highway_ys.push_back(mid);
                if (gap >= 28.0f * sz) {
                    highway_ys.push_back(mid - 10.0f * sz);
                    highway_ys.push_back(mid + 10.0f * sz);
                }
            }
        }

        std::vector<OrthoSeg> placed_segs;
        placed_segs.reserve(wire_items.size() * 5);
        std::vector<ImVec2> best_pts_vec;
        best_pts_vec.reserve(6);

        for (const auto& wi : wire_items) {
            const PatchRoute& r = *wi.r;
            const float dir1 = wi.src_left ? -1.0f : 1.0f;
            const float dir2 = wi.dst_left ? 1.0f : -1.0f;
            const float rim_tip_x = wi.p2.x - dir2 * wi.dst_r;
            const float end_x = rim_tip_x - dir2 * 5.0f * sz;
            const float start_rim_x = wi.p1.x + dir1 * wi.src_r;
            const float begin_x =
                (r.is_block_link && r.bidirectional) ? (start_rim_x + dir1 * 5.0f * sz) : wi.p1.x;

            // Stack-allocated candidate evaluator (zero heap allocations inside inner loop!)
            ImVec2 best_pts[6] = {{begin_x, wi.p1.y}, {end_x, wi.p2.y}};
            size_t best_n_pts = 2;
            OrthoSeg best_segs[5]{};
            size_t best_n_segs = 0;
            double best_score = std::numeric_limits<double>::infinity();

            auto consider = [&](const ImVec2* pts, size_t n_pts) {
                OrthoSeg segs[5];
                const size_t n_segs = pts_to_segs_buf(pts, n_pts, segs);
                const double sc = eval_candidate_segs(segs, n_segs, placed_segs, node_boxes, r.src_host_id,
                                                      r.dst_host_id, sz);
                if (sc < best_score) {
                    best_score = sc;
                    best_n_pts = n_pts;
                    for (size_t i = 0; i < n_pts; ++i) best_pts[i] = pts[i];
                    best_n_segs = n_segs;
                    for (size_t i = 0; i < n_segs; ++i) best_segs[i] = segs[i];
                }
            };

            if (wi.src_left == wi.dst_left) {
                const float base_gut = std::max(wi.sb->right, wi.db->right) + 18.0f * sz;
                for (int k = 0; k < 10; ++k) {
                    const float xg = base_gut + float(k) * 12.0f * sz;
                    const ImVec2 c4[4] = {{begin_x, wi.p1.y}, {xg, wi.p1.y}, {xg, wi.p2.y}, {end_x, wi.p2.y}};
                    consider(c4, 4);
                }
            } else {
                const float corr_min = !wi.src_left ? wi.sb->right : wi.db->right;
                const float corr_max = !wi.src_left ? wi.db->left : wi.sb->left;
                if (std::fabs(wi.p2.y - wi.p1.y) < 3.0f * sz) {
                    const ImVec2 c2[2] = {{begin_x, wi.p1.y}, {end_x, wi.p2.y}};
                    consider(c2, 2);
                }
                if (corr_max - corr_min >= 18.0f * sz) {
                    const float mid = (corr_min + corr_max) * 0.5f;
                    auto eval_xm = [&](float xm) {
                        const ImVec2 c4[4] = {{begin_x, wi.p1.y}, {xm, wi.p1.y}, {xm, wi.p2.y}, {end_x, wi.p2.y}};
                        consider(c4, 4);
                    };
                    eval_xm(mid);
                    for (float off = 8.0f * sz; off <= (corr_max - corr_min) * 0.5f - 8.0f * sz;
                         off += 8.0f * sz) {
                        eval_xm(mid - off);
                        eval_xm(mid + off);
                    }
                }
                const float stubs[6] = {14.0f, 24.0f, 34.0f, 44.0f, 54.0f, 66.0f};
                for (float hy : highway_ys) {
                    for (float st_v : stubs) {
                        const float sx = begin_x + dir1 * st_v * sz;
                        const float ex = end_x - dir2 * st_v * sz;
                        const ImVec2 c6[6] = {{begin_x, wi.p1.y}, {sx, wi.p1.y}, {sx, hy},
                                              {ex, hy},           {ex, wi.p2.y}, {end_x, wi.p2.y}};
                        consider(c6, 6);
                    }
                }
            }

            for (size_t i = 0; i < best_n_segs; ++i) placed_segs.push_back(best_segs[i]);

            best_pts_vec.assign(best_pts, best_pts + best_n_pts);
            CachedWireDraw cwd;
            cwd.route_id = r.id;
            cwd.poly = build_rounded_polyline(best_pts_vec, fillet_r);
            const size_t mid_i = best_n_pts / 2;
            const ImVec2 la = best_pts[mid_i > 0 ? mid_i - 1 : 0];
            const ImVec2 lb = best_pts[std::min(mid_i, best_n_pts - 1)];
            cwd.mid_pt = ImVec2((la.x + lb.x) * 0.5f, (la.y + lb.y) * 0.5f);
            cwd.p1 = wi.p1;
            cwd.p2 = wi.p2;
            cwd.rim_tip_x = rim_tip_x;
            cwd.start_rim_x = start_rim_x;
            cwd.dir1 = dir1;
            cwd.dir2 = dir2;
            st.wire_cache.wires.push_back(std::move(cwd));
        }

        st.wire_cache.signature = geo_sig;
        st.wire_cache.valid = true;
    }

    std::string hit_route_id;
    float best_hit_dist = 10.0f * sz;
    for (const auto& cwd : st.wire_cache.wires) {
        const PatchRoute* rp = nullptr;
        for (const auto& r_cand : routes) {
            if (r_cand.id == cwd.route_id) {
                rp = &r_cand;
                break;
            }
        }
        if (!rp) continue;
        const PatchRoute& r = *rp;
        const auto& poly = cwd.poly;
        const float dist = polyline_hit_dist(poly, mp);
        if (dist < best_hit_dist) {
            best_hit_dist = dist;
            hit_route_id = r.id;
        }

        const bool sel = (st.selected_route_id == r.id);
        const bool hov_w = (st.hovered_route_id == r.id);
        const bool in_focus = st.focused_block_id.empty() ||
                              r.src_host_id == st.focused_block_id ||
                              r.dst_host_id == st.focused_block_id;
        const uint8_t alpha = in_focus ? (sel || hov_w ? 255 : 230) : 55;
        const ImU32 col = with_alpha(r.mute ? pal.text_muted : wire_palette_color(r.color_index), alpha);

        // Background canvas halo so crossing/nearby wires stay ultra legible
        if (poly.size() >= 2) {
            cdl->AddPolyline(poly.data(), int(poly.size()), with_alpha(pal.bg_canvas, in_focus ? 235 : 90),
                             0, 6.2f * sz);
            if (r.mute) {
                draw_dashed_polyline(cdl, poly, col, (sel ? 3.0f : 2.1f) * sz, 6.0f * sz, 5.0f * sz);
            } else {
                cdl->AddPolyline(poly.data(), int(poly.size()), col, 0,
                                 (sel || hov_w ? 3.2f : 2.2f) * sz);
            }
        }
        draw_arrow_head(cdl, ImVec2(cwd.rim_tip_x, cwd.p2.y), ImVec2(cwd.dir2, 0.0f), 8.0f * sz, 4.2f * sz, col);
        if (r.is_block_link && r.bidirectional) {
            draw_arrow_head(cdl, ImVec2(cwd.start_rim_x, cwd.p1.y), ImVec2(-cwd.dir1, 0.0f), 8.0f * sz,
                            4.2f * sz, col);
        }

        const ImVec2 mid_pt = cwd.mid_pt;

        if (r.is_block_link && r.bidirectional && in_focus) {
            cdl->AddRectFilled(ImVec2(mid_pt.x - 11.0f * sz, mid_pt.y - 9.0f * sz),
                               ImVec2(mid_pt.x + 11.0f * sz, mid_pt.y + 9.0f * sz), pal.bg_card_elevated,
                               9.0f * sz);
            cdl->AddRect(ImVec2(mid_pt.x - 11.0f * sz, mid_pt.y - 9.0f * sz),
                         ImVec2(mid_pt.x + 11.0f * sz, mid_pt.y + 9.0f * sz), col, 9.0f * sz, 0, 1.3f);
            ImGui::PushFont(fonts.bold, 11.0f * sz);
            const ImVec2 ts = ImGui::CalcTextSize("↔");
            cdl->AddText(ImVec2(mid_pt.x - ts.x * 0.5f, mid_pt.y - ts.y * 0.5f), col, "↔");
            ImGui::PopFont();
        }
        if (sel || hov_w) {
            const std::string lbl = r.mute ? "Заглушено"
                                           : (r.is_block_link ? (r.bidirectional ? "Двостороннє (↔)"
                                                                                 : "Усі пристрої блоку")
                                                              : ("→ " + find_host_name(r.dst_host_id)));
            ImGui::PushFont(fonts.regular, 11.0f * sz);
            const ImVec2 ts = ImGui::CalcTextSize(lbl.c_str());
            const float lw = ts.x + 16.0f * sz;
            const float lh = 22.0f * sz;
            const float ly = mid_pt.y + ((r.is_block_link && r.bidirectional) ? -22.0f * sz : 0.0f);
            cdl->AddRectFilled(ImVec2(mid_pt.x - lw * 0.5f, ly - lh * 0.5f),
                               ImVec2(mid_pt.x + lw * 0.5f, ly + lh * 0.5f), pal.bg_card_elevated, 11.0f * sz);
            cdl->AddRect(ImVec2(mid_pt.x - lw * 0.5f, ly - lh * 0.5f),
                         ImVec2(mid_pt.x + lw * 0.5f, ly + lh * 0.5f), col, 11.0f * sz, 0, 1.2f);
            cdl->AddText(ImVec2(mid_pt.x - ts.x * 0.5f, ly - ts.y * 0.5f), pal.text_primary, lbl.c_str());
            ImGui::PopFont();
        }
    }

    st.hovered_route_id = (!st.dragging_wire && !st.dragging_node && !ImGui::IsAnyItemHovered())
                              ? hit_route_id
                              : "";
    if (!st.hovered_route_id.empty()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    // Wire click (select -> inspector) & double-click (delete)
    if (!st.dragging_wire && !st.dragging_node && ImGui::IsWindowHovered() &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        if (!hit_route_id.empty()) {
            const double now_t = ImGui::GetTime();
            if (st.last_wire_click_id == hit_route_id && (now_t - st.last_wire_click_time) < 0.35) {
                engine.remove_route(hit_route_id);
                st.selected_route_id.clear();
                st.last_wire_click_id.clear();
                nav.show_toast("Підключення вимкнено");
            } else {
                st.selected_route_id = hit_route_id;
                st.armed_port = {};
                st.last_wire_click_id = hit_route_id;
                st.last_wire_click_time = now_t;
            }
        } else {
            st.selected_route_id.clear();
            st.armed_port = {};
            st.focused_block_id.clear();
        }
    }

    // ---- Channel 3: Snap Guides + Live Drag Wire + Docked Inspector + Bottom HUD ----
    cdl->ChannelsSetCurrent(3);

    // Magnetic snap guides (dashed blue lines while dragging card)
    if (st.dragging_node && prefs.map_snap) {
        const ImU32 gcol = with_alpha(pal.accent_blue, 170);
        for (const auto& g : st.active_guides) {
            if (g.vertical) {
                const ImVec2 p_a = world_to_screen(g.pos, g.a);
                const ImVec2 p_b = world_to_screen(g.pos, g.b);
                draw_dashed_polyline(cdl, {p_a, p_b}, gcol, 1.3f, 5.0f, 4.0f);
            } else {
                const ImVec2 p_a = world_to_screen(g.a, g.pos);
                const ImVec2 p_b = world_to_screen(g.b, g.pos);
                draw_dashed_polyline(cdl, {p_a, p_b}, gcol, 1.3f, 5.0f, 4.0f);
            }
        }
    }

    // Live drag-to-connect preview wire
    if (st.dragging_wire) {
        // Magnetic nearest target block port within 32px
        ImVec2 end_pt = mp;
        PortRef snapped_target{};
        float best_d = 32.0f * sz;
        for (const auto& tp : target_block_ports) {
            if (tp.host_id == st.wire_src.host_id) continue;
            const float d = std::hypot(tp.screen_pos.x - mp.x, tp.screen_pos.y - mp.y);
            if (d < best_d) {
                best_d = d;
                end_pt = tp.screen_pos;
                snapped_target = tp;
            }
        }
        const float dir = st.wire_src.is_left ? -1.0f : 1.0f;
        const float mx = (st.wire_src.screen_pos.x + end_pt.x) * 0.5f;
        const std::vector<ImVec2> prev_pts = {
            st.wire_src.screen_pos, {st.wire_src.screen_pos.x + dir * 24.0f * sz, st.wire_src.screen_pos.y},
            {mx, st.wire_src.screen_pos.y}, {mx, end_pt.y}, end_pt};
        const auto poly = build_rounded_polyline(prev_pts, 14.0f * sz);
        const ImU32 pcol = snapped_target.valid ? pal.accent_green : pal.accent_blue;
        cdl->AddPolyline(poly.data(), int(poly.size()), pcol, 0, 2.5f * sz);
        draw_arrow_head(cdl, end_pt, ImVec2(end_pt.x - mx, 0.0f), 8.0f * sz, 4.2f * sz, pcol);

        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            std::string dst_host;
            bool hit_forbidden_dev = false;
            if (snapped_target.valid) {
                dst_host = snapped_target.host_id;
            } else {
                // Check if dropped specifically onto another block's device row -> warn strictly!
                for (const auto& [drect, hid] : device_row_rects) {
                    if (hid != st.wire_src.host_id && mp.x >= drect.x && mp.x <= drect.z &&
                        mp.y >= drect.y && mp.y <= drect.w) {
                        hit_forbidden_dev = true;
                        break;
                    }
                }
                if (!hit_forbidden_dev) {
                    for (const auto& nb : node_boxes) {
                        if (nb.id != st.wire_src.host_id && mp.x >= nb.left && mp.x <= nb.right &&
                            mp.y >= nb.top && mp.y <= nb.bottom) {
                            dst_host = nb.id;
                            break;
                        }
                    }
                }
            }
            if (hit_forbidden_dev) {
                nav.show_toast("Підключати пристрій напряму до іншого пристрою заборонено — тягніть до шапки цільового блоку",
                               true);
            } else if (!dst_host.empty()) {
                std::string err;
                if (st.wire_src.device_id.empty()) {
                    if (!engine.send_host_block(st.wire_src.host_id, dst_host, &err) && !err.empty()) {
                        nav.show_toast(err, true);
                    } else {
                        nav.show_toast("Блоки з'єднано");
                    }
                } else {
                    const std::string rid = engine.add_route(st.wire_src.host_id, st.wire_src.device_id,
                                                             dst_host, "", st.wire_src.is_midi, 0, &err);
                    if (rid.empty() && !err.empty()) nav.show_toast(err, true);
                    else if (!rid.empty()) {
                        st.selected_route_id = rid;
                        nav.show_toast("З'єднання створено");
                    }
                }
            }
            st.dragging_wire = false;
        }
    }

    if (st.dragging_node && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        st.dragging_node = false;
        st.active_guides.clear();
        if (st.drag_moved) engine.save_state();
    }

    // Canvas pan & zoom (Ctrl+Wheel or Middle-drag / empty Left-drag)
    if (ImGui::IsWindowHovered() && !ImGui::IsAnyItemActive() && !st.dragging_wire && !st.dragging_node) {
        const float wheel = ImGui::GetIO().MouseWheel;
        if (std::fabs(wheel) > 0.01f) {
            prefs.canvas_zoom = std::clamp(prefs.canvas_zoom + wheel * 0.1f, 0.5f, 1.6f);
            engine.set_ui_prefs(prefs);
        }
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle) ||
            (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered() &&
             hit_route_id.empty())) {
            st.panning = true;
            st.pan_start = ImVec2(prefs.canvas_pan_x, prefs.canvas_pan_y);
            st.pan_mouse_start = mp;
        }
    }
    if (st.panning) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseDown(ImGuiMouseButton_Middle)) {
            prefs.canvas_pan_x = st.pan_start.x + (mp.x - st.pan_mouse_start.x) / sz;
            prefs.canvas_pan_y = st.pan_start.y + (mp.y - st.pan_mouse_start.y) / sz;
            engine.set_ui_prefs(prefs);
        } else {
            st.panning = false;
        }
    }

    // ---- Docked Wire Inspector Card (top-right inside canvas, matching #mapInspector) ----
    if (!st.selected_route_id.empty()) {
        const PatchRoute* sel_r = nullptr;
        for (const auto& r : routes) {
            if (r.id == st.selected_route_id) {
                sel_r = &r;
                break;
            }
        }
        if (!sel_r) {
            st.selected_route_id.clear();
        } else {
            const float iw = 292.0f * s;
            const float ih = (sel_r->is_block_link ? 290.0f : 232.0f) * s;
            const ImVec2 ip{c1.x - iw - 14.0f * s, c0.y + 14.0f * s};
            const ImU32 wcol = wire_palette_color(sel_r->color_index);

            cdl->AddRectFilled(ip, ImVec2(ip.x + iw, ip.y + ih), pal.bg_card_elevated, 14.0f * s);
            cdl->AddRect(ip, ImVec2(ip.x + iw, ip.y + ih), pal.border_strong, 14.0f * s, 0, 1.0f);

            float iy = ip.y + 14.0f * s;
            const float ix = ip.x + 14.0f * s;
            const float in_w = iw - 28.0f * s;

            // Header
            const std::string sname = sel_r->is_block_link
                                          ? find_host_name(sel_r->src_host_id)
                                          : find_dev_name(sel_r->src_host_id, sel_r->src_device_id);
            const std::string dname = find_host_name(sel_r->dst_host_id);
            const std::string route_hdr = truncate_utf8(sname, 13) + (sel_r->bidirectional ? " ↔ " : " → ") +
                                          truncate_utf8(dname, 13);

            cdl->AddRectFilled(ImVec2(ix, iy), ImVec2(ix + 26.0f * s, iy + 26.0f * s), with_alpha(wcol, 48),
                               7.0f * s);
            draw_icon(cdl, sel_r->is_block_link ? IconId::kLinkChain : (sel_r->is_midi ? IconId::kMidiPort : IconId::kAudioWave),
                      ImVec2(ix + 13.0f * s, iy + 13.0f * s), 13.0f * s, wcol, 1.5f);

            ImGui::PushFont(fonts.bold, 12.5f * s);
            cdl->AddText(ImVec2(ix + 34.0f * s, iy + 1.0f * s), pal.text_primary, route_hdr.c_str());
            ImGui::PopFont();
            ImGui::PushFont(fonts.regular, 10.8f * s);
            cdl->AddText(ImVec2(ix + 34.0f * s, iy + 16.0f * s), pal.text_muted,
                         sel_r->mute ? "Заглушено"
                                     : (sel_r->is_block_link ? "Усі пристрої блоку" : "Пристрій → Блок"));
            ImGui::PopFont();

            ImGui::SetCursorScreenPos(ImVec2(ip.x + iw - 34.0f * s, iy));
            if (icon_button("##insp_cls", IconId::kCloseX, pal, s, 22.0f, false, pal.text_muted)) {
                st.selected_route_id.clear();
            }
            iy += 36.0f * s;

            if (sel_r->is_block_link) {
                ImGui::PushFont(fonts.regular, 12.0f * s);
                cdl->AddText(ImVec2(ix, iy + 3.0f * s), pal.text_secondary, "Двостороннє (↔)");
                ImGui::PopFont();
                ImGui::SetCursorScreenPos(ImVec2(ip.x + iw - 14.0f * s - 36.0f * s, iy));
                bool bidi = sel_r->bidirectional;
                if (toggle_switch("##insp_bidi", &bidi, pal, s,
                                  "Коли увімкнено — обидва блоки бачать пристрої один одного")) {
                    engine.set_route_bidirectional(sel_r->id, bidi);
                    nav.show_toast(bidi ? "Увімкнено двостороннє з'єднання (↔)"
                                        : "З'єднання зроблено одностороннім");
                }
                iy += 28.0f * s;

                if (!sel_r->bidirectional) {
                    ImGui::SetCursorScreenPos(ImVec2(ix, iy));
                    if (studio_button("##insp_rev", "⇄ Змінити напрямок", pal, s, IconId::kNone, false,
                                      false, 25.0f, in_w / s)) {
                        engine.reverse_route_direction(sel_r->id);
                        nav.show_toast("Напрямок змінено");
                    }
                    iy += 32.0f * s;
                }
            }

            // Gain slider (Audio) or MIDI Channel filter (MIDI)
            if (!filter_midi) {
                float g = sel_r->gain_db;
                char gbuf[32];
                std::snprintf(gbuf, sizeof(gbuf), "%+.1f дБ", g);
                ImGui::PushFont(fonts.regular, 11.8f * s);
                cdl->AddText(ImVec2(ix, iy), pal.text_secondary, "Рівень");
                ImGui::PushFont(fonts.mono, 11.5f * s);
                const ImVec2 gs = ImGui::CalcTextSize(gbuf);
                cdl->AddText(ImVec2(ip.x + iw - 14.0f * s - gs.x, iy), pal.text_primary, gbuf);
                ImGui::PopFont();
                ImGui::PopFont();
                iy += 18.0f * s;
                ImGui::SetCursorScreenPos(ImVec2(ix, iy));
                ImGui::SetNextItemWidth(in_w);
                if (ImGui::SliderFloat("##insp_g", &g, -24.0f, 6.0f, "")) {
                    engine.update_route(sel_r->id, g, sel_r->mute, sel_r->midi_channel_filter);
                }
                iy += 28.0f * s;
            } else {
                int mch = sel_r->midi_channel_filter;
                ImGui::SetCursorScreenPos(ImVec2(ix, iy));
                ImGui::SetNextItemWidth(in_w);
                if (ImGui::SliderInt("##insp_mch", &mch, 0, 16,
                                     mch == 0 ? "MIDI: Усі канали" : "MIDI: Канал %d")) {
                    engine.update_route(sel_r->id, sel_r->gain_db, sel_r->mute, mch);
                }
                iy += 32.0f * s;
            }

            // 12-color wire palette swatches
            ImGui::PushFont(fonts.regular, 11.2f * s);
            cdl->AddText(ImVec2(ix, iy), pal.text_muted, "Колір дроту");
            ImGui::PopFont();
            iy += 18.0f * s;
            const float sw_sz = 17.5f * s;
            const float sw_gap = 4.5f * s;
            for (int ci = 0; ci < kWirePaletteCount; ++ci) {
                const float sx = ix + float(ci % 12) * (sw_sz + sw_gap);
                ImGui::SetCursorScreenPos(ImVec2(sx, iy));
                ImGui::PushID(ci + 800);
                if (ImGui::InvisibleButton("##sw", ImVec2(sw_sz, sw_sz))) {
                    engine.set_route_color(sel_r->id, ci);
                }
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                cdl->AddCircleFilled(ImVec2(sx + sw_sz * 0.5f, iy + sw_sz * 0.5f), sw_sz * 0.44f,
                                     wire_palette_color(ci), 14);
                if (sel_r->color_index == ci) {
                    cdl->AddCircle(ImVec2(sx + sw_sz * 0.5f, iy + sw_sz * 0.5f), sw_sz * 0.52f,
                                   pal.text_primary, 16, 1.8f);
                }
                ImGui::PopID();
            }
            iy += 28.0f * s;

            // Actions: [Заглушити/Увімкнути] [Канали] [Trash]
            ImGui::SetCursorScreenPos(ImVec2(ix, iy));
            if (studio_button("##insp_mute", sel_r->mute ? "Увімкнути" : "Заглушити", pal, s,
                              sel_r->mute ? IconId::kVolume : IconId::kMute, false, sel_r->mute, 26.0f)) {
                engine.update_route(sel_r->id, sel_r->gain_db, !sel_r->mute, sel_r->midi_channel_filter);
            }
            ImGui::SameLine(0, 6.0f * s);
            if (studio_button("##insp_ch", "Канали", pal, s, IconId::kMatrixGrid, false, false, 26.0f, 0.0f,
                              false, "Налаштувати канали всередині цільового блоку")) {
                nav.open_block_matrix(engine, sel_r->dst_host_id);
            }
            ImGui::SameLine(0, 6.0f * s);
            if (icon_button("##insp_del", IconId::kTrash, pal, s, 26.0f, true, pal.accent_red,
                            "Видалити зв'язок")) {
                engine.remove_route(sel_r->id);
                st.selected_route_id.clear();
                nav.show_toast("Зв'язок видалено");
            }
        }
    }

    // ---- Bottom-Left Floating Canvas HUD (.map-hint) ----
    const float hud_h = 34.0f * s;
    const float hud_x = c0.x + 14.0f * s;
    const float hud_y = c1.y - hud_h - 14.0f * s;
    const float hud_w = nav.bp_lt_920 ? (264.0f * s) : (486.0f * s);
    cdl->AddRectFilled(ImVec2(hud_x, hud_y), ImVec2(hud_x + hud_w, hud_y + hud_h), pal.bg_topbar, 10.0f * s);
    cdl->AddRect(ImVec2(hud_x, hud_y), ImVec2(hud_x + hud_w, hud_y + hud_h), pal.border, 10.0f * s, 0, 1.0f);

    float hx = hud_x + 6.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(hx, hud_y + 4.0f * s));
    if (icon_button("##autolayout", IconId::kAutoLayout, pal, s, 26.0f, false, pal.text_secondary,
                    "Авто-розкладка вузлів")) {
        engine.auto_layout_canvas();
        prefs.canvas_pan_x = 0.0f;
        prefs.canvas_pan_y = 0.0f;
        engine.set_ui_prefs(prefs);
        nav.show_toast("Авто-розкладку застосовано");
    }
    hx += 32.0f * s;

    int cable_mode = prefs.smooth_cables ? 1 : 0;
    ImGui::SetCursorScreenPos(ImVec2(hx, hud_y + 4.0f * s));
    static const char* kCableLbls[2] = {"Схема", "Плавні"};
    if (segmented_control("##cable_style", kCableLbls, 2, &cable_mode, pal, s, nullptr, 26.0f)) {
        prefs.smooth_cables = (cable_mode == 1);
        engine.set_ui_prefs(prefs);
    }
    hx += calc_segmented_width(kCableLbls, 2, s) + 8.0f * s;

    // Map Zoom: [ − 100% + ] (click % resets 100%)
    ImGui::SetCursorScreenPos(ImVec2(hx, hud_y + 5.0f * s));
    if (ghost_button("##cz_minus", "−", pal, s, pal.text_secondary, 24.0f)) {
        prefs.canvas_zoom = std::clamp(prefs.canvas_zoom - 0.1f, 0.5f, 1.6f);
        engine.set_ui_prefs(prefs);
    }
    ImGui::SameLine(0, 2.0f * s);
    char cz_buf[16];
    std::snprintf(cz_buf, sizeof(cz_buf), "%.0f%%", prefs.canvas_zoom * 100.0f);
    if (ghost_button("##cz_reset", cz_buf, pal, s, pal.text_primary, 24.0f, "Скинути 100%")) {
        prefs.canvas_zoom = 1.0f;
        engine.set_ui_prefs(prefs);
    }
    ImGui::SameLine(0, 2.0f * s);
    if (ghost_button("##cz_plus", "+", pal, s, pal.text_secondary, 24.0f)) {
        prefs.canvas_zoom = std::clamp(prefs.canvas_zoom + 0.1f, 0.5f, 1.6f);
        engine.set_ui_prefs(prefs);
    }

    if (!nav.bp_lt_920) {
        ImGui::PushFont(fonts.regular, 11.0f * s);
        cdl->AddText(ImVec2(hud_x + 272.0f * s, hud_y + 10.0f * s), pal.text_muted,
                     st.armed_port.valid ? "Клікніть по порту цільового блоку (Esc — скасувати)"
                                         : "Тягніть від джерела до цільового блоку");
        ImGui::PopFont();
    }

    cdl->ChannelsMerge();
    ImGui::EndChild();
}

}  // namespace cls::ui
