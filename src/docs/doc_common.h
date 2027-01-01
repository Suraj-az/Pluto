// Pluto docs module - shared declarations (text loading, syntax highlighting, scroll view).
#pragma once
#include "core/registry.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "core/util.h"
#include "ui/overlay.h"
#include "ui/ui.h"
#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace glimpse {
namespace docs {

// ---------------------------------------------------------------- factories (one per previewer)
std::shared_ptr<Previewer> CreatePdfPreviewer(IHost& h);
std::shared_ptr<Previewer> CreateTextPreviewer(IHost& h);
std::shared_ptr<Previewer> CreateSniffPreviewer(IHost& h);
std::shared_ptr<Previewer> CreateMarkdownPreviewer(IHost& h);
std::shared_ptr<Previewer> CreateCsvPreviewer(IHost& h);
std::shared_ptr<Previewer> CreatePalettePreviewer(IHost& h);
std::shared_ptr<Previewer> CreateLutPreviewer(IHost& h);

// ---------------------------------------------------------------- helpers
std::wstring FormatCount(uint64_t n);               // "4 213" with the user's thousands separator
D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.f);
inline D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) { c.a = a; return c; }
bool CopyTextToClipboard(HWND owner, const std::wstring& text);
std::wstring ClipboardText(HWND owner);
// Open a URL with the default handler (browser / mail client). With PLUTO_TEST_NOLAUNCH=1 in the
// environment it only logs and shows "Link: <url>" in the status (scripted tests).
void LaunchUrl(IHost& host, const std::wstring& url);
bool TestNoLaunch();
// Case folding for find (simple per-UTF-16-unit lower case, table built once).
wchar_t Fold(wchar_t c);
bool IsWordChar(wchar_t c);

// Context-menu command ids shared by the docs previewers (1..9999).
enum DocCmd : UINT {
    kCmdCopy = 1, kCmdSelectAll, kCmdFind, kCmdWrap, kCmdLineNumbers, kCmdFontSmaller, kCmdFontLarger, kCmdFontReset,
    kCmdCopyCell, kCmdCopyRow, kCmdSortAsc, kCmdSortDesc, kCmdSortNone, kCmdOpenLink, kCmdCopyLink,
    kCmdCopySource, kCmdSwitchView,
    kCmdPdfGoTo = 100, kCmdPdfFitWidth, kCmdPdfFitPage, kCmdPdfZoomIn, kCmdPdfZoomOut, kCmdPdfPrevPage, kCmdPdfNextPage,
    kCmdPdfTwoPages, kCmdPdfCover, kCmdPdfOcr, kCmdPdfCopyOcr,
    kCmdPdfZoomPreset = 120,   // + index into the preset list
};

// ---------------------------------------------------------------- small text box (find bar, page number)
// Drawn by us inside an overlay; keys arrive through Previewer::WantsKey/OnKey/OnChar.
class TextField {
public:
    std::wstring text;
    size_t caret = 0, anchor = 0;
    bool focused = false;
    bool digitsOnly = false;
    size_t maxLen = 200;

    void Set(const std::wstring& s) { text = s.substr(0, maxLen); caret = text.size(); anchor = 0; }
    void SelectAll() { anchor = 0; caret = text.size(); }
    bool HasSel() const { return anchor != caret; }
    // Editing keys (focused). Returns true if consumed; *changed = text changed.
    bool Key(UINT vk, bool ctrl, bool shift, HWND owner, bool* changed);
    bool Char(wchar_t ch, bool* changed);
    // Keys the field wants before the host while focused (typing and editing keys).
    static bool EditingKey(UINT vk);
    void Draw(ui::Painter& p, ID2D1RenderTarget* rt, IDWriteFactory* dw, const D2D1_RECT_F& r, const std::wstring& placeholder,
              float fontSize = 13.f, bool frame = true, int align = 0);
    // Mouse inside the field rect (from the last Draw). down: place caret (shift extends), else drag-extend.
    void MouseAt(D2D1_POINT_2F p, bool down, bool shift);
    bool Hit(D2D1_POINT_2F p) const { return ui::InRect(rect_, p); }

private:
    void Insert(const std::wstring& s);
    bool DeleteSel();
    size_t WordLeft(size_t i) const;
    size_t WordRight(size_t i) const;
    D2D1_RECT_F rect_{};
    float scroll_ = 0, textX_ = 0;
    ComPtr<IDWriteTextLayout> tl_;
};

