// AnyWheel UI - custom-drawn dark interface (GDI+, immediate-mode widgets).
// Included at the end of main.cpp; uses the bridge core above it.
#include <dwmapi.h>
#include "logo.h"
#include "qr.h"
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "dwmapi.lib")
using namespace Gdiplus;

static const wchar_t* APP_NAME = L"AnyWheel";
static const wchar_t* APP_VERSION = AW_VERSION_W;
static const wchar_t* APP_TAGLINE = L"Wheel bridge for Forza Horizon 6";

// ------------------------------------------------------------------ theme
namespace th {
static const Color bg(255, 15, 17, 21), side(255, 11, 13, 17), card(255, 23, 26, 33), card2(255, 31, 35, 44),
    border(255, 38, 43, 54), text(255, 233, 236, 241), muted(255, 139, 147, 164), dim(255, 91, 99, 117),
    accent(255, 255, 106, 43), accent2(255, 255, 61, 61), green(255, 43, 214, 123), red(255, 255, 77, 79),
    yellow(255, 245, 184, 61), blue(255, 61, 155, 255), white(255, 255, 255, 255);
}
static const REAL W = 960, H = 650, SIDE = 214, CX = 234, CW = 702;   // logical layout (96 dpi units)

// ------------------------------------------------------------------ UI state
enum Page { P_DRIVE, P_FFB, P_CONTROLS, P_BUTTONS, P_PHONE, P_SETTINGS, P_COUNT };
static int g_page = P_DRIVE;
static REAL g_scale = 1.f;
static PointF g_mouse(-1, -1); static bool g_mouseDown = false;
static int g_pressId = 0, g_dragId = 0;
struct Hit { int id; RectF r; bool slider; };
static std::vector<Hit> g_hits;
static int g_sel = 0;                 // selected mapping source on the Buttons page
static bool g_capturing = false;      // waiting for a keyboard key
static std::wstring g_toast; static DWORD g_toastTick = 0;
static bool g_launchArmed = false, g_sawFH6 = false, g_fh6Running = false;
static ULONG_PTR g_gdipToken;
static Font *fTitle, *fH2, *fBody, *fBodyB, *fSmall, *fTiny, *fBig, *fIcon, *fIconBig, *fBrand, *fMono;
static bool g_prevPhys[SRC_COUNT];
static bool g_preview = false;   // render-only preview build (no hardware)
static HANDLE g_single = nullptr;

enum {
    ID_NAV = 100, ID_POWER = 200, ID_LAUNCH, ID_AUTOOFF, ID_FFB_SLIDER, ID_ROAD_SLIDER, ID_INVERT, ID_REARM, ID_SETUP, ID_SKIP,
    ID_CANCEL_SETUP, ID_MAP_MINUS, ID_MAP_PLUS, ID_MAP_KEY, ID_MAP_DEFAULT, ID_MAP_NONE, ID_MAP_VBTN, ID_MAP_RESETALL,
    ID_OPEN_FOLDER, ID_OPEN_LOG, ID_PORT_MINUS, ID_PORT_PLUS, ID_REMOTE, ID_NEWPIN, ID_CHECKUPD, ID_INSTALLUPD, ID_AUTOUPD,
    ID_GETVJOY, ID_GETHIDHIDE, ID_UPDPILL, ID_SRC = 300, ID_HELPER = 320, ID_ROW = 400
};

static void Toast(const std::wstring& s) { g_toast = s; g_toastTick = GetTickCount(); }

// ------------------------------------------------------------------ bridge control (from the old UI)
static bool g_vjoyOk = true, g_hidhideOk = true;
static void TurnOn() {
    if (g_bridgeOn) return;
    if (!g_vjoyOk || !g_hidhideOk) { Toast(L"Install vJoy and HidHide first (see the Drive page)"); return; }
    if (g_cfg.fh6Path.empty() || !FileExists(g_cfg.fh6Path)) { g_cfg.fh6Path = FindFH6(); SaveConfig(); }
    if (IsProcessRunning(L"forzahorizon6.exe"))
        Toast(L"FH6 is already running - restart it so it picks up the virtual wheel");
    SetCursor(LoadCursor(nullptr, IDC_WAIT));
    if (!g_preview) SetHidden(true);
    g_ffbMuted = false;
    g_bridgeOn = true;
    Log(L"bridge ON");
}
static void TurnOff() {
    if (!g_bridgeOn) return;
    g_bridgeOn = false;
    SetCursor(LoadCursor(nullptr, IDC_WAIT));
    Sleep(100);
    if (!g_preview) SetHidden(false);
    g_launchArmed = false; g_sawFH6 = false;
    Log(L"bridge OFF");
}

// setup wizard
static int g_step = -1; static DWORD g_stepT = 0; static LONG g_rest[8], g_min[8], g_max[8]; static int g_found = -1; static bool g_waitRelease = false;
static const wchar_t* STEP_TITLE[] = { L"Hands off", L"Turn the wheel", L"Throttle", L"Brake", L"Clutch" };
static const wchar_t* STEP_TEXT[] = {
    L"Let go of the wheel and pedals for a moment...",
    L"Turn the wheel fully LEFT, then fully RIGHT",
    L"Press the THROTTLE all the way down, then release",
    L"Press the BRAKE all the way down, then release",
    L"Press the CLUTCH all the way down, then release - or click Skip",
};
static void StartSetup() { g_setupActive = true; g_step = 0; g_stepT = GetTickCount(); g_found = -1; g_waitRelease = false; }
static void EndSetup(bool saved) {
    g_step = -1; g_setupActive = false;
    if (saved) { g_cfg.configured = 1; SaveConfig(); Toast(L"Wheel & pedals saved"); }
}
static bool AxisUsed(int a, int upto) { for (int f = 0; f < upto; f++) if (g_cfg.axis[f] == a) return true; return false; }
static void SetupTick() {
    if (g_step < 0) return;
    LONG raw[8]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(raw, g_raw, sizeof(raw)); }
    DWORD el = GetTickCount() - g_stepT;
    switch (g_step) {
    case 0:
        if (el > 1800 && g_dev) { memcpy(g_rest, raw, sizeof(raw)); memcpy(g_min, raw, sizeof(raw)); memcpy(g_max, raw, sizeof(raw)); g_step = 1; g_stepT = GetTickCount(); }
        break;
    case 1: {
        int best = -1; LONG bestR = 0;
        for (int a = 0; a < 8; a++) { g_min[a] = std::min(g_min[a], raw[a]); g_max[a] = std::max(g_max[a], raw[a]); LONG r = g_max[a] - g_min[a]; if (r > bestR) { bestR = r; best = a; } }
        if (bestR > 22000) { g_cfg.axis[F_STEER] = best; g_cfg.invert[F_STEER] = 0; g_step = 2; g_stepT = GetTickCount(); g_found = -1; g_waitRelease = false; memcpy(g_rest, raw, sizeof(raw)); g_rest[best] = 16384; }
        break; }
    default: {
        int f = g_step - 1;
        if (!g_waitRelease) {
            for (int a = 0; a < 8; a++) {
                if (AxisUsed(a, f)) continue;
                if (labs(raw[a] - g_rest[a]) > 18000) { g_found = a; g_cfg.axis[f] = a; g_cfg.invert[f] = raw[a] < g_rest[a] ? 1 : 0; g_waitRelease = true; break; }
            }
        } else if (labs(raw[g_found] - g_rest[g_found]) < 4000) {
            g_step++; g_stepT = GetTickCount(); g_waitRelease = false; g_found = -1;
            if (g_step > 4) { EndSetup(true); return; }
        }
        break; }
    }
}

// ------------------------------------------------------------------ drawing helpers
static RectF R(REAL x, REAL y, REAL w, REAL h) { return RectF(x, y, w, h); }
static bool Over(const RectF& r) { return r.Contains(g_mouse); }
static void AddHit(int id, const RectF& r, bool slider = false) { g_hits.push_back({ id, r, slider }); }
static void FillRR(Graphics& g, const RectF& r, REAL rad, const Color& c) {
    GraphicsPath p; logo::RoundRectPath(p, r.X, r.Y, r.Width, r.Height, std::min(rad, std::min(r.Width, r.Height) / 2)); SolidBrush b(c); g.FillPath(&b, &p);
}
static void StrokeRR(Graphics& g, const RectF& r, REAL rad, const Color& c, REAL w = 1) {
    GraphicsPath p; logo::RoundRectPath(p, r.X, r.Y, r.Width, r.Height, std::min(rad, std::min(r.Width, r.Height) / 2)); Pen pen(c, w); g.DrawPath(&pen, &p);
}
enum Al { AL_L, AL_C, AL_R };
static void Txt(Graphics& g, const std::wstring& s, const RectF& r, Font* f, const Color& c, Al al = AL_L, bool vcenter = true) {
    StringFormat sf; sf.SetAlignment(al == AL_L ? StringAlignmentNear : al == AL_C ? StringAlignmentCenter : StringAlignmentFar);
    sf.SetLineAlignment(vcenter ? StringAlignmentCenter : StringAlignmentNear); sf.SetTrimming(StringTrimmingEllipsisCharacter);
    SolidBrush b(c); g.DrawString(s.c_str(), -1, f, r, &sf, &b);
}
static Color Mix(const Color& a, const Color& b, REAL t) {
    return Color((BYTE)(a.GetA() + (b.GetA() - a.GetA()) * t), (BYTE)(a.GetR() + (b.GetR() - a.GetR()) * t),
        (BYTE)(a.GetG() + (b.GetG() - a.GetG()) * t), (BYTE)(a.GetB() + (b.GetB() - a.GetB()) * t));
}
static Color Alpha(const Color& c, BYTE a) { return Color(a, c.GetR(), c.GetG(), c.GetB()); }

static void Card(Graphics& g, const RectF& r, const wchar_t* title = nullptr) {
    FillRR(g, r, 14, th::card); StrokeRR(g, r, 14, th::border);
    if (title) Txt(g, title, R(r.X + 20, r.Y + 14, r.Width - 40, 22), fH2, th::text);
}

