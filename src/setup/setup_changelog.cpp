// PlutoSetup - the Changelog window. Layout in DIPs; one D2D render target; no timer unless a scroll is easing.
#include "setup/setup_changelog.h"
#include "core/changelog.h"
#include "core/util.h"
#include "ui/changelog_view.h"
#include "ui/ui_tree.h"
#include <dwmapi.h>
#include <windowsx.h>
#include <set>

using namespace glimpse;

namespace glimpse::setup {
namespace {

constexpr float kDefW = 900, kDefH = 700, kMinW = 520, kMinH = 400, kSideMin = 32, kFieldTop = 100, kFieldH = 32, kDividerY = 148;
constexpr UINT_PTR kTimerScroll = 1;

// Everything the window shows and edits. The window and the PNG test both draw it.
struct Page {
    ui::ChangelogView view;
    std::wstring q;
    size_t caret = 0;
    bool selAll = false, fieldFocus = false, fieldHover = false, clearHover = false;
    D2D1_RECT_F field{}, clear{}, colRect{};
    float W = 0, H = 0;

    Page() { view.card = false; view.padX = kSideMin; view.padTop = 4; }

    void Layout(float w, float h) {
        W = w; H = h;
        float col = std::max(200.f, std::min(860.f, w - 2 * kSideMin)), l = (w - col) / 2;
        colRect = R(l, 0, l + col, h);
        field = R(l, kFieldTop, l + col, kFieldTop + kFieldH);
        clear = R(field.right - 30, field.top + 4, field.right - 4, field.bottom - 4);
        view.rect = R(0, kDividerY + 1, w, std::max(h, kDividerY + 2));
    }
    void SetQuery(const std::wstring& s) {
        q = s;
        caret = std::min(caret, q.size());
        view.SetFilter(q);
    }
    void Insert(const std::wstring& s) {
        if (selAll) { q.clear(); caret = 0; selAll = false; }
        q.insert(caret, s);
        caret += s.size();
        SetQuery(q);
    }
    void Back() {
        if (selAll) { q.clear(); caret = 0; selAll = false; }
        else if (caret > 0) q.erase(--caret, 1);
        SetQuery(q);
    }
    void Del() {
        if (selAll) { q.clear(); caret = 0; selAll = false; }
        else if (caret < q.size()) q.erase(caret, 1);
        SetQuery(q);
    }
    void Clear() { q.clear(); caret = 0; selAll = false; SetQuery(q); }

    float TextLeft() const { return field.left + 36; }
    float TextRight() const { return field.right - (q.empty() ? 12 : 36); }

