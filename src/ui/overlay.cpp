#include "overlay.h"
#include "flyout.h"
#include "ui_accessible.h"
#include "ui.h"
#include "ui_tree.h"
#include "core/util.h"
#include <windowsx.h>
#include <uiautomation.h>
#include <algorithm>

#pragma comment(lib, "msimg32.lib")

namespace glimpse::ui {

namespace {
constexpr double kIdleHideMs = 2500;
constexpr double kFadeMs = 160;
const wchar_t* kClass = L"PlutoOverlay";
} // namespace

Overlay::Overlay(IHost& host, HWND owner, bool cpuDib) : host_(host), cpuDib_(cpuDib) {
    static ATOM atom = [] {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = &Overlay::Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        wc.style = CS_DBLCLKS;
        return RegisterClassExW(&wc);
    }();
    (void)atom;
    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"Preview controls", WS_POPUP, 0, 0, 1, 1, owner,
                            nullptr, GetModuleHandleW(nullptr), this);
    scale_ = host.Scale();
}

Overlay::~Overlay() {
    *alive_ = false;
    rt_.Reset();
    if (hwnd_ && IsChild(hwnd_, GetFocus())) SetFocus(host_.Window());   // the bar goes, the keyboard stays with the preview
    if (hwnd_) DestroyWindow(hwnd_);
    if (dib_) DeleteObject(dib_);
    if (memDc_) DeleteDC(memDc_);
}

void Overlay::Place(Anchor a, float width, float height, float margin, float maxWidth) {
    anchor_ = a; w_ = width; h_ = height; margin_ = margin; maxW_ = maxWidth;
    Reposition(content_, scale_);
}

void Overlay::Keep(bool keep) {
    keep_ = keep;
    if (keep) Poke();
}

void Overlay::Invalidate() { dirty_ = true; }

