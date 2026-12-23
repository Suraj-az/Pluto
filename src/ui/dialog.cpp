// Pluto - shared dialog. See dialog.h.
#include "dialog.h"
#include "ui.h"
#include "ui_tree.h"
#include "core/config.h"
#include "core/util.h"
#include <dwmapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace glimpse::ui {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT_PTR kTimerAnim = 1;
constexpr float kMinW = 440, kMaxW = 600, kPad = Tok::S5, kBtnMin = 96;
const wchar_t* kClass = L"PlutoDialog";
const wchar_t* kScrimClass = L"PlutoDialogScrim";

float WrapHeight(IDWriteFactory* dw, const wchar_t* font, float size, DWRITE_FONT_WEIGHT w, const std::wstring& s, float width) {
    ComPtr<IDWriteTextFormat> f;
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(dw->CreateTextFormat(font, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f))) return size * 1.5f;
    if (FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f.Get(), width, 10000.f, &l))) return size * 1.5f;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return std::ceil(m.height) + 2;
}

// Keep the distinguishing ends of a long name (including its extension) in one row.
// Measure only during layout, and never cut through a UTF-16 surrogate pair.
std::wstring FitName(Painter& p, const std::wstring& name, float width) {
    if (p.MeasureText(name, Tok::Body) <= width) return name;
    auto shorten = [&](size_t n) {
        size_t left = n / 2, right = name.size() - (n - left);
        if (left && IS_HIGH_SURROGATE(name[left - 1])) --left;
        if (right < name.size() && IS_LOW_SURROGATE(name[right])) ++right;
        return name.substr(0, left) + L"…" + name.substr(right);
    };
    size_t lo = 0, hi = name.size();
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (p.MeasureText(shorten(mid), Tok::Body) <= width) lo = mid;
        else hi = mid;
    }
    return shorten(lo);
}

struct Dlg {
    DialogOptions* o = nullptr;
    HWND hwnd = nullptr, scrim = nullptr;
    float scale = 1;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dw;
    Theme th{};
    // layout (DIPs)
    float W = kMinW, H = 0;
    D2D1_RECT_F titleR{}, bodyR{}, iconR{}, fileR{}, footerR{};
    std::wstring fileLabel;
    std::vector<Button> btn;
    std::vector<std::wstring> label;   // without '&'
    std::vector<int> mnPos;            // index of the access key in label, -1 none
    Checkbox chk;
    float chkTextW = 0;
    int focus = 0;                     // 0..n-1 buttons, n = check box
    bool showFocus = false, alt = false, tracking = false, animTimer = false;
    bool glass = false;                // the DWM backdrop is on: premultiplied target, see-through page
    bool thick = false;                // created with WS_THICKFRAME (backdrops need a frame); it stays all client area
    double shownAt = 0;                // intro: fade in + scale 0.98 -> 1 (DESIGN.md "Motion")
    int result = -2;
    // back buffer
    HDC dc = nullptr;
    HBITMAP dib = nullptr;
    void* bits = nullptr;
    int pxW = 0, pxH = 0;

    ~Dlg() {
        if (dc) DeleteDC(dc);   // release the selected bitmap before deleting it
        if (dib) DeleteObject(dib);
    }
    int N() const { return (int)btn.size(); }
    int Columns() const { return !o->fileName.empty() && N() == 4 ? 2 : N(); }
    bool HasCheck() const { return !o->check.empty(); }
    int Focusable() const { return N() + (HasCheck() ? 1 : 0); }

