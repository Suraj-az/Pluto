// Pluto - Quick Edit document editors (text, CSV, PDF): shared pieces. Internal to src/edit.
//   - text file decoding/encoding with the original encoding + line endings preserved
//   - TextField: a one-line text box drawn on the canvas (find / replace / go to line)
//   - TextArea: the plain-text editing component (model + view + input + find/replace), used by the text
//     editor and by the CSV editor's "View as text" mode.
#pragma once
#include "edit/edit_shell.h"
#include <string>
#include <vector>

namespace glimpse::edit::doc {

// ---------------------------------------------------------------------------------------------- files
enum class Enc { Utf8, Utf8Bom, Utf16LE, Utf16BE, Ansi };
const wchar_t* EncName(Enc e);
struct TextLayout {
    char first = 0; // W = CRLF, U = LF, M = CR
    std::string mixed;
    std::vector<size_t> lines;   // mixed only: a hash of every line as it was read
    bool bomless16 = false;
    const wchar_t* Name() const {
        if (!mixed.empty()) return L"Mixed";
        return first == 'U' ? L"LF" : first == 'M' ? L"CR" : first == 'W' ? L"CRLF" : L"No line breaks";
    }
};
struct TextFile {
    TextLayout layout;
    std::wstring text;         // '\n' line breaks only
    Enc enc = Enc::Utf8;
    bool crlf = true;          // dominant line ending of the file (new files: CRLF)
    bool hadFinalNewline = false;
    uint64_t bytes = 0;
};
// Reads and decodes a whole file. Fails for binary data (NUL bytes outside UTF-16).
bool ReadTextFile(const std::wstring& path, TextFile& out, std::wstring& err, uint64_t limit = 1ull << 30);
// Encodes '\n' text with the encoding and line ending. ANSI fails (err) when characters don't fit the code page.
bool EncodeText(const std::wstring& lfText, Enc enc, bool crlf, std::string& out, std::wstring& err);
bool EncodeOriginal(const std::wstring& text, Enc enc, bool crlf, const TextLayout& layout,
                    bool keepEndings, std::string& out, std::wstring& err);
// Each line keeps its own ending by its number. True when lines were added, removed or moved, so the numbers no longer match.
bool BreaksMoved(const TextLayout& layout, const std::vector<std::wstring>& lines);
bool WriteFileBytes(const std::wstring& path, const std::string& bytes, std::wstring& err);
bool CopyToClipboard(HWND owner, const std::wstring& text);
std::wstring ClipboardText(HWND owner);
// The right-click menu of a text or a cell: 'X', 'C', 'V' or 'A' for the caller's own Ctrl + key, 0 = nothing chosen.
UINT EditMenu(HWND owner, bool canCopy, bool canChange);
bool IsWordChar(wchar_t c);
// One character back or on: a character outside the basic plane is two units and must never be cut in half.
inline size_t PrevChar(const std::wstring& s, size_t i) { return i > 1 && IS_LOW_SURROGATE(s[i - 1]) && IS_HIGH_SURROGATE(s[i - 2]) ? i - 2 : i ? i - 1 : 0; }
inline size_t NextChar(const std::wstring& s, size_t i) { return i + 1 < s.size() && IS_HIGH_SURROGATE(s[i]) && IS_LOW_SURROGATE(s[i + 1]) ? i + 2 : std::min(s.size(), i + 1); }
wchar_t Fold(wchar_t c);

// ---------------------------------------------------------------------------------------------- TextField
class TextField {
public:
    std::wstring text;
    size_t caret = 0, anchor = 0;
    bool focused = false, digitsOnly = false, number = false;   // number: digits, point and minus, a comma becomes a point
    bool cut = false;            // set when typed or pasted text did not fit; the owner says so and clears it
    size_t maxLen = 500;
    void Set(const std::wstring& s) { text = s.substr(0, maxLen); caret = text.size(); anchor = 0; }
    void SelectAll() { anchor = 0; caret = text.size(); }
    bool HasSel() const { return anchor != caret; }
    bool Key(UINT vk, bool ctrl, bool shift, HWND owner, bool* changed);   // editing keys
    bool Char(wchar_t ch, bool* changed);
    void Draw(ui::Painter& p, ID2D1RenderTarget* rt, IDWriteFactory* dw, const D2D1_RECT_F& r, const std::wstring& placeholder, float unit = 0);   // unit: room kept free on the right
    void MouseAt(D2D1_POINT_2F p, bool down, bool shift);
    bool Hit(D2D1_POINT_2F p) const { return ui::InRect(rect_, p); }
private:
    void Insert(const std::wstring& s);
    bool DeleteSel();
    D2D1_RECT_F rect_{};
    float scroll_ = 0, textX_ = 0;
    ComPtr<IDWriteTextLayout> tl_;
    ComPtr<IDWriteTextFormat> fmt_;
};

// ---------------------------------------------------------------------------------------------- TextArea
struct TPos {
    int line = 0, col = 0;
    bool operator<(const TPos& o) const { return line < o.line || (line == o.line && col < o.col); }
    bool operator==(const TPos& o) const { return line == o.line && col == o.col; }
    bool operator!=(const TPos& o) const { return !(*this == o); }
};

class TextArea {
public:
    // What the area needs from its window.
    EditorWindow* win = nullptr;
    std::function<void(std::wstring, std::wstring, bool, bool)> onReview;
    std::function<void()> onChanged;        // after any text change (undo/redo included)
    std::function<void()> onViewChanged;    // caret / settings changed (status text)

