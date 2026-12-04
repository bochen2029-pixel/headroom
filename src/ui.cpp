// headroom · ui.cpp — see ui.h.
#include "ui.h"

#include <objbase.h>
#include <servprov.h>
#include <shellapi.h>
#include <shlobj.h>
#include <exdisp.h>
#include <shldisp.h>
#include <shlguid.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#include "config.h"

namespace headroom {

int turned(int level, int max_level, const std::vector<int>& steps) {
    for (const int d : steps) level = std::clamp(level + d, 0, max_level);
    return level;
}

std::string ui_status_line(const UiState& s) {
    std::string o;
    if (!s.enabled)
        o = "off: nothing is limited";
    else if (s.away)
        o = s.locked ? "locked: the bucket may use every core" : "you are away: the bucket may use every core";
    else if (s.level == 0)
        o = "level 0: priority only, the bucket may use every core";
    else
        o = "level " + std::to_string(s.level) + ": " + std::to_string(s.level) + (s.level == 1 ? " core" : " cores") + " kept for you";
    std::string bucket;
    if (s.trees > 0) bucket = std::to_string(s.trees) + (s.trees == 1 ? " tree" : " trees");
    if (s.demoted > 0) bucket += std::string(bucket.empty() ? "" : ", ") + std::to_string(s.demoted) + " demoted";
    if (s.paused > 0) bucket += std::string(bucket.empty() ? "" : ", ") + std::to_string(s.paused) + " paused";
    return o + " \xC2\xB7 " + (bucket.empty() ? std::string("the bucket is empty") : bucket);
}

namespace {

enum class Look { Idle, Enforcing, Off, Alert };

Look look_of(const UiState& s) {
    if (!s.alert.empty()) return Look::Alert;
    if (!s.enabled) return Look::Off;
    return s.trees + s.demoted > 0 ? Look::Enforcing : Look::Idle;
}

COLORREF color_of(Look l) {
    switch (l) {
        case Look::Enforcing: return RGB(46, 160, 67);
        case Look::Idle: return RGB(84, 110, 140);
        case Look::Alert: return RGB(214, 140, 20);
        case Look::Off: break;
    }
    return RGB(128, 128, 128);
}

// 3 x 5 glyphs, one row per byte: the digits, then '!' and '-'.
constexpr uint8_t kGlyphs[12][5] = {
    {7, 5, 5, 5, 7}, {2, 6, 2, 2, 7}, {7, 1, 7, 4, 7}, {7, 1, 7, 1, 7}, {5, 5, 7, 1, 1}, {7, 4, 7, 1, 7},
    {7, 4, 7, 5, 7}, {7, 1, 1, 1, 1}, {7, 5, 7, 5, 7}, {7, 5, 7, 1, 7}, {2, 2, 2, 0, 2}, {0, 0, 7, 0, 0},
};

// The tray icon as straight-alpha pixels (0xAARRGGBB, top row first): a disc in the state's color
// with the knob's level on it; a ring with a dash when the governor is off; '!' on an alert. Drawn
// here, pixel by pixel, because GDI writes no alpha and an icon without it has jagged edges.
//
// The mark on it is a real letterform, not a pattern of blocks: this icon is what the user sees
// all day, at 16 pixels on one display and 36 on another, and it has to be crisp at each.

// One character as coverage, 0..255 for each pixel of an n-by-n icon. It is drawn eight times too
// large from Segoe UI Bold, with none of GDI's own smoothing, and brought down by averaging:
// smooth edges at any size. The ink is centred by its own bounding box, not by the font's
// metrics, so a 1 sits as squarely as an 8. Empty when GDI gives nothing.
std::vector<uint8_t> glyph_coverage(int n, wchar_t ch, double height_share) {
    std::vector<uint8_t> cov(static_cast<size_t>(n) * static_cast<size_t>(n), 0);
    const int k = 8, big = n * k;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = big;
    bi.bmiHeader.biHeight = -big;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const HDC dc = CreateCompatibleDC(nullptr);
    const HBITMAP bmp = dc != nullptr ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (bmp == nullptr || bits == nullptr) {
        if (bmp != nullptr) DeleteObject(bmp);
        if (dc != nullptr) DeleteDC(dc);
        return cov;
    }
    const size_t side = static_cast<size_t>(big);
    std::memset(bits, 0, side * side * 4);
    const HGDIOBJ old_bmp = SelectObject(dc, bmp);
    // A digit of Segoe UI stands about 0.7 of the font's size high.
    const HFONT font = CreateFontW(-static_cast<int>(big * height_share / 0.70), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS, NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    const HGDIOBJ old_font = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    SetTextAlign(dc, TA_LEFT | TA_BASELINE);
    TextOutW(dc, big / 5, big * 17 / 20, &ch, 1);
    GdiFlush();
    const auto* at = static_cast<const uint32_t*>(bits);
    int x0 = big, y0 = big, x1 = -1, y1 = -1;  // the ink's bounding box
    for (int y = 0; y < big; ++y)
        for (int x = 0; x < big; ++x)
            if ((at[static_cast<size_t>(y) * side + static_cast<size_t>(x)] & 0x00FFFFFFu) != 0) {
                x0 = std::min(x0, x);
                x1 = std::max(x1, x);
                y0 = std::min(y0, y);
                y1 = std::max(y1, y);
            }
    if (x1 >= 0) {
        const int dx = (x0 + x1 + 1) / 2 - big / 2, dy = (y0 + y1 + 1) / 2 - big / 2;  // from where it is to the middle
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                int set = 0;
                for (int sy = 0; sy < k; ++sy)
                    for (int sx = 0; sx < k; ++sx) {
                        const int bx = x * k + sx + dx, by = y * k + sy + dy;
                        if (bx >= 0 && bx < big && by >= 0 && by < big &&
                            (at[static_cast<size_t>(by) * side + static_cast<size_t>(bx)] & 0x00FFFFFFu) != 0)
                            ++set;
                    }
                cov[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x)] = static_cast<uint8_t>(set * 255 / (k * k));
            }
    }
    SelectObject(dc, old_font);
    SelectObject(dc, old_bmp);
    DeleteObject(font);
    DeleteObject(bmp);
    DeleteDC(dc);
    return cov;
}

std::vector<uint32_t> icon_pixels(int n, Look look, int level) {
    std::vector<uint32_t> px(static_cast<size_t>(n) * static_cast<size_t>(n), 0);
    // In the tray the idle state is a light disc with a dark digit: the slate of the flyout is lost
    // on a dark or a blue taskbar, where the icon has to be found at a glance among the others.
    const COLORREF c = look == Look::Idle ? RGB(205, 212, 222) : color_of(look);
    const double base[3] = {static_cast<double>(GetRValue(c)), static_cast<double>(GetGValue(c)), static_cast<double>(GetBValue(c))};
    const double mid = n / 2.0, outer = n / 2.0 - 0.25, inner = look == Look::Off ? outer - std::max(1.5, n / 7.0) : -1.0;
    const double rim = std::max(0.75, n * 0.065);  // a slightly darker edge: definition on a light taskbar and a dark one
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            int hits = 0, on_rim = 0;
            for (int sy = 0; sy < 4; ++sy)
                for (int sx = 0; sx < 4; ++sx) {
                    const double dx = x + (sx + 0.5) / 4.0 - mid, dy = y + (sy + 0.5) / 4.0 - mid;
                    const double d = std::sqrt(dx * dx + dy * dy);
                    if (d > outer || d < inner) continue;
                    ++hits;
                    if (d > outer - rim) ++on_rim;
                }
            if (hits == 0) continue;
            // A little lighter at the top than at the bottom, and the edge a shade darker. The
            // ring of the off state stays flat: it is an outline already.
            const double lit = look == Look::Off ? 1.0 : (1.07 - 0.14 * (y + 0.5) / n) * (1.0 - 0.22 * on_rim / hits);
            uint32_t p = static_cast<uint32_t>(hits * 255 / 16) << 24;
            for (int ch = 0; ch < 3; ++ch)
                p |= static_cast<uint32_t>(std::clamp(base[ch] * lit, 0.0, 255.0) + 0.5) << (16 - 8 * ch);
            px[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x)] = p;
        }
    // The mark: the level; '!' when something needs a look; a dash when the governor is off.
    const wchar_t mark = look == Look::Alert ? L'!' : look == Look::Off ? L'\x2013' : static_cast<wchar_t>(L'0' + std::clamp(level, 0, 9));
    const std::vector<uint8_t> cov = glyph_coverage(n, mark, look == Look::Off ? 0.5 : 0.64);
    const double off_ink[3] = {128.0, 128.0, 128.0}, dark_ink[3] = {38.0, 46.0, 58.0}, white_ink[3] = {255.0, 255.0, 255.0};
    const double* ink = look == Look::Off ? off_ink : look == Look::Idle ? dark_ink : white_ink;
    bool drawn = false;
    for (size_t i = 0; i < px.size(); ++i) {
        if (cov[i] == 0) continue;
        drawn = true;
        // The ink over what is there, both with their own alpha.
        const double ca = cov[i] / 255.0, a = (px[i] >> 24) / 255.0, out_a = ca + a * (1.0 - ca);
        uint32_t p = static_cast<uint32_t>(out_a * 255.0 + 0.5) << 24;
        for (int ch = 0; ch < 3; ++ch) {
            const double under = static_cast<double>((px[i] >> (16 - 8 * ch)) & 0xFFu);
            p |= static_cast<uint32_t>(std::clamp((ink[ch] * ca + under * a * (1.0 - ca)) / out_a, 0.0, 255.0) + 0.5) << (16 - 8 * ch);
        }
        px[i] = p;
    }
    if (drawn) return px;
    // No letterform to be had (no GDI, no font): the mark in blocks, as the first version drew it.
    const int glyph = look == Look::Alert ? 10 : look == Look::Off ? 11 : std::clamp(level, 0, 9);
    const int cell = std::max(1, static_cast<int>(std::lround(n * 0.55 / 5.0)));
    const int gx = (n - 3 * cell) / 2, gy = (n - 5 * cell) / 2;
    const uint32_t blocks = look == Look::Off ? 0xFF808080u : 0xFFFFFFFFu;
    for (int row = 0; row < 5; ++row)
        for (int col = 0; col < 3; ++col) {
            if ((kGlyphs[glyph][row] & (4 >> col)) == 0) continue;
            for (int y = gy + row * cell; y < gy + (row + 1) * cell; ++y)
                for (int x = gx + col * cell; x < gx + (col + 1) * cell; ++x)
                    if (x >= 0 && x < n && y >= 0 && y < n)
                        px[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x)] = blocks;
        }
    return px;
}

