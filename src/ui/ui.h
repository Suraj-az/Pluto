// Pluto UI kit - small immediate-mode helpers for a Windows 11 (Fluent 2) look with Direct2D. Owned by core.
// The visual standard is DESIGN.md in the repo root: tokens (Theme roles, ui::Tok), components, strict rules.
//
// Usage pattern (inside Render / an overlay's onRender):
//   ui::Painter p(dc, host.GetTheme(), host.DWrite());
//   p.Panel(rc);                                   // floating pill / flyout surface
//   playBtn.rect = ...; p.IconButton(playBtn, ui::Icon::Play);
//   seek.rect = ...;     p.Slider(seek);
// and in mouse handling: btn.Hit(pt), seek.Track(msg, pt) etc. Widgets keep only a little state
// (hover / pressed / dragging) and an animated hover fade, so previewers own their widget structs.
// Speed over looks: nothing here allocates per frame beyond a brush, nothing owns a timer, no effects.
#pragma once
#include "core/previewer.h"
#include <d2d1.h>
#include <wrl/client.h>
#include <string>
#include <vector>

namespace glimpse::ui {

using Microsoft::WRL::ComPtr;

// Segoe Fluent Icons / MDL2 code points used across Pluto. Use 16 (Tok::Icon) in buttons and rows, 20 (Tok::IconLg) for hero spots.
namespace Icon {
constexpr wchar_t Play = 0xE768, Pause = 0xE769, Back10 = 0xED3C, Fwd10 = 0xED3D, Prev = 0xE892, Next = 0xE893,
    Volume = 0xE767, Volume0 = 0xE992, Volume1 = 0xE993, Volume2 = 0xE994, Mute = 0xE74F, FullScreen = 0xE740,
    BackToWindow = 0xE73F, Close = 0xE8BB, More = 0xE712, Settings = 0xE713, ZoomIn = 0xE8A3, ZoomOut = 0xE71F,
    FitPage = 0xE9A6, Rotate = 0xE7AD, RotateLeft = 0xE80C, Copy = 0xE8C8, Search = 0xE721, Up = 0xE70E,
    Down = 0xE70D, Left = 0xE76B, Right = 0xE76C, ChevronDown = 0xE70D, Folder = 0xE8B7, Document = 0xE8A5,
    Repeat = 0xE8EE, RepeatOff = 0xF5E7, Subtitles = 0xED1E, Audio = 0xE8D6, Speed = 0xEC4A, Open = 0xE8A7,
    Music = 0xEC4F, Info = 0xE946, Check = 0xE73E, CaseSensitive = 0xE8D2, Picture = 0xE8B9, Font = 0xE8D2,
    // editors, sequences, 3D
    Edit = 0xE70F, Video = 0xE714, Save = 0xE74E, SaveAs = 0xE792, Undo = 0xE7A7, Redo = 0xE7A6, Crop = 0xE7A8,
    Pen = 0xEE56, Highlight = 0xE7E6, Cut = 0xE8C6, Delete = 0xE74D, Add = 0xE710, Remove = 0xE738,
    FlipH = 0xE7F7, Shape = 0xF158, Cube = 0xF158, Grid = 0xE80A, Export = 0xEDE1, Frame = 0xE91B, Text = 0xE8C1,
    // status (InfoBar)
    StatusInfo = 0xE946, StatusSuccess = 0xE930, StatusCaution = 0xE7BA, StatusCritical = 0xE783;
// Not in Segoe Fluent Icons (its 0xE782 is a plain tall rectangle): Painter::Glyph draws the four-pane Windows mark itself,
// pixel-snapped, with the ink of a 16 / 20 glyph.
constexpr wchar_t WindowsLogo = 0x0001;
}

// Eased value: Set(target) starts a short ease-out (never longer than Tok::DurMax = 167 ms); Value() reads it.
// With Windows' "Animation effects" switched off the value jumps. Nothing here owns a timer: callers repaint
// while Running() (their existing overlay / window animation tick) and stop when it returns false.
class Anim {
public:
    void Set(float target, float ms = 150.f);
    void Jump(float v) { from_ = to_ = v; dur_ = 0; }
    float Value() const;
    bool Running() const;
    float Target() const { return to_; }
private:
    float from_ = 0, to_ = 0, dur_ = 0;
    double t0_ = 0;
};

// File-type colour of folder icons in lists (content, not chrome).
inline D2D1_COLOR_F FolderColor() { return D2D1::ColorF(0xE8B84A); }

struct Button {
    D2D1_RECT_F rect{};
    bool hover = false, pressed = false, enabled = true, toggled = false;
    bool focused = false;        // keyboard focus: the Painter draws the 2 px focus ring
    Anim hoverAnim;
    bool Hit(D2D1_POINT_2F p) const { return enabled && p.x >= rect.left && p.x < rect.right && p.y >= rect.top && p.y < rect.bottom; }
    // Feed mouse messages; returns true when a click completes (button-up inside after a press inside).
    bool Track(UINT msg, D2D1_POINT_2F p);
};

struct Slider {
    D2D1_RECT_F rect{};          // whole hit area; the track is drawn vertically centred in it
    float value = 0;             // 0..1
    float buffered = -1;         // 0..1, optional "loaded" segment (-1 = none)
    bool hover = false, dragging = false, focused = false;
    bool enabled = true;         // false: drawn in the disabled colours, ignores the mouse
    float hoverX = -1;           // cursor x while hovering (for a time tooltip), -1 = none
    Anim hoverAnim;
    // Feed mouse messages. Returns true when the value changed by user input (while dragging too).
    bool Track(UINT msg, D2D1_POINT_2F p);
    float ValueAt(float x) const;
};

struct Toggle {
    D2D1_RECT_F rect{};          // the 40x20 switch
    bool on = false, hover = false, pressed = false, focused = false, enabled = true;
    Anim knob;
    bool Track(UINT msg, D2D1_POINT_2F p);   // true when flipped
    void Flip();                             // keyboard: the other state, gliding from where the knob is now
    // The page was rebuilt around this switch: go on from where the old one was instead of jumping to the new state.
    void Continue(const Toggle& before);
};

// 20x20 check box. Make rect cover box + label for a bigger hit area; the box sits at its left edge, vertically centred.
struct Checkbox {
    D2D1_RECT_F rect{};
    bool checked = false, hover = false, pressed = false, focused = false, enabled = true;
    bool Track(UINT msg, D2D1_POINT_2F p);   // true when flipped
};

// Navigation pane entry (Settings, Guide, any side list): rounded hover / selected fill and, when selected,
// the 3 px accent pill at the left edge like Windows Settings.
struct NavButton {
    D2D1_RECT_F rect{};
    bool hover = false, pressed = false, selected = false, focused = false;
    bool pill = true;            // draw the accent pill when selected (false while a caller animates its own)
    Anim hoverAnim;
    bool Track(UINT msg, D2D1_POINT_2F p);   // true when a click completes
};

// Thin scroll bar: a 2 px line that grows to 6 px (with a faint lane) while hovered or dragged.
// rect = the lane (full height of the scrolled view, ~12 DIP wide); total / page / pos share any unit.
struct ScrollBar {
    D2D1_RECT_F rect{};
    float total = 0, page = 0, pos = 0;      // content length, visible length, offset (0..total-page)
    bool hover = false, dragging = false;
    Anim grow;
    bool Visible() const { return total > page + 0.5f && page > 0; }
    D2D1_RECT_F Thumb() const;
    // Returns true when pos changed by dragging or clicking the lane.
    bool Track(UINT msg, D2D1_POINT_2F p);
private:
    float grab_ = 0;
};

enum class BtnKind { Secondary, Primary, Subtle, Danger };   // neutral + border / accent (one per view) / text-only / removes something
enum class BadgeKind { Neutral, Accent, Success, Caution, Critical, Solid };   // Solid = filled accent ("Latest")
enum class Severity { Info, Success, Caution, Critical };

// Draws widgets with the theme. Cheap to construct per frame (caches brushes on the dc's device).
// A Theme without `full` (an older hand-filled one) is completed on a private copy, so every role is always valid.
class Painter {
    Theme own_{};   // completed copy, only used when the caller's Theme was not full (declared first: `theme` may refer to it)
public:
    Painter(ID2D1RenderTarget* rt, const Theme& th, IDWriteFactory* dw);

