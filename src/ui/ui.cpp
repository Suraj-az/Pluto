#include "ui.h"
#include "core/util.h"
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
#include <vector>

namespace glimpse::ui {

// ---------------------------------------------------------------- colours
D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) { c.a = a; return c; }
D2D1_COLOR_F Mix(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t);
}

namespace {
D2D1_COLOR_F Rgb(UINT32 rgb, float a = 1.f) { return D2D1::ColorF(rgb, a); }
// Pluto's blue (the logo's): the default accent when the Windows accent is not followed.
constexpr UINT32 kAccentLight = 0x1B5FDB, kAccentDark = 0x6FA8FF;

// Tests only (PLUTO_TEST_CONTRAST=black | white): Pluto as with that contrast theme, Windows stays as it is.
int TestContrast() {
    static const int kind = [] { const wchar_t* e = _wgetenv(L"PLUTO_TEST_CONTRAST"); return !e ? 0 : !wcscmp(e, L"black") ? 1 : !wcscmp(e, L"white") ? 2 : 0; }();
    return kind;
}
COLORREF ContrastColor(int idx) {
    const bool black = TestContrast() == 1;
    switch (idx) {
    case COLOR_WINDOW: case COLOR_HIGHLIGHTTEXT: return black ? RGB(0, 0, 0) : RGB(255, 255, 255);
    case COLOR_HIGHLIGHT: return black ? RGB(0x1A, 0xEB, 0xFF) : RGB(0x37, 0, 0x6E);
    case COLOR_HOTLIGHT: return black ? RGB(255, 255, 0) : RGB(0, 0, 0x9F);
    case COLOR_GRAYTEXT: return black ? RGB(0x3F, 0xF2, 0x3F) : RGB(0x60, 0, 0);
    default: return black ? RGB(255, 255, 255) : RGB(0, 0, 0);
    }
}
D2D1_COLOR_F Sys(int idx) {
    COLORREF c = TestContrast() ? ContrastColor(idx) : GetSysColor(idx);
    return D2D1::ColorF(GetRValue(c) / 255.f, GetGValue(c) / 255.f, GetBValue(c) / 255.f);
}
bool FontFamilyExists(IDWriteFactory* dw, const wchar_t* family) {
    if (!dw) return false;
    ComPtr<IDWriteFontCollection> fc;
    UINT32 i = 0;
    BOOL e = FALSE;
    return SUCCEEDED(dw->GetSystemFontCollection(&fc, FALSE)) && fc && SUCCEEDED(fc->FindFamilyName(family, &i, &e)) && e;
}

// ---- accent maths (sRGB relative luminance, WCAG contrast)
float Lin(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float Luma(const D2D1_COLOR_F& c) { return 0.2126f * Lin(c.r) + 0.7152f * Lin(c.g) + 0.0722f * Lin(c.b); }
// Light theme: white text on the accent needs 4.5:1 (luminance <= 0.183) -> darken. Dark theme: black text needs 4.5:1
// (luminance >= 0.175) -> lighten. Small steps keep the hue.
D2D1_COLOR_F Readable(D2D1_COLOR_F c, bool dark) {
    c.a = 1;
    D2D1_COLOR_F to = dark ? D2D1::ColorF(1, 1, 1) : D2D1::ColorF(0, 0, 0);
    D2D1_COLOR_F base = c;
    for (int i = 1; i <= 20; ++i) {
        float l = Luma(c);
        if (dark ? l >= 0.175f : l <= 0.183f) break;
        c = Mix(base, to, i * 0.05f);
    }
    return c;
}
D2D1_COLOR_F FromBytes(const BYTE* p) { return D2D1::ColorF(p[0] / 255.f, p[1] / 255.f, p[2] / 255.f); }

// Windows' accent palette (Settings > Personalisation > Colours): 8 RGBA entries light3, light2, light1, accent, dark1, dark2,
// dark3, -. WinUI uses light2 as the accent fill in dark mode and dark1 in light mode.
bool WindowsAccent(bool dark, D2D1_COLOR_F* out) {
    BYTE pal[32]{};
    DWORD n = sizeof pal;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent", L"AccentPalette",
                     RRF_RT_REG_BINARY, nullptr, pal, &n) == ERROR_SUCCESS && n >= 28) {
        *out = FromBytes(pal + (dark ? 4 : 16));
        return true;
    }
    DWORD abgr = 0;
    n = sizeof abgr;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent", L"AccentColorMenu",
                     RRF_RT_REG_DWORD, nullptr, &abgr, &n) == ERROR_SUCCESS) {
        D2D1_COLOR_F c = D2D1::ColorF((abgr & 255) / 255.f, ((abgr >> 8) & 255) / 255.f, ((abgr >> 16) & 255) / 255.f);
        *out = dark ? Mix(c, D2D1::ColorF(1, 1, 1), 0.35f) : c;
        return true;
    }
    return false;
}

LookPrefs (*g_lookSource)() = nullptr;

DWORD OsBuild() {
    static DWORD build = [] {
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        OSVERSIONINFOW vi{sizeof vi};
        if (auto f = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) f(&vi);
        return vi.dwBuildNumber;
    }();
    return build;
}
bool HighContrastOn() {
    if (TestContrast()) return true;
    HIGHCONTRAST hc{sizeof hc};
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
}
}

// ---------------------------------------------------------------- look settings
void SetLookSource(LookPrefs (*read)()) { g_lookSource = read; }

LookPrefs Look() {
    LookPrefs p = g_lookSource ? g_lookSource() : LookPrefs{};
    wchar_t env[16];
    if (DWORD n = GetEnvironmentVariableW(L"PLUTO_LOOK_STYLE", env, 16); n > 0 && n < 16)
        p.style = !_wcsicmp(env, L"solid") ? Style::Solid : Style::Auto;   // mica / auto / the old subtle and glass
    return p;
}

const std::vector<AccentSwatch>& AccentSwatches() {
    // Pluto blue + 7 Fluent accent colours (WinUI-like dark1 / light2 shades).
    static const std::vector<AccentSwatch> s = {
        {L"Pluto blue", kAccentLight, kAccentDark}, {L"Sky", 0x005FB8, 0x60CDFF},  {L"Iris", 0x5B4FC4, 0xB4A7FF},
        {L"Orchid", 0x9E2A9A, 0xF0A3EC},           {L"Rose", 0xB01E50, 0xFF9CB8}, {L"Orange", 0xA74109, 0xFFA466},
        {L"Green", 0x0F7B0F, 0x6CCB5F},            {L"Teal", 0x00727A, 0x4CCBC9},
    };
    return s;
}

bool ParseHexColor(const std::wstring& s, UINT32* rgb) {
    std::wstring h;
    for (wchar_t c : s) if (c != L'#' && c != L' ') h += c;
    if (h.size() == 3) h = {h[0], h[0], h[1], h[1], h[2], h[2]};
    if (h.size() != 6) return false;
    UINT32 v = 0;
    for (wchar_t c : h) {
        int d = c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : c >= L'A' && c <= L'F' ? c - L'A' + 10 : -1;
        if (d < 0) return false;
        v = v * 16 + UINT32(d);
    }
    *rgb = v;
    return true;
}

std::wstring HexColor(UINT32 rgb) {
    wchar_t b[8];
    swprintf_s(b, L"#%06X", rgb & 0xFFFFFF);
    return b;
}

D2D1_COLOR_F AccentFor(bool dark) {
    LookPrefs p = Look();
    D2D1_COLOR_F c{};
    if (p.accentWindows && WindowsAccent(dark, &c)) return Readable(c, dark);
    UINT32 base = p.accentWindows ? kAccentLight : p.accent & 0xFFFFFF;
    for (auto& s : AccentSwatches())
        if (s.light == base) return Readable(Rgb(dark ? s.dark : s.light), dark);
    // A custom colour: itself in light mode (darkened if white text would not read), a lighter shade in dark mode.
    c = Rgb(base);
    return Readable(dark ? Mix(c, D2D1::ColorF(1, 1, 1), 0.35f) : c, dark);
}

bool BackdropSupported() { return OsBuild() >= 22621; }

namespace {
bool TransparencyEffectsOff() {
    DWORD v = 1, n = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency",
                        RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS && v == 0;
}
bool EnergySaverOn() {
    SYSTEM_POWER_STATUS ps{};
    return GetSystemPowerStatus(&ps) && (ps.SystemStatusFlag & 1);
}
}

// The one material policy (see ui.h): capability first (OS build, contrast theme, Windows' own switches), then the role.
int BackdropFor(WindowRole role) {
    if (Look().style == Style::Solid || OsBuild() < 22621 || HighContrastOn() || TransparencyEffectsOff()) return 0;
    switch (role) {
    case WindowRole::Main: case WindowRole::Tool: return kMica;
    case WindowRole::Transient: return EnergySaverOn() ? 0 : kAcrylic;   // Windows turns Acrylic off in energy saver too
    case WindowRole::Dialog: return 0;                                     // dialogs: clarity and predictable contrast
    }
    return 0;
}
int BackdropKind() { return BackdropFor(WindowRole::Main); }

std::wstring MaterialReason() {
    if (Look().style == Style::Solid) return L"Transparency effects are off in Pluto";
    if (OsBuild() < 22621) return L"this needs Windows 11 version 22H2 or later";
    if (HighContrastOn()) return L"a contrast theme is on";
    if (TransparencyEffectsOff()) return L"transparency effects are off in Windows (Personalisation > Colours)";
    return L"";
}