    void Draw(ID2D1RenderTarget* rt, IDWriteFactory* dw, const Skin& s, bool offscreen = false) {
        const Theme& th = s.th;
        rt->Clear(offscreen ? th.bg : th.page);   // a PNG has no backdrop behind it
        ui::Painter p(rt, th, dw);
        float l = colRect.left, r = colRect.right;
        p.Text(L"Changelog", R(l, 22, r, 60), 28.f, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.Text(L"Complete version history and release notes.", R(l, 62, r, 84), 14.f, th.textDim);

        // Search field.
        p.TextField(field, fieldHover, fieldFocus);   // design-system frame: fill, border, accent bottom line while focused
        p.Glyph(kIconSearch, R(field.left + 8, field.top, field.left + 32, field.bottom), ui::Tok::Icon, th.textDim);
        D2D1_RECT_F tr = R(TextLeft(), field.top, TextRight(), field.bottom);
        if (q.empty()) p.Text(L"Search versions and changes", tr, 14.f, th.textDim);
        else {
            float cx = p.MeasureText(q.substr(0, caret), 14.f), full = p.MeasureText(q, 14.f), vis = tr.right - tr.left - 2;
            float shift = std::max(0.f, cx - vis + 2);
            rt->PushAxisAlignedClip(tr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            if (selAll) p.FillRound(R(tr.left - shift, field.top + 6, tr.left - shift + full + 2, field.bottom - 6), 0, th.selection);
            p.Text(q, R(tr.left - shift, tr.top, tr.left - shift + std::max(vis, full) + 40, tr.bottom), 14.f, th.text);
            if (fieldFocus && !selAll) p.FillRound(R(tr.left - shift + cx, field.top + 7, tr.left - shift + cx + 1, field.bottom - 7), 0, th.text);
            rt->PopAxisAlignedClip();
            if (clearHover) p.FillRound(clear, kRadiusCtl, th.subtleHover);
            p.Glyph(kIconCancel, clear, 10.f, th.text);
        }
        DrawHair(p, R(0, kDividerY, W, kDividerY + 1), th.border);

        view.Draw(rt, dw, p);
        if (view.Count() == 0) {
            float cy = view.rect.top + 56;
            p.Text(L"No results", R(0, cy, W, cy + 24), 14.f, th.text, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            p.Text(L"Try a version number or another word.", R(0, cy + 24, W, cy + 46), 12.f, th.textDim, 1);
        }
    }
    size_t CaretFromX(ui::Painter& p, float x) const {
        float rel = x - TextLeft();
        size_t best = 0;
        for (size_t i = 0; i <= q.size(); ++i) {
            if (p.MeasureText(q.substr(0, i), 14.f) <= rel + 3) best = i; else break;
        }
        return best;
    }
};

struct Win {
    HWND hwnd = nullptr;
    ChangelogEnv env;
    float scale = 1;
    ComPtr<ID2D1HwndRenderTarget> rt;
    Page page;
    bool timer = false, tracking = false;
} w;

D2D1_POINT_2F Dip(LPARAM l) { return D2D1::Point2F(GET_X_LPARAM(l) / w.scale, GET_Y_LPARAM(l) / w.scale); }

void Kick() {   // start the easing timer only while a scroll is moving
    if (w.page.view.Animating() && !w.timer) { SetTimer(w.hwnd, kTimerScroll, 15, nullptr); w.timer = true; }
}
void Redraw() { InvalidateRect(w.hwnd, nullptr, FALSE); }

bool EnsureTarget() {
    if (w.rt) return true;
    RECT rc; GetClientRect(w.hwnd, &rc);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, w.env.skin.th.backdrop ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
        96.f * w.scale, 96.f * w.scale);
    if (FAILED(w.env.d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(w.hwnd, D2D1::SizeU(rc.right, rc.bottom)), &w.rt))) return false;
    w.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return true;
}
void LayoutNow() {
    RECT rc; GetClientRect(w.hwnd, &rc);
    w.page.Layout(rc.right / w.scale, rc.bottom / w.scale);
}
void ApplyFrame() {
    // The setup's look (Subtle: Mica behind caption and page; solid: caption in the page colour).
    if (!ui::ApplyWindowLook(w.hwnd, w.env.skin.th) && w.env.skin.th.backdrop) {
        w.env.skin.th = ui::MakeTheme(w.env.skin.th.dark, w.env.dw, false);
        w.rt.Reset();
        ui::ApplyWindowLook(w.hwnd, w.env.skin.th);
    }
}
void Paste() {
    if (!OpenClipboard(w.hwnd)) return;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* s = (const wchar_t*)GlobalLock(h)) {
            std::wstring t(s);
            GlobalUnlock(h);
            for (auto& c : t) if (c < 32) c = L' ';
            w.page.fieldFocus = true;
            w.page.Insert(t);
        }
    }
    CloseClipboard();
}
void FocusField(bool on) {
    w.page.fieldFocus = on;
    if (!on) w.page.selAll = false;
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    Page& pg = w.page;
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        if (!EnsureTarget()) return 0;
        w.rt->BeginDraw();
        pg.Draw(w.rt.Get(), w.env.dw, w.env.skin);
        if (w.rt->EndDraw() == D2DERR_RECREATE_TARGET) { w.rt.Reset(); Redraw(); }
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (w.rt) w.rt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
        LayoutNow();
        Redraw();
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
        UINT dpi = GetDpiForWindow(h);
        RECT rc{0, 0, LONG(std::lround(kMinW * dpi / 96.f)), LONG(std::lround(kMinH * dpi / 96.f))};
        AdjustWindowRectExForDpi(&rc, GetWindowLongW(h, GWL_STYLE), FALSE, GetWindowLongW(h, GWL_EXSTYLE), dpi);
        mm->ptMinTrackSize = {rc.right - rc.left, rc.bottom - rc.top};
        return 0;
    }
    case WM_DPICHANGED: {
        w.scale = HIWORD(wp) / 96.f;
        w.rt.Reset();
        auto* r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        LayoutNow();
        Redraw();
        return 0;
    }
    case WM_SETTINGCHANGE: return 0;
    case WM_SETCURSOR: {
        POINT pt; GetCursorPos(&pt); ScreenToClient(h, &pt);
        D2D1_POINT_2F d = D2D1::Point2F(pt.x / w.scale, pt.y / w.scale);
        if (LOWORD(lp) == HTCLIENT && ui::InRect(pg.field, d)) {
            SetCursor(LoadCursor(nullptr, (!pg.q.empty() && ui::InRect(pg.clear, d)) ? IDC_ARROW : IDC_IBEAM));
            return TRUE;
        }
        break;
    }
    case WM_MOUSEWHEEL:
        pg.view.OnWheel(GET_WHEEL_DELTA_WPARAM(wp));
        Kick();
        return 0;
    case WM_MOUSEMOVE: {
        if (!w.tracking) { TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0}; TrackMouseEvent(&t); w.tracking = true; }
        D2D1_POINT_2F d = Dip(lp);
        bool redraw = pg.view.OnMouse(m, d);
        bool fh = ui::InRect(pg.field, d), ch = !pg.q.empty() && ui::InRect(pg.clear, d);
        if (fh != pg.fieldHover || ch != pg.clearHover) { pg.fieldHover = fh; pg.clearHover = ch; redraw = true; }
        if (redraw) Redraw();
        return 0;
    }
    case WM_MOUSELEAVE:
        w.tracking = false;
        pg.fieldHover = pg.clearHover = false;
        pg.view.OnMouse(WM_MOUSELEAVE, D2D1::Point2F(-1, -1));
        Redraw();
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        SetFocus(h);
        D2D1_POINT_2F d = Dip(lp);
        if (pg.view.OnMouse(m, d)) { SetCapture(h); Kick(); Redraw(); return 0; }
        if (ui::InRect(pg.field, d)) {
            if (!pg.q.empty() && ui::InRect(pg.clear, d)) { pg.Clear(); FocusField(true); }
            else {
                FocusField(true);
                if (m == WM_LBUTTONDBLCLK) { pg.selAll = !pg.q.empty(); pg.caret = pg.q.size(); }
                else { ui::Painter p(w.rt ? static_cast<ID2D1RenderTarget*>(w.rt.Get()) : nullptr, w.env.skin.th, w.env.dw); pg.selAll = false; pg.caret = pg.CaretFromX(p, d.x); }
            }
        } else FocusField(false);
        Redraw();
        return 0;
    }
    case WM_LBUTTONUP:
        if (pg.view.dragging) { pg.view.OnMouse(m, Dip(lp)); ReleaseCapture(); Redraw(); }
        return 0;
    case WM_CHAR: {
        wchar_t c = wchar_t(wp);
        if (c < 32 || c == 127) return 0;
        if (GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0) return 0;
        pg.fieldFocus = true;   // typing anywhere searches
        pg.Insert(std::wstring(1, c));
        Redraw();
        return 0;
    }
    case WM_KEYDOWN: {
        bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        UINT vk = UINT(wp);
        if (ctrl && vk == 'F') { FocusField(true); pg.selAll = !pg.q.empty(); pg.caret = pg.q.size(); }
        else if (ctrl && vk == 'A' && pg.fieldFocus) pg.selAll = !pg.q.empty();
        else if (ctrl && vk == 'V') Paste();
        else if (vk == VK_ESCAPE) {
            if (!pg.q.empty()) pg.Clear();
            else DestroyWindow(h);
        } else if (vk == VK_TAB) { FocusField(!pg.fieldFocus); if (pg.fieldFocus) { pg.selAll = !pg.q.empty(); pg.caret = pg.q.size(); } }
        else if (vk == VK_BACK && pg.fieldFocus) pg.Back();
        else if (vk == VK_DELETE && pg.fieldFocus) pg.Del();
        else if (pg.fieldFocus && !ctrl && (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_HOME || vk == VK_END)) {
            pg.selAll = false;
            if (vk == VK_LEFT && pg.caret > 0) --pg.caret;
            else if (vk == VK_RIGHT && pg.caret < pg.q.size()) ++pg.caret;
            else if (vk == VK_HOME) pg.caret = 0;
            else if (vk == VK_END) pg.caret = pg.q.size();
        } else if (pg.view.OnKey(vk, ctrl)) Kick();
        (void)shift;
        Redraw();
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerScroll) {
            if (!pg.view.Tick(NowMs())) { KillTimer(h, kTimerScroll); w.timer = false; }
            Redraw();
        }
        return 0;
    case WM_DESTROY:
        if (w.timer) KillTimer(h, kTimerScroll);
        w.timer = false;
        w.page.view.Release();   // text layouts are freed with the window
        w.rt.Reset();
        w.hwnd = nullptr;
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

