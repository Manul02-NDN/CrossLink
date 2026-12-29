/*
 * CrossLink Studio — Automated Verification of UTF-8/UTF-16 Cyrillic Paths,
 * Topbar Scene Menu (overlaps == 0), Full 256x256 .clscene Round-Trip,
 * WM_DROPFILES Scene Loading, Zero CWD Writes, and demo_mode == false Invariant.
 */
#include "cl_engine.hpp"
#include "cl_preset.hpp"
#include "cl_server_ctrl.hpp"
#include "cl_ui.hpp"
#include "cl_matrix_canvas.hpp"
#include <lanvid/fs_utf8.hpp>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {

int g_fail = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "[FAIL] %s (line %d)\n", msg, __LINE__); ++g_fail; } } while (0)

} /* namespace */

int main() {
    namespace fs = std::filesystem;
    using namespace crosslink;
    using namespace crosslink::ui;

    const fs::path tmp_root = fs::temp_directory_path() / lanvid::fs::utf8_to_path("crosslink_step12b_roundtrip");
    const fs::path fake_cwd = tmp_root / "cwd_guard";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(fake_cwd, ec);

    const fs::path orig_cwd = fs::current_path(ec);
    fs::current_path(fake_cwd, ec);

    {
        Engine e;
        StudioUi ui(e);

        /* 1. Default demo_mode == false & zero overlaps across scales */
        CHECK(!ui.demo_mode(), "demo_mode must be false by default");
        struct Case { float w, h, s; };
        const Case cases[] = {
            { 1120.f, 720.f, 1.00f },
            { 1440.f, 900.f, 0.75f },
            { 1440.f, 900.f, 1.00f },
            { 1440.f, 900.f, 1.25f },
            { 1440.f, 900.f, 1.50f }
        };
        for (const auto &cs : cases) {
            ui.set_ui_scale(cs.s);
            ui.layout(cs.w, cs.h);
            bool found_scene_btn = false;
            const auto &ctrls = ui.controls();
            int ov = 0;
            for (size_t i = 0; i < ctrls.size(); ++i) {
                if (ctrls[i].id == "topbar.scene") found_scene_btn = true;
                for (size_t j = i + 1; j < ctrls.size(); ++j) {
                    if (ctrls[i].rect.overlaps(ctrls[j].rect)) ++ov;
                }
            }
            CHECK(found_scene_btn, "topbar.scene exists");
            CHECK(ov == 0, "zero UI overlaps across DPI scales");
        }
        ui.set_ui_scale(1.0f);
        ui.layout(1440.f, 900.f);

        /* 2. Configure high-index 256x256 routes (Ch 1->2, Ch 64->128, Ch 200->255), Patchbay & Matrix Pro */
        e.tx_patch().clear();
        e.rx_patch().clear();
        e.tx_patch().set(1u, 0);     /* Ch 1 -> Ch 2 */
        e.tx_patch().set(127u, 63);  /* Ch 64 -> Ch 128 */
        e.tx_patch().set(254u, 199); /* Ch 200 -> Ch 255 */
        e.rx_patch().set(255u, 128);

        e.rack().set_master_clock_slot(1u);
        e.rack().patchbay().clear();
        LocalRouteEntry re{};
        re.src_dev_id = kDevIdLanTrunk; re.src_ch = 63u;
        re.dst_dev_id = 0u;             re.dst_ch = 127u;
        re.gain_db_x10 = -45;
        re.flags = CHRONO_ROUTE_FLAG_ACTIVE | CHRONO_ROUTE_FLAG_PHASE_INV;
        CHECK(e.rack().patchbay().add_route(re, true), "add LocalPatchbay route 63->127");

        if (auto *mx = ui.matrix_canvas()) {
            mx->clear_routes();
            CHECK(mx->set_route(0u, 1u, true, -3.5f, true, false), "set MatrixCanvas route 0->1");
            mx->set_src_name(0u, "Мікрофон ЇЄҐ");
            mx->set_dst_name(1u, "Ефірний Вихід");
        }

        /* 3. Save to deep Cyrillic path */
        const std::string scene_path = lanvid::fs::path_to_utf8(
            tmp_root / lanvid::fs::utf8_to_path("Тест_CrossLink_ЇЄҐ") /
            lanvid::fs::utf8_to_path("Ранковий_Ефір_Матриця.clscene"));
        std::string err;
        CHECK(ui.save_scene_to(scene_path, err), ("save_scene_to failed: " + err).c_str());
        CHECK(fs::exists(lanvid::fs::utf8_to_path(scene_path), ec), "saved Cyrillic .clscene exists on disk");
        CHECK(ui.window_title_utf8().find("Ранковий_Ефір_Матриця") != std::string::npos, "window title updated");

        /* 4. Reset to clean scene via Ctrl+N and verify cleared */
        CHECK(ui.key_shortcut('N', true, false), "Ctrl+N shortcut handled");
        CHECK(e.tx_patch().snapshot().src[127] == -1, "TX Ch 64->128 cleared after reset");
        CHECK(e.tx_patch().snapshot().src[254] == -1, "TX Ch 200->255 cleared after reset");
        CHECK(e.rack().patchbay().snapshot().count == 0u, "LocalPatchbay cleared after reset");
        if (auto *mx = ui.matrix_canvas()) CHECK(mx->routes().empty(), "MatrixCanvas routes cleared");

        /* 5. Reload via handle_dropped_files (simulating WM_DROPFILES) and verify 100% round-trip */
        ui.handle_dropped_files({ scene_path });
        CHECK(!ui.demo_mode(), "demo_mode stays false after scene load");
        const auto tx = e.tx_patch().snapshot();
        const auto rx = e.rx_patch().snapshot();
        CHECK(tx.src[1] == 0, "TX Ch 1->2 restored");
        CHECK(tx.src[127] == 63, "TX Ch 64->128 restored");
        CHECK(tx.src[254] == 199, "TX Ch 200->255 restored");
        CHECK(rx.src[255] == 128, "RX Ch 129->256 restored");
        CHECK(e.rack().master_clock_slot() == 1u, "master_clock_slot restored");

        const auto pb = e.rack().patchbay().snapshot();
        CHECK(pb.count == 1u && pb.routes[0].src_ch == 63u && pb.routes[0].dst_ch == 127u &&
              pb.routes[0].gain_db_x10 == -45 && (pb.routes[0].flags & CHRONO_ROUTE_FLAG_PHASE_INV) != 0u,
              "LocalPatchbay route trim & phase restored");

        if (auto *mx = ui.matrix_canvas()) {
            const auto *pt = mx->find_route(0u, 1u);
            CHECK(pt != nullptr && std::fabs(pt->gain_db - (-3.5f)) < 0.01f && pt->phase_invert,
                  "MatrixCanvas route 0->1 restored");
            CHECK(!mx->src_names().empty() && mx->src_names()[0] == "Мікрофон ЇЄҐ", "Cyrillic src name restored");
            CHECK(mx->dst_names().size() > 1u && mx->dst_names()[1] == "Ефірний Вихід", "Cyrillic dst name restored");
        }

        /* 6. Verify preset_dir() and server_session.json resolve outside CWD & Program Files */
        const std::string pdir = preset_dir();
        const std::string spath = ChronoServerController::default_session_path();
        CHECK(pdir.find("CrossLink") != std::string::npos, "preset_dir in user Documents/CrossLink/Scenes");
        CHECK(spath.find("LanVid") != std::string::npos && spath.find("server_session.json") != std::string::npos,
              "server_session.json in LocalAppData/LanVid/CrossLink");

        /* Verify ZERO files were written into fake_cwd */
        int cwd_files = 0;
        for (const auto &ent : fs::directory_iterator(fake_cwd, ec)) {
            (void)ent;
            ++cwd_files;
        }
        CHECK(cwd_files == 0, "zero writes into CWD");
    }

    fs::current_path(orig_cwd, ec);
    fs::remove_all(tmp_root, ec);

    if (g_fail == 0) {
        std::printf("PASS: test_crosslink_cyrillic_paths_and_scene_roundtrip (all checks green)\n");
        return 0;
    }
    std::fprintf(stderr, "FAIL: %d checks failed\n", g_fail);
    return 1;
}