bool ApplyWindowLook(HWND hwnd, const Theme& t, int glassTopPx, bool caption) {
    if (!hwnd) return false;
    BOOL dark = t.dark;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    int corner = 2 /*DWMWCP_ROUND*/;
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);
    bool on = false;
    if (OsBuild() >= 22621) {
        int type = t.backdrop ? t.backdrop : 1 /*DWMSBT_NONE*/;
        on = SUCCEEDED(DwmSetWindowAttribute(hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &type, sizeof type)) && t.backdrop != 0;
    }
    if (on || OsBuild() >= 22621) {   // only touch the frame where backdrops exist (older code paths keep their own margins)
        MARGINS m{0, 0, 0, 0};
        if (on) m = glassTopPx < 0 ? MARGINS{-1, -1, -1, -1} : MARGINS{0, 0, glassTopPx, 0};
        DwmExtendFrameIntoClientArea(hwnd, &m);
    }
    if (caption) {
        auto ref = [](const D2D1_COLOR_F& c) { return RGB(int(c.r * 255 + .5f), int(c.g * 255 + .5f), int(c.b * 255 + .5f)); };
        // Solid: the caption in the page colour (one surface, like Windows 11 Settings). Backdrop: the default caption, which
        // shows the same material as the page.
        COLORREF cap = on ? 0xFFFFFFFF /*DWMWA_COLOR_DEFAULT*/ : ref(t.bg), txt = on ? 0xFFFFFFFF : ref(t.text);
        DwmSetWindowAttribute(hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof cap);
        DwmSetWindowAttribute(hwnd, 36 /*DWMWA_TEXT_COLOR*/, &txt, sizeof txt);
    }
    SetWindowLogo(hwnd);   // the caption / taskbar / Alt+Tab icon in the accent colour
    return on;
}

bool AccentTitleBars(UINT32* rgb) {
    const wchar_t* key = L"Software\\Microsoft\\Windows\\DWM";
    DWORD v = 0, n = sizeof v;
    wchar_t t[16];   // tests: PLUTO_TEST_ACCENT_TITLE=RRGGBB stands in for the Windows setting
    if (GetEnvironmentVariableW(L"PLUTO_TEST_ACCENT_TITLE", t, 16) - 1u < 15u) {
        if (rgb) *rgb = wcstoul(t[0] == L'#' ? t + 1 : t, nullptr, 16) & 0xFFFFFF;
        return true;
    }
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"ColorPrevalence", RRF_RT_REG_DWORD, nullptr, &v, &n) != ERROR_SUCCESS || v != 1) return false;
    if (rgb) {
        n = sizeof v;
        if (RegGetValueW(HKEY_CURRENT_USER, key, L"AccentColor", RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS)
            *rgb = ((v & 255) << 16) | (v & 0xFF00) | ((v >> 16) & 255);   // stored as 0xAABBGGRR
        else if (n = sizeof v; RegGetValueW(HKEY_CURRENT_USER, key, L"ColorizationColor", RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS)
            *rgb = v & 0xFFFFFF;                                              // 0xAARRGGBB
        else
            *rgb = 0x0078D4;
    }
    return true;
}

bool ApplyTransientLook(HWND hwnd, bool dark) {
    if (!hwnd || BackdropFor(WindowRole::Transient) != kAcrylic) return false;
    BOOL d = dark;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &d, sizeof d);
    int corner = 3 /*DWMWCP_ROUNDSMALL: menus and flyouts*/;
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);
    int type = kAcrylic;
    if (FAILED(DwmSetWindowAttribute(hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &type, sizeof type))) return false;
    MARGINS m{-1, -1, -1, -1};
    return SUCCEEDED(DwmExtendFrameIntoClientArea(hwnd, &m));
}

void PresentPopup(HWND hwnd, HDC dib, int w, int h) {
    // A straight copy keeps the DIB's alpha in the window's surface: DWM blends the premultiplied pixels over the Acrylic.
    if (HDC dc = GetDC(hwnd)) {
        BitBlt(dc, 0, 0, w, h, dib, 0, 0, SRCCOPY);
        ReleaseDC(hwnd, dc);
    }
}

void PlacePopup(HWND hwnd, int x, int y, int dir, float scale, float shown) {
    SetWindowPos(hwnd, nullptr, x, y - dir * int((1.f - shown) * Tok::S2 * scale + 0.5f), 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    SetLayeredWindowAttributes(hwnd, 0, BYTE(255 * shown + 0.5f), LWA_ALPHA);
}

UINT LookChangedMessage() {
    static UINT m = RegisterWindowMessageW(L"PlutoLookChanged");
    return m;
}

bool IsLookChange(UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_SETTINGCHANGE: return l && wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet") == 0;
    case WM_DWMCOLORIZATIONCOLORCHANGED: case WM_SYSCOLORCHANGE: return true;
    case WM_POWERBROADCAST: return w == PBT_APMPOWERSTATUSCHANGE;
    }
    return msg != 0 && msg == LookChangedMessage();
}

void BroadcastLookChanged() {
    // Quick Edit runs in its own process with its own copy of pluto.ini: tell its windows (they reload the file).
    EnumWindows([](HWND h, LPARAM) -> BOOL {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        wchar_t cls[64];
        if (pid != GetCurrentProcessId() && GetClassNameW(h, cls, 64) && wcscmp(cls, L"PlutoQuickEdit") == 0)
            PostMessageW(h, LookChangedMessage(), 0, 0);
        return TRUE;
    }, 0);
}

// ---------------------------------------------------------------- logo in the accent colour
namespace {
struct Hsv { float h, s, v; };
Hsv ToHsv(UINT32 rgb) {
    float r = ((rgb >> 16) & 255) / 255.f, g = ((rgb >> 8) & 255) / 255.f, b = (rgb & 255) / 255.f;
    float mx = std::max({r, g, b}), mn = std::min({r, g, b}), d = mx - mn, h = 0;
    if (d > 1e-6f) {
        if (mx == r) h = 60.f * std::fmod((g - b) / d, 6.f);
        else if (mx == g) h = 60.f * ((b - r) / d + 2.f);
        else h = 60.f * ((r - g) / d + 4.f);
    }
    if (h < 0) h += 360.f;
    return {h, mx > 0 ? d / mx : 0.f, mx};
}
D2D1_COLOR_F FromHsv(Hsv c) {
    float h = std::fmod(c.h + 360.f, 360.f) / 60.f, s = std::clamp(c.s, 0.f, 1.f), v = std::clamp(c.v, 0.f, 1.f);
    int i = int(h);
    float f = h - i, p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    switch (i % 6) {
    case 0: return D2D1::ColorF(v, t, p);
    case 1: return D2D1::ColorF(q, v, p);
    case 2: return D2D1::ColorF(p, v, t);
    case 3: return D2D1::ColorF(p, q, v);
    case 4: return D2D1::ColorF(t, p, v);
    default: return D2D1::ColorF(v, p, q);
    }
}
UINT32 Pack(const D2D1_COLOR_F& c) {
    auto b = [](float x) { return UINT32(std::clamp(x, 0.f, 1.f) * 255.f + .5f); };
    return (b(c.r) << 16) | (b(c.g) << 8) | b(c.b);
}
// Keeps the white mark readable and the tile visible on a dark taskbar: the deep end at most as bright as luminance `hi`, and
// never so dark that the tile disappears on #202020 (>= lo). Small steps towards black / white keep the hue.
UINT32 Clamp(UINT32 rgb, float lo, float hi) {
    D2D1_COLOR_F c = Rgb(rgb), base = c;
    for (int i = 1; i <= 20 && Luma(c) > hi; ++i) c = Mix(base, D2D1::ColorF(0, 0, 0), i * 0.04f);
    for (int i = 1; i <= 20 && Luma(c) < lo; ++i) c = Mix(base, D2D1::ColorF(1, 1, 1), i * 0.04f);
    return Pack(c);
}
LogoColors Tame(LogoColors c) { return {Clamp(c.top, 0.10f, 0.50f), Clamp(c.bottom, 0.035f, 0.26f)}; }
}

LogoColors LogoColorsFrom(UINT32 base) {
    base &= 0xFFFFFF;
    if (base == kAccentLight) return LogoColors{};   // Pluto blue: the icon's own #4FB3FF -> #1E5EFF
    // As #4FB3FF -> #1E5EFF is to Pluto blue: the deep end is the accent a little brighter, the light end a step lighter and
    // turned ~14 degrees towards the nearest bright hue (yellow at 60, the way blue turns cyan and red turns orange).
    Hsv h = ToHsv(base);
    Hsv bottom{h.h, h.s, std::min(1.f, h.v + 0.14f)};
    float toward = h.h - 60.f;   // signed distance to yellow, shortest way round
    if (toward > 180.f) toward -= 360.f;
    if (toward < -180.f) toward += 360.f;
    float turn = std::min(14.f, std::fabs(toward)) * (toward > 0 ? -1.f : 1.f);
    Hsv top{h.h + turn, h.s * 0.78f, std::min(1.f, bottom.v + 0.12f)};
    return Tame({Pack(FromHsv(top)), Pack(FromHsv(bottom))});
}