HICON make_icon(int n, Look look, int level) {
    const std::vector<uint32_t> px = icon_pixels(n, look, level);
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = n;
    bi.bV5Height = -n;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    const HDC screen = GetDC(nullptr);
    const HBITMAP color = CreateDIBSection(screen, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (color == nullptr || bits == nullptr) return nullptr;
    std::memcpy(bits, px.data(), px.size() * sizeof(uint32_t));
    const HBITMAP mask = CreateBitmap(n, n, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    const HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}

int dpi_of(HWND w) {
    const UINT d = w != nullptr ? GetDpiForWindow(w) : 0;
    return d != 0 ? static_cast<int>(d) : 96;
}

constexpr int kFlyW = 380, kFlyH = 64;  // at 96 dpi

// The flyout's picture, for the window and for the preview alike.
void paint_flyout(HDC dc, const RECT& rc, const UiState& s, int dpi) {
    const auto px = [dpi](int v) { return MulDiv(v, dpi, 96); };
    const Look look = look_of(s);
    const HBRUSH bg = CreateSolidBrush(RGB(30, 31, 34));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);
    const HFONT title = CreateFontW(-px(16), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                    CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    const HFONT body = CreateFontW(-px(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                   CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    // The state's dot.
    const HBRUSH dot = CreateSolidBrush(color_of(look));
    const HGDIOBJ old_brush = SelectObject(dc, dot);
    const HGDIOBJ old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
    Ellipse(dc, rc.left + px(16), rc.top + px(13), rc.left + px(29), rc.top + px(26));
    // The name.
    const HGDIOBJ old_font = SelectObject(dc, title);
    SetTextColor(dc, RGB(240, 240, 240));
    RECT t{rc.left + px(38), rc.top + px(7), rc.right - px(16), rc.top + px(32)};
    DrawTextW(dc, s.enabled ? L"Headroom" : L"Headroom is off", -1, &t, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    // The knob: one box per level, filled up to where it stands; gray while it is not in force.
    const int box = px(14), gap = px(5);
    int x = rc.right - px(16) - s.max_level * box - (s.max_level > 0 ? (s.max_level - 1) * gap : 0);
    const bool in_force = s.enabled && !s.away;
    const HBRUSH on = CreateSolidBrush(in_force ? color_of(look == Look::Alert ? Look::Enforcing : look) : RGB(118, 118, 118));
    const HBRUSH hollow = CreateSolidBrush(RGB(62, 63, 68));
    for (int i = 1; i <= s.max_level; ++i, x += box + gap) {
        SelectObject(dc, i <= s.level ? on : hollow);
        RoundRect(dc, x, rc.top + px(13), x + box, rc.top + px(13) + box, px(4), px(4));
    }
    // The line under them.
    SelectObject(dc, body);
    SetTextColor(dc, look == Look::Alert ? RGB(255, 196, 92) : RGB(190, 192, 198));
    RECT l{rc.left + px(16), rc.top + px(34), rc.right - px(16), rc.bottom - px(7)};
    const std::wstring line = wide(s.alert.empty() ? ui_status_line(s) : s.alert);
    DrawTextW(dc, line.c_str(), -1, &l, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old_font);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    DeleteObject(on);
    DeleteObject(hollow);
    DeleteObject(dot);
    DeleteObject(title);
    DeleteObject(body);
}

constexpr int kPanelW = 380, kPanelH = 168;  // at 96 dpi

// Where the panel's buttons are, for the painting and for the clicks alike.
struct PanelRects {
    RECT blow, now, cancel;
};
PanelRects panel_rects(const RECT& rc, int dpi) {
    const auto px = [dpi](int v) { return MulDiv(v, dpi, 96); };
    const int top = rc.top + px(kFlyH) + px(14), bottom = top + px(44), mid = (rc.left + rc.right) / 2;
    return PanelRects{RECT{rc.left + px(16), top, rc.right - px(16), bottom}, RECT{rc.left + px(16), top, mid - px(4), bottom},
                      RECT{mid + px(4), top, rc.right - px(16), bottom}};
}

// The panel that opens from the tray icon: the flyout's two lines and, under them, when the
// setting shows it, a button that says EMERGENCY BLOW. A click turns it into one confirmation,
// BLOW NOW and Cancel, in the same place (D53). Drawn here so `headroom ui --preview` can show it;
// the window, its clicks and the blow itself come after stage 2.
void paint_panel(HDC dc, const RECT& rc, const UiState& s, bool confirming, int dpi) {
    const auto px = [dpi](int v) { return MulDiv(v, dpi, 96); };
    RECT head = rc;
    head.bottom = rc.top + px(kFlyH);
    paint_flyout(dc, head, s, dpi);
    const RECT rest{rc.left, head.bottom, rc.right, rc.bottom};
    const HBRUSH bg = CreateSolidBrush(RGB(30, 31, 34));
    FillRect(dc, &rest, bg);
    DeleteObject(bg);
    const RECT line{rc.left + px(16), head.bottom, rc.right - px(16), head.bottom + 1};
    const HBRUSH rule = CreateSolidBrush(RGB(62, 63, 68));
    FillRect(dc, &line, rule);
    DeleteObject(rule);
    if (!s.blow.button) return;

    SetBkMode(dc, TRANSPARENT);
    const HFONT big = CreateFontW(-px(15), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                  CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    const HFONT caption_font = CreateFontW(-px(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                    CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    const HBRUSH red = CreateSolidBrush(RGB(196, 43, 28)), gray = CreateSolidBrush(RGB(70, 72, 78));
    const HBRUSH dark = CreateSolidBrush(RGB(118, 26, 17));  // the hold's fill: the same red, at 60% of its brightness
    const HGDIOBJ old_font = SelectObject(dc, big);
    const HGDIOBJ old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
    const HGDIOBJ old_brush = SelectObject(dc, red);
    const PanelRects at = panel_rects(rc, dpi);
    const int bottom = at.blow.bottom;
    const auto button = [&](const RECT& b, HBRUSH fill, const wchar_t* text) {
        SelectObject(dc, fill);
        RoundRect(dc, b.left, b.top, b.right, b.bottom, px(8), px(8));
        RECT t = b;
        SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, text, -1, &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    };
    // The red button that fires: while it is held, a darker red sweeps over it from the left, as far
    // as the hold has come; held a second, it says LET GO TO BLOW. Firing does not look at this.
    const auto firing_button = [&](const RECT& b, const wchar_t* text) {
        const double f = std::clamp(s.blow.hold, 0.0, 1.0);
        SelectObject(dc, red);
        RoundRect(dc, b.left, b.top, b.right, b.bottom, px(8), px(8));
        if (f > 0) {
            const int edge = b.left + static_cast<int>(std::lround(f * static_cast<double>(b.right - b.left)));
            const int saved = SaveDC(dc);
            IntersectClipRect(dc, b.left, b.top, edge, b.bottom);
            SelectObject(dc, dark);
            RoundRect(dc, b.left, b.top, b.right, b.bottom, px(8), px(8));
            RestoreDC(dc, saved);
        }
        RECT t = b;
        SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, f >= 1.0 ? L"LET GO TO BLOW" : text, -1, &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    };
    // What fires is a press held a second on the red button (D61), and the caption says so.
    wchar_t caption[160];
    if (!confirming) {
        firing_button(at.blow, L"EMERGENCY BLOW");  // its fill shows only when it fires (confirm = false)
        if (s.blow.fires_here) {  // [blow] confirm = false: this button fires
            if (s.blow.counted && s.blow.would_end > 0)
                swprintf_s(caption, L"hold EMERGENCY BLOW for a second \x00B7 ends %d programs", s.blow.would_end);
            else
                wcscpy_s(caption, L"hold EMERGENCY BLOW for a second");
        } else if (!s.blow.counted) {  // shown first, counted after (the review of the wiring's fixes, C)
            wcscpy_s(caption, L"counting what it would end\x2026");
        } else if (s.blow.would_end > 0) {
            swprintf_s(caption, L"ends %d programs \x00B7 %.1f GiB back \x00B7 your list survives", s.blow.would_end,
                       static_cast<double>(s.blow.bytes) / (1024.0 * 1024.0 * 1024.0));
        } else {
            wcscpy_s(caption, L"ends everything in your session but your list");
        }
    } else {
        firing_button(at.now, L"BLOW NOW");
        button(at.cancel, gray, L"Cancel");
        wcscpy_s(caption, L"Hold BLOW NOW for a second. Unsaved work is lost.");
    }
    SelectObject(dc, caption_font);
    SetTextColor(dc, RGB(190, 192, 198));
    RECT c{rc.left + px(16), bottom + px(8), rc.right - px(16), rc.bottom - px(8)};
    DrawTextW(dc, caption, -1, &c, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old_font);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    DeleteObject(red);
    DeleteObject(gray);
    DeleteObject(dark);
    DeleteObject(big);
    DeleteObject(caption_font);
}

// ---- opening a file as the user

// The desktop's own shell object, reached through Explorer's desktop window. What it starts is a
// child of Explorer with the user's ordinary token, whatever token this process has.
IShellDispatch2* desktop_shell() {
    IShellDispatch2* shell = nullptr;
    IShellWindows* windows = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(ShellWindows), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows)))) return nullptr;
    VARIANT where{}, none{};
    where.vt = VT_I4;
    where.lVal = CSIDL_DESKTOP;
    long hwnd = 0;
    IDispatch* desktop = nullptr;
    if (windows->FindWindowSW(&where, &none, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &desktop) == S_OK && desktop != nullptr) {
        IServiceProvider* provider = nullptr;
        IShellBrowser* browser = nullptr;
        IShellView* view = nullptr;
        IDispatch* background = nullptr;
        IShellFolderViewDual* folder = nullptr;
        IDispatch* application = nullptr;
        if (SUCCEEDED(desktop->QueryInterface(IID_PPV_ARGS(&provider))) &&
            SUCCEEDED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) &&
            SUCCEEDED(browser->QueryActiveShellView(&view)) &&
            SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background))) &&
            SUCCEEDED(background->QueryInterface(IID_PPV_ARGS(&folder))) && SUCCEEDED(folder->get_Application(&application)))
            application->QueryInterface(IID_PPV_ARGS(&shell));
        if (application != nullptr) application->Release();
        if (folder != nullptr) folder->Release();
        if (background != nullptr) background->Release();
        if (view != nullptr) view->Release();
        if (browser != nullptr) browser->Release();
        if (provider != nullptr) provider->Release();
        desktop->Release();
    }
    windows->Release();
    return shell;
}

