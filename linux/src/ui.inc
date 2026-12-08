// AnyWheel UI for Linux: GTK 4 window, custom-drawn with cairo + pango.
// Same layout, pages and controls as the Windows app (windows/src/ui.inc).
#include "qr.h"

static const char* APP_NAME = "AnyWheel";
static const char* APP_VERSION = AW_VERSION;
static const char* APP_TAGLINE = "Wheel bridge for Forza Horizon 6";
extern const unsigned char aw_logo_png[]; extern const unsigned int aw_logo_png_len;

// ------------------------------------------------------------------ geometry / colour
struct PointF { double X, Y; PointF(double x = 0, double y = 0) : X(x), Y(y) {} };
struct RectF {
    double X = 0, Y = 0, Width = 0, Height = 0;
    RectF() {} RectF(double x, double y, double w, double h) : X(x), Y(y), Width(w), Height(h) {}
    bool Contains(const PointF& p) const { return p.X >= X && p.X < X + Width && p.Y >= Y && p.Y < Y + Height; }
};
struct Color {
    uint8_t a = 255, r = 0, g = 0, b = 0;
    Color() {} Color(int A, int R, int G, int B) : a((uint8_t)A), r((uint8_t)R), g((uint8_t)G), b((uint8_t)B) {}
};
typedef double REAL;

namespace th {
static const Color bg(255, 15, 17, 21), side(255, 11, 13, 17), card(255, 23, 26, 33), card2(255, 31, 35, 44),
    border(255, 38, 43, 54), text(255, 233, 236, 241), muted(255, 139, 147, 164), dim(255, 91, 99, 117),
    accent(255, 255, 106, 43), accent2(255, 255, 61, 61), green(255, 43, 214, 123), red(255, 255, 77, 79),
    yellow(255, 245, 184, 61), blue(255, 61, 155, 255), white(255, 255, 255, 255);
}
static const REAL W = 960, H = 650, SIDE = 214, CX = 234, CW = 702;   // logical layout

// ------------------------------------------------------------------ UI state
enum Page { P_DRIVE, P_FFB, P_CONTROLS, P_BUTTONS, P_PHONE, P_SETTINGS, P_COUNT };
static int g_page = P_DRIVE;
static PointF g_mouse(-1, -1); static bool g_mouseDown = false;
static int g_pressId = 0, g_dragId = 0;
struct Hit { int id; RectF r; bool slider; };
static std::vector<Hit> g_hits;
static int g_sel = 0;                 // selected mapping source on the Buttons page
static bool g_capturing = false;      // waiting for a keyboard key
static std::string g_toast; static uint32_t g_toastTick = 0;
static bool g_launchArmed = false, g_sawFH6 = false, g_fh6Running = false;
static bool g_prevPhys[SRC_COUNT];
static GtkWidget* g_area = nullptr; static GtkWindow* g_win = nullptr; static GApplication* g_app = nullptr;
static cairo_surface_t* g_logo = nullptr;
static std::atomic<bool> g_restart{ false };
static std::string g_fwHint;          // firewall advice for the phone remote

enum {
    ID_NAV = 100, ID_POWER = 200, ID_LAUNCH, ID_AUTOOFF, ID_FFB_SLIDER, ID_ROAD_SLIDER, ID_INVERT, ID_REARM, ID_SETUP, ID_SKIP,
    ID_CANCEL_SETUP, ID_MAP_MINUS, ID_MAP_PLUS, ID_MAP_KEY, ID_MAP_DEFAULT, ID_MAP_NONE, ID_MAP_VBTN, ID_MAP_RESETALL,
    ID_OPEN_FOLDER, ID_OPEN_LOG, ID_PORT_MINUS, ID_PORT_PLUS, ID_REMOTE, ID_NEWPIN, ID_CHECKUPD, ID_INSTALLUPD, ID_AUTOUPD,
    ID_COPYFIX, ID_UPDPILL, ID_SRC = 300, ID_HELPER = 320, ID_ROW = 400
};

static void Toast(const std::string& s) { g_toast = s; g_toastTick = Tick(); }

// ------------------------------------------------------------------ one-time system setup (uinput)
static bool UinputUsable() { return access("/dev/uinput", R_OK | W_OK) == 0; }
static const char* FIX_CMD = "sudo modprobe uinput && echo uinput | sudo tee /etc/modules-load.d/uinput.conf";

// ------------------------------------------------------------------ bridge control
static void TurnOn() {
    if (g_bridgeOn) return;
    if (!UinputUsable()) { g_uinputOk = false; Toast("Set up the virtual wheel first (see the Drive page)"); return; }
    g_uinputOk = true;
    if (g_cfg.fh6Path.empty() || !FileExists(g_cfg.fh6Path)) { g_cfg.fh6Path = FindFH6(); SaveConfig(); }
    if (IsFH6Running()) Toast("FH6 is already running - restart it so it picks up the virtual wheel");
    g_ffbMuted = false;
    g_bridgeOn = true;
    Log("bridge ON");
}
static void TurnOff() {
    if (!g_bridgeOn) return;
    g_bridgeOn = false;
    SleepMs(100);
    g_launchArmed = false; g_sawFH6 = false;
    Log("bridge OFF");
}
static void LaunchFH6() {
    TurnOn(); g_launchArmed = true; g_sawFH6 = false;
    OpenUrl("steam://rungameid/" + std::to_string(FH6_APPID));
}

// setup wizard
static int g_step = -1; static uint32_t g_stepT = 0; static LONG g_rest[NAXES], g_min[NAXES], g_max[NAXES]; static int g_found = -1; static bool g_waitRelease = false;
static const char* STEP_TITLE[] = { "Hands off", "Turn the wheel", "Throttle", "Brake", "Clutch" };
static const char* STEP_TEXT[] = {
    "Let go of the wheel and pedals for a moment...",
    "Turn the wheel fully LEFT, then fully RIGHT",
    "Press the THROTTLE all the way down, then release",
    "Press the BRAKE all the way down, then release",
    "Press the CLUTCH all the way down, then release - or click Skip",
};
static void StartSetup() { g_setupActive = true; g_step = 0; g_stepT = Tick(); g_found = -1; g_waitRelease = false; }
static void EndSetup(bool saved) {
    g_step = -1; g_setupActive = false;
    if (saved) { g_cfg.configured = 1; SaveConfig(); Toast("Wheel & pedals saved"); }
}
static bool AxisUsed(int a, int upto) { for (int f = 0; f < upto; f++) if (g_cfg.axis[f] == a) return true; return false; }
static void SetupTick() {
    if (g_step < 0) return;
    LONG raw[NAXES]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(raw, g_raw, sizeof(raw)); }
    uint32_t el = Tick() - g_stepT;
    switch (g_step) {
    case 0:
        if (el > 1800 && g_wheelPresent) { memcpy(g_rest, raw, sizeof(raw)); memcpy(g_min, raw, sizeof(raw)); memcpy(g_max, raw, sizeof(raw)); g_step = 1; g_stepT = Tick(); }
        break;
    case 1: {
        int best = -1; LONG bestR = 0;
        for (int a = 0; a < NAXES; a++) { g_min[a] = std::min(g_min[a], raw[a]); g_max[a] = std::max(g_max[a], raw[a]); LONG r = g_max[a] - g_min[a]; if (r > bestR) { bestR = r; best = a; } }
        if (bestR > 22000) { g_cfg.axis[F_STEER] = best; g_cfg.invert[F_STEER] = 0; g_step = 2; g_stepT = Tick(); g_found = -1; g_waitRelease = false; memcpy(g_rest, raw, sizeof(raw)); g_rest[best] = 16384; }
        break; }
    default: {
        int f = g_step - 1;
        if (!g_waitRelease) {
            for (int a = 0; a < NAXES; a++) {
                if (AxisUsed(a, f)) continue;
                if (labs(raw[a] - g_rest[a]) > 18000) { g_found = a; g_cfg.axis[f] = a; g_cfg.invert[f] = raw[a] < g_rest[a] ? 1 : 0; g_waitRelease = true; break; }
            }
        } else if (labs(raw[g_found] - g_rest[g_found]) < 4000) {
            g_step++; g_stepT = Tick(); g_waitRelease = false; g_found = -1;
            if (g_step > 4) { EndSetup(true); return; }
        }
        break; }
    }
}

// ------------------------------------------------------------------ drawing helpers
static cairo_t* g_cr = nullptr;
struct Font { PangoFontDescription* d = nullptr; };
static Font fTitle, fH2, fBody, fBodyB, fSmall, fTiny, fBig, fIcon, fIconBig, fBrand, fMono;
static void MakeFont(Font& f, const char* family, double px, PangoWeight w) {
    f.d = pango_font_description_from_string(family);
    pango_font_description_set_absolute_size(f.d, px * PANGO_SCALE);
    pango_font_description_set_weight(f.d, w);
}
static void CreateFonts() {
    const char* ui = "Inter, Noto Sans, Cantarell, DejaVu Sans, Sans";
    const char* mono = "JetBrains Mono, Cascadia Mono, Noto Sans Mono, DejaVu Sans Mono, Monospace";
    const char* sym = "Noto Sans Symbols 2, Noto Sans Symbols, DejaVu Sans, Sans";
    MakeFont(fTitle, ui, 24, PANGO_WEIGHT_SEMIBOLD); MakeFont(fBrand, ui, 19, PANGO_WEIGHT_SEMIBOLD);
    MakeFont(fBig, ui, 19, PANGO_WEIGHT_SEMIBOLD); MakeFont(fH2, ui, 15, PANGO_WEIGHT_SEMIBOLD);
    MakeFont(fBody, ui, 14, PANGO_WEIGHT_NORMAL); MakeFont(fBodyB, ui, 14, PANGO_WEIGHT_SEMIBOLD);
    MakeFont(fSmall, ui, 12.5, PANGO_WEIGHT_NORMAL); MakeFont(fTiny, ui, 11, PANGO_WEIGHT_NORMAL);
    MakeFont(fMono, mono, 13, PANGO_WEIGHT_NORMAL);
    MakeFont(fIcon, sym, 16, PANGO_WEIGHT_NORMAL); MakeFont(fIconBig, sym, 44, PANGO_WEIGHT_NORMAL);
}