    bool Init(bool dark) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.ReleaseAndGetAddressOf()))) return false;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.ReleaseAndGetAddressOf())))) return false;
        th = MakeTheme(dark, dw.Get(), WindowRole::Dialog);   // dialogs are solid (clarity, predictable contrast)
        // labels and access keys
        size_t n = o->buttons.size();
        label.resize(n);
        mnPos.assign(n, -1);
        bool any = false;
        for (size_t i = 0; i < n; ++i) {
            const std::wstring& s = o->buttons[i];
            for (size_t k = 0; k < s.size(); ++k) {
                if (s[k] == L'&' && k + 1 < s.size() && s[k + 1] != L'&') { if (mnPos[i] < 0) mnPos[i] = (int)label[i].size(); any = true; continue; }
                label[i] += s[k];
            }
        }
        if (!any) {   // first free letter of each label
            std::wstring used;
            for (size_t i = 0; i < n; ++i)
                for (size_t k = 0; k < label[i].size(); ++k) {
                    wchar_t c = (wchar_t)towupper(label[i][k]);
                    if (iswalpha(c) && used.find(c) == std::wstring::npos) { used += c; mnPos[i] = (int)k; break; }
                }
        }
        btn.assign(n, Button{});
        o->primary = std::clamp(o->primary, 0, std::max(0, (int)n - 1));
        focus = o->primary;
        chk.checked = o->checked;
        return n > 0;
    }

    void Layout() {
        Painter p(nullptr, th, dw.Get());
        float bw = 0;
        std::vector<float> w(btn.size());
        for (size_t i = 0; i < btn.size(); ++i) { w[i] = std::max(kBtnMin, std::ceil(p.MeasureText(label[i], Tok::Body)) + 2 * Tok::S5); bw += w[i] + (i ? Tok::S2 : 0); }
        const bool file = !o->fileName.empty();
        const int columns = Columns();
        const int rows = (N() + columns - 1) / columns;
        if (file) {
            float widest = kBtnMin;
            for (const auto& text : label) widest = std::max(widest, p.TextButtonWidth(text));
            bw = columns * widest + (columns - 1) * Tok::S2;
        }
        W = std::clamp(bw + 2 * kPad, kMinW, kMaxW);
        float cw = W - 2 * kPad;
        float iconW = o->icon == DialogIcon::None ? 0.f : 20.f + Tok::S3;
        float y = kPad;
        float th_ = std::max(28.f, WrapHeight(dw.Get(), th.displayFont ? th.displayFont : th.uiFont, Tok::Subtitle, DWRITE_FONT_WEIGHT_SEMI_BOLD, o->title, cw - iconW));
        iconR = {kPad, y + 4, kPad + 20, y + 24};
        titleR = {kPad + iconW, y, W - kPad, y + th_};
        y += th_;
        if (!o->body.empty()) {
            y += Tok::S3;
            float bh = WrapHeight(dw.Get(), th.uiFont, Tok::Body, DWRITE_FONT_WEIGHT_NORMAL, o->body, cw);
            bodyR = {kPad, y, W - kPad, y + bh};
            y += bh;
        }
        if (file) {
            y += Tok::S4;
            fileR = {kPad, y, W - kPad, y + Tok::Ctl + Tok::S2};
            fileLabel = FitName(p, o->fileName, cw - 2 * Tok::S3 - Tok::Icon - Tok::S2 - 2);
            y = fileR.bottom;
        }
        if (HasCheck()) {
            y += Tok::S4;
            chkTextW = std::ceil(p.MeasureText(o->check, Tok::Body));
            chk.rect = {kPad, y, kPad + Tok::CheckBox + Tok::S2 + chkTextW + Tok::S2, y + Tok::Ctl};
            y += Tok::Ctl;
        }
        y += kPad;
        footerR = {0, y, W, y + rows * Tok::Ctl + (rows - 1) * Tok::S2 + 2 * Tok::S4};
        H = footerR.bottom;
        if (file) {
            const float width = (cw - (columns - 1) * Tok::S2) / columns;
            for (int i = 0; i < N(); ++i) {
                float x = kPad + (i % columns) * (width + Tok::S2);
                float top = y + Tok::S4 + (i / columns) * (Tok::Ctl + Tok::S2);
                btn[i].rect = {x, top, x + width, top + Tok::Ctl};
            }
            return;
        }
        float x = W - kPad, by = footerR.top + Tok::S4;
        for (int i = N() - 1; i >= 0; --i) { btn[i].rect = {x - w[i], by, x, by + Tok::Ctl}; x -= w[i] + Tok::S2; }
    }

    float Intro() const {   // 0..1 while the dialog appears, 1 afterwards
        if (shownAt <= 0 || !AnimationsEnabled()) return 1.f;
        return std::min(1.f, float((NowMs() - shownAt) / Tok::DurMax));
    }
    void Paint(ID2D1RenderTarget* rt, bool offscreen = false) {
        Painter p(rt, th, dw.Get());
        bool see = glass && !offscreen;
        // Glass: the page is the backdrop with the layer veil; solid: the layer colour. Footer band one step darker.
        rt->Clear(see ? th.page : th.bg);
        p.FillRound({0, 0, W, footerR.top}, 0, th.layer);
        p.FillRound(footerR, 0, see ? WithAlpha(th.bg, 0.35f) : th.bg);
        p.FillRound({0, footerR.top, W, footerR.top + 1}, 0, th.divider);
        // Intro: the content fades in and grows from 98 % (the surface itself appears at once; DWM animates the window).
        float in = EaseOut(Intro());
        ComPtr<ID2D1Layer> fade;
        if (in < 1.f) {
            float s = 0.98f + 0.02f * in;
            rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s, D2D1::Point2F(W / 2, H / 2)));
            if (SUCCEEDED(rt->CreateLayer(nullptr, &fade)))
                rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), in), fade.Get());
        }
        // icon + title + body
        if (o->icon != DialogIcon::None) {
            wchar_t g = o->icon == DialogIcon::Error ? Icon::StatusCritical : o->icon == DialogIcon::Warning ? Icon::StatusCaution : Icon::StatusInfo;
            D2D1_COLOR_F c = o->icon == DialogIcon::Error ? th.critical : o->icon == DialogIcon::Warning ? th.caution : th.accent;
            p.Glyph(g, iconR, Tok::IconLg, c);
        }
        p.Text(o->title, titleR, Tok::Subtitle, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
        if (!o->body.empty()) p.Text(o->body, bodyR, Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_NORMAL, true);
        if (!fileLabel.empty()) {
            p.Card(fileR, Tok::RadiusSm);
            float x = fileR.left + Tok::S3;
            p.Glyph(Icon::Document, {x, fileR.top, x + Tok::Icon, fileR.bottom}, Tok::Icon, th.text);
            p.Text(fileLabel, {x + Tok::Icon + Tok::S2, fileR.top, fileR.right - Tok::S3, fileR.bottom}, Tok::Body, th.text);
        }
        if (HasCheck()) {
            chk.focused = showFocus && focus == N();
            p.Checkbox(chk);
            float tx = chk.rect.left + Tok::CheckBox + Tok::S2;
            p.Text(o->check, {tx, chk.rect.top, tx + chkTextW + Tok::S2, chk.rect.bottom}, Tok::Body, th.text);
        }
        for (int i = 0; i < N(); ++i) {
            btn[i].focused = showFocus && focus == i;
            p.TextButton(btn[i], label[i], i == o->primary ? BtnKind::Primary : BtnKind::Secondary);
            if (alt && mnPos[i] >= 0) {   // access key underline while Alt is held
                float tw = p.MeasureText(label[i], Tok::Body);
                float x0 = (btn[i].rect.left + btn[i].rect.right - tw) / 2 + p.MeasureText(label[i].substr(0, mnPos[i]), Tok::Body);
                float cw = p.MeasureText(label[i].substr(mnPos[i], 1), Tok::Body);
                float uy = (btn[i].rect.top + btn[i].rect.bottom) / 2 + 9;
                p.FillRound({x0, uy, x0 + cw, uy + 1}, 0, i == o->primary ? th.textOnAccent : th.text);
            }
        }
        if (fade) rt->PopLayer();
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        // window outline (the DWM adds its own on Windows 11; this keeps older systems and high contrast tidy)
        if (!see) p.StrokeRound({0.5f, 0.5f, W - 0.5f, H - 0.5f}, 0, th.flyoutStroke);
    }

    void EnsureBuffer() {
        if (dib) return;
        if (!dc) dc = CreateCompatibleDC(nullptr);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = pxW;
        bi.bmiHeader.biHeight = -pxH;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (dib) SelectObject(dc, dib);
    }
    void SetScale(float s) {
        scale = s;
        pxW = int(std::ceil(W * s));
        pxH = int(std::ceil(H * s));
        if (dib) { DeleteObject(dib); dib = nullptr; }
    }
    bool Render(bool offscreen = false) {
        EnsureBuffer();
        if (!dib) return false;
        // Premultiplied while the backdrop is on: BitBlt hands the alpha to DWM (the frame covers the whole window).
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, glass && !offscreen ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
            96.f * scale, 96.f * scale);
        ComPtr<ID2D1DCRenderTarget> rt;
        if (FAILED(d2d->CreateDCRenderTarget(&props, &rt))) return false;
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        RECT rc{0, 0, pxW, pxH};
        rt->BindDC(dc, &rc);
        rt->BeginDraw();
        Paint(rt.Get(), offscreen);
        return SUCCEEDED(rt->EndDraw());
    }
    bool SavePng(const std::wstring& path) {
        if (!Render(true)) return false;
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        bool ok = false;
        {
            ComPtr<IWICImagingFactory> wic;
            ComPtr<IWICBitmap> bmp;
            ComPtr<IWICStream> st;
            ComPtr<IWICBitmapEncoder> enc;
            ComPtr<IWICBitmapFrameEncode> fr;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
                SUCCEEDED(wic->CreateBitmapFromMemory(pxW, pxH, GUID_WICPixelFormat32bppBGR, pxW * 4, pxW * pxH * 4, (BYTE*)bits, &bmp)) &&
                SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
                SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
                SUCCEEDED(fr->SetSize(pxW, pxH))) {
                WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGR;
                fr->SetPixelFormat(&pf);
                ok = SUCCEEDED(fr->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
            }
        }
        if (SUCCEEDED(co)) CoUninitialize();
        return ok;
    }

    // ---- interaction
    D2D1_POINT_2F Dip(LPARAM lp) const { return {GET_X_LPARAM(lp) / scale, GET_Y_LPARAM(lp) / scale}; }
    bool OverControl(D2D1_POINT_2F p) const {
        for (auto& b : btn) if (InRect(b.rect, p)) return true;
        return HasCheck() && InRect(chk.rect, p);
    }
    void Finish(int r) {
        if (result != -2) return;
        result = r;
        // A synchronous close (e.g. from another thread) can run *inside* GetMessage.
        // Wake the pump even if no more keyboard, mouse or timer messages follow.
        PostThreadMessageW(GetCurrentThreadId(), WM_NULL, 0, 0);
    }
    void Press(int i) { Finish(i); }
    void CancelIt() { Finish(o->cancel); }
    void Activate() {
        if (focus < N()) Press(focus);
        else if (HasCheck()) { chk.checked = !chk.checked; Invalidate(); }
    }
    void Move(int d) {
        int n = Focusable();
        if (n <= 0) return;
        focus = (focus + d + n) % n;
        showFocus = true;
        Invalidate();
    }
    void Invalidate() { if (hwnd) InvalidateRect(hwnd, nullptr, FALSE); }
    void Tick() {
        bool run = Intro() < 1.f;
        for (auto& b : btn) run |= b.hoverAnim.Running();
        if (run) { Invalidate(); if (!animTimer) { SetFrameTimer(hwnd, kTimerAnim); animTimer = true; } }
        else if (animTimer) { KillFrameTimer(hwnd, kTimerAnim); animTimer = false; Invalidate(); }
    }
    bool Mnemonic(wchar_t ch) {
        ch = (wchar_t)towupper(ch);
        for (int i = 0; i < N(); ++i)
            if (mnPos[i] >= 0 && (wchar_t)towupper(label[i][mnPos[i]]) == ch) { Press(i); return true; }
        return false;
    }
    void Mouse(UINT msg, LPARAM lp) {
        D2D1_POINT_2F p = msg == WM_MOUSELEAVE ? D2D1_POINT_2F{-1e6f, -1e6f} : Dip(lp);
        if (msg == WM_LBUTTONDOWN && OverControl(p)) SetCapture(hwnd);
        int clicked = -1;
        for (int i = 0; i < N(); ++i) if (btn[i].Track(msg, p)) clicked = i;
        bool flipped = HasCheck() && chk.Track(msg, p);
        if (msg == WM_LBUTTONUP && GetCapture() == hwnd) ReleaseCapture();
        if (msg == WM_LBUTTONDOWN) { for (int i = 0; i < N(); ++i) if (btn[i].pressed) { focus = i; showFocus = false; } if (HasCheck() && chk.pressed) { focus = N(); showFocus = false; } }
        Invalidate();
        Tick();
        if (flipped) { /* state already toggled by Track */ }
        if (clicked >= 0) Press(clicked);
    }
    // What a screen reader reads: the question, the file, the check box and the buttons.
    void Describe(std::vector<Node>& out) {
        auto add = [&](int id, NodeRole role, const std::wstring& name, const D2D1_RECT_F& r) -> Node& {
            out.push_back({});
            Node& n = out.back();
            n.id = id; n.role = role; n.name = name; n.rect = NodeRect(r, scale);
            return n;
        };
        add(1, NodeRole::Text, o->title, titleR).heading = 1;
        if (!o->body.empty()) add(2, NodeRole::Text, o->body, bodyR);
        if (!o->fileName.empty()) add(3, NodeRole::Text, o->fileName, fileR);
        if (HasCheck()) {
            Node& n = add(9, NodeRole::Toggle, o->check, chk.rect);
            n.on = chk.checked;
            n.focused = focus == N();
        }
        for (int i = 0; i < N(); ++i) {
            Node& n = add(10 + i, NodeRole::Button, label[i], btn[i].rect);
            n.focused = focus == i;
            if (mnPos[i] >= 0) n.keys = std::wstring(L"Alt+") + (wchar_t)towupper(label[i][mnPos[i]]);
        }
    }
    LRESULT Proc(UINT msg, WPARAM w, LPARAM l);
};