void Overlay::Reposition(const RECT& c, float scale) {
    content_ = c;
    scale_ = scale;
    int cw = c.right - c.left, ch = c.bottom - c.top;
    if (cw <= 0 || ch <= 0) return;
    float s = scale_;
    int m = int(margin_ * s + .5f);
    int w = w_ > 0 ? int(w_ * s + .5f) : cw - 2 * m;
    if (w_ <= 0 && maxW_ > 0) w = std::min(w, int(maxW_ * s + .5f));
    int h = int(h_ * s + .5f);
    w = std::clamp(w, 1, std::max(1, cw - 2 * m));
    h = std::clamp(h, 1, std::max(1, ch));
    int x = c.left, y = c.top;
    switch (anchor_) {
    case Anchor::BottomCenter: x = c.left + (cw - w) / 2; y = c.bottom - m - h; break;
    case Anchor::BottomLeft:   x = c.left + std::min(m, int(12 * s)); y = c.bottom - m - h; break;
    case Anchor::BottomRight:  x = c.right - m - w;       y = c.bottom - m - h; break;
    case Anchor::TopCenter:    x = c.left + (cw - w) / 2; y = c.top + m; break;
    case Anchor::TopLeft:      x = c.left + m;            y = c.top + m; break;
    case Anchor::TopRight:     x = c.right - m - w;       y = c.top + m; break;
    case Anchor::Center:       x = c.left + (cw - w) / 2; y = c.top + (ch - h) / 2; break;
    }
    bool resized = w != pxW_ || h != pxH_;
    posX_ = x; posY_ = y;
    if (resized) {
        pxW_ = w; pxH_ = h;
        rt_.Reset();
        if (dib_) { DeleteObject(dib_); dib_ = nullptr; }
        dirty_ = true;
    }
    if (shown_) {
        if (resized || dirty_) Render();
        else SetWindowPos(hwnd_, nullptr, posX_, posY_, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void Overlay::Poke() {
    lastPoke_ = NowMs();
    if (!shown_) SetShown(true);
}

void Overlay::SetShown(bool show) {
    if (show == (alphaTo_ > 0.5f) && (show == shown_)) return;
    alphaFrom_ = alpha_;
    alphaTo_ = show ? 1.f : 0.f;
    fadeT0_ = NowMs();
    if (show && !shown_) {
        shown_ = true;
        dirty_ = true;
        Render();
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    }
}

void Overlay::HideNow() {
    HWND capture = GetCapture();
    if (capture && (capture == hwnd_ || IsChild(hwnd_, capture))) ReleaseCapture();
    alpha_ = alphaFrom_ = alphaTo_ = 0;
    shown_ = false;
    hovered_ = false;
    tracking_ = false;
    ShowWindow(hwnd_, SW_HIDE);
}

namespace { constexpr int kFirstControl = 100; }   // ids below belong to onAccess / onControl
void Overlay::SyncControls() {
    if (!onControls) return;
    std::vector<Control> now;
    onControls(now);
    while (controls_.size() < now.size()) {
        const auto& c = now[controls_.size()];
        controls_.push_back(CreateAccessibleButton(hwnd_, c.name.c_str(), kFirstControl + (int)controls_.size(), c.toggle ? AccessibleRole::Toggle : AccessibleRole::Button));
        controlAt_.push_back({});
    }
    for (size_t i = 0; i < controls_.size(); ++i) {
        HWND h = controls_[i];
        if (!h) continue;
        RECT r{};
        if (i < now.size() && now[i].button) {
            const auto& c = now[i];
            const D2D1_RECT_F& b = c.button->rect;
            if (b.right > b.left && b.bottom > b.top)
                r = {LONG(b.left * scale_), LONG(b.top * scale_), LONG(b.right * scale_), LONG(b.bottom * scale_)};
            SetAccessibleName(h, c.name);
            SetAccessibleValue(h, c.toggle && c.button->toggled ? 1 : 0);
            if ((IsWindowEnabled(h) != FALSE) != c.button->enabled) {
                if (!c.button->enabled && GetFocus() == h) SetFocus(host_.Window());
                EnableWindow(h, c.button->enabled);
            }
        }
        if (EqualRect(&r, &controlAt_[i])) continue;
        controlAt_[i] = r;
        if (IsRectEmpty(&r)) {
            if (GetFocus() == h) SetFocus(host_.Window());
            ShowWindow(h, SW_HIDE);
        } else SetWindowPos(h, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
    }
}

void Overlay::Press(int index) {
    if (index < 0 || index >= (int)controlAt_.size() || IsRectEmpty(&controlAt_[index]) || !onControls) return;
    std::vector<Control> now;
    onControls(now);
    if (index < (int)now.size() && now[index].types) SetFocus(host_.Window());
    const RECT r = controlAt_[index];
    const D2D1_POINT_2F at{(r.left + r.right) / 2 / scale_, (r.top + r.bottom) / 2 / scale_};
    bool handled = false;
    for (UINT m : {UINT(WM_MOUSEMOVE), UINT(WM_LBUTTONDOWN), UINT(WM_LBUTTONUP)}) if (!Mouse(m, at, m == WM_LBUTTONDOWN ? MK_LBUTTON : 0, handled)) return;
    if (!Mouse(WM_MOUSELEAVE, {-1e6f, -1e6f}, 0, handled)) return;
    Poke();
    Invalidate();
}

bool Overlay::Mouse(UINT msg, D2D1_POINT_2F at, WPARAM w, bool& handled) {
    const auto alive = alive_;
    const auto run = onMouse;   // the function must outlive its own call
    if (run) { try { handled = run(msg, at, w); } catch (...) {} }
    if (!*alive) return false;
    dirty_ = true;
    return true;
}

bool Overlay::FocusControls() {
    if (!onAccess && !onControls) return false;
    if (onAccess) onAccess();
    Poke();
    Render();
    SyncControls();
    HWND child = GetNextDlgTabItem(hwnd_, nullptr, FALSE);
    if (!child || child == hwnd_ || !IsWindowEnabled(child)) return false;
    SetFocus(child);
    return GetFocus() == child;
}

bool Overlay::Tick() {
    if (!shown_) return false;
    double now = NowMs();
    if (HWND f = GetFocus(); f != focus_) {
        if (IsChild(hwnd_, f) || IsChild(hwnd_, focus_)) dirty_ = true;
        focus_ = f;
    }
    if (autoHide_ && !keep_ && !hovered_ && !IsChild(hwnd_, GetFocus()) && alphaTo_ > 0.5f && now - lastPoke_ > kIdleHideMs) {
        alphaFrom_ = alpha_; alphaTo_ = 0; fadeT0_ = now;
    }
    // fade
    float t = float(std::min(1.0, (now - fadeT0_) / kFadeMs));
    float e = 1 - (1 - t) * (1 - t);
    float a = alphaFrom_ + (alphaTo_ - alphaFrom_) * e;
    bool alphaChanged = a != alpha_;
    alpha_ = a;
    if (dirty_ || animating_) Render();
    else if (alphaChanged) PushAlpha();
    if (alphaTo_ == 0 && t >= 1) {
        HideNow();
        return false;
    }
    return true;
}

bool Overlay::Moving() const { return shown_ && (NowMs() - fadeT0_ < kFadeMs || animating_ || dirty_); }

void Overlay::Render() {
    if (pxW_ <= 0 || pxH_ <= 0) return;
    if (!memDc_) memDc_ = CreateCompatibleDC(nullptr);
    if (!dib_) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = pxW_; bi.bmiHeader.biHeight = -pxH_;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dib_ = CreateDIBSection(memDc_, &bi, DIB_RGB_COLORS, &bits_, nullptr, 0);
        SelectObject(memDc_, dib_);
    }
    if (!rt_) {
        auto props = D2D1::RenderTargetProperties(cpuDib_ ? D2D1_RENDER_TARGET_TYPE_SOFTWARE : D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                  D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                                  96.f * scale_, 96.f * scale_);
        if (FAILED(host_.D2DFactory()->CreateDCRenderTarget(&props, &rt_))) return;
        rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);   // ClearType needs an opaque target
    }
    RECT r{0, 0, pxW_, pxH_};
    rt_->BindDC(memDc_, &r);
    rt_->BeginDraw();
    rt_->Clear(D2D1::ColorF(0, 0, 0, 0));
    bool anim = false;
    if (onRender) {
        try { anim = onRender(rt_.Get(), D2D1::SizeF(pxW_ / scale_, pxH_ / scale_)); } catch (...) {}
        const HWND f = controls_.empty() ? nullptr : GetFocus();
        for (size_t i = 0; f && i < controls_.size(); ++i)
            if (controls_[i] == f && !IsRectEmpty(&controlAt_[i])) {
                const RECT& c = controlAt_[i];
                Painter(rt_.Get(), host_.GetTheme(), host_.DWrite()).FocusRing({c.left / scale_, c.top / scale_, c.right / scale_, c.bottom / scale_}, Tok::RadiusSm);
            }
    }
    if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) rt_.Reset();
    animating_ = anim;
    dirty_ = false;
    PushAlpha();
    if (!controls_.empty()) SyncControls();
}

void Overlay::PushAlpha() {
    if (!memDc_ || !dib_) return;
    POINT dst{posX_, posY_}, src{0, 0};
    SIZE sz{pxW_, pxH_};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, BYTE(std::clamp(alpha_, 0.f, 1.f) * 255 + .5f), AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, nullptr, &dst, &sz, memDc_, &src, 0, &bf, ULW_ALPHA);
}