    // settings
    bool readOnly = false, wrap = false, lineNumbers = true, insertSpaces = false;
    float fontSize = 13.f;
    int tabSize = 4;

    void SetText(const std::wstring& lfText);   // resets caret / scroll / groups (not the shell history)
    std::wstring GetText() const;               // '\n' joined
    size_t LineCount() const { return lines_.size(); }
    std::wstring LineText(int line, size_t most = 4000) const { return line >= 0 && line < (int)lines_.size() ? lines_[line].substr(0, most) : std::wstring(); }
    size_t CharCount() const;
    TPos Caret() const { return caret_; }
    TPos EditEnd() const { return editEnd_; }   // where the last change ended, already right in onChanged
    const std::vector<std::wstring>& Lines() const { return lines_; }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc);
    bool Mouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    HCURSOR Cursor(D2D1_POINT_2F pt);
    bool Key(UINT vk, bool ctrl, bool shift);
    bool Char(wchar_t ch);
    void Resize(D2D1_SIZE_F size);
    void SettingsChanged();                     // font size / wrap / tabs / line numbers
    void SetWrap(bool on);
    void DropDevice() { if (decorateLine) ResetStyles(); brushes_ = false; for (auto& b : brush_) b.Reset(); }

    // commands
    void OpenBar(int mode);                     // 1 find, 2 find + replace, 3 go to line
    void CloseBar();
    bool FindNext(int dir, bool wrapAround = true);
    int ReplaceAll();
    void ReviewReplaceAll();
    void ReplaceDocument(const std::wstring& text, const wchar_t* label);
    void GoToLine(int line1, int column1 = 1);
    void ScrollToLine(int zeroBased); // keep caret and selection while syncing a second pane
    int firstVisible = 0, afterVisible = 0;
    std::function<bool(int, IDWriteTextLayout*, ID2D1DeviceContext*)> decorateLine;
    void ResetStyles() { cache_.clear(); }
    int TrimTrailingWhitespace();
    // Rewrites lines as one undo step: fn(line, out) returns true when `out` replaces the line. Returns how many changed.
    int MapLines(const std::function<bool(const std::wstring&, std::wstring&)>& fn, const wchar_t* label);
    void SelectAll();
    bool Copy();
    void CloseGroup() { group_.reset(); }        // next edit starts a new undo step
    // find setup (tests / panel)
    void SetFind(const std::wstring& q, const std::wstring& repl, bool matchCase, bool wholeWord);
    int CountMatches(int* currentIndex = nullptr);   // -1 when the document is too large to count quickly
    std::wstring Selected() const;
    void SetSelection(TPos a, TPos b) { anchor_ = a; caret_ = b; EnsureVisible(); }

private:
    struct Op { TPos a; std::wstring removed, inserted; };
    struct Group { std::vector<Op> ops; TPos caretBefore, caretAfter, anchorBefore; int kind = 0; double at = 0; TPos next; };
    // the one primitive edit: replace [a, b) with s; returns the end of the inserted text
    TPos Replace(TPos a, TPos b, const std::wstring& s, int kind, const wchar_t* label);
    TPos RawReplace(TPos a, TPos b, const std::wstring& s, std::wstring* removed);
    TPos EndOf(TPos a, const std::wstring& s) const;
    std::wstring TextRange(TPos a, TPos b) const;
    void DeleteSelection(int kind, const wchar_t* label);
    void InsertText(const std::wstring& s, int kind, const wchar_t* label);
    TPos Clamp(TPos p) const;
    TPos Left(TPos p, bool word) const;
    TPos Right(TPos p, bool word) const;
    TPos HitTest(D2D1_POINT_2F pt);
    void EnsureVisible();
    void Changed(int fromLine);
    // layout
    struct Lay { ComPtr<IDWriteTextLayout> tl; float h = 0; bool styled = false; };
    Lay& Layout(int line);
    void CreateFormats();
    float LineH(int line);                      // wrapped height (estimate until laid out)
    void Prefix();                              // recompute tops_ from dirtyFrom_
    int LineAtY(double y);
    double TopOf(int line) { if (!wrap) return line * double(lineH_); Prefix(); return tops_[line]; }
    double DocH() { Prefix(); return tops_.empty() ? 0 : tops_.back(); }
    float TextLeft() const { return gutterW_ + 8.f; }
    float WrapW() const { return std::max(40.f, viewW_ - TextLeft() - 18.f); }
    float CaretX(TPos p);
    float MaxX() const { return wrap || maxW_ <= WrapW() ? 0.f : maxW_ - WrapW() + 8.f; }
    float PageHeight() const { return std::max(1.f, viewH_ - (MaxX() > 0 ? 12.f : 0.f)); }
    bool InHBar(D2D1_POINT_2F pt) const {
        return hthumb_.right > 0 && pt.y >= hthumb_.top && pt.y < viewH_ && pt.x >= TextLeft() && pt.x < viewW_ - 14;
    }
    // find
    bool MatchAt(const std::wstring& line, size_t i) const;
    bool FindFrom(TPos from, int dir, TPos* a, TPos* b, bool wrapAround);
    void BarRender(ui::Painter& p, ID2D1DeviceContext* dc);
    bool BarMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    bool BarKey(UINT vk, bool ctrl, bool shift);
    void BarChanged();