void Describe(std::vector<ui::Node>& out) {
    Page& pg = w.page;
    auto add = [&](int id, ui::NodeRole role, const std::wstring& name, const D2D1_RECT_F& r) -> ui::Node& {
        out.push_back({});
        ui::Node& n = out.back();
        n.id = id; n.role = role; n.name = name; n.rect = ui::NodeRect(r, w.scale);
        return n;
    };
    const float l = pg.colRect.left, r = pg.colRect.right;
    add(1, ui::NodeRole::Text, L"Changelog", R(l, 22, r, 60)).heading = 1;
    ui::Node& f = add(2, ui::NodeRole::Edit, L"Search versions and changes", pg.field);
    f.value = pg.q;
    f.focused = pg.fieldFocus;
    if (!pg.q.empty()) add(3, ui::NodeRole::Button, L"Clear search", pg.clear);
    if (!pg.view.Count()) add(4, ui::NodeRole::Text, L"No results", pg.view.rect);
    int id = 10;
    for (auto& e : Changelog()) {
        const int at = id;
        id += 2;
        if (!pg.view.Shows(e)) continue;
        add(at, ui::NodeRole::Text, std::wstring(L"Version ") + e.version + L", " + e.date, pg.view.rect).heading = 2;
        std::wstring all;
        for (auto* item : e.items) all += (all.empty() ? L"" : L". ") + std::wstring(item);
        add(at + 1, ui::NodeRole::Text, all, pg.view.rect);
    }
}

} // namespace

