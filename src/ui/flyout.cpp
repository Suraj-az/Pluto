// Pluto - flyout list. See flyout.h.
#include "flyout.h"
#include "ui.h"
#include "ui_tree.h"
#include "core/util.h"
#include <windowsx.h>
#include <algorithm>
#include <memory>

namespace glimpse::ui {
namespace {

using Microsoft::WRL::ComPtr;

constexpr float kPadV = 4, kInset = 4, kSepH = 9, kHeaderH = 26, kMinW = 168, kMaxW = 420;

class Impl {
public:
    IHost* host = nullptr;
    HWND hwnd = nullptr, owner = nullptr;
    std::vector<FlyoutItem> items;
    std::vector<ComPtr<IWICBitmap>> icons;   // per item (null = none)
    std::vector<ComPtr<ID2D1Bitmap>> d2dIcons;
    std::function<void(int)> onPick;
    std::function<void()> onClose;
    float scale = 1, w = kMinW, h = 0;
    int hot = -1;
    POINT cursor{};
    bool keyboardSelection = false;
    HDC memDc = nullptr;
    HBITMAP dib = nullptr;
    void* bits = nullptr;
    ComPtr<ID2D1DCRenderTarget> rt;
    int pxW = 0, pxH = 0;
    bool closing = false;
    // on Desktop Acrylic a popup the size of the list (Windows draws material, corners, border, shadow); the solid
    // fallback is the layered window with our shadow margin (padX each side, padY above, 1.5 * padY below... see Show).
    bool acrylic = false;
    Theme glass{};
    float padX = Tok::S2, padY = Tok::S2 / 2;
    // Intro (DESIGN.md "Motion"): fade in + 8 DIP slide towards where it opens, Tok::DurMenu, timer only while it moves.
    int baseX = 0, baseY = 0, dir = 1;   // final position; dir +1 opens downwards, -1 upwards
    double shownAt = 0;
    bool timer = false;
    float Intro() const { return shownAt > 0 && AnimationsEnabled() ? EaseOut(float((NowMs() - shownAt) / Tok::DurMenu)) : 1.f; }

    ~Impl() {
        for (auto& it : items) if (it.hicon) DestroyIcon(it.hicon);
        d2dIcons.clear();
        rt.Reset();
        if (dib) DeleteObject(dib);
        if (memDc) DeleteDC(memDc);
        if (hwnd) DestroyWindow(hwnd);
    }

    float ItemH(const FlyoutItem& it) const { return it.separator ? kSepH : it.header ? kHeaderH : Tok::RowH; }
    bool Selectable(int i) const { return i >= 0 && i < (int)items.size() && !items[i].separator && !items[i].header && items[i].enabled; }

    int HitRow(D2D1_POINT_2F p) const {
        if (p.x < 0 || p.x >= w) return -1;
        float y = kPadV;
        for (int i = 0; i < (int)items.size(); ++i) {
            float ih = ItemH(items[i]);
            if (p.y >= y && p.y < y + ih) return Selectable(i) ? i : -1;
            y += ih;
        }
        return -1;
    }

    void Measure() {
        Painter p(nullptr, host->GetTheme(), host->DWrite());   // MeasureText only needs DirectWrite
        float tw = 0, hw = 0;
        bool anyIcon = false, anyCheck = false;
        for (auto& it : items) {
            if (it.separator) continue;
            tw = std::max(tw, p.MeasureText(it.text, it.header ? Tok::TextSm : Tok::Text, it.header ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL));
            if (!it.hint.empty()) hw = std::max(hw, p.MeasureText(it.hint, Tok::TextSm));
            anyIcon |= it.icon != 0 || it.hicon != nullptr;
            anyCheck |= it.checked;
        }
        // The check column exists only when some item is checkable; otherwise icons / text start at the header's left edge (S3).
        float lead = (anyCheck ? Tok::S2 + 16 + Tok::S2 : Tok::S3) + (anyIcon ? 16 + Tok::S2 : 0);
        w = std::clamp(kInset * 2 + lead + tw + (hw > 0 ? Tok::S5 + hw : 0) + Tok::S3, kMinW, kMaxW);
        h = kPadV * 2;
        for (auto& it : items) h += ItemH(it);
        iconCol_ = anyIcon;
        checkCol_ = anyCheck;
    }
    bool iconCol_ = false, checkCol_ = false;