enum BtnStyle { B_PRIMARY, B_SECONDARY, B_GHOST, B_DANGER };
static void Button(Graphics& g, int id, const RectF& r, const std::wstring& label, BtnStyle st = B_SECONDARY, bool enabled = true, const wchar_t* icon = nullptr) {
    bool hov = enabled && Over(r), down = hov && g_mouseDown && g_pressId == id;
    Color fill, fg = th::text;
    switch (st) {
    case B_PRIMARY: fill = enabled ? th::accent : th::card2; fg = enabled ? th::white : th::dim; if (hov) fill = Mix(fill, th::white, 0.12f); if (down) fill = Mix(th::accent, Color(255, 0, 0, 0), 0.15f); break;
    case B_DANGER: fill = hov ? Mix(th::red, th::white, 0.1f) : th::red; fg = th::white; break;
    case B_GHOST: fill = hov ? th::card2 : Alpha(th::card2, 0); fg = enabled ? th::muted : th::dim; break;
    default: fill = hov ? Mix(th::card2, th::white, 0.06f) : th::card2; if (!enabled) fg = th::dim; break;
    }
    if (st == B_PRIMARY && enabled) {   // gradient for the main call to action
        GraphicsPath p; logo::RoundRectPath(p, r.X, r.Y, r.Width, r.Height, 10);
        LinearGradientBrush lg(PointF(r.X, r.Y), PointF(r.X + r.Width, r.Y + r.Height), hov ? Mix(th::accent, th::white, 0.1f) : th::accent, th::accent2);
        g.FillPath(&lg, &p);
    } else FillRR(g, r, 10, fill);
    if (st == B_SECONDARY) StrokeRR(g, r, 10, th::border);
    if (icon) {
        RectF ir = R(r.X + 14, r.Y, 20, r.Height);
        Txt(g, icon, ir, fIcon, fg, AL_C);
        Txt(g, label, R(r.X + 38, r.Y, r.Width - 48, r.Height), st == B_PRIMARY ? fBodyB : fBody, fg, AL_L);
    } else Txt(g, label, r, st == B_PRIMARY ? fBodyB : fBody, fg, AL_C);
    if (enabled) AddHit(id, r);
}

static void Toggle(Graphics& g, int id, REAL x, REAL y, bool on) {
    RectF r = R(x, y, 44, 24); bool hov = Over(r);
    FillRR(g, r, 12, on ? th::accent : (hov ? Mix(th::card2, th::white, 0.08f) : th::card2));
    if (!on) StrokeRR(g, r, 12, th::border);
    SolidBrush k(th::white); REAL kx = on ? x + 23 : x + 3;
    g.FillEllipse(&k, kx, y + 3, 18.f, 18.f);
    AddHit(id, r);
}

static void Slider(Graphics& g, int id, const RectF& r, int value, int maxv) {
    REAL t = (REAL)value / maxv; REAL cy = r.Y + r.Height / 2;
    FillRR(g, R(r.X, cy - 3, r.Width, 6), 3, th::card2);
    GraphicsPath p; logo::RoundRectPath(p, r.X, cy - 3, std::max(6.f, r.Width * t), 6, 3);
    LinearGradientBrush lg(PointF(r.X, cy), PointF(r.X + r.Width, cy), th::accent, th::accent2); g.FillPath(&lg, &p);
    bool act = Over(r) || g_dragId == id;
    REAL kr = act ? 10.f : 8.f; SolidBrush k(th::white);
    if (act) { SolidBrush glow(Alpha(th::accent, 60)); g.FillEllipse(&glow, r.X + r.Width * t - 16, cy - 16, 32.f, 32.f); }
    g.FillEllipse(&k, r.X + r.Width * t - kr, cy - kr, kr * 2, kr * 2);
    AddHit(id, r, true);
}

static void Segmented(Graphics& g, int idBase, const RectF& r, const wchar_t* const* opts, int n, int sel) {
    FillRR(g, r, 10, th::bg); StrokeRR(g, r, 10, th::border);
    REAL w = (r.Width - 8) / n;
    for (int i = 0; i < n; i++) {
        RectF s = R(r.X + 4 + i * w, r.Y + 4, w, r.Height - 8);
        if (i == sel) { FillRR(g, s, 8, th::card2); StrokeRR(g, s, 8, Alpha(th::accent, 160)); }
        else if (Over(s)) FillRR(g, s, 8, Alpha(th::card2, 140));
        Txt(g, opts[i], s, i == sel ? fBodyB : fBody, i == sel ? th::text : th::muted, AL_C);
        AddHit(idBase + i, s);
    }
}

static void Dot(Graphics& g, REAL x, REAL y, const Color& c, bool glow = true) {
    if (glow) { SolidBrush gb(Alpha(c, 50)); g.FillEllipse(&gb, x - 6, y - 6, 12.f, 12.f); }
    SolidBrush b(c); g.FillEllipse(&b, x - 3.5f, y - 3.5f, 7.f, 7.f);
}

static void StatusRow(Graphics& g, REAL x, REAL y, REAL w, const wchar_t* label, const std::wstring& value, const Color& c) {
    Dot(g, x + 6, y + 13, c);
    Txt(g, label, R(x + 20, y, 150, 26), fBody, th::muted);
    Txt(g, value, R(x + 150, y, w - 150, 26), fBody, th::text, AL_R);
}

static void HBar(Graphics& g, const RectF& r, REAL t, const Color& c) {
    FillRR(g, r, r.Height / 2, th::card2);
    t = std::max(0.f, std::min(1.f, t));
    if (t > 0.005f) FillRR(g, R(r.X, r.Y, std::max(r.Height, r.Width * t), r.Height), r.Height / 2, c);
}

// key name for a virtual-key code
static std::wstring KeyName(int vk) {
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    LONG lp = (LONG)((sc & 0xFF) << 16); if (sc & 0xFF00) lp |= (1 << 24);
    wchar_t b[64] = {}; if (GetKeyNameTextW(lp, b, 64) > 0) return b;
    wchar_t f[16]; swprintf_s(f, L"Key %d", vk); return f;
}
static std::wstring SrcName(int i) { if (i < SRC_BUTTONS) return L"Button " + std::to_wstring(i + 1); return POV_NAMES[i - SRC_POV0]; }
static std::wstring SrcShort(int i) { if (i < SRC_BUTTONS) return std::to_wstring(i + 1); const wchar_t* a[] = { L"\u2191", L"\u2192", L"\u2193", L"\u2190" }; return a[i - SRC_POV0]; }
static std::wstring MapText(int i) {
    const Mapping& m = g_cfg.map[i];
    switch (m.type) {
    case MAP_NONE: return L"Disabled";
    case MAP_VBTN: return L"Virtual button " + std::to_wstring(m.val);
    case MAP_KEY: return L"Key: " + KeyName(m.val);
    default: return i < SRC_BUTTONS ? L"Default (button " + std::to_wstring(i + 1) + L")" : L"Default (D-pad)";
    }
}

// ------------------------------------------------------------------ pages
static void Header(Graphics& g, const wchar_t* title, const std::wstring& sub) {
    Txt(g, title, R(CX, 22, CW, 34), fTitle, th::text);
    Txt(g, sub, R(CX, 56, CW, 22), fBody, th::muted);
}