static RectF R(REAL x, REAL y, REAL w, REAL h) { return RectF(x, y, w, h); }
static bool Over(const RectF& r) { return r.Contains(g_mouse); }
static void AddHit(int id, const RectF& r, bool slider = false) { g_hits.push_back({ id, r, slider }); }
static void SetColor(const Color& c) { cairo_set_source_rgba(g_cr, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0); }
static void RRPath(const RectF& r, REAL rad) {
    rad = std::min(rad, std::min(r.Width, r.Height) / 2);
    cairo_new_sub_path(g_cr);
    cairo_arc(g_cr, r.X + r.Width - rad, r.Y + rad, rad, -M_PI / 2, 0);
    cairo_arc(g_cr, r.X + r.Width - rad, r.Y + r.Height - rad, rad, 0, M_PI / 2);
    cairo_arc(g_cr, r.X + rad, r.Y + r.Height - rad, rad, M_PI / 2, M_PI);
    cairo_arc(g_cr, r.X + rad, r.Y + rad, rad, M_PI, 1.5 * M_PI);
    cairo_close_path(g_cr);
}
static void FillRR(const RectF& r, REAL rad, const Color& c) { if (!c.a) return; RRPath(r, rad); SetColor(c); cairo_fill(g_cr); }
static void StrokeRR(const RectF& r, REAL rad, const Color& c, REAL w = 1) {
    RectF q(r.X + 0.5, r.Y + 0.5, r.Width - 1, r.Height - 1); RRPath(q, rad); SetColor(c); cairo_set_line_width(g_cr, w); cairo_stroke(g_cr);
}
static void FillEllipse(REAL x, REAL y, REAL w, REAL h, const Color& c) {
    cairo_save(g_cr); cairo_translate(g_cr, x + w / 2, y + h / 2); cairo_scale(g_cr, w / 2, h / 2);
    cairo_arc(g_cr, 0, 0, 1, 0, 2 * M_PI); cairo_restore(g_cr); SetColor(c); cairo_fill(g_cr);
}
static void Line(REAL x1, REAL y1, REAL x2, REAL y2, const Color& c, REAL w = 1) {
    SetColor(c); cairo_set_line_width(g_cr, w); cairo_move_to(g_cr, x1, y1 + 0.5); cairo_line_to(g_cr, x2, y2 + 0.5); cairo_stroke(g_cr);
}
static void Gradient(const RectF& r, REAL rad, const Color& a, const Color& b, bool diagonal) {
    cairo_pattern_t* p = cairo_pattern_create_linear(r.X, r.Y, r.X + r.Width, diagonal ? r.Y + r.Height : r.Y);
    cairo_pattern_add_color_stop_rgba(p, 0, a.r / 255.0, a.g / 255.0, a.b / 255.0, a.a / 255.0);
    cairo_pattern_add_color_stop_rgba(p, 1, b.r / 255.0, b.g / 255.0, b.b / 255.0, b.a / 255.0);
    RRPath(r, rad); cairo_set_source(g_cr, p); cairo_fill(g_cr); cairo_pattern_destroy(p);
}
enum Al { AL_L, AL_C, AL_R };
// Text in a box: wraps inside the box, ends with "..." if it does not fit, optionally centred vertically.
static void Txt(const std::string& s, const RectF& r, const Font& f, const Color& c, Al al = AL_L, bool vcenter = true) {
    if (s.empty() || r.Width <= 0) return;
    PangoLayout* l = pango_cairo_create_layout(g_cr);
    pango_layout_set_font_description(l, f.d); pango_layout_set_text(l, s.c_str(), -1);
    pango_layout_set_width(l, (int)(r.Width * PANGO_SCALE)); pango_layout_set_height(l, (int)(std::max(1.0, r.Height) * PANGO_SCALE));
    pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR); pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    pango_layout_set_alignment(l, al == AL_L ? PANGO_ALIGN_LEFT : al == AL_C ? PANGO_ALIGN_CENTER : PANGO_ALIGN_RIGHT);
    int tw, tht; pango_layout_get_pixel_size(l, &tw, &tht);
    double y = vcenter ? r.Y + (r.Height - tht) / 2 : r.Y;
    SetColor(c); cairo_move_to(g_cr, r.X, y); pango_cairo_show_layout(g_cr, l);
    g_object_unref(l);
}
static Color Mix(const Color& a, const Color& b, REAL t) {
    return Color((int)(a.a + (b.a - a.a) * t), (int)(a.r + (b.r - a.r) * t), (int)(a.g + (b.g - a.g) * t), (int)(a.b + (b.b - a.b) * t));
}
static Color Alpha(const Color& c, int a) { return Color(a, c.r, c.g, c.b); }

static void Card(const RectF& r, const char* title = nullptr) {
    FillRR(r, 14, th::card); StrokeRR(r, 14, th::border);
    if (title) Txt(title, R(r.X + 20, r.Y + 14, r.Width - 40, 22), fH2, th::text);
}

enum BtnStyle { B_PRIMARY, B_SECONDARY, B_GHOST, B_DANGER };
static void Button(int id, const RectF& r, const std::string& label, BtnStyle st = B_SECONDARY, bool enabled = true, const char* icon = nullptr) {
    bool hov = enabled && Over(r), down = hov && g_mouseDown && g_pressId == id;
    Color fill, fg = th::text;
    switch (st) {
    case B_PRIMARY: fill = enabled ? th::accent : th::card2; fg = enabled ? th::white : th::dim; if (hov) fill = Mix(fill, th::white, 0.12); if (down) fill = Mix(th::accent, Color(255, 0, 0, 0), 0.15); break;
    case B_DANGER: fill = hov ? Mix(th::red, th::white, 0.1) : th::red; fg = th::white; break;
    case B_GHOST: fill = hov ? th::card2 : Alpha(th::card2, 0); fg = enabled ? th::muted : th::dim; break;
    default: fill = hov ? Mix(th::card2, th::white, 0.06) : th::card2; if (!enabled) fg = th::dim; break;
    }
    if (st == B_PRIMARY && enabled) Gradient(r, 10, hov ? Mix(th::accent, th::white, 0.1) : th::accent, th::accent2, true);
    else FillRR(r, 10, fill);
    if (st == B_SECONDARY) StrokeRR(r, 10, th::border);
    if (icon && *icon) {
        Txt(icon, R(r.X + 14, r.Y, 20, r.Height), fIcon, fg, AL_C);
        Txt(label, R(r.X + 38, r.Y, r.Width - 48, r.Height), st == B_PRIMARY ? fBodyB : fBody, fg, AL_L);
    } else Txt(label, r, st == B_PRIMARY ? fBodyB : fBody, fg, AL_C);
    if (enabled) AddHit(id, r);
}

static void Toggle(int id, REAL x, REAL y, bool on) {
    RectF r = R(x, y, 44, 24); bool hov = Over(r);
    FillRR(r, 12, on ? th::accent : (hov ? Mix(th::card2, th::white, 0.08) : th::card2));
    if (!on) StrokeRR(r, 12, th::border);
    FillEllipse(on ? x + 23 : x + 3, y + 3, 18, 18, th::white);
    AddHit(id, r);
}

static void Slider(int id, const RectF& r, int value, int maxv) {
    REAL t = (REAL)value / maxv; REAL cy = r.Y + r.Height / 2;
    FillRR(R(r.X, cy - 3, r.Width, 6), 3, th::card2);
    cairo_pattern_t* p = cairo_pattern_create_linear(r.X, cy, r.X + r.Width, cy);
    cairo_pattern_add_color_stop_rgb(p, 0, th::accent.r / 255.0, th::accent.g / 255.0, th::accent.b / 255.0);
    cairo_pattern_add_color_stop_rgb(p, 1, th::accent2.r / 255.0, th::accent2.g / 255.0, th::accent2.b / 255.0);
    RRPath(R(r.X, cy - 3, std::max(6.0, r.Width * t), 6), 3); cairo_set_source(g_cr, p); cairo_fill(g_cr); cairo_pattern_destroy(p);
    bool act = Over(r) || g_dragId == id;
    REAL kr = act ? 10 : 8;
    if (act) FillEllipse(r.X + r.Width * t - 16, cy - 16, 32, 32, Alpha(th::accent, 60));
    FillEllipse(r.X + r.Width * t - kr, cy - kr, kr * 2, kr * 2, th::white);
    AddHit(id, r, true);
}

static void Segmented(int idBase, const RectF& r, const char* const* opts, int n, int sel) {
    FillRR(r, 10, th::bg); StrokeRR(r, 10, th::border);
    REAL w = (r.Width - 8) / n;
    for (int i = 0; i < n; i++) {
        RectF s = R(r.X + 4 + i * w, r.Y + 4, w, r.Height - 8);
        if (i == sel) { FillRR(s, 8, th::card2); StrokeRR(s, 8, Alpha(th::accent, 160)); }
        else if (Over(s)) FillRR(s, 8, Alpha(th::card2, 140));
        Txt(opts[i], s, i == sel ? fBodyB : fBody, i == sel ? th::text : th::muted, AL_C);
        AddHit(idBase + i, s);
    }
}

static void Dot(REAL x, REAL y, const Color& c, bool glow = true) {
    if (glow) FillEllipse(x - 6, y - 6, 12, 12, Alpha(c, 50));
    FillEllipse(x - 3.5, y - 3.5, 7, 7, c);
}

static void StatusRow(REAL x, REAL y, REAL w, const char* label, const std::string& value, const Color& c) {
    Dot(x + 6, y + 13, c);
    Txt(label, R(x + 20, y, 150, 26), fBody, th::muted);
    Txt(value, R(x + 150, y, w - 150, 26), fBody, th::text, AL_R);
}

static void HBar(const RectF& r, REAL t, const Color& c) {
    FillRR(r, r.Height / 2, th::card2);
    t = std::clamp(t, 0.0, 1.0);
    if (t > 0.005) FillRR(R(r.X, r.Y, std::max(r.Height, r.Width * t), r.Height), r.Height / 2, c);
}

static void DrawLogo(REAL x, REAL y, REAL s) {
    if (!g_logo) return;
    int iw = cairo_image_surface_get_width(g_logo);
    cairo_save(g_cr); cairo_translate(g_cr, x, y); cairo_scale(g_cr, s / iw, s / iw);
    cairo_set_source_surface(g_cr, g_logo, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(g_cr), CAIRO_FILTER_BEST); cairo_paint(g_cr); cairo_restore(g_cr);
}
// power symbol (the Windows app uses a Segoe icon glyph)
static void PowerIcon(REAL cx, REAL cy, REAL r, const Color& c) {
    SetColor(c); cairo_set_line_width(g_cr, 4); cairo_set_line_cap(g_cr, CAIRO_LINE_CAP_ROUND);
    cairo_new_path(g_cr); cairo_arc(g_cr, cx, cy, r, -M_PI / 2 + 0.75, 1.5 * M_PI - 0.75); cairo_stroke(g_cr);
    cairo_move_to(g_cr, cx, cy - r - 4); cairo_line_to(g_cr, cx, cy - 2); cairo_stroke(g_cr);
    cairo_set_line_cap(g_cr, CAIRO_LINE_CAP_BUTT);
}

