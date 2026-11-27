#include "ui/view_modals.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "platform/app_paths.hpp"
#include "ui/studio_icons.hpp"
#include "ui/studio_widgets.hpp"

namespace cls::ui {

void UiNavigationState::show_toast(const std::string& msg, bool is_err, double duration_s) {
    toast_text = msg;
    toast_is_error = is_err;
    toast_until_time = ImGui::GetTime() + duration_s;
}

void UiNavigationState::open_block_matrix(AudioServerEngine& engine, const std::string& block_id) {
    tab = ActiveTab::kRouting;
    mobile_preview_mode = false;
    routing_view_mode = 1;
    UiPreferences p = engine.ui_prefs();
    p.matrix_mode = 1;
    p.matrix_block_id = block_id;
    engine.set_ui_prefs(p);
}

namespace {

void center_next_modal(float w, float h, float s) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float max_w = std::max(320.0f * s, vp->WorkSize.x - 28.0f * s);
    const float max_h = std::max(240.0f * s, vp->WorkSize.y - 28.0f * s);
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(w, max_w), std::min(h, max_h)), ImGuiCond_Appearing);
}

void close_on_escape() {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ImGui::CloseCurrentPopup();
    }
}

void copy_to_buf(char* dst, size_t dst_sz, const std::string& src) {
    std::snprintf(dst, dst_sz, "%s", src.c_str());
}

const HostNode* find_host_by_id(const std::vector<HostNode>& hosts, const std::string& id) {
    for (const auto& h : hosts) {
        if (h.id == id) return &h;
    }
    return nullptr;
}

const DeviceItem* find_dev_by_id(const HostNode* h, const std::string& dev_id) {
    if (!h) return nullptr;
    for (const auto& d : h->devices) {
        if (d.id == dev_id) return &d;
    }
    return nullptr;
}

std::string make_route_key(const std::string& src_dev_id, int src_ch, int dst_ch) {
    return src_dev_id + ":" + std::to_string(src_ch) + ">" + std::to_string(dst_ch);
}

