// AnyWheel logo - drawn with GDI+ so it is crisp at any size (app UI + .ico export).
// A dark rounded tile with a three-spoke racing wheel in an orange->red gradient, a white
// 12 o'clock marker, and a "torque" arc sweeping around the rim.
#pragma once
#include <windows.h>
#include <objidl.h>
#include <algorithm>
#include <vector>
#include <cwchar>
#include <cstdio>
namespace Gdiplus { using std::min; using std::max; }   // GDI+ headers need min/max with NOMINMAX
#include <gdiplus.h>
#include <cmath>

namespace logo {
using namespace Gdiplus;

inline void RoundRectPath(GraphicsPath& p, REAL x, REAL y, REAL w, REAL h, REAL r) {
    REAL d = r * 2;
    p.AddArc(x, y, d, d, 180, 90); p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90); p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}

// tile = false draws only the wheel mark (for use on an existing dark background)
inline void Draw(Graphics& g, REAL x, REAL y, REAL s, bool tile = true) {
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
    if (tile) {
        GraphicsPath bg; RoundRectPath(bg, x, y, s, s, s * 0.23f);
        LinearGradientBrush b(PointF(x, y), PointF(x + s, y + s), Color(255, 38, 44, 60), Color(255, 12, 14, 20));
        g.FillPath(&b, &bg);
        if (s >= 32) { Pen edge(Color(70, 255, 255, 255), s * 0.012f); g.DrawPath(&edge, &bg); }
    }
    const REAL cx = x + s / 2, cy = y + s * 0.52f;
    const REAL R = s * 0.30f;                     // rim radius
    const REAL rimW = s * (s < 24 ? 0.12f : 0.085f);
    LinearGradientBrush grad(PointF(x + s * 0.15f, y + s * 0.15f), PointF(x + s * 0.85f, y + s * 0.85f),
        Color(255, 255, 138, 46), Color(255, 255, 59, 48));

    // torque arc: faint wide swoosh outside the rim (only when big enough to read)
    if (s >= 40) {
        REAL R2 = R + s * 0.10f;
        LinearGradientBrush swg(PointF(cx - R2, cy), PointF(cx + R2, cy), Color(40, 255, 150, 60), Color(230, 255, 170, 80));
        Pen sw(&swg, s * 0.032f); sw.SetStartCap(LineCapRound);
        AdjustableArrowCap arrow(2.6f, 2.6f, TRUE); sw.SetCustomEndCap(&arrow);
        g.DrawArc(&sw, cx - R2, cy - R2, R2 * 2, R2 * 2, 195.f, 120.f);
    }
    // rim
    Pen rim(&grad, rimW);
    g.DrawEllipse(&rim, cx - R, cy - R, R * 2, R * 2);
    // spokes: left, right, bottom (Y-shaped racing wheel)
    Pen spoke(&grad, s * (s < 24 ? 0.10f : 0.075f)); spoke.SetStartCap(LineCapRound); spoke.SetEndCap(LineCapRound);
    const REAL hub = s * 0.085f;
    g.DrawLine(&spoke, cx - hub, cy, cx - R, cy);
    g.DrawLine(&spoke, cx + hub, cy, cx + R, cy);
    g.DrawLine(&spoke, cx, cy + hub, cx, cy + R);
    // hub
    SolidBrush hubB(Color(255, 255, 98, 46));
    g.FillEllipse(&hubB, cx - hub * 1.25f, cy - hub * 1.25f, hub * 2.5f, hub * 2.5f);
    if (s >= 24) { SolidBrush in(Color(255, 20, 22, 30)); REAL h2 = hub * 0.55f; g.FillEllipse(&in, cx - h2, cy - h2, h2 * 2, h2 * 2); }
    // 12 o'clock marker
    SolidBrush white(Color(255, 245, 247, 250));
    REAL mw = s * (s < 24 ? 0.11f : 0.07f), mh = rimW * 1.25f;
    GraphicsPath mk; RoundRectPath(mk, cx - mw / 2, cy - R - mh / 2, mw, mh, mw * 0.3f);
    g.FillPath(&white, &mk);
}

// Encodes a bitmap as PNG into memory
inline bool PngBytes(Bitmap& bmp, std::vector<BYTE>& out) {
    CLSID png = {}; UINT n = 0, sz = 0; GetImageEncodersSize(&n, &sz); if (!sz) return false;
    std::vector<BYTE> buf(sz); auto* codecs = (ImageCodecInfo*)buf.data(); GetImageEncoders(n, sz, codecs);
    for (UINT i = 0; i < n; i++) if (wcscmp(codecs[i].MimeType, L"image/png") == 0) png = codecs[i].Clsid;
    IStream* st = nullptr; if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st))) return false;
    bool ok = bmp.Save(st, &png, nullptr) == Ok;
    if (ok) {
        STATSTG ss = {}; st->Stat(&ss, STATFLAG_NONAME); out.resize((size_t)ss.cbSize.QuadPart);
        LARGE_INTEGER z = {}; st->Seek(z, STREAM_SEEK_SET, nullptr); ULONG rd = 0; st->Read(out.data(), (ULONG)out.size(), &rd);
    }
    st->Release(); return ok;
}

// Writes a multi-size .ico (PNG-compressed entries) and a 512px .png of the logo
inline bool ExportIcon(const wchar_t* icoPath, const wchar_t* pngPath) {
    const int sizes[] = { 16, 20, 24, 32, 40, 48, 64, 128, 256 };
    std::vector<std::vector<BYTE>> imgs;
    for (int s : sizes) {
        Bitmap bmp(s, s, PixelFormat32bppARGB); Graphics g(&bmp); g.Clear(Color(0, 0, 0, 0));
        Draw(g, 0, 0, (REAL)s); std::vector<BYTE> png; if (!PngBytes(bmp, png)) return false; imgs.push_back(png);
    }
    FILE* f = _wfopen(icoPath, L"wb"); if (!f) return false;
    WORD hdr[3] = { 0, 1, (WORD)imgs.size() }; fwrite(hdr, 2, 3, f);
    DWORD offset = 6 + 16 * (DWORD)imgs.size();
    for (size_t i = 0; i < imgs.size(); i++) {
        BYTE e[16] = {}; e[0] = sizes[i] >= 256 ? 0 : (BYTE)sizes[i]; e[1] = e[0]; e[4] = 1; e[6] = 32;
        DWORD len = (DWORD)imgs[i].size(); memcpy(e + 8, &len, 4); memcpy(e + 12, &offset, 4); fwrite(e, 1, 16, f); offset += len;
    }
    for (auto& im : imgs) fwrite(im.data(), 1, im.size(), f);
    fclose(f);
    if (pngPath) {
        Bitmap bmp(512, 512, PixelFormat32bppARGB); Graphics g(&bmp); g.Clear(Color(0, 0, 0, 0)); Draw(g, 0, 0, 512);
        std::vector<BYTE> png; PngBytes(bmp, png); FILE* p = _wfopen(pngPath, L"wb"); if (p) { fwrite(png.data(), 1, png.size(), p); fclose(p); }
    }
    return true;
}
} // namespace logo
