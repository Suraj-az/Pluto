// Pluto "files" module - shared UI helpers for the D2D previewers in this module
// (archives, folders, fonts, shortcuts, Office text fallback).
#pragma once
#include "core/registry.h"
#include "core/util.h"
#include "ui/ui.h"
#include <algorithm>
#include <shellapi.h>
#include <string>
#include <vector>

namespace glimpse {

// Per-file registration entry points (called from RegisterFilePreviewers in fil_register.cpp).
void RegisterHandlerPreviewer();
void RegisterOfficePreviewer();
void RegisterArchivePreviewer();
void RegisterComicPreviewer();
void RegisterNotebookPreviewer();
void RegisterEbookPreviewer();
void RegisterProgramPreviewer();
void RegisterCertPreviewer();
void RegisterFontPreviewer();
void RegisterFolderPreviewer();
void RegisterShortcutPreviewer();
void RegisterInfoPreviewer();
void RegisterAppleDoublePreviewer();

namespace fil {

// "1 204" - digit groups separated by a narrow no-break space.
std::wstring Group(uint64_t n);
// "Nov 20 2026  14:05" style short date for a UTC FILETIME (empty if zero).
std::wstring ShortDate(const FILETIME& ft);

// Text formats + one brush, created lazily on the UI thread from the theme.
struct Ui {
    ComPtr<IDWriteTextFormat> title;   // 20 semibold
    ComPtr<IDWriteTextFormat> h2;      // 15 semibold
    ComPtr<IDWriteTextFormat> body;    // 13 wrapping
    ComPtr<IDWriteTextFormat> dim;     // 12.5 wrapping
    ComPtr<IDWriteTextFormat> cell;    // 13 single line, ellipsis
    ComPtr<IDWriteTextFormat> cellR;   // 12.5 single line, right aligned
    ComPtr<IDWriteTextFormat> note;   // 11.5 single line
    ComPtr<IDWriteTextFormat> icon;    // 15 icon font, centered
    ComPtr<IDWriteTextFormat> chev;    // 10 icon font, centered (tree chevrons)
    ComPtr<IDWriteTextFormat> chip;    // 12 centered both ways (header chips)
    ComPtr<ID2D1SolidColorBrush> br;
    bool Ensure(IHost& host, ID2D1DeviceContext* dc);
    void DropDevice() { br.Reset(); }
};

// Single-line format with character trimming + ellipsis.
ComPtr<IDWriteTextFormat> MakeFormat(IHost& host, const wchar_t* family, float size, DWRITE_FONT_WEIGHT w,
                                     DWRITE_TEXT_ALIGNMENT align, bool wrap);

void DrawStr(ID2D1DeviceContext* dc, const std::wstring& s, IDWriteTextFormat* f, const D2D1_RECT_F& r,
             ID2D1SolidColorBrush* br, D2D1_COLOR_F c);

// Vertical scrolling state in DIPs.
struct Scroller {
    float y = 0, content = 0, view = 0;
    float Max() const { return std::max(0.f, content - view); }
    void Clamp() { y = std::clamp(y, 0.f, Max()); }
    bool Wheel(WPARAM wp);          // WM_MOUSEWHEEL
    bool Key(UINT vk, bool ctrl);   // PageUp/Down, Home/End, Ctrl+Up/Down
    void DrawBar(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc, ID2D1SolidColorBrush* br, const Theme& th) const;
};

// A row of a file list (archive contents, folder children).
struct ListRow {
    std::wstring name, size, date;
    int depth = 0;
    bool dir = false;
    bool expandable = false, expanded = false;   // tree rows: draw a chevron
    int node = -1;                               // owner's id for the row (tree node / child index)
};

// Column layout for list rows: name | size | date.
struct ListCols {
    float x0, nameR, sizeR, dateL, dateR;
    static ListCols For(float left, float right);
};
constexpr float kRowH = ui::Tok::RowH;   // same row height as flyouts and the project report

void DrawListHeader(ID2D1DeviceContext* dc, Ui& ui, const Theme& th, const ListCols& c, float y);
// Windows 11 list row: rounded hover / selection fill, accent pill on the selected row,
// chevron for expandable rows (tree), folder / document glyph, name, size, date.
void DrawListRow(ID2D1DeviceContext* dc, Ui& ui, const Theme& th, const ListCols& c, float y, const ListRow& r,
                 bool hover, bool selected);
std::wstring SayListRow(const ListRow& r, bool selected);   // the same in words
// Row index under a y coordinate (rowsTop = y of row 0), -1 if outside.
inline int RowAt(float y, float rowsTop, size_t count) {
    if (y < rowsTop) return -1;
    size_t i = size_t((y - rowsTop) / kRowH);
    return i < count ? int(i) : -1;
}

// Page margin for the scrolling views (same rule everywhere): 24 DIPs when there is room, 16 when narrow.
inline float PageMargin(float width) { return width > 640 ? ui::Tok::S5 : ui::Tok::S4; }

// page header shared by the archive and folder views (same layout as the project report): a 48-DIP icon
// (bitmap, or glyph tile), title, dim subtitle, then a wrapping row of chips. Draws at y and returns the y where
// the content below starts (Tok::S5 under the chips).
struct Chip { std::wstring text; bool bad = false; };
float DrawPageHeader(ID2D1DeviceContext* dc, Ui& ui, const Theme& th, IHost& host, float m, float right, float y,
                     ID2D1Bitmap* icon, wchar_t glyph, const std::wstring& title, const std::wstring& subtitle,
                     const std::vector<Chip>& chips);
// A centred row of text buttons (info card, shortcuts): Tok::Btn high, Tok::S2 apart, the first one accented.
// Lays the buttons out around cx and draws them. Returns true while a hover fade is running.
bool DrawButtonRow(ID2D1DeviceContext* dc, const Theme& th, IHost& host, ui::Button* btns, const wchar_t* const* labels,
                   int n, float cx, float y);
// A content-area rect (DIPs) in screen pixels, to anchor a ui::Flyout under a button.
RECT ScreenRect(IHost& host, const D2D1_RECT_F& dipRect);

// ---- actions shared by the previewers in this module
// Puts text on the clipboard (CF_UNICODETEXT).
bool CopyText(HWND owner, const std::wstring& text);
// PLUTO_FILES_DRYRUN=1 (tests): shell side effects (open, install, Explorer windows) are only
// logged. Returns true if the action must be skipped; logs "files: would <what>".
bool DryRun(const std::wstring& what);
// Reveal a path in Explorer (selects it in its parent folder); folders can be opened instead.
void RevealInExplorer(const std::wstring& path);
// New empty folder %TEMP%\Pluto\preview\<random>; also deletes leftovers older than an hour.
std::wstring NewPreviewTempDir();
// Last path component ("a/b/c.txt" -> "c.txt").
std::wstring BaseName(const std::wstring& p);
// PLUTO_TEST_DUMP_INFO=1 (tests): print a previewer's BuildInfo sections to the test output (the info panel is host UI).
void DumpInfoForTest(Previewer& p);
// fil_office.cpp: document properties of an Office Open XML / OpenDocument file (docProps/core.xml + app.xml,
// meta.xml): a "Document" section (title, author, dates, application) and an advanced "Document details" one
// (revision, editing time, template, company, page / word / slide counts). Worker thread; empty if there are none.
bool IsOfficeZip(const std::wstring& ext);
std::vector<InfoSection> ReadOfficeInfo(const std::wstring& path);
// Folder picker (IFileOpenDialog + FOS_PICKFOLDERS). Empty if cancelled. UI thread (modal).
// PLUTO_TEST_PICK_FOLDER overrides it for tests.
std::wstring PickFolder(HWND owner, const wchar_t* title);

} // namespace fil
} // namespace glimpse
