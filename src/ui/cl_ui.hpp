/*
 * CrossLink Studio UI v1.5.0 — VB-Audio Matrix Class Multi-Slot Routing on LanVid Studio Neutral Grey Design System.
 * Platform-neutral core: 4-tab responsive layout (1120x720+), Slot Rack Bar with Master Clock selector,
 * VB-Grid collapsible multi-slot matrix, Quick Scenes A/B/C/D, PFL Solo Bus, Feedback Loop Guard,
 * right-click crosspoint ContextMenuPopup, wheel dB trim, custom channel labels, and ui_scale (75%..150%).
 */
#ifndef CROSSLINK_UI_HPP
#define CROSSLINK_UI_HPP

#include "cl_audio_io.hpp"
#include "cl_engine.hpp"
#include "lanvid/suite_auto_updater.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace crosslink::ui {

class ClMatrixCanvas;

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
enum class Icon : uint8_t { None = 0, Headphones, Lock, Unlock, Grip, Detach, Mono, Stereo, Check };
enum class CursorShape : uint8_t { Arrow = 0, Hand = 1, SizeWE = 2 };
enum class ThemeMode : uint8_t { Auto = 0, Light = 1, Dark = 2 };
enum class UiLang : uint8_t { UA = 0, EN = 1 };
enum class StudioTab : uint8_t { SimpleAir = 0, Routing = 1, Devices = 2, Server = 3, Transport = 4 };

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
    virtual void fill_gradient_v(const Rect &r, float radius, Color top, Color /*bot*/) { fill_rounded(r, radius, top); }
    virtual void fill_shadow(const Rect & /*r*/, float /*radius*/, float /*blur_px*/, float /*offset_y*/, float /*alpha*/) {}
    virtual void fill_circle(float cx, float cy, float rad, Color c) { fill_rounded({ cx - rad, cy - rad, rad * 2.f, rad * 2.f }, rad, c); }
    virtual void stroke_circle(float cx, float cy, float rad, Color c, float width = 1.2f) { stroke_rounded({ cx - rad, cy - rad, rad * 2.f, rad * 2.f }, rad, c, width); }
    virtual void draw_icon(Icon /*ic*/, const Rect & /*r*/, Color /*c*/) {}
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
    Icon icon = Icon::None;
    std::function<void()> action;
    std::function<bool()> active;
    std::function<bool()> enabled;
};

struct DropdownPopup {
    static constexpr int     kMaxVisible = 10;
    bool                     open = false;
    std::string              owner_id;
    Rect                     anchor{};
    std::vector<std::string> items;
    int                      selected_index = 0;
    int                      scroll_offset = 0;
    std::function<void(int)> on_select;
};

class StudioUi {
public:
    explicit StudioUi(Engine &e);
    ~StudioUi();

    void set_detach_handler(std::function<void(StudioTab)> fn) { on_detach_window_ = std::move(fn); }
    void set_open_file_picker(std::function<std::string(const char *title, const char *filter_lbl, const char *filter_pat, const char *initial_dir)> f) { open_file_picker_ = std::move(f); }
    void set_save_file_picker(std::function<std::string(const char *title, const char *default_name, const char *filter_lbl, const char *filter_pat, const char *default_ext, const char *initial_dir)> f) { save_file_picker_ = std::move(f); }
    void set_explorer_opener(std::function<void(const std::string &utf8_dir)> f) { open_explorer_ = std::move(f); }
    void set_tab(StudioTab t) { tab_ = t; build(); ++ui_op_epoch_; }
    bool layout_locked() const noexcept { return layout_locked_; }
    CursorShape cursor_shape() const noexcept { return cursor_shape_; }