static void PageDrive(Graphics& g) {
    bool on = g_bridgeOn;
    Header(g, L"Drive", on ? L"The bridge is on. Forza Horizon 6 sees only the clean virtual wheel."
                           : L"The bridge is off. Your wheel works normally in every game.");
    // --- power card
    RectF pc = R(CX, 96, 300, 318); Card(g, pc);
    REAL cx = pc.X + 150, cy = pc.Y + 112, rad = 64;
    RectF pr = R(cx - rad, cy - rad, rad * 2, rad * 2); bool hov = Over(pr);
    Color ring = on ? th::green : (hov ? th::muted : th::dim);
    if (on) { for (int i = 3; i >= 1; i--) { SolidBrush gl(Alpha(th::green, (BYTE)(14 * i))); REAL e = 6.f * i; g.FillEllipse(&gl, pr.X - e, pr.Y - e, pr.Width + 2 * e, pr.Height + 2 * e); } }
    SolidBrush pb(hov ? th::card2 : th::bg); g.FillEllipse(&pb, pr);
    Pen rp(ring, 4); g.DrawEllipse(&rp, pr);
    Txt(g, L"\uE7E8", pr, fIconBig, ring, AL_C);
    AddHit(ID_POWER, pr);
    Txt(g, on ? L"BRIDGE ON" : L"BRIDGE OFF", R(pc.X, pc.Y + 188, 300, 26), fBig, on ? th::green : th::text, AL_C);
    Txt(g, on ? L"Click to turn off" : L"Click to turn on", R(pc.X, pc.Y + 214, 300, 20), fSmall, th::muted, AL_C);
    bool canLaunch = !g_fh6Running;
    Button(g, ID_LAUNCH, R(pc.X + 20, pc.Y + 248, 260, 46), g_fh6Running ? L"Forza Horizon 6 is running" : L"Launch Forza Horizon 6", B_PRIMARY, canLaunch, L"\uE768");

    // --- status card
    RectF sc = R(CX + 316, 96, CW - 316, 318); Card(g, sc, L"System");
    std::wstring ws, vs; { std::lock_guard<std::mutex> l(g_stateMx); ws = g_wheelStatus; vs = g_vjoyStatus; }
    bool wheelOk = g_dev != nullptr;
    Tele t; DWORD tt; { std::lock_guard<std::mutex> l(g_teleMx); t = g_tele; tt = g_teleTick; }
    bool teleLive = tt && GetTickCount() - tt < 1000;
    REAL x = sc.X + 20, w = sc.Width - 40, y = sc.Y + 50;
    StatusRow(g, x, y, w, L"Wheel", wheelOk ? (g_devHasFfb ? L"PXN V99 connected" : L"Connected, no force feedback") : (on ? L"Not found" : L"Released (bridge off)"),
        wheelOk ? (g_devHasFfb ? th::green : th::yellow) : (on ? th::red : th::dim)); y += 36;
    StatusRow(g, x, y, w, L"Virtual wheel", g_vjOwned ? L"Active" : (on ? L"Starting..." : L"Idle"), g_vjOwned ? th::green : th::dim); y += 36;
    StatusRow(g, x, y, w, L"Hidden from FH6", on ? L"Yes" : L"No", on ? th::green : th::dim); y += 36;
    wchar_t tb[96];
    if (!g_teleErr.empty()) swprintf_s(tb, L"Error: %s", g_teleErr.c_str());
    else if (teleLive) swprintf_s(tb, L"%d/s  \u2022  %s  \u2022  %.0f km/h", g_teleRate.load(), t.raceOn ? L"driving" : L"menu", t.speed * 3.6f);
    else swprintf_s(tb, L"Waiting for Data Out");
    StatusRow(g, x, y, w, L"Telemetry", tb, !g_teleErr.empty() ? th::red : teleLive ? th::green : th::dim); y += 36;
    const wchar_t* src[] = { L"-", L"From FH6", L"Generated from telemetry", L"Basic centring" };
    int si = std::min(3, std::max(0, g_srcShown.load()));
    StatusRow(g, x, y, w, L"Force feedback", g_ffbMuted ? L"Muted by safety" : src[si], g_ffbMuted ? th::red : si == 0 ? th::dim : th::green); y += 36;
    // auto-off toggle
    g.DrawLine(&Pen(th::border, 1), x, y + 8, x + w, y + 8);
    Txt(g, L"Turn off automatically when FH6 closes", R(x, y + 18, w - 56, 28), fBody, th::text);
    Toggle(g, ID_AUTOOFF, x + w - 44, y + 20, g_cfg.autoOff != 0);

    // --- update pill
    if (g_updState == UPD_AVAILABLE) {
        std::string lat; { std::lock_guard<std::mutex> l(g_updMx); lat = g_updLatest; }
        RectF up = R(CX + CW - 210, 26, 210, 32); bool uh = Over(up);
        FillRR(g, up, 16, uh ? Alpha(th::accent, 70) : Alpha(th::accent, 40)); StrokeRR(g, up, 16, Alpha(th::accent, 160));
        Txt(g, L"\uE896", R(up.X + 10, up.Y, 20, up.Height), fIcon, th::accent, AL_C);
        Txt(g, L"Update " + std::wstring(lat.begin(), lat.end()) + L" available", R(up.X + 34, up.Y, up.Width - 40, up.Height), fSmall, th::text);
        AddHit(ID_UPDPILL, up);
    }
    // --- missing drivers (fresh installs)
    if (!g_vjoyOk || !g_hidhideOk) {
        RectF rc = R(CX, 430, CW, 198); Card(g, rc, L"One-time setup needed");
        Txt(g, L"AnyWheel needs two free drivers. Install them, restart Windows, then reopen AnyWheel.", R(rc.X + 20, rc.Y + 44, rc.Width - 40, 22), fSmall, th::muted);
        Dot(g, rc.X + 26, rc.Y + 95, g_vjoyOk ? th::green : th::red);
        Txt(g, L"vJoy - creates the virtual wheel", R(rc.X + 40, rc.Y + 82, 300, 26), fBody, th::text);
        if (!g_vjoyOk) Button(g, ID_GETVJOY, R(rc.X + rc.Width - 200, rc.Y + 76, 180, 36), L"Get vJoy", B_PRIMARY, true, L"\uE896");
        else Txt(g, L"Installed", R(rc.X + rc.Width - 200, rc.Y + 76, 180, 36), fBody, th::green, AL_C);
        Dot(g, rc.X + 26, rc.Y + 145, g_hidhideOk ? th::green : th::red);
        Txt(g, L"HidHide - hides the real wheel from FH6", R(rc.X + 40, rc.Y + 132, 340, 26), fBody, th::text);
        if (!g_hidhideOk) Button(g, ID_GETHIDHIDE, R(rc.X + rc.Width - 200, rc.Y + 126, 180, 36), L"Get HidHide", B_PRIMARY, true, L"\uE896");
        else Txt(g, L"Installed", R(rc.X + rc.Width - 200, rc.Y + 126, 180, 36), fBody, th::green, AL_C);
        return;
    }
    // --- live input card
    RectF lc = R(CX, 430, CW, 198); Card(g, lc, L"Live input");
    LONG out[F_COUNT]; bool phys[SRC_COUNT];
    { std::lock_guard<std::mutex> l(g_stateMx); memcpy(out, g_out, sizeof(out)); memcpy(phys, g_phys, sizeof(phys)); }
    if (!g_dev && !g_preview) {
        Txt(g, on ? L"Waiting for the wheel..." : L"Turn the bridge on (or open Controls) to see live input.", R(lc.X + 20, lc.Y + 50, lc.Width - 40, 120), fBody, th::dim, AL_C);
        return;
    }
    REAL bx = lc.X + 110, bw = lc.Width - 200;
    // steering: centred bar
    Txt(g, L"Steering", R(lc.X + 20, lc.Y + 48, 90, 18), fSmall, th::muted);
    RectF sr = R(bx, lc.Y + 52, bw, 10); FillRR(g, sr, 5, th::card2);
    REAL sv = (out[F_STEER] - 16384) / 16384.f; REAL mid = sr.X + sr.Width / 2;
    REAL a = std::min(mid, mid + sr.Width / 2 * sv), b = std::max(mid, mid + sr.Width / 2 * sv);
    FillRR(g, R(a, sr.Y, std::max(4.f, b - a), sr.Height), 5, th::blue);
    g.FillRectangle(&SolidBrush(th::muted), mid - 1, sr.Y - 4, 2.f, sr.Height + 8);
    wchar_t pv[32]; swprintf_s(pv, L"%+.0f%%", sv * 100); Txt(g, pv, R(bx + bw + 10, lc.Y + 46, 70, 22), fSmall, th::text);
    const wchar_t* names[] = { L"Throttle", L"Brake", L"Clutch" }; const Color cols[] = { th::green, th::red, th::yellow };
    for (int i = 0; i < 3; i++) {
        REAL yy = lc.Y + 76 + i * 24;
        Txt(g, names[i], R(lc.X + 20, yy - 4, 90, 18), fSmall, th::muted);
        REAL v = out[F_THROTTLE + i] / 32767.f; HBar(g, R(bx, yy, bw, 10), v, cols[i]);
        swprintf_s(pv, L"%.0f%%", v * 100); Txt(g, pv, R(bx + bw + 10, yy - 6, 70, 22), fSmall, th::text);
    }
    // buttons
    int nb = g_wheelButtons; REAL px = lc.X + 20, py = lc.Y + 154;
    for (int i = 0; i < nb + 4; i++) {
        int s = i < nb ? i : SRC_POV0 + (i - nb);
        RectF c = R(px + i * 23.5f, py, 20, 20);
        if (c.X + 20 > lc.X + lc.Width - 16) break;
        FillRR(g, c, 6, phys[s] ? th::accent : th::card2);
        Txt(g, SrcShort(s), c, fTiny, phys[s] ? th::white : th::muted, AL_C);
    }
}

static void PageFfb(Graphics& g) {
    Header(g, L"Force feedback", L"Start low on a direct-drive base, then raise it while driving.");
    RectF c = R(CX, 96, CW, 262); Card(g, c, L"Feel");
    REAL x = c.X + 20, w = c.Width - 40, y = c.Y + 54; wchar_t b[64];
    Txt(g, L"Strength", R(x, y, 200, 24), fBody, th::text); swprintf_s(b, L"%d%%", g_cfg.ffbStrength); Txt(g, b, R(x + w - 80, y, 80, 24), fBodyB, th::accent, AL_R);
    Slider(g, ID_FFB_SLIDER, R(x, y + 26, w, 28), g_cfg.ffbStrength, 100); y += 70;
    Txt(g, L"Road detail  (bumps, kerbs, gravel)", R(x, y, 400, 24), fBody, th::text); swprintf_s(b, L"%d%%", g_cfg.roadDetail); Txt(g, b, R(x + w - 80, y, 80, 24), fBodyB, th::accent, AL_R);
    Slider(g, ID_ROAD_SLIDER, R(x, y + 26, w, 28), g_cfg.roadDetail, 100); y += 74;
    Txt(g, L"Reverse direction", R(x, y, 300, 22), fBody, th::text);
    Txt(g, L"Turn on if the wheel pushes into corners instead of back to centre", R(x, y + 20, w - 70, 20), fSmall, th::muted);
    Toggle(g, ID_INVERT, x + w - 44, y + 6, g_cfg.ffbInvert != 0);

    RectF s = R(CX, 374, CW, 136); Card(g, s, L"Source");
    const wchar_t* opts[] = { L"Auto", L"FH6's own", L"Generated" };
    Segmented(g, ID_SRC, R(s.X + 20, s.Y + 48, s.Width - 40, 40), opts, 3, g_cfg.ffbMode);
    const wchar_t* desc[] = {
        L"Uses FH6's force feedback when it sends real forces, otherwise generates it from Data Out telemetry.",
        L"Only what FH6 sends. Can be very light if FH6 doesn't fully support the virtual wheel.",
        L"Always build force feedback from telemetry: weight, grip loss, bumps, kerbs and impacts." };
    Txt(g, desc[g_cfg.ffbMode], R(s.X + 20, s.Y + 94, s.Width - 40, 34), fSmall, th::muted, AL_L, false);

    RectF z = R(CX, 526, CW, 102); Card(g, z, L"Safety");
    Dot(g, z.X + 26, z.Y + 63, g_ffbMuted ? th::red : th::green);
    Txt(g, g_ffbMuted ? L"Muted - the wheel was swinging by itself" : L"Armed - force feedback mutes itself if the wheel starts swinging",
        R(z.X + 40, z.Y + 50, z.Width - 200, 26), fBody, g_ffbMuted ? th::red : th::text);
    if (g_ffbMuted) Button(g, ID_REARM, R(z.X + z.Width - 150, z.Y + 46, 130, 36), L"Re-arm", B_SECONDARY);
    wchar_t st[96]; swprintf_s(st, L"%ld commands from FH6", g_ffbCount.load());
    if (!g_ffbMuted) Txt(g, st, R(z.X + z.Width - 220, z.Y + 50, 200, 26), fSmall, th::dim, AL_R);
}

