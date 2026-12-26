/*
 * CrossLink Studio UI v1.5.0 — VB-Audio Matrix Class Multi-Slot Routing on LanVid Studio Neutral Grey Design System.
 * Platform-neutral core: 4-tab responsive layout (1120x720+), Slot Rack Bar with Master Clock selector,
 * VB-Grid collapsible multi-slot matrix, Quick Scenes A/B/C/D, PFL Solo Bus, Feedback Loop Guard,
 * right-click crosspoint ContextMenuPopup, wheel dB trim, custom channel labels, and ui_scale (75%..150%).
 */
#ifndef CROSSLINK_UI_HPP
#define CROSSLINK_UI_HPP

#include "cl_engine.hpp"
#include "lanvid/suite_auto_updater.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace crosslink::ui {

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    bool overlaps(const Rect &o) const {
        constexpr float kEps = 0.5f;
        return (x + kEps < o.x + o.w) && (o.x + kEps < x + w) &&
               (y + kEps < o.y + o.h) && (o.y + kEps < y + h);
    }
};

struct Color {
    float r, g, b, a;
};

enum class Font : uint8_t { Small = 0, Normal = 1, Bold = 2, Big = 3, Mono = 4 };
enum class Align : uint8_t { Left = 0, Center = 1, Right = 2 };
enum class ThemeMode : uint8_t { Auto = 0, Light = 1, Dark = 2 };
enum class UiLang : uint8_t { UA = 0, EN = 1 };
enum class StudioTab : uint8_t { Routing = 0, Devices = 1, Server = 2, Transport = 3 };

struct ThemePalette {
    Color bg_canvas;
    Color bg_topbar;
    Color bg_card;
    Color bg_card_hover;
    Color bg_inset;
    Color bg_pill_track;
    Color bg_pill_active;
    Color border;
    Color border_subtle;
    Color text_primary;
    Color text_secondary;
    Color text_muted;
    Color cta_bg;
    Color cta_hover;
    Color cta_text;
    Color btn_sec;
    Color btn_sec_hover;
    Color toggle_off;
    Color accent_blue;
    Color accent_blue_soft;
    Color accent_blue_txt;
    Color green;
    Color green_soft;
    Color amber;
    Color amber_soft;
    Color red;
    Color red_soft;
    Color purple;
    Color purple_soft;
};

ThemePalette dark_studio_palette() noexcept;
ThemePalette light_studio_palette() noexcept;

/* Drawing backend (Win32 Direct2D / macOS CoreGraphics / NullCanvas for tests) */
class Canvas {
public:
    virtual ~Canvas() = default;
    virtual void fill(const Rect &r, Color c) = 0;
    virtual void stroke(const Rect &r, Color c, float width = 1.0f) = 0;
    virtual void line(float x0, float y0, float x1, float y1, Color c, float width = 1.0f) = 0;
    virtual void text(const Rect &r, const std::string &s, Font f, Color c, Align a = Align::Left) = 0;
    virtual void fill_rounded(const Rect &r, float radius, Color c) { (void)radius; fill(r, c); }
    virtual void stroke_rounded(const Rect &r, float radius, Color c, float width = 1.0f) { (void)radius; stroke(r, c, width); }
    virtual void push_clip(const Rect &r) { (void)r; }
    virtual void pop_clip() {}
    virtual void fill_many(const Rect *rs, size_t n, Color c) {
        for (size_t i = 0; i < n; ++i) fill(rs[i], c);
    }
    virtual void text_angled(float x, float y, float /*angle_deg*/, const std::string &s, Font f, Color c) {
        text({ x, y - 14.0f, 120.0f, 16.0f }, s, f, c, Align::Left);
    }
};

enum class Kind : uint8_t { Button, Toggle, Segment, Field, Cell, ListItem, Dropdown, Cta };

struct Control {
    std::string id;
    std::string label;
    Kind kind = Kind::Button;
    int zone = 0; /* 1 = topbar, 2 = main content, 3 = popup overlay */
    float radius = 8.0f;
    Rect rect;
    std::function<void()> action;
    std::function<bool()> active;
    std::function<bool()> enabled;
};

struct DropdownPopup {
    bool                     open = false;
    std::string              owner_id;
    Rect                     anchor{};
    std::vector<std::string> items;
    int                      selected_index = 0;
    std::function<void(int)> on_select;
};

class StudioUi {
public:
    explicit StudioUi(Engine &e);

    void layout(float w, float h);
    void draw(Canvas &c);
    void tick();

    bool click(float x, float y);
    bool pointer_move(float x, float y);
    void pointer_down(float x, float y);
    void pointer_up(float x, float y);
    void pointer_leave();
    bool right_click(float x, float y);
    bool scroll_wheel(float x, float y, float delta);
    void key_text(const std::string &utf8);
    void key_backspace();
    void key_enter();
    void key_escape();

    /* Theme, Scale & Language */
    void set_system_light(bool light);
    void set_theme_mode(ThemeMode m);
    ThemeMode theme_mode() const noexcept { return theme_mode_; }
    bool is_light_active() const noexcept;
    void set_ui_scale(float s);
    float ui_scale() const noexcept { return ui_scale_; }
    void set_lang(UiLang l);
    UiLang lang() const noexcept { return lang_; }
    StudioTab current_tab() const noexcept { return tab_; }