    void Render() {
        if (pxW <= 0 || pxH <= 0) return;
        if (!memDc) memDc = CreateCompatibleDC(nullptr);
        if (!dib) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = pxW; bi.bmiHeader.biHeight = -pxH;
            bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
            dib = CreateDIBSection(memDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            SelectObject(memDc, dib);
        }
        if (!rt) {
            auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * scale, 96.f * scale);
            if (FAILED(host->D2DFactory()->CreateDCRenderTarget(&props, &rt))) return;
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            d2dIcons.assign(items.size(), nullptr);
        }
        RECT r{0, 0, pxW, pxH};
        rt->BindDC(memDc, &r);
        rt->BeginDraw();
        rt->Clear(acrylic ? glass.flyout : D2D1::ColorF(0, 0, 0, 0));
        const Theme& th = acrylic ? glass : host->GetTheme();
        Painter p(rt.Get(), th, host->DWrite());
        D2D1_RECT_F panel = D2D1::RectF(padX, padY, padX + w, padY + h);
        if (!acrylic) p.Panel(panel, Tok::Radius, 1.f);
        float y = panel.top + kPadV;
        for (int i = 0; i < (int)items.size(); ++i) {
            const FlyoutItem& it = items[i];
            float ih = ItemH(it);
            if (it.separator) {
                p.FillRound(D2D1::RectF(panel.left + Tok::S3, y + ih / 2, panel.right - Tok::S3, y + ih / 2 + 1), 0, th.divider);
                y += ih;
                continue;
            }
            D2D1_RECT_F row = D2D1::RectF(panel.left + kInset, y, panel.right - kInset, y + ih);
            if (it.header) {
                p.Text(it.text, D2D1::RectF(row.left + Tok::S3, y, row.right, y + ih), Tok::TextSm, th.textDim, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
                y += ih;
                continue;
            }
            if (i == hot) p.FillRound(row, Tok::RadiusSm, th.subtleHover);
            D2D1_COLOR_F fg = it.enabled ? th.text : th.textDisabled;
            float x = row.left + (checkCol_ ? Tok::S2 : Tok::S3);
            if (checkCol_) {
                if (it.checked) p.Glyph(Icon::Check, D2D1::RectF(x, y, x + 16, y + ih), 12.f, th.accent);
                x += 16 + Tok::S2;
            }
            if (iconCol_) {
                if (it.icon) p.Glyph(it.icon, D2D1::RectF(x, y, x + 16, y + ih), Tok::Icon, fg);
                else if (i < (int)icons.size() && icons[i]) {
                    if (!d2dIcons[i]) rt->CreateBitmapFromWicBitmap(icons[i].Get(), nullptr, &d2dIcons[i]);
                    if (d2dIcons[i]) rt->DrawBitmap(d2dIcons[i].Get(), D2D1::RectF(x, y + (ih - 16) / 2, x + 16, y + (ih + 16) / 2));
                }
                x += 16 + Tok::S2;
            }
            float hintW = it.hint.empty() ? 0 : p.MeasureText(it.hint, Tok::TextSm);
            p.Text(it.text, D2D1::RectF(x, y, row.right - Tok::S3 - (hintW > 0 ? hintW + Tok::S3 : 0), y + ih), Tok::Text, fg);
            if (hintW > 0) p.Text(it.hint, D2D1::RectF(row.right - Tok::S3 - hintW, y, row.right - Tok::S3, y + ih), Tok::TextSm, th.textDim, 2);
            y += ih;
        }
        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) { rt.Reset(); d2dIcons.clear(); }
        if (acrylic) PresentPopup(hwnd, memDc, pxW, pxH);
        Place();
        if (IsWindowVisible(hwnd)) DescriptionChanged(hwnd);
    }
    void Describe(std::vector<Node>& out) const {
        float y = padY + kPadV;
        for (int i = 0; i < (int)items.size(); ++i) {
            const FlyoutItem& it = items[i];
            const float ih = ItemH(it);
            if (!it.separator) {
                Node n;
                n.id = i + 1;
                n.role = it.header ? NodeRole::Text : NodeRole::MenuItem;
                n.name = it.text;
                n.help = it.hint;
                n.enabled = it.enabled;
                n.on = it.checked;
                n.focused = i == hot;
                n.rect = {LONG(padX * scale), LONG(y * scale), LONG((padX + w) * scale), LONG((y + ih) * scale)};
                out.push_back(std::move(n));
            }
            y += ih;
        }
    }
    // The finished list at its place in the intro: also called alone for every intro frame (see PlacePopup).
    void Place() {
        const float in = Intro();
        if (acrylic) PlacePopup(hwnd, baseX, baseY, dir, scale, in);
        else {
            POINT src{0, 0};
            SIZE sz{pxW, pxH};
            BLENDFUNCTION bf{AC_SRC_OVER, 0, BYTE(255 * in + 0.5f), AC_SRC_ALPHA};
            POINT dst{baseX, baseY - dir * int((1.f - in) * Tok::S2 * scale + 0.5f)};
            UpdateLayeredWindow(hwnd, nullptr, &dst, &sz, memDc, &src, 0, &bf, ULW_ALPHA);
        }
        if (in < 1.f && !timer) { SetFrameTimer(hwnd, 1); timer = true; }   // intro frames in step with the display
        else if (in >= 1.f && timer) { KillFrameTimer(hwnd, 1); timer = false; }
    }