    // Floating rounded surface (flyout / menu / pill): solid flyout fill, 1 px flyoutStroke, a very light shadow.
    // opacity < 1 lets media show through a little (pills over video).
    void Panel(const D2D1_RECT_F& r, float radius = 8.f, float opacity = 1.f);
    void Card(const D2D1_RECT_F& r, float radius = 8.f);            // flat card on the page: card fill + cardStroke
    void Divider(float x0, float x1, float y);                     // 1 px horizontal separator
    void FocusRing(const D2D1_RECT_F& r, float radius = 4.f);       // 2 px ring just outside r (+ 1 px inner line)
    void IconButton(Button& b, wchar_t glyph, float glyphSize = 16.f, const D2D1_COLOR_F* tint = nullptr);
    void TextButton(Button& b, const std::wstring& text, BtnKind kind, wchar_t icon = 0);   // icon: before the text
    float TextButtonWidth(const std::wstring& text, wchar_t icon = 0);                       // natural width
    void TextButton(Button& b, const std::wstring& text, bool accent = false) { TextButton(b, text, accent ? BtnKind::Primary : BtnKind::Secondary); }
    void Link(Button& b, const std::wstring& text, float size = 14.f);   // accent text, underlined on hover
    void Slider(ui::Slider& s, float trackHeight = 4.f);
    void Toggle(ui::Toggle& t);
    void Checkbox(ui::Checkbox& c);
    void NavItem(ui::NavButton& n, wchar_t glyph, const std::wstring& text, bool child = false);
    // Frames: draw the text yourself inside rect (inset Tok::S3 on the left).
    void TextField(const D2D1_RECT_F& r, bool hover, bool focused, bool enabled = true);   // control fill + stroke, accent bottom line while focused
    void ComboBox(Button& b, const std::wstring& text, bool open = false);                  // field look + chevron
    // value 0..1 determinate; negative = indeterminate, `phase` 0..1 driven by the caller only while it is visible.
    void ProgressBar(const D2D1_RECT_F& r, float value, float phase = 0);
    void ScrollBar(ui::ScrollBar& s);
    // Tinted bar with a status glyph, title (semibold) and message. Height is the caller's (>= 48).
    void InfoBar(const D2D1_RECT_F& r, Severity sev, const std::wstring& title, const std::wstring& message);
    // Small pill with a word in it (status, count). Returns its width; leftCentre = middle of its left edge.
    float Badge(D2D1_POINT_2F leftCentre, const std::wstring& text, BadgeKind kind = BadgeKind::Neutral);
    float BadgeWidth(const std::wstring& text);
    void KeyCap(const D2D1_RECT_F& r, const std::wstring& text, bool hover = false, bool pressed = false);   // a key of a shortcut
    // Background of a list row: hover fill, or fill + accent pill at the left when selected (same as NavItem).
    void ListRow(const D2D1_RECT_F& r, bool hover, bool selected = false, bool pressed = false);
    // Thumb of a scroll bar the caller keeps itself: `lane` = thumb extent along the bar, its outer edge = the window edge.
    void ScrollThumb(const D2D1_RECT_F& lane, bool hot, bool horizontal = false);
    void StatusDot(D2D1_POINT_2F c, Severity sev, float radius = 4.f);
    D2D1_COLOR_F SeverityColor(Severity sev) const;
    // Text helpers (single line unless wrap). align: 0 left, 1 centre, 2 right. Returns width used.
    // Sizes >= 20 use the Display optical size of Segoe UI Variable.
    float Text(const std::wstring& s, const D2D1_RECT_F& r, float size, const D2D1_COLOR_F& c, int align = 0,
               DWRITE_FONT_WEIGHT w = DWRITE_FONT_WEIGHT_NORMAL, bool wrap = false, bool mono = false);
    float MeasureText(const std::wstring& s, float size, DWRITE_FONT_WEIGHT w = DWRITE_FONT_WEIGHT_NORMAL, bool mono = false);
    void Glyph(wchar_t g, const D2D1_RECT_F& r, float size, const D2D1_COLOR_F& c);
    void Tooltip(const std::wstring& s, D2D1_POINT_2F anchorBottomCentre);   // small flyout bubble above a point
    void FillRound(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c);
    void StrokeRound(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c, float w = 1.f);

