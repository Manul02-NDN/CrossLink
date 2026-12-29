/*
 * CrossLink Studio v1.6.0 — Unified Channel Matrix Pro Canvas (ClMatrixCanvas)
 * Full-size Dante Controller / Reaper Routing Matrix canvas for both:
 *   - Local PC Matrix (Physical I/O, CrossLink ASIO/HAL, BroadcastDAW Direct, OBS Tap, LAN Trunk)
 *   - Global LAN Fabric Matrix (ChronoFabric: All LAN PCs + Xeon Stage Server, color-coded Local/Xeon/Transit)
 * Features: Sticky collapsible headers, 45° angled column labels, Top-Left Mini-Map radar,
 * Search filters, Active Only, Per-Channel/Stereo Pairs, 18/26/34px density, Paint Diagonal 1:1,
 * Alt+Wheel Trim dB, Double-Click Unity, RMB Context Menu, PFL Solo, Loop Guard, Quick Scenes A..D.
 * 100% Sovereign MIT C++20. Zero third-party SDKs.
 * Copyright (c) 2026 CrossLink / ChronoOS Contributors. Licensed under the MIT License.
 */
#ifndef CROSSLINK_UI_MATRIX_CANVAS_HPP
#define CROSSLINK_UI_MATRIX_CANVAS_HPP

#include "cl_ui.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace crosslink::ui {

enum class ClMatrixDensity : uint8_t {
    Compact  = 0, /* 18 px */
    Standard = 1, /* 26 px */
    Large    = 2  /* 34 px */
};

enum class ClRouteScopeColor : uint8_t {
    LocalGreen  = 0, /* Within same PC */
    StageCyan   = 1, /* PC <-> Xeon Stage Server */
    TransitGold = 2  /* PC A <-> PC B LAN transit */
};

struct ClMatrixGroup {
    std::string node_name;
    std::string dev_name;
    uint32_t    start_ch  = 0u;
    uint32_t    count     = 0u;
    Color       accent{ 0.29f, 0.55f, 0.97f, 1.0f };
    bool        collapsed = false;
};

struct ClMatrixPoint {
    uint32_t src_ch       = 0u;
    uint32_t dst_ch       = 0u;
    float    gain_db      = 0.0f;
    bool     muted        = false;
    bool     phase_invert = false;
    bool     active       = false;
    ClRouteScopeColor scope = ClRouteScopeColor::LocalGreen;
};

struct ClMatrixAxisRow {
    bool        is_summary = false;
    uint32_t    group_idx  = 0u;
    uint32_t    ch_index   = 0u;
    uint32_t    ch_span    = 1u;
    std::string label;
    Color       accent{ 0.29f, 0.55f, 0.97f, 1.0f };
};

class ClMatrixCanvas {
public:
    ClMatrixCanvas();

    void set_lan_fabric_mode(bool lan_mode);
    bool lan_fabric_mode() const noexcept { return lan_mode_; }
    void set_topology(std::vector<ClMatrixGroup> src_groups,
                      std::vector<ClMatrixGroup> dst_groups,
                      std::vector<std::string> src_names,
                      std::vector<std::string> dst_names,
                      bool auto_collapse_large = true);
    void set_lang(UiLang l) noexcept { lang_ = l; }
    void set_src_filter(const std::string &q) { src_filter_ = q; rebuild_axes(); }
    void set_dst_filter(const std::string &q) { dst_filter_ = q; rebuild_axes(); }
    void set_active_only(bool on) { active_only_ = on; rebuild_axes(); }
    void set_stereo_pairs(bool on) { stereo_pairs_ = on; rebuild_axes(); }
    void set_density(ClMatrixDensity d) noexcept { density_ = d; }
    void set_loop_guard(bool on) noexcept { loop_guard_ = on; }
    void set_show_toolbar(bool show) noexcept { show_toolbar_ = show; }
    void set_demo_mode(bool on) noexcept;
    bool demo_mode() const noexcept { return demo_mode_; }
    void tick_visuals(float dt_sec = 1.0f / 60.0f);
    void set_meter_levels(const int16_t *db10, size_t count);
    void clear_meter_levels() noexcept;

    bool active_only() const noexcept { return active_only_; }
    bool stereo_pairs() const noexcept { return stereo_pairs_; }
    bool loop_guard() const noexcept { return loop_guard_; }
    float cell_px() const noexcept {
        return density_ == ClMatrixDensity::Compact ? 18.0f : (density_ == ClMatrixDensity::Standard ? 26.0f : 34.0f);
    }

    /* Routing operations */
    bool set_route(uint32_t s, uint32_t d, bool enable, float gain_db = 0.0f, bool phase = false, bool muted = false);
    bool toggle_route(uint32_t s, uint32_t d);
    bool adjust_trim_db(uint32_t s, uint32_t d, float delta_db);
    bool reset_unity(uint32_t s, uint32_t d);
    bool toggle_mute(uint32_t s, uint32_t d);
    bool toggle_phase(uint32_t s, uint32_t d);
    void paint_diagonal(uint32_t s0, uint32_t d0, uint32_t count, bool enable);
    void clear_routes();
    void set_src_pfl(uint32_t s, bool on);
    void clear_all_pfl();
    bool any_pfl() const noexcept;
    void store_scene(uint32_t slot0_3);
    bool recall_scene(uint32_t slot0_3);
    uint32_t active_scene() const noexcept { return active_scene_; }