    D2D1_POINT_2F ToPanel(LPARAM lp) const {
        return D2D1::Point2F(GET_X_LPARAM(lp) / scale - padX, GET_Y_LPARAM(lp) / scale - padY);
    }

    void Pick(int i);
};

std::unique_ptr<Impl> g_fly;

void CloseNow(bool picked) {
    if (!g_fly || g_fly->closing) return;
    g_fly->closing = true;
    auto f = std::move(g_fly);
    if (GetCapture() == f->hwnd) ReleaseCapture();
    ShowWindow(f->hwnd, SW_HIDE);
    auto onClose = f->onClose;
    // destroy after the current message is done (we may be inside the window's own procedure)
    PostMessageW(f->hwnd, WM_CLOSE, 0, 0);
    Impl* raw = f.release();
    SetWindowLongPtrW(raw->hwnd, GWLP_USERDATA, (LONG_PTR)raw);
    if (onClose) onClose();
    (void)picked;
}

void Impl::Pick(int i) {
    if (!Selectable(i)) return;
    int id = items[i].id;
    auto cb = onPick;
    CloseNow(true);
    if (cb) cb(id);
}

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    Impl* dying = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_CLOSE && dying) {   // posted by CloseNow: the Impl is ours now
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        dying->hwnd = nullptr;
        delete dying;
        DestroyWindow(h);
        return 0;
    }
    Impl* f = g_fly && g_fly->hwnd == h ? g_fly.get() : nullptr;
    if (!f) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {   // the Acrylic popup has a surface of its own: draw it again
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        if (f->acrylic) f->Render();
        return 0;
    }
    case WM_MOUSEMOVE: {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));   // we hold the capture: Windows doesn't pick the pointer (see Show)
        // Capture and the entrance animation can deliver mouse moves
        // without any physical motion. Never erase a keyboard choice when
        // the pointer is elsewhere on the desktop.
        POINT pos{};
        GetCursorPos(&pos);
        int r = f->HitRow(f->ToPanel(l));
        if (f->keyboardSelection && (r < 0 || (pos.x == f->cursor.x && pos.y == f->cursor.y))) return 0;
        f->keyboardSelection = false;
        if (r != f->hot) { f->hot = r; f->Render(); }
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        RECT rc;
        GetClientRect(h, &rc);
        if (!PtInRect(&rc, pt)) { CloseNow(false); return 0; }   // click outside (we hold the capture)
        return 0;
    }
    case WM_LBUTTONUP: {
        int r = f->HitRow(f->ToPanel(l));
        if (r >= 0) f->Pick(r);
        return 0;
    }
    case WM_CANCELMODE:
        CloseNow(false);
        return 0;
    case WM_CAPTURECHANGED:
        if ((HWND)l != h) CloseNow(false);
        return 0;
    case WM_TIMER:   // intro frames
        f->Place();
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

} // namespace

