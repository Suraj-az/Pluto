// Pluto - the contract between the host window and every previewer.
// Owned by core. Module authors: do NOT edit; ask for changes instead.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse {

struct Theme {
    D2D1_COLOR_F bg;        // window / content background
    D2D1_COLOR_F panel;     // title bar, cards
    D2D1_COLOR_F panelHi;   // hovered button, selection
    D2D1_COLOR_F text;      // primary text
    D2D1_COLOR_F textDim;   // secondary text
    D2D1_COLOR_F accent;    // accent (links, progress, highlights)
    D2D1_COLOR_F border;    // thin separators
    bool dark;
    const wchar_t* uiFont;   // "Segoe UI Variable Text" or fallback
    const wchar_t* monoFont; // "Cascadia Mono" / "Consolas"
    const wchar_t* iconFont; // "Segoe Fluent Icons" / "Segoe MDL2 Assets"

    // ---- Fluent 2 roles (DESIGN.md). Filled by ui::MakeTheme / ui::CompleteTheme; the members above stay as they
    // were so older code keeps compiling. Translucent values are meant to be drawn over bg / layer / card.
    bool full;               // false = only the members above are set; ui::Painter derives the rest on construction
    bool highContrast;       // system high-contrast theme active: system colours, no translucency tricks
    const wchar_t* displayFont;   // "Segoe UI Variable Display" (20 px and up) or uiFont
    D2D1_COLOR_F layer;      // title bars, nav pane, bars on top of bg (LayerFill)
    D2D1_COLOR_F card;       // card fill, translucent (CardBackground)
    D2D1_COLOR_F cardStroke; // 1 px card border
    D2D1_COLOR_F control;    // secondary button / text field / combo fill, translucent
    D2D1_COLOR_F controlHover, controlPressed, controlDisabled;
    D2D1_COLOR_F controlStroke;   // 1 px border of controls
    D2D1_COLOR_F controlStrong;   // unchecked toggle / checkbox / slider rail outline (ControlStrong)
    D2D1_COLOR_F subtleHover, subtlePressed;   // icon buttons, list rows, nav items (translucent)
    D2D1_COLOR_F divider;    // 1 px separators
    D2D1_COLOR_F flyout;     // menus, flyouts, tooltips, floating pills (solid)
    D2D1_COLOR_F flyoutStroke;
    D2D1_COLOR_F textDisabled, textOnAccent;
    D2D1_COLOR_F accentHover, accentPressed, accentDisabled;
    D2D1_COLOR_F focus;      // 2 px keyboard focus ring
    D2D1_COLOR_F critical, caution, success;   // status foregrounds (messages, status dots)
    D2D1_COLOR_F canvas;     // the surface behind content in editors (picture, page, timeline)
    D2D1_COLOR_F selection;  // selected list rows, cells and text (translucent accent)
    D2D1_COLOR_F rowAlt;     // every other table row, gutters, side strips (translucent)
    D2D1_COLOR_F findHit;    // found text (translucent)
    D2D1_COLOR_F findCurrent;   // the one of them that Next and Previous are at; ui::OnFindCurrent is the text on it
    D2D1_COLOR_F smoke;      // dims the window behind a modal surface
    DWRITE_FONT_WEIGHT monoWeight;   // Cascadia Mono draws heavier than Segoe UI: semi-light matches it
    // ---- 2.2 look (DESIGN.md "Style"). Only themes made with ui::MakeTheme(dark, dw, true) for a window's chrome have a
    // backdrop; content themes never do (canvases, pictures, pages, pills stay opaque).
    int backdrop;            // 0 solid, 2 Mica (Subtle), 3 Acrylic (Glass): the DWM material behind the page
    D2D1_COLOR_F page;       // what the page is cleared with: bg (solid) or transparent (the backdrop shows)
};

// Everything we know about a file before choosing a previewer. Cheap to build
// (one GetFileAttributesEx call); previewers must not assume more.
struct FileInfo {
    std::wstring path;   // full path
    std::wstring name;   // file name with extension
    std::wstring ext;    // lower case, no dot ("mov"); empty for none
    bool isDir = false;
    uint64_t size = 0;
    FILETIME created{}, modified{};
    DWORD attrs = 0;
    // Filled once by the selection worker, before either registry is queried.
    enum class Content { Unknown, Text, Transport, Tracker, Sound, Motion } content = Content::Unknown;
};

