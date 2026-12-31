#include <mutex>
// Pluto - AppWindow (Settings / Guide base): layout, painting, input. See tray_window.h.
#include "tray/tray_window.h"
#include "core/config.h"
#include "core/menu.h"
#include "core/util.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <tuple>

namespace glimpse::tray {

namespace {

constexpr float kNavW = 248.f;        // navigation pane width (DIP)
constexpr float kNavTop = 8.f;
constexpr float kNavItemH = 36.f, kNavChildH = 34.f, kNavGap = 3.f;
constexpr float kHeaderH = 84.f;      // fixed page title band
constexpr float kPadR = 36.f;         // right page margin (room for the scrollbar)
constexpr float kMaxW = 1000.f;       // cards stop growing here (like Windows Settings)
constexpr float kWheelStep = 96.f;
constexpr UINT_PTR kTimerAnim = 1, kTimerRevert = 2;
constexpr UINT WM_APP_REBUILD = WM_APP + 1, WM_APP_CALL = WM_APP + 2;
// Card geometry (one set of numbers for every card, from ui::Tok). Settings, Guide and PlutoSetup share them.
constexpr float kPadX = ui::Tok::S4;              // 16: card padding left / right
constexpr float kIconW = 24;                      // icon column (glyph 18) at kPadX
constexpr float kTextL = kPadX + kIconW + ui::Tok::S4;   // 56: text column when there's an icon
// Leading icons / status dots / step badges (DESIGN.md "Icons"): always centred on their card, like Windows 11 Settings,
// in the same 24 DIP column at kPadX, at Tok::IconLg.
constexpr float kCtlH = 32;                       // dropdowns, text buttons, search box
constexpr float kBtnMinW = 120, kBtnGap = ui::Tok::S2, kBtnIcon = 14;   // kBtnIcon: room for an icon beside a button's text
constexpr float kCoffeeH = 48, kCoffeeW = kCoffeeH * 1090 / 306;   // the "Buy me a coffee" picture keeps its shape
constexpr float kCtlGap = ui::Tok::S5;            // between the text column and the control
constexpr float kSwatch = 28;                     // colour circle (hit area; the disc is 24)
constexpr float kProgressH = ui::Tok::S3;         // room for a Row's progress bar under its text

bool g_testMode = false;
std::mutex g_testLogMutex;
std::wstring g_testLog;
std::vector<AppWindow*> g_windows;

D2D1_COLOR_F Rgb(uint32_t rgb, float a = 1.f) {
    return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}
bool FontExists(IDWriteFactory* dw, const wchar_t* family) {
    ComPtr<IDWriteFontCollection> fc;
    if (!dw || FAILED(dw->GetSystemFontCollection(&fc))) return false;
    UINT32 i; BOOL exists = FALSE;
    fc->FindFamilyName(family, &i, &exists);
    return exists != FALSE;
}
bool IsCard(Block::Kind k) {
    return k == Block::Row || k == Block::TextCard || k == Block::Chips || k == Block::Keys || k == Block::Hero;
}
// Rows and text cards that follow each other are one card with separator lines, like the lists of the Guide and the setup.
bool Groups(Block::Kind k) { return k == Block::Row || k == Block::TextCard; }
float Spacing(const Block& prev, const Block& cur) {
    using namespace ui::Tok;
    if (cur.kind == Block::Gap || prev.kind == Block::Gap) return 0;
    if (cur.kind == Block::Section) return S5 + S1;                       // 28: a new group
    if (prev.kind == Block::Section) return S2;
    if (Groups(prev.kind) && Groups(cur.kind)) return 0;                  // one card with separators
    if (IsCard(prev.kind) && IsCard(cur.kind)) return S2;
    if (cur.kind == Block::Search || prev.kind == Block::Search) return S3;
    if (cur.kind == Block::Buttons) return S3;
    if (prev.kind == Block::Buttons) return S4;
    if (prev.kind == Block::Para && IsCard(cur.kind)) return S3;
    if (IsCard(prev.kind) && cur.kind == Block::Para) return S4;
    return S3;
}
D2D1_COLOR_F DotColor(int dot, const Theme& t) {
    switch (dot) {
    case Block::DotOk: return t.success;
    case Block::DotBad: return t.critical;
    case Block::DotWarn: return t.caution;
    default: return t.textDim;
    }
}
D2D1_RECT_F Inflate(D2D1_RECT_F r, float d) { return {r.left - d, r.top - d, r.right + d, r.bottom + d}; }
D2D1_RECT_F Offset(D2D1_RECT_F r, float dy) { return {r.left, r.top + dy, r.right, r.bottom + dy}; }

} // namespace

// ================================================================ detail helpers
namespace detail {

Theme LoadAppTheme(IDWriteFactory* dw, bool backdrop) {
    return ui::MakeTheme(AppUsesDark(), dw, backdrop);
}

void SetAppWindowTestMode(bool on) { g_testMode = on; }
bool AppWindowTestMode() { return g_testMode; }
void TestLog(const std::wstring& s) {
    std::lock_guard lock(g_testLogMutex);
    if (!g_testLog.empty()) g_testLog += L"\n";
    g_testLog += s;
}
std::wstring TakeTestLog() { std::lock_guard lock(g_testLogMutex); std::wstring s; s.swap(g_testLog); return s; }

void OpenFolder(const std::wstring& path) {
    if (g_testMode) { TestLog(L"open folder: " + path); return; }
    CreateDirectoryW(path.c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void OpenUrl(const std::wstring& url) {
    if (g_testMode) { TestLog(L"open url: " + url); return; }
    ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

} // namespace detail

// ================================================================ Block / PageBuilder
bool Block::Focusable() const {
    if (!enabled) return false;
    if (kind == Buttons) return !labels.empty();
    if (kind == Search) return true;
    if (kind == Hero) return ctl != None;
    return kind == Row && ctl != None;
}

Block& PageBuilder::Add(Block::Kind k) {
    out_.push_back(std::make_unique<Block>());
    out_.back()->kind = k;
    return *out_.back();
}
Block& PageBuilder::Title(const std::wstring& title, const std::wstring& parent) {
    Block& b = Add(Block::Title);
    b.title = title; b.text = parent; b.value = -1;
    return b;
}
Block& PageBuilder::Section(const std::wstring& title) { Block& b = Add(Block::Section); b.title = title; return b; }
Block& PageBuilder::Para(const std::wstring& text, bool dim) { Block& b = Add(Block::Para); b.text = text; b.dim = dim; return b; }
Block& PageBuilder::Toggle(wchar_t icon, const std::wstring& title, const std::wstring& desc, bool on, std::function<void(bool)> f) {
    Block& b = Add(Block::Row);
    b.ctl = Block::Toggle; b.icon = icon; b.title = title; b.text = desc;
    b.toggle.on = on; b.toggle.knob.Jump(on ? 1.f : 0.f);
    b.onToggle = std::move(f);
    return b;
}
Block& PageBuilder::Dropdown(wchar_t icon, const std::wstring& title, const std::wstring& desc, std::vector<std::wstring> options,
                             int sel, std::function<void(int)> f) {
    Block& b = Add(Block::Row);
    b.ctl = Block::Dropdown; b.icon = icon; b.title = title; b.text = desc;
    b.options = std::move(options); b.sel = std::clamp(sel, 0, std::max(0, (int)b.options.size() - 1));
    b.btns.resize(1);
    b.onSelect = std::move(f);
    return b;
}
Block& PageBuilder::Slider(wchar_t icon, const std::wstring& title, const std::wstring& desc, int vmin, int vmax, int step, int value,
                           std::function<std::wstring(int)> valueText, std::function<void(int)> f) {
    Block& b = Add(Block::Row);
    b.ctl = Block::Slider; b.icon = icon; b.title = title; b.text = desc;
    b.vmin = vmin; b.vmax = std::max(vmin + 1, vmax); b.step = std::max(1, step);
    b.value = std::clamp(value, b.vmin, b.vmax);
    b.slider.value = float(b.value - b.vmin) / float(b.vmax - b.vmin);
    b.valueText = std::move(valueText);
    b.onSlide = std::move(f);
    return b;
}
Block& PageBuilder::Button(wchar_t icon, const std::wstring& title, const std::wstring& desc, const std::wstring& button,
                           std::function<void()> f, bool accent) {
    Block& b = Add(Block::Row);
    b.ctl = Block::Button; b.icon = icon; b.title = title; b.text = desc; b.buttonText = button; b.accent = accent;
    b.btns.resize(1);
    b.onClick = std::move(f);
    return b;
}
Block& PageBuilder::Link(wchar_t icon, const std::wstring& title, const std::wstring& desc, std::function<void()> f, bool external) {
    Block& b = Add(Block::Row);
    b.ctl = external ? Block::External : Block::Link; b.icon = icon; b.title = title; b.text = desc;
    b.btns.resize(1);
    b.onClick = std::move(f);
    return b;
}
Block& PageBuilder::Info(wchar_t icon, const std::wstring& title, const std::wstring& desc) {
    Block& b = Add(Block::Row);
    b.icon = icon; b.title = title; b.text = desc;
    return b;
}
Block& PageBuilder::TextCard(wchar_t icon, const std::wstring& title, const std::wstring& body) {
    Block& b = Add(Block::TextCard);
    b.icon = icon; b.title = title; b.text = body;
    return b;
}
Block& PageBuilder::Step(int number, const std::wstring& title, const std::wstring& body) {
    Block& b = Add(Block::TextCard);
    b.badge = std::to_wstring(number); b.title = title; b.text = body;
    return b;
}
Block& PageBuilder::Chips(const std::wstring& title, std::vector<std::wstring> items, bool mono, const std::wstring& note) {
    Block& b = Add(Block::Chips);
    b.title = title; b.chips = std::move(items); b.mono = mono; b.note = note;
    return b;
}
Block& PageBuilder::Keys(std::vector<std::pair<std::vector<std::wstring>, std::wstring>> rows) {
    Block& b = Add(Block::Keys);
    b.keys = std::move(rows);
    return b;
}
Block& PageBuilder::Hero(const std::wstring& title, const std::wstring& subtitle, const std::wstring& text, std::function<void()> coffee) {
    Block& b = Add(Block::Hero);
    b.title = title; b.note = subtitle; b.text = text;
    if (coffee) { b.ctl = Block::Button; b.btns.resize(1); b.onClick = std::move(coffee); }
    return b;
}
void PageBuilder::EvenButtons() {
    for (auto& b : out_) b->even = b->kind == Block::Row && b->ctl == Block::Button;
}
Block& PageBuilder::Buttons(std::vector<std::pair<std::wstring, std::function<void()>>> buttons) {
    Block& b = Add(Block::Buttons);
    for (auto& [label, f] : buttons) { b.labels.push_back(label); b.clicks.push_back(f); }
    b.btns.resize(b.labels.size());
    return b;
}
Block& PageBuilder::Gap(float h) { Block& b = Add(Block::Gap); b.gap = h; return b; }
Block& PageBuilder::Shortcut(const std::wstring& label, const std::wstring& desc, std::vector<std::wstring> chips,
                             std::vector<std::wstring> buttons, bool showAdd, std::function<void(int, int)> f) {
    Block& b = Add(Block::Row);
    b.ctl = Block::Shortcut; b.title = label; b.text = desc;
    b.chips = std::move(chips); b.labels = std::move(buttons); b.showAdd = showAdd;
    b.parts.push_back({Block::PartRow, 0});
    for (int i = 0; i < (int)b.chips.size(); ++i) { b.parts.push_back({Block::PartChip, i}); b.parts.push_back({Block::PartChipX, i}); }
    if (showAdd) b.parts.push_back({Block::PartAdd, 0});
    for (int i = 0; i < (int)b.labels.size(); ++i) b.parts.push_back({Block::PartLabel, i});
    b.btns.resize(b.parts.size());
    b.onPart = std::move(f);
    return b;
}
Block& PageBuilder::Search(const std::wstring& placeholder, const std::wstring& text, std::function<void(const std::wstring&)> f) {
    Block& b = Add(Block::Search);
    b.title = placeholder; b.text = text;
    b.btns.resize(1);
    b.onText = std::move(f);
    return b;
}

Block& PageBuilder::Field(const std::wstring& placeholder, const std::wstring& text, std::function<void(const std::wstring&)> f) {
    Block& b = Search(placeholder, text, std::move(f));
    b.icon = 0xE70F;   // marks a plain field (see Block::Search)
    return b;
}
Block& PageBuilder::Swatches(wchar_t icon, const std::wstring& title, const std::wstring& desc, std::vector<std::wstring> names,
                             std::vector<UINT32> colors, int sel, std::function<void(int)> f) {
    Block& b = Add(Block::Row);
    b.ctl = Block::Swatches; b.icon = icon; b.title = title; b.text = desc;
    b.labels = std::move(names); b.colors = std::move(colors); b.sel = sel;
    b.colors.resize(b.labels.size());
    b.btns.resize(b.labels.size());
    for (size_t i = 0; i < b.labels.size(); ++i) {
        int idx = (int)i;
        b.clicks.push_back([f, idx] { if (f) f(idx); });
    }
    return b;
}

Block& PageBuilder::Status(int dot, const std::wstring& title, const std::wstring& status, const std::wstring& desc,
                           std::vector<std::pair<std::wstring, std::function<void()>>> actions) {
    Block& b = Add(Block::Row);
    b.dot = dot; b.title = title; b.status = status; b.text = desc;
    if (!actions.empty()) {
        b.ctl = Block::Actions;
        for (auto& [label, f] : actions) { b.labels.push_back(label); b.clicks.push_back(f); }
        b.btns.resize(b.labels.size());
    }
    return b;
}

// ================================================================ AppWindow: lifetime
AppWindow::~AppWindow() {
    g_windows.erase(std::remove(g_windows.begin(), g_windows.end(), this), g_windows.end());
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        DestroyWindow(h);
    }
}

void AppWindow::ReThemeAll() {
    for (auto* w : g_windows) w->ReTheme();
}

// The scale of a page: the monitor's, times Windows' text size as far as the smallest window still fits the screen.
constexpr SIZE kMinDip{780, 520};
static float PageScale(HMONITOR mon, UINT dpi) {
    const float s = dpi / 96.f;
    MONITORINFO mi{sizeof mi};
    if (!GetMonitorInfoW(mon, &mi)) return s;
    const float room = std::min((mi.rcWork.right - mi.rcWork.left) / (kMinDip.cx * s), (mi.rcWork.bottom - mi.rcWork.top) / (kMinDip.cy * s));
    return s * std::clamp(room, 1.f, ui::TextScale());
}

bool AppWindow::Create() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    if (!GetClassInfoExW(inst, ClassName(), &wc)) {
        wc = WNDCLASSEXW{sizeof wc};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = WndProcStatic;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        wc.lpszClassName = ClassName();
        if (!RegisterClassExW(&wc)) return false;
    }
    if (!d2d_ && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf()))) return false;
    if (!dw_ && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                           reinterpret_cast<IUnknown**>(dw_.GetAddressOf())))) return false;
    theme_ = detail::LoadAppTheme(dw_.Get(), true);
    softwareRender_ = CfgBool(L"software_render", false);

    // Centre on the monitor under the cursor, at that monitor's DPI.
    POINT cur{}; GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof mi}; GetMonitorInfoW(mon, &mi);
    UINT mdx = 96, mdy = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE sh = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        if (auto f = (GetDpiForMonitorFn)GetProcAddress(sh, "GetDpiForMonitor")) f(mon, 0, &mdx, &mdy);
    if (TestScale() > 0) mdx = UINT(TestScale() * 96);
    float s = PageScale(mon, mdx);
    SIZE sz = DefaultSizeDip();
    RECT wa = mi.rcWork;
    int w = std::min(int(sz.cx * s), int(wa.right - wa.left) - 40);
    int h = std::min(int(sz.cy * s), int(wa.bottom - wa.top) - 40);
    int x = wa.left + (wa.right - wa.left - w) / 2, y = wa.top + (wa.bottom - wa.top - h) / 2;

    hwnd_ = CreateWindowExW(0, ClassName(), WindowTitle(), WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, inst, this);
    if (!hwnd_) return false;
    dpi_ = TestScale() > 0 ? UINT(TestScale() * 96) : GetDpiForWindow(hwnd_);
    dpi_ = UINT(std::lround(PageScale(mon, dpi_) * 96));   // the drawing surface uses it too
    scale_ = dpi_ / 96.f;
    ApplyCaptionColors();
    ui::DescribeWindow(hwnd_, {WindowTitle(), ui::TreeKind::Window, [this](std::vector<ui::Node>& out) { Describe(out); },
                               [this](int id, ui::NodeAct act, double number, const std::wstring& text) { ActOn(id, act, number, text); }});
    nav_ = BuildNav();
    navHover_.assign(nav_.size(), ui::Anim{});
    g_windows.push_back(this);
    return true;
}

