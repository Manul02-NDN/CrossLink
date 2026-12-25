#include "cl_ui.hpp"

#include "cl_audio_io.hpp"
#include "cl_net_util.hpp"
#include "cl_preset.hpp"
#include "crosslink/cl_virtual_shm.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dirent.h>
#endif

namespace crosslink::ui {

namespace {

/* dark studio theme */
constexpr Color kBg{ 0.075f, 0.082f, 0.094f, 1.f };
constexpr Color kPanel{ 0.110f, 0.122f, 0.141f, 1.f };
constexpr Color kPanel2{ 0.141f, 0.157f, 0.180f, 1.f };
constexpr Color kLine{ 0.231f, 0.255f, 0.290f, 1.f };
constexpr Color kText{ 0.886f, 0.906f, 0.929f, 1.f };
constexpr Color kDim{ 0.545f, 0.580f, 0.624f, 1.f };
constexpr Color kAccent{ 0.204f, 0.596f, 0.859f, 1.f };
constexpr Color kGreen{ 0.180f, 0.800f, 0.443f, 1.f };
constexpr Color kAmber{ 0.953f, 0.612f, 0.071f, 1.f };
constexpr Color kRed{ 0.906f, 0.298f, 0.235f, 1.f };
constexpr Color kSilent{ 0.180f, 0.235f, 0.310f, 1.f };
constexpr Color kMeterBg{ 0.055f, 0.060f, 0.070f, 1.f };

std::string fmt(const char *f, double v) {
    char b[64];
    std::snprintf(b, sizeof(b), f, v);
    return b;
}

std::vector<std::string> list_presets() {
    std::vector<std::string> v;
    const std::string d = preset_dir();
#if defined(_WIN32)
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((d + "\\*.clnk").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { v.emplace_back(fd.cFileName); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    if (DIR *dp = opendir(d.c_str())) {
        while (dirent *e = readdir(dp)) {
            const std::string n = e->d_name;
            if (n.size() > 5u && n.compare(n.size() - 5u, 5u, ".clnk") == 0) v.push_back(n);
        }
        closedir(dp);
    }
#endif
    std::sort(v.begin(), v.end());
    return v;
}

Color state_color(EngineState s) {
    switch (s) {
    case EngineState::LiveL0BitExact: return kGreen;
    case EngineState::Live: return kGreen;
    case EngineState::FecHealing: return kAmber;
    case EngineState::Concealing: return kAmber;
    case EngineState::Calibrating: return kAccent;
    case EngineState::LinkGap: return kRed;
    case EngineState::Error: return kRed;
    default: return kDim;
    }
}

Color meter_color(int16_t db10) {
    if (db10 >= -10) return kRed;
    if (db10 >= -120) return kAmber;
    return kGreen;
}

} /* namespace */

StudioUi::StudioUi(Engine &e) : e_(e) {
    cfg_ = e_.config();
    peer_text_ = cfg_.peer_ip.empty() ? std::string() : cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
    name_text_ = cfg_.node_name;
    refresh_lists();
    layout(w_, h_);
}

void StudioUi::refresh_lists() {
    peers_ = e_.peers();
    nics_.clear();
    for (const auto &n : list_nics()) nics_.push_back(n.ip);
    presets_ = list_presets();
    devices_ = AudioIo::list_devices();
    midi_ins_ = LanMidiBridge::list_inputs();
    midi_outs_ = LanMidiBridge::list_outputs();
}

void StudioUi::say(const std::string &s) {
    toast_ = s;
    toast_ticks_ = 240;
}

void StudioUi::apply() {
    e_.set_config(cfg_);
    cfg_ = e_.config();
}

void StudioUi::add(const std::string &id, const std::string &label, Kind k, int zone, Rect r, std::function<void()> act,
                   std::function<bool()> active, std::function<bool()> enabled) {
    Control c;
    c.id = id;
    c.label = label;
    c.kind = k;
    c.zone = zone;
    c.rect = r;
    c.action = std::move(act);
    c.active = std::move(active);
    c.enabled = std::move(enabled);
    controls_.push_back(std::move(c));
}

void StudioUi::layout(float w, float h) {
    w_ = std::max(w, 1200.f);
    h_ = std::max(h, 760.f);
    z1_ = { 0, 0, w_, 118 };
    z2_ = { 0, 118, 560, h_ - 118 - 44 };
    z3_ = { 560, 118, w_ - 560, 378 };
    z4_ = { 560, 496, w_ - 560, h_ - 496 - 44 };
    build();
}

void StudioUi::build() {
    controls_.clear();
    const float gap = 4.f;
    /* a row of segment buttons; returns the x after the row */
    auto segs = [&](const std::string &base, int zone, float x, float y, float bw, float bh, const std::vector<std::string> &labels,
                    std::function<void(size_t)> set, std::function<bool(size_t)> on) {
        for (size_t i = 0; i < labels.size(); ++i) {
            std::string id = base + "." + labels[i];
            for (auto &ch : id) if (ch == ' ' || ch == '/' || ch == ':') ch = '_';
            add(id, labels[i], Kind::Segment, zone, { x, y, bw, bh }, [set, i]() { set(i); }, [on, i]() { return on(i); });
            x += bw + gap;
        }
        return x;
    };

    /* ================= zone 1: session, driver & LAN ================= */
    {
        const float y1 = 10, y2 = 46, y3 = 80, bh = 28;
        segs("mode", 1, 210, y1, 86, bh, { "TX", "RX", "DUPLEX" },
             [this](size_t i) { cfg_.mode = static_cast<Mode>(i); apply(); },
             [this](size_t i) { return cfg_.mode == static_cast<Mode>(i); });
        segs("workspace.view", 1, 480, y1, 134, bh, { "LOCAL MATRIX", "LAN FABRIC" },
             [this](size_t i) { fabric_view_ = (i == 1u); build(); say(fabric_view_ ? "Central LAN Fabric & ChronoOS Server" : "Local Device Matrix"); },
             [this](size_t i) { return fabric_view_ == (i == 1u); });
        add("driver.check", "Check Driver", Kind::Button, 1, { 760, y1, 104, bh }, [this]() {
            const EngineStatus s = e_.status();
#if defined(__APPLE__)
            say(s.driver_installed ? (s.driver_ready ? "Virtual driver installed and running" : "Driver installed; idle (no app is using CrossLink Virtual Audio)")
                                   : "Driver not installed: run scripts/install_macos_driver.sh (it checks that no DAW is running first)");
#else
            say(s.driver_installed ? "CrossLink driver registered" : "Driver not registered: run scripts\\install_windows_driver.ps1 as administrator");
#endif
        });
        add("suite.update.check", "Update", Kind::Button, 1, { 868, y1, 68, bh }, [this]() {
            const auto st = suite_upd_.status();
            ++fabric_op_epoch_;
            if (e_.server().session().on_air_locked) {
                say("Quiet Show Mode: updates paused while ON AIR");
            } else if (st.update_available) {
                say("Suite v" + st.latest_version + " ready (Ed25519 verified)");
            } else {
                say("Suite v" + st.current_version + " up to date");
            }
        });
        add("suite.update.later", "Later", Kind::Button, 1, { 940, y1, 52, bh }, [this]() {
            suite_upd_.dismiss_later();
            ++fabric_op_epoch_;
            say("Update reminder postponed for this session");
        });
        add("suite.update.skip", "Skip", Kind::Button, 1, { 996, y1, 48, bh }, [this]() {
            suite_upd_.skip_version();
            ++fabric_op_epoch_;
            say("Skipped current update version");
        });
        add("session.startstop", "START", Kind::Button, 1, { w_ - 160, y1, 148, 62 }, [this]() {
            if (e_.running()) { e_.stop(); say("stopped"); }
            else {
                cfg_ = e_.config();
                if (!e_.start(cfg_)) say(std::string("start failed: ") + e_.status().message);
                else say("started");
            }
        }, [this]() { return e_.running(); });
        add("peer.field", "Peer IP:Port", Kind::Field, 1, { 12, y2, 196, bh }, [this]() { focus_ = "peer.field"; });
        add("peers.scan", "Scan LAN", Kind::Button, 1, { 214, y2, 96, bh }, [this]() {
            refresh_lists();
            say(std::to_string(peers_.size()) + " CrossLink node(s) on the LAN");
        });
        for (size_t i = 0; i < 3u; ++i) {
            add("peers.node." + std::to_string(i), "", Kind::ListItem, 1, { 316 + static_cast<float>(i) * 160, y2, 156, bh }, [this, i]() {
                if (i >= peers_.size()) { say("no node in this slot: press Scan LAN (nodes announce themselves every second)"); return; }
                cfg_.peer_ip = peers_[i].ip;
                cfg_.peer_port = peers_[i].port;
                peer_text_ = cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
                apply();
                say("peer " + peer_text_ + " (" + peers_[i].name + ")");
            }, [this, i]() { return i < peers_.size() && peers_[i].ip == cfg_.peer_ip && peers_[i].port == cfg_.peer_port; });
        }
        add("nic.primary", "NIC A", Kind::Button, 1, { 12, y3, 196, bh }, [this]() {
            refresh_lists();
            std::vector<std::string> opts{ "" };
            opts.insert(opts.end(), nics_.begin(), nics_.end());
            auto it = std::find(opts.begin(), opts.end(), cfg_.primary_nic);
            cfg_.primary_nic = (it == opts.end() || it + 1 == opts.end()) ? opts[0] : *(it + 1);
            apply();
            say("primary NIC " + (cfg_.primary_nic.empty() ? std::string("any") : cfg_.primary_nic));
        });
        add("nic.secondary", "NIC B", Kind::Button, 1, { 214, y3, 196, bh }, [this]() {
            refresh_lists();
            std::vector<std::string> opts{ "" };
            opts.insert(opts.end(), nics_.begin(), nics_.end());
            auto it = std::find(opts.begin(), opts.end(), cfg_.secondary_nic);
            cfg_.secondary_nic = (it == opts.end() || it + 1 == opts.end()) ? opts[0] : *(it + 1);
            apply();
            say(cfg_.secondary_nic.empty() ? "dual path off" : "dual path via " + cfg_.secondary_nic);
        }, [this]() { return !cfg_.secondary_nic.empty(); });
        add("name.field", "Node name", Kind::Field, 1, { 416, y3, 150, bh }, [this]() { focus_ = "name.field"; });
        add("preset.save", "Save .clnk", Kind::Button, 1, { 572, y3, 100, bh }, [this]() {
            char name[64];
            const std::time_t t = std::time(nullptr);
            std::tm tmv{};
#if defined(_WIN32)
            localtime_s(&tmv, &t);
#else
            localtime_r(&t, &tmv);
#endif
            std::strftime(name, sizeof(name), "CrossLink %Y-%m-%d %H.%M.%S.clnk", &tmv);
            const std::string path = preset_dir() + "/" + name;
            std::string err;
            if (preset_save(path, e_.config(), e_.tx_patch().snapshot(), e_.rx_patch().snapshot(), err)) say(std::string("saved ") + name);
            else say(err);
            presets_ = list_presets();
        });
        for (size_t i = 0; i < 3u; ++i) {
            add("preset.load." + std::to_string(i), "", Kind::ListItem, 1, { 678 + static_cast<float>(i) * 102, y3, 98, bh }, [this, i]() {
                presets_ = list_presets();
                if (i >= presets_.size()) { say("no preset in this slot: press Save .clnk first"); return; }
                const size_t k = presets_.size() - 1u - i; /* newest first */
                EngineConfig c = cfg_;
                PatchMap tx{}, rx{};
                std::string err;
                if (!preset_load(preset_dir() + "/" + presets_[k], c, tx, rx, err)) { say(err); return; }
                e_.tx_patch().load(tx);
                e_.rx_patch().load(rx);
                cfg_ = c;
                peer_text_ = cfg_.peer_ip.empty() ? std::string() : cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port);
                name_text_ = cfg_.node_name;
                apply();
                say("loaded " + presets_[k]);
            });
        }
    }

    /* ================= zone 2: audio I/O & 256-ch bank patchbay OR Central LAN Fabric & Auth ================= */
    if (!fabric_view_) {
        const float x = 12, bh = 24;
        float y = z2_.y + 30;
#if defined(_WIN32)
        const std::vector<std::string> ins{ "VIRTUAL", "DEVICE", "TEST GEN", "LOOPBACK" };
#else
        const std::vector<std::string> ins{ "VIRTUAL", "DEVICE", "TEST GEN" };
#endif
        segs("io.input", 2, x + 70, y, 100, bh, ins, [this](size_t i) { cfg_.source = static_cast<AudioSource>(i); apply(); },
             [this](size_t i) { return cfg_.source == static_cast<AudioSource>(i); });
        y += bh + 6;
        segs("io.output", 2, x + 70, y, 100, bh, { "VIRTUAL", "DEVICE", "NONE" }, [this](size_t i) { cfg_.sink = static_cast<AudioSink>(i); apply(); },
             [this](size_t i) { return cfg_.sink == static_cast<AudioSink>(i); });
        /* virtual-driver bus slot: the installed drivers' system slot, or the direct slot of our DAW */
        segs("io.bus", 2, x + 394, y, 74, bh, { "SYS BUS", "DAW BUS" },
             [this](size_t i) { cfg_.shm_name = i == 0u ? std::string() : std::string(CL_SHM_DAW_DIRECT); apply(); },
             [this](size_t i) { return (i == 0u) == cfg_.shm_name.empty(); });
        y += bh + 6;
        segs("io.signal", 2, x + 70, y, 100, bh, { "SILENCE", "SINE 1K", "HARMONIC", "CH-ID" },
             [this](size_t i) { cfg_.test_signal = static_cast<TestSignal>(i); apply(); },
             [this](size_t i) { return cfg_.test_signal == static_cast<TestSignal>(i); });
        y += bh + 6;
        add("io.device", "Device", Kind::Button, 2, { x + 70, y, 220, bh }, [this]() {
            devices_ = AudioIo::list_devices();
            device_idx_ = devices_.empty() ? 0u : (device_idx_ + 1u) % devices_.size();
            cfg_.physical_device = (device_idx_ == 0u || devices_.empty()) ? std::string() : devices_[device_idx_];
            apply();
            say("physical device: " + (cfg_.physical_device.empty() ? std::string("system default") : cfg_.physical_device));
        });
        add("io.primary_out", "Primary Out", Kind::Button, 2, { x + 294, y, 90, bh }, [this]() {
            devices_ = AudioIo::list_devices();
            primary_out_idx_ = devices_.empty() ? 0u : (primary_out_idx_ + 1u) % devices_.size();
            const std::string dev = (primary_out_idx_ == 0u || devices_.empty()) ? std::string("System default") : devices_[primary_out_idx_];
            std::string err;
            (void)e_.rack().set_primary_output(dev, cfg_.physical_backend, 2u, cfg_.sample_rate, err);
            e_.rack().patchbay().set_monitor_pair(kDevIdLanTrunk, 0u, 1u, e_.rack().primary_output_slot());
            ++fabric_op_epoch_;
            say("Primary Audio Output: " + dev);
        });
        add("io.devch.minus", "-", Kind::Button, 2, { x + 388, y, 30, bh }, [this]() {
            cfg_.physical_channels = static_cast<uint16_t>(std::max(1, cfg_.physical_channels / 2));
            apply();
        });
        add("io.devch.plus", "+", Kind::Button, 2, { x + 492, y, 30, bh }, [this]() {
            cfg_.physical_channels = static_cast<uint16_t>(std::min(256, cfg_.physical_channels * 2));
            apply();
        });
        y += bh + 14;
        /* patch controls */
        segs("patch.side", 2, x + 70, y, 50, bh, { "TX", "RX" }, [this](size_t i) { patch_rx_ = i == 1u; },
             [this](size_t i) { return patch_rx_ == (i == 1u); });
        segs("patch.bank", 2, x + 234, y, 34, bh, { "8", "16", "32" },
             [this](size_t i) { bank_ = 8u << i; dst_page_ = std::min(dst_page_, 256u / bank_ - 1u); src_page_ = 0u; build(); },
             [this](size_t i) { return bank_ == (8u << i); });
        add("patch.identity", "Identity", Kind::Button, 2, { x + 354, y, 60, bh }, [this]() { (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).identity(256u); say("patch: 1:1"); });
        add("patch.clear", "Clear", Kind::Button, 2, { x + 418, y, 48, bh }, [this]() { (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).clear(); say("patch cleared"); });
        add("patch.unmute", "M/S off", Kind::Button, 2, { x + 470, y, 56, bh }, [this]() { (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).clear_mute_solo(); });
        y += bh + 8;
        /* block matrix: rows = destination banks, columns = source banks */
        const uint32_t nb = 256u / bank_;
        const float mx = x + 26, my = y + 16, msz = 512.f - 26.f;
        const float cell = std::floor(std::min(msz / nb, 300.f / nb));
        for (uint32_t r = 0; r < nb; ++r)
            for (uint32_t c = 0; c < nb; ++c)
                add("patch.cell.b" + std::to_string(bank_) + "." + std::to_string(r) + "." + std::to_string(c), "", Kind::Cell, 2,
                    { mx + c * cell, my + r * cell, cell - 1, cell - 1 },
                    [this, r, c]() {
                        Patchbay &p = patch_rx_ ? e_.rx_patch() : e_.tx_patch();
                        const PatchMap m = p.snapshot();
                        if (m.src[r * bank_] == static_cast<int16_t>(c * bank_)) {
                            for (uint32_t k = 0; k < bank_; ++k) p.set(r * bank_ + k, -1);
                        } else {
                            p.route_block(r * bank_, c * bank_, bank_);
                        }
                        dst_page_ = r;
                    },
                    [this, r, c]() {
                        const PatchMap m = (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).snapshot();
                        return m.src[r * bank_] == static_cast<int16_t>(c * bank_);
                    });
        y = my + nb * cell + 10;
        /* channel strip of the selected destination bank: Mute / Solo */
        add("patch.page.prev", "<", Kind::Button, 2, { x, y, 24, bh }, [this]() { dst_page_ = (dst_page_ + 256u / bank_ - 1u) % (256u / bank_); build(); });
        add("patch.page.next", ">", Kind::Button, 2, { x + 28, y, 24, bh }, [this]() { dst_page_ = (dst_page_ + 1u) % (256u / bank_); build(); });
        add("patch.bank.mute", "Bank M", Kind::Toggle, 2, { x + 56, y, 62, bh }, [this]() {
            Patchbay &p = patch_rx_ ? e_.rx_patch() : e_.tx_patch();
            const PatchMap m = p.snapshot();
            p.set_bank_mute(dst_page_ * bank_, bank_, !m.muted(dst_page_ * bank_));
        });
        add("patch.bank.solo", "Bank S", Kind::Toggle, 2, { x + 122, y, 62, bh }, [this]() {
            Patchbay &p = patch_rx_ ? e_.rx_patch() : e_.tx_patch();
            const PatchMap m = p.snapshot();
            p.set_bank_solo(dst_page_ * bank_, bank_, !m.soloed(dst_page_ * bank_));
        });
        y += bh + 6;
        const float sw = std::floor(536.f / bank_);
        for (uint32_t k = 0; k < bank_; ++k) {
            const uint32_t ch = dst_page_ * bank_ + k;
            add("patch.mute." + std::to_string(ch), "M", Kind::Toggle, 2, { x + k * sw, y, sw - 2, 20 },
                [this, ch]() { (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).toggle_mute(ch); },
                [this, ch]() { return (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).snapshot().muted(ch); });
            add("patch.solo." + std::to_string(ch), "S", Kind::Toggle, 2, { x + k * sw, y + 22, sw - 2, 20 },
                [this, ch]() { (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).toggle_solo(ch); },
                [this, ch]() { return (patch_rx_ ? e_.rx_patch() : e_.tx_patch()).snapshot().soloed(ch); });
        }
    } else {
        /* ================= Central LAN Fabric & Simple Browser-Style Server Auth ================= */
        const float x = 12, bh = 26;
        float y = z2_.y + 32;
        segs("auth.tab", 2, x, y, 160, bh, { "SIGN IN", "REQUEST ROLE" },
             [this](size_t i) { auth_req_tab_ = (i == 1u); build(); },
             [this](size_t i) { return auth_req_tab_ == (i == 1u); });
        add("fabric.allow_central", "Allow Central Ctrl", Kind::Toggle, 2, { x + 332, y, 196, bh },
            [this]() { allow_central_ctrl_ = !allow_central_ctrl_; ++fabric_op_epoch_; say(allow_central_ctrl_ ? "Central server control ON" : "Central server control OFF"); },
            [this]() { return allow_central_ctrl_; });
        y += bh + 8;
        add("auth.server.field", "Server URL", Kind::Field, 2, { x + 90, y, 260, bh }, [this]() { focus_ = "auth.server.field"; });
        add("auth.remember", "Remember", Kind::Toggle, 2, { x + 356, y, 172, bh },
            [this]() { auth_remember_ = !auth_remember_; ++fabric_op_epoch_; },
            [this]() { return auth_remember_; });
        y += bh + 6;
        add("auth.user.field", "Username", Kind::Field, 2, { x + 90, y, 180, bh }, [this]() { focus_ = "auth.user.field"; });
        add("auth.pass.field", "Password", Kind::Field, 2, { x + 276, y, 190, bh }, [this]() { focus_ = "auth.pass.field"; });
        add("auth.pass.eye", "EYE", Kind::Toggle, 2, { x + 470, y, 58, bh },
            [this]() { auth_show_pass_ = !auth_show_pass_; ++fabric_op_epoch_; },
            [this]() { return auth_show_pass_; });
        y += bh + 8;
        if (!auth_req_tab_) {
            add("auth.login.btn", "Sign In to Server", Kind::Button, 2, { x, y, 180, bh }, [this]() {
                std::string err;
                if (e_.server().login(auth_server_text_, auth_user_text_, auth_pass_text_, auth_remember_, err)) {
                    const auto s = e_.server().session();
                    if (!s.tandem_key_hex.empty()) { cfg_.tandem_key_hex = s.tandem_key_hex; apply(); }
                    say("Signed in as " + s.username + " [" + s.role + "]");
                } else {
                    say("Sign in failed: " + err);
                }
                ++fabric_op_epoch_;
            });
            add("auth.logout.btn", "Logout", Kind::Button, 2, { x + 186, y, 100, bh }, [this]() {
                e_.server().logout();
                ++fabric_op_epoch_;
                say("Logged out from ChronoOS server");
            });
            add("auth.nudge.dismiss", "Keep admin/admin", Kind::Button, 2, { x + 292, y, 130, bh }, [this]() {
                nudge_hidden_ = true;
                std::string err;
                (void)e_.server().dismiss_default_creds_prompt(err);
                ++fabric_op_epoch_;
                say("Default credentials prompt dismissed");
            });
            add("auth.reqs.approve", "Approve Req", Kind::Button, 2, { x + 428, y, 100, bh }, [this]() {
                std::string err;
                if (!pending_reqs_.empty()) {
                    (void)e_.server().decide_role_request(pending_reqs_.front().username, true, err);
                    say("Approved " + pending_reqs_.front().username);
                } else {
                    say("No pending role requests");
                }
                ++fabric_op_epoch_;
            });
        } else {
            const std::vector<std::string> roles{ "Engineer", "Talent", "Observer", "Admin" };
            segs("auth.req.role", 2, x, y, 82, bh, roles,
                 [this](size_t i) { auth_req_role_idx_ = static_cast<uint8_t>(i); ++fabric_op_epoch_; },
                 [this](size_t i) { return auth_req_role_idx_ == static_cast<uint8_t>(i); });
            add("auth.req.submit", "Send Request", Kind::Button, 2, { x + 348, y, 180, bh }, [this, roles]() {
                std::string err;
                const std::string role = roles[auth_req_role_idx_ % roles.size()];
                if (e_.server().request_role(auth_server_text_, auth_user_text_, auth_pass_text_, role, auth_req_aux_, auth_note_text_, err))
                    say("Role request sent (" + role + ") - awaiting Admin approval");
                else
                    say("Role request failed: " + err);
                ++fabric_op_epoch_;
            });
        }
        y += bh + 14;
        /* Central LAN Fabric Orchestrator controls */
        add("fabric.refresh", "Sync LAN Fabric", Kind::Button, 2, { x, y, 130, bh }, [this]() {
            std::string err;
            const auto devs = MultiDeviceRack::enumerate_audio_devices();
            (void)e_.server().register_local_node(cfg_.node_name.empty() ? host_name() : cfg_.node_name,
                                                  cfg_.primary_nic.empty() ? std::string("127.0.0.1") : cfg_.primary_nic,
                                                  allow_central_ctrl_, devs, err);
            (void)e_.server().fetch_fabric_topology(fabric_nodes_, fabric_routes_, err);
            if (e_.server().can_manage_users()) (void)e_.server().fetch_pending_requests(pending_reqs_, err);
            ++fabric_op_epoch_;
            say("LAN Fabric synced: " + std::to_string(fabric_nodes_.size()) + " nodes, " + std::to_string(fabric_routes_.size()) + " routes");
        });
        add("fabric.route.add", "Patch 1:1 Route", Kind::Button, 2, { x + 136, y, 130, bh }, [this]() {
            if (e_.server().is_observer()) { say("Read-Only Observer role cannot edit Central LAN Fabric"); ++fabric_op_epoch_; return; }
            FabricRouteView rv{};
            rv.src_node = fabric_nodes_.empty() ? host_name() : fabric_nodes_.front().node_id;
            rv.dst_node = fabric_nodes_.size() > 1u ? fabric_nodes_.back().node_id : rv.src_node;
            rv.src_dev_id = 0u; rv.src_ch = 0u;
            rv.dst_dev_id = 3u; rv.dst_ch = 0u;
            rv.label = "Studio->Monitor";
            std::string err;
            if (e_.server().set_fabric_route(rv, false, err)) say("Central route applied");
            else say("Route status: " + err);
            ++fabric_op_epoch_;
        });
        add("fabric.scene.save", "Save Scene", Kind::Button, 2, { x + 272, y, 124, bh }, [this]() {
            std::string err;
            if (e_.server().save_fabric_scene("live_show", err)) say("Saved Fabric Snapshot 'live_show'");
            else say("Scene save: " + err);
            ++fabric_op_epoch_;
        });
        add("fabric.scene.load", "Load Scene", Kind::Button, 2, { x + 402, y, 126, bh }, [this]() {
            std::string err;
            if (e_.server().load_fabric_scene("live_show", err)) say("Loaded Fabric Snapshot 'live_show'");
            else say("Scene load: " + err);
            ++fabric_op_epoch_;
        });
        y += bh + 12;
        /* Direct ChronoOS Server Controls */
        add("srv.on_air", "ON AIR LOCK", Kind::Toggle, 2, { x, y, 126, bh }, [this]() {
            std::string err;
            const bool next = !e_.server().session().on_air_locked;
            (void)e_.server().set_on_air(next, err);
            ++fabric_op_epoch_;
            say(next ? "Server ON AIR LOCKED" : "Server ON AIR UNLOCKED");
        }, [this]() { return e_.server().session().on_air_locked; });
        add("srv.rec", "SERVER REC 260ch", Kind::Toggle, 2, { x + 132, y, 134, bh }, [this]() {
            std::string err;
            const bool next = !e_.server().session().rec_active;
            (void)e_.server().set_recorder(next, err);
            ++fabric_op_epoch_;
            say(next ? "Server 260-ch RF64 REC started" : "Server RF64 REC stopped");
        }, [this]() { return e_.server().session().rec_active; });
        add("srv.mt.play", "VSC Play", Kind::Button, 2, { x + 272, y, 80, bh }, [this]() {
            std::string err;
            (void)e_.server().set_multitrack_transport("play", "", err);
            ++fabric_op_epoch_;
            say("Virtual Soundcheck PLAY");
        });
        add("srv.mt.stop", "VSC Stop", Kind::Button, 2, { x + 356, y, 80, bh }, [this]() {
            std::string err;
            (void)e_.server().set_multitrack_transport("stop", "", err);
            ++fabric_op_epoch_;
            say("Virtual Soundcheck STOP");
        });
        add("srv.gh_check", "GitHub Upd", Kind::Button, 2, { x + 440, y, 88, bh }, [this]() {
            std::string st_out, err;
            if (e_.server().check_github_update(st_out, err)) say("GitHub Update: " + st_out);
            else say("GitHub check: " + err);
            ++fabric_op_epoch_;
        });
        y += bh + 8;
        add("srv.preamp.minus", "Preamp -3dB", Kind::Button, 2, { x, y, 126, bh }, [this]() {
            srv_preamp_db_ = std::max(0.0, srv_preamp_db_ - 3.0);
            std::string err;
            (void)e_.server().set_preamp(0u, srv_preamp_db_, err);
            ++fabric_op_epoch_;
            say("Stage Ch1 Preamp " + fmt("%.1f dB", srv_preamp_db_));
        });
        add("srv.preamp.plus", "Preamp +3dB", Kind::Button, 2, { x + 132, y, 126, bh }, [this]() {
            srv_preamp_db_ = std::min(60.0, srv_preamp_db_ + 3.0);
            std::string err;
            (void)e_.server().set_preamp(0u, srv_preamp_db_, err);
            ++fabric_op_epoch_;
            say("Stage Ch1 Preamp " + fmt("%.1f dB", srv_preamp_db_));
        });
        add("srv.web_open", "Open Web UI", Kind::Button, 2, { x + 264, y, 126, bh }, [this]() {
            ++fabric_op_epoch_;
            say("Web UI URL: " + auth_server_text_);
        });
        add("srv.reboot", "Safe Reboot", Kind::Button, 2, { x + 396, y, 132, bh }, [this]() {
            std::string err;
            if (e_.server().can_manage_users()) (void)e_.server().request_server_power("reboot", err);
            ++fabric_op_epoch_;
            say(e_.server().can_manage_users() ? "Safe Reboot requested" : "Admin role required for server power");
        });
    }

    /* ================= zone 3: ULAC-256 codec & sync deck ================= */
    {
        const float x = z3_.x + 110, bh = 24;
        float y = z3_.y + 30;
        const std::vector<std::string> chs{ "2", "8", "16", "32", "64", "128", "256" };
        float xe = segs("codec.channels", 3, x, y, 46, bh, chs, [this, chs](size_t i) { cfg_.channels = static_cast<uint16_t>(std::stoi(chs[i])); apply(); },
                        [this, chs](size_t i) { return cfg_.channels == std::stoi(chs[i]); });
        add("codec.channels.minus", "-1", Kind::Button, 3, { xe + 10, y, 34, bh }, [this]() { if (cfg_.channels > 2u) { --cfg_.channels; apply(); } });
        add("codec.channels.plus", "+1", Kind::Button, 3, { xe + 48, y, 34, bh }, [this]() { if (cfg_.channels < 256u) { ++cfg_.channels; apply(); } });
        y += bh + 6;
        xe = segs("codec.rate", 3, x, y, 62, bh, { "48 kHz", "96 kHz" }, [this](size_t i) { cfg_.sample_rate = i == 0u ? 48000u : 96000u; apply(); },
                  [this](size_t i) { return cfg_.sample_rate == (i == 0u ? 48000u : 96000u); });
        segs("codec.depth", 3, xe + 30, y, 62, bh, { "16-bit", "24-bit" }, [this](size_t i) { cfg_.bit_depth = i == 0u ? 16u : 24u; apply(); },
             [this](size_t i) { return cfg_.bit_depth == (i == 0u ? 16u : 24u); });
        y += bh + 6;
        segs("codec.profile", 3, x, y, 76, bh, { "L0", "L1", "L2", "L3", "ADAPTIVE" }, [this](size_t i) { cfg_.quality = static_cast<Quality>(i); apply(); },
             [this](size_t i) { return cfg_.quality == static_cast<Quality>(i); });
        y += bh + 6;
        segs("codec.transport", 3, x, y, 118, bh, { "ETH 1472", "WI-FI 1200", "JUMBO 8900" },
             [this](size_t i) { cfg_.transport = static_cast<Transport>(i); apply(); },
             [this](size_t i) { return cfg_.transport == static_cast<Transport>(i); });
        y += bh + 6;
        segs("codec.fec", 3, x, y, 82, bh, { "OFF", "RAID-6 6.25%", "K 12.5%", "K 25%", "K 33%", "GHOST" },
             [this](size_t i) { cfg_.fec = static_cast<Fec>(i); apply(); }, [this](size_t i) { return cfg_.fec == static_cast<Fec>(i); });
        y += bh + 6;
        xe = segs("sync.buffer", 3, x, y, 86, bh, { "LOCKED", "ADAPTIVE" }, [this](size_t i) { cfg_.buffer = static_cast<BufferMode>(i); apply(); },
                  [this](size_t i) { return cfg_.buffer == static_cast<BufferMode>(i); });
        add("sync.buffer.minus", "-1 ms", Kind::Button, 3, { xe + 10, y, 52, bh }, [this]() { cfg_.buffer_ms = std::max(2.0, cfg_.buffer_ms - 1.0); apply(); });
        add("sync.buffer.plus", "+1 ms", Kind::Button, 3, { xe + 122, y, 52, bh }, [this]() { cfg_.buffer_ms = std::min(20.0, cfg_.buffer_ms + 1.0); apply(); });
        add("sync.autocal", "AUTO-CALIBRATE 3 s", Kind::Button, 3, { xe + 180, y, 150, bh }, [this]() {
            if (e_.request_auto_calibrate()) say("Auto-Calibrate: measuring the arrival jitter for 3 s");
            else say("Auto-Calibrate needs RX or DUPLEX with a LOCKED buffer");
        });
        y += bh + 6;
        xe = segs("sync.asrc", 3, x, y, 110, bh, { "AUTO PI-PLL", "1:1 BYPASS" }, [this](size_t i) { cfg_.asrc = static_cast<AsrcMode>(i); apply(); },
                  [this](size_t i) { return cfg_.asrc == static_cast<AsrcMode>(i); });
        y += bh + 6;
        xe = segs("threads.tx", 3, x, y, 30, bh, { "1", "2", "3", "4" }, [this](size_t i) { cfg_.tx_threads = static_cast<uint8_t>(i + 1u); apply(); },
                  [this](size_t i) { return cfg_.tx_threads == i + 1u; });
        segs("threads.rx", 3, xe + 60, y, 30, bh, { "1", "2", "3", "4" }, [this](size_t i) { cfg_.rx_threads = static_cast<uint8_t>(i + 1u); apply(); },
             [this](size_t i) { return cfg_.rx_threads == i + 1u; });
        y += bh + 6;
        const int steps[4] = { -10, -1, 1, 10 };
        const char *sl[4] = { "-10", "-1", "+1", "+10" };
        for (int i = 0; i < 4; ++i)
            add(std::string("sync.avdelay.") + sl[i], sl[i], Kind::Button, 3, { x + i * 46.f + (i >= 2 ? 64.f : 0.f), y, 42, bh }, [this, i, steps]() {
                const int v = static_cast<int>(cfg_.av_delay_ms) + steps[i];
                cfg_.av_delay_ms = static_cast<uint32_t>(std::clamp(v, 0, 500));
                apply();
            });
        add("net.port.field", "Port", Kind::Field, 3, { x + 330, y, 90, bh }, [this]() { focus_ = "net.port.field"; });
        y += bh + 6;
        /* v1.2.0-unified Built-in LAN MIDI2 (:50215) Hub Bridge */
        add("midi.bridge", "MIDI :50215", Kind::Toggle, 3, { x, y, 82, bh },
            [this]() { cfg_.midi_bridge = !cfg_.midi_bridge; apply(); },
            [this]() { return cfg_.midi_bridge; });
        segs("midi.mode", 3, x + 86, y, 74, bh, { "DIRECT", "AUD-SYNC" },
             [this](size_t i) { cfg_.midi_mode = i == 0u ? MidiBridgeMode::Direct : MidiBridgeMode::AudioSynced; apply(); },
             [this](size_t i) { return cfg_.midi_mode == (i == 0u ? MidiBridgeMode::Direct : MidiBridgeMode::AudioSynced); });
        add("midi.hmac", "HMAC", Kind::Toggle, 3, { x + 242, y, 56, bh },
            [this]() { cfg_.midi_require_hmac = !cfg_.midi_require_hmac; apply(); },
            [this]() { return cfg_.midi_require_hmac; });
        add("midi.in", "MIDI IN", Kind::Button, 3, { x + 302, y, 114, bh }, [this]() {
            midi_ins_ = LanMidiBridge::list_inputs();
            std::vector<std::string> opts{ "auto", "off" };
            opts.insert(opts.end(), midi_ins_.begin(), midi_ins_.end());
            midi_in_idx_ = (midi_in_idx_ + 1u) % opts.size();
            cfg_.midi_port_in = opts[midi_in_idx_];
            apply();
            say("MIDI IN: " + cfg_.midi_port_in);
        });
        add("midi.out", "MIDI OUT", Kind::Button, 3, { x + 420, y, 114, bh }, [this]() {
            midi_outs_ = LanMidiBridge::list_outputs();
            std::vector<std::string> opts{ "auto", "off" };
            opts.insert(opts.end(), midi_outs_.begin(), midi_outs_.end());
            midi_out_idx_ = (midi_out_idx_ + 1u) % opts.size();
            cfg_.midi_port_out = opts[midi_out_idx_];
            apply();
            say("MIDI OUT: " + cfg_.midi_port_out);
        });
        y += bh + 6;
        /* v1.2.0-unified Personal Stage Monitor CIEM2 (:50212, 0.50 ms 24-sample + Twin-Tail) & CSPL2 Names */
        add("iem.enable", "CIEM2 :50212", Kind::Toggle, 3, { x, y, 96, bh },
            [this]() { cfg_.iem_bus = (cfg_.iem_bus == 0u ? 1u : 0u); apply(); },
            [this]() { return cfg_.iem_bus > 0u; });
        add("iem.bus.minus", "-", Kind::Button, 3, { x + 100, y, 32, bh }, [this]() {
            cfg_.iem_bus = (cfg_.iem_bus <= 1u) ? 16u : static_cast<uint8_t>(cfg_.iem_bus - 1u);
            apply();
        });
        add("iem.bus.plus", "+", Kind::Button, 3, { x + 216, y, 32, bh }, [this]() {
            cfg_.iem_bus = (cfg_.iem_bus >= 16u) ? 1u : static_cast<uint8_t>(cfg_.iem_bus + 1u);
            apply();
        });
        add("midi.mcast", "MCAST .215", Kind::Toggle, 3, { x + 256, y, 90, bh },
            [this]() { cfg_.midi_multicast = !cfg_.midi_multicast; apply(); },
            [this]() { return cfg_.midi_multicast; });
        add("cspl2.sync", "CSPL2 Names", Kind::Toggle, 3, { x + 350, y, 114, bh },
            [this]() { cfg_.cspl2_sync = !cfg_.cspl2_sync; apply(); },
            [this]() { return cfg_.cspl2_sync; });
    }

    /* ================= zone 4: meter bridge & health strip ================= */
    {
        const float x = z4_.x + 12, y = z4_.y + 8, bh = 22;
        float xe = segs("meters.view", 4, x + 110, y, 70, bh, { "16x16", "8x32", "BANKS" }, [this](size_t i) { meter_view_ = static_cast<int>(i); },
                        [this](size_t i) { return meter_view_ == static_cast<int>(i); });
        xe = segs("meters.side", 4, xe + 20, y, 60, bh, { "TX", "RX" }, [this](size_t i) { meters_tx_ = i == 0u; },
                  [this](size_t i) { return meters_tx_ == (i == 0u); });
        add("meters.peakreset", "PEAK RESET", Kind::Button, 4, { xe + 20, y, 100, bh }, [this]() { e_.reset_peaks(); say("peak hold reset"); });
    }
}

/* ------------------------------------------------------------------------------------------------- */

bool StudioUi::click(float x, float y) {
    for (auto &c : controls_) {
        if (!c.rect.contains(x, y)) continue;
        if (c.kind != Kind::Field) focus_.clear();
        /* the action may rebuild the layout (bank size, page): run a copy and do not touch `c` afterwards */
        const std::function<void()> act = c.action;
        if (act) act();
        return true;
    }
    focus_.clear();
    return false;
}

bool StudioUi::press(const std::string &id) {
    for (const auto &c : controls_)
        if (c.id == id) return click(c.rect.x + c.rect.w * 0.5f, c.rect.y + c.rect.h * 0.5f);
    return false;
}

void StudioUi::key_text(const std::string &t) {
    if (focus_ == "peer.field") peer_text_ += t;
    else if (focus_ == "name.field") name_text_ += t;
    else if (focus_ == "auth.server.field") auth_server_text_ += t;
    else if (focus_ == "auth.user.field") auth_user_text_ += t;
    else if (focus_ == "auth.pass.field") auth_pass_text_ += t;
    else if (focus_ == "net.port.field") {
        std::string s = std::to_string(cfg_.listen_port);
        for (char ch : t) if (ch >= '0' && ch <= '9') s += ch;
        if (s.size() > 5u) s = s.substr(s.size() - 5u);
        const long v = std::strtol(s.c_str(), nullptr, 10);
        if (v > 0 && v < 65536) cfg_.listen_port = static_cast<uint16_t>(v);
    }
}

void StudioUi::key_backspace() {
    if (focus_ == "peer.field" && !peer_text_.empty()) peer_text_.pop_back();
    else if (focus_ == "name.field" && !name_text_.empty()) name_text_.pop_back();
    else if (focus_ == "auth.server.field" && !auth_server_text_.empty()) auth_server_text_.pop_back();
    else if (focus_ == "auth.user.field" && !auth_user_text_.empty()) auth_user_text_.pop_back();
    else if (focus_ == "auth.pass.field" && !auth_pass_text_.empty()) auth_pass_text_.pop_back();
    else if (focus_ == "net.port.field") cfg_.listen_port = static_cast<uint16_t>(cfg_.listen_port / 10u);
}

void StudioUi::key_enter() {
    if (focus_ == "peer.field") {
        std::string ip = peer_text_;
        uint16_t port = cfg_.peer_port;
        const size_t colon = ip.find(':');
        if (colon != std::string::npos) { port = static_cast<uint16_t>(std::atoi(ip.c_str() + colon + 1)); ip.resize(colon); }
        cfg_.peer_ip = ip;
        cfg_.peer_port = port == 0u ? 50210u : port;
        say("peer " + cfg_.peer_ip + ":" + std::to_string(cfg_.peer_port));
    } else if (focus_ == "name.field") {
        cfg_.node_name = name_text_;
        say("node name: " + (name_text_.empty() ? host_name() : name_text_));
    } else if (focus_ == "net.port.field") {
        say("listen port " + std::to_string(cfg_.listen_port));
    }
    if (!focus_.empty()) apply();
    focus_.clear();
}

void StudioUi::key_escape() { focus_.clear(); }

std::string StudioUi::fingerprint() const {
    std::string f = preset_to_text(e_.config(), e_.tx_patch().snapshot(), e_.rx_patch().snapshot());
    f += "|ui " + preset_to_text(cfg_, PatchMap{}, PatchMap{});
    f += "|epoch " + std::to_string(e_.control_epoch()) + " run " + std::to_string(e_.running() ? 1 : 0);
    f += "|txrev " + std::to_string(e_.tx_patch().revision()) + " rxrev " + std::to_string(e_.rx_patch().revision());
    f += "|focus " + focus_ + "|toast " + toast_ + "|view " + std::to_string(meter_view_) + " side " + std::to_string(meters_tx_ ? 1 : 0);
    f += "|bank " + std::to_string(bank_) + " page " + std::to_string(dst_page_) + " prx " + std::to_string(patch_rx_ ? 1 : 0);
    f += "|dev " + std::to_string(device_idx_) + " pout " + std::to_string(primary_out_idx_) +
         " min " + std::to_string(midi_in_idx_) + " mout " + std::to_string(midi_out_idx_) +
         " peer " + peer_text_ + " name " + name_text_;
    f += "|fab " + std::to_string(fabric_view_ ? 1 : 0) + " rt " + std::to_string(auth_req_tab_ ? 1 : 0) +
         " op " + std::to_string(fabric_op_epoch_) + " au " + auth_user_text_ + " as " + auth_server_text_;
    return f;
}

void StudioUi::tick() {
    ++frames_;
    st_ = e_.status();
    e_.meters(meters_, meters_tx_);
    if (toast_ticks_ > 0 && --toast_ticks_ == 0) toast_.clear();
    if (++list_ticks_ >= 60) { list_ticks_ = 0; peers_ = e_.peers(); }
    if (focus_.empty()) {
        /* reflect changes made by the engine (Auto-Calibrate writes buffer_ms) */
        const EngineConfig ec = e_.config();
        cfg_.buffer_ms = ec.buffer_ms;
    }
}

/* ------------------------------------------------------------------------------------------------- */
/* drawing                                                                                           */

void StudioUi::draw_control(Canvas &c, const Control &k) {
    const bool on = k.active ? k.active() : false;
    const bool focus = !focus_.empty() && focus_ == k.id;
    Color bg = on ? kAccent : kPanel2;
    if (k.kind == Kind::Cell) bg = on ? kGreen : Color{ 0.16f, 0.18f, 0.21f, 1.f };
    if (k.id == "session.startstop") bg = on ? kRed : kGreen;
    c.fill(k.rect, bg);
    c.stroke(k.rect, focus ? kAccent : kLine, focus ? 2.f : 1.f);
    std::string label = k.label;
    if (k.id == "session.startstop") label = e_.running() ? "STOP" : "START";
    else if (k.id == "peer.field") label = peer_text_.empty() ? (focus ? "" : "IP:Port") : peer_text_;
    else if (k.id == "name.field") label = name_text_.empty() ? (focus ? "" : host_name()) : name_text_;
    else if (k.id == "net.port.field") label = "port " + std::to_string(cfg_.listen_port);
    else if (k.id == "nic.primary") label = "NIC A: " + (cfg_.primary_nic.empty() ? std::string("any") : cfg_.primary_nic);
    else if (k.id == "nic.secondary") label = "NIC B: " + (cfg_.secondary_nic.empty() ? std::string("off") : cfg_.secondary_nic);
    else if (k.id == "io.device") label = "Device: " + (cfg_.physical_device.empty() ? std::string("system default") : cfg_.physical_device);
    else if (k.id == "auth.server.field") label = auth_server_text_;
    else if (k.id == "auth.user.field") label = auth_user_text_.empty() ? "admin" : auth_user_text_;
    else if (k.id == "auth.pass.field") label = auth_show_pass_ ? auth_pass_text_ : std::string(auth_pass_text_.size(), '*');
    else if (k.id == "midi.in") label = "IN: " + (cfg_.midi_port_in.empty() ? std::string("auto") : cfg_.midi_port_in);
    else if (k.id == "midi.out") label = "OUT: " + (cfg_.midi_port_out.empty() ? std::string("auto") : cfg_.midi_port_out);
    else if (k.id.rfind("peers.node.", 0) == 0) {
        const size_t i = static_cast<size_t>(std::stoi(k.id.substr(11)));
        label = i < peers_.size() ? peers_[i].name + "  " + peers_[i].ip : "-";
    } else if (k.id.rfind("preset.load.", 0) == 0) {
        const size_t i = static_cast<size_t>(std::stoi(k.id.substr(12)));
        label = i < presets_.size() ? presets_[presets_.size() - 1u - i] : "-";
        if (label.size() > 5u && label.compare(label.size() - 5u, 5u, ".clnk") == 0) label.resize(label.size() - 5u);
        if (label.size() > 15u && label.rfind("CrossLink ", 0) == 0) label = label.substr(15); /* "MM-DD HH.MM.SS" */
    }
    if (focus) label += "|";
    if (k.kind == Kind::Cell) return;
    c.text(k.rect, label, k.id == "session.startstop" ? Font::Big : Font::Small, on ? Color{ 1, 1, 1, 1 } : kText, Align::Center);
}

void StudioUi::draw_zone_session(Canvas &c) {
    c.fill(z1_, kPanel);
    c.line(0, z1_.h - 0.5f, w_, z1_.h - 0.5f, kLine);
    c.text({ 12, 10, 190, 28 }, "CrossLink Studio", Font::Big, kText);
    c.text({ 12, 36 - 6, 196, 14 }, "v1.3.1-unified · ULAC-256 v1.9", Font::Small, kDim);
    /* user/server session badge */
    const auto ss = e_.server().session();
    const bool ready = st_.driver_ready;
    c.text({ 1052, 10, 210, 28 },
           ss.connected ? ("User: " + ss.username + " [" + ss.role + "]")
                        : (ready ? ("Driver READY  clients " + std::to_string(st_.driver_io_clients)) : "Local Mode (No Login)"),
           Font::Small, ss.connected ? kGreen : kDim);
    /* main badge */
    const float bx = std::max(990.f, w_ - 470.f);
    const Rect badge{ bx, 46, w_ - 172.f - bx, 62 };
    const EngineState s = st_.state;
    c.fill(badge, kPanel2);
    c.stroke(badge, state_color(s), 2.f);
    std::string b = state_name(s);
    if (s == EngineState::Live && st_.rx_profile > 0u && st_.rx_profile != 0xFFu) b += " L" + std::to_string(st_.rx_profile);
    c.text({ badge.x, badge.y + 4, badge.w, 30 }, b, Font::Big, state_color(s), Align::Center);
    c.text({ badge.x + 6, badge.y + 36, badge.w - 12, 22 }, st_.message, Font::Small, kDim, Align::Center);
}

void StudioUi::draw_zone_patch(Canvas &c) {
    c.fill(z2_, kPanel);
    c.line(z2_.w - 0.5f, z2_.y, z2_.w - 0.5f, z2_.y + z2_.h, kLine);
    c.text({ 12, z2_.y + 6, 400, 20 }, "AUDIO I/O & 256-CH BANK PATCHBAY", Font::Bold, kDim);
    float y = z2_.y + 30;
    for (const char *l : { "INPUT", "OUTPUT", "SIGNAL", "DEVICE" }) { c.text({ 12, y, 70, 24 }, l, Font::Small, kDim); y += 30; }
    c.text({ 12 + 422, y - 30, 66, 24 }, std::to_string(cfg_.physical_channels) + " ch", Font::Small, kText, Align::Center);
    y += 8;
    c.text({ 12, y, 70, 24 }, "PATCH", Font::Small, kDim);
    c.text({ 12 + 178, y, 40, 24 }, "BANK", Font::Small, kDim, Align::Right);
    /* matrix axes */
    const uint32_t nb = 256u / bank_;
    for (const auto &k : controls_) {
        if (k.kind != Kind::Cell) continue;
        if (k.id == "patch.cell.b" + std::to_string(bank_) + ".0.0") {
            c.text({ k.rect.x, k.rect.y - 15, 200, 14 }, "source bank \xE2\x86\x92", Font::Small, kDim);
            c.text({ k.rect.x - 24, k.rect.y, 22, 14 }, "dst", Font::Small, kDim);
        }
    }
    for (const auto &k : controls_) if (k.zone == 2) draw_control(c, k);
    (void)nb;
    /* channel strip header + footer */
    const uint32_t ch0 = dst_page_ * bank_ + 1u;
    const std::string stg_nm = e_.channel_name(ch0 - 1u);
    for (const auto &k : controls_)
        if (k.id == "patch.bank.solo")
            c.text({ k.rect.x + 70, k.rect.y, 300, k.rect.h },
                   "destination ch " + std::to_string(ch0) + "-" + std::to_string(ch0 + bank_ - 1u) +
                   (stg_nm.empty() ? "" : (" [" + stg_nm + "]")) + (patch_rx_ ? " (RX out)" : " (TX in)"),
                   Font::Small, kText);
    const float fy = z2_.y + z2_.h - 26;
    c.text({ 12, fy, 536, 20 },
           "Buffer " + fmt("%.1f ms", cfg_.buffer_ms) + "   Driver clock " + fmt("%+.2f ppm", st_.driver_clock_ppm) + "   DAC clock " +
               fmt("%+.2f ppm", st_.device_clock_ppm) + "   XRUN " + std::to_string(st_.xruns),
           Font::Small, st_.xruns == 0u ? kGreen : kAmber);
}

void StudioUi::draw_zone_codec(Canvas &c) {
    c.fill(z3_, kPanel);
    c.text({ z3_.x + 12, z3_.y + 6, 400, 20 }, "ULAC-256 CODEC & SYNC DECK", Font::Bold, kDim);
    float y = z3_.y + 30;
    for (const char *l : { "CHANNELS", "RATE / DEPTH", "PROFILE", "TRANSPORT", "FEC", "BUFFER", "ASRC", "THREADS TX/RX", "A/V DELAY", "LAN MIDI", "STAGE IEM" }) {
        c.text({ z3_.x + 12, y, 96, 24 }, l, Font::Small, kDim);
        y += 30;
    }
    for (const auto &k : controls_) if (k.zone == 3) draw_control(c, k);
    const float x = z3_.x + 110;
    /* values next to the steppers */
    c.text({ x + 7 * 50 + 90, z3_.y + 30, 80, 24 }, std::to_string(cfg_.channels) + " ch", Font::Bold, kText);
    c.text({ x + 2 * 90 + 66, z3_.y + 30 + 5 * 30, 56, 24 }, fmt("%.0f ms", cfg_.buffer_ms), Font::Bold, kText, Align::Center);
    c.text({ x + 92, z3_.y + 30 + 8 * 30, 60, 24 }, std::to_string(cfg_.av_delay_ms) + " ms", Font::Bold, kText, Align::Center);
    c.text({ x + 4 * 34 + 4, z3_.y + 30 + 7 * 30, 56, 24 }, "RX", Font::Small, kDim, Align::Center);
    c.text({ x + 134, z3_.y + 30 + 10 * 30, 80, 24 },
           cfg_.iem_bus == 0u ? "Aux OFF" : ("Aux " + std::to_string(cfg_.iem_bus) + " 0.5m"),
           Font::Bold, cfg_.iem_bus > 0u ? kGreen : kDim, Align::Center);
    /* live sync readouts */
    const float rx = z3_.x + z3_.w - 210;
    float ry = z3_.y + 34;
    auto row = [&](const std::string &a, const std::string &b, Color col) {
        c.text({ rx, ry, 84, 20 }, a, Font::Small, kDim);
        c.text({ rx + 84, ry, 116, 20 }, b, Font::Mono, col, Align::Right);
        ry += 22;
    };
    row("PI-PLL", st_.pll_active ? fmt("%+.3f ppm", st_.pll_ppm) : std::string("1:1 bypass"), kText);
    row("Fill target", fmt("%.2f ms", st_.fill_target_ms), kText);
    row("Fill cur", fmt("%.2f ms", st_.fill_cur_ms), kText);
    row("Fill min", fmt("%.2f ms", st_.fill_min_ms), kText);
    row("PTP RTT", fmt("%.0f us", st_.rtt_us), kText);
    if (cfg_.mode == Mode::RX) /* no local TX: show the profile of the stream being received */
        row("RX profile", st_.state == EngineState::Live && st_.rx_profile != 0xFFu ? "L" + std::to_string(st_.rx_profile) : "-", kText);
    else
        row("TX profile", "L" + std::to_string(st_.tx_profile) + " FEC " + std::to_string(st_.tx_fec_pct) + "%", kText);
    row("Calibrated", st_.calibrated_ms > 0 ? fmt("%.0f ms", st_.calibrated_ms) : "-", kText);
    row("max_err", std::to_string(st_.rx_max_err), st_.rx_max_err == 0 ? kGreen : kRed);
    row("MIDI TX/RX", std::to_string(st_.midi_bridge.tx_events + st_.midi_tx_events) + "/" +
                      std::to_string(st_.midi_bridge.rx_events + st_.midi_rx_events) + " d" +
                      std::to_string(st_.midi_bridge.rx_dedup + st_.midi_rx_dedup),
        st_.midi_bridge.running ? kGreen : kDim);
    row("CIEM2/CSPL", std::to_string(st_.stagebox.iem_rx_frames) + "/h" +
                      std::to_string(st_.stagebox.iem_twintail_healed) + " n" +
                      std::to_string(st_.stagebox.synced_names_count),
        (st_.stagebox.cspl2_online || st_.stagebox.iem_online) ? kGreen : kDim);
}

void StudioUi::draw_zone_meters(Canvas &c) {
    c.fill(z4_, kBg);
    c.text({ z4_.x + 12, z4_.y + 8, 110, 22 }, "METER BRIDGE", Font::Bold, kDim);
    for (const auto &k : controls_) if (k.zone == 4) draw_control(c, k);
    const uint32_t ch = meters_.channels;
    c.text({ z4_.x + z4_.w - 300, z4_.y + 8, 290, 22 },
           std::to_string(ch) + " ch   silent-skip " + std::to_string(meters_.silent_channels) + " @ 0 bps", Font::Small, kDim, Align::Right);
    const Rect area{ z4_.x + 12, z4_.y + 38, z4_.w - 24, z4_.h - 46 };
    int cols = 16, rows = 16;
    if (meter_view_ == 1) { cols = 32; rows = 8; }
    if (meter_view_ == 2) { cols = 256 / static_cast<int>(bank_); rows = static_cast<int>(bank_); }
    const float cw = area.w / cols, chh = area.h / rows;
    /* batched: background, then bars by colour group */
    static std::vector<Rect> bg, green, amber, red, hold, silent, rms;
    bg.clear(); green.clear(); amber.clear(); red.clear(); hold.clear(); silent.clear(); rms.clear();
    for (uint32_t i = 0; i < 256u; ++i) {
        const int col = meter_view_ == 2 ? static_cast<int>(i / bank_) : static_cast<int>(i % cols);
        const int row = meter_view_ == 2 ? static_cast<int>(i % bank_) : static_cast<int>(i / cols);
        const Rect cell{ area.x + col * cw + 1, area.y + row * chh + 1, cw - 2, chh - 2 };
        if (i >= ch) { bg.push_back(cell); continue; }
        const uint8_t fl = meters_.flags[i];
        if ((fl & kFlagGatedSilent) != 0u) { silent.push_back(cell); continue; }
        bg.push_back(cell);
        /* horizontal bar: -60 dB .. 0 dB */
        auto frac = [](int16_t db10) { return std::clamp((static_cast<float>(db10) + 600.f) / 600.f, 0.f, 1.f); };
        const float pw = cell.w * frac(meters_.peak_db10[i]);
        const Rect bar{ cell.x, cell.y + cell.h * 0.35f, pw, cell.h * 0.65f };
        const Color mc = (fl & kFlagClip) != 0u ? kRed : meter_color(meters_.peak_db10[i]);
        (mc.r == kRed.r ? red : (mc.r == kAmber.r ? amber : green)).push_back(bar);
        rms.push_back({ cell.x, cell.y, cell.w * frac(meters_.rms_db10[i]), cell.h * 0.3f });
        const float hx = cell.x + cell.w * frac(meters_.hold_db10[i]);
        hold.push_back({ std::max(cell.x, hx - 2), cell.y, 2, cell.h });
    }
    c.fill_many(bg.data(), bg.size(), kMeterBg);
    c.fill_many(silent.data(), silent.size(), kSilent);
    c.fill_many(green.data(), green.size(), kGreen);
    c.fill_many(amber.data(), amber.size(), kAmber);
    c.fill_many(red.data(), red.size(), kRed);
    c.fill_many(rms.data(), rms.size(), kAccent);
    c.fill_many(hold.data(), hold.size(), kText);
    /* channel numbers (+ synced CSPL2 stage channel labels) on large cells */
    if (chh >= 16 && cw >= 30)
        for (uint32_t i = 0; i < std::min<uint32_t>(ch, 256u); ++i) {
            const int col = meter_view_ == 2 ? static_cast<int>(i / bank_) : static_cast<int>(i % cols);
            const int row = meter_view_ == 2 ? static_cast<int>(i % bank_) : static_cast<int>(i / cols);
            const std::string snm = e_.channel_name(i);
            const std::string lbl = snm.empty() ? std::to_string(i + 1u) : (std::to_string(i + 1u) + " " + snm);
            c.text({ area.x + col * cw + 3, area.y + row * chh + 1, cw - 4, 12 }, lbl, Font::Small, snm.empty() ? kDim : kText);
        }
}

void StudioUi::draw_zone_fabric_server(Canvas &c) {
    c.fill(z2_, kPanel);
    c.line(z2_.w - 0.5f, z2_.y, z2_.w - 0.5f, z2_.y + z2_.h, kLine);
    const auto ss = e_.server().session();
    c.text({ 12, z2_.y + 6, 520, 20 },
           ss.connected ? ("CHRONOOS SERVER & LAN FABRIC (" + ss.username + " / " + ss.role + ")")
                        : "CHRONOOS SERVER AUTH & CENTRAL LAN FABRIC",
           Font::Bold, ss.connected ? kGreen : kAccent);
    c.text({ 12, z2_.y + 66, 86, 24 }, "SERVER", Font::Small, kDim);
    c.text({ 12, z2_.y + 98, 86, 24 }, "LOGIN", Font::Small, kDim);
    for (const auto &k : controls_) if (k.zone == 2) draw_control(c, k);
    /* Live topology tree preview */
    float ty = z2_.y + 290.f;
    c.text({ 12, ty, 520, 18 }, "CONNECTED LAN NODES & AUDIO DEVICES (" + std::to_string(fabric_nodes_.size()) + ")", Font::Bold, kDim);
    ty += 22.f;
    for (const auto &n : fabric_nodes_) {
        if (ty > z2_.y + z2_.h - 40.f) break;
        c.text({ 14, ty, 520, 16 },
               n.node_id + " (" + n.ip + ") - " + std::to_string(n.devices.size()) + " devices" + (n.is_stagebox ? " [STAGEBOX]" : ""),
               Font::Mono, kText);
        ty += 18.f;
    }
    c.text({ 12, z2_.y + z2_.h - 26, 536, 20 },
           "LUFS-M " + fmt("%.1f", ss.lufs_m) + "   dBTP " + fmt("%.1f", ss.dbtp) +
           "   RT Jitter " + fmt("%.2f us", ss.rt_jitter_max_us) + "   Reqs " + std::to_string(pending_reqs_.size()),
           Font::Small, kAccent);
}

void StudioUi::draw(Canvas &c) {
    c.fill({ 0, 0, w_, h_ }, kBg);
    draw_zone_session(c);
    for (const auto &k : controls_) if (k.zone == 1) draw_control(c, k);
    if (fabric_view_) draw_zone_fabric_server(c);
    else draw_zone_patch(c);
    draw_zone_codec(c);
    draw_zone_meters(c);
    /* health strip */
    const Rect hs{ 0, h_ - 44, w_, 44 };
    c.fill(hs, kPanel);
    c.line(0, hs.y + 0.5f, w_, hs.y + 0.5f, kLine);
    const double mbps = st_.rx_wire_mbps > 0 ? st_.rx_wire_mbps : st_.tx_wire_mbps;
    const double pps = st_.rx_pkt_s > 0 ? st_.rx_pkt_s : st_.tx_pkt_s;
    char b[512], pll[32];
    if (st_.pll_active) std::snprintf(pll, sizeof(pll), "%+.3f ppm", st_.pll_ppm);
    else std::snprintf(pll, sizeof(pll), "1:1 bypass");
    std::snprintf(b, sizeof(b),
                  "Wire %.2f Mbps   %.0f pkt/s   Fill %.2f / %.2f / %.2f ms   PI-PLL %s   PTP RTT %.0f us   Exact %llu   Healed %llu   PLC %llu   "
                  "Underruns %llu   LINK_GAP %llu   CPU %.1f %%   RAM %.1f MB",
                  mbps, pps, st_.fill_min_ms, st_.fill_cur_ms, st_.fill_target_ms, pll, st_.rtt_us, static_cast<unsigned long long>(st_.rx_exact),
                  static_cast<unsigned long long>(st_.rx_healed), static_cast<unsigned long long>(st_.rx_plc_frames), static_cast<unsigned long long>(st_.rx_underruns),
                  static_cast<unsigned long long>(st_.rx_link_gaps), st_.cpu_pct, st_.ram_mb);
    c.text({ 12, hs.y + 6, w_ - 24, 16 }, b, Font::Mono, kText);
    c.text({ 12, hs.y + 24, w_ - 24, 16 }, toast_.empty() ? std::string(st_.message) : toast_, Font::Small, toast_.empty() ? kDim : kAccent);
}

} /* namespace crosslink::ui */