void Overlay::Composite(HDC dst, POINT origin) {
    if (!shown_ || !memDc_ || !dib_ || alpha_ <= 0) return;
    BLENDFUNCTION bf{AC_SRC_OVER, 0, BYTE(std::clamp(alpha_, 0.f, 1.f) * 255 + .5f), AC_SRC_ALPHA};
    AlphaBlend(dst, posX_ - origin.x, posY_ - origin.y, pxW_, pxH_, memDc_, 0, 0, pxW_, pxH_, bf);
}

LRESULT CALLBACK Overlay::Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        reinterpret_cast<Overlay*>(cs->lpCreateParams)->hwnd_ = h;
    }
    auto* self = reinterpret_cast<Overlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    return self ? self->OnMsg(m, w, l) : DefWindowProcW(h, m, w, l);
}

LRESULT Overlay::OnMsg(UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_GETOBJECT:
        if (static_cast<LONG>(l) < 0) {
            if (static_cast<LONG>(l) == UiaRootObjectId) ScreenReaderAsked();
            if (onAccess) onAccess();
            SyncControls();
        }
        break;
    case WM_COMMAND:
        if (LOWORD(w) >= kFirstControl && l && GetParent(reinterpret_cast<HWND>(l)) == hwnd_) {
            if (Flyout::IsOpen()) { Flyout::RouteKey(VK_RETURN); return 0; }   // Enter or Space picks in the list, the focus stays here
            Press(LOWORD(w) - kFirstControl);   // may close this bar
            return 0;
        }
        if (onControl && l && GetParent(reinterpret_cast<HWND>(l)) == hwnd_) {
            onControl(LOWORD(w), HIWORD(w));
            Poke();
            Invalidate();
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (Flyout::RouteKey(static_cast<UINT>(w))) return 0;
        if (w == VK_ESCAPE) { SetFocus(host_.Window()); Invalidate(); return 0; }
        if (w == VK_LEFT || w == VK_RIGHT || (w == VK_TAB && GetKeyState(VK_CONTROL) >= 0)) {
            HWND next = GetNextDlgTabItem(hwnd_, GetFocus(), w == VK_LEFT || (w == VK_TAB && GetKeyState(VK_SHIFT) < 0));
            if (next) SetFocus(next);
            Invalidate();
            return 0;
        }
        if (host_.HostKey(static_cast<UINT>(w))) return 0;
        break;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_MOUSEMOVE:
        if (!tracking_) {
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&t);
            tracking_ = true;
        }
        hovered_ = true;
        Poke();
        [[fallthrough]];
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_MOUSELEAVE: {
        if (m == WM_MOUSELEAVE) { hovered_ = false; tracking_ = false; lastPoke_ = NowMs(); }
        if (m == WM_LBUTTONDOWN) {
            // Pointer use ends toolbar keyboard focus. Keep explicit keyboard
            // navigation (F6, text boxes and drop-downs) local to the controls.
            if (GetActiveWindow() == host_.Window()) SetFocus(host_.Window());
            SetCapture(hwnd_);
        }
        if (m == WM_LBUTTONUP && GetCapture() == hwnd_) ReleaseCapture();
        D2D1_POINT_2F p = D2D1::Point2F(GET_X_LPARAM(l) / scale_, GET_Y_LPARAM(l) / scale_);
        bool handled = false;
        if (!Mouse(m, p, w, handled)) return 0;
        if (m == WM_RBUTTONUP && !handled) {
            // Let the preview window show its context menu.
            POINT sp{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ClientToScreen(hwnd_, &sp);
            PostMessageW(host_.Window(), WM_CONTEXTMENU, (WPARAM)host_.Window(), MAKELPARAM(sp.x, sp.y));
        }
        return 0;
    }
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
        POINT sp{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(hwnd_, &sp);
        bool handled = false;
        if (!Mouse(m, D2D1::Point2F(sp.x / scale_, sp.y / scale_), w, handled)) return 0;
        Poke();
        return 0;
    }
    case WM_SETCURSOR:
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        return TRUE;
    case WM_NCHITTEST:
        return HTCLIENT;
    }
    return DefWindowProcW(hwnd_, m, w, l);
}

} // namespace glimpse::ui
