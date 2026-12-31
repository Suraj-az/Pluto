// Pluto - Quick Edit: CSV / TSV grid editor. Cells are edited in place (double-click, F2 or just type),
// rows and columns can be added, deleted and moved, a column can be sorted (as an undoable edit), and
// "View as text" switches to the plain-text editor on the same content. Saving keeps the delimiter, the
// quoting style, the encoding and the line endings of the original (Save as can change the delimiter).
#include "edit/edit_doc.h"
#include "edit/edit_save.h"
#include "edit/edit_quick.h"
#include <map>
#include <unordered_map>
#include <algorithm>
#include <numeric>
#include <shlwapi.h>
#include <windowsx.h>

namespace glimpse::edit {
namespace {
using namespace doc;

constexpr float kRowH = 28.f, kPad = 8.f, kMinColW = 48.f, kMaxColW = 360.f, kRowNumW = 52.f;
constexpr uint64_t kMaxCsvBytes = 64ull << 20;

struct Hit { uint32_t slot, id; };
using Hits = std::vector<Hit>;

struct Row {
    uint32_t id = 0;
    std::vector<std::wstring> cells;
    std::vector<bool> quoted; // Original field count and explicit quotes, before grid padding.

};

wchar_t DetectDelimiter(const std::wstring& t, bool tsv) {
    if (tsv) return L'\t';
    const wchar_t cand[] = {L',', L';', L'\t', L'|'};
    // Prefer separators repeated across records over a cluster of commas in one value.
    unsigned counts[50][4]{}, lines = 0;
    bool q = false;
    for (size_t i = 0; i < t.size() && i < (256u << 10) && lines < 50; ++i) {
        wchar_t c = t[i];
        if (c == L'"') q = !q;
        else if (!q && c == L'\n') ++lines;
        else if (!q) for (int k = 0; k < 4; ++k) if (c == cand[k]) ++counts[lines][k];
    }
    int best = 0;
    unsigned score = 0;
    for (int k = 0; k < 4; ++k) {
        unsigned seen = 0, consistent = 0;
        for (const auto& row : counts) {
            if (row[k]) ++seen;
            if (row[k] && row[k] == counts[0][k]) ++consistent;
        }
        unsigned s = seen * 8192 + consistent * 128 + std::min(127u, counts[0][k]);
        if (s > score) { best = k; score = s; }
    }
    return cand[best];
}

// Full RFC-4180-ish parse ('\n' line breaks; quoted fields may contain delimiters, quotes and line breaks).
bool ParseCsv(const std::wstring& t, wchar_t d, std::vector<Row>& rows, uint32_t& nextId,
              Job* job = nullptr, bool literal = false, size_t sample = 0, std::wstring* problem = nullptr,
              bool loose = false) {   // loose: a pasted 5" pipe is text, only quotes around a whole field count
    size_t i = 0, n = t.size();
    auto fail = [&](const wchar_t* reason) {
        if (problem) *problem = Format(L"Line %zu · %s", 1 + size_t(std::count(t.begin(), t.begin() + i, L'\n')), reason);
        return false;
    };
    // ReadTextFile already consumed the encoding marker.
    Row row;
    std::wstring field;
    bool any = false, afterQuote = false, atStart = true;
    size_t fields = 0;
    while (i < n) {
        if (!(i % 16384) && job && job->Cancelled()) return false;
        wchar_t c = t[i];
        if (fields >= 2000000 || row.cells.size() >= 4096) return fail(L"Grid limit reached.");
        if (afterQuote && c != d && c != L'\n') return fail(L"Unexpected character after a closing quote.");
        bool plain = literal;
        if (loose && c == L'"' && !atStart) plain = true;
        else if (loose && c == L'"') {
            size_t k = i + 1;
            while (k < n && (t[k] != L'"' || (k + 1 < n && t[k + 1] == L'"'))) k += t[k] == L'"' ? 2 : 1;
            plain = k >= n || (k + 1 < n && t[k + 1] != d && t[k + 1] != L'\n');
        }
        if (!plain && c == L'"' && !atStart) return fail(L"Quote in an unquoted field.");
        if (!plain && c == L'"') {
            row.quoted.resize(row.cells.size() + 1);
            row.quoted.back() = true;
            ++i;
            bool closed = false;
            while (i < n) {
                if (!(i % 16384) && job && job->Cancelled()) return false;
                if (t[i] == L'"') {
                    if (i + 1 < n && t[i + 1] == L'"') { field += L'"'; i += 2; continue; }
                    ++i;
                    closed = true;
                    break;
                }
                field += t[i++];
            }
            if (!closed) return fail(L"Missing closing quote.");
            afterQuote = true;
            atStart = false;
            any = true;
            continue;
        }
        if (c == d) { atStart = true; afterQuote = false; row.cells.push_back(std::move(field)); field.clear(); ++fields; any = true; ++i; continue; }
        if (c == L'\n') {
            row.cells.push_back(std::move(field));
            field.clear();
            ++fields;
            row.quoted.resize(row.cells.size()); row.id = nextId++; rows.push_back(std::move(row));
            if (sample && rows.size() >= sample) return true;
            row = Row{};
            any = false; afterQuote = false; atStart = true;
            ++i;
            continue;
        }
        field += c;
        atStart = false;
        any = true;
        ++i;
    }
    if (!row.cells.empty() && (fields >= 2000000 || row.cells.size() >= 4096)) return fail(L"Grid limit reached.");
    if (any || !field.empty() || !row.cells.empty()) { row.cells.push_back(std::move(field)); ++fields; row.quoted.resize(row.cells.size()); row.id = nextId++; rows.push_back(std::move(row)); }
    return true;
}

// Treat potential spreadsheet formulas conservatively. Only an explicit
// spreadsheet copy or the prefix choice on paste changes the text.
bool FormulaLike(const std::wstring& value) {
    size_t i = 0;
    while (i < value.size() && (iswspace(value[i]) || value[i] == 0xfeff || value[i] == 0xa0)) ++i;
    return i < value.size() && wcschr(L"=+-@＝＋－＠", value[i]) != nullptr;
}

#include "edit_csv_stream.h"

// Number with optional thousands separators / unit ("1.2 GB", "700 MB", "$1,234", "-3.5%"); false otherwise.
// comma: the decimal sign, and points separate thousands.
bool ParseNumber(const std::wstring& in, double* out, bool comma) {
    const wchar_t point = comma ? L',' : L'.', group = comma ? L'.' : L',';
    size_t i = 0, n = in.size();
    while (i < n && iswspace(in[i])) ++i;
    bool neg = false;
    if (i < n && (in[i] == L'-' || in[i] == L'+')) { neg = in[i] == L'-'; ++i; }
    if (i < n && (in[i] == L'$' || in[i] == 0x20AC || in[i] == 0xA3)) ++i;
    std::wstring num;
    int digits = 0;
    for (; i < n; ++i) {
        wchar_t c = in[i];
        if (iswdigit(c)) { num += c; ++digits; }
        else if (c == point) num += L'.';
        else if (c == group && digits) continue;
        else break;
    }
    if (!digits) return false;
    double v = _wtof(num.c_str());
    while (i < n && iswspace(in[i])) ++i;
    std::wstring unit = ToLower(in.substr(i));
    static const std::pair<const wchar_t*, double> units[] = {{L"", 1}, {L"%", 1}, {L"b", 1}, {L"kb", 1024.}, {L"mb", 1048576.},
                                                              {L"gb", 1073741824.}, {L"tb", 1099511627776.}, {L"k", 1e3}, {L"m", 1e6}};
    for (auto& u : units) if (unit == u.first) { *out = (neg ? -v : v) * u.second; return true; }
    return false;
}

class CsvEditor final : public EditorWindow {
protected:
    wchar_t Icon() const override { return ui::Icon::Grid; }