    ID2D1SolidColorBrush* Brush(const D2D1_COLOR_F& c);
    const Theme& theme;

private:
    IDWriteTextFormat* Format(float size, DWRITE_FONT_WEIGHT w, bool mono, int align, bool wrap);
    ID2D1RenderTarget* rt_;
    IDWriteFactory* dw_;
    ComPtr<ID2D1SolidColorBrush> brush_;
};

// The one scroll thumb (2 px line, 6 px while the mouse is at the bar). lane: the thumb's extent along the bar; its right (bottom)
// edge is the edge of the view.
void DrawScrollThumb(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, const Theme& th, const D2D1_RECT_F& lane, bool hot, bool horizontal = false);
D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a);
inline D2D1_COLOR_F OnFindCurrent(const Theme& th) { return th.highContrast ? th.textOnAccent : D2D1::ColorF(0x1A1A1A); }   // text on Theme::findCurrent
D2D1_COLOR_F Mix(D2D1_COLOR_F a, D2D1_COLOR_F b, float t);

// ---- Look (DESIGN.md "Accent", "Materials", "Motion"): accent colour, window material, animations.
// The values come from pluto.ini through a source core/look.cpp installs (keys style= mica|solid - "Transparency effects" on / off,
// accent.windows=1, accent=#RRGGBB, animations=auto|on|off); without one (PlutoSetup) the defaults apply: Automatic, Windows
// accent, follow Windows. PLUTO_LOOK_STYLE=solid|mica overrides the material (tests, any process). Before 2.3 there was a
// "glass" style (Acrylic on whole windows) and a transparency slider: Glass reads as Automatic, the slider is gone.
enum class Style { Solid = 0, Auto = 1 };
struct LookPrefs {
    Style style = Style::Auto;
    bool accentWindows = true;     // follow the Windows accent colour
    UINT32 accent = 0x1B5FDB;      // 0xRRGGBB, used when accentWindows is off (Pluto blue)
    int animations = 0;            // 0 follow Windows, 1 on, 2 off
};
LookPrefs Look();
void SetLookSource(LookPrefs (*read)());
// The 8 accent swatches of Settings (base colour = light-theme shade; dark = the dark-theme shade). The first is Pluto blue.
struct AccentSwatch { const wchar_t* name; UINT32 light, dark; };
const std::vector<AccentSwatch>& AccentSwatches();
bool ParseHexColor(const std::wstring& s, UINT32* rgb);   // "#3A86FF" / "3a86ff" -> 0x3A86FF
std::wstring HexColor(UINT32 rgb);                         // 0x3A86FF -> "#3A86FF"
// The accent of a theme: the Windows palette (light shade in dark mode, dark shade in light mode, as WinUI) or the chosen
// colour, adjusted until text on it (textOnAccent: black in dark mode, white in light mode) stays readable.
D2D1_COLOR_F AccentFor(bool dark);
// ---- Materials (DESIGN.md "Materials"): ONE policy decides the OS material of every window by what the window is for.
// The DWM route (DWMWA_SYSTEMBACKDROP_TYPE, Windows 11 build 22621+): genuine Mica / Desktop Acrylic drawn by Windows, never
// imitated with opacity, blur or wallpaper tricks. Pluto has no document tabs, so Mica Alt (DWMSBT_TABBEDWINDOW) is unused.
//   Main       long-lived windows (Settings, Guide, editors, welcome tour, setup, the preview's title bar)  -> Mica
//   Tool       small long-lived tool windows (job progress, the setup's changelog)                           -> Mica
//   Dialog     modal dialogs (ui::ShowDialog)                                                                -> solid
//   Transient  light-dismiss surfaces (menus, drop-downs, flyouts)                                           -> Desktop Acrylic
// Solid (with the same tokens, spacing and hierarchy) whenever the material can't or shouldn't be used: style=solid, before
// Windows 11 22H2, Windows' Transparency effects off, high contrast; Acrylic also in energy / battery saver (Windows' own rule).
enum class WindowRole { Main, Tool, Dialog, Transient };
constexpr int kMica = 2, kAcrylic = 3, kMicaAlt = 4;   // DWM_SYSTEMBACKDROP_TYPE values; 0 = solid
int BackdropFor(WindowRole role);        // the material to use right now (0 = solid)
int BackdropKind();                      // = BackdropFor(WindowRole::Main)
bool BackdropSupported();                // Windows 11 22H2 or later (DWMWA_SYSTEMBACKDROP_TYPE)
// Why windows are solid right now ("" when transparency is on and works): for Settings and diagnostics.
std::wstring MaterialReason();

