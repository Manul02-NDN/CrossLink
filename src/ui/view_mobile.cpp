#include "ui/view_mobile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "ui/studio_icons.hpp"
#include "ui/studio_widgets.hpp"

namespace cls::ui {

void render_mobile_view(AudioServerEngine& engine, UiNavigationState& nav, ModalRequests& modals,
                        const StudioPalette& pal, const StudioFonts& fonts, float s) {
    (void)modals;
    const auto tel = engine.telemetry();
    const auto hosts = engine.hosts();
    const auto presets = engine.latency_presets();
    const auto nics = engine.network_adapters();

    ProtocolSettings cfg = engine.settings();
    UiPreferences prefs = engine.ui_prefs();
    MonitorDspState dsp = engine.monitor_dsp();
    float master_db = engine.master_gain_db();
    bool master_mute = engine.master_mute();

    bool cfg_changed = false;
    bool dsp_changed = false;

    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float avail_h = ImGui::GetContentRegionAvail().y;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // ---- Top Exit Bar: [← Десктоп] + Title + Theme ----
    const float top_h = 52.0f * s;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(p0, ImVec2(p0.x + avail_w, p0.y + top_h), pal.bg_topbar);
    dl->AddLine(ImVec2(p0.x, p0.y + top_h), ImVec2(p0.x + avail_w, p0.y + top_h), pal.border, 1.0f);

    ImGui::SetCursorScreenPos(ImVec2(p0.x + 18.0f * s, p0.y + 11.0f * s));
    if (studio_button("##mob_back_desk", "Десктоп", pal, s, IconId::kArrowLeft, true, false, 30.0f,
                      108.0f, false, "Повернутися до десктопного інтерфейсу CrossLink Controller")) {
        nav.mobile_preview_mode = false;
    }

    ImGui::PushFont(fonts.bold, 14.5f * s);
    dl->AddText(ImVec2(p0.x + 142.0f * s, p0.y + 16.0f * s), pal.text_primary,
                "Мобільна версія (iOS / Android) та Personal Monitor Bus");
    ImGui::PopFont();

    ImGui::SetCursorScreenPos(ImVec2(p0.x + avail_w - 46.0f * s, p0.y + 12.0f * s));
    if (icon_button("##mob_theme", prefs.dark_theme ? IconId::kMoon : IconId::kSun, pal, s, 28.0f, false,
                    pal.text_secondary, "Світла / темна тема")) {
        prefs.dark_theme = !prefs.dark_theme;
        engine.set_ui_prefs(prefs);
    }

    // Pinned header above scrollable stage body so [← Десктоп] never scrolls off-screen!
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + top_h));
    const float stage_h = std::max(100.0f, avail_h - top_h);
    ImGui::BeginChild("##mobile_scroll_inner", ImVec2(avail_w, stage_h), false, 0);
    dl = ImGui::GetWindowDrawList();
    const ImVec2 st0 = ImGui::GetCursorScreenPos();

    // ---- Stage Layout: Side-by-Side (wide) or Stacked (narrow) ----
    const bool side_by_side = (avail_w >= 860.0f * s);
    const float pad_x = 24.0f * s;
    const float pad_y = 20.0f * s;
    const float phone_w = std::clamp(372.0f * s, 300.0f * s, avail_w - pad_x * 2.0f);
    const float phone_h = std::clamp(stage_h - pad_y * 2.0f, 520.0f * s, 720.0f * s);
    const float panel_w = side_by_side ? std::clamp(avail_w - phone_w - pad_x * 3.0f, 340.0f * s, 540.0f * s)
                                       : std::max(300.0f * s, avail_w - pad_x * 2.0f);
    const float total_pair_w = side_by_side ? (phone_w + 28.0f * s + panel_w) : phone_w;
    const float start_x = st0.x + std::max(pad_x, (avail_w - total_pair_w) * 0.5f);
    const float start_y = st0.y + pad_y;

    // =========================================================================
    // LEFT: SMARTPHONE SIMULATOR FRAME (4 Tabs: Мережа / Мікшер / Обробка / Якість)
    // =========================================================================
    {
        const ImVec2 fp{start_x, start_y};
        const float bezel = 10.0f * s;
        const float outer_r = 34.0f * s;
        const float inner_r = 25.0f * s;

        dl->AddRectFilled(fp, ImVec2(fp.x + phone_w, fp.y + phone_h),
                          pal.is_dark ? IM_COL32(24, 24, 29, 255) : IM_COL32(28, 28, 34, 255), outer_r);
        dl->AddRect(fp, ImVec2(fp.x + phone_w, fp.y + phone_h), pal.border_strong, outer_r, 0, 2.0f);

        const ImVec2 sc0{fp.x + bezel, fp.y + bezel};
        const float sc_w = phone_w - bezel * 2.0f;
        const float sc_h = phone_h - bezel * 2.0f;
        dl->AddRectFilled(sc0, ImVec2(sc0.x + sc_w, sc0.y + sc_h), pal.bg_window, inner_r);
        dl->AddRect(sc0, ImVec2(sc0.x + sc_w, sc0.y + sc_h), pal.border, inner_r, 0, 1.0f);

        // Status bar + Dynamic Island
        const float sb_h = 34.0f * s;
        ImGui::PushFont(fonts.bold, 11.5f * s);
        dl->AddText(ImVec2(sc0.x + 20.0f * s, sc0.y + 10.0f * s), pal.text_primary, "9:41");
        const char* sig = "5G · 100%";
        const float sig_w = ImGui::CalcTextSize(sig).x;
        dl->AddText(ImVec2(sc0.x + sc_w - 20.0f * s - sig_w, sc0.y + 10.0f * s), pal.text_secondary, sig);
        ImGui::PopFont();
        const float isl_w = 82.0f * s;
        const float isl_h = 18.0f * s;
        dl->AddRectFilled(ImVec2(sc0.x + (sc_w - isl_w) * 0.5f, sc0.y + 8.0f * s),
                          ImVec2(sc0.x + (sc_w + isl_w) * 0.5f, sc0.y + 8.0f * s + isl_h),
                          IM_COL32(8, 8, 10, 255), 9.0f * s);

        // Mobile App Header
        const float hdr_y = sc0.y + sb_h;
        const float hdr_h = 44.0f * s;
        dl->AddRectFilled(ImVec2(sc0.x + 1.0f, hdr_y), ImVec2(sc0.x + sc_w - 1.0f, hdr_y + hdr_h),
                          pal.bg_topbar);
        dl->AddLine(ImVec2(sc0.x, hdr_y + hdr_h), ImVec2(sc0.x + sc_w, hdr_y + hdr_h), pal.border_subtle,
                    1.0f);
        draw_icon(dl, IconId::kLogoWave, ImVec2(sc0.x + 22.0f * s, hdr_y + hdr_h * 0.5f), 15.0f * s,
                  pal.accent_blue, 1.8f);
        ImGui::PushFont(fonts.bold, 13.5f * s);
        dl->AddText(ImVec2(sc0.x + 36.0f * s, hdr_y + 13.0f * s), pal.text_primary, "CrossLink Mobile");
        ImGui::PopFont();

        const char* p_stat = tel.streaming_paused ? "Пауза" : "Онлайн";
        const float p_sw = calc_badge_width(p_stat, s) + 12.0f * s;
        const ImVec2 p_sp{sc0.x + sc_w - 14.0f * s - p_sw, hdr_y + 11.0f * s};
        ImGui::SetCursorScreenPos(p_sp);
        if (ImGui::InvisibleButton("##mob_pwr", ImVec2(p_sw, 22.0f * s))) {
            engine.set_streaming_paused(!engine.is_streaming_paused());
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(p_sp, ImVec2(p_sp.x + p_sw, p_sp.y + 22.0f * s),
                          tel.streaming_paused ? pal.accent_amber_bg : pal.accent_green_bg, 11.0f * s);
        dl->AddCircleFilled(ImVec2(p_sp.x + 10.0f * s, p_sp.y + 11.0f * s), 3.0f * s,
                            tel.streaming_paused ? pal.accent_amber : pal.accent_green, 8);
        ImGui::PushFont(fonts.regular, 11.0f * s);
        dl->AddText(ImVec2(p_sp.x + 18.0f * s, p_sp.y + 4.5f * s),
                    tel.streaming_paused ? pal.accent_amber : pal.accent_green, p_stat);
        ImGui::PopFont();

        // Scrollable Phone Body
        const float tabbar_h = 56.0f * s;
        const float body_y = hdr_y + hdr_h;
        const float body_h = sc_h - sb_h - hdr_h - tabbar_h;
        ImGui::SetCursorScreenPos(ImVec2(sc0.x + 2.0f, body_y));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * s, 10.0f * s));
        ImGui::BeginChild("##phone_body_scroll", ImVec2(sc_w - 4.0f, body_h), false, 0);
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        const float bw = ImGui::GetContentRegionAvail().x;

        if (nav.mobile_tab == 0) {
            // ---- TAB 0: МЕРЕЖА (Blocks, NVA Hubs, Devices & Channels) ----
            ImGui::PushFont(fonts.bold, 13.0f * s);
            ImGui::TextUnformatted("Вузли мережі та пристрої");
            ImGui::PopFont();
            ImGui::TextDisabled("Протокол: %s · %d kHz", tel.transport_short.c_str(),
                                tel.sample_rate / 1000);
            ImGui::Dummy(ImVec2(1, 6.0f * s));

            for (const auto& h : hosts) {
                const ImVec2 hp = ImGui::GetCursorScreenPos();
                pdl->ChannelsSplit(2);
                pdl->ChannelsSetCurrent(1);
                float hy = hp.y + 10.0f * s;

                draw_icon(pdl, resolve_host_icon(h), ImVec2(hp.x + 18.0f * s, hy + 9.0f * s), 15.0f * s,
                          h.is_nva_hub ? pal.accent_purple : pal.accent_blue, 1.5f);
                ImGui::PushFont(fonts.bold, 12.5f * s);
                pdl->AddText(ImVec2(hp.x + 32.0f * s, hy + 1.0f * s), pal.text_primary,
                             truncate_utf8(h.name, 22).c_str());
                ImGui::PopFont();
                ImGui::PushFont(fonts.mono, 10.0f * s);
                pdl->AddText(ImVec2(hp.x + 32.0f * s, hy + 17.0f * s), pal.text_muted,
                             (h.is_nva_hub ? "NVA Hub" : (h.os + " · " + h.ip)).c_str());
                ImGui::PopFont();

                bool hen = h.enabled;
                char htid[48];
                std::snprintf(htid, sizeof(htid), "##mh_en_%s", h.id.c_str());
                ImGui::SetCursorScreenPos(ImVec2(hp.x + bw - 44.0f * s, hy + 3.0f * s));
                if (toggle_switch(htid, &hen, pal, s)) engine.set_host_enabled(h.id, hen);
                hy += 34.0f * s;

                for (const auto& d : h.devices) {
                    const int chs = engine.resolve_device_channel_count(h.id, d.id);
                    pdl->AddRectFilled(ImVec2(hp.x + 8.0f * s, hy),
                                       ImVec2(hp.x + bw - 8.0f * s, hy + 24.0f * s), pal.bg_row, 6.0f * s);
                    draw_icon(pdl, resolve_device_icon(d), ImVec2(hp.x + 20.0f * s, hy + 12.0f * s),
                              11.5f * s, d.is_midi ? pal.accent_purple : pal.text_secondary, 1.3f);
                    ImGui::PushFont(fonts.regular, 11.2f * s);
                    pdl->AddText(ImVec2(hp.x + 32.0f * s, hy + 5.0f * s), pal.text_primary,
                                 truncate_utf8(d.name, 21).c_str());
                    ImGui::PopFont();
                    char chb[20];
                    std::snprintf(chb, sizeof(chb), "%d %s", chs, d.is_midi ? "MIDI" : "кан.");
                    ImGui::PushFont(fonts.mono, 10.0f * s);
                    const float cbw = ImGui::CalcTextSize(chb).x;
                    pdl->AddText(ImVec2(hp.x + bw - 14.0f * s - cbw, hy + 6.0f * s), pal.text_muted, chb);
                    ImGui::PopFont();
                    hy += 27.0f * s;
                }

                const float hh = (hy + 6.0f * s) - hp.y;
                pdl->ChannelsSetCurrent(0);
                pdl->AddRectFilled(hp, ImVec2(hp.x + bw, hp.y + hh), pal.bg_card, 10.0f * s);
                pdl->AddRect(hp, ImVec2(hp.x + bw, hp.y + hh), pal.border, 10.0f * s, 0, 1.0f);
                pdl->ChannelsMerge();

                ImGui::SetCursorScreenPos(hp);
                ImGui::Dummy(ImVec2(bw, hh + 8.0f * s));
            }
        } else if (nav.mobile_tab == 1) {
            // ---- TAB 1: МІКШЕР (Mobile Faders + VU + M/S + Master) ----
            ImGui::PushFont(fonts.bold, 13.0f * s);
            ImGui::TextUnformatted("Персональний мікшер (IEM)");
            ImGui::PopFont();
            ImGui::SameLine(bw - 80.0f * s);
            if (ghost_button("##mob_rst_mx", "Скинути", pal, s, pal.accent_blue, 22.0f)) {
                engine.reset_mixer();
                nav.show_toast("Мобільний мікшер скинуто");
            }
            ImGui::Dummy(ImVec2(1, 6.0f * s));

            auto strips = engine.mixer_channels();
            const int target_cnt = std::clamp(cfg.stream_channels, 8, int(strips.size()));
            strips.resize(size_t(target_cnt));
            const int num_banks = std::clamp((target_cnt + 7) / 8, 1, 8);
            nav.mixer_bank = std::clamp(nav.mixer_bank, 0, num_banks - 1);
            if (num_banks > 1) {
                for (int b = 0; b < num_banks; ++b) {
                    if (b > 0) ImGui::SameLine(0, 4.0f * s);
                    char blbl[20], bid[24];
                    std::snprintf(blbl, sizeof(blbl), "%d–%d", b * 8 + 1, std::min(target_cnt, (b + 1) * 8));
                    std::snprintf(bid, sizeof(bid), "##mbnk_%d", b);
                    if (studio_button(bid, blbl, pal, s, IconId::kNone, false, nav.mixer_bank == b, 20.0f, 44.0f)) {
                        nav.mixer_bank = b;
                    }
                }
                ImGui::Dummy(ImVec2(1, 4.0f * s));
            }
            const int base_ch = nav.mixer_bank * 8;
            const int show_n = std::min(8, target_cnt - base_ch);
            const float strip_w = 56.0f * s;
            const float meter_h = 156.0f * s;

            bool any_solo = false;
            for (const auto& st : strips) {
                if (st.solo) {
                    any_solo = true;
                    break;
                }
            }

            ImGui::BeginChild("##mob_faders_h", ImVec2(bw, meter_h + 114.0f * s), false,
                              ImGuiWindowFlags_HorizontalScrollbar);
            const ImVec2 mf0 = ImGui::GetCursorScreenPos();
            for (int i = 0; i < show_n; ++i) {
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
                char sid[24];
                std::snprintf(sid, sizeof(sid), "mf_%d", ch);
                ImGui::SetCursorScreenPos(ImVec2(mf0.x + float(i) * strip_w, mf0.y));
                const auto res = vertical_fader_strip(
                    sid, mc.name.c_str(), &mc.gain_db, &mc.pan, &mc.mute, &mc.solo,
                    pl, pr, false, pal, fonts, s,
                    strip_w, meter_h);
                if (res.gain_changed || res.pan_changed || res.mute_toggled || res.solo_toggled) {
                    engine.set_mixer_channel(ch, mc);
                }
            }
            ImGui::SetCursorScreenPos(ImVec2(mf0.x + float(show_n) * strip_w + 6.0f * s, mf0.y));
            const auto mres = vertical_fader_strip(
                "mf_mst", "Master", &master_db, nullptr, &master_mute, nullptr,
                (tel.streaming_paused || master_mute) ? -120.0f : tel.master_peak_l,
                (tel.streaming_paused || master_mute) ? -120.0f : tel.master_peak_r, true, pal, fonts, s, 64.0f * s,
                meter_h);
            if (mres.gain_changed || mres.mute_toggled) {
                engine.set_master_gain_mute(master_db, master_mute);
            }
            ImGui::SetCursorScreenPos(mf0);
            ImGui::Dummy(ImVec2(float(show_n) * strip_w + 74.0f * s, meter_h + 98.0f * s));
            ImGui::EndChild();
        } else if (nav.mobile_tab == 2) {
            // ---- TAB 2: ОБРОБКА (Monitor FX: HPF, 3-Band EQ, Comp, Reverb, Master Phones) ----
            ImGui::PushFont(fonts.bold, 13.0f * s);
            ImGui::TextUnformatted("Обробка монітора (FX)");
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(1, 6.0f * s));

            // HPF
            ImGui::TextUnformatted("HPF Обрізний фільтр НЧ");
            static const char* kHpfOpts[3] = {"Вимк.", "80 Hz", "120 Hz"};
            int hpf_i = !dsp.hpf_enabled ? 0 : (dsp.hpf_hz > 100.0f ? 2 : 1);
            if (segmented_control("##mob_hpf", kHpfOpts, 3, &hpf_i, pal, s, nullptr, 28.0f)) {
                dsp.hpf_enabled = (hpf_i > 0);
                if (hpf_i == 1) dsp.hpf_hz = 80.0f;
                if (hpf_i == 2) dsp.hpf_hz = 120.0f;
                dsp_changed = true;
            }
            ImGui::Dummy(ImVec2(1, 8.0f * s));

            // 3-Band EQ
            ImGui::TextUnformatted("3-смуговий еквалайзер");
            ImGui::SameLine(bw - 38.0f * s);
            dsp_changed |= toggle_switch("##mob_eq_en", &dsp.eq_enabled, pal, s);
            ImGui::SetNextItemWidth(bw);
            dsp_changed |= ImGui::SliderFloat("##m_eq_lo", &dsp.eq_low_db, -12.0f, 12.0f, "Низькі: %+.1f дБ");
            ImGui::SetNextItemWidth(bw);
            dsp_changed |= ImGui::SliderFloat("##m_eq_md", &dsp.eq_mid_db, -12.0f, 12.0f, "Середні: %+.1f дБ");
            ImGui::SetNextItemWidth(bw);
            dsp_changed |= ImGui::SliderFloat("##m_eq_hi", &dsp.eq_high_db, -12.0f, 12.0f, "Високі: %+.1f дБ");
            ImGui::Dummy(ImVec2(1, 8.0f * s));

            // Compressor
            ImGui::TextUnformatted("Компресор + Лімітер (-0.5 dBFS)");
            ImGui::SameLine(bw - 38.0f * s);
            dsp_changed |= toggle_switch("##mob_cmp_en", &dsp.comp_enabled, pal, s);
            ImGui::SetNextItemWidth(bw);
            dsp_changed |= ImGui::SliderFloat("##m_cmp_th", &dsp.comp_thresh_db, -40.0f, 0.0f, "Поріг: %.0f дБ");
            ImGui::SetNextItemWidth(bw);
            dsp_changed |= ImGui::SliderFloat("##m_cmp_rt", &dsp.comp_ratio, 1.0f, 12.0f, "Співвідн.: %.1f:1");
            ImGui::Dummy(ImVec2(1, 8.0f * s));

            // Headphone Master Volume
            ImGui::Separator();
            ImGui::Dummy(ImVec2(1, 4.0f * s));
            ImGui::TextUnformatted("Гучність навушників (Master)");
            ImGui::SetNextItemWidth(bw);
            if (ImGui::SliderFloat("##m_mst_vol", &master_db, -48.0f, 6.0f, "%+.1f дБ")) {
                engine.set_master_gain_mute(master_db, master_mute);
            }
        } else {
            // ---- TAB 3: ЯКІСТЬ (Theme, Latency Presets, Format, Rate) ----
            ImGui::PushFont(fonts.bold, 13.0f * s);
            ImGui::TextUnformatted("Якість, затримка і тема");
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(1, 6.0f * s));

            static const char* kThemes[2] = {"Темна тема", "Світла тема"};
            int th_i = prefs.dark_theme ? 0 : 1;
            if (segmented_control("##mob_th", kThemes, 2, &th_i, pal, s, nullptr, 28.0f)) {
                prefs.dark_theme = (th_i == 0);
                engine.set_ui_prefs(prefs);
            }
            ImGui::Dummy(ImVec2(1, 10.0f * s));

            ImGui::Text("Затримка буфера: %d мс", cfg.buffer_latency_ms);
            if (studio_slider_int("##mob_lat_sl", &cfg.buffer_latency_ms, 1, 2000, pal, s, bw)) {
                cfg_changed = true;
            }
            ImGui::Dummy(ImVec2(1, 6.0f * s));

            ImGui::TextDisabled("Швидкі пресети:");
            for (size_t i = 0; i < presets.size(); ++i) {
                char pbl[64], pbid[24];
                std::snprintf(pbl, sizeof(pbl), "%s (%d мс)", presets[i].name.c_str(),
                              presets[i].latency_ms);
                std::snprintf(pbid, sizeof(pbid), "##mpr_%zu", i);
                if (studio_button(pbid, pbl, pal, s, IconId::kNone, false,
                                  cfg.buffer_latency_ms == presets[i].latency_ms, 26.0f, bw)) {
                    engine.apply_latency_preset(presets[i].id);
                    cfg = engine.settings();
                }
            }
            ImGui::Dummy(ImVec2(1, 10.0f * s));

            ImGui::TextDisabled("Формат аудіо:");
            static const AudioFormatMode kMModes[5] = {
                AudioFormatMode::kPcm16,  AudioFormatMode::kPcm24,     AudioFormatMode::kPcm32f,
                AudioFormatMode::kOpusLL, AudioFormatMode::kImaAdpcm,
            };
            static const char* kMLbls[5] = {"PCM 16", "PCM 24", "PCM 32f", "Opus LL", "ADPCM"};
            const float btn_w = (bw - 8.0f * s) * 0.5f;
            for (int i = 0; i < 5; ++i) {
                if (i % 2 == 1) ImGui::SameLine(0, 8.0f * s);
                char fid[24];
                std::snprintf(fid, sizeof(fid), "##mfmt_%d", i);
                if (studio_button(fid, kMLbls[i], pal, s, IconId::kNone, false,
                                  cfg.audio_format == kMModes[i], 26.0f, btn_w)) {
                    cfg.audio_format = kMModes[i];
                    cfg_changed = true;
                }
            }
        }

        ImGui::EndChild();
        ImGui::PopStyleVar();

        // Bottom Phone Navigation Tabbar
        const float tb_y = sc0.y + sc_h - tabbar_h;
        dl->AddRectFilled(ImVec2(sc0.x + 1.0f, tb_y), ImVec2(sc0.x + sc_w - 1.0f, sc0.y + sc_h - 1.0f),
                          pal.bg_topbar, inner_r, ImDrawFlags_RoundCornersBottom);
        dl->AddLine(ImVec2(sc0.x, tb_y), ImVec2(sc0.x + sc_w, tb_y), pal.border_subtle, 1.0f);

        static const char* kMobTabs[4] = {"Мережа", "Мікшер", "Обробка", "Якість"};
        static const IconId kMobIcons[4] = {IconId::kDevicesTab, IconId::kSliders, IconId::kFx,
                                            IconId::kMonitoringTab};
        const float tw = sc_w / 4.0f;
        for (int i = 0; i < 4; ++i) {
            const ImVec2 tp{sc0.x + float(i) * tw, tb_y};
            char tid[24];
            std::snprintf(tid, sizeof(tid), "##mtab_%d", i);
            ImGui::SetCursorScreenPos(tp);
            if (ImGui::InvisibleButton(tid, ImVec2(tw, tabbar_h))) {
                nav.mobile_tab = i;
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            const bool active = (nav.mobile_tab == i);
            const ImU32 col = active ? pal.accent_blue : pal.text_muted;
            draw_icon(dl, kMobIcons[i], ImVec2(tp.x + tw * 0.5f, tp.y + 19.0f * s), 16.0f * s, col, 1.5f);
            ImGui::PushFont(active ? fonts.bold : fonts.regular, 10.5f * s);
            const ImVec2 tsz = ImGui::CalcTextSize(kMobTabs[i]);
            dl->AddText(ImVec2(tp.x + (tw - tsz.x) * 0.5f, tp.y + 34.0f * s), col, kMobTabs[i]);
            ImGui::PopFont();
        }
    }

    // =========================================================================
    // RIGHT: LIVE PERSONAL MONITOR BUS SERVER (UDP 5020, UP TO 8 IEM CLIENTS)
    // =========================================================================
    {
        const ImVec2 rp{side_by_side ? (start_x + phone_w + 28.0f * s) : start_x,
                        side_by_side ? start_y : (start_y + phone_h + 20.0f * s)};
        const float rpad = 18.0f * s;
        const float rin_w = panel_w - rpad * 2.0f;

        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);
        float ry = rp.y + rpad;

        draw_icon(dl, IconId::kHeadphones, ImVec2(rp.x + rpad + 10.0f * s, ry + 11.0f * s), 18.0f * s,
                  pal.accent_teal, 1.6f);
        ImGui::PushFont(fonts.bold, 16.0f * s);
        dl->AddText(ImVec2(rp.x + rpad + 28.0f * s, ry + 2.0f * s), pal.text_primary,
                    "Personal Monitor Bus Server");
        ImGui::PopFont();
        ImGui::PushFont(fonts.regular, 11.5f * s);
        dl->AddText(ImVec2(rp.x + rpad, ry + 25.0f * s), pal.text_muted,
                    "Нативний сервер IEM-моніторингу (UDP 5020 · до 8 смартфонів / планшетів)");
        ImGui::PopFont();
        ry += 48.0f * s;

        std::string lan_ip = "127.0.0.1";
        for (const auto& n : nics) {
            if (!n.ipv4.empty() && n.ipv4.rfind("127.", 0) != 0) {
                lan_ip = n.ipv4;
                break;
            }
        }
        char addr_buf[96];
        std::snprintf(addr_buf, sizeof(addr_buf), "Адреса підключення: %s:%u  (%s)", lan_ip.c_str(),
                      unsigned(cfg.monitor_port),
                      cfg.monitor_server_enabled ? "Сервер активний" : "Вимкнено");
        ImGui::SetCursorScreenPos(ImVec2(rp.x + rpad, ry));
        draw_badge(addr_buf, cfg.monitor_server_enabled ? pal.accent_green_bg : pal.bg_pill,
                   cfg.monitor_server_enabled ? pal.accent_green : pal.text_muted, 0, s);
        ry += 30.0f * s;

        // Server Enable toggle
        ImGui::PushFont(fonts.regular, 12.5f * s);
        dl->AddText(ImVec2(rp.x + rpad, ry + 4.0f * s), pal.text_primary,
                    "Увімкнути Personal Monitor Server (UDP 5020)");
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(rp.x + panel_w - rpad - 38.0f * s, ry + 2.0f * s));
        cfg_changed |= toggle_switch("##mb_srv_en", &cfg.monitor_server_enabled, pal, s);
        ry += 32.0f * s;

        // Broadcast name
        char sname[64];
        std::snprintf(sname, sizeof(sname), "%s", cfg.studio_broadcast_name.c_str());
        ImGui::SetCursorScreenPos(ImVec2(rp.x + rpad, ry));
        ImGui::SetNextItemWidth(rin_w);
        if (ImGui::InputText("##mb_sname", sname, sizeof(sname))) {
            cfg.studio_broadcast_name = sname;
            cfg_changed = true;
        }
        studio_tooltip("Назва студії, видима на iOS / Android при автопошуку (UDP 5021)", pal, s);
        ry += 32.0f * s;

        // Multi-Channel Flow toggle + count
        ImGui::PushFont(fonts.regular, 12.5f * s);
        dl->AddText(ImVec2(rp.x + rpad, ry + 4.0f * s), pal.text_primary,
                    "Multi-Channel Monitor Flow (kMonitorAudioFlow)");
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(rp.x + panel_w - rpad - 38.0f * s, ry + 2.0f * s));
        cfg_changed |= toggle_switch("##mb_flow_en", &cfg.monitor_flow_enabled, pal, s);
        ry += 30.0f * s;

        if (cfg.monitor_flow_enabled) {
            ImGui::SetCursorScreenPos(ImVec2(rp.x + rpad, ry));
            ImGui::SetNextItemWidth(rin_w);
            cfg_changed |= ImGui::SliderInt("##mb_flow_ch", &cfg.monitor_flow_channels, 2, 16,
                                            "Каналів у Flow на клієнт: %d");
            ry += 30.0f * s;
        }

        // Telemetry stats line
        char mstats[128];
        std::snprintf(mstats, sizeof(mstats), "Paced: %llu · Flow TX: %llu · Dup TX: %llu",
                      static_cast<unsigned long long>(tel.monitor_paced_chunks),
                      static_cast<unsigned long long>(tel.monitor_flow_pkts_tx),
                      static_cast<unsigned long long>(tel.monitor_dup_pkts_tx));
        ImGui::PushFont(fonts.mono, 11.0f * s);
        dl->AddText(ImVec2(rp.x + rpad, ry), pal.text_muted, mstats);
        ImGui::PopFont();
        ry += 24.0f * s;
        dl->AddLine(ImVec2(rp.x + rpad, ry), ImVec2(rp.x + panel_w - rpad, ry), pal.border_subtle, 1.0f);
        ry += 14.0f * s;

        // Connected IEM Clients
        char cl_hdr[64];
        std::snprintf(cl_hdr, sizeof(cl_hdr), "Підключені IEM-клієнти (%zu / 8)",
                      tel.monitor_clients.size());
        ImGui::PushFont(fonts.bold, 13.0f * s);
        dl->AddText(ImVec2(rp.x + rpad, ry), pal.text_primary, cl_hdr);
        ImGui::PopFont();
        ry += 26.0f * s;

        if (tel.monitor_clients.empty()) {
            dl->AddRectFilled(ImVec2(rp.x + rpad, ry), ImVec2(rp.x + panel_w - rpad, ry + 64.0f * s),
                              pal.bg_row, 8.0f * s);
            ImGui::PushFont(fonts.regular, 12.0f * s);
            dl->AddText(ImVec2(rp.x + rpad + 12.0f * s, ry + 14.0f * s), pal.text_secondary,
                        "Очікування підключення клієнтів CrossLink IEM…");
            dl->AddText(ImVec2(rp.x + rpad + 12.0f * s, ry + 34.0f * s), pal.text_muted,
                        "Відкрийте застосунок на iOS / Android у тій же Wi-Fi мережі.");
            ImGui::PopFont();
            ry += 76.0f * s;
        } else {
            for (const auto& cl : tel.monitor_clients) {
                dl->AddRectFilled(ImVec2(rp.x + rpad, ry), ImVec2(rp.x + panel_w - rpad, ry + 48.0f * s),
                                  pal.bg_row, 8.0f * s);
                ImGui::PushFont(fonts.bold, 12.2f * s);
                dl->AddText(ImVec2(rp.x + rpad + 10.0f * s, ry + 6.0f * s), pal.text_primary,
                            cl.name.c_str());
                ImGui::PopFont();
                char sub[96];
                std::snprintf(sub, sizeof(sub), "%s · %u мс · TX %llu пак.", cl.address.c_str(),
                              unsigned(cl.latency_ms), static_cast<unsigned long long>(cl.packets_tx));
                ImGui::PushFont(fonts.mono, 10.5f * s);
                dl->AddText(ImVec2(rp.x + rpad + 10.0f * s, ry + 25.0f * s), pal.text_muted, sub);
                ImGui::PopFont();

                // Bitrate combo
                static const uint16_t kBrOpts[5] = {64, 96, 128, 192, 256};
                static const char* kBrLbls[5] = {"64k", "96k", "128k", "192k", "256k"};
                int bi = 4;
                for (int i = 0; i < 5; ++i) {
                    if (kBrOpts[i] == cl.bitrate_kbps) bi = i;
                }
                char cid[32], mid[32];
                std::snprintf(cid, sizeof(cid), "##clbr_%d", cl.slot);
                std::snprintf(mid, sizeof(mid), "##clmt_%d", cl.slot);
                ImGui::SetCursorScreenPos(ImVec2(rp.x + panel_w - rpad - 144.0f * s, ry + 11.0f * s));
                ImGui::SetNextItemWidth(68.0f * s);
                if (ImGui::Combo(cid, &bi, kBrLbls, 5)) {
                    engine.set_monitor_client_bitrate(cl.slot, kBrOpts[bi]);
                }
                ImGui::SetCursorScreenPos(ImVec2(rp.x + panel_w - rpad - 70.0f * s, ry + 11.0f * s));
                if (studio_button(mid, cl.muted ? "Muted" : "Mute", pal, s, IconId::kNone, false, cl.muted,
                                  24.0f, 62.0f)) {
                    engine.set_monitor_client_mute(cl.slot, !cl.muted);
                }
                ry += 54.0f * s;
            }
        }

        const float rh = std::max(phone_h, (ry + rpad) - rp.y);
        dl->ChannelsSetCurrent(0);
        dl->AddRectFilled(rp, ImVec2(rp.x + panel_w, rp.y + rh), pal.bg_card, 14.0f * s);
        dl->AddRect(rp, ImVec2(rp.x + panel_w, rp.y + rh), pal.border, 14.0f * s, 0, 1.0f);
        dl->ChannelsMerge();

        ImGui::SetCursorScreenPos(st0);
        const float total_h =
            side_by_side ? (pad_y * 2.0f + rh) : ((rp.y + rh) - st0.y + pad_y);
        ImGui::Dummy(ImVec2(avail_w, total_h));
    }
    ImGui::EndChild();

    if (cfg_changed) engine.apply_settings(cfg, true);
    if (dsp_changed) engine.set_monitor_dsp(dsp);
}

}  // namespace cls::ui
