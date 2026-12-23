// Pluto - AppWindow: the shared base of the Settings and Guide windows (tray module).
//
// A normal top-level window (standard Windows caption, dark caption in dark mode, caption colour
// matched to the page) with a Windows 11 Settings-style layout drawn with Direct2D:
//   left: navigation pane (Segoe Fluent icons, selected pill with an accent indicator)
//   right: a scrollable page of stacked blocks (title, section headers, paragraphs, setting cards
//          with a toggle / dropdown / slider / button, text cards, extension chips, key tables).
// Subclasses describe the navigation items and build a page's blocks; the base does layout,
// painting, mouse + keyboard handling, smooth scrolling, DPI and theme changes.
// Everything runs on the UI thread of the resident process (no threads).
#pragma once
#include "tray/tray_internal.h"
#include "core/previewer.h"
#include "ui/ui.h"
#include "ui/ui_tree.h"
#include <d2d1.h>
#include <dwrite.h>
#include <functional>
#include <map>
#include <tuple>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::tray {

using Microsoft::WRL::ComPtr;

struct NavItem {
    wchar_t icon = 0;
    std::wstring text;
    bool child = false;   // indented sub-page (Guide > Supported files > Video)
    bool dot = false;     // small accent dot at the right: something waits there (Dependencies: updates found)
};

// One stacked element of a page. Built by AppWindow::Page helpers; laid out and drawn by AppWindow.
struct Block {
    enum Kind { Title, Section, Para, Row, TextCard, Chips, Keys, Hero, Buttons, Gap, Search };
    // Actions: a Row with several text buttons on the right (labels / clicks / btns[i]).
    // Swatches: a row of colour circles on the right (labels = names, colors = 0xRRGGBB, sel = chosen or -1).
    enum Ctl { None, Toggle, Dropdown, Slider, Button, Link, External, Shortcut, Actions, Swatches };
    // Status dot drawn instead of the icon (Row): green / red / caution / grey (checking).
    enum Dot { DotNone, DotOk, DotBad, DotWarn, DotPending };
    // Shortcut rows are made of parts (btns[i] <-> parts[i]): the row itself, each key chip and its x,
    // the "+" add button and text buttons (Reset / Replace / Cancel).
    enum Part { PartRow, PartChip, PartChipX, PartAdd, PartLabel };
    Kind kind = Para;
    Ctl ctl = None;
    std::wstring title, text;            // Title: text = breadcrumb parent. Row/TextCard: title + text(description/body)
    wchar_t icon = 0;
    std::wstring badge;                  // TextCard: number badge drawn instead of the icon ("1")
    bool dim = false, enabled = true, mono = true, accent = false;
    float gap = 0;                       // Gap: height
    std::vector<std::wstring> bullets;   // TextCard: list instead of text; status = filled badge, note = small text after the title
    std::wstring note;                   // Chips: right-aligned dim note ("14 types")
    int dot = DotNone;                   // Row: status dot instead of the icon
    std::wstring status;                 // Row: small tinted pill after the title ("Installed"), in the dot's colour (accent: accent pill)
    float progress = -2.f;               // Row: progress bar under the text: 0..1, -1 = indeterminate, < -1 = none

    // controls
    ui::Toggle toggle;
    ui::Slider slider;
    int vmin = 0, vmax = 100, step = 1, value = 0;
    std::vector<std::wstring> options;   // Dropdown
    int sel = 0;
    std::wstring buttonText;             // Button; External: the address shown before the arrow
    wchar_t buttonIcon = 0;              // Button: small icon beside the text ...
    bool iconRight = false;              // ... after it (opens in the browser)
    bool even = false;                   // Button: as wide as the widest one of its card
    float buttonW = 0;
    std::vector<std::wstring> labels;    // Buttons block: one button per label
    std::vector<std::function<void()>> clicks;
    std::vector<ui::Button> btns;        // widget state: Row dropdown/button/link -> btns[0]; Buttons -> one each
    std::vector<std::wstring> chips;
    std::vector<UINT32> colors;          // Swatches
    std::vector<std::pair<std::vector<std::wstring>, std::wstring>> keys;   // Keys: (keycaps, description)