    const ClMatrixPoint *find_route(uint32_t s, uint32_t d) const noexcept;
    uint32_t count_routes_between(uint32_t s0, uint32_t sn, uint32_t d0, uint32_t dn) const noexcept;
    const std::vector<ClMatrixPoint> &routes() const noexcept { return routes_; }
    const std::vector<std::string> &src_names() const noexcept { return src_names_; }
    const std::vector<std::string> &dst_names() const noexcept { return dst_names_; }
    void set_src_name(uint32_t ch, const std::string &n) { if (ch < src_names_.size()) { src_names_[ch] = n; rebuild_axes(); } }
    void set_dst_name(uint32_t ch, const std::string &n) { if (ch < dst_names_.size()) { dst_names_[ch] = n; rebuild_axes(); } }

    /* Layout, Render & Input */
    void layout(const Rect &bounds);
    void draw(Canvas &c, const ThemePalette &p);
    bool pointer_down(float x, float y, int click_count = 1, bool shift = false, bool right_btn = false);
    void pointer_move(float x, float y, bool dragging, bool shift = false);
    void pointer_up(float x, float y);
    void wheel(float x, float y, float dy, bool alt = false, bool ctrl = false);
    bool press(const std::string &id);
    void scroll_to_norm(float nx01, float ny01);

    const std::vector<Control> &controls() const noexcept { return controls_; }
    const Rect &minimap_rect() const noexcept { return minimap_rect_; }
    float scroll_x() const noexcept { return scroll_x_; }
    float scroll_y() const noexcept { return scroll_y_; }
    bool context_menu_open() const noexcept { return ctx_open_; }
    const std::string &status_formula() const noexcept { return status_formula_; }

    int verify_zero_overlaps() const;
    uint64_t state_fingerprint() const;

private:
    void populate_topology();
    void rebuild_axes();
    void rebuild_route_index();
    bool cell_at(float x, float y, int &r, int &col) const noexcept;
    void update_status(int r, int col);
    ClRouteScopeColor classify_route_scope(uint32_t s, uint32_t d) const noexcept;

    bool lan_mode_      = false;
    UiLang lang_        = UiLang::UA;
    bool active_only_   = false;
    bool stereo_pairs_  = false;
    bool loop_guard_    = true;
    ClMatrixDensity density_ = ClMatrixDensity::Standard;
    uint32_t active_scene_ = 0u;
    std::string src_filter_;
    std::string dst_filter_;

    Rect bounds_{ 0, 0, 1360.0f, 760.0f };
    Rect minimap_rect_{};
    Rect top_axis_rect_{};
    Rect left_axis_rect_{};
    Rect grid_rect_{};

    float scroll_x_ = 0.0f;
    float scroll_y_ = 0.0f;
    float target_scroll_x_ = 0.0f;
    float target_scroll_y_ = 0.0f;
    int   hover_r_  = -1;
    int   hover_c_  = -1;
    uint32_t sel_s_ = 0u;
    uint32_t sel_d_ = 0u;
    bool dragging_diag_    = false;
    bool drag_enable_      = true;
    int  drag_r0_          = -1;
    int  drag_c0_          = -1;
    bool dragging_minimap_ = false;
    bool ctx_open_         = false;
    bool show_toolbar_     = true;
    uint32_t action_cnt_   = 0u;
    float hover_px_        = -1.0f;
    float hover_py_        = -1.0f;
    float anim_phase_      = 0.0f;
    std::string status_formula_;

    struct PulseRing {
        int   r   = 0;
        int   c   = 0;
        float age = 0.0f; /* 0..1 over 0.36s */
    };
    std::vector<PulseRing> pulses_;
    std::vector<float>     meter_db_;
    bool                   demo_mode_ = false;

    std::vector<ClMatrixGroup> src_groups_;
    std::vector<ClMatrixGroup> dst_groups_;
    std::vector<std::string>   src_names_;
    std::vector<std::string>   dst_names_;
    std::vector<bool>          src_muted_;
    std::vector<bool>          src_pfl_;
    std::vector<ClMatrixPoint> routes_;
    std::array<std::vector<ClMatrixPoint>, 4u> scenes_{};

    /* O(1) flat open-addressed route lookup & precomputed counts (UI-thread rebuilt on mutation) */
    struct RouteHashSlot {
        uint64_t key = 0ull;
        uint32_t idx_plus1 = 0u;
    };
    std::vector<RouteHashSlot> route_hash_;
    uint32_t                   route_hash_mask_ = 0u;
    std::vector<uint32_t>      src_active_cnt_;
    std::vector<uint32_t>      dst_active_cnt_;
    std::vector<uint32_t>      group_pair_cnt_;
    std::vector<int32_t>       src_to_group_;
    std::vector<int32_t>       dst_to_group_;

    std::vector<ClMatrixAxisRow> rows_;
    std::vector<ClMatrixAxisRow> cols_;
    std::vector<Control>         controls_;
};

} /* namespace crosslink::ui */

#endif /* CROSSLINK_UI_MATRIX_CANVAS_HPP */
