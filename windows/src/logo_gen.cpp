// Build-time asset generator for AnyWheel.
//   logo_gen <windows res dir> <android res dir> <docs dir> <apk download url>
// Writes: AnyWheel.ico / AnyWheel.png (Windows), mipmap-*/ic_launcher.png (Android),
//         AnyWheel-logo.png and AnyWheel-Android-QR.png (docs / release page).
#define NOMINMAX
#include <windows.h>
#include <objidl.h>
#include <vector>
#include <string>
#include <cstdio>
#include <algorithm>
using std::min; using std::max;
#include "logo.h"
#include "qr.h"
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "ole32.lib")
using namespace Gdiplus;

static bool SavePng(Bitmap& bmp, const std::wstring& path) {
    std::vector<BYTE> png; if (!logo::PngBytes(bmp, png)) return false;
    FILE* f = _wfopen(path.c_str(), L"wb"); if (!f) return false; fwrite(png.data(), 1, png.size(), f); fclose(f); return true;
}
static bool LogoPng(int s, const std::wstring& path) {
    Bitmap bmp(s, s, PixelFormat32bppARGB); Graphics g(&bmp); g.Clear(Color(0, 0, 0, 0)); logo::Draw(g, 0, 0, (REAL)s);
    return SavePng(bmp, path);
}
// A card with the QR code, the logo and a caption - for the README and release page.
static bool QrPng(const std::string& url, const std::wstring& path) {
    qr::Code c = qr::Encode(url); if (!c.size) return false;
    const int mod = 12, quiet = 4, qrPx = (c.size + quiet * 2) * mod;
    const int W = qrPx + 80, H = qrPx + 210;
    Bitmap bmp(W, H, PixelFormat32bppARGB); Graphics g(&bmp);
    g.SetSmoothingMode(SmoothingModeAntiAlias); g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.Clear(Color(255, 15, 17, 21));
    GraphicsPath card; logo::RoundRectPath(card, 20, 20, (REAL)W - 40, (REAL)H - 40, 28);
    SolidBrush cardB(Color(255, 23, 26, 33)); g.FillPath(&cardB, &card);
    Pen edge(Color(255, 38, 43, 54), 2); g.DrawPath(&edge, &card);
    // header: logo + name
    logo::Draw(g, 44, 40, 64);
    FontFamily ff(L"Segoe UI Semibold"); FontFamily fr(L"Segoe UI");
    Font title(ff.IsAvailable() ? &ff : &fr, 30, FontStyleRegular, UnitPixel), sub(&fr, 17, FontStyleRegular, UnitPixel);
    SolidBrush white(Color(255, 233, 236, 241)), muted(Color(255, 139, 147, 164));
    g.DrawString(L"AnyWheel", -1, &title, PointF(122, 42), &white);
    g.DrawString(L"Scan to download the Android app", -1, &sub, PointF(124, 82), &muted);
    // QR on a white rounded plate (scanners need light background + quiet zone)
    int qx = 40, qy = 130;
    GraphicsPath plate; logo::RoundRectPath(plate, (REAL)qx, (REAL)qy, (REAL)qrPx, (REAL)qrPx, 18);
    SolidBrush wb(Color(255, 255, 255, 255)); g.FillPath(&wb, &plate);
    SolidBrush dark(Color(255, 12, 14, 20));
    g.SetSmoothingMode(SmoothingModeNone);
    for (int y = 0; y < c.size; y++) for (int x = 0; x < c.size; x++)
        if (c.at(x, y)) g.FillRectangle(&dark, qx + (x + quiet) * mod, qy + (y + quiet) * mod, mod, mod);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    Font foot(&fr, 15, FontStyleRegular, UnitPixel); SolidBrush accent(Color(255, 255, 106, 43));
    StringFormat sf; sf.SetAlignment(StringAlignmentCenter);
    g.DrawString(L"Allow installs from your browser when Android asks", -1, &foot, RectF(20, (REAL)qy + qrPx + 18, (REAL)W - 40, 24), &sf, &accent);
    return SavePng(bmp, path);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 5) { wprintf(L"usage: logo_gen <winres> <androidres> <docs> <apk url>\n"); return 1; }
    GdiplusStartupInput si; ULONG_PTR tok; GdiplusStartup(&tok, &si, nullptr);
    std::wstring wr = argv[1], ar = argv[2], docs = argv[3];
    std::string url; for (wchar_t* p = argv[4]; *p; p++) url += (char)*p;
    bool ok = logo::ExportIcon((wr + L"\\AnyWheel.ico").c_str(), (wr + L"\\AnyWheel.png").c_str());
    const struct { const wchar_t* dir; int px; } mm[] = { { L"mipmap-mdpi", 48 }, { L"mipmap-hdpi", 72 }, { L"mipmap-xhdpi", 96 }, { L"mipmap-xxhdpi", 144 }, { L"mipmap-xxxhdpi", 192 } };
    for (auto& m : mm) { std::wstring d = ar + L"\\" + m.dir; CreateDirectoryW(d.c_str(), nullptr); ok &= LogoPng(m.px, d + L"\\ic_launcher.png"); }
    ok &= LogoPng(512, docs + L"\\AnyWheel-logo.png");
    ok &= QrPng(url, docs + L"\\AnyWheel-Android-QR.png");
    GdiplusShutdown(tok);
    wprintf(ok ? L"assets written\n" : L"assets FAILED\n");
    return ok ? 0 : 1;
}