    std::function<void(bool)> onToggle;
    std::function<void(int)> onSelect;
    std::function<void(int)> onSlide;    // final value (mouse up / key)
    std::function<void(int)> onSlideLive;   // optional: each new value while the thumb is dragged (onSlide still follows on release)
    std::function<std::wstring(int)> valueText;
    std::function<void()> onClick;       // Row Button / Link / External
    // Shortcut rows
    std::vector<std::pair<int, int>> parts;   // (Part, index) for each btns entry
    bool showAdd = false, capturing = false, warn = false;
    std::wstring captureText;            // shown in the capture box while capturing
    std::function<void(int part, int index)> onPart;
    // Search box: text = query, title = placeholder. With an icon it is a plain text field (Field): typing elsewhere on the
    // page does not go to it, and a valid #RRGGBB in it shows its colour.
    std::function<void(const std::wstring&)> onText;

    // ---- layout (content coordinates in DIPs, filled by AppWindow::Layout) ----
    float y = 0, h = 0;
    bool first = true;                   // Row / TextCard: starts a card
    D2D1_RECT_F group{};                 // ... which covers this and the rows after it
    D2D1_RECT_F card{}, ctlRect{};
    ComPtr<IDWriteTextLayout> lTitle, lText, lValue;
    std::vector<ComPtr<IDWriteTextLayout>> lItems;      // chips / key descriptions
    std::vector<std::vector<ComPtr<IDWriteTextLayout>>> lCaps;   // keycaps per key row
    std::vector<D2D1_RECT_F> itemRects;                  // chips / keycaps / key rows (content coords)
    std::vector<std::vector<D2D1_RECT_F>> capRects;
    float capsW = 0;                                     // Keys: width of the keycap column

    bool Focusable() const;
    bool MultiButton() const { return kind == Buttons || (kind == Row && (ctl == Actions || ctl == Swatches)); }
    int FocusCount() const { return MultiButton() ? (Focusable() ? (int)labels.size() : 0) : (Focusable() ? 1 : 0); }
};

class AppWindow {
public:
    virtual ~AppWindow();

    // Creates the window if needed, selects page (or keeps the current one if page < 0) and brings it to front.
    void Open(int page);
    HWND Hwnd() const { return hwnd_; }
    int CurrentPage() const { return page_; }
    int PageCount() const { return (int)nav_.size(); }
    const std::vector<NavItem>& NavItems() const { return nav_; }
    void Select(int page, bool keepScroll = false);
    // Rebuilds the current page from the subclass (values re-read from config), keeping the scroll position.
    void Rebuild() { Select(page_, true); }
    // Blocks changed in place (text, progress): lay out and paint again without rebuilding (keeps a pressed button pressed).
    void Relayout();
    void SetNavDot(int page, bool on);
    void ShowBlock(const std::wstring& title);   // scrolls to the first block with this title (a search result)
    void ReTheme();                       // theme setting changed: colours, caption, re-layout
    static void ReThemeAll();             // every open AppWindow
    // Colours only (a slider being dragged): new theme values and a repaint, no re-layout, no new target. Cheap per step.
    static void RecolorAll();

    // ---- test API (tools/appwin_harness.cpp, --appwindow-test) ----
    bool SavePng(const std::wstring& path);   // PrintWindow(PW_RENDERFULLCONTENT) -> PNG
    float ContentHeight() const { return contentH_; }
    float ViewHeight() const;
    void ScrollTo(float y, bool animate);
    // Simulates a mouse click on the control of the first block whose title matches (button index for Buttons blocks).
    bool TestClick(const std::wstring& title, int index = 0);
    // Drags a slider row (title) to pct: phase 0 = press, 1 = move, 2 = release (live transparency).
    bool TestSlide(const std::wstring& title, int pct, int phase);
    bool TestKey(UINT vk);
    bool TestChar(wchar_t c);
    // Raw key with explicit modifiers (tests can't set the keyboard state): goes to OnCaptureKey first.
    bool TestKeyCombo(UINT vk, bool ctrl, bool shift, bool alt);
    // Clicks a part of a Shortcut row (title = row label).
    bool TestClickPart(const std::wstring& title, int part, int index = 0);
    int FocusIndex() const { return focus_; }
    int FocusIndexOf(const std::wstring& title) const {
        int n = 0;
        for (auto& b : blocks_) { if (b->title == title) return n; n += b->FocusCount(); }
        return -1;
    }
    bool FramesRunning() const { return timerOn_; }
    Block* FindBlock(const std::wstring& title);