    std::vector<std::wstring> lines_{std::wstring()};
    TPos caret_, anchor_, editEnd_;
    float desiredX_ = -1;
    std::shared_ptr<Group> group_;
    bool applying_ = false;
    // view
    float viewW_ = 100, viewH_ = 100;
    double scrollY_ = 0;
    float scrollX_ = 0;
    float lineH_ = 18, charW_ = 7, gutterW_ = 40, maxW_ = 0;
    ComPtr<IDWriteTextFormat> fmt_, gutterFmt_;
    std::vector<float> h_;                      // per-line height (wrap): 0 = unknown
    std::vector<double> tops_;                  // prefix sums, size lines+1
    size_t dirtyFrom_ = 0;
    std::vector<std::pair<int, Lay>> cache_;    // small cache of visible line layouts
    ComPtr<ID2D1SolidColorBrush> brush_[6];
    bool brushes_ = false;
    bool selecting_ = false, vbarDrag_ = false;
    float vbarGrab_ = 0;
    D2D1_RECT_F vthumb_{};
    bool barHot_ = false;
    int widest_ = -1;
    bool revealCaret_ = false, hbarDrag_ = false, hbarHot_ = false;
    float hbarGrab_ = 0;
    D2D1_RECT_F hthumb_{};
    double lastClickT_ = 0;
    int clicks_ = 0;
    // find / replace / go to line bar
    int barMode_ = 0, barFocus_ = 0;            // focus: 0 text, 1 find field, 2 replace field
    TextField findF_, replF_;
    bool matchCase_ = false, wholeWord_ = false;
    ui::Button bPrev_, bNext_, bCase_, bWord_, bClose_, bRepl_, bAll_;
    D2D1_RECT_F barRect_{};
    std::wstring countText_;
};

} // namespace glimpse::edit::doc
