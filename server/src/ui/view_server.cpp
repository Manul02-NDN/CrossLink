#include "ui/view_server.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "platform/app_paths.hpp"
#include "ui/studio_icons.hpp"
#include "ui/studio_widgets.hpp"

namespace cls::ui {

void ServerUiState::show_toast(const std::string& msg, bool is_err, double duration_s) {
    toast_text = msg;
    toast_is_error = is_err;
    toast_until_time = ImGui::GetTime() + duration_s;
}

namespace {

IconId pick_device_icon(const PhysicalAudioEndpoint& d) {
    if (d.input_channels > 0 && d.output_channels == 0) return IconId::kMic;
    if (d.output_channels > 0 && d.input_channels == 0) return IconId::kSpeaker;
    return IconId::kAudioWave;
}

}  // namespace

void render_server_view(AudioServerEngine& engine, ServerUiState& ui_state,
                        const StudioPalette& pal, const StudioFonts& fonts, float s) {
    const auto tel = engine.telemetry();
    const auto devs = engine.physical_devices();
    const auto ctrls = engine.discovered_controllers();
    const auto nics = engine.network_adapters();
    const auto l2s = engine.l2_adapters();
    ServerSettings cfg = engine.settings();
    bool cfg_changed = false;

    const float pad_x = 28.0f * s;
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float content_w = std::max(760.0f * s, avail_w - pad_x * 2.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImGui::SetCursorPos(ImVec2(pad_x, 20.0f * s));
    ImGui::BeginGroup();

    // =========================================================================
    // HEADER ROW: Host title + Live Transport Badge + Diagnostic Channel Test
    // =========================================================================
    {
        const ImVec2 hp = ImGui::GetCursorScreenPos();
        ImGui::PushFont(fonts.bold, 23.0f * s);
        dl->AddText(hp, pal.text_primary, "Аудіо-сервер протоколу CrossLink");
        ImGui::PopFont();

        char sub[192];
        std::snprintf(sub, sizeof(sub),
                      "%s (%s · %s) · %d фіз. пристроїв активні · TX %d кан. / RX %d кан.",
                      engine.local_host_name().c_str(), engine.local_os_name().c_str(),
                      engine.local_primary_ip().c_str(), tel.active_physical_devices,
                      tel.mapped_tx_channels, tel.mapped_rx_channels);
        ImGui::PushFont(fonts.regular, 12.5f * s);
        dl->AddText(ImVec2(hp.x, hp.y + 30.0f * s), pal.text_muted, sub);
        ImGui::PopFont();

        float rx = hp.x + content_w;
        const float btn_y = hp.y + 10.0f * s;

        const float rst_w = 128.0f * s;
        rx -= rst_w;
        ImGui::SetCursorScreenPos(ImVec2(rx, btn_y + 2.0f * s));
        if (ghost_button("##rst_tel", "Скинути лічильники", pal, s, pal.text_secondary, 28.0f)) {
            engine.reset_telemetry_counters();
            ui_state.show_toast("Лічильники втрат та XRuns скинуто");
        }

        const float tst_w = 112.0f * s;
        rx -= (tst_w + 8.0f * s);
        ImGui::SetCursorScreenPos(ImVec2(rx, btn_y));
        if (studio_button("##ch_test", tel.channel_test_active ? "Стоп тесту" : "Тест каналу", pal, s,
                          IconId::kNone, false, tel.channel_test_active, 30.0f, 112.0f)) {
            engine.toggle_channel_test();
            ui_state.show_toast(engine.is_channel_test_active()
                                    ? "Запущено loopback-тест кодування/декодування CrossLink"
                                    : "Тест каналу зупинено");
        }

        const float bw = calc_badge_width(tel.transport_badge.c_str(), s);
        rx -= (bw + 10.0f * s);
        ImGui::SetCursorScreenPos(ImVec2(rx, btn_y + 5.5f * s));
        draw_badge(tel.transport_badge.c_str(), pal.accent_blue_bg, pal.accent_blue,
                   pal.accent_blue_border, s);

        ImGui::SetCursorScreenPos(ImVec2(hp.x, hp.y + 58.0f * s));
    }

    // =========================================================================
    // TOP TELEMETRY STRIP: 4 Compact Studio KPI Cards
    // =========================================================================
    {
        const float gap = 12.0f * s;
        const float kw = (content_w - gap * 3.0f) / 4.0f;
        const float kh = 104.0f * s;

        char k1_tr[32], k1_val[32], k1_sub[96];
        std::snprintf(k1_tr, sizeof(k1_tr), "%llu pps", static_cast<unsigned long long>(tel.packets_per_sec));
        std::snprintf(k1_val, sizeof(k1_val), "%.1f", tel.total_mbps);
        std::snprintf(k1_sub, sizeof(k1_sub), "TX %.1f · RX %.1f Мбіт/с · %s", tel.tx_mbps, tel.rx_mbps,
                      tel.codec_short_label.c_str());

        char k2_val[32], k2_sub[96];
        std::snprintf(k2_val, sizeof(k2_val), "%.1f", tel.effective_latency_ms);
        std::snprintf(k2_sub, sizeof(k2_sub), "RTT %.1f мс · Джиттер ±%.2f мс", tel.rtt_ms, tel.jitter_ms);

        char k3_tr[48], k3_val[32], k3_sub[96];
        std::snprintf(k3_tr, sizeof(k3_tr), "%llu/%llu",
                      static_cast<unsigned long long>(tel.packets_recovered),
                      static_cast<unsigned long long>(tel.packets_total));
        std::snprintf(k3_val, sizeof(k3_val), "%.2f", tel.loss_pct);
        std::snprintf(k3_sub, sizeof(k3_sub), "Втрат: %llu · XRuns: %llu",
                      static_cast<unsigned long long>(tel.packets_lost),
                      static_cast<unsigned long long>(tel.xruns));

        char k4_val[32];
        if (tel.clock_synced) std::snprintf(k4_val, sizeof(k4_val), "±%.0f", tel.clock_sigma_us);
        else std::snprintf(k4_val, sizeof(k4_val), "±0");

        draw_kpi_card("kpi_net", "Мережевий трафік", k1_tr, false, k1_val, "Мбіт/с", k1_sub,
                      float(std::clamp(tel.total_mbps / 50.0, 0.04, 1.0)), pal.accent_blue, pal, fonts, s,
                      kw, kh);
        ImGui::SameLine(0, gap);
        draw_kpi_card("kpi_lat", "Затримка і джиттер", tel.adaptive_mode ? "Авто" : "Фікс.", true, k2_val,
                      "мс", k2_sub, float(std::clamp(tel.effective_latency_ms / 50.0, 0.05, 1.0)),
                      pal.accent_purple, pal, fonts, s, kw, kh);
        ImGui::SameLine(0, gap);
        draw_kpi_card("kpi_loss", "Втрати та провали", k3_tr, false, k3_val, "%", k3_sub,
                      tel.loss_pct < 0.1 ? 1.0f : float(std::clamp(1.0 - tel.loss_pct / 5.0, 0.1, 1.0)),
                      tel.loss_pct < 0.5 ? pal.accent_green : pal.accent_red, pal, fonts, s, kw, kh);
        ImGui::SameLine(0, gap);
        draw_kpi_card("kpi_clk", "Тактування протоколу", tel.transport_short.c_str(), false, k4_val,
                      "мкс", tel.clock_status_line.c_str(), tel.clock_synced ? 0.92f : 0.25f,
                      tel.clock_synced ? pal.accent_green : pal.accent_blue, pal, fonts, s, kw, kh);
    }

    ImGui::Dummy(ImVec2(1, 16.0f * s));

    // =========================================================================
    // MAIN TWO-COLUMN LAYOUT
    //   Left  (46%): Physical OS Audio Devices + Native CrossLink Controller Integration
    //   Right (54%): 1) Transport & Network Hardware, 2) Codec, 3) Protocol Settings
    // =========================================================================
    const float col_gap = 18.0f * s;
    const float left_w = (content_w - col_gap) * 0.46f;
    const float right_w = content_w - col_gap - left_w;
    const ImVec2 cols_origin = ImGui::GetCursorScreenPos();
    const float pad = 16.0f * s;

    // -------------------------------------------------------------------------
    // LEFT COLUMN
    // -------------------------------------------------------------------------
    ImGui::BeginGroup();
    {
        // ---- CARD L1: Фізичні аудіопристрої ОС -> Протокол CrossLink ----
        {
            dl->ChannelsSplit(2);
            dl->ChannelsSetCurrent(1);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            float y = p0.y + 14.0f * s;

            ImGui::PushFont(fonts.bold, 14.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y), pal.text_primary, "Фізичні аудіопристрої");
            ImGui::PopFont();

            char dsub[128];
            std::snprintf(dsub, sizeof(dsub),
                          "Перетворення апаратних I/O у протокол CrossLink · %d/%d активні (макс. %d)",
                          tel.active_physical_devices, int(devs.size()), kMaxPhysicalBridgeDevices);
            ImGui::PushFont(fonts.regular, 11.5f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 20.0f * s), pal.text_muted, dsub);
            ImGui::PopFont();

            ImGui::SetCursorScreenPos(ImVec2(p0.x + left_w - pad - 28.0f * s, y + 2.0f * s));
            if (icon_button("##ref_hw", IconId::kRefresh, pal, s, 28.0f, true, pal.text_secondary,
                            "Оновити фізичні аудіопристрої та мережеві адаптери")) {
                engine.refresh_hardware();
                ui_state.show_toast("Список фізичних пристроїв і мережевих інтерфейсів оновлено");
            }
            y += 48.0f * s;

            if (devs.empty()) {
                dl->AddLine(ImVec2(p0.x + 8.0f * s, y), ImVec2(p0.x + left_w - 8.0f * s, y),
                            pal.border_subtle, 1.0f);
                ImGui::PushFont(fonts.regular, 12.5f * s);
                dl->AddText(ImVec2(p0.x + pad, y + 14.0f * s), pal.text_muted,
                            "Фізичних аудіопристроїв ОС не знайдено.");
                ImGui::PopFont();
                y += 44.0f * s;
            } else {
                // Sort enabled devices first for instant visibility, then keep OS order inside a clean scrollable list
                const float list_h = std::min(350.0f * s, float(devs.size()) * 62.0f * s + 10.0f * s);
                ImGui::SetCursorScreenPos(ImVec2(p0.x + 2.0f * s, y));
                ImGui::BeginChild("##phys_dev_list", ImVec2(left_w - 4.0f * s, list_h), false);
                ImDrawList* ldl = ImGui::GetWindowDrawList();
                const float lw = ImGui::GetContentRegionAvail().x;
                float ly = ImGui::GetCursorScreenPos().y;
                const float lx0 = ImGui::GetCursorScreenPos().x;

                for (size_t i = 0; i < devs.size(); ++i) {
                    const auto& d = devs[i];
                    ImGui::PushID(int(i));
                    const float rh = d.enabled ? 68.0f * s : 54.0f * s;
                    const float rcy = ly + 27.0f * s;
                    ldl->AddLine(ImVec2(lx0 + 6.0f * s, ly), ImVec2(lx0 + lw - 6.0f * s, ly),
                                 pal.border_subtle, 1.0f);

                    float x = lx0 + pad - 2.0f * s;
                    const float ib = 30.0f * s;
                    ldl->AddRectFilled(ImVec2(x, rcy - ib * 0.5f), ImVec2(x + ib, rcy + ib * 0.5f),
                                       d.enabled ? pal.accent_blue_bg : pal.bg_pill, 8.0f * s);
                    draw_icon(ldl, pick_device_icon(d), ImVec2(x + ib * 0.5f, rcy), 15.0f * s,
                              d.enabled ? pal.accent_blue : pal.text_muted, 1.5f);
                    x += ib + 10.0f * s;

                    const std::string disp_name = truncate_utf8(d.name, 26);
                    ImGui::PushFont(fonts.bold, 13.0f * s);
                    const ImVec2 nsz = ImGui::CalcTextSize(disp_name.c_str());
                    ldl->AddText(ImVec2(x, ly + 8.0f * s), d.enabled ? pal.text_primary : pal.text_secondary,
                                 disp_name.c_str());
                    ImGui::PopFont();

                    float bx = x + nsz.x + 8.0f * s;
                    ImGui::SetCursorScreenPos(ImVec2(bx, ly + 7.0f * s));
                    draw_badge(d.backend.c_str(), pal.bg_pill_active, pal.text_secondary,
                               pal.border_subtle, s);
                    bx += calc_badge_width(d.backend.c_str(), s) + 6.0f * s;

                    if (d.enabled && (d.tx_ch_count > 0 || d.rx_ch_count > 0)) {
                        auto fmt_rng = [](const char* pfx, int st, int cnt, char* buf, size_t n) {
                            if (cnt == 1) std::snprintf(buf, n, "%s %d", pfx, st + 1);
                            else std::snprintf(buf, n, "%s %d–%d", pfx, st + 1, st + cnt);
                        };
                        char chb[48], txb[24], rxb[24];
                        if (d.tx_ch_count > 0 && d.rx_ch_count > 0) {
                            fmt_rng("TX", d.tx_ch_start, d.tx_ch_count, txb, sizeof(txb));
                            fmt_rng("RX", d.rx_ch_start, d.rx_ch_count, rxb, sizeof(rxb));
                            std::snprintf(chb, sizeof(chb), "%s · %s", txb, rxb);
                        } else if (d.tx_ch_count > 0) {
                            fmt_rng("TX Ch", d.tx_ch_start, d.tx_ch_count, chb, sizeof(chb));
                        } else {
                            fmt_rng("RX Ch", d.rx_ch_start, d.rx_ch_count, chb, sizeof(chb));
                        }
                        if (bx + calc_badge_width(chb, s) < lx0 + lw - pad - 42.0f * s) {
                            ImGui::SetCursorScreenPos(ImVec2(bx, ly + 7.0f * s));
                            draw_badge(chb, pal.accent_green_bg, pal.accent_green, 0, s);
                        }
                    }

                    char rsub[144];
                    std::snprintf(rsub, sizeof(rsub), "In %d / Out %d · %u Гц%s", d.input_channels,
                                  d.output_channels, d.sample_rate,
                                  d.enabled ? (d.connected ? " · Онлайн" : " · Готовий") : " · Вимкнено");
                    ImGui::PushFont(fonts.regular, 11.5f * s);
                    ldl->AddText(ImVec2(x, ly + 29.0f * s), pal.text_muted, rsub);
                    ImGui::PopFont();

                    if (d.enabled) {
                        const float vu_w = std::max(80.0f * s, lw - (x - lx0) - pad - 48.0f * s);
                        const float pk = std::max(d.peak_in_dbfs, d.peak_out_dbfs);
                        draw_horizontal_vu_bar(ldl, ImVec2(x, ly + 49.0f * s), vu_w, 6.0f * s, pk, pal, s);
                    }

                    ImGui::SetCursorScreenPos(ImVec2(lx0 + lw - pad - 36.0f * s, rcy - 10.0f * s));
                    bool en = d.enabled;
                    if (toggle_switch("##pdev_en", &en, pal, s)) {
                        if (!engine.set_physical_device_enabled(d.uid, en) && en) {
                            ui_state.show_toast("Досягнуто ліміт активних фізичних пристроїв (макс. 7)", true);
                        }
                    }

                    ImGui::SetCursorScreenPos(ImVec2(lx0, ly));
                    ImGui::Dummy(ImVec2(lw, rh));
                    ly += rh;
                    ImGui::PopID();
                }
                ImGui::EndChild();
                y += list_h;
            }

            y += 8.0f * s;
            const float h1 = y - p0.y;
            dl->ChannelsSetCurrent(0);
            dl->AddRectFilled(p0, ImVec2(p0.x + left_w, p0.y + h1), pal.bg_card, 12.0f * s);
            dl->AddRect(p0, ImVec2(p0.x + left_w, p0.y + h1), pal.border, 12.0f * s, 0, 1.0f);
            dl->ChannelsMerge();
            ImGui::SetCursorScreenPos(p0);
            ImGui::Dummy(ImVec2(left_w, h1));
        }

        ImGui::Dummy(ImVec2(1, 14.0f * s));

        // ---- CARD L2: Нативна інтеграція з CrossLink Controller ----
        {
            dl->ChannelsSplit(2);
            dl->ChannelsSetCurrent(1);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            float y = p0.y + 14.0f * s;

            ImGui::PushFont(fonts.bold, 14.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y), pal.text_primary, "Інтеграція з CrossLink Controller");
            ImGui::PopFont();

            const char* cbadge = tel.controller_connected ? "Підключено" : "Очікування";
            const float cbw = calc_badge_width(cbadge, s);
            ImGui::SetCursorScreenPos(ImVec2(p0.x + left_w - pad - 28.0f * s - 8.0f * s - cbw, y + 2.0f * s));
            draw_badge(cbadge, tel.controller_connected ? pal.accent_green_bg : pal.accent_blue_bg,
                       tel.controller_connected ? pal.accent_green : pal.accent_blue, 0, s);

            ImGui::SetCursorScreenPos(ImVec2(p0.x + left_w - pad - 28.0f * s, y - 1.0f * s));
            if (icon_button("##scan_ctrl", IconId::kRefresh, pal, s, 28.0f, true, pal.text_secondary,
                            "Знайти CrossLink Controller у локальній мережі (UDP 5021 / Grid L2)")) {
                engine.scan_for_controllers_async();
                ui_state.show_toast("Пошук CrossLink Controller у мережі...");
            }

            ImGui::PushFont(fonts.regular, 11.5f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 21.0f * s), pal.text_muted,
                        tel.controller_sync_status.c_str());
            ImGui::PopFont();
            y += 46.0f * s;

            dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + left_w - pad, y), pal.border_subtle, 1.0f);
            y += 12.0f * s;

            // Native Controller sync toggles
            auto ctrl_toggle = [&](const char* tid, const char* lbl, bool* val) {
                ImGui::PushFont(fonts.regular, 12.5f * s);
                dl->AddText(ImVec2(p0.x + pad, y + 3.0f * s), pal.text_secondary, lbl);
                ImGui::PopFont();
                ImGui::SetCursorScreenPos(ImVec2(p0.x + left_w - pad - 36.0f * s, y + 1.0f * s));
                if (toggle_switch(tid, val, pal, s)) cfg_changed = true;
                y += 30.0f * s;
            };
            ctrl_toggle("##auto_ctrl", "Авто-підключення до знайденого / вхідного Controller",
                        &cfg.auto_connect_controller);
            ctrl_toggle("##csync_en", "Двосторонній ControlSync (кодек, бітрейт, буфер)",
                        &cfg.control_sync_enabled);

            // ControlSync stats chip line
            char cs_line[128];
            std::snprintf(cs_line, sizeof(cs_line), "ControlSync: TX %llu / RX %llu · Rev #%llu · UDP Discovery %u",
                          static_cast<unsigned long long>(tel.control_sync_tx),
                          static_cast<unsigned long long>(tel.control_sync_rx),
                          static_cast<unsigned long long>(tel.last_control_sync_rev),
                          unsigned(cfg.discovery_port));
            ImGui::PushFont(fonts.mono, 11.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 2.0f * s), pal.text_muted, cs_line);
            ImGui::PopFont();
            y += 26.0f * s;

            // Direct Controller IP:Port link row (for CLAP v1 UDP)
            if (cfg.transport == TransportMode::kClapV1Udp) {
                dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + left_w - pad, y), pal.border_subtle, 1.0f);
                y += 12.0f * s;

                static char ip_buf[64] = "";
                static int port_buf = 5005;
                static bool inited = false;
                if (!inited) {
                    std::snprintf(ip_buf, sizeof(ip_buf), "%s",
                                  cfg.manual_controller_ip.empty() ? "127.0.0.1"
                                                                   : cfg.manual_controller_ip.c_str());
                    port_buf = int(cfg.manual_controller_port ? cfg.manual_controller_port : 5005);
                    inited = true;
                }

                ImGui::PushFont(fonts.regular, 12.0f * s);
                dl->AddText(ImVec2(p0.x + pad, y), pal.text_secondary,
                            "Пряме підключення до CrossLink Controller (IP і порт RX контролера)");
                ImGui::PopFont();
                y += 22.0f * s;

                const float btn_w = 104.0f * s;
                const float port_w = 78.0f * s;
                const float ip_w = std::max(110.0f * s, left_w - pad * 2.0f - btn_w - port_w - 16.0f * s);

                ImGui::SetCursorScreenPos(ImVec2(p0.x + pad, y));
                ImGui::SetNextItemWidth(ip_w);
                ImGui::InputText("##ctrl_ip", ip_buf, sizeof(ip_buf));

                ImGui::SetCursorScreenPos(ImVec2(p0.x + pad + ip_w + 8.0f * s, y));
                ImGui::SetNextItemWidth(port_w);
                ImGui::InputInt("##ctrl_port", &port_buf, 0, 0);
                port_buf = std::clamp(port_buf, 1024, 65535);

                ImGui::SetCursorScreenPos(ImVec2(p0.x + left_w - pad - btn_w, y - 1.0f * s));
                if (tel.controller_connected) {
                    if (studio_button("##ctrl_disc", "Відключити", pal, s, IconId::kNone, false, false,
                                      28.0f, 104.0f)) {
                        engine.disconnect_controller();
                        ui_state.show_toast("Відключено від CrossLink Controller");
                    }
                } else {
                    if (studio_button("##ctrl_conn", "Підключити", pal, s, IconId::kLinkChain, true, false,
                                      28.0f, 104.0f)) {
                        if (engine.connect_controller(ip_buf, uint16_t(port_buf), "CrossLink Controller")) {
                            ui_state.show_toast(std::string("Підключено до Controller: ") + ip_buf + ":" +
                                                std::to_string(port_buf));
                        } else {
                            ui_state.show_toast("Не вдалося підключитися до вказаної адреси", true);
                        }
                    }
                }
                y += 38.0f * s;
            }

            // Discovered Controllers list
            if (!ctrls.empty()) {
                dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + left_w - pad, y), pal.border_subtle, 1.0f);
                y += 10.0f * s;
                ImGui::PushFont(fonts.bold, 10.5f * s);
                dl->AddText(ImVec2(p0.x + pad, y), pal.text_muted, "ЗНАЙДЕНІ ВУЗЛИ У МЕРЕЖІ");
                ImGui::PopFont();
                y += 20.0f * s;

                for (size_t i = 0; i < ctrls.size(); ++i) {
                    const auto& c = ctrls[i];
                    ImGui::PushID(500 + int(i));
                    ImGui::PushFont(fonts.regular, 12.5f * s);
                    dl->AddText(ImVec2(p0.x + pad, y + 2.0f * s), pal.text_primary,
                                truncate_utf8(c.name, 28).c_str());
                    ImGui::PopFont();
                    char ep[96];
                    if (c.is_l2) {
                        std::snprintf(ep, sizeof(ep), "Grid L2 · %s", c.mac.c_str());
                    } else {
                        std::snprintf(ep, sizeof(ep), "%s · %s:%u · RTT %u мс", c.os.c_str(),
                                      c.ip.c_str(), unsigned(c.rx_port), c.rtt_ms);
                    }
                    ImGui::PushFont(fonts.regular, 11.0f * s);
                    dl->AddText(ImVec2(p0.x + pad, y + 20.0f * s), pal.text_muted, ep);
                    ImGui::PopFont();

                    if (!c.is_l2) {
                        const float cw = 94.0f * s;
                        ImGui::SetCursorScreenPos(ImVec2(p0.x + left_w - pad - cw, y + 4.0f * s));
                        if (studio_button("##c_sel", c.connected ? "Активний" : "Обрати", pal, s,
                                          IconId::kNone, false, c.connected, 25.0f, 94.0f)) {
                            engine.connect_controller(c.ip, c.rx_port, c.name);
                        }
                    }
                    y += 40.0f * s;
                    ImGui::PopID();
                }
            }

            y += 6.0f * s;
            const float h2 = y - p0.y;
            dl->ChannelsSetCurrent(0);
            dl->AddRectFilled(p0, ImVec2(p0.x + left_w, p0.y + h2), pal.bg_card, 12.0f * s);
            dl->AddRect(p0, ImVec2(p0.x + left_w, p0.y + h2), pal.border, 12.0f * s, 0, 1.0f);
            dl->ChannelsMerge();
            ImGui::SetCursorScreenPos(p0);
            ImGui::Dummy(ImVec2(left_w, h2));
        }
    }
    ImGui::EndGroup();

    // -------------------------------------------------------------------------
    // RIGHT COLUMN: STRICTLY 1) Вид передачі та мережа, 2) Кодек, 3) Протокол
    // -------------------------------------------------------------------------
    ImGui::SetCursorScreenPos(ImVec2(cols_origin.x + left_w + col_gap, cols_origin.y));
    ImGui::BeginGroup();
    {
        // ---- CARD R1: Вид передачі та мережеве обладнання ----
        {
            dl->ChannelsSplit(2);
            dl->ChannelsSetCurrent(1);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            float y = p0.y + 14.0f * s;

            ImGui::PushFont(fonts.bold, 14.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y), pal.text_primary, "Вид передачі та мережеве обладнання");
            ImGui::PopFont();
            ImGui::PushFont(fonts.regular, 11.5f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 20.0f * s), pal.text_muted,
                        cfg.transport == TransportMode::kGridL2Ethernet
                            ? "CrossLink Grid Layer-2 (0x88B6 · Stagebox I/O · без IP)"
                            : "CrossLink CLAP v1 (UDP/IP · CRC32C · DSCP 46 EF · Dual-NIC 1+1)");
            ImGui::PopFont();

            static const char* kTrModes[2] = {"CLAP v1 (UDP)", "Grid L2 (0x88B6)"};
            int tm = int(cfg.transport);
            ImGui::PushFont(fonts.regular, 12.0f * s);
            const float tm_w = calc_segmented_width(kTrModes, 2, s);
            ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - tm_w, y + 2.0f * s));
            if (segmented_control("##tr_mode", kTrModes, 2, &tm, pal, s, nullptr, 30.0f)) {
                cfg.transport = TransportMode(tm);
                if (cfg.transport == TransportMode::kGridL2Ethernet) {
                    cfg.clock_sync_mode =
                        cfg.grid_clock_master ? ClockSyncMode::kGridL2Master : ClockSyncMode::kGridL2Slave;
                } else if (cfg.clock_sync_mode == ClockSyncMode::kGridL2Master ||
                           cfg.clock_sync_mode == ClockSyncMode::kGridL2Slave) {
                    cfg.clock_sync_mode = ClockSyncMode::kMasterClockKalman;
                }
                cfg_changed = true;
            }
            ImGui::PopFont();
            y += 50.0f * s;
            dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + right_w - pad, y), pal.border_subtle, 1.0f);
            y += 14.0f * s;

            const float combo_w = std::max(220.0f * s, right_w * 0.48f);

            if (cfg.transport == TransportMode::kClapV1Udp) {
                std::vector<std::string> nic_labels = {"Авто (маршрут ОС)"};
                std::vector<std::string> nic_ips = {""};
                for (const auto& n : nics) {
                    char lb[160];
                    if (n.link_speed_mbps > 0) {
                        std::snprintf(lb, sizeof(lb), "%s [%s · %u Мбіт/с] — %s",
                                      n.friendly_name.c_str(), n.type_tag.c_str(), n.link_speed_mbps,
                                      n.ipv4.c_str());
                    } else {
                        std::snprintf(lb, sizeof(lb), "%s [%s] — %s", n.friendly_name.c_str(),
                                      n.type_tag.c_str(), n.ipv4.c_str());
                    }
                    nic_labels.emplace_back(lb);
                    nic_ips.push_back(n.ipv4);
                }

                auto draw_nic_row = [&](const char* cid, const char* title, const char* sub,
                                        const char* empty_label, std::string& target_ip) {
                    ImGui::PushFont(fonts.regular, 13.0f * s);
                    dl->AddText(ImVec2(p0.x + pad, y + 1.0f * s), pal.text_primary, title);
                    ImGui::PopFont();
                    ImGui::PushFont(fonts.regular, 11.0f * s);
                    dl->AddText(ImVec2(p0.x + pad, y + 19.0f * s), pal.text_muted, sub);
                    ImGui::PopFont();

                    int cur = 0;
                    for (size_t i = 0; i < nic_ips.size(); ++i) {
                        if (nic_ips[i] == target_ip) cur = int(i);
                    }
                    const char* cur_lbl = (cur == 0) ? empty_label : nic_labels[size_t(cur)].c_str();
                    ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - combo_w, y + 4.0f * s));
                    ImGui::SetNextItemWidth(combo_w);
                    if (ImGui::BeginCombo(cid, cur_lbl)) {
                        for (size_t i = 0; i < nic_labels.size(); ++i) {
                            const char* ilbl = (i == 0) ? empty_label : nic_labels[i].c_str();
                            if (ImGui::Selectable(ilbl, int(i) == cur)) {
                                target_ip = nic_ips[i];
                                cfg_changed = true;
                            }
                        }
                        ImGui::EndCombo();
                    }
                    y += 44.0f * s;
                };

                draw_nic_row("##pri_nic", "Основний мережевий інтерфейс",
                             "Ethernet / Wi-Fi адаптер для передачі й прийому AoIP",
                             "Авто (маршрут ОС)", cfg.primary_nic_ip);
                draw_nic_row("##sec_nic", "Резервний інтерфейс (Dual-NIC 1+1)",
                             tel.dual_nic_active ? "Dual-NIC Failover активний"
                                                 : "Опційне резервування іншим мережевим адаптером",
                             "Вимкнено (1 інтерфейс)", cfg.secondary_nic_ip);

                // Ports & MTU compact 4-column row
                dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + right_w - pad, y), pal.border_subtle, 1.0f);
                y += 12.0f * s;
                const float fw = (right_w - pad * 2.0f - 24.0f * s) / 4.0f;
                auto port_box = [&](int idx, const char* id, const char* lbl, int& val, int lo, int hi) {
                    const float fx = p0.x + pad + float(idx) * (fw + 8.0f * s);
                    ImGui::PushFont(fonts.regular, 11.0f * s);
                    dl->AddText(ImVec2(fx, y), pal.text_muted, lbl);
                    ImGui::PopFont();
                    ImGui::SetCursorScreenPos(ImVec2(fx, y + 17.0f * s));
                    ImGui::SetNextItemWidth(fw);
                    if (ImGui::InputInt(id, &val, 0, 0)) {
                        val = std::clamp(val, lo, hi);
                        cfg_changed = true;
                    }
                };
                int rxp = cfg.aoip_rx_port, txp = cfg.aoip_tx_port, dp = cfg.discovery_port, mtu = cfg.mtu;
                port_box(0, "##p_rx", "Порт прийому RX", rxp, 1024, 65535);
                port_box(1, "##p_tx", "Порт передачі TX", txp, 1024, 65535);
                port_box(2, "##p_dc", "Discovery (UDP)", dp, 1024, 65535);
                port_box(3, "##p_mtu", "MTU (байт)", mtu, 512, 9000);
                cfg.aoip_rx_port = uint16_t(rxp);
                cfg.aoip_tx_port = uint16_t(txp);
                cfg.discovery_port = uint16_t(dp);
                cfg.mtu = mtu;
                y += 48.0f * s;
            } else {
                // CrossLink Grid Layer-2 Network Hardware
                std::vector<std::string> l2_labels = {"Автовибір Ethernet адаптера"};
                std::vector<std::string> l2_ids = {""};
                for (const auto& a : l2s) {
                    l2_labels.push_back(a.friendly_name + " (" + a.mac.to_string() + ")");
                    l2_ids.push_back(a.device_name);
                }
                int cur_l2 = 0;
                for (size_t i = 0; i < l2_ids.size(); ++i) {
                    if (l2_ids[i] == cfg.grid_adapter_name) cur_l2 = int(i);
                }
                ImGui::PushFont(fonts.regular, 13.0f * s);
                dl->AddText(ImVec2(p0.x + pad, y + 1.0f * s), pal.text_primary, "Мережевий адаптер L2");
                ImGui::PopFont();
                ImGui::PushFont(fonts.regular, 11.0f * s);
                char gsub[160];
                std::snprintf(gsub, sizeof(gsub), "MAC %s · L2 маршрутів від Controller: %d",
                              tel.grid_local_mac.empty() ? "—" : tel.grid_local_mac.c_str(),
                              tel.grid_active_routes);
                dl->AddText(ImVec2(p0.x + pad, y + 19.0f * s), pal.text_muted, gsub);
                ImGui::PopFont();

                ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - combo_w, y + 4.0f * s));
                ImGui::SetNextItemWidth(combo_w);
                if (ImGui::BeginCombo("##l2_nic", l2_labels[size_t(cur_l2)].c_str())) {
                    for (size_t i = 0; i < l2_labels.size(); ++i) {
                        if (ImGui::Selectable(l2_labels[i].c_str(), int(i) == cur_l2)) {
                            cfg.grid_adapter_name = l2_ids[i];
                            cfg_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                y += 44.0f * s;

                ImGui::PushFont(fonts.regular, 11.5f * s);
                dl->AddText(ImVec2(p0.x + pad, y),
                            tel.grid_native_available ? pal.accent_green : pal.accent_amber,
                            tel.grid_status_text.c_str());
                ImGui::PopFont();
                y += 24.0f * s;

                // VLAN QoS & Grid Clock Master
                ImGui::PushFont(fonts.regular, 12.5f * s);
                dl->AddText(ImVec2(p0.x + pad, y + 3.0f * s), pal.text_secondary,
                            "IEEE 802.1Q / 802.1p VLAN QoS (пріоритет PCP=6 для аудіо)");
                ImGui::PopFont();
                ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - 36.0f * s, y + 1.0f * s));
                if (toggle_switch("##l2_vlan", &cfg.grid_vlan_enabled, pal, s)) cfg_changed = true;
                y += 32.0f * s;

                if (cfg.grid_vlan_enabled) {
                    const float hw = (right_w - pad * 2.0f - 12.0f * s) * 0.5f;
                    ImGui::SetCursorScreenPos(ImVec2(p0.x + pad, y));
                    ImGui::SetNextItemWidth(hw);
                    if (ImGui::SliderInt("##vlan_id", &cfg.grid_vlan_id, 0, 4094, "VLAN ID: %d")) {
                        cfg_changed = true;
                    }
                    ImGui::SetCursorScreenPos(ImVec2(p0.x + pad + hw + 12.0f * s, y));
                    ImGui::SetNextItemWidth(hw);
                    if (ImGui::SliderInt("##vlan_pcp", &cfg.grid_pcp, 0, 7, "PCP: %d")) {
                        cfg_changed = true;
                    }
                    y += 32.0f * s;
                }

                ImGui::PushFont(fonts.regular, 12.5f * s);
                dl->AddText(ImVec2(p0.x + pad, y + 3.0f * s), pal.text_secondary,
                            "Працювати L2 Clock Master (вимкнено = Slave за Controller)");
                ImGui::PopFont();
                ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - 36.0f * s, y + 1.0f * s));
                if (toggle_switch("##l2_cm", &cfg.grid_clock_master, pal, s)) {
                    cfg.clock_sync_mode =
                        cfg.grid_clock_master ? ClockSyncMode::kGridL2Master : ClockSyncMode::kGridL2Slave;
                    cfg_changed = true;
                }
                y += 32.0f * s;
            }

            y += 6.0f * s;
            const float hr1 = y - p0.y;
            dl->ChannelsSetCurrent(0);
            dl->AddRectFilled(p0, ImVec2(p0.x + right_w, p0.y + hr1), pal.bg_card, 12.0f * s);
            dl->AddRect(p0, ImVec2(p0.x + right_w, p0.y + hr1), pal.border, 12.0f * s, 0, 1.0f);
            dl->ChannelsMerge();
            ImGui::SetCursorScreenPos(p0);
            ImGui::Dummy(ImVec2(right_w, hr1));
        }

        ImGui::Dummy(ImVec2(1, 14.0f * s));

        // ---- CARD R2: Налаштування кодека ----
        {
            dl->ChannelsSplit(2);
            dl->ChannelsSetCurrent(1);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            float y = p0.y + 14.0f * s;

            ImGui::PushFont(fonts.bold, 14.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y), pal.text_primary, "Налаштування кодека");
            ImGui::PopFont();
            ImGui::PushFont(fonts.regular, 11.5f * s);
            const std::string csub =
                AudioServerEngine::codec_subtitle(cfg.codec, cfg.bitrate_kbps_per_ch, cfg.sample_rate);
            dl->AddText(ImVec2(p0.x + pad, y + 20.0f * s), pal.text_muted, csub.c_str());
            ImGui::PopFont();

            static const char* kCodecs[5] = {"PCM 16", "PCM 24", "PCM 32f", "Opus LL", "IMA-ADPCM"};
            int ci = int(cfg.codec);
            ImGui::PushFont(fonts.regular, 12.0f * s);
            const float cw = calc_segmented_width(kCodecs, 5, s);
            ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - cw, y + 2.0f * s));
            if (segmented_control("##codec_seg", kCodecs, 5, &ci, pal, s, nullptr, 30.0f)) {
                cfg.codec = AudioCodecMode(ci);
                cfg_changed = true;
            }
            ImGui::PopFont();
            y += 50.0f * s;
            dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + right_w - pad, y), pal.border_subtle, 1.0f);
            y += 14.0f * s;

            // Sample rate, Bitrate, I/O Block
            const int active_ch = std::max(2, std::max(tel.mapped_tx_channels, tel.mapped_rx_channels));
            const double est_mbps = AudioServerEngine::estimate_bandwidth_mbps(cfg, active_ch);
            char bsub[128];
            std::snprintf(bsub, sizeof(bsub), "%d kHz · блок %d семпл. · розрах. ~%.1f Мбіт/с (%d кан.)",
                          cfg.sample_rate / 1000, cfg.io_buffer_frames, est_mbps, active_ch);
            ImGui::PushFont(fonts.regular, 13.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y), pal.text_primary, "Частота, бітрейт і блок I/O");
            ImGui::PopFont();
            ImGui::PushFont(fonts.regular, 11.5f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 19.0f * s), pal.text_muted, bsub);
            ImGui::PopFont();

            float cx = p0.x + right_w - pad;
            const float blk_w = 104.0f * s;
            const float br_w = 112.0f * s;
            const float sr_w = 82.0f * s;

            // I/O block size
            cx -= blk_w;
            ImGui::SetCursorScreenPos(ImVec2(cx, y + 3.0f * s));
            ImGui::SetNextItemWidth(blk_w);
            static const int kBlks[3] = {128, 256, 512};
            static const char* kBlkLbls[3] = {"128 семпл.", "256 семпл.", "512 семпл."};
            int bli = (cfg.io_buffer_frames == 128) ? 0 : (cfg.io_buffer_frames == 512 ? 2 : 1);
            if (ImGui::Combo("##io_blk", &bli, kBlkLbls, 3)) {
                cfg.io_buffer_frames = kBlks[bli];
                cfg_changed = true;
            }

            // Bitrate (only for Opus LL / IMA-ADPCM)
            if (cfg.codec == AudioCodecMode::kOpusLL || cfg.codec == AudioCodecMode::kImaAdpcm) {
                cx -= (br_w + 6.0f * s);
                ImGui::SetCursorScreenPos(ImVec2(cx, y + 3.0f * s));
                ImGui::SetNextItemWidth(br_w);
                static const int kBrs[5] = {256, 192, 128, 96, 64};
                static const char* kBrLbls[5] = {"256 кбіт/с", "192 кбіт/с", "128 кбіт/с", "96 кбіт/с",
                                                 "64 кбіт/с"};
                int bri = 1;
                for (int i = 0; i < 5; ++i) {
                    if (kBrs[i] == cfg.bitrate_kbps_per_ch) bri = i;
                }
                if (ImGui::Combo("##br_sel", &bri, kBrLbls, 5)) {
                    cfg.bitrate_kbps_per_ch = kBrs[bri];
                    cfg_changed = true;
                }
            }

            // Sample rate
            cx -= (sr_w + 6.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(cx, y + 3.0f * s));
            ImGui::SetNextItemWidth(sr_w);
            static const char* kRates[2] = {"48 kHz", "96 kHz"};
            int sri = (cfg.sample_rate == 96000) ? 1 : 0;
            if (ImGui::Combo("##sr_sel", &sri, kRates, 2)) {
                cfg.sample_rate = (sri == 1) ? 96000 : 48000;
                cfg_changed = true;
            }
            y += 48.0f * s;

            dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + right_w - pad, y), pal.border_subtle, 1.0f);
            y += 12.0f * s;

            char simd_lbl[96];
            std::snprintf(simd_lbl, sizeof(simd_lbl), "Апаратне прискорення CPU SIMD (%s)",
                          tel.simd_info.c_str());
            ImGui::PushFont(fonts.regular, 12.5f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 3.0f * s), pal.text_secondary, simd_lbl);
            ImGui::PopFont();
            ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - 36.0f * s, y + 1.0f * s));
            if (toggle_switch("##simd_en", &cfg.simd_enabled, pal, s)) cfg_changed = true;
            y += 34.0f * s;

            const float hr2 = y - p0.y;
            dl->ChannelsSetCurrent(0);
            dl->AddRectFilled(p0, ImVec2(p0.x + right_w, p0.y + hr2), pal.bg_card, 12.0f * s);
            dl->AddRect(p0, ImVec2(p0.x + right_w, p0.y + hr2), pal.border, 12.0f * s, 0, 1.0f);
            dl->ChannelsMerge();
            ImGui::SetCursorScreenPos(p0);
            ImGui::Dummy(ImVec2(right_w, hr2));
        }

        ImGui::Dummy(ImVec2(1, 14.0f * s));

        // ---- CARD R3: Налаштування протоколу CrossLink ----
        {
            dl->ChannelsSplit(2);
            dl->ChannelsSetCurrent(1);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            float y = p0.y + 14.0f * s;

            ImGui::PushFont(fonts.bold, 14.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y), pal.text_primary, "Налаштування протоколу CrossLink");
            ImGui::PopFont();
            ImGui::PushFont(fonts.regular, 11.5f * s);
            const std::string ladder = AudioServerEngine::reliability_ladder_desc(cfg.buffer_latency_ms);
            dl->AddText(ImVec2(p0.x + pad, y + 20.0f * s), pal.text_muted, ladder.c_str());
            ImGui::PopFont();

            static const char* kLatModes[2] = {"Авто", "Фіксована"};
            int lm = int(cfg.latency_mode);
            const float lmw = calc_segmented_width(kLatModes, 2, s);
            ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - lmw, y + 2.0f * s));
            if (segmented_control("##lat_mode", kLatModes, 2, &lm, pal, s, nullptr, 30.0f)) {
                cfg.latency_mode = LatencyMode(lm);
                cfg_changed = true;
            }
            y += 50.0f * s;
            dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + right_w - pad, y), pal.border_subtle, 1.0f);
            y += 14.0f * s;

            // Buffer latency slider + numeric drag
            ImGui::PushFont(fonts.regular, 13.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y), pal.text_primary, "Затримка буфера (Reliability Ladder)");
            ImGui::PopFont();
            char lsub[80];
            std::snprintf(lsub, sizeof(lsub), "Фактичний буфер: %.1f мс · Ціль: %d мс",
                          tel.effective_latency_ms, cfg.buffer_latency_ms);
            ImGui::PushFont(fonts.regular, 11.5f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 19.0f * s), pal.text_muted, lsub);
            ImGui::PopFont();

            const float step_w = 80.0f * s;
            const float slid_w = std::max(110.0f * s, (right_w - pad * 2.0f) * 0.40f);
            ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - step_w - 10.0f * s - slid_w, y + 6.0f * s));
            if (studio_slider_int("##buf_slid", &cfg.buffer_latency_ms, 2, 2000, pal, s, slid_w)) {
                cfg_changed = true;
            }
            ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - step_w, y + 3.0f * s));
            ImGui::SetNextItemWidth(step_w);
            if (ImGui::DragInt("##buf_num", &cfg.buffer_latency_ms, 1.0f, 2, 2000, "%d мс")) {
                cfg.buffer_latency_ms = std::clamp(cfg.buffer_latency_ms, 2, 2000);
                cfg_changed = true;
            }
            y += 46.0f * s;

            // Quick native Reliability Ladder tiers
            struct Tier {
                const char* id;
                const char* lbl;
                int ms;
                LatencyMode mode;
                bool wifi;
                bool active;
            };
            const Tier tiers[3] = {
                {"##t_ul", "Ultra-Low (4 мс)", 4, LatencyMode::kFixed, false, cfg.buffer_latency_ms <= 10},
                {"##t_bl", "Balanced (12 мс)", 12, LatencyMode::kAdaptive, false,
                 cfg.buffer_latency_ms > 10 && cfg.buffer_latency_ms <= 100},
                {"##t_hr", "High-Rel (120 мс)", 120, LatencyMode::kAdaptive, true, cfg.buffer_latency_ms > 100},
            };
            ImGui::PushFont(fonts.regular, 12.0f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 5.0f * s), pal.text_muted, "Швидкий профіль:");
            float tx = p0.x + right_w - pad;
            for (int i = 2; i >= 0; --i) {
                const float tw = ImGui::CalcTextSize(tiers[i].lbl).x + 24.0f * s;
                tx -= tw;
                ImGui::SetCursorScreenPos(ImVec2(tx, y));
                if (studio_button(tiers[i].id, tiers[i].lbl, pal, s, IconId::kNone, false, tiers[i].active,
                                  26.0f)) {
                    cfg.buffer_latency_ms = tiers[i].ms;
                    cfg.latency_mode = tiers[i].mode;
                    cfg.wifi_redundancy = tiers[i].wifi;
                    cfg_changed = true;
                }
                tx -= 6.0f * s;
            }
            ImGui::PopFont();
            y += 40.0f * s;

            dl->AddLine(ImVec2(p0.x + pad, y), ImVec2(p0.x + right_w - pad, y), pal.border_subtle, 1.0f);
            y += 12.0f * s;

            // Protocol reliability toggles
            auto p_toggle = [&](const char* tid, const char* lbl, bool* val) {
                ImGui::PushFont(fonts.regular, 12.5f * s);
                dl->AddText(ImVec2(p0.x + pad, y + 3.0f * s), pal.text_secondary, lbl);
                ImGui::PopFont();
                ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - 36.0f * s, y + 1.0f * s));
                if (toggle_switch(tid, val, pal, s)) cfg_changed = true;
                y += 30.0f * s;
            };
            p_toggle("##wred", "1+1 Wi-Fi резервування дублів (+stagger, XOR FEC + NACK)",
                     &cfg.wifi_redundancy);
            if (cfg.wifi_redundancy) {
                int stag = int(cfg.wifi_stagger_us);
                ImGui::SetCursorScreenPos(ImVec2(p0.x + pad, y));
                ImGui::SetNextItemWidth(right_w - pad * 2.0f);
                if (ImGui::SliderInt("##stag_us", &stag, 0, 10000, "Інтервал дубляжу (stagger): %d мкс")) {
                    cfg.wifi_stagger_us = uint32_t(stag);
                    cfg_changed = true;
                }
                y += 30.0f * s;
            }
            p_toggle("##afl", "Атомарне вирівнювання каналів (Atomic Frame Lock)", &cfg.atomic_frame_lock);
            p_toggle("##upf", "Гістерезис буфера при провалах (Underrun Prefill)", &cfg.underrun_prefill);

            // Clock synchronization combo
            y += 4.0f * s;
            ImGui::PushFont(fonts.regular, 12.5f * s);
            dl->AddText(ImVec2(p0.x + pad, y + 5.0f * s), pal.text_secondary, "Синхронізація тактування");
            ImGui::PopFont();
            const float clk_w = 224.0f * s;
            ImGui::SetCursorScreenPos(ImVec2(p0.x + right_w - pad - clk_w, y));
            ImGui::SetNextItemWidth(clk_w);
            static const char* kClockModes[4] = {
                "MasterClock Kalman (Авто)",
                "Детермінований (±1000 ppm)",
                "Grid L2 Master (1 мс)",
                "Grid L2 Slave (за Controller)",
            };
            int cm = int(cfg.clock_sync_mode);
            if (ImGui::Combo("##clk_mode", &cm, kClockModes, 4)) {
                cfg.clock_sync_mode = ClockSyncMode(cm);
                cfg.grid_clock_master = (cfg.clock_sync_mode == ClockSyncMode::kGridL2Master);
                cfg_changed = true;
            }
            y += 38.0f * s;

            const float hr3 = y - p0.y;
            dl->ChannelsSetCurrent(0);
            dl->AddRectFilled(p0, ImVec2(p0.x + right_w, p0.y + hr3), pal.bg_card, 12.0f * s);
            dl->AddRect(p0, ImVec2(p0.x + right_w, p0.y + hr3), pal.border, 12.0f * s, 0, 1.0f);
            dl->ChannelsMerge();
            ImGui::SetCursorScreenPos(p0);
            ImGui::Dummy(ImVec2(right_w, hr3));
        }
    }
    ImGui::EndGroup();

    if (cfg_changed) {
        engine.apply_settings(cfg, true);
    }

    ImGui::Dummy(ImVec2(1, 22.0f * s));
    ImGui::EndGroup();
}

}  // namespace cls::ui