LogoColors LogoColorsNow() {
    LookPrefs p = Look();
    if (p.accentWindows) {
        // Windows' own palette has the pair already: light2 (a lighter, slightly shifted tint) -> the accent itself.
        BYTE pal[32]{};
        DWORD n = sizeof pal;
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent", L"AccentPalette",
                         RRF_RT_REG_BINARY, nullptr, pal, &n) == ERROR_SUCCESS && n >= 16) {
            auto px = [&](int i) { return (UINT32(pal[i * 4]) << 16) | (UINT32(pal[i * 4 + 1]) << 8) | pal[i * 4 + 2]; };
            return Tame({px(1), px(3)});
        }
        DWORD abgr = 0;
        n = sizeof abgr;
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent", L"AccentColorMenu",
                         RRF_RT_REG_DWORD, nullptr, &abgr, &n) == ERROR_SUCCESS)
            return LogoColorsFrom(((abgr & 255) << 16) | (abgr & 0xFF00) | ((abgr >> 16) & 255));
        return LogoColors{};
    }
    return LogoColorsFrom(p.accent);
}

namespace {
// Coverage of rounded rectangles (exact inside test) with 4 x 4 samples per pixel: deterministic and cheap at icon sizes
// (a 32 px icon is ~16 k samples), no D2D device needed (tray, setup, any thread).
struct RRect { float x, y, w, h, r; };
bool Inside(const RRect& q, float px, float py) {
    if (px < q.x || py < q.y || px > q.x + q.w || py > q.y + q.h) return false;
    float r = std::min(q.r, std::min(q.w, q.h) / 2);
    float dx = std::max({q.x + r - px, 0.f, px - (q.x + q.w - r)}), dy = std::max({q.y + r - py, 0.f, py - (q.y + q.h - r)});
    return dx * dx + dy * dy <= r * r;
}
}

void RenderLogo(int s, const LogoColors& lc, UINT32* out, bool premultiplied) {
    if (s <= 0 || !out) return;
    const D2D1_COLOR_F top = Rgb(lc.top), bot = Rgb(lc.bottom);
    // make-icon.ps1: tile margin, radius, the two windows (snapped to whole pixels up to 24 px), shadow + highlight from 32 px,
    // the gradient "lens" from 48 px.
    float m = s <= 24 ? 0.f : s <= 64 ? s * 0.03f : s * 0.04f, u = s / 16.f, bx, bw, fx, rr;
    if (s <= 24) { bx = std::round(3 * u); bw = std::round(7 * u); fx = std::round(6 * u); rr = std::max(1.5f, 2 * u); }
    else { bx = s * 0.215f; bw = s * 0.41f; fx = s * 0.375f; rr = s * 0.105f; }
    const RRect tile{m, m, s - 2 * m, s - 2 * m, s * 0.23f}, back{bx, bx, bw, bw, rr}, front{fx, fx, bw, bw, rr},
        shadow{fx + s * 0.012f, fx + s * 0.02f, bw, bw, rr};
    const float dr = s * 0.07f, dc = fx + bw / 2;
    const bool big = s >= 32, lens = s >= 48;
    const D2D1_COLOR_F white = D2D1::ColorF(1, 1, 1), shade = D2D1::ColorF(20 / 255.f, 10 / 255.f, 60 / 255.f);
    for (int y = 0; y < s; ++y)
        for (int x = 0; x < s; ++x) {
            float r = 0, g = 0, b = 0, a = 0;
            for (int sy = 0; sy < 4; ++sy)
                for (int sx = 0; sx < 4; ++sx) {
                    float px = x + (sx + .5f) / 4, py = y + (sy + .5f) / 4;
                    if (!Inside(tile, px, py)) continue;
                    D2D1_COLOR_F c = Mix(top, bot, std::clamp((px + py + 2) / (2.f * (s + 2)), 0.f, 1.f));
                    if (big) c = Mix(c, white, (50 / 255.f) * (1 - (py + 1) / (s + 2)));
                    if (Inside(back, px, py)) c = Mix(c, white, 120 / 255.f);
                    if (big && Inside(shadow, px, py)) c = Mix(c, shade, 40 / 255.f);
                    if (Inside(front, px, py)) {
                        c = white;
                        float lx = px - dc, ly = py - dc;
                        if (lens && lx * lx + ly * ly <= dr * dr) c = Mix(top, bot, std::clamp((lx + ly + 2 * dr) / (4 * dr), 0.f, 1.f));
                    }
                    r += c.r; g += c.g; b += c.b; a += 1;
                }
            a /= 16; r /= 16; g /= 16; b /= 16;   // premultiplied (coverage-weighted) sums
            if (!premultiplied && a > 0) { r /= a; g /= a; b /= a; }
            auto q = [](float v) { return UINT32(std::clamp(v, 0.f, 1.f) * 255.f + .5f); };
            out[y * s + x] = (q(a) << 24) | (q(r) << 16) | (q(g) << 8) | q(b);
        }
}

namespace {
struct LogoCache {
    std::mutex mu;
    struct E { LogoColors c; int px; HICON icon; };
    std::vector<E> icons;
};
LogoCache& Cache() { static LogoCache* c = new LogoCache; return *c; }   // never destroyed: icons may be in use until exit

HICON MakeIcon(const LogoColors& c, int px) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof bi;
    bi.bV5Width = px;
    bi.bV5Height = -px;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000; bi.bV5GreenMask = 0x0000FF00; bi.bV5BlueMask = 0x000000FF; bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color) return nullptr;
    RenderLogo(px, c, static_cast<UINT32*>(bits), false);   // icons take straight alpha
    HBITMAP mask = CreateBitmap(px, px, 1, 1, nullptr);
    ICONINFO ii{TRUE, 0, 0, mask, color};
    HICON h = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return h;
}
}

HICON LogoIconFor(const LogoColors& c, int px) {
    px = std::clamp(px, 8, 256);
    LogoCache& k = Cache();
    std::lock_guard<std::mutex> lock(k.mu);
    for (auto& e : k.icons) if (e.px == px && e.c == c) return e.icon;
    // Typing a custom colour makes a few sets on the way; drop the oldest of other colours now and then. Windows that still
    // show one get the new icon in the same look change, so nothing visible is ever freed.
    if (k.icons.size() >= 48)
        for (size_t i = 0; i < k.icons.size() && k.icons.size() >= 32;)
            if (!(k.icons[i].c == c)) { DestroyIcon(k.icons[i].icon); k.icons.erase(k.icons.begin() + i); } else ++i;
    HICON h = MakeIcon(c, px);
    if (h) k.icons.push_back({c, px, h});
    return h;
}

HICON LogoIcon(int px) { return LogoIconFor(LogoColorsNow(), px); }

void SetWindowLogo(HWND hwnd) {
    if (!hwnd || (GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD)) return;
    UINT dpi = GetDpiForWindow(hwnd);
    if (!dpi) dpi = 96;
    LogoColors c = LogoColorsNow();
    HICON sm = LogoIconFor(c, GetSystemMetricsForDpi(SM_CXSMICON, dpi)), bg = LogoIconFor(c, GetSystemMetricsForDpi(SM_CXICON, dpi));
    if (sm && (HICON)SendMessageW(hwnd, WM_GETICON, ICON_SMALL, 0) != sm) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)sm);
    if (bg && (HICON)SendMessageW(hwnd, WM_GETICON, ICON_BIG, 0) != bg) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)bg);
}

ComPtr<ID2D1Bitmap> LogoBitmap(ID2D1RenderTarget* rt, int px) {
    ComPtr<ID2D1Bitmap> out;
    if (!rt || px <= 0 || px > 1024) return out;
    std::vector<UINT32> bits(size_t(px) * px);
    RenderLogo(px, LogoColorsNow(), bits.data(), true);
    rt->CreateBitmap(D2D1::SizeU(px, px), bits.data(), px * 4,
                     D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &out);
    return out;
}