void AppWindow::Open(int page) {
    bool fresh = !hwnd_;
    if (fresh && !Create()) { Log(L"appwindow: could not create %s", ClassName()); return; }
    if (page >= 0 || fresh) Select(std::max(0, page), false);
    // Keep the unpainted Win32 surface out of the compositor until the first themed
    // frame has been submitted. No sleep or compositor wait on the resident thread.
    BOOL cloak = TRUE;
    const bool hidden = fresh && !g_testMode &&
        SUCCEEDED(DwmSetWindowAttribute(hwnd_, DWMWA_CLOAK, &cloak, sizeof cloak));
    if (g_testMode) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    else if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    else if (!IsWindowVisible(hwnd_)) ShowWindow(hwnd_, SW_SHOWNORMAL);
    if (fresh) InvalidateRect(hwnd_, nullptr, TRUE);
    UpdateWindow(hwnd_);
    if (hidden) {
        cloak = FALSE;
        DwmSetWindowAttribute(hwnd_, DWMWA_CLOAK, &cloak, sizeof cloak);
    }
    if (!g_testMode) SetForegroundWindow(hwnd_);
}

void AppWindow::LoadTheme() { theme_ = detail::LoadAppTheme(dw_.Get(), true); }

void AppWindow::ApplyCaptionColors() {
    if (!hwnd_) return;
    // Solid: caption in the page colour, title bar and content read as one surface (Windows 11 Settings look).
    // Subtle / Glass: the DWM backdrop behind caption and page alike.
    if (!ui::ApplyWindowLook(hwnd_, theme_) && theme_.backdrop) theme_ = ui::MakeTheme(theme_.dark, dw_.Get(), false);   // DWM refused
}