// Every window of the app builds its Theme here (light / dark Fluent values, fonts, accent, high contrast).
// With a role whose material is on (BackdropFor), page becomes transparent so the material shows and layers are WinUI's
// LayerFill veil over it; otherwise the same solid tokens. backdrop = true is WindowRole::Main. Content themes (pictures,
// pages, timelines, player pills) pass false and stay opaque.
Theme MakeTheme(bool dark, IDWriteFactory* dw, bool backdrop = false);
Theme MakeTheme(bool dark, IDWriteFactory* dw, WindowRole role);
// Derives the Fluent roles from dark + accent for a Theme that only has the classic members (setup, tests).
void CompleteTheme(Theme& t);
// DWM side of a theme for a top-level window: dark caption, round corners, the backdrop type and the frame extended into the
// client area (whole window, or only the top glassTopPx pixels: the preview's title bar), caption colour = page colour when solid
// (caption=false leaves the caption colours alone). The window must then clear its page with Theme::page through a target with
// premultiplied alpha. Returns true when the backdrop is on. Cheap; call it again after every theme change.
bool ApplyWindowLook(HWND hwnd, const Theme& t, int glassTopPx = -1, bool caption = true);
// Windows' "Show accent colour on title bars and window borders" (DWM ColorPrevalence) is on; rgb = the colour Windows gives an
// active title bar (0xRRGGBB). Windows with their own taller title bar fill all of it with that colour while active.
bool AccentTitleBars(UINT32* rgb = nullptr);
// The DWM side of a transient popup (menu, flyout): dark mode, small round corners, Desktop Acrylic, frame extended over the
// whole window. The popup copies premultiplied pixels in (PresentPopup) and is layered only for its intro (PlacePopup); Windows
// draws the material, the border and the shadow. false = no Acrylic now: use the solid layered path.
bool ApplyTransientLook(HWND hwnd, bool dark);
// Copies a premultiplied 32-bit DIB onto a popup set up by ApplyTransientLook (alpha kept, so the Acrylic shows through).
// The window must be visible: Windows drops what is drawn into a hidden one, and the bare material would flash first.
void PresentPopup(HWND hwnd, HDC dib, int w, int h);
// One frame of a popup's intro (DESIGN.md "Motion"): the finished popup, material and all, fades in and slides the last 8 DIPs to
// (x, y). shown 0..1; dir +1 opens downwards, -1 upwards. The popup is WS_EX_LAYERED. Nothing is drawn again for it.
void PlacePopup(HWND hwnd, int x, int y, int dir, float scale, float shown);
// True for the messages after which a window should rebuild its theme: WM_SETTINGCHANGE "ImmersiveColorSet" (dark mode, accent,
// transparency), WM_DWMCOLORIZATIONCOLORCHANGED, WM_SYSCOLORCHANGE (high contrast), WM_POWERBROADCAST (battery saver) and
// LookChangedMessage() (Settings changed the look; other Pluto processes reload pluto.ini first).
bool IsLookChange(UINT msg, WPARAM w, LPARAM l);
UINT LookChangedMessage();
void BroadcastLookChanged();   // posts LookChangedMessage to the Pluto windows of other processes (Quick Edit)
// ---- Logo (DESIGN.md "Logo"): the Pluto mark (make-icon.ps1's geometry: rounded tile with a diagonal gradient, two
// white windows) in the accent colour, so it follows Windows' accent or the chosen colour. The exe's file icon stays Pluto blue
// (Explorer reads the resource); everything drawn at runtime (tray, window icons, About card, tour, setup) uses these.
struct LogoColors {
    UINT32 top = 0x4FB3FF, bottom = 0x1E5EFF;   // 0xRRGGBB: the gradient's top-left (lighter) and bottom-right (the accent)
    bool operator==(const LogoColors& o) const { return top == o.top && bottom == o.bottom; }
};
LogoColors LogoColorsNow();               // from Look(): Windows' accent palette (light2 -> accent), a swatch or the custom colour
LogoColors LogoColorsFrom(UINT32 base);   // derived from one accent colour (Pluto blue #1B5FDB gives #4FB3FF -> #1E5EFF exactly)
// px x px BGRA pixels (top-down), premultiplied or straight alpha. Sizes <= 24 snap the mark to whole pixels like the .ico.
void RenderLogo(int px, const LogoColors& c, UINT32* bgra, bool premultiplied);
// Icons of the current colours, cached per (colours, size) - never destroy them. Cheap after the first call.
HICON LogoIcon(int px);
HICON LogoIconFor(const LogoColors& c, int px);
// WM_SETICON small + big of a top-level window (sizes for its DPI); nothing happens when they are already set.
// ApplyWindowLook calls it, so every window that follows the look gets the accent logo for free.
void SetWindowLogo(HWND hwnd);
// The logo as a bitmap for rt (px pixels square, current colours). Draw it at px / dpi-scale DIPs.
ComPtr<ID2D1Bitmap> LogoBitmap(ID2D1RenderTarget* rt, int px);