// key name for a Linux key code
static std::string KeyName(int code) {
    static const std::map<int, const char*> special = {
        { KEY_LEFTSHIFT, "Left Shift" }, { KEY_RIGHTSHIFT, "Right Shift" }, { KEY_LEFTCTRL, "Left Ctrl" }, { KEY_RIGHTCTRL, "Right Ctrl" },
        { KEY_LEFTALT, "Left Alt" }, { KEY_RIGHTALT, "Right Alt" }, { KEY_LEFTMETA, "Super" }, { KEY_RIGHTMETA, "Right Super" },
        { KEY_SPACE, "Space" }, { KEY_ENTER, "Enter" }, { KEY_ESC, "Esc" }, { KEY_BACKSPACE, "Backspace" }, { KEY_TAB, "Tab" },
        { KEY_CAPSLOCK, "Caps Lock" }, { KEY_UP, "Up" }, { KEY_DOWN, "Down" }, { KEY_LEFT, "Left" }, { KEY_RIGHT, "Right" },
        { KEY_PAGEUP, "Page Up" }, { KEY_PAGEDOWN, "Page Down" }, { KEY_HOME, "Home" }, { KEY_END, "End" }, { KEY_INSERT, "Insert" },
        { KEY_DELETE, "Delete" }, { KEY_MINUS, "-" }, { KEY_EQUAL, "=" }, { KEY_LEFTBRACE, "[" }, { KEY_RIGHTBRACE, "]" },
        { KEY_SEMICOLON, ";" }, { KEY_APOSTROPHE, "'" }, { KEY_GRAVE, "`" }, { KEY_BACKSLASH, "\\" }, { KEY_COMMA, "," },
        { KEY_DOT, "." }, { KEY_SLASH, "/" }, { KEY_KPENTER, "Num Enter" }, { KEY_SYSRQ, "Print Screen" }, { KEY_PAUSE, "Pause" },
        { KEY_SCROLLLOCK, "Scroll Lock" }, { KEY_NUMLOCK, "Num Lock" }, { KEY_KPPLUS, "Num +" }, { KEY_KPMINUS, "Num -" },
        { KEY_KPASTERISK, "Num *" }, { KEY_KPSLASH, "Num /" }, { KEY_KPDOT, "Num ." } };
    auto it = special.find(code); if (it != special.end()) return it->second;
    const char* n = libevdev_event_code_get_name(EV_KEY, (unsigned)code);
    if (!n) return "Key " + std::to_string(code);
    std::string s = n; if (!s.rfind("KEY_", 0)) s = s.substr(4);
    if (!s.rfind("KP", 0) && s.size() == 3) return "Num " + s.substr(2);
    for (size_t i = 1; i < s.size(); i++) s[i] = (char)tolower(s[i]);
    return s;
}
static std::string SrcName(int i) { if (i < SRC_BUTTONS) return "Button " + std::to_string(i + 1); return POV_NAMES[i - SRC_POV0]; }
static std::string SrcShort(int i) { if (i < SRC_BUTTONS) return std::to_string(i + 1); const char* a[] = { "↑", "→", "↓", "←" }; return a[i - SRC_POV0]; }
static std::string MapText(int i) {
    const Mapping& m = g_cfg.map[i];
    switch (m.type) {
    case MAP_NONE: return "Disabled";
    case MAP_VBTN: return "Virtual button " + std::to_string(m.val);
    case MAP_KEY: return "Key: " + KeyName(m.val);
    default: return i < SRC_BUTTONS ? "Default (button " + std::to_string(i + 1) + ")" : "Default (D-pad)";
    }
}

// ------------------------------------------------------------------ pages
static void Header(const char* title, const std::string& sub) {
    Txt(title, R(CX, 22, CW, 34), fTitle, th::text);
    Txt(sub, R(CX, 56, CW, 22), fBody, th::muted);
}

static void PageDrive() {
    bool on = g_bridgeOn;
    Header("Drive", on ? "The bridge is on. Forza Horizon 6 sees only the clean virtual wheel."
                       : "The bridge is off. Your wheel works normally in every game.");
    // --- power card
    RectF pc = R(CX, 96, 300, 318); Card(pc);
    REAL cx = pc.X + 150, cy = pc.Y + 112, rad = 64;
    RectF pr = R(cx - rad, cy - rad, rad * 2, rad * 2); bool hov = Over(pr);
    Color ring = on ? th::green : (hov ? th::muted : th::dim);
    if (on) for (int i = 3; i >= 1; i--) { REAL e = 6.0 * i; FillEllipse(pr.X - e, pr.Y - e, pr.Width + 2 * e, pr.Height + 2 * e, Alpha(th::green, 14 * i)); }
    FillEllipse(pr.X, pr.Y, pr.Width, pr.Height, hov ? th::card2 : th::bg);
    SetColor(ring); cairo_set_line_width(g_cr, 4); cairo_new_path(g_cr); cairo_arc(g_cr, cx, cy, rad, 0, 2 * M_PI); cairo_stroke(g_cr);
    PowerIcon(cx, cy + 2, 20, ring);
    AddHit(ID_POWER, pr);
    Txt(on ? "BRIDGE ON" : "BRIDGE OFF", R(pc.X, pc.Y + 188, 300, 26), fBig, on ? th::green : th::text, AL_C);
    Txt(on ? "Click to turn off" : "Click to turn on", R(pc.X, pc.Y + 214, 300, 20), fSmall, th::muted, AL_C);
    Button(ID_LAUNCH, R(pc.X + 20, pc.Y + 248, 260, 46), g_fh6Running ? "Forza Horizon 6 is running" : "Launch Forza Horizon 6", B_PRIMARY, !g_fh6Running, "▶");

    // --- status card
    RectF sc = R(CX + 316, 96, CW - 316, 318); Card(sc, "System");
    bool wheelOk = g_wheelPresent; std::string wname; { std::lock_guard<std::mutex> l(g_stateMx); wname = g_wheelName; }
    Tele t; uint32_t tt; { std::lock_guard<std::mutex> l(g_teleMx); t = g_tele; tt = g_teleTick; }
    bool teleLive = tt && Tick() - tt < 1000;
    REAL x = sc.X + 20, w = sc.Width - 40, y = sc.Y + 50;
    std::string wtext = wheelOk ? (g_devHasFfb || !on ? (wname.empty() ? "Connected" : wname) : "Connected, no force feedback") : (on ? "Not found" : "Released (bridge off)");
    StatusRow(x, y, w, "Wheel", wtext, wheelOk ? (g_devHasFfb || !on ? th::green : th::yellow) : (on ? th::red : th::dim)); y += 36;
    StatusRow(x, y, w, "Virtual wheel", g_vjOwned ? "Active" : (on ? "Starting..." : "Idle"), g_vjOwned ? th::green : th::dim); y += 36;
    StatusRow(x, y, w, "Hidden from FH6", g_hidden ? "Yes" : (on ? "Waiting for wheel" : "No"), g_hidden ? th::green : th::dim); y += 36;
    std::string tb;
    if (!g_teleErr.empty()) tb = "Error: " + g_teleErr;
    else if (teleLive) tb = Fmt("%d/s  •  %s  •  %.0f km/h", g_teleRate.load(), t.raceOn ? "driving" : "menu", t.speed * 3.6f);
    else tb = "Waiting for Data Out";
    StatusRow(x, y, w, "Telemetry", tb, !g_teleErr.empty() ? th::red : teleLive ? th::green : th::dim); y += 36;
    const char* src[] = { "-", "From FH6", "Generated from telemetry", "Basic centring" };
    int si = std::clamp(g_srcShown.load(), 0, 3);
    StatusRow(x, y, w, "Force feedback", g_ffbMuted ? "Muted by safety" : src[si], g_ffbMuted ? th::red : si == 0 ? th::dim : th::green); y += 36;
    Line(x, y + 8, x + w, y + 8, th::border);
    Txt("Turn off automatically when FH6 closes", R(x, y + 18, w - 56, 28), fBody, th::text);
    Toggle(ID_AUTOOFF, x + w - 44, y + 20, g_cfg.autoOff != 0);

    // --- update pill
    if (g_updState == UPD_AVAILABLE) {
        std::string lat; { std::lock_guard<std::mutex> l(g_updMx); lat = g_updLatest; }
        RectF up = R(CX + CW - 210, 26, 210, 32); bool uh = Over(up);
        FillRR(up, 16, uh ? Alpha(th::accent, 70) : Alpha(th::accent, 40)); StrokeRR(up, 16, Alpha(th::accent, 160));
        Txt("⤓", R(up.X + 10, up.Y, 20, up.Height), fIcon, th::accent, AL_C);
        Txt("Update " + lat + " available", R(up.X + 34, up.Y, up.Width - 40, up.Height), fSmall, th::text);
        AddHit(ID_UPDPILL, up);
    }
    // --- one-time setup (uinput missing)
    if (!g_uinputOk) {
        RectF rc = R(CX, 430, CW, 198); Card(rc, "One-time setup needed");
        Txt("The virtual wheel needs the kernel's uinput module. Run this once in a terminal, then turn the bridge on:",
            R(rc.X + 20, rc.Y + 44, rc.Width - 40, 40), fSmall, th::muted, AL_L, false);
        RectF cb = R(rc.X + 20, rc.Y + 88, rc.Width - 40, 36); FillRR(cb, 8, th::bg); StrokeRR(cb, 8, th::border);
        Txt(FIX_CMD, R(cb.X + 12, cb.Y, cb.Width - 24, cb.Height), fMono, th::accent);
        Button(ID_COPYFIX, R(rc.X + 20, rc.Y + 138, 180, 38), "Copy command", B_PRIMARY);
        Txt("If it still fails, install your distribution's steam-devices (or game-devices-udev) package so you can access /dev/uinput.",
            R(rc.X + 216, rc.Y + 134, rc.Width - 236, 48), fTiny, th::dim, AL_L);
        return;
    }
    // --- live input card
    RectF lc = R(CX, 430, CW, 198); Card(lc, "Live input");
    LONG out[F_COUNT]; bool phys[SRC_COUNT];
    { std::lock_guard<std::mutex> l(g_stateMx); memcpy(out, g_out, sizeof(out)); memcpy(phys, g_phys, sizeof(phys)); }
    if (!g_wheelPresent) {
        Txt(on ? "Waiting for the wheel..." : "Turn the bridge on (or open Controls) to see live input.", R(lc.X + 20, lc.Y + 50, lc.Width - 40, 120), fBody, th::dim, AL_C);
        return;
    }
    REAL bx = lc.X + 110, bw = lc.Width - 200;
    Txt("Steering", R(lc.X + 20, lc.Y + 48, 90, 18), fSmall, th::muted);
    RectF sr = R(bx, lc.Y + 52, bw, 10); FillRR(sr, 5, th::card2);
    REAL sv = (out[F_STEER] - 16384) / 16384.0, mid = sr.X + sr.Width / 2;
    REAL a = std::min(mid, mid + sr.Width / 2 * sv), b = std::max(mid, mid + sr.Width / 2 * sv);
    FillRR(R(a, sr.Y, std::max(4.0, b - a), sr.Height), 5, th::blue);
    SetColor(th::muted); cairo_rectangle(g_cr, mid - 1, sr.Y - 4, 2, sr.Height + 8); cairo_fill(g_cr);
    Txt(Fmt("%+.0f%%", sv * 100), R(bx + bw + 10, lc.Y + 46, 70, 22), fSmall, th::text);
    const char* names[] = { "Throttle", "Brake", "Clutch" }; const Color cols[] = { th::green, th::red, th::yellow };
    for (int i = 0; i < 3; i++) {
        REAL yy = lc.Y + 76 + i * 24;
        Txt(names[i], R(lc.X + 20, yy - 4, 90, 18), fSmall, th::muted);
        REAL v = out[F_THROTTLE + i] / 32767.0; HBar(R(bx, yy, bw, 10), v, cols[i]);
        Txt(Fmt("%.0f%%", v * 100), R(bx + bw + 10, yy - 6, 70, 22), fSmall, th::text);
    }
    int nb = g_wheelButtons; REAL px = lc.X + 20, py = lc.Y + 154;
    for (int i = 0; i < nb + 4; i++) {
        int s = i < nb ? i : SRC_POV0 + (i - nb);
        RectF c = R(px + i * 23.5, py, 20, 20);
        if (c.X + 20 > lc.X + lc.Width - 16) break;
        FillRR(c, 6, phys[s] ? th::accent : th::card2);
        Txt(SrcShort(s), c, fTiny, phys[s] ? th::white : th::muted, AL_C);
    }
}