static void PageControls(Graphics& g) {
    Header(g, L"Controls", L"Wheel and pedal axes, and help for binding them in FH6.");
    RectF c = R(CX, 96, CW, 236); Card(g, c, L"Wheel & pedals");
    LONG out[F_COUNT]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(out, g_out, sizeof(out)); }
    if (g_step >= 0) {
        // wizard overlay
        Txt(g, L"SETUP", R(c.X + 20, c.Y + 52, 200, 18), fSmall, th::accent);
        Txt(g, STEP_TITLE[g_step], R(c.X + 20, c.Y + 70, c.Width - 40, 34), fTitle, th::text);
        std::wstring s = STEP_TEXT[g_step]; if (g_waitRelease) s = L"Got it - now release";
        if (!g_dev && GetTickCount() - g_stepT > 3000) s = L"Wheel not found - is it plugged in and powered?";
        Txt(g, s, R(c.X + 20, c.Y + 106, c.Width - 40, 24), fBody, g_waitRelease ? th::green : th::muted);
        for (int i = 0; i < 5; i++) { RectF d = R(c.X + 20 + i * 30, c.Y + 146, 22, 6); FillRR(g, d, 3, i < g_step ? th::green : i == g_step ? th::accent : th::card2); }
        if (g_step == 4) Button(g, ID_SKIP, R(c.X + c.Width - 300, c.Y + 176, 130, 38), L"Skip (no clutch)");
        Button(g, ID_CANCEL_SETUP, R(c.X + c.Width - 150, c.Y + 176, 130, 38), L"Cancel", B_GHOST);
        return;
    }
    Button(g, ID_SETUP, R(c.X + c.Width - 200, c.Y + 12, 180, 34), L"Run setup wizard", B_SECONDARY, !g_bridgeOn, L"\uE9D9");
    if (g_bridgeOn) Txt(g, L"Turn the bridge off to re-run setup", R(c.X + c.Width - 420, c.Y + 16, 210, 26), fSmall, th::dim, AL_R);
    const Color cols[] = { th::blue, th::green, th::red, th::yellow };
    for (int f = 0; f < F_COUNT; f++) {
        REAL y = c.Y + 60 + f * 40;
        Txt(g, FUNC_NAMES[f], R(c.X + 20, y, 120, 26), fBody, th::text);
        std::wstring ax = g_cfg.axis[f] >= 0 ? std::wstring(L"Axis ") + AXIS_NAMES[g_cfg.axis[f]] + (g_cfg.invert[f] ? L"  (inverted)" : L"") : L"Not used";
        Txt(g, ax, R(c.X + 140, y, 170, 26), fSmall, th::muted);
        REAL v = out[f] / 32767.f;
        if (!g_dev && !g_preview) Txt(g, L"open this page with the wheel connected to see it move", R(c.X + 320, y, c.Width - 340, 26), fSmall, th::dim);
        else if (f == F_STEER) {
            RectF sr = R(c.X + 320, y + 9, c.Width - 340, 8); FillRR(g, sr, 4, th::card2);
            REAL sv = (out[f] - 16384) / 16384.f, mid = sr.X + sr.Width / 2;
            REAL a = std::min(mid, mid + sr.Width / 2 * sv), b = std::max(mid, mid + sr.Width / 2 * sv);
            FillRR(g, R(a, sr.Y, std::max(4.f, b - a), sr.Height), 4, cols[f]);
        } else HBar(g, R(c.X + 320, y + 9, c.Width - 340, 8), v, cols[f]);
    }

    RectF h = R(CX, 348, CW, 280); Card(g, h, L"Mapping helper");
    Txt(g, L"FH6 can grab the wrong axis when you bind controls. Pick the control you are binding - only that one moves, the rest are held still.",
        R(h.X + 20, h.Y + 44, h.Width - 40, 40), fSmall, th::muted, AL_L, false);
    const wchar_t* opts[] = { L"Off", L"Steering", L"Throttle", L"Brake", L"Clutch" };
    Segmented(g, ID_HELPER, R(h.X + 20, h.Y + 90, h.Width - 40, 40), opts, 5, g_helperMode);
    if (g_helperMode != 0) {
        FillRR(g, R(h.X + 20, h.Y + 142, h.Width - 40, 34), 8, Alpha(th::yellow, 30));
        Txt(g, L"Remember to set this back to Off before driving.", R(h.X + 34, h.Y + 142, h.Width - 60, 34), fSmall, th::yellow);
    }
    Txt(g, L"In FH6: Settings \u2192 Controls \u2192 pick the wheel profile, then Advanced to bind. Steering = X, Throttle = Y, Brake = Z, Clutch = X Rotation on the virtual wheel.",
        R(h.X + 20, h.Y + (g_helperMode ? 190.f : 146.f), h.Width - 40, 60), fSmall, th::dim, AL_L, false);
}

static void PageButtons(Graphics& g) {
    Header(g, L"Buttons", L"Send any wheel button or D-pad direction to a virtual button or a keyboard key.");
    bool phys[SRC_COUNT]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(phys, g_phys, sizeof(phys)); }
    int nb = g_wheelButtons;
    std::vector<int> srcs; for (int i = 0; i < nb; i++) srcs.push_back(i); for (int i = 0; i < 4; i++) srcs.push_back(SRC_POV0 + i);
    RectF lc = R(CX, 96, 446, 532); Card(g, lc, L"Wheel inputs");
    Txt(g, g_dev ? L"Press a button on the wheel to jump to it" : L"Connect the wheel to see presses", R(lc.X + 180, lc.Y + 14, lc.Width - 200, 22), fSmall, th::dim, AL_R);
    int rows = (int)(srcs.size() + 1) / 2; REAL rh = std::min(32.f, (lc.Height - 64) / rows), cw = (lc.Width - 48) / 2;
    for (size_t k = 0; k < srcs.size(); k++) {
        int s = srcs[k]; int col = (int)k / rows, row = (int)k % rows;
        RectF r = R(lc.X + 16 + col * (cw + 16), lc.Y + 50 + row * rh, cw, rh - 4);
        bool sel = s == g_sel, hov = Over(r);
        FillRR(g, r, 8, sel ? th::card2 : hov ? Alpha(th::card2, 150) : Alpha(th::card2, 0));
        if (sel) StrokeRR(g, r, 8, Alpha(th::accent, 180));
        RectF chip = R(r.X + 6, r.Y + (r.Height - 20) / 2, 26, 20);
        FillRR(g, chip, 6, phys[s] ? th::accent : th::bg);
        Txt(g, SrcShort(s), chip, fTiny, phys[s] ? th::white : th::muted, AL_C);
        const Mapping& m = g_cfg.map[s];
        std::wstring t = m.type == MAP_DEFAULT ? L"Default" : m.type == MAP_NONE ? L"Off" : m.type == MAP_VBTN ? L"\u2192 Btn " + std::to_wstring(m.val) : L"\u2192 " + KeyName(m.val);
        Txt(g, t, R(r.X + 40, r.Y, r.Width - 46, r.Height), fSmall, m.type == MAP_DEFAULT ? th::muted : m.type == MAP_NONE ? th::dim : th::accent);
        AddHit(ID_ROW + s, r);
    }

    RectF ec = R(CX + 462, 96, CW - 462, 532); Card(g, ec);
    REAL x = ec.X + 20, w = ec.Width - 40, y = ec.Y + 18;
    Txt(g, L"EDITING", R(x, y, w, 18), fSmall, th::accent); y += 18;
    Txt(g, SrcName(g_sel), R(x, y, w, 34), fTitle, th::text); y += 38;
    Txt(g, MapText(g_sel), R(x, y, w, 20), fSmall, th::muted); y += 34;
    const Mapping& m = g_cfg.map[g_sel];
    auto opt = [&](int id, const wchar_t* label, bool selected, REAL hgt) {
        RectF r = R(x, y, w, hgt); bool hov = Over(r);
        FillRR(g, r, 10, selected ? th::card2 : hov ? Alpha(th::card2, 150) : th::bg);
        StrokeRR(g, r, 10, selected ? th::accent : th::border);
        SolidBrush rb(selected ? th::accent : th::dim); g.FillEllipse(&rb, r.X + 12, r.Y + 15, 10.f, 10.f);
        Txt(g, label, R(r.X + 32, r.Y, r.Width - 40, 40), fBody, th::text);
        AddHit(id, R(r.X, r.Y, r.Width, 40)); y += hgt + 10;
        return r;
    };
    opt(ID_MAP_DEFAULT, g_sel < SRC_BUTTONS ? L"Default (same button)" : L"Default (D-pad)", m.type == MAP_DEFAULT, 40);
    RectF vr = opt(ID_MAP_VBTN, L"Virtual button", m.type == MAP_VBTN, 76);
    {
        int v = m.type == MAP_VBTN ? m.val : (g_sel < SRC_BUTTONS ? g_sel + 1 : 1);
        Button(g, ID_MAP_MINUS, R(vr.X + 32, vr.Y + 40, 34, 28), L"\u2212");
        Txt(g, std::to_wstring(v), R(vr.X + 70, vr.Y + 40, 50, 28), fBodyB, m.type == MAP_VBTN ? th::accent : th::muted, AL_C);
        Button(g, ID_MAP_PLUS, R(vr.X + 124, vr.Y + 40, 34, 28), L"+");
        Txt(g, L"of 32", R(vr.X + 164, vr.Y + 40, 60, 28), fSmall, th::dim);
    }
    RectF kr = opt(ID_MAP_KEY, L"Keyboard key", m.type == MAP_KEY || g_capturing, 76);
    {
        std::wstring kt = g_capturing ? L"Press a key...  (Esc cancels)" : m.type == MAP_KEY ? KeyName(m.val) : L"Click to assign";
        RectF kb = R(kr.X + 32, kr.Y + 40, kr.Width - 44, 28);
        FillRR(g, kb, 6, g_capturing ? Alpha(th::accent, 40) : th::bg); StrokeRR(g, kb, 6, g_capturing ? th::accent : th::border);
        Txt(g, kt, kb, fSmall, g_capturing ? th::accent : th::text, AL_C);
    }
    opt(ID_MAP_NONE, L"Disabled", m.type == MAP_NONE, 40);
    Txt(g, L"Keys are sent only while the bridge is on, so you can map horn, photo mode, map or rewind to wheel buttons.",
        R(x, y + 4, w, 80), fSmall, th::dim, AL_L, false);
    Button(g, ID_MAP_RESETALL, R(x, ec.Y + ec.Height - 54, w, 38), L"Reset all to default", B_GHOST);
}