// Animations: the "animations" setting (default: Windows' "Animation effects", SPI_GETCLIENTAREAANIMATION, re-read every 2 s).
// The single switch for every transition; off = everything jumps.
bool AnimationsEnabled();
// Frame timer: like SetTimer(hwnd, id, ...), but WM_TIMER(id) arrives once per display refresh, in step with the screen
// (the compositor clock / vertical blank), instead of on the 15.6 ms system tick - which delivered frames 16 or 31 ms apart and
// made every transition judder. One shared clock thread, alive only while some window wants frames; a window never gets a
// new frame before it took the last one (a slow window can't flood its queue). Use it for animation ticks only.
void SetFrameTimer(HWND hwnd, UINT_PTR id);
void KillFrameTimer(HWND hwnd, UINT_PTR id);
// Frame-rate independent smoothing: the fraction to move towards a target after dtMs when `perTick` was the fraction per
// 15.6 ms tick (scrolling that used to speed up or slow down with the tick rate).
float SmoothStep(float perTick, double dtMs);
// Ease-out cubic of t (0..1), for hand-driven transitions (menus, dialogs, page changes).
inline float EaseOut(float t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return 1 - (1 - t) * (1 - t) * (1 - t); }

// ---- design tokens (DIPs). Every pill, bar, flyout and page uses these; never hand-pick spacing.
namespace Tok {
constexpr float S1 = 4, S2 = 8, S3 = 12, S4 = 16, S5 = 24;   // spacing scale
constexpr float Ctl = 32;          // standard control height: buttons, text fields, combo boxes
constexpr float CtlSm = 24;        // compact control (chips, buttons in dense lists)
constexpr float Btn = Ctl;         // icon / text button height (icon buttons are square)
constexpr float BtnGap = 4;        // between buttons of one group
constexpr float GroupGap = 12;     // between groups (a 1 px separator line sits in the middle)
constexpr float PillPad = 8;       // inside a pill / bar, all sides
constexpr float PillH = Btn + 2 * PillPad;   // 48: one-row pill
constexpr float Primary = 40;      // the primary round button (play)
constexpr float PrimaryClear = 12; // free space on both sides of the primary button
constexpr float RadiusSm = 4, Radius = 8;   // 4: controls; 8: cards, flyouts, overlays, pills
constexpr float Icon = 16, IconLg = 20;
// Type scale (Windows): caption 12, body 14, body strong 14 semibold, subtitle 20 semibold, title 28 semibold.
// There are no other sizes; TextSm / Text / TextTitle are older names for caption and body.
constexpr float Caption = 12, Body = 14, Subtitle = 20, Title = 28;
constexpr float TextSm = Caption, Text = Body, TextTitle = Body;
constexpr float BadgeH = 20;       // badges, counters
constexpr float RowH = 32;         // flyout / list row
constexpr float SepW = 1;
constexpr float Focus = 2;         // keyboard focus ring thickness
constexpr float DurToggle = 150;   // a switch: long enough to see, never waited for
constexpr float DurMenu = 100;     // menus, drop-downs, flyouts opening
constexpr float Dur = 150, DurFast = 83, DurMax = 167;   // transition lengths in ms
constexpr float NavW = 248, NavH = 36;                   // navigation pane width / entry height (Settings style)
constexpr float ToggleW = 40, ToggleH = 20, CheckBox = 20;
}