static void PageFfb() {
    Header("Force feedback", "Start low on a direct-drive base, then raise it while driving.");
    RectF c = R(CX, 96, CW, 262); Card(c, "Feel");
    REAL x = c.X + 20, w = c.Width - 40, y = c.Y + 54;
    Txt("Strength", R(x, y, 200, 24), fBody, th::text); Txt(Fmt("%d%%", g_cfg.ffbStrength), R(x + w - 80, y, 80, 24), fBodyB, th::accent, AL_R);
    Slider(ID_FFB_SLIDER, R(x, y + 26, w, 28), g_cfg.ffbStrength, 100); y += 70;
    Txt("Road detail  (bumps, kerbs, gravel)", R(x, y, 400, 24), fBody, th::text); Txt(Fmt("%d%%", g_cfg.roadDetail), R(x + w - 80, y, 80, 24), fBodyB, th::accent, AL_R);
    Slider(ID_ROAD_SLIDER, R(x, y + 26, w, 28), g_cfg.roadDetail, 100); y += 74;
    Txt("Reverse direction", R(x, y, 300, 22), fBody, th::text);
    Txt("Turn on if the wheel pushes into corners instead of back to centre", R(x, y + 20, w - 70, 20), fSmall, th::muted);
    Toggle(ID_INVERT, x + w - 44, y + 6, g_cfg.ffbInvert != 0);

    RectF s = R(CX, 374, CW, 136); Card(s, "Source");
    const char* opts[] = { "Auto", "FH6's own", "Generated" };
    Segmented(ID_SRC, R(s.X + 20, s.Y + 48, s.Width - 40, 40), opts, 3, g_cfg.ffbMode);
    const char* desc[] = {
        "Uses FH6's force feedback when it sends real forces, otherwise generates it from Data Out telemetry.",
        "Only what FH6 sends. Can be very light if FH6 doesn't fully support the virtual wheel.",
        "Always build force feedback from telemetry: weight, grip loss, bumps, kerbs and impacts." };
    Txt(desc[g_cfg.ffbMode], R(s.X + 20, s.Y + 94, s.Width - 40, 34), fSmall, th::muted, AL_L, false);

    RectF z = R(CX, 526, CW, 102); Card(z, "Safety");
    Dot(z.X + 26, z.Y + 63, g_ffbMuted ? th::red : th::green);
    Txt(g_ffbMuted ? "Muted - the wheel was swinging by itself" : "Armed - force feedback mutes itself if the wheel starts swinging",
        R(z.X + 40, z.Y + 50, z.Width - 200, 26), fBody, g_ffbMuted ? th::red : th::text);
    if (g_ffbMuted) Button(ID_REARM, R(z.X + z.Width - 150, z.Y + 46, 130, 36), "Re-arm", B_SECONDARY);
    else Txt(Fmt("%ld commands from FH6", g_ffbCount.load()), R(z.X + z.Width - 220, z.Y + 50, 200, 26), fSmall, th::dim, AL_R);
}

static void PageControls() {
    Header("Controls", "Wheel and pedal axes, and help for binding them in FH6.");
    RectF c = R(CX, 96, CW, 236); Card(c, "Wheel & pedals");
    LONG out[F_COUNT]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(out, g_out, sizeof(out)); }
    if (g_step >= 0) {
        Txt("SETUP", R(c.X + 20, c.Y + 52, 200, 18), fSmall, th::accent);
        Txt(STEP_TITLE[g_step], R(c.X + 20, c.Y + 70, c.Width - 40, 34), fTitle, th::text);
        std::string s = STEP_TEXT[g_step]; if (g_waitRelease) s = "Got it - now release";
        if (!g_wheelPresent && Tick() - g_stepT > 3000) s = "Wheel not found - is it plugged in and powered?";
        Txt(s, R(c.X + 20, c.Y + 106, c.Width - 40, 24), fBody, g_waitRelease ? th::green : th::muted);
        for (int i = 0; i < 5; i++) FillRR(R(c.X + 20 + i * 30, c.Y + 146, 22, 6), 3, i < g_step ? th::green : i == g_step ? th::accent : th::card2);
        if (g_step == 4) Button(ID_SKIP, R(c.X + c.Width - 300, c.Y + 176, 130, 38), "Skip (no clutch)");
        Button(ID_CANCEL_SETUP, R(c.X + c.Width - 150, c.Y + 176, 130, 38), "Cancel", B_GHOST);
        return;
    }
    Button(ID_SETUP, R(c.X + c.Width - 200, c.Y + 12, 180, 34), "Run setup wizard", B_SECONDARY, !g_bridgeOn, "↻");
    if (g_bridgeOn) Txt("Turn the bridge off to re-run setup", R(c.X + c.Width - 420, c.Y + 16, 210, 26), fSmall, th::dim, AL_R);
    const Color cols[] = { th::blue, th::green, th::red, th::yellow };
    for (int f = 0; f < F_COUNT; f++) {
        REAL y = c.Y + 60 + f * 40;
        Txt(FUNC_NAMES[f], R(c.X + 20, y, 120, 26), fBody, th::text);
        std::string ax = g_cfg.axis[f] >= 0 ? std::string("Axis ") + AXIS_NAMES[g_cfg.axis[f]] + (g_cfg.invert[f] ? "  (inverted)" : "") : "Not used";
        Txt(ax, R(c.X + 140, y, 170, 26), fSmall, th::muted);
        REAL v = out[f] / 32767.0;
        if (!g_wheelPresent) Txt("open this page with the wheel connected to see it move", R(c.X + 320, y, c.Width - 340, 26), fSmall, th::dim);
        else if (f == F_STEER) {
            RectF sr = R(c.X + 320, y + 9, c.Width - 340, 8); FillRR(sr, 4, th::card2);
            REAL sv = (out[f] - 16384) / 16384.0, mid = sr.X + sr.Width / 2;
            REAL a = std::min(mid, mid + sr.Width / 2 * sv), b = std::max(mid, mid + sr.Width / 2 * sv);
            FillRR(R(a, sr.Y, std::max(4.0, b - a), sr.Height), 4, cols[f]);
        } else HBar(R(c.X + 320, y + 9, c.Width - 340, 8), v, cols[f]);
    }

    RectF h = R(CX, 348, CW, 280); Card(h, "Mapping helper");
    Txt("FH6 can grab the wrong axis when you bind controls. Pick the control you are binding - only that one moves, the rest are held still.",
        R(h.X + 20, h.Y + 44, h.Width - 40, 40), fSmall, th::muted, AL_L, false);
    const char* opts[] = { "Off", "Steering", "Throttle", "Brake", "Clutch" };
    Segmented(ID_HELPER, R(h.X + 20, h.Y + 90, h.Width - 40, 40), opts, 5, g_helperMode);
    if (g_helperMode != 0) {
        FillRR(R(h.X + 20, h.Y + 142, h.Width - 40, 34), 8, Alpha(th::yellow, 30));
        Txt("Remember to set this back to Off before driving.", R(h.X + 34, h.Y + 142, h.Width - 60, 34), fSmall, th::yellow);
    }
    Txt("In FH6: Settings → Controls → pick the wheel profile, then Advanced to bind. Steering = X, Throttle = Y, Brake = Z, Clutch = X Rotation on the virtual wheel.",
        R(h.X + 20, h.Y + (g_helperMode ? 190 : 146), h.Width - 40, 60), fSmall, th::dim, AL_L, false);
}