// Fluent 2 values (WinUI "Light" / "Dark" resource dictionaries), see DESIGN.md. Translucent roles are drawn over
// bg / layer / card, so the same value works on all three. Derived roles (hover / pressed accent, panelHi) are computed.
void CompleteTheme(Theme& t) {
    const bool d = t.dark;
    if (!t.displayFont) t.displayFont = t.uiFont;
    t.layer = d ? Rgb(0x2B2B2B) : Rgb(0xFBFBFB);
    t.card = d ? Rgb(0xFFFFFF, 0.0512f) : Rgb(0xFFFFFF, 0.70f);
    t.cardStroke = d ? Rgb(0x000000, 0.10f) : Rgb(0x000000, 0.0578f);
    t.control = d ? Rgb(0xFFFFFF, 0.0605f) : Rgb(0xFFFFFF, 0.70f);
    t.controlHover = d ? Rgb(0xFFFFFF, 0.0837f) : Rgb(0xF9F9F9, 0.50f);
    t.controlPressed = d ? Rgb(0xFFFFFF, 0.0326f) : Rgb(0xF9F9F9, 0.30f);
    t.controlDisabled = d ? Rgb(0xFFFFFF, 0.0419f) : Rgb(0xF9F9F9, 0.30f);
    t.controlStroke = d ? Rgb(0xFFFFFF, 0.0698f) : Rgb(0x000000, 0.09f);
    t.controlStrong = d ? Rgb(0xFFFFFF, 0.5442f) : Rgb(0x000000, 0.4458f);
    t.subtleHover = d ? Rgb(0xFFFFFF, 0.0605f) : Rgb(0x000000, 0.0373f);
    t.subtlePressed = d ? Rgb(0xFFFFFF, 0.0419f) : Rgb(0x000000, 0.0241f);
    t.divider = d ? Rgb(0xFFFFFF, 0.0837f) : Rgb(0x000000, 0.0803f);
    t.flyout = d ? Rgb(0x2C2C2C) : Rgb(0xFCFCFC);
    t.flyoutStroke = d ? Rgb(0xFFFFFF, 0.09f) : Rgb(0x000000, 0.09f);
    t.textDisabled = d ? Rgb(0xFFFFFF, 0.3628f) : Rgb(0x000000, 0.3614f);
    t.textOnAccent = d ? Rgb(0x000000) : Rgb(0xFFFFFF);
    t.accentHover = Mix(t.accent, t.bg, 0.10f);
    t.accentPressed = Mix(t.accent, t.bg, 0.20f);
    t.accentDisabled = d ? Rgb(0xFFFFFF, 0.1581f) : Rgb(0x000000, 0.2169f);
    t.focus = d ? Rgb(0xFFFFFF) : Rgb(0x000000);
    t.critical = d ? Rgb(0xFF99A4) : Rgb(0xC42B1C);
    t.caution = d ? Rgb(0xFCE100) : Rgb(0x9D5D00);
    t.success = d ? Rgb(0x6CCB5F) : Rgb(0x0F7B0F);
    t.canvas = d ? Rgb(0x161616) : Rgb(0xE9E9E9);
    t.selection = WithAlpha(t.accent, d ? 0.24f : 0.16f);
    t.rowAlt = d ? Rgb(0xFFFFFF, 0.03f) : Rgb(0x000000, 0.03f);
    t.findHit = d ? Rgb(0xE2B714, 0.38f) : Rgb(0xFFE24A, 0.75f);
    t.findCurrent = Rgb(0xFF9800);
    t.smoke = Rgb(0x000000, 0.30f);
    if (!t.monoWeight) t.monoWeight = DWRITE_FONT_WEIGHT_NORMAL;
    if (!t.backdrop) t.page = t.bg;
    t.full = true;
}

