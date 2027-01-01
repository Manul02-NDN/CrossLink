/*
 * CrossLink Studio UI — Windows shell: Win32 window, Direct2D (HwndRenderTarget) + DirectWrite (Canvas), per-monitor
 * DPI aware, 60 FPS redraw from a high-resolution timer thread posting WM_APP (the UI thread does all drawing).
 * Own code on Windows system libraries only (d2d1, dwrite, user32, shcore).
 * --snapshot <file.bmp> [seconds] [--mode rx|tx|duplex] [--port P] [--peer IP:PORT] [--ch N]: renders the window
 * into a WIC-free 32-bit BMP through an offscreen D2D DC render target (documentation / CI).
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <shellscalingapi.h>

#include "cl_ui.hpp"
#include "cl_fabric_agent.hpp"
#include <lanvid/fs_utf8.hpp>
#include <lanvid/native_dialogs.hpp>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace crosslink;
using namespace crosslink::ui;

namespace {

template <class T> void safe_release(T *&p) {
    if (p != nullptr) { p->Release(); p = nullptr; }
}

std::wstring widen(const std::string &s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string narrow(const wchar_t *w, int n) {
    const int m = WideCharToMultiByte(CP_UTF8, 0, w, n, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(m), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, n, s.data(), m, nullptr, nullptr);
    return s;
}

class D2dCanvas final : public Canvas {
public:
    ID2D1Factory *factory = nullptr;
    ID2D1RenderTarget *rt = nullptr;
    ID2D1SolidColorBrush *brush = nullptr;
    ID2D1StrokeStyle *round_stroke = nullptr;
    IDWriteTextFormat *fmt[5] = {};

    bool init_text(IDWriteFactory *dw, ID2D1Factory *d2d_fac = nullptr) {
        factory = d2d_fac;
        if (factory != nullptr && round_stroke == nullptr) {
            D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
            factory->CreateStrokeStyle(sp, nullptr, 0, &round_stroke);
        }
        const struct { const wchar_t *face; float size; DWRITE_FONT_WEIGHT w; } spec[5] = {
            { L"Segoe UI", 11.2f, DWRITE_FONT_WEIGHT_MEDIUM },  { L"Segoe UI", 12.2f, DWRITE_FONT_WEIGHT_NORMAL },
            { L"Segoe UI", 12.8f, DWRITE_FONT_WEIGHT_SEMI_BOLD }, { L"Segoe UI", 17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD },
            { L"Consolas", 11.2f, DWRITE_FONT_WEIGHT_NORMAL } };
        for (int i = 0; i < 5; ++i) {
            if (FAILED(dw->CreateTextFormat(spec[i].face, nullptr, spec[i].w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, spec[i].size, L"en-us", &fmt[i])))
                return false;
            fmt[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            fmt[i]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING tr{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            IDWriteInlineObject *ell = nullptr;
            if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(fmt[i], &ell))) {
                fmt[i]->SetTrimming(&tr, ell);
                ell->Release();
            }
        }
        return true;
    }
    void release_text() {
        for (auto &f : fmt) safe_release(f);
        safe_release(round_stroke);
    }

    static float snap(float v) noexcept { return std::floor(v + 0.5f); }
    void color(Color c) { brush->SetColor(D2D1::ColorF(c.r, c.g, c.b, c.a)); }
    void fill(const Rect &r, Color c) override {
        color(c);
        rt->FillRectangle(D2D1::RectF(snap(r.x), snap(r.y), snap(r.x + r.w), snap(r.y + r.h)), brush);
    }
    void fill_many(const Rect *rs, size_t n, Color c) override {
        if (n == 0) return;
        color(c); /* one brush colour per group: batched in the D2D command stream */
        for (size_t i = 0; i < n; ++i) rt->FillRectangle(D2D1::RectF(snap(rs[i].x), snap(rs[i].y), snap(rs[i].x + rs[i].w), snap(rs[i].y + rs[i].h)), brush);
    }
    void stroke(const Rect &r, Color c, float w) override {
        color(c);
        rt->DrawRectangle(D2D1::RectF(snap(r.x) + 0.5f, snap(r.y) + 0.5f, snap(r.x + r.w) - 0.5f, snap(r.y + r.h) - 0.5f), brush, w);
    }
    void fill_rounded(const Rect &r, float radius, Color c) override {
        color(c);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(snap(r.x), snap(r.y), snap(r.x + r.w), snap(r.y + r.h)), radius, radius), brush);
    }
    void stroke_rounded(const Rect &r, float radius, Color c, float w) override {
        color(c);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(snap(r.x) + 0.5f, snap(r.y) + 0.5f, snap(r.x + r.w) - 0.5f, snap(r.y + r.h) - 0.5f), radius, radius), brush, w);
    }
    void fill_gradient_v(const Rect &r, float radius, Color top, Color bot) override {
        if (r.w <= 0.0f || r.h <= 0.0f || rt == nullptr) return;
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, D2D1::ColorF(top.r, top.g, top.b, top.a) },
            { 1.0f, D2D1::ColorF(bot.r, bot.g, bot.b, bot.a) }
        };
        ID2D1GradientStopCollection *gsc = nullptr;
        ID2D1LinearGradientBrush *lgb = nullptr;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &gsc))) {
            if (SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(r.x, r.y), D2D1::Point2F(r.x, r.y + r.h)),
                    gsc, &lgb))) {
                const float rad = (radius < std::min(r.w, r.h) * 0.5f) ? radius : (std::min(r.w, r.h) * 0.5f);
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(snap(r.x), snap(r.y), snap(r.x + r.w), snap(r.y + r.h)), rad, rad), lgb);
                lgb->Release();
            }
            gsc->Release();
        }
    }
    void fill_shadow(const Rect &r, float radius, float blur_px, float offset_y, float alpha) override {
        if (r.w <= 0.0f || r.h <= 0.0f || alpha <= 0.0f || rt == nullptr) return;
        const int layers = 4;
        for (int i = layers; i >= 1; --i) {
            const float exp = blur_px * (static_cast<float>(i) / static_cast<float>(layers));
            const float a = alpha * (1.0f - static_cast<float>(i - 1) / static_cast<float>(layers + 1)) * 0.32f;
            color({ 0.0f, 0.0f, 0.0f, a });
            rt->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(r.x - exp, r.y - exp * 0.4f + offset_y, r.x + r.w + exp, r.y + r.h + exp + offset_y), radius + exp * 0.4f, radius + exp * 0.4f), brush);
        }
    }
    void fill_circle(float cx, float cy, float rad, Color c) override {
        if (rad <= 0.0f || c.a <= 0.0f || rt == nullptr) return;
        color(c);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), brush);
    }
    void stroke_circle(float cx, float cy, float rad, Color c, float w) override {
        if (rad <= 0.0f || c.a <= 0.0f || rt == nullptr) return;
        color(c);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), brush, w, round_stroke);
    }
    void draw_icon(Icon ic, const Rect &r, Color c) override {
        if (ic == Icon::None || rt == nullptr || c.a <= 0.0f) return;
        color(c);
        const float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
        const float s = std::min(r.w, r.h) * 0.36f;
        switch (ic) {
        case Icon::Headphones: {
            const float ar = s * 0.92f;
            if (factory) {
                ID2D1PathGeometry *pg = nullptr;
                if (SUCCEEDED(factory->CreatePathGeometry(&pg))) {
                    ID2D1GeometrySink *sk = nullptr;
                    if (SUCCEEDED(pg->Open(&sk))) {
                        sk->BeginFigure(D2D1::Point2F(cx - ar, cy + s * 0.15f), D2D1_FIGURE_BEGIN_HOLLOW);
                        sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + ar, cy + s * 0.15f), D2D1::SizeF(ar, ar * 0.95f),
                                                    0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                        sk->EndFigure(D2D1_FIGURE_END_OPEN);
                        sk->Close();
                        sk->Release();
                    }
                    rt->DrawGeometry(pg, brush, 1.5f, round_stroke);
                    pg->Release();
                }
            }
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - ar - 1.2f, cy + s * 0.05f, cx - ar + 2.6f, cy + s * 0.95f), 1.4f, 1.4f), brush);
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + ar - 2.6f, cy + s * 0.05f, cx + ar + 1.2f, cy + s * 0.95f), 1.4f, 1.4f), brush);
            break;
        }
        case Icon::Lock:
        case Icon::Unlock: {
            const float bw = s * 1.3f, bh = s * 0.95f;
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - bw * 0.5f, cy - 0.5f, cx + bw * 0.5f, cy + bh), 1.6f, 1.6f), brush, 1.3f);
            const float sh = s * 0.44f;
            rt->DrawLine(D2D1::Point2F(cx - sh, cy - 0.5f), D2D1::Point2F(cx - sh, cy - s * 0.65f), brush, 1.3f, round_stroke);
            rt->DrawLine(D2D1::Point2F(cx - sh, cy - s * 0.65f), D2D1::Point2F(cx + sh, cy - s * 0.65f), brush, 1.3f, round_stroke);
            if (ic == Icon::Lock) rt->DrawLine(D2D1::Point2F(cx + sh, cy - s * 0.65f), D2D1::Point2F(cx + sh, cy - 0.5f), brush, 1.3f, round_stroke);
            break;
        }
        case Icon::Grip:
            for (int row = -1; row <= 1; ++row)
                for (int col = 0; col < 2; ++col)
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 2.0f + col * 4.0f, cy + row * 3.5f), 1.1f, 1.1f), brush);
            break;
        case Icon::Detach: {
            const float d = s * 0.75f;
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - d, cy - d * 0.45f, cx + d * 0.45f, cy + d), 1.5f, 1.5f), brush, 1.25f);
            rt->DrawLine(D2D1::Point2F(cx - 0.5f, cy + 0.5f), D2D1::Point2F(cx + d, cy - d), brush, 1.35f, round_stroke);
            rt->DrawLine(D2D1::Point2F(cx + d * 0.25f, cy - d), D2D1::Point2F(cx + d, cy - d), brush, 1.35f, round_stroke);
            rt->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx + d, cy - d * 0.25f), brush, 1.35f, round_stroke);
            break;
        }
        case Icon::Mono:
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.72f, s * 0.72f), brush, 1.4f);
            break;
        case Icon::Stereo:
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx - s * 0.42f, cy), s * 0.62f, s * 0.62f), brush, 1.35f);
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx + s * 0.42f, cy), s * 0.62f, s * 0.62f), brush, 1.35f);
            break;
        default: break;
        }
    }
    void push_clip(const Rect &r) override {
        rt->PushAxisAlignedClip(D2D1::RectF(snap(r.x), snap(r.y), snap(r.x + r.w), snap(r.y + r.h)), D2D1_ANTIALIAS_MODE_ALIASED);
    }
    void pop_clip() override {
        rt->PopAxisAlignedClip();
    }
    void line(float x0, float y0, float x1, float y1, Color c, float w) override {
        color(c);
        rt->DrawLine(D2D1::Point2F(snap(x0) + 0.5f, snap(y0) + 0.5f), D2D1::Point2F(snap(x1) + 0.5f, snap(y1) + 0.5f), brush, w);
    }
    void text(const Rect &r, const std::string &s, Font f, Color c, Align a) override {
        if (s.empty()) return;
        IDWriteTextFormat *tf = fmt[static_cast<int>(f)];
        tf->SetTextAlignment(a == Align::Center ? DWRITE_TEXT_ALIGNMENT_CENTER : (a == Align::Right ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING));
        const std::wstring w = widen(s);
        color(c);
        rt->DrawText(w.c_str(), static_cast<UINT32>(w.size()), tf, D2D1::RectF(snap(r.x) + 3.0f, snap(r.y), snap(r.x + r.w) - 3.0f, snap(r.y + r.h)), brush,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    void text_angled(float x, float y, float angle_deg, const std::string &s, Font f, Color c) override {
        if (s.empty() || rt == nullptr) return;
        D2D1_MATRIX_3X2_F prev{};
        rt->GetTransform(&prev);
        rt->SetTransform(D2D1::Matrix3x2F::Rotation(angle_deg, D2D1::Point2F(x, y)) * prev);
        IDWriteTextFormat *tf = fmt[static_cast<int>(f)];
        tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        const std::wstring w = widen(s);
        color(c);
        rt->DrawText(w.c_str(), static_cast<UINT32>(w.size()), tf, D2D1::RectF(x, y - 14.0f, x + 130.0f, y + 4.0f), brush);
        rt->SetTransform(prev);
    }
};

struct App;

struct WindowState {
    App *app = nullptr;
    HWND hwnd = nullptr;
    ID2D1HwndRenderTarget *rt = nullptr;
    D2dCanvas canvas;
    std::unique_ptr<StudioUi> ui;
    float dpi = 96.0f;
    bool hovering_ctl = false;
    bool tracking_leave = false;
    bool is_main = false;
    std::string last_title;

    void sync_title() {
        if (is_main && ui && hwnd) {
            const std::string t = ui->window_title_utf8();
            if (t != last_title) {
                last_title = t;
                const std::wstring wt = lanvid::fs::utf8_to_wide(t);
                SetWindowTextW(hwnd, wt.c_str());
            }
        }
    }

    bool make_target(ID2D1Factory *d2d, IDWriteFactory *dw) {
        if (rt != nullptr) return true;
        RECT rc;
        GetClientRect(hwnd, &rc);
        const D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), dpi, dpi);
        if (FAILED(d2d->CreateHwndRenderTarget(p, D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(static_cast<UINT32>(rc.right), static_cast<UINT32>(rc.bottom))), &rt)))
            return false;
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        IDWriteRenderingParams *def_rp = nullptr, *crisp_rp = nullptr;
        if (dw && SUCCEEDED(dw->CreateRenderingParams(&def_rp))) {
            if (SUCCEEDED(dw->CreateCustomRenderingParams(def_rp->GetGamma(), def_rp->GetEnhancedContrast(), def_rp->GetClearTypeLevel(),
                                                          def_rp->GetPixelGeometry(), DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC, &crisp_rp))) {
                rt->SetTextRenderingParams(crisp_rp);
                crisp_rp->Release();
            }
            def_rp->Release();
        }
        if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &canvas.brush))) return false;
        canvas.rt = rt;
        return true;
    }
    void drop_target() {
        safe_release(canvas.brush);
        safe_release(rt);
        canvas.rt = nullptr;
    }
    void paint(ID2D1Factory *d2d, IDWriteFactory *dw) {
        if (!make_target(d2d, dw) || !ui) return;
        rt->BeginDraw();
        const float s = ui->ui_scale();
        rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s));
        ui->draw(canvas);
        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) drop_target();
    }
    void resize(UINT w, UINT h) {
        if (rt != nullptr) rt->Resize(D2D1::SizeU(w, h));
        if (ui) ui->layout(static_cast<float>(w) * 96.0f / dpi, static_cast<float>(h) * 96.0f / dpi);
    }
    float dip(int v) const { return static_cast<float>(v) * 96.0f / dpi; }
};

