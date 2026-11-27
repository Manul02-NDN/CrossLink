#include "ui/view_devices.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "platform/app_paths.hpp"
#include "ui/studio_icons.hpp"
#include "ui/studio_widgets.hpp"

namespace cls::ui {

namespace {

std::string fmt_khz(int hz) {
    if (hz <= 0) hz = 48000;
    char buf[32];
    if (hz % 1000 != 0) std::snprintf(buf, sizeof(buf), "%.1f кГц", double(hz) / 1000.0);
    else std::snprintf(buf, sizeof(buf), "%d кГц", hz / 1000);
    return buf;
}

std::string resolve_clock_source_name(const std::vector<HostNode>& hosts, const std::string& id_or_name) {
    if (id_or_name.empty()) return {};
    for (const auto& h : hosts) {
        for (const auto& d : h.devices) {
            if (d.id == id_or_name) return d.name;
        }
    }
    return id_or_name;
}

void draw_device_row(AudioServerEngine& engine, const std::vector<HostNode>& all_hosts,
                     const HostNode& host, const DeviceItem& dev, const ProtocolSettings& cfg,
                     const TelemetrySnapshot& tel, UiNavigationState& nav, ModalRequests& modals,
                     const StudioPalette& pal, const StudioFonts& fonts, float s, float avail_w) {
    ImGui::PushID(dev.id.c_str());
    const float row_h = 54.0f * s;
    const auto channels = engine.resolve_device_channels(host.id, dev.id);
    const int ch_count = std::max(1, int(channels.size()));

    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddLine(ImVec2(p.x + 8.0f * s, p.y), ImVec2(p.x + avail_w - 8.0f * s, p.y),
                pal.border_subtle, 1.0f);

    const float cy = p.y + row_h * 0.5f;
    float x = p.x + 12.0f * s;

    // Expandable channel dropdown chevron on EVERY device (including received!)
    ImGui::SetCursorScreenPos(ImVec2(x, cy - 11.0f * s));
    if (ImGui::InvisibleButton("##exp", ImVec2(20.0f * s, 22.0f * s))) {
        engine.set_device_expanded(host.id, dev.id, !dev.expanded);
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    studio_tooltip(dev.expanded ? "Згорнути канали" : "Показати всі канали пристрою", pal, s);
    draw_icon(dl, dev.expanded ? IconId::kChevronDown : IconId::kChevronRight,
              ImVec2(x + 8.0f * s, cy), 10.0f * s, pal.text_muted, 1.45f);
    x += 22.0f * s;

    // Rounded device icon badge (blue Audio / violet MIDI)
    const float ibox = 28.0f * s;
    const ImU32 ibg = dev.is_midi ? pal.accent_purple_bg : pal.accent_blue_bg;
    const ImU32 ifg = dev.is_midi ? pal.accent_purple : pal.accent_blue;
    dl->AddRectFilled(ImVec2(x, cy - ibox * 0.5f), ImVec2(x + ibox, cy + ibox * 0.5f), ibg, 7.5f * s);
    draw_icon(dl, resolve_device_icon(dev), ImVec2(x + ibox * 0.5f, cy), 14.5f * s, ifg, 1.5f);
    x += ibox + 10.0f * s;

    // Right-aligned actions first so we know available title width
    float rx = p.x + avail_w - 14.0f * s;
    if (dev.category == DeviceCategory::kReceived) {
        if (!dev.received_via_block) {
            const float bsz = 24.0f * s;
            rx -= bsz;
            ImGui::SetCursorScreenPos(ImVec2(rx, cy - bsz * 0.5f));
            if (icon_button("##rmrx", IconId::kCloseX, pal, s, 24.0f, false, pal.accent_red,
                            "Від'єднати цей мережевий пристрій від блоку")) {
                engine.remove_device(host.id, dev.id);
                nav.show_toast("Підключення вимкнено");
            }
        } else {
            const float bw = calc_badge_width("Блок", s);
            rx -= bw;
            ImGui::SetCursorScreenPos(ImVec2(rx, cy - 9.5f * s));
            draw_badge("Блок", pal.bg_pill, pal.text_secondary, pal.border_subtle, s);
            studio_tooltip("Пристрій доступний через підключення всього блоку", pal, s);
        }
    } else {
        // Active toggle switch
        const float tw = 36.0f * s;
        rx -= tw;
        ImGui::SetCursorScreenPos(ImVec2(rx, cy - 10.0f * s));
        bool en = dev.enabled;
        if (toggle_switch("##en", &en, pal, s, "Увімкнути / вимкнути пристрій")) {
            engine.set_device_enabled(host.id, dev.id, en);
            nav.show_toast(dev.name + (en ? ": увімкнено" : ": вимкнено"));
        }

        // "Надіслати ->" ghost link
        rx -= 8.0f * s;
        ImGui::PushFont(fonts.regular, 12.0f * s);
        const char* send_lbl = nav.bp_lt_680 ? "→" : "Надіслати →";
        const float sw = ImGui::CalcTextSize(send_lbl).x + 16.0f * s;
        rx -= sw;
        ImGui::SetCursorScreenPos(ImVec2(rx, cy - 12.0f * s));
        if (ghost_button("##send", send_lbl, pal, s, pal.text_secondary, 24.0f,
                         "Надіслати цей пристрій до іншого комп'ютера або NVA Hub")) {
            modals.open_send_device = true;
            modals.send_src_host_id = host.id;
            modals.send_src_device_id = dev.id;
        }
        ImGui::PopFont();

        // Edit & Delete icons for Combined / Virtual devices
        if (dev.category == DeviceCategory::kCombined || dev.category == DeviceCategory::kVirtual) {
            const float ib = 24.0f * s;
            rx -= (ib + 4.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rx, cy - ib * 0.5f));
            if (icon_button("##del", IconId::kTrash, pal, s, 24.0f, false, pal.text_muted, "Видалити")) {
                engine.remove_device(host.id, dev.id);
                nav.show_toast("Видалено: " + dev.name);
            }
            rx -= (ib + 2.0f * s);
            ImGui::SetCursorScreenPos(ImVec2(rx, cy - ib * 0.5f));
            if (icon_button("##edit", IconId::kEditPencil, pal, s, 24.0f, false, pal.text_muted,
                            "Редагувати")) {
                if (dev.category == DeviceCategory::kCombined) {
                    modals.open_combined = true;
                    modals.combined_host_id = host.id;
                    modals.combined_edit_device_id = dev.id;
                } else {
                    modals.open_virtual = true;
                    modals.virtual_host_id = host.id;
                    modals.virtual_edit_device_id = dev.id;
                }
            }
        }

        // Remote Sample Rate Control (SRC) for physical/system audio on remote hosts (LANVID_FULL_SPEC §4.4)
        const bool is_remote_audio = !host.is_local && !host.is_nva_hub && !dev.is_midi &&
                                     (dev.category == DeviceCategory::kLocalPhysical ||
                                      dev.category == DeviceCategory::kLocalSystem);
        if (is_remote_audio && !nav.bp_lt_680) {
            if (!dev.can_resample) {
                const std::string fp = fmt_khz(dev.remote_sample_rate > 0 ? dev.remote_sample_rate : 48000) +
                                       " · фікс.";
                const float fw = calc_badge_width(fp.c_str(), s);
                rx -= (fw + 8.0f * s);
                ImGui::SetCursorScreenPos(ImVec2(rx, cy - 9.5f * s));
                draw_badge(fp.c_str(), pal.bg_pill, pal.text_muted, pal.border_subtle, s);
                studio_tooltip("Пристрій не підтримує віддалений перерахунок частоти семплювання (фіксована)",
                               pal, s);
            } else {
                const float sr_w = 136.0f * s;
                rx -= (sr_w + 8.0f * s);
                std::string preview;
                if (dev.remote_sample_rate == 0) {
                    preview = "SRC · Авто (" + fmt_khz(cfg.sample_rate) + ")";
                } else {
                    preview = fmt_khz(dev.remote_sample_rate);
                    if (dev.remote_sample_rate != cfg.sample_rate) preview += " · SRC";
                }
                ImGui::PushFont(fonts.regular, 11.5f * s);
                ImGui::SetCursorScreenPos(ImVec2(rx, cy - 12.0f * s));
                ImGui::SetNextItemWidth(sr_w);
                if (ImGui::BeginCombo("##remote_sr", preview.c_str())) {
                    const std::string auto_lbl = "SRC · Авто (" + fmt_khz(cfg.sample_rate) + ")";
                    if (ImGui::Selectable(auto_lbl.c_str(), dev.remote_sample_rate == 0)) {
                        engine.set_remote_device_sample_rate(host.id, dev.id, 0);
                        nav.show_toast(dev.name + " (" + host.name + "): частота Авто · SRC");
                    }
                    const std::vector<int> def_rates = {44100, 48000, 88200, 96000, 192000};
                    const auto& rates = dev.supported_rates.empty() ? def_rates : dev.supported_rates;
                    for (int r : rates) {
                        std::string ol = fmt_khz(r);
                        if (r != cfg.sample_rate) ol += " · SRC";
                        if (ImGui::Selectable(ol.c_str(), dev.remote_sample_rate == r)) {
                            engine.set_remote_device_sample_rate(host.id, dev.id, r);
                            nav.show_toast(dev.name + " (" + host.name + "): частота " + fmt_khz(r) +
                                           " · SRC");
                        }
                    }
                    ImGui::EndCombo();
                }
                studio_tooltip("Частота семплювання на віддаленому ПК (власний перерахунок SRC)", pal, s);
                ImGui::PopFont();
            }
        }
    }

    // Device Title + Type Badge
    const bool eff_active = host.enabled && dev.enabled && !dev.link_muted;
    ImGui::PushFont(fonts.regular, 13.5f * s);
    const float max_name_w = std::max(60.0f * s, rx - x - 110.0f * s);
    const std::string dname = truncate_utf8(dev.name, size_t(std::max(10.0f, max_name_w / (7.0f * s))));
    const ImVec2 name_sz = ImGui::CalcTextSize(dname.c_str());
    dl->AddText(ImVec2(x, p.y + 9.0f * s), eff_active ? pal.text_primary : pal.text_muted, dname.c_str());
    ImGui::PopFont();

    float bx = x + name_sz.x + 8.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(bx, p.y + 8.0f * s));
    switch (dev.category) {
        case DeviceCategory::kLocalPhysical:
            draw_badge("Фізичний", pal.bg_pill_active, pal.text_secondary, pal.border_subtle, s);
            bx += calc_badge_width("Фізичний", s) + 6.0f * s;
            break;
        case DeviceCategory::kLocalSystem:
            draw_badge("Системний", pal.bg_pill_active, pal.text_secondary, pal.border_subtle, s);
            bx += calc_badge_width("Системний", s) + 6.0f * s;
            break;
        case DeviceCategory::kCombined:
            draw_badge("Комбінований", pal.accent_blue_bg, pal.accent_blue, pal.accent_blue_border, s);
            bx += calc_badge_width("Комбінований", s) + 6.0f * s;
            break;
        case DeviceCategory::kVirtual:
            draw_badge("Віртуальний", pal.accent_amber_bg, pal.accent_amber, 0, s);
            bx += calc_badge_width("Віртуальний", s) + 6.0f * s;
            break;
        case DeviceCategory::kReceived: {
            const std::string tag =
                "← " + dev.source_host_name + (dev.received_via_block ? " (блок)" : "");
            draw_badge(tag.c_str(), pal.accent_green_bg, pal.accent_green, 0, s);
            bx += calc_badge_width(tag.c_str(), s) + 6.0f * s;
            break;
        }
    }