static void PageButtons() {
    Header("Buttons", "Send any wheel button or D-pad direction to a virtual button or a keyboard key.");
    bool phys[SRC_COUNT]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(phys, g_phys, sizeof(phys)); }
    int nb = g_wheelButtons;
    std::vector<int> srcs; for (int i = 0; i < nb; i++) srcs.push_back(i); for (int i = 0; i < 4; i++) srcs.push_back(SRC_POV0 + i);
    RectF lc = R(CX, 96, 446, 532); Card(lc, "Wheel inputs");
    Txt(g_wheelPresent ? "Press a button on the wheel to jump to it" : "Connect the wheel to see presses", R(lc.X + 180, lc.Y + 14, lc.Width - 200, 22), fSmall, th::dim, AL_R);
    int rows = (int)(srcs.size() + 1) / 2; REAL rh = std::min(32.0, (lc.Height - 64) / rows), cw = (lc.Width - 48) / 2;
    for (size_t k = 0; k < srcs.size(); k++) {
        int s = srcs[k]; int col = (int)k / rows, row = (int)k % rows;
        RectF r = R(lc.X + 16 + col * (cw + 16), lc.Y + 50 + row * rh, cw, rh - 4);
        bool sel = s == g_sel, hov = Over(r);
        FillRR(r, 8, sel ? th::card2 : hov ? Alpha(th::card2, 150) : Alpha(th::card2, 0));
        if (sel) StrokeRR(r, 8, Alpha(th::accent, 180));
        RectF chip = R(r.X + 6, r.Y + (r.Height - 20) / 2, 26, 20);
        FillRR(chip, 6, phys[s] ? th::accent : th::bg);
        Txt(SrcShort(s), chip, fTiny, phys[s] ? th::white : th::muted, AL_C);
        const Mapping& m = g_cfg.map[s];
        std::string t = m.type == MAP_DEFAULT ? "Default" : m.type == MAP_NONE ? "Off" : m.type == MAP_VBTN ? "→ Btn " + std::to_string(m.val) : "→ " + KeyName(m.val);
        Txt(t, R(r.X + 40, r.Y, r.Width - 46, r.Height), fSmall, m.type == MAP_DEFAULT ? th::muted : m.type == MAP_NONE ? th::dim : th::accent);
        AddHit(ID_ROW + s, r);
    }

    RectF ec = R(CX + 462, 96, CW - 462, 532); Card(ec);
    REAL x = ec.X + 20, w = ec.Width - 40, y = ec.Y + 18;
    Txt("EDITING", R(x, y, w, 18), fSmall, th::accent); y += 18;
    Txt(SrcName(g_sel), R(x, y, w, 34), fTitle, th::text); y += 38;
    Txt(MapText(g_sel), R(x, y, w, 20), fSmall, th::muted); y += 34;
    const Mapping& m = g_cfg.map[g_sel];
    auto opt = [&](int id, const char* label, bool selected, REAL hgt) {
        RectF r = R(x, y, w, hgt); bool hov = Over(r);
        FillRR(r, 10, selected ? th::card2 : hov ? Alpha(th::card2, 150) : th::bg);
        StrokeRR(r, 10, selected ? th::accent : th::border);
        FillEllipse(r.X + 12, r.Y + 15, 10, 10, selected ? th::accent : th::dim);
        Txt(label, R(r.X + 32, r.Y, r.Width - 40, 40), fBody, th::text);
        AddHit(id, R(r.X, r.Y, r.Width, 40)); y += hgt + 10;
        return r;
    };
    opt(ID_MAP_DEFAULT, g_sel < SRC_BUTTONS ? "Default (same button)" : "Default (D-pad)", m.type == MAP_DEFAULT, 40);
    RectF vr = opt(ID_MAP_VBTN, "Virtual button", m.type == MAP_VBTN, 76);
    {
        int v = m.type == MAP_VBTN ? m.val : (g_sel < SRC_BUTTONS ? g_sel + 1 : 1);
        Button(ID_MAP_MINUS, R(vr.X + 32, vr.Y + 40, 34, 28), "−");
        Txt(std::to_string(v), R(vr.X + 70, vr.Y + 40, 50, 28), fBodyB, m.type == MAP_VBTN ? th::accent : th::muted, AL_C);
        Button(ID_MAP_PLUS, R(vr.X + 124, vr.Y + 40, 34, 28), "+");
        Txt("of 32", R(vr.X + 164, vr.Y + 40, 60, 28), fSmall, th::dim);
    }
    RectF kr = opt(ID_MAP_KEY, "Keyboard key", m.type == MAP_KEY || g_capturing, 76);
    {
        std::string kt = g_capturing ? "Press a key...  (Esc cancels)" : m.type == MAP_KEY ? KeyName(m.val) : "Click to assign";
        RectF kb = R(kr.X + 32, kr.Y + 40, kr.Width - 44, 28);
        FillRR(kb, 6, g_capturing ? Alpha(th::accent, 40) : th::bg); StrokeRR(kb, 6, g_capturing ? th::accent : th::border);
        Txt(kt, kb, fSmall, g_capturing ? th::accent : th::text, AL_C);
    }
    opt(ID_MAP_NONE, "Disabled", m.type == MAP_NONE, 40);
    Txt("Keys are sent only while the bridge is on, so you can map horn, photo mode, map or rewind to wheel buttons.",
        R(x, y + 4, w, 80), fSmall, th::dim, AL_L, false);
    Button(ID_MAP_RESETALL, R(x, ec.Y + ec.Height - 54, w, 38), "Reset all to default", B_GHOST);
}

static void PageSettings() {
    Header("Settings", "Game connection, updates, files and about.");
    RectF c = R(CX, 96, CW, 176); Card(c, "Forza Horizon 6 - Data Out");
    Txt("In FH6 Settings find Data Out (FH5 had it under HUD and Gameplay) and set:", R(c.X + 20, c.Y + 44, c.Width - 40, 22), fSmall, th::muted);
    const char* k[] = { "Data Out", "IP address", "Port" };
    std::string port = std::to_string(g_cfg.telePort);
    const char* v[] = { "ON", "127.0.0.1", port.c_str() };
    for (int i = 0; i < 3; i++) {
        REAL x = c.X + 20 + i * 222, y = c.Y + 74;
        Txt(k[i], R(x, y, 200, 20), fSmall, th::muted);
        RectF vb = R(x, y + 22, 200, 32); FillRR(vb, 8, th::bg); StrokeRR(vb, 8, th::border);
        Txt(v[i], vb, fMono, th::accent, AL_C);
    }
    Button(ID_PORT_MINUS, R(c.X + 494, c.Y + 132, 30, 28), "−");
    Button(ID_PORT_PLUS, R(c.X + 528, c.Y + 132, 30, 28), "+");
    Txt("restart to apply", R(c.X + 564, c.Y + 132, 120, 28), fTiny, th::dim);
    Txt("Game: " + (g_cfg.fh6Path.empty() ? std::string("not found") : g_cfg.fh6Path), R(c.X + 20, c.Y + 132, 460, 28), fTiny, th::dim);

    // --- updates
    RectF u = R(CX, 288, CW, 132); Card(u, "Updates");
    int st = g_updState; std::string latest, uerr;
    { std::lock_guard<std::mutex> l(g_updMx); latest = g_updLatest; uerr = g_updErr; }
    std::string msg; Color mc = th::muted;
    switch (st) {
    case UPD_CHECKING: msg = "Checking GitHub for a newer version..."; break;
    case UPD_CURRENT: msg = "You're up to date"; mc = th::green; break;
    case UPD_AVAILABLE: msg = "Version " + latest + " is available" + (g_bridgeOn ? " - turn the bridge off to install" : ""); mc = th::accent; break;
    case UPD_DOWNLOADING: msg = "Downloading update... " + std::to_string(g_updProgress.load()) + "%"; mc = th::accent; break;
    case UPD_ERROR: msg = "Couldn't check: " + uerr; mc = th::yellow; break;
    default: msg = "Not checked yet"; break;
    }
    Txt(std::string("Installed: ") + APP_VERSION, R(u.X + 20, u.Y + 46, 300, 22), fBody, th::text);
    Dot(u.X + 26, u.Y + 85, mc); Txt(msg, R(u.X + 40, u.Y + 72, 380, 26), fSmall, mc);
    if (st == UPD_AVAILABLE) Button(ID_INSTALLUPD, R(u.X + u.Width - 200, u.Y + 44, 180, 38), "Install " + latest, B_PRIMARY, !g_bridgeOn);
    else Button(ID_CHECKUPD, R(u.X + u.Width - 200, u.Y + 44, 180, 38), "Check now", B_SECONDARY, st != UPD_CHECKING && st != UPD_DOWNLOADING);
    Txt("Check automatically on start", R(u.X + u.Width - 290, u.Y + 94, 220, 26), fSmall, th::muted, AL_R);
    Toggle(ID_AUTOUPD, u.X + u.Width - 64, u.Y + 95, g_cfg.autoUpdate != 0);

    // --- files
    RectF f = R(CX, 436, CW, 84); Card(f);
    Button(ID_OPEN_FOLDER, R(f.X + 20, f.Y + 22, 160, 38), "App folder", B_SECONDARY);
    Button(ID_OPEN_LOG, R(f.X + 190, f.Y + 22, 130, 38), "Open log", B_SECONDARY);
    Txt("To undo: turn the bridge off and close AnyWheel - the wheel is released and the virtual wheel removed.", R(f.X + 336, f.Y + 16, f.Width - 352, 52), fTiny, th::dim, AL_L);

    // --- about
    RectF a = R(CX, 536, CW, 92); Card(a);
    DrawLogo(a.X + 18, a.Y + 14, 64);
    Txt(APP_NAME, R(a.X + 98, a.Y + 16, 300, 30), fBig, th::text);
    Txt(std::string("Version ") + APP_VERSION + "  •  " + APP_TAGLINE + "  •  github.com/" + GH_REPO, R(a.X + 98, a.Y + 46, a.Width - 116, 22), fSmall, th::muted);
}

// QR drawing (cached)
static void DrawQr(const RectF& r, const std::string& text) {
    static std::string cachedText; static qr::Code code;
    if (cachedText != text) { code = qr::Encode(text); cachedText = text; }
    FillRR(r, 14, th::white);
    if (!code.size) return;
    REAL quiet = 3, m = std::floor(r.Width / (code.size + quiet * 2));
    REAL off = (r.Width - m * code.size) / 2;
    cairo_save(g_cr); cairo_set_antialias(g_cr, CAIRO_ANTIALIAS_NONE); SetColor(Color(255, 12, 14, 20));
    for (int y = 0; y < code.size; y++) for (int x = 0; x < code.size; x++)
        if (code.at(x, y)) cairo_rectangle(g_cr, r.X + off + x * m, r.Y + off + y * m, m, m);
    cairo_fill(g_cr); cairo_restore(g_cr);
}