// A bar in a narrow window: lays the row out without the items that don't fit. w: the widths, 0 = left out; order: which go,
// first one first. build adds every item that has a width.
template <class Build> ui::Row FitRow(const D2D1_RECT_F& area, float* w, std::initializer_list<int> order, Build&& build) {
    for (auto next = order.begin();; ++next) {
        ui::Row r(area);
        build(r);
        const float spare = area.right - area.left - r.MinWidth();
        if (next == order.end() || spare >= -0.5f) {
            const float in = std::max(0.f, std::floor(spare / 2));   // what is left over stands on both sides
            r = ui::Row(D2D1::RectF(area.left + in, area.top, area.right - in, area.bottom));
            build(r);
            r.Layout();
            return r;
        }
        w[*next] = 0;
    }
}
inline bool Shown(const ui::Button& b) { return b.rect.right > b.rect.left; }

// Boxes behind a range of text, however many lines it has.
inline std::vector<DWRITE_HIT_TEST_METRICS> RangeBoxes(IDWriteTextLayout* tl, uint32_t pos, uint32_t len, float x, float y) {
    std::vector<DWRITE_HIT_TEST_METRICS> v(16);
    UINT32 n = 0;
    HRESULT hr = tl->HitTestTextRange(pos, len, x, y, v.data(), UINT32(v.size()), &n);
    if (hr == E_NOT_SUFFICIENT_BUFFER) {
        v.resize(n);
        hr = tl->HitTestTextRange(pos, len, x, y, v.data(), UINT32(v.size()), &n);
    }
    v.resize(SUCCEEDED(hr) ? n : 0);
    return v;
}

// The letters of the current find result in the colour that reads on it, while this lives; then in their own again.
class HitInk {
public:
    HitInk(IDWriteTextLayout* tl, uint32_t pos, uint32_t len, ID2D1Brush* ink) : tl_(tl) {
        for (uint32_t p = pos; p < pos + len;) {
            Was w;
            DWRITE_TEXT_RANGE r{};
            if (FAILED(tl->GetDrawingEffect(p, &w.effect, &r)) || !r.length) break;
            const uint32_t end = std::min(r.startPosition + r.length, pos + len);
            w.range = {p, end - p};
            was_.push_back(std::move(w));
            p = end;
        }
        tl->SetDrawingEffect(ink, {pos, len});
    }
    ~HitInk() { for (auto& w : was_) tl_->SetDrawingEffect(w.effect.Get(), w.range); }
    HitInk(const HitInk&) = delete;
    HitInk& operator=(const HitInk&) = delete;

private:
    struct Was { ComPtr<IUnknown> effect; DWRITE_TEXT_RANGE range{}; };
    IDWriteTextLayout* tl_;
    std::vector<Was> was_;
};

// A line of Previewer::SayContent, not longer than somebody listens to.
inline void Say(std::vector<std::wstring>& lines, std::wstring_view t) {
    constexpr size_t kMost = 2000;
    if (lines.size() < 300) lines.push_back(t.size() > kMost ? std::wstring(t.substr(0, kMost)) + L"…" : std::wstring(t));
}

// ---------------------------------------------------------------- find bar overlay
class FindBar {
public:
    explicit FindBar(IHost& h) : host_(h) {}
    ~FindBar() { onClosed = nullptr; onChange = nullptr; Close(); }
    std::function<void()> onChange;            // query or match-case changed
    std::function<void(int dir)> onStep;       // +1 next, -1 previous
    std::function<void()> onClosed;