bool open_as_user(const std::wstring& program, const std::wstring& file) {
    IShellDispatch2* shell = desktop_shell();
    if (shell == nullptr) return false;
    const BSTR what = SysAllocString(program.c_str());
    VARIANT args{}, dir{}, verb{}, show{};
    args.vt = VT_BSTR;
    args.bstrVal = SysAllocString((L"\"" + file + L"\"").c_str());
    show.vt = VT_I4;
    show.lVal = SW_SHOWNORMAL;
    const bool ok = SUCCEEDED(shell->ShellExecute(what, args, dir, verb, show));
    SysFreeString(what);
    VariantClear(&args);
    shell->Release();
    return ok;
}

// ---- the preview: icons and flyouts drawn to a PNG, with no window and no daemon

uint32_t crc32_of(const std::vector<uint8_t>& v) {
    uint32_t c = 0xFFFFFFFFu;
    for (const uint8_t b : v) {
        c ^= b;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

uint32_t adler32_of(const std::vector<uint8_t>& v) {
    uint32_t a = 1, b = 0;
    for (const uint8_t x : v) {
        a = (a + x) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

void be32(std::vector<uint8_t>& o, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) o.push_back(static_cast<uint8_t>((v >> shift) & 0xFFu));
}

// A PNG of straight-alpha 0xAARRGGBB pixels, stored without compression: small enough to write
// here, and any viewer reads it.
std::vector<uint8_t> png_bytes(int w, int h, const std::vector<uint32_t>& argb) {
    std::vector<uint8_t> raw;
    raw.reserve((static_cast<size_t>(w) * 4 + 1) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);  // no filter
        for (int x = 0; x < w; ++x) {
            const uint32_t p = argb[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
            raw.push_back(static_cast<uint8_t>((p >> 16) & 0xFFu));
            raw.push_back(static_cast<uint8_t>((p >> 8) & 0xFFu));
            raw.push_back(static_cast<uint8_t>(p & 0xFFu));
            raw.push_back(static_cast<uint8_t>(p >> 24));
        }
    }
    std::vector<uint8_t> z{0x78, 0x01};
    for (size_t off = 0; off < raw.size();) {
        const size_t len = std::min<size_t>(65535, raw.size() - off);
        z.push_back(off + len == raw.size() ? uint8_t{1} : uint8_t{0});
        z.push_back(static_cast<uint8_t>(len & 0xFFu));
        z.push_back(static_cast<uint8_t>(len >> 8));
        z.push_back(static_cast<uint8_t>(~len & 0xFFu));
        z.push_back(static_cast<uint8_t>((~len >> 8) & 0xFFu));
        z.insert(z.end(), raw.begin() + static_cast<ptrdiff_t>(off), raw.begin() + static_cast<ptrdiff_t>(off + len));
        off += len;
    }
    be32(z, adler32_of(raw));
    std::vector<uint8_t> out{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    const auto chunk = [&out](const char* type, const std::vector<uint8_t>& data) {
        std::vector<uint8_t> body(type, type + 4);
        body.insert(body.end(), data.begin(), data.end());
        be32(out, static_cast<uint32_t>(data.size()));
        out.insert(out.end(), body.begin(), body.end());
        be32(out, crc32_of(body));
    };
    std::vector<uint8_t> ihdr;
    be32(ihdr, static_cast<uint32_t>(w));
    be32(ihdr, static_cast<uint32_t>(h));
    for (const uint8_t b : {uint8_t{8}, uint8_t{6}, uint8_t{0}, uint8_t{0}, uint8_t{0}}) ihdr.push_back(b);  // 8-bit RGBA
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    return out;
}

// `panel`: 0 the flyout, 1 the panel, 2 the panel asking for its one confirmation.
std::vector<uint32_t> render_flyout(const UiState& s, int w, int h, int panel = 0) {
    std::vector<uint32_t> out(static_cast<size_t>(w) * static_cast<size_t>(h), 0xFF000000u);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const HDC dc = CreateCompatibleDC(nullptr);
    const HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp != nullptr && bits != nullptr) {
        const HGDIOBJ old = SelectObject(dc, bmp);
        const RECT rc{0, 0, w, h};
        if (panel == 0)
            paint_flyout(dc, rc, s, 96);
        else
            paint_panel(dc, rc, s, panel == 2, 96);
        GdiFlush();
        std::memcpy(out.data(), bits, out.size() * sizeof(uint32_t));
        for (uint32_t& p : out) p |= 0xFF000000u;
        SelectObject(dc, old);
    }
    if (bmp != nullptr) DeleteObject(bmp);
    DeleteDC(dc);
    return out;
}

// One sheet: every icon state at 16 px (as it is, and enlarged) and 32 px, four flyouts, the panel
// and its question, and the question held (docs/guide/build.py crops it by these places).
std::vector<uint32_t> preview_sheet(int& w, int& h) {
    w = 840;
    h = 820;
    std::vector<uint32_t> sheet(static_cast<size_t>(w) * static_cast<size_t>(h), 0xFFC9CED6u);
    const auto put = [&](int x0, int y0, const std::vector<uint32_t>& src, int sw, int sh, int zoom) {
        for (int sy = 0; sy < sh; ++sy)
            for (int sx = 0; sx < sw; ++sx) {
                const uint32_t p = src[static_cast<size_t>(sy) * static_cast<size_t>(sw) + static_cast<size_t>(sx)];
                const uint32_t a = p >> 24;
                for (int zy = 0; zy < zoom; ++zy)
                    for (int zx = 0; zx < zoom; ++zx) {
                        const int X = x0 + sx * zoom + zx, Y = y0 + sy * zoom + zy;
                        if (X < 0 || X >= w || Y < 0 || Y >= h) continue;
                        uint32_t& d = sheet[static_cast<size_t>(Y) * static_cast<size_t>(w) + static_cast<size_t>(X)];
                        uint32_t mixed = 0xFF000000u;
                        for (int shift = 0; shift <= 16; shift += 8) {
                            const uint32_t sc = (p >> shift) & 0xFFu, dc = (d >> shift) & 0xFFu;
                            mixed |= ((sc * a + dc * (255u - a)) / 255u) << shift;
                        }
                        d = mixed;
                    }
            }
    };
    const struct {
        Look look;
        int level;
    } icons[] = {{Look::Enforcing, 2}, {Look::Idle, 2}, {Look::Off, 2}, {Look::Alert, 2}, {Look::Enforcing, 0}, {Look::Enforcing, 4}};
    // The tray icon as the taskbar shows it: at 16, 24 and 36 pixels (a display at 100%, 150% and
    // 225%), on a dark taskbar and on a light one; and the largest once more, three times its
    // size, to look at closely.
    const auto band = [&](int top, int height, uint32_t color) {
        for (int y = top; y < top + height && y < h; ++y)
            for (int bx = 10; bx < w - 10; ++bx) sheet[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(bx)] = color;
    };
    band(10, 56, 0xFF1F1F1Fu);
    band(72, 56, 0xFFF3F3F3u);
    band(134, 124, 0xFF1F1F1Fu);
    int x = 24;
    for (const auto& i : icons) {
        for (const int top : {10, 72}) {
            put(x, top + 20, icon_pixels(16, i.look, i.level), 16, 16, 1);
            put(x + 28, top + 16, icon_pixels(24, i.look, i.level), 24, 24, 1);
            put(x + 64, top + 10, icon_pixels(36, i.look, i.level), 36, 36, 1);
        }
        put(x + 6, 142, icon_pixels(36, i.look, i.level), 36, 36, 3);
        x += 134;
    }
    UiState on;
    on.trees = 3;
    on.demoted = 12;
    UiState off = on;
    off.enabled = false;
    off.demoted = 0;  // off puts every demoted process back; the launched trees stay, without limits
    UiState away = on;
    away.away = true;
    away.level = 3;
    UiState alert = on;
    alert.alert = "config refused, line 4: enter_cores must be a number";
    const UiState* flyouts[] = {&on, &off, &away, &alert};
    for (int i = 0; i < 4; ++i)
        put(20 + (i % 2) * 410, 274 + (i / 2) * 82, render_flyout(*flyouts[i], kFlyW, kFlyH), kFlyW, kFlyH, 1);
    // The panel that opens from the tray icon, with the EMERGENCY BLOW button, and the same panel
    // after a click, asking once. The figures are examples.
    UiState with_button = on;
    with_button.blow.button = true;
    with_button.blow.would_end = 167;
    with_button.blow.bytes = 14173392076ull;  // 13.2 GiB
    put(20, 450, render_flyout(with_button, kPanelW, kPanelH, 1), kPanelW, kPanelH, 1);
    put(430, 450, render_flyout(with_button, kPanelW, kPanelH, 2), kPanelW, kPanelH, 1);
    // The question held: the darker fill over BLOW NOW at 60% of the second, and full, when the
    // button says LET GO TO BLOW.
    UiState held = with_button;
    held.blow.hold = 0.6;
    put(20, 640, render_flyout(held, kPanelW, kPanelH, 2), kPanelW, kPanelH, 1);
    held.blow.hold = 1.0;
    put(430, 640, render_flyout(held, kPanelW, kPanelH, 2), kPanelW, kPanelH, 1);
    return sheet;
}

bool write_file(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const bool ok = WriteFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) && put == bytes.size();
    CloseHandle(f);
    return ok;
}

constexpr UINT kMsgTray = WM_APP + 1, kMsgState = WM_APP + 2, kMsgConfig = WM_APP + 3, kMsgStop = WM_APP + 4,
               kMsgBlowPanel = WM_APP + 5;
constexpr UINT_PTR kTimerHide = 1, kTimerTray = 2, kTimerArm = 3, kTimerHold = 4;
constexpr UINT kHoldTickMs = 15;  // the hold's fill is redrawn this often while it grows
constexpr wchar_t kMainClass[] = L"HeadroomUi", kFlyClass[] = L"HeadroomFlyout", kPanelClass[] = L"HeadroomPanel";

constexpr UINT kQuestionMs = 15000;  // the question (BLOW NOW / Cancel) closes by itself after this

// Is the input message being handled now a pointer's (mouse, touch, pen, touchpad) and from the
// hardware, rather than posted, sent or injected by a program? Both fields are asked: only the
// device type is documented as reset for a sent message (the review of the wiring's fixes, B2).
bool from_hardware() {
    INPUT_MESSAGE_SOURCE src{};
    if (GetCurrentInputMessageSource(&src) == FALSE || src.originId != IMO_HARDWARE) return false;
    return src.deviceType == IMDT_MOUSE || src.deviceType == IMDT_TOUCH || src.deviceType == IMDT_PEN ||
           src.deviceType == IMDT_TOUCHPAD;
}

// Does a click made at message time `t` answer what the panel shows? Only if that has been drawn,
// and at least `guard` ms before the click, both on the tick count (GetMessageTime, GetTickCount).
// Signed: a click made before the drawing, or queued while the UI thread was busy, is never "after"
// it, however the 32-bit tick wraps. Counted from the drawing, not from the request that showed it:
// input waits in the queue while the UI thread is busy and paint waits for input, so a quick
// double-click could otherwise answer a question nobody saw (the final review of the blow, B1).
bool click_counts(bool drawn, DWORD drawn_at, DWORD t, DWORD guard) {
    return drawn && static_cast<LONG>(t - drawn_at) >= static_cast<LONG>(guard);
}

// D61: a whole-session blow fires only by PRESS AND HOLD. Does a press fire? Only one made the
// guard's time after its button was drawn (by the press's own message time) and held at least
// `hold` (by the press's and the release's own message times, so a late UI thread changes
// nothing); across the tick's wrap. A click, either click of a double-click, a press made too soon
// after the drawing or queued before it: none fires.
constexpr DWORD kHoldMs = 1000;
bool hold_fires(bool drawn, DWORD drawn_at, DWORD down_t, DWORD up_t, DWORD guard, DWORD hold) {
    return click_counts(drawn, drawn_at, down_t, guard) && static_cast<LONG>(up_t - down_t) >= static_cast<LONG>(hold);
}

// How far a hold has come, 0 to 1, for the fill only (never for firing, which hold_fires decides on
// the button-up): 0 before and at the press, 1 at and after `hold`, by signed tick arithmetic so
// that it is right across the 32-bit tick's wrap.
double hold_progress(DWORD down_t, DWORD now, DWORD hold) {
    const LONG since = static_cast<LONG>(now - down_t);
    if (since <= 0) return 0.0;
    if (hold == 0 || since >= static_cast<LONG>(hold)) return 1.0;
    return static_cast<double>(since) / static_cast<double>(hold);
}

}  // namespace

// ------------------------------------------------------------------ the UI thread

struct Ui::Impl {
    UiHooks hooks;
    std::thread worker;
    HANDLE ready = nullptr;
    HWND wnd = nullptr, fly = nullptr;
    UINT taskbar_created = 0;
    std::mutex m;  // guards the four below
    UiState pending;
    UiConfig pending_cfg;
    bool announce = false;
    std::string report;
    std::atomic<bool> tray_ok{false};
    // The UI thread's own.
    UiState state;
    UiConfig cfg;
    HICON icon = nullptr;
    bool tray_added = false;
    int tray_tries = 0;
    Look shown_look = Look::Idle;
    int shown_level = -1;
    std::string shown_tip;
    bool remember = false;
    // The panel that opens from the tray icon, with the EMERGENCY BLOW button (D53).
    HWND panel = nullptr;
    bool confirming = false;       // the button has been clicked once: BLOW NOW and Cancel are showing
    UiState::Blow panel_blow;      // what a blow would end, read when the panel opened
    bool drawn = false;            // what the panel shows now (the question, or the button) has been painted ...
    DWORD drawn_at = 0;            // ... at this tick: a click counts only from the guard's time after it (B1)
    bool hw_down = false;          // a hardware button-down on the panel, waiting for its button-up
    DWORD down_t = 0;              // the message time of that hardware button-down ...
    int down_on = 0;               // ... and the button it was on (button_at), for press and hold (D61)
    bool holding = false;          // that press counts, on the button that fires: its fill is drawn (kTimerHold)
    bool hold_over = false;        // ... and the pointer is over that button now (the capture still reports it)
    bool blow_registered = false;

    void run();
    LRESULT on_message(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT panel_message(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    void show_panel(bool confirm);
    void retitle();
    int button_at(HWND h, LPARAM lp) const;
    void start_hold();
    void refresh_hold();
    void stop_hold();
    void hide_panel();
    void fire_blow(const char* how);
    void blow_hotkey();
    void refresh_tray(bool force);
    void remove_tray();
    void register_hotkeys();
    void show_flyout();
    void menu(int x, int y);
    static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
};

LRESULT CALLBACK Ui::Impl::proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE)
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    return self != nullptr ? self->on_message(h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

void Ui::Impl::remove_tray() {
    if (!tray_added) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = wnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    tray_added = false;
    tray_ok.store(false);
}

void Ui::Impl::refresh_tray(bool force) {
    if (!cfg.tray) {
        remove_tray();
        return;
    }
    const Look look = look_of(state);
    const std::string tip = "Headroom \xC2\xB7 " + (state.alert.empty() ? ui_status_line(state) : state.alert);
    if (tray_added && !force && look == shown_look && state.level == shown_level && tip == shown_tip) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = wnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = kMsgTray;
    const HICON fresh = make_icon(GetSystemMetricsForDpi(SM_CXSMICON, static_cast<UINT>(dpi_of(wnd))), look, state.level);
    nid.hIcon = fresh;
    wcsncpy_s(nid.szTip, wide(tip).c_str(), _TRUNCATE);
    if (!tray_added) {
        tray_added = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
        if (tray_added) {
            nid.uVersion = NOTIFYICON_VERSION_4;
            Shell_NotifyIconW(NIM_SETVERSION, &nid);
        } else if (tray_tries++ < 30) {
            SetTimer(wnd, kTimerTray, 2000, nullptr);  // at logon the taskbar may not be there yet
        }
    } else {
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
    tray_ok.store(tray_added);
    if (icon != nullptr) DestroyIcon(icon);
    icon = fresh;
    shown_look = look;
    shown_level = state.level;
    shown_tip = tip;
}

void Ui::Impl::register_hotkeys() {
    const std::pair<const char*, const std::string*> keys[] = {{"up", &cfg.up}, {"down", &cfg.down}, {"toggle", &cfg.toggle},
                                                                {"blow", &cfg.blow}};
    std::string rep;
    blow_registered = false;
    for (int i = 0; i < 4; ++i) {
        UnregisterHotKey(wnd, i + 1);
        Hotkey hk;
        std::string result;
        if (!parse_hotkey(*keys[i].second, hk)) {
            result = "not a hotkey";
        } else if (hk.vk == 0) {
            result = "none";
        } else if (RegisterHotKey(wnd, i + 1, hk.mods | (i == 3 ? static_cast<UINT>(MOD_NOREPEAT) : 0u), hk.vk)) {
            // The blow's key gives one WM_HOTKEY per press: held past the repeat delay, it would
            // answer its own question (the review of the blow's wiring, 3).
            result = "ok";
            if (i == 3) blow_registered = true;  // the blow's WM_HOTKEY counts only while the key is ours
        } else {
            const DWORD e = GetLastError();
            result = e == ERROR_HOTKEY_ALREADY_REGISTERED ? std::string("in use by another program") : "refused (error " + std::to_string(e) + ")";
        }
        rep += std::string(rep.empty() ? "" : "; ") + keys[i].first + " " + *keys[i].second + ": " + result;
    }
    {
        std::lock_guard<std::mutex> g(m);
        report = rep;
    }
    if (hooks.log) hooks.log("hotkeys", rep);
}

void Ui::Impl::show_flyout() {
    if (!cfg.flyout || fly == nullptr) return;
    QUERY_USER_NOTIFICATION_STATE q = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&q)) && (q == QUNS_RUNNING_D3D_FULL_SCREEN || q == QUNS_PRESENTATION_MODE))
        return;  // never over a fullscreen game or a presentation
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int dpi = dpi_of(fly), w = MulDiv(kFlyW, dpi, 96), hgt = MulDiv(kFlyH, dpi, 96);
    SetWindowPos(fly, HWND_TOPMOST, wa.left + (wa.right - wa.left - w) / 2, wa.bottom - hgt - MulDiv(56, dpi, 96), w, hgt,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(fly, nullptr, FALSE);
    SetTimer(fly, kTimerHide, static_cast<UINT>(std::max(200, cfg.flyout_ms)), nullptr);
}

void Ui::Impl::menu(int x, int y) {
    const UiState s = state;  // the menu shows one moment
    const HMENU root = CreatePopupMenu(), levels = CreatePopupMenu(), heavier = CreatePopupMenu(), spare = CreatePopupMenu();
    const auto add = [](HMENU mn, UINT id, const std::string& text, UINT flags = 0) {
        AppendMenuW(mn, MF_STRING | flags, id, wide(text).c_str());
    };
    add(root, 0, "Headroom \xC2\xB7 " + ui_status_line(s), MF_GRAYED);
    if (!s.alert.empty()) add(root, 0, s.alert, MF_GRAYED);
    AppendMenuW(root, MF_SEPARATOR, 0, nullptr);
    add(root, 1, s.enabled ? "Turn off (lift every limit)" : "Turn on");
    for (int i = 0; i <= s.max_level; ++i)
        add(levels, static_cast<UINT>(10 + i),
            i == 0 ? std::string("0: priority only") : std::to_string(i) + (i == 1 ? " core kept for you" : " cores kept for you"),
            i == s.level ? MF_CHECKED : 0u);
    AppendMenuW(root, MF_POPUP, reinterpret_cast<UINT_PTR>(levels), L"Level");
    AppendMenuW(root, MF_SEPARATOR, 0, nullptr);
    for (size_t i = 0; i < s.launched.size() && i < 8; ++i) add(root, 0, s.launched[i].text, MF_GRAYED);
    for (size_t i = 0; i < s.busy.size() && i < 8; ++i) add(heavier, static_cast<UINT>(200 + i), s.busy[i].text);
    for (size_t i = 0; i < s.heavy.size() && i < 8; ++i) add(spare, static_cast<UINT>(100 + i), s.heavy[i].text);
    AppendMenuW(root, MF_POPUP | (s.busy.empty() ? MF_GRAYED : 0u), reinterpret_cast<UINT_PTR>(heavier), L"Treat as heavy");
    AppendMenuW(root, MF_POPUP | (s.heavy.empty() ? MF_GRAYED : 0u), reinterpret_cast<UINT_PTR>(spare), L"Never demote");
    add(root, 300, "Remember these choices as rules", remember ? MF_CHECKED : 0u);
    AppendMenuW(root, MF_SEPARATOR, 0, nullptr);
    add(root, 400, "Open the log");
    add(root, 401, "Open the config");
    AppendMenuW(root, MF_SEPARATOR, 0, nullptr);
    if (cfg.blow_button) {
        AppendMenuW(root, MF_SEPARATOR, 0, nullptr);
        add(root, 600, "EMERGENCY BLOW\xE2\x80\xA6");
    }
    add(root, 500, "Quit Headroom (restores everything)");
    SetForegroundWindow(wnd);  // or the menu would not close on a click elsewhere
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(root, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, x, y, 0, wnd, nullptr));
    PostMessageW(wnd, WM_NULL, 0, 0);
    DestroyMenu(root);  // and its submenus
    if (cmd == 1) {
        if (hooks.toggle) hooks.toggle();
    } else if (cmd >= 10 && cmd <= 10u + static_cast<UINT>(std::max(0, s.max_level))) {
        if (hooks.set_level) hooks.set_level(static_cast<int>(cmd) - 10);
    } else if (cmd >= 100 && cmd < 100 + s.heavy.size()) {
        if (hooks.tag) hooks.tag(s.heavy[cmd - 100].pid, false, remember);
    } else if (cmd >= 200 && cmd < 200 + s.busy.size()) {
        if (hooks.tag) hooks.tag(s.busy[cmd - 200].pid, true, remember);
    } else if (cmd == 300) {
        remember = !remember;
    } else if (cmd == 400) {
        open_as_user(L"notepad.exe", cfg.log_path);
    } else if (cmd == 401) {
        if (hooks.config_file) open_as_user(L"notepad.exe", hooks.config_file());
    } else if (cmd == 500) {
        if (hooks.quit) hooks.quit();
    } else if (cmd == 600) {
        // The menu's entry only ever opens the panel at its question, even with the confirmation
        // turned off: a menu can be driven by posted messages, the panel's button only by hand.
        show_panel(true);
    }
}

// ---- the panel: the status and, under it, EMERGENCY BLOW with its one confirmation

// However it was opened (the tray icon, the menu, the hotkey, `headroom blow --fire --yes`), only a
// press held a second on its red button fires (D61).
void Ui::Impl::show_panel(bool confirm) {
    if (panel == nullptr) return;
    // A request for the question while it is shown changes nothing: no new count, no new guard
    // time, so a script asking again and again cannot keep BLOW NOW unclickable (the review of the wiring's fixes, D1).
    if (confirm && confirming && IsWindowVisible(panel)) return;
    confirming = confirm && cfg.blow_button;
    hw_down = false;
    stop_hold();
    if (GetCapture() == panel) ReleaseCapture();
    drawn = false;  // a click counts only from when this is painted (the final review of the blow, B1)
    if (confirming) SetTimer(panel, kTimerArm, kQuestionMs, nullptr);  // the question closes by itself (D1)
    retitle();
    // Shown first, counted after: on a crawling machine the look at the process table can take a
    // while, and the panel should not wait for it (the review of the wiring's fixes, C).
    panel_blow = UiState::Blow{};
    panel_blow.counted = false;
    panel_blow.button = cfg.blow_button;
    const int dpi = dpi_of(panel), w = MulDiv(kPanelW, dpi, 96), hgt = MulDiv(cfg.blow_button ? kPanelH : kFlyH, dpi, 96);
    // Over the tray icon when its place is known, else in the corner by the clock; inside the work area.
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int gap = MulDiv(12, dpi, 96);
    int x = wa.right - w - gap;
    NOTIFYICONIDENTIFIER id{};
    id.cbSize = sizeof(id);
    id.hWnd = wnd;
    id.uID = 1;
    RECT icon_at{};
    if (tray_added && SUCCEEDED(Shell_NotifyIconGetRect(&id, &icon_at)))
        x = std::clamp(static_cast<int>((icon_at.left + icon_at.right) / 2 - w / 2), static_cast<int>(wa.left) + gap,
                       std::max(static_cast<int>(wa.left) + gap, static_cast<int>(wa.right) - w - gap));
    SetWindowPos(panel, HWND_TOPMOST, x, wa.bottom - hgt - gap, w, hgt, SWP_SHOWWINDOW | (cfg.quiet_panel ? SWP_NOACTIVATE : 0u));
    if (!cfg.quiet_panel) SetForegroundWindow(panel);  // so that a click elsewhere closes it
    InvalidateRect(panel, nullptr, FALSE);
    UpdateWindow(panel);  // painted now, "counting"
    if (hooks.blow_look) panel_blow = hooks.blow_look();
    panel_blow.counted = true;
    panel_blow.button = cfg.blow_button;
    InvalidateRect(panel, nullptr, FALSE);
}

void Ui::Impl::hide_panel() {
    if (panel == nullptr) return;
    KillTimer(panel, kTimerArm);
    confirming = false;
    retitle();
    hw_down = false;
    stop_hold();
    if (GetCapture() == panel) ReleaseCapture();
    drawn = false;
    ShowWindow(panel, SW_HIDE);
}

// The panel's title is not drawn, but screen readers read it, and tests: it says what to hold when
// there is something to hold (D61).
void Ui::Impl::retitle() {
    if (panel == nullptr) return;
    const wchar_t* t = L"Headroom";
    if (confirming)
        t = L"Headroom: the emergency blow's question: hold BLOW NOW for a second to fire it";
    else if (cfg.blow_button && !cfg.blow_confirm)
        t = L"Headroom: hold EMERGENCY BLOW for a second to fire it";
    SetWindowTextW(panel, t);
}

// Which of the panel's buttons a point in its client area is on: 1 EMERGENCY BLOW, 2 BLOW NOW,
// 3 Cancel, 0 none.
int Ui::Impl::button_at(HWND h, LPARAM lp) const {
    RECT rc{};
    GetClientRect(h, &rc);
    const PanelRects at = panel_rects(rc, dpi_of(h));
    const POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
    if (!confirming) return PtInRect(&at.blow, p) ? 1 : 0;
    if (PtInRect(&at.now, p)) return 2;
    return PtInRect(&at.cancel, p) ? 3 : 0;
}

// The hold's fill (the owner's idea), drawing only: a press that counts on the button that fires
// starts a repaint timer, and the fill shows the time since the press while the pointer is over that
// button (off it, letting go fires nothing, so no fill). Full, the timer stops; moves still show or
// hide it. Nothing here fires: hold_fires decides that, on the button-up, as before.
void Ui::Impl::start_hold() {
    holding = true;
    hold_over = true;
    SetTimer(panel, kTimerHold, kHoldTickMs, nullptr);
    refresh_hold();
}

void Ui::Impl::refresh_hold() {
    if (!holding || panel == nullptr) return;
    const double done = hold_progress(down_t, GetTickCount(), kHoldMs);
    if (done >= 1.0) KillTimer(panel, kTimerHold);
    const double shown = hold_over ? done : 0.0;
    if (shown != panel_blow.hold) {
        panel_blow.hold = shown;
        InvalidateRect(panel, nullptr, FALSE);
    }
}

// Release, a capture lost, hide (Cancel, the timeout, Escape, Alt+F4, a click elsewhere, the stop):
// the timer is killed and the fill is empty at once.
void Ui::Impl::stop_hold() {
    holding = false;
    hold_over = false;
    if (panel == nullptr) return;
    KillTimer(panel, kTimerHold);
    if (panel_blow.hold != 0.0) {
        panel_blow.hold = 0.0;
        InvalidateRect(panel, nullptr, FALSE);
    }
}

void Ui::Impl::fire_blow(const char* how) {
    hide_panel();
    if (hooks.log) hooks.log("blow_asked", how);
    if (hooks.blow) hooks.blow(how);
}

// The hotkey only opens the panel at its question; nothing fires from the keyboard, only a
// hardware click on BLOW NOW (the review of the wiring's fixes, B1 and C). Injected keystrokes pass
// every key-state test, and a real tap on a crawling machine can be gone before a late UI thread
// looks; a click's hardware origin travels with its message.
void Ui::Impl::blow_hotkey() {
    if (!cfg.blow_button) return;  // no panel to open
    if (hooks.log && !(confirming && panel != nullptr && IsWindowVisible(panel))) hooks.log("blow_panel", "the hotkey");
    show_panel(true);
}

LRESULT Ui::Impl::panel_message(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            const HDC dc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            UiState shown = state;
            shown.blow = panel_blow;
            shown.blow.fires_here = !cfg.blow_confirm;
            if (panel_blow.button)
                paint_panel(dc, rc, shown, confirming, dpi_of(h));
            else
                paint_flyout(dc, rc, shown, dpi_of(h));
            EndPaint(h, &ps);
            if (!drawn) {  // what it shows is on the screen from now: the guard counts from here (B1)
                drawn = true;
                drawn_at = GetTickCount();
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && !cfg.quiet_panel) hide_panel();  // a click anywhere else closes it
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) hide_panel();
            return 0;
        case WM_CLOSE:  // Alt+F4 on the panel hides it; it lives as long as the daemon (the review of the wiring's fixes, D3)
            hide_panel();
            return 0;
        case WM_TIMER:
            if (wp == kTimerArm) hide_panel();  // the question's time is over (D1)
            if (wp == kTimerHold) refresh_hold();  // the fill only: never a fire
            return 0;
        case WM_LBUTTONDOWN: {
            // A press counts only from a pointer's hardware (B2). The panel captures the mouse, so the
            // press's button-up comes back here wherever it is released (D61). Where the press came
            // from, and when, are read before anything else runs, as for the button-up.
            const bool hand = from_hardware();
            const DWORD pressed = static_cast<DWORD>(GetMessageTime());
            stop_hold();
            hw_down = hand;
            down_t = pressed;
            down_on = button_at(h, lp);
            if (!hw_down) return 0;
            SetCapture(h);
            // The fill starts for a press on the button that fires that counts as hold_fires will count
            // it: the button drawn at least the guard before the press. Any other press shows no fill.
            const bool fires = panel_blow.button && ((confirming && down_on == 2) || (!confirming && down_on == 1 && !cfg.blow_confirm));
            if (fires && click_counts(drawn, drawn_at, down_t, std::max<DWORD>(600, GetDoubleClickTime()))) start_hold();
            return 0;
        }
        case WM_MOUSEMOVE:
            if (!holding) break;
            hold_over = button_at(h, lp) == down_on;  // off the button, letting go fires nothing: no fill
            refresh_hold();
            return 0;
        case WM_CAPTURECHANGED:
            if (reinterpret_cast<HWND>(lp) != h) {  // the press was taken away: it counts for nothing
                hw_down = false;
                stop_hold();
            }
            return 0;
        case WM_LBUTTONUP: {
            // D61: the whole session fires only by PRESS AND HOLD: a hardware press on BLOW NOW (with
            // confirm = false, on EMERGENCY BLOW) made the guard's time after that button was drawn,
            // held a second, and released on the same button, by the two messages' own times
            // (hold_fires). Nothing else fires: a click, a double-click, a posted, sent or injected
            // press, a press released elsewhere. The quiet demo's panel, whose hooks only print, takes
            // a single posted click, so that tests/ui.ps1 can drive it.
            const bool pressed = hw_down;
            const DWORD pressed_at = down_t;
            const int pressed_on = down_on;
            // Where this release came from, and when, are read before the capture is let go:
            // ReleaseCapture sends messages of its own (WM_CAPTURECHANGED), and the input source of a
            // message is documented only for as long as nothing else is sent (the review of the hold).
            const bool hand = from_hardware();
            const DWORD up_t = static_cast<DWORD>(GetMessageTime());
            hw_down = false;
            stop_hold();  // the fill empties at once; what fires is decided below, as before
            if (GetCapture() == h) ReleaseCapture();
            if (!cfg.quiet_panel && !(pressed && hand)) return 0;
            if (!panel_blow.button) {
                hide_panel();
                return 0;
            }
            const int on = button_at(h, lp);
            if (!cfg.quiet_panel && on != pressed_on) return 0;  // released on another button, or off the panel
            const DWORD guard = std::max<DWORD>(600, GetDoubleClickTime());
            const bool held = cfg.quiet_panel || hold_fires(drawn, drawn_at, pressed_at, up_t, guard, kHoldMs);
            if (on == 1) {  // EMERGENCY BLOW
                if (cfg.blow_confirm) {  // a click asks the question; the question then needs the hold
                    confirming = true;
                    drawn = false;  // the question counts from when it is painted
                    retitle();
                    SetTimer(h, kTimerArm, kQuestionMs, nullptr);
                    InvalidateRect(h, nullptr, FALSE);
                } else if (held) {
                    fire_blow("the panel's button, held");
                }
            } else if (on == 2) {  // BLOW NOW
                if (held) fire_blow("the panel's button, confirmed and held");
            } else if (on == 3) {  // Cancel hides the panel (D61)
                hide_panel();
            }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

LRESULT Ui::Impl::on_message(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (h == fly && fly != nullptr) {
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            const HDC dc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            paint_flyout(dc, rc, state, dpi_of(h));
            EndPaint(h, &ps);
            return 0;
        }
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_TIMER && wp == kTimerHide) {
            KillTimer(h, kTimerHide);
            ShowWindow(h, SW_HIDE);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
    if (h == panel && panel != nullptr) return panel_message(h, msg, wp, lp);
    if (msg == taskbar_created && msg != 0) {  // Explorer restarted: the icon went with it
        tray_added = false;
        refresh_tray(true);
        return 0;
    }
    switch (msg) {
        case WM_HOTKEY: {
            // Every detent still in the queue is taken with this one (spec 14: coalesce).
            std::vector<int> steps;
            int toggles = 0, blows = 0;
            const auto take = [&](WPARAM id) {
                if (id == 1)
                    steps.push_back(1);
                else if (id == 2)
                    steps.push_back(-1);
                else if (id == 3)
                    ++toggles;
                else if (id == 4 && (cfg.quiet_panel || blow_registered))
                    ++blows;  // only while the blow key is ours; it only opens the panel (the review of the wiring's fixes, C)
            };
            take(wp);
            MSG more{};
            while (PeekMessageW(&more, h, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) take(more.wParam);
            if ((!steps.empty() || toggles != 0) && hooks.turn) hooks.turn(steps, toggles, "the hotkey");
            if (blows != 0) blow_hotkey();  // opens the panel at its question; nothing fires from the keyboard
            return 0;
        }
        case kMsgState: {
            bool show = false;
            {
                std::lock_guard<std::mutex> g(m);
                state = pending;
                show = announce;
                announce = false;
            }
            refresh_tray(false);
            if (show)
                show_flyout();
            else if (fly != nullptr && IsWindowVisible(fly))
                InvalidateRect(fly, nullptr, FALSE);
            if (panel != nullptr && IsWindowVisible(panel)) InvalidateRect(panel, nullptr, FALSE);
            return 0;
        }
        case kMsgConfig: {
            {
                std::lock_guard<std::mutex> g(m);
                cfg = pending_cfg;
            }
            register_hotkeys();
            refresh_tray(true);
            if (!cfg.flyout && fly != nullptr) ShowWindow(fly, SW_HIDE);
            return 0;
        }
        case kMsgBlowPanel:  // `headroom blow --fire --yes`: the question, for a human to answer
            if (cfg.blow_button) show_panel(true);
            return 0;
        case kMsgTray: {
            const UINT ev = LOWORD(lp);
            if (ev == WM_CONTEXTMENU)
                menu(static_cast<short>(LOWORD(wp)), static_cast<short>(HIWORD(wp)));
            else if (ev == NIN_SELECT || ev == NIN_KEYSELECT)
                show_panel(false);  // a left click: the status, and the EMERGENCY BLOW button under it
            return 0;
        }
        case WM_TIMER:
            if (wp == kTimerTray) {
                KillTimer(h, kTimerTray);
                refresh_tray(true);
            }
            return 0;
        case kMsgStop:
            EndMenu();
            for (int i = 1; i <= 4; ++i) UnregisterHotKey(h, i);
            hide_panel();
            remove_tray();
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void Ui::Impl::run() {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kMainClass;
    RegisterClassExW(&wc);
    wc.lpszClassName = kFlyClass;
    RegisterClassExW(&wc);
    wc.lpszClassName = kPanelClass;
    RegisterClassExW(&wc);
    taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    // A top-level window that is never shown: a message-only window would not hear TaskbarCreated.
    wnd = CreateWindowExW(0, kMainClass, L"Headroom", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, inst, this);
    const HWND f = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, kFlyClass,
                                   L"Headroom", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, inst, this);
    fly = f;
    if (fly != nullptr) {
        SetLayeredWindowAttributes(fly, 0, 242, LWA_ALPHA);
        const int round = 2;  // DWMWCP_ROUND; Windows 11, ignored before it
        DwmSetWindowAttribute(fly, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
    }
    // The panel takes clicks and the focus, unlike the flyout: it closes when the focus goes elsewhere.
    const HWND pn = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kPanelClass, L"Headroom", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                                    inst, this);
    panel = pn;
    if (panel != nullptr) {
        const int round = 2;
        DwmSetWindowAttribute(panel, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
    }
    if (wnd != nullptr) {
        register_hotkeys();
        refresh_tray(true);
    }
    SetEvent(ready);
    if (wnd != nullptr) {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (fly != nullptr) DestroyWindow(fly);
    if (panel != nullptr) DestroyWindow(panel);
    if (icon != nullptr) DestroyIcon(icon);
    icon = nullptr;
    if (com) CoUninitialize();
}

Ui::Ui() : p_(std::make_unique<Impl>()) {}

Ui::~Ui() { stop(); }

bool Ui::start(const UiConfig& c, UiHooks hooks) {
    if (p_->worker.joinable()) return p_->wnd != nullptr;
    p_->hooks = std::move(hooks);
    p_->cfg = c;
    p_->pending_cfg = c;
    p_->ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    p_->worker = std::thread([this] { p_->run(); });
    WaitForSingleObject(p_->ready, 10000);
    return p_->wnd != nullptr;
}

void Ui::configure(const UiConfig& c) {
    {
        std::lock_guard<std::mutex> g(p_->m);
        p_->pending_cfg = c;
    }
    if (p_->wnd != nullptr) PostMessageW(p_->wnd, kMsgConfig, 0, 0);
}

void Ui::update(const UiState& s, bool announce) {
    {
        std::lock_guard<std::mutex> g(p_->m);
        p_->pending = s;
        p_->announce = p_->announce || announce;
    }
    if (p_->wnd != nullptr) PostMessageW(p_->wnd, kMsgState, 0, 0);
}

void Ui::show_blow_panel() {
    if (p_->wnd != nullptr) PostMessageW(p_->wnd, kMsgBlowPanel, 0, 0);
}

void Ui::stop() {
    if (!p_->worker.joinable()) return;
    if (p_->wnd != nullptr) PostMessageW(p_->wnd, kMsgStop, 0, 0);
    p_->worker.join();
    p_->wnd = nullptr;
    p_->fly = nullptr;
    p_->panel = nullptr;
    if (p_->ready != nullptr) CloseHandle(p_->ready);
    p_->ready = nullptr;
}

std::string Ui::hotkeys() const {
    std::lock_guard<std::mutex> g(p_->m);
    return p_->report;
}

bool Ui::tray_shown() const { return p_->tray_ok.load(); }

// ------------------------------------------------------------------ headroom ui

bool shell_open(const std::wstring& program, const std::wstring& args, bool hidden) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    if (IShellDispatch2* shell = desktop_shell()) {
        const BSTR what = SysAllocString(program.c_str());
        VARIANT a{}, dir{}, verb{}, show{};
        if (!args.empty()) {
            a.vt = VT_BSTR;
            a.bstrVal = SysAllocString(args.c_str());
        }
        show.vt = VT_I4;
        show.lVal = hidden ? SW_HIDE : SW_SHOWNORMAL;
        ok = SUCCEEDED(shell->ShellExecute(what, a, dir, verb, show));
        SysFreeString(what);
        VariantClear(&a);
        shell->Release();
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return ok;
}

int cmd_ui(int argc, char** argv) {
    const std::string a = argc >= 3 ? argv[2] : "";
    if (a == "--check-hotkeys" && argc == 3) {
        // Each configured hotkey is registered and released at once: whether it can be had (T5).
        Settings s;
        std::vector<std::string> warnings;
        std::string err;
        load_settings(s, warnings, err);
        const std::pair<const char*, std::string> keys[] = {{"up", s.hotkey_up}, {"down", s.hotkey_down}, {"toggle", s.hotkey_toggle}};
        int unusable = 0;
        for (int i = 0; i < 3; ++i) {
            Hotkey hk;
            const char* verdict = "can be registered";
            if (!parse_hotkey(keys[i].second, hk)) {
                verdict = "is not a hotkey";
                ++unusable;
            } else if (hk.vk == 0) {
                verdict = "not bound";
            } else if (RegisterHotKey(nullptr, 0x4800 + i, hk.mods, hk.vk)) {
                UnregisterHotKey(nullptr, 0x4800 + i);
            } else {
                verdict = GetLastError() == ERROR_HOTKEY_ALREADY_REGISTERED ? "is in use: another program holds it (a running headroom daemon does)"
                                                                           : "was refused by Windows";
                ++unusable;
            }
            std::printf("%-7s %-26s %s\n", keys[i].first, keys[i].second.c_str(), verdict);
        }
        return unusable != 0 ? 2 : 0;
    }
    if (a == "--preview" && argc == 4) {
        int w = 0, h = 0;
        const std::vector<uint32_t> sheet = preview_sheet(w, h);
        const bool ok = write_file(wide(argv[3]), png_bytes(w, h, sheet));
        std::printf("%s %s (%d x %d): the tray icon in each state, four flyouts, and the panel with the EMERGENCY BLOW\n"
                    "button, before and after it asks its question, and the question held (a picture only: nothing is fired)\n",
                    ok ? "wrote" : "could not write", argv[3], w, h);
        return ok ? 0 : 2;
    }
    if (a == "--icon" && argc >= 5) {
        // One tray icon as a picture, with its transparency: FILE.png SIZE [LEVEL] [idle|off|alert].
        const int size = std::clamp(std::atoi(argv[4]), 8, 256);
        const std::string name = argc >= 7 ? argv[6] : "";
        const Look look = name == "idle" ? Look::Idle : name == "off" ? Look::Off : name == "alert" ? Look::Alert : Look::Enforcing;
        const bool ok = write_file(wide(argv[3]), png_bytes(size, size, icon_pixels(size, look, argc >= 6 ? std::atoi(argv[5]) : 2)));
        std::printf("%s %s (%d x %d)\n", ok ? "wrote" : "could not write", argv[3], size, size);
        return ok ? 0 : 2;
    }
    if (a == "--demo" && argc >= 4) {
        // The tray icon and its panel by themselves, with made-up figures, for a look and a click.
        // Nothing is governed and nothing is ended: every action is only printed.
        const int seconds = std::clamp(std::atoi(argv[3]), 1, 600);
        int until_blows = 0;
        bool bad = false;
        UiConfig cfg;
        cfg.up = cfg.down = cfg.toggle = "none";
        for (int i = 4; i < argc; ++i) {
            const std::string x = argv[i];
            if (x == "--quiet")
                cfg.quiet_panel = true;
            else if (x == "--no-confirm")
                cfg.blow_confirm = false;
            else if (x == "--blows" && i + 1 < argc)
                until_blows = std::atoi(argv[++i]);
            else
                bad = true;
        }
        if (!bad) {
            std::atomic<int> blows{0};
            std::atomic<bool> quit{false};
            const auto say = [](const std::string& line) {
                std::printf("%s\n", line.c_str());
                std::fflush(stdout);
            };
            UiHooks hk;
            hk.blow = [&](const char* how) {
                say(std::string("hook: blow, by ") + how + " (a demo: nothing is ended)");
                ++blows;
            };
            hk.blow_look = [] {
                UiState::Blow b;
                b.would_end = 167;
                b.bytes = 14173392076ull;
                return b;
            };
            hk.toggle = [&] { say("hook: toggle"); };
            hk.set_level = [&](int level) { say("hook: level " + std::to_string(level)); };
            hk.quit = [&] {
                say("hook: quit");
                quit.store(true);
            };
            hk.turn = [&](const std::vector<int>& steps, int toggles, const char*) {
                say("hook: turn " + std::to_string(steps.size()) + " step(s), " + std::to_string(toggles) + " toggle(s)");
            };
            hk.tag = [&](DWORD pid, bool heavy, bool) { say("hook: tag " + std::to_string(pid) + (heavy ? " heavy" : " protect")); };
            hk.config_file = [] { return std::wstring(); };
            UiState s;
            s.trees = 3;
            s.demoted = 12;
            Ui ui;
            if (!ui.start(cfg, std::move(hk))) {
                std::fputs("headroom ui: the window could not be made\n", stderr);
                return 2;
            }
            ui.update(s, false);
            say("demo: the tray icon and its panel, for " + std::to_string(seconds) +
                " s. Click the icon; the red button ends nothing here, it only prints.");
            for (int waited = 0; waited < seconds * 10 && !quit.load() && (until_blows <= 0 || blows.load() < until_blows); ++waited)
                Sleep(100);
            ui.stop();
            return 0;
        }
    }
    std::fputs("usage: headroom ui --check-hotkeys     can the configured hotkeys be registered? (registers and releases each)\n"
               "       headroom ui --preview FILE.png  draw the tray icons, the flyout and the panel to a picture; needs no daemon\n"
               "       headroom ui --demo SECONDS      the tray icon and its panel by themselves, to look at and click: the\n"
               "                                       EMERGENCY BLOW button ends nothing there, it only prints\n"
               "                                       (--no-confirm: without the one confirmation; --quiet, --blows N: for tests)\n",
               stderr);
    return 1;
}

void selftest_ui(Checks& c) {
    check(c, turned(3, 4, {1, 1, 1, -1}) == 3 && turned(0, 4, {-1, -1, 1}) == 1 && turned(2, 4, {}) == 2,
          "ui: a burst of knob steps is applied in order and stops at the ends");
    const std::vector<uint32_t> on = icon_pixels(16, Look::Enforcing, 2), three = icon_pixels(16, Look::Enforcing, 3),
                                off = icon_pixels(16, Look::Off, 2);
    const auto near_to = [](uint32_t pixel, uint32_t rgb, int within) {
        for (int shift = 0; shift <= 16; shift += 8)
            if (std::abs(static_cast<int>((pixel >> shift) & 0xFFu) - static_cast<int>((rgb >> shift) & 0xFFu)) > within) return false;
        return true;
    };
    check(c, on.size() == 256 && (on[0] >> 24) == 0 && (on[8 * 16 + 2] >> 24) == 255 && near_to(on[8 * 16 + 2], 0x2EA043u, 10) && on != three,
          "ui: the tray icon is a disc in the state's color with clear corners, and the level changes its picture");
    // The mark is a letterform with smooth edges, centred by its ink: a narrow 1 as squarely as a wide 8.
    const auto centre_of = [](const std::vector<uint8_t>& cov, int n, bool& soft) {
        int x0 = n, x1 = -1;
        soft = false;
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const uint8_t v = cov[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x)];
                if (v > 40) {
                    x0 = std::min(x0, x);
                    x1 = std::max(x1, x);
                }
                if (v > 40 && v < 215) soft = true;
            }
        return x1 < 0 ? -1.0 : (x0 + x1 + 1) / 2.0;
    };
    bool soft_one = false, soft_eight = false;
    const double one = centre_of(glyph_coverage(36, L'1', 0.64), 36, soft_one), eight = centre_of(glyph_coverage(36, L'8', 0.64), 36, soft_eight);
    if (one >= 0 && eight >= 0)  // a machine with no GDI font falls back to blocks, and has nothing to check here
        check(c, soft_one && soft_eight && std::abs(one - 18.0) <= 1.0 && std::abs(eight - 18.0) <= 1.0,
              "ui: the icon's digit is a letterform with smooth edges, centred by its own ink");
    check(c, (off[5 * 16 + 8] >> 24) == 0 && (off[8 * 16 + 1] >> 24) == 255, "ui: with the governor off the icon is a ring");
    UiState s;
    s.trees = 3;
    s.demoted = 12;
    UiState stopped = s, gone = s;
    stopped.enabled = false;
    gone.away = true;
    const std::string line = ui_status_line(s);
    check(c, line.find("2 cores kept for you") != std::string::npos && line.find("3 trees, 12 demoted") != std::string::npos &&
                 ui_status_line(stopped).rfind("off", 0) == 0 && ui_status_line(gone).find("away") != std::string::npos,
          "ui: the status line gives the level and the bucket, and says off and away");
    const std::string wiki = "Wikipedia";
    const std::vector<uint8_t> png = png_bytes(2, 1, {0xFF112233u, 0x80445566u});
    check(c, crc32_of({'I', 'E', 'N', 'D'}) == 0xAE426082u && adler32_of(std::vector<uint8_t>(wiki.begin(), wiki.end())) == 0x11E60398u &&
                 png.size() > 60 && png[1] == 'P' && png[png.size() - 8] == 'I' && png[png.size() - 4] == 0xAE,
          "ui: the preview's PNG writer: CRC-32, Adler-32 and the chunks");
    UiState plain = s, red = s;
    red.blow.button = true;
    red.blow.would_end = 167;
    const std::vector<uint32_t> without = render_flyout(plain, kPanelW, kPanelH, 1), with = render_flyout(red, kPanelW, kPanelH, 1),
                                asking = render_flyout(red, kPanelW, kPanelH, 2);
    const size_t in_button = static_cast<size_t>(88) * kPanelW + 30, in_cancel = static_cast<size_t>(88) * kPanelW + 350;
    check(c, without[in_button] == 0xFF1E1F22u && with[in_button] == 0xFFC42B1Cu && with[in_cancel] == 0xFFC42B1Cu &&
                 asking[in_button] == 0xFFC42B1Cu && asking[in_cancel] == 0xFF46484Eu,
          "ui: the panel draws the red EMERGENCY BLOW button only when the setting shows it, and one confirmation with a Cancel");
    UiState held = red;
    held.blow.fires_here = true;
    const std::vector<uint32_t> fires = render_flyout(held, kPanelW, kPanelH, 1), fires_asking = render_flyout(held, kPanelW, kPanelH, 2);
    check(c, fires != with && fires[in_button] == with[in_button] && fires_asking == asking,
          "ui: with confirm = false the EMERGENCY BLOW panel draws its own caption (hold it) with the same button; the question is the same");
    // D61: press and hold. Drawn at 1000, the guard 600 ms, the hold 1000 ms.
    check(c, !hold_fires(true, 1000, 1700, 1850, 600, 1000) && !hold_fires(true, 1000, 1700, 1800, 600, 1000) &&
                 !hold_fires(true, 1000, 1950, 2050, 600, 1000),
          "ui: a quick click fires nothing, nor either click of a double-click");
    check(c, !hold_fires(true, 1000, 1300, 2500, 600, 1000) && !hold_fires(true, 1000, 950, 2500, 600, 1000) &&
                 !hold_fires(false, 1000, 1700, 2800, 600, 1000) && !hold_fires(true, 1000, 1700, 2699, 600, 1000),
          "ui: a hold started 300 ms after the drawing, a press queued before it, a press on what was not drawn, or held 999 ms: none fires");
    // The hold's fill (the owner's idea): its progress by signed ticks, and how a held button is drawn.
    check(c, hold_progress(1000, 900, 1000) == 0.0 && hold_progress(1000, 1000, 1000) == 0.0 && hold_progress(1000, 1500, 1000) == 0.5 &&
                 hold_progress(1000, 2000, 1000) == 1.0 && hold_progress(1000, 9000, 1000) == 1.0,
          "ui: the hold's progress is 0 before and at the press, a half at 500 ms, and 1 at and after a second");
    check(c, hold_progress(0xFFFFFF00u, 0x000000F4u, 1000) == 0.5 && hold_progress(0x00000010u, 0xFFFFFFF0u, 1000) == 0.0 &&
                 hold_progress(0xFFFFFF00u, 0x00000300u, 1000) == 1.0,
          "ui: the hold's progress across the tick's wrap: a half 500 ms after a press made before it, 0 before the press, 1 after");
    {
        UiState half = red, full = red, almost = red;
        half.blow.hold = 0.5;
        full.blow.hold = 1.0;
        almost.blow.hold = 0.999;
        const std::vector<uint32_t> at_half = render_flyout(half, kPanelW, kPanelH, 2), at_full = render_flyout(full, kPanelW, kPanelH, 2),
                                    at_almost = render_flyout(almost, kPanelW, kPanelH, 2);
        // BLOW NOW spans x 16 to 186 at 96 dpi; its row 88 holds no text at x 30 or x 170.
        const size_t left = static_cast<size_t>(88) * kPanelW + 30, right = static_cast<size_t>(88) * kPanelW + 170;
        size_t label = 0;
        for (int y = 78 + 4; y < 78 + 40; ++y)
            for (int x = 16 + 4; x < 186 - 4; ++x) {
                const size_t i = static_cast<size_t>(y) * kPanelW + static_cast<size_t>(x);
                if (at_full[i] != at_almost[i]) ++label;
            }
        check(c, at_half[left] == 0xFF761A11u && at_half[right] == 0xFFC42B1Cu && asking[left] == 0xFFC42B1Cu && at_half[in_cancel] == asking[in_cancel],
              "ui: held halfway, BLOW NOW is darker red on its left half and its own red on the right; Cancel is unchanged");
        check(c, at_full[left] == 0xFF761A11u && at_full[right] == 0xFF761A11u && label > 40,
              "ui: held a second, BLOW NOW is darker red all over and its label changes (LET GO TO BLOW)");
    }
    check(c, hold_fires(true, 1000, 1700, 2700, 600, 1000) && hold_fires(true, 1000, 1600, 2600, 600, 1000) &&
                 hold_fires(true, 0xFFFFFF00u, 0x000001BCu, 0x000005A4u, 600, 1000) && !hold_fires(true, 0xFFFFFF00u, 0xFFFFFFF0u, 0x00000500u, 600, 1000),
          "ui: a press held a second, made the guard's time after the drawing, fires; across the tick's wrap too");
    const bool reg = RegisterHotKey(nullptr, 0x4844, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN, VK_F24) != FALSE;
    if (reg) UnregisterHotKey(nullptr, 0x4844);
    check(c, reg, "ui: a system-wide hotkey can be registered and released");
    if (GetShellWindow() != nullptr) {  // a desktop is there; a headless session has no shell to reach
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IShellDispatch2* shell = desktop_shell();
        check(c, shell != nullptr, "ui: the desktop shell can be reached, so what the menu opens runs as the user (invariant 5)");
        if (shell != nullptr) shell->Release();
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    // A click answers the panel only from the guard's time after what it answers was drawn, by the
    // click's own time; one queued before the drawing never does, across the tick's wrap too.
    check(c, !click_counts(false, 1000, 5000, 600) && !click_counts(true, 1000, 1599, 600) && click_counts(true, 1000, 1600, 600) &&
                 click_counts(true, 1000, 9000, 600),
          "ui: a click answers the panel only once what it answers has been drawn, and the guard's time after that");
    check(c, !click_counts(true, 1000, 999, 600) && !click_counts(true, 1000, 100, 600) && !click_counts(true, 0xFFFFFF00u, 0x00000100u, 600) &&
                 click_counts(true, 0xFFFFFF00u, 0x00000300u, 600),
          "ui: a click made before the panel was drawn (queued while the UI thread was busy) never answers it, across the tick's wrap");
}

}  // namespace headroom