static void PagePhone() {
    Header("Phone", "Monitor and change AnyWheel from your Android phone on the same Wi-Fi.");
    bool on = g_cfg.remoteOn != 0;
    RectF c = R(CX, 96, CW, 228); Card(c, "Phone remote");
    Txt(on ? "On - your phone can connect" : "Off - turn on to pair your phone", R(c.X + 20, c.Y + 44, 400, 22), fBody, on ? th::green : th::muted);
    Toggle(ID_REMOTE, c.X + c.Width - 64, c.Y + 16, on);
    if (on) {
        Txt("PAIRING CODE", R(c.X + 20, c.Y + 78, 200, 18), fTiny, th::muted);
        std::string pin = g_cfg.pin.size() == 6 ? g_cfg.pin.substr(0, 3) + " " + g_cfg.pin.substr(3) : g_cfg.pin;
        RectF pb = R(c.X + 20, c.Y + 98, 220, 56); FillRR(pb, 12, th::bg); StrokeRR(pb, 12, Alpha(th::accent, 160));
        Txt(pin, pb, fTitle, th::accent, AL_C);
        Button(ID_NEWPIN, R(c.X + 20, c.Y + 166, 220, 34), "New code", B_GHOST);
        REAL x = c.X + 270; Txt("ADDRESS", R(x, c.Y + 78, 200, 18), fTiny, th::muted);
        auto ips = LocalIPs(); REAL y = c.Y + 98;
        if (ips.empty()) { Txt("Not connected to a network", R(x, y, 380, 24), fBody, th::yellow); y += 26; }
        for (size_t i = 0; i < ips.size() && i < 2; i++) { Txt(ips[i] + ":" + std::to_string(g_cfg.remotePort), R(x, y, 380, 24), fMono, th::text); y += 26; }
        std::string client; uint32_t seen; { std::lock_guard<std::mutex> l(g_remoteMx); client = g_remoteClient; seen = g_remoteLastSeen; }
        bool live = seen && Tick() - seen < 3000;
        Dot(x + 6, c.Y + 175, !g_remoteErr.empty() ? th::red : live ? th::green : th::dim);
        std::string st = !g_remoteErr.empty() ? "Error: " + g_remoteErr : live ? "Phone connected (" + client + ")" : "Waiting for your phone...";
        Txt(st, R(x + 18, c.Y + 162, 400, 26), fSmall, !g_remoteErr.empty() ? th::red : live ? th::green : th::muted);
        Txt(g_fwHint.empty() ? "Only devices on your local network can connect, and only with this code." : g_fwHint, R(x, c.Y + 188, 420, 34), fTiny, g_fwHint.empty() ? th::dim : th::yellow, AL_L, false);
    } else {
        Txt("Turning this on starts a small web server for your phone on your local network. Every request needs a 6-digit pairing code.",
            R(c.X + 20, c.Y + 80, c.Width - 40, 60), fSmall, th::dim, AL_L, false);
    }

    RectF q = R(CX, 340, CW, 288); Card(q, "Get the Android app");
    DrawQr(R(q.X + 20, q.Y + 48, 220, 220), APK_URL);
    REAL x = q.X + 266, y = q.Y + 54;
    const char* steps[] = {
        "Scan the code with your phone's camera to download AnyWheel.apk",
        "Open it and allow installs from your browser when Android asks",
        "Turn on Phone remote above, open the app and tap Find my PC",
        "Enter the pairing code - done. The app updates itself from GitHub" };
    for (int i = 0; i < 4; i++) {
        RectF n = R(x, y + i * 50, 26, 26); FillRR(n, 13, th::card2); Txt(std::to_string(i + 1), n, fSmall, th::accent, AL_C);
        Txt(steps[i], R(x + 38, y + i * 50 - 6, q.Width - 330, 40), fSmall, th::text, AL_L);
    }
    if (on) {
        auto ips = LocalIPs();
        if (!ips.empty()) Txt("No app? Open http://" + ips[0] + ":" + std::to_string(g_cfg.remotePort) + " in your phone's browser.", R(x, q.Y + 250, q.Width - 290, 22), fTiny, th::dim);
    }
}

// ------------------------------------------------------------------ phone remote: state + commands
static std::string BuildStateJson() {
    std::string j = "{";
    auto add = [&](const char* k, const std::string& v) { if (j.size() > 1) j += ","; j += "\""; j += k; j += "\":"; j += v; };
    auto b = [](bool v) { return std::string(v ? "true" : "false"); };
    auto num = [](double v) { char t[32]; snprintf(t, sizeof(t), "%.3f", v); return std::string(t); };
    add("app", "\"AnyWheel\""); add("version", JStr(AW_VERSION)); add("pc", JStr(PcName()));
    add("bridge", b(g_bridgeOn)); add("fh6Running", b(g_fh6Running));
    add("wheel", b(g_wheelPresent)); add("wheelFfb", b(g_devHasFfb)); add("wheelButtons", std::to_string(g_wheelButtons.load()));
    add("vjoy", b(g_vjOwned)); add("hidden", b(g_hidden));
    Tele t; uint32_t tt; { std::lock_guard<std::mutex> l(g_teleMx); t = g_tele; tt = g_teleTick; }
    bool teleLive = tt && Tick() - tt < 1000;
    add("tele", std::string("{\"live\":") + b(teleLive) + ",\"rate\":" + std::to_string(g_teleRate.load()) + ",\"race\":" + b(t.raceOn != 0) +
        ",\"kmh\":" + num(t.speed * 3.6) + ",\"err\":" + JStr(g_teleErr) + "}");
    add("ffbSource", std::to_string(g_srcShown.load())); add("muted", b(g_ffbMuted)); add("ffbCount", std::to_string(g_ffbCount.load()));
    add("strength", std::to_string(g_cfg.ffbStrength)); add("road", std::to_string(g_cfg.roadDetail)); add("invert", b(g_cfg.ffbInvert != 0));
    add("mode", std::to_string(g_cfg.ffbMode)); add("autoOff", b(g_cfg.autoOff != 0)); add("helper", std::to_string(g_helperMode.load()));
    add("setupStep", std::to_string(g_step));
    LONG out[F_COUNT]; bool phys[SRC_COUNT]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(out, g_out, sizeof(out)); memcpy(phys, g_phys, sizeof(phys)); }
    add("axes", "{\"steer\":" + num((out[F_STEER] - 16384) / 16384.0) + ",\"throttle\":" + num(out[F_THROTTLE] / 32767.0) +
        ",\"brake\":" + num(out[F_BRAKE] / 32767.0) + ",\"clutch\":" + num(out[F_CLUTCH] / 32767.0) + "}");
    std::string axes = "["; for (int f = 0; f < F_COUNT; f++) { if (f) axes += ","; axes += JStr(g_cfg.axis[f] >= 0 ? std::string(AXIS_NAMES[g_cfg.axis[f]]) + (g_cfg.invert[f] ? " (inv)" : "") : "-"); } add("axisNames", axes + "]");
    std::string p; for (int i = 0; i < SRC_COUNT; i++) p += phys[i] ? '1' : '0'; add("phys", JStr(p));
    std::string m = "["; for (int i = 0; i < SRC_COUNT; i++) {
        const Mapping& mp = g_cfg.map[i]; if (i) m += ",";
        m += "{\"t\":\"" + std::string(1, (char)mp.type) + "\",\"v\":" + std::to_string(mp.val) + (mp.type == MAP_KEY ? ",\"name\":" + JStr(KeyName(mp.val)) : "") + "}";
    } add("map", m + "]");
    std::string lat; { std::lock_guard<std::mutex> l(g_updMx); lat = g_updLatest; }
    add("update", "{\"state\":" + std::to_string(g_updState.load()) + ",\"latest\":" + JStr(lat) + "}");
    return j + "}";
}

static void RemoteDispatch(RemoteCmd& c) {
    c.ok = true;
    if (c.what == "power") { if (c.val == 1) TurnOn(); else if (c.val == 0) TurnOff(); else { if (g_bridgeOn) TurnOff(); else TurnOn(); } }
    else if (c.what == "launch") {
        if (IsFH6Running()) { c.ok = false; c.err = "FH6 is already running"; return; }
        LaunchFH6(); Toast("Starting Forza Horizon 6 (from phone)...");
    }
    else if (c.what == "rearm") g_ffbMuted = false;
    else if (c.what == "update") { if (g_bridgeOn) { c.ok = false; c.err = "turn the bridge off first"; return; } if (g_updState != UPD_AVAILABLE) { c.ok = false; c.err = "no update available"; return; } InstallUpdate(); }
    else if (c.what == "set") {
        int v = c.val;
        if (c.key == "strength") g_cfg.ffbStrength = std::clamp(v, 0, 100);
        else if (c.key == "road") g_cfg.roadDetail = std::clamp(v, 0, 100);
        else if (c.key == "invert") g_cfg.ffbInvert = v ? 1 : 0;
        else if (c.key == "mode") g_cfg.ffbMode = std::clamp(v, 0, 2);
        else if (c.key == "autoOff") g_cfg.autoOff = v ? 1 : 0;
        else if (c.key == "helper") { g_helperMode = std::clamp(v, 0, 4); return; }
        else if (c.key == "map") {
            if (c.src < 0 || c.src >= SRC_COUNT) { c.ok = false; c.err = "bad input"; return; }
            Mapping mp; mp.type = (MapType)c.type; mp.val = v;
            if (mp.type == MAP_VBTN && (v < 1 || v > 32)) { c.ok = false; c.err = "virtual button must be 1-32"; return; }
            // the phone app sends Windows virtual-key codes; letters and digits are the same on both, translate those
            if (mp.type == MAP_KEY) {
                static const int letters[26] = { KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
                    KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z };
                static const int digits[10] = { KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9 };
                if (v >= 'A' && v <= 'Z') mp.val = letters[v - 'A'];
                else if (v >= '0' && v <= '9') mp.val = digits[v - '0'];
                else if (v >= 0x70 && v <= 0x7B) mp.val = v - 0x70 < 10 ? KEY_F1 + (v - 0x70) : KEY_F11 + (v - 0x7A);
                else if (v == 0x20) mp.val = KEY_SPACE; else if (v == 0x0D) mp.val = KEY_ENTER; else if (v == 0x1B) mp.val = KEY_ESC;
                else if (v == 0x09) mp.val = KEY_TAB; else if (v == 0x08) mp.val = KEY_BACKSPACE;
                else if (v >= 0x25 && v <= 0x28) { const int arrows[4] = { KEY_LEFT, KEY_UP, KEY_RIGHT, KEY_DOWN }; mp.val = arrows[v - 0x25]; }
                else { c.ok = false; c.err = "pick that key in the PC app"; return; }
            }
            if (mp.type != MAP_DEFAULT && mp.type != MAP_NONE && mp.type != MAP_VBTN && mp.type != MAP_KEY) { c.ok = false; c.err = "bad type"; return; }
            g_cfg.map[c.src] = mp;
        }
        else { c.ok = false; c.err = "unknown setting"; return; }
        SaveConfig();
    }
    else { c.ok = false; c.err = "unknown action"; }
}