    // Native SHM DAW Bus live driver badge
    if (dev.id == "sys_shm_daw_bus" && bx + 95.0f * s < rx) {
        ImGui::SetCursorScreenPos(ImVec2(bx, p.y + 8.0f * s));
        draw_badge(tel.shm_driver_connected ? "DAW підключено" : "SHM Ready",
                   tel.shm_driver_connected ? pal.accent_green_bg : pal.bg_pill,
                   tel.shm_driver_connected ? pal.accent_green : pal.text_muted, 0, s);
    }

    // Subtitle line (Media · Channels · Clock / Backend / SRC / Muted)
    std::string sub = std::string(dev.is_midi ? "MIDI" : "Аудіо") + " · " + std::to_string(ch_count) + " кан.";
    if (dev.category == DeviceCategory::kCombined && !dev.clock_source.empty()) {
        sub += " · Clock: " + resolve_clock_source_name(all_hosts, dev.clock_source);
    } else if (!dev.backend_tag.empty() && dev.category != DeviceCategory::kReceived) {
        sub += " · " + dev.backend_tag;
    }
    if (!host.is_local && !host.is_nva_hub && !dev.is_midi && dev.can_resample &&
        dev.category != DeviceCategory::kReceived) {
        if (dev.remote_sample_rate == 0) {
            sub += " · SRC авто (" + fmt_khz(cfg.sample_rate) + ")";
        } else if (dev.remote_sample_rate != cfg.sample_rate) {
            sub += " · SRC " + fmt_khz(dev.remote_sample_rate) + " → " + fmt_khz(cfg.sample_rate);
        } else {
            sub += " · " + fmt_khz(dev.remote_sample_rate);
        }
    }
    if (dev.link_muted) sub += " · Заглушено";