class Previewer;
class Menu;                       // core/menu.h
namespace ui { class Overlay; }   // ui/overlay.h

// Services the host window gives previewers.
// "UI thread" = the thread that owns the preview window; Render/OnKey/etc. are called there.
enum class PreviewIssue { None, Password, Encrypted, Shop, Damaged, UnsupportedSecurity, EngineUnavailable, Unreadable, Empty, NotShown,
                          TooLarge, Network, Kept, AccessDenied };   // these four: the protected viewer didn't take the file

// Not opened here at all, not even for its picture or icon: only its name, type, size and dates are shown.
inline bool KeptClosed(PreviewIssue i) { return i == PreviewIssue::TooLarge || i == PreviewIssue::Network || i == PreviewIssue::Kept || i == PreviewIssue::AccessDenied; }

inline bool OnlineOnly(const FileInfo& f) {
    return (f.attrs & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0;
}

inline const wchar_t* PreviewIssueText(PreviewIssue issue) {
    switch (issue) {
    case PreviewIssue::Password: return L"Password required. Open it in a PDF reader.";
    case PreviewIssue::Encrypted: return L"Protected with a password";
    case PreviewIssue::Shop: return L"Protected by the shop it came from (DRM)";
    case PreviewIssue::Damaged: return L"Damaged PDF";
    case PreviewIssue::UnsupportedSecurity: return L"Unsupported PDF protection";
    case PreviewIssue::EngineUnavailable: return L"Preview engine unavailable";
    case PreviewIssue::AccessDenied: return L"Windows denied access. Check this file’s permissions for your current account.";
    case PreviewIssue::Unreadable: return L"Could not read the file";
    case PreviewIssue::Empty: return L"This file is empty";
    case PreviewIssue::TooLarge: return L"Downloaded files over 1 GB can't be shown here.";
    case PreviewIssue::Network: return L"Files on a network location can't be shown here. Copy the file to this PC first.";
    case PreviewIssue::Kept:
    case PreviewIssue::NotShown: return L"Pluto couldn't show this file. It may be damaged or of a kind it doesn't support.";
    default: return L"";
    }
}

class IHost {
public:
    virtual ~IHost() = default;

    // Shared factories. D2D factory is MULTI_THREADED; WIC factory is free-threaded;
    // DWrite factory is shared. Device-independent resources may be created on any thread.
    virtual ID2D1Factory1* D2DFactory() = 0;
    virtual IDWriteFactory* DWrite() = 0;
    virtual IWICImagingFactory* WIC() = 0;
    virtual const Theme& GetTheme() = 0;
    virtual float Scale() = 0;               // DPI / 96 of the preview window

    virtual HWND Window() = 0;               // the top-level preview window
    // UI thread. A persistent child window covering the content area, for previewers that
    // render through their own HWND (mpv, shell preview handlers) - i.e. DrawsWithD2D()==false.
    // The host keeps it HIDDEN (showing the placeholder thumbnail instead) until the previewer
    // calls SetReady(), then shows it; it is hidden again when the previewer changes. Same HWND
    // for the whole process lifetime, so it can be handed to mpv's "wid" once. Put your own
    // child window inside it covering its client rect and follow OnResize.
    virtual HWND ContentWindow() = 0;
    virtual RECT ContentRectPx() = 0;        // ContentWindow client rect: {0, 0, width, height} in pixels

    virtual void Invalidate() = 0;                       // any thread: repaint soon
    virtual void Post(std::function<void()> fn) = 0;     // any thread: run fn on UI thread
    virtual void Async(std::function<void()> fn) = 0;    // any thread: run on a worker (COM MTA)
    virtual void AsyncSta(std::function<void()> fn) = 0; // any thread: run on the shell STA thread
                                                         // (shell thumbnails, IShellItem work)

    // UI thread. Natural size of the content in physical pixels (image size, video size,
    // page size at 100%). The host fits the window to it. Call as early as possible -
    // the host holds the window back up to ~80 ms waiting for this on first show.
    virtual void SetContentSize(int widthPx, int heightPx) = 0;
    // UI thread. Short text shown dimmed in the title bar, e.g. "3840x2160 - ProRes 422 HQ - 00:42".
    virtual void SetStatus(const std::wstring& text) = 0;
    virtual void SetStatusNote(const std::wstring& text) { SetStatus(text); }
    // UI thread. A tray notice, for work that ended after its preview was closed.
    virtual void NotifyUser(const std::wstring& title, const std::wstring& text) { (void)title; (void)text; }
    // UI thread. This previewer can't show the file after all; the host destroys it and
    // tries the next candidate (finally the generic info card). Log why.
    virtual void Fail(const std::wstring& reason) = 0;
    virtual void Fail(const std::wstring& reason, PreviewIssue issue) { Fail(reason); }
    virtual PreviewIssue FallbackIssue() const { return PreviewIssue::None; }
    // UI thread. Repeating timer that calls Previewer::OnTimer (animation, polling).
    virtual void StartTimer(UINT ms) = 0;
    virtual void StopTimer() = 0;
    // UI thread. Give a key back to the host (Esc/Space/Enter/arrows/F) - e.g. a key that
    // arrived in mpv's own window. Returns true if the host used it.
    virtual bool HostKey(UINT vk) = 0;
    // UI thread. Run a host action by its keymap name (src/core/keymap.h): "close", "open_default",
    // "open_with", "show_in_folder", "copy_file", "copy_path", "properties", "fullscreen", "next",
    // "prev", "back", "quick_edit", "menu", "settings", "sequence_play". Returns true if it ran.
    // Use this for buttons ("Open", "Show in folder") instead of faking keys.
    virtual bool HostAction(const wchar_t* id) = 0;
    // Called by Previewer::SetReady. UI thread.
    virtual void OnPreviewerReady(Previewer* p) = 0;

    // UI thread. A floating panel above the content (see ui/overlay.h). The host positions it,
    // fades it in on mouse movement and out when idle, and hides it with the window.
    virtual std::shared_ptr<ui::Overlay> CreateOverlay() = 0;
    // UI thread. Show the preview's right-click menu at a screen point (previewer items from
    // BuildMenu first, then the common file items). Use this from child windows (mpv, handlers).
    virtual void ShowContextMenu(POINT screenPt) = 0;
    // UI thread. Treat as user activity: show overlays and restart their idle timer.
    virtual void PokeOverlays() = 0;
    // UI thread. Open another file inside the same window as a sub-preview (archive entry extracted
    // to temp, a file inside a folder preview). Backspace / Alt+Left returns to the previous file;
    // the title shows "parent › child".
    virtual void PreviewPath(const std::wstring& path) = 0;
    // Any thread: BuildInfo's answer changed (metadata arrived from a worker) - the info panel re-reads it.
    virtual void InfoChanged() = 0;
    // UI thread: the info panel is open with its "Advanced" part expanded. Previewers start costlier advanced work
    // (a histogram, a font scan, the music analysis of a video's sound) only while this is true; BuildInfo is called
    // again when the user expands it.
    virtual bool InfoAdvancedShown() { return false; }
    virtual bool CanSwitchTextView() const { return false; }
    // UI thread: a new number each time the preview opens. Choices that last until it closes compare it.
    virtual unsigned Session() { return 0; }
};

// info panel (key I, action "info.toggle"): MediaInfo-style key / value rows in titled sections. The host
// adds a "File" section (name, size, dates, path) itself; previewers add what they know (codec, timecode, EXIF ...).
struct InfoRow {
    std::wstring key, value;
    bool mono = false;        // timecodes, hashes, paths: monospace
    std::wstring link;        // optional URL / path opened on click (GPS -> map, media path -> Explorer)
};
struct InfoSection {
    std::wstring title;       // "Video", "Color", "Camera", "Timecode" ...
    std::vector<InfoRow> rows;
    // an expert section (all streams, encoder details, histogram, fonts, tables ...). The host lists every advanced
    // section under one collapsible "Advanced" header at the bottom of the panel (collapsed by default, remembered as
    // info.advanced); Copy all and the script "info" step always include them.
    bool advanced = false;
};

// One instance per opened file. Create with std::make_shared (Async needs shared_from_this).
// Lifetime: host calls Open() once, then Render/On* any number of times, then Cancel() and
// Close() (both UI thread), then drops its reference. Work queued with Async keeps the
// object alive until it finishes, so check Cancelled() in long loops.
class Previewer : public std::enable_shared_from_this<Previewer> {
public:
    explicit Previewer(IHost& h) : host(h) {}
    virtual ~Previewer() = default;
    Previewer(const Previewer&) = delete;
    Previewer& operator=(const Previewer&) = delete;

    // UI thread. Must return in well under 5 ms: do file I/O and decoding with Async().
    virtual void Open(const FileInfo& file) = 0;

    // false while loading: the host draws the shell thumbnail / icon as a placeholder.
    virtual bool IsReady() const { return ready_; }
    virtual bool ScriptCondition(const std::wstring&) const { return false; }   // --snap tests only

    // true if the previewer paints with Direct2D in Render(); false if it lives in
    // ContentWindow() (then Render is not called and the host doesn't paint the content area).
    virtual bool DrawsWithD2D() const { return true; }

    // UI thread. Paint content into rc = {0, 0, width, height} of the content area in DIPs
    // (already clipped). dc has DPI set, so 1 unit = 1 DIP; multiply by host.Scale() for pixels.
    // Background is already cleared to theme.bg. Create device-dependent resources lazily here
    // and drop them in OnDeviceLost. Render is only called after SetReady().
    virtual void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) { (void)dc; (void)rc; }
    // UI thread. Content area resized: {0, 0, width, height} in pixels. Child-window previewers
    // resize their window inside ContentWindow() here. May be called before SetReady.
    virtual void OnResize(const RECT& contentPx) { (void)contentPx; }
    // UI thread. Return true if handled. Host keys (Esc, Space, Enter, arrows, F) are offered
    // to the host FIRST and never reach here, except Up/Down/Left/Right with Ctrl held.
    virtual bool OnKey(UINT vk, bool ctrl, bool shift) { (void)vk; (void)ctrl; (void)shift; return false; }
    // Return true to get vk in OnKey BEFORE the host's own handling (e.g. Esc / arrows / Space /
    // Enter / Backspace while a find box or text field of yours has focus).
    virtual bool WantsKey(UINT vk) { (void)vk; return false; }
    // Typed characters (WM_CHAR, already translated for the keyboard layout). Return true if used.
    virtual bool OnChar(wchar_t ch) { (void)ch; return false; }
    // UI thread. WM_LBUTTONDOWN/UP/DBLCLK, WM_RBUTTONDOWN/UP, WM_MBUTTONDOWN/UP, WM_MOUSEMOVE,
    // WM_MOUSEWHEEL, WM_MOUSEHWHEEL, WM_MOUSELEAVE. pt is in DIPs in the same space as Render's
    // rc. For wheel messages wParam is the original wParam. Only for D2D previewers after
    // SetReady. Unhandled WM_LBUTTONDBLCLK toggles fullscreen.
    virtual bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wParam) { (void)msg; (void)pt; (void)wParam; return false; }
    // UI thread. Return a cursor for pt, or nullptr for the default arrow.
    virtual HCURSOR CursorAt(D2D1_POINT_2F pt) { (void)pt; return nullptr; }
    virtual void OnTimer() {}
    // Right-click menu: add your items (ids 1..9999) to m; the host appends Open/Open with/
    // Show in folder/Copy/Copy path/Properties/Fullscreen/Close after them. OnMenu gets your ids.
    // Only called after SetReady.
    // A file selection inside the preview overrides the shared Copy file action.
    virtual const wchar_t* SelectedFilesLabel() const { return nullptr; }
    virtual void CopySelectedFiles() {}
    virtual std::wstring SequenceLayer() const { return {}; } // optional pass from a layered still
    virtual void BuildMenu(Menu& m) { (void)m; }
    virtual void OnMenu(UINT id) { (void)id; }
    virtual void OnDeviceLost() {}   // drop ID2D1Bitmap/brush etc.; Render will be called again
    // What is on screen now, line by line (rows of a list, lines or paragraphs of a text), for a screen reader. UI thread, cheap:
    // the visible part only.
    virtual void SayContent(std::vector<std::wstring>& lines) const { (void)lines; }
    // info panel: UI thread, cheap (return what is already known; call host.InfoChanged() when more arrives).
    virtual void BuildInfo(std::vector<InfoSection>& out) { (void)out; }
    // The file got longer while it is shown (a log). true: the previewer reads what is new itself, the file isn't opened again.
    virtual bool Grew(uint64_t size) { (void)size; return false; }
    // The file was saved again and is opened anew: what to put back (zoom, page, scroll or playback position), as this class likes it.
    // UI thread. Save: before Close, only when ready. Restore: on the new object, right after SetReady; the content may differ now.
    virtual std::vector<double> SaveView() { return {}; }
    virtual void RestoreView(const std::vector<double>& v) { (void)v; }
    // Books: the page (or another number that stays valid) to come back to, for More > Remember page. -1 = this isn't a book.
    virtual int Place() { return -1; }
    virtual void GoToPlace(int place) { (void)place; }
    virtual void Close() {}          // stop playback, release everything heavy

    bool Cancelled() const { return cancelled_->load(std::memory_order_relaxed); }
    void Cancel() { cancelled_->store(true); }

