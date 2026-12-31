/*
 * test_ui_layout_no_overlap — CrossLink Studio v1.4.0 geometry certification test:
 *   Checks all 4 tabs (Routing, Devices, Server & LAN, Transport & Meters) at:
 *     - minimum window size 1120x720 @ 100% scale
 *     - standard window size 1440x900 @ 75%, 100%, 125%, 150% scale
 *   Verifies that NO two interactive controls on the same tab overlap (overlaps == 0).
 */
#include "cl_ui.hpp"

#include <cstdio>

int main() {
    using namespace crosslink;
    using namespace crosslink::ui;

    Engine e;
    StudioUi ui(e);

    struct Case { float w, h, scale; };
    const Case cases[] = {
        { 1120.f, 720.f, 1.00f },
        { 1440.f, 900.f, 0.75f },
        { 1440.f, 900.f, 1.00f },
        { 1440.f, 900.f, 1.25f },
        { 1440.f, 900.f, 1.50f },
    };
    const char *tabs[5] = { "tab.simple", "tab.routing", "tab.devices", "tab.server", "tab.transport" };

    int overlaps = 0;
    int checked_pairs = 0;

    for (const auto &cs : cases) {
        ui.set_ui_scale(cs.scale);
        ui.layout(cs.w, cs.h);
        for (const char *t : tabs) {
            ui.press(t);
            const auto &ctrls = ui.controls();
            for (size_t i = 0; i < ctrls.size(); ++i) {
                for (size_t j = i + 1; j < ctrls.size(); ++j) {
                    ++checked_pairs;
                    if (ctrls[i].rect.overlaps(ctrls[j].rect)) {
                        ++overlaps;
                        std::printf("OVERLAP (%.0fx%.0f @ %.0f%% %s): %s (%.1f,%.1f,%.1f,%.1f) vs %s (%.1f,%.1f,%.1f,%.1f)\n",
                                    cs.w, cs.h, cs.scale * 100.f, t,
                                    ctrls[i].id.c_str(), ctrls[i].rect.x, ctrls[i].rect.y, ctrls[i].rect.w, ctrls[i].rect.h,
                                    ctrls[j].id.c_str(), ctrls[j].rect.x, ctrls[j].rect.y, ctrls[j].rect.w, ctrls[j].rect.h);
                    }
                }
            }
        }
    }

    std::printf("UI_LAYOUT_CHECK cases=%zu tabs=5 pairs_checked=%d overlaps=%d\n",
                sizeof(cases) / sizeof(cases[0]), checked_pairs, overlaps);
    std::printf("%s test_ui_layout_no_overlap failures=%d\n", overlaps == 0 ? "PASS" : "FAIL", overlaps);
    return overlaps == 0 ? 0 : 1;
}