bool parse_route_key(const std::string& key, std::string& src_dev_id, int& src_ch, int& dst_ch) {
    const size_t colon = key.find(':');
    const size_t gt = key.find('>');
    if (colon == std::string::npos || gt == std::string::npos || gt <= colon) return false;
    src_dev_id = key.substr(0, colon);
    try {
        src_ch = std::stoi(key.substr(colon + 1, gt - colon - 1));
        dst_ch = std::stoi(key.substr(gt + 1));
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace

void render_modals(AudioServerEngine& engine, ModalRequests& req, UiNavigationState& nav,
                   const StudioPalette& pal, const StudioFonts& fonts, float s) {
    const ImGuiWindowFlags mflags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize;
    const auto hosts = engine.hosts();

    // =========================================================================
    // 1. CONNECT BY IP & PORT
    // =========================================================================
    {
        static char ip_name[128] = "Studio-Node";
        static char ip_addr[64] = "192.168.1.24";
        static int ip_rx_port = 5004;
        static int ip_tx_port = 5005;
        static int ip_os_idx = 0;
        static int ip_channels = 8;
        static std::string ip_icon;

        if (req.open_connect_ip) {
            req.open_connect_ip = false;
            const auto cfg = engine.settings();
            const uint16_t def_p = protocol_default_port(cfg.transport);
            ip_rx_port = def_p > 0 ? int(def_p) : 5004;
            ip_tx_port = ip_rx_port + 1;
            ip_icon.clear();
            ImGui::OpenPopup("Підключити за IP і портом");
        }
        center_next_modal(480.0f * s, 460.0f * s, s);
        if (ImGui::BeginPopupModal("Підключити за IP і портом", nullptr, mflags)) {
            close_on_escape();
            ImGui::InputText("Назва комп'ютера", ip_name, sizeof(ip_name));
            ImGui::InputText("IP-адреса або хост", ip_addr, sizeof(ip_addr));
            ImGui::InputInt("Порт прийому (RX)", &ip_rx_port);
            ImGui::InputInt("Порт відповіді (TX)", &ip_tx_port);
            static const char* kOsList[5] = {"Windows", "macOS", "Linux", "iOS", "Android"};
            ImGui::Combo("Операційна система", &ip_os_idx, kOsList, 5);
            ImGui::SliderInt("Каналів аудіо", &ip_channels, 2, 64);

            ImGui::Dummy(ImVec2(1, 6.0f * s));
            ImGui::TextDisabled("Іконка пристрою:");
            render_icon_picker("##ip_ico", ip_icon, ip_name, IconId::kComputer, pal, fonts, s,
                               ImGui::GetContentRegionAvail().x);

            ImGui::Dummy(ImVec2(1, 10.0f * s));
            if (studio_button("##ok_ip", "Підключити", pal, s, IconId::kLinkChain, true, false, 30.0f)) {
                if (std::strlen(ip_addr) == 0) {
                    nav.show_toast("Вкажіть IP-адресу або хост", true);
                } else {
                    const std::string nm = std::strlen(ip_name) ? ip_name : ip_addr;
                    engine.add_remote_host(nm, ip_addr, uint16_t(std::clamp(ip_rx_port, 1024, 65535)),
                                           uint16_t(std::clamp(ip_tx_port, 1024, 65535)), kOsList[ip_os_idx],
                                           std::clamp(ip_channels, 2, 64), ip_icon);
                    nav.show_toast("Підключено вузол: " + nm + " (" + ip_addr + ")");
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::SameLine();
            if (studio_button("##can_ip", "Скасувати", pal, s, IconId::kNone, false, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 2. EDIT HOST / DEVICE BLOCK
    // =========================================================================
    {
        static std::string eh_id;
        static char eh_name[128] = "";
        static char eh_ip[64] = "";
        static int eh_rx = 5004;
        static int eh_tx = 5005;
        static bool eh_is_local = false;
        static bool eh_is_manual = false;
        static std::string eh_icon;

        if (req.open_edit_host) {
            req.open_edit_host = false;
            eh_id = req.edit_host_id;
            if (const HostNode* h = find_host_by_id(hosts, eh_id)) {
                copy_to_buf(eh_name, sizeof(eh_name), h->name);
                copy_to_buf(eh_ip, sizeof(eh_ip), h->ip);
                eh_rx = int(h->rx_port);
                eh_tx = int(h->tx_port);
                eh_is_local = h->is_local;
                eh_is_manual = h->is_manual;
                eh_icon = h->custom_icon;
                ImGui::OpenPopup("Редагувати вузол мережі");
            }
        }
        center_next_modal(470.0f * s, (eh_is_manual ? 405.0f : 320.0f) * s, s);
        if (ImGui::BeginPopupModal("Редагувати вузол мережі", nullptr, mflags)) {
            close_on_escape();
            ImGui::InputText("Назва", eh_name, sizeof(eh_name));
            if (eh_is_manual) {
                ImGui::InputText("IP / Хост", eh_ip, sizeof(eh_ip));
                ImGui::InputInt("Порт RX", &eh_rx);
                ImGui::InputInt("Порт TX", &eh_tx);
            }
            ImGui::Dummy(ImVec2(1, 6.0f * s));
            ImGui::TextDisabled("Іконка:");
            render_icon_picker("##eh_ico", eh_icon, eh_name, IconId::kLaptop, pal, fonts, s,
                               ImGui::GetContentRegionAvail().x);

            ImGui::Dummy(ImVec2(1, 10.0f * s));
            if (studio_button("##ok_eh", "Зберегти", pal, s, IconId::kCheck, true, false, 30.0f)) {
                if (std::strlen(eh_name) > 0) {
                    engine.edit_host(eh_id, eh_name, eh_icon, eh_is_manual ? eh_ip : "",
                                     eh_is_manual ? uint16_t(std::clamp(eh_rx, 1024, 65535)) : 0,
                                     eh_is_manual ? uint16_t(std::clamp(eh_tx, 1024, 65535)) : 0);
                    nav.show_toast("Вузол оновлено");
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::SameLine();
            if (studio_button("##can_eh", "Скасувати", pal, s, IconId::kNone, false, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            if (!eh_is_local) {
                ImGui::SameLine(ImGui::GetContentRegionAvail().x - 86.0f * s);
                if (ghost_button("##del_eh", "Видалити", pal, s, pal.accent_red, 30.0f)) {
                    engine.remove_host(eh_id);
                    nav.show_toast("Вузол видалено з мережі");
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 3. CREATE / EDIT NVA HUB
    // =========================================================================
    {
        static std::string hub_edit_id;
        static char hub_name[128] = "Новий NVA Hub";
        static std::string hub_icon;
        static std::set<std::string> hub_sources;

        if (req.open_add_hub) {
            req.open_add_hub = false;
            hub_edit_id = req.edit_hub_id;
            req.edit_hub_id.clear();
            hub_sources.clear();
            if (!hub_edit_id.empty()) {
                if (const HostNode* h = find_host_by_id(hosts, hub_edit_id)) {
                    copy_to_buf(hub_name, sizeof(hub_name), h->name);
                    hub_icon = h->custom_icon;
                }
            } else {
                copy_to_buf(hub_name, sizeof(hub_name), "Студійний NVA Hub");
                hub_icon = "hub";
            }
            ImGui::OpenPopup("NVA Hub — Віртуальний хаб");
        }
        const bool is_edit_hub = !hub_edit_id.empty();
        center_next_modal(470.0f * s, (is_edit_hub ? 330.0f : 440.0f) * s, s);
        if (ImGui::BeginPopupModal("NVA Hub — Віртуальний хаб", nullptr, mflags)) {
            close_on_escape();
            ImGui::InputText("Назва NVA Hub", hub_name, sizeof(hub_name));
            ImGui::Dummy(ImVec2(1, 6.0f * s));
            ImGui::TextDisabled("Іконка:");
            render_icon_picker("##hub_ico", hub_icon, hub_name, IconId::kNvaHub, pal, fonts, s,
                               ImGui::GetContentRegionAvail().x);

            if (!is_edit_hub) {
                ImGui::Dummy(ImVec2(1, 8.0f * s));
                ImGui::TextDisabled("Одразу підключити блоки як джерела (необов'язково):");
                ImGui::BeginChild("##hub_srcs", ImVec2(0, 102.0f * s), true);
                for (const auto& h : hosts) {
                    bool sel = hub_sources.count(h.id) > 0;
                    if (ImGui::Checkbox((h.name + " (" + h.os + ")##hs_" + h.id).c_str(), &sel)) {
                        if (sel) hub_sources.insert(h.id);
                        else hub_sources.erase(h.id);
                    }
                }
                ImGui::EndChild();
            }

            ImGui::Dummy(ImVec2(1, 10.0f * s));
            if (studio_button("##ok_hub", is_edit_hub ? "Зберегти" : "Створити Hub", pal, s,
                              IconId::kNvaHub, true, false, 30.0f)) {
                const std::string nm = std::strlen(hub_name) ? hub_name : "NVA Hub";
                if (is_edit_hub) {
                    engine.edit_host(hub_edit_id, nm, hub_icon);
                    nav.show_toast("NVA Hub оновлено: " + nm);
                } else {
                    std::vector<std::string> srcs(hub_sources.begin(), hub_sources.end());
                    engine.add_nva_hub(nm, hub_icon, srcs);
                    nav.show_toast("Створено NVA Hub: " + nm);
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##can_hub", "Скасувати", pal, s, IconId::kNone, false, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            if (is_edit_hub) {
                ImGui::SameLine(ImGui::GetContentRegionAvail().x - 86.0f * s);
                if (ghost_button("##del_hub", "Видалити", pal, s, pal.accent_red, 30.0f)) {
                    engine.remove_host(hub_edit_id);
                    nav.show_toast("NVA Hub видалено");
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 4. ADD LOCAL DEVICE (OS Audio/MIDI OR Custom Physical/System)
    // =========================================================================
    {
        static char ld_name[128] = "Зовнішній інтерфейс";
        static int ld_media = 0;  // 0 Audio, 1 MIDI
        static int ld_cat = 0;    // 0 Physical, 1 System
        static int ld_ch = 2;
        static std::string ld_icon;

        if (req.open_add_local_device) {
            req.open_add_local_device = false;
            engine.refresh_os_devices();
            ld_icon.clear();
            ImGui::OpenPopup("Додати локальний пристрій");
        }
        center_next_modal(520.0f * s, 450.0f * s, s);
        if (ImGui::BeginPopupModal("Додати локальний пристрій", nullptr, mflags)) {
            close_on_escape();
            if (ImGui::BeginTabBar("##add_ld_tabs")) {
                if (ImGui::BeginTabItem("Виявлені ОС (Audio / MIDI)")) {
                    const auto os_a = engine.os_audio_devices();
                    const auto os_m = engine.os_midi_devices();
                    ImGui::TextDisabled("Натисніть «Додати», щоб підключити інтерфейс ОС у локальний блок:");
                    ImGui::BeginChild("##os_dev_list", ImVec2(0, 310.0f * s), true);
                    for (size_t i = 0; i < os_a.size(); ++i) {
                        const auto& d = os_a[i];
                        ImGui::Text("%s  [%s · In %d / Out %d]", d.name.c_str(), d.backend.c_str(),
                                    d.input_channels, d.output_channels);
                        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 78.0f * s);
                        char bid[24];
                        std::snprintf(bid, sizeof(bid), "##add_oa_%zu", i);
                        if (studio_button(bid, "Додати", pal, s, IconId::kPlus, false, false, 22.0f, 72.0f)) {
                            const int chs = std::max(2, std::max(d.input_channels, d.output_channels));
                            engine.add_local_device(d.name, false, DeviceCategory::kLocalPhysical, chs, "",
                                                    d.uid, d.backend);
                            nav.show_toast("Додано аудіопристрій: " + d.name);
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::Separator();
                    }
                    for (size_t i = 0; i < os_m.size(); ++i) {
                        const auto& m = os_m[i];
                        ImGui::Text("%s  [MIDI %s]", m.name.c_str(), m.is_input ? "IN" : "OUT");
                        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 78.0f * s);
                        char bid[24];
                        std::snprintf(bid, sizeof(bid), "##add_om_%zu", i);
                        if (studio_button(bid, "Додати", pal, s, IconId::kPlus, false, false, 22.0f, 72.0f)) {
                            engine.add_local_device(m.name, true, DeviceCategory::kLocalPhysical, 16, "midi",
                                                    "", "OS MIDI");
                            nav.show_toast("Додано MIDI-пристрій: " + m.name);
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::Separator();
                    }
                    if (os_a.empty() && os_m.empty()) {
                        ImGui::TextDisabled("Пристроїв ОС не знайдено. Скористайтеся вкладкою «Створити вручну».");
                    }
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Створити вручну")) {
                    ImGui::InputText("Назва пристрою", ld_name, sizeof(ld_name));
                    static const char* kMed[2] = {"Аудіо", "MIDI"};
                    segmented_control("##ld_med", kMed, 2, &ld_media, pal, s, nullptr, 26.0f);
                    static const char* kCat[2] = {"Фізичний", "Системний"};
                    ImGui::Combo("Тип", &ld_cat, kCat, 2);
                    if (ld_media == 0) {
                        ImGui::SliderInt("Каналів аудіо", &ld_ch, 1, 64);
                    }
                    ImGui::Dummy(ImVec2(1, 6.0f * s));
                    ImGui::TextDisabled("Іконка:");
                    render_icon_picker("##ld_ico", ld_icon, ld_name,
                                       ld_media ? IconId::kMidiPort : IconId::kAudioWave, pal, fonts, s,
                                       ImGui::GetContentRegionAvail().x);

                    ImGui::Dummy(ImVec2(1, 10.0f * s));
                    if (studio_button("##ok_ld", "Додати пристрій", pal, s, IconId::kPlus, true, false,
                                      30.0f)) {
                        const std::string nm = std::strlen(ld_name) ? ld_name : "Локальний пристрій";
                        engine.add_local_device(
                            nm, ld_media == 1,
                            ld_cat == 0 ? DeviceCategory::kLocalPhysical : DeviceCategory::kLocalSystem,
                            ld_media == 1 ? 16 : std::clamp(ld_ch, 1, 64), ld_icon);
                        nav.show_toast("Додано пристрій: " + nm);
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }

            ImGui::Dummy(ImVec2(1, 6.0f * s));
            if (studio_button("##cls_ld", "Закрити", pal, s, IconId::kNone, false, false, 28.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 5. SEND DEVICE OR BLOCK TO TARGET BLOCKS
    // =========================================================================
    {
        static std::string snd_host_id;
        static std::string snd_dev_id;

        if (req.open_send_device) {
            req.open_send_device = false;
            snd_host_id = req.send_src_host_id;
            snd_dev_id = req.send_src_device_id;
            ImGui::OpenPopup("Надіслати в мережу");
        }
        center_next_modal(490.0f * s, 400.0f * s, s);
        if (ImGui::BeginPopupModal("Надіслати в мережу", nullptr, mflags)) {
            close_on_escape();
            const HostNode* src_h = find_host_by_id(hosts, snd_host_id);
            const DeviceItem* src_d = find_dev_by_id(src_h, snd_dev_id);
            const bool is_block_send = snd_dev_id.empty();
            const auto routes = engine.routes();

            if (src_h) {
                ImGui::PushFont(fonts.bold, 13.5f * s);
                if (is_block_send) {
                    ImGui::Text("Джерело: Увесь блок «%s»", src_h->name.c_str());
                } else if (src_d) {
                    ImGui::Text("Джерело: «%s» (%s)", src_d->name.c_str(), src_h->name.c_str());
                }
                ImGui::PopFont();
                ImGui::TextDisabled("Оберіть цільові блоки мережі або NVA Hub (Правило: лише у блок):");
                ImGui::Dummy(ImVec2(1, 6.0f * s));

                ImGui::BeginChild("##snd_targets", ImVec2(0, 240.0f * s), true);
                for (const auto& dst : hosts) {
                    if (dst.id == snd_host_id) continue;

                    const PatchRoute* existing = nullptr;
                    bool is_rev = false;
                    for (const auto& r : routes) {
                        if (is_block_send && r.is_block_link) {
                            if (r.src_host_id == snd_host_id && r.dst_host_id == dst.id) {
                                existing = &r;
                                break;
                            }
                            if (r.bidirectional && r.src_host_id == dst.id && r.dst_host_id == snd_host_id) {
                                existing = &r;
                                is_rev = true;
                                break;
                            }
                        } else if (!is_block_send && !r.is_block_link) {
                            if (r.src_host_id == snd_host_id && r.src_device_id == snd_dev_id &&
                                r.dst_host_id == dst.id) {
                                existing = &r;
                                break;
                            }
                        }
                    }

                    bool linked = (existing != nullptr);
                    std::string row_lbl = dst.name + "  [" + (dst.is_nva_hub ? "NVA Hub" : dst.os) + "]";
                    if (ImGui::Checkbox((row_lbl + "##st_" + dst.id).c_str(), &linked)) {
                        if (linked) {
                            std::string err;
                            if (is_block_send) {
                                if (!engine.send_host_block(snd_host_id, dst.id, &err, false) && !err.empty()) {
                                    nav.show_toast(err, true);
                                }
                            } else if (src_d) {
                                if (engine.add_route(snd_host_id, snd_dev_id, dst.id, "", src_d->is_midi,
                                                     src_d->channels, &err)
                                        .empty() &&
                                    !err.empty()) {
                                    nav.show_toast(err, true);
                                }
                            }
                        } else if (existing) {
                            if (is_rev && existing->bidirectional) {
                                engine.set_route_bidirectional(existing->id, false);
                            } else {
                                engine.remove_route(existing->id);
                            }
                        }
                    }

                    if (is_block_send && existing) {
                        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 104.0f * s);
                        char bid[48];
                        std::snprintf(bid, sizeof(bid), "##bi_%s", dst.id.c_str());
                        if (studio_button(bid, existing->bidirectional ? "↔ Двостор." : "→ Одностор.", pal, s,
                                          IconId::kNone, false, existing->bidirectional, 22.0f, 98.0f)) {
                            engine.set_route_bidirectional(existing->id, !existing->bidirectional);
                        }
                    }
                }
                ImGui::EndChild();
            }

            ImGui::Dummy(ImVec2(1, 8.0f * s));
            if (studio_button("##snd_new_hub", "Новий NVA Hub", pal, s, IconId::kPlus, false, false, 28.0f)) {
                ImGui::CloseCurrentPopup();
                req.edit_hub_id.clear();
                req.open_add_hub = true;
            }
            ImGui::SameLine(ImGui::GetContentRegionAvail().x - 84.0f * s);
            if (studio_button("##snd_done", "Готово", pal, s, IconId::kCheck, true, false, 28.0f, 84.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 6. CREATE / EDIT COMBINED DEVICE (Aggregate + Cycle Protection + Clock Source)
    // =========================================================================
    {
        static std::string cb_host_id;
        static std::string cb_edit_id;
        static char cb_name[128] = "Комбінований пристрій";
        static int cb_media = 0;
        static std::string cb_icon;
        static std::vector<std::string> cb_members;
        static std::string cb_clock;
        static std::set<std::string> cb_exp_devs;

        if (req.open_combined) {
            req.open_combined = false;
            cb_host_id = req.combined_host_id;
            cb_edit_id = req.combined_edit_device_id;
            req.combined_edit_device_id.clear();
            cb_members.clear();
            cb_exp_devs.clear();
            cb_clock = "MasterClock";
            cb_icon = "combined";
            cb_media = 0;

            const HostNode* h = find_host_by_id(hosts, cb_host_id);
            if (!cb_edit_id.empty()) {
                if (const DeviceItem* d = find_dev_by_id(h, cb_edit_id)) {
                    copy_to_buf(cb_name, sizeof(cb_name), d->name);
                    cb_media = d->is_midi ? 1 : 0;
                    cb_icon = d->custom_icon;
                    cb_members = d->member_ids;
                    cb_clock = d->clock_source.empty() ? "MasterClock" : d->clock_source;
                }
            } else {
                copy_to_buf(cb_name, sizeof(cb_name), "Агрегат студії");
            }
            ImGui::OpenPopup("Комбінований пристрій");
        }

        const bool is_edit_cb = !cb_edit_id.empty();
        center_next_modal(540.0f * s, 540.0f * s, s);
        if (ImGui::BeginPopupModal("Комбінований пристрій", nullptr, mflags)) {
            close_on_escape();
            const HostNode* h = find_host_by_id(hosts, cb_host_id);

            ImGui::InputText("Назва", cb_name, sizeof(cb_name));
            if (!is_edit_cb) {
                static const char* kMed[2] = {"Аудіо", "MIDI"};
                int prev_m = cb_media;
                if (segmented_control("##cb_med", kMed, 2, &cb_media, pal, s, nullptr, 26.0f) &&
                    cb_media != prev_m) {
                    cb_members.clear();
                }
            }

            ImGui::Dummy(ImVec2(1, 4.0f * s));
            ImGui::TextDisabled("Іконка:");
            render_icon_picker("##cb_ico", cb_icon, cb_name, IconId::kCombined, pal, fonts, s,
                               ImGui::GetContentRegionAvail().x);

            ImGui::Dummy(ImVec2(1, 6.0f * s));
            int total_ch = 0;
            std::vector<std::pair<std::string, std::string>> clock_opts = {{"MasterClock", "MasterClock (Авто)"}};

            ImGui::TextDisabled("Оберіть пристрої-учасники (власні та прийняті в цьому блоці):");
            ImGui::BeginChild("##cb_mems", ImVec2(0, 178.0f * s), true);
            if (h) {
                for (const auto& cand : h->devices) {
                    if (cand.id == cb_edit_id) continue;
                    if (cand.is_midi != (cb_media == 1)) continue;
                    const bool would_cycle =
                        !cb_edit_id.empty() && engine.combined_would_cycle(cb_host_id, cb_edit_id, cand.id);
                    auto it = std::find(cb_members.begin(), cb_members.end(), cand.id);
                    bool checked = (it != cb_members.end());
                    const int cch = engine.resolve_device_channel_count(cb_host_id, cand.id);
                    if (checked) {
                        total_ch += cch;
                        clock_opts.push_back({cand.id, cand.name});
                    }

                    ImGui::BeginDisabled(would_cycle);
                    char lbl[192];
                    std::snprintf(lbl, sizeof(lbl), "%s (%d %s)%s##cbm_%s", cand.name.c_str(), cch,
                                  cand.is_midi ? "MIDI" : "кан.",
                                  would_cycle ? " [Цикл заблоковано]"
                                              : (cand.category == DeviceCategory::kReceived ? " · Прийнятий" : ""),
                                  cand.id.c_str());
                    if (ImGui::Checkbox(lbl, &checked)) {
                        if (checked) cb_members.push_back(cand.id);
                        else cb_members.erase(std::remove(cb_members.begin(), cb_members.end(), cand.id),
                                              cb_members.end());
                    }
                    ImGui::EndDisabled();

                    ImGui::SameLine();
                    const bool exp = cb_exp_devs.count(cand.id) > 0;
                    if (ghost_button(("##cbexp_" + cand.id).c_str(), exp ? "▾ Канали" : "▸ Канали", pal, s,
                                     pal.text_muted, 20.0f)) {
                        if (exp) cb_exp_devs.erase(cand.id);
                        else cb_exp_devs.insert(cand.id);
                    }
                    if (exp) {
                        const auto chs = engine.resolve_device_channels(cb_host_id, cand.id);
                        std::string line = "    ";
                        for (size_t k = 0; k < chs.size() && k < 8; ++k) {
                            if (k > 0) line += " · ";
                            line += chs[k].label;
                        }
                        if (chs.size() > 8) line += " …";
                        ImGui::TextDisabled("%s", line.c_str());
                    }
                }
            }
            ImGui::EndChild();

            if (cb_media == 0) {
                std::string cur_clk_lbl = "MasterClock (Авто)";
                for (const auto& co : clock_opts) {
                    if (co.first == cb_clock || co.second == cb_clock) cur_clk_lbl = co.second;
                }
                if (ImGui::BeginCombo("Джерело тактування (Clock Source)", cur_clk_lbl.c_str())) {
                    for (const auto& co : clock_opts) {
                        if (ImGui::Selectable(co.second.c_str(), cb_clock == co.first || cb_clock == co.second)) {
                            cb_clock = co.second;
                        }
                    }
                    ImGui::EndCombo();
                }
            }
            ImGui::TextDisabled("Сумарно каналів: %d", std::max(2, total_ch));

            ImGui::Dummy(ImVec2(1, 8.0f * s));
            if (studio_button("##ok_cb", is_edit_cb ? "Зберегти" : "Створити", pal, s, IconId::kCombined,
                              true, false, 30.0f)) {
                const std::string nm = std::strlen(cb_name) ? cb_name : "Комбінований";
                const int final_ch = std::clamp(std::max(2, total_ch), 1, 64);
                if (is_edit_cb) {
                    engine.edit_device(cb_host_id, cb_edit_id, nm, final_ch, cb_clock, cb_icon, &cb_members,
                                       nullptr);
                    nav.show_toast("Комбінований пристрій оновлено: " + nm);
                } else {
                    engine.add_combined_device(cb_host_id, nm, cb_members, cb_clock, final_ch,
                                               cb_media == 1, cb_icon);
                    nav.show_toast("Створено комбінований пристрій: " + nm);
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##can_cb", "Скасувати", pal, s, IconId::kNone, false, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            if (is_edit_cb) {
                ImGui::SameLine(ImGui::GetContentRegionAvail().x - 86.0f * s);
                if (ghost_button("##del_cb", "Видалити", pal, s, pal.accent_red, 30.0f)) {
                    engine.remove_device(cb_host_id, cb_edit_id);
                    nav.show_toast("Комбінований пристрій видалено");
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 7. CREATE / EDIT VIRTUAL DEVICE (Interactive Channel Slot Picker)
    // =========================================================================
    {
        static std::string vt_host_id;
        static std::string vt_edit_id;
        static char vt_name[128] = "Віртуальна шина";
        static int vt_media = 0;
        static int vt_channels = 4;
        static std::string vt_icon;
        static std::map<std::string, ChannelRoutePoint> vt_routes;
        static std::set<std::string> vt_exp_src;

        if (req.open_virtual) {
            req.open_virtual = false;
            vt_host_id = req.virtual_host_id;
            vt_edit_id = req.virtual_edit_device_id;
            req.virtual_edit_device_id.clear();
            vt_routes.clear();
            vt_exp_src.clear();
            vt_media = 0;
            vt_channels = 4;
            vt_icon = "sliders";

            const HostNode* h = find_host_by_id(hosts, vt_host_id);
            if (!vt_edit_id.empty()) {
                if (const DeviceItem* d = find_dev_by_id(h, vt_edit_id)) {
                    copy_to_buf(vt_name, sizeof(vt_name), d->name);
                    vt_media = d->is_midi ? 1 : 0;
                    vt_channels = std::clamp(d->channels, 1, 64);
                    vt_icon = d->custom_icon;
                    vt_routes = d->channel_routes;
                }
            } else {
                copy_to_buf(vt_name, sizeof(vt_name), "Віртуальна шина");
            }
            ImGui::OpenPopup("Віртуальний пристрій");
        }

        const bool is_edit_vt = !vt_edit_id.empty();
        center_next_modal(580.0f * s, 580.0f * s, s);
        if (ImGui::BeginPopupModal("Віртуальний пристрій", nullptr, mflags)) {
            close_on_escape();
            const HostNode* h = find_host_by_id(hosts, vt_host_id);

            ImGui::InputText("Назва шини", vt_name, sizeof(vt_name));
            if (!is_edit_vt) {
                static const char* kMed[2] = {"Аудіо", "MIDI"};
                int prev_m = vt_media;
                if (segmented_control("##vt_med", kMed, 2, &vt_media, pal, s, nullptr, 26.0f) &&
                    vt_media != prev_m) {
                    vt_routes.clear();
                }
            }

            // Channel count stepper
            ImGui::AlignTextToFramePadding();
            ImGui::Text("Кількість каналів:");
            ImGui::SameLine();
            if (studio_button("##vt_cm", "−", pal, s, IconId::kNone, false, false, 24.0f, 26.0f)) {
                vt_channels = std::max(1, vt_channels - 1);
            }
            ImGui::SameLine();
            ImGui::Text("%d кан.", vt_channels);
            ImGui::SameLine();
            if (studio_button("##vt_cp", "+", pal, s, IconId::kNone, false, false, 24.0f, 26.0f)) {
                vt_channels = std::min(64, vt_channels + 1);
            }

            ImGui::Dummy(ImVec2(1, 4.0f * s));
            render_icon_picker("##vt_ico", vt_icon, vt_name, IconId::kSliders, pal, fonts, s,
                               ImGui::GetContentRegionAvail().x);

            // Assigned slots preview
            ImGui::Dummy(ImVec2(1, 6.0f * s));
            ImGui::TextDisabled("Набрані канали віртуального пристрою (клік на × очищає слот):");
            ImGui::BeginChild("##vt_slots", ImVec2(0, 74.0f * s), true);
            std::map<int, std::string> slot_key_map;
            for (const auto& [k, pt] : vt_routes) {
                (void)pt;
                std::string sdev;
                int sch = 0, dch = 0;
                if (parse_route_key(k, sdev, sch, dch) && dch >= 0 && dch < vt_channels) {
                    slot_key_map[dch] = k;
                }
            }
            std::string remove_key;
            for (int sl = 0; sl < vt_channels; ++sl) {
                if (sl > 0 && sl % 3 != 0) ImGui::SameLine(0, 6.0f * s);
                auto it = slot_key_map.find(sl);
                char slbl[96], sid[24];
                std::snprintf(sid, sizeof(sid), "##vts_%d", sl);
                if (it != slot_key_map.end()) {
                    std::string sdev;
                    int sch = 0, dch = 0;
                    parse_route_key(it->second, sdev, sch, dch);
                    const DeviceItem* sd = find_dev_by_id(h, sdev);
                    std::snprintf(slbl, sizeof(slbl), "#%d %s:%d ×", sl + 1,
                                  sd ? truncate_utf8(sd->name, 10).c_str() : "Src", sch + 1);
                    if (studio_button(sid, slbl, pal, s, IconId::kNone, false, true, 22.0f)) {
                        remove_key = it->second;
                    }
                } else {
                    std::snprintf(slbl, sizeof(slbl), "#%d (порожній)", sl + 1);
                    studio_button(sid, slbl, pal, s, IconId::kNone, false, false, 22.0f, 0.0f, true);
                }
            }
            if (!remove_key.empty()) vt_routes.erase(remove_key);
            ImGui::EndChild();

            // Source devices & clickable channels to add
            ImGui::TextDisabled("Джерела каналів у блоці (клік по каналу додає його у вільний слот):");
            ImGui::BeginChild("##vt_sources", ImVec2(0, 146.0f * s), true);
            if (h) {
                auto find_free_slot = [&]() -> int {
                    std::set<int> used;
                    for (const auto& [k, pt] : vt_routes) {
                        (void)pt;
                        std::string sdev;
                        int sch = 0, dch = 0;
                        if (parse_route_key(k, sdev, sch, dch)) used.insert(dch);
                    }
                    for (int sl = 0; sl < vt_channels; ++sl) {
                        if (!used.count(sl)) return sl;
                    }
                    return -1;
                };

                for (const auto& src : h->devices) {
                    if (src.id == vt_edit_id) continue;
                    if (src.is_midi != (vt_media == 1)) continue;
                    const auto chs = engine.resolve_device_channels(vt_host_id, src.id);
                    const bool exp = vt_exp_src.count(src.id) > 0;

                    if (ghost_button(("##vte_" + src.id).c_str(),
                                     ((exp ? "▾ " : "▸ ") + src.name + " (" + std::to_string(chs.size()) +
                                      ")")
                                         .c_str(),
                                     pal, s, pal.text_primary, 22.0f)) {
                        if (exp) vt_exp_src.erase(src.id);
                        else vt_exp_src.insert(src.id);
                    }
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 62.0f * s);
                    if (studio_button(("##vtall_" + src.id).c_str(), "+ Усі", pal, s, IconId::kNone, false,
                                      false, 20.0f, 56.0f)) {
                        for (int ci = 0; ci < int(chs.size()); ++ci) {
                            int sl = find_free_slot();
                            if (sl < 0) {
                                if (vt_channels < 64) {
                                    sl = vt_channels++;
                                } else {
                                    break;
                                }
                            }
                            vt_routes[make_route_key(src.id, ci, sl)] = ChannelRoutePoint{0.0f, false};
                        }
                    }

                    if (exp) {
                        for (int ci = 0; ci < int(chs.size()); ++ci) {
                            if (ci % 4 != 0) ImGui::SameLine(0, 4.0f * s);
                            std::string existing_k;
                            for (const auto& [k, pt] : vt_routes) {
                                (void)pt;
                                std::string sdev;
                                int sch = 0, dch = 0;
                                if (parse_route_key(k, sdev, sch, dch) && sdev == src.id && sch == ci) {
                                    existing_k = k;
                                    break;
                                }
                            }
                            char cid[64];
                            std::snprintf(cid, sizeof(cid), "##vtc_%s_%d", src.id.c_str(), ci);
                            if (studio_button(cid, truncate_utf8(chs[size_t(ci)].label, 12).c_str(), pal, s,
                                              IconId::kNone, false, !existing_k.empty(), 20.0f)) {
                                if (!existing_k.empty()) {
                                    vt_routes.erase(existing_k);
                                } else {
                                    int sl = find_free_slot();
                                    if (sl < 0 && vt_channels < 64) sl = vt_channels++;
                                    if (sl >= 0) {
                                        vt_routes[make_route_key(src.id, ci, sl)] =
                                            ChannelRoutePoint{0.0f, false};
                                    }
                                }
                            }
                        }
                    }
                }
            }
            ImGui::EndChild();

            ImGui::Dummy(ImVec2(1, 8.0f * s));
            if (studio_button("##ok_vt", is_edit_vt ? "Зберегти" : "Створити", pal, s, IconId::kSliders,
                              true, false, 30.0f)) {
                const std::string nm = std::strlen(vt_name) ? vt_name : "Віртуальний";
                // Drop routes beyond channel count
                std::map<std::string, ChannelRoutePoint> clean_routes;
                for (const auto& [k, pt] : vt_routes) {
                    std::string sdev;
                    int sch = 0, dch = 0;
                    if (parse_route_key(k, sdev, sch, dch) && dch >= 0 && dch < vt_channels) {
                        clean_routes[k] = pt;
                    }
                }
                if (is_edit_vt) {
                    engine.edit_device(vt_host_id, vt_edit_id, nm, vt_channels, "", vt_icon, nullptr,
                                       &clean_routes);
                    nav.show_toast("Віртуальний пристрій оновлено: " + nm);
                } else {
                    engine.add_virtual_device(vt_host_id, nm, vt_media == 1, vt_channels, vt_icon,
                                              clean_routes);
                    nav.show_toast("Створено віртуальний пристрій: " + nm);
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##can_vt", "Скасувати", pal, s, IconId::kNone, false, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            if (is_edit_vt) {
                ImGui::SameLine(ImGui::GetContentRegionAvail().x - 86.0f * s);
                if (ghost_button("##del_vt", "Видалити", pal, s, pal.accent_red, 30.0f)) {
                    engine.remove_device(vt_host_id, vt_edit_id);
                    nav.show_toast("Віртуальний пристрій видалено");
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 8. SAVE SCENARIO
    // =========================================================================
    {
        static char sc_name[128] = "Студійний запис";
        static char sc_desc[256] = "";
        static std::string sc_icon;
        static bool sc_midi = false;

        if (req.open_save_scene) {
            req.open_save_scene = false;
            sc_midi = (nav.routing_media_mode == 1);
            sc_icon = sc_midi ? "midi" : "sliders";
            sc_desc[0] = '\0';
            ImGui::OpenPopup("Зберегти сценарій комутації");
        }
        center_next_modal(460.0f * s, 360.0f * s, s);
        if (ImGui::BeginPopupModal("Зберегти сценарій комутації", nullptr, mflags)) {
            close_on_escape();
            ImGui::InputText("Назва сценарію", sc_name, sizeof(sc_name));
            ImGui::InputText("Короткий опис", sc_desc, sizeof(sc_desc));
            ImGui::Checkbox("Лише MIDI-маршрути", &sc_midi);
            ImGui::Dummy(ImVec2(1, 6.0f * s));
            render_icon_picker("##sc_ico", sc_icon, sc_name, IconId::kSliders, pal, fonts, s,
                               ImGui::GetContentRegionAvail().x);

            ImGui::Dummy(ImVec2(1, 10.0f * s));
            if (studio_button("##ok_sc", "Зберегти сценарій", pal, s, IconId::kCheck, true, false, 30.0f)) {
                const std::string nm = std::strlen(sc_name) ? sc_name : "Сценарій";
                engine.save_current_scene(nm, sc_desc, sc_icon, sc_midi);
                nav.show_toast("Сценарій збережено: " + nm);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##can_sc", "Скасувати", pal, s, IconId::kNone, false, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 9. RENAME / EDIT SCENARIO
    // =========================================================================
    {
        static std::string rs_id;
        static char rs_name[128] = "";
        static char rs_desc[256] = "";
        static std::string rs_icon;

        if (req.open_rename_scene) {
            req.open_rename_scene = false;
            rs_id = req.rename_scene_id;
            for (const auto& sc : engine.scenes()) {
                if (sc.id == rs_id) {
                    copy_to_buf(rs_name, sizeof(rs_name), sc.name);
                    copy_to_buf(rs_desc, sizeof(rs_desc), sc.description);
                    rs_icon = sc.icon;
                    ImGui::OpenPopup("Редагувати сценарій");
                    break;
                }
            }
        }
        center_next_modal(460.0f * s, 340.0f * s, s);
        if (ImGui::BeginPopupModal("Редагувати сценарій", nullptr, mflags)) {
            close_on_escape();
            ImGui::InputText("Назва сценарію", rs_name, sizeof(rs_name));
            ImGui::InputText("Опис", rs_desc, sizeof(rs_desc));
            ImGui::Dummy(ImVec2(1, 6.0f * s));
            render_icon_picker("##rs_ico", rs_icon, rs_name, IconId::kSliders, pal, fonts, s,
                               ImGui::GetContentRegionAvail().x);

            ImGui::Dummy(ImVec2(1, 10.0f * s));
            if (studio_button("##ok_rs", "Зберегти", pal, s, IconId::kCheck, true, false, 30.0f)) {
                if (std::strlen(rs_name) > 0) {
                    engine.rename_scene(rs_id, rs_name, rs_desc, rs_icon);
                    nav.show_toast("Сценарій оновлено");
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::SameLine();
            if (studio_button("##can_rs", "Скасувати", pal, s, IconId::kNone, false, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine(ImGui::GetContentRegionAvail().x - 86.0f * s);
            if (ghost_button("##del_rs", "Видалити", pal, s, pal.accent_red, 30.0f)) {
                engine.remove_scene(rs_id);
                nav.show_toast("Сценарій видалено");
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 10. ADD LATENCY PRESET
    // =========================================================================
    {
        static char pr_name[96] = "Сцена Wi-Fi";
        static int pr_ms = 20;
        static int pr_mode = 0;
        static bool pr_wifi = false;

        if (req.open_add_preset) {
            req.open_add_preset = false;
            const auto cfg = engine.settings();
            pr_ms = cfg.buffer_latency_ms;
            pr_mode = int(cfg.latency_mode);
            pr_wifi = cfg.fec_and_wifi_redundancy;
            ImGui::OpenPopup("Новий пресет затримки");
        }
        center_next_modal(420.0f * s, 270.0f * s, s);
        if (ImGui::BeginPopupModal("Новий пресет затримки", nullptr, mflags)) {
            close_on_escape();
            ImGui::InputText("Назва пресету", pr_name, sizeof(pr_name));
            ImGui::SliderInt("Затримка (мс)", &pr_ms, 1, 2000);
            static const char* kLms[2] = {"Авто (Адаптивна)", "Фіксована (Ethernet)"};
            ImGui::Combo("Режим буфера", &pr_mode, kLms, 2);
            ImGui::Checkbox("1+1 Wi-Fi резервування", &pr_wifi);

            ImGui::Dummy(ImVec2(1, 10.0f * s));
            if (studio_button("##ok_pr", "Зберегти пресет", pal, s, IconId::kPlus, true, false, 30.0f)) {
                const std::string nm = std::strlen(pr_name) ? pr_name : "Пресет";
                engine.add_latency_preset(nm, std::clamp(pr_ms, 1, 2000), LatencyMode(pr_mode), pr_wifi);
                nav.show_toast("Додано пресет: " + nm);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##can_pr", "Скасувати", pal, s, IconId::kNone, false, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 11. HELP ("Як працює CrossLink Controller")
    // =========================================================================
    {
        if (req.open_help) {
            req.open_help = false;
            ImGui::OpenPopup("Як працює CrossLink Controller");
        }
        center_next_modal(560.0f * s, 460.0f * s, s);
        if (ImGui::BeginPopupModal("Як працює CrossLink Controller", nullptr, mflags)) {
            close_on_escape();
            ImGui::BeginChild("##help_scroll", ImVec2(0, 365.0f * s), false);
            ImGui::PushFont(fonts.bold, 13.5f * s);
            ImGui::TextUnformatted("1. Контролер та Головний CrossLink Server");
            ImGui::PopFont();
            ImGui::TextWrapped(
                "CrossLink Controller призначений для легкого керування маршрутизацією, пристроями й "
                "моніторингом. У режимі «Головний CrossLink Server» (вкладка Моніторинг) важке "
                "багатоканальне мікшування та DSP виносяться на виділений сервер.");
            ImGui::Dummy(ImVec2(1, 6.0f * s));

            ImGui::PushFont(fonts.bold, 13.5f * s);
            ImGui::TextUnformatted("2. Суворі правила мережевої комутації");
            ImGui::PopFont();
            ImGui::TextWrapped(
                "• Дозволено: Пристрій → Блок (комп'ютер або NVA Hub) та Блок ↔ Блок (двосторонній).\n"
                "• Заборонено: прямий дріт Пристрій → Пристрій між різними комп'ютерами.\n"
                "• Канальне зведення (мікрофони, DAW, віртуальні шини) виконується всередині цільового "
                "блоку в режимі «Матриця → Усередині блоку».");
            ImGui::Dummy(ImVec2(1, 6.0f * s));

            ImGui::PushFont(fonts.bold, 13.5f * s);
            ImGui::TextUnformatted("3. Карта, Матриця та гарячі клавіші");
            ImGui::PopFont();
            ImGui::TextWrapped(
                "• На Карті перетягніть дріт від порту до цільового блоку або натисніть два порти по черзі.\n"
                "• Клік по дроту відкриває Інспектор (гучність, 12 кольорів, ↔, напрямок, Mute).\n"
                "• Подвійний клік по дроту миттєво видаляє зв'язок.\n"
                "• У Матриці правий клік по комірці ставить/знімає Mute (M).\n"
                "• Глобальний масштаб UI: Cmd/Ctrl + / − / 0 (70–200%%, Авто-адаптація).");
            ImGui::EndChild();

            ImGui::Dummy(ImVec2(1, 8.0f * s));
            if (studio_button("##ok_help", "Зрозуміло", pal, s, IconId::kCheck, true, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 12. CLEAR ALL ROUTES CONFIRMATION
    // =========================================================================
    {
        if (req.open_clear_routes) {
            req.open_clear_routes = false;
            ImGui::OpenPopup("Очистити комутацію?");
        }
        center_next_modal(430.0f * s, 185.0f * s, s);
        if (ImGui::BeginPopupModal("Очистити комутацію?", nullptr, mflags)) {
            close_on_escape();
            ImGui::TextWrapped("Оберіть, які активні мережеві зв'язки очистити. Збережені сценарії залишаться.");
            ImGui::Dummy(ImVec2(1, 12.0f * s));
            if (studio_button("##clr_all", "Очистити все", pal, s, IconId::kTrash, true, false, 30.0f)) {
                engine.clear_routes(false, false);
                nav.show_toast("Усю комутацію очищено");
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##clr_aud", "Лише Аудіо", pal, s, IconId::kNone, false, false, 30.0f)) {
                engine.clear_routes(false, true);
                nav.show_toast("Аудіо-зв'язки очищено");
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##clr_mid", "Лише MIDI", pal, s, IconId::kNone, false, false, 30.0f)) {
                engine.clear_routes(true, false);
                nav.show_toast("MIDI-зв'язки очищено");
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ghost_button("##clr_can", "Скасувати", pal, s, pal.text_secondary, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 13. RENAME MIXER CHANNEL
    // =========================================================================
    {
        static int rch_idx = -1;
        static char rch_name[64] = "";

        if (req.open_rename_channel) {
            req.open_rename_channel = false;
            rch_idx = req.rename_channel_idx;
            const auto chs = engine.mixer_channels();
            if (rch_idx >= 0 && rch_idx < int(chs.size())) {
                copy_to_buf(rch_name, sizeof(rch_name), chs[size_t(rch_idx)].name);
                ImGui::OpenPopup("Перейменувати канал мікшера");
            }
        }
        center_next_modal(360.0f * s, 150.0f * s, s);
        if (ImGui::BeginPopupModal("Перейменувати канал мікшера", nullptr, mflags)) {
            close_on_escape();
            ImGui::InputText("Назва каналу", rch_name, sizeof(rch_name));
            ImGui::Dummy(ImVec2(1, 10.0f * s));
            if (studio_button("##ok_rch", "Зберегти", pal, s, IconId::kCheck, true, false, 28.0f)) {
                auto chs = engine.mixer_channels();
                if (rch_idx >= 0 && rch_idx < int(chs.size()) && std::strlen(rch_name) > 0) {
                    auto mc = chs[size_t(rch_idx)];
                    mc.name = rch_name;
                    engine.set_mixer_channel(rch_idx, mc);
                    nav.show_toast("Канал перейменовано");
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##can_rch", "Скасувати", pal, s, IconId::kNone, false, false, 28.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 14. PERSONAL MONITOR BUS (IEM CLIENTS MODAL)
    // =========================================================================
    {
        if (req.open_monitor_clients) {
            req.open_monitor_clients = false;
            ImGui::OpenPopup("Personal Monitor Bus (IEM · UDP 5020)");
        }
        center_next_modal(540.0f * s, 400.0f * s, s);
        if (ImGui::BeginPopupModal("Personal Monitor Bus (IEM · UDP 5020)", nullptr, mflags)) {
            close_on_escape();
            ProtocolSettings cfg = engine.settings();
            const auto tel = engine.telemetry();
            bool changed = false;

            changed |= ImGui::Checkbox("Запускати Personal Monitor Server (UDP 5020)",
                                       &cfg.monitor_server_enabled);
            char bname[64];
            copy_to_buf(bname, sizeof(bname), cfg.studio_broadcast_name);
            if (ImGui::InputText("Назва студії у LAN", bname, sizeof(bname))) {
                cfg.studio_broadcast_name = bname;
                changed = true;
            }
            changed |= ImGui::Checkbox("Multi-Channel Monitor Flow (2–16 кан.)", &cfg.monitor_flow_enabled);
            if (cfg.monitor_flow_enabled) {
                changed |= ImGui::SliderInt("Каналів Flow", &cfg.monitor_flow_channels, 2, 16);
            }
            if (changed) engine.apply_settings(cfg, true);

            ImGui::Separator();
            ImGui::Text("Підключені IEM-клієнти (%zu / 8):", tel.monitor_clients.size());
            ImGui::BeginChild("##mc_tbl", ImVec2(0, 145.0f * s), true);
            if (tel.monitor_clients.empty()) {
                ImGui::TextDisabled("Клієнти ще не підключились. Порт прослуховування: UDP %u.",
                                    unsigned(cfg.monitor_port));
            }
            for (const auto& cl : tel.monitor_clients) {
                ImGui::Text("%s (%s) · %u kbps · TX %llu", cl.name.c_str(), cl.address.c_str(),
                            unsigned(cl.bitrate_kbps), static_cast<unsigned long long>(cl.packets_tx));
                ImGui::SameLine(ImGui::GetContentRegionAvail().x - 68.0f * s);
                char mid[24];
                std::snprintf(mid, sizeof(mid), "##mcl_m_%d", cl.slot);
                if (studio_button(mid, cl.muted ? "Muted" : "Mute", pal, s, IconId::kNone, false, cl.muted,
                                  22.0f, 64.0f)) {
                    engine.set_monitor_client_mute(cl.slot, !cl.muted);
                }
            }
            ImGui::EndChild();

            ImGui::Dummy(ImVec2(1, 8.0f * s));
            if (studio_button("##mc_open_mob", "Відкрити мобільне прев'ю", pal, s, IconId::kMobileDevice,
                              false, false, 30.0f)) {
                nav.mobile_preview_mode = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (studio_button("##mc_done", "Готово", pal, s, IconId::kCheck, true, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    // =========================================================================
    // 15. ADVANCED MAIN SERVER / NETWORK / DUAL-NIC / GRID L2 / SYSTEM MODAL
    // =========================================================================
    {
        if (req.open_advanced_network) {
            req.open_advanced_network = false;
            engine.refresh_os_devices();
            ImGui::OpenPopup("Головний сервер, Мережа, Dual-NIC та Grid L2");
        }
        center_next_modal(660.0f * s, 540.0f * s, s);
        if (ImGui::BeginPopupModal("Головний сервер, Мережа, Dual-NIC та Grid L2", nullptr, mflags)) {
            close_on_escape();
            ProtocolSettings cfg = engine.settings();
            const auto nics = engine.network_adapters();
            const auto l2s = engine.l2_adapters();
            const auto tel = engine.telemetry();
            bool changed = false;

            if (ImGui::BeginTabBar("##adv_tabs")) {
                if (ImGui::BeginTabItem("Головний сервер")) {
                    ImGui::TextWrapped(
                        "Архітектура CrossLink: Головний CrossLink Server бере на себе важке "
                        "багатоканальне мікшування, кодування та DSP, а CrossLink Controller виконує "
                        "легке керування топологією, сценаріями й моніторингом.");
                    ImGui::Dummy(ImVec2(1, 6.0f * s));
                    changed |= ImGui::Checkbox("Керувати віддаленим Головним CrossLink Server",
                                               &cfg.remote_server_mode);
                    char sip[64];
                    copy_to_buf(sip, sizeof(sip), cfg.main_server_ip);
                    if (ImGui::InputText("IP Головного сервера", sip, sizeof(sip))) {
                        cfg.main_server_ip = sip;
                        changed = true;
                    }
                    int sp = int(cfg.main_server_port);
                    if (ImGui::InputInt("Порт керування (5004)", &sp)) {
                        cfg.main_server_port = uint16_t(std::clamp(sp, 1024, 65535));
                        changed = true;
                    }
                    changed |= ImGui::Checkbox("Виносити DSP та важке аудіо на Головний сервер",
                                               &cfg.offload_dsp_to_server);
                    ImGui::Dummy(ImVec2(1, 8.0f * s));
                    ImGui::TextDisabled("Поточний статус: %s · CPU сервера: %.1f%%",
                                        tel.main_server_label.c_str(), double(tel.main_server_cpu_pct));
                    if (studio_button("##adv_scan_srv", "Сканувати LAN на сервери", pal, s, IconId::kRefresh,
                                      false, false, 28.0f)) {
                        engine.trigger_lan_discovery_async();
                        nav.show_toast("Сканування LAN запущено…");
                    }
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Мережа та Dual-NIC")) {
                    std::vector<std::string> nic_labels = {"Авто (маршрут ОС)"};
                    std::vector<std::string> nic_ips = {""};
                    for (const auto& n : nics) {
                        nic_labels.push_back(n.friendly_name + " [" + n.type_tag + "] — " + n.ipv4);
                        nic_ips.push_back(n.ipv4);
                    }
                    auto combo_nic = [&](const char* lbl, std::string& target_ip) {
                        int cur = 0;
                        for (size_t i = 0; i < nic_ips.size(); ++i) {
                            if (nic_ips[i] == target_ip) cur = int(i);
                        }
                        if (ImGui::BeginCombo(lbl, nic_labels[size_t(cur)].c_str())) {
                            for (size_t i = 0; i < nic_labels.size(); ++i) {
                                if (ImGui::Selectable(nic_labels[i].c_str(), int(i) == cur)) {
                                    target_ip = nic_ips[i];
                                    changed = true;
                                }
                            }
                            ImGui::EndCombo();
                        }
                    };
                    combo_nic("Primary NIC", cfg.primary_nic_ip);
                    combo_nic("Secondary NIC (Dual-NIC 1+1)", cfg.secondary_nic_ip);
                    bool sim_dn = engine.is_primary_link_down();
                    if (ImGui::Checkbox("Імітувати обрив Primary NIC (тест failover)", &sim_dn)) {
                        engine.set_primary_link_down(sim_dn);
                    }
                    ImGui::TextDisabled("Dual-NIC активний: %s · Failover пакетів: %llu",
                                        tel.dual_nic_active ? "Так" : "Ні",
                                        static_cast<unsigned long long>(tel.dual_nic_failover_pkts));
                    ImGui::Separator();

                    int txp = cfg.aoip_tx_port, rxp = cfg.aoip_rx_port, mp = cfg.monitor_port,
                        dp = cfg.discovery_port;
                    if (ImGui::InputInt("Порт AoIP TX (5004)", &txp)) {
                        cfg.aoip_tx_port = uint16_t(std::clamp(txp, 1024, 65535));
                        changed = true;
                    }
                    if (ImGui::InputInt("Порт AoIP RX (5005)", &rxp)) {
                        cfg.aoip_rx_port = uint16_t(std::clamp(rxp, 1024, 65535));
                        changed = true;
                    }
                    if (ImGui::InputInt("Порт Monitor Bus (5020)", &mp)) {
                        cfg.monitor_port = uint16_t(std::clamp(mp, 1024, 65535));
                        changed = true;
                    }
                    if (ImGui::InputInt("Порт Discovery (5021)", &dp)) {
                        cfg.discovery_port = uint16_t(std::clamp(dp, 1024, 65535));
                        changed = true;
                    }
                    changed |= ImGui::SliderInt("MTU (байт)", &cfg.mtu, 512, 9000);
                    int stag = int(cfg.wifi_stagger_us);
                    if (ImGui::SliderInt("1+1 Wi-Fi stagger (мкс)", &stag, 0, 10000)) {
                        cfg.wifi_stagger_us = uint32_t(stag);
                        changed = true;
                    }
                    changed |= ImGui::SliderInt("Underrun Prefill (%)", &cfg.underrun_prefill_pct, 10, 100);
                    changed |= ImGui::SliderInt("Макс. адаптивний буфер (мс)", &cfg.adaptive_max_ms, 20, 500);
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("CrossLink Grid L2")) {
                    ImGui::TextDisabled("Статус L2: %s (%s)",
                                        tel.grid_native_available ? "Нативний 0x88B6" : "Loopback",
                                        tel.grid_status_text.c_str());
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
                    if (ImGui::BeginCombo("Адаптер L2", l2_labels[size_t(cur_l2)].c_str())) {
                        for (size_t i = 0; i < l2_labels.size(); ++i) {
                            if (ImGui::Selectable(l2_labels[i].c_str(), int(i) == cur_l2)) {
                                cfg.grid_adapter_name = l2_ids[i];
                                changed = true;
                            }
                        }
                        ImGui::EndCombo();
                    }
                    changed |= ImGui::Checkbox("IEEE 802.1Q / 802.1p VLAN QoS", &cfg.grid_vlan_enabled);
                    if (cfg.grid_vlan_enabled) {
                        changed |= ImGui::SliderInt("VLAN ID", &cfg.grid_vlan_id, 0, 4094);
                        changed |= ImGui::SliderInt("Пріоритет PCP (6 = Audio)", &cfg.grid_pcp, 0, 7);
                    }
                    changed |= ImGui::Checkbox("L2 Clock Master (1 мс)", &cfg.grid_clock_master);
                    changed |= ImGui::SliderInt("Пріоритет годинника", &cfg.grid_clock_priority, 0, 255);
                    changed |= ImGui::Checkbox("Hot-Standby Backup DSP Server", &cfg.grid_backup_dsp_enabled);
                    if (studio_button("##adv_l2_scan", "Сканувати L2 (Broadcast)", pal, s, IconId::kRefresh,
                                      false, false, 26.0f)) {
                        engine.trigger_grid_l2_discovery();
                        nav.show_toast("Надіслано L2 Discovery Broadcast");
                    }
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Система та JSON")) {
                    changed |= ImGui::Checkbox("CPU SIMD прискорення", &cfg.simd_enabled);
                    ImGui::PushFont(fonts.mono, 11.5f * s);
                    ImGui::Text("SIMD: %s | GPU (SDL3): %s", tel.simd_info.c_str(),
                                nav.gpu_renderer_name.c_str());
                    ImGui::Text("SHM Bus: %s", tel.shm_driver_connected ? "Підключено" : "Очікування DAW");
                    ImGui::Text("ControlSync: TX %llu / RX %llu",
                                static_cast<unsigned long long>(tel.control_sync_tx),
                                static_cast<unsigned long long>(tel.control_sync_rx));
                    ImGui::Text("MIDI 2.0: TX %llu / RX %llu",
                                static_cast<unsigned long long>(tel.midi_tx_events),
                                static_cast<unsigned long long>(tel.midi_rx_events));
                    ImGui::PopFont();
                    ImGui::TextDisabled("Файл стану: %s", get_default_state_path().string().c_str());
                    ImGui::Dummy(ImVec2(1, 8.0f * s));
                    const auto exp_path = get_config_dir() / "crosslink_export.json";
                    if (studio_button("##adv_exp", "Експорт JSON", pal, s, IconId::kNone, false, false, 28.0f)) {
                        if (engine.export_state_to(exp_path)) {
                            nav.show_toast("Експортовано у " + exp_path.filename().string());
                        }
                    }
                    ImGui::SameLine();
                    if (studio_button("##adv_imp", "Імпорт JSON", pal, s, IconId::kNone, false, false, 28.0f)) {
                        if (engine.import_state_from(exp_path)) {
                            nav.show_toast("Конфігурацію імпортовано");
                        } else {
                            nav.show_toast("Файл crosslink_export.json не знайдено", true);
                        }
                    }
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }

            if (changed) engine.apply_settings(cfg, true);

            ImGui::Dummy(ImVec2(1, 10.0f * s));
            if (studio_button("##cls_adv", "Готово", pal, s, IconId::kCheck, true, false, 30.0f)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }
}

}  // namespace cls::ui