LRESULT CALLBACK DlgProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    Dlg* d = reinterpret_cast<Dlg*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
        d = static_cast<Dlg*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        d->hwnd = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)d);
    }
    if (!d) return DefWindowProcW(h, m, w, l);
    if (m == WM_NCDESTROY) {
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        d->hwnd = nullptr;
        d->CancelIt();
        return DefWindowProcW(h, m, w, l);
    }
    return d->Proc(m, w, l);
}

LRESULT Dlg::Proc(UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC wdc = BeginPaint(hwnd, &ps);
        if (Render()) BitBlt(wdc, 0, 0, pxW, pxH, dc, 0, 0, SRCCOPY);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_NCCALCSIZE:   // glass dialogs carry WS_THICKFRAME (DWM backdrops need a frame): keep it all client area
        if (w && thick) return 0;
        break;
    case WM_NCHITTEST: {   // any spot that is not a control drags the dialog
        LRESULT r = DefWindowProcW(hwnd, msg, w, l);
        if (r != HTCLIENT && !(thick && r >= HTLEFT && r <= HTBORDER)) return r;   // the thick frame never resizes
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(hwnd, &pt);
        return OverControl({pt.x / scale, pt.y / scale}) ? HTCLIENT : HTCAPTION;
    }
    case WM_MOUSEMOVE:
        if (!tracking) { TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, hwnd, 0}; TrackMouseEvent(&t); tracking = true; }
        Mouse(msg, l);
        return 0;
    case WM_MOUSELEAVE: tracking = false; Mouse(msg, 0); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP: Mouse(msg, l); return 0;
    case WM_TIMER: if (w == kTimerAnim) Tick(); return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        bool shift = GetKeyState(VK_SHIFT) < 0;
        switch (w) {
        case VK_ESCAPE: CancelIt(); return 0;
        case VK_RETURN: if (focus < N()) Press(focus); else Press(o->primary); return 0;
        case VK_SPACE: Activate(); return 0;
        case VK_TAB: Move(shift ? -1 : 1); return 0;
        case VK_LEFT: Move(-1); return 0;
        case VK_RIGHT: Move(1); return 0;
        case VK_UP: Move(Columns() < N() ? -Columns() : -1); return 0;
        case VK_DOWN: Move(Columns() < N() ? Columns() : 1); return 0;
        case VK_MENU: alt = true; Invalidate(); return 0;
        case VK_F4: if (msg == WM_SYSKEYDOWN) { CancelIt(); return 0; } break;
        }
        return msg == WM_SYSKEYDOWN ? DefWindowProcW(hwnd, msg, w, l) : 0;
    }
    case WM_KEYUP: case WM_SYSKEYUP:
        if (w == VK_MENU) { alt = false; Invalidate(); }
        return 0;
    case WM_CHAR: case WM_SYSCHAR:
        if (w >= 32 && Mnemonic((wchar_t)w)) return 0;
        return 0;
    case WM_GETDLGCODE: return DLGC_WANTALLKEYS;
    case WM_CAPTURECHANGED: case WM_CANCELMODE:
        for (auto& b : btn) b.pressed = false;
        chk.pressed = false;
        Invalidate();
        break;
    case WM_CLOSE: CancelIt(); return 0;
    case WM_MOUSEACTIVATE: return MA_ACTIVATE;
    case WM_KILLFOCUS: if (alt) { alt = false; Invalidate(); } break;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