    bool OnOpen(std::wstring& err) override {
        BindText();
        struct Loaded { std::shared_ptr<TextArea> preview; bool excerpt = false; EditFileRevision revision; std::wstring issue; size_t cols = 1; TextFile f; std::vector<Row> rows; wchar_t delim = L','; uint32_t nextId = 1; };
        auto L = std::make_shared<Loaded>();
        std::wstring path = Path();
        bool tsv = Ext() == L"tsv" || Ext() == L"tab";
        double t0 = NowMs();
        RunJob(L"Opening",
            [L, path, tsv](Job& job, std::wstring& e) {
                L->revision = ReadEditFileRevision(path);
                if (L->revision.Valid() && L->revision.size > LONGLONG(kMaxCsvBytes)) {
                    if (!ReadCsvExcerpt(path, L->f.text, e) || job.Cancelled()) return false;
                    L->issue = L"Over 64 MiB. Showing the beginning only (up to 128 KiB).";
                    L->excerpt = true;
                    L->preview = std::make_shared<TextArea>();
                    L->preview->SetText(L->f.text);
                    return true;
                }
                if (!ReadTextFile(path, L->f, e, kMaxCsvBytes) || job.Cancelled()) return false;
                if (L->revision.Valid() && !L->revision.Matches(ReadEditFileRevision(path))) {
                    e = L"the source changed while reading it. Reopen the file."; return false;
                }
                L->delim = DetectDelimiter(L->f.text, tsv);
                if (!ParseCsv(L->f.text, L->delim, L->rows, L->nextId, &job, false, 0, &L->issue) || !FitsGrid(L->rows)) {
                    if (job.Cancelled()) return false;
                    if (L->issue.empty()) L->issue = L"The table exceeds two million grid cells.";
                    if (L->f.text.size() > (4u << 20) || std::count(L->f.text.begin(), L->f.text.end(), L'\n') > 100000) {
                        L->issue += L" Showing the beginning only.";
                        L->excerpt = true;
                        if (L->f.text.size() > 65536) L->f.text.resize(65536);
                        if (!L->f.text.empty() && IS_HIGH_SURROGATE(L->f.text.back())) L->f.text.pop_back();
                    }
                    L->preview = std::make_shared<TextArea>();
                    L->preview->SetText(L->f.text);
                    std::vector<Row>().swap(L->rows);
                    return true;
                }
                for (auto& r : L->rows) L->cols = std::max(L->cols, r.cells.size());
                for (auto& r : L->rows) {
                    if (job.Cancelled()) return false;
                    r.cells.resize(L->cols);
                }
                std::wstring().swap(L->f.text);
                return true;
            },
            [this, L, t0](bool ok, bool, const std::wstring& e) {
                if (!ok) { OpenFailed(e); failed_ = true; ContentReady(); return; }
                enc_ = L->f.enc;
                crlf_ = L->f.crlf;
                finalNewline_ = L->f.hadFinalNewline;
                delim_ = L->delim;
                layout_ = std::make_shared<TextLayout>(std::move(L->f.layout));
                rows_ = std::move(L->rows);
                nextId_ = L->nextId;
                if (rows_.empty()) rows_.push_back({nextId_++, {L""}});
                cols_ = L->cols;
                opened_ = L->revision;
                if (!L->issue.empty()) {
                    gridIssue_ = L->issue;
                    excerpt_ = L->excerpt;
                    text_ = std::move(L->preview);
                    BindText();
                    text_->readOnly = textMode_ = rawOnly_ = true;
                    Note(L"Couldn't open the grid. " + gridIssue_, true);
                }
                MeasureColumns();
                loaded_ = true;
                Log(L"edit.csv: %s %zu rows x %zu cols, delim '%c', quote-all %d, %.1f ms", FileName().c_str(), rows_.size(), cols_,
                    delim_ == L'\t' ? L'T' : delim_, quoteAll_ ? 1 : 0, NowMs() - t0);
                RebuildPanel();
                ContentReady();
                Invalidate();
            },
            JobFlags::Quiet);
        return true;
    }

    bool outputSettings_ = false;
    std::wstring PanelTitle() override { return paste_ ? L"Review paste" : clean_ ? L"Clean rows" : import_ ? L"Review import" : filterPanel_ ? L"Find and filter" : textMode_ ? L"CSV as text" : L"Table"; }

    void BuildPanel(Panel& p) override {
        if (!loaded_) return;
        if (paste_) { PastePanel(p); return; }
        if (import_) { ImportPanel(p); return; }
        if (clean_) { CleanupPanel(p); return; }
        if (filterPanel_) { FilterPanel(p); return; }
        if (rawOnly_) {
            if (CanReviewImport()) p.Buttons({{ui::Icon::Grid, L"Review import", [this] { InspectImport(); }}});
            p.Label(L"Read only · " + gridIssue_, false);
            p.Label(excerpt_ ? L"Search covers only this excerpt. Saving is disabled." :
                    L"Check the delimiter and quotes in Review import, or correct the source and reopen it.", false);
            p.Buttons({{ui::Icon::Search, L"Find", [this] { text_->OpenBar(1); Invalidate(); }}});
            return;
        }
        if (!textMode_) p.Segmented(L"Table tools", {{0, L"Edit"}, {0, L"Output"}}, outputSettings_, [this](int i) {
            outputSettings_ = i == 1;
            RebuildPanel();
            ShowPanelStart();
        });
        if (outputSettings_ && !textMode_) {
            p.Section(L"Save the full table");
            p.Label(Format(L"%zu rows including any header · %s · %s", rows_.size(), EncName(enc_), layout_->Name()), false);
            if (view_) p.Label(L"Save includes hidden rows. Choose Find and filter to export visible rows only.", false);
            p.Label(L"Output settings change the saved file. Review import changes how Pluto reads it.");
            if (!layout_->mixed.empty()) p.Toggle(L"Normalise mixed endings on save", normalizeEndings_, [this](bool on) {
                normalizeEndings_ = on;
                PushUndo(L"Line endings", [this, on] { normalizeEndings_ = !on; }, [this, on] { normalizeEndings_ = on; });
            });
            p.Dropdown(L"Delimiter", {L"Comma", L"Semicolon", L"Tab", L"Pipe"}, DelimIndex(delim_), [this](int i) {
                wchar_t nd = std::wstring(L",;\t|")[i], od = delim_;
                if (nd == od) return;
                delim_ = nd;
                PushUndo(L"Delimiter", [this, od] { delim_ = od; }, [this, nd] { delim_ = nd; });
                RebuildPanel();
            });
            if (literal_) p.Label(L"Literal quotes · avoid line breaks or delimiters in cells.");
            else p.Toggle(L"Quote every field", quoteAll_, [this](bool on) {
                bool o = quoteAll_;
                quoteAll_ = on;
                PushUndo(L"Quoting", [this, o] { quoteAll_ = o; }, [this, on] { quoteAll_ = on; });
            });
            p.Section(L"Separate copy");
            p.Label(view_ ? Format(L"Visible rows only · %d data rows", ViewCount() - FirstData()) :
                            L"All rows, including the header if present.", false);
            p.Buttons({{0, L"Export spreadsheet copy", [this] { ExportRows(true); }, false, !NoMatches()}});
            p.Label(L"Creates a separate file. Prefixes values starting with =, +, − or @ with an apostrophe, including negative numbers.");
            return;
        }
        if (!textMode_) {
            p.Toggle(L"First row is a header", header_, [this](bool on) { header_ = on; scrollY_ = 0; RebuildPanel(); Invalidate(); });
            p.Section(L"Find and clean");
            p.Buttons({{ui::Icon::Search, L"Find and filter", [this] { ShowFilter(); }},
                                   {0, L"Clean rows", [this] { OpenCleanup(); }}});
        }
        p.Section(L"Source");
        p.Label(Format(L"%s · %s · %s", EncName(enc_), layout_->Name(), DelimName(delim_)));
        if (CanReviewImport()) p.Buttons({{ui::Icon::Grid, L"Review import", [this] { InspectImport(); }}});
        p.Toggle(L"View as text", textMode_, [this](bool on) { SetTextMode(on); });
        if (textMode_) {
            p.Label(L"Viewing keeps your grid history. Text changes become one table edit when you switch back.");
            p.Buttons({{ui::Icon::Search, L"Find", [this] { text_->OpenBar(1); Invalidate(); }}, {0, L"Replace", [this] { text_->OpenBar(2); Invalidate(); }}});
            return;
        }
        p.Section(L"Rows");
        p.Buttons({{ui::Icon::Add, L"Above", [this] { InsertRow(Sel0().row); }, false, true, L"Insert row above"},
                   {ui::Icon::Add, L"Below", [this] { InsertRow(Sel1().row + 1); }, false, true, L"Insert row below"},
                   {ui::Icon::Delete, L"Delete", [this] { DeleteRows(); }, false, rows_.size() > 1, L"Delete row(s)"}});
        p.Buttons({{ui::Icon::Up, L"Move up", [this] { MoveRows(-1); }, false, Sel0().row > FirstData()},
                   {ui::Icon::Down, L"Move down", [this] { MoveRows(+1); }, false, Sel1().row + 1 < (int)rows_.size()}});
        p.Section(L"Columns");
        p.Buttons({{ui::Icon::Add, L"Left", [this] { InsertCol(Sel0().col); }, false, true, L"Insert column left"},
                   {ui::Icon::Add, L"Right", [this] { InsertCol(Sel1().col + 1); }, false, true, L"Insert column right"},
                   {ui::Icon::Delete, L"Delete", [this] { DeleteCols(); }, false, cols_ > 1, L"Delete column(s)"}});
        p.Section(L"Sort");
        std::vector<std::wstring> names;
        for (size_t c = 0; c < cols_; ++c) names.push_back(ColName((int)c));
        p.Dropdown(L"Column", names, std::clamp(active_.col, 0, (int)cols_ - 1), [this](int i) { active_.col = anchor_.col = i; Reveal(); RebuildPanel(); });
        int col = active_.col;
        bool number = col >= 0 && col < int(rightAlign_.size()) && rightAlign_[col];
        p.Dropdown(L"Column display", {L"Text", L"Number"}, number ? 1 : 0, [this, col](int i) {
            if (col < 0 || col >= int(cols_)) return;
            rightAlign_.resize(cols_);
            rightAlign_[col] = i == 1;
            Invalidate();
        });
        p.Buttons({{0, L"Sort A→Z", [this] { SortBy(active_.col, true); }, false, true, L"Sort ascending"},
                   {0, L"Sort Z→A", [this] { SortBy(active_.col, false); }, false, true, L"Sort descending"}});
        p.Label(L"Double-click, F2 or type to edit a cell. Enter or Tab moves to the next cell.");
    }