void Flyout::Show(IHost& host, HWND owner, const RECT& anchor, std::vector<FlyoutItem> items, std::function<void(int)> onPick,
                  std::function<void()> onClose) {
    CloseAll();
    static ATOM cls = [] {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"PlutoFlyout";
        RegisterClassExW(&wc);
        wc.style = CS_DROPSHADOW;
        wc.lpszClassName = L"PlutoFlyoutAcrylic";
        return RegisterClassExW(&wc);
    }();
    (void)cls;
    auto f = std::make_unique<Impl>();
    f->host = &host;
    f->owner = owner;
    f->items = std::move(items);
    f->onPick = std::move(onPick);
    f->onClose = std::move(onClose);
    f->scale = host.Scale();
    f->icons.resize(f->items.size());
    for (size_t i = 0; i < f->items.size(); ++i) {
        if (!f->items[i].hicon) continue;
        f->items[i].hicon = CopyIcon(f->items[i].hicon);
        // HICON -> straight-alpha BGRA; D2D wants premultiplied, so convert once here.
        ComPtr<IWICBitmap> raw;
        ComPtr<IWICFormatConverter> cv;
        if (SUCCEEDED(host.WIC()->CreateBitmapFromHICON(f->items[i].hicon, &raw)) && SUCCEEDED(host.WIC()->CreateFormatConverter(&cv)) &&
            SUCCEEDED(cv->Initialize(raw.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
            host.WIC()->CreateBitmapFromSource(cv.Get(), WICBitmapCacheOnLoad, &f->icons[i]);
    }
    for (size_t i = 0; i < f->items.size(); ++i) if (f->items[i].checked && f->Selectable(int(i))) { f->hot = int(i); break; }
    f->keyboardSelection = f->hot >= 0;
    GetCursorPos(&f->cursor);
    f->Measure();
    f->glass = MakeTheme(host.GetTheme().dark, host.DWrite(), WindowRole::Transient);
    f->acrylic = f->glass.backdrop == kAcrylic && !host.GetTheme().highContrast;
    float sh = f->acrylic ? 0.f : Tok::S2;
    if (f->acrylic) f->padX = f->padY = 0;
    f->pxW = int((f->w + 2 * sh) * f->scale + 0.5f);
    f->pxH = int((f->h + 1.5f * sh) * f->scale + 0.5f);
    // below the button, or above it when the work area has no room; aligned to the button's left edge
    HMONITOR mon = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(mon, &mi);
    int gap = int(Tok::S1 * f->scale);
    int x = anchor.left - int(sh * f->scale);
    // Buttons near the owner's right edge (title bar "Open"): right-align so the list stays over our window.
    RECT ow{};
    if (owner && GetWindowRect(owner, &ow) && x + f->pxW > ow.right) x = anchor.right + int(sh * f->scale) - f->pxW;
    int y = anchor.bottom + gap - int(sh / 2 * f->scale);
    // Control bars sit at the bottom of the preview: their lists open upwards, over the picture instead of over the bar.
    int up = anchor.top - gap - f->pxH + int(sh * f->scale);
    if (owner && GetWindowRect(owner, &ow) && anchor.top > (ow.top + ow.bottom) / 2 && up >= mi.rcWork.top) y = up;
    if (y + f->pxH > mi.rcWork.bottom) y = anchor.top - gap - f->pxH + int(sh * f->scale);
    x = std::clamp(x, (int)mi.rcWork.left, std::max((int)mi.rcWork.left, (int)mi.rcWork.right - f->pxW));
    y = std::clamp(y, (int)mi.rcWork.top, std::max((int)mi.rcWork.top, (int)mi.rcWork.bottom - f->pxH));
    if (f->acrylic) {
        f->hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"PlutoFlyoutAcrylic", L"", WS_POPUP,
                                  x, y, f->pxW, f->pxH, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (f->hwnd && !ApplyTransientLook(f->hwnd, f->glass.dark)) { DestroyWindow(f->hwnd); f->hwnd = nullptr; }
        if (!f->hwnd) {   // DWM said no: the solid layered list (with its shadow margin) at the same place
            f->acrylic = false;
            f->padX = Tok::S2; f->padY = Tok::S2 / 2;
            x -= int(Tok::S2 * f->scale);
            f->pxW = int((f->w + 2 * Tok::S2) * f->scale + 0.5f);
            f->pxH = int((f->h + 1.5f * Tok::S2) * f->scale + 0.5f);
        }
    }
    if (!f->hwnd)
        f->hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"PlutoFlyout", L"", WS_POPUP,
                                  x, y, f->pxW, f->pxH, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!f->hwnd) return;
    Impl* raw = f.get();
    DescribeWindow(f->hwnd, {L"Choices", TreeKind::Menu, [raw](std::vector<Node>& out) { raw->Describe(out); },
                             [raw](int id, NodeAct act, double, const std::wstring&) {
                                 if (g_fly.get() != raw || !raw->Selectable(id - 1)) return;
                                 if (act == NodeAct::Press) raw->Pick(id - 1);
                                 else { raw->hot = id - 1; raw->Render(); }
                             }});
    f->baseX = x; f->baseY = y;
    f->dir = y < anchor.top ? -1 : 1;
    // Shown invisible, then drawn, then the clock starts: the first visible frame is already the finished list.
    f->shownAt = NowMs() + 1000;
    g_fly = std::move(f);
    if (g_fly->acrylic) PlacePopup(g_fly->hwnd, x, y, g_fly->dir, g_fly->scale, 0);
    else g_fly->Render();
    ShowWindow(g_fly->hwnd, SW_SHOWNOACTIVATE);
    if (g_fly->acrylic) g_fly->Render();
    g_fly->shownAt = NowMs();
    DescriptionChanged(g_fly->hwnd);
    SetCapture(g_fly->hwnd);
    // With the capture held Windows no longer updates the pointer, so a resize arrow from a window edge would stay.
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
}

bool Flyout::IsOpen() { return g_fly != nullptr; }

bool Flyout::RouteKey(UINT vk) {
    if (!g_fly) return false;
    Impl& f = *g_fly;
    int n = (int)f.items.size();
    auto step = [&](int from, int dir) {
        for (int k = 0, i = from; k < n; ++k) {
            i = (i + dir + n) % n;
            if (f.Selectable(i)) return i;
        }
        return from;
    };
    if (vk == VK_UP || vk == VK_DOWN || vk == VK_HOME || vk == VK_END) {
        f.keyboardSelection = true;
        GetCursorPos(&f.cursor);
    }
    switch (vk) {
    case VK_ESCAPE: CloseNow(false); return true;
    case VK_UP: f.hot = step(f.hot < 0 ? 0 : f.hot, -1); f.Render(); return true;
    case VK_DOWN: f.hot = step(f.hot < 0 ? n - 1 : f.hot, 1); f.Render(); return true;
    case VK_HOME: f.hot = step(n - 1, 1); f.Render(); return true;
    case VK_END: f.hot = step(0, -1); f.Render(); return true;
    case VK_RETURN: case VK_SPACE: if (f.hot >= 0) f.Pick(f.hot); return true;
    }
    return true;   // while open, the flyout owns the keyboard
}

void Flyout::CloseAll() { CloseNow(false); }

void Flyout::Composite(HDC dst, POINT dstOriginScreen) {
    if (!g_fly || !g_fly->memDc || !IsWindowVisible(g_fly->hwnd)) return;
    RECT wr;
    GetWindowRect(g_fly->hwnd, &wr);
    if (g_fly->acrylic) {   // captures can't see the material: a solid stand-in under the rows
        const D2D1_COLOR_F& c = g_fly->host->GetTheme().flyout;
        HBRUSH b = CreateSolidBrush(RGB(int(c.r * 255), int(c.g * 255), int(c.b * 255)));
        RECT r{wr.left - dstOriginScreen.x, wr.top - dstOriginScreen.y, wr.right - dstOriginScreen.x, wr.bottom - dstOriginScreen.y};
        FillRect(dst, &r, b);
        DeleteObject(b);
    }
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    AlphaBlend(dst, wr.left - dstOriginScreen.x, wr.top - dstOriginScreen.y, g_fly->pxW, g_fly->pxH, g_fly->memDc, 0, 0,
               g_fly->pxW, g_fly->pxH, bf);
}

bool Flyout::PickForTest(const std::wstring& text) {
    if (!g_fly) return false;
    for (int i = 0; i < (int)g_fly->items.size(); ++i)
        if (g_fly->Selectable(i) && _wcsicmp(g_fly->items[i].text.c_str(), text.c_str()) == 0) { g_fly->Pick(i); return true; }
    return false;
}

} // namespace glimpse::ui