static void PageSettings(Graphics& g) {
    Header(g, L"Settings", L"Game connection, updates, files and about.");
    RectF c = R(CX, 96, CW, 176); Card(g, c, L"Forza Horizon 6 - Data Out");
    Txt(g, L"In FH6 Settings find Data Out (FH5 had it under HUD and Gameplay) and set:", R(c.X + 20, c.Y + 44, c.Width - 40, 22), fSmall, th::muted);
    const wchar_t* k[] = { L"Data Out", L"IP address", L"Port" };
    wchar_t port[16]; swprintf_s(port, L"%d", g_cfg.telePort);
    const wchar_t* v[] = { L"ON", L"127.0.0.1", port };
    for (int i = 0; i < 3; i++) {
        REAL x = c.X + 20 + i * 222, y = c.Y + 74;
        Txt(g, k[i], R(x, y, 200, 20), fSmall, th::muted);
        RectF vb = R(x, y + 22, 200, 32); FillRR(g, vb, 8, th::bg); StrokeRR(g, vb, 8, th::border);
        Txt(g, v[i], vb, fMono, th::accent, AL_C);
    }
    Button(g, ID_PORT_MINUS, R(c.X + 494, c.Y + 132, 30, 28), L"−");
    Button(g, ID_PORT_PLUS, R(c.X + 528, c.Y + 132, 30, 28), L"+");
    Txt(g, L"restart to apply", R(c.X + 564, c.Y + 132, 120, 28), fTiny, th::dim);
    std::wstring fp = L"Game: " + (g_cfg.fh6Path.empty() ? std::wstring(L"not found") : g_cfg.fh6Path);
    Txt(g, fp, R(c.X + 20, c.Y + 132, 460, 28), fTiny, th::dim);

    // --- updates
    RectF u = R(CX, 288, CW, 132); Card(g, u, L"Updates");
    int st = g_updState; std::string latest; std::wstring uerr;
    { std::lock_guard<std::mutex> l(g_updMx); latest = g_updLatest; uerr = g_updErr; }
    std::wstring lw(latest.begin(), latest.end()), msg; Color mc = th::muted;
    switch (st) {
    case UPD_CHECKING: msg = L"Checking GitHub for a newer version..."; break;
    case UPD_CURRENT: msg = L"You're up to date"; mc = th::green; break;
    case UPD_AVAILABLE: msg = L"Version " + lw + L" is available" + (g_bridgeOn ? L" - turn the bridge off to install" : L""); mc = th::accent; break;
    case UPD_DOWNLOADING: msg = L"Downloading update... " + std::to_wstring(g_updProgress.load()) + L"%"; mc = th::accent; break;
    case UPD_ERROR: msg = L"Couldn't check: " + uerr; mc = th::yellow; break;
    default: msg = L"Not checked yet"; break;
    }
    Txt(g, std::wstring(L"Installed: ") + APP_VERSION, R(u.X + 20, u.Y + 46, 300, 22), fBody, th::text);
    Dot(g, u.X + 26, u.Y + 85, mc); Txt(g, msg, R(u.X + 40, u.Y + 72, 380, 26), fSmall, mc);
    if (st == UPD_AVAILABLE) Button(g, ID_INSTALLUPD, R(u.X + u.Width - 200, u.Y + 44, 180, 38), L"Install " + lw, B_PRIMARY, !g_bridgeOn, L"");
    else Button(g, ID_CHECKUPD, R(u.X + u.Width - 200, u.Y + 44, 180, 38), L"Check now", B_SECONDARY, st != UPD_CHECKING && st != UPD_DOWNLOADING, L"");

    Txt(g, L"Check automatically on start", R(u.X + u.Width - 290, u.Y + 94, 220, 26), fSmall, th::muted, AL_R);
    Toggle(g, ID_AUTOUPD, u.X + u.Width - 64, u.Y + 95, g_cfg.autoUpdate != 0);

    // --- files
    RectF f = R(CX, 436, CW, 84); Card(g, f);
    Button(g, ID_OPEN_FOLDER, R(f.X + 20, f.Y + 22, 160, 38), L"App folder", B_SECONDARY, true, L"");
    Button(g, ID_OPEN_LOG, R(f.X + 190, f.Y + 22, 130, 38), L"Open log", B_SECONDARY, true, L"");
    Txt(g, L"To undo: turn the bridge off, verify FH6 in Steam, uninstall vJoy and HidHide.", R(f.X + 336, f.Y + 16, f.Width - 352, 52), fTiny, th::dim, AL_L);

    // --- about
    RectF a = R(CX, 536, CW, 92); Card(g, a);
    logo::Draw(g, a.X + 18, a.Y + 14, 64);
    Txt(g, APP_NAME, R(a.X + 98, a.Y + 16, 300, 30), fBig, th::text);
    Txt(g, std::wstring(L"Version ") + APP_VERSION + L"  •  " + APP_TAGLINE + L"  •  github.com/" + GH_REPO, R(a.X + 98, a.Y + 46, a.Width - 116, 22), fSmall, th::muted);
}

// QR drawing (cached)
static void DrawQr(Graphics& g, const RectF& r, const std::string& text) {
    static std::string cachedText; static qr::Code code;
    if (cachedText != text) { code = qr::Encode(text); cachedText = text; }
    FillRR(g, r, 14, th::white);
    if (!code.size) return;
    REAL quiet = 3, m = std::floor(r.Width / (code.size + quiet * 2));
    REAL off = (r.Width - m * code.size) / 2;
    SolidBrush dark(Color(255, 12, 14, 20));
    SmoothingMode sm = g.GetSmoothingMode(); g.SetSmoothingMode(SmoothingModeNone);
    for (int y = 0; y < code.size; y++) for (int x = 0; x < code.size; x++)
        if (code.at(x, y)) g.FillRectangle(&dark, r.X + off + x * m, r.Y + off + y * m, m + 0.2f, m + 0.2f);
    g.SetSmoothingMode(sm);
}

static void PagePhone(Graphics& g) {
    Header(g, L"Phone", L"Monitor and change AnyWheel from your Android phone on the same Wi-Fi.");
    bool on = g_cfg.remoteOn != 0;
    RectF c = R(CX, 96, CW, 228); Card(g, c, L"Phone remote");
    Txt(g, on ? L"On - your phone can connect" : L"Off - turn on to pair your phone", R(c.X + 20, c.Y + 44, 400, 22), fBody, on ? th::green : th::muted);
    Toggle(g, ID_REMOTE, c.X + c.Width - 64, c.Y + 16, on);
    if (on) {
        // pairing code
        Txt(g, L"PAIRING CODE", R(c.X + 20, c.Y + 78, 200, 18), fTiny, th::muted);
        std::wstring pin = g_cfg.pin.size() == 6 ? g_cfg.pin.substr(0, 3) + L" " + g_cfg.pin.substr(3) : g_cfg.pin;
        RectF pb = R(c.X + 20, c.Y + 98, 220, 56); FillRR(g, pb, 12, th::bg); StrokeRR(g, pb, 12, Alpha(th::accent, 160));
        Txt(g, pin, pb, fTitle, th::accent, AL_C);
        Button(g, ID_NEWPIN, R(c.X + 20, c.Y + 166, 220, 34), L"New code", B_GHOST, true, L"");
        // addresses + status
        REAL x = c.X + 270; Txt(g, L"ADDRESS", R(x, c.Y + 78, 200, 18), fTiny, th::muted);
        auto ips = g_preview ? std::vector<std::wstring>{ L"192.168.1.20" } : LocalIPs(); REAL y = c.Y + 98;
        if (ips.empty()) { Txt(g, L"Not connected to a network", R(x, y, 380, 24), fBody, th::yellow); y += 26; }
        for (size_t i = 0; i < ips.size() && i < 2; i++) { Txt(g, ips[i] + L":" + std::to_wstring(g_cfg.remotePort), R(x, y, 380, 24), fMono, th::text); y += 26; }
        std::string client; DWORD seen; { std::lock_guard<std::mutex> l(g_remoteMx); client = g_remoteClient; seen = g_remoteLastSeen; }
        bool live = seen && GetTickCount() - seen < 3000;
        Dot(g, x + 6, c.Y + 175, !g_remoteErr.empty() ? th::red : live ? th::green : th::dim);
        std::wstring st = !g_remoteErr.empty() ? L"Error: " + g_remoteErr : live ? L"Phone connected (" + std::wstring(client.begin(), client.end()) + L")" : L"Waiting for your phone...";
        Txt(g, st, R(x + 18, c.Y + 162, 400, 26), fSmall, !g_remoteErr.empty() ? th::red : live ? th::green : th::muted);
        Txt(g, L"Only devices on your local network can connect, and only with this code.", R(x, c.Y + 190, 420, 20), fTiny, th::dim);
    } else {
        Txt(g, L"Turning this on starts a small web server for your phone and allows it through Windows Firewall for your local network only. Every request needs a 6-digit pairing code.",
            R(c.X + 20, c.Y + 80, c.Width - 40, 60), fSmall, th::dim, AL_L, false);
    }

    RectF q = R(CX, 340, CW, 288); Card(g, q, L"Get the Android app");
    DrawQr(g, R(q.X + 20, q.Y + 48, 220, 220), APK_URL);
    REAL x = q.X + 266, y = q.Y + 54;
    const wchar_t* steps[] = {
        L"Scan the code with your phone's camera to download AnyWheel.apk",
        L"Open it and allow installs from your browser when Android asks",
        L"Turn on Phone remote above, open the app and tap Find my PC",
        L"Enter the pairing code - done. The app updates itself from GitHub" };
    for (int i = 0; i < 4; i++) {
        RectF n = R(x, y + i * 50, 26, 26); FillRR(g, n, 13, th::card2); Txt(g, std::to_wstring(i + 1), n, fSmall, th::accent, AL_C);
        Txt(g, steps[i], R(x + 38, y + i * 50 - 6, q.Width - 330, 40), fSmall, th::text, AL_L);
    }
    if (on) {
        auto ips = g_preview ? std::vector<std::wstring>{ L"192.168.1.20" } : LocalIPs();
        if (!ips.empty()) Txt(g, L"No app? Open http://" + ips[0] + L":" + std::to_wstring(g_cfg.remotePort) + L" in your phone's browser.", R(x, q.Y + 250, q.Width - 290, 22), fTiny, th::dim);
    }
}