    // ---------------------------------------------------------------- canvas
    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!loaded_) return;
        if (import_) { DrawSample(dc, rc); return; }
        if (textMode_) { text_->Render(dc, rc); return; }
        const Theme& th = GetTheme();
        viewW_ = rc.right; viewH_ = rc.bottom;
        if (!fmt_) CreateFormats();
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);   // a document, not a picture: page background instead of the canvas grey
        ClampScroll();
        float hh = kRowH;   // sticky header strip
        int first = FirstData() + int(scrollY_ / kRowH);
        float y = hh - std::fmod((float)scrollY_, kRowH);
        float x0 = kRowNumW - scrollX_;
        float right = std::min(viewW_, x0 + colX_.back());
        Cell a = Sel0(), b = Sel1();
        dc->PushAxisAlignedClip(D2D1::RectF(kRowNumW, hh, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
        drawn_.clear();
        for (int r = first; r < ViewCount() && y < viewH_; ++r, y += kRowH) {
            drawn_.push_back({r, y});
            if (((r - FirstData()) & 1) == 1) p.FillRound(D2D1::RectF(kRowNumW, y, right, y + kRowH), 0, th.rowAlt);
            if (r >= a.row && r <= b.row)
                p.FillRound(D2D1::RectF(x0 + colX_[a.col], y, x0 + colX_[b.col + 1] - 1, y + kRowH - 1), 0, th.selection);
            DrawRow(dc, p, r, x0, y, false);
            p.FillRound(D2D1::RectF(kRowNumW, y + kRowH - 1, right, y + kRowH), 0, th.border);
        }
        float bottom = std::min(viewH_, y);
        for (size_t c = 1; c < colX_.size(); ++c) {
            float x = x0 + colX_[c];
            if (x > kRowNumW && x < viewW_) p.FillRound(D2D1::RectF(x - 1, hh, x, bottom), 0, th.border);
        }
        // selection outline
        float top = 1e9f, bot = -1e9f;
        for (auto& d : drawn_) if (d.row >= a.row && d.row <= b.row) { top = std::min(top, d.y); bot = std::max(bot, d.y + kRowH); }
        if (bot > top && !editing_) {
            D2D1_RECT_F o = D2D1::RectF(x0 + colX_[a.col] - 0.5f, top - 0.5f, x0 + colX_[b.col + 1] - 1.5f, bot - 1.5f);
            dc->DrawRectangle(o, p.Brush(th.accent), 2.f);
        }
        dc->PopAxisAlignedClip();
        // header strip: the header row, or column letters
        dc->PushAxisAlignedClip(D2D1::RectF(kRowNumW, 0, viewW_, hh), D2D1_ANTIALIAS_MODE_ALIASED);
        p.FillRound(D2D1::RectF(kRowNumW, 0, viewW_, hh), 0, th.panel);
        if (a.row <= 0 && header_) p.FillRound(D2D1::RectF(x0 + colX_[a.col], 0, x0 + colX_[b.col + 1], hh), 0, th.selection);
        if (header_) DrawRow(dc, p, 0, x0, 0, true);
        else for (size_t c = 0; c < cols_; ++c)
            p.Text(ColLetter((int)c), D2D1::RectF(x0 + colX_[c], 0, x0 + colX_[c + 1], hh), 12.f, th.textDim, 1);
        for (size_t c = 1; c < colX_.size(); ++c) { float x = x0 + colX_[c]; if (x > kRowNumW) p.FillRound(D2D1::RectF(x - 1, 0, x, hh), 0, th.border); }
        p.FillRound(D2D1::RectF(kRowNumW, hh - 1, right, hh), 0, th.border);
        if (header_ && a.row == 0 && !editing_) dc->DrawRectangle(D2D1::RectF(x0 + colX_[a.col] - 0.5f, 0.5f, x0 + colX_[b.col + 1] - 1.5f, hh - 1.5f), p.Brush(th.accent), 2.f);
        dc->PopAxisAlignedClip();
        // row numbers
        p.FillRound(D2D1::RectF(0, 0, kRowNumW, viewH_), 0, th.rowAlt);
        p.FillRound(D2D1::RectF(kRowNumW - 1, 0, kRowNumW, viewH_), 0, th.border);
        for (auto& d : drawn_) {
            bool sel = d.row >= a.row && d.row <= b.row;
            if (sel) p.FillRound(D2D1::RectF(0, d.y, kRowNumW - 1, d.y + kRowH), 0, th.selection);
            p.Text(std::to_wstring(Slot(d.row) - FirstData() + 1), D2D1::RectF(0, d.y, kRowNumW - 10, d.y + kRowH), 12.f, sel ? th.text : th.textDim, 2);
        }
        if (header_) p.Text(L"H", D2D1::RectF(0, 0, kRowNumW - 10, hh), ui::Tok::Caption, th.textDim, 2);
        // in-place editor
        if (editing_) {
            D2D1_RECT_F r = CellRect(edit_);
            if (r.bottom > r.top) {
                r.right = std::max(r.right, r.left + 140.f);
                field_.focused = true;
                field_.Draw(p, dc, DWrite(), D2D1::RectF(r.left - 2, r.top - 1, std::min(r.right + 2, viewW_ - 2), r.bottom + 1), L"");
            }
        }
    }

    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!loaded_ || import_ || clean_ || paste_) return false;
        if (NoMatches()) return true;
        if (textMode_) return text_->Mouse(msg, pt, wp);
        switch (msg) {
        case WM_MOUSEWHEEL: {
            float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
            if (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) scrollX_ -= d * 80; else scrollY_ -= d * kRowH * 3;
            Invalidate();
            return true;
        }
        case WM_LBUTTONDOWN: {
            if (editing_) {
                if (ui::InRect(CellRect(edit_), pt) || field_.Hit(pt)) { field_.MouseAt(pt, true, (wp & MK_SHIFT) != 0); Invalidate(); return true; }
                Commit();
            }
            Cell c = CellAt(pt);
            if (c.row < 0) return true;
            if (pt.x < kRowNumW) { anchor_ = {c.row, 0}; active_ = {c.row, (int)cols_ - 1}; rowDrag_ = true; }
            else { active_ = c; if (!(wp & MK_SHIFT)) anchor_ = c; rowDrag_ = false; }
            dragging_ = true;
            RebuildPanel();
            Invalidate();
            return true;
        }
        case WM_LBUTTONDBLCLK: {
            Cell c = CellAt(pt);
            if (c.row >= 0 && pt.x >= kRowNumW) { anchor_ = active_ = c; BeginEdit(nullptr); }
            return true;
        }
        case WM_MOUSEMOVE:
            if (editing_ && (wp & MK_LBUTTON)) { field_.MouseAt(pt, false, false); Invalidate(); return true; }
            if (dragging_ && (wp & MK_LBUTTON)) {
                Cell c = CellAt(D2D1::Point2F(std::max(pt.x, kRowNumW + 1), pt.y));
                if (c.row >= 0) { active_.row = c.row; if (!rowDrag_) active_.col = c.col; }
                if (pt.y > viewH_) scrollY_ += kRowH / 2;
                if (pt.y < kRowH) scrollY_ -= kRowH / 2;
                Invalidate();
                return true;
            }
            return false;
        case WM_LBUTTONUP:
            dragging_ = false;
            return true;
        case WM_RBUTTONUP: {
            const bool typing = editing_ && field_.Hit(pt);
            if (!typing) {
                Commit();
                const Cell c = CellAt(pt), a = Sel0(), b = Sel1();
                if (c.row < 0) return true;
                const bool row = pt.x < kRowNumW;
                if (c.row < a.row || c.row > b.row || (row ? a.col > 0 || b.col < (int)cols_ - 1 : c.col < a.col || c.col > b.col)) {   // beside the selection
                    anchor_ = row ? Cell{c.row, 0} : c;
                    active_ = row ? Cell{c.row, (int)cols_ - 1} : c;
                    RebuildPanel();
                }
                Invalidate();
            }
            if (const UINT vk = doc::EditMenu(Hwnd(), !typing || field_.HasSel(), true)) OnKey(vk, true, false);
            return true;
        }
        }
        return false;
    }
    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
        if (textMode_) return text_->Cursor(pt);
        if (editing_ && field_.Hit(pt)) return LoadCursor(nullptr, IDC_IBEAM);
        return nullptr;
    }

    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!loaded_ || import_ || clean_ || paste_) return false;
        if (textMode_) return text_->Key(vk, ctrl, shift);
        if (keys::Is(L"doc.find", vk, ctrl, shift)) { ShowFilter(); return true; }
        if (filterPanel_ && keys::Is(L"doc.find_next", vk, ctrl, shift)) { FindCell(false); return true; }
        if (filterPanel_ && keys::Is(L"doc.find_prev", vk, ctrl, shift)) { FindCell(true); return true; }
        if (NoMatches()) return false;
        if (editing_) {
            switch (vk) {
            case VK_ESCAPE: editing_ = false; Invalidate(); return true;
            case VK_RETURN: Commit(); Move(shift ? -1 : 1, 0, false); return true;
            case VK_TAB: Commit(); Move(0, shift ? -1 : 1, false); return true;
            case VK_UP: case VK_DOWN: Commit(); Move(vk == VK_UP ? -1 : 1, 0, false); return true;
            }
            if (ctrl && (vk == 'Z' || vk == 'Y')) {   // only this cell: back to what it held
                field_.Set(CellText(edit_.row, edit_.col));
                field_.anchor = field_.caret;
                Invalidate();
                return true;
            }
            bool changed = false;
            if (field_.Key(vk, ctrl, shift, Hwnd(), &changed)) { NoteCut(); Invalidate(); return true; }
            return !ctrl;   // printable keys: the character arrives as WM_CHAR
        }
        switch (vk) {
        case VK_LEFT: Move(0, -1, shift); return true;
        case VK_RIGHT: Move(0, 1, shift); return true;
        case VK_UP: Move(-1, 0, shift); return true;
        case VK_DOWN: Move(1, 0, shift); return true;
        case VK_TAB: Move(0, shift ? -1 : 1, false); return true;
        case VK_RETURN: Move(shift ? -1 : 1, 0, false); return true;
        case VK_PRIOR: Move(-int(viewH_ / kRowH) + 1, 0, shift); return true;
        case VK_NEXT: Move(int(viewH_ / kRowH) - 1, 0, shift); return true;
        case VK_HOME: active_ = {ctrl ? 0 : active_.row, 0}; if (!shift) anchor_ = active_; Reveal(); return true;
        case VK_END: active_ = {ctrl ? ViewCount() - 1 : active_.row, (int)cols_ - 1}; if (!shift) anchor_ = active_; Reveal(); return true;
        case VK_F2: BeginEdit(nullptr); return true;
        case VK_DELETE: case VK_BACK: ClearCells(); return true;
        }
        if (ctrl) {
            if (keys::Is(L"doc.copy", vk, ctrl, shift) || vk == VK_INSERT) { CopyCells(); return true; }
            if (keys::Is(L"doc.select_all", vk, ctrl, shift)) { anchor_ = {0, 0}; active_ = {ViewCount() - 1, (int)cols_ - 1}; Invalidate(); return true; }
            if (vk == 'X') { if (CopyCells()) ClearCells(); return true; }
            if (vk == 'V') { PasteCells(); return true; }
        }
        return false;
    }
    bool OnChar(wchar_t ch) override {
        if (!loaded_ || import_ || clean_ || paste_) return false;
        if (NoMatches()) return true;
        if (textMode_) return text_->Char(ch);
        if (ch < 0x20) return true;
        if (!editing_) { std::wstring s(1, ch); BeginEdit(&s); return true; }
        bool changed = false;
        field_.Char(ch, &changed);
        NoteCut();
        Invalidate();
        return true;
    }

    std::wstring StatusText() override {
        if (!loaded_) return {};
        if (import_) return L"Import preview · source unchanged";
        if (textMode_) return Format(L"Text view · Ln %d, Col %d", text_->Caret().line + 1, text_->Caret().col + 1);
        Cell a = Sel0(), b = Sel1();
        if (NoMatches()) return L"No matching rows";
        std::wstring s = Format(L"%s%d", ColLetter(active_.col).c_str(), Slot(active_.row) - FirstData() + 1);
        if (view_) return s + Format(L" · %d of %zu rows · Save keeps all rows", ViewCount() - FirstData(), rows_.size() - FirstData());
        if (!(a.row == b.row && a.col == b.col)) s += Format(L" · %d × %d selected", b.row - a.row + 1, b.col - a.col + 1);
        return s + Format(L" · %zu rows · %zu columns · %s", rows_.size() - FirstData(), cols_, DelimName(delim_));
    }

    std::wstring ContentText() override {
        if (!loaded_ || import_ || NoMatches()) return StatusText();
        if (textMode_) return text_->LineText(text_->Caret().line);
        const std::wstring v = CellText(active_.row, active_.col);
        return Format(L"%s%d, ", ColLetter(active_.col).c_str(), Slot(active_.row) - FirstData() + 1) + (v.empty() ? L"empty" : v);
    }

    // ---------------------------------------------------------------- saving
    std::vector<SaveFormat> SaveFormats() override {
        return {{L"CSV (comma separated)", L"csv", L"Delimiter", {L"Same as now", L"Comma", L"Semicolon", L"Pipe"}, 0},
                {L"TSV (tab separated)", L"tsv;tab"}};
    }
    int FormatForExt(const std::wstring& ext) override { return failed_ ? -1 : (ext == L"tsv" || ext == L"tab") ? 1 : 0; }
    const wchar_t* SaveBlockedReason() const override {
        if (rawOnly_) return L"Read only. Check the import options first.";
        if (paste_) return L"Finish or cancel the paste first.";
        if (clean_) return L"Finish or cancel the cleanup review first.";
        if (import_) return L"Finish or cancel the import review first.";
        return nullptr;
    }
    bool CommitTyping() override { Commit(); return true; }
    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (!loaded_ || failed_ || rawOnly_ || import_ || clean_ || paste_) { err = L"nothing to save"; return {}; }
        if (editing_) Commit();
        wchar_t d = delim_;
        if (r.format == 1) {
            if (Ext() != L"tsv" && Ext() != L"tab") d = L'\t';
        }
        else if (r.option == 1) d = L',';
        else if (r.option == 2) d = L';';
        else if (r.option == 3) d = L'|';
        else if (!r.overwrite && (Ext() == L"tsv" || Ext() == L"tab") && d == L'\t' && r.format == 0) d = L',';   // .csv from a TSV: commas
        if (textMode_ && d != delim_) { err = L"switch to table view to change the delimiter"; return {}; }
        if (LinesMoved()) {
            if (!AskOneEnding(crlf_)) { err = L"Not saved. This file needs one line ending."; return {}; }
            normalizeEndings_ = true;
            RebuildPanel();
        }
        savingDelimiter_ = d;
        auto text = textMode_ ? text_ : nullptr;
        rawSavedSame_ = std::make_shared<bool>(false);
        return [text, same = rawSavedSame_, base = textBase_, enc = enc_, crlf = crlf_, layout = layout_,
                keep = !normalizeEndings_, table = table_, cols = cols_, d, literal = literal_, quote = quoteAll_,
                newline = finalNewline_](const std::wstring& tmp, Job& job, std::wstring& e) {
            CsvWriter writer(job, e, enc, crlf, *layout, keep);
            if (!writer.Open(tmp)) return false;
            if (text) {
                // The shell holds modal input until this worker finishes. Pin the
                // document and compare in the same pass as saving the raw lines.
                size_t offset = 0;
                bool unchanged = !!base;
                auto put = [&](wchar_t ch) {
                    if (unchanged && (offset >= base->size() || (*base)[offset] != ch)) unchanged = false;
                    ++offset;
                    return writer.Put(ch);
                };
                bool first = true;
                for (auto& line : text->Lines()) {
                    if (!first && !put(L'\n')) return false;
                    first = false;
                    for (wchar_t ch : line) if (!put(ch)) return false;
                }
                *same = unchanged && offset == base->size();
            } else if (!Serialize(*table, cols, d, quote, newline, job, literal, e,
                                  [&](wchar_t ch) { return writer.Put(ch); })) return false;
            return writer.Finish();
        };
    }
    void OnSaved(const SaveRequest&) override {
        opened_ = {};
        delim_ = savingDelimiter_;
        if (textMode_) {
            if (rawSavedSame_ && *rawSavedSame_ && normalizeEndings_ == gridNormalize_) gridHistory_.MarkSaved();
            else gridHistory_.MarkDirty();
        }
        RebuildPanel();
    }
    wchar_t savingDelimiter_ = L',';
    void OnClose() override { import_.reset(); History().Clear(); gridHistory_.Clear(); textBase_.reset(); }
    void OnHistoryChanged() override {
        if (paste_) { paste_.reset(); RebuildPanel(); Note(L"Table changed. Paste again to review."); }
        if (clean_) {
            clean_.reset(); proposal_.reset(); RebuildPanel();
            Note(L"Table changed. Review cleanup again.");
        }
        if (view_) refreshNeeded_ = true;
        if (!textMode_ && loaded_ && cols_) {
            for (Cell* cell : {&anchor_, &active_}) {
                cell->col = std::clamp(cell->col, 0, int(cols_) - 1);
                cell->row = std::clamp(cell->row, 0, std::max(0, ViewCount() - 1));
            }
        }
        if (loaded_ && !textMode_ && (view_ || History().Count() <= 1)) RebuildPanel();
    }
    void OnDeviceLost() override { text_->DropDevice(); }
    void OnThemeChanged() override { text_->DropDevice(); text_->SettingsChanged(); fmt_.Reset(); }

    std::wstring TestCommand(const std::wstring& cmd) override {
        if (cmd == L"csv_read") return Format(L"readonly=%d excerpt=%d lines=%zu", rawOnly_, excerpt_, text_->LineCount());
        if (cmd == L"paste_state") {
            if (!paste_) return L"no paste";
            const auto& p = *paste_;
            return Format(L"block %zux%zu touched=%zu overwritten=%zu new=%zux%zu blank=%zu missing=%zu formulas=%zu",
                          p.height, p.width, p.touched, p.overwritten, p.extra.size(), p.columns-p.baseCols,
                          p.blanks, p.missing, p.formulas);
        }
        if (cmd.rfind(L"paste_block:", 0) == 0) {
            std::wstring data = cmd.substr(12);
            for (auto& ch : data) {
                if (ch == L'↵') ch = L'\n';
                else if (ch == L'⇥') ch = L'\t';
            }
            PasteCells(std::move(data)); return L"ok";
        }
        if (cmd == L"cleanup_state") {
            if (!proposal_) return L"no proposal";
            return Format(L"cleanup changes=%zu groups=%zu skipped=%zu history=%zu", proposal_->Count(),
                proposal_->groups, proposal_->skipped, proposal_->bytes);
        }
        if (cmd == L"filter_state") return Format(L"visible %d/%zu active %d,%d id %u bytes %zu",
            ViewCount() - FirstData(), rows_.size() - FirstData(), active_.row, active_.col,
            ViewCount() ? rows_[Slot(active_.row)].id : 0, view_ ? view_->capacity() * sizeof(Hit) : 0);
        if (cmd == L"import_state") {
            if (import_) return Format(L"sample %zu x %zu quoted %zu shorter %zu error %s", import_->sample.size(),
                                      import_->cols, import_->quoted, import_->shortRows, import_->issue.c_str());
            return Format(L"raw %d literal %d header %d encoding %s", rawOnly_, literal_, header_, EncName(enc_));
        }
        if (cmd.rfind(L"paste_cells:", 0) == 0) { PasteCells(cmd.substr(12)); return L"ok"; }
        if (cmd.rfind(L"cell:", 0) == 0) {   // cell:<row>,<col> (row 0 = first line of the file)
            int r = _wtoi(cmd.c_str() + 5), c = _wtoi(cmd.c_str() + cmd.find(L',') + 1);
            anchor_ = active_ = {std::clamp(r, 0, std::max(0, ViewCount() - 1)), std::clamp(c, 0, (int)cols_ - 1)};
            RebuildPanel();
            Invalidate();
            return L"ok";
        }
        if (cmd.rfind(L"expect:cell:", 0) == 0) {   // expect:cell:r,c=value
            std::wstring a = cmd.substr(12);
            size_t eq = a.find(L'=');
            int r = _wtoi(a.c_str()), c = _wtoi(a.c_str() + a.find(L',') + 1);
            std::wstring want = eq == std::wstring::npos ? L"" : a.substr(eq + 1), got = CellText(r, c);
            return (got == want ? L"PASS cell = " : L"FAIL cell = ") + got;
        }
        if (cmd.rfind(L"expect:size=", 0) == 0) {   // expect:size=<rows>x<cols>
            std::wstring want = cmd.substr(12), got = Format(L"%zux%zu", rows_.size(), cols_);
            return (got == want ? L"PASS size " : L"FAIL size ") + got;
        }
        if (cmd == L"info") return Format(L"%zu rows x %zu cols, active %d,%d, delim %s, text mode %d", rows_.size(), cols_, active_.row, active_.col,
                                          DelimName(delim_), textMode_ ? 1 : 0);
        return L"unknown command " + cmd;
    }