struct App {
    ID2D1Factory *d2d = nullptr;
    IDWriteFactory *dw = nullptr;
    std::unique_ptr<Engine> engine;
    WindowState main_win;
    std::vector<std::unique_ptr<WindowState>> detached;
    std::atomic<bool> quit{ false };
    std::atomic<bool> tick_in_flight{ false };
    std::thread ticker;
    HINSTANCE hinst = nullptr;
    const wchar_t *wnd_class = L"CrossLinkStudioV2";

    void apply_dark_titlebar(HWND h) const {
        if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {
            using SetAttr = HRESULT(WINAPI *)(HWND, DWORD, LPCVOID, DWORD);
            if (auto f = reinterpret_cast<SetAttr>(reinterpret_cast<void *>(GetProcAddress(dwm, "DwmSetWindowAttribute")))) {
                const BOOL on = TRUE;
                f(h, 20, &on, sizeof(on));
            }
        }
    }

    void spawn_detached_window(StudioTab tab);
};
App *g_app = nullptr;

bool detect_windows_light_theme() {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val != 0;
    }
    return false;
}

struct MonitorPick {
    HMONITOR primary = nullptr;
    RECT target{};
    bool found_secondary = false;
};

BOOL CALLBACK enum_monitors_proc(HMONITOR mon, HDC, LPRECT rc, LPARAM lp) {
    auto *mp = reinterpret_cast<MonitorPick *>(lp);
    if (mp && mon != mp->primary && !mp->found_secondary && rc) {
        mp->target = *rc;
        mp->found_secondary = true;
        return FALSE;
    }
    return TRUE;
}