Theme MakeTheme(bool dark, IDWriteFactory* dw, bool backdrop) {
    if (backdrop) return MakeTheme(dark, dw, WindowRole::Main);
    Theme t{};
    t.dark = dark;
    // Classic members, now on the Windows neutral palette. text is the Fluent primary text (white / 90 % black),
    // textDim the secondary text (78.6 % / 60.6 %) flattened onto bg so it can be re-alpha'd with WithAlpha.
    if (dark) {
        t.bg = Rgb(0x202020); t.panel = Rgb(0x2B2B2B); t.panelHi = Rgb(0x373737);
        t.text = Rgb(0xFFFFFF); t.textDim = Rgb(0xC5C5C5); t.border = Rgb(0xFFFFFF, 0.0837f);
    } else {
        t.bg = Rgb(0xF3F3F3); t.panel = Rgb(0xFBFBFB); t.panelHi = Rgb(0xEBEBEB);
        t.text = Rgb(0x1A1A1A); t.textDim = Rgb(0x5F5F5F); t.border = Rgb(0x000000, 0.0803f);
    }
    t.accent = AccentFor(dark);
    t.uiFont = FontFamilyExists(dw, L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
    t.displayFont = FontFamilyExists(dw, L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : t.uiFont;
    t.monoFont = FontFamilyExists(dw, L"Cascadia Mono") ? L"Cascadia Mono" : L"Consolas";
    t.monoWeight = wcscmp(t.monoFont, L"Cascadia Mono") == 0 ? DWRITE_FONT_WEIGHT_SEMI_LIGHT : DWRITE_FONT_WEIGHT_NORMAL;
    t.iconFont = FontFamilyExists(dw, L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
    CompleteTheme(t);
    t.panelHi = Mix(t.panel, t.text, dark ? 0.07f : 0.06f);

    if (HighContrastOn()) {
        // High contrast: the user's palette, full-strength strokes, no translucent tricks.
        t.highContrast = true;
        D2D1_COLOR_F win = Sys(COLOR_WINDOW), txt = Sys(COLOR_WINDOWTEXT), hi = Sys(COLOR_HIGHLIGHT), hit = Sys(COLOR_HIGHLIGHTTEXT);
        t.dark = (win.r * 0.3f + win.g * 0.59f + win.b * 0.11f) < 0.5f;
        t.bg = t.panel = t.layer = t.flyout = win;
        t.text = t.textDim = txt; t.textDisabled = Sys(COLOR_GRAYTEXT);   // grey is for what can't be used
        t.accent = hi; t.accentHover = Sys(COLOR_HOTLIGHT); t.accentPressed = t.accentHover; t.textOnAccent = hit;
        t.accentDisabled = t.textDisabled;
        t.border = t.divider = t.cardStroke = t.controlStroke = t.flyoutStroke = t.controlStrong = txt;
        t.card = t.control = WithAlpha(win, 0);
        t.controlHover = t.subtleHover = t.panelHi = Mix(win, txt, 0.25f);
        t.controlPressed = t.subtlePressed = Mix(win, txt, 0.4f);
        t.controlDisabled = WithAlpha(win, 0);
        t.canvas = win; t.selection = WithAlpha(hi, 0.4f); t.rowAlt = WithAlpha(win, 0); t.findHit = WithAlpha(hi, 0.4f); t.findCurrent = hi;
        t.focus = txt; t.critical = t.caution = t.success = txt;
        t.backdrop = 0; t.page = win;
    }
    return t;
}

Theme MakeTheme(bool dark, IDWriteFactory* dw, WindowRole role) {
    Theme t = MakeTheme(dark, dw, false);
    if (t.highContrast) return t;   // contrast themes: the user's colours, no material
    // The page shows the OS material (DESIGN.md "Materials"): nothing painted where it should show; bars and panes are WinUI's
    // LayerFill over it, cards keep their own fill. Windows can supply a bright grey Acrylic even in dark mode.
    // Tint the backing surface once, underneath the rows, including while they animate.
    t.backdrop = BackdropFor(role);
    if (t.backdrop) {
        t.page = WithAlpha(t.bg, 0);
        t.layer = t.dark ? Rgb(0x3A3A3A, 0.30f) : Rgb(0xFFFFFF, 0.50f);
        if (role == WindowRole::Transient) t.flyout = WithAlpha(t.flyout, 0.90f);
    }
    return t;
}

// ---------------------------------------------------------------- animation setting
bool AnimationsEnabled() {
    int a = Look().animations;
    if (a == 1) return true;
    if (a == 2) return false;
    static bool on = true;
    static ULONGLONG last = 0;
    ULONGLONG now = GetTickCount64();
    if (last == 0 || now - last > 2000) {
        BOOL b = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &b, 0)) on = b != FALSE;
        last = now;
    }
    return on;
}

// ---------------------------------------------------------------- Anim
void Anim::Set(float target, float ms) {
    if (target == to_) return;
    from_ = Value();
    to_ = target;
    dur_ = AnimationsEnabled() ? std::min(ms, Tok::DurMax) : 0.f;
    t0_ = NowMs();
}
float Anim::Value() const {
    if (dur_ <= 0) return to_;
    float t = float((NowMs() - t0_) / dur_);
    if (t >= 1) return to_;
    float e = 1 - (1 - t) * (1 - t) * (1 - t);   // ease-out cubic (Fluent "decelerate")
    return from_ + (to_ - from_) * e;
}
bool Anim::Running() const { return dur_ > 0 && NowMs() - t0_ < dur_; }

// ---------------------------------------------------------------- frame timer
namespace {
struct FrameSub { HWND hwnd; UINT_PTR id; bool inflight; };
std::mutex g_fmx;
std::condition_variable g_fcv;
std::vector<FrameSub> g_fsubs;
bool g_fthread = false;
thread_local HHOOK t_fhook = nullptr;

// Sees every message a UI thread takes out of its queue: our frame (a posted WM_TIMER for a subscribed id) is "taken", so the
// clock may post the next one.
LRESULT CALLBACK FrameHook(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION && w == PM_REMOVE) {
        const MSG* m = reinterpret_cast<const MSG*>(l);
        if (m->message == WM_TIMER && m->lParam == 0) {
            std::lock_guard<std::mutex> lk(g_fmx);
            for (auto& f : g_fsubs) if (f.hwnd == m->hwnd && f.id == m->wParam) f.inflight = false;
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}

// Waits for the next frame: Windows 11's compositor clock, else the main output's vertical blank, else DWM's next present.
class VSync {
public:
    VSync() {
        if (HMODULE dc = LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
            clock_ = reinterpret_cast<ClockFn>(GetProcAddress(dc, "DCompositionWaitForCompositorClock"));
        if (!clock_) {
            using MakeFn = HRESULT(WINAPI*)(REFIID, void**);
            if (HMODULE dx = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
                if (auto make = reinterpret_cast<MakeFn>(GetProcAddress(dx, "CreateDXGIFactory1"))) {
                    ComPtr<IDXGIFactory1> f;
                    ComPtr<IDXGIAdapter1> a;
                    if (SUCCEEDED(make(IID_PPV_ARGS(&f))))
                        for (UINT i = 0; !out_ && f->EnumAdapters1(i, &a) == S_OK; ++i) a->EnumOutputs(0, &out_);
                }
        }
    }
    void Wait() {
        double t0 = NowMs();
        if (clock_) clock_(0, nullptr, 100);
        else if (!out_ || FAILED(out_->WaitForVBlank())) DwmFlush();
        if (NowMs() - t0 < 2.0) Sleep(6);   // whichever returned at once (display off, remote session): never spin
    }
private:
    using ClockFn = DWORD(WINAPI*)(UINT, const HANDLE*, DWORD);
    ClockFn clock_ = nullptr;
    ComPtr<IDXGIOutput> out_;
};

void FrameThread() {
    VSync vs;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_fmx);
            if (g_fsubs.empty() && !g_fcv.wait_for(lk, std::chrono::seconds(2), [] { return !g_fsubs.empty(); })) {
                g_fthread = false;   // idle: the thread (and its DXGI objects) go away
                return;
            }
        }
        vs.Wait();
        std::lock_guard<std::mutex> lk(g_fmx);
        for (size_t i = 0; i < g_fsubs.size();) {
            FrameSub& f = g_fsubs[i];
            if (!IsWindow(f.hwnd)) { g_fsubs.erase(g_fsubs.begin() + i); continue; }
            if (!f.inflight && PostMessageW(f.hwnd, WM_TIMER, f.id, 0)) f.inflight = true;
            ++i;
        }
    }
}
}

void SetFrameTimer(HWND hwnd, UINT_PTR id) {
    if (!hwnd) return;
    if (!t_fhook) t_fhook = SetWindowsHookExW(WH_GETMESSAGE, FrameHook, nullptr, GetCurrentThreadId());
    std::lock_guard<std::mutex> lk(g_fmx);
    for (auto& f : g_fsubs) if (f.hwnd == hwnd && f.id == id) return;
    g_fsubs.push_back({hwnd, id, false});
    if (!g_fthread) {
        g_fthread = true;
        std::thread(FrameThread).detach();
    }
    g_fcv.notify_all();
}

void KillFrameTimer(HWND hwnd, UINT_PTR id) {
    std::lock_guard<std::mutex> lk(g_fmx);
    g_fsubs.erase(std::remove_if(g_fsubs.begin(), g_fsubs.end(), [&](const FrameSub& f) { return f.hwnd == hwnd && f.id == id; }),
                  g_fsubs.end());
}

float SmoothStep(float perTick, double dtMs) {
    dtMs = std::clamp(dtMs, 0.0, 100.0);
    return 1.f - std::pow(1.f - perTick, float(dtMs / 15.625));
}

// ---------------------------------------------------------------- widgets
bool Button::Track(UINT msg, D2D1_POINT_2F p) {
    bool in = Hit(p);
    switch (msg) {
    case WM_MOUSEMOVE: if (in != hover) { hover = in; hoverAnim.Set(in ? 1.f : 0.f); } break;
    case WM_MOUSELEAVE: if (hover) { hover = false; hoverAnim.Set(0.f); } pressed = false; break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: if (in) pressed = true; break;
    case WM_LBUTTONUP: { bool click = pressed && in; pressed = false; return click; }
    }
    return false;
}

namespace { constexpr float kThumbR = 10.f; }   // slider thumb radius (20 DIP like WinUI)

float Slider::ValueAt(float x) const {
    float l = rect.left + kThumbR, r = rect.right - kThumbR;
    return r > l ? std::clamp((x - l) / (r - l), 0.f, 1.f) : 0.f;
}

bool Slider::Track(UINT msg, D2D1_POINT_2F p) {
    if (!enabled) { hover = dragging = false; hoverX = -1; return false; }
    bool in = InRect(rect, p);
    switch (msg) {
    case WM_MOUSEMOVE:
        if (in != hover) { hover = in; hoverAnim.Set(in || dragging ? 1.f : 0.f); }
        hoverX = in || dragging ? p.x : -1;
        if (dragging) { value = ValueAt(p.x); return true; }
        break;
    case WM_MOUSELEAVE:
        hover = false; hoverX = -1;
        if (!dragging) hoverAnim.Set(0.f);
        break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        if (in) { dragging = true; value = ValueAt(p.x); hoverAnim.Set(1.f); return true; }
        break;
    case WM_LBUTTONUP:
        if (dragging) { dragging = false; value = ValueAt(p.x); if (!in) hoverAnim.Set(0.f); return true; }
        break;
    }
    return false;
}

bool Toggle::Track(UINT msg, D2D1_POINT_2F p) {
    bool in = enabled && InRect(rect, p);
    switch (msg) {
    case WM_MOUSEMOVE: hover = in; break;
    case WM_MOUSELEAVE: hover = false; pressed = false; break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: if (in) pressed = true; break;
    case WM_LBUTTONUP:
        if (pressed && in) { pressed = false; Flip(); return true; }
        pressed = false;
        break;
    }
    return false;
}
void Toggle::Flip() {
    on = !on;
    knob.Set(on ? 1.f : 0.f, Tok::DurToggle);
}
void Toggle::Continue(const Toggle& before) {
    knob = before.knob;
    knob.Set(on ? 1.f : 0.f, Tok::DurToggle);
    hover = before.hover;
}

bool Checkbox::Track(UINT msg, D2D1_POINT_2F p) {
    bool in = enabled && InRect(rect, p);
    switch (msg) {
    case WM_MOUSEMOVE: hover = in; break;
    case WM_MOUSELEAVE: hover = false; pressed = false; break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: if (in) pressed = true; break;
    case WM_LBUTTONUP:
        if (pressed && in) { pressed = false; checked = !checked; return true; }
        pressed = false;
        break;
    }
    return false;
}

bool NavButton::Track(UINT msg, D2D1_POINT_2F p) {
    bool in = InRect(rect, p);
    switch (msg) {
    case WM_MOUSEMOVE: if (in != hover) { hover = in; hoverAnim.Set(in ? 1.f : 0.f); } break;
    case WM_MOUSELEAVE: if (hover) { hover = false; hoverAnim.Set(0.f); } pressed = false; break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: if (in) pressed = true; break;
    case WM_LBUTTONUP: { bool click = pressed && in; pressed = false; return click; }
    }
    return false;
}

D2D1_RECT_F ScrollBar::Thumb() const {
    float lane = rect.bottom - rect.top, range = std::max(1.f, total - page);
    float th = std::clamp(lane * page / std::max(total, 1.f), 36.f, std::max(36.f, lane));
    float y = rect.top + (lane - th) * std::clamp(pos / range, 0.f, 1.f);
    float w = 2.f + 4.f * grow.Value();
    float cx = rect.right - 6.f;
    return D2D1::RectF(cx - w / 2, y, cx + w / 2, y + th);
}

bool ScrollBar::Track(UINT msg, D2D1_POINT_2F p) {
    bool in = Visible() && InRect(rect, p);
    auto setFromY = [&](float y) {
        D2D1_RECT_F t = Thumb();
        float th = t.bottom - t.top, lane = rect.bottom - rect.top - th;
        float np = lane > 0 ? std::clamp((y - grab_ - rect.top) / lane, 0.f, 1.f) * (total - page) : 0.f;
        bool ch = np != pos;
        pos = np;
        return ch;
    };
    switch (msg) {
    case WM_MOUSEMOVE:
        if (in != hover) { hover = in; grow.Set(in || dragging ? 1.f : 0.f); }
        if (dragging) return setFromY(p.y);
        break;
    case WM_MOUSELEAVE:
        hover = false;
        if (!dragging) grow.Set(0.f);
        break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        if (in) {
            D2D1_RECT_F t = Thumb();
            grab_ = p.y >= t.top && p.y < t.bottom ? p.y - t.top : (t.bottom - t.top) / 2;
            dragging = true;
            grow.Set(1.f);
            setFromY(p.y);
            return true;
        }
        break;
    case WM_LBUTTONUP:
        if (dragging) { dragging = false; if (!in) grow.Set(0.f); return true; }
        break;
    }
    return false;
}

// ---------------------------------------------------------------- Painter
Painter::Painter(ID2D1RenderTarget* rt, const Theme& th, IDWriteFactory* dw)
    : theme(th.full ? th : (own_ = th, CompleteTheme(own_), own_)), rt_(rt), dw_(dw) {
    if (rt_) rt_->CreateSolidColorBrush(th.text, &brush_);   // rt may be null: measuring only
}

ID2D1SolidColorBrush* Painter::Brush(const D2D1_COLOR_F& c) {
    brush_->SetColor(c);
    return brush_.Get();
}

void Painter::FillRound(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c) {
    if (radius <= 0.5f) rt_->FillRectangle(r, Brush(c));
    else rt_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), Brush(c));
}
void Painter::StrokeRound(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c, float w) {
    D2D1_RECT_F h{r.left + w / 2, r.top + w / 2, r.right - w / 2, r.bottom - w / 2};
    rt_->DrawRoundedRectangle(D2D1::RoundedRect(h, radius, radius), Brush(c), w);
}

void Painter::Divider(float x0, float x1, float y) {
    rt_->FillRectangle(D2D1::RectF(x0, std::floor(y), x1, std::floor(y) + 1), Brush(theme.divider));
}

void Painter::FocusRing(const D2D1_RECT_F& r, float radius) {
    D2D1_RECT_F o{r.left - Tok::Focus, r.top - Tok::Focus, r.right + Tok::Focus, r.bottom + Tok::Focus};
    StrokeRound(o, radius + Tok::Focus, theme.focus, Tok::Focus);
}

