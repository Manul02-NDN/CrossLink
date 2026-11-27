#include "ui/view_monitoring.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "platform/app_paths.hpp"
#include "ui/studio_icons.hpp"
#include "ui/studio_widgets.hpp"

namespace cls::ui {

namespace {

std::string format_rate_label(int hz) {
    if (hz == 44100) return "44.1 kHz";
    if (hz == 88200) return "88.2 kHz";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d kHz", hz / 1000);
    return buf;
}

bool draw_collapsible_header(ImDrawList* dl, const char* id, IconId icon, const char* title,
                             const char* right_badge, bool* open, float x, float y, float w,
                             const StudioPalette& pal, const StudioFonts& fonts, float s) {
    ImGui::SetCursorScreenPos(ImVec2(x, y));
    if (ImGui::InvisibleButton(id, ImVec2(w, 26.0f * s))) {
        *open = !(*open);
    }
    const bool hov = ImGui::IsItemHovered();
    if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (hov) {
        dl->AddRectFilled(ImVec2(x - 4.0f * s, y), ImVec2(x + w + 4.0f * s, y + 26.0f * s),
                          pal.bg_row_hover, 6.0f * s);
    }

    draw_icon(dl, icon, ImVec2(x + 9.0f * s, y + 13.0f * s), 13.0f * s, pal.text_secondary, 1.4f);
    ImGui::PushFont(fonts.bold, 13.0f * s);
    dl->AddText(ImVec2(x + 25.0f * s, y + 5.0f * s), pal.text_primary, title);
    ImGui::PopFont();

    if (right_badge && right_badge[0]) {
        const float bw = calc_badge_width(right_badge, s);
        ImGui::SetCursorScreenPos(ImVec2(x + w - 22.0f * s - bw, y + 3.5f * s));
        draw_badge(right_badge, pal.bg_pill, pal.text_muted, pal.border_subtle, s);
    }
    draw_icon(dl, *open ? IconId::kChevronDown : IconId::kChevronRight,
              ImVec2(x + w - 9.0f * s, y + 13.0f * s), 10.0f * s, pal.text_muted, 1.4f);
    return *open;
}

bool draw_toggle_row(ImDrawList* dl, const char* id, const char* label, const char* tooltip,
                     bool* val, float x, float& y, float w, const StudioPalette& pal,
                     const StudioFonts& fonts, float s) {
    ImGui::PushFont(fonts.regular, 12.2f * s);
    const std::string lbl = truncate_utf8(label, size_t(std::max(18.0f, (w - 72.0f * s) / (6.6f * s))));
    dl->AddText(ImVec2(x + 24.0f * s, y + 4.0f * s), pal.text_secondary, lbl.c_str());
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(x + w - 38.0f * s, y + 2.0f * s));
    const bool changed = toggle_switch(id, val, pal, s, tooltip);
    y += 30.0f * s;
    return changed;
}

}  // namespace