    const Theme& GetTheme() const { return theme_; }

protected:
    AppWindow() = default;
    virtual const wchar_t* ClassName() const = 0;
    virtual const wchar_t* WindowTitle() const = 0;
    virtual SIZE DefaultSizeDip() const { return SIZE{1000, 720}; }
    virtual std::vector<NavItem> BuildNav() = 0;
    virtual void BuildPage(int page, class PageBuilder& b) = 0;
    virtual void OnDestroyed() {}        // the window is gone; the subclass usually deletes itself here
    // Every key down/up before normal handling (shortcut capture). Return true to swallow it.
    virtual bool OnCaptureKey(UINT vk, bool ctrl, bool shift, bool alt, bool down) { (void)vk; (void)ctrl; (void)shift; (void)alt; (void)down; return false; }
    virtual void OnPageLeave() {}        // before another page is built (cancel transient state)

    // Helpers for subclasses
    bool CopyToClipboard(const std::wstring& text);
    void PostRebuild();                  // rebuild the current page after the current message (safe inside callbacks)
    void SetButtonLabel(Block* b, int index, const std::wstring& text, UINT revertMs);
    // Call on the UI thread; hand the result to a worker thread. Calling it with f (from any thread) runs f on the
    // UI thread after the current message. Dropped if the window is gone by then, so a worker can post results
    // without knowing whether the window still exists.
    using UiPost = std::function<void(std::function<void()>)>;
    UiPost UiPoster();

private:
    static LRESULT CALLBACK WndProcStatic(HWND, UINT, WPARAM, LPARAM);
    LRESULT WndProc(UINT, WPARAM, LPARAM);
    bool Create();
    void LoadTheme();
    void ApplyCaptionColors();
    bool EnsureTarget();
    void Layout();
    void LayoutBlock(Block& b, float x, float w);
    void Paint();
    bool PaintThroughGdi();              // tests: PLUTO_TEST_GDI_PRESENT (see tray_window.cpp)
    HRESULT PaintTo(ID2D1RenderTarget* target);
    void CreateDeviceResources(ID2D1RenderTarget* t, ComPtr<ID2D1SolidColorBrush>* brush, ComPtr<ID2D1Bitmap>* icon);
    void DrawNav(ui::Painter& p);
    void DrawBlock(ui::Painter& p, Block& b);
    void DrawRowControl(ui::Painter& p, Block& b);
    void DrawCoffee(ui::Painter& p, Block& b);
    static float ButtonWidth(const Block& b, float text);
    void DrawScrollbar(ui::Painter& p);
    void DrawFocus(ui::Painter& p, const D2D1_RECT_F& r, float radius);
    void DrawLayout(IDWriteTextLayout* l, float x, float y, const D2D1_COLOR_F& c);
    ComPtr<IDWriteTextLayout> MakeLayout(const std::wstring& s, float size, DWRITE_FONT_WEIGHT w, float maxW,
                                         bool wrap = true, bool mono = false);
    IDWriteTextFormat* Fmt(float size, DWRITE_FONT_WEIGHT w, bool mono, bool wrap);
    static float LayoutWidth(IDWriteTextLayout* l);
    static float LayoutHeight(IDWriteTextLayout* l);

    // input
    D2D1_POINT_2F ToDip(LPARAM l) const;
    void OnMouse(UINT msg, D2D1_POINT_2F pt);
    void OnWheel(int delta, D2D1_POINT_2F pt);
    void Describe(std::vector<ui::Node>& out);   // for screen readers (ui/ui_tree.h)
    void ActOn(int id, ui::NodeAct act, double number, const std::wstring& text);
    bool OnKey(UINT vk);
    bool OnChar(wchar_t c);
    Block* FocusedBlock();
    void ClickPart(Block& b, int bi);
    void Activate(Block& b, int index, bool fromKeyboard);
    void OpenDropdown(Block& b);
    void SlideBy(Block& b, int dir);
    void MoveFocus(int dir);
    void EnsureFocusVisible();
    int FocusTotal() const;
    bool FocusTarget(int idx, Block** b, int* sub) const;
    void Kick();                          // start the animation timer
    float MaxScroll() const;
    D2D1_RECT_F ScrollTrack() const;
    D2D1_RECT_F ScrollThumb() const;
    D2D1_RECT_F NavItemRect(int i) const;
    float NavContentH() const;
    float ContentLeft() const;
    float ContentWidth() const;

    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    float scale_ = 1.f;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dw_;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ID2D1RenderTarget* screenTgt_ = nullptr;   // PaintThroughGdi: an on-screen target that is not rt_
    ID2D1RenderTarget* tgt_ = nullptr;   // target of the paint in progress (rt_, or an offscreen bitmap for SavePng)
    ComPtr<ID2D1Bitmap> appIcon_, coffee_;   // coffee_: made when the About page first draws it
    ComPtr<ID2D1SolidColorBrush> brush_;
    std::map<std::tuple<int, int, bool, bool>, ComPtr<IDWriteTextFormat>> fmts_;
    Theme theme_{};
    bool softwareRender_ = false;

