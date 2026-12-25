/*
 * CrossLink Studio UI — platform-neutral core: control registry, layout of the four zones, input handling and drawing
 * through an abstract Canvas. The platform shells (macOS: Cocoa + CoreGraphics + CoreText, Windows: Win32 + Direct2D +
 * DirectWrite) only implement Canvas and forward mouse / keyboard / timer events. Every control has an action bound to
 * CrossLinkEngine; test_ui_all_controls_bound presses all of them through the same click path as a user.
 */
#ifndef CROSSLINK_UI_HPP
#define CROSSLINK_UI_HPP

#include "cl_engine.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace crosslink::ui {

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

struct Color {
    float r, g, b, a;
};

enum class Font : uint8_t { Small = 0, Normal = 1, Bold = 2, Big = 3, Mono = 4 };
enum class Align : uint8_t { Left = 0, Center = 1, Right = 2 };

/* Drawing backend (one per platform) */
class Canvas {
public:
    virtual ~Canvas() = default;
    virtual void fill(const Rect &r, Color c) = 0;
    virtual void stroke(const Rect &r, Color c, float width = 1.0f) = 0;
    virtual void line(float x0, float y0, float x1, float y1, Color c, float width = 1.0f) = 0;
    virtual void text(const Rect &r, const std::string &s, Font f, Color c, Align a = Align::Left) = 0;
    /* batched rectangles (meter bridge): one call per frame and colour group */
    virtual void fill_many(const Rect *rs, size_t n, Color c) {
        for (size_t i = 0; i < n; ++i) fill(rs[i], c);
    }
};

enum class Kind : uint8_t { Button, Toggle, Segment, Field, Cell, ListItem };

struct Control {
    std::string id;        /* stable identifier ("mode.tx", "codec.fec.raid6", "patch.cell.3.5", ...) */
    std::string label;
    Kind kind = Kind::Button;
    int zone = 0;          /* 1..4 */
    Rect rect;
    std::function<void()> action;          /* the binding to the engine */
    std::function<bool()> active;          /* highlighted state (segments / toggles), optional */
    std::function<bool()> enabled;         /* greyed out when false (still pressable: shows why), optional */
};

class StudioUi {
public:
    explicit StudioUi(Engine &e);

    /* layout for a window size (points); rebuilds the control list */
    void layout(float w, float h);
    /* draws the whole window */
    void draw(Canvas &c);
    /* 60 FPS tick: pulls engine status + meters (SeqLock snapshots) */
    void tick();

    /* input */
    bool click(float x, float y);                 /* true when a control was hit */
    void key_text(const std::string &utf8);       /* typed text into the focused field */
    void key_backspace();
    void key_enter();
    void key_escape();

    /* introspection (tests) */
    const std::vector<Control> &controls() const { return controls_; }
    bool press(const std::string &id);            /* clicks the centre of the control with this id */
    std::string focused_field() const { return focus_; }
    const std::string &toast() const { return toast_; }
    const EngineConfig &pending() const { return cfg_; }
    const EngineStatus &last_status() const { return st_; }
    /* everything a control can change (engine config / patch / epoch / UI view state): the bound-control test */
    std::string fingerprint() const;
    void clear_toast() { toast_.clear(); toast_ticks_ = 0; }

private:
    void build();
    void add(const std::string &id, const std::string &label, Kind k, int zone, Rect r, std::function<void()> act,
             std::function<bool()> active = nullptr, std::function<bool()> enabled = nullptr);
    void apply(); /* pushes cfg_ to the engine (live or restart) */
    void say(const std::string &s);
    void refresh_lists();

    void draw_zone_session(Canvas &c);
    void draw_zone_patch(Canvas &c);
    void draw_zone_codec(Canvas &c);
    void draw_zone_meters(Canvas &c);
    void draw_control(Canvas &c, const Control &k);

    Engine &e_;
    EngineConfig cfg_;
    EngineStatus st_{};
    MeterSnapshot meters_{};
    bool meters_tx_ = false;
    std::vector<Control> controls_;
    float w_ = 1440, h_ = 900;
    Rect z1_, z2_, z3_, z4_;
    /* patchbay view */
    uint32_t bank_ = 16u;
    uint32_t dst_page_ = 0u, src_page_ = 0u;
    bool patch_rx_ = false;
    /* meter view: 0 = 16x16, 1 = 8x32, 2 = bank strips */
    int meter_view_ = 0;
    /* text fields */
    std::string focus_;
    std::string peer_text_, name_text_;
    /* lists */
    std::vector<PeerInfo> peers_;
    std::vector<std::string> nics_;
    std::vector<std::string> presets_;
    std::vector<std::string> devices_;
    std::vector<std::string> midi_ins_;
    std::vector<std::string> midi_outs_;
    size_t device_idx_ = 0u;
    size_t midi_in_idx_ = 0u;
    size_t midi_out_idx_ = 0u;
    std::string toast_;
    int toast_ticks_ = 0;
    int list_ticks_ = 0;
    uint64_t frames_ = 0u;
};

} /* namespace crosslink::ui */
#endif