    /* Scene File Management (.clscene) & Drag-and-Drop */
    std::string window_title_utf8() const;
    const std::string &scene_name() const noexcept { return scene_name_; }
    const std::string &scene_path() const noexcept { return scene_path_; }
    bool scene_dirty() const noexcept { return scene_dirty_; }
    void mark_scene_dirty() noexcept { scene_dirty_ = true; ++ui_op_epoch_; }
    bool save_scene_to(const std::string &utf8_path, std::string &err);
    bool load_scene_from(const std::string &utf8_path, std::string &err);
    void new_scene_reset();
    void handle_dropped_files(const std::vector<std::string> &utf8_paths);
    bool key_shortcut(char ch, bool cmd_or_ctrl, bool shift = false);
    ClMatrixCanvas *matrix_canvas() noexcept { return matrix_pro_.get(); }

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
    void set_demo_mode(bool on) noexcept;
    bool demo_mode() const noexcept { return demo_mode_; }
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
    void build_tab_simple();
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
    void draw_tab_simple(Canvas &c, const ThemePalette &p);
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
    StudioTab tab_ = StudioTab::SimpleAir;

    /* Simple On-Air 3-Step Workflow UI & Persistence State */
    void load_simple_air_prefs();
    void save_simple_air_prefs() const;
    void refresh_physical_outputs();
    void start_simple_on_air();
    std::vector<PhysicalOutputOption> phys_outputs_;
    size_t      simple_phys_idx_ = 0u;
    uint16_t    simple_ret_l_ = 0u;
    uint16_t    simple_ret_r_ = 1u;
    bool        simple_direct_preview_ = false;
    bool        simple_auto_server_ = true;
    std::string simple_ip_text_;
    float       topbar_tabs_w_ = 340.f;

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
    bool demo_mode_ = false;
    int meter_view_ = 0;
    std::string label_edit_text_;
    std::string hover_id_;
    std::string pressed_id_;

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
    bool        mcu_surface_enabled_ = true;
    bool        osc_surface_enabled_ = true;
    bool        hid_surface_enabled_ = true;
    bool        fabric_midi_layer_ = false;
    bool        mt_backing_mode_ = false;
    uint16_t    setlist_marker_idx_ = 0u;
    uint8_t     midi_ch_filter_ = 0u;
    lanvid::updater::SuiteAutoUpdater suite_upd_{"CrossLinkStudio.exe", "3.8.1"};

    std::string toast_;
    int toast_ticks_ = 0;
    int list_ticks_ = 0;
    uint64_t frames_ = 0u;

    /* v1.7.0 Native Matrix Pro, Draggable Splitter, Layout Lock, Multi-Monitor & Tactile Feedback */
    std::unique_ptr<ClMatrixCanvas> matrix_pro_;
    Rect matrix_rect_{};
    Rect splitter_rect_{};
    float insp_w_ = 304.f;
    bool layout_locked_ = false;
    bool dragging_splitter_ = false;
    bool pointer_is_down_ = false;
    std::function<void(StudioTab)> on_detach_window_;
    std::function<std::string(const char *, const char *, const char *, const char *)> open_file_picker_;
    std::function<std::string(const char *, const char *, const char *, const char *, const char *, const char *)> save_file_picker_;
    std::function<void(const std::string &)> open_explorer_;

    /* Scene File State (.clscene) */
    void action_scene_new();
    void action_scene_open();
    void action_scene_save(bool force_save_as);
    std::string scene_name_ = "Без назви";
    std::string scene_path_;
    bool scene_dirty_ = false;
    float topbar_scene_end_x_ = 540.f;
    float topbar_right_start_x_ = 576.f;
    struct UiRipple { float x = 0.f, y = 0.f, age = 0.f, max_r = 28.f; };
    std::vector<UiRipple> ripples_;
    std::unordered_map<std::string, float> anim_hover_;
    std::unordered_map<std::string, float> anim_active_;
    float tab_pill_x_ = 0.f;
    float tab_pill_w_ = 0.f;
    CursorShape cursor_shape_ = CursorShape::Arrow;
    int slot_order_[6] = { 0, 1, 2, 3, 4, 5 };
    int drag_slot_pos_ = -1;
    int drag_slot_insert_ = -1;
    float drag_slot_insert_x_ = 0.f;
    float drag_slot_start_x_ = 0.f;
    float drag_slot_start_y_ = 0.f;
    float hover_x_ = 0.f;
    float hover_y_ = 0.f;
    bool drag_slot_active_ = false;
};

} /* namespace crosslink::ui */
#endif