    ImGui::PushFont(fonts.regular, 11.5f * s);
    dl->AddText(ImVec2(x, p.y + 30.0f * s), pal.text_muted, sub.c_str());
    ImGui::PopFont();

    float extra_h = 0.0f;

    // Expandable Channel Grid Dropdown (LANVID_FULL_SPEC §4.4 renderDevChDropdown)
    if (dev.expanded) {
        const float gx0 = p.x + 58.0f * s;
        const float gw = std::max(160.0f * s, avail_w - 74.0f * s);
        const int cols = nav.bp_lt_680 ? 1 : (gw > 360.0f * s ? 2 : 1);
        const float cgap = 6.0f * s;
        const float cw = (gw - cgap * float(cols - 1)) / float(cols);
        const float ch_h = 26.0f * s;
        const int max_show = std::min(int(channels.size()), 16);

        float cy_cur = p.y + row_h + 4.0f * s;
        ImGui::PushFont(fonts.regular, 11.2f * s);
        for (int i = 0; i < max_show; ++i) {
            const int col = i % cols;
            const int row = i / cols;
            const float cx = gx0 + float(col) * (cw + cgap);
            const float ry = cy_cur + float(row) * (ch_h + 5.0f * s);
            const auto& ci = channels[size_t(i)];

            dl->AddRectFilled(ImVec2(cx, ry), ImVec2(cx + cw, ry + ch_h),
                              ci.empty ? pal.bg_canvas : pal.bg_pill, 6.5f * s);
            dl->AddRect(ImVec2(cx, ry), ImVec2(cx + cw, ry + ch_h), pal.border_subtle, 6.5f * s, 0, 1.0f);

            // Channel number badge
            char nbuf[12];
            std::snprintf(nbuf, sizeof(nbuf), "%d", ci.index + 1);
            ImGui::PushFont(fonts.mono, 10.5f * s);
            dl->AddText(ImVec2(cx + 8.0f * s, ry + (ch_h - 12.0f * s) * 0.5f), pal.text_muted, nbuf);
            ImGui::PopFont();

            const std::string lbl = truncate_utf8(ci.label, 16);
            dl->AddText(ImVec2(cx + 28.0f * s, ry + (ch_h - 13.0f * s) * 0.5f),
                        ci.empty ? pal.text_muted : pal.text_primary, lbl.c_str());

            if (!ci.src_text.empty()) {
                const std::string st = truncate_utf8(ci.src_text, 18);
                const ImVec2 ss = ImGui::CalcTextSize(st.c_str());
                dl->AddText(ImVec2(cx + cw - ss.x - 8.0f * s, ry + (ch_h - ss.y) * 0.5f),
                            ci.empty ? pal.text_muted : pal.accent_blue, st.c_str());
            } else if (!dev.is_midi && tel.ch_active[size_t(i % kMaxServerChannels)]) {
                // Live mini peak bar along bottom edge of chip
                const float pk = tel.ch_peak_l[size_t(i % kMaxServerChannels)];
                const float norm = std::clamp((pk + 60.0f) / 66.0f, 0.0f, 1.0f);
                if (norm > 0.02f) {
                    dl->AddRectFilled(ImVec2(cx + 4.0f * s, ry + ch_h - 3.5f * s),
                                      ImVec2(cx + 4.0f * s + (cw - 8.0f * s) * norm, ry + ch_h - 1.5f * s),
                                      pal.accent_green, 1.0f);
                }
            }
        }
        const int rows_drawn = (max_show + cols - 1) / cols;
        float after_y = cy_cur + float(rows_drawn) * (ch_h + 5.0f * s);
        if (int(channels.size()) > max_show) {
            char more_b[64];
            std::snprintf(more_b, sizeof(more_b), "… та ще %d каналів (усього %d)",
                          int(channels.size()) - max_show, int(channels.size()));
            dl->AddText(ImVec2(gx0, after_y), pal.text_muted, more_b);
            after_y += 18.0f * s;
        }
        ImGui::PopFont();

        if (dev.category == DeviceCategory::kVirtual) {
            ImGui::SetCursorScreenPos(ImVec2(gx0, after_y + 2.0f * s));
            if (studio_button("##pick_chs", "Набрати канали", pal, s, IconId::kSliders, false, false,
                              25.0f)) {
                modals.open_virtual = true;
                modals.virtual_host_id = host.id;
                modals.virtual_edit_device_id = dev.id;
            }
            after_y += 32.0f * s;
        } else if (dev.category == DeviceCategory::kCombined) {
            ImGui::SetCursorScreenPos(ImVec2(gx0, after_y + 2.0f * s));
            if (studio_button("##edit_comb", "Змінити склад", pal, s, IconId::kEditPencil, false, false,
                              25.0f)) {
                modals.open_combined = true;
                modals.combined_host_id = host.id;
                modals.combined_edit_device_id = dev.id;
            }
            after_y += 32.0f * s;
        }
        extra_h = (after_y - (p.y + row_h)) + 6.0f * s;
    }

    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy(ImVec2(avail_w, row_h + extra_h));
    ImGui::PopID();
}

void draw_host_card(AudioServerEngine& engine, const std::vector<HostNode>& all_hosts,
                    const HostNode& host, const ProtocolSettings& cfg, const TelemetrySnapshot& tel,
                    UiNavigationState& nav, ModalRequests& modals, const StudioPalette& pal,
                    const StudioFonts& fonts, float s, float col_w) {
    ImGui::PushID(host.id.c_str());

    std::vector<const DeviceItem*> locals, combined, virtuals, received;
    int enabled_own = 0, total_own = 0;
    for (const auto& d : host.devices) {
        if (d.category == DeviceCategory::kReceived) {
            received.push_back(&d);
        } else {
            ++total_own;
            if (d.enabled) ++enabled_own;
            if (d.category == DeviceCategory::kCombined) combined.push_back(&d);
            else if (d.category == DeviceCategory::kVirtual) virtuals.push_back(&d);
            else locals.push_back(&d);
        }
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);

    const ImVec2 card_start = ImGui::GetCursorScreenPos();
    const float pad_x = 14.0f * s;
    const float header_h = 62.0f * s;
    const float hcy = card_start.y + header_h * 0.5f;
    float hx = card_start.x + pad_x;

    // Expand accordion button covering left area of header
    ImGui::SetCursorScreenPos(ImVec2(hx, card_start.y + 8.0f * s));
    if (ImGui::InvisibleButton("##hdr_toggle", ImVec2(col_w - 118.0f * s, header_h - 16.0f * s))) {
        engine.set_host_expanded(host.id, !host.expanded);
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    draw_icon(dl, host.expanded ? IconId::kChevronDown : IconId::kChevronRight,
              ImVec2(hx + 6.0f * s, hcy), 10.5f * s, pal.text_muted, 1.5f);
    hx += 22.0f * s;

    const float ibox = 32.0f * s;
    const ImU32 icon_bg = host.is_nva_hub ? pal.accent_amber_bg : pal.bg_pill;
    const ImU32 icon_fg = host.is_nva_hub ? pal.accent_amber : pal.text_secondary;
    dl->AddRectFilled(ImVec2(hx, hcy - ibox * 0.5f), ImVec2(hx + ibox, hcy + ibox * 0.5f), icon_bg,
                      8.5f * s);
    draw_icon(dl, resolve_host_icon(host), ImVec2(hx + ibox * 0.5f, hcy), 16.0f * s, icon_fg, 1.5f);
    hx += ibox + 12.0f * s;

    ImGui::PushFont(fonts.bold, 14.5f * s);
    const ImVec2 tsz = ImGui::CalcTextSize(host.name.c_str());
    dl->AddText(ImVec2(hx, card_start.y + 12.0f * s), host.enabled ? pal.text_primary : pal.text_muted,
                host.name.c_str());
    ImGui::PopFont();

    ImGui::SetCursorScreenPos(ImVec2(hx + tsz.x + 8.0f * s, card_start.y + 11.0f * s));
    if (host.is_local) {
        const std::string badge = local_host_badge();
        draw_badge(badge.c_str(), pal.accent_blue_bg, pal.accent_blue, pal.accent_blue_border, s);
    } else if (host.is_nva_hub) {
        draw_badge("NVA Hub", pal.accent_amber_bg, pal.accent_amber, 0, s);
    } else if (host.is_manual) {
        char mb[32];
        std::snprintf(mb, sizeof(mb), "Вручну · :%u", unsigned(host.rx_port));
        draw_badge(mb, pal.accent_blue_bg, pal.accent_blue, pal.accent_blue_border, s);
    } else if (host.is_mobile_monitor) {
        draw_badge("IEM · UDP", pal.accent_green_bg, pal.accent_green, 0, s);
    }

    char sub[220];
    if (host.is_nva_hub) {
        std::snprintf(sub, sizeof(sub), "%d вірт./комб. · %d прийнятих", total_own, int(received.size()));
    } else if (!received.empty()) {
        std::snprintf(sub, sizeof(sub), "%s · %s · %d з %d власних · +%d з мережі", host.os.c_str(),
                      host.ip.c_str(), enabled_own, total_own, int(received.size()));
    } else {
        std::snprintf(sub, sizeof(sub), "%s · %s · %d з %d власних", host.os.c_str(), host.ip.c_str(),
                      enabled_own, total_own);
    }
    const float sub_y = card_start.y + 34.0f * s;
    dl->AddCircleFilled(ImVec2(hx + 4.0f * s, sub_y + 7.0f * s), 3.3f * s,
                        host.online && host.enabled ? pal.accent_green : pal.text_muted, 10);
    ImGui::PushFont(fonts.regular, 12.0f * s);
    dl->AddText(ImVec2(hx + 13.0f * s, sub_y), pal.text_muted, sub);
    ImGui::PopFont();

    // Right-side controls: [Edit] [Delete (NVA Hub or Manual)] [Switch]
    float hrx = card_start.x + col_w - pad_x - 36.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(hrx, hcy - 10.0f * s));
    bool hen = host.enabled;
    if (toggle_switch("##host_en", &hen, pal, s, "Увімкнути / вимкнути увесь блок")) {
        engine.set_host_enabled(host.id, hen);
        nav.show_toast(host.name + (hen ? ": увімкнено" : ": вимкнено"));
    }

    if (host.is_nva_hub || host.is_manual) {
        hrx -= 28.0f * s;
        ImGui::SetCursorScreenPos(ImVec2(hrx, hcy - 12.0f * s));
        if (icon_button("##rm_host", IconId::kTrash, pal, s, 24.0f, false, pal.text_muted,
                        host.is_nva_hub ? "Видалити NVA Hub" : "Відключити ручний хост")) {
            engine.remove_host(host.id);
            nav.show_toast(host.is_nva_hub ? ("Хаб «" + host.name + "» видалено")
                                           : ("Хост «" + host.name + "» відключено"));
        }
    }

    hrx -= 28.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(hrx, hcy - 12.0f * s));
    if (icon_button("##ed_host", IconId::kEditPencil, pal, s, 24.0f, false, pal.text_muted,
                    "Назва та іконка")) {
        if (host.is_nva_hub) {
            modals.open_add_hub = true;
            modals.edit_hub_id = host.id;
        } else {
            modals.open_edit_host = true;
            modals.edit_host_id = host.id;
        }
    }