// Lays out one row of fixed-size slots in three groups - left, center, right - with Tok spacing:
// BtnGap between slots, GroupGap (+ a separator line) where Sep() is called, the center group centered in the
// row (pushed aside if it would overlap a side group). Items are vertically centered.
//   ui::Row r(inner);                       // inner = pill rect minus Tok::PillPad
//   int play = r.Center(Tok::Primary, Tok::Primary, true);   // primary: PrimaryClear on both sides
//   int vol = r.Left(Tok::Btn); r.Left(80); r.SepRight(); ...
//   r.Layout();  btn.rect = r.Rect(play);  for (auto& s : r.Separators()) p.FillRound(s, 0, th.divider);
class Row {
public:
    explicit Row(const D2D1_RECT_F& area) : area_(area) {}
    int Left(float w, float h = Tok::Btn) { return Add(0, w, h, false); }
    int Center(float w, float h = Tok::Btn, bool primary = false) { return Add(1, w, h, primary); }
    int Right(float w, float h = Tok::Btn) { return Add(2, w, h, false); }
    void SepLeft() { Sep(0); }
    void SepCenter() { Sep(1); }
    void SepRight() { Sep(2); }
    void Layout();
    D2D1_RECT_F Rect(int slot) const { return slot >= 0 && slot < (int)items_.size() ? items_[slot].rc : D2D1_RECT_F{}; }
    const std::vector<D2D1_RECT_F>& Separators() const { return seps_; }
    float MinWidth() const;   // narrowest row that fits every slot (for Place())
private:
    struct It { int group; float w, h; bool primary, sep; D2D1_RECT_F rc; };
    int Add(int g, float w, float h, bool primary) { items_.push_back({g, w, h, primary, false, {}}); return (int)items_.size() - 1; }
    void Sep(int g) { items_.push_back({g, Tok::GroupGap, 0, false, true, {}}); }
    float GroupWidth(int g) const;
    D2D1_RECT_F area_;
    std::vector<It> items_;
    std::vector<D2D1_RECT_F> seps_;
};
inline bool InRect(const D2D1_RECT_F& r, D2D1_POINT_2F p) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; }

} // namespace glimpse::ui