HWND ShowChangelogWindow(const ChangelogEnv& env, HWND nearWnd) {
    if (w.hwnd) {
        SetChangelogVersions(env.installed, env.target);
        if (IsIconic(w.hwnd)) ShowWindow(w.hwnd, SW_RESTORE);
        SetForegroundWindow(w.hwnd);
        return w.hwnd;
    }
    w.env = env;
    w.page = Page();
    w.page.fieldFocus = false;
    w.page.view.SetFilter(L"");
    w.page.view.SetVersions(env.installed, env.target);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof wc};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = env.inst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(env.inst, MAKEINTRESOURCEW(1));
        wc.hIconSm = (HICON)LoadImageW(env.inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        wc.lpszClassName = L"PlutoChangelogWindow";
        RegisterClassExW(&wc);
        registered = true;
    }
    DWORD style = WS_OVERLAPPEDWINDOW;
    w.hwnd = CreateWindowExW(0, L"PlutoChangelogWindow", L"Pluto changelog", style, CW_USEDEFAULT, CW_USEDEFAULT, 800, 600, nullptr, nullptr, env.inst, nullptr);
    if (!w.hwnd) return nullptr;
    ui::DescribeWindow(w.hwnd, {L"Pluto changelog", ui::TreeKind::Window, Describe, [](int id, ui::NodeAct act, double, const std::wstring& text) {
        if (act == ui::NodeAct::SetText) { w.page.Clear(); w.page.Insert(text); }
        else if (id == 3) w.page.Clear();
        w.page.fieldFocus = id == 2 || id == 3;
        Redraw();
    }});
    ApplyFrame();
    UINT dpi = GetDpiForWindow(w.hwnd);
    w.scale = dpi / 96.f;
    // 900 x 700 DIPs, but never larger than the work area of the monitor the setup window is on.
    HMONITOR mon = nearWnd ? MonitorFromWindow(nearWnd, MONITOR_DEFAULTTONEAREST) : MonitorFromWindow(w.hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(mon, &mi);
    RECT rc{0, 0, LONG(std::lround(kDefW * w.scale)), LONG(std::lround(kDefH * w.scale))};
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpi);
    int ww = std::min<int>(rc.right - rc.left, mi.rcWork.right - mi.rcWork.left), wh = std::min<int>(rc.bottom - rc.top, mi.rcWork.bottom - mi.rcWork.top);
    int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2, y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2;
    SetWindowPos(w.hwnd, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    if (GetDpiForWindow(w.hwnd) != dpi) w.scale = GetDpiForWindow(w.hwnd) / 96.f;
    LayoutNow();
    ShowWindow(w.hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(w.hwnd);
    return w.hwnd;
}

void SetChangelogSkin(const Skin& s) {
    if (!w.hwnd) return;
    if ((w.env.skin.th.backdrop != 0) != (s.th.backdrop != 0)) w.rt.Reset();   // alpha mode of the target changes
    w.env.skin = s;
    ApplyFrame();
    Redraw();
}
void SetChangelogVersions(const std::wstring& installed, const std::wstring& target) {
    if (!w.hwnd) return;
    w.page.view.SetVersions(installed, target);
    Redraw();
}
void CloseChangelogWindow() {
    if (w.hwnd) DestroyWindow(w.hwnd);
}

bool RenderChangelogPng(const ChangelogEnv& env, int wd, int hd, float scale, const std::wstring& query, int mode, const std::wstring& png,
                        std::wstring& report) {
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (!MakeWicTarget(env.d2d, env.wic, int(std::lround(wd * scale)), int(std::lround(hd * scale)), 96.f * scale, bmp, rt)) return false;
    Page pg;
    pg.Layout(float(wd), float(hd));
    pg.view.SetVersions(env.installed, env.target);
    pg.SetQuery(query);
    pg.caret = pg.q.size();
    pg.fieldFocus = !query.empty();
    auto frame = [&] { rt->BeginDraw(); pg.Draw(rt.Get(), env.dw, env.skin, true); return SUCCEEDED(rt->EndDraw()); };
    // Page through the whole list once: every release has to be drawn at some scroll position, the last one included.
    std::set<size_t> seen;
    pg.view.ScrollTo(0, false);
    if (!frame()) return false;
    float step = std::max(40.f, pg.view.rect.bottom - pg.view.rect.top - 60.f);
    for (int guard = 0; guard < 1000; ++guard) {
        for (size_t i : pg.view.drawn) seen.insert(i);
        if (pg.view.Pos() >= pg.view.MaxScroll() - 0.5f) break;
        pg.view.Scroll(step);
        if (!frame()) return false;
    }
    size_t total = pg.view.Count(), lastIdx = 0;
    bool lastSeen = false;
    if (total) {
        // The last shown entry is the oldest one matching the filter; it is drawn once the end is reached.
        lastIdx = *seen.rbegin();
        lastSeen = !pg.view.drawn.empty() && pg.view.drawn.back() == lastIdx;
    }
    pg.view.ScrollTo(mode == 1 ? pg.view.MaxScroll() : 0, false);
    if (!frame()) return false;
    wchar_t b[256];
    swprintf_s(b, L"changelog entries=%zu shown=%zu drawn=%zu atEndLastDrawn=%d maxScroll=%.0f", Changelog().size(), total, seen.size(), lastSeen ? 1 : 0, pg.view.MaxScroll());
    report = b;
    bool ok = WritePng(env.wic, bmp.Get(), png);
    pg.view.Release();
    return ok;
}

} // namespace glimpse::setup
