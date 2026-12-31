// Pluto - the welcome tour: value in under a minute, by doing it. Three scenes on made-up files that Pluto draws
// itself; nothing of the user's is read, copied or saved, and the clipboard isn't touched.
//   1. See a file without opening it   pick a sample, press the preview key, browse. A short demonstration runs once before.
//   2. Use it right away               drag the picture to a message (or copy it), then Quick Edit and Save a copy.
//   3. You're ready                    Finish; Open settings; a quiet link to the Guide.
// Every key shown is the one that is set now (trigger=, keys::First) and works here. The tour asks for no setting.
// The action bar: "1 of 3" on the left; Skip, Back (secondary) and Next / Finish (the only saturated control) on the right.
// Keyboard: Tab / Shift+Tab with a focus ring, Enter = the focused control or Next, Space = the focused control, else the scene;
// Left / Right = step (while a sample is open they browse); Esc = close the sample, else the tour. Screen readers get a real
// button for every control (ui_accessible.h).
// Motion shows the action (a preview grows out of its file, the picture travels to the message) and stops; with animations off
// everything is in place at once. Frames come from ui::SetFrameTimer only while something moves.
// Shown at the first start after an install (`onboarded` missing; the setup's done page can force or skip it), from
// Settings > About and from the tray menu. `onboarded=1` is written when it opens, so a crash never loops it; a replay
// writes nothing.
#include "tray/tray_window.h"
#include "tray/tray_internal.h"
#include "core/config.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "core/util.h"
#include "ui/ui_accessible.h"
#include <dwmapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include "tray/tray_tour_art.h"

namespace glimpse::tray {

namespace {

constexpr float kW = 940, kH = 560;      // client size, DIPs (the guide: a 920-960 px wide window)
constexpr float kFootH = 72;             // action bar
constexpr float kPadX = 56, kTopY = 56;  // where the text column starts
constexpr float kColW = 372;             // text column width
constexpr float kStageX = 476, kStageW = 408, kStageH = 376;   // the picture of each scene
constexpr double kStepMs = 260;          // step transition (DESIGN: <= 300 ms)
constexpr double kDemoMs = 2500;         // scene 1 shows itself once
constexpr double kGrowMs = 260, kFlyMs = 460, kInkMs = 420;
constexpr UINT_PTR kTimerAnim = 1;
constexpr int kSteps = 3;
constexpr UINT kMsgActivate = WM_APP + 21;   // a screen reader (or Space on the focused control) used a control
constexpr int kPeerId = 100;

struct Sample { wchar_t glyph; const wchar_t* name; const wchar_t* info; };
constexpr Sample kSamples[] = {{ui::Icon::Video, L"Harbour.mp4", L"0:24"}, {ui::Icon::Picture, L"Beach.jpg", L"2400 \u00d7 1600"},
                               {ui::Icon::Document, L"Tickets.pdf", L"2 pages"}, {ui::Icon::Picture, L"Sunset.png", L"1920 \u00d7 1080"}};
constexpr int kCount = int(_countof(kSamples));

// Paint and hit-test from the same geometry. An open preview owns the entire gallery.
D2D1_RECT_F SampleTile(int i) {
    float x = kStageX + 12 + 194 * (i % 2), y = kTopY + 48 + 134 * (i / 2);
    return D2D1::RectF(x, y, x + 190, y + 130);
}

D2D1_COLOR_F Hex(UINT32 rgb, float a = 1.f) {
    return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}
// The part of [a, b] (ms) that has passed at t, eased.
float Seg(double t, double a, double b) { return ui::EaseOut(float((t - a) / (b - a))); }
D2D1_RECT_F Rc(float l, float t, float w, float h) { return D2D1::RectF(l, t, l + w, t + h); }
D2D1_RECT_F Lerp(const D2D1_RECT_F& a, const D2D1_RECT_F& b, float k) {
    return D2D1::RectF(a.left + (b.left - a.left) * k, a.top + (b.top - a.top) * k, a.right + (b.right - a.right) * k,
                       a.bottom + (b.bottom - a.bottom) * k);
}

bool PreviewNeedsCtrl() { return ToLower(CfgStr(L"trigger", L"space")) == L"ctrlspace"; }
std::wstring PreviewKeyName() { return PreviewNeedsCtrl() ? L"Ctrl+Space" : L"Space"; }

// A control of the current scene. title is what screen readers say and what ClickLabel looks for: static text.
struct Control {
    enum Kind { Key, Card, Button, Link } kind = Link;
    const wchar_t* title = L"";
    ui::Button btn;
    std::function<void()> apply;
};

class Tour;
Tour* g_tour = nullptr;

class Tour {
public:
    explicit Tour(bool startup) : startup_(startup) {}
    bool Create();
    void Show();
    HWND Hwnd() const { return hwnd_; }
    int Step() const { return step_; }
    bool Moving() const { return animating_ || timerOn_; }
    std::wstring State() const;
    bool Key(UINT vk, bool shift, bool ctrl);
    bool SavePng(const std::wstring& path);
    bool ClickLabel(const std::wstring& label);
    void Mouse(UINT msg, float x, float y) { OnMouse(msg, D2D1::Point2F(x, y)); }
    void GoTo(int step, int dir);
    void Restart();

private:
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT OnMsg(UINT, WPARAM, LPARAM);
    void ReTheme();
    bool EnsureTarget();
    void Paint();
    void PaintTo(ID2D1RenderTarget* rt, bool offscreen);
    void DrawStep(ID2D1RenderTarget* rt, ui::Painter& p);
    float DrawHeading(ui::Painter& p, const std::wstring& headline, const std::wstring& body);
    void DrawPreviewScene(ID2D1RenderTarget* rt, ui::Painter& p);
    void DrawUseScene(ID2D1RenderTarget* rt, ui::Painter& p);
    void DrawReady(ID2D1RenderTarget* rt, ui::Painter& p);
    void DrawSample(ID2D1RenderTarget* rt, ui::Painter& p, int i, const D2D1_RECT_F& r, float a);
    float DrawKeys(ui::Painter& p, float x, float cy, const std::wstring& keys, bool down = false);
    void DrawLink(ui::Painter& p, Control& c, bool focused);
    void DrawFooter(ui::Painter& p);
    void BuildControls();
    void LayoutFooter(ui::Painter& p);
    void OnMouse(UINT msg, D2D1_POINT_2F pt);
    void Activate(int focus);
    void Next();
    void Back();
    void Finish(const wchar_t* how);
    void Kick();
    double Since(double t0) const;   // ms since t0, or "long ago" when animations are off
    float Run(double t, double a, double b) { if (t < b) animating_ = true; return Seg(t, a, b); }
    // scene 1
    void Pick(int i);
    void TogglePreview();
    void Browse(int by);
    // scene 2
    void CopyOut();
    void StartEdit();
    void SaveCopy();
    Control* Find(const wchar_t* title) { for (auto& c : ctls_) if (!wcscmp(c.title, title)) return &c; return nullptr; }
    void SyncPeers();
    void Fit(UINT dpi, HMONITOR mon);
    // focus: 0..n-1 = content controls (in order), then the visible footer buttons
    int FocusCount() const;
    bool FocusIsFooter(int f, int* which) const;
    const wchar_t* FootLabel(int i) const;

    HWND hwnd_ = nullptr;
    bool startup_ = false;
    float scale_ = 1;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dw_;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<ID2D1Bitmap> samples_[kCount], brand_;
    float artScale_ = 0;
    Theme theme_{};
    bool soft_ = false;