void App::spawn_detached_window(StudioTab tab) {
    auto ws = std::make_unique<WindowState>();
    ws->app = this;
    ws->is_main = false;
    if (!ws->canvas.init_text(dw, d2d)) return;
    ws->ui = std::make_unique<StudioUi>(*engine);
    ws->ui->set_system_light(detect_windows_light_theme());
    ws->ui->set_tab(tab);
    ws->ui->set_detach_handler([this](StudioTab t) { this->spawn_detached_window(t); });
    WindowState *raw_ws = ws.get();
    ws->ui->set_open_file_picker([raw_ws](const char *t, const char *fl, const char *fp, const char *id) {
        return lanvid::fs::native_open_file_dialog(raw_ws->hwnd, t ? t : "", id ? id : "", { { fl ? fl : "All Files", fp ? fp : "*.*" } });
    });
    ws->ui->set_save_file_picker([raw_ws](const char *t, const char *dn, const char *fl, const char *fp, const char *de, const char *id) {
        return lanvid::fs::native_save_file_dialog(raw_ws->hwnd, t ? t : "", id ? id : "", dn ? dn : "", { { fl ? fl : "All Files", fp ? fp : "*.*" } }, de ? de : "");
    });
    ws->ui->set_explorer_opener([raw_ws](const std::string &dir) {
        const std::wstring wdir = lanvid::fs::utf8_to_wide(dir);
        ShellExecuteW(raw_ws->hwnd, L"open", wdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });

    const UINT sys_dpi = GetDpiForSystem();
    ws->dpi = static_cast<float>(sys_dpi);
    int w = MulDiv(1180, static_cast<int>(sys_dpi), 96);
    int h = MulDiv(760, static_cast<int>(sys_dpi), 96);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;

    MonitorPick mp{};
    mp.primary = MonitorFromWindow(main_win.hwnd, MONITOR_DEFAULTTOPRIMARY);
    EnumDisplayMonitors(nullptr, nullptr, enum_monitors_proc, reinterpret_cast<LPARAM>(&mp));
    if (mp.found_secondary) {
        const int mw = mp.target.right - mp.target.left;
        const int mh = mp.target.bottom - mp.target.top;
        x = mp.target.left + (mw > w ? (mw - w) / 2 : 24);
        y = mp.target.top + (mh > h ? (mh - h) / 2 : 24);
    } else if (main_win.hwnd != nullptr) {
        RECT mr{};
        GetWindowRect(main_win.hwnd, &mr);
        const int off = static_cast<int>(detached.size() + 1) * 36;
        x = mr.left + off;
        y = mr.top + off;
    }

    const wchar_t *tab_title = L"CrossLink Studio — Detached Window";
    if (tab == StudioTab::SimpleAir) tab_title = L"CrossLink Studio — Simple On-Air (Detached)";
    else if (tab == StudioTab::Routing) tab_title = L"CrossLink Studio — Channel Matrix Pro (Detached)";
    else if (tab == StudioTab::Devices) tab_title = L"CrossLink Studio — Audio Devices (Detached)";
    else if (tab == StudioTab::Server) tab_title = L"CrossLink Studio — Server & Cluster (Detached)";
    else if (tab == StudioTab::Transport) tab_title = L"CrossLink Studio — Link & Transport (Detached)";

    ws->hwnd = CreateWindowExW(0, wnd_class, tab_title, WS_OVERLAPPEDWINDOW, x, y, w, h,
                               nullptr, nullptr, hinst, ws.get());
    if (ws->hwnd) DragAcceptFiles(ws->hwnd, TRUE);
    if (ws->hwnd == nullptr) {
        ws->canvas.release_text();
        return;
    }
    ws->dpi = static_cast<float>(GetDpiForWindow(ws->hwnd));
    apply_dark_titlebar(ws->hwnd);
    ShowWindow(ws->hwnd, SW_SHOWDEFAULT);
    RECT rc{};
    GetClientRect(ws->hwnd, &rc);
    ws->resize(static_cast<UINT>(rc.right), static_cast<UINT>(rc.bottom));
    detached.push_back(std::move(ws));
}

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_NCCREATE) {
        const auto *cs = reinterpret_cast<const CREATESTRUCTW *>(lp);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(h, m, wp, lp);
    }
    auto *ws = reinterpret_cast<WindowState *>(GetWindowLongPtrW(h, GWLP_USERDATA));
    App *a = ws ? ws->app : g_app;
    switch (m) {
    case WM_APP:
        if (ws != nullptr && ws->ui) {
            ws->ui->tick();
            ws->sync_title();
            InvalidateRect(h, nullptr, FALSE);
        }
        if (ws != nullptr && ws->is_main && a != nullptr) {
            for (auto &dw_win : a->detached) {
                if (dw_win && dw_win->hwnd && dw_win->ui) {
                    dw_win->ui->tick();
                    InvalidateRect(dw_win->hwnd, nullptr, FALSE);
                }
            }
            a->tick_in_flight.store(false, std::memory_order_release);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        if (ws != nullptr && a != nullptr && ws->ui) ws->paint(a->d2d, a->dw);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (ws != nullptr && ws->ui) ws->resize(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_DPICHANGED: {
        if (ws != nullptr) {
            ws->dpi = static_cast<float>(HIWORD(wp));
            ws->drop_target();
            const RECT *r = reinterpret_cast<const RECT *>(lp);
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (ws != nullptr && ws->ui) {
            ws->ui->set_system_light(detect_windows_light_theme());
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_GETMINMAXINFO: {
        auto *mm = reinterpret_cast<MINMAXINFO *>(lp);
        const float s = ws != nullptr ? ws->dpi / 96.0f : 1.0f;
        mm->ptMinTrackSize.x = static_cast<LONG>((ws && !ws->is_main ? 860 : 1120) * s);
        mm->ptMinTrackSize.y = static_cast<LONG>((ws && !ws->is_main ? 580 : 720) * s);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (ws != nullptr && ws->ui) {
            if (!ws->tracking_leave) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 };
                TrackMouseEvent(&tme);
                ws->tracking_leave = true;
            }
            const float sc = ws->ui->ui_scale();
            ws->hovering_ctl = ws->ui->pointer_move(ws->dip(GET_X_LPARAM(lp)) / sc, ws->dip(GET_Y_LPARAM(lp)) / sc);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSELEAVE:
        if (ws != nullptr && ws->ui) {
            ws->tracking_leave = false;
            ws->hovering_ctl = false;
            ws->ui->pointer_leave();
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_SETCURSOR:
        if (ws != nullptr && ws->ui && LOWORD(lp) == HTCLIENT) {
            LPCSTR cid = IDC_ARROW;
            if (ws->ui->cursor_shape() == CursorShape::SizeWE) cid = IDC_SIZEWE;
            else if (ws->ui->cursor_shape() == CursorShape::Hand || ws->hovering_ctl) cid = IDC_HAND;
            SetCursor(LoadCursorA(nullptr, cid));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN:
        if (ws != nullptr && ws->ui) {
            const float sc = ws->ui->ui_scale();
            const float lx = ws->dip(GET_X_LPARAM(lp)) / sc, ly = ws->dip(GET_Y_LPARAM(lp)) / sc;
            ws->ui->pointer_down(lx, ly);
            ws->ui->click(lx, ly);
            InvalidateRect(h, nullptr, FALSE);
        }
        SetFocus(h);
        return 0;
    case WM_LBUTTONUP:
        if (ws != nullptr && ws->ui) {
            const float sc = ws->ui->ui_scale();
            ws->ui->pointer_up(ws->dip(GET_X_LPARAM(lp)) / sc, ws->dip(GET_Y_LPARAM(lp)) / sc);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_RBUTTONDOWN:
        if (ws != nullptr && ws->ui) {
            const float sc = ws->ui->ui_scale();
            ws->ui->right_click(ws->dip(GET_X_LPARAM(lp)) / sc, ws->dip(GET_Y_LPARAM(lp)) / sc);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (ws != nullptr && ws->ui) {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(h, &pt);
            const float sc = ws->ui->ui_scale();
            const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / static_cast<float>(WHEEL_DELTA);
            ws->ui->scroll_wheel(ws->dip(pt.x) / sc, ws->dip(pt.y) / sc, delta);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_DROPFILES: {
        HDROP hd = reinterpret_cast<HDROP>(wp);
        if (ws != nullptr && ws->ui && hd != nullptr) {
            const UINT n = DragQueryFileW(hd, 0xFFFFFFFFu, nullptr, 0u);
            std::vector<std::string> paths;
            paths.reserve(n);
            for (UINT i = 0u; i < n; ++i) {
                const UINT len = DragQueryFileW(hd, i, nullptr, 0u);
                if (len > 0u) {
                    std::wstring wbuf(len + 1u, L'\0');
                    DragQueryFileW(hd, i, wbuf.data(), len + 1u);
                    wbuf.resize(len);
                    paths.push_back(lanvid::fs::wide_to_utf8(wbuf));
                }
            }
            DragFinish(hd);
            ws->ui->handle_dropped_files(paths);
            ws->sync_title();
            InvalidateRect(h, nullptr, FALSE);
        } else if (hd != nullptr) {
            DragFinish(hd);
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (ws != nullptr && ws->ui && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (wp == 'N' || wp == 'O' || wp == 'S') {
                if (ws->ui->key_shortcut(static_cast<char>(wp), true, shift)) {
                    ws->sync_title();
                    InvalidateRect(h, nullptr, FALSE);
                    return 0;
                }
            }
        }
        break;
    case WM_CHAR:
        if (ws != nullptr && ws->ui) {
            const wchar_t ch = static_cast<wchar_t>(wp);
            if (ch == L'\b') ws->ui->key_backspace();
            else if (ch == L'\r') ws->ui->key_enter();
            else if (ch == 27) ws->ui->key_escape();
            else if (ch >= 32) ws->ui->key_text(narrow(&ch, 1));
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_DESTROY:
        if (ws != nullptr && ws->is_main) {
            if (a != nullptr) {
                auto subs = std::move(a->detached);
                a->detached.clear();
                for (auto &dw_win : subs) {
                    if (dw_win && dw_win->hwnd) {
                        HWND sh = dw_win->hwnd;
                        dw_win->hwnd = nullptr;
                        DestroyWindow(sh);
                    }
                    if (dw_win) {
                        dw_win->drop_target();
                        dw_win->canvas.release_text();
                    }
                }
            }
            PostQuitMessage(0);
        } else if (ws != nullptr && a != nullptr) {
            ws->drop_target();
            ws->canvas.release_text();
            ws->hwnd = nullptr;
            for (auto it = a->detached.begin(); it != a->detached.end(); ++it) {
                if (it->get() == ws) {
                    a->detached.erase(it);
                    break;
                }
            }
        }
        return 0;
    default: break;
    }
    return DefWindowProcW(h, m, wp, lp);
}

/* 32-bit top-down BMP writer for --snapshot (no WIC / GDI+ dependency) */
bool write_bmp(const char *path, const void *bgra, int w, int h) {
    FILE *f = lanvid::fs::wfopen_utf8(path, "wb");
    if (f == nullptr) return false;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = -h;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    const DWORD img = static_cast<DWORD>(w) * static_cast<DWORD>(h) * 4u;
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + img;
    std::fwrite(&fh, sizeof(fh), 1, f);
    std::fwrite(&ih, sizeof(ih), 1, f);
    std::fwrite(bgra, 1, img, f);
    std::fclose(f);
    return true;
}

int snapshot(const char *path, double seconds, int argc, char **argv) {
    Engine e;
    EngineConfig c = e.config();
    for (int i = 0; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--peer") == 0) { std::string s = argv[i + 1]; const size_t k = s.find(':'); c.peer_ip = s.substr(0, k); if (k != std::string::npos) c.peer_port = static_cast<uint16_t>(std::atoi(s.c_str() + k + 1)); }
        if (std::strcmp(argv[i], "--mode") == 0) c.mode = std::strcmp(argv[i + 1], "rx") == 0 ? Mode::RX : (std::strcmp(argv[i + 1], "duplex") == 0 ? Mode::Duplex : Mode::TX);
        if (std::strcmp(argv[i], "--port") == 0) c.listen_port = static_cast<uint16_t>(std::atoi(argv[i + 1]));
        if (std::strcmp(argv[i], "--ch") == 0) c.channels = static_cast<uint16_t>(std::atoi(argv[i + 1]));
        if (std::strcmp(argv[i], "--sink") == 0 && std::strcmp(argv[i + 1], "none") == 0) c.sink = AudioSink::None;
    }
    if (seconds > 0.0) e.start(c); else e.set_config(c);
    StudioUi ui(e);
    ui.layout(1440, 900);
    for (int i = 0; i < static_cast<int>(seconds * 60.0); ++i) { ui.tick(); Sleep(16); }
    ui.tick();
    const int W = 1440, H = 900;
    ID2D1Factory *d2d = nullptr;
    IDWriteFactory *dw = nullptr;
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(&dw));
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    SelectObject(mem, bmp);
    ID2D1DCRenderTarget *rt = nullptr;
    const D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                                         D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    bool ok = SUCCEEDED(d2d->CreateDCRenderTarget(&p, &rt));
    D2dCanvas cv;
    if (ok) {
        RECT rc{ 0, 0, W, H };
        rt->BindDC(mem, &rc);
        rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &cv.brush);
        cv.rt = rt;
        ok = cv.init_text(dw, d2d);
        rt->BeginDraw();
        ui.draw(cv);
        ok = ok && SUCCEEDED(rt->EndDraw());
        GdiFlush();
        ok = ok && write_bmp(path, bits, W, H);
    }
    const EngineStatus st = e.status();
    std::printf("SNAPSHOT %s state=\"%s\" written=%d\n", path, state_name(st.state), ok ? 1 : 0);
    cv.release_text();
    safe_release(cv.brush);
    safe_release(rt);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    safe_release(dw);
    safe_release(d2d);
    e.stop();
    return ok ? 0 : 1;
}

} /* namespace */

int main(int argc, char **argv) {
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using SetDpiCtx = BOOL(WINAPI *)(DPI_AWARENESS_CONTEXT);
        if (auto fn = reinterpret_cast<SetDpiCtx>(reinterpret_cast<void *>(GetProcAddress(u32, "SetProcessDpiAwarenessContext")))) {
            fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        } else {
            SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE);
        }
    } else {
        SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE);
    }
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--snapshot") == 0) return snapshot(argv[i + 1], i + 2 < argc ? std::atof(argv[i + 2]) : 0.0, argc, argv);

    App app;
    g_app = &app;
    app.hinst = GetModuleHandleW(nullptr);
    app.main_win.app = &app;
    app.main_win.is_main = true;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &app.d2d))) return 1;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(&app.dw)))) return 1;
    if (!app.main_win.canvas.init_text(app.dw, app.d2d)) return 1;
    app.engine = std::make_unique<Engine>();
    app.engine->start_passive_discovery();
    FabricDiscoveryAgent fabric_agent;
    fabric_agent.start();
    app.main_win.ui = std::make_unique<StudioUi>(*app.engine);
    app.main_win.ui->set_system_light(detect_windows_light_theme());
    app.main_win.ui->set_detach_handler([&app](StudioTab tab) { app.spawn_detached_window(tab); });
    app.main_win.ui->set_open_file_picker([&app](const char *t, const char *fl, const char *fp, const char *id) {
        return lanvid::fs::native_open_file_dialog(app.main_win.hwnd, t ? t : "", id ? id : "", { { fl ? fl : "All Files", fp ? fp : "*.*" } });
    });
    app.main_win.ui->set_save_file_picker([&app](const char *t, const char *dn, const char *fl, const char *fp, const char *de, const char *id) {
        return lanvid::fs::native_save_file_dialog(app.main_win.hwnd, t ? t : "", id ? id : "", dn ? dn : "", { { fl ? fl : "All Files", fp ? fp : "*.*" } }, de ? de : "");
    });
    app.main_win.ui->set_explorer_opener([&app](const std::string &dir) {
        const std::wstring wdir = lanvid::fs::utf8_to_wide(dir);
        ShellExecuteW(app.main_win.hwnd, L"open", wdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = app.hinst;
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    wc.lpszClassName = app.wnd_class;
    HICON h_icon_big = static_cast<HICON>(LoadImageW(app.hinst, MAKEINTRESOURCEW(101), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON h_icon_sm  = static_cast<HICON>(LoadImageW(app.hinst, MAKEINTRESOURCEW(101), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hIcon   = h_icon_big ? h_icon_big : LoadIconA(nullptr, IDI_APPLICATION);
    wc.hIconSm = h_icon_sm  ? h_icon_sm  : wc.hIcon;
    RegisterClassExW(&wc);
    const UINT sys_dpi = GetDpiForSystem();
    app.main_win.dpi = static_cast<float>(sys_dpi);
    const int w = MulDiv(1440, static_cast<int>(sys_dpi), 96), h = MulDiv(900, static_cast<int>(sys_dpi), 96);
    app.main_win.hwnd = CreateWindowExW(0, wc.lpszClassName, L"CrossLink Studio — ULAC-256 Edition", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, w, h,
                                        nullptr, nullptr, wc.hInstance, &app.main_win);
    if (app.main_win.hwnd == nullptr) return 1;
    if (h_icon_big) SendMessageW(app.main_win.hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(h_icon_big));
    if (h_icon_sm)  SendMessageW(app.main_win.hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(h_icon_sm));
    DragAcceptFiles(app.main_win.hwnd, TRUE);
    app.main_win.sync_title();
    app.main_win.dpi = static_cast<float>(GetDpiForWindow(app.main_win.hwnd));
    app.apply_dark_titlebar(app.main_win.hwnd);
    ShowWindow(app.main_win.hwnd, SW_SHOWDEFAULT);
    RECT rc;
    GetClientRect(app.main_win.hwnd, &rc);
    app.main_win.resize(static_cast<UINT>(rc.right), static_cast<UINT>(rc.bottom));
    HWND hw = app.main_win.hwnd;
    app.ticker = std::thread([&app, hw] {
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        LARGE_INTEGER due;
        due.QuadPart = -166667; /* 16.67 ms */
        while (!app.quit.load(std::memory_order_acquire)) {
            if (t != nullptr && SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(t, 100);
            else Sleep(16);
            /* Atomic single-flight coalescing: prevents WM_APP queue backlog from ever starving WM_PAINT (AppHangB1)! */
            if (!app.tick_in_flight.exchange(true, std::memory_order_acq_rel)) {
                if (!PostMessageW(hw, WM_APP, 0, 0)) {
                    app.tick_in_flight.store(false, std::memory_order_release);
                }
            }
        }
        if (t != nullptr) CloseHandle(t);
    });
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    app.quit.store(true);
    app.ticker.join();
    fabric_agent.stop();
    app.engine->stop();
    app.main_win.drop_target();
    app.main_win.canvas.release_text();
    safe_release(app.dw);
    safe_release(app.d2d);
    return 0;
}
