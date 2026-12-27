/*
 * CrossLink Studio UI — macOS shell: Cocoa window + NSView, drawing with CoreGraphics and CoreText (Canvas), 60 FPS
 * redraw from a CVDisplayLink-free NSTimer on the main run loop (common modes, so it also runs while a menu is open).
 * Own code on Apple system frameworks only.
 */
#import <Cocoa/Cocoa.h>
#import <CoreText/CoreText.h>

#include "cl_ui.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unistd.h>

using namespace crosslink;
using namespace crosslink::ui;

namespace {
using URect = crosslink::ui::Rect; /* MacTypes.h also declares a QuickDraw Rect */

class CgCanvas final : public Canvas {
public:
    CGContextRef cg = nullptr;
    CGFloat height = 0; /* the view is flipped: y grows downwards like the UI model */

    CgCanvas() {
        fonts_[0] = CTFontCreateWithName(CFSTR("SF Pro Text"), 11.0, nullptr);
        fonts_[1] = CTFontCreateWithName(CFSTR("SF Pro Text"), 12.5, nullptr);
        fonts_[2] = CTFontCreateWithName(CFSTR("SF Pro Text Semibold"), 12.5, nullptr);
        fonts_[3] = CTFontCreateWithName(CFSTR("SF Pro Display Semibold"), 17.0, nullptr);
        fonts_[4] = CTFontCreateWithName(CFSTR("SF Mono"), 11.5, nullptr);
    }
    ~CgCanvas() override {
        for (auto f : fonts_) if (f != nullptr) CFRelease(f);
    }
    void fill(const URect &r, Color c) override {
        CGContextSetRGBFillColor(cg, c.r, c.g, c.b, c.a);
        CGContextFillRect(cg, CGRectMake(r.x, r.y, r.w, r.h));
    }
    void fill_many(const URect *rs, size_t n, Color c) override {
        if (n == 0) return;
        CGContextSetRGBFillColor(cg, c.r, c.g, c.b, c.a);
        static_assert(sizeof(CGRect) == 4 * sizeof(CGFloat), "CGRect layout");
        buf_.resize(n);
        for (size_t i = 0; i < n; ++i) buf_[i] = CGRectMake(rs[i].x, rs[i].y, rs[i].w, rs[i].h);
        CGContextFillRects(cg, buf_.data(), n); /* one batched call per colour group */
    }
    void stroke(const URect &r, Color c, float w) override {
        CGContextSetRGBStrokeColor(cg, c.r, c.g, c.b, c.a);
        CGContextStrokeRectWithWidth(cg, CGRectMake(r.x + 0.5, r.y + 0.5, r.w - 1, r.h - 1), w);
    }
    void fill_rounded(const URect &r, float radius, Color c) override {
        CGPathRef p = CGPathCreateWithRoundedRect(CGRectMake(r.x, r.y, r.w, r.h), radius, radius, nullptr);
        CGContextSetRGBFillColor(cg, c.r, c.g, c.b, c.a);
        CGContextAddPath(cg, p);
        CGContextFillPath(cg);
        CGPathRelease(p);
    }
    void stroke_rounded(const URect &r, float radius, Color c, float w) override {
        CGPathRef p = CGPathCreateWithRoundedRect(CGRectMake(r.x + 0.5, r.y + 0.5, r.w - 1, r.h - 1), radius, radius, nullptr);
        CGContextSetRGBStrokeColor(cg, c.r, c.g, c.b, c.a);
        CGContextSetLineWidth(cg, w);
        CGContextAddPath(cg, p);
        CGContextStrokePath(cg);
        CGPathRelease(p);
    }
    void push_clip(const URect &r) override {
        CGContextSaveGState(cg);
        CGContextClipToRect(cg, CGRectMake(r.x, r.y, r.w, r.h));
    }
    void pop_clip() override {
        CGContextRestoreGState(cg);
    }
    void line(float x0, float y0, float x1, float y1, Color c, float w) override {
        CGContextSetRGBStrokeColor(cg, c.r, c.g, c.b, c.a);
        CGContextSetLineWidth(cg, w);
        CGContextBeginPath(cg);
        CGContextMoveToPoint(cg, x0, y0);
        CGContextAddLineToPoint(cg, x1, y1);
        CGContextStrokePath(cg);
    }
    void text(const URect &r, const std::string &s, Font f, Color c, Align a) override {
        if (s.empty()) return;
        CFStringRef str = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8 *>(s.data()), static_cast<CFIndex>(s.size()), kCFStringEncodingUTF8, false);
        if (str == nullptr) return;
        CGColorRef col = CGColorCreateSRGB(c.r, c.g, c.b, c.a);
        const void *keys[] = { kCTFontAttributeName, kCTForegroundColorAttributeName };
        const void *vals[] = { fonts_[static_cast<int>(f)], col };
        CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFAttributedStringRef as = CFAttributedStringCreate(nullptr, str, attrs);
        CTLineRef line = CTLineCreateWithAttributedString(as);
        CGFloat asc = 0, desc = 0, lead = 0;
        double w = CTLineGetTypographicBounds(line, &asc, &desc, &lead);
        CTLineRef draw = line;
        CTLineRef trunc = nullptr;
        if (w > r.w - 4 && r.w > 8) {
            CFAttributedStringRef ell = CFAttributedStringCreate(nullptr, CFSTR("…"), attrs);
            CTLineRef el = CTLineCreateWithAttributedString(ell);
            trunc = CTLineCreateTruncatedLine(line, r.w - 4, kCTLineTruncationEnd, el);
            CFRelease(el);
            CFRelease(ell);
            if (trunc != nullptr) { draw = trunc; w = CTLineGetTypographicBounds(trunc, nullptr, nullptr, nullptr); }
        }
        CGFloat x = r.x + 2;
        if (a == Align::Center) x = r.x + (r.w - w) * 0.5;
        if (a == Align::Right) x = r.x + r.w - w - 2;
        const CGFloat baseline = r.y + (r.h + asc - desc) * 0.5;
        CGContextSaveGState(cg);
        CGContextSetTextMatrix(cg, CGAffineTransformMakeScale(1.0, -1.0)); /* flipped view */
        CGContextSetTextPosition(cg, x, baseline);
        CTLineDraw(draw, cg);
        CGContextRestoreGState(cg);
        if (trunc != nullptr) CFRelease(trunc);
        CFRelease(line);
        CFRelease(as);
        CFRelease(attrs);
        CGColorRelease(col);
        CFRelease(str);
    }
    void text_angled(float x, float y, float angle_deg, const std::string &s, Font f, Color c) override {
        if (s.empty() || cg == nullptr) return;
        CFStringRef str = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8 *>(s.data()), static_cast<CFIndex>(s.size()), kCFStringEncodingUTF8, false);
        if (str == nullptr) return;
        CGColorRef col = CGColorCreateSRGB(c.r, c.g, c.b, c.a);
        const void *keys[] = { kCTFontAttributeName, kCTForegroundColorAttributeName };
        const void *vals[] = { fonts_[static_cast<int>(f)], col };
        CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFAttributedStringRef as = CFAttributedStringCreate(nullptr, str, attrs);
        CTLineRef line = CTLineCreateWithAttributedString(as);
        CGContextSaveGState(cg);
        CGContextTranslateCTM(cg, static_cast<CGFloat>(x), static_cast<CGFloat>(y));
        CGContextRotateCTM(cg, static_cast<CGFloat>(angle_deg) * static_cast<CGFloat>(3.14159265358979323846 / 180.0));
        CGContextSetTextMatrix(cg, CGAffineTransformMakeScale(1.0, -1.0));
        CGContextSetTextPosition(cg, 0.0, 0.0);
        CTLineDraw(line, cg);
        CGContextRestoreGState(cg);
        CFRelease(line);
        CFRelease(as);
        CFRelease(attrs);
        CGColorRelease(col);
        CFRelease(str);
    }