    int step_ = 0, dir_ = 1;
    double stepT0_ = -1e9;
    // scene 1: the demonstration, then what the user does
    bool demo_ = true;
    double demoT0_ = 0;
    int sel_ = -1, from_ = -1;           // the selected sample, and the one shown before it
    bool open_ = false;
    bool picked_ = false, opened_ = false, browsed_ = false;
    double selT_ = -1e9, openT_ = -1e9, browseT_ = -1e9;
    // scene 2
    bool copied_ = false, dragging_ = false, editing_ = false, saved_ = false;
    double copyT_ = -1e9, editT_ = -1e9, saveT_ = -1e9;
    D2D1_POINT_2F drag_{}, dropFrom_{};
    D2D1_RECT_F picture_{}, target_{};
    bool animating_ = false, timerOn_ = false, tracking_ = false;
    std::vector<Control> ctls_;          // controls of the current step
    std::vector<HWND> peers_;            // the same controls (then the action bar) for screen readers
    ui::Button foot_[3];                 // Skip, Back, Next / Finish
    bool footShown_[3] = {true, false, true};
    int focus_ = -1;
    bool focusVisible_ = false;
    bool closing_ = false;
};

// ================================================================ window
bool Tour::Create() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    if (!GetClassInfoExW(inst, L"PlutoWelcome", &wc)) {
        wc = WNDCLASSEXW{sizeof wc};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = Proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        wc.lpszClassName = L"PlutoWelcome";
        if (!RegisterClassExW(&wc)) return false;
    }
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf()))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw_.GetAddressOf()))))
        return false;
    theme_ = detail::LoadAppTheme(dw_.Get(), true);
    soft_ = CfgBool(L"software_render", false);
    // Centre on the monitor under the cursor (where the tray icon / Settings / setup was), at its DPI.
    POINT cur{}; GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof mi}; GetMonitorInfoW(mon, &mi);
    UINT dx = 96, dy = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE sh = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        if (auto f = (GetDpiForMonitorFn)GetProcAddress(sh, "GetDpiForMonitor")) f(mon, 0, &dx, &dy);
        FreeLibrary(sh);
    }
    if (TestScale() > 0) dx = UINT(TestScale() * 96);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    Fit(dx, mon);
    RECT r{0, 0, LONG(kW * scale_ + .5f), LONG(kH * scale_ + .5f)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, dx);
    int w = r.right - r.left, h = r.bottom - r.top;
    const RECT& wa = mi.rcWork;
    int x = wa.left + (wa.right - wa.left - w) / 2, y = wa.top + (wa.bottom - wa.top - h) / 2;
    hwnd_ = CreateWindowExW(0, L"PlutoWelcome", L"Welcome to Pluto", style, x, y, w, h, nullptr, nullptr, inst, this);
    if (!hwnd_) return false;
    if (!ui::ApplyWindowLook(hwnd_, theme_) && theme_.backdrop) theme_ = ui::MakeTheme(theme_.dark, dw_.Get(), false);
    SetMenuDarkMode(theme_.dark, hwnd_);
    demoT0_ = NowMs() + 300;
    BuildControls();
    return true;
}

// A small screen at a high scale gets a smaller tour instead of one that is cut off.
void Tour::Fit(UINT dpi, HMONITOR mon) {
    scale_ = dpi / 96.f;
    MONITORINFO mi{sizeof mi};
    if (TestScale() > 0 || !GetMonitorInfoW(mon, &mi)) return;
    RECT r{0, 0, 0, 0};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0, dpi);
    const float w = float(mi.rcWork.right - mi.rcWork.left - (r.right - r.left)), h = float(mi.rcWork.bottom - mi.rcWork.top - (r.bottom - r.top));
    scale_ *= std::clamp(std::min(w / (kW * scale_), h / (kH * scale_)), 0.5f, 1.f);
}

void Tour::Show() {
    if (detail::AppWindowTestMode()) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);   // tests never steal focus
    else { ShowWindow(hwnd_, SW_SHOWNORMAL); SetForegroundWindow(hwnd_); }
    UpdateWindow(hwnd_);
    Kick();
}