    float cur_y = card_start.y + header_h;

    if (host.expanded) {
        dl->AddLine(ImVec2(card_start.x + 1, cur_y), ImVec2(card_start.x + col_w - 1, cur_y),
                    pal.border_subtle, 1.0f);
        cur_y += 10.0f * s;

        // 4-button Action Toolbar: [Комбінований] [Віртуальний] [Надіслати блок] [Матриця]
        float bx = card_start.x + pad_x;
        ImGui::SetCursorScreenPos(ImVec2(bx, cur_y));
        if (studio_button("##comb", "Комбінований", pal, s, IconId::kCombined, false, false, 28.0f, 0.0f,
                          false, "Об'єднати наявні пристрої цього блоку в один комбінований")) {
            modals.open_combined = true;
            modals.combined_host_id = host.id;
            modals.combined_edit_device_id.clear();
        }
        ImGui::SameLine(0, 6.0f * s);
        if (studio_button("##virt", "Віртуальний", pal, s, IconId::kSliders, false, false, 28.0f, 0.0f,
                          false, "Створити віртуальний пристрій і набрати в нього канали")) {
            modals.open_virtual = true;
            modals.virtual_host_id = host.id;
            modals.virtual_edit_device_id.clear();
        }
        ImGui::SameLine(0, 6.0f * s);
        if (studio_button("##sendblk", "Надіслати блок", pal, s, IconId::kLinkChain, false, false, 28.0f,
                          0.0f, false, "Надіслати всі пристрої цього блоку до іншого блоку")) {
            modals.open_send_device = true;
            modals.send_src_host_id = host.id;
            modals.send_src_device_id.clear();
        }
        ImGui::SameLine(0, 6.0f * s);
        if (studio_button("##mat", "Матриця", pal, s, IconId::kMatrixGrid, false, false, 28.0f, 0.0f,
                          false, "Відкрити канальну матрицю всередині цього блоку")) {
            nav.open_block_matrix(engine, host.id);
        }
        cur_y += 38.0f * s;

        auto draw_section = [&](const char* title, const std::vector<const DeviceItem*>& list) {
            if (list.empty()) return;
            ImGui::PushFont(fonts.bold, 10.5f * s);
            dl->AddText(ImVec2(card_start.x + pad_x + 4.0f * s, cur_y + 4.0f * s), pal.text_muted, title);
            ImGui::PopFont();
            cur_y += 22.0f * s;
            for (const auto* d : list) {
                ImGui::SetCursorScreenPos(ImVec2(card_start.x, cur_y));
                draw_device_row(engine, all_hosts, host, *d, cfg, tel, nav, modals, pal, fonts, s, col_w);
                cur_y = ImGui::GetCursorScreenPos().y;
            }
        };

        if (host.is_nva_hub) {
            draw_section("КОМБІНОВАНІ", combined);
            draw_section("ВІРТУАЛЬНІ (УСЕРЕДИНІ БЛОКУ)", virtuals);
            draw_section("ПРИЙНЯТІ З МЕРЕЖІ", received);
        } else {
            draw_section("ЛОКАЛЬНІ", locals);
            draw_section("КОМБІНОВАНІ", combined);
            draw_section("ВІРТУАЛЬНІ (УСЕРЕДИНІ БЛОКУ)", virtuals);
            draw_section("ПРИЙНЯТІ З МЕРЕЖІ", received);
        }

        if (locals.empty() && combined.empty() && virtuals.empty() && received.empty()) {
            ImGui::PushFont(fonts.regular, 12.0f * s);
            dl->AddText(ImVec2(card_start.x + pad_x + 4.0f * s, cur_y + 8.0f * s), pal.text_muted,
                        "У цьому блоці поки немає пристроїв. Створіть віртуальний або надішліть потік.");
            ImGui::PopFont();
            cur_y += 34.0f * s;
        }
        cur_y += 6.0f * s;
    }