// run on the GTK main thread and wait for it (the Windows app used SendMessageTimeout)
struct UiCall { RemoteCmd* c; std::mutex mx; std::condition_variable cv; bool done = false; };
static gboolean UiCallFn(gpointer p) {
    auto* u = (UiCall*)p; RemoteDispatch(*u->c);
    { std::lock_guard<std::mutex> l(u->mx); u->done = true; } u->cv.notify_one();
    return G_SOURCE_REMOVE;
}
static void RemoteDispatchOnUi(RemoteCmd& c) {
    auto u = std::make_shared<UiCall>(); u->c = &c;
    // keep the call alive until the UI thread has run it, even if we stop waiting
    auto* keep = new std::shared_ptr<UiCall>(u);
    g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer p) -> gboolean { auto* k = (std::shared_ptr<UiCall>*)p; UiCallFn(k->get()); return G_SOURCE_REMOVE; },
        keep, [](gpointer p) { delete (std::shared_ptr<UiCall>*)p; });
    std::unique_lock<std::mutex> l(u->mx);
    if (!u->cv.wait_for(l, std::chrono::seconds(20), [&] { return u->done; })) { c.ok = false; c.err = "app is busy"; }
}

static void Sidebar() {
    SetColor(th::side); cairo_rectangle(g_cr, 0, 0, SIDE, H); cairo_fill(g_cr);
    SetColor(th::border); cairo_set_line_width(g_cr, 1); cairo_move_to(g_cr, SIDE - 0.5, 0); cairo_line_to(g_cr, SIDE - 0.5, H); cairo_stroke(g_cr);
    DrawLogo(20, 22, 42);
    Txt(APP_NAME, R(72, 22, 140, 26), fBrand, th::text);
    Txt("for Forza Horizon 6", R(72, 46, 140, 18), fTiny, th::muted);
    const char* names[] = { "Drive", "Force feedback", "Controls", "Buttons", "Phone", "Settings" };
    const char* icons[] = { "◎", "≋", "⇅", "▦", "▯", "⚙" };
    for (int i = 0; i < P_COUNT; i++) {
        RectF r = R(12, 96 + i * 46, SIDE - 24, 40); bool sel = g_page == i, hov = Over(r);
        if (sel) { FillRR(r, 10, th::card2); FillRR(R(r.X, r.Y + 10, 3, 20), 2, th::accent); }
        else if (hov) FillRR(r, 10, Alpha(th::card2, 130));
        Txt(icons[i], R(r.X + 14, r.Y, 24, r.Height), fIcon, sel ? th::accent : th::muted, AL_C);
        Txt(names[i], R(r.X + 46, r.Y, r.Width - 50, r.Height), sel ? fBodyB : fBody, sel ? th::text : th::muted);
        AddHit(ID_NAV + i, r);
    }
    RectF p = R(16, H - 72, SIDE - 32, 34);
    FillRR(p, 17, g_bridgeOn ? Alpha(th::green, 34) : th::card2);
    Dot(p.X + 18, p.Y + 17, g_bridgeOn ? th::green : th::dim, g_bridgeOn);
    Txt(g_bridgeOn ? "Bridge on" : "Bridge off", R(p.X + 30, p.Y, p.Width - 36, p.Height), fBodyB, g_bridgeOn ? th::green : th::muted);
    Txt(std::string("v") + APP_VERSION, R(16, H - 32, SIDE - 32, 20), fTiny, th::dim);
}

static void DrawAll() {
    SetColor(th::bg); cairo_paint(g_cr);
    g_hits.clear();
    switch (g_page) {
    case P_DRIVE: PageDrive(); break; case P_FFB: PageFfb(); break; case P_CONTROLS: PageControls(); break;
    case P_BUTTONS: PageButtons(); break; case P_PHONE: PagePhone(); break; default: PageSettings(); break;
    }
    Sidebar();
    if (!g_toast.empty() && Tick() - g_toastTick < 3200) {
        REAL tw = 420; RectF t = R(CX + (CW - tw) / 2, H - 58, tw, 40);
        FillRR(t, 12, Color(245, 40, 45, 56)); StrokeRR(t, 12, th::border);
        Txt(g_toast, t, fBody, th::text, AL_C);
    }
}

static void OnDraw(GtkDrawingArea*, cairo_t* cr, int w, int h, gpointer) {
    g_cr = cr;
    double s = std::min(w / W, h / H);   // keep the layout if the window is resized
    cairo_save(cr); SetColor(th::bg); cairo_paint(cr);
    cairo_scale(cr, s, s); DrawAll(); cairo_restore(cr);
    g_cr = nullptr;
}
static double g_viewScale() { if (!g_area) return 1; int w = gtk_widget_get_width(g_area), h = gtk_widget_get_height(g_area); return std::max(0.1, std::min(w / W, h / H)); }

// ------------------------------------------------------------------ input handling
static void SetMap(MapType t, int v) { g_cfg.map[g_sel].type = t; g_cfg.map[g_sel].val = v; SaveConfig(); }

static void OnClick(int id) {
    if (id >= ID_NAV && id < ID_NAV + P_COUNT) { g_page = id - ID_NAV; g_capturing = false; g_mapCapture = false; return; }
    if (id >= ID_SRC && id < ID_SRC + 3) { g_cfg.ffbMode = id - ID_SRC; SaveConfig(); return; }
    if (id >= ID_HELPER && id < ID_HELPER + 5) { g_helperMode = id - ID_HELPER; return; }
    if (id >= ID_ROW && id < ID_ROW + SRC_COUNT) { g_sel = id - ID_ROW; g_capturing = false; g_mapCapture = false; return; }
    switch (id) {
    case ID_POWER: if (g_bridgeOn) TurnOff(); else TurnOn(); break;
    case ID_LAUNCH:
        if (IsFH6Running()) { Toast("FH6 is already running - close it first"); break; }
        LaunchFH6(); Toast("Starting Forza Horizon 6...");
        break;
    case ID_AUTOOFF: g_cfg.autoOff = !g_cfg.autoOff; SaveConfig(); break;
    case ID_INVERT: g_cfg.ffbInvert = !g_cfg.ffbInvert; SaveConfig(); break;
    case ID_REARM: g_ffbMuted = false; Toast("Force feedback re-armed"); break;
    case ID_SETUP: StartSetup(); break;
    case ID_SKIP: if (g_step == 4) { g_cfg.axis[F_CLUTCH] = -1; g_cfg.invert[F_CLUTCH] = 0; EndSetup(true); } break;
    case ID_CANCEL_SETUP: LoadConfig(); EndSetup(false); Toast("Setup cancelled - previous mapping kept"); break;
    case ID_MAP_DEFAULT: SetMap(MAP_DEFAULT, 0); g_capturing = false; g_mapCapture = false; break;
    case ID_MAP_NONE: SetMap(MAP_NONE, 0); g_capturing = false; g_mapCapture = false; break;
    case ID_MAP_VBTN: { const Mapping& m = g_cfg.map[g_sel]; if (m.type != MAP_VBTN) SetMap(MAP_VBTN, g_sel < SRC_BUTTONS ? g_sel + 1 : 1); g_capturing = false; g_mapCapture = false; break; }
    case ID_MAP_MINUS: case ID_MAP_PLUS: {
        const Mapping& m = g_cfg.map[g_sel]; int v = m.type == MAP_VBTN ? m.val : (g_sel < SRC_BUTTONS ? g_sel + 1 : 1);
        v += id == ID_MAP_PLUS ? 1 : -1; if (v < 1) v = 32; if (v > 32) v = 1; SetMap(MAP_VBTN, v); break; }
    case ID_MAP_KEY: g_capturing = true; g_mapCapture = true; break;
    case ID_MAP_RESETALL: for (auto& m : g_cfg.map) m = Mapping(); SaveConfig(); Toast("All buttons reset to default"); break;
    case ID_OPEN_FOLDER: OpenUrl("file://" + g_stateDir); break;
    case ID_OPEN_LOG: { std::string p = g_stateDir + "/AnyWheel.log"; if (!FileExists(p)) Log("log opened"); OpenUrl("file://" + p); break; }
    case ID_PORT_MINUS: if (g_cfg.telePort > 1024) g_cfg.telePort--; SaveConfig(); break;
    case ID_PORT_PLUS: if (g_cfg.telePort < 65535) g_cfg.telePort++; SaveConfig(); break;
    case ID_REMOTE: SetRemote(!g_cfg.remoteOn); Toast(g_cfg.remoteOn ? "Phone remote on" : "Phone remote off");
        if (g_cfg.remoteOn) std::thread([] { std::string h = FirewallHint(); g_idle_add([](gpointer p) -> gboolean { auto* s = (std::string*)p; g_fwHint = *s; delete s; return G_SOURCE_REMOVE; }, new std::string(h)); }).detach();
        break;
    case ID_NEWPIN: EnsurePin(true); Toast("New pairing code - re-enter it on your phone"); break;
    case ID_CHECKUPD: CheckForUpdates(); break;
    case ID_INSTALLUPD: if (!g_bridgeOn) InstallUpdate(); break;
    case ID_AUTOUPD: g_cfg.autoUpdate = !g_cfg.autoUpdate; SaveConfig(); break;
    case ID_UPDPILL: g_page = P_SETTINGS; break;
    case ID_COPYFIX: gdk_clipboard_set_text(gtk_widget_get_clipboard(g_area), FIX_CMD); Toast("Command copied - paste it into a terminal"); break;
    }
}

static void SliderSet(int id, REAL mx) {
    for (auto& ht : g_hits) if (ht.id == id) {
        int v = (int)std::lround(std::clamp((mx - ht.r.X) / ht.r.Width, 0.0, 1.0) * 100);
        if (id == ID_FFB_SLIDER) g_cfg.ffbStrength = v; else if (id == ID_ROAD_SLIDER) g_cfg.roadDetail = v;
    }
}
static const Hit* HitAt(const PointF& p) { for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) if (it->r.Contains(p)) return &*it; return nullptr; }
static PointF ToLogical(double x, double y) { double s = g_viewScale(); return PointF(x / s, y / s); }