private:
    struct Cell { int row = 0, col = 0; };
    struct Drawn { int row; float y; };

    int FirstData() const { return header_ ? 1 : 0; }
    Cell Sel0() const { return {std::min(anchor_.row, active_.row), std::min(anchor_.col, active_.col)}; }
    Cell Sel1() const { return {std::max(anchor_.row, active_.row), std::max(anchor_.col, active_.col)}; }
    static int DelimIndex(wchar_t d) { return d == L';' ? 1 : d == L'\t' ? 2 : d == L'|' ? 3 : 0; }
    static const wchar_t* DelimName(wchar_t d) { return d == L';' ? L"Semicolon" : d == L'\t' ? L"Tab" : d == L'|' ? L"Pipe" : L"Comma"; }
    static std::wstring ColLetter(int c) {
        std::wstring s;
        for (++c; c > 0; c = (c - 1) / 26) s.insert(s.begin(), wchar_t(L'A' + (c - 1) % 26));
        return s;
    }
    std::wstring ColName(int c) const {
        std::wstring h = header_ && !rows_.empty() ? CellText(0, c) : L"";
        return h.empty() ? L"Column " + ColLetter(c) : ColLetter(c) + L" · " + h.substr(0, 30);
    }
    std::wstring CellText(int r, int c) const {
        if (r < 0 || r >= ViewCount() || c < 0 || c >= int(cols_)) return {};
        return rows_[Slot(r)].cells[c];
    }
    void SetCellRaw(int r, int c, const std::wstring& v) {
        auto& cells = rows_[r].cells;
        if ((int)cells.size() <= c) cells.resize(c + 1);
        cells[c] = v;
    }
    static bool FitsGrid(const std::vector<Row>& rows) {
        size_t width = 1;
        for (const Row& row : rows) width = std::max(width, row.cells.size());
        return rows.size() <= 2000000 / width;
    }