// ------------------------------------------------------------------ phone remote: state + commands
static std::string BuildStateJson() {
    std::string j = "{";
    auto add = [&](const char* k, const std::string& v) { if (j.size() > 1) j += ","; j += "\""; j += k; j += "\":"; j += v; };
    auto b = [](bool v) { return std::string(v ? "true" : "false"); };
    auto num = [](double v) { char t[32]; sprintf_s(t, "%.3f", v); return std::string(t); };
    wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1] = {}; DWORD n = MAX_COMPUTERNAME_LENGTH + 1; GetComputerNameW(pc, &n);
    add("app", "\"AnyWheel\""); add("version", JStr(AW_VERSION)); add("pc", JStr(U8(pc)));
    add("bridge", b(g_bridgeOn)); add("fh6Running", b(g_fh6Running));
    add("wheel", b(g_dev != nullptr)); add("wheelFfb", b(g_devHasFfb)); add("wheelButtons", std::to_string(g_wheelButtons.load()));
    add("vjoy", b(g_vjOwned)); add("hidden", b(g_bridgeOn));
    Tele t; DWORD tt; { std::lock_guard<std::mutex> l(g_teleMx); t = g_tele; tt = g_teleTick; }
    bool teleLive = tt && GetTickCount() - tt < 1000;
    add("tele", std::string("{\"live\":") + b(teleLive) + ",\"rate\":" + std::to_string(g_teleRate.load()) + ",\"race\":" + b(t.raceOn != 0) +
        ",\"kmh\":" + num(t.speed * 3.6) + ",\"err\":" + JStr(U8(g_teleErr)) + "}");
    add("ffbSource", std::to_string(g_srcShown.load())); add("muted", b(g_ffbMuted)); add("ffbCount", std::to_string(g_ffbCount.load()));
    add("strength", std::to_string(g_cfg.ffbStrength)); add("road", std::to_string(g_cfg.roadDetail)); add("invert", b(g_cfg.ffbInvert != 0));
    add("mode", std::to_string(g_cfg.ffbMode)); add("autoOff", b(g_cfg.autoOff != 0)); add("helper", std::to_string(g_helperMode.load()));
    add("setupStep", std::to_string(g_step));
    LONG out[F_COUNT]; bool phys[SRC_COUNT]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(out, g_out, sizeof(out)); memcpy(phys, g_phys, sizeof(phys)); }
    add("axes", "{\"steer\":" + num((out[F_STEER] - 16384) / 16384.0) + ",\"throttle\":" + num(out[F_THROTTLE] / 32767.0) +
        ",\"brake\":" + num(out[F_BRAKE] / 32767.0) + ",\"clutch\":" + num(out[F_CLUTCH] / 32767.0) + "}");
    std::string axes = "["; for (int f = 0; f < F_COUNT; f++) { if (f) axes += ","; axes += JStr(g_cfg.axis[f] >= 0 ? U8(AXIS_NAMES[g_cfg.axis[f]]) + (g_cfg.invert[f] ? " (inv)" : "") : "-"); } add("axisNames", axes + "]");
    std::string p; for (int i = 0; i < SRC_COUNT; i++) p += phys[i] ? '1' : '0'; add("phys", JStr(p));
    std::string m = "["; for (int i = 0; i < SRC_COUNT; i++) {
        const Mapping& mp = g_cfg.map[i]; if (i) m += ",";
        m += "{\"t\":\"" + std::string(1, (char)mp.type) + "\",\"v\":" + std::to_string(mp.val) + (mp.type == MAP_KEY ? ",\"name\":" + JStr(U8(KeyName(mp.val))) : "") + "}";
    } add("map", m + "]");
    std::string lat; { std::lock_guard<std::mutex> l(g_updMx); lat = g_updLatest; }
    add("update", "{\"state\":" + std::to_string(g_updState.load()) + ",\"latest\":" + JStr(lat) + "}");
    return j + "}";
}

static void RemoteDispatch(RemoteCmd& c) {
    c.ok = true;
    if (c.what == "power") { if (c.val == 1) TurnOn(); else if (c.val == 0) TurnOff(); else { if (g_bridgeOn) TurnOff(); else TurnOn(); } }
    else if (c.what == "launch") {
        if (IsProcessRunning(L"forzahorizon6.exe")) { c.ok = false; c.err = "FH6 is already running"; return; }
        TurnOn(); g_launchArmed = true; g_sawFH6 = false; ShellExecuteW(nullptr, L"open", L"steam://rungameid/2483190", nullptr, nullptr, SW_SHOWNORMAL);
        Toast(L"Starting Forza Horizon 6 (from phone)...");
    }
    else if (c.what == "rearm") g_ffbMuted = false;
    else if (c.what == "update") { if (g_bridgeOn) { c.ok = false; c.err = "turn the bridge off first"; return; } if (g_updState != UPD_AVAILABLE) { c.ok = false; c.err = "no update available"; return; } InstallUpdate(); }
    else if (c.what == "set") {
        int v = c.val;
        if (c.key == "strength") g_cfg.ffbStrength = std::max(0, std::min(100, v));
        else if (c.key == "road") g_cfg.roadDetail = std::max(0, std::min(100, v));
        else if (c.key == "invert") g_cfg.ffbInvert = v ? 1 : 0;
        else if (c.key == "mode") g_cfg.ffbMode = std::max(0, std::min(2, v));
        else if (c.key == "autoOff") g_cfg.autoOff = v ? 1 : 0;
        else if (c.key == "helper") { g_helperMode = std::max(0, std::min(4, v)); return; }
        else if (c.key == "map") {
            if (c.src < 0 || c.src >= SRC_COUNT) { c.ok = false; c.err = "bad input"; return; }
            Mapping mp; mp.type = (MapType)c.type; mp.val = v;
            if (mp.type == MAP_VBTN && (v < 1 || v > 32)) { c.ok = false; c.err = "virtual button must be 1-32"; return; }
            if (mp.type == MAP_KEY && (v < 1 || v > 254)) { c.ok = false; c.err = "bad key"; return; }
            if (mp.type != MAP_DEFAULT && mp.type != MAP_NONE && mp.type != MAP_VBTN && mp.type != MAP_KEY) { c.ok = false; c.err = "bad type"; return; }
            g_cfg.map[c.src] = mp;
        }
        else { c.ok = false; c.err = "unknown setting"; return; }
        SaveConfig();
    }
    else { c.ok = false; c.err = "unknown action"; }
}

static void Sidebar(Graphics& g) {
    SolidBrush sb(th::side); g.FillRectangle(&sb, 0.f, 0.f, SIDE, H);
    g.DrawLine(&Pen(th::border, 1), SIDE - 0.5f, 0.f, SIDE - 0.5f, H);
    logo::Draw(g, 20, 22, 42);
    Txt(g, APP_NAME, R(72, 22, 140, 26), fBrand, th::text);
    Txt(g, L"for Forza Horizon 6", R(72, 46, 140, 18), fTiny, th::muted);
    const wchar_t* names[] = { L"Drive", L"Force feedback", L"Controls", L"Buttons", L"Phone", L"Settings" };
    const wchar_t* icons[] = { L"\uE80F", L"\uE945", L"\uE7FC", L"\uE765", L"\uE8EA", L"\uE713" };
    for (int i = 0; i < P_COUNT; i++) {
        RectF r = R(12, 96 + i * 46, SIDE - 24, 40); bool sel = g_page == i, hov = Over(r);
        if (sel) { FillRR(g, r, 10, th::card2); FillRR(g, R(r.X, r.Y + 10, 3, 20), 2, th::accent); }
        else if (hov) FillRR(g, r, 10, Alpha(th::card2, 130));
        Txt(g, icons[i], R(r.X + 14, r.Y, 24, r.Height), fIcon, sel ? th::accent : th::muted, AL_C);
        Txt(g, names[i], R(r.X + 46, r.Y, r.Width - 50, r.Height), sel ? fBodyB : fBody, sel ? th::text : th::muted);
        AddHit(ID_NAV + i, r);
    }
    // status pill
    RectF p = R(16, H - 72, SIDE - 32, 34);
    FillRR(g, p, 17, g_bridgeOn ? Alpha(th::green, 34) : th::card2);
    Dot(g, p.X + 18, p.Y + 17, g_bridgeOn ? th::green : th::dim, g_bridgeOn);
    Txt(g, g_bridgeOn ? L"Bridge on" : L"Bridge off", R(p.X + 30, p.Y, p.Width - 36, p.Height), fBodyB, g_bridgeOn ? th::green : th::muted);
    Txt(g, std::wstring(L"v") + APP_VERSION, R(16, H - 32, SIDE - 32, 20), fTiny, th::dim);
}

static void DrawAll(Graphics& g) {
    g.Clear(th::bg);
    g_hits.clear();
    switch (g_page) {
    case P_DRIVE: PageDrive(g); break; case P_FFB: PageFfb(g); break; case P_CONTROLS: PageControls(g); break;
    case P_BUTTONS: PageButtons(g); break; case P_PHONE: PagePhone(g); break; default: PageSettings(g); break;
    }
    Sidebar(g);
    if (!g_toast.empty() && GetTickCount() - g_toastTick < 3200) {
        REAL tw = 420; RectF t = R(CX + (CW - tw) / 2, H - 58, tw, 40);
        FillRR(g, t, 12, Color(245, 40, 45, 56)); StrokeRR(g, t, 12, th::border);
        Txt(g, g_toast, t, fBody, th::text, AL_C);
    }
}