private:
    CTFontRef fonts_[5] = {};
    std::vector<CGRect> buf_;
};

} /* namespace */

@interface ClView : NSView
@end

@implementation ClView {
    std::unique_ptr<Engine> _engine;
    std::unique_ptr<StudioUi> _ui;
    std::unique_ptr<CgCanvas> _canvas;
    NSTimer *_timer;
}

- (instancetype)initWithFrame:(NSRect)r {
    if ((self = [super initWithFrame:r])) {
        _engine = std::make_unique<Engine>();
        _ui = std::make_unique<StudioUi>(*_engine);
        _canvas = std::make_unique<CgCanvas>();
        [self syncSystemAppearance];
        _ui->layout(static_cast<float>(r.size.width), static_cast<float>(r.size.height));
        __weak ClView *weakSelf = self;
        _timer = [NSTimer timerWithTimeInterval:1.0 / 60.0 repeats:YES block:^(NSTimer *) {
            ClView *s = weakSelf;
            if (s == nil) return;
            [s tick];
        }];
        [[NSRunLoop mainRunLoop] addTimer:_timer forMode:NSRunLoopCommonModes];
    }
    return self;
}
- (void)tick {
    _ui->tick();
    [self setNeedsDisplay:YES];
}
- (void)shutdown {
    [_timer invalidate];
    _engine->stop();
}
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)isOpaque { return YES; }
- (void)setFrameSize:(NSSize)s {
    [super setFrameSize:s];
    _ui->layout(static_cast<float>(s.width), static_cast<float>(s.height));
}
- (void)syncSystemAppearance {
    if (!_ui) return;
    NSAppearanceName best = [NSApp.effectiveAppearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
    _ui->set_system_light([best isEqualToString:NSAppearanceNameAqua]);
}
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self syncSystemAppearance];
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    _canvas->cg = [[NSGraphicsContext currentContext] CGContext];
    _canvas->height = self.bounds.size.height;
    const CGFloat s = static_cast<CGFloat>(_ui->ui_scale());
    CGContextSaveGState(_canvas->cg);
    CGContextScaleCTM(_canvas->cg, s, s);
    _ui->draw(*_canvas);
    CGContextRestoreGState(_canvas->cg);
}
- (void)mouseDown:(NSEvent *)ev {
    const NSPoint p = [self convertPoint:ev.locationInWindow fromView:nil];
    const float s = _ui->ui_scale();
    _ui->click(static_cast<float>(p.x) / s, static_cast<float>(p.y) / s);
    [self.window makeFirstResponder:self];
    [self setNeedsDisplay:YES];
}
- (void)rightMouseDown:(NSEvent *)ev {
    const NSPoint p = [self convertPoint:ev.locationInWindow fromView:nil];
    const float s = _ui->ui_scale();
    _ui->right_click(static_cast<float>(p.x) / s, static_cast<float>(p.y) / s);
    [self setNeedsDisplay:YES];
}
- (void)scrollWheel:(NSEvent *)ev {
    const NSPoint p = [self convertPoint:ev.locationInWindow fromView:nil];
    const float s = _ui->ui_scale();
    _ui->scroll_wheel(static_cast<float>(p.x) / s, static_cast<float>(p.y) / s, static_cast<float>(ev.scrollingDeltaY));
    [self setNeedsDisplay:YES];
}
- (void)keyDown:(NSEvent *)ev {
    const unsigned short code = ev.keyCode;
    if (code == 51) _ui->key_backspace();          /* delete */
    else if (code == 36 || code == 76) _ui->key_enter(); /* return / enter */
    else if (code == 53) _ui->key_escape();        /* esc */
    else if (ev.characters.length > 0) _ui->key_text(ev.characters.UTF8String);
    [self setNeedsDisplay:YES];
}
@end