void Painter::Panel(const D2D1_RECT_F& r, float radius, float opacity) {
    // Subtle elevation only: two faint expanding rounded rects (no effects, works on any target).
    if (!theme.highContrast)
        for (int i = 3; i >= 1; --i) {
            float e = float(i) * 2.f;
            D2D1_RECT_F s{r.left - e * 0.5f, r.top - e * 0.25f, r.right + e * 0.5f, r.bottom + e};
            FillRound(s, radius + e * 0.5f, D2D1::ColorF(0, 0, 0, theme.dark ? 0.07f : 0.035f));
        }
    FillRound(r, radius, WithAlpha(theme.flyout, theme.highContrast ? 1.f : opacity));
    StrokeRound(r, radius, theme.flyoutStroke);
}

void Painter::Card(const D2D1_RECT_F& r, float radius) {
    FillRound(r, radius, theme.card);
    StrokeRound(r, radius, theme.cardStroke);
}

void Painter::IconButton(Button& b, wchar_t glyph, float glyphSize, const D2D1_COLOR_F* tint) {
    float h = std::max(b.hoverAnim.Value(), b.pressed ? 1.f : 0.f);
    if (b.toggled) FillRound(b.rect, Tok::RadiusSm, WithAlpha(theme.accent, 0.16f));
    if (h > 0.01f && b.enabled) {
        D2D1_COLOR_F c = b.pressed ? theme.subtlePressed : theme.subtleHover;
        FillRound(b.rect, Tok::RadiusSm, WithAlpha(c, c.a * h));
    }
    D2D1_COLOR_F c = tint ? *tint : (b.toggled ? theme.accent : theme.text);
    if (!b.enabled) c = theme.textDisabled;
    else if (b.pressed) c = WithAlpha(c, 0.75f);
    Glyph(glyph, b.rect, glyphSize, c);
    if (b.focused) FocusRing(b.rect, Tok::RadiusSm);
}

float Painter::TextButtonWidth(const std::wstring& text, wchar_t icon) {
    return std::ceil(MeasureText(text, Tok::Body)) + 2 * Tok::S3 + (icon ? Tok::Icon + (text.empty() ? 0 : Tok::S2) : 0);
}
void Painter::TextButton(Button& b, const std::wstring& text, BtnKind kind, wchar_t icon) {
    float h = b.hoverAnim.Value();
    D2D1_COLOR_F bg, tc = theme.text;
    bool stroke = false;
    switch (kind) {
    case BtnKind::Danger:
        bg = !b.enabled ? theme.accentDisabled : b.pressed ? WithAlpha(theme.critical, 0.8f) : WithAlpha(theme.critical, 1.f - 0.1f * h);
        tc = theme.textOnAccent;
        break;
    case BtnKind::Primary:
        bg = !b.enabled ? theme.accentDisabled : b.pressed ? theme.accentPressed : Mix(theme.accent, theme.accentHover, h);
        tc = b.enabled ? theme.textOnAccent : WithAlpha(theme.textOnAccent, 0.7f);
        break;
    case BtnKind::Subtle:
        bg = !b.enabled ? WithAlpha(theme.subtleHover, 0) : b.pressed ? theme.subtlePressed : WithAlpha(theme.subtleHover, theme.subtleHover.a * h);
        break;
    default:
        bg = !b.enabled ? theme.controlDisabled : b.pressed ? theme.controlPressed : Mix(theme.control, theme.controlHover, h);
        stroke = true;
        break;
    }
    if (b.pressed && kind != BtnKind::Primary && kind != BtnKind::Danger && b.enabled) tc = theme.textDim;
    if (!b.enabled && kind != BtnKind::Primary && kind != BtnKind::Danger) tc = theme.textDisabled;
    if (bg.a > 0.001f) FillRound(b.rect, Tok::RadiusSm, bg);
    if (stroke) StrokeRound(b.rect, Tok::RadiusSm, theme.controlStroke);
    if (icon) {
        float tw = text.empty() ? 0 : std::ceil(MeasureText(text, Tok::Body)), total = Tok::Icon + (tw > 0 ? Tok::S2 + tw : 0);
        float x = std::max(b.rect.left + Tok::S2, (b.rect.left + b.rect.right - total) / 2);
        Glyph(icon, D2D1::RectF(x, b.rect.top, x + Tok::Icon, b.rect.bottom), Tok::Icon, tc);
        if (tw > 0) Text(text, D2D1::RectF(x + Tok::Icon + Tok::S2, b.rect.top, b.rect.right - 2, b.rect.bottom), Tok::Body, tc);
    } else Text(text, b.rect, Tok::Body, tc, 1);
    if (b.focused) FocusRing(b.rect, Tok::RadiusSm);
}

void Painter::Link(Button& b, const std::wstring& text, float size) {
    IDWriteTextFormat* f = Format(size, DWRITE_FONT_WEIGHT_NORMAL, false, 0, false);
    if (!f || text.empty()) return;
    ComPtr<IDWriteTextLayout> tl;
    dw_->CreateTextLayout(text.c_str(), (UINT32)text.size(), f, std::max(1.f, b.rect.right - b.rect.left), std::max(1.f, b.rect.bottom - b.rect.top), &tl);
    if (!tl) return;
    if (b.hover || b.focused) tl->SetUnderline(TRUE, DWRITE_TEXT_RANGE{0, (UINT32)text.size()});
    D2D1_COLOR_F c = !b.enabled ? theme.textDisabled : b.pressed ? theme.accentPressed : b.hover ? theme.accentHover : theme.accent;
    rt_->DrawTextLayout(D2D1::Point2F(b.rect.left, b.rect.top), tl.Get(), Brush(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    if (b.focused) FocusRing(b.rect, Tok::RadiusSm);
}

void Painter::Slider(ui::Slider& s, float th) {
    float h = std::max(s.hoverAnim.Value(), s.dragging ? 1.f : 0.f);
    float cy = (s.rect.top + s.rect.bottom) / 2;
    float l = s.rect.left + kThumbR, r = s.rect.right - kThumbR;
    D2D1_RECT_F track{l, cy - th / 2, r, cy + th / 2};
    FillRound(track, th / 2, WithAlpha(theme.controlStrong, theme.controlStrong.a * 0.5f));   // rail
    if (s.buffered >= 0) {
        D2D1_RECT_F b = track; b.right = l + (r - l) * std::clamp(s.buffered, 0.f, 1.f);
        if (b.right > b.left) FillRound(b, th / 2, theme.controlStrong);
    }
    float x = l + (r - l) * std::clamp(s.value, 0.f, 1.f);
    D2D1_RECT_F f = track; f.right = x;
    if (f.right > f.left) FillRound(f, th / 2, s.enabled ? theme.accent : theme.accentDisabled);
    // Thumb (WinUI): 20 DIP disc with a hairline, accent dot inside that grows on hover and shrinks while dragging.
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), kThumbR, kThumbR), Brush(Mix(theme.flyout, theme.text, theme.dark ? 0.14f : 0.f)));
    rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), kThumbR - 0.5f, kThumbR - 0.5f), Brush(theme.controlStroke), 1.f);
    float inner = 6.f + 1.f * h - (s.dragging ? 1.5f : 0.f);
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), inner, inner), Brush(s.enabled ? theme.accent : theme.accentDisabled));
    if (s.focused) rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), kThumbR + 1.f, kThumbR + 1.f), Brush(theme.focus), Tok::Focus);
}

void Painter::Toggle(ui::Toggle& t) {
    float k = t.knob.Running() ? t.knob.Value() : (t.on ? 1.f : 0.f);
    D2D1_RECT_F r = t.rect;
    float rad = (r.bottom - r.top) / 2;
    bool hot = t.enabled && t.hover;
    // Track and knob fade together with the knob's way (k): off below, on above it.
    D2D1_COLOR_F onC = t.enabled ? theme.textOnAccent : WithAlpha(theme.textOnAccent, 0.7f);
    D2D1_COLOR_F offC = t.enabled ? theme.controlStrong : theme.textDisabled;
    offC.a = std::min(1.f, offC.a + 0.2f);
    if (k < 1) {
        if (hot) FillRound(r, rad, WithAlpha(theme.subtleHover, theme.subtleHover.a * (1 - k)));
        D2D1_COLOR_F line = t.enabled ? theme.controlStrong : theme.textDisabled;
        StrokeRound(r, rad, WithAlpha(line, line.a * (1 - k)));
    }
    if (k > 0) {
        D2D1_COLOR_F fill = !t.enabled ? theme.accentDisabled : t.pressed ? theme.accentPressed : hot ? theme.accentHover : theme.accent;
        FillRound(r, rad, WithAlpha(fill, fill.a * k));
    }
    D2D1_COLOR_F knobC = k <= 0 ? offC : k >= 1 ? onC : Mix(offC, onC, k);
    float kr = 6.f + (hot || t.pressed ? 1.f : 0.f);
    float x = r.left + rad + (r.right - r.left - 2 * rad) * k;
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, (r.top + r.bottom) / 2), kr, kr), Brush(knobC));
    if (t.focused) FocusRing(r, rad);
}