static void Paint(HWND h) {
    PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
    RECT cr; GetClientRect(h, &cr); int pw = cr.right, ph = cr.bottom;
    if (pw > 0 && ph > 0) {
        Bitmap buf(pw, ph, PixelFormat32bppPARGB);
        Graphics g(&buf);
        g.SetSmoothingMode(SmoothingModeAntiAlias); g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.ScaleTransform(g_scale, g_scale);
        DrawAll(g);

        Graphics out(dc); out.DrawImage(&buf, 0, 0);
    }
    EndPaint(h, &ps);
}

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
        if (IsProcessRunning(L"forzahorizon6.exe")) { Toast(L"FH6 is already running - close it first"); break; }
        TurnOn(); g_launchArmed = true; g_sawFH6 = false;
        ShellExecuteW(nullptr, L"open", L"steam://rungameid/2483190", nullptr, nullptr, SW_SHOWNORMAL);
        Toast(L"Starting Forza Horizon 6...");
        break;
    case ID_AUTOOFF: g_cfg.autoOff = !g_cfg.autoOff; SaveConfig(); break;
    case ID_INVERT: g_cfg.ffbInvert = !g_cfg.ffbInvert; SaveConfig(); break;
    case ID_REARM: g_ffbMuted = false; Toast(L"Force feedback re-armed"); break;
    case ID_SETUP: StartSetup(); break;
    case ID_SKIP: if (g_step == 4) { g_cfg.axis[F_CLUTCH] = -1; g_cfg.invert[F_CLUTCH] = 0; EndSetup(true); } break;
    case ID_CANCEL_SETUP: LoadConfig(); EndSetup(false); Toast(L"Setup cancelled - previous mapping kept"); break;
    case ID_MAP_DEFAULT: SetMap(MAP_DEFAULT, 0); g_capturing = false; g_mapCapture = false; break;
    case ID_MAP_NONE: SetMap(MAP_NONE, 0); g_capturing = false; g_mapCapture = false; break;
    case ID_MAP_VBTN: { const Mapping& m = g_cfg.map[g_sel]; if (m.type != MAP_VBTN) SetMap(MAP_VBTN, g_sel < SRC_BUTTONS ? g_sel + 1 : 1); g_capturing = false; g_mapCapture = false; break; }
    case ID_MAP_MINUS: case ID_MAP_PLUS: {
        const Mapping& m = g_cfg.map[g_sel]; int v = m.type == MAP_VBTN ? m.val : (g_sel < SRC_BUTTONS ? g_sel + 1 : 1);
        v += id == ID_MAP_PLUS ? 1 : -1; if (v < 1) v = 32; if (v > 32) v = 1; SetMap(MAP_VBTN, v); break; }
    case ID_MAP_KEY: g_capturing = true; g_mapCapture = true; break;
    case ID_MAP_RESETALL: for (auto& m : g_cfg.map) m = Mapping(); SaveConfig(); Toast(L"All buttons reset to default"); break;
    case ID_OPEN_FOLDER: ShellExecuteW(nullptr, L"open", g_exeDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
    case ID_OPEN_LOG: { std::wstring p = g_exeDir + L"\\AnyWheel.log"; ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + p + L"\"").c_str(), nullptr, SW_SHOWNORMAL); break; }
    case ID_PORT_MINUS: if (g_cfg.telePort > 1024) g_cfg.telePort--; SaveConfig(); break;
    case ID_PORT_PLUS: if (g_cfg.telePort < 65535) g_cfg.telePort++; SaveConfig(); break;
    case ID_REMOTE: SetCursor(LoadCursor(nullptr, IDC_WAIT)); SetRemote(!g_cfg.remoteOn); Toast(g_cfg.remoteOn ? L"Phone remote on" : L"Phone remote off"); break;
    case ID_NEWPIN: EnsurePin(true); Toast(L"New pairing code - re-enter it on your phone"); break;
    case ID_CHECKUPD: CheckForUpdates(); break;
    case ID_INSTALLUPD: if (!g_bridgeOn) InstallUpdate(); break;
    case ID_AUTOUPD: g_cfg.autoUpdate = !g_cfg.autoUpdate; SaveConfig(); break;
    case ID_UPDPILL: g_page = P_SETTINGS; break;
    case ID_GETVJOY: ShellExecuteW(nullptr, L"open", L"https://github.com/BrunnerInnovation/vJoy/releases/latest", nullptr, nullptr, SW_SHOWNORMAL); break;
    case ID_GETHIDHIDE: ShellExecuteW(nullptr, L"open", L"https://github.com/nefarius/HidHide/releases/latest", nullptr, nullptr, SW_SHOWNORMAL); break;
    }
}

static void SliderSet(int id, REAL mx) {
    for (auto& ht : g_hits) if (ht.id == id) {
        int v = (int)std::lround(std::max(0.f, std::min(1.f, (mx - ht.r.X) / ht.r.Width)) * 100);
        if (id == ID_FFB_SLIDER) g_cfg.ffbStrength = v; else if (id == ID_ROAD_SLIDER) g_cfg.roadDetail = v;
    }
}
static const Hit* HitAt(const PointF& p) { for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) if (it->r.Contains(p)) return &*it; return nullptr; }

static void UiTimer(HWND h) {
    if (g_step >= 0) SetupTick();
    // read the wheel live on pages that show input, even when the bridge is off
    g_uiWantsInput = (g_page == P_CONTROLS || g_page == P_BUTTONS) && !g_bridgeOn;
    // Buttons page: pressing a wheel button selects it
    bool phys[SRC_COUNT]; { std::lock_guard<std::mutex> l(g_stateMx); memcpy(phys, g_phys, sizeof(phys)); }
    if (g_page == P_BUTTONS && !g_capturing) for (int i = 0; i < SRC_COUNT; i++) if (phys[i] && !g_prevPhys[i]) g_sel = i;
    memcpy(g_prevPhys, phys, sizeof(phys));
    // FH6 process watch (auto off)
    static DWORD lastProc = 0;
    if (GetTickCount() - lastProc > 1500) {
        lastProc = GetTickCount();
        g_fh6Running = IsProcessRunning(L"forzahorizon6.exe");
        if (g_fh6Running) g_sawFH6 = true;
        if (g_bridgeOn && g_cfg.autoOff && g_sawFH6 && !g_fh6Running) { TurnOff(); Toast(L"FH6 closed - bridge turned off"); }
        if (g_launchArmed && g_fh6Running) g_launchArmed = false;
    }
    InvalidateRect(h, nullptr, FALSE);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CREATE: {
        g_hwnd = h;
        SetTimer(h, 1, 33, nullptr);
        CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, FfbThread, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, TeleThread, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, RemoteThread, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, DiscoveryThread, nullptr, 0, nullptr);
        if (g_cfg.autoUpdate) CheckForUpdates();
        return 0; }
    case WM_APP_REMOTE: RemoteDispatch(*(RemoteCmd*)lp); return 1;
    case WM_APP_REMOTE + 1: {   // an update was installed: stop cleanly and start the new exe
        if (g_bridgeOn) TurnOff();
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (g_single) { ReleaseMutex(g_single); CloseHandle(g_single); g_single = nullptr; }
        ShellExecuteW(nullptr, L"open", exe, L"--updated", nullptr, SW_SHOWNORMAL);
        DestroyWindow(h); return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: Paint(h); return 0;
    case WM_TIMER: UiTimer(h); return 0;
    case WM_MOUSEMOVE: {
        g_mouse = PointF(GET_X_LPARAM(lp) / g_scale, GET_Y_LPARAM(lp) / g_scale);
        if (g_dragId) SliderSet(g_dragId, g_mouse.X);
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 }; TrackMouseEvent(&tme);
        return 0; }
    case WM_MOUSELEAVE: g_mouse = PointF(-1, -1); return 0;
    case WM_LBUTTONDOWN: {
        SetCapture(h); g_mouseDown = true;
        g_mouse = PointF(GET_X_LPARAM(lp) / g_scale, GET_Y_LPARAM(lp) / g_scale);
        const Hit* ht = HitAt(g_mouse); g_pressId = ht ? ht->id : 0;
        if (ht && ht->slider) { g_dragId = ht->id; SliderSet(g_dragId, g_mouse.X); }
        return 0; }
    case WM_LBUTTONUP: {
        ReleaseCapture(); g_mouseDown = false;
        if (g_dragId) { g_dragId = 0; SaveConfig(); g_pressId = 0; return 0; }
        const Hit* ht = HitAt(g_mouse);
        if (ht && ht->id == g_pressId) OnClick(ht->id);
        g_pressId = 0; return 0; }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) { SetCursor(LoadCursor(nullptr, HitAt(g_mouse) ? IDC_HAND : IDC_ARROW)); return TRUE; }
        break;
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (g_capturing) {
            int vk = (int)wp;
            if (vk == VK_ESCAPE) { g_capturing = false; g_mapCapture = false; return 0; }
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) {   // tell left/right apart
                UINT sc = (lp >> 16) & 0xFF; bool ext = (lp >> 24) & 1;
                if (vk == VK_SHIFT) vk = MapVirtualKeyW(sc, MAPVK_VSC_TO_VK_EX); else if (vk == VK_CONTROL) vk = ext ? VK_RCONTROL : VK_LCONTROL; else vk = ext ? VK_RMENU : VK_LMENU;
            }
            SetMap(MAP_KEY, vk); g_capturing = false; g_mapCapture = false;
            Toast(SrcName(g_sel) + L" \u2192 " + KeyName(vk));
            return 0;
        }
        break;
    case WM_DPICHANGED: {
        g_scale = HIWORD(wp) / 96.f; RECT* r = (RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE); return 0; }
    case WM_CLOSE:
        if (g_bridgeOn) TurnOff();
        DestroyWindow(h); return 0;
    case WM_DESTROY: g_quit = true; Sleep(80); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static void EnsureVJoyButtons() {
    // the mapping can target virtual buttons 1-32; older setups created the vJoy device with 24
    if (!vJoyEnabled() || !isVJDExists(VJOY_ID)) return;
    if (GetVJDButtonNumber(VJOY_ID) >= 32) return;
    DWORD rc = RunHidden(L"C:\\Program Files\\vJoy\\x64\\vJoyConfig.exe", L"1 -f -a x y z rx -b 32 -s 1 -e all", 30000);
    Log(L"vJoy device reconfigured to 32 buttons -> %u", rc);
}

static void CreateFonts() {
    FontFamily ui(L"Segoe UI"), semi(L"Segoe UI Semibold"), mono(L"Cascadia Mono");
    FontFamily icons(L"Segoe Fluent Icons"); FontFamily mdl2(L"Segoe MDL2 Assets");
    const FontFamily* ic = icons.IsAvailable() ? &icons : &mdl2;
    const FontFamily* sm = semi.IsAvailable() ? &semi : &ui;
    fTitle = new Font(sm, 24, FontStyleRegular, UnitPixel);
    fBrand = new Font(sm, 19, FontStyleRegular, UnitPixel);
    fBig = new Font(sm, 19, FontStyleRegular, UnitPixel);
    fH2 = new Font(sm, 15, FontStyleRegular, UnitPixel);
    fBody = new Font(&ui, 14, FontStyleRegular, UnitPixel);
    fBodyB = new Font(sm, 14, FontStyleRegular, UnitPixel);
    fSmall = new Font(&ui, 12.5f, FontStyleRegular, UnitPixel);
    fTiny = new Font(&ui, 11, FontStyleRegular, UnitPixel);
    fMono = new Font(mono.IsAvailable() ? &mono : &ui, 13, FontStyleRegular, UnitPixel);
    fIcon = new Font(ic, 16, FontStyleRegular, UnitPixel);
    fIconBig = new Font(ic, 44, FontStyleRegular, UnitPixel);
}

