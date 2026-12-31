/*
 * test_ui_all_controls_bound — presses every control of CrossLink Studio UI through the same hit-test path as a
 * mouse click (centre of the control) and checks that each press changes the engine (configuration, patchbay,
 * control epoch, running state) or the view state it is meant to change. A selection that is already active is
 * checked by selecting a sibling first and then the control itself. The patchbay is swept for bank sizes 8 / 16 / 32
 * and every destination page, so every block cell and every channel Mute / Solo is pressed. Text fields are typed into
 * and committed. Ports: the engine is pointed at 127.0.0.1:50298 / listens on 50298 (dummy), never at a real peer.
 */
#include "cl_ui.hpp"

#include <cstdio>
#include <set>
#include <string>
#include <vector>

using namespace crosslink;
using namespace crosslink::ui;

namespace {
struct NullCanvas : Canvas {
    size_t calls = 0;
    void fill(const Rect &, Color) override { ++calls; }
    void stroke(const Rect &, Color, float) override { ++calls; }
    void line(float, float, float, float, Color, float) override { ++calls; }
    void text(const Rect &, const std::string &, Font, Color, Align) override { ++calls; }
};

bool has(const StudioUi &ui, const std::string &id) {
    for (const auto &k : ui.controls()) if (k.id == id) return true;
    return false;
}
std::string group_of(const std::string &id) { return id.substr(0, id.rfind('.')); }
std::string engine_part(const std::string &fp) { return fp.substr(0, fp.find("|ui")); }
}

int main() {
    Engine e;
    EngineConfig c = e.config();
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50298u;
    c.listen_port = 50298u;
    c.channels = 8u;
    e.set_config(c);
    StudioUi ui(e);
    ui.layout(1440, 900);
    NullCanvas nc;
    int fails = 0;
    size_t engine_effect = 0, view_effect = 0, total = 0, via_sibling = 0;
    std::set<std::string> done;

    auto press_checked = [&](const std::string &id) {
        if (done.count(id) || !has(ui, id)) return;
        auto attempt = [&]() -> int { /* 2 = engine, 1 = view, 0 = none */
            ui.clear_toast();
            const std::string before = ui.fingerprint();
            const uint64_t ep0 = e.control_epoch();
            if (!ui.press(id)) return -1;
            if (id == "peer.field") { ui.key_text("127.0.0.1:50298"); ui.key_enter(); }
            if (id == "simple.ip.field") { ui.key_text("127.0.0.1:50298"); ui.key_enter(); }
            if (id == "name.field") { ui.key_text("cl-test"); ui.key_enter(); }
            if (id == "net.port.field") { ui.key_backspace(); ui.key_text("8"); ui.key_enter(); }
            if (id == "auth.server.field") { ui.key_text("0"); ui.key_enter(); }
            if (id == "auth.user.field") { ui.key_text("1"); ui.key_enter(); }
            if (id == "auth.pass.field") { ui.key_text("x"); ui.key_enter(); }
            if (ui.popup_open()) ui.key_escape();
            ui.tick();
            ui.draw(nc);
            const std::string after = ui.fingerprint();
            if (e.control_epoch() != ep0 || engine_part(after) != engine_part(before)) return 2;
            return after != before ? 1 : 0;
        };
        int r = attempt();
        if (r == 0) {
            /* already-active selection: select a sibling of the same group, then this control again */
            for (const auto &k : ui.controls()) {
                if (k.id != id && group_of(k.id) == group_of(id) && k.kind == Kind::Segment) { ui.press(k.id); ui.tick(); break; }
            }
            r = attempt();
            if (r > 0) ++via_sibling;
        }
        done.insert(id);
        ++total;
        if (r == 2) ++engine_effect;
        else if (r == 1) ++view_effect;
        else { ++fails; std::printf("FAIL %s control %s\n", r < 0 ? "unreachable" : "dead", id.c_str()); }
    };
    auto sweep = [&]() {
        for (int pass = 0; pass < 4; ++pass) {
            std::vector<std::string> ids;
            for (const auto &k : ui.controls()) if (!done.count(k.id)) ids.push_back(k.id);
            if (ids.empty()) return;
            for (const auto &id : ids) press_checked(id);
        }
    };
    sweep();
    /* Sweep all 5 LanVid Studio Neutral Grey tabs */
    for (const char *tab : { "tab.routing", "tab.devices", "tab.server", "tab.transport", "tab.simple" }) {
        ui.press(tab);
        sweep();
        if (std::string(tab) == "tab.server") {
            ui.press("auth.tab.request");
            sweep();
            ui.press("auth.tab.signin");
        }
    }
    for (const char *b : { "patch.bank.8", "patch.bank.16", "patch.bank.32" }) {
        ui.press(b);
        for (const char *side : { "patch.side.TX", "patch.side.RX" }) {
            ui.press(side);
            for (int page = 0; page < 32; ++page) {
                sweep();
                ui.press("patch.page.next");
            }
        }
    }
    e.stop();
    std::printf("UI_CONTROLS distinct_controls_pressed=%zu engine_effect=%zu view_effect=%zu (re-selected via a sibling: %zu) dead=%d draw_calls=%zu\n",
                total, engine_effect, view_effect, via_sibling, fails, nc.calls);
    std::printf("%s test_ui_all_controls_bound failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