void render_monitoring_view(AudioServerEngine& engine, UiNavigationState& nav, ModalRequests& modals,
                            const StudioPalette& pal, const StudioFonts& fonts, float s) {
    const auto tel = engine.telemetry();
    const auto hosts = engine.hosts();
    const auto os_audio = engine.os_audio_devices();
    const auto nics = engine.network_adapters();
    const auto l2s = engine.l2_adapters();
    const auto presets = engine.latency_presets();

    float master_db = engine.master_gain_db();
    bool master_mute = engine.master_mute();
    MonitorDspState dsp = engine.monitor_dsp();
    ProtocolSettings cfg = engine.settings();
    UiPreferences prefs = engine.ui_prefs();

    const float pad_x = (nav.bp_lt_680 ? 14.0f : (nav.bp_lt_920 ? 20.0f : 32.0f)) * s;
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float content_w = std::max(360.0f * s, avail_w - pad_x * 2.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImGui::SetCursorPos(ImVec2(pad_x, (nav.bp_short ? 12.0f : 22.0f) * s));
    ImGui::BeginGroup();

    // =========================================================================
    // SECTION 1: CONTROL MIXER (Cue / PFL + Per-Device Strips + Monitor DSP)
    // =========================================================================
    struct MonitorSourceOption {
        std::string key;
        std::string label;
        std::string host_id;
        std::string device_id;
        int channels = 8;
    };
    std::vector<MonitorSourceOption> src_opts;
    src_opts.push_back({"main_mix", "Головна шина (Main Mix)", "", "",
                        std::clamp(cfg.stream_channels, 8, kMaxServerChannels)});
    src_opts.push_back({"aoip_rx", "CrossLink AoIP RX (64 кан.)", "", "",
                        std::clamp(cfg.stream_channels, 8, kMaxServerChannels)});
    for (const auto& h : hosts) {
        if (!h.enabled) continue;
        for (const auto& d : h.devices) {
            if (d.is_midi || !d.enabled) continue;
            const int chs = std::clamp(engine.resolve_device_channel_count(h.id, d.id), 1, 64);
            char buf[192];
            std::snprintf(buf, sizeof(buf), "%s — %s (%d кан.)", h.name.c_str(), d.name.c_str(), chs);
            src_opts.push_back({"dev:" + h.id + ":" + d.id, buf, h.id, d.id, chs});
        }
    }

    int cur_src_idx = 0;
    for (size_t i = 0; i < src_opts.size(); ++i) {
        if (src_opts[i].key == prefs.active_monitor_source) {
            cur_src_idx = int(i);
            break;
        }
    }
    const auto& cur_src = src_opts[size_t(cur_src_idx)];
    const bool is_device_src = !cur_src.device_id.empty();

    std::vector<std::string> out_labels;
    std::vector<std::string> out_uids;
    int cur_out_idx = 0;
    for (const auto& d : os_audio) {
        if (d.output_channels <= 0) continue;
        if (d.uid == prefs.active_monitor_output_uid) cur_out_idx = int(out_uids.size());
        out_labels.push_back(d.name);
        out_uids.push_back(d.uid);
    }
    if (out_labels.empty()) {
        out_labels.push_back("Системний вихід");
        out_uids.push_back("");
    }

    const bool any_dsp_on = dsp.hpf_enabled || dsp.eq_enabled || dsp.comp_enabled || dsp.reverb_enabled;

    {
        const ImVec2 hp = ImGui::GetCursorScreenPos();
        ImGui::PushFont(fonts.bold, (nav.bp_lt_680 ? 20.0f : 24.0f) * s);
        dl->AddText(hp, pal.text_primary, "Контрольний мікшер");
        const float title_w = ImGui::CalcTextSize("Контрольний мікшер").x;
        ImGui::PopFont();

        if (cfg.remote_server_mode && cfg.offload_dsp_to_server && !nav.bp_lt_680) {
            ImGui::SetCursorScreenPos(ImVec2(hp.x + title_w + 10.0f * s, hp.y + 4.0f * s));
            draw_badge("DSP на Main Server", pal.accent_green_bg, pal.accent_green, 0, s);
        }

        ImGui::PushFont(fonts.regular, 12.5f * s);
        dl->AddText(ImVec2(hp.x, hp.y + 30.0f * s), pal.text_muted,
                    "Прослуховування (Cue / PFL) обраного джерела через локальний вихід + Monitor DSP");
        ImGui::PopFont();

        const float ctrl_y = nav.bp_lt_1160 ? (hp.y + 54.0f * s) : (hp.y + 10.0f * s);
        const float rst_w = 104.0f * s;
        const float dsp_w = 78.0f * s;
        const float out_w = std::clamp(content_w * 0.19f, 130.0f * s, 200.0f * s);
        const float src_w = std::clamp(content_w * 0.24f, 150.0f * s, 250.0f * s);

        if (!nav.bp_lt_1160) {
            float rx = hp.x + content_w;
            rx -= rst_w;
            ImGui::SetCursorScreenPos(ImVec2(rx, ctrl_y));
            if (studio_button("##rst_mix", "Скинути мікс", pal, s, IconId::kNone, false, false, 30.0f,
                              104.0f, false, "Повернути всі фейдери в 0.0 дБ та зняти M/S")) {
                if (is_device_src) {
                    engine.reset_device_mixer_strips(cur_src.device_id);
                    engine.set_master_gain_mute(0.0f, false);
                } else {
                    engine.reset_mixer();
                }
                nav.show_toast("Мікшер скинуто до 0.0 дБ");
            }

            rx -= (dsp_w + 8.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rx, ctrl_y));
            if (studio_button("##tog_dsp", any_dsp_on ? "DSP ●" : "DSP", pal, s, IconId::kFx, false,
                              nav.show_monitor_dsp || any_dsp_on, 30.0f, 78.0f, false,
                              "Показати/сховати рек обробки монітора (HPF, EQ, Компресор, Реверб)")) {
                nav.show_monitor_dsp = !nav.show_monitor_dsp;
            }

            rx -= (out_w + 10.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rx, ctrl_y + 2.0f * s));
            ImGui::SetNextItemWidth(out_w);
            if (ImGui::BeginCombo("##mon_out", out_labels[size_t(cur_out_idx)].c_str())) {
                for (size_t i = 0; i < out_labels.size(); ++i) {
                    if (ImGui::Selectable(out_labels[i].c_str(), int(i) == cur_out_idx)) {
                        prefs.active_monitor_output_uid = out_uids[i];
                        engine.set_ui_prefs(prefs);
                    }
                }
                ImGui::EndCombo();
            }
            studio_tooltip("Моніторний аудіовихід цієї робочої станції", pal, s);

            rx -= (src_w + 8.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rx, ctrl_y + 2.0f * s));
            ImGui::SetNextItemWidth(src_w);
            if (ImGui::BeginCombo("##mon_src", cur_src.label.c_str())) {
                for (size_t i = 0; i < src_opts.size(); ++i) {
                    if (ImGui::Selectable(src_opts[i].label.c_str(), int(i) == cur_src_idx)) {
                        prefs.active_monitor_source = src_opts[i].key;
                        nav.mixer_bank = 0;
                        engine.set_ui_prefs(prefs);
                    }
                }
                ImGui::EndCombo();
            }
            studio_tooltip("Джерело контролю (Main Mix, AoIP RX або будь-який активний пристрій мережі)",
                           pal, s);

            ImGui::SetCursorScreenPos(ImVec2(hp.x, hp.y + 56.0f * s));
        } else {
            float cx = hp.x;
            float cy = ctrl_y;
            ImGui::SetCursorScreenPos(ImVec2(cx, cy));
            ImGui::SetNextItemWidth(std::min(src_w, content_w * 0.46f));
            if (ImGui::BeginCombo("##mon_src_m", cur_src.label.c_str())) {
                for (size_t i = 0; i < src_opts.size(); ++i) {
                    if (ImGui::Selectable(src_opts[i].label.c_str(), int(i) == cur_src_idx)) {
                        prefs.active_monitor_source = src_opts[i].key;
                        nav.mixer_bank = 0;
                        engine.set_ui_prefs(prefs);
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine(0, 8.0f * s);
            ImGui::SetNextItemWidth(std::min(out_w, content_w * 0.46f));
            if (ImGui::BeginCombo("##mon_out_m", out_labels[size_t(cur_out_idx)].c_str())) {
                for (size_t i = 0; i < out_labels.size(); ++i) {
                    if (ImGui::Selectable(out_labels[i].c_str(), int(i) == cur_out_idx)) {
                        prefs.active_monitor_output_uid = out_uids[i];
                        engine.set_ui_prefs(prefs);
                    }
                }
                ImGui::EndCombo();
            }
            cy += 34.0f * s;
            ImGui::SetCursorScreenPos(ImVec2(cx, cy));
            if (studio_button("##tog_dsp_m", any_dsp_on ? "DSP ●" : "DSP", pal, s, IconId::kFx, false,
                              nav.show_monitor_dsp || any_dsp_on, 28.0f, 78.0f)) {
                nav.show_monitor_dsp = !nav.show_monitor_dsp;
            }
            ImGui::SameLine(0, 8.0f * s);
            if (studio_button("##rst_mix_m", "Скинути мікс", pal, s, IconId::kNone, false, false, 28.0f)) {
                if (is_device_src) {
                    engine.reset_device_mixer_strips(cur_src.device_id);
                    engine.set_master_gain_mute(0.0f, false);
                } else {
                    engine.reset_mixer();
                }
                nav.show_toast("Мікшер скинуто до 0.0 дБ");
            }
            ImGui::SetCursorScreenPos(ImVec2(hp.x, cy + 38.0f * s));
        }
    }

    // ---- Mixer Deck Card ----
    {
        std::vector<MixerChannel> strips;
        std::vector<std::string> strip_labels;
        if (is_device_src) {
            const auto ch_info = engine.resolve_device_channels(cur_src.host_id, cur_src.device_id);
            const int ch_cnt = std::max(1, int(ch_info.size()));
            strips = engine.device_mixer_strips(cur_src.device_id, ch_cnt);
            for (int i = 0; i < ch_cnt; ++i) {
                if (i < int(ch_info.size()) && !ch_info[size_t(i)].label.empty()) {
                    strip_labels.push_back(ch_info[size_t(i)].label);
                } else {
                    strip_labels.push_back(strips[size_t(i)].name);
                }
            }
        } else {
            strips = engine.mixer_channels();
            const int target_cnt = std::clamp(cur_src.channels, 8, int(strips.size()));
            strips.resize(size_t(target_cnt));
            for (const auto& mc : strips) strip_labels.push_back(mc.name);
        }

        const int total_ch = std::max(1, int(strips.size()));
        const int num_banks = std::clamp((total_ch + 7) / 8, 1, 8);
        nav.mixer_bank = std::clamp(nav.mixer_bank, 0, num_banks - 1);
        const int base_ch = nav.mixer_bank * 8;
        const int visible_ch = std::min(8, total_ch - base_ch);
        const bool show_banks = (total_ch > 8);

        const float meter_h = (nav.bp_short ? 136.0f : (nav.bp_gt_1520 ? 204.0f : 174.0f)) * s;
        const float deck_h = meter_h + (show_banks ? 132.0f : 106.0f) * s;
        const ImVec2 dp = ImGui::GetCursorScreenPos();
        dl->AddRectFilled(dp, ImVec2(dp.x + content_w, dp.y + deck_h), pal.bg_card, 12.0f * s);
        dl->AddRect(dp, ImVec2(dp.x + content_w, dp.y + deck_h), pal.border, 12.0f * s, 0, 1.0f);

        const float master_w = std::clamp(content_w * 0.12f, 84.0f * s, 114.0f * s);
        const float ch_area_w = std::max(240.0f * s, content_w - master_w - 30.0f * s);
        const int slot_cols = std::max(visible_ch, std::min(8, total_ch));
        const float strip_w = ch_area_w / float(std::max(1, slot_cols));

        bool any_solo = false;
        for (const auto& st : strips) {
            if (st.solo) {
                any_solo = true;
                break;
            }
        }

        for (int i = 0; i < visible_ch; ++i) {
            const int ch = base_ch + i;
            MixerChannel mc = strips[size_t(ch)];
            const bool silenced =
                tel.streaming_paused || mc.mute || (any_solo && !mc.solo) || master_mute;
            const float gain_lin = std::pow(10.0f, mc.gain_db / 20.0f);
            float pl = tel.ch_peak_l[size_t(ch % kMaxServerChannels)];
            float pr = tel.ch_peak_r[size_t(ch % kMaxServerChannels)];
            if (silenced) {
                pl = -120.0f;
                pr = -120.0f;
            } else if (pl > -95.0f) {
                pl = std::clamp(pl + 20.0f * std::log10(std::max(0.001f, gain_lin)), -120.0f, 6.0f);
                pr = std::clamp(pr + 20.0f * std::log10(std::max(0.001f, gain_lin)), -120.0f, 6.0f);
            }

            char sid[32];
            std::snprintf(sid, sizeof(sid), "mx_ch_%d", ch);
            ImGui::SetCursorScreenPos(ImVec2(dp.x + 12.0f * s + float(i) * strip_w, dp.y + 12.0f * s));
            const auto res = vertical_fader_strip(sid, strip_labels[size_t(ch)].c_str(), &mc.gain_db,
                                                  &mc.pan, &mc.mute, &mc.solo, pl, pr, false, pal, fonts, s,
                                                  strip_w, meter_h);
            if (res.gain_changed || res.pan_changed || res.mute_toggled || res.solo_toggled) {
                if (is_device_src) engine.set_device_mixer_strip(cur_src.device_id, ch, mc);
                else engine.set_mixer_channel(ch, mc);
            }
            if (res.name_clicked && !is_device_src) {
                modals.open_rename_channel = true;
                modals.rename_channel_idx = ch;
            }
        }

        const float div_x = dp.x + content_w - master_w - 14.0f * s;
        dl->AddLine(ImVec2(div_x, dp.y + 14.0f * s), ImVec2(div_x, dp.y + deck_h - 14.0f * s),
                    pal.border_subtle, 1.0f);

        const float mpl = (tel.streaming_paused || master_mute) ? -120.0f : tel.master_peak_l;
        const float mpr = (tel.streaming_paused || master_mute) ? -120.0f : tel.master_peak_r;
        ImGui::SetCursorScreenPos(ImVec2(div_x + 6.0f * s, dp.y + 12.0f * s));
        const auto mres = vertical_fader_strip("mx_master", "Master", &master_db, nullptr, &master_mute,
                                               nullptr, mpl, mpr, true, pal, fonts, s, master_w, meter_h);
        if (mres.gain_changed || mres.mute_toggled) {
            engine.set_master_gain_mute(master_db, master_mute);
        }

        if (show_banks) {
            float bx = dp.x + 14.0f * s;
            const float by = dp.y + deck_h - 28.0f * s;
            ImGui::PushFont(fonts.mono, 10.5f * s);
            for (int b = 0; b < num_banks; ++b) {
                const int b_start = b * 8 + 1;
                const int b_end = std::min(total_ch, (b + 1) * 8);
                char blbl[20], bid[24];
                std::snprintf(blbl, sizeof(blbl), "%d–%d", b_start, b_end);
                std::snprintf(bid, sizeof(bid), "##mxb_%d", b);
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (studio_button(bid, blbl, pal, s, IconId::kNone, false, nav.mixer_bank == b, 20.0f,
                                  44.0f)) {
                    nav.mixer_bank = b;
                }
                bx += 48.0f * s;
            }
            ImGui::PopFont();
        }

        ImGui::SetCursorScreenPos(dp);
        ImGui::Dummy(ImVec2(content_w, deck_h));
    }

    // ---- Expandable Monitor DSP Rack (HPF + 3-Band EQ + Compressor/Limiter + Spec Reverb) ----
    if (nav.show_monitor_dsp) {
        ImGui::Dummy(ImVec2(1, 10.0f * s));
        const ImVec2 rp = ImGui::GetCursorScreenPos();
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);

        const float rpad = 14.0f * s;
        float ry = rp.y + rpad;
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(rp.x + rpad, ry + 3.0f * s), pal.text_primary,
                    "Monitor DSP-рек (PersonalMonitorBus · HPF / 3-Band EQ / Comp / Limiter -0.5 dBFS)");
        ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(rp.x + content_w - rpad - 96.0f * s, ry));
        bool dsp_changed = false;
        if (ghost_button("##rst_dsp", "Скинути DSP", pal, s, pal.text_secondary, 24.0f)) {
            dsp = MonitorDspState{};
            dsp_changed = true;
            nav.show_toast("Monitor DSP скинуто у нейтральний стан");
        }
        ry += 32.0f * s;
        dl->AddLine(ImVec2(rp.x + rpad, ry), ImVec2(rp.x + content_w - rpad, ry), pal.border_subtle, 1.0f);
        ry += 12.0f * s;

        const int dsp_cols = nav.bp_lt_680 ? 1 : (nav.bp_lt_1160 ? 2 : 4);
        const float col_gap = 12.0f * s;
        const float mw = (content_w - rpad * 2.0f - col_gap * float(dsp_cols - 1)) / float(dsp_cols);
        const float mh = 152.0f * s;

        auto draw_mod_box = [&](int idx, const char* title, const char* tid, bool* en, const char* badge,
                                auto&& body_fn) {
            const int col = idx % dsp_cols;
            const int row = idx / dsp_cols;
            const ImVec2 mp{rp.x + rpad + float(col) * (mw + col_gap),
                            ry + float(row) * (mh + col_gap)};
            dl->AddRectFilled(mp, ImVec2(mp.x + mw, mp.y + mh), pal.bg_row, 9.0f * s);
            dl->AddRect(mp, ImVec2(mp.x + mw, mp.y + mh),
                        *en ? pal.accent_blue_border : pal.border_subtle, 9.0f * s, 0, 1.0f);

            ImGui::PushFont(fonts.bold, 12.5f * s);
            dl->AddText(ImVec2(mp.x + 10.0f * s, mp.y + 9.0f * s), pal.text_primary, title);
            ImGui::PopFont();
            if (badge && badge[0]) {
                const float bw = calc_badge_width(badge, s);
                ImGui::SetCursorScreenPos(ImVec2(mp.x + mw - 48.0f * s - bw, mp.y + 8.0f * s));
                draw_badge(badge, pal.accent_amber_bg, pal.accent_amber, 0, s);
            }
            ImGui::SetCursorScreenPos(ImVec2(mp.x + mw - 42.0f * s, mp.y + 7.0f * s));
            if (toggle_switch(tid, en, pal, s)) dsp_changed = true;

            body_fn(mp.x + 10.0f * s, mp.y + 36.0f * s, mw - 20.0f * s);
        };

        draw_mod_box(0, "HPF Фільтр", "##dsp_hpf", &dsp.hpf_enabled, nullptr,
                     [&](float x, float y, float w) {
                         ImGui::SetCursorScreenPos(ImVec2(x, y));
                         ImGui::SetNextItemWidth(w);
                         dsp_changed |= ImGui::SliderFloat("##hpf_hz", &dsp.hpf_hz, 20.0f, 250.0f,
                                                           "Зріз: %.0f Hz");
                         ImGui::SetCursorScreenPos(ImVec2(x, y + 32.0f * s));
                         if (studio_button("##hpf80", "80 Hz", pal, s, IconId::kNone, false,
                                           dsp.hpf_enabled && std::fabs(dsp.hpf_hz - 80.0f) < 2.0f, 24.0f)) {
                             dsp.hpf_enabled = true;
                             dsp.hpf_hz = 80.0f;
                             dsp_changed = true;
                         }
                         ImGui::SameLine(0, 6.0f * s);
                         if (studio_button("##hpf120", "120 Hz", pal, s, IconId::kNone, false,
                                           dsp.hpf_enabled && std::fabs(dsp.hpf_hz - 120.0f) < 2.0f, 24.0f)) {
                             dsp.hpf_enabled = true;
                             dsp.hpf_hz = 120.0f;
                             dsp_changed = true;
                         }
                         ImGui::PushFont(fonts.regular, 10.5f * s);
                         dl->AddText(ImVec2(x, y + 66.0f * s), pal.text_muted,
                                     "12 дБ/окт. Biquad Butterworth");
                         ImGui::PopFont();
                     });

        draw_mod_box(1, "3-Band EQ", "##dsp_eq", &dsp.eq_enabled, nullptr,
                     [&](float x, float y, float w) {
                         ImGui::SetCursorScreenPos(ImVec2(x, y));
                         ImGui::SetNextItemWidth(w);
                         dsp_changed |= ImGui::SliderFloat("##eq_lo", &dsp.eq_low_db, -12.0f, 12.0f,
                                                           "НЧ: %+.1f дБ");
                         ImGui::SetCursorScreenPos(ImVec2(x, y + 27.0f * s));
                         ImGui::SetNextItemWidth(w * 0.56f);
                         dsp_changed |= ImGui::SliderFloat("##eq_md", &dsp.eq_mid_db, -12.0f, 12.0f,
                                                           "СЧ: %+.1f");
                         ImGui::SameLine(0, 4.0f * s);
                         ImGui::SetNextItemWidth(w * 0.44f - 4.0f * s);
                         dsp_changed |= ImGui::SliderFloat("##eq_mf", &dsp.eq_mid_hz, 250.0f, 4000.0f,
                                                           "%.0f Hz");
                         ImGui::SetCursorScreenPos(ImVec2(x, y + 54.0f * s));
                         ImGui::SetNextItemWidth(w);
                         dsp_changed |= ImGui::SliderFloat("##eq_hi", &dsp.eq_high_db, -12.0f, 12.0f,
                                                           "ВЧ: %+.1f дБ");
                     });

        draw_mod_box(2, "Компресор", "##dsp_cmp", &dsp.comp_enabled, nullptr,
                     [&](float x, float y, float w) {
                         ImGui::SetCursorScreenPos(ImVec2(x, y));
                         ImGui::SetNextItemWidth(w * 0.54f);
                         dsp_changed |= ImGui::SliderFloat("##cmp_th", &dsp.comp_thresh_db, -40.0f, 0.0f,
                                                           "%.0f дБ");
                         ImGui::SameLine(0, 4.0f * s);
                         ImGui::SetNextItemWidth(w * 0.46f - 4.0f * s);
                         dsp_changed |= ImGui::SliderFloat("##cmp_rt", &dsp.comp_ratio, 1.0f, 12.0f,
                                                           "%.1f:1");
                         ImGui::SetCursorScreenPos(ImVec2(x, y + 27.0f * s));
                         ImGui::SetNextItemWidth(w * 0.5f);
                         dsp_changed |= ImGui::SliderFloat("##cmp_at", &dsp.comp_attack_ms, 1.0f, 50.0f,
                                                           "A %.0fмс");
                         ImGui::SameLine(0, 4.0f * s);
                         ImGui::SetNextItemWidth(w * 0.5f - 4.0f * s);
                         dsp_changed |= ImGui::SliderFloat("##cmp_rl", &dsp.comp_release_ms, 20.0f, 500.0f,
                                                           "R %.0fмс");
                         ImGui::SetCursorScreenPos(ImVec2(x, y + 54.0f * s));
                         ImGui::SetNextItemWidth(w);
                         dsp_changed |= ImGui::SliderFloat("##cmp_mk", &dsp.comp_makeup_db, 0.0f, 12.0f,
                                                           "Makeup: +%.1f дБ");
                         char gr_buf[64];
                         std::snprintf(gr_buf, sizeof(gr_buf), "GR: %.1f дБ · Лімітер -0.5 dBFS",
                                       tel.monitor_comp_gr_db);
                         ImGui::PushFont(fonts.mono, 10.0f * s);
                         dl->AddText(ImVec2(x, y + 84.0f * s), pal.text_muted, gr_buf);
                         ImGui::PopFont();
                     });

        draw_mod_box(3, "Реверберація", "##dsp_rev", &dsp.reverb_enabled, "План",
                     [&](float x, float y, float w) {
                         ImGui::SetCursorScreenPos(ImVec2(x, y));
                         ImGui::SetNextItemWidth(w);
                         dsp_changed |= ImGui::SliderFloat("##rev_mix", &dsp.reverb_mix_pct, 0.0f, 100.0f,
                                                           "Mix: %.0f%%");
                         ImGui::PushFont(fonts.regular, 10.5f * s);
                         dl->AddText(ImVec2(x, y + 34.0f * s), pal.text_muted,
                                     "Просторовий IEM-реверб (Зберігається");
                         dl->AddText(ImVec2(x, y + 48.0f * s), pal.text_muted,
                                     "у стані для майбутнього DSP-модуля)");
                         ImGui::PopFont();
                     });

        if (dsp_changed) engine.set_monitor_dsp(dsp);

        const int dsp_rows = (4 + dsp_cols - 1) / dsp_cols;
        const float rack_h = (ry - rp.y) + float(dsp_rows) * mh + float(dsp_rows - 1) * col_gap + rpad;
        dl->ChannelsSetCurrent(0);
        dl->AddRectFilled(rp, ImVec2(rp.x + content_w, rp.y + rack_h), pal.bg_card, 12.0f * s);
        dl->AddRect(rp, ImVec2(rp.x + content_w, rp.y + rack_h), pal.border, 12.0f * s, 0, 1.0f);
        dl->ChannelsMerge();

        ImGui::SetCursorScreenPos(rp);
        ImGui::Dummy(ImVec2(content_w, rack_h));
    }

    ImGui::Dummy(ImVec2(1, 20.0f * s));

    // =========================================================================
    // SECTION 2: NETWORK TELEMETRY (4 KPI Cards + Live Multi-Series Graph)
    // =========================================================================
    {
        const ImVec2 th = ImGui::GetCursorScreenPos();
        ImGui::PushFont(fonts.regular, 14.0f * s);
        dl->AddText(ImVec2(th.x, th.y + 6.0f * s), pal.text_secondary, "Моніторинг мережі та телеметрія");
        ImGui::PopFont();

        const float clr_w = 128.0f * s;
        const float spk_w = 74.0f * s;
        const float tst_w = 104.0f * s;
        const float bw = calc_badge_width(tel.transport_badge.c_str(), s);

        if (!nav.bp_lt_920) {
            float rx = th.x + content_w;
            rx -= clr_w;
            ImGui::SetCursorScreenPos(ImVec2(rx, th.y));
            if (ghost_button("##rst_cnt", "Скинути лічильники", pal, s, pal.text_secondary, 28.0f)) {
                engine.reset_telemetry_counters();
                nav.show_toast("Лічильники втрат, відновлень та XRuns скинуто");
            }

            rx -= (spk_w + 6.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rx, th.y));
            if (studio_button("##sim_spike", "Спайк", pal, s, IconId::kNone, false, false, 28.0f, 74.0f,
                              false, "Зімітувати короткочасний спайк мережі (тест FEC/NACK і графіка)")) {
                engine.simulate_network_spike();
                nav.show_toast("Тестовий спайк мережі: перевірка FEC/NACK і буфера");
            }

            rx -= (tst_w + 6.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rx, th.y));
            if (studio_button("##ch_test", tel.channel_test_active ? "Стоп тесту" : "Тест каналу", pal, s,
                              IconId::kNone, false, tel.channel_test_active, 28.0f, 104.0f, false,
                              "Запустити реальний UDP loopback-тест кодування/декодування CrossLink")) {
                engine.toggle_channel_test();
                nav.show_toast(engine.is_channel_test_active()
                                   ? "Запущено loopback-тест кодування/декодування CrossLink"
                                   : "Тест каналу зупинено");
            }

            rx -= (bw + 10.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rx, th.y + 4.5f * s));
            draw_badge(tel.transport_badge.c_str(),
                       tel.is_native_protocol ? pal.accent_blue_bg : pal.accent_amber_bg,
                       tel.is_native_protocol ? pal.accent_blue : pal.accent_amber,
                       tel.is_native_protocol ? pal.accent_blue_border : 0, s);

            ImGui::SetCursorScreenPos(ImVec2(th.x, th.y + 38.0f * s));
        } else {
            float cy = th.y + 28.0f * s;
            ImGui::SetCursorScreenPos(ImVec2(th.x, cy + 4.0f * s));
            draw_badge(tel.transport_badge.c_str(),
                       tel.is_native_protocol ? pal.accent_blue_bg : pal.accent_amber_bg,
                       tel.is_native_protocol ? pal.accent_blue : pal.accent_amber,
                       tel.is_native_protocol ? pal.accent_blue_border : 0, s);
            cy += 28.0f * s;
            ImGui::SetCursorScreenPos(ImVec2(th.x, cy));
            if (studio_button("##ch_test_m", tel.channel_test_active ? "Стоп тесту" : "Тест каналу", pal,
                              s, IconId::kNone, false, tel.channel_test_active, 26.0f)) {
                engine.toggle_channel_test();
            }
            ImGui::SameLine(0, 6.0f * s);
            if (studio_button("##sim_spike_m", "Спайк", pal, s, IconId::kNone, false, false, 26.0f)) {
                engine.simulate_network_spike();
            }
            ImGui::SameLine(0, 6.0f * s);
            if (ghost_button("##rst_cnt_m", "Скинути", pal, s, pal.text_secondary, 26.0f)) {
                engine.reset_telemetry_counters();
            }
            ImGui::SetCursorScreenPos(ImVec2(th.x, cy + 34.0f * s));
        }
    }

    // ---- 4 KPI Cards (Responsive: 4 cols / 2 cols / 1 col) ----
    {
        const int kpi_cols = nav.bp_lt_680 ? 1 : (nav.bp_lt_1160 ? 2 : 4);
        const float gap = 12.0f * s;
        const float kw = (content_w - gap * float(kpi_cols - 1)) / float(kpi_cols);
        const float kh = 114.0f * s;

        char k1_tr[32], k1_val[32], k1_sub[112];
        std::snprintf(k1_tr, sizeof(k1_tr), "%llu pps",
                      static_cast<unsigned long long>(tel.packets_per_sec));
        std::snprintf(k1_val, sizeof(k1_val), "%.1f", tel.total_mbps);
        std::snprintf(k1_sub, sizeof(k1_sub), "TX %.1f · RX %.1f Мбіт/с · %s", tel.tx_mbps, tel.rx_mbps,
                      tel.codec_short_label.c_str());

        char k2_val[32], k2_sub[112];
        std::snprintf(k2_val, sizeof(k2_val), "%.1f", tel.effective_latency_ms);
        std::snprintf(k2_sub, sizeof(k2_sub), "RTT %.1f мс · Джиттер ±%.2f мс", tel.rtt_ms, tel.jitter_ms);

        char k3_tr[48], k3_val[32], k3_sub[112];
        std::snprintf(k3_tr, sizeof(k3_tr), "%llu/%llu",
                      static_cast<unsigned long long>(tel.packets_lost),
                      static_cast<unsigned long long>(tel.packets_total));
        std::snprintf(k3_val, sizeof(k3_val), "%.2f", tel.loss_pct);
        std::snprintf(k3_sub, sizeof(k3_sub), "Провали: %llu · Відновлено: %llu",
                      static_cast<unsigned long long>(tel.xruns),
                      static_cast<unsigned long long>(tel.packets_recovered));

        // Card 4: Protocol-specific diagnostics across all 7 protocols!
        const char* k4_title = "MasterClock Тактування";
        std::string k4_tr = tel.transport_short;
        bool k4_pill = false;
        char k4_val[32] = "±0";
        const char* k4_unit = "мкс";
        std::string k4_sub = tel.clock_status_line;
        float k4_prog = tel.clock_synced ? 0.92f : 0.25f;
        ImU32 k4_col = tel.clock_synced ? pal.accent_green : pal.accent_blue;

        switch (cfg.transport) {
            case TransportProtocol::kClapV1Udp:
                k4_title = "MasterClock Тактування";
                k4_tr = cfg.fec_and_wifi_redundancy ? "1+1 FEC" : "XOR FEC";
                k4_pill = true;
                if (tel.clock_synced) std::snprintf(k4_val, sizeof(k4_val), "±%.0f", tel.clock_sigma_us);
                else std::snprintf(k4_val, sizeof(k4_val), "±0");
                k4_unit = "мкс";
                k4_sub = tel.clock_status_line;
                k4_prog = tel.clock_synced ? 0.92f : 0.30f;
                k4_col = tel.clock_synced ? pal.accent_green : pal.accent_blue;
                break;
            case TransportProtocol::kGridL2Ethernet:
                k4_title = "CrossLink Grid L2";
                k4_tr = tel.grid_native_available ? "0x88B6 Raw" : "Loopback";
                k4_pill = true;
                std::snprintf(k4_val, sizeof(k4_val), "%d", tel.grid_discovered_nodes);
                k4_unit = "вузл.";
                k4_sub = (tel.grid_clock_locked ? "Clock Lock · " : "Master 1 мс · ") +
                         std::to_string(tel.grid_tx_frames) + " TX кадр.";
                k4_prog = tel.grid_native_available ? 0.95f : 0.45f;
                k4_col = tel.grid_native_available ? pal.accent_green : pal.accent_amber;
                break;
            case TransportProtocol::kPersonalMonitorBus:
                k4_title = "Personal Monitor Bus";
                k4_tr = "UDP 5020";
                k4_pill = true;
                std::snprintf(k4_val, sizeof(k4_val), "%zu/8", tel.monitor_clients.size());
                k4_unit = "IEM";
                k4_sub = "Flow: " + std::to_string(tel.monitor_flow_pkts_tx) + " пак. · Paced: " +
                         std::to_string(tel.monitor_paced_chunks);
                k4_prog = std::clamp(float(tel.monitor_clients.size()) / 8.0f + 0.15f, 0.15f, 1.0f);
                k4_col = pal.accent_teal;
                break;
            case TransportProtocol::kAes67:
                k4_title = "PTPv2 Тактування";
                k4_tr = "План";
                k4_pill = true;
                std::snprintf(k4_val, sizeof(k4_val), "±12");
                k4_unit = "мкс";
                k4_sub = "GM Lock · Multicast 239.69.1.4 · IEEE 1588";
                k4_prog = 0.85f;
                k4_col = pal.accent_amber;
                break;
            case TransportProtocol::kSrtArq:
                k4_title = "SRT ARQ і захист";
                k4_tr = "План";
                k4_pill = true;
                std::snprintf(k4_val, sizeof(k4_val), "99.9");
                k4_unit = "% ACK";
                k4_sub = std::string(cfg.encryption_dtls_enabled ? "AES-128 ON · " : "AES-128 OFF · ") +
                         "Переповтори ARQ";
                k4_prog = 0.88f;
                k4_col = pal.accent_amber;
                break;
            case TransportProtocol::kWebRtc:
                k4_title = "ICE / DTLS-SRTP";
                k4_tr = "План";
                k4_pill = true;
                std::snprintf(k4_val, sizeof(k4_val), "%s", tel.streaming_paused ? "Paused" : "ICE OK");
                k4_unit = "";
                k4_sub = "NAT Host/Srflx · DTLS-SRTP + NACK";
                k4_prog = tel.streaming_paused ? 0.2f : 0.82f;
                k4_col = pal.accent_amber;
                break;
            case TransportProtocol::kThunderboltDirect:
                k4_title = "Шина Thunderbolt / USB";
                k4_tr = "План";
                k4_pill = true;
                std::snprintf(k4_val, sizeof(k4_val), "40");
                k4_unit = "Гбіт/с";
                k4_sub = "Isochronous DMA · Дрейф 0.0 ppm · Без IP";
                k4_prog = 0.96f;
                k4_col = pal.accent_teal;
                break;
        }

        const ImVec2 korigin = ImGui::GetCursorScreenPos();
        auto place_kpi = [&](int idx, auto&& fn) {
            const int c = idx % kpi_cols;
            const int r = idx / kpi_cols;
            ImGui::SetCursorScreenPos(ImVec2(korigin.x + float(c) * (kw + gap),
                                             korigin.y + float(r) * (kh + gap)));
            fn();
        };

        place_kpi(0, [&] {
            draw_kpi_card("kpi_net", "Мережевий трафік", k1_tr, false, k1_val, "Мбіт/с", k1_sub,
                          float(std::clamp(tel.total_mbps / 50.0, 0.04, 1.0)), pal.accent_blue, pal, fonts,
                          s, kw, kh, "Сумарний бітрейт аудіо/MIDI-потоків і швидкість пакетів");
        });
        place_kpi(1, [&] {
            draw_kpi_card("kpi_lat", "Затримка і джиттер", tel.adaptive_mode ? "Авто" : "Фікс.", true,
                          k2_val, "мс", k2_sub,
                          float(std::clamp(tel.effective_latency_ms / 50.0, 0.05, 1.0)), pal.accent_purple,
                          pal, fonts, s, kw, kh, "Ефективна затримка джиттер-буфера, RTT і варіація");
        });
        place_kpi(2, [&] {
            const ImU32 lcol = (tel.loss_pct < 0.2)
                                   ? pal.accent_green
                                   : (tel.loss_pct < 1.5 ? pal.accent_amber : pal.accent_red);
            draw_kpi_card("kpi_loss", "Втрати та провали", k3_tr, false, k3_val, "%", k3_sub,
                          tel.loss_pct < 0.1 ? 1.0f : float(std::clamp(1.0 - tel.loss_pct / 5.0, 0.1, 1.0)),
                          lcol, pal, fonts, s, kw, kh,
                          "Відсоток втрат, кількість провалів (XRuns) і пакетів, відновлених FEC/NACK");
        });
        place_kpi(3, [&] {
            draw_kpi_card("kpi_clk", k4_title, k4_tr.c_str(), k4_pill, k4_val, k4_unit, k4_sub.c_str(),
                          k4_prog, k4_col, pal, fonts, s, kw, kh,
                          "Протоколо-специфічна діагностика активного транспорту");
        });

        const int kpi_rows = (4 + kpi_cols - 1) / kpi_cols;
        ImGui::SetCursorScreenPos(korigin);
        ImGui::Dummy(ImVec2(content_w, float(kpi_rows) * kh + float(kpi_rows - 1) * gap));
    }

    ImGui::Dummy(ImVec2(1, 12.0f * s));
    const float chart_h = (nav.bp_short ? 116.0f : (nav.bp_gt_1520 ? 186.0f : 148.0f)) * s;
    draw_realtime_telemetry_graph(tel, pal, fonts, s, content_w, chart_h);
    ImGui::Dummy(ImVec2(1, 22.0f * s));

    // =========================================================================
    // SECTION 3: TWO-COLUMN SETTINGS ("Якість та затримка" | "Режим передачі")
    // =========================================================================
    {
        const bool stacked = nav.bp_lt_920;
        const float col_gap = 16.0f * s;
        const float col_w = stacked ? content_w : (content_w - col_gap) * 0.5f;
        const float lpad = 16.0f * s;
        const float lin_w = col_w - lpad * 2.0f;
        const ImVec2 sec_origin = ImGui::GetCursorScreenPos();
        bool cfg_changed = false;

        // ---------------------------------------------------------------------
        // LEFT CARD: «Якість та затримка»
        // ---------------------------------------------------------------------
        ImGui::PushFont(fonts.regular, 13.5f * s);
        dl->AddText(sec_origin, pal.text_secondary, "Якість та затримка");
        ImGui::PopFont();

        const ImVec2 lc0{sec_origin.x, sec_origin.y + 26.0f * s};
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);
        float ly = lc0.y + 16.0f * s;

        // Row 1: Формат аудіо (All 6: PCM 16, PCM 24, PCM 32f, FLAC 24 [План], Opus LL, IMA-ADPCM)
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(lc0.x + lpad, ly), pal.text_primary, "Формат аудіо");
        ImGui::PopFont();
        ImGui::PushFont(fonts.regular, 11.5f * s);
        const std::string csub =
            AudioServerEngine::codec_subtitle(cfg.audio_format, cfg.bitrate_kbps_per_ch, cfg.sample_rate);
        dl->AddText(ImVec2(lc0.x + lpad, ly + 19.0f * s), pal.text_muted, csub.c_str());
        ImGui::PopFont();
        ly += 40.0f * s;

        struct FmtPill {
            AudioFormatMode mode;
            const char* label;
            const char* tip;
        };
        static const FmtPill kFmtPills[6] = {
            {AudioFormatMode::kPcm16, "PCM 16", "16-біт без втрат (CD-якість, нативний CrossLink)"},
            {AudioFormatMode::kPcm24, "PCM 24", "24-біт без втрат (студійний стандарт, нативний CrossLink)"},
            {AudioFormatMode::kPcm32f, "PCM 32f", "32-біт Float (майстеринг, нативний CrossLink)"},
            {AudioFormatMode::kFlac24, "FLAC 24",
             "Стиснення 24-біт без втрат (~44% економії · План, нативно використовує PCM 24)"},
            {AudioFormatMode::kOpusLL, "Opus LL",
             "Opus CELT 2.5 мс низької затримки для Wi-Fi / WAN (нативний CrossLink)"},
            {AudioFormatMode::kImaAdpcm, "IMA-ADPCM",
             "Ультралегкий 4/5-біт кодек для 96 kHz / мінімального CPU (нативний CrossLink)"},
        };
        float px = lc0.x + lpad;
        float py = ly;
        for (int i = 0; i < 6; ++i) {
            ImGui::PushFont(fonts.regular, 12.0f * s);
            const float pw = ImGui::CalcTextSize(kFmtPills[i].label).x + 20.0f * s;
            ImGui::PopFont();
            if (px > lc0.x + lpad && px + pw > lc0.x + col_w - lpad) {
                px = lc0.x + lpad;
                py += 32.0f * s;
            }
            char fid[24];
            std::snprintf(fid, sizeof(fid), "##fmt_%d", i);
            ImGui::SetCursorScreenPos(ImVec2(px, py));
            if (studio_button(fid, kFmtPills[i].label, pal, s, IconId::kNone, false,
                              cfg.audio_format == kFmtPills[i].mode, 27.0f, 0.0f, false,
                              kFmtPills[i].tip)) {
                cfg.audio_format = kFmtPills[i].mode;
                cfg_changed = true;
            }
            px += pw + 6.0f * s;
        }
        ly = py + 38.0f * s;
        dl->AddLine(ImVec2(lc0.x + lpad, ly), ImVec2(lc0.x + col_w - lpad, ly), pal.border_subtle, 1.0f);
        ly += 14.0f * s;

        // Row 2: Частота, бітрейт та канали (always visible!)
        const double est_mbps = AudioServerEngine::estimate_bandwidth_mbps(cfg);
        int per_ch_kbps = cfg.bitrate_kbps_per_ch;
        if (cfg.audio_format == AudioFormatMode::kPcm16) per_ch_kbps = (cfg.sample_rate * 16) / 1000;
        else if (cfg.audio_format == AudioFormatMode::kPcm24) per_ch_kbps = (cfg.sample_rate * 24) / 1000;
        else if (cfg.audio_format == AudioFormatMode::kPcm32f) per_ch_kbps = (cfg.sample_rate * 32) / 1000;
        else if (cfg.audio_format == AudioFormatMode::kFlac24)
            per_ch_kbps = int(std::round((cfg.sample_rate * 24.0 * 0.56) / 1000.0));

        const int native_sr = AudioServerEngine::to_native_sample_rate(cfg.sample_rate);
        char br_sub[160];
        if (native_sr != cfg.sample_rate) {
            std::snprintf(br_sub, sizeof(br_sub),
                          "%s · %d кбіт/с/кан. · ~%.1f Мбіт/с (%d кан. · ядро %d kHz)",
                          format_rate_label(cfg.sample_rate).c_str(), per_ch_kbps, est_mbps,
                          cfg.stream_channels, native_sr / 1000);
        } else {
            std::snprintf(br_sub, sizeof(br_sub), "%s · %d кбіт/с/кан. · ~%.1f Мбіт/с (%d кан.)",
                          format_rate_label(cfg.sample_rate).c_str(), per_ch_kbps, est_mbps,
                          cfg.stream_channels);
        }
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(lc0.x + lpad, ly), pal.text_primary, "Частота, бітрейт і канали");
        ImGui::PopFont();
        ImGui::PushFont(fonts.regular, 11.2f * s);
        dl->AddText(ImVec2(lc0.x + lpad, ly + 19.0f * s), pal.text_muted, br_sub);
        ImGui::PopFont();
        ly += 40.0f * s;

        const float combo_gap = 8.0f * s;
        const float sr_w = std::clamp(lin_w * 0.26f, 84.0f * s, 116.0f * s);
        const float ch_w = std::clamp(lin_w * 0.26f, 84.0f * s, 116.0f * s);
        const float br_w = std::max(110.0f * s, lin_w - sr_w - ch_w - combo_gap * 2.0f);

        // Sample Rate (44.1 / 48 / 96 / 192 kHz)
        ImGui::SetCursorScreenPos(ImVec2(lc0.x + lpad, ly));
        ImGui::SetNextItemWidth(sr_w);
        static const int kRatesHz[4] = {44100, 48000, 96000, 192000};
        static const char* kRateLbls[4] = {"44.1 kHz", "48 kHz", "96 kHz", "192 kHz"};
        int sr_i = 1;
        for (int i = 0; i < 4; ++i) {
            if (kRatesHz[i] == cfg.sample_rate) sr_i = i;
        }
        if (ImGui::Combo("##sr_sel", &sr_i, kRateLbls, 4)) {
            cfg.sample_rate = kRatesHz[sr_i];
            cfg_changed = true;
        }
        studio_tooltip("Частота дискретизації мережі (48/96 kHz нативні; 44.1/192 kHz — план)", pal, s);

        // Bitrate (Lossless Auto with quick switch to Opus, or Opus/ADPCM 64..320 kbps)
        ImGui::SetCursorScreenPos(ImVec2(lc0.x + lpad + sr_w + combo_gap, ly));
        ImGui::SetNextItemWidth(br_w);
        const bool is_compressed = (cfg.audio_format == AudioFormatMode::kOpusLL ||
                                    cfg.audio_format == AudioFormatMode::kImaAdpcm);
        char br_preview[64];
        if (!is_compressed) {
            std::snprintf(br_preview, sizeof(br_preview), "Авто (%d кбіт/с)", per_ch_kbps);
        } else {
            std::snprintf(br_preview, sizeof(br_preview), "%d кбіт/с/кан.", cfg.bitrate_kbps_per_ch);
        }
        static const int kBrs[6] = {320, 256, 192, 128, 96, 64};
        if (ImGui::BeginCombo("##br_sel", br_preview)) {
            if (!is_compressed) {
                ImGui::Selectable("Авто (Без втрат)", true);
                ImGui::Separator();
                for (int b : kBrs) {
                    char bl[48];
                    std::snprintf(bl, sizeof(bl), "Opus %d кбіт/с%s", b, b == 320 ? " (План)" : "");
                    if (ImGui::Selectable(bl, false)) {
                        cfg.audio_format = AudioFormatMode::kOpusLL;
                        cfg.bitrate_kbps_per_ch = b;
                        cfg_changed = true;
                    }
                }
            } else {
                for (int b : kBrs) {
                    char bl[48];
                    std::snprintf(bl, sizeof(bl), "%d кбіт/с/кан.%s", b, b == 320 ? " (План)" : "");
                    if (ImGui::Selectable(bl, cfg.bitrate_kbps_per_ch == b)) {
                        cfg.bitrate_kbps_per_ch = b;
                        cfg_changed = true;
                    }
                }
                ImGui::Separator();
                if (ImGui::Selectable("Без втрат (PCM 24)", false)) {
                    cfg.audio_format = AudioFormatMode::kPcm24;
                    cfg_changed = true;
                }
            }
            ImGui::EndCombo();
        }
        studio_tooltip("Цільовий бітрейт на канал для Opus/ADPCM або авторозрахунок для Lossless", pal, s);

        // Stream Channels (2..64, plus 128/256 when Grid L2)
        ImGui::SetCursorScreenPos(ImVec2(lc0.x + lpad + sr_w + br_w + combo_gap * 2.0f, ly));
        ImGui::SetNextItemWidth(ch_w);
        static const int kChCounts[7] = {2, 8, 16, 32, 64, 128, 256};
        static const char* kChLbls[7] = {"2 кан.", "8 кан.", "16 кан.", "32 кан.", "64 кан.",
                                         "128 кан.", "256 кан."};
        const int ch_opt_cnt = (cfg.transport == TransportProtocol::kGridL2Ethernet) ? 7 : 5;
        int ci = 2;
        for (int i = 0; i < ch_opt_cnt; ++i) {
            if (kChCounts[i] == cfg.stream_channels) ci = i;
        }
        if (ImGui::Combo("##ch_cnt", &ci, kChLbls, ch_opt_cnt)) {
            cfg.stream_channels = kChCounts[ci];
            cfg_changed = true;
        }
        studio_tooltip("Кількість аудіоканалів у потоці (2–64 у CLAP v1, до 256 у Grid L2)", pal, s);

        ly += 38.0f * s;
        dl->AddLine(ImVec2(lc0.x + lpad, ly), ImVec2(lc0.x + col_w - lpad, ly), pal.border_subtle, 1.0f);
        ly += 14.0f * s;

        // Row 3: Режим затримки (Авто | Фіксована)
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(lc0.x + lpad, ly), pal.text_primary, "Режим затримки");
        ImGui::PopFont();
        ImGui::PushFont(fonts.regular, 11.2f * s);
        const std::string ladder = AudioServerEngine::reliability_ladder_desc(cfg.buffer_latency_ms);
        dl->AddText(ImVec2(lc0.x + lpad, ly + 19.0f * s), pal.text_muted, ladder.c_str());
        ImGui::PopFont();

        static const char* kLatModes[2] = {"Авто", "Фіксована"};
        int lm = int(cfg.latency_mode);
        const float lm_w = calc_segmented_width(kLatModes, 2, s);
        ImGui::SetCursorScreenPos(ImVec2(lc0.x + col_w - lpad - lm_w, ly + 2.0f * s));
        if (segmented_control("##lat_mode", kLatModes, 2, &lm, pal, s, nullptr, 28.0f)) {
            cfg.latency_mode = LatencyMode(lm);
            cfg_changed = true;
        }
        ly += 48.0f * s;
        dl->AddLine(ImVec2(lc0.x + lpad, ly), ImVec2(lc0.x + col_w - lpad, ly), pal.border_subtle, 1.0f);
        ly += 14.0f * s;

        // Row 4: Затримка буфера (slider + exact 1 ms ▲/▼ stepper)
        char buf_sub[96];
        std::snprintf(buf_sub, sizeof(buf_sub), "Буфер %.1f мс · MIDI %.1f мс",
                      tel.effective_latency_ms, tel.midi_latency_ms);
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(lc0.x + lpad, ly), pal.text_primary, "Затримка буфера");
        ImGui::PopFont();
        ImGui::PushFont(fonts.regular, 11.2f * s);
        dl->AddText(ImVec2(lc0.x + lpad, ly + 19.0f * s), pal.text_muted, buf_sub);
        ImGui::PopFont();

        const float step_w = 88.0f * s;
        const float slid_w = std::clamp(lin_w - step_w - 190.0f * s, 90.0f * s, 210.0f * s);
        ImGui::SetCursorScreenPos(ImVec2(lc0.x + col_w - lpad - step_w - 10.0f * s - slid_w, ly + 7.0f * s));
        if (studio_slider_int("##buf_slid", &cfg.buffer_latency_ms, 1, 2000, pal, s, slid_w)) {
            cfg_changed = true;
        }
        ImGui::SetCursorScreenPos(ImVec2(lc0.x + col_w - lpad - step_w, ly + 2.0f * s));
        if (latency_stepper("##buf_step", &cfg.buffer_latency_ms, 1, 2000, pal, fonts, s)) {
            cfg_changed = true;
        }
        ly += 48.0f * s;
        dl->AddLine(ImVec2(lc0.x + lpad, ly), ImVec2(lc0.x + col_w - lpad, ly), pal.border_subtle, 1.0f);
        ly += 14.0f * s;

        // Row 5: Пресети затримки (user CRUD chips + "+ Пресет")
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(lc0.x + lpad, ly + 3.0f * s), pal.text_primary, "Пресети затримки");
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(lc0.x + col_w - lpad - 86.0f * s, ly));
        if (studio_button("##add_preset_btn", "Пресет", pal, s, IconId::kPlus, false, false, 26.0f, 86.0f,
                          false, "Зберегти новий іменований пресет затримки")) {
            modals.open_add_preset = true;
        }
        ly += 34.0f * s;

        float cx = lc0.x + lpad;
        float cy = ly;
        std::string apply_preset_id;
        std::string del_preset_id;
        for (size_t i = 0; i < presets.size(); ++i) {
            const auto& pr = presets[i];
            const float cw = calc_preset_chip_width(pr.name.c_str(), pr.latency_ms, s);
            if (cx > lc0.x + lpad && cx + cw > lc0.x + col_w - lpad) {
                cx = lc0.x + lpad;
                cy += 30.0f * s;
            }
            const bool active =
                (cfg.buffer_latency_ms == pr.latency_ms && cfg.latency_mode == pr.mode);
            char pid[32];
            std::snprintf(pid, sizeof(pid), "##pr_%zu", i);
            ImGui::SetCursorScreenPos(ImVec2(cx, cy));
            bool clicked = false, del = false;
            preset_chip(pid, pr.name.c_str(), pr.latency_ms, active, pal, s, &clicked, &del);
            if (clicked) apply_preset_id = pr.id;
            if (del) del_preset_id = pr.id;
            cx += cw + 6.0f * s;
        }
        if (!apply_preset_id.empty()) {
            engine.apply_latency_preset(apply_preset_id);
            cfg = engine.settings();
            nav.show_toast("Пресет затримки застосовано");
        }
        if (!del_preset_id.empty()) {
            engine.remove_latency_preset(del_preset_id);
            nav.show_toast("Пресет затримки видалено");
        }
        ly = cy + 36.0f * s;
        dl->AddLine(ImVec2(lc0.x + lpad, ly), ImVec2(lc0.x + col_w - lpad, ly), pal.border_subtle, 1.0f);
        ly += 12.0f * s;

        // Collapsible: Аудіобуфер, SHM та Система
        if (draw_collapsible_header(dl, "##sys_hdr", IconId::kSliders, "Аудіобуфер, SHM та Система",
                                    tel.simd_info.c_str(), &nav.show_system_section, lc0.x + lpad, ly,
                                    lin_w, pal, fonts, s)) {
            ly += 30.0f * s;

            ImGui::PushFont(fonts.regular, 12.2f * s);
            dl->AddText(ImVec2(lc0.x + lpad + 24.0f * s, ly + 5.0f * s), pal.text_secondary,
                        "Блок матриці (семпли)");
            ImGui::PopFont();
            static const int kBufs[3] = {128, 256, 512};
            static const char* kBufLbls[3] = {"128", "256", "512"};
            int bi = (cfg.matrix_buffer_frames == 128) ? 0 : (cfg.matrix_buffer_frames == 512 ? 2 : 1);
            const float bw_seg = calc_segmented_width(kBufLbls, 3, s);
            ImGui::SetCursorScreenPos(ImVec2(lc0.x + col_w - lpad - bw_seg, ly));
            if (segmented_control("##mx_buf", kBufLbls, 3, &bi, pal, s, nullptr, 26.0f)) {
                cfg.matrix_buffer_frames = kBufs[bi];
                cfg_changed = true;
            }
            ly += 34.0f * s;

            cfg_changed |= draw_toggle_row(dl, "##simd_en", "CPU SIMD прискорення DSP/кодеків",
                                           "Апаратне прискорення NEON / AVX2 / SSE4.2", &cfg.simd_enabled,
                                           lc0.x + lpad, ly, lin_w, pal, fonts, s);

            ImGui::PushFont(fonts.regular, 11.5f * s);
            dl->AddText(ImVec2(lc0.x + lpad + 24.0f * s, ly + 3.0f * s), pal.text_muted,
                        "SHM DAW Bus (CrossLinkAudioBus_v1):");
            ImGui::PopFont();
            const char* shm_txt = tel.shm_driver_connected ? "Підключено" : "Очікування DAW";
            const float shm_w = calc_badge_width(shm_txt, s);
            ImGui::SetCursorScreenPos(ImVec2(lc0.x + col_w - lpad - shm_w, ly));
            draw_badge(shm_txt, tel.shm_driver_connected ? pal.accent_green_bg : pal.bg_pill,
                       tel.shm_driver_connected ? pal.accent_green : pal.text_muted, 0, s);
            ly += 28.0f * s;

            // State persistence buttons
            ImGui::SetCursorScreenPos(ImVec2(lc0.x + lpad + 24.0f * s, ly));
            if (studio_button("##save_cfg", "Зберегти", pal, s, IconId::kCheck, false, false, 26.0f)) {
                if (engine.save_state()) nav.show_toast("Конфігурацію збережено");
            }
            ImGui::SameLine(0, 6.0f * s);
            const auto export_path = get_config_dir() / "crosslink_export.json";
            if (studio_button("##exp_cfg", "Експорт JSON", pal, s, IconId::kNone, false, false, 26.0f)) {
                if (engine.export_state_to(export_path)) {
                    nav.show_toast("Експортовано: " + export_path.filename().string());
                } else {
                    nav.show_toast("Помилка експорту JSON", true);
                }
            }
            ImGui::SameLine(0, 6.0f * s);
            if (studio_button("##imp_cfg", "Імпорт JSON", pal, s, IconId::kNone, false, false, 26.0f)) {
                if (engine.import_state_from(export_path)) {
                    cfg = engine.settings();
                    nav.show_toast("Імпортовано конфігурацію з crosslink_export.json");
                } else {
                    nav.show_toast("Файл crosslink_export.json не знайдено", true);
                }
            }
            ly += 34.0f * s;
        } else {
            ly += 30.0f * s;
        }

        const float left_card_h = (ly + 12.0f * s) - lc0.y;
        dl->ChannelsSetCurrent(0);
        dl->AddRectFilled(lc0, ImVec2(lc0.x + col_w, lc0.y + left_card_h), pal.bg_card, 12.0f * s);
        dl->AddRect(lc0, ImVec2(lc0.x + col_w, lc0.y + left_card_h), pal.border, 12.0f * s, 0, 1.0f);
        dl->ChannelsMerge();

        // ---------------------------------------------------------------------
        // RIGHT CARD: «Режим передачі»
        // ---------------------------------------------------------------------
        const float rx0 = stacked ? sec_origin.x : (sec_origin.x + col_w + col_gap);
        const float r_title_y = stacked ? (lc0.y + left_card_h + 20.0f * s) : sec_origin.y;
        ImGui::PushFont(fonts.regular, 13.5f * s);
        dl->AddText(ImVec2(rx0, r_title_y), pal.text_secondary, "Режим передачі");
        ImGui::PopFont();

        const ImVec2 rc0{rx0, r_title_y + 26.0f * s};
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);
        float ry = rc0.y + 16.0f * s;

        // Row 1: Тип потоку
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(rc0.x + lpad, ry), pal.text_primary, "Тип потоку");
        ImGui::PopFont();
        ImGui::PushFont(fonts.regular, 11.2f * s);
        const char* st_sub =
            (cfg.stream_type == StreamTypeMode::kMidiOnly)
                ? "MIDI-only · Ультранизька затримка 1.5 мс (без аудіо)"
                : (cfg.stream_type == StreamTypeMode::kAudioOnly
                       ? "Лише багатоканальне аудіо"
                       : "Аудіо та MIDI 2.0 синхронно по MasterClock");
        dl->AddText(ImVec2(rc0.x + lpad, ry + 19.0f * s), pal.text_muted, st_sub);
        ImGui::PopFont();

        static const char* kStreamTypes[3] = {"Тільки аудіо", "Тільки MIDI", "Обидва"};
        int stm = int(cfg.stream_type);
        const float st_w = calc_segmented_width(kStreamTypes, 3, s);
        if (st_w > lin_w * 0.56f) {
            ry += 40.0f * s;
            ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad, ry));
            if (segmented_control("##stream_type", kStreamTypes, 3, &stm, pal, s, nullptr, 28.0f)) {
                cfg.stream_type = StreamTypeMode(stm);
                cfg_changed = true;
            }
            ry += 38.0f * s;
        } else {
            ImGui::SetCursorScreenPos(ImVec2(rc0.x + col_w - lpad - st_w, ry + 2.0f * s));
            if (segmented_control("##stream_type", kStreamTypes, 3, &stm, pal, s, nullptr, 28.0f)) {
                cfg.stream_type = StreamTypeMode(stm);
                cfg_changed = true;
            }
            ry += 48.0f * s;
        }
        dl->AddLine(ImVec2(rc0.x + lpad, ry), ImVec2(rc0.x + col_w - lpad, ry), pal.border_subtle, 1.0f);
        ry += 14.0f * s;

        // Row 2: Протокол передачі (ALL 7 protocols)
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(rc0.x + lpad, ry), pal.text_primary, "Протокол передачі");
        ImGui::PopFont();
        ImGui::PushFont(fonts.regular, 11.2f * s);
        const std::string tr_sub = AudioServerEngine::transport_subtitle(cfg.transport);
        dl->AddText(ImVec2(rc0.x + lpad, ry + 19.0f * s), pal.text_muted, tr_sub.c_str());
        ImGui::PopFont();
        ry += 40.0f * s;

        ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad, ry));
        ImGui::SetNextItemWidth(lin_w);
        const std::string cur_tr_name = AudioServerEngine::transport_display_name(cfg.transport);
        if (ImGui::BeginCombo("##tr_proto", cur_tr_name.c_str())) {
            for (int i = 0; i < 7; ++i) {
                const auto tp = TransportProtocol(i);
                const std::string nm = AudioServerEngine::transport_display_name(tp);
                if (ImGui::Selectable(nm.c_str(), cfg.transport == tp)) {
                    cfg.transport = tp;
                    if (tp == TransportProtocol::kPersonalMonitorBus) nav.show_monitor_bus_section = true;
                    if (tp == TransportProtocol::kGridL2Ethernet) nav.show_grid_l2_section = true;
                    cfg_changed = true;
                }
            }
            ImGui::EndCombo();
        }
        ry += 38.0f * s;
        dl->AddLine(ImVec2(rc0.x + lpad, ry), ImVec2(rc0.x + col_w - lpad, ry), pal.border_subtle, 1.0f);
        ry += 12.0f * s;

        // Collapsible: Головний CrossLink Server (Controller Offload Architecture)
        const char* srv_badge =
            cfg.remote_server_mode ? (tel.main_server_connected ? "Підключено" : "Контролер") : "Локально";
        if (draw_collapsible_header(dl, "##srv_off_hdr", IconId::kServer,
                                    "Головний CrossLink Server", srv_badge,
                                    &nav.show_server_offload_section, rc0.x + lpad, ry, lin_w, pal, fonts,
                                    s)) {
            ry += 30.0f * s;
            cfg_changed |= draw_toggle_row(
                dl, "##rem_srv", "Керувати віддаленим головним сервером",
                "Перекладає важке аудіо, мікшування й DSP на виділений CrossLink Server",
                &cfg.remote_server_mode, rc0.x + lpad, ry, lin_w, pal, fonts, s);

            if (cfg.remote_server_mode) {
                char ip_buf[64];
                std::snprintf(ip_buf, sizeof(ip_buf), "%s", cfg.main_server_ip.c_str());
                const float ip_w = std::max(120.0f * s, lin_w * 0.44f);
                const float pt_w = 84.0f * s;
                ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
                ImGui::SetNextItemWidth(ip_w);
                if (ImGui::InputText("##main_srv_ip", ip_buf, sizeof(ip_buf))) {
                    cfg.main_server_ip = ip_buf;
                    cfg_changed = true;
                }
                studio_tooltip("IP-адреса головного CrossLink Server", pal, s);

                ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s + ip_w + 6.0f * s, ry));
                ImGui::SetNextItemWidth(pt_w);
                int mport = int(cfg.main_server_port);
                if (ImGui::InputInt("##main_srv_port", &mport, 0)) {
                    cfg.main_server_port = uint16_t(std::clamp(mport, 1024, 65535));
                    cfg_changed = true;
                }
                studio_tooltip("Керуючий порт головного сервера (за замовчуванням 5004)", pal, s);

                ImGui::SetCursorScreenPos(
                    ImVec2(rc0.x + lpad + 24.0f * s + ip_w + pt_w + 12.0f * s, ry));
                if (studio_button("##scan_srv", "LAN", pal, s, IconId::kRefresh, false, false, 24.0f, 0.0f,
                                  false, "Знайти головний CrossLink Server у локальній мережі")) {
                    engine.trigger_lan_discovery_async();
                    nav.show_toast("Пошук головного CrossLink Server у LAN…");
                }
                ry += 32.0f * s;

                cfg_changed |= draw_toggle_row(
                    dl, "##off_dsp", "Виносити важке DSP / мікшування на сервер",
                    "Контролер виконує лише легке управління та візуальний моніторинг",
                    &cfg.offload_dsp_to_server, rc0.x + lpad, ry, lin_w, pal, fonts, s);
            } else {
                ImGui::PushFont(fonts.regular, 11.0f * s);
                dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry), pal.text_muted,
                            "Автономний режим: легкий локальний рушій + ControlSync");
                ImGui::PopFont();
                ry += 22.0f * s;
            }
        } else {
            ry += 30.0f * s;
        }
        dl->AddLine(ImVec2(rc0.x + lpad, ry), ImVec2(rc0.x + col_w - lpad, ry), pal.border_subtle, 1.0f);
        ry += 12.0f * s;

        // Collapsible: Захист і надійність
        if (draw_collapsible_header(dl, "##prot_hdr", IconId::kShield, "Захист і надійність",
                                    tel.protection_chip_label.c_str(), &nav.show_protection_section,
                                    rc0.x + lpad, ry, lin_w, pal, fonts, s)) {
            ry += 30.0f * s;
            cfg_changed |= draw_toggle_row(dl, "##fg", "Захист від зворотної петлі (Feedback Guard)",
                                           "Блокує циклічне підключення пристрою самого в себе",
                                           &cfg.feedback_loop_guard, rc0.x + lpad, ry, lin_w, pal, fonts, s);
            cfg_changed |= draw_toggle_row(
                dl, "##wred", "XOR FEC + NACK + 1+1 Wi-Fi резервування",
                "Дублює пакети зі зміщенням stagger для стійкого Wi-Fi", &cfg.fec_and_wifi_redundancy,
                rc0.x + lpad, ry, lin_w, pal, fonts, s);
            if (cfg.fec_and_wifi_redundancy) {
                ImGui::PushFont(fonts.regular, 11.8f * s);
                dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry + 4.0f * s), pal.text_muted,
                            "1+1 Wi-Fi Stagger");
                ImGui::PopFont();
                const float sw = std::max(110.0f * s, lin_w * 0.44f);
                ImGui::SetCursorScreenPos(ImVec2(rc0.x + col_w - lpad - sw, ry));
                ImGui::SetNextItemWidth(sw);
                int stag = int(cfg.wifi_stagger_us);
                if (ImGui::SliderInt("##wifi_stag", &stag, 0, 10000, "%d мкс")) {
                    cfg.wifi_stagger_us = uint32_t(stag);
                    cfg_changed = true;
                }
                ry += 28.0f * s;
            }
            cfg_changed |= draw_toggle_row(
                dl, "##dtls", "Шифрування потоку (AES-128 / DTLS · План)",
                "Зарезервовано в інтерфейсі для майбутнього шифрування каналу",
                &cfg.encryption_dtls_enabled, rc0.x + lpad, ry, lin_w, pal, fonts, s);
            cfg_changed |= draw_toggle_row(dl, "##afl", "Атомарне вирівнювання каналів (Atomic Lock)",
                                           "Синхронне виведення багатоканальних кадрів без фазового зсуву",
                                           &cfg.atomic_frame_lock, rc0.x + lpad, ry, lin_w, pal, fonts, s);
            cfg_changed |= draw_toggle_row(dl, "##upf", "Гістерезис буфера (Underrun Prefill)",
                                           "Повторне наповнення буфера після провалу для плавного відновлення",
                                           &cfg.underrun_prefill, rc0.x + lpad, ry, lin_w, pal, fonts, s);
            if (cfg.underrun_prefill) {
                ImGui::PushFont(fonts.regular, 11.8f * s);
                dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry + 4.0f * s), pal.text_muted,
                            "Поріг наповнення Prefill");
                ImGui::PopFont();
                const float sw = std::max(110.0f * s, lin_w * 0.44f);
                ImGui::SetCursorScreenPos(ImVec2(rc0.x + col_w - lpad - sw, ry));
                ImGui::SetNextItemWidth(sw);
                cfg_changed |= ImGui::SliderInt("##upf_pct", &cfg.underrun_prefill_pct, 10, 100, "%d%%");
                ry += 28.0f * s;
            }
            if (cfg.latency_mode == LatencyMode::kAdaptive) {
                ImGui::PushFont(fonts.regular, 11.8f * s);
                dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry + 4.0f * s), pal.text_muted,
                            "Макс. адаптивний буфер");
                ImGui::PopFont();
                const float sw = std::max(110.0f * s, lin_w * 0.44f);
                ImGui::SetCursorScreenPos(ImVec2(rc0.x + col_w - lpad - sw, ry));
                ImGui::SetNextItemWidth(sw);
                cfg_changed |= ImGui::SliderInt("##amax_ms", &cfg.adaptive_max_ms, 20, 500, "%d мс");
                ry += 28.0f * s;
            }
        } else {
            ry += 30.0f * s;
        }
        dl->AddLine(ImVec2(rc0.x + lpad, ry), ImVec2(rc0.x + col_w - lpad, ry), pal.border_subtle, 1.0f);
        ry += 12.0f * s;

        // Collapsible: Синхронізація
        if (draw_collapsible_header(dl, "##sync_hdr", IconId::kClock, "Синхронізація",
                                    tel.clock_chip_label.c_str(), &nav.show_sync_section, rc0.x + lpad, ry,
                                    lin_w, pal, fonts, s)) {
            ry += 30.0f * s;
            cfg_changed |= draw_toggle_row(dl, "##csync", "Синхронізувати параметри (ControlSync 3×)",
                                           "3× резервована двостороння синхронізація між усіма вузлами",
                                           &cfg.control_sync_enabled, rc0.x + lpad, ry, lin_w, pal, fonts, s);

            ImGui::PushFont(fonts.regular, 12.2f * s);
            dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry + 5.0f * s), pal.text_secondary,
                        "Тактування");
            ImGui::PopFont();
            const float cw = std::clamp(lin_w - 110.0f * s, 160.0f * s, 260.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rc0.x + col_w - lpad - cw, ry));
            ImGui::SetNextItemWidth(cw);
            const std::string cur_cm = AudioServerEngine::clock_mode_display_name(cfg.clock_sync_mode);
            if (ImGui::BeginCombo("##clk_mode", cur_cm.c_str())) {
                for (int i = 0; i < 8; ++i) {
                    const auto m = ClockSyncMode(i);
                    const std::string ml = AudioServerEngine::clock_mode_display_name(m);
                    if (ImGui::Selectable(ml.c_str(), cfg.clock_sync_mode == m)) {
                        cfg.clock_sync_mode = m;
                        cfg.deterministic_playout = (m == ClockSyncMode::kDeterministicPlayout);
                        cfg.grid_clock_master = (m == ClockSyncMode::kGridL2Master);
                        cfg_changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            ry += 34.0f * s;

            if (cfg.clock_sync_mode == ClockSyncMode::kDeterministicPlayout) {
                ImGui::PushFont(fonts.regular, 11.8f * s);
                dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry + 4.0f * s), pal.text_muted,
                            "Мікро-підстройка дрейфу");
                ImGui::PopFont();
                const float sw = std::max(110.0f * s, lin_w * 0.44f);
                ImGui::SetCursorScreenPos(ImVec2(rc0.x + col_w - lpad - sw, ry));
                ImGui::SetNextItemWidth(sw);
                float ppm = float(cfg.max_resample_ppm);
                if (ImGui::SliderFloat("##res_ppm", &ppm, 50.0f, 5000.0f, "±%.0f ppm")) {
                    cfg.max_resample_ppm = double(ppm);
                    cfg_changed = true;
                }
                ry += 28.0f * s;
            }
        } else {
            ry += 30.0f * s;
        }
        dl->AddLine(ImVec2(rc0.x + lpad, ry), ImVec2(rc0.x + col_w - lpad, ry), pal.border_subtle, 1.0f);
        ry += 12.0f * s;

        // Collapsible: Мережа, Dual-NIC та Порти
        if (draw_collapsible_header(dl, "##net_hdr", IconId::kWifi, "Мережа, Dual-NIC та Порти",
                                    tel.dual_nic_active ? "Dual-NIC 1+1" : nullptr,
                                    &nav.show_network_section, rc0.x + lpad, ry, lin_w, pal, fonts, s)) {
            ry += 30.0f * s;
            std::vector<std::string> nic_labels = {"Авто (маршрут ОС)"};
            std::vector<std::string> nic_ips = {""};
            for (const auto& n : nics) {
                nic_labels.push_back(n.friendly_name + " [" + n.type_tag + "] — " + n.ipv4);
                nic_ips.push_back(n.ipv4);
            }
            auto nic_combo = [&](const char* cid, const char* lbl, std::string& target_ip) {
                int cur = 0;
                for (size_t i = 0; i < nic_ips.size(); ++i) {
                    if (nic_ips[i] == target_ip) cur = int(i);
                }
                ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
                ImGui::SetNextItemWidth(lin_w - 24.0f * s);
                if (ImGui::BeginCombo(cid, (std::string(lbl) + ": " + nic_labels[size_t(cur)]).c_str())) {
                    for (size_t i = 0; i < nic_labels.size(); ++i) {
                        if (ImGui::Selectable(nic_labels[i].c_str(), int(i) == cur)) {
                            target_ip = nic_ips[i];
                            cfg_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                ry += 30.0f * s;
            };
            nic_combo("##nic_pri", "Primary NIC", cfg.primary_nic_ip);
            nic_combo("##nic_sec", "Secondary (1+1)", cfg.secondary_nic_ip);

            bool sim_down = engine.is_primary_link_down();
            if (draw_toggle_row(dl, "##sim_dn", "Тест обриву Primary NIC (Failover)",
                                "Імітує втрату основного каналу для перевірки Dual-NIC 1+1", &sim_down,
                                rc0.x + lpad, ry, lin_w, pal, fonts, s)) {
                engine.set_primary_link_down(sim_down);
                nav.show_toast(sim_down ? "Імітація обриву Primary NIC активна"
                                        : "Primary NIC відновлено");
            }

            const float pw = (lin_w - 24.0f * s - 12.0f * s) * 0.25f;
            int ptx = cfg.aoip_tx_port, prx = cfg.aoip_rx_port, pmon = cfg.monitor_port,
                pdisc = cfg.discovery_port;
            ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
            ImGui::SetNextItemWidth(pw);
            if (ImGui::InputInt("##ptx", &ptx, 0)) {
                cfg.aoip_tx_port = uint16_t(std::clamp(ptx, 1024, 65535));
                cfg_changed = true;
            }
            studio_tooltip("AoIP TX порт (5004)", pal, s);
            ImGui::SameLine(0, 4.0f * s);
            ImGui::SetNextItemWidth(pw);
            if (ImGui::InputInt("##prx", &prx, 0)) {
                cfg.aoip_rx_port = uint16_t(std::clamp(prx, 1024, 65535));
                cfg_changed = true;
            }
            studio_tooltip("AoIP RX порт (5005)", pal, s);
            ImGui::SameLine(0, 4.0f * s);
            ImGui::SetNextItemWidth(pw);
            if (ImGui::InputInt("##pmon", &pmon, 0)) {
                cfg.monitor_port = uint16_t(std::clamp(pmon, 1024, 65535));
                cfg_changed = true;
            }
            studio_tooltip("Personal Monitor Bus порт (5020)", pal, s);
            ImGui::SameLine(0, 4.0f * s);
            ImGui::SetNextItemWidth(pw);
            if (ImGui::InputInt("##pdisc", &pdisc, 0)) {
                cfg.discovery_port = uint16_t(std::clamp(pdisc, 1024, 65535));
                cfg_changed = true;
            }
            studio_tooltip("LAN Discovery порт (5021)", pal, s);
            ry += 30.0f * s;

            ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
            ImGui::SetNextItemWidth(lin_w - 24.0f * s);
            cfg_changed |= ImGui::SliderInt("##mtu_sl", &cfg.mtu, 512, 9000, "MTU: %d байт");
            ry += 30.0f * s;
        } else {
            ry += 30.0f * s;
        }
        dl->AddLine(ImVec2(rc0.x + lpad, ry), ImVec2(rc0.x + col_w - lpad, ry), pal.border_subtle, 1.0f);
        ry += 12.0f * s;

        // Collapsible: Personal Monitor Bus (UDP 5020)
        char mb_badge[32];
        std::snprintf(mb_badge, sizeof(mb_badge), "%zu / 8 IEM", tel.monitor_clients.size());
        if (draw_collapsible_header(dl, "##mbus_hdr", IconId::kHeadphones, "Personal Monitor Bus (5020)",
                                    mb_badge, &nav.show_monitor_bus_section, rc0.x + lpad, ry, lin_w, pal,
                                    fonts, s)) {
            ry += 30.0f * s;
            cfg_changed |= draw_toggle_row(dl, "##mon_srv_en", "Запускати сервер IEM (UDP 5020)",
                                           "Дозволяє смартфонам/планшетам підключатись для IEM-моніторингу",
                                           &cfg.monitor_server_enabled, rc0.x + lpad, ry, lin_w, pal, fonts,
                                           s);
            char bname[64];
            std::snprintf(bname, sizeof(bname), "%s", cfg.studio_broadcast_name.c_str());
            ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
            ImGui::SetNextItemWidth(lin_w - 24.0f * s);
            if (ImGui::InputText("##bcast_nm", bname, sizeof(bname))) {
                cfg.studio_broadcast_name = bname;
                cfg_changed = true;
            }
            studio_tooltip("Ім'я студії у LAN Discovery для IEM-клієнтів", pal, s);
            ry += 30.0f * s;

            cfg_changed |= draw_toggle_row(dl, "##mon_flow", "Multi-Channel Monitor Flow (2–16 кан.)",
                                           "Передача багатоканального потоку для персональних міксів на телефоні",
                                           &cfg.monitor_flow_enabled, rc0.x + lpad, ry, lin_w, pal, fonts, s);
            if (cfg.monitor_flow_enabled) {
                ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
                ImGui::SetNextItemWidth(lin_w - 24.0f * s);
                cfg_changed |= ImGui::SliderInt("##mflow_ch", &cfg.monitor_flow_channels, 2, 16,
                                                "Каналів Flow: %d");
                ry += 28.0f * s;
            }

            if (tel.monitor_clients.empty()) {
                ImGui::PushFont(fonts.regular, 11.2f * s);
                dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry + 2.0f * s), pal.text_muted,
                            "Немає підключених IEM-клієнтів на UDP 5020");
                ImGui::PopFont();
                ry += 22.0f * s;
            } else {
                for (const auto& cl : tel.monitor_clients) {
                    char cl_lbl[96];
                    std::snprintf(cl_lbl, sizeof(cl_lbl), "%s (%s)", cl.name.c_str(), cl.address.c_str());
                    ImGui::PushFont(fonts.regular, 11.5f * s);
                    dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry + 4.0f * s), pal.text_primary, cl_lbl);
                    ImGui::PopFont();
                    char mid[24];
                    std::snprintf(mid, sizeof(mid), "##mcm_%d", cl.slot);
                    ImGui::SetCursorScreenPos(ImVec2(rc0.x + col_w - lpad - 68.0f * s, ry));
                    if (studio_button(mid, cl.muted ? "Muted" : "Mute", pal, s, IconId::kNone, false,
                                      cl.muted, 22.0f, 68.0f)) {
                        engine.set_monitor_client_mute(cl.slot, !cl.muted);
                    }
                    ry += 26.0f * s;
                }
            }

            ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
            if (studio_button("##open_mob_prev", "Відкрити мобільне прев'ю →", pal, s, IconId::kMobileDevice,
                              false, false, 26.0f)) {
                nav.mobile_preview_mode = true;
            }
            ry += 32.0f * s;
        } else {
            ry += 30.0f * s;
        }
        dl->AddLine(ImVec2(rc0.x + lpad, ry), ImVec2(rc0.x + col_w - lpad, ry), pal.border_subtle, 1.0f);
        ry += 12.0f * s;

        // Collapsible: CrossLink Grid L2 (0x88B6 · 256 кан.)
        if (draw_collapsible_header(dl, "##grid_hdr", IconId::kRadio, "CrossLink Grid L2 (0x88B6)",
                                    tel.grid_native_available ? "L2 Native" : "Loopback",
                                    &nav.show_grid_l2_section, rc0.x + lpad, ry, lin_w, pal, fonts, s)) {
            ry += 30.0f * s;
            ImGui::PushFont(fonts.mono, 11.0f * s);
            char gstat[128];
            std::snprintf(gstat, sizeof(gstat), "Статус: %s · TX %llu / RX %llu",
                          tel.grid_status_text.c_str(), static_cast<unsigned long long>(tel.grid_tx_frames),
                          static_cast<unsigned long long>(tel.grid_rx_frames));
            dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry), pal.text_muted, gstat);
            ImGui::PopFont();
            ry += 20.0f * s;

            std::vector<std::string> l2_labels = {"Автовибір Ethernet"};
            std::vector<std::string> l2_ids = {""};
            for (const auto& a : l2s) {
                l2_labels.push_back(a.friendly_name + " (" + a.mac.to_string() + ")");
                l2_ids.push_back(a.device_name);
            }
            int cur_l2 = 0;
            for (size_t i = 0; i < l2_ids.size(); ++i) {
                if (l2_ids[i] == cfg.grid_adapter_name) cur_l2 = int(i);
            }
            ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
            ImGui::SetNextItemWidth(lin_w - 24.0f * s);
            if (ImGui::BeginCombo("##l2_adp", l2_labels[size_t(cur_l2)].c_str())) {
                for (size_t i = 0; i < l2_labels.size(); ++i) {
                    if (ImGui::Selectable(l2_labels[i].c_str(), int(i) == cur_l2)) {
                        cfg.grid_adapter_name = l2_ids[i];
                        cfg_changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            ry += 30.0f * s;

            cfg_changed |= draw_toggle_row(dl, "##g_vlan", "IEEE 802.1Q / 802.1p VLAN QoS",
                                           "Тегування пріоритетного аудіотрафіку на L2-комутаторах",
                                           &cfg.grid_vlan_enabled, rc0.x + lpad, ry, lin_w, pal, fonts, s);
            if (cfg.grid_vlan_enabled) {
                ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
                ImGui::SetNextItemWidth((lin_w - 30.0f * s) * 0.55f);
                cfg_changed |= ImGui::SliderInt("##gv_id", &cfg.grid_vlan_id, 0, 4094, "VLAN ID: %d");
                ImGui::SameLine(0, 6.0f * s);
                ImGui::SetNextItemWidth((lin_w - 30.0f * s) * 0.45f);
                cfg_changed |= ImGui::SliderInt("##gv_pcp", &cfg.grid_pcp, 0, 7, "PCP: %d");
                ry += 28.0f * s;
            }
            cfg_changed |= draw_toggle_row(dl, "##g_cm", "L2 Clock Master (1 мс)", nullptr,
                                           &cfg.grid_clock_master, rc0.x + lpad, ry, lin_w, pal, fonts, s);
            cfg_changed |= draw_toggle_row(dl, "##g_bk", "Hot-Standby Backup DSP Server", nullptr,
                                           &cfg.grid_backup_dsp_enabled, rc0.x + lpad, ry, lin_w, pal, fonts,
                                           s);
            ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 24.0f * s, ry));
            if (studio_button("##g_scan", "Сканувати L2 (Broadcast)", pal, s, IconId::kRefresh, false, false,
                              26.0f)) {
                engine.trigger_grid_l2_discovery();
                nav.show_toast("Надіслано L2 Grid Discovery (0x88B6)");
            }
            ry += 32.0f * s;

            for (const auto& gn : tel.grid_nodes) {
                char gn_buf[128];
                std::snprintf(gn_buf, sizeof(gn_buf), "• %s (%s · %u кан. · %s)", gn.name.c_str(),
                              gn.mac.c_str(), unsigned(gn.max_channels),
                              gn.is_clock_master ? "Master" : "Slave");
                ImGui::PushFont(fonts.mono, 10.5f * s);
                dl->AddText(ImVec2(rc0.x + lpad + 24.0f * s, ry), pal.text_secondary, gn_buf);
                ImGui::PopFont();
                ry += 18.0f * s;
            }
        } else {
            ry += 30.0f * s;
        }

        ImGui::SetCursorScreenPos(ImVec2(rc0.x + lpad + 20.0f * s, ry + 4.0f * s));
        if (ghost_button("##adv_net_link", "Розширене вікно мережі, Main Server, IEM та Grid L2 →", pal, s,
                         pal.accent_blue, 24.0f)) {
            modals.open_advanced_network = true;
        }
        ry += 34.0f * s;

        const float right_card_h = stacked ? (ry - rc0.y) : std::max(left_card_h, ry - rc0.y);
        dl->ChannelsSetCurrent(0);
        dl->AddRectFilled(rc0, ImVec2(rc0.x + col_w, rc0.y + right_card_h), pal.bg_card, 12.0f * s);
        dl->AddRect(rc0, ImVec2(rc0.x + col_w, rc0.y + right_card_h), pal.border, 12.0f * s, 0, 1.0f);
        dl->ChannelsMerge();

        if (cfg_changed) engine.apply_settings(cfg, true);

        const float total_sec_h = stacked
                                      ? ((rc0.y + right_card_h) - sec_origin.y + 24.0f * s)
                                      : (26.0f * s + std::max(left_card_h, right_card_h) + 24.0f * s);
        ImGui::SetCursorScreenPos(sec_origin);
        ImGui::Dummy(ImVec2(content_w, total_sec_h));
    }

    ImGui::EndGroup();
}

}  // namespace cls::ui