// Keep the prompt above the dimmer by ownership, even when Windows raises the
// whole group. A click on the dimmer returns focus without choosing a button.
LRESULT CALLBACK ScrimProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    auto* d = reinterpret_cast<Dlg*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        d = static_cast<Dlg*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)d);
    }
    if (msg == WM_MOUSEACTIVATE) {
        if (d && d->hwnd && IsWindowEnabled(d->hwnd)) {
            SetForegroundWindow(d->hwnd);
            SetFocus(d->hwnd);
        }
        return MA_NOACTIVATEANDEAT;
    }
    if (msg == WM_CLOSE) return 0;
    if (msg == WM_NCDESTROY && d) {
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        d->scrim = nullptr;
    }
    return DefWindowProcW(h, msg, w, l);
}

void RegisterClasses() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    if (!GetClassInfoExW(inst, kClass, &wc)) {
        wc = WNDCLASSEXW{sizeof wc};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = DlgProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
    }
    if (!GetClassInfoExW(inst, kScrimClass, &wc)) {
        wc = WNDCLASSEXW{sizeof wc};
        wc.lpfnWndProc = ScrimProc;
        wc.hInstance = inst;
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.lpszClassName = kScrimClass;
        RegisterClassExW(&wc);
    }
}

} // namespace