    /* Introspection (tests) */
    const std::vector<Control> &controls() const { return controls_; }
    bool press(const std::string &id);
    bool popup_open() const noexcept { return popup_.open; }
    std::string focused_field() const { return focus_; }
    const std::string &toast() const { return toast_; }
    const EngineConfig &pending() const { return cfg_; }
    const EngineStatus &last_status() const { return st_; }
    std::string fingerprint() const;
    void clear_toast() { toast_.clear(); toast_ticks_ = 0; }

private:
    void build();
    void build_topbar();
    void build_tab_routing();
    void build_tab_devices();
    void build_tab_server();
    void build_tab_transport();
    void add(const std::string &id, const std::string &label, Kind k, int zone, Rect r,
             std::function<void()> act, std::function<bool()> active = nullptr,
             std::function<bool()> enabled = nullptr, float radius = 8.0f);
    void open_dropdown(const std::string &owner_id, Rect anchor, std::vector<std::string> items,
                       int selected, std::function<void(int)> on_select);
    void close_dropdown();
    void apply();
    void say(const std::string &s);
    void refresh_lists();
    const char *tr(const char *ua, const char *en) const noexcept { return lang_ == UiLang::UA ? ua : en; }
    ThemePalette pal() const noexcept { return is_light_active() ? light_studio_palette() : dark_studio_palette(); }

    void draw_topbar(Canvas &c, const ThemePalette &p);
    void draw_tab_routing(Canvas &c, const ThemePalette &p);
    void draw_tab_devices(Canvas &c, const ThemePalette &p);
    void draw_tab_server(Canvas &c, const ThemePalette &p);
    void draw_tab_transport(Canvas &c, const ThemePalette &p);
    void draw_meters_card(Canvas &c, const ThemePalette &p, Rect area);
    void draw_control(Canvas &c, const ThemePalette &p, const Control &k);
    void draw_popup(Canvas &c, const ThemePalette &p);
    void draw_footer(Canvas &c, const ThemePalette &p);

    Engine &e_;
    EngineConfig cfg_;
    EngineStatus st_{};
    MeterSnapshot meters_{};
    bool meters_tx_ = false;
    std::vector<Control> controls_;
    DropdownPopup popup_;

    float raw_w_ = 1440.f, raw_h_ = 900.f;
    float w_ = 1440.f, h_ = 900.f;
    float ui_scale_ = 1.0f;
    ThemeMode theme_mode_ = ThemeMode::Auto;
    bool system_light_ = false;
    UiLang lang_ = UiLang::UA;
    StudioTab tab_ = StudioTab::Routing;

    /* Routing & VB-Grid state */
    bool routing_fabric_scope_ = false;
    bool vb_grid_mode_ = true;
    bool quick_scene_save_armed_ = false;
    int  active_quick_scene_ = -1;
    bool slot_collapsed_[6] = { false, false, false, false, false, false };
    uint32_t bank_ = 16u;
    uint32_t dst_page_ = 0u;
    bool patch_rx_ = false;
    uint16_t sel_src_ch_ = 0u;
    uint16_t sel_dst_ch_ = 0u;
    double insp_trim_db_ = 0.0;
    bool insp_phase_inv_ = false;
    bool mon_muted_ = false;
    int meter_view_ = 0;
    std::string label_edit_text_;
    std::string hover_id_;
    std::string pressed_id_;
    uint8_t sel_src_dev_ = kDevIdLanTrunk;
    uint8_t sel_dst_dev_ = 3u;

    /* Text fields */
    std::string focus_;
    std::string peer_text_, name_text_;
    std::vector<PeerInfo> peers_;
    std::vector<std::string> nics_;
    std::vector<std::string> presets_;
    std::vector<std::string> devices_;
    std::vector<std::string> midi_ins_;
    std::vector<std::string> midi_outs_;
    size_t device_idx_ = 0u;
    size_t primary_out_idx_ = 0u;
    size_t midi_in_idx_ = 0u;
    size_t midi_out_idx_ = 0u;

    /* Server Auth & Fabric */
    bool        auth_req_tab_ = false;
    bool        auth_show_pass_ = false;
    bool        auth_remember_ = true;
    bool        allow_central_ctrl_ = true;
    bool        nudge_hidden_ = false;
    uint8_t     auth_req_role_idx_ = 0u;
    uint8_t     auth_req_aux_ = 1u;
    double      srv_preamp_db_ = 24.0;
    std::string auth_server_text_ = "http://127.0.0.1:8080";
    std::string auth_user_text_ = "admin";
    std::string auth_pass_text_;
    std::string auth_note_text_ = "FOH Engineer";
    std::vector<FabricNodeView>     fabric_nodes_;
    std::vector<FabricRouteView>    fabric_routes_;
    std::vector<PendingRoleRequest> pending_reqs_;
    uint32_t    ui_op_epoch_ = 0u;
    bool        fabric_midi_layer_ = false;
    bool        mt_backing_mode_ = false;
    uint16_t    setlist_marker_idx_ = 0u;
    uint8_t     midi_ch_filter_ = 0u;
    lanvid::updater::SuiteAutoUpdater suite_upd_{"CrossLinkStudio.exe", "3.8.1"};

    std::string toast_;
    int toast_ticks_ = 0;
    int list_ticks_ = 0;
    uint64_t frames_ = 0u;
};

} /* namespace crosslink::ui */
#endif