    void Open(const std::wstring& seed);       // shows and focuses; seed replaces the query when not empty
    void Close();
    bool IsOpen() const { return ov_ != nullptr; }
    bool Focused() const { return ov_ && field_.focused; }
    void SetFocus(bool f);
    const std::wstring& Query() const { return field_.text; }
    bool MatchCase() const { return matchCase_; }
    void SetResult(int cur, int total, bool busy, bool capped, const wchar_t* none = L"No results");
    bool WantsKey(UINT vk) const;
    bool OnKey(UINT vk, bool ctrl, bool shift);
    bool OnChar(wchar_t ch);

private:
    bool Render(ID2D1RenderTarget* rt, D2D1_SIZE_F sz);
    bool Mouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    void Changed() { if (onChange) onChange(); if (ov_) ov_->Invalidate(); }
    IHost& host_;
    std::shared_ptr<ui::Overlay> ov_;
    TextField field_;
    ui::Button case_, prev_, next_, close_;
    bool matchCase_ = false, dragField_ = false;
    int cur_ = -1, total_ = 0;
    bool busy_ = false, capped_ = false;
    const wchar_t* none_ = L"No results";
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

struct FindMatch {
    int item;        // line / block / table row (display order)
    uint32_t pos;    // char offset in the item (CSV: column)
    uint32_t len;
    bool operator<(const FindMatch& o) const { return item < o.item || (item == o.item && pos < o.pos); }
};
using SearchFn = std::function<void(std::vector<FindMatch>& out, const std::function<bool()>& stop)>;
constexpr size_t kMaxMatches = 100000;
// Naive search of q in [s, s+n) (q already folded when !matchCase). Calls hit(offset) per match;
// hit returns false to stop.
template <class F> void FindAll(const wchar_t* s, size_t n, const std::wstring& q, bool matchCase, F&& hit) {
    size_t m = q.size();
    if (!m || n < m) return;
    wchar_t q0 = q[0];
    for (size_t i = 0; i + m <= n; ++i) {
        wchar_t c = matchCase ? s[i] : Fold(s[i]);
        if (c != q0) continue;
        size_t k = 1;
        for (; k < m; ++k) if ((matchCase ? s[i + k] : Fold(s[i + k])) != q[k]) break;
        if (k == m) { if (!hit(i)) return; i += m - 1; }
    }
}

// ---------------------------------------------------------------- text loading
constexpr uint32_t kMaxChunk = 16384;   // longer lines are split into display chunks
// A bounded opening window lets the view paint before a long scan. The
// normal text window and the table index have independent final budgets.
constexpr uint64_t kFirstWindow = 128ull << 10;
constexpr uint64_t kProgressiveSize = 512ull << 10;

struct LineCheckpoint {
    uint64_t offset;
    int64_t breaks;
    bool afterCR;
};

struct TextBuf {
    std::wstring text;
    std::vector<uint32_t> starts;   // start offset of every display line (chunk); plus a sentinel = text.size()
    std::vector<uint32_t> lineNo;   // logical line number (1-based) per entry; 0 = continuation chunk.
                                    // Empty when there are no continuation chunks (then lineNo = index + 1).
    uint32_t logicalLines = 0;
    uint32_t maxLen = 0;            // longest display line in characters (tabs count as 4)
    std::wstring encoding;          // "UTF-8", "UTF-16 LE", "Windows-1252"...
    std::wstring bom;               // the byte order mark the file starts with ("EF BB BF"), empty = none
    uint64_t fileSize = 0;
    uint64_t bytesRead = 0;
    bool truncated = false;
    // Where this is in the file, for long files that are read in parts and for logs that grow.
    enum Kind { Ansi, Utf8, Utf16LE, Utf16BE } kind = Utf8;
    UINT cp = CP_ACP;               // Ansi
    uint64_t begin = 0, end = 0;    // bytes
    int64_t linesBefore = 0;        // lines before the first one here; -1 = not known
    bool splitEnd = false;          // ends in half a character, so the encoding is a guess
    std::string head, tail;         // the first bytes of the file, and the ones before `end`: is it still the same file?
    BY_HANDLE_FILE_INFORMATION source{};