int ShowDialog(DialogOptions& o) {
    Dlg d;
    d.o = &o;
    if (!d.Init(o.dark < 0 ? AppUsesDark() : o.dark != 0)) return o.cancel;
    d.Layout();

    if (!o.snapPath.empty()) {   // test hook: no window
        d.SetScale(o.snapScale > 0 ? o.snapScale : 1.f);
        d.showFocus = true;
        d.SavePng(o.snapPath);
        return o.primary;
    }

    RegisterClasses();
    HWND owner = o.owner && IsWindow(o.owner) ? o.owner : nullptr;
    bool ownerShown = owner && IsWindowVisible(owner) && !IsIconic(owner);
    bool topmost = owner && (GetWindowLongPtrW(owner, GWL_EXSTYLE) & WS_EX_TOPMOST);
    RECT anchor{};
    if (ownerShown) GetWindowRect(owner, &anchor);
    else {
        POINT c{}; GetCursorPos(&c);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromPoint(c, MONITOR_DEFAULTTOPRIMARY), &mi);
        anchor = mi.rcWork;
    }
    HINSTANCE inst = GetModuleHandleW(nullptr);
    // dim the owner: one translucent black window over it
    if (ownerShown) {
        d.scrim = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | (topmost ? WS_EX_TOPMOST : 0), kScrimClass, L"", WS_POPUP,
                                  anchor.left, anchor.top, anchor.right - anchor.left, anchor.bottom - anchor.top, owner, nullptr, inst, &d);
        if (d.scrim) {
            SetLayeredWindowAttributes(d.scrim, 0, d.th.dark ? 110 : 70, LWA_ALPHA);
            ShowWindow(d.scrim, SW_SHOWNOACTIVATE);
        }
    }
    DWORD ex = (owner ? WS_EX_TOOLWINDOW : WS_EX_APPWINDOW) | (topmost ? WS_EX_TOPMOST : 0);
    d.thick = d.th.backdrop != 0;
    d.hwnd = CreateWindowExW(ex, kClass, L"Pluto", WS_POPUP | WS_CLIPCHILDREN | (d.thick ? WS_THICKFRAME : 0), anchor.left, anchor.top, 10, 10,
                             d.scrim ? d.scrim : owner, nullptr, inst, &d);
    if (!d.hwnd) { if (d.scrim) DestroyWindow(d.scrim); return o.cancel; }
    // per-monitor DPI of the monitor it landed on, then size and centre on the owner (kept inside the work area)
    d.SetScale(GetDpiForWindow(d.hwnd) / 96.f);
    int cx = (anchor.left + anchor.right) / 2, cy = (anchor.top + anchor.bottom) / 2;
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint({cx, cy}, MONITOR_DEFAULTTONEAREST), &mi);
    int x = std::clamp(cx - d.pxW / 2, (int)mi.rcWork.left, std::max((int)mi.rcWork.left, (int)mi.rcWork.right - d.pxW));
    int y = std::clamp(cy - d.pxH / 2, (int)mi.rcWork.top, std::max((int)mi.rcWork.top, (int)mi.rcWork.bottom - d.pxH));
    SetWindowPos(d.hwnd, nullptr, x, y, d.pxW, d.pxH, SWP_NOZORDER | SWP_NOACTIVATE);
    d.glass = ApplyWindowLook(d.hwnd, d.th, -1, false);   // dark frame, round corners (a dialog's role is solid: no backdrop)
    if (!d.glass) {
        if (d.th.backdrop) d.th = MakeTheme(d.th.dark, d.dw.Get(), false);   // DWM said no: solid
        MARGINS mg{0, 0, 0, 1};   // gives a borderless popup the system shadow
        DwmExtendFrameIntoClientArea(d.hwnd, &mg);
    }
    d.shownAt = NowMs();
    DescribeWindow(d.hwnd, {o.title, TreeKind::Dialog, [&d](std::vector<Node>& out) { d.Describe(out); },
                            [&d](int id, NodeAct act, double, const std::wstring&) {
                                const int at = id == 9 ? d.N() : id - 10;
                                if (at < 0 || at >= d.Focusable()) return;
                                d.focus = at;
                                d.showFocus = true;
                                if (act == NodeAct::Press) d.Activate();
                                d.Invalidate();
                            }});

    const bool disableOwner = owner && IsWindowEnabled(owner);
    if (disableOwner) EnableWindow(owner, FALSE);
    ShowWindow(d.hwnd, SW_SHOW);
    SetForegroundWindow(d.hwnd);
    SetFocus(d.hwnd);
    DescriptionChanged(d.hwnd);
    d.Tick();   // runs the intro (timer only while it moves)
    UINT beep = o.icon == DialogIcon::Error ? MB_ICONERROR : o.icon == DialogIcon::Warning ? MB_ICONWARNING : o.icon == DialogIcon::Info ? MB_ICONINFORMATION : 0xFFFFFFFF;
    if (beep != 0xFFFFFFFF) MessageBeep(beep);

    MSG m{};
    while (d.result == -2) {
        BOOL r = GetMessageW(&m, nullptr, 0, 0);
        if (r <= 0) { if (r == 0) PostQuitMessage((int)m.wParam); d.result = o.cancel; break; }
        TranslateMessage(&m);
        DispatchMessageW(&m);
        if (owner && !IsWindow(owner)) { d.result = o.cancel; break; }
    }
    o.checked = d.chk.checked;
    if (disableOwner && IsWindow(owner)) EnableWindow(owner, TRUE);
    if (d.hwnd) {
        if (GetCapture() == d.hwnd) ReleaseCapture();
        if (d.animTimer) KillFrameTimer(d.hwnd, kTimerAnim);
        DestroyWindow(d.hwnd);
    }
    if (d.scrim) DestroyWindow(d.scrim);
    if (disableOwner && IsWindow(owner)) SetForegroundWindow(owner);
    return d.result;
}

} // namespace glimpse::ui
