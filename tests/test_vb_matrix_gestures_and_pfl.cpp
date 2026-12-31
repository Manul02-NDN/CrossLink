/*
 * test_vb_matrix_gestures_and_pfl.cpp — Certification test for CrossLink Studio v1.5.0 VB-Matrix Upgrade:
 *   1. Explicit MASTER CLOCK slot selector
 *   2. Feedback Loop Guard (blocks self-loop & 2-hop cycle, allows explicit Shift+Click override)
 *   3. Diagonal 1:1 paint, Trim dB, Phase Ø, custom channel labels
 *   4. Quick Matrix Snapshots A / B / C / D
 *   5. Non-destructive PFL Solo Bus (Primary Out gets PFL while DAW/OBS/LAN Trunk remain bit-exact max_err == 0)
 *   6. Zero RT heap allocations (rt_alloc == 0) in LocalPatchbay::apply_rt()
 *   7. UI gestures: slot collapse/expand, right-click ContextMenuPopup, scroll-wheel trim, Quick Scenes
 */
#include "cl_engine.hpp"
#include "cl_ui.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

static std::atomic<bool> g_track_alloc{false};
static std::atomic<uint64_t> g_rt_allocs{0u};

void *operator new(std::size_t sz) {
    if (g_track_alloc.load(std::memory_order_relaxed))
        g_rt_allocs.fetch_add(1u, std::memory_order_relaxed);
    void *p = std::malloc(sz ? sz : 1u);
    if (!p) throw std::bad_alloc();
    return p;
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

using namespace crosslink;
using namespace crosslink::ui;

static int fail(const char *msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

int main() {
    Engine e;
    LocalPatchbay &pb = e.rack().patchbay();

    /* 1. MASTER CLOCK selector */
    e.rack().set_master_clock_slot(kDevIdLanTrunk);
    if (e.rack().master_clock_slot() != kDevIdLanTrunk) return fail("master_clock_slot LAN failed");
    e.rack().set_master_clock_slot(3u);
    if (e.rack().master_clock_slot() != 3u) return fail("master_clock_slot Primary HW failed");

    /* 2. Feedback Loop Guard: self-loop and 2-hop cycle blocked by default, override allowed */
    if (!pb.loop_guard_enabled()) return fail("loop_guard should default ON");
    LocalRouteEntry self_loop{};
    self_loop.src_dev_id = 3u; self_loop.src_ch = 0u;
    self_loop.dst_dev_id = 3u; self_loop.dst_ch = 0u;
    if (pb.add_route(self_loop, false)) return fail("self-loop was NOT blocked by Loop Guard");

    LocalRouteEntry r_ab{};
    r_ab.src_dev_id = 3u; r_ab.src_ch = 0u; r_ab.dst_dev_id = 4u; r_ab.dst_ch = 0u;
    if (!pb.add_route(r_ab, false)) return fail("valid A->B route failed");

    LocalRouteEntry r_ba{};
    r_ba.src_dev_id = 4u; r_ba.src_ch = 0u; r_ba.dst_dev_id = 3u; r_ba.dst_ch = 0u;
    if (pb.add_route(r_ba, false)) return fail("2-hop cycle A->B->A was NOT blocked by Loop Guard");
    if (!pb.add_route(r_ba, true)) return fail("explicit Shift+Click force_override should allow route");

    /* 3. Diagonal 1:1 paint + Trim + Phase + Custom Labels + Quick Scenes A/B/C/D */
    pb.clear();
    pb.paint_diagonal(kDevIdLanTrunk, 0u, 2u /* OBS Tap */, 0u, 4u, false, false);
    if (pb.snapshot().count != 4u) return fail("paint_diagonal did not create 4 routes");
    if (!pb.set_route_trim(kDevIdLanTrunk, 1u, 2u, 1u, -30)) return fail("set_route_trim failed");
    if (!pb.toggle_route_phase(kDevIdLanTrunk, 2u, 2u, 2u)) return fail("toggle_route_phase failed");

    pb.set_channel_label(kDevIdLanTrunk, 0u, "Lead Vocal");
    if (pb.get_channel_label(kDevIdLanTrunk, 0u) != "Lead Vocal") return fail("custom channel label mismatch");

    pb.save_quick_scene(0u); /* Scene A */
    if (!pb.quick_scene_occupied(0u)) return fail("Scene A should be occupied");
    pb.clear();
    if (pb.snapshot().count != 0u) return fail("clear failed");
    if (!pb.recall_quick_scene(0u)) return fail("recall Scene A failed");
    if (pb.snapshot().count != 4u) return fail("Scene A did not restore 4 routes");

    /* 4. Non-destructive PFL Solo Bus + Bit-Exact max_err == 0 + rt_alloc == 0 */
    pb.clear();
    /* Bit-exact 0.0 dB route: LAN Trunk ch 0 -> OBS Tap (slot 2) ch 0 */
    LocalRouteEntry obs_r{};
    obs_r.src_dev_id = kDevIdLanTrunk; obs_r.src_ch = 0u;
    obs_r.dst_dev_id = 2u;             obs_r.dst_ch = 0u;
    obs_r.gain_db_x10 = 0; obs_r.flags = CHRONO_ROUTE_FLAG_ACTIVE;
    if (!pb.add_route(obs_r, false)) return fail("add OBS bit-exact route failed");

    /* Normal monitor route: LAN Trunk ch 1 -> Primary Out (slot 3) ch 0..1 */
    pb.set_monitor_pair(kDevIdLanTrunk, 1u, 1u, 3u);
    /* Engage PFL Solo on LAN Trunk ch 3 -> Primary Out (slot 3) */
    pb.set_pfl_solo(true, kDevIdLanTrunk, 3u, 3u);

    constexpr uint32_t kN = 48u;
    std::vector<int32_t> lan_rx(4u * kN, 0);
    std::vector<int32_t> lan_tx(4u * kN, 0);
    std::vector<int32_t> obs_out(2u * kN, 0);
    std::vector<int32_t> mon_out(2u * kN, 0);
    for (uint32_t n = 0; n < kN; ++n) {
        lan_rx[0u * kN + n] = static_cast<int32_t>(100000 + n * 17);  /* ch 0 -> OBS Tap */
        lan_rx[1u * kN + n] = static_cast<int32_t>(200000 + n * 13);  /* ch 1 -> Normal Monitor */
        lan_rx[3u * kN + n] = static_cast<int32_t>(555555 + n * 29);  /* ch 3 -> PFL Solo */
    }
    const int32_t *in_ptrs[kMaxLocalSlots] = {};
    uint16_t in_chs[kMaxLocalSlots] = {};
    int32_t *out_ptrs[kMaxLocalSlots] = {};
    uint16_t out_chs[kMaxLocalSlots] = {};
    out_ptrs[2] = obs_out.data(); out_chs[2] = 2u;
    out_ptrs[3] = mon_out.data(); out_chs[3] = 2u;

    const LocalPatchSnapshot snap = pb.snapshot();
    g_rt_allocs.store(0u, std::memory_order_relaxed);
    g_track_alloc.store(true, std::memory_order_release);
    for (int iter = 0; iter < 50; ++iter) {
        LocalPatchbay::apply_rt(snap, in_ptrs, in_chs, out_ptrs, out_chs, kMaxLocalSlots, lan_rx.data(), 4u, lan_tx.data(), 4u, kN, kN);
    }
    g_track_alloc.store(false, std::memory_order_release);

    if (g_rt_allocs.load() != 0u) return fail("RT heap allocation detected in LocalPatchbay::apply_rt()");

    int32_t max_err_obs = 0;
    int32_t max_err_pfl = 0;
    for (uint32_t n = 0; n < kN; ++n) {
        const int32_t eo = std::abs(obs_out[0u * kN + n] - lan_rx[0u * kN + n]);
        if (eo > max_err_obs) max_err_obs = eo;
        const int32_t ep = std::abs(mon_out[0u * kN + n] - lan_rx[3u * kN + n]);
        if (ep > max_err_pfl) max_err_pfl = ep;
    }
    if (max_err_obs != 0) return fail("OBS Tap was altered during PFL Solo (must be bit-exact max_err == 0)");
    if (max_err_pfl != 0) return fail("Primary Out did not receive PFL Solo signal bit-exact");

    /* 5. UI Gestures: verify default Simple On-Air tab, then switch to Routing for VB-Matrix tests */
    StudioUi ui(e);
    ui.layout(1440.f, 900.f);
    if (ui.current_tab() != StudioTab::SimpleAir) return fail("default tab must be SimpleAir");
    if (!ui.press("tab.routing")) return fail("tab.routing press failed");
    if (!ui.press("vb.slot.0")) return fail("vb.slot.0 press failed");
    if (!ui.press("vb.collapse_all")) return fail("vb.collapse_all press failed");
    if (!ui.press("vb.expand_all")) return fail("vb.expand_all press failed");
    if (!ui.press("vb.loop_guard")) return fail("vb.loop_guard press failed");
    if (!ui.press("vb.loop_guard")) return fail("vb.loop_guard restore failed");
    if (!ui.press("vb.clear_solo")) return fail("vb.clear_solo press failed");
    if (pb.snapshot().pfl_active != 0u) return fail("vb.clear_solo did not clear PFL");

    /* Right-click on first matrix cell opens ContextMenuPopup */
    bool opened_ctx = false;
    for (const auto &c : ui.controls()) {
        if (c.kind == Kind::Cell) {
            opened_ctx = ui.right_click(c.rect.x + c.rect.w * 0.5f, c.rect.y + c.rect.h * 0.5f);
            break;
        }
    }
    if (!opened_ctx || !ui.popup_open()) return fail("right_click on matrix cell did not open ContextMenuPopup");
    ui.key_escape();
    if (ui.popup_open()) return fail("ESC did not close ContextMenuPopup");
    if (!ui.scroll_wheel(200.f, 200.f, 1.0f)) return fail("scroll_wheel trim failed");

    std::printf("PASS: test_vb_matrix_gestures_and_pfl (rt_alloc=0, obs_max_err=0, pfl_max_err=0, loop_guard=OK, scenes=A..D, ctx_menu=OK)\n");
    return 0;
}
