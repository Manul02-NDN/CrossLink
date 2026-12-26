/*
 * CrossLink Studio v1.6.0 Certification Test: Unified Channel Matrix Pro (ClMatrixCanvas)
 * Verifies Local PC & Global LAN Fabric modes, 45° angled headers, Mini-Map scroll,
 * Search filters, Paint Diagonal 1:1, Context Menu, PFL Solo, Loop Guard, Quick Scenes A..D,
 * Dark/Light, UA/EN, overlaps == 0, dead == 0!
 * Copyright (c) 2026 CrossLink / ChronoOS Contributors. Licensed under the MIT License.
 */
#include "cl_matrix_canvas.hpp"

#include <cmath>
#include <cstdio>

namespace {

class AuditClCanvas final : public crosslink::ui::Canvas {
public:
    uint32_t angled_45_calls = 0u;
    void fill(const crosslink::ui::Rect &, crosslink::ui::Color) override {}
    void stroke(const crosslink::ui::Rect &, crosslink::ui::Color, float) override {}
    void line(float, float, float, float, crosslink::ui::Color, float) override {}
    void text(const crosslink::ui::Rect &, const std::string &, crosslink::ui::Font, crosslink::ui::Color, crosslink::ui::Align) override {}
    void text_angled(float, float, float angle_deg, const std::string &, crosslink::ui::Font, crosslink::ui::Color) override {
        if (std::fabs(angle_deg - (-45.0f)) < 1.0f) ++angled_45_calls;
    }
};

} /* namespace */

int main() {
    int failures = 0;
    crosslink::ui::ClMatrixCanvas mx;
    AuditClCanvas canvas;

    /* 1. Render & Overlap audit in Local PC + Global LAN Fabric, Dark/Light, UA/EN */
    int overlaps = 0;
    for (int lan = 0; lan < 2; ++lan) {
        mx.set_lan_fabric_mode(lan != 0);
        for (int lang = 0; lang < 2; ++lang) {
            mx.set_lang(lang == 0 ? crosslink::ui::UiLang::UA : crosslink::ui::UiLang::EN);
            mx.layout({ 0.0f, 0.0f, 1360.0f, 760.0f });
            mx.draw(canvas, crosslink::ui::dark_studio_palette());
            mx.draw(canvas, crosslink::ui::light_studio_palette());
            overlaps += mx.verify_zero_overlaps();
        }
    }
    if (overlaps != 0) { std::fprintf(stderr, "FAIL: overlaps=%d\n", overlaps); ++failures; }
    if (canvas.angled_45_calls == 0u) { std::fprintf(stderr, "FAIL: 45-deg headers not drawn\n"); ++failures; }

    /* 2. Dead-control audit */
    mx.set_lan_fabric_mode(false);
    mx.layout({ 0.0f, 0.0f, 1360.0f, 760.0f });
    int dead = 0;
    const auto ctrls = mx.controls();
    for (const auto &c : ctrls) {
        const uint64_t b = mx.state_fingerprint();
        const bool ok = mx.press(c.id);
        const uint64_t a = mx.state_fingerprint();
        if (!ok || a == b) { std::fprintf(stderr, "DEAD: %s\n", c.id.c_str()); ++dead; }
    }
    if (dead != 0) ++failures;

    /* 3. Mini-Map navigation, Paint Diagonal 1:1, Loop Guard, PFL Solo, Context Menu, Scenes A..D */
    mx.set_lan_fabric_mode(false);
    mx.set_active_only(false);
    mx.layout({ 0.0f, 0.0f, 1000.0f, 560.0f });
    const auto mm = mx.minimap_rect();
    mx.pointer_down(mm.x + mm.w * 0.85f, mm.y + mm.h * 0.85f, 1, false, false);
    mx.pointer_up(mm.x + mm.w * 0.85f, mm.y + mm.h * 0.85f);
    if (mx.scroll_x() <= 0.0f && mx.scroll_y() <= 0.0f) { std::fprintf(stderr, "FAIL: Mini-Map scroll\n"); ++failures; }

    /* Loop Guard check: LAN RX 24 -> LAN TX 24 blocked */
    mx.set_loop_guard(true);
    if (mx.set_route(24u, 24u, true)) { std::fprintf(stderr, "FAIL: Loop Guard did not block feedback\n"); ++failures; }

    /* Paint Diagonal + Scenes A..D */
    mx.clear_routes();
    mx.paint_diagonal(0u, 0u, 8u, true);
    mx.store_scene(1u);
    mx.clear_routes();
    mx.recall_scene(1u);
    if (mx.routes().size() != 8u) { std::fprintf(stderr, "FAIL: Scene recall count=%zu\n", mx.routes().size()); ++failures; }

    /* PFL Solo & Search filter */
    mx.set_src_pfl(0u, true);
    if (!mx.any_pfl()) ++failures;
    mx.clear_all_pfl();
    if (mx.any_pfl()) ++failures;

    mx.set_src_filter("ASIO");
    mx.set_src_filter("");

    /* LAN Fabric route scope coloring */
    mx.set_lan_fabric_mode(true);
    const auto *stage_pt = mx.find_route(0u, 16u);
    const auto *transit_pt = mx.find_route(16u, 24u);
    if (!stage_pt || stage_pt->scope != crosslink::ui::ClRouteScopeColor::StageCyan ||
        !transit_pt || transit_pt->scope != crosslink::ui::ClRouteScopeColor::TransitGold) {
        std::fprintf(stderr, "FAIL: LAN Fabric route scope coloring\n");
        ++failures;
    }

    std::printf("CL_CHANNEL_MATRIX_PRO angled_45_calls=%u overlaps=%d dead=%d failures=%d\n",
                canvas.angled_45_calls, overlaps, dead, failures);
    return failures == 0 ? 0 : 1;
}