#include "edit_csv_import_ui.h"
#include "edit_csv_filter_ui.h"
#include "edit_csv_cleanup_ui.h"

    void CreateFormats() {
        const Theme& th = GetTheme();
        auto mk = [&](ComPtr<IDWriteTextFormat>& f, DWRITE_FONT_WEIGHT w) {
            f.Reset();
            DWrite()->CreateTextFormat(th.uiFont, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, ui::Tok::Body, L"", &f);
            if (!f) return;
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            DWrite()->CreateEllipsisTrimmingSign(f.Get(), &ell);
            f->SetTrimming(&tr, ell.Get());
        };
        mk(fmt_, DWRITE_FONT_WEIGHT_NORMAL);
        mk(bold_, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    }

    void MeasureColumns() {
        if (!fmt_) CreateFormats();
        widths_.assign(cols_, 0.f);
        size_t sample = std::min<size_t>(rows_.size(), 300);
        for (size_t c = 0; c < cols_; ++c) {
            size_t longest = 0, at = 0;
            for (size_t r = 0; r < sample; ++r) if (rows_[r].cells[c].size() > longest) { longest = rows_[r].cells[c].size(); at = r; }
            float w = kMinColW;
            for (size_t r : {size_t(0), at}) {
                const std::wstring& s = rows_[r].cells[c];
                if (s.empty() || !fmt_) continue;
                ComPtr<IDWriteTextLayout> tl;
                DWrite()->CreateTextLayout(s.c_str(), (UINT32)std::min<size_t>(s.size(), 200), r == 0 ? bold_.Get() : fmt_.Get(), 10000, 100, &tl);
                DWRITE_TEXT_METRICS m{};
                if (tl) tl->GetMetrics(&m);
                w = std::max(w, m.widthIncludingTrailingWhitespace + kPad * 2 + 16);
            }
            widths_[c] = std::min(std::ceil(w), kMaxColW);
        }
        Columns();
    }
    void Columns() {
        if (rightAlign_.size() != cols_) rightAlign_.clear();
        widths_.resize(cols_, 110.f);
        colX_.assign(1, 0.f);
        for (float w : widths_) colX_.push_back(colX_.back() + w);
    }

    void DrawRow(ID2D1DeviceContext* dc, ui::Painter& p, int r, float x0, float y, bool header) {
        const Theme& th = GetTheme();
        for (size_t c = 0; c < cols_; ++c) {
            float cx = x0 + colX_[c], cw = colX_[c + 1] - colX_[c];
            if (cx + cw < kRowNumW || cx > viewW_) continue;
            const std::wstring& s = rows_[Slot(r)].cells[c];
            if (s.empty() || (editing_ && edit_.row == r && edit_.col == (int)c)) continue;
            std::wstring shown = s.size() > 500 ? s.substr(0, 500) : s;
            for (auto& ch : shown) if (ch == L'\n' || ch == L'\r') ch = 0x21B5;
            bool num = !header && c < rightAlign_.size() && rightAlign_[c];
            IDWriteTextFormat* f = header ? bold_.Get() : fmt_.Get();
            if (!f) continue;
            f->SetTextAlignment(num ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
            dc->DrawText(shown.c_str(), (UINT32)shown.size(), f, D2D1::RectF(cx + kPad, y, cx + cw - kPad, y + kRowH), p.Brush(th.text),
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (bold_) bold_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        if (fmt_) fmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    void ClampScroll() {
        double maxY = std::max(0.0, (ViewCount() - FirstData()) * (double)kRowH - (viewH_ - kRowH) + kRowH);
        scrollY_ = std::clamp(scrollY_, 0.0, maxY);
        scrollX_ = std::clamp(scrollX_, 0.f, std::max(0.f, colX_.back() - (viewW_ - kRowNumW) + 20));
    }
    Cell CellAt(D2D1_POINT_2F pt) const {
        int c = 0;
        float x = pt.x - kRowNumW + scrollX_;
        while (c + 1 < (int)cols_ && x >= colX_[c + 1]) ++c;
        if (pt.y < kRowH) return header_ ? Cell{0, c} : Cell{-1, c};
        int r = FirstData() + int((pt.y - kRowH + scrollY_) / kRowH);
        if (r >= ViewCount()) r = ViewCount() - 1;
        return {r, c};
    }
    D2D1_RECT_F CellRect(Cell c) const {
        float x = kRowNumW - scrollX_ + colX_[c.col], w = colX_[c.col + 1] - colX_[c.col];
        float y = header_ && c.row == 0 ? 0.f : kRowH + float((c.row - FirstData()) * (double)kRowH - scrollY_);
        if (!(header_ && c.row == 0) && y < kRowH - 1) return D2D1::RectF(0, 0, 0, 0);
        return D2D1::RectF(x, y, x + w, y + kRowH);
    }
    void Reveal() {
        if (!(header_ && active_.row == 0)) {
            double y = (active_.row - FirstData()) * (double)kRowH;
            if (y < scrollY_) scrollY_ = y;
            if (y + kRowH > scrollY_ + viewH_ - kRowH) scrollY_ = y + kRowH - (viewH_ - kRowH);
        }
        float x = colX_[active_.col], x2 = colX_[active_.col + 1];
        if (x < scrollX_) scrollX_ = x;
        if (x2 > scrollX_ + viewW_ - kRowNumW) scrollX_ = x2 - (viewW_ - kRowNumW);
        RebuildPanel();
        Invalidate();
    }
    void Move(int dr, int dc, bool extend) {
        active_.row = std::clamp(active_.row + dr, 0, ViewCount() - 1);
        active_.col = std::clamp(active_.col + dc, 0, (int)cols_ - 1);
        if (!extend) anchor_ = active_;
        Reveal();
    }

    // ---------------------------------------------------------------- edits (all undoable)
    void BeginEdit(const std::wstring* initial) {
        if (NoMatches()) return;
        if (!initial && rows_[Slot(active_.row)].cells[active_.col].size() > 100000) {
            Note(L"This value is too long for the cell editor. Use View as text.", true); return;
        }
        edit_ = active_;
        anchor_ = active_;
        editing_ = true;
        field_.maxLen = 100000;
        if (initial) { field_.Set(*initial); field_.anchor = field_.caret; }   // typed over the cell: keep typing
        else field_.Set(CellText(edit_.row, edit_.col));                       // F2 / double-click: all selected
        Reveal();
    }
    void NoteCut() {
        if (!field_.cut) return;
        field_.cut = false;
        Note(L"A cell holds 100,000 characters here. The rest was left out. Use View as text for more.", true);
    }
    // Mixed line endings go by line number: do the lines still have theirs?
    bool LinesMoved() const {
        if (normalizeEndings_ || layout_->mixed.empty()) return false;
        if (textMode_) return BreaksMoved(*layout_, text_->Lines());
        size_t breaks = rows_.size() - (finalNewline_ ? 0 : 1);
        for (size_t i = 0; i < rows_.size(); ++i) {
            if (rows_[i].id != i + 1) return true;
            for (const auto& s : rows_[i].cells) breaks += std::count(s.begin(), s.end(), L'\n');
        }
        return linesMoved_ || breaks != layout_->mixed.size();
    }
    void Commit() {
        if (!editing_) return;
        editing_ = false;
        int r = Slot(edit_.row), c = edit_.col;
        std::wstring nv = field_.text, ov = CellText(edit_.row, c);
        if (nv == ov) { Invalidate(); return; }
        SetCellRaw(r, c, nv);
        if (r == 0 || widths_[c] < kMaxColW) MeasureColumns();
        PushUndo(L"Edit cell", [this, r, c, ov] { SetCellRaw(r, c, ov); }, [this, r, c, nv] { SetCellRaw(r, c, nv); });
        Invalidate();
    }
    struct CellChange { int r, c; std::wstring before, after; };
    void ApplyChanges(const std::wstring& label, std::vector<CellChange> ch) {
        if (ch.empty()) return;
        for (auto& x : ch) { x.r = Slot(x.r); SetCellRaw(x.r, x.c, x.after); }
        auto shared = std::make_shared<std::vector<CellChange>>(std::move(ch));
        PushUndo(label, [this, shared] { for (auto& x : *shared) SetCellRaw(x.r, x.c, x.before); },
                        [this, shared] { for (auto& x : *shared) SetCellRaw(x.r, x.c, x.after); });
        Invalidate();
    }
    void ClearCells() {
        Cell a = Sel0(), b = Sel1();
        std::vector<CellChange> ch;
        for (int r = a.row; r <= b.row; ++r)
            for (int c = a.col; c <= b.col; ++c)
                if (!CellText(r, c).empty()) ch.push_back({r, c, CellText(r, c), L""});
        ApplyChanges(L"Clear cells", std::move(ch));
    }
    bool CopyCells() {
        Cell a = Sel0(), b = Sel1();
        std::wstring out;
        for (int r = a.row; r <= b.row; ++r) {
            for (int c = a.col; c <= b.col; ++c) {
                std::wstring s = CellText(r, c);
                if (s.find_first_of(L"\t\n\r\"") != std::wstring::npos) {
                    out += L'"';
                    for (wchar_t ch : s) { if (ch == L'"') out += ch; out += ch; }
                    out += L'"';
                } else out += s;
                if (c < b.col) out += L'\t';
            }
            if (r < b.row) out += L'\n';
        }
        if (!CopyToClipboard(Hwnd(), out)) {
            Note(L"Couldn't copy the selected cells. Try again.", true);
            return false;
        }
        Note(Format(L"Copied %d × %d cells", b.row - a.row + 1, b.col - a.col + 1));
        return true;
    }
#include "edit_csv_paste_ui.h"

    void InsertRow(int at) {
        if (editing_) Commit();
        at = std::clamp(at, FirstData(), (int)rows_.size());
        Row row{nextId_++, std::vector<std::wstring>(cols_)};
        auto doIt = [this, at, row] { rows_.insert(rows_.begin() + at, row); anchor_ = active_ = {at, active_.col}; };
        doIt();
        RecordStructure(L"Insert row", [this, at] { rows_.erase(rows_.begin() + at); anchor_ = active_ = {std::max(0, at - 1), active_.col}; }, doIt);
        Reveal();
    }
    void DeleteRows() {
        if (editing_) Commit();
        Cell a = Sel0(), b = Sel1();
        int r0 = a.row, r1 = b.row;
        if (r1 - r0 + 1 >= (int)rows_.size()) { Note(L"A table needs at least one row"); return; }
        auto removed = std::make_shared<std::vector<Row>>(rows_.begin() + r0, rows_.begin() + r1 + 1);
        auto doIt = [this, r0, r1] { rows_.erase(rows_.begin() + r0, rows_.begin() + r1 + 1); int r = std::min(r0, (int)rows_.size() - 1); anchor_ = active_ = {r, active_.col}; };
        doIt();
        RecordStructure(r1 > r0 ? L"Delete rows" : L"Delete row",
                 [this, r0, removed] { rows_.insert(rows_.begin() + r0, removed->begin(), removed->end()); anchor_ = {r0, 0}; active_ = {r0 + (int)removed->size() - 1, (int)cols_ - 1}; },
                 doIt);
        Reveal();
    }
    void MoveRows(int dir) {
        if (editing_) Commit();
        Cell a = Sel0(), b = Sel1();
        int r0 = a.row, r1 = b.row;
        if ((dir < 0 && r0 <= FirstData()) || (dir > 0 && r1 + 1 >= (int)rows_.size())) return;
        auto doIt = [this, r0, r1, dir] {
            if (dir < 0) std::rotate(rows_.begin() + r0 - 1, rows_.begin() + r0, rows_.begin() + r1 + 1);
            else std::rotate(rows_.begin() + r0, rows_.begin() + r1 + 1, rows_.begin() + r1 + 2);
            anchor_.row = r0 + dir; active_.row = r1 + dir;
        };
        // simple and obviously right: snapshot the affected window
        int lo = dir < 0 ? r0 - 1 : r0, hi = dir < 0 ? r1 : r1 + 1;
        auto before = std::make_shared<std::vector<Row>>(rows_.begin() + lo, rows_.begin() + hi + 1);
        doIt();
        auto after = std::make_shared<std::vector<Row>>(rows_.begin() + lo, rows_.begin() + hi + 1);
        RecordStructure(dir < 0 ? L"Move rows up" : L"Move rows down",
                 [this, lo, before, r0, r1] { std::copy(before->begin(), before->end(), rows_.begin() + lo); anchor_.row = r0; active_.row = r1; },
                 [this, lo, after, r0, r1, dir] { std::copy(after->begin(), after->end(), rows_.begin() + lo); anchor_.row = r0 + dir; active_.row = r1 + dir; });
        Reveal();
    }
    void InsertCol(int at) {
        if (editing_) Commit();
        at = std::clamp(at, 0, (int)cols_);
        auto doIt = [this, at] {
            for (auto& r : rows_) {
                r.cells.insert(r.cells.begin() + at, L"");
                if (!r.quoted.empty() && at <= int(r.quoted.size())) r.quoted.insert(r.quoted.begin() + at, false);
            }
            ++cols_;
            widths_.insert(widths_.begin() + at, 110.f);
            Columns();
            anchor_ = active_ = {active_.row, at};
        };
        auto undo = [this, at] {
            for (auto& r : rows_) {
                r.cells.erase(r.cells.begin() + at);
                if (at < int(r.quoted.size())) r.quoted.erase(r.quoted.begin() + at);
            }
            --cols_;
            widths_.erase(widths_.begin() + at);
            Columns();
            anchor_ = active_ = {active_.row, std::max(0, at - 1)};
        };
        doIt();
        RecordStructure(L"Insert column", undo, doIt);
        Reveal();
    }
    void DeleteCols() {
        if (editing_) Commit();
        Cell a = Sel0(), b = Sel1();
        int c0 = a.col, c1 = b.col;
        if (c1 - c0 + 1 >= (int)cols_) { Note(L"A table needs at least one column"); return; }
        auto data = std::make_shared<std::vector<std::vector<std::wstring>>>();
        for (auto& r : rows_) data->emplace_back(r.cells.begin() + c0, r.cells.begin() + c1 + 1);
        auto quoting = std::make_shared<std::vector<std::vector<bool>>>();
        for (const auto& r : rows_) quoting->push_back(r.quoted);
        auto ws = std::make_shared<std::vector<float>>(widths_.begin() + c0, widths_.begin() + c1 + 1);
        auto doIt = [this, c0, c1] {
            for (auto& r : rows_) {
                r.cells.erase(r.cells.begin() + c0, r.cells.begin() + c1 + 1);
                if (c0 < int(r.quoted.size())) {
                    r.quoted.erase(r.quoted.begin() + c0, r.quoted.begin() + std::min(c1 + 1, int(r.quoted.size())));
                    if (r.quoted.empty()) r.quoted.push_back(false);
                }
            }
            cols_ -= c1 - c0 + 1;
            widths_.erase(widths_.begin() + c0, widths_.begin() + c1 + 1);
            Columns();
            anchor_ = active_ = {active_.row, std::min(c0, (int)cols_ - 1)};
        };
        doIt();
        RecordStructure(c1 > c0 ? L"Delete columns" : L"Delete column",
                 [this, c0, data, ws, quoting] {
                     for (size_t i = 0; i < rows_.size(); ++i) rows_[i].quoted = (*quoting)[i];
                     for (size_t i = 0; i < rows_.size(); ++i) rows_[i].cells.insert(rows_[i].cells.begin() + c0, (*data)[i].begin(), (*data)[i].end());
                     cols_ += ws->size();
                     widths_.insert(widths_.begin() + c0, ws->begin(), ws->end());
                     Columns();
                 },
                 doIt);
        Reveal();
    }
    struct SortOrder {
        // A cycle of n rows needs n-1 swaps. Undo walks the same swaps backwards.
        std::vector<std::pair<uint32_t, uint32_t>> swaps;
        bool numeric = false;
    };
    void ApplyOrder(const SortOrder& order, bool reverse) {
        if (view_) { active_.row = Slot(active_.row); anchor_.row = Slot(anchor_.row); }
        auto apply = [&](auto pair) {
            const auto [i, j] = pair;
            std::swap(rows_[i], rows_[j]);
            for (Cell* c : {&anchor_, &active_}) {
                if (c->row == int(i)) c->row = int(j);
                else if (c->row == int(j)) c->row = int(i);
            }
        };
        if (reverse) std::for_each(order.swaps.rbegin(), order.swaps.rend(), apply);
        else std::for_each(order.swaps.begin(), order.swaps.end(), apply);
        if (view_) {
            for (auto& hit : *view_) hit.id = rows_[hit.slot].id;
            for (Cell* cell : {&active_, &anchor_}) {
                auto it = std::lower_bound(view_->begin(), view_->end(), uint32_t(cell->row),
                                           [](const Hit& h, uint32_t slot) { return h.slot < slot; });
                cell->row = it == view_->end() ? 0 : int(it - view_->begin());
            }
        }
        Reveal();
        Invalidate();
    }
    void SortBy(int col, bool asc) {
        if (JobRunning() || textMode_) return;
        if (editing_) Commit();
        if (col < 0 || col >= (int)cols_) return;
        const int from = FirstData();
        if (ViewCount() <= from + 1) return;
        auto result = std::make_shared<SortOrder>();
        RunJob(L"Sorting rows", [table = table_, view = view_, col, from, asc, result, d = delim_](Job& job, std::wstring&) {
            const auto& rows = *table;
            auto slot = [&](uint32_t i) { return view ? (*view)[i].slot : i; };
            size_t count = view ? view->size() : rows.size();
            std::vector<uint32_t> order(count - from);
            std::iota(order.begin(), order.end(), uint32_t(from));
            std::vector<double> numbers(count);
            // Where semicolons separate the fields, 1,5 is one and a half, unless the column writes 1,234.5 or 1,234,567.
            bool comma = d == L';';
            if (comma) for (auto r : order) {
                const auto& s = rows[slot(r)].cells[col];
                const size_t at = s.find(L',');
                if (at != s.npos && s.find_first_of(L",.", at + 1) != s.npos) { comma = false; break; }
            }
            if (comma) comma = std::any_of(order.begin(), order.end(), [&](uint32_t r) { return rows[slot(r)].cells[col].find(L',') != std::wstring::npos; });
            bool numeric = true, any = false;
            for (auto r : order) {
                if (!(r % 256) && job.Cancelled()) return false;
                const auto& s = rows[slot(r)].cells[col];
                if (s.empty()) continue;
                any = true;
                if (!ParseNumber(s, &numbers[r], comma)) { numeric = false; break; }
            }
            result->numeric = numeric = numeric && any;
            // Sort only indexes. Cancel by unwinding this worker-local array, never by
            // changing the comparator order while stable_sort is running.
            struct CancelSort {};
            unsigned comparisons = 0;
            try {
                std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
                    if (!(++comparisons % 4096) && job.Cancelled()) throw CancelSort{};
                    const auto& sa = rows[slot(a)].cells[col];
                    const auto& sb = rows[slot(b)].cells[col];
                    if (sa.empty() != sb.empty()) return sb.empty();
                    if (sa.empty()) return false;
                    int c = numeric ? (numbers[a] < numbers[b] ? -1 : numbers[a] > numbers[b] ? 1 : 0)
                                    : StrCmpLogicalW(sa.c_str(), sb.c_str());
                    return asc ? c < 0 : c > 0;
                });
            } catch (const CancelSort&) { return false; }
            for (uint32_t i = uint32_t(from); i < count; ++i) {
                if (!(i % 256) && job.Cancelled()) return false;
                uint32_t j = i;
                while (order[j - from] != i) {
                    uint32_t next = order[j - from];
                    result->swaps.emplace_back(slot(j), slot(next));
                    order[j - from] = j;
                    j = next;
                }
                order[j - from] = j;
            }
            return !job.Cancelled();
        }, [this, result, col, asc](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(err.empty() ? L"Couldn't sort the table." : err, true); return; }
            if (result->swaps.empty()) { NoteInfo(L"Already sorted"); return; }
            const auto name = ColName(col);
            RecordStructure(Format(L"Sort by %s", name.c_str()),
                     [this, result] { ApplyOrder(*result, true); },
                     [this, result] { ApplyOrder(*result, false); }, {},
                     result->swaps.capacity() * sizeof(result->swaps.front()));
            ApplyOrder(*result, false);
            Note(Format(L"Sorted by %s (%s, %s)", name.c_str(), asc ? L"A→Z" : L"Z→A", result->numeric ? L"numbers" : L"text"));
        });
    }

    // The text area has its own history. Never execute its callbacks on the
    // hidden grid or discard grid history simply because someone searched.
    void SetTextMode(bool on) {
        if (on == textMode_ || JobRunning()) return;
        if (editing_) Commit();
        if (on) {
            auto raw = std::make_shared<std::wstring>();
            auto area = std::make_shared<TextArea>();
            RunJob(L"Preparing text", [table = table_, area, raw, cols = cols_, d = delim_,
                                       quote = quoteAll_, newline = finalNewline_, literal = literal_](Job& job, std::wstring& err) {
                size_t lines = 1;
                if (!Serialize(*table, cols, d, quote, newline, job, literal, err, [&](wchar_t ch) {
                    if (ch == L'\n') ++lines;
                    if (raw->size() >= (32u << 20) || lines > 500000) {
                        err = L"Too large for a second editable view. Use the grid or open the saved file in a text viewer.";
                        return false;
                    }
                    *raw += ch;
                    return raw->size() % 32768 || !job.Cancelled();
                })) return false;
                area->SetText(*raw);
                return !job.Cancelled();
            }, [this, raw, area](bool ok, bool cancelled, const std::wstring& err) {
                if (ok) {
                    text_ = area;
                    BindText();
                    textBase_ = raw;
                    gridNormalize_ = normalizeEndings_;
                    gridHistory_ = std::move(History());
                    History().Clear();
                    if (gridHistory_.Dirty()) History().MarkDirty();
                    textMode_ = true;
                } else if (!cancelled) Note(err.empty() ? L"Couldn't open the text view." : err, true);
                RebuildPanel();
                Invalidate();
            });
            return;
        }
        const bool dirty = Dirty();
        struct Grid {
            std::vector<Row> rows;
            size_t cols = 1, bytes = 0;
            uint32_t next = 1;
            bool newline = false, normalize = false, unchanged = false, moved = false;
            Cell anchor{}, active{};
        };
        auto grid = std::make_shared<Grid>();
        grid->normalize = normalizeEndings_;
        RunJob(L"Reading table", [grid, area = text_, base = textBase_, table = table_, d = delim_, literal = literal_, layout = layout_](Job& job, std::wstring& err) {
            std::wstring raw = area->GetText();
            if (job.Cancelled()) return false;
            if (base && raw == *base) { grid->unchanged = true; return true; }
            auto& rows = grid->rows;
            if (!ParseCsv(raw, d, rows, grid->next, &job, literal) || !FitsGrid(rows)) {
                err = L"Check field quotes or reduce the table size before switching views.";
                return false;
            }
            grid->newline = !raw.empty() && raw.back() == L'\n';
            grid->moved = BreaksMoved(*layout, area->Lines());
            if (rows.empty()) rows.push_back({grid->next++, {L""}});
            for (const auto& r : rows) grid->cols = std::max(grid->cols, r.cells.size());
            for (auto& r : rows) {
                if (job.Cancelled()) return false;
                r.cells.resize(grid->cols);
            }
            auto footprint = [](const std::vector<Row>& list) {
                size_t total = list.capacity() * sizeof(Row);
                for (const auto& r : list) {
                    total += r.cells.capacity() * sizeof(std::wstring) + r.quoted.capacity() / 8;
                    for (const auto& field : r.cells) total += field.capacity() * sizeof(wchar_t);
                }
                return total;
            };
            grid->bytes = std::max(footprint(*table), footprint(rows));
            return true;
        }, [this, grid, dirty](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) {
                if (!cancelled) Note(err.empty() ? L"Couldn't read the edited table." : err, true);
                RebuildPanel();
                return;
            }
            if (grid->unchanged) {
                History() = std::move(gridHistory_);
                if (normalizeEndings_ != gridNormalize_) {
                    PushUndo(L"Line endings", [this, v = gridNormalize_] { normalizeEndings_ = v; },
                             [this, v = normalizeEndings_] { normalizeEndings_ = v; });
                }
                ReturnToGrid(dirty);
                return;
            }
            const bool keep = grid->bytes <= (32u << 20);
            if (!keep && Ask(L"Apply large text changes?",
                L"This table is too large to keep a second version for Undo. Applying clears earlier history. Cancel to continue in text view.",
                {L"&Apply changes"}, L"", nullptr, -1) != 0) {
                RebuildPanel();
                return;
            }
            // One reversible swap bridges all text edits. Each stack stays
            // usable only with the row layout its callbacks were created for.
            History() = std::move(gridHistory_);
            normalizeEndings_ = gridNormalize_;
            auto exchange = [this, grid] {
                rows_.swap(grid->rows);
                std::swap(cols_, grid->cols);
                rightAlign_.clear();
                std::swap(nextId_, grid->next);
                std::swap(finalNewline_, grid->newline);
                std::swap(normalizeEndings_, grid->normalize);
                std::swap(linesMoved_, grid->moved);
                std::swap(anchor_, grid->anchor);
                std::swap(active_, grid->active);
                MeasureColumns();
                Reveal();
            };
            if (keep) RecordStructure(L"Apply raw CSV edits", exchange, exchange, {}, grid->bytes);
            else History().Clear();
            exchange();
            ReturnToGrid(dirty);
        });
    }
    void ReturnToGrid(bool dirty) {
        if (!dirty) History().MarkSaved();
        else if (!History().Dirty()) History().MarkDirty();
        UpdateTitle();
        textMode_ = false;
        text_ = std::make_shared<TextArea>();
        BindText();
        textBase_.reset();
        RebuildPanel();
        Invalidate();
    }
    // Modal sort/save work reads a pinned table. The shell suppresses input
    // until completion, and a closing window cannot destroy the worker's data.
    std::shared_ptr<std::vector<Row>> table_ = std::make_shared<std::vector<Row>>();
    std::vector<Row>& rows_ = *table_;
    UndoStack gridHistory_;
    bool gridNormalize_ = false;
    size_t cols_ = 1;
    uint32_t nextId_ = 1;
    std::vector<float> widths_, colX_{0.f, 110.f};
    bool header_ = true, quoteAll_ = false, finalNewline_ = true, loaded_ = false, failed_ = false;
    wchar_t delim_ = L',';
    Enc enc_ = Enc::Utf8;
    std::shared_ptr<TextLayout> layout_;
    bool normalizeEndings_ = false, crlf_ = true, linesMoved_ = false;
    Cell anchor_, active_, edit_;
    bool editing_ = false, dragging_ = false, rowDrag_ = false, textMode_ = false;
    TextField field_;
    std::shared_ptr<TextArea> text_ = std::make_shared<TextArea>();
    std::shared_ptr<std::wstring> textBase_;
    std::shared_ptr<bool> rawSavedSame_;
    bool excerpt_ = false;
    void BindText() {
        text_->win = this;
        text_->wrap = false;
        text_->onViewChanged = [this] { Invalidate(); };
    }
    float viewW_ = 100, viewH_ = 100, scrollX_ = 0;
    double scrollY_ = 0;
    ComPtr<IDWriteTextFormat> fmt_, bold_;
    std::vector<Drawn> drawn_;
};

bool MatchCsv(const FileInfo& f) { return f.content != FileInfo::Content::Transport && !f.isDir && (f.ext == L"csv" || f.ext == L"tsv" || f.ext == L"tab"); }

} // namespace

void RegisterCsvEditor() {
    RegisterEditor({L"edit.csv", L"Markdown & CSV", L"csv tsv tab",
                    L"Review import, filter, clean, deduplicate and export visible rows. Keep leading zeros, edit cells in place, add / delete / move rows, add / delete columns, sort by a column, "
                    L"copy / paste cells (tab-separated, works with Excel), View as text; keeps delimiter, quoting, encoding "
                    L"and line endings (Save a copy can switch to comma / semicolon / tab / pipe).",
                    MatchCsv, [](const EditorContext& c) { return Launch(std::make_unique<CsvEditor>(), c); }});
}

} // namespace glimpse::edit