    std::vector<NavItem> nav_;
    std::vector<std::unique_ptr<Block>> blocks_;
    std::vector<ui::Anim> navHover_;
    int page_ = 0, navHot_ = -1, navPressed_ = -1;
    float navScroll_ = 0;
    LONG NavBottomPx() const { RECT rc{}; GetClientRect(hwnd_, &rc); return rc.bottom; }
    ui::Anim navSel_;                    // indicator position (animated between items)
    ui::Anim pageAnim_;                  // page change: 0 -> 1 (fade + rise), DESIGN.md "Motion"

    float scroll_ = 0, scrollTarget_ = 0, contentH_ = 0, layoutW_ = -1;
    double lastAnimTick_ = 0;   // frame-rate independent scroll easing (ui::SmoothStep)
    bool scrollHot_ = false, scrollDrag_ = false;
    float scrollDragOff_ = 0;
    ui::Anim scrollHover_;

    // keyboard focus: -1 = navigation pane, 0.. = focusable controls in page order
    int focus_ = -1;
    bool focusVisible_ = false;          // only after keyboard navigation (like Windows)
    bool tracking_ = false, animating_ = false, timerOn_ = false, swallowChar_ = false;

    struct Revert { Block* b; int index; std::wstring text; ULONGLONG at; };
    std::vector<Revert> reverts_;

    friend class PageBuilder;
};

// Builds one page's blocks. All helpers return the block so callers can tweak it (enabled, dim...).
class PageBuilder {
public:
    explicit PageBuilder(std::vector<std::unique_ptr<Block>>& out) : out_(out) {}
    Block& Title(const std::wstring& title, const std::wstring& parent = {});
    Block& Section(const std::wstring& title);
    Block& Para(const std::wstring& text, bool dim = false);
    Block& Toggle(wchar_t icon, const std::wstring& title, const std::wstring& desc, bool on, std::function<void(bool)> f);
    Block& Dropdown(wchar_t icon, const std::wstring& title, const std::wstring& desc, std::vector<std::wstring> options,
                    int sel, std::function<void(int)> f);
    Block& Slider(wchar_t icon, const std::wstring& title, const std::wstring& desc, int vmin, int vmax, int step, int value,
                  std::function<std::wstring(int)> valueText, std::function<void(int)> f);
    Block& Button(wchar_t icon, const std::wstring& title, const std::wstring& desc, const std::wstring& button,
                  std::function<void()> f, bool accent = false);
    Block& Link(wchar_t icon, const std::wstring& title, const std::wstring& desc, std::function<void()> f, bool external = false);
    Block& Info(wchar_t icon, const std::wstring& title, const std::wstring& desc);   // card row without a control
    Block& TextCard(wchar_t icon, const std::wstring& title, const std::wstring& body);
    Block& Step(int number, const std::wstring& title, const std::wstring& body);
    Block& Chips(const std::wstring& title, std::vector<std::wstring> items, bool mono = true, const std::wstring& note = {});
    Block& Keys(std::vector<std::pair<std::vector<std::wstring>, std::wstring>> rows);
    // coffee: the "Buy me a coffee" button at the right.
    Block& Hero(const std::wstring& title, const std::wstring& subtitle, const std::wstring& text, std::function<void()> coffee = {});
    void EvenButtons();   // the buttons of each card so far get the same width
    Block& Buttons(std::vector<std::pair<std::wstring, std::function<void()>>> buttons);
    Block& Gap(float h);
    // Shortcut row: label, key chips (display text of each combo), optional text buttons on the right.
    Block& Shortcut(const std::wstring& label, const std::wstring& desc, std::vector<std::wstring> chips,
                    std::vector<std::wstring> buttons, bool showAdd, std::function<void(int part, int index)> f);
    Block& Search(const std::wstring& placeholder, const std::wstring& text, std::function<void(const std::wstring&)> f);
    Block& Field(const std::wstring& placeholder, const std::wstring& text, std::function<void(const std::wstring&)> f);
    // Colour choice row: title + description on the left, one circle per colour on the right (Settings > Accent colour).
    Block& Swatches(wchar_t icon, const std::wstring& title, const std::wstring& desc, std::vector<std::wstring> names,
                    std::vector<UINT32> colors, int sel, std::function<void(int)> f);
    // Status row: dot + title + status pill + (multi-line) description + action buttons on the right.
    Block& Status(int dot, const std::wstring& title, const std::wstring& status, const std::wstring& desc,
                  std::vector<std::pair<std::wstring, std::function<void()>>> actions = {});
private:
    Block& Add(Block::Kind k);
    std::vector<std::unique_ptr<Block>>& out_;
};