    const float total_h = cur_y - card_start.y;
    dl->ChannelsSetCurrent(0);
    dl->AddRectFilled(card_start, ImVec2(card_start.x + col_w, card_start.y + total_h), pal.bg_card,
                      13.0f * s);
    dl->AddRect(card_start, ImVec2(card_start.x + col_w, card_start.y + total_h), pal.border,
                13.0f * s, 0, 1.0f);
    dl->ChannelsMerge();

    ImGui::SetCursorScreenPos(ImVec2(card_start.x, card_start.y));
    ImGui::Dummy(ImVec2(col_w, total_h));
    ImGui::PopID();
}

}  // namespace

void render_devices_view(AudioServerEngine& engine, UiNavigationState& nav, ModalRequests& modals,
                         const StudioPalette& pal, const StudioFonts& fonts, float s) {
    const auto hosts = engine.hosts();
    const auto tel = engine.telemetry();
    ProtocolSettings cfg = engine.settings();

    int net_hosts_count = 0;
    int hub_count = 0;
    int active_devs_count = 0;
    for (const auto& h : hosts) {
        if (h.is_nva_hub) ++hub_count;
        else if (h.enabled) ++net_hosts_count;
        for (const auto& d : h.devices) {
            if (h.enabled && d.enabled && d.category != DeviceCategory::kReceived) ++active_devs_count;
        }
    }

    const float pad_x = (nav.bp_lt_920 ? 16.0f : 32.0f) * s;
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float content_w = std::max(360.0f * s, avail_w - pad_x * 2.0f);

    ImGui::SetCursorPos(ImVec2(pad_x, 22.0f * s));
    ImGui::BeginGroup();

    // ---- Page Title Header Row ----
    const ImVec2 hdr_pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushFont(fonts.bold, 25.0f * s);
    dl->AddText(hdr_pos, pal.text_primary, "Пристрої");
    ImGui::PopFont();

    char stats_sub[160];
    std::snprintf(stats_sub, sizeof(stats_sub), "%d у мережі · %d NVA Hub · %d активних пристроїв",
                  net_hosts_count, hub_count, active_devs_count);
    ImGui::PushFont(fonts.regular, 13.0f * s);
    dl->AddText(ImVec2(hdr_pos.x, hdr_pos.y + 32.0f * s), pal.text_muted, stats_sub);
    ImGui::PopFont();

    // Right action buttons: [↻] [+ Пристрій] [+ NVA Hub (primary)]
    const float btn_h = 32.0f;
    const float w_hub = 104.0f * s;
    const float w_dev = 108.0f * s;
    const float w_ref = 32.0f * s;
    const float rx = hdr_pos.x + content_w;

    ImGui::SetCursorScreenPos(ImVec2(rx - w_hub, hdr_pos.y + 12.0f * s));
    if (studio_button("##top_add_hub", "+ NVA Hub", pal, s, IconId::kNone, true, false, btn_h, 104.0f,
                      false, "Створити новий віртуальний мережевий аудіо хаб (NVA Hub)")) {
        modals.open_add_hub = true;
        modals.edit_hub_id.clear();
    }
    ImGui::SetCursorScreenPos(ImVec2(rx - w_hub - 8.0f * s - w_dev, hdr_pos.y + 12.0f * s));
    if (studio_button("##top_add_dev", "+ Пристрій", pal, s, IconId::kNone, false, false, btn_h, 108.0f,
                      false, "Додати фізичний або системний аудіо- чи MIDI-пристрій на цей комп'ютер")) {
        modals.open_add_local_device = true;
    }
    ImGui::SetCursorScreenPos(ImVec2(rx - w_hub - 8.0f * s - w_dev - 8.0f * s - w_ref, hdr_pos.y + 12.0f * s));
    if (icon_button("##top_refresh", IconId::kRefresh, pal, s, btn_h, true, pal.text_secondary,
                    "Оновити локальні аудіо/MIDI пристрої та сканувати мережу (LAN UDP 5021 + Grid L2)")) {
        engine.refresh_os_devices();
        engine.trigger_lan_discovery_async();
        nav.show_toast("Сканування локальних інтерфейсів, LAN та Grid L2...");
    }

    ImGui::SetCursorScreenPos(ImVec2(hdr_pos.x, hdr_pos.y + 66.0f * s));

    // ---- Main CrossLink Server banner (when remote offload mode active) ----
    if (cfg.remote_server_mode) {
        const ImVec2 bp = ImGui::GetCursorScreenPos();
        const float bh = 38.0f * s;
        dl->AddRectFilled(bp, ImVec2(bp.x + content_w, bp.y + bh), pal.accent_blue_bg, 10.0f * s);
        dl->AddRect(bp, ImVec2(bp.x + content_w, bp.y + bh), pal.accent_blue_border, 10.0f * s, 0, 1.0f);
        draw_icon(dl, IconId::kServer, ImVec2(bp.x + 18.0f * s, bp.y + bh * 0.5f), 15.0f * s,
                  pal.accent_blue, 1.5f);
        char sline[180];
        std::snprintf(sline, sizeof(sline),
                      "Режим контролера · Головний CrossLink Server: %s:%u (%s · DSP Offload: %s)",
                      cfg.main_server_ip.c_str(), unsigned(cfg.main_server_port),
                      tel.main_server_connected ? "Підключено" : "Очікування",
                      cfg.offload_dsp_to_server ? "Сервер" : "Локально");
        ImGui::PushFont(fonts.regular, 12.0f * s);
        dl->AddText(ImVec2(bp.x + 34.0f * s, bp.y + (bh - 13.0f * s) * 0.5f), pal.text_primary, sline);
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(bp.x + content_w - 118.0f * s, bp.y + 6.0f * s));
        if (studio_button("##srv_cfg", "Налаштувати", pal, s, IconId::kNone, false, false, 26.0f, 108.0f)) {
            modals.open_advanced_network = true;
        }
        ImGui::SetCursorScreenPos(bp);
        ImGui::Dummy(ImVec2(content_w, bh + 12.0f * s));
    }

    // ---- Responsive 2-column (or 1-column at bp_lt_1160) workspace ----
    const bool single_col = nav.bp_lt_1160;
    const float col_gap = 18.0f * s;
    const float left_w = single_col ? content_w : (content_w - col_gap) * 0.555f;
    const float right_w = single_col ? content_w : (content_w - col_gap - left_w);
    const ImVec2 cols_origin = ImGui::GetCursorScreenPos();

    // LEFT COLUMN: "У мережі"
    ImGui::BeginGroup();
    {
        const ImVec2 lh = ImGui::GetCursorScreenPos();
        ImGui::PushFont(fonts.regular, 13.0f * s);
        dl->AddText(ImVec2(lh.x, lh.y + 7.0f * s), pal.text_secondary, "У мережі");
        ImGui::PopFont();

        const bool uses_ip = protocol_uses_ip(cfg.transport);
        float rx_bar = lh.x + left_w;

        if (!uses_ip) {
            const float nw = calc_badge_width("Протокол без IP", s);
            rx_bar -= nw;
            ImGui::SetCursorScreenPos(ImVec2(rx_bar, lh.y + 5.0f * s));
            draw_badge("Протокол без IP", pal.accent_amber_bg, pal.accent_amber, 0, s);
            rx_bar -= 6.0f * s;
        }

        const float ip_btn_w = 128.0f * s;
        rx_bar -= ip_btn_w;
        ImGui::SetCursorScreenPos(ImVec2(rx_bar, lh.y));
        char ip_tip[160];
        if (uses_ip) {
            std::snprintf(ip_tip, sizeof(ip_tip),
                          "Підключити віддалений комп'ютер вручну за IP та портом (%u)",
                          unsigned(protocol_default_port(cfg.transport)));
        } else {
            std::snprintf(ip_tip, sizeof(ip_tip), "Протокол «%s» працює напряму без IP та портів",
                          AudioServerEngine::transport_display_name(cfg.transport).c_str());
        }
        if (studio_button("##by_ip", "За IP і портом", pal, s, IconId::kLinkChain, false, false, 29.0f,
                          128.0f, !uses_ip, ip_tip)) {
            modals.open_connect_ip = true;
        }

        const float proto_w = 152.0f * s;
        rx_bar -= (proto_w + 8.0f * s);
        ImGui::SetCursorScreenPos(ImVec2(rx_bar, lh.y));
        ImGui::SetNextItemWidth(proto_w);
        static const char* kShortProtos[7] = {
            "CLAP v1 (UDP)",     "Grid L2 (0x88B6)", "Monitor Bus (IP)", "AES67 (План)",
            "SRT + ARQ (План)",  "WebRTC (План)",    "TB / USB (Без IP)"};
        int p_idx = int(cfg.transport);
        if (ImGui::Combo("##dev_proto", &p_idx, kShortProtos, 7)) {
            cfg.transport = TransportProtocol(p_idx);
            engine.apply_settings(cfg, true);
        }
        studio_tooltip("Поточний протокол передачі даних (синхронізовано з Моніторингом)", pal, s);

        ImGui::SetCursorScreenPos(ImVec2(lh.x, lh.y + 38.0f * s));
        for (const auto& h : hosts) {
            if (h.is_nva_hub) continue;
            draw_host_card(engine, hosts, h, cfg, tel, nav, modals, pal, fonts, s, left_w);
            ImGui::Dummy(ImVec2(1, 10.0f * s));
        }
    }
    ImGui::EndGroup();

    // RIGHT COLUMN: "Віртуальні мережеві аудіо хаби (NVA Hub)"
    if (single_col) {
        ImGui::Dummy(ImVec2(1, 12.0f * s));
    } else {
        ImGui::SetCursorScreenPos(ImVec2(cols_origin.x + left_w + col_gap, cols_origin.y));
    }
    ImGui::BeginGroup();
    {
        const ImVec2 rh = ImGui::GetCursorScreenPos();
        ImGui::PushFont(fonts.regular, 13.0f * s);
        dl->AddText(ImVec2(rh.x, rh.y + 7.0f * s), pal.text_secondary,
                    "Віртуальні мережеві аудіо хаби (NVA Hub)");
        const char* create_lbl = "+ Створити NVA Hub";
        const float cw = ImGui::CalcTextSize(create_lbl).x + 16.0f * s;
        ImGui::SetCursorScreenPos(ImVec2(rh.x + right_w - cw, rh.y + 2.0f * s));
        if (ghost_button("##create_nva", create_lbl, pal, s, pal.text_secondary, 26.0f)) {
            modals.open_add_hub = true;
            modals.edit_hub_id.clear();
        }
        ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(rh.x, rh.y + 38.0f * s));

        int rendered_hubs = 0;
        for (const auto& h : hosts) {
            if (!h.is_nva_hub) continue;
            draw_host_card(engine, hosts, h, cfg, tel, nav, modals, pal, fonts, s, right_w);
            ImGui::Dummy(ImVec2(1, 10.0f * s));
            ++rendered_hubs;
        }
        if (rendered_hubs == 0) {
            ImVec2 ep = ImGui::GetCursorScreenPos();
            dl->AddRectFilled(ep, ImVec2(ep.x + right_w, ep.y + 110.0f * s), pal.bg_card, 13.0f * s);
            dl->AddRect(ep, ImVec2(ep.x + right_w, ep.y + 110.0f * s), pal.border, 13.0f * s, 0, 1.0f);
            dl->AddText(ImVec2(ep.x + 20.0f * s, ep.y + 44.0f * s), pal.text_muted,
                        "Немає NVA Hub. Натисніть «+ NVA Hub», щоб створити віртуальний хаб.");
            ImGui::Dummy(ImVec2(right_w, 110.0f * s));
        }
    }
    ImGui::EndGroup();

    ImGui::Dummy(ImVec2(1, 24.0f * s));
    ImGui::EndGroup();
}

}  // namespace cls::ui