    size_t Count() const { return starts.empty() ? 0 : starts.size() - 1; }
    std::wstring_view Line(size_t i) const;   // without the line break
    uint32_t LineNumber(size_t i) const { return lineNo.empty() ? uint32_t(i + 1) : lineNo[i]; }
};

enum class LoadMode { Normal, Sniff };

// Reads up to capBytes of the file, detects the encoding, decodes and builds the line index.
// fallbackCp: code page for non-UTF-8 8-bit text (CP_ACP, or 437 for .nfo). Returns false and
// sets err for binary data / IO errors. cancelled() is polled between phases.
bool LoadText(const std::wstring& path, uint64_t capBytes, LoadMode mode, UINT fallbackCp, TextBuf& out,
              std::wstring& err, const std::function<bool()>& cancelled, const struct TextPart* part = nullptr);
struct TextPart {                   // whole lines from the middle of a long file
    uint64_t from = 0, to = 0;      // bytes; to 0 = as much as fits
    bool last = false;              // the end of the file instead
    bool exact = false;             // `from` is the beginning of a line
};
void BuildLineIndex(TextBuf& b);   // (re)build starts/lineNo/maxLen from b.text
void IndexLines(TextBuf& b, size_t keep, uint32_t from, uint32_t lines);   // ... after the first `keep` display lines, which end at `from`
bool IsValidUtf8(const char* p, size_t n, bool truncated, size_t* validLen);
bool DecodeText(const char* p, size_t n, UINT cp, std::wstring& out);
size_t WholeChars(UINT cp, const char* p, size_t n);   // n, or less when a two-byte character is cut in half
// A file that got longer. More: `out` has the old text (without its first `dropped` display lines) and the new one.
enum class Growth { None, More, TooMuch, Replaced };
Growth ReadGrowth(const std::wstring& path, const TextBuf& old, uint64_t most, size_t keepChars, TextBuf& out, size_t& dropped);
int64_t CountLinesBefore(const std::wstring& path, const TextBuf& b, std::vector<LineCheckpoint>& index,
                         const std::function<bool()>& stop);
bool SameSource(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b);
// Pretty-print minified JSON (2-space indent). Returns false if the text doesn't look like JSON.
bool PrettyJson(const std::wstring& in, std::wstring& out);
// Info panel: counted once on the loading worker; TextInfo builds the "Text" section from it.
struct TextStats {
    uint64_t words = 0, chars = 0, crlf = 0, lf = 0, cr = 0, lines = 0;
    // 2.2 advanced: longest line (characters, its number), blank lines, lines with trailing spaces, lines indented by tabs /
    // by spaces / by both, and the most common step of space indentation
    uint64_t longest = 0, longestLine = 0, blank = 0, trailing = 0, tabIndent = 0, spaceIndent = 0, mixedIndent = 0;
    int indentStep = 0;
    uint64_t rows = 0;              // lines seen here
    void Add(const TextStats& next); // the text right after this one, which ends with a line break
};
// The advanced "Text details" section from the same counts.
std::wstring PartName(const TextBuf& b);   // "first 8 MB of 1.2 GB"
InfoSection TextAdvancedInfo(const TextBuf& b, const TextStats& st);
TextStats CountText(const TextBuf& b);
TextStats CountText(std::wstring_view t);
InfoSection TextInfo(const TextBuf& b, const TextStats& st, const wchar_t* kind);

// ---------------------------------------------------------------- syntax highlighting
enum TokKind : uint8_t {
    TK_Text, TK_Keyword, TK_Type, TK_Func, TK_String, TK_Number, TK_Comment, TK_Preproc,
    TK_Tag, TK_Attr, TK_Var, TK_Punct, TK_Added, TK_Removed, TK_Meta, TK_Error, TK_Warn, TK_Count
};
struct Token { uint32_t start, len; TokKind kind; };
struct LangInfo;   // opaque

const LangInfo* LangForFile(const std::wstring& ext, const std::wstring& lowerName);   // never null (Plain)
const LangInfo* LangForFence(const std::wstring& info);                                // null if unknown
const LangInfo* LangPlain();
const wchar_t* LangName(const LangInfo* l);
bool LangHighlights(const LangInfo* l);   // false for plain text
bool LangStateful(const LangInfo* l);     // tokens depend on previous lines (block comments...)
bool LangProse(const LangInfo* l);        // shown with a proportional font + word wrap
// Tokenize one line. state: in = state at line start, out = state at the next line start.
// out may be null (only advance the state).
void Tokenize(const LangInfo* l, const wchar_t* s, size_t n, uint32_t& state, std::vector<Token>* out);
D2D1_COLOR_F TokenColor(TokKind k, bool dark);

// ---------------------------------------------------------------- scroll view base
// A vertically scrolling list of variable-height items (lines, markdown blocks, table rows) that
// only ever touches the visible items. The scroll position is an anchor (item index + offset into
// it), so a 400k-line file with wrapped lines never needs the total height.
class ScrollView : public Previewer {
public:
    using Previewer::Previewer;
    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override;
    void OnResize(const RECT& contentPx) override;
    bool OnKey(UINT vk, bool ctrl, bool shift) override;
    bool WantsKey(UINT vk) override;
    bool OnChar(wchar_t ch) override;
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wParam) override;
    HCURSOR CursorAt(D2D1_POINT_2F pt) override;
    void OnTimer() override;
    void OnMenu(UINT id) override;
    void Close() override { bar_.reset(); CloseFind(); }
    void SayContent(std::vector<std::wstring>& lines) const override { for (auto [i, y] : seen_) if (i < Count()) SayItem(i, y, lines); }
    std::vector<double> SaveView() override { return {double(top_), topOff_, scrollX_}; }
    void RestoreView(const std::vector<double>& v) override {
        if (v.size() != 3 || Count() <= 0) return;
        ScrollToItem(std::clamp(int(v[0]), 0, Count() - 1), int(v[0]) < Count() ? float(v[1]) : 0.f);
        scrollX_ = float(v[2]);
        ClampX();
        host.Invalidate();
    }

protected:
    // Subclass keys (after find-bar keys, before scrolling keys). Return true if handled.
    virtual bool DocKey(UINT vk, bool ctrl, bool shift) { (void)vk; (void)ctrl; (void)shift; return false; }
    // Right-button down at pt (before the host shows the menu): keep a selection under pt, else move it.
    virtual void ContextPoint(D2D1_POINT_2F pt) { (void)pt; }
    virtual bool SelectWordAt(D2D1_POINT_2F pt) { (void)pt; return false; }
    // Find support: return a worker search over immutable data (or empty = no find in this view).
    virtual SearchFn MakeSearch(const std::wstring& q, bool matchCase) { (void)q; (void)matchCase; return {}; }
    virtual std::wstring FindSeed() { return {}; }       // short selected text to prefill the find box
    virtual void RevealMatch(const FindMatch& m);         // scrolls it into view
    virtual std::pair<float, float> MatchSpan(const FindMatch& m) { return {0.f, ItemHeight(m.item)}; }   // its top and bottom inside the item
    void OpenFind();
    void CloseFind();
    void FindStep(int dir);
    virtual int FindFrom() { return top_; }                // the item a search starts at
    void Research();                                       // re-run the current query (data/order changed)
    // Matches of an item: [first, last) pointers into matches_; IsCurrent(m) for the current one.
    std::pair<const FindMatch*, const FindMatch*> MatchesIn(int item) const;
    bool IsCurrent(const FindMatch* m) const { return curMatch_ >= 0 && m == &matches_[curMatch_]; }
    bool ItemFullyVisible(int i) { return SpanVisible(i, 0, ItemHeight(i)); }
    bool SpanVisible(int i, float top, float bottom);
    // Menu helpers: Find... and the Font size submenu.
    void AddFindItem(Menu& m);
    void AddFontMenu(Menu& m);
    void EnsureHitBrushes(ID2D1DeviceContext* dc);
    void ResetHitBrushes() { hitBrush_.Reset(); curHitBrush_.Reset(); curInk_.Reset(); }
    ComPtr<ID2D1SolidColorBrush> hitBrush_, curHitBrush_, curInk_;   // found text, the current result, its letters