void Tour::ReTheme() {
    int old = theme_.backdrop;
    theme_ = detail::LoadAppTheme(dw_.Get(), true);
    bool sw = CfgBool(L"software_render", false);
    brand_.Reset();   // the Windows accent may have changed without a new material
    if (sw != soft_ || (old != 0) != (theme_.backdrop != 0)) { soft_ = sw; rt_.Reset(); }
    if (!ui::ApplyWindowLook(hwnd_, theme_) && theme_.backdrop) theme_ = ui::MakeTheme(theme_.dark, dw_.Get(), false);
    SetMenuDarkMode(theme_.dark, hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool Tour::EnsureTarget() {
    if (rt_) return true;
    RECT rc; GetClientRect(hwnd_, &rc);
    float dpi = 96.f * scale_;
    auto rp = D2D1::RenderTargetProperties(soft_ ? D2D1_RENDER_TARGET_TYPE_SOFTWARE : D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, theme_.backdrop ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE), dpi, dpi);
    auto hp = D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(std::max(1L, rc.right), std::max(1L, rc.bottom)),
                                               D2D1_PRESENT_OPTIONS_IMMEDIATELY);   // see AppWindow::EnsureTarget
    if (FAILED(d2d_->CreateHwndRenderTarget(rp, hp, &rt_))) return false;
    // ClearType needs an opaque background; on the material text is grey-scale antialiased (as WinUI on Mica).
    rt_->SetTextAntialiasMode(theme_.backdrop ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    return true;
}

void Tour::Kick() {
    if (!hwnd_ || timerOn_) return;
    timerOn_ = true;
    ui::SetFrameTimer(hwnd_, kTimerAnim);   // once per display frame while something moves
}

double Tour::Since(double t0) const { return ui::AnimationsEnabled() ? NowMs() - t0 : 1e9; }

// ================================================================ steps + controls
void Tour::BuildControls() {
    // Do not move keyboard focus from one footer command to another when
    // "Save a copy" is inserted or removed by an editing shortcut.
    const int footer = focus_ >= int(ctls_.size()) ? focus_ - int(ctls_.size()) : -1;
    ctls_.clear();
    auto add = [&](Control::Kind k, const wchar_t* title, std::function<void()> fn) {
        Control c;
        c.kind = k; c.title = title; c.apply = std::move(fn);
        ctls_.push_back(std::move(c));
    };
    if (step_ == 0) add(Control::Key, L"Preview the selected file", [this] { TogglePreview(); });
    else if (step_ == 1) {
        add(Control::Card, L"Copy the file", [this] { CopyOut(); });
        add(Control::Card, L"Quick Edit", [this] { StartEdit(); });
        if (editing_ && !saved_) add(Control::Button, L"Save a copy", [this] { SaveCopy(); });
    } else {
        add(Control::Button, L"Open Settings", [this] {
            if (detail::AppWindowTestMode()) detail::TestLog(L"tour: open settings");
            else OpenSettings();
            Finish(L"settings");
        });
        add(Control::Link, L"Open the Guide", [this] {
            if (detail::AppWindowTestMode()) detail::TestLog(L"tour: open the guide");
            else detail::OpenGuidePage(0);
            Finish(L"guide");
        });
    }
    if (footer >= 0) focus_ = int(ctls_.size()) + footer;
}

std::wstring Tour::State() const {
    return Format(L"step=%d demo=%d sel=%d open=%d done=%d%d%d copied=%d editing=%d saved=%d", step_, demo_, sel_, open_, picked_, opened_, browsed_, copied_, editing_, saved_);
}

void Tour::Pick(int i) {
    demo_ = false;
    i = std::clamp(i, 0, kCount - 1);
    picked_ = true;
    if (i == sel_) return;
    if (open_) { from_ = sel_; browseT_ = NowMs(); browsed_ = true; }
    sel_ = i;
    selT_ = NowMs();
}
void Tour::TogglePreview() {
    demo_ = false;
    if (sel_ < 0) Pick(1);
    open_ = !open_;
    opened_ |= open_;
    from_ = -1;
    openT_ = NowMs();
}
void Tour::Browse(int by) { Pick(sel_ < 0 ? (by > 0 ? 0 : kCount - 1) : (sel_ + by + kCount) % kCount); }

void Tour::CopyOut() {
    if (editing_) {
        if (!saved_ && focus_ == 2) focus_ = -1;
        editing_ = saved_ = false;
        BuildControls();
    }
    if (!dragging_) dropFrom_ = D2D1::Point2F((picture_.left + picture_.right) / 2, (picture_.top + picture_.bottom) / 2);
    copied_ = true;
    copyT_ = NowMs();
}
void Tour::StartEdit() {
    if (editing_ && !saved_) return;
    dragging_ = false;
    editing_ = true;
    saved_ = false;
    editT_ = NowMs();
    BuildControls();
}
void Tour::SaveCopy() {
    if (!editing_ || saved_) return;
    saved_ = true;
    saveT_ = NowMs();
    if (focus_ == 2) focus_ = -1;   // the button that was used is gone
    BuildControls();
}

const wchar_t* Tour::FootLabel(int i) const {
    return i == 0 ? L"Skip" : i == 1 ? L"Back" : step_ == kSteps - 1 ? L"Finish" : L"Next";
}

void Tour::LayoutFooter(ui::Painter& p) {
    footShown_[0] = step_ < kSteps - 1;   // Skip (the last step's Finish is the same thing)
    footShown_[1] = step_ > 0;            // Back
    footShown_[2] = true;                 // Next / Finish
    float y = kH - kFootH / 2 - ui::Tok::Ctl / 2, x = kW - 24;
    for (int i = 2; i >= 0; --i) {
        if (!footShown_[i]) { foot_[i].rect = {}; foot_[i].enabled = false; continue; }
        foot_[i].enabled = true;
        float w = i == 0 ? p.TextButtonWidth(FootLabel(i)) : std::max(96.f, p.TextButtonWidth(FootLabel(i)));
        foot_[i].rect = Rc(x - w, y, w, ui::Tok::Ctl);
        x -= w + ui::Tok::S2;
    }
}

int Tour::FocusCount() const {
    int n = (int)ctls_.size();
    for (bool b : footShown_) n += b;
    return n;
}

bool Tour::FocusIsFooter(int f, int* which) const {
    int n = (int)ctls_.size();
    if (f < n) return false;
    int k = f - n;
    for (int i = 0; i < 3; ++i) {
        if (!footShown_[i]) continue;
        if (k-- == 0) { *which = i; return true; }
    }
    *which = -1;
    return true;
}

void Tour::Restart() {
    // Back preserves progress, explicitly replaying the tour starts it fresh.
    sel_ = from_ = focus_ = -1;
    picked_ = opened_ = browsed_ = copied_ = editing_ = saved_ = focusVisible_ = false;
    selT_ = browseT_ = copyT_ = editT_ = saveT_ = -1e9;
    GoTo(0, -1);
}

void Tour::GoTo(int step, int dir) {
    step = std::clamp(step, 0, kSteps - 1);
    int oldFooter = -1;
    bool keepFooterFocus = focusVisible_ && focus_ >= 0 && FocusIsFooter(focus_, &oldFooter) && oldFooter >= 0;
    step_ = step;
    dir_ = dir;
    double now = NowMs();
    stepT0_ = now;
    open_ = dragging_ = false;
    openT_ = -1e9;
    if (step == 0) { demo_ = !picked_; demoT0_ = now + kStepMs * 0.5; }   // again only for someone who hasn't tried it
    else demo_ = false;
    BuildControls();
    if (EnsureTarget()) { ui::Painter p(rt_.Get(), theme_, dw_.Get()); LayoutFooter(p); }
    focus_ = -1;
    if (keepFooterFocus) {
        // Keyboard users keep their place on the action bar (the primary button stays focused through the tour).
        int want = footShown_[oldFooter] ? oldFooter : 2;
        int idx = (int)ctls_.size();
        for (int i = 0; i < 3; ++i) { if (!footShown_[i]) continue; if (i == want) { focus_ = idx; break; } ++idx; }
    }
    Log(L"tour: step %d", step_ + 1);
    InvalidateRect(hwnd_, nullptr, FALSE);
    Kick();
}

void Tour::Next() { if (step_ < kSteps - 1) GoTo(step_ + 1, 1); else Finish(L"done"); }
void Tour::Back() { if (step_ > 0) GoTo(step_ - 1, -1); }

void Tour::Finish(const wchar_t* how) {
    if (closing_) return;
    closing_ = true;
    Log(L"tour: closed (%s) on step %d", how, step_ + 1);
    detail::TestLog(std::wstring(L"tour: closed (") + how + L")");
    DestroyWindow(hwnd_);
}

void Tour::Activate(int f) {
    int which = -1;
    if (FocusIsFooter(f, &which)) {
        if (which == 0) Finish(L"skip");
        else if (which == 1) Back();
        else if (which == 2) Next();
        return;
    }
    if (f < 0 || f >= (int)ctls_.size()) return;
    auto fn = ctls_[f].apply;
    Log(L"tour: %s", ctls_[f].title);
    if (fn) fn();   // may destroy the window (then `this` is gone)
    if (g_tour != this || closing_) return;
    Kick();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

// ================================================================ input
bool Tour::Key(UINT vk, bool shift, bool ctrl) {
    if (closing_) return false;
    const int n = FocusCount();
    auto shown = [&] { Kick(); InvalidateRect(hwnd_, nullptr, FALSE); return true; };
    if (step_ == 0) {
        if (vk == VK_SPACE && ctrl == PreviewNeedsCtrl() && (ctrl || focus_ < 0)) { TogglePreview(); return shown(); }
        if (vk == VK_ESCAPE && open_) { TogglePreview(); return shown(); }
        if (vk == VK_DOWN || vk == VK_UP) { Browse(vk == VK_DOWN ? 1 : -1); return shown(); }
        if (open_ && vk != VK_RETURN && vk != VK_SPACE && vk != VK_TAB) {   // as in a real preview
            if (keys::Is(L"next", vk, ctrl, shift)) { Browse(1); return shown(); }
            if (keys::Is(L"prev", vk, ctrl, shift)) { Browse(-1); return shown(); }
        }
    } else if (step_ == 1 && vk != VK_ESCAPE && vk != VK_TAB && vk != VK_RETURN && vk != VK_LEFT && vk != VK_RIGHT && !(vk == VK_SPACE && focus_ >= 0)) {
        if (keys::Is(L"copy_file", vk, ctrl, shift)) { CopyOut(); return shown(); }
        if (editing_ && !saved_ && keys::Is(L"edit.save_as", vk, ctrl, shift)) { SaveCopy(); return shown(); }
        if (keys::Is(L"quick_edit", vk, ctrl, shift)) { StartEdit(); return shown(); }
    }
    switch (vk) {
    case VK_ESCAPE: Finish(L"skip"); return true;   // closes the tour only; Pluto keeps running
    case VK_TAB:
        focusVisible_ = true;
        if (n > 0) focus_ = focus_ < 0 ? (shift ? n - 1 : 0) : (focus_ + (shift ? n - 1 : 1)) % n;
        break;
    case VK_RETURN:
        if (focus_ >= 0) Activate(focus_);
        else Next();
        return true;
    case VK_SPACE:
        if (focus_ >= 0) { Activate(focus_); return true; }
        return false;
    case VK_LEFT: case VK_RIGHT:
        if (vk == VK_RIGHT) { if (step_ < kSteps - 1) Next(); }
        else Back();
        return true;
    default:
        return false;
    }
    SyncPeers();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

// One real (unpainted) button per control, in the Tab order, at the place where the control is drawn. The keyboard focus follows
// focus_, so a screen reader says where the user is; the parent keeps drawing and handling everything.
void Tour::SyncPeers() {
    if (!hwnd_ || closing_) return;
    struct Want { const wchar_t* label; const D2D1_RECT_F* r; };
    std::vector<Want> want;
    for (auto& c : ctls_) want.push_back({c.title, &c.btn.rect});
    for (int i = 0; i < 3; ++i) if (footShown_[i]) want.push_back({FootLabel(i), &foot_[i].rect});
    bool same = peers_.size() == want.size();
    for (size_t i = 0; same && i < want.size(); ++i) {
        wchar_t b[64] = L"";
        GetWindowTextW(peers_[i], b, 64);
        same = !wcscmp(b, want[i].label);
    }
    const HWND now = GetFocus();
    const bool ours = now == hwnd_ || (now && IsChild(hwnd_, now));
    if (!same) {
        if (ours) SetFocus(hwnd_);
        for (HWND h : peers_) DestroyWindow(h);
        peers_.clear();
        for (size_t i = 0; i < want.size(); ++i)
            if (HWND h = ui::CreateAccessibleButton(hwnd_, want[i].label, kPeerId + int(i))) peers_.push_back(h);
        if (peers_.size() != want.size()) { for (HWND h : peers_) DestroyWindow(h); peers_.clear(); return; }
    }
    for (size_t i = 0; i < want.size(); ++i) {
        const D2D1_RECT_F& r = *want[i].r;
        RECT to{LONG(r.left * scale_), LONG(r.top * scale_), LONG(r.right * scale_), LONG(r.bottom * scale_)}, at;
        GetWindowRect(peers_[i], &at);
        MapWindowPoints(nullptr, hwnd_, reinterpret_cast<POINT*>(&at), 2);
        if (!EqualRect(&to, &at) || !(GetWindowLongW(peers_[i], GWL_STYLE) & WS_VISIBLE))
            SetWindowPos(peers_[i], nullptr, to.left, to.top, to.right - to.left, to.bottom - to.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_SHOWWINDOW);
    }
    if (ours) {
        HWND to = focusVisible_ && focus_ >= 0 && focus_ < int(peers_.size()) ? peers_[focus_] : hwnd_;
        if (GetFocus() != to) SetFocus(to);
    }
}

void Tour::OnMouse(UINT msg, D2D1_POINT_2F pt) {
    if (msg == WM_LBUTTONDOWN && focusVisible_) { focusVisible_ = false; focus_ = -1; SyncPeers(); }
    for (int i = 0; i < 3; ++i) {
        if (!footShown_[i]) continue;
        if (foot_[i].Track(msg, pt)) {
            int idx = (int)ctls_.size();
            for (int k = 0; k < i; ++k) idx += footShown_[k];
            Activate(idx);
            return;
        }
    }
    bool on = false;   // a control is under the pointer
    for (int i = 0; i < (int)ctls_.size(); ++i) {
        on |= ctls_[i].btn.Hit(pt);
        if (ctls_[i].btn.Track(msg, pt)) { Activate(i); return; }
    }
    if (step_ == 0 && msg == WM_LBUTTONDOWN && !on) {
        if (!open_) {
            for (int i = 0; i < kCount; ++i)
                if (ui::InRect(SampleTile(i), pt)) { Pick(i); break; }
        }
    }
    if (step_ == 1) {
        if (msg == WM_LBUTTONDOWN && !on && !editing_ && ui::InRect(picture_, pt)) { dragging_ = true; drag_ = pt; }
        else if (msg == WM_MOUSEMOVE && dragging_) drag_ = pt;
        else if (msg == WM_LBUTTONUP && dragging_) {
            if (ui::InRect(target_, pt)) { dropFrom_ = pt; CopyOut(); copyT_ -= kFlyMs; }   // it is there already
            dragging_ = false;
        } else if (msg == WM_MOUSELEAVE) dragging_ = false;
    }
    Kick();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool Tour::ClickLabel(const std::wstring& label) {
    for (int i = 0; i < 3; ++i) {
        if (footShown_[i] && !_wcsicmp(label.c_str(), FootLabel(i))) {
            int idx = (int)ctls_.size();
            for (int k = 0; k < i; ++k) idx += footShown_[k];
            Activate(idx);
            return true;
        }
    }
    for (int i = 0; i < (int)ctls_.size(); ++i)
        if (!_wcsicmp(label.c_str(), ctls_[i].title)) { Activate(i); return true; }
    return false;
}

// ================================================================ painting
void Tour::Paint() {
    if (!EnsureTarget()) return;
    PaintTo(rt_.Get(), false);
    SyncPeers();
    if (animating_) Kick();
}

void Tour::PaintTo(ID2D1RenderTarget* rt, bool offscreen) {
    animating_ = false;
    // WIC test captures and HWND targets cannot share D2D resources.
    if (offscreen || !brand_ || artScale_ != scale_) {
        for (auto& bmp : samples_) bmp.Reset();
        artScale_ = scale_;
        brand_ = ui::LogoBitmap(rt, int(32 * scale_ + .5f));
    }
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    // Offscreen captures have no material behind them: the page colour stands in for it.
    rt->Clear(offscreen ? theme_.bg : theme_.page);
    ui::Painter p(rt, theme_, dw_.Get());
    LayoutFooter(p);

    // Step transition: the new step slides 16 DIP in from the side it comes from and fades in. A layer only while it runs.
    float k = float(std::clamp(Since(stepT0_) / kStepMs, 0.0, 1.0));
    float e = ui::EaseOut(k);
    ComPtr<ID2D1Layer> layer;
    if (k < 1) {
        animating_ = true;
        if (SUCCEEDED(rt->CreateLayer(nullptr, &layer)))
            rt->PushLayer(D2D1::LayerParameters(D2D1::RectF(0, 0, kW, kH - kFootH), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                D2D1::IdentityMatrix(), e), layer.Get());
    }
    rt->SetTransform(D2D1::Matrix3x2F::Translation(dir_ * (1 - e) * 16.f, 0));
    DrawStep(rt, p);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    if (layer) rt->PopLayer();
    DrawFooter(p);
    for (auto& b : foot_) animating_ |= b.hoverAnim.Running();
    for (auto& c : ctls_) animating_ |= c.btn.hoverAnim.Running();
    HRESULT hr = rt->EndDraw();
    if (offscreen || FAILED(hr)) {
        for (auto& bmp : samples_) bmp.Reset();
        brand_.Reset();
    }
    if (FAILED(hr) && rt == rt_.Get()) rt_.Reset();
}

void Tour::DrawStep(ID2D1RenderTarget* rt, ui::Painter& p) {
    if (brand_) rt->DrawBitmap(brand_.Get(), Rc(kPadX, kTopY, 32, 32));
    p.Text(L"Pluto", Rc(kPadX + 42, kTopY, 180, 32), 18, theme_.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    switch (step_) {
    case 0: DrawPreviewScene(rt, p); break;
    case 1: DrawUseScene(rt, p); break;
    default: DrawReady(rt, p); break;
    }
}

// One strong headline and one sentence. Returns the y under them.
float Tour::DrawHeading(ui::Painter& p, const std::wstring& headline, const std::wstring& body) {
    const Theme& th = theme_;
    float y = kTopY + 60;
    const bool two = p.MeasureText(headline, ui::Tok::Title, DWRITE_FONT_WEIGHT_SEMI_BOLD) > kColW - 4;
    p.Text(headline, Rc(kPadX, y, kColW, two ? 76.f : 38.f), ui::Tok::Title, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
    y += two ? 86.f : 48.f;
    p.Text(body, Rc(kPadX, y, kColW, 44), ui::Tok::Body, th.textDim, 0, DWRITE_FONT_WEIGHT_NORMAL, true);
    return y + (p.MeasureText(body, ui::Tok::Body) > kColW - 4 ? 56.f : 36.f);
}

static float KeyWidth(ui::Painter& p, const std::wstring& keys) {
    float w = 0;
    for (size_t a = 0; a < keys.size();) {
        size_t e = keys.find(L'+', a + 1);
        if (e == std::wstring::npos) e = keys.size();
        w += std::max(28.f, p.MeasureText(keys.substr(a, e - a), ui::Tok::Caption) + 18) + 4;
        a = e + 1;
    }
    return w;
}

// "Ctrl+Shift+S" as key caps. Returns the x after them.
float Tour::DrawKeys(ui::Painter& p, float x, float cy, const std::wstring& keys, bool down) {
    for (size_t i = 0; i < keys.size();) {
        size_t e = keys.find(L'+', i + 1);   // a lone "+" is a key itself
        if (e == std::wstring::npos) e = keys.size();
        const std::wstring k = keys.substr(i, e - i);
        const float w = std::max(28.f, p.MeasureText(k, ui::Tok::Caption) + 18);
        p.KeyCap(Rc(x, cy - 13 + (down ? 1.f : 0.f), w, 26), k, false, down);
        x += w + 4;
        i = e + 1;
    }
    return x;
}

void Tour::DrawSample(ID2D1RenderTarget* rt, ui::Painter& p, int i, const D2D1_RECT_F& r, float a) {
    const float w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 8 || h <= 8 || a <= 0) return;
    auto& bmp = samples_[i];
    if (!bmp) bmp = tour_art::Render(rt, i, scale_);
    if (bmp) {
        // Centre-crop to fill without distorting the sample.
        auto sz = bmp->GetSize();
        const float s = std::min(sz.width / w, sz.height / h);
        rt->DrawBitmap(bmp.Get(), r, a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                       Rc((sz.width - w * s) / 2, (sz.height - h * s) / 2, w * s, h * s));
    } else p.Glyph(kSamples[i].glyph, r, ui::Tok::IconLg, theme_.text);
    if (!i && h > 60) {
        float d = std::min(44.f, h * .36f);
        auto b = Rc((r.left + r.right - d) / 2, (r.top + r.bottom - d) / 2, d, d);
        p.FillRound(b, d / 2, Hex(0x101828, a * .65f));
        p.Glyph(ui::Icon::Play, b, d * .45f, Hex(0xFFFFFF, a));
    }
}

// Scene 1: a folder of samples. What the user does is ticked off on the left.
void Tour::DrawPreviewScene(ID2D1RenderTarget* rt, ui::Painter& p) {
    const Theme& th = theme_;
    const std::wstring key = PreviewKeyName(), next = keys::First(L"next");

    // The demonstration: Beach.jpg is selected, the key goes down, the preview grows, and goes away again.
    const double t = Since(demoT0_);
    if (demo_ && t >= kDemoMs) demo_ = false;
    int sel = sel_;
    float ks, grow;
    bool down = false;
    if (demo_) {
        animating_ = true;
        sel = t > 200 ? 1 : -1;
        ks = Seg(t, 200, 450);
        down = t >= 650 && t < 850;
        grow = Seg(t, 800, 1200) - Seg(t, 2100, 2400);
    } else {
        ks = Run(Since(selT_), 0, 120);
        const float k = Run(Since(openT_), 0, kGrowMs);
        grow = open_ ? k : openT_ > 0 ? 1 - k : 0;
        // Waiting for the key: it bobs twice after a file was selected, then rests.
        const double w = Since(selT_);
        if (sel_ >= 0 && !opened_ && w < 1600) { animating_ = true; down = (w > 500 && w < 700) || (w > 1300 && w < 1500); }
    }

    const float y = DrawHeading(p, L"Welcome to Pluto", L"Select a sample below and press the preview key. Try moving to the next file.");
    struct Step { const wchar_t* title; std::wstring shortcut; bool done; };
    Step steps[] = {{L"Select a sample", L"", picked_}, {L"Open a preview", key, opened_}, {L"Browse files", next.empty() ? L"Down" : next, browsed_}};
    for (int i = 0; i < 3; ++i) {
        const float top = y + 50 * i, cy = top + 25, x = kPadX;
        const auto& row = steps[i];
        const auto dot = Rc(x, cy - 12, 24, 24);
        if (i < 2) p.FillRound(Rc(x + 11, cy + 15, 2, 20), 1, th.controlStroke);
        p.FillRound(dot, 12, row.done ? th.accent : th.selection);
        if (row.done) p.Glyph(ui::Icon::Check, dot, 12, th.textOnAccent);
        else p.Text(std::to_wstring(i + 1), dot, ui::Tok::Caption, th.text, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.Text(row.title, Rc(x + 38, top, 136, 50), ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (i) DrawKeys(p, x + 182, cy, row.shortcut, i == 1 && down);
        else p.Text(L"Click a file on the right", Rc(x + 182, top, 188, 50), ui::Tok::Caption, th.textDim);
    }
    std::wstring tip = open_ ? L"Press " + key + L" again or Esc to close the preview." :
                       browsed_ ? L"Try this on your desktop or in File Explorer." :
                       L"Works with images, videos, PDFs, 3D models and more.";
    p.Text(tip, Rc(kPadX, y + 164, kColW, 40), ui::Tok::Body, th.textDim, 0, DWRITE_FONT_WEIGHT_NORMAL, true);

    const auto win = Rc(kStageX, kTopY, kStageW, kStageH);
    p.Card(win);
    D2D1_RECT_F icon{};
    if (grow < 1) {
        p.Glyph(ui::Icon::Folder, Rc(win.left + 20, win.top, 20, 48), ui::Tok::Icon, ui::FolderColor());
        p.Text(L"Sample files", Rc(win.left + 48, win.top, 200, 48), ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.Text(L"4 items", Rc(win.right - 104, win.top, 84, 48), ui::Tok::Caption, th.textDim, 2);
        for (int i = 0; i < kCount; ++i) {
            auto tile = SampleTile(i);
            auto art = Rc(tile.left + 8, tile.top + 6, 174, 94);
            if (i == sel) {
                icon = art;
                p.FillRound(tile, ui::Tok::Radius, ui::WithAlpha(th.selection, th.selection.a * ks));
                p.StrokeRound(tile, ui::Tok::Radius, ui::WithAlpha(th.accent, ks), 1.5f);
            }
            DrawSample(rt, p, i, art, 1);
            p.Text(kSamples[i].name, Rc(tile.left, tile.top + 100, 190, 30), ui::Tok::Caption, th.text, 1);
        }
    }
    // the key: a button for the mouse, too
    if (Control* c = Find(L"Preview the selected file")) {
        const auto action = (open_ ? L"Close preview   ·   " : L"Preview   ·   ") + key;
        const float w = std::max(156.f, p.MeasureText(action, ui::Tok::Body, DWRITE_FONT_WEIGHT_SEMI_BOLD) + 48), press = down || c->btn.pressed ? 1.f : 0.f;
        c->btn.rect = Rc(win.left + (kStageW - w) / 2, win.bottom - 50, w, 36);
        const D2D1_RECT_F r = D2D1::RectF(c->btn.rect.left, c->btn.rect.top + press, c->btn.rect.right, c->btn.rect.bottom + press);
        p.KeyCap(r, L"", c->btn.hover, press > 0);
        p.Text(action, r, ui::Tok::Body, th.text, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (focusVisible_ && focus_ == 0) p.FocusRing(c->btn.rect, ui::Tok::RadiusSm);
    }
    // the preview, out of its file
    if (grow > 0.001f && sel >= 0) {
        const D2D1_RECT_F w = Lerp(icon, Rc(win.left + 12, win.top + 12, kStageW - 24, 296), grow);
        const float a = std::min(1.f, grow * 1.6f), in = std::clamp((grow - .6f) / .4f, 0.f, 1.f);
        p.FillRound(D2D1::RectF(w.left - 1, w.top + 2, w.right + 1, w.bottom + 4), ui::Tok::Radius, D2D1::ColorF(0, 0, 0, .10f * a));
        p.FillRound(w, ui::Tok::Radius, ui::WithAlpha(th.flyout, a));
        p.StrokeRound(w, ui::Tok::Radius, ui::WithAlpha(th.flyoutStroke, th.flyoutStroke.a * a));
        const float bar = std::min(34.f, (w.bottom - w.top) * .14f);
        const D2D1_RECT_F body = D2D1::RectF(w.left + 8, w.top + bar, w.right - 8, w.bottom - 8);
        const float kb = !demo_ && from_ >= 0 ? Run(Since(browseT_), 0, 160) : 1.f;
        if (kb < 1) DrawSample(rt, p, from_, body, a);
        DrawSample(rt, p, sel, body, a * kb);
        if (in > 0) {
            p.Text(kSamples[sel].name, D2D1::RectF(w.left + 12, w.top, w.right - 90, w.top + bar), ui::Tok::Caption, ui::WithAlpha(th.text, in), 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            p.Text(kSamples[sel].info, D2D1::RectF(w.right - 110, w.top, w.right - 12, w.top + bar), ui::Tok::Caption, ui::WithAlpha(th.textDim, th.textDim.a * in), 2);
        }
    }
}

// Scene 2: a preview, and where its picture can go.
void Tour::DrawUseScene(ID2D1RenderTarget* rt, ui::Painter& p) {
    const Theme& th = theme_;
    const std::wstring copy = keys::First(L"copy_file"), edit = keys::First(L"quick_edit");
    float y = DrawHeading(p, L"Keep the original", L"Choose Quick Edit, then Save a copy. You can also drag the photo into the sample message.");
    struct { const wchar_t* control; const wchar_t* title; const wchar_t* text; const std::wstring& keys; bool done; wchar_t glyph; } rows[] = {
        {L"Copy the file", L"Drag or copy", copied_ ? L"Attached to the sample message" : L"Attach the photo to the message", copy, copied_, ui::Icon::Copy},
        {L"Quick Edit", L"Quick Edit", saved_ ? L"The original stays as it was" : editing_ ? L"Now choose Save a copy" : L"Crop, mark up or trim, then save a copy", edit, saved_, ui::Icon::Edit}};
    for (int i = 0; i < 2; ++i, y += 84) {
        Control* c = Find(rows[i].control);
        if (!c) continue;
        const D2D1_RECT_F r = c->btn.rect = Rc(kPadX, y, kColW, 76);
        p.Card(r);
        const float h = c->btn.hoverAnim.Value();
        if (h > 0 || c->btn.pressed) p.FillRound(r, ui::Tok::Radius, ui::WithAlpha(th.subtleHover, th.subtleHover.a * (c->btn.pressed ? 1.f : h)));
        const float cy = (r.top + r.bottom) / 2;
        if (rows[i].done) {
            p.FillRound(Rc(r.left + 15, cy - 11, 22, 22), 11, th.accent);
            p.Glyph(ui::Icon::Check, Rc(r.left + 15, cy - 11, 22, 22), 12.f, th.textOnAccent);
        } else p.Glyph(rows[i].glyph, Rc(r.left + 14, r.top, 24, 76), ui::Tok::IconLg, th.text);
        const float kw = KeyWidth(p, rows[i].keys);
        if (kw > 0) DrawKeys(p, r.right - 12 - kw, cy - 10, rows[i].keys);
        p.Text(rows[i].title, D2D1::RectF(r.left + 52, r.top + 16, r.right - 20 - kw, r.top + 38), ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.Text(rows[i].text, D2D1::RectF(r.left + 52, r.top + 38, r.right - 16, r.top + 60), ui::Tok::Caption, th.textDim);
        if (focusVisible_ && focus_ == i) p.FocusRing(r, ui::Tok::Radius);
    }
    p.Text(L"This demo leaves your files and clipboard untouched.", Rc(kPadX, y, kColW, 36), ui::Tok::Caption, th.textDim, 0, DWRITE_FONT_WEIGHT_NORMAL, true);

    // the preview (or Quick Edit)
    const float ink = editing_ ? Run(Since(editT_), 0, kInkMs) : 0;
    const D2D1_RECT_F f = Rc(kStageX, kTopY + 26, 244, kStageH - 52);
    p.FillRound(f, ui::Tok::Radius, th.flyout);
    p.StrokeRound(f, ui::Tok::Radius, th.flyoutStroke);
    p.Text(editing_ ? L"Quick Edit" : L"Beach.jpg", D2D1::RectF(f.left + 14, f.top, f.right - 90, f.top + 40), ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    p.Text(editing_ ? L"Beach.jpg" : L"2400 \u00d7 1600", D2D1::RectF(f.right - 110, f.top, f.right - 14, f.top + 40), ui::Tok::Caption, th.textDim, 2);
    picture_ = D2D1::RectF(f.left + 10, f.top + 40, f.right - 10, f.bottom - 54);
    DrawSample(rt, p, 1, picture_, dragging_ ? .55f : 1.f);
    // Show the edit in both places. A hand-drawn ring around the boat
    // follows the same centre crop as the preview and the saved thumbnail.
    auto mark = [&](D2D1_RECT_F r, float t) {
        const float w = r.right - r.left, h = r.bottom - r.top;
        const float s = std::max(w / 400, h / 224);
        auto point = [&](float k) {
            float a = k * 6.68f - 1.2f;
            return D2D1::Point2F(r.left + w / 2 + s * (46 * std::cos(a) - 14),
                                r.top + h / 2 + s * (36 * std::sin(a) + 29 - 6 * std::cos(a) + k * 4));
        };
        auto last = point(0);
        for (int i = 1; i <= 42 && t > (i - 1) / 42.f; ++i) {
            auto q = point(std::min(i / 42.f, t));
            rt->DrawLine(last, q, p.Brush(Hex(0xFFFFFF)), std::max(1.5f, 3.2f * s));
            last = q;
        }
    };
    if (ink > 0) mark(picture_, ink);
    if (Control* c = Find(L"Save a copy")) {
        const float w = p.TextButtonWidth(c->title, ui::Icon::SaveAs);
        c->btn.rect = Rc(f.right - 10 - w, f.bottom - 43, w, ui::Tok::Ctl);
        c->btn.focused = focusVisible_ && focus_ == 2;
        p.TextButton(c->btn, c->title, ui::BtnKind::Secondary, ui::Icon::SaveAs);
    } else {
        p.Text(saved_ && editing_ ? L"Copy saved" : dragging_ ? L"Drop it in the message" : L"Drag this photo  →",
               D2D1::RectF(f.left, f.bottom - 52, f.right, f.bottom - 6), ui::Tok::Body, th.textDim, 1);
    }

    // where it goes: a message, or the folder
    const D2D1_RECT_F m = target_ = Rc(kStageX + 260, kTopY + 62, kStageW - 260, kStageH - 124);
    const bool over = dragging_ && ui::InRect(m, drag_);
    p.Card(m);
    if (over) p.StrokeRound(D2D1::RectF(m.left + 1, m.top + 1, m.right - 1, m.bottom - 1), ui::Tok::Radius - 1, th.accent, 2.f);
    p.Glyph(editing_ ? ui::Icon::Folder : 0xE715, Rc(m.left + 14, m.top, 20, 42), 16, editing_ ? ui::FolderColor() : th.textDim);
    p.Text(editing_ ? L"Sample files" : L"Message", Rc(m.left + 42, m.top, 100, 42), ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    p.Divider(m.left + 1, m.right - 1, m.top + 42);
    if (editing_) {
        const float k = saved_ ? Run(Since(saveT_), 0, 220) : 0;
        for (int i = 0; i < (k > 0 ? 2 : 1); ++i) {
            float y = m.top + 54 + i * (90 + 8 * k);
            auto img = Rc(m.left + 18, y, 112, 62);
            DrawSample(rt, p, 1, img, i ? k : 1);
            if (i) mark(img, k);
            p.Text(i ? L"Beach (edited).jpg" : L"Beach.jpg", Rc(m.left + 4, y + 62, 140, 24), ui::Tok::Caption, th.text, 1);
        }
        if (!saved_) p.Text(L"Save a copy to keep the original.", Rc(m.left + 14, m.top + 148, 120, 64),
                            ui::Tok::Caption, th.textDim, 1, DWRITE_FONT_WEIGHT_NORMAL, true);
    } else {
        p.FillRound(Rc(m.left + 10, m.top + 56, 128, 34), 12, th.subtleHover);
        p.Text(L"Send the photo?", Rc(m.left + 10, m.top + 56, 128, 34), ui::Tok::Caption, th.text, 1);
        const auto slot = Rc(m.left + 16, m.top + 112, 116, 84);
        const float k = copied_ ? Run(Since(copyT_), 0, kFlyMs) : 0;
        if (k >= 1) {
            DrawSample(rt, p, 1, slot, 1);
            p.Text(L"Beach.jpg", Rc(slot.left, slot.bottom + 4, 116, 22), ui::Tok::Caption, th.textDim, 1);
        } else {
            p.FillRound(slot, ui::Tok::Radius, over ? th.selection : th.subtleHover);
            p.StrokeRound(slot, ui::Tok::Radius, over ? th.accent : th.controlStroke);
            p.Glyph(0xE723, Rc(slot.left, slot.top + 12, 116, 32), 20, th.textDim);
            p.Text(L"Drop here", Rc(slot.left, slot.top + 44, 116, 24), ui::Tok::Body, th.text, 1);
            if (copied_) DrawSample(rt, p, 1, Lerp(Rc(dropFrom_.x - 60, dropFrom_.y - 40, 120, 80), slot, k), .9f);
        }
    }
    if (dragging_) DrawSample(rt, p, 1, Rc(drag_.x - 48, drag_.y - 32, 96, 64), .85f);
}

// Scene 3: what to remember, and the ways on.
void Tour::DrawReady(ID2D1RenderTarget* rt, ui::Painter& p) {
    const Theme& th = theme_;
    const std::wstring key = PreviewKeyName();
    float y = DrawHeading(p, L"You're ready", L"Select a file in File Explorer and press " + key + L". Pluto stays near the clock.");
    if (Control* c = Find(L"Open Settings")) {
        const float w = p.TextButtonWidth(c->title, ui::Icon::Settings);
        c->btn.rect = Rc(kPadX, y + 4, w, ui::Tok::Ctl);
        c->btn.focused = focusVisible_ && focus_ == 0;
        p.TextButton(c->btn, c->title, ui::BtnKind::Secondary, ui::Icon::Settings);
        if (Control* g = Find(L"Open the Guide")) {
            g->btn.rect = Rc(kPadX + w + ui::Tok::S5, y + 8, p.MeasureText(g->title, ui::Tok::Body) + 4, 24);
            DrawLink(p, *g, focusVisible_ && focus_ == 1);
        }
    }
    p.Divider(kPadX, kPadX + kColW, y + 78);
    p.Text(L"Need a refresher?", Rc(kPadX, y + 98, kColW, 24), ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    p.Text(L"Use the Guide for editing and recovery. Replay this tour from the tray menu.", Rc(kPadX, y + 126, kColW, 44),
           ui::Tok::Body, th.textDim, 0, DWRITE_FONT_WEIGHT_NORMAL, true);

    const auto card = Rc(kStageX, kTopY, kStageW, kStageH);
    p.Card(card);
    DrawSample(rt, p, 3, Rc(card.left + 12, card.top + 12, kStageW - 24, 106), 1);
    p.Text(L"Keyboard shortcuts", Rc(card.left + 24, card.top + 128, kStageW - 48, 40), 18, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    struct { const wchar_t* text; std::wstring keys; } rows[] = {{L"Preview a file", key}, {L"Copy the file", keys::First(L"copy_file")},
                                                                  {L"Quick Edit", keys::First(L"quick_edit")}, {L"Find a quick action", keys::First(L"quick.search")}};
    float ry = card.top + 172;
    for (auto& r : rows) {
        float kw = !r.keys.empty() ? KeyWidth(p, r.keys) : 0;
        p.Divider(card.left + 24, card.right - 24, ry);
        float offset = std::min(14.f, kw * .05f) * (1 - Run(Since(stepT0_), 80, 280));
        if (kw > 0) DrawKeys(p, card.right - 20 - kw + offset, ry + 24, r.keys);
        else p.Text(L"Unassigned", Rc(card.right - 134, ry, 110, 48), ui::Tok::Caption, th.textDim, 2);
        p.Text(r.text, Rc(card.left + 24, ry, kStageW - 60 - std::max(kw, 90.f), 48), ui::Tok::Body, th.text);
        ry += 48;
    }
}

// A quiet text link (accent text, underline on hover / focus) - never a competing button.
void Tour::DrawLink(ui::Painter& p, Control& c, bool focused) {
    const Theme& th = theme_;
    const float size = ui::Tok::Body;
    D2D1_RECT_F r = c.btn.rect;
    float h = c.btn.hoverAnim.Value();
    D2D1_COLOR_F col = c.btn.pressed ? th.accentPressed : h > 0.5f ? th.accentHover : th.accent;
    float w = p.Text(c.title, r, size, col);
    if (h > 0.01f || focused) p.FillRound(D2D1::RectF(r.left, r.bottom - 4, r.left + w, r.bottom - 3), 0, ui::WithAlpha(col, focused ? 1.f : h));
    if (focused) p.FocusRing(D2D1::RectF(r.left - 4, r.top - 2, r.left + w + 4, r.bottom + 2), ui::Tok::RadiusSm);
}

void Tour::DrawFooter(ui::Painter& p) {
    const Theme& th = theme_;
    float y = kH - kFootH;
    p.FillRound(D2D1::RectF(0, y, kW, kH), 0, th.layer);
    p.Divider(0, kW, y);
    for (int i = 0; i < kSteps; ++i)
        p.FillRound(Rc(24.f + 28 * i, y + kFootH / 2 - 2, 22, 4), 2, i <= step_ ? th.accent : th.controlStroke);
    p.Text(Format(L"%d of %d", step_ + 1, kSteps), Rc(120, y, 120, kFootH), ui::Tok::Caption, th.textDim);
    ui::BtnKind kinds[3] = {ui::BtnKind::Subtle, ui::BtnKind::Secondary, ui::BtnKind::Primary};   // the primary is the only saturated one
    int idx = (int)ctls_.size();
    for (int i = 0; i < 3; ++i) {
        if (!footShown_[i]) continue;
        foot_[i].focused = focusVisible_ && focus_ == idx;
        p.TextButton(foot_[i], FootLabel(i), kinds[i]);
        if (foot_[i].focused) p.FocusRing(foot_[i].rect, ui::Tok::RadiusSm);
        ++idx;
    }
}

// ================================================================ capture (tests)
bool Tour::SavePng(const std::wstring& path) {
    UINT w = UINT(kW * scale_ + .5f), h = UINT(kH * scale_ + .5f);
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)) ||
        FAILED(d2d_->CreateWicBitmapRenderTarget(bmp.Get(), D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                   D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * scale_, 96.f * scale_), &rt)))
        return false;
    bool anim = animating_;
    PaintTo(rt.Get(), true);
    animating_ = anim;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fe;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    return SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(enc->CreateNewFrame(&fe, nullptr)) && SUCCEEDED(fe->Initialize(nullptr)) && SUCCEEDED(fe->SetSize(w, h)) &&
           SUCCEEDED(fe->SetPixelFormat(&pf)) && SUCCEEDED(fe->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(fe->Commit()) &&
           SUCCEEDED(enc->Commit());
}

// ================================================================ window procedure
LRESULT CALLBACK Tour::Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    Tour* self = nullptr;
    if (m == WM_NCCREATE) {
        self = static_cast<Tour*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        self->hwnd_ = h;
    } else {
        self = reinterpret_cast<Tour*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    }
    if (!self) return DefWindowProcW(h, m, w, l);
    return self->OnMsg(m, w, l);
}

LRESULT Tour::OnMsg(UINT m, WPARAM w, LPARAM l) {
    HWND h = hwnd_;
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        Paint();
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (rt_) rt_->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
        return 0;
    case WM_DPICHANGED: {
        const RECT* r = reinterpret_cast<const RECT*>(l);
        Fit(HIWORD(w), MonitorFromRect(r, MONITOR_DEFAULTTONEAREST));
        rt_.Reset();
        brand_.Reset();
        RECT c{0, 0, LONG(kW * scale_ + .5f), LONG(kH * scale_ + .5f)};
        AdjustWindowRectExForDpi(&c, GetWindowLongW(h, GWL_STYLE), FALSE, 0, HIWORD(w));
        SetWindowPos(h, nullptr, r->left, r->top, c.right - c.left, c.bottom - c.top, SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (!tracking_) { TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0}; TrackMouseEvent(&t); tracking_ = true; }
        OnMouse(m, D2D1::Point2F(GET_X_LPARAM(l) / scale_, GET_Y_LPARAM(l) / scale_));
        return 0;
    case WM_MOUSELEAVE:
        tracking_ = false;
        OnMouse(m, D2D1::Point2F(-1e6f, -1e6f));
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        SetCapture(h);
        OnMouse(WM_LBUTTONDOWN, D2D1::Point2F(GET_X_LPARAM(l) / scale_, GET_Y_LPARAM(l) / scale_));
        return 0;
    case WM_LBUTTONUP:
        if (GetCapture() == h) ReleaseCapture();
        OnMouse(m, D2D1::Point2F(GET_X_LPARAM(l) / scale_, GET_Y_LPARAM(l) / scale_));
        return 0;
    case WM_KEYDOWN:
        if ((w == VK_SPACE || w == VK_RETURN) && (l & (1 << 30))) return 0;   // held down: one press, one change
        if (Key((UINT)w, GetKeyState(VK_SHIFT) < 0, GetKeyState(VK_CONTROL) < 0)) return 0;
        break;
    case WM_CHAR:
        return 0;   // Space / Enter were handled as keys
    case WM_COMMAND:   // later: the button that sent this may go away
        if (l && LOWORD(w) >= kPeerId && HIWORD(w) == BN_CLICKED) PostMessageW(h, kMsgActivate, LOWORD(w) - kPeerId, l);
        return 0;
    case kMsgActivate:
        if (int(w) < int(peers_.size()) && peers_[w] == reinterpret_cast<HWND>(l)) { focus_ = focusVisible_ ? int(w) : focus_; Activate(int(w)); }
        return 0;
    case WM_TIMER:
        if (w == kTimerAnim) {
            if (animating_) InvalidateRect(h, nullptr, FALSE);
            else { ui::KillFrameTimer(h, kTimerAnim); timerOn_ = false; }
            return 0;
        }
        break;
    case WM_SETTINGCHANGE: case WM_DWMCOLORIZATIONCOLORCHANGED: case WM_SYSCOLORCHANGE: case WM_POWERBROADCAST:
        if (ui::IsLookChange(m, w, l)) ReTheme();
        break;
    case WM_CLOSE:
        Finish(L"closed");
        return 0;
    case WM_NCDESTROY: {
        LRESULT r = DefWindowProcW(h, m, w, l);
        ui::KillFrameTimer(h, kTimerAnim);
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        hwnd_ = nullptr;
        bool startup = startup_;
        if (g_tour == this) g_tour = nullptr;
        delete this;
        detail::OnWelcomeTourClosed(startup);
        return r;
    }
    }
    if (m == ui::LookChangedMessage()) { ReTheme(); return 0; }
    return DefWindowProcW(h, m, w, l);
}

void OpenTour(bool startup) {
    if (g_tour && g_tour->Hwnd()) {
        if (!startup) g_tour->Restart();   // asked for again: from the first step, in the same window
        if (!detail::AppWindowTestMode()) { ShowWindow(g_tour->Hwnd(), SW_SHOWNORMAL); SetForegroundWindow(g_tour->Hwnd()); }
        return;
    }
    // Seen: written when it opens, so a crash during the tour never shows it again and again.
    if (CfgStr(L"onboarded", L"").empty()) CfgSet(L"onboarded", L"1");
    auto* t = new Tour(startup);
    if (!t->Create()) { Log(L"tour: could not create the window"); delete t; return; }
    g_tour = t;
    Log(L"tour: opened (%s)", startup ? L"first start" : L"asked for");
    t->Show();
}

} // namespace

// ================================================================ public
void OpenWelcomeTour() { OpenTour(false); }

void StartupWelcome(int want) {
    bool seen = !CfgStr(L"onboarded", L"").empty();
    if (want < 0) {   // the setup's "Start the welcome tour" was unchecked
        if (!seen) CfgSet(L"onboarded", L"1");
        return;
    }
    if (want > 0 || !seen) OpenTour(true);
}

namespace detail {
HWND WelcomeTourWindow() { return g_tour ? g_tour->Hwnd() : nullptr; }
int WelcomeTourStep() { return g_tour ? g_tour->Step() : -1; }
bool WelcomeTourKey(UINT vk, bool shift, bool ctrl) { return g_tour && g_tour->Key(vk, shift, ctrl); }
bool WelcomeTourMoving() { return g_tour && g_tour->Moving(); }
std::wstring WelcomeTourState() { return g_tour ? g_tour->State() : L""; }
void WelcomeTourMouse(UINT msg, float x, float y) { if (g_tour) g_tour->Mouse(msg, x, y); }
bool WelcomeTourSavePng(const std::wstring& png) { return g_tour && g_tour->SavePng(png); }
bool WelcomeTourClick(const std::wstring& label) { return g_tour && g_tour->ClickLabel(label); }
void WelcomeTourGoTo(int step) { if (g_tour) g_tour->GoTo(step, step >= g_tour->Step() ? 1 : -1); }
} // namespace detail

} // namespace glimpse::tray