static void UpdateCursor() {
    if (!g_area) return;
    static bool lastHand = false; bool hand = HitAt(g_mouse) != nullptr;
    if (hand != lastHand) { gtk_widget_set_cursor_from_name(g_area, hand ? "pointer" : nullptr); lastHand = hand; }
}
static void OnMotion(GtkEventControllerMotion*, double x, double y, gpointer) {
    g_mouse = ToLogical(x, y);
    if (g_dragId) SliderSet(g_dragId, g_mouse.X);
    UpdateCursor();
}
static void OnLeave(GtkEventControllerMotion*, gpointer) { g_mouse = PointF(-1, -1); UpdateCursor(); }
// one drag gesture handles press, slider dragging and release (a separate click gesture would be
// cancelled as soon as the pointer moves)
static void OnDragBegin(GtkGestureDrag*, double x, double y, gpointer) {
    g_mouseDown = true; g_mouse = ToLogical(x, y);
    const Hit* ht = HitAt(g_mouse); g_pressId = ht ? ht->id : 0;
    if (ht && ht->slider) { g_dragId = ht->id; SliderSet(g_dragId, g_mouse.X); }
    gtk_widget_grab_focus(g_area);
}
static void OnDragUpdate(GtkGestureDrag* d, double dx, double dy, gpointer) {
    double sx, sy; if (!gtk_gesture_drag_get_start_point(d, &sx, &sy)) return;
    g_mouse = ToLogical(sx + dx, sy + dy);
    if (g_dragId) SliderSet(g_dragId, g_mouse.X);
}
static void OnDragEnd(GtkGestureDrag* d, double dx, double dy, gpointer) {
    double sx, sy; if (gtk_gesture_drag_get_start_point(d, &sx, &sy)) g_mouse = ToLogical(sx + dx, sy + dy);
    g_mouseDown = false;
    if (g_dragId) { g_dragId = 0; SaveConfig(); g_pressId = 0; return; }
    const Hit* ht = HitAt(g_mouse);
    if (ht && ht->id == g_pressId) OnClick(ht->id);
    g_pressId = 0;
    gtk_widget_queue_draw(g_area);
}
static gboolean OnKey(GtkEventControllerKey*, guint keyval, guint keycode, GdkModifierType, gpointer) {
    if (!g_capturing) return FALSE;
    if (keyval == GDK_KEY_Escape) { g_capturing = false; g_mapCapture = false; return TRUE; }
    int code = (int)keycode - 8;   // GDK keycodes are evdev codes + 8 on X11 and Wayland
    if (code <= 0 || code > 255) { Toast("That key can't be sent - pick another"); return TRUE; }
    SetMap(MAP_KEY, code); g_capturing = false; g_mapCapture = false;
    Toast(SrcName(g_sel) + " → " + KeyName(code));
    return TRUE;
}

static gboolean UiTimer(gpointer) {
    if (g_step >= 0) SetupTick();
    g_uiWantsInput = (g_page == P_CONTROLS || g_page == P_BUTTONS) && !g_bridgeOn;
    bool phys[SRC_COUNT]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(phys, g_phys, sizeof(phys)); }
    if (g_page == P_BUTTONS && !g_capturing) for (int i = 0; i < SRC_COUNT; i++) if (phys[i] && !g_prevPhys[i]) g_sel = i;
    memcpy(g_prevPhys, phys, sizeof(phys));
    static uint32_t lastProc = 0;
    if (Tick() - lastProc > 1500) {
        lastProc = Tick();
        g_fh6Running = IsFH6Running();
        if (g_fh6Running) g_sawFH6 = true;
        if (g_bridgeOn && g_cfg.autoOff && g_sawFH6 && !g_fh6Running) { TurnOff(); Toast("FH6 closed - bridge turned off"); }
        if (g_launchArmed && g_fh6Running) g_launchArmed = false;
        if (!g_bridgeOn) g_uinputOk = UinputUsable();
    }
    if (g_area) gtk_widget_queue_draw(g_area);
    return G_SOURCE_CONTINUE;
}

static void RequestRestartAfterUpdate() {
    g_idle_add([](gpointer) -> gboolean { if (g_bridgeOn) TurnOff(); g_restart = true; if (g_win) gtk_window_destroy(g_win); return G_SOURCE_REMOVE; }, nullptr);
}

static gboolean OnCloseRequest(GtkWindow*, gpointer) { if (g_bridgeOn) TurnOff(); return FALSE; }

struct PngReader { const unsigned char* p; unsigned int left; };
static cairo_status_t ReadPng(void* c, unsigned char* data, unsigned int len) {
    auto* r = (PngReader*)c; if (len > r->left) return CAIRO_STATUS_READ_ERROR;
    memcpy(data, r->p, len); r->p += len; r->left -= len; return CAIRO_STATUS_SUCCESS;
}

static void OnActivate(GtkApplication* app, gpointer) {
    if (g_win) { gtk_window_present(g_win); return; }   // second launch: show the running app
    PngReader pr{ aw_logo_png, aw_logo_png_len }; g_logo = cairo_image_surface_create_from_png_stream(ReadPng, &pr);
    CreateFonts();
    GtkWidget* win = gtk_application_window_new(app); g_win = GTK_WINDOW(win);
    gtk_window_set_title(g_win, "AnyWheel"); gtk_window_set_default_size(g_win, (int)W, (int)H);
    gtk_window_set_icon_name(g_win, "anywheel");
    GtkWidget* area = gtk_drawing_area_new(); g_area = area;
    gtk_widget_set_focusable(area, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), OnDraw, nullptr, nullptr);
    GtkEventController* mo = gtk_event_controller_motion_new();
    g_signal_connect(mo, "motion", G_CALLBACK(OnMotion), nullptr); g_signal_connect(mo, "leave", G_CALLBACK(OnLeave), nullptr);
    gtk_widget_add_controller(area, mo);
    GtkGesture* drag = gtk_gesture_drag_new(); gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(OnDragBegin), nullptr); g_signal_connect(drag, "drag-update", G_CALLBACK(OnDragUpdate), nullptr);
    g_signal_connect(drag, "drag-end", G_CALLBACK(OnDragEnd), nullptr);
    gtk_widget_add_controller(area, GTK_EVENT_CONTROLLER(drag));
    GtkEventController* key = gtk_event_controller_key_new(); g_signal_connect(key, "key-pressed", G_CALLBACK(OnKey), nullptr);
    gtk_widget_add_controller(win, key);
    gtk_window_set_child(g_win, area);
    g_signal_connect(win, "close-request", G_CALLBACK(OnCloseRequest), nullptr);
    gtk_window_present(g_win);
    gtk_widget_grab_focus(area);

    g_uinputOk = UinputUsable();
    std::thread(Worker).detach(); std::thread(FfbThread).detach(); std::thread(TeleThread).detach();
    std::thread(RemoteThread).detach(); std::thread(DiscoveryThread).detach();
    if (g_cfg.autoUpdate) CheckForUpdates();
    if (g_cfg.remoteOn) std::thread([] { std::string h = FirewallHint(); g_idle_add([](gpointer p) -> gboolean { auto* s = (std::string*)p; g_fwHint = *s; delete s; return G_SOURCE_REMOVE; }, new std::string(h)); }).detach();
    g_timeout_add(33, UiTimer, nullptr);
    Log("AnyWheel %s started", AW_VERSION);
}

int main(int argc, char** argv) {
    std::string home = EnvOr("HOME", ".");
    g_cfgDir = EnvOr("XDG_CONFIG_HOME", home + "/.config") + "/AnyWheel";
    g_stateDir = EnvOr("XDG_STATE_HOME", home + "/.local/state") + "/AnyWheel";
    MkdirP(g_cfgDir); MkdirP(g_stateDir);
    g_iniPath = g_cfgDir + "/AnyWheel.ini";
    LoadConfig();
    if (!FileExists(g_iniPath)) SaveConfig();
    if (g_cfg.fh6Path.empty() || !FileExists(g_cfg.fh6Path)) { g_cfg.fh6Path = FindFH6(); SaveConfig(); }
    if (g_cfg.remoteOn) EnsurePin();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    // ANYWHEEL_RENDER_DIR=dir: draw every page to dir/page-N.png and exit (docs screenshots / UI checks, no window)
    if (const char* rd = getenv("ANYWHEEL_RENDER_DIR")) {
        PngReader pr{ aw_logo_png, aw_logo_png_len }; g_logo = cairo_image_surface_create_from_png_stream(ReadPng, &pr);
        CreateFonts(); g_uinputOk = UinputUsable();
        for (int pg = 0; pg < P_COUNT; pg++) {
            cairo_surface_t* sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)W * 2, (int)H * 2);
            g_cr = cairo_create(sf); cairo_scale(g_cr, 2, 2); g_page = pg; DrawAll(); cairo_destroy(g_cr); g_cr = nullptr;
            cairo_surface_write_to_png(sf, (std::string(rd) + "/page-" + std::to_string(pg) + ".png").c_str()); cairo_surface_destroy(sf);
        }
        return 0;
    }
    // --updated is passed after a self-update; GApplication must not see it
    std::vector<char*> args; for (int i = 0; i < argc; i++) if (strcmp(argv[i], "--updated") != 0) args.push_back(argv[i]);
    GtkApplication* app = gtk_application_new("io.github.calebwilsonit_tech.AnyWheel", G_APPLICATION_CAN_OVERRIDE_APP_ID);
    g_app = G_APPLICATION(app);
    g_signal_connect(app, "activate", G_CALLBACK(OnActivate), nullptr);
    // logout / kill: close cleanly so the wheel is released and the virtual devices are removed
    for (int sig : { SIGTERM, SIGINT, SIGHUP })
        g_unix_signal_add(sig, [](gpointer a) -> gboolean { if (g_win) gtk_window_destroy(g_win); else g_application_quit(G_APPLICATION(a)); return G_SOURCE_REMOVE; }, app);
    int rc = g_application_run(G_APPLICATION(app), (int)args.size(), args.data());
    g_object_unref(app);
    if (g_bridgeOn) TurnOff();
    g_quit = true; SleepMs(150);    // let the threads release the wheel and remove the virtual devices
    if (g_restart) { std::string exe = SelfExe(); char* a[] = { (char*)exe.c_str(), (char*)"--updated", nullptr }; execv(exe.c_str(), a); }
    return rc;
}