    std::unique_ptr<FindBar> find_;
    std::vector<FindMatch> matches_;
    int curMatch_ = -1;
    std::shared_ptr<std::atomic<uint64_t>> searchGen_ = std::make_shared<std::atomic<uint64_t>>(0);

    virtual int Count() const = 0;
    // Small rich documents can be measured exactly. Long documents must remain virtual.
    virtual bool MeasureScrollExtent() const { return false; }
    virtual float ItemHeight(int i) = 0;                       // DIPs; may build a layout
    virtual void DrawItem(ID2D1DeviceContext* dc, int i, float y, float h) = 0;
    virtual void SayItem(int i, float y, std::vector<std::wstring>& lines) const { (void)i; (void)y; (void)lines; }   // y: where it was drawn
    virtual void BeginFrame(ID2D1DeviceContext* dc) { (void)dc; }
    virtual void EndFrame(ID2D1DeviceContext* dc) { (void)dc; }
    virtual float PadTop() const { return 8.f; }
    virtual float PadBottom() const { return 12.f; }
    virtual float ContentWidth() const { return 0.f; }         // horizontally scrollable width
    virtual float FixedLeft() const { return 0.f; }            // non-scrolling left area (gutter)
    virtual float LineStep() const { return 20.f; }
    virtual void OnWidthChanged() {}
    virtual void Zoom(int steps) { (void)steps; }              // 0 = reset
    // Text selection hooks (pt in view DIPs). Return true if the view handles selection.
    virtual bool SelectBegin(D2D1_POINT_2F pt, bool extend) { (void)pt; (void)extend; return false; }
    virtual void SelectMove(D2D1_POINT_2F pt) { (void)pt; }
    virtual void SelectEnd() {}
    virtual bool InTextArea(D2D1_POINT_2F pt) { (void)pt; return false; }