@interface ClAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(strong) NSWindow *window;
@property(strong) ClView *view;
@end

@implementation ClAppDelegate
- (void)applicationDidFinishLaunching:(NSNotification *)n {
    (void)n;
    const NSRect frame = NSMakeRect(0, 0, 1440, 900);
    self.window = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable |
                                                        NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"CrossLink Studio — ULAC-256 Edition";
    self.window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    self.window.contentMinSize = NSMakeSize(1200, 760);
    self.window.delegate = self;
    self.view = [[ClView alloc] initWithFrame:frame];
    self.window.contentView = self.view;
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { (void)a; return YES; }
- (void)applicationWillTerminate:(NSNotification *)n { (void)n; [self.view shutdown]; }
@end

/* --snapshot <file.png> [seconds]: renders the window offscreen (CGBitmapContext, 2x) after running the engine
 * with the current defaults for the given time, writes a PNG and exits (documentation / CI, no window server needed) */
static int snapshot(const char *path, double seconds, int argc, const char **argv) {
    Engine e;
    EngineConfig c = e.config();
    for (int i = 0; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--peer") == 0) { std::string s = argv[i + 1]; const size_t k = s.find(':'); c.peer_ip = s.substr(0, k); if (k != std::string::npos) c.peer_port = static_cast<uint16_t>(std::atoi(s.c_str() + k + 1)); }
        if (std::strcmp(argv[i], "--mode") == 0) c.mode = std::strcmp(argv[i + 1], "rx") == 0 ? Mode::RX : (std::strcmp(argv[i + 1], "duplex") == 0 ? Mode::Duplex : Mode::TX);
        if (std::strcmp(argv[i], "--port") == 0) c.listen_port = static_cast<uint16_t>(std::atoi(argv[i + 1]));
        if (std::strcmp(argv[i], "--ch") == 0) c.channels = static_cast<uint16_t>(std::atoi(argv[i + 1]));
        if (std::strcmp(argv[i], "--source") == 0 && std::strcmp(argv[i + 1], "test") == 0) c.source = AudioSource::TestGenerator;
        if (std::strcmp(argv[i], "--sink") == 0 && std::strcmp(argv[i + 1], "none") == 0) c.sink = AudioSink::None;
    }
    const bool run = seconds > 0.0;
    if (run) e.start(c); else e.set_config(c);
    StudioUi ui(e);
    ui.layout(1440, 900);
    const int frames = static_cast<int>(seconds * 60.0);
    for (int i = 0; i < frames; ++i) { ui.tick(); usleep(16667); }
    ui.tick();
    const size_t W = 2880, H = 1800;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef cg = CGBitmapContextCreate(nullptr, W, H, 8, 0, cs, static_cast<uint32_t>(kCGImageAlphaPremultipliedLast));
    CGContextTranslateCTM(cg, 0, H);
    CGContextScaleCTM(cg, 2.0, -2.0); /* flipped like the NSView */
    CgCanvas canvas;
    canvas.cg = cg;
    canvas.height = 900;
    ui.draw(canvas);
    CGImageRef img = CGBitmapContextCreateImage(cg);
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:img];
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    const BOOL ok = [png writeToFile:[NSString stringWithUTF8String:path] atomically:YES];
    CGImageRelease(img);
    CGContextRelease(cg);
    CGColorSpaceRelease(cs);
    const EngineStatus st = e.status();
    std::printf("SNAPSHOT %s state=\"%s\" written=%d\n", path, state_name(st.state), ok ? 1 : 0);
    e.stop();
    return ok ? 0 : 1;
}

int main(int argc, const char **argv) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--snapshot") == 0) {
            @autoreleasepool {
                return snapshot(argv[i + 1], i + 2 < argc ? std::atof(argv[i + 2]) : 0.0, argc, argv);
            }
        }
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        /* minimal menu: Quit */
        NSMenu *bar = [NSMenu new];
        NSMenuItem *appItem = [NSMenuItem new];
        [bar addItem:appItem];
        NSMenu *appMenu = [NSMenu new];
        [appMenu addItemWithTitle:@"Quit CrossLink Studio" action:@selector(terminate:) keyEquivalent:@"q"];
        appItem.submenu = appMenu;
        app.mainMenu = bar;
        ClAppDelegate *d = [ClAppDelegate new];
        app.delegate = d;
        [app run];
    }
    return 0;
}