protected:
    IHost& host;

    // Mark real content as shown (ends the placeholder, records the time for --bench).
    void SetReady() {
        if (!ready_) { ready_ = true; host.OnPreviewerReady(this); host.Invalidate(); }
    }

    // Run work() on a worker thread, then done() on the UI thread - unless the previewer
    // was cancelled meanwhile (user moved to another file). Either may be empty.
    void Async(std::function<void()> work, std::function<void()> done = {}) {
        auto self = shared_from_this();
        host.Async([self, w = std::move(work), d = std::move(done)]() mutable {
            if (self->Cancelled()) return;
            if (w) w();
            if (self->Cancelled() || !d) return;
            self->host.Post([self, d = std::move(d)]() mutable { if (!self->Cancelled()) d(); });
        });
    }
    // Same, but work() runs on the shell STA thread.
    void AsyncSta(std::function<void()> work, std::function<void()> done = {}) {
        auto self = shared_from_this();
        host.AsyncSta([self, w = std::move(work), d = std::move(done)]() mutable {
            if (self->Cancelled()) return;
            if (w) w();
            if (self->Cancelled() || !d) return;
            self->host.Post([self, d = std::move(d)]() mutable { if (!self->Cancelled()) d(); });
        });
    }

private:
    bool ready_ = false;
    std::shared_ptr<std::atomic<bool>> cancelled_ = std::make_shared<std::atomic<bool>>(false);
};

// ---- registry -------------------------------------------------------------------------

struct PreviewerDesc {
    const wchar_t* name;                               // for logs, e.g. L"image.wic"
    int priority;                                      // higher is tried first (see registry.h)
    bool (*match)(const FileInfo&);                    // cheap: extension / attribute checks only
    std::shared_ptr<Previewer> (*create)(IHost&);
    // For the Guide and Settings > File types (optional for fallbacks):
    const wchar_t* category = nullptr;                 // "Video", "Audio", "Images", "PDF", "Text & code", ...
    const wchar_t* exts = nullptr;                     // space-separated extensions it handles ("mp4 mov mkv")
    const wchar_t* about = nullptr;                    // one paragraph: engine, codecs, notable features
    // Reads a file the user will probably look at next, to fit in the box, so that it is there at once. Any thread; optional.
    // No file: forget what was read ahead.
    void (*ahead)(const FileInfo* f, IWICImagingFactory* wic, SIZE box, const std::function<bool()>& stop) = nullptr;
};

// All registered previewers (for the Guide).
const std::vector<PreviewerDesc>& AllPreviewers();

void AddPreviewer(const PreviewerDesc& d);

} // namespace glimpse