void AppWindow::ReTheme() {
    int oldBackdrop = theme_.backdrop;
    LoadTheme();
    bool sw = CfgBool(L"software_render", false);
    if (sw != softwareRender_ || (oldBackdrop != 0) != (theme_.backdrop != 0)) {   // renderer or alpha mode changes: new target
        softwareRender_ = sw; rt_.Reset(); appIcon_.Reset(); coffee_.Reset(); brush_.Reset();
    }
    ApplyCaptionColors();
    if (rt_) appIcon_ = ui::LogoBitmap(rt_.Get(), int(64 * scale_ + .5f));   // the accent may have changed
    SetMenuDarkMode(theme_.dark, hwnd_);
    fmts_.clear();
    layoutW_ = -1;
    Layout();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::Select(int page, bool keepScroll) {
    if (nav_.empty()) return;
    page = std::clamp(page, 0, (int)nav_.size() - 1);
    bool changed = page != page_;
    float oldY = NavItemRect(page_).top;
    if (changed) OnPageLeave();
    page_ = page;
    if (hwnd_) {   // a page chosen by a link or a key: its name is in the sidebar's view, with a neighbour
        RECT rc; GetClientRect(hwnd_, &rc);
        const float before = navScroll_, room = kNavItemH + kNavGap, high = rc.bottom / scale_, most = std::max(0.f, NavContentH() - high);
        navScroll_ = std::min(navScroll_, most);
        const D2D1_RECT_F at = NavItemRect(page_);
        if (at.bottom + room > high) navScroll_ = std::min(navScroll_ + at.bottom + room - high, most);
        if (at.top - room < kNavTop) navScroll_ = std::max(navScroll_ - (kNavTop - at.top + room), 0.f);
        oldY += before - navScroll_;
    }
    auto before = std::move(blocks_);
    blocks_.clear();
    reverts_.clear();
    PageBuilder b(blocks_);
    BuildPage(page_, b);
    if (!changed) {   // the same switch in the new page (same section and title) glides on
        auto each = [](std::vector<std::unique_ptr<Block>>& v, auto f) {
            std::wstring section;
            for (auto& x : v) {
                if (x->kind == Block::Section) section = x->title;
                else if (x->ctl == Block::Toggle) f(section + L"\n" + x->title, *x);
            }
        };
        std::map<std::wstring, Block*> old;
        each(before, [&](const std::wstring& k, Block& x) { old.emplace(k, &x); });
        each(blocks_, [&](const std::wstring& k, Block& x) {
            auto it = old.find(k);
            if (it == old.end()) return;
            x.toggle.Continue(it->second->toggle);
            if (x.toggle.knob.Running()) Kick();
        });
    }
    if (!keepScroll || changed) { scroll_ = scrollTarget_ = 0; }
    if (changed || !keepScroll) {
        if (focus_ >= 0) focus_ = -1;
        navSel_.Jump(oldY);
        navSel_.Set(NavItemRect(page_).top, 220.f);
        if (changed) { pageAnim_.Jump(0.f); pageAnim_.Set(1.f, ui::Tok::DurMax); }   // new page: fade in + 8 px rise
        Kick();
    }
    layoutW_ = -1;
    Layout();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::Relayout() {
    layoutW_ = -1;
    Layout();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::SetNavDot(int page, bool on) {
    if (page < 0 || page >= (int)nav_.size() || nav_[page].dot == on) return;
    nav_[page].dot = on;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

// ================================================================ text
IDWriteTextFormat* AppWindow::Fmt(float size, DWRITE_FONT_WEIGHT w, bool mono, bool wrap) {
    auto key = std::make_tuple(int(size * 10), int(w), mono, wrap);
    auto it = fmts_.find(key);
    if (it != fmts_.end()) return it->second.Get();
    if (mono && w == DWRITE_FONT_WEIGHT_NORMAL) w = theme_.monoWeight;
    std::wstring fam = mono ? theme_.monoFont : theme_.uiFont;
    // Large titles use the Display optical size, like Windows 11.
    if (!mono && size >= 20.f && fam == L"Segoe UI Variable Text" && FontExists(dw_.Get(), L"Segoe UI Variable Display"))
        fam = L"Segoe UI Variable Display";
    ComPtr<IDWriteTextFormat> f;
    dw_->CreateTextFormat(fam.c_str(), nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f);
    if (!f) return nullptr;
    f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (!wrap) {
        DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ell;
        dw_->CreateEllipsisTrimmingSign(f.Get(), &ell);
        f->SetTrimming(&tr, ell.Get());
    }
    fmts_[key] = f;
    return f.Get();
}

ComPtr<IDWriteTextLayout> AppWindow::MakeLayout(const std::wstring& s, float size, DWRITE_FONT_WEIGHT w, float maxW, bool wrap, bool mono) {
    ComPtr<IDWriteTextLayout> l;
    if (s.empty()) return l;
    IDWriteTextFormat* f = Fmt(size, w, mono, wrap);
    if (!f) return l;
    dw_->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, std::max(1.f, maxW), 10000.f, &l);
    return l;
}

float AppWindow::LayoutWidth(IDWriteTextLayout* l) {
    if (!l) return 0;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}
float AppWindow::LayoutHeight(IDWriteTextLayout* l) {
    if (!l) return 0;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return m.height;
}

void AppWindow::DrawLayout(IDWriteTextLayout* l, float x, float y, const D2D1_COLOR_F& c) {
    if (!l || !brush_) return;
    brush_->SetColor(c);
    tgt_->DrawTextLayout(D2D1::Point2F(x, y), l, brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

// ================================================================ layout
float AppWindow::ContentLeft() const { return kNavW + 16.f; }
float AppWindow::ContentWidth() const {
    RECT rc{}; if (hwnd_) GetClientRect(hwnd_, &rc);
    float cw = rc.right / scale_;
    return std::clamp(cw - ContentLeft() - kPadR, 280.f, kMaxW);
}
float AppWindow::ViewHeight() const {
    RECT rc{}; if (hwnd_) GetClientRect(hwnd_, &rc);
    return std::max(1.f, rc.bottom / scale_ - kHeaderH);
}
float AppWindow::MaxScroll() const { return std::max(0.f, contentH_ - ViewHeight()); }

float AppWindow::ButtonWidth(const Block& b, float text) {
    return std::max({kBtnMinW, b.buttonW, text + 40 + (b.buttonIcon ? kBtnIcon + ui::Tok::S2 : 0.f)});
}

void AppWindow::Layout() {
    if (!hwnd_ || !dw_) return;
    for (size_t i = 0; i < blocks_.size();) {   // even buttons: the widest of each card decides
        size_t end = i;
        float widest = 0;
        for (; end < blocks_.size() && Groups(blocks_[end]->kind); ++end) {
            Block& b = *blocks_[end];
            b.buttonW = 0;
            if (b.even) widest = std::max(widest, ButtonWidth(b, LayoutWidth(MakeLayout(b.buttonText, 14.f, DWRITE_FONT_WEIGHT_NORMAL, 1000, false).Get())));
        }
        for (size_t k = i; k < end; ++k) if (blocks_[k]->even) blocks_[k]->buttonW = widest;
        i = end + 1;
    }
    float x = ContentLeft(), w = ContentWidth();
    float y = 2;
    const Block* prev = nullptr;
    for (auto& bp : blocks_) {
        Block& b = *bp;
        if (b.kind == Block::Title) { LayoutBlock(b, x, w); continue; }
        if (prev) y += Spacing(*prev, b);
        b.y = y;
        LayoutBlock(b, x, w);
        y += b.h;
        prev = &b;
    }
    for (size_t i = 0; i < blocks_.size(); ++i) {   // cards around runs of rows
        Block& b = *blocks_[i];
        if (!Groups(b.kind)) continue;
        b.first = i == 0 || !Groups(blocks_[i - 1]->kind);
        b.group = b.card;
        if (!b.first) continue;
        for (size_t k = i + 1; k < blocks_.size() && Groups(blocks_[k]->kind); ++k) b.group.bottom = blocks_[k]->card.bottom;
    }
    contentH_ = y + 40;
    layoutW_ = w;
    scrollTarget_ = std::clamp(scrollTarget_, 0.f, MaxScroll());
    scroll_ = std::clamp(scroll_, 0.f, MaxScroll());
}

void AppWindow::LayoutBlock(Block& b, float x, float w) {
    const float right = x + w;
    switch (b.kind) {
    case Block::Title: {
        // Fixed header (client coordinates): optional breadcrumb parent, chevron, title.
        // A long name gets smaller letters instead of losing its end in a narrow window.
        float pw = 0;
        for (float size = 28.f; ; size -= 1.f) {
            b.lTitle = MakeLayout(b.title, size, DWRITE_FONT_WEIGHT_SEMI_BOLD, w, false);
            b.lText = MakeLayout(b.text, size, DWRITE_FONT_WEIGHT_SEMI_BOLD, w, false);
            pw = LayoutWidth(b.lText.Get());
            if (size <= 18.f || (b.text.empty() ? 0.f : pw + 40.f) + LayoutWidth(b.lTitle.Get()) <= w) break;
        }
        b.itemRects.clear();
        b.itemRects.push_back({x, 26, x + pw, 66});
        b.h = 0;
        break;
    }
    case Block::Section:
        b.lTitle = MakeLayout(b.title, 14.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, w, false);
        b.h = 20;
        break;
    case Block::Para:
        b.lText = MakeLayout(b.text, 14.f, DWRITE_FONT_WEIGHT_NORMAL, w);
        b.h = LayoutHeight(b.lText.Get());
        break;
    case Block::Gap:
        b.h = b.gap;
        break;
    case Block::Search:
        b.ctlRect = {x, b.y, x + std::min(w, 380.f), b.y + ui::Tok::Ctl};
        b.btns[0].rect = b.ctlRect;
        b.lText = MakeLayout(b.text.empty() ? b.title : b.text, 14.f, DWRITE_FONT_WEIGHT_NORMAL, 330, false);
        b.h = ui::Tok::Ctl;
        break;
    case Block::Row: {
        float cw = 0;
        std::vector<float> partW(b.parts.size(), 0.f);
        switch (b.ctl) {
        case Block::Toggle: cw = 40 + 12 + 28; break;
        case Block::Dropdown: {
            float ow = 0;
            for (auto& o : b.options) ow = std::max(ow, LayoutWidth(MakeLayout(o, 14.f, DWRITE_FONT_WEIGHT_NORMAL, 1000, false).Get()));
            cw = std::clamp(ow + 12 + 40, 168.f, 280.f);
            break;
        }
        case Block::Slider: cw = 200 + 52; break;
        case Block::Button:
            cw = ButtonWidth(b, LayoutWidth(MakeLayout(b.buttonText, 14.f, DWRITE_FONT_WEIGHT_NORMAL, 1000, false).Get()));
            break;
        case Block::Actions:
            for (size_t i = 0; i < b.labels.size(); ++i) {
                partW.resize(b.labels.size());
                partW[i] = std::max(kBtnMinW, LayoutWidth(MakeLayout(b.labels[i], 14.f, DWRITE_FONT_WEIGHT_NORMAL, 1000, false).Get()) + 40);
                cw += partW[i] + (i ? kBtnGap : 0.f);
            }
            break;
        case Block::Link: case Block::External:
            b.lValue = MakeLayout(b.buttonText, 14.f, DWRITE_FONT_WEIGHT_NORMAL, 1000, false);
            cw = 16 + (b.lValue ? LayoutWidth(b.lValue.Get()) + ui::Tok::S2 : 0.f);
            break;
        case Block::Swatches: cw = b.labels.empty() ? 0.f : b.labels.size() * kSwatch + (b.labels.size() - 1) * kBtnGap; break;
        case Block::Shortcut: {
            // Widths first (left to right: chips or the capture box, "+", text buttons); positions once the height is known.
            b.lItems.clear();
            for (auto& c : b.chips) b.lItems.push_back(MakeLayout(c, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, 400, false));
            b.lValue = MakeLayout(b.capturing ? b.captureText : std::wstring(L"Not set"), ui::Tok::Body,
                                  b.capturing ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, 400, false);
            float lead = 0;
            if (b.capturing) lead = std::max(180.f, LayoutWidth(b.lValue.Get()) + 32);
            else if (b.chips.empty()) lead = LayoutWidth(b.lValue.Get()) + 4;
            cw = lead;
            for (size_t i = 0; i < b.parts.size(); ++i) {
                auto [part, idx] = b.parts[i];
                if (part == Block::PartChip && !b.capturing) { partW[i] = LayoutWidth(b.lItems[idx].Get()) + 16 + 20; cw += partW[i] + 6; }
                else if (part == Block::PartAdd) { partW[i] = 30; cw += 30 + 6; }
                else if (part == Block::PartLabel) {
                    partW[i] = std::max(80.f, LayoutWidth(MakeLayout(b.labels[idx], 14.f, DWRITE_FONT_WEIGHT_NORMAL, 400, false).Get()) + 32);
                    cw += partW[i] + 8;
                }
            }
            break;
        }
        default: break;
        }
        float tl = x + ((b.icon || b.dot) ? kTextL : kPadX);
        float tr = right - kPadX - cw - (cw > 0 ? kCtlGap : 0.f);
        b.shortcutRows = 0;
        if (b.ctl == Block::Shortcut && tr - tl < 164) {
            const float available = right - kPadX - tl;
            float used = b.capturing ? std::max(180.f, LayoutWidth(b.lValue.Get()) + 32) + 6 :
                         b.chips.empty() ? LayoutWidth(b.lValue.Get()) + 10 : 0;
            b.shortcutRows = 40;
            for (size_t i = 0; i < b.parts.size(); ++i) if (partW[i] > 0) {
                const bool label = b.parts[i].first == Block::PartLabel;
                if (used > 0 && used + partW[i] + (label ? 2 : 0) > available) {
                    b.shortcutRows += 40; used = 0;
                }
                used += partW[i] + (label ? 8 : 6);
            }
            tr = right - kPadX;
        }
        float tw = std::max(80.f, tr - tl);
        // The status pill sits after the title on the same line.
        // (Shortcut rows use lValue for their capture text.)
        if (b.ctl != Block::Shortcut && b.buttonText.empty()) b.lValue = b.status.empty() ? nullptr : MakeLayout(b.status, 12.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, 400, false);
        bool pill = !b.status.empty() && b.lValue && b.buttonText.empty();
        float pillW = pill ? LayoutWidth(b.lValue.Get()) + 16 + ui::Tok::S2 : 0.f;
        b.lTitle = MakeLayout(b.title, 14.f, DWRITE_FONT_WEIGHT_NORMAL, std::max(60.f, tw - pillW));
        b.lText = MakeLayout(b.text, 12.f, DWRITE_FONT_WEIGHT_NORMAL, tw);
        if (b.lText && b.text.find(L'\n') != std::wstring::npos)
            b.lText->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, 1.15f, 0.9f);   // multi-line details breathe a little
        float th = std::max(LayoutHeight(b.lTitle.Get()), pill ? 20.f : 0.f) + (b.lText ? 2 + LayoutHeight(b.lText.Get()) : 0) +
                   (b.progress > -1.5f ? kProgressH : 0.f);
        b.h = std::max(b.lText ? 68.f : 52.f, th + 2 * ui::Tok::S4);
        b.h += b.shortcutRows;
        b.card = {x, b.y, right, b.y + b.h};
        float cy = b.y + b.h / 2, cr = right - kPadX;
        switch (b.ctl) {
        case Block::Toggle:
            b.toggle.rect = {cr - 40, cy - 10, cr, cy + 10};
            b.ctlRect = b.toggle.rect;
            break;
        case Block::Slider:
            b.slider.rect = {cr - 200, cy - 12, cr, cy + 12};
            b.ctlRect = b.slider.rect;
            break;
        case Block::Dropdown: case Block::Button:
            b.btns[0].rect = {cr - cw, cy - kCtlH / 2, cr, cy + kCtlH / 2};
            b.ctlRect = b.btns[0].rect;
            break;
        case Block::Actions: {
            float px = cr - cw;
            for (size_t i = 0; i < b.labels.size(); ++i) {
                b.btns[i].rect = {px, cy - kCtlH / 2, px + partW[i], cy + kCtlH / 2};
                px += partW[i] + kBtnGap;
            }
            b.ctlRect = b.labels.empty() ? D2D1_RECT_F{} : D2D1_RECT_F{cr - cw, cy - kCtlH / 2, cr, cy + kCtlH / 2};
            break;
        }
        case Block::Link: case Block::External:
            b.btns[0].rect = b.card;
            b.ctlRect = b.card;
            break;
        case Block::Swatches: {
            float px = cr - cw;
            for (size_t i = 0; i < b.labels.size(); ++i) {
                b.btns[i].rect = {px, cy - kSwatch / 2, px + kSwatch, cy + kSwatch / 2};
                px += kSwatch + kBtnGap;
            }
            b.ctlRect = {cr - cw, cy - kSwatch / 2, cr, cy + kSwatch / 2};
            break;
        }
        case Block::Shortcut: {
            b.ctlRect = b.card;
            b.itemRects.assign(1, D2D1_RECT_F{});
            float px = b.shortcutRows ? tl : cr - cw;
            if (b.shortcutRows) cy = b.card.bottom - b.shortcutRows + 10;
            if (b.capturing || b.chips.empty()) {
                float lw = b.capturing ? std::max(180.f, LayoutWidth(b.lValue.Get()) + 32) : LayoutWidth(b.lValue.Get()) + 4;
                b.itemRects[0] = {px, cy - 15, px + lw, cy + 15};
                px += lw + 6;
            }
            D2D1_RECT_F lastChip{};
            for (size_t i = 0; i < b.parts.size(); ++i) {
                auto [part, idx] = b.parts[i];
                D2D1_RECT_F r{};
                if (b.shortcutRows && partW[i] > 0 && px > tl && px + partW[i] + (part == Block::PartLabel ? 2 : 0) > cr) {
                    px = tl; cy += 40;
                }
                switch (part) {
                case Block::PartRow: r = b.card; break;
                case Block::PartChip:
                    if (!b.capturing) { r = {px, cy - 14, px + partW[i], cy + 14}; px += partW[i] + 6; lastChip = r; }
                    break;
                case Block::PartChipX:
                    if (!b.capturing) r = {lastChip.right - 24.5f, lastChip.top + 2, lastChip.right - 0.5f, lastChip.bottom - 2};   // 24 px: easy to hit
                    break;
                case Block::PartAdd: r = {px, cy - 14, px + 30, cy + 14}; px += 36; break;
                case Block::PartLabel: px += 2; r = {px, cy - 16, px + partW[i], cy + 16}; px += partW[i] + 6; break;
                }
                b.btns[i].rect = r;
            }
            break;
        }
        default: b.ctlRect = {}; break;
        }
        break;
    }
    case Block::TextCard: {
        bool lead = b.icon || !b.badge.empty();
        float tl = x + (lead ? kTextL : kPadX), tw = right - kPadX - 4 - tl;
        b.lTitle = MakeLayout(b.title, 14.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, tw);
        b.lItems.clear();
        if (!b.bullets.empty()) {
            b.lValue = b.note.empty() ? nullptr : MakeLayout(b.note, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, tw, false);
            float th = LayoutHeight(b.lTitle.Get()) + ui::Tok::S2;
            for (auto& t : b.bullets) {
                b.lItems.push_back(MakeLayout(t, ui::Tok::Body, DWRITE_FONT_WEIGHT_NORMAL, tw - ui::Tok::S4));
                th += LayoutHeight(b.lItems.back().Get()) + 6;
            }
            b.h = th - 6 + 2 * ui::Tok::S4;
            b.card = {x, b.y, right, b.y + b.h};
            break;
        }
        b.lText = MakeLayout(b.text, 14.f, DWRITE_FONT_WEIGHT_NORMAL, tw);
        if (b.lText) {
            // a little air between lines of longer help text
            b.lText->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, 1.12f, 0.9f);
        }
        float th = LayoutHeight(b.lTitle.Get()) + (b.lTitle && b.lText ? 4 : 0) + LayoutHeight(b.lText.Get());
        b.h = std::max(lead ? 60.f : 44.f, th + 34.f);
        b.card = {x, b.y, right, b.y + b.h};
        break;
    }
    case Block::Chips: {
        float pad = kPadX + 2;
        b.lTitle = MakeLayout(b.title, 14.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, w - 2 * pad - 120, false);
        b.lValue = MakeLayout(b.note, 12.f, DWRITE_FONT_WEIGHT_NORMAL, 200, false);
        b.lItems.clear(); b.itemRects.clear();
        float cx = x + pad, cy = b.y + pad + (b.lTitle ? 20 + 12 : 0);
        const float chipH = 26, gap = 6;
        for (auto& c : b.chips) {
            auto l = MakeLayout(c, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, 1000, false, b.mono);
            float cwid = LayoutWidth(l.Get()) + 18;
            if (cx + cwid > right - pad && cx > x + pad) { cx = x + pad; cy += chipH + gap; }
            b.itemRects.push_back({cx, cy, cx + cwid, cy + chipH});
            b.lItems.push_back(l);
            cx += cwid + gap;
        }
        float bottom = b.chips.empty() ? cy : cy + chipH;
        b.h = bottom - b.y + pad;
        b.card = {x, b.y, right, b.y + b.h};
        break;
    }
    case Block::Keys: {
        const float pad = 18;
        float widest = 0;
        for (auto& [caps, desc] : b.keys) {
            float cx = 0;
            for (auto& c : caps) {
                bool sep = c == L"+" || c == L"or" || c == L"/" || c == L"…";
                float lw = LayoutWidth(MakeLayout(c, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, 400, false).Get());
                cx += (sep ? lw : std::max(30.f, lw + 18)) + 6;
            }
            widest = std::max(widest, cx);
        }
        const float capsW = std::clamp(widest + 24, 232.f, std::max(232.f, w * 0.55f));
        b.capsW = capsW;
        b.lItems.clear(); b.lCaps.clear(); b.itemRects.clear(); b.capRects.clear();
        float ry = b.y;
        for (auto& [caps, desc] : b.keys) {
            auto dl = MakeLayout(desc, 14.f, DWRITE_FONT_WEIGHT_NORMAL, w - pad * 2 - capsW);
            float rh = std::max(48.f, LayoutHeight(dl.Get()) + 24);
            std::vector<ComPtr<IDWriteTextLayout>> cl;
            std::vector<D2D1_RECT_F> cr;
            float cx = x + pad, cyc = ry + rh / 2;
            for (auto& c : caps) {
                bool sep = c == L"+" || c == L"or" || c == L"/" || c == L"…";
                auto l = MakeLayout(c, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, 400, false);
                float lw = LayoutWidth(l.Get());
                float capw = sep ? lw : std::max(30.f, lw + 18);
                cr.push_back({cx, cyc - 14, cx + capw, cyc + 14});
                cl.push_back(l);
                cx += capw + (sep ? 6 : 6);
            }
            b.lCaps.push_back(cl);
            b.capRects.push_back(cr);
            b.lItems.push_back(dl);
            b.itemRects.push_back({x, ry, right, ry + rh});
            ry += rh;
        }
        b.h = ry - b.y;
        b.card = {x, b.y, right, b.y + b.h};
        break;
    }
    case Block::Hero: {
        float tl = x + 108, tw = right - 24 - tl - (b.ctl != Block::None ? kCoffeeW + 24 : 0.f);
        b.lTitle = MakeLayout(b.title, ui::Tok::Subtitle, DWRITE_FONT_WEIGHT_SEMI_BOLD, tw, false);
        b.lValue = MakeLayout(b.note, 14.f, DWRITE_FONT_WEIGHT_NORMAL, tw);
        b.lText = MakeLayout(b.text, 12.f, DWRITE_FONT_WEIGHT_NORMAL, tw);
        float th = LayoutHeight(b.lTitle.Get()) + 2 + LayoutHeight(b.lValue.Get()) + (b.lText ? 6 + LayoutHeight(b.lText.Get()) : 0);
        b.h = std::max(112.f, th + 44);
        b.card = {x, b.y, right, b.y + b.h};
        b.ctlRect = {};
        if (b.ctl != Block::None) {
            b.ctlRect = {right - 24 - kCoffeeW, b.y + (b.h - kCoffeeH) / 2, right - 24, b.y + (b.h + kCoffeeH) / 2};
            b.btns[0].rect = b.ctlRect;
        }
        break;
    }
    case Block::Buttons: {
        float bx = x, by = b.y;
        b.lItems.clear();
        for (size_t i = 0; i < b.labels.size(); ++i) {
            auto l = MakeLayout(b.labels[i], 14.f, DWRITE_FONT_WEIGHT_NORMAL, 1000, false);
            float bw = std::max(kBtnMinW, LayoutWidth(l.Get()) + 40);
            if (bx + bw > right && bx > x) { bx = x; by += kCtlH + kBtnGap; }
            b.btns[i].rect = {bx, by, bx + bw, by + kCtlH};
            b.lItems.push_back(l);
            bx += bw + kBtnGap;
        }
        b.h = by + kCtlH - b.y;
        break;
    }
    }
}

// ================================================================ painting
bool AppWindow::EnsureTarget() {
    if (rt_) return true;
    RECT rc; GetClientRect(hwnd_, &rc);
    D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(
        softwareRender_ ? D2D1_RENDER_TARGET_TYPE_SOFTWARE : D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, theme_.backdrop ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
        (float)dpi_, (float)dpi_);
    // Immediately: the frame timer already keeps step with the display and DWM never tears. The default waits again in EndDraw -
    // 45 ms per frame, so a 150 ms animation had three frames and the window took no input meanwhile.
    D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(
        hwnd_, D2D1::SizeU(std::max(1L, rc.right), std::max(1L, rc.bottom)), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    if (FAILED(d2d_->CreateHwndRenderTarget(rp, hp, &rt_))) return false;
    // ClearType needs an opaque background; on the see-through page text is grey-scale antialiased (as WinUI on Mica).
    rt_->SetTextAntialiasMode(theme_.backdrop ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    CreateDeviceResources(rt_.Get(), &brush_, &appIcon_);
    return true;
}

void AppWindow::CreateDeviceResources(ID2D1RenderTarget* t, ComPtr<ID2D1SolidColorBrush>* brush, ComPtr<ID2D1Bitmap>* icon) {
    t->CreateSolidColorBrush(theme_.text, brush->ReleaseAndGetAddressOf());
    // The logo for the About card / Guide header at 64 DIP, in the accent colour; ReTheme makes it again.
    *icon = ui::LogoBitmap(t, int(64 * scale_ + .5f));
}

void AppWindow::DrawFocus(ui::Painter& p, const D2D1_RECT_F& r, float radius) {
    // Windows focus visual (ui kit): 2 px ring in the focus colour just outside the control.
    p.FocusRing(r, radius);
}

// Guide reference pages expand only while the user is in that section.
// Keep page IDs stable for search, deep links and assistive technology.
bool AppWindow::NavVisible(int i) const {
    if (!nav_[i].child) return true;
    int parent = i - 1;
    while (parent >= 0 && nav_[parent].child) --parent;
    if (page_ == parent) return true;
    if (page_ < parent || page_ >= int(nav_.size())) return false;
    for (int k = parent + 1; k <= page_; ++k) if (!nav_[k].child) return false;
    return true;
}
int AppWindow::NextNav(int step, bool wrap) const {
    const int count = int(nav_.size());
    for (int i = 1; i <= count; ++i) {
        int next = page_ + i * step;
        if (wrap) next = (next + count) % count;
        else if (next < 0 || next >= count) break;
        if (NavVisible(next)) return next;
    }
    return page_;
}
D2D1_RECT_F AppWindow::NavItemRect(int i) const {
    float y = kNavTop - navScroll_;
    for (int j = 0; j < i && j < (int)nav_.size(); ++j) if (NavVisible(j)) y += (nav_[j].child ? kNavChildH : kNavItemH) + kNavGap;
    float h = (i >= 0 && i < (int)nav_.size() && nav_[i].child) ? kNavChildH : kNavItemH;
    return {12.f, y, kNavW - 4.f, y + h};
}
float AppWindow::NavContentH() const {
    if (nav_.empty()) return 0;
    return NavItemRect((int)nav_.size() - 1).bottom + navScroll_ + 8;
}

void AppWindow::DrawNav(ui::Painter& p) {
    const Theme& t = theme_;
    for (int i = 0; i < (int)nav_.size(); ++i) {
        if (!NavVisible(i)) continue;
        D2D1_RECT_F r = NavItemRect(i);
        if (navHover_[i].Running()) animating_ = true;
        const NavItem& n = nav_[i];
        ui::NavButton nb;
        nb.rect = r; nb.selected = i == page_; nb.pressed = navPressed_ == i; nb.hover = navHover_[i].Target() > 0.5f;
        nb.hoverAnim = navHover_[i];
        nb.pill = !navSel_.Running();   // while the accent pill glides it is drawn below
        p.NavItem(nb, n.icon, n.text, n.child);
        if (n.dot) {   // something waits on that page (updates found)
            float cx = r.right - ui::Tok::S4, cy = (r.top + r.bottom) / 2;
            p.FillRound({cx - 3.5f, cy - 3.5f, cx + 3.5f, cy + 3.5f}, 3.5f, t.accent);
        }
    }
    // Selection indicator: a short accent pill that glides between items.
    if (page_ >= 0 && page_ < (int)nav_.size()) {
        D2D1_RECT_F r = NavItemRect(page_);
        float top = navSel_.Running() ? navSel_.Value() : r.top;
        if (navSel_.Running()) animating_ = true;
        float h = r.bottom - r.top, cy = top + h / 2;
        if (navSel_.Running()) p.FillRound({r.left, cy - 8, r.left + 3, cy + 8}, 1.5f, t.accent);
        if (focus_ < 0 && focusVisible_) DrawFocus(p, r, ui::Tok::RadiusSm);
    }
}

void AppWindow::DrawRowControl(ui::Painter& p, Block& b) {
    const Theme& t = theme_;
    switch (b.ctl) {
    case Block::Swatches:
        for (size_t i = 0; i < b.btns.size() && i < b.colors.size(); ++i) {
            ui::Button& bt = b.btns[i];
            if (bt.hoverAnim.Running()) animating_ = true;
            D2D1_RECT_F r = bt.rect;
            float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
            D2D1_COLOR_F col = Rgb(b.colors[i]);
            bool on = (int)i == b.sel;
            float rad = 12.f - (bt.pressed ? 1.f : 0.f);
            if (on) p.StrokeRound({cx - 14, cy - 14, cx + 14, cy + 14}, 14, t.text, 2.f);   // chosen: ring in the text colour
            else if (float h = bt.hoverAnim.Value(); h > 0.01f) p.FillRound({cx - 14, cy - 14, cx + 14, cy + 14}, 14, ui::WithAlpha(t.subtleHover, t.subtleHover.a * h * 2));
            p.FillRound({cx - rad, cy - rad, cx + rad, cy + rad}, rad, b.enabled ? col : ui::WithAlpha(col, 0.4f));
            p.StrokeRound({cx - rad, cy - rad, cx + rad, cy + rad}, rad, t.controlStroke);
            if (on) {   // check mark in black or white, whichever reads on this colour
                float l = 0.299f * col.r + 0.587f * col.g + 0.114f * col.b;
                p.Glyph(ui::Icon::Check, r, 12.f, l > 0.6f ? D2D1::ColorF(0, 0, 0) : D2D1::ColorF(1, 1, 1));
            }
        }
        break;
    case Block::Toggle: {
        if (b.toggle.knob.Running()) animating_ = true;
        D2D1_RECT_F lr{b.toggle.rect.left - 80, b.card.top, b.toggle.rect.left - 12, b.card.bottom};
        p.Text(b.toggle.on ? L"On" : L"Off", lr, ui::Tok::Body, b.enabled ? t.text : t.textDisabled, 2);
        b.toggle.enabled = b.enabled;
        p.Toggle(b.toggle);
        break;
    }
    case Block::Slider: {
        if (b.slider.hoverAnim.Running()) animating_ = true;
        std::wstring v = b.valueText ? b.valueText(b.value) : std::to_wstring(b.value);
        D2D1_RECT_F lr{b.slider.rect.left - 60, b.card.top, b.slider.rect.left - 8, b.card.bottom};
        p.Text(v, lr, 14.f, b.enabled ? t.text : t.textDisabled, 2);
        b.slider.enabled = b.enabled;
        p.Slider(b.slider);
        break;
    }
    case Block::Dropdown: {
        ui::Button& bt = b.btns[0];
        if (bt.hoverAnim.Running()) animating_ = true;
        bt.enabled = b.enabled;
        std::wstring cur = b.sel >= 0 && b.sel < (int)b.options.size() ? b.options[b.sel] : L"";
        p.ComboBox(bt, cur);
        break;
    }
    case Block::Button: {
        ui::Button& bt = b.btns[0];
        if (bt.hoverAnim.Running()) animating_ = true;
        bt.enabled = b.enabled;
        if (!b.buttonIcon) { p.TextButton(bt, b.buttonText, b.accent); break; }
        p.TextButton(bt, L"", b.accent);
        const D2D1_COLOR_F tc = !b.enabled ? t.textDisabled : b.accent ? t.textOnAccent : bt.pressed ? t.textDim : t.text;
        const D2D1_RECT_F& r = bt.rect;
        auto l = MakeLayout(b.buttonText, 14.f, DWRITE_FONT_WEIGHT_NORMAL, 1000, false);
        const float tw = LayoutWidth(l.Get()), x = (r.left + r.right - tw - kBtnIcon - ui::Tok::S2) / 2;
        const float ix = b.iconRight ? x + tw + ui::Tok::S2 : x;
        DrawLayout(l.Get(), b.iconRight ? x : x + kBtnIcon + ui::Tok::S2, (r.top + r.bottom - LayoutHeight(l.Get())) / 2, tc);
        p.Glyph(b.buttonIcon, {ix, r.top, ix + kBtnIcon, r.bottom}, 12.f, tc);
        break;
    }
    case Block::Actions:
        for (size_t i = 0; i < b.btns.size() && i < b.labels.size(); ++i) {
            if (b.btns[i].hoverAnim.Running()) animating_ = true;
            b.btns[i].enabled = b.enabled;
            p.TextButton(b.btns[i], b.labels[i], b.accent && i == 0);
        }
        break;
    case Block::Shortcut: {
        if (b.capturing) {
            D2D1_RECT_F r = b.itemRects[0];
            p.FillRound(r, ui::Tok::RadiusSm, t.selection);
            p.StrokeRound(r, ui::Tok::RadiusSm, t.accent, 1.5f);
            float lh = LayoutHeight(b.lValue.Get());
            DrawLayout(b.lValue.Get(), r.left + (r.right - r.left - LayoutWidth(b.lValue.Get())) / 2, r.top + (r.bottom - r.top - lh) / 2, t.accent);
        } else if (b.chips.empty() && !b.itemRects.empty()) {
            D2D1_RECT_F r = b.itemRects[0];
            float lh = LayoutHeight(b.lValue.Get());
            DrawLayout(b.lValue.Get(), r.left, r.top + (r.bottom - r.top - lh) / 2, t.textDim);
        }
        for (size_t i = 0; i < b.parts.size(); ++i) {
            ui::Button& bt = b.btns[i];
            if (bt.hoverAnim.Running()) animating_ = true;
            auto [part, idx] = b.parts[i];
            const D2D1_RECT_F& r = bt.rect;
            if (r.right <= r.left) continue;
            float hv = bt.hoverAnim.Value();
            switch (part) {
            case Block::PartChip: {
                // keycap
                p.FillRound(r, ui::Tok::RadiusSm, ui::Mix(t.control, t.controlHover, hv));
                p.StrokeRound(r, ui::Tok::RadiusSm, t.controlStroke);
                float lh = LayoutHeight(b.lItems[idx].Get());
                DrawLayout(b.lItems[idx].Get(), r.left + 9, r.top + (r.bottom - r.top - lh) / 2, t.text);
                break;
            }
            case Block::PartChipX:
                if (hv > 0.01f) p.FillRound(r, ui::Tok::RadiusSm, ui::WithAlpha(t.subtleHover, t.subtleHover.a * hv));
                p.Glyph(0xE711, r, 10.f, ui::Mix(t.textDim, t.text, std::max(0.5f, hv)));
                break;
            case Block::PartAdd:
                p.FillRound(r, ui::Tok::RadiusSm, ui::Mix(t.control, t.controlHover, hv));
                p.StrokeRound(r, ui::Tok::RadiusSm, t.controlStroke);
                p.Glyph(0xE710, r, 10.f, ui::Mix(t.textDim, t.text, hv));
                break;
            case Block::PartLabel:
                p.TextButton(bt, b.labels[idx], b.accent && idx == 0);
                break;
            default: break;
            }
        }
        break;
    }
    case Block::Link: case Block::External: {
        float cy = (b.card.top + b.card.bottom) / 2, cr = b.card.right - 16;
        if (!b.buttonText.empty() && b.lValue) {   // the address, in the link colour, with the arrow right after it
            DrawLayout(b.lValue.Get(), cr - 12 - ui::Tok::S2 - LayoutWidth(b.lValue.Get()), cy - LayoutHeight(b.lValue.Get()) / 2, t.accent);
            p.Glyph(0xE8A7, {cr - 12, cy - 10, cr, cy + 10}, 12.f, t.accent);
            break;
        }
        p.Glyph(b.ctl == Block::Link ? 0xE76C : 0xE8A7, {cr - 20, cy - 10, cr + 2, cy + 10}, b.ctl == Block::Link ? 12.f : ui::Tok::Icon, t.textDim);
        break;
    }
    default: break;
    }
}

// The button as Buy Me a Coffee draws it (resource 10), scaled once to the size on this screen.
void AppWindow::DrawCoffee(ui::Painter& p, Block& b) {
    if (!coffee_) {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> fr;
        ComPtr<IWICFormatConverter> cv;
        ComPtr<IWICBitmapScaler> sc;
        HMODULE m = GetModuleHandleW(nullptr);
        HRSRC res = FindResourceW(m, MAKEINTRESOURCEW(10), RT_RCDATA);
        HGLOBAL g = res ? LoadResource(m, res) : nullptr;
        if (g && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)LockResource(g), SizeofResource(m, res))) &&
            SUCCEEDED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr)) &&
            SUCCEEDED(wic->CreateFormatConverter(&cv)) &&
            SUCCEEDED(cv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(wic->CreateBitmapScaler(&sc)) &&
            SUCCEEDED(sc->Initialize(cv.Get(), UINT(std::lround(kCoffeeW * scale_)), UINT(std::lround(kCoffeeH * scale_)), WICBitmapInterpolationModeFant)))
            tgt_->CreateBitmapFromWicBitmap(sc.Get(), nullptr, &coffee_);
    }
    ui::Button& bt = b.btns[0];
    if (bt.hoverAnim.Running()) animating_ = true;
    auto snap = [&](float v) { return std::round(v * scale_) / scale_; };
    const float x = snap(b.ctlRect.left), y = snap(b.ctlRect.top - scroll_) + scroll_;
    const D2D1_RECT_F r{x, y, x + std::round(kCoffeeW * scale_) / scale_, y + std::round(kCoffeeH * scale_) / scale_};
    if (coffee_) tgt_->DrawBitmap(coffee_.Get(), r, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    else { p.FillRound(r, ui::Tok::Radius, Rgb(0xFFDD00)); p.Text(L"Buy me a coffee", r, 14.f, D2D1::ColorF(0, 0, 0), 1); }
    if (float h = bt.pressed ? 1.f : bt.hoverAnim.Value() * 0.5f; h > 0.01f) p.FillRound(r, ui::Tok::Radius, D2D1::ColorF(0, 0, 0, 0.14f * h));
}

void AppWindow::DrawBlock(ui::Painter& p, Block& b) {
    const Theme& t = theme_;
    D2D1_COLOR_F body = t.dark ? ui::Mix(t.text, t.textDim, 0.25f) : ui::Mix(t.text, t.textDim, 0.3f);
    switch (b.kind) {
    case Block::Section:
        DrawLayout(b.lTitle.Get(), ContentLeft(), b.y, t.text);
        break;
    case Block::Para:
        DrawLayout(b.lText.Get(), ContentLeft(), b.y, b.dim ? t.textDim : body);
        break;
    case Block::Row: {
        if (!b.first) p.Divider(b.card.left + 1, b.card.right - 1, b.card.top);
        if (b.ctl == Block::Link || b.ctl == Block::External || b.ctl == Block::Shortcut) {
            ui::Button& bt = b.btns[0];
            if (bt.hoverAnim.Running()) animating_ = true;
            float h = std::max(bt.hoverAnim.Value(), bt.pressed ? 0.6f : 0.f);
            if (h > 0.001f) p.FillRound(Inflate(b.card, -ui::Tok::S1), ui::Tok::RadiusSm, ui::WithAlpha(t.subtleHover, t.subtleHover.a * h));
        }
        D2D1_COLOR_F tc = b.enabled ? t.text : t.textDisabled;
        D2D1_COLOR_F dc = b.enabled ? t.textDim : t.textDisabled;
        if (b.warn) dc = t.caution;
        float x = b.card.left;
        bool pill = !b.status.empty() && b.lValue && b.ctl != Block::Shortcut && b.buttonText.empty();
        float titleH = std::max(LayoutHeight(b.lTitle.Get()), pill ? 20.f : 0.f);
        bool bar = b.progress > -1.5f;
        float th = titleH + (b.lText ? 2 + LayoutHeight(b.lText.Get()) : 0) + (bar ? kProgressH : 0.f);
        float ty = b.card.top + (b.h - b.shortcutRows - th) / 2;
        if (b.dot) {
            // Status dot, centred on the title line when the description is long, like an icon otherwise.
            D2D1_COLOR_F dcol = DotColor(b.dot, t);
            float cx = x + kPadX + kIconW / 2, cyd = b.card.top + b.h / 2;
            p.FillRound({cx - 4, cyd - 4, cx + 4, cyd + 4}, 4, dcol);
        } else if (b.icon) {
            float cy = b.card.top + b.h / 2;
            p.Glyph(b.icon, {x + kPadX, cy - kIconW / 2, x + kPadX + kIconW, cy + kIconW / 2}, ui::Tok::IconLg, tc);
        }
        float tl = x + ((b.icon || b.dot) ? kTextL : kPadX);
        float lh = LayoutHeight(b.lTitle.Get());
        DrawLayout(b.lTitle.Get(), tl, ty + (titleH - lh) / 2, tc);
        if (pill) {
            p.Badge({tl + LayoutWidth(b.lTitle.Get()) + ui::Tok::S2, ty + titleH / 2}, b.status,
                    b.accent ? ui::BadgeKind::Accent : b.dot == Block::DotOk ? ui::BadgeKind::Success : b.dot == Block::DotBad ? ui::BadgeKind::Critical
                    : b.dot == Block::DotWarn ? ui::BadgeKind::Caution : ui::BadgeKind::Neutral);
        }
        if (b.lText) DrawLayout(b.lText.Get(), tl, ty + titleH + 2, dc);
        if (bar) {   // under the text, as wide as the text column
            float by = ty + titleH + (b.lText ? 2 + LayoutHeight(b.lText.Get()) : 0.f) + kProgressH / 2;
            float br = b.ctlRect.right > b.ctlRect.left ? b.ctlRect.left - kCtlGap : b.card.right - kPadX;
            float phase = 0;
            if (b.progress < 0) { phase = float(GetTickCount64() % 1600) / 1600.f; animating_ = true; }   // timer only while it shows
            p.ProgressBar({tl, by - 2, std::max(tl + 40, std::min(br, tl + 420)), by + 2}, std::min(b.progress, 1.f), phase);
        }
        DrawRowControl(p, b);
        break;
    }
    case Block::TextCard: {
        if (!b.first) p.Divider(b.card.left + 1, b.card.right - 1, b.card.top);
        float x = b.card.left;
        float lcy = b.card.top + b.h / 2;   // the lead is centred on the card
        if (!b.badge.empty()) {
            D2D1_RECT_F c{x + kPadX, lcy - 12, x + kPadX + kIconW, lcy + 12};
            p.FillRound(c, 12, ui::WithAlpha(t.accent, t.dark ? 0.2f : 0.12f));
            p.Text(b.badge, c, ui::Tok::Caption, t.accent, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        } else if (b.icon) {
            p.Glyph(b.icon, {x + kPadX, lcy - kIconW / 2, x + kPadX + kIconW, lcy + kIconW / 2}, ui::Tok::IconLg, t.text);
        }
        float tl = x + ((b.icon || !b.badge.empty()) ? kTextL : kPadX);
        float ty = b.card.top + 17;
        if (!b.bullets.empty()) {
            ty = b.card.top + ui::Tok::S4;
            DrawLayout(b.lTitle.Get(), tl, ty, t.text);
            float tx = tl + LayoutWidth(b.lTitle.Get()) + ui::Tok::S2, tm = ty + LayoutHeight(b.lTitle.Get()) / 2;
            if (!b.status.empty()) tx += p.Badge({tx, tm}, b.status, ui::BadgeKind::Solid) + ui::Tok::S2;
            if (b.lValue) DrawLayout(b.lValue.Get(), tx, tm - LayoutHeight(b.lValue.Get()) / 2, t.textDim);
            ty += LayoutHeight(b.lTitle.Get()) + ui::Tok::S2;
            for (auto& l : b.lItems) {
                p.FillRound({tl + 3, ty + 8, tl + 7, ty + 12}, 2, t.textDim);
                DrawLayout(l.Get(), tl + ui::Tok::S4, ty, t.text);
                ty += LayoutHeight(l.Get()) + 6;
            }
            break;
        }
        if (b.lTitle) { DrawLayout(b.lTitle.Get(), tl, ty, t.text); ty += LayoutHeight(b.lTitle.Get()) + 4; }
        DrawLayout(b.lText.Get(), tl, ty, body);
        break;
    }
    case Block::Chips: {
        p.Card(b.card);
        float pad = kPadX + 2;
        if (b.lTitle) DrawLayout(b.lTitle.Get(), b.card.left + pad, b.card.top + pad - 1, t.text);
        if (b.lValue) DrawLayout(b.lValue.Get(), b.card.right - pad - LayoutWidth(b.lValue.Get()), b.card.top + pad + 1, t.textDim);
        D2D1_COLOR_F cf = t.control, cb = t.controlStroke;
        for (size_t i = 0; i < b.itemRects.size(); ++i) {
            const D2D1_RECT_F& r = b.itemRects[i];
            if (r.bottom < scroll_ - 50 || r.top > scroll_ + ViewHeight() + 50) continue;
            p.FillRound(r, ui::Tok::RadiusSm, cf);
            p.StrokeRound(r, ui::Tok::RadiusSm, cb);
            float lh = LayoutHeight(b.lItems[i].Get());
            DrawLayout(b.lItems[i].Get(), r.left + 9, r.top + (r.bottom - r.top - lh) / 2, t.text);
        }
        break;
    }
    case Block::Keys: {
        p.Card(b.card);
        for (size_t i = 0; i < b.itemRects.size(); ++i) {
            const D2D1_RECT_F& rr = b.itemRects[i];
            if (i > 0) p.Divider(rr.left + 1, rr.right - 1, rr.top);
            for (size_t k = 0; k < b.capRects[i].size(); ++k) {
                const D2D1_RECT_F& c = b.capRects[i][k];
                const std::wstring& s = b.keys[i].first[k];
                bool sep = s == L"+" || s == L"or" || s == L"/" || s == L"…";
                float lh = LayoutHeight(b.lCaps[i][k].Get());
                if (sep) { DrawLayout(b.lCaps[i][k].Get(), c.left, c.top + (28 - lh) / 2, t.textDim); continue; }
                p.KeyCap(c, s);
            }
            float lh = LayoutHeight(b.lItems[i].Get());
            DrawLayout(b.lItems[i].Get(), rr.left + 18 + b.capsW, rr.top + (rr.bottom - rr.top - lh) / 2, body);
        }
        break;
    }
    case Block::Hero: {
        p.Card(b.card);
        float x = b.card.left, cy = (b.card.top + b.card.bottom) / 2;
        if (appIcon_) tgt_->DrawBitmap(appIcon_.Get(), {x + 26, cy - 32, x + 90, cy + 32}, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        else p.Glyph(0xE890, {x + 26, cy - 32, x + 90, cy + 32}, 40.f, t.accent);
        float tl = x + 108;
        float th = LayoutHeight(b.lTitle.Get()) + 2 + LayoutHeight(b.lValue.Get()) + (b.lText ? 6 + LayoutHeight(b.lText.Get()) : 0);
        float ty = cy - th / 2;
        DrawLayout(b.lTitle.Get(), tl, ty, t.text); ty += LayoutHeight(b.lTitle.Get()) + 2;
        DrawLayout(b.lValue.Get(), tl, ty, body); ty += LayoutHeight(b.lValue.Get()) + 6;
        if (b.lText) DrawLayout(b.lText.Get(), tl, ty, t.textDim);
        if (b.ctl != Block::None) DrawCoffee(p, b);
        break;
    }
    case Block::Search: {
        D2D1_RECT_F r = b.ctlRect;
        bool focused = FocusedBlock() == &b && GetFocus() == hwnd_;
        float hv = b.btns[0].hoverAnim.Value();
        if (b.btns[0].hoverAnim.Running()) animating_ = true;
        p.TextField(r, hv > 0.5f, focused);
        float lh = LayoutHeight(b.lText.Get());
        float ty = r.top + (r.bottom - r.top - lh) / 2;
        DrawLayout(b.lText.Get(), r.left + 12, ty, b.text.empty() ? t.textDim : t.text);
        if (focused) {
            float cx = r.left + 12 + (b.text.empty() ? 0.f : LayoutWidth(b.lText.Get())) + 1;
            p.FillRound({cx, ty + 2, cx + 1, ty + lh - 2}, 0, t.text);
        }
        if (b.icon) {   // plain field: a valid colour shows its swatch at the right
            UINT32 rgb = 0;
            if (ui::ParseHexColor(b.text, &rgb)) {
                float cy = (r.top + r.bottom) / 2;
                p.FillRound({r.right - 30, cy - 9, r.right - 12, cy + 9}, ui::Tok::RadiusSm, Rgb(rgb));
                p.StrokeRound({r.right - 30, cy - 9, r.right - 12, cy + 9}, ui::Tok::RadiusSm, t.controlStroke);
            }
            break;
        }
        p.Glyph(b.text.empty() ? 0xE721 : 0xE711, {r.right - 36, r.top, r.right - 8, r.bottom}, b.text.empty() ? ui::Tok::Icon : 10.f, t.textDim);
        break;
    }
    case Block::Buttons:
        for (size_t i = 0; i < b.btns.size(); ++i) {
            if (b.btns[i].hoverAnim.Running()) animating_ = true;
            p.TextButton(b.btns[i], b.labels[i], b.accent && i == 0);
        }
        break;
    default: break;
    }
}

D2D1_RECT_F AppWindow::ScrollTrack() const {
    RECT rc; GetClientRect(hwnd_, &rc);
    float w = rc.right / scale_, h = rc.bottom / scale_;
    return {w - 14, kHeaderH + 2, w - 2, h - 4};
}
D2D1_RECT_F AppWindow::ScrollThumb() const {
    D2D1_RECT_F tr = ScrollTrack();
    float th = tr.bottom - tr.top, vh = ViewHeight();
    float len = std::max(36.f, th * vh / std::max(vh, contentH_));
    float ms = MaxScroll();
    float pos = ms > 0 ? (th - len) * (scroll_ / ms) : 0;
    return {tr.left, tr.top + pos, tr.right, tr.top + pos + len};
}

void AppWindow::DrawScrollbar(ui::Painter& p) {
    if (MaxScroll() <= 0.5f) return;
    ui::ScrollBar sb;
    sb.rect = ScrollTrack();
    sb.total = contentH_; sb.page = ViewHeight(); sb.pos = scroll_;
    sb.grow = scrollHover_;
    if (scrollDrag_) sb.grow.Set(1.f);
    if (scrollHover_.Running()) animating_ = true;
    p.ScrollBar(sb);
}

// Tests only (PLUTO_TEST_GDI_PRESENT=1, harness screen captures): some test machines never show what an HWND render target
// presents, so draw into a premultiplied DIB and BitBlt it like ui::ShowDialog does (DWM still composes the backdrop).
bool AppWindow::PaintThroughGdi() {
    static const bool on = g_testMode && GetEnvironmentVariableW(L"PLUTO_TEST_GDI_PRESENT", nullptr, 0) > 0;
    if (!on) return false;
    RECT rc; GetClientRect(hwnd_, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) return true;
    HDC wdc = GetDC(hwnd_), mdc = CreateCompatibleDC(wdc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = rc.right; bi.bmiHeader.biHeight = -rc.bottom; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = dib ? SelectObject(mdc, dib) : nullptr;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, theme_.backdrop ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE), (float)dpi_, (float)dpi_);
    ComPtr<ID2D1DCRenderTarget> dt;
    if (dib && SUCCEEDED(d2d_->CreateDCRenderTarget(&props, &dt)) && SUCCEEDED(dt->BindDC(mdc, &rc))) {
        dt->SetTextAntialiasMode(theme_.backdrop ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        ComPtr<ID2D1SolidColorBrush> keepBrush = brush_;
        ComPtr<ID2D1Bitmap> keepIcon = appIcon_, keepCoffee = std::move(coffee_);   // a bitmap only draws on the target it was made for
        CreateDeviceResources(dt.Get(), &brush_, &appIcon_);
        screenTgt_ = dt.Get();
        PaintTo(dt.Get());
        screenTgt_ = nullptr;
        brush_ = keepBrush; appIcon_ = keepIcon; coffee_ = keepCoffee;
        BitBlt(wdc, 0, 0, rc.right, rc.bottom, mdc, 0, 0, SRCCOPY);
    }
    if (old) SelectObject(mdc, old);
    if (dib) DeleteObject(dib);
    DeleteDC(mdc);
    ReleaseDC(hwnd_, wdc);
    if (animating_) Kick();
    return true;
}

void AppWindow::Paint() {
    if (PaintThroughGdi()) return;
    if (!EnsureTarget()) return;
    HRESULT hr = PaintTo(rt_.Get());
    if (hr == D2DERR_RECREATE_TARGET) { rt_.Reset(); appIcon_.Reset(); coffee_.Reset(); brush_.Reset(); InvalidateRect(hwnd_, nullptr, FALSE); }
    if (animating_) Kick();
    ui::DescriptionChanged(hwnd_);
}

HRESULT AppWindow::PaintTo(ID2D1RenderTarget* target) {
    tgt_ = target;
    animating_ = false;
    RECT rc; GetClientRect(hwnd_, &rc);
    float cw = rc.right / scale_, ch = rc.bottom / scale_;
    if (std::fabs(ContentWidth() - layoutW_) > 0.5f) Layout();
    tgt_->BeginDraw();
    tgt_->SetTransform(D2D1::Matrix3x2F::Identity());
    // Offscreen captures have no backdrop behind them: the page colour stands in for it (what DWM shows when inactive).
    tgt_->Clear(target == rt_.Get() || target == screenTgt_ ? theme_.page : theme_.bg);
    ui::Painter p(tgt_, theme_, dw_.Get());

    tgt_->PushAxisAlignedClip({0, 0, kNavW, ch}, D2D1_ANTIALIAS_MODE_ALIASED);
    DrawNav(p);
    tgt_->PopAxisAlignedClip();

    // Page change: title and page fade in and rise 8 DIP (only while it runs: a layer costs nothing when idle).
    float pageIn = pageAnim_.Running() ? pageAnim_.Value() : 1.f;
    ComPtr<ID2D1Layer> fade;
    if (pageIn < 1.f) {
        animating_ = true;
        if (SUCCEEDED(tgt_->CreateLayer(nullptr, &fade)))
            tgt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                  D2D1::IdentityMatrix(), pageIn), fade.Get());
    }
    const float rise = (1.f - pageIn) * 8.f;
    tgt_->SetTransform(D2D1::Matrix3x2F::Translation(0, rise));
    // Fixed page title (breadcrumb when the page has a parent).
    for (auto& bp : blocks_) {
        Block& b = *bp;
        if (b.kind != Block::Title) continue;
        float x = ContentLeft();
        float lh = LayoutHeight(b.lTitle.Get());
        float y = 26 + (40 - lh) / 2;
        if (b.lText) {
            bool hot = b.value >= 0 && b.btns.size() == 1 && b.btns[0].hover;
            DrawLayout(b.lText.Get(), x, y, hot ? theme_.text : theme_.textDim);
            x += LayoutWidth(b.lText.Get()) + 8;
            p.Glyph(0xE76C, {x, 26, x + 24, 66}, 14.f, theme_.textDim);
            x += 32;
        }
        DrawLayout(b.lTitle.Get(), x, y, theme_.text);
    }

    // Scrolling page
    if (std::fabs(scrollTarget_ - scroll_) > 0.3f) animating_ = true;
    tgt_->PushAxisAlignedClip({kNavW, kHeaderH - 6, cw, ch}, D2D1_ANTIALIAS_MODE_ALIASED);
    tgt_->SetTransform(D2D1::Matrix3x2F::Translation(0, kHeaderH + rise - std::round(scroll_ * scale_) / scale_));
    float vh = ViewHeight();
    for (auto& bp : blocks_)
        if (Groups(bp->kind) && bp->first && bp->group.bottom > scroll_ - 8 && bp->group.top < scroll_ + vh + 8) p.Card(bp->group);
    for (auto& bp : blocks_) {
        Block& b = *bp;
        if (b.kind == Block::Title) continue;
        if (b.y + b.h < scroll_ - 8 || b.y > scroll_ + vh + 8) continue;
        DrawBlock(p, b);
    }
    // keyboard focus ring
    if (focus_ >= 0 && focusVisible_) {
        Block* fb = nullptr; int sub = 0;
        if (FocusTarget(focus_, &fb, &sub)) {
            if (fb->MultiButton()) DrawFocus(p, fb->btns[sub].rect, fb->ctl == Block::Swatches ? 14.f : 4.f);
            else if (fb->kind == Block::Search) DrawFocus(p, fb->ctlRect, 4);
            else if (fb->ctl == Block::Link || fb->ctl == Block::External || fb->ctl == Block::Shortcut) DrawFocus(p, Inflate(fb->card, -ui::Tok::S1), ui::Tok::RadiusSm);
            else if (fb->ctl == Block::Toggle) DrawFocus(p, fb->toggle.rect, 10);
            else DrawFocus(p, fb->ctlRect, fb->kind == Block::Hero ? ui::Tok::Radius : 4.f);
        }
    }
    tgt_->SetTransform(D2D1::Matrix3x2F::Identity());
    tgt_->PopAxisAlignedClip();
    if (fade) tgt_->PopLayer();
    // Soft divider under the fixed title once the page is scrolled.
    if (scroll_ > 1) p.Divider(kNavW, cw, kHeaderH - 7);
    DrawScrollbar(p);

    HRESULT hr = tgt_->EndDraw();
    tgt_ = nullptr;
    return hr;
}

void AppWindow::Kick() {
    if (!hwnd_ || timerOn_) return;
    timerOn_ = true;
    lastAnimTick_ = NowMs();
    ui::SetFrameTimer(hwnd_, kTimerAnim);   // once per display frame
}

// ================================================================ focus
int AppWindow::FocusTotal() const {
    int n = 0;
    for (auto& b : blocks_) n += b->FocusCount();
    return n;
}
bool AppWindow::FocusTarget(int idx, Block** out, int* sub) const {
    if (idx < 0) return false;
    for (auto& b : blocks_) {
        int c = b->FocusCount();
        if (idx < c) { *out = b.get(); *sub = idx; return true; }
        idx -= c;
    }
    return false;
}
void AppWindow::MoveFocus(int dir) {
    int n = FocusTotal();
    // Order: nav (-1), then the page's controls; Tab wraps around.
    int f = focus_ + dir;
    if (f >= n) f = -1;
    if (f < -1) f = n - 1;
    focus_ = f;
    EnsureFocusVisible();
    InvalidateRect(hwnd_, nullptr, FALSE);
}
void AppWindow::EnsureFocusVisible() {
    Block* b = nullptr; int sub = 0;
    if (!FocusTarget(focus_, &b, &sub)) return;
    D2D1_RECT_F r = b->MultiButton() ? b->btns[sub].rect : b->card;
    float vh = ViewHeight();
    if (r.top - 12 < scrollTarget_) ScrollTo(r.top - 12, true);
    else if (r.bottom + 12 > scrollTarget_ + vh) ScrollTo(r.bottom + 12 - vh, true);
}

void AppWindow::ShowBlock(const std::wstring& title) {
    for (auto& b : blocks_) {
        if (b->title == title && b->kind != Block::Title) { ScrollTo(b->y - 12, true); return; }
        for (size_t i = 0; i < b->keys.size(); ++i)   // a row in a table of keys
            if (b->keys[i].second == title) { ScrollTo(b->y + b->h * float(i) / float(b->keys.size()) - 60, true); return; }
    }
}

void AppWindow::ScrollTo(float y, bool animate) {
    scrollTarget_ = std::clamp(y, 0.f, MaxScroll());
    if (!animate || !ui::AnimationsEnabled()) scroll_ = scrollTarget_;
    Kick();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

// ================================================================ for screen readers (ui/ui_tree.h)
// Ids: 1.. = pages in the navigation pane; 1000 + 64 * block + part = what the page shows.
void AppWindow::Describe(std::vector<ui::Node>& out) {
    using ui::NodeRole;
    if (std::fabs(ContentWidth() - layoutW_) > 0.5f) Layout();
    for (int i = 0; i < (int)nav_.size(); ++i) {
        if (!NavVisible(i)) continue;
        ui::Node n;
        n.id = 1 + i;
        n.role = NodeRole::Choice;
        n.name = nav_[i].text;
        n.on = i == page_;
        n.focused = focus_ < 0 && i == page_;
        if (nav_[i].dot) n.help = L"Something new";
        n.rect = ui::NodeRect(NavItemRect(i), scale_);
        n.hidden = n.rect.bottom <= 0 || n.rect.top >= NavBottomPx();
        out.push_back(std::move(n));
    }
    const float dy = kHeaderH - scroll_, bottom = kHeaderH + ViewHeight();
    int fidx = 0;
    for (size_t bi = 0; bi < blocks_.size(); ++bi) {
        Block& b = *blocks_[bi];
        const int base = 1000 + int(bi) * 64, focusAt = fidx;
        fidx += b.FocusCount();
        auto add = [&](int part, NodeRole role, const std::wstring& name, const D2D1_RECT_F& r, bool header = false) -> ui::Node& {
            out.push_back({});
            ui::Node& n = out.back();
            n.id = base + part;
            n.role = role;
            n.name = name;
            n.enabled = b.enabled || role == NodeRole::Text;
            n.rect = ui::NodeRect(r, scale_, 0, header ? 0 : dy);
            n.hidden = !header && (r.bottom + dy <= kHeaderH || r.top + dy >= bottom);
            return n;
        };
        const D2D1_RECT_F whole = b.card.bottom > b.card.top ? b.card : D2D1::RectF(ContentLeft(), b.y, ContentLeft() + ContentWidth(), b.y + b.h);
        const bool focused = focus_ == focusAt && b.FocusCount() > 0;
        std::wstring name = b.title;
        if (!b.status.empty()) name += (name.empty() ? L"" : L", ") + b.status;
        switch (b.kind) {
        case Block::Gap: break;
        case Block::Title: add(0, NodeRole::Text, b.title, {ContentLeft(), 0, ContentLeft() + ContentWidth(), kHeaderH}, true).heading = 1; break;
        case Block::Section: add(0, NodeRole::Text, b.title, whole).heading = 2; break;
        case Block::Para: add(0, NodeRole::Text, b.text, whole); break;
        case Block::TextCard: {
            std::wstring s = b.badge.empty() ? b.title : b.badge + L". " + b.title;
            if (!b.text.empty()) s += (s.empty() ? L"" : L". ") + b.text;
            for (auto& x : b.bullets) s += (s.empty() ? L"" : L"\n") + x;
            add(0, NodeRole::Text, s, whole);
            break;
        }
        case Block::Chips: {
            std::wstring s = b.title;
            for (auto& x : b.chips) s += (s.empty() ? L"" : L", ") + x;
            add(0, NodeRole::Text, s, whole);
            break;
        }
        case Block::Keys:
            for (size_t i = 0; i < b.keys.size() && i < 60; ++i) {
                std::wstring s;
                for (auto& k : b.keys[i].first) s += (s.empty() ? L"" : L" ") + k;
                add(int(i), NodeRole::Text, s + L": " + b.keys[i].second, whole);
            }
            break;
        case Block::Hero:
            add(0, NodeRole::Text, b.title + L". " + b.text, whole);
            if (b.ctl != Block::None && !b.btns.empty()) add(1, NodeRole::Button, L"Buy me a coffee", b.btns[0].rect).focused = focused;
            break;
        case Block::Buttons:
            for (size_t i = 0; i < b.labels.size() && i < b.btns.size(); ++i) add(int(i), NodeRole::Button, b.labels[i], b.btns[i].rect).focused = focus_ == focusAt + int(i);
            break;
        case Block::Search: {
            ui::Node& n = add(0, NodeRole::Edit, b.title.empty() ? L"Search" : b.title, b.ctlRect);
            n.value = b.text;
            n.focused = focused;
            break;
        }
        case Block::Row: {
            auto one = [&](NodeRole role, const std::wstring& what, const D2D1_RECT_F& r) -> ui::Node& {
                ui::Node& n = add(0, role, what, r);
                n.help = b.text;
                n.focused = focused;
                return n;
            };
            switch (b.ctl) {
            case Block::None: add(0, NodeRole::Text, b.text.empty() ? name : name + L". " + b.text, whole); break;
            case Block::Toggle: one(NodeRole::Toggle, name, whole).on = b.toggle.on; break;
            case Block::Dropdown: one(NodeRole::Combo, name, whole).value = b.sel >= 0 && b.sel < (int)b.options.size() ? b.options[b.sel] : L""; break;
            case Block::Slider: {
                ui::Node& n = one(NodeRole::Slider, name, whole);
                n.low = b.vmin; n.high = b.vmax; n.now = b.value; n.step = b.step;
                n.value = b.valueText ? b.valueText(b.value) : std::to_wstring(b.value);
                break;
            }
            case Block::Button: one(NodeRole::Button, name + L", " + b.buttonText, whole); break;
            case Block::Link: one(NodeRole::Button, name, whole); break;
            case Block::External: one(NodeRole::Link, name, whole); break;
            case Block::Actions: case Block::Swatches:
                add(63, NodeRole::Text, b.text.empty() ? name : name + L". " + b.text, whole);
                for (size_t i = 0; i < b.labels.size() && i < b.btns.size() && i < 62; ++i) {
                    ui::Node& n = add(int(i), b.ctl == Block::Swatches ? NodeRole::Choice : NodeRole::Button, b.labels[i] + L", " + b.title, b.btns[i].rect);
                    n.on = b.ctl == Block::Swatches && b.sel == int(i);
                    n.focused = focus_ == focusAt + int(i);
                }
                break;
            case Block::Shortcut: {
                std::wstring keys;
                for (auto& c : b.chips) keys += (keys.empty() ? L"" : L" or ") + c;
                if (b.capturing) keys = b.captureText;
                ui::Node& n = one(NodeRole::Button, b.title + L", " + (keys.empty() ? L"no shortcut" : keys), whole);
                n.help = b.text.empty() ? L"Press to add a shortcut" : b.text;
                for (size_t i = 0; i < b.parts.size() && i < b.btns.size() && i < 60; ++i) {
                    const auto [part, index] = b.parts[i];
                    if (b.btns[i].rect.right <= b.btns[i].rect.left) continue;
                    if (part == Block::PartAdd) add(int(i) + 1, NodeRole::Button, L"Add shortcut for " + b.title, b.btns[i].rect);
                    else if (part == Block::PartChip && index < (int)b.chips.size()) add(int(i) + 1, NodeRole::Button, L"Change " + b.chips[index] + L" for " + b.title, b.btns[i].rect);
                    else if (part == Block::PartChipX && index < (int)b.chips.size()) add(int(i) + 1, NodeRole::Button, L"Remove " + b.chips[index] + L" from " + b.title, b.btns[i].rect);
                    else if (part == Block::PartLabel && index < (int)b.labels.size()) add(int(i) + 1, NodeRole::Button, b.labels[index] + L", " + b.title, b.btns[i].rect);
                }
                break;
            }
            }
            break;
        }
        }
    }
}

void AppWindow::ActOn(int id, ui::NodeAct act, double number, const std::wstring& text) {
    if (id >= 1 && id <= (int)nav_.size()) {
        if (!NavVisible(id - 1)) return;
        focus_ = -1;
        if (id - 1 != page_) Select(id - 1);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    const int bi = (id - 1000) / 64, part = (id - 1000) % 64;
    if (id < 1000 || bi >= (int)blocks_.size()) return;
    Block& b = *blocks_[bi];
    int at = 0;
    for (int i = 0; i < bi; ++i) at += blocks_[i]->FocusCount();
    if (b.FocusCount()) { focus_ = at + (b.MultiButton() ? std::min(part, b.FocusCount() - 1) : 0); focusVisible_ = true; EnsureFocusVisible(); }
    if (act == ui::NodeAct::Press) {
        if (b.kind == Block::Row && b.ctl == Block::Shortcut && part) ClickPart(b, part - 1);
        else Activate(b, part, true);
    } else if (act == ui::NodeAct::SetNumber && b.ctl == Block::Slider) {
        SlideBy(b, int(std::lround((number - b.value) / b.step)));
    } else if (act == ui::NodeAct::SetText && b.kind == Block::Search) {
        b.text = text;
        if (b.onText) { auto f = b.onText; f(text); }
        layoutW_ = -1;
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

// ================================================================ actions
void AppWindow::Activate(Block& b, int index, bool fromKeyboard) {
    if (!b.enabled) return;
    if (b.MultiButton()) {
        if (index >= 0 && index < (int)b.clicks.size() && b.clicks[index]) { auto f = b.clicks[index]; f(); }
        return;
    }
    switch (b.ctl) {
    case Block::Toggle:
        if (fromKeyboard) { b.toggle.Flip(); Kick(); }
        if (b.onToggle) { auto f = b.onToggle; bool on = b.toggle.on; f(on); }
        break;
    case Block::Dropdown: OpenDropdown(b); break;
    case Block::Button: case Block::Link: case Block::External:
        if (b.onClick) { auto f = b.onClick; f(); }
        break;
    case Block::Shortcut:
        if (b.onPart) { auto f = b.onPart; f(Block::PartRow, 0); }
        break;
    default: break;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::ClickPart(Block& b, int bi) {
    if (bi < 0 || bi >= (int)b.parts.size() || !b.onPart) return;
    auto f = b.onPart;
    auto pr = b.parts[bi];
    f(pr.first, pr.second);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

Block* AppWindow::FocusedBlock() {
    Block* b = nullptr; int sub = 0;
    return FocusTarget(focus_, &b, &sub) ? b : nullptr;
}

bool AppWindow::OnChar(wchar_t c) {
    if (c < 32 || c == 127) return false;
    Block* fb = FocusedBlock();
    if (!fb || fb->kind != Block::Search) {
        // Typing on a page with a search box goes to the search box (like Windows Settings).
        if (c == L' ') return false;
        int idx = 0;
        fb = nullptr;
        for (auto& bp : blocks_) {
            if (bp->kind == Block::Search && !bp->icon) { fb = bp.get(); break; }
            idx += bp->FocusCount();
        }
        if (!fb) return false;
        focus_ = idx;
    }
    fb->text += c;
    if (fb->onText) { auto f = fb->onText; std::wstring t = fb->text; f(t); }
    layoutW_ = -1;
    InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

void AppWindow::OpenDropdown(Block& b) {
    Menu m;
    for (size_t i = 0; i < b.options.size(); ++i) m.Radio(UINT(i + 1), b.options[i], (int)i == b.sel);
    // Drop down from the control's bottom-left corner (screen pixels).
    D2D1_RECT_F r = b.btns[0].rect;
    POINT pt{LONG(r.left * scale_), LONG((r.top + kHeaderH - scroll_) * scale_)};
    ClientToScreen(hwnd_, &pt);
    RECT control{pt.x, pt.y, pt.x + LONG((r.right - r.left) * scale_), pt.y + LONG((r.bottom - r.top) * scale_)};
    SetMenuDarkMode(theme_.dark, hwnd_);
    b.btns[0].pressed = false;
    UINT id = m.ShowDropDown(hwnd_, control);
    if (id == 0 || int(id - 1) == b.sel) return;
    b.sel = int(id - 1);
    if (b.onSelect) { auto f = b.onSelect; int s = b.sel; f(s); }
}

void AppWindow::SlideBy(Block& b, int dir) {
    int v = std::clamp(b.value + dir * b.step, b.vmin, b.vmax);
    if (v == b.value) return;
    b.value = v;
    b.slider.value = float(v - b.vmin) / float(b.vmax - b.vmin);
    if (b.onSlide) { auto f = b.onSlide; f(v); }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool AppWindow::CopyToClipboard(const std::wstring& text) {
    if (g_testMode) { detail::TestLog(L"clipboard: " + text); return true; }
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE,bytes);
    if (!data) return false;
    void* p = GlobalLock(data);
    if (!p) { GlobalFree(data); return false; }
    memcpy(p,text.c_str(),bytes); GlobalUnlock(data);
    bool ok = false;
    if (OpenClipboard(hwnd_)) {
        ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT,data);
        CloseClipboard();
    }
    if (!ok) GlobalFree(data);
    return ok;
}

static std::wstring& LabelOf(Block* b, int index) { return b->labels.empty() ? b->buttonText : b->labels[index]; }
void AppWindow::SetButtonLabel(Block* b, int index, const std::wstring& text, UINT revertMs) {
    if (!b || index < 0 || index >= std::max(1, (int)b->labels.size())) return;
    if (revertMs) {
        bool pending = false;
        for (auto& r : reverts_) if (r.b == b && r.index == index) pending = true;
        if (!pending) reverts_.push_back({b, index, LabelOf(b, index), GetTickCount64() + revertMs});
        else for (auto& r : reverts_) if (r.b == b && r.index == index) r.at = GetTickCount64() + revertMs;
        SetTimer(hwnd_, kTimerRevert, 250, nullptr);
    }
    LabelOf(b, index) = text;
    float w = layoutW_;
    layoutW_ = -1;
    (void)w;
    Layout();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

// ================================================================ input
D2D1_POINT_2F AppWindow::ToDip(LPARAM l) const {
    return D2D1::Point2F(GET_X_LPARAM(l) / scale_, GET_Y_LPARAM(l) / scale_);
}

void AppWindow::OnMouse(UINT msg, D2D1_POINT_2F pt) {
    RECT rc; GetClientRect(hwnd_, &rc);
    bool inNav = pt.x >= 0 && pt.x < kNavW;
    bool inContent = !inNav && pt.y >= kHeaderH - 6 && msg != WM_MOUSELEAVE;
    D2D1_POINT_2F cp = inContent ? D2D1::Point2F(pt.x, pt.y - kHeaderH + scroll_) : D2D1::Point2F(-1e6f, -1e6f);
    if (msg == WM_MOUSELEAVE) pt = D2D1::Point2F(-1e6f, -1e6f);

    // Scrollbar drag owns the mouse.
    if (scrollDrag_) {
        if (msg == WM_MOUSEMOVE) {
            D2D1_RECT_F tr = ScrollTrack(), th = ScrollThumb();
            float range = (tr.bottom - tr.top) - (th.bottom - th.top);
            if (range > 0) ScrollTo((pt.y - scrollDragOff_ - tr.top) / range * MaxScroll(), false);
        } else if (msg == WM_LBUTTONUP) {
            scrollDrag_ = false;
            ReleaseCapture();
            scrollHover_.Set(ui::InRect(Inflate(ScrollTrack(), 2), pt) ? 1.f : 0.f);
            Kick();
        }
        return;
    }
    bool sbHit = MaxScroll() > 0.5f && ui::InRect(Inflate(ScrollTrack(), 2), pt);
    if (sbHit != scrollHot_) { scrollHot_ = sbHit; scrollHover_.Set(sbHit ? 1.f : 0.f); Kick(); }
    if (msg == WM_LBUTTONDOWN && sbHit) {
        D2D1_RECT_F th = ScrollThumb();
        if (pt.y >= th.top && pt.y < th.bottom) {
            scrollDrag_ = true;
            scrollDragOff_ = pt.y - th.top;
            SetCapture(hwnd_);
        } else {
            ScrollTo(scrollTarget_ + (pt.y < th.top ? -1 : 1) * ViewHeight() * 0.9f, true);
        }
        return;
    }
    if (sbHit) cp = D2D1::Point2F(-1e6f, -1e6f);

    // Navigation pane
    int hot = -1;
    if (inNav && !sbHit)
        for (int i = 0; i < (int)nav_.size(); ++i)
            if (NavVisible(i) && ui::InRect(NavItemRect(i), pt)) { hot = i; break; }
    if (hot != navHot_) {
        if (navHot_ >= 0 && navHot_ < (int)navHover_.size()) navHover_[navHot_].Set(0.f);
        if (hot >= 0) navHover_[hot].Set(1.f);
        navHot_ = hot;
        Kick();
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
        focusVisible_ = false;
        if (hot >= 0) { navPressed_ = hot; focus_ = -1; SetCapture(hwnd_); InvalidateRect(hwnd_, nullptr, FALSE); return; }
    }
    if (msg == WM_LBUTTONUP && navPressed_ >= 0) {
        int pr = navPressed_;
        navPressed_ = -1;
        ReleaseCapture();
        if (pr == hot) Select(hot);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // Header breadcrumb
    for (auto& bp : blocks_) {
        Block& b = *bp;
        if (b.kind != Block::Title || b.value < 0 || b.itemRects.empty()) continue;
        if (b.btns.size() != 1) b.btns.resize(1);
        b.btns[0].rect = b.itemRects[0];
        bool wasHot = b.btns[0].hover;
        if (b.btns[0].Track(msg, pt)) { int to = b.value; Select(to); return; }
        if (wasHot != b.btns[0].hover) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    // Page widgets. Actions run after the loop: they may rebuild the page.
    std::vector<std::function<void()>> actions;
    int fidx = 0;
    for (auto& bp : blocks_) {
        Block& b = *bp;
        int fc = b.FocusCount();
        if (b.enabled) {
            if (b.MultiButton()) {
                for (size_t i = 0; i < b.btns.size(); ++i) {
                    bool h0 = b.btns[i].hover;
                    if (msg == WM_LBUTTONDOWN && b.btns[i].Hit(cp)) focus_ = fidx + (int)i;
                    if (b.btns[i].Track(msg, cp)) { Block* pb = &b; int ii = (int)i; actions.push_back([this, pb, ii] { Activate(*pb, ii, false); }); }
                    if (h0 != b.btns[i].hover) Kick();
                }
            } else if (b.kind == Block::Search) {
                bool h0 = b.btns[0].hover;
                b.btns[0].Track(msg, cp);
                if (h0 != b.btns[0].hover) Kick();
                if (msg == WM_LBUTTONDOWN && ui::InRect(b.ctlRect, cp)) {
                    focus_ = fidx;
                    // the x clears the query
                    if (!b.icon && !b.text.empty() && cp.x > b.ctlRect.right - 36) {
                        b.text.clear();
                        Block* pb = &b;
                        actions.push_back([this, pb] { if (pb->onText) { auto f = pb->onText; f(L""); } layoutW_ = -1; });
                    }
                }
            } else if (b.kind == Block::Row || b.kind == Block::Hero) {
                switch (b.ctl) {
                case Block::Toggle: {
                    if (msg == WM_LBUTTONDOWN && ui::InRect(b.toggle.rect, cp)) focus_ = fidx;
                    if (b.toggle.Track(msg, cp)) { Block* pb = &b; actions.push_back([this, pb] { Activate(*pb, 0, false); }); Kick(); }
                    if (msg == WM_MOUSEMOVE) InvalidateRect(hwnd_, nullptr, FALSE);
                    break;
                }
                case Block::Slider: {
                    b.slider.enabled = b.enabled;
                    if (msg == WM_LBUTTONDOWN && b.enabled && ui::InRect(b.slider.rect, cp)) { focus_ = fidx; SetCapture(hwnd_); }
                    bool wasDrag = b.slider.dragging;
                    if (b.slider.Track(msg, cp)) {
                        int v = b.vmin + (int)std::lround(b.slider.value * (b.vmax - b.vmin) / b.step) * b.step;
                        int before = b.value;
                        b.value = std::clamp(v, b.vmin, b.vmax);
                        if (b.slider.dragging && b.value != before && b.onSlideLive) {
                            auto f = b.onSlideLive; int vv = b.value; actions.push_back([f, vv] { f(vv); });
                        }
                        if (!b.slider.dragging) {
                            b.slider.value = float(b.value - b.vmin) / float(b.vmax - b.vmin);
                            if (b.onSlide) { auto f = b.onSlide; int vv = b.value; actions.push_back([f, vv] { f(vv); }); }
                        }
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    if (wasDrag && !b.slider.dragging) ReleaseCapture();
                    if (b.slider.hoverAnim.Running()) Kick();
                    break;
                }
                case Block::Shortcut: {
                    if (msg == WM_LBUTTONDOWN && ui::InRect(b.card, cp)) focus_ = fidx;
                    int clicked = -1;
                    for (size_t i = 0; i < b.btns.size(); ++i) {
                        bool h0 = b.btns[i].hover;
                        if (b.btns[i].Track(msg, cp)) clicked = std::max(clicked, (int)i);
                        if (h0 != b.btns[i].hover) Kick();
                    }
                    if (msg == WM_LBUTTONDOWN) Kick();
                    if (clicked >= 0) { Block* pb = &b; actions.push_back([this, pb, clicked] { ClickPart(*pb, clicked); }); }
                    break;
                }
                case Block::Dropdown: case Block::Button: case Block::Link: case Block::External: {
                    bool h0 = b.btns[0].hover;
                    if (msg == WM_LBUTTONDOWN && b.btns[0].Hit(cp)) focus_ = fidx;
                    if (b.btns[0].Track(msg, cp)) { Block* pb = &b; actions.push_back([this, pb] { Activate(*pb, 0, false); }); }
                    if (h0 != b.btns[0].hover || msg == WM_LBUTTONDOWN) Kick();
                    break;
                }
                default: break;
                }
            }
        }
        fidx += fc;
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) InvalidateRect(hwnd_, nullptr, FALSE);
    // Every action except the first may refer to a rebuilt page: run only the first (one click = one action).
    if (!actions.empty()) actions.front()();
}

void AppWindow::OnWheel(int delta, D2D1_POINT_2F pt) {
    if (pt.x < kNavW) {
        RECT rc; GetClientRect(hwnd_, &rc);
        float over = NavContentH() - rc.bottom / scale_;
        if (over > 0) { navScroll_ = std::clamp(navScroll_ - delta / 120.f * 60.f, 0.f, over); InvalidateRect(hwnd_, nullptr, FALSE); }
        return;
    }
    ScrollTo(scrollTarget_ - delta / 120.f * kWheelStep, true);
}

bool AppWindow::OnKey(UINT vk) {
    bool shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0;
    float vh = ViewHeight();
    if (Block* sb = FocusedBlock(); sb && sb->kind == Block::Search) {
        auto changed = [&] {
            if (sb->onText) { auto f = sb->onText; std::wstring t = sb->text; f(t); }
            layoutW_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
        };
        switch (vk) {
        case VK_BACK:
            if (!sb->text.empty()) {
                if (ctrl) sb->text.clear(); else sb->text.pop_back();
                changed();
            }
            return true;
        case VK_ESCAPE:
            if (sb->text.empty()) break;
            sb->text.clear();
            changed();
            return true;
        case VK_SPACE: case VK_LEFT: case VK_RIGHT: case VK_HOME: case VK_END: case VK_DELETE: return true;
        case VK_RETURN: focusVisible_ = true; MoveFocus(1); return true;
        }
    }
    switch (vk) {
    case VK_ESCAPE: PostMessageW(hwnd_, WM_CLOSE, 0, 0); return true;
    case VK_TAB:
        if (ctrl) { Select(NextNav(shift ? -1 : 1, true)); return true; }
        focusVisible_ = true;
        MoveFocus(shift ? -1 : 1);
        return true;
    case VK_PRIOR: ScrollTo(scrollTarget_ - vh * 0.9f, true); return true;
    case VK_NEXT: ScrollTo(scrollTarget_ + vh * 0.9f, true); return true;
    }
    focusVisible_ = true;
    if (focus_ < 0) {
        switch (vk) {
        case VK_UP: if (page_ > 0) Select(NextNav(-1, false)); return true;
        case VK_DOWN: if (page_ + 1 < (int)nav_.size()) Select(NextNav(1, false)); return true;
        case VK_HOME: if (ctrl) ScrollTo(0, true); else Select(0); return true;
        case VK_END: if (ctrl) ScrollTo(MaxScroll(), true); else Select((int)nav_.size() - 1); return true;
        case VK_RIGHT: case VK_RETURN: case VK_SPACE:
            if (FocusTotal() > 0) { focus_ = 0; EnsureFocusVisible(); }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        }
        return false;
    }
    Block* b = nullptr; int sub = 0;
    if (!FocusTarget(focus_, &b, &sub)) { focus_ = -1; return false; }
    switch (vk) {
    case VK_UP: MoveFocus(-1); return true;
    case VK_DOWN: if (focus_ + 1 < FocusTotal()) MoveFocus(1); return true;
    case VK_HOME: ScrollTo(0, true); return true;
    case VK_END: ScrollTo(MaxScroll(), true); return true;
    case VK_LEFT: case VK_RIGHT: {
        int d = vk == VK_LEFT ? -1 : 1;
        if (b->kind == Block::Row && b->ctl == Block::Slider) { SlideBy(*b, d); return true; }
        if (b->MultiButton() && sub + d >= 0 && sub + d < (int)b->labels.size()) { MoveFocus(d); return true; }
        if (vk == VK_LEFT) { focus_ = -1; InvalidateRect(hwnd_, nullptr, FALSE); }
        return true;
    }
    case VK_SPACE: case VK_RETURN:
        Activate(*b, sub, true);
        return true;
    }
    return false;
}

bool AppWindow::TestKey(UINT vk) { return OnKey(vk); }
bool AppWindow::TestChar(wchar_t c) { return OnChar(c); }
bool AppWindow::TestKeyCombo(UINT vk, bool ctrl, bool shift, bool alt) {
    if (OnCaptureKey(vk, ctrl, shift, alt, true)) { OnCaptureKey(vk, ctrl, shift, alt, false); return true; }
    return OnKey(vk);
}
bool AppWindow::TestClickPart(const std::wstring& title, int part, int index) {
    for (auto& bp : blocks_) {
        Block& b = *bp;
        if (b.ctl != Block::Shortcut || _wcsicmp(b.title.c_str(), title.c_str()) != 0) continue;
        for (size_t i = 0; i < b.parts.size(); ++i) {
            if (b.parts[i].first != part || b.parts[i].second != index) continue;
            D2D1_RECT_F r = b.btns[i].rect;
            if (r.right <= r.left) return false;
            float vh = ViewHeight();
            if (r.top < scroll_ || r.bottom > scroll_ + vh) ScrollTo(r.top - 40, false);
            float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2 - scroll_ + kHeaderH;
            if (part == Block::PartRow) cx = r.left + 60;   // on the label, away from the chips
            LPARAM l = MAKELPARAM(int(cx * scale_), int(cy * scale_));
            SendMessageW(hwnd_, WM_MOUSEMOVE, 0, l);
            SendMessageW(hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, l);
            SendMessageW(hwnd_, WM_LBUTTONUP, 0, l);
            return true;
        }
    }
    return false;
}

Block* AppWindow::FindBlock(const std::wstring& title) {
    for (auto& b : blocks_) {
        if (_wcsicmp(b->title.c_str(), title.c_str()) == 0) return b.get();
        if (b->MultiButton())
            for (auto& l : b->labels) if (_wcsicmp(l.c_str(), title.c_str()) == 0) return b.get();
    }
    return nullptr;
}

bool AppWindow::TestClick(const std::wstring& title, int index) {
    Block* b = FindBlock(title);
    if (!b) return false;
    if (b->MultiButton()) {
        for (size_t i = 0; i < b->labels.size(); ++i)
            if (_wcsicmp(b->labels[i].c_str(), title.c_str()) == 0) index = (int)i;
    }
    D2D1_RECT_F r = b->MultiButton() ? b->btns[std::clamp(index, 0, (int)b->btns.size() - 1)].rect : b->ctlRect;
    if (r.right <= r.left) return false;
    // Bring it into view, then click its centre through the real window messages (content -> client px).
    float vh = ViewHeight();
    if (r.top < scroll_ || r.bottom > scroll_ + vh) ScrollTo(r.top - 40, false);
    float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2 - scroll_ + kHeaderH;
    if (b->ctl == Block::Slider) cx = r.left + 6 + (r.right - r.left - 12) * (index / 100.f);   // index = target percent
    LPARAM l = MAKELPARAM(int(cx * scale_), int(cy * scale_));
    SendMessageW(hwnd_, WM_MOUSEMOVE, 0, l);
    SendMessageW(hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, l);
    SendMessageW(hwnd_, WM_LBUTTONUP, 0, l);
    return true;
}

// ================================================================ PNG capture (tests)
bool AppWindow::SavePng(const std::wstring& path) {
    if (!hwnd_) return false;
    RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_FRAME);
    DwmFlush();
    RECT wr; GetWindowRect(hwnd_, &wr);
    RECT fr = wr;
    DwmGetWindowAttribute(hwnd_, DWMWA_EXTENDED_FRAME_BOUNDS, &fr, sizeof fr);
    int W = wr.right - wr.left, H = wr.bottom - wr.top;
    HDC sdc = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(sdc);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mdc, bmp);
    BOOL ok = PrintWindow(hwnd_, mdc, 2 /*PW_RENDERFULLCONTENT*/);
    SelectObject(mdc, old);
    // PrintWindow gives the real caption, but a flip-model/hwnd D2D client often comes back as garbage:
    // paint the client once more into an offscreen WIC bitmap with the same code and copy it in.
    if (ok && bits) {
        RECT rc; GetClientRect(hwnd_, &rc);
        POINT org{0, 0}; ClientToScreen(hwnd_, &org);
        int cx0 = org.x - wr.left, cy0 = org.y - wr.top;
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> wb;
        ComPtr<ID2D1RenderTarget> wt;
        if (rc.right > 0 && rc.bottom > 0 &&
            SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            SUCCEEDED(wic->CreateBitmap(rc.right, rc.bottom, GUID_WICPixelFormat32bppBGR, WICBitmapCacheOnLoad, &wb)) &&
            SUCCEEDED(d2d_->CreateWicBitmapRenderTarget(wb.Get(), D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                          D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), (float)dpi_, (float)dpi_), &wt))) {
            ComPtr<ID2D1SolidColorBrush> keepBrush = brush_;
            ComPtr<ID2D1Bitmap> keepIcon = appIcon_, keepCoffee = std::move(coffee_);   // a bitmap only draws on the target it was made for
            CreateDeviceResources(wt.Get(), &brush_, &appIcon_);
            bool anim = animating_;
            PaintTo(wt.Get());
            animating_ = anim;
            brush_ = keepBrush; appIcon_ = keepIcon; coffee_ = keepCoffee;
            WICRect lr{0, 0, rc.right, rc.bottom};
            ComPtr<IWICBitmapLock> lk;
            if (SUCCEEDED(wb->Lock(&lr, WICBitmapLockRead, &lk))) {
                UINT stride = 0, size = 0; BYTE* src = nullptr;
                lk->GetStride(&stride); lk->GetDataPointer(&size, &src);
                for (int y = 0; y < rc.bottom; ++y) {
                    int dy = cy0 + y;
                    if (dy < 0 || dy >= H) continue;
                    int x0 = std::max(0, cx0), x1 = std::min(W, cx0 + (int)rc.right);
                    if (x1 > x0) memcpy((BYTE*)bits + ((size_t)dy * W + x0) * 4, src + (size_t)y * stride + (size_t)(x0 - cx0) * 4, (size_t)(x1 - x0) * 4);
                }
            }
        }
    }
    DeleteDC(mdc);
    ReleaseDC(nullptr, sdc);
    bool saved = false;
    if (ok && bits) {
        int ox = fr.left - wr.left, oy = fr.top - wr.top, cw = fr.right - fr.left, chh = fr.bottom - fr.top;
        ox = std::clamp(ox, 0, W); oy = std::clamp(oy, 0, H);
        cw = std::min(cw, W - ox); chh = std::min(chh, H - oy);
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fe;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
            SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fe, nullptr)) &&
            SUCCEEDED(fe->Initialize(nullptr)) && SUCCEEDED(fe->SetSize(cw, chh))) {
            // WriteSource converts to whatever the PNG encoder prefers (it may not take 32bpp BGR as is).
            BYTE* start = (BYTE*)bits + (size_t)oy * W * 4 + (size_t)ox * 4;
            ComPtr<IWICBitmap> src;
            WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
            fe->SetPixelFormat(&pf);
            saved = SUCCEEDED(wic->CreateBitmapFromMemory(cw, chh, GUID_WICPixelFormat32bppBGR, W * 4, W * 4 * chh, start, &src)) &&
                    SUCCEEDED(fe->WriteSource(src.Get(), nullptr)) && SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit());
        }
    }
    DeleteObject(bmp);
    return saved;
}

// ================================================================ window procedure
LRESULT CALLBACK AppWindow::WndProcStatic(HWND h, UINT m, WPARAM w, LPARAM l) {
    AppWindow* self = nullptr;
    if (m == WM_NCCREATE) {
        self = static_cast<AppWindow*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        self->hwnd_ = h;
    } else {
        self = reinterpret_cast<AppWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    }
    if (!self) return DefWindowProcW(h, m, w, l);
    return self->WndProc(m, w, l);
}

LRESULT AppWindow::WndProc(UINT m, WPARAM w, LPARAM l) {
    HWND h = hwnd_;
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        Paint();
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        if (!rt_ && w) {
            // DWM can decline cloaking. Supply a matching first background even if D2D is delayed.
            HDC dc = reinterpret_cast<HDC>(w);
            RECT rc; GetClientRect(h, &rc);
            auto bg = theme_.bg;
            COLORREF old = SetDCBrushColor(dc, RGB(bg.r * 255, bg.g * 255, bg.b * 255));
            FillRect(dc, &rc, (HBRUSH)GetStockObject(DC_BRUSH));
            SetDCBrushColor(dc, old);
        }
        return 1;
    case WM_SIZE:
        if (w == SIZE_MINIMIZED) return 0;
        if (rt_) rt_->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
        Layout();
        {
            RECT rc; GetClientRect(h, &rc);
            navScroll_ = std::clamp(navScroll_, 0.f, std::max(0.f, NavContentH() - rc.bottom / scale_));
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_DPICHANGED: {
        dpi_ = HIWORD(w);
        dpi_ = UINT(std::lround(PageScale(MonitorFromRect(reinterpret_cast<const RECT*>(l), MONITOR_DEFAULTTONEAREST), dpi_) * 96));   // the drawing surface uses it too
        scale_ = dpi_ / 96.f;
        rt_.Reset(); appIcon_.Reset(); coffee_.Reset(); brush_.Reset();
        const RECT* r = reinterpret_cast<const RECT*>(l);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(l);
        float s = hwnd_ ? PageScale(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), GetDpiForWindow(h)) : 1.f;
        mm->ptMinTrackSize = {LONG(kMinDip.cx * s), LONG(kMinDip.cy * s)};
        return 0;
    }
    case WM_MOUSEMOVE:
        if (!tracking_) {
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, h, 0};
            TrackMouseEvent(&tme);
            tracking_ = true;
        }
        OnMouse(m, ToDip(l));
        return 0;
    case WM_MOUSELEAVE:
        tracking_ = false;
        if (GetCapture() != h) OnMouse(m, D2D1::Point2F(-1e6f, -1e6f));
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        SetFocus(h);
        OnMouse(WM_LBUTTONDOWN, ToDip(l));
        return 0;
    case WM_LBUTTONUP:
        OnMouse(m, ToDip(l));
        if (GetCapture() == h && !scrollDrag_) ReleaseCapture();
        return 0;
    case WM_CAPTURECHANGED:
        if (scrollDrag_ && (HWND)l != h) { scrollDrag_ = false; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_MOUSEWHEEL: {
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &pt);
        OnWheel(GET_WHEEL_DELTA_WPARAM(w), D2D1::Point2F(pt.x / scale_, pt.y / scale_));
        return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        bool down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
        if (OnCaptureKey((UINT)w, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0, GetKeyState(VK_MENU) < 0, down)) {
            if (down) swallowChar_ = true;   // its WM_CHAR / WM_SYSCHAR follows
            return 0;                        // also keeps Alt / F10 from opening the window menu
        }
        if (down) swallowChar_ = false;
        if (m == WM_KEYDOWN && (w == VK_SPACE || w == VK_RETURN) && (l & (1 << 30))) return 0;   // held down: one press, one change
        if (m == WM_KEYDOWN && OnKey((UINT)w)) return 0;
        break;
    }
    case WM_CHAR:
        if (swallowChar_) { swallowChar_ = false; return 0; }
        OnChar((wchar_t)w);
        return 0;
    case WM_SYSCHAR:
        if (swallowChar_) { swallowChar_ = false; return 0; }
        break;
    case WM_TIMER:
        if (w == kTimerAnim) {
            bool scrolling = std::fabs(scrollTarget_ - scroll_) > 0.3f;
            double now = NowMs(), dt = now - lastAnimTick_;
            lastAnimTick_ = now;
            if (scrolling) {
                // 28 % of the way per 15.6 ms, whatever the frame rate (it used to run faster or slower with the tick)
                scroll_ += (scrollTarget_ - scroll_) * ui::SmoothStep(0.28f, dt);
                if (std::fabs(scrollTarget_ - scroll_) <= 0.3f) scroll_ = scrollTarget_;
            }
            if (scrolling || animating_) {
                // Hover moves while scrolling: refresh widget hover under the cursor.
                InvalidateRect(h, nullptr, FALSE);
            } else {
                ui::KillFrameTimer(h, kTimerAnim);
                timerOn_ = false;
            }
            return 0;
        }
        if (w == kTimerRevert) {
            ULONGLONG now = GetTickCount64();
            bool changed = false;
            for (size_t i = 0; i < reverts_.size();) {
                if (now >= reverts_[i].at) {
                    LabelOf(reverts_[i].b, reverts_[i].index) = reverts_[i].text;
                    reverts_.erase(reverts_.begin() + i);
                    changed = true;
                } else ++i;
            }
            if (reverts_.empty()) KillTimer(h, kTimerRevert);
            if (changed) { layoutW_ = -1; Layout(); InvalidateRect(h, nullptr, FALSE); }
            return 0;
        }
        break;
    case WM_APP_REBUILD:
        Rebuild();
        return 0;
    case WM_APP_CALL: {
        std::unique_ptr<std::function<void()>> f(reinterpret_cast<std::function<void()>*>(l));
        if (reinterpret_cast<AppWindow*>(w) == this && f && *f) (*f)();   // wParam guards against a recycled HWND
        return 0;
    }
    case WM_SETTINGCHANGE: case WM_DWMCOLORIZATIONCOLORCHANGED: case WM_SYSCOLORCHANGE: case WM_POWERBROADCAST:
        if (m == WM_SETTINGCHANGE) {
            UINT dpi = TestScale() > 0 ? UINT(TestScale() * 96) : GetDpiForWindow(h);
            UINT next = UINT(std::lround(PageScale(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), dpi) * 96));
            if (next != dpi_) {
                dpi_ = next; scale_ = dpi_ / 96.f;
                rt_.Reset(); appIcon_.Reset(); coffee_.Reset(); brush_.Reset();
                layoutW_ = -1; Layout(); InvalidateRect(h, nullptr, FALSE);
            }
        }
        // Windows dark mode, accent colour, transparency effects, high contrast, energy saver: every look input.
        if (ui::IsLookChange(m, w, l)) ReThemeAll();
        break;
    case WM_THEMECHANGED:
        ApplyCaptionColors();
        break;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_NCDESTROY: {
        // Results still queued from workers: free them without running them.
        MSG pm;
        while (PeekMessageW(&pm, h, WM_APP_CALL, WM_APP_CALL, PM_REMOVE)) delete reinterpret_cast<std::function<void()>*>(pm.lParam);
        LRESULT r = DefWindowProcW(h, m, w, l);
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        hwnd_ = nullptr;
        rt_.Reset(); appIcon_.Reset(); coffee_.Reset(); brush_.Reset();
        blocks_.clear();
        g_windows.erase(std::remove(g_windows.begin(), g_windows.end(), this), g_windows.end());
        OnDestroyed();   // may delete this
        return r;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

void AppWindow::PostRebuild() { if (hwnd_) PostMessageW(hwnd_, WM_APP_REBUILD, 0, 0); }

AppWindow::UiPost AppWindow::UiPoster() {
    HWND h = hwnd_;
    AppWindow* self = this;
    return [h, self](std::function<void()> f) {
        auto* p = new std::function<void()>(std::move(f));
        if (!h || !PostMessageW(h, WM_APP_CALL, (WPARAM)self, (LPARAM)p)) delete p;
    };
}

} // namespace glimpse::tray