#ifdef TL_PREVIEW
// Preview build: renders every page to PNG files (no hardware, no admin) for design review.
int wmain(int argc, wchar_t** argv) {
    std::wstring dir = argc > 1 ? argv[1] : L".";
    g_exeDir = dir; g_iniPath = dir + L"\\preview.ini"; g_preview = true;
    GdiplusStartupInput gsi; GdiplusStartup(&g_gdipToken, &gsi, nullptr); CreateFonts();
    g_cfg.configured = 1; g_cfg.fh6Path = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\ForzaHorizon6\\forzahorizon6.exe";
    g_out[F_STEER] = 22000; g_out[F_THROTTLE] = 24000; g_out[F_BRAKE] = 3000; g_out[F_CLUTCH] = 0;
    g_phys[4] = true; g_phys[SRC_POV0 + 1] = true;
    g_cfg.map[4] = { MAP_KEY, 'H' }; g_cfg.map[6] = { MAP_VBTN, 27 }; g_cfg.map[9] = { MAP_NONE, 0 }; g_sel = 4;
    g_wheelButtons = 24; g_srcShown = 2; g_teleRate = 60; g_tele.raceOn = 1; g_tele.speed = 31; g_tele.valid = true; g_teleTick = GetTickCount();
    g_cfg.remoteOn = 1; g_cfg.pin = L"123456"; g_updState = UPD_AVAILABLE; g_updLatest = "1.2.0";
    g_mouse = PointF(-1, -1);
    const wchar_t* names[] = { L"drive", L"ffb", L"controls", L"buttons", L"phone", L"settings" };
    for (int on = 0; on < 2; on++) for (int p = 0; p < P_COUNT; p++) {
        if (on == 0 && p != P_DRIVE) continue;
        g_bridgeOn = on == 1; g_vjOwned = on == 1; g_page = p; g_scale = 1.25f;
        Bitmap bmp((INT)(W * g_scale), (INT)(H * g_scale), PixelFormat32bppARGB); Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias); g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit); g.ScaleTransform(g_scale, g_scale);
        DrawAll(g);
        std::vector<BYTE> png; logo::PngBytes(bmp, png);
        std::wstring out = dir + L"\\ui_" + names[p] + (on ? L"" : L"_off") + L".png";
        FILE* f = _wfopen(out.c_str(), L"wb"); if (f) { fwrite(png.data(), 1, png.size(), f); fclose(f); }
    }
    if (argc > 2 && wcscmp(argv[2], L"--serve") == 0) {   // dev test: run the phone remote with sample data
        g_hidhideOk = g_vjoyOk = true; g_bridgeOn = false; g_vjOwned = false;
        WNDCLASSW wc = {}; wc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            if (m == WM_APP_REMOTE) { RemoteDispatch(*(RemoteCmd*)l); return 1; } return DefWindowProcW(h, m, w, l); };
        wc.lpszClassName = L"AWPreviewSrv"; RegisterClassW(&wc);
        g_hwnd = CreateWindowW(wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        CreateThread(nullptr, 0, RemoteThread, nullptr, 0, nullptr); CreateThread(nullptr, 0, DiscoveryThread, nullptr, 0, nullptr);
        wprintf(L"serving on port %d, pin %s\n", g_cfg.remotePort, g_cfg.pin.c_str());
        DWORD end = GetTickCount() + 15 * 60 * 1000; MSG msg;
        while (GetTickCount() < end) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
            // animate the sample wheel so the phone UI shows movement
            double ph = GetTickCount() / 900.0;
            { std::lock_guard<std::mutex> l(g_stateMx); g_out[F_STEER] = (LONG)(16384 + 9000 * sin(ph)); g_out[F_THROTTLE] = (LONG)(16000 + 15000 * sin(ph * 0.7));
              for (int i = 0; i < SRC_COUNT; i++) g_phys[i] = false; g_phys[(GetTickCount() / 1500) % 24] = true; }
            g_teleTick = GetTickCount();
            Sleep(30);
        }
        g_quit = true;
    }
    GdiplusShutdown(g_gdipToken);
    return 0;
}
#else
#include <knownfolders.h>
#include <shlobj.h>
#pragma comment(lib, "uuid.lib")
#include <shobjidl.h>
// When AnyWheel is opened straight from the browser (a temp folder) or from Downloads, settings and logs would be
// left behind there. Copy it once to %LOCALAPPDATA%\Programs\AnyWheel, add a Start menu shortcut, and run from there.
static bool StartsWithI(const std::wstring& a, const std::wstring& b) { return !b.empty() && a.size() >= b.size() && _wcsnicmp(a.c_str(), b.c_str(), b.size()) == 0; }
static std::wstring KnownDir(REFKNOWNFOLDERID id) { PWSTR p = nullptr; std::wstring r; if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) r = p; CoTaskMemFree(p); return r; }
static bool InstallIfTemporary(const std::wstring& exe, const std::wstring& dir) {
    wchar_t tmp[MAX_PATH] = {}; GetTempPathW(MAX_PATH, tmp); GetLongPathNameW(tmp, tmp, MAX_PATH);
    wchar_t ld[MAX_PATH] = {}; GetLongPathNameW(dir.c_str(), ld, MAX_PATH); std::wstring d = ld[0] ? ld : dir;
    std::wstring inst = KnownDir(FOLDERID_LocalAppData) + L"\\Programs\\AnyWheel";
    if (inst.size() < 20 || StartsWithI(d, inst)) return false;
    bool temporary = StartsWithI(d + L"\\", tmp) || _wcsicmp(d.c_str(), KnownDir(FOLDERID_Downloads).c_str()) == 0;
    if (!temporary) return false;
    SHCreateDirectoryExW(nullptr, inst.c_str(), nullptr);
    std::wstring dst = inst + L"\\AnyWheel.exe";
    if (!CopyFileW(exe.c_str(), dst.c_str(), FALSE)) return false;   // e.g. the installed copy is running: just run here
    for (const wchar_t* n : { L"AnyWheel.ini", L"TorqueLink.ini", L"FH6WheelBridge.ini" }) {
        std::wstring src = dir + L"\\" + n, to = inst + L"\\AnyWheel.ini";
        if (FileExists(src)) { CopyFileW(src.c_str(), to.c_str(), TRUE); break; }
    }
    // Start menu shortcut
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        IShellLinkW* sl = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) {
            sl->SetPath(dst.c_str()); sl->SetWorkingDirectory(inst.c_str()); sl->SetDescription(L"AnyWheel - wheel bridge for Forza Horizon 6");
            IPersistFile* pf = nullptr;
            if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) { std::wstring lnk = KnownDir(FOLDERID_Programs) + L"\\AnyWheel.lnk"; pf->Save(lnk.c_str(), TRUE); pf->Release(); }
            sl->Release();
        }
        CoUninitialize();
    }
    STARTUPINFOW si = { sizeof(si) }; PROCESS_INFORMATION pi = {};
    std::wstring cmdl = L"\"" + dst + L"\" --installed";
    std::vector<wchar_t> b(cmdl.begin(), cmdl.end()); b.push_back(0);
    if (!CreateProcessW(dst.c_str(), b.data(), nullptr, nullptr, FALSE, 0, nullptr, inst.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return true;
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR cmd, int) {
    // vJoyInterface.dll is delay-loaded from the vJoy install folder (not shipped with AnyWheel)
    SetDllDirectoryW(L"C:\\Program Files\\vJoy\\x64");
    g_vjoyOk = FileExists(L"C:\\Program Files\\vJoy\\x64\\vJoyInterface.dll"); g_vjoyAvailable = g_vjoyOk;
    g_hidhideOk = FileExists(HIDHIDE_CLI);
    if (cmd && (wcsstr(cmd, L"--updated") || wcsstr(cmd, L"--installed"))) Sleep(800);   // let the old instance exit first
    {   wchar_t me[MAX_PATH]; GetModuleFileNameW(nullptr, me, MAX_PATH); std::wstring d = me; d = d.substr(0, d.find_last_of(L'\\'));
        if (!(cmd && wcsstr(cmd, L"--installed")) && InstallIfTemporary(me, d)) return 0; }
    g_single = CreateMutexW(nullptr, TRUE, L"AnyWheel_single"); HANDLE single = g_single;
    if (GetLastError() == ERROR_ALREADY_EXISTS) { HWND w = FindWindowW(L"AnyWheelWnd", nullptr); if (w) { ShowWindow(w, SW_RESTORE); SetForegroundWindow(w); } return 0; }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_exeDir = exe; g_exeDir = g_exeDir.substr(0, g_exeDir.find_last_of(L'\\'));
    g_iniPath = g_exeDir + L"\\AnyWheel.ini";
    std::wstring oldIni = g_exeDir + L"\\FH6WheelBridge.ini";
    std::wstring tlIni = g_exeDir + L"\\TorqueLink.ini";
    if (!FileExists(g_iniPath) && FileExists(tlIni)) CopyFileW(tlIni.c_str(), g_iniPath.c_str(), TRUE);
    if (!FileExists(g_iniPath) && FileExists(oldIni)) CopyFileW(oldIni.c_str(), g_iniPath.c_str(), TRUE);   // keep earlier setup
    { std::wstring old = std::wstring(exe) + L".old"; DeleteFileW(old.c_str()); }   // leftover from a self-update
    LoadConfig();
    if (g_cfg.fh6Path.empty()) { g_cfg.fh6Path = FindFH6(); SaveConfig(); }
    if (g_vjoyOk) EnsureVJoyButtons();

    GdiplusStartupInput gsi; GdiplusStartup(&g_gdipToken, &gsi, nullptr);
    CreateFonts();

    WNDCLASSEXW wc = { sizeof(wc) }; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = L"AnyWheelWnd";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hbrBackground = nullptr;
    wc.hIcon = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    wc.hIconSm = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    RegisterClassExW(&wc);

    // size the window for the monitor's DPI
    POINT pt; GetCursorPos(&pt); HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    UINT dpi = 96; { HDC sdc = GetDC(nullptr); dpi = GetDeviceCaps(sdc, LOGPIXELSX); ReleaseDC(nullptr, sdc); }
    typedef HRESULT(WINAPI* GDFM)(HMONITOR, int, UINT*, UINT*); UINT dx = 0, dy = 0;
    if (HMODULE sh = LoadLibraryW(L"shcore.dll")) { if (auto f = (GDFM)GetProcAddress(sh, "GetDpiForMonitor")) if (SUCCEEDED(f(mon, 0, &dx, &dy))) dpi = dx; }
    g_scale = dpi / 96.f;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r = { 0, 0, (LONG)(W * g_scale), (LONG)(H * g_scale) }; AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
    MONITORINFO mi = { sizeof(mi) }; GetMonitorInfoW(mon, &mi);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2, y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2;
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"AnyWheel", style, x, y, ww, wh, nullptr, nullptr, hi, nullptr);
    BOOL dark = TRUE; DwmSetWindowAttribute(h, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    COLORREF cap = RGB(11, 13, 17); DwmSetWindowAttribute(h, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof(cap));
    ShowWindow(h, SW_SHOW); UpdateWindow(h);
    MSG msg; while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    GdiplusShutdown(g_gdipToken);
    if (single) CloseHandle(single);
    return 0;
}
#endif