    // Helpers for subclasses
    // Source reads the active buffer, including the currently loaded part of a long file.
    std::shared_ptr<ui::Overlay> bar_;
    void InitTextBar(bool source, const bool* wrap = nullptr);
    virtual const std::wstring& SourceText() const { static const std::wstring empty; return empty; }
    virtual bool PartialSource() const { return false; }
    virtual void CopySource();
    void PublishSource(const std::wstring& text, bool partial);
    void AddTextActions(Menu& m);
    void InitView();                 // read the content size from the host
    void ResetScrollCache() { maxValid_ = false; }
    bool AtTop() const { return top_ == 0 && topOff_ <= 0 && pendingY_ >= 0; }
    bool AtBottom();
    void ToBottom();
    void FindInNew(int dropped);   // there are new lines at the end, and `dropped` ones went at the front: the open search goes on
    void ScrollBy(float dy);
    void ScrollToItem(int i, float off = 0);
    void ScrollX(float dx);
    void ClampX();
    float ItemH(int i);              // ItemHeight + paddings of the first/last item
    float ItemTopPad(int i) const { return i == 0 ? PadTop() : 0.f; }
    // Item under a view y coordinate; returns -1 if none. outTop = item's y (incl. pad).
    int ItemAtY(float y, float* outTop);
    void EnsureTimer();

    float viewW_ = 0, viewH_ = 0;    // DIPs
    int top_ = 0;                    // anchor item
    float topOff_ = 0;               // DIPs scrolled into the anchor item
    float scrollX_ = 0;
    ComPtr<ID2D1SolidColorBrush> brush_;   // general purpose, recreated after device loss

private:
    ui::Button previewBtn_, sourceBtn_, copyBtn_, wrapBtn_;
    bool sourceView_ = false, switchable_ = false;
    const bool* wrapState_ = nullptr;
    void SwitchView();
    void ComputeMax();
    void ClampBottom();
    float PosOf(int i, float off);   // DIPs for measured documents, fractional items otherwise
    void SetPos(float pos);
    bool HitVBar(D2D1_POINT_2F pt) const { return vbarShown_ && pt.x >= viewW_ - 14; }
    bool HitHBar(D2D1_POINT_2F pt) const { return hbarShown_ && pt.y >= viewH_ - 14; }

    std::vector<std::pair<int, float>> seen_;   // the items of the last frame and their y
    std::vector<float> offsets_;   // cumulative heights when bounded, otherwise use item units
    bool maxValid_ = false;
    int maxTop_ = 0; float maxOff_ = 0;
    float pendingY_ = 0, pendingX_ = 0;
    bool timerOn_ = false;
    enum class Drag { None, VBar, HBar, Select } drag_ = Drag::None;
    float dragGrab_ = 0;
    D2D1_POINT_2F lastPt_{};
    bool vbarShown_ = false, hbarShown_ = false;
    D2D1_RECT_F vthumb_{}, hthumb_{};
    int barHot_ = 0;   // the mouse is at the vertical (1) / horizontal (2) bar
};

// Small LRU-ish cache of per-item objects keyed by item index; evicts items far from the anchor.
template <class T> class ItemCache {
public:
    T* Find(int i) { auto it = m_.find(i); return it == m_.end() ? nullptr : std::addressof(it->second); }
    const T* Find(int i) const { auto it = m_.find(i); return it == m_.end() ? nullptr : std::addressof(it->second); }
    T& Put(int i, T v) { return m_[i] = std::move(v); }
    void Clear() { m_.clear(); }
    void Erase(int i) { m_.erase(i); }
    size_t Size() const { return m_.size(); }
    void Trim(int around, size_t maxItems, int keepRadius) {
        if (m_.size() <= maxItems) return;
        for (auto it = m_.begin(); it != m_.end();)
            it = (it->first < around - keepRadius || it->first > around + keepRadius) ? m_.erase(it) : std::next(it);
    }
private:
    std::unordered_map<int, T> m_;
};

} // namespace docs
} // namespace glimpse