void Painter::Checkbox(ui::Checkbox& c) {
    float cy = (c.rect.top + c.rect.bottom) / 2;
    D2D1_RECT_F box{c.rect.left, cy - Tok::CheckBox / 2, c.rect.left + Tok::CheckBox, cy + Tok::CheckBox / 2};
    bool hot = c.enabled && c.hover;
    if (c.checked) {
        FillRound(box, Tok::RadiusSm, !c.enabled ? theme.accentDisabled : c.pressed ? theme.accentPressed : hot ? theme.accentHover : theme.accent);
        Glyph(Icon::Check, box, 12.f, c.enabled ? theme.textOnAccent : WithAlpha(theme.textOnAccent, 0.7f));
    } else {
        FillRound(box, Tok::RadiusSm, !c.enabled ? theme.controlDisabled : c.pressed ? theme.controlPressed : hot ? theme.controlHover : theme.control);
        StrokeRound(box, Tok::RadiusSm, c.enabled ? theme.controlStrong : theme.textDisabled);
    }
    if (c.focused) FocusRing(box, Tok::RadiusSm);
}

void Painter::NavItem(ui::NavButton& n, wchar_t glyph, const std::wstring& text, bool child) {
    float h = n.hoverAnim.Value();
    D2D1_COLOR_F fill = n.pressed ? theme.subtlePressed : theme.subtleHover;
    if (n.selected) FillRound(n.rect, Tok::RadiusSm, theme.subtleHover);
    else if (h > 0.01f || n.pressed) FillRound(n.rect, Tok::RadiusSm, WithAlpha(fill, fill.a * std::max(h, n.pressed ? 1.f : 0.f)));
    float cy = (n.rect.top + n.rect.bottom) / 2;
    if (n.selected && n.pill) FillRound(D2D1::RectF(n.rect.left, cy - 8, n.rect.left + 3, cy + 8), 1.5f, theme.accent);   // 3 x 16 accent pill
    float x = n.rect.left + (child ? Tok::S5 : Tok::S3);
    if (glyph) {
        Glyph(glyph, D2D1::RectF(x, n.rect.top, x + 20, n.rect.bottom), Tok::Icon, theme.text);
        x += 20 + Tok::S3;
    } else if (child) x += Tok::S2;
    Text(text, D2D1::RectF(x, n.rect.top, n.rect.right - Tok::S2, n.rect.bottom), Tok::Body, n.pressed ? theme.textDim : child && !n.selected ? theme.textDim : theme.text, 0,
         n.selected && child ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
    if (n.focused) FocusRing(n.rect, Tok::RadiusSm);
}

void Painter::TextField(const D2D1_RECT_F& r, bool hover, bool focused, bool enabled) {
    FillRound(r, Tok::RadiusSm, !enabled ? theme.controlDisabled : focused ? WithAlpha(theme.flyout, theme.dark ? 0.9f : 1.f) : hover ? theme.controlHover : theme.control);
    StrokeRound(r, Tok::RadiusSm, theme.controlStroke);
    // Bottom edge: a 1 px strong line, replaced by a 2 px accent line while the field has focus (WinUI TextBox).
    float y = r.bottom - (focused ? 1.f : 0.5f), x0 = r.left + Tok::RadiusSm, x1 = r.right - Tok::RadiusSm;
    rt_->DrawLine(D2D1::Point2F(x0, y), D2D1::Point2F(x1, y), Brush(focused ? theme.accent : enabled ? theme.controlStrong : theme.controlStroke), focused ? 2.f : 1.f);
}

void Painter::ComboBox(Button& b, const std::wstring& text, bool open) {
    float h = b.hoverAnim.Value();
    D2D1_COLOR_F bg = !b.enabled ? theme.controlDisabled : (b.pressed || open) ? theme.controlPressed : Mix(theme.control, theme.controlHover, h);
    FillRound(b.rect, Tok::RadiusSm, bg);
    StrokeRound(b.rect, Tok::RadiusSm, theme.controlStroke);
    D2D1_COLOR_F tc = b.enabled ? theme.text : theme.textDisabled;
    Text(text, D2D1::RectF(b.rect.left + Tok::S3, b.rect.top, b.rect.right - 32, b.rect.bottom), Tok::Body, tc, 0);
    Glyph(Icon::ChevronDown, D2D1::RectF(b.rect.right - 32, b.rect.top, b.rect.right - 8, b.rect.bottom), 12.f, b.enabled ? theme.textDim : theme.textDisabled);
    if (b.focused) FocusRing(b.rect, Tok::RadiusSm);
}

void Painter::ProgressBar(const D2D1_RECT_F& r, float value, float phase) {
    float cy = (r.top + r.bottom) / 2, h = 3.f;
    D2D1_RECT_F rail{r.left, cy - h / 2, r.right, cy + h / 2};
    FillRound(rail, h / 2, WithAlpha(theme.controlStrong, theme.controlStrong.a * 0.5f));
    float w = r.right - r.left;
    if (value >= 0) {
        D2D1_RECT_F f = rail; f.right = r.left + w * std::clamp(value, 0.f, 1.f);
        if (f.right - f.left >= 1.f) FillRound(f, h / 2, theme.accent);
    } else {
        // indeterminate: a 40 % segment sweeping from before the left edge to past the right edge
        float seg = w * 0.4f, x = r.left - seg + (w + seg) * std::fmod(std::max(0.f, phase), 1.f);
        rt_->PushAxisAlignedClip(rail, D2D1_ANTIALIAS_MODE_ALIASED);
        FillRound(D2D1::RectF(x, rail.top, x + seg, rail.bottom), h / 2, theme.accent);
        rt_->PopAxisAlignedClip();
    }
}

void Painter::ScrollBar(ui::ScrollBar& s) {
    if (!s.Visible()) return;
    float g = s.grow.Value();
    if (g > 0.01f) FillRound(D2D1::RectF(s.rect.right - 12, s.rect.top, s.rect.right, s.rect.bottom), 6.f, WithAlpha(theme.subtleHover, theme.subtleHover.a * g));
    D2D1_RECT_F t = s.Thumb();
    FillRound(t, (t.right - t.left) / 2, theme.controlStrong);
}

D2D1_COLOR_F Painter::SeverityColor(Severity sev) const {
    switch (sev) {
    case Severity::Success: return theme.success;
    case Severity::Caution: return theme.caution;
    case Severity::Critical: return theme.critical;
    default: return theme.accent;
    }
}

void Painter::StatusDot(D2D1_POINT_2F c, Severity sev, float radius) {
    rt_->FillEllipse(D2D1::Ellipse(c, radius, radius), Brush(SeverityColor(sev)));
}

void Painter::InfoBar(const D2D1_RECT_F& r, Severity sev, const std::wstring& title, const std::wstring& message) {
    D2D1_COLOR_F col = SeverityColor(sev);
    FillRound(r, Tok::RadiusSm, theme.layer);
    if (sev != Severity::Info) FillRound(r, Tok::RadiusSm, WithAlpha(col, theme.dark ? 0.10f : 0.08f));
    StrokeRound(r, Tok::RadiusSm, theme.cardStroke);
    wchar_t g = sev == Severity::Success ? Icon::StatusSuccess : sev == Severity::Caution ? Icon::StatusCaution
              : sev == Severity::Critical ? Icon::StatusCritical : Icon::StatusInfo;
    Glyph(g, D2D1::RectF(r.left + Tok::S3, r.top + Tok::S3, r.left + Tok::S3 + 20, r.top + Tok::S3 + 20), Tok::Icon, col);
    float x = r.left + Tok::S3 + 20 + Tok::S3;
    float used = Text(title, D2D1::RectF(x, r.top + Tok::S3, r.right - Tok::S3, r.top + Tok::S3 + 20), Tok::Body, theme.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (!message.empty())
        Text(message, D2D1::RectF(x, r.top + Tok::S3 + 20, r.right - Tok::S3, r.bottom - Tok::S2), Tok::Body, theme.textDim, 0, DWRITE_FONT_WEIGHT_NORMAL, true);
    (void)used;
}

IDWriteTextFormat* Painter::Format(float size, DWRITE_FONT_WEIGHT w, bool mono, int align, bool wrap) {
    // Formats are device-independent and immutable once configured: cache them process-wide.
    static std::mutex mx;
    static std::map<std::tuple<int, int, bool, int, bool, std::wstring>, ComPtr<IDWriteTextFormat>> cache;
    if (mono && w == DWRITE_FONT_WEIGHT_NORMAL) w = theme.monoWeight ? theme.monoWeight : w;
    std::wstring fam = mono ? theme.monoFont : size >= Tok::Subtitle && theme.displayFont ? theme.displayFont : theme.uiFont;
    auto key = std::make_tuple(int(size * 10), int(w), mono, align, wrap, fam);
    std::lock_guard<std::mutex> lk(mx);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second.Get();
    ComPtr<IDWriteTextFormat> f;
    dw_->CreateTextFormat(fam.c_str(), nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
    if (!f) return nullptr;
    f->SetTextAlignment(align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
    f->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (!wrap) {
        DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ell;
        dw_->CreateEllipsisTrimmingSign(f.Get(), &ell);
        f->SetTrimming(&tr, ell.Get());
    }
    cache[key] = f;
    return f.Get();
}

float Painter::Text(const std::wstring& s, const D2D1_RECT_F& r, float size, const D2D1_COLOR_F& c, int align,
                    DWRITE_FONT_WEIGHT w, bool wrap, bool mono) {
    IDWriteTextFormat* f = Format(size, w, mono, align, wrap);
    if (!f || s.empty()) return 0;
    ComPtr<IDWriteTextLayout> tl;
    dw_->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, std::max(1.f, r.right - r.left), std::max(1.f, r.bottom - r.top), &tl);
    if (!tl) return 0;
    rt_->DrawTextLayout(D2D1::Point2F(r.left, r.top), tl.Get(), Brush(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    DWRITE_TEXT_METRICS m{};
    tl->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

float Painter::MeasureText(const std::wstring& s, float size, DWRITE_FONT_WEIGHT w, bool mono) {
    IDWriteTextFormat* f = Format(size, w, mono, 0, false);
    if (!f || s.empty()) return 0;
    ComPtr<IDWriteTextLayout> tl;
    dw_->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, 10000.f, 100.f, &tl);
    DWRITE_TEXT_METRICS m{};
    if (tl) tl->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

void Painter::Glyph(wchar_t g, const D2D1_RECT_F& r, float size, const D2D1_COLOR_F& c) {
    if (g == Icon::WindowsLogo) {
        // Four squares in a square of the glyphs' ink size (14 / 16 of the em), split by a one-pixel-ish gap; edges on whole
        // device pixels so it is as crisp as the font's glyphs at 100-200 %.
        float dx = 96, dy = 96;
        rt_->GetDpi(&dx, &dy);
        float k = dx / 96.f;
        auto snap = [k](float v) { return std::round(v * k) / k; };
        float ink = size * 0.8125f, gap = std::max(1.f / k, snap(size * 0.0625f));
        float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        float x0 = snap(cx - ink / 2), y0 = snap(cy - ink / 2), x1 = snap(cx + ink / 2), y1 = snap(cy + ink / 2);
        float mx = snap((x0 + x1) / 2 - gap / 2), my = snap((y0 + y1) / 2 - gap / 2);
        ID2D1SolidColorBrush* b = Brush(c);
        rt_->FillRectangle(D2D1::RectF(x0, y0, mx, my), b);
        rt_->FillRectangle(D2D1::RectF(mx + gap, y0, x1, my), b);
        rt_->FillRectangle(D2D1::RectF(x0, my + gap, mx, y1), b);
        rt_->FillRectangle(D2D1::RectF(mx + gap, my + gap, x1, y1), b);
        return;
    }
    static std::mutex mx;
    static std::map<std::pair<int, std::wstring>, ComPtr<IDWriteTextFormat>> cache;
    ComPtr<IDWriteTextFormat> f;
    {
        std::lock_guard<std::mutex> lk(mx);
        auto key = std::make_pair(int(size * 10), std::wstring(theme.iconFont));
        auto it = cache.find(key);
        if (it == cache.end()) {
            dw_->CreateTextFormat(theme.iconFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
            if (!f) return;
            f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            cache[key] = f;
        } else f = it->second;
    }
    rt_->DrawText(&g, 1, f.Get(), r, Brush(c));
}

float Painter::Badge(D2D1_POINT_2F leftCentre, const std::wstring& text, BadgeKind kind) {
    float w = std::ceil(MeasureText(text, Tok::Caption, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 2 * Tok::S2, h = Tok::BadgeH;
    D2D1_RECT_F r{leftCentre.x, leftCentre.y - h / 2, leftCentre.x + w, leftCentre.y + h / 2};
    D2D1_COLOR_F c = kind == BadgeKind::Accent ? theme.accent : kind == BadgeKind::Success ? theme.success : kind == BadgeKind::Caution ? theme.caution
                   : kind == BadgeKind::Critical ? theme.critical : theme.textDim;
    if (kind == BadgeKind::Solid) { FillRound(r, h / 2, theme.accent); Text(text, r, Tok::Caption, theme.textOnAccent, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD); return w; }
    if (kind == BadgeKind::Neutral) FillRound(r, h / 2, theme.control);
    else FillRound(r, h / 2, WithAlpha(c, theme.dark ? 0.16f : 0.12f));
    if (kind == BadgeKind::Neutral || theme.highContrast) StrokeRound(r, h / 2, theme.controlStroke);
    Text(text, r, Tok::Caption, kind == BadgeKind::Neutral ? theme.text : c, 1, kind == BadgeKind::Neutral ? DWRITE_FONT_WEIGHT_NORMAL : DWRITE_FONT_WEIGHT_SEMI_BOLD);
    return w;
}
float Painter::BadgeWidth(const std::wstring& text) { return std::ceil(MeasureText(text, Tok::Caption, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 2 * Tok::S2; }

void Painter::KeyCap(const D2D1_RECT_F& r, const std::wstring& text, bool hover, bool pressed) {
    FillRound(r, Tok::RadiusSm, pressed ? theme.controlPressed : hover ? theme.controlHover : theme.control);
    StrokeRound(r, Tok::RadiusSm, theme.controlStroke);
    Text(text, r, Tok::Caption, theme.text, 1);
}

void Painter::ListRow(const D2D1_RECT_F& r, bool hover, bool selected, bool pressed) {
    if (selected) {
        FillRound(r, Tok::RadiusSm, theme.subtleHover);
        float cy = (r.top + r.bottom) / 2;
        FillRound(D2D1::RectF(r.left, cy - 8, r.left + 3, cy + 8), 1.5f, theme.accent);
    } else if (pressed) FillRound(r, Tok::RadiusSm, theme.subtlePressed);
    else if (hover) FillRound(r, Tok::RadiusSm, theme.subtleHover);
}

void DrawScrollThumb(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, const Theme& th, const D2D1_RECT_F& lane, bool hot, bool horizontal) {
    float t = hot ? 6.f : 2.f, gap = hot ? 3.f : 5.f;   // both states share their centre line
    D2D1_RECT_F r = lane;
    if (horizontal) { r.bottom = lane.bottom - gap; r.top = r.bottom - t; }
    else { r.right = lane.right - gap; r.left = r.right - t; }
    br->SetColor(th.controlStrong);
    rt->FillRoundedRectangle(D2D1::RoundedRect(r, t / 2, t / 2), br);
}
void Painter::ScrollThumb(const D2D1_RECT_F& lane, bool hot, bool horizontal) {
    if (auto* b = Brush(theme.controlStrong)) DrawScrollThumb(rt_, b, theme, lane, hot, horizontal);
}

void Painter::Tooltip(const std::wstring& s, D2D1_POINT_2F a) {
    float w = MeasureText(s, Tok::Caption) + 2 * Tok::S3, h = 28;
    D2D1_RECT_F r{a.x - w / 2, a.y - h - 6, a.x + w / 2, a.y - 6};
    D2D1_SIZE_F sz = rt_->GetSize();
    if (r.left < 2) { r.right += 2 - r.left; r.left = 2; }
    if (r.right > sz.width - 2) { r.left -= r.right - (sz.width - 2); r.right = sz.width - 2; }
    if (r.top < 0) { r.bottom -= r.top; r.top = 0; }
    FillRound(r, Tok::RadiusSm, theme.flyout);
    StrokeRound(r, Tok::RadiusSm, theme.flyoutStroke);
    Text(s, r, Tok::Caption, theme.text, 1);
}

// ---- Row
float Row::GroupWidth(int g) const {
    float w = 0;
    bool first = true;
    for (auto& it : items_) {
        if (it.group != g) continue;
        if (it.sep) { w += Tok::GroupGap; first = true; continue; }
        if (!first) w += Tok::BtnGap;
        w += it.w + (it.primary ? 2 * Tok::PrimaryClear : 0);
        first = false;
    }
    return w;
}

float Row::MinWidth() const {
    float l = GroupWidth(0), c = GroupWidth(1), r = GroupWidth(2);
    float gaps = (l > 0 && (c > 0 || r > 0) ? Tok::GroupGap : 0) + (c > 0 && r > 0 ? Tok::GroupGap : 0);
    return l + c + r + gaps;
}

void Row::Layout() {
    seps_.clear();
    float cy = (area_.top + area_.bottom) / 2;
    auto place = [&](int g, float x) {
        bool first = true;
        for (auto& it : items_) {
            if (it.group != g) continue;
            if (it.sep) {
                float sx = std::round(x + Tok::GroupGap / 2);
                seps_.push_back(D2D1::RectF(sx, cy - Tok::Btn * 0.3f, sx + Tok::SepW, cy + Tok::Btn * 0.3f));
                x += Tok::GroupGap;
                first = true;
                continue;
            }
            if (!first) x += Tok::BtnGap;
            if (it.primary) x += Tok::PrimaryClear;
            it.rc = D2D1::RectF(x, cy - it.h / 2, x + it.w, cy + it.h / 2);
            x += it.w + (it.primary ? Tok::PrimaryClear : 0);
            first = false;
        }
    };
    float lw = GroupWidth(0), cw = GroupWidth(1), rw = GroupWidth(2);
    place(0, area_.left);
    place(2, area_.right - rw);
    // center group: centered in the row, but never closer than GroupGap to a side group
    float cx = (area_.left + area_.right) / 2 - cw / 2;
    float minX = area_.left + lw + (lw > 0 ? Tok::GroupGap : 0);
    float maxX = area_.right - rw - (rw > 0 ? Tok::GroupGap : 0) - cw;
    if (cx < minX) cx = minX;
    if (cx > maxX) cx = std::max(minX, maxX);
    place(1, cx);
}

} // namespace glimpse::ui