namespace detail {
// Windows 11 palette for the configured theme (same colours as the preview window).
Theme LoadAppTheme(IDWriteFactory* dw, bool backdrop = false);   // backdrop: see-through page (Settings, Guide)
// Tray menu owner (set by tray::Init, or by a test harness): receives WM_GLIMPSE_TRAYCMD.
HWND OwnerWindow();
void SetOwnerWindowForTest(HWND owner);
// CfgSet* done: tell main to reload (kCmdSettingsChanged) and the tray to re-sync icon + autostart.
void NotifySettingsChanged();
void OpenSettingsFile();                 // the ini in Notepad (Settings > About > advanced)
// Test mode: confirmations auto-accept and "open folder/file" actions are only logged.
void SetAppWindowTestMode(bool on);
bool AppWindowTestMode();
void TestLog(const std::wstring& s);     // test mode: action log (harness prints it)
std::wstring TakeTestLog();
AppWindow* SettingsWindow();             // nullptr if not open
// Settings pages (OpenSettingsPage) - keep in sync with tray_settings.cpp.
enum SettingsPage { kSetGeneral, kSetPreview, kSetShortcuts, kSetVideo, kSetPerf, kSetStorage, kSetTypes, kSetDeps, kSetLogs, kSetNew,
                    kSetAbout, kSetHardware=kSetPerf };   // old Your PC links open Performance
void OpenSettingsPage(int page);
bool SnapTrayMenu(const std::wstring& png, bool dark);   // tests (tray_icon.cpp)
HMENU TrayMenuForTest();                                  // a fresh copy of the menu; the caller destroys it
void ShowTrayMenuForTest(int x, int y);                   // the live menu; returns once it has closed and run its command
// Welcome tour (tray_onboarding.cpp). Test API for tools/appwin_harness.cpp: the window, its step (0..3, -1 = closed),
// a key as if pressed, a click on a control / button by its label, an offscreen PNG of the client area, jump to a step.
HWND WelcomeTourWindow();
int WelcomeTourStep();
bool WelcomeTourKey(UINT vk, bool shift = false, bool ctrl = false);
void WelcomeTourMouse(UINT msg, float x, float y);   // DIPs
std::wstring WelcomeTourState();        // "step=0 demo=0 sel=1 open=1 ..."
bool WelcomeTourMoving();                // frames are being asked for
bool WelcomeTourClick(const std::wstring& label);
bool WelcomeTourSavePng(const std::wstring& png);
void WelcomeTourGoTo(int step);
// tray_icon.cpp: the tour closed. After the first-start tour the one-time "runs in the background" notice follows.
void OnWelcomeTourClosed(bool startup);
AppWindow* GuideWindow();
void OpenGuidePage(int page);
// Shared helpers
void OpenFolder(const std::wstring& path);
void OpenUrl(const std::wstring& url);   // in the browser

// Balloon from the tray icon; a click on it opens Settings at settingsPage (tray_icon.cpp). Test mode: only logged.
constexpr int kNoticeOnly = -2;   // a click on the notice just closes it
void ShowTrayNotice(const std::wstring& title, const std::wstring& text, int settingsPage);

// File categories (Settings > File types and the Guide), implemented in tray_guide.cpp.
struct FileCategory {
    std::wstring name;      // PreviewerDesc::category ("Text & code"); CategoryKey(name) is its config switch
    wchar_t icon;
    std::wstring summary;   // one line: "MP4, MOV, MKV, ProRes, ..."
};
std::vector<FileCategory> FileCategories();
// Exact extensions of a category: the live registry metadata when present, else the built-in table.
std::vector<std::wstring> CategoryExtensions(const std::wstring& name);
int GuidePageOf(const std::wstring& category);   // Guide page index for a category (-1 if none)
int GuideSupportedFilesPage();
} // namespace detail

} // namespace glimpse::tray
