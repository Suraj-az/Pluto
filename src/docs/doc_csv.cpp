// CSV / TSV previewer: aligned table with a sticky bold header row, row numbers, grid lines,
// column widths measured from a sample, quoted record indexing, horizontal + vertical scrolling.
#include "doc_common.h"
#include <algorithm>
#if defined(_M_X64)
#include <bit>
#include <emmintrin.h>
#endif
#include <cmath>
#include <shlwapi.h>

namespace glimpse {
namespace docs {
namespace {

// Keep one immutable, bounded byte snapshot and offsets into it. This
// avoids millions of allocations, disk faults from a mapped input during
// paint, and mixing a replaced file with already measured rows.
using CsvRow = std::vector<std::wstring>;
constexpr size_t kMaxCsvColumns = 4096, kMaxRecordBytes = 2u << 20;
struct CsvIndex {
    struct Span { uint32_t from, to; };
    std::vector<Span> spans;
    std::unique_ptr<char[]> raw;
    size_t cols = 0, sourceEnd = 0;
    UINT codePage = CP_UTF8;
    bool limited = false;
    std::wstring error;

    bool Build(const std::wstring& path, const TextBuf& sample, wchar_t delim,
               size_t skip, const std::function<bool()>& stop) {
        constexpr size_t budget = 96u << 20, block = 256u << 10;
        constexpr size_t maxRecords = 2'000'001;
        struct Input {
            HANDLE h;
            ~Input() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
        } input{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
        auto unchanged = [&] {
            BY_HANDLE_FILE_INFORMATION state{};
            return GetFileInformationByHandle(input.h, &state) && SameSource(state, sample.source);
        };
        if (input.h == INVALID_HANDLE_VALUE || !unchanged() || stop()) return false;
        const auto n = size_t(std::min<uint64_t>(sample.fileSize, budget));
        const bool wide = sample.kind == TextBuf::Utf16LE || sample.kind == TextBuf::Utf16BE;
        const bool big = sample.kind == TextBuf::Utf16BE;
        const size_t stride = wide ? 2 : 1;
        const size_t start = (sample.bom.empty() ? 0 : wide ? 2 : 3) + skip * stride;
        if (start >= n || (!wide && delim > 127)) return false;
        raw = std::make_unique_for_overwrite<char[]>(n);
        spans.reserve(std::min(n / 48, maxRecords));
        size_t row = start, fields = 1;
        bool quote = false;
        size_t mayQuote = start;
        // The first byte of a field (or the second of two quotes) can
        // start a quoted run. Only these four characters change the state.
        auto token = [&](size_t p, wchar_t c) {
            if (p - row > kMaxRecordBytes) { limited = true; return; }
            if (c == L'"') {
                if (quote) { quote = false; mayQuote = p + stride; }
                else if (p == mayQuote) quote = true;
            } else if (!quote) {
                if (c == delim) {
                    if (++fields > kMaxCsvColumns) limited = true;
                    mayQuote = p + stride;
                } else if (c == L'\r' || c == L'\n') {
                    if (p > row) {
                        if (spans.size() == maxRecords) { limited = true; return; }
                        spans.push_back({uint32_t(row), uint32_t(p)});
                        cols = std::max(cols, fields);
                    }
                    row = mayQuote = p + stride;
                    fields = 1;
                }
            }
        };
        for (size_t base = 0; base < n && !limited; base += block) {
            if (stop()) return false;
            const size_t take = std::min(block, n - base);
            DWORD got = 0;
            if (!ReadFile(input.h, raw.get() + base, DWORD(take), &got, nullptr) || got != take) return false;
            size_t p = std::max(base, start);
#if defined(_M_X64)
            // SSE2 is part of x64. Skip ordinary UTF-8 bytes in groups
            // without reading past the last complete block.
            if (!wide) for (; !limited && p + 16 <= base + take; p += 16) {
                const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(raw.get() + p));
                auto is = [bytes](char c) { return _mm_cmpeq_epi8(bytes, _mm_set1_epi8(c)); };
                unsigned mask = _mm_movemask_epi8(_mm_or_si128(
                    _mm_or_si128(is(char(delim)), is('"')), _mm_or_si128(is('\r'), is('\n'))));
                while (mask && !limited) {
                    const auto at = p + std::countr_zero(mask);
                    token(at, BYTE(raw[at]));
                    mask &= mask - 1;
                }
            }
#endif
            for (; !limited && p + stride <= base + take; p += stride)
                token(p, wide ? wchar_t(BYTE(raw[p + big]) | BYTE(raw[p + !big]) << 8) : BYTE(raw[p]));
            if (p > row + kMaxRecordBytes) limited = true;
        }
        if (!limited && row < n) {
            if (n < sample.fileSize || quote || (wide && n % 2) || n - row > kMaxRecordBytes) limited = true;
            else token(n, L'\n');
        }
        limited |= n < sample.fileSize;
        // Reuse the immutable bytes for Copy source. A partial copy ends at
        // a whole record and fits the original text preview budget.
        constexpr size_t sourceCap = 8u << 20;
        if (!limited && n <= sourceCap) sourceEnd = n;
        else {
            auto end = std::upper_bound(spans.begin(), spans.end(), sourceCap,
                [](size_t cap, const Span& r) { return cap < r.to; });
            if (end != spans.begin()) sourceEnd = std::prev(end)->to;
        }
        if (sample.kind == TextBuf::Ansi) codePage = sample.cp;
        else if (!wide && sample.bom.empty() && !spans.empty()) {
            // The sample can be ASCII even though later rows use the local code page.
            size_t valid = 0;
            if (!IsValidUtf8(raw.get(), spans.back().to, false, &valid)) codePage = AnsiCodePage();
        }
        return !spans.empty() && !stop() && unchanged();
    }
};


constexpr float kRowH = 26.f, kCellPad = 8.f, kFontSize = 13.f, kMaxColW = 380.f, kMinColW = 36.f;

struct CsvData {
    TextBuf buf;
    std::vector<std::vector<std::wstring>> rows;   // rows[0] = header
    size_t cols = 0;
    size_t skip = 0;
    bool pending = false;
    TextStats stats;                               // info panel, counted before parsing
    wchar_t delim = L',';
    std::vector<float> widths;                     // DIPs at zoom 100%
    std::vector<bool> numeric;
    bool ok = false;
    std::wstring err;
};

// "sep=;" as the first line tells Excel the delimiter and isn't data: {delimiter, where the table starts}, or {0, 0}.
std::pair<wchar_t, size_t> SepLine(const std::wstring& t) {
    const size_t at = !t.empty() && t[0] == 0xFEFF, q = t.compare(at, 1, L"\"") == 0;
    if (_wcsnicmp(t.c_str() + at + q, L"sep=", 4) != 0 || t.size() < at + q + 5) return {};
    const wchar_t d = t[at + q + 4];
    size_t end = at + q + 5;
    if (q && end < t.size() && t[end] == L'"') ++end;
    if (d == L'\r' || d == L'\n' || (end < t.size() && t[end] != L'\r' && t[end] != L'\n')) return {};
    return {d, std::min(t.size(), t.find_first_not_of(L"\r\n", end))};
}

wchar_t DetectDelimiter(const std::wstring& t, bool tsv) {
    if (tsv) return L'\t';
    if (const wchar_t own = SepLine(t).first) return own;
    const wchar_t cand[] = {L',', L';', L'\t', L'|'};
    size_t counts[4] = {};
    bool q = false;
    int lines = 0;
    for (size_t i = 0; i < t.size() && lines < 20; ++i) {
        wchar_t c = t[i];
        if (c == L'"') q = !q;
        else if (!q && c == L'\n') ++lines;
        else if (!q) for (int k = 0; k < 4; ++k) if (c == cand[k]) ++counts[k];
    }
    int best = 0;
    for (int k = 1; k < 4; ++k) if (counts[k] > counts[best]) best = k;
    return counts[best] ? cand[best] : L',';
}

// Decode a single record. Embedded line breaks are part of the field.
// Only the one-line grid display flattens them. Copy and search see them.
static void DecodeRecord(std::wstring_view text, wchar_t delim, CsvRow& row) {
    row.clear();
    size_t i = 0;
    do {
        auto& field = row.emplace_back();
        if (i < text.size() && text[i] == L'"') {
            ++i;
            while (i < text.size()) {
                const auto ch = text[i++];
                if (ch != L'"') field += ch;
                else if (i < text.size() && text[i] == L'"') { field += ch; ++i; }
                else break;
            }
        }
        while (i < text.size() && text[i] != delim) field += text[i++];
    } while (i++ < text.size());
}

static std::wstring DecodeSlice(const CsvData& d, const CsvIndex& index, size_t from, size_t to) {
    const auto* src = index.raw.get() + from;
    const size_t n = to - from;
    std::wstring text;
    if (d.buf.kind == TextBuf::Utf16LE || d.buf.kind == TextBuf::Utf16BE) {
        text.resize(n / 2);
        memcpy(text.data(), src, text.size() * 2);
        if (d.buf.kind == TextBuf::Utf16BE)
            for (auto& c : text) c = wchar_t((c >> 8) | (c << 8));
    } else {
        DecodeText(src, n, index.codePage, text);
    }
    return text;
}

static CsvRow ReadRow(const CsvData& d, const CsvIndex* index, size_t key) {
    if (!index) return d.rows[key];
    const auto span = index->spans[key];
    const auto text = DecodeSlice(d, *index, span.from, span.to);
    CsvRow row;
    DecodeRecord(text, d.delim, row);
    return row;
}

static bool SampleRows(CsvData& d) {
    const auto& text = d.buf.text;
    const auto sep = SepLine(text).second;
    d.skip = std::max<size_t>(sep, !text.empty() && text.front() == 0xfeff);
    size_t start = d.skip, fields = 1;
    bool quote = false, opening = true;
    for (size_t i = start; i < text.size(); ++i) {
        const auto c = text[i];
        if (quote) {
            if (c == L'"') {
                if (i + 1 < text.size() && text[i + 1] == L'"') ++i;
                else quote = false;
            }
        } else if (c == L'"' && opening) {
            quote = true; opening = false;
        } else if (c == L'\r' || c == L'\n') {
            if (i > start) {
                DecodeRecord(std::wstring_view(text).substr(start, i - start), d.delim, d.rows.emplace_back());
                if (d.rows.size() == 513) {
                    d.pending = d.buf.truncated || i + 1 < text.size();
                    return true;
                }
            }
            start = i + 1; opening = true; fields = 1;
        } else {
            opening = c == d.delim;
            if (opening && ++fields > kMaxCsvColumns) return false;
        }
    }
    if (start < text.size() && !d.buf.truncated && !quote)
        DecodeRecord(std::wstring_view(text).substr(start), d.delim, d.rows.emplace_back());
    d.pending = d.buf.truncated || quote;
    return true;
}

bool LooksNumeric(const std::wstring& s) {
    if (s.empty() || s.size() > 32) return false;
    size_t i = 0, digits = 0;
    if (s[i] == L'-' || s[i] == L'+' || s[i] == L'$' || s[i] == 0x20AC) ++i;
    for (; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (iswdigit(c)) ++digits;
        else if (c == L'-' && i > 0 && (s[i - 1] == L'e' || s[i - 1] == L'E')) continue;
        else if (c != L'.' && c != L',' && c != L'%' && c != L'e' && c != L'E' && c != L' ' && c != 0xA0) return false;
    }
    return digits > 0;
}

class CsvPreviewer final : public ScrollView {
public:
    using ScrollView::ScrollView;

    void Open(const FileInfo& f) override {
        auto d = std::make_shared<CsvData>();
        std::wstring path = f.path;
        bool tsv = f.ext == L"tsv" || f.ext == L"tab";
        IDWriteFactory* dw = host.DWrite();
        std::wstring uiFont = host.GetTheme().uiFont;
        path_ = path;
        Async(
            [this, d, path, tsv, dw, uiFont] {
                auto cancelled = [this] { return Cancelled(); };
                // Only complete records reach the first frame. Widen the
                // sample when a large quoted value straddles the boundary.
                for (uint64_t cap = kFirstWindow;; cap *= 2) {
                    d->buf = {};
                    d->rows.clear();
                    if (!LoadText(path, cap, LoadMode::Normal, CP_ACP, d->buf, d->err, cancelled)) return;
                    d->delim = DetectDelimiter(d->buf.text, tsv);
                    if (!SampleRows(*d)) { d->err = L"too many columns"; return; }
                    if (!d->buf.truncated || d->rows.size() >= 2 || cap >= kMaxRecordBytes) break;
                    if (Cancelled()) return;
                }
                if (d->rows.empty()) { d->err = L"no complete records"; return; }
                d->ok = true;
                d->stats = CountText(d->buf);
                for (auto& r : d->rows) d->cols = std::max(d->cols, r.size());
                d->buf.starts.clear();
                d->buf.starts.shrink_to_fit();
                if (Cancelled()) return;
                // Column widths: measure the few longest cells of a sample per column.
                ComPtr<IDWriteTextFormat> fmt, bold;
                dw->CreateTextFormat(uiFont.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, kFontSize, L"", &fmt);
                dw->CreateTextFormat(uiFont.c_str(), nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, kFontSize, L"", &bold);
                d->widths.assign(d->cols, kMinColW);
                d->numeric.assign(d->cols, false);
                size_t sample = d->rows.size();
                auto measure = [&](IDWriteTextFormat* f, const std::wstring& s) {
                    if (s.empty() || !f) return 0.f;
                    ComPtr<IDWriteTextLayout> tl;
                    dw->CreateTextLayout(s.c_str(), (UINT32)std::min<size_t>(s.size(), 200), f, 10000, 100, &tl);
                    DWRITE_TEXT_METRICS m{};
                    if (tl) tl->GetMetrics(&m);
                    return m.widthIncludingTrailingWhitespace;
                };
                for (size_t c = 0; c < d->cols; ++c) {
                    if (Cancelled()) return;
                    if (c >= 128) { d->widths[c] = 112.f; continue; }
                    size_t best[3] = {SIZE_MAX, SIZE_MAX, SIZE_MAX}, bestLen[3] = {};
                    size_t num = 0, nonEmpty = 0;
                    for (size_t r = 1; r < sample; ++r) {
                        if (c >= d->rows[r].size()) continue;
                        const std::wstring& s = d->rows[r][c];
                        if (s.empty()) continue;
                        ++nonEmpty;
                        num += LooksNumeric(s);
                        size_t len = s.size();
                        for (int k = 0; k < 3; ++k)
                            if (len > bestLen[k]) {
                                for (int m = 2; m > k; --m) { bestLen[m] = bestLen[m - 1]; best[m] = best[m - 1]; }
                                bestLen[k] = len; best[k] = r;
                                break;
                            }
                    }
                    float w = c < d->rows[0].size() ? measure(bold.Get(), d->rows[0][c]) : 0.f;
                    for (int k = 0; k < 3; ++k)
                        if (best[k] != SIZE_MAX) w = std::max(w, measure(fmt.Get(), d->rows[best[k]][c]));
                    d->widths[c] = std::clamp(std::ceil(w + kCellPad * 2 + 2), kMinColW, kMaxColW);
                    d->numeric[c] = nonEmpty > 0 && num * 10 >= nonEmpty * 8;
                }
            },
            [this, d] { OnLoaded(d); });
    }

    void Close() override {
        ScrollView::Close();
        cache_.Clear(); headerValid_ = false; headerRow_.clear(); data_.reset();
        ++sortGen_;
        ++copyGen_;
        decoded_.Clear();
        order_.reset();
        index_.reset();
    }
    void OnDeviceLost() override { brush_.Reset(); ResetHitBrushes(); }

    void RestoreView(const std::vector<double>& v) override {
        if (indexing_ && v.size() == 3 && v[0] >= Count()) restore_ = v;
        else ScrollView::RestoreView(v);
    }

    void BuildMenu(Menu& m) override {
        bool any = Count() > 0;
        m.Add(kCmdCopy, L"Copy", m.Shortcut(L"doc.copy", hasSel_), hasSel_);
        m.Add(kCmdCopyCell, L"Copy cell", nullptr, hasSel_);
        m.Add(kCmdCopyRow, L"Copy row", nullptr, hasSel_ && active_.row >= 0);
        m.Add(kCmdSelectAll, L"Select all", keys::First(L"doc.select_all").c_str(), any && !indexing_);
        m.Separator();
        AddTextActions(m);
        AddFindItem(m);
        int col = MenuCol();
        Menu& s = m.Sub(L"Sort", any && !indexing_ && col >= 0);
        std::wstring name = col >= 0 && col < (int)data_->rows[0].size() && !data_->rows[0][col].empty()
                                ? L"“" + data_->rows[0][col].substr(0, 40) + L"”" : Format(L"column %d", col + 1);
        s.Radio(kCmdSortAsc, L"Sort " + name + L" ascending", sortCol_ == col && sortDir_ > 0);
        s.Radio(kCmdSortDesc, L"Sort " + name + L" descending", sortCol_ == col && sortDir_ < 0);
        s.Separator();
        s.Radio(kCmdSortNone, L"Original order", sortCol_ < 0);
        m.Separator();
        AddFontMenu(m);
    }

    void OnMenu(UINT id) override {
        switch (id) {
        case kCmdCopy: CopySelection(); return;
        case kCmdCopyCell: if (hasSel_) CopyRange(active_, active_); return;
        case kCmdCopyRow:
            if (hasSel_ && active_.row >= 0) CopyRange({active_.row, 0}, {active_.row, (int)data_->cols - 1});
            return;
        case kCmdSelectAll: SelectAll(); return;
        case kCmdSortAsc: SortBy(MenuCol(), +1); return;
        case kCmdSortDesc: SortBy(MenuCol(), -1); return;
        case kCmdSortNone: SortBy(-1, 0); return;
        }
        ScrollView::OnMenu(id);
    }

    bool DocKey(UINT vk, bool ctrl, bool shift) override {
        restore_.clear();
        if (indexing_ && keys::Is(L"doc.bottom", vk, ctrl, shift)) { jumpEnd_ = true; return true; }
        if (keys::Is(L"doc.top", vk, ctrl, shift)) jumpEnd_ = false;
        if (keys::Is(L"doc.select_all", vk, ctrl, shift)) { SelectAll(); return true; }
        if (hasSel_ && keys::Is(L"doc.copy", vk, ctrl, shift)) { CopySelection(); return true; }   // else the host copies the file
        return false;
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!data_) return false;
        if (msg == WM_LBUTTONDOWN || msg == WM_MOUSEWHEEL) {
            jumpEnd_ = false;
            restore_.clear();
        }
        float hh = kRowH * Z();
        bool inHeader = pt.y >= 0 && pt.y < hh && pt.x >= rowNumW_ && pt.x < viewW_ - 2;
        switch (msg) {
        case WM_MOUSEMOVE: {
            int hc = inHeader && !(wp & MK_LBUTTON) ? ColAt(pt.x) : -1;
            if (hc != hoverCol_) { hoverCol_ = hc; host.Invalidate(); }
            break;
        }
        case WM_MOUSELEAVE:
            if (hoverCol_ >= 0) { hoverCol_ = -1; host.Invalidate(); }
            break;
        case WM_LBUTTONDOWN:
            if (inHeader) { headerDown_ = ColAt(pt.x); if (find_) find_->SetFocus(false); return true; }
            break;
        case WM_LBUTTONDBLCLK:
            if (inHeader) return true;   // a fast second click on a header sorts again, no full screen
            break;
        case WM_LBUTTONUP:
            if (headerDown_ >= 0) {
                int c = inHeader ? ColAt(pt.x) : -1;
                if (c == headerDown_) SortBy(c, sortCol_ == c && sortDir_ > 0 ? -1 : +1);
                headerDown_ = -1;
                return true;
            }
            break;
        }
        return ScrollView::OnMouse(msg, pt, wp);
    }

protected:
    const std::wstring& SourceText() const override { return data_->buf.text; }
    bool PartialSource() const override {
        return index_ ? index_->sourceEnd != data_->buf.fileSize : data_->buf.truncated;
    }
    void CopySource() override {
        if (indexing_) { host.SetStatusNote(L"Wait for the table to finish loading before copying the source."); return; }
        if (!index_) {
            if (limited_) { host.SetStatusNote(L"Source unavailable. Reopen the table to retry."); return; }
            ++copyGen_;
            ScrollView::CopySource();
            return;
        }
        const auto gen = ++copyGen_;
        auto text = std::make_shared<std::wstring>();
        Async([d = data_, index = index_, text] {
            const auto& b = d->buf;
            const size_t bom = b.bom.empty() ? 0 : b.kind == TextBuf::Utf8 ? 3 : 2;
            if (index->sourceEnd > bom) *text = DecodeSlice(*d, *index, bom, index->sourceEnd);
        }, [this, gen, text] {
            if (gen == copyGen_) PublishSource(*text, PartialSource());
        });
    }
    int Count() const override { return data_ ? int(index_ ? index_->spans.size() : data_->rows.size()) - 1 : 0; }
    float ItemHeight(int) override { return kRowH * Z(); }
    float PadTop() const override { return kRowH * Z(); }       // room for the sticky header
    float PadBottom() const override { return 8.f; }
    float LineStep() const override { return kRowH * Z(); }
    float FixedLeft() const override { return rowNumW_; }
    float ContentWidth() const override { return colX_.empty() ? 0.f : colX_.back() + 1; }
    void Zoom(int steps) override {
        zoom_ = steps == 0 ? 0 : std::clamp(zoom_ + steps, -4, 10);
        CreateFormats();
        cache_.Clear();
        headerValid_ = false;
        ResetScrollCache();
        ScrollBy(0);
        ClampX();
    }

    // ---- cell selection (ScrollView drives the drag)
    bool SelectBegin(D2D1_POINT_2F pt, bool extend) override {
        Cell c = CellAt(pt);
        if (c.row < 0) return false;
        rowMode_ = pt.x < rowNumW_;
        if (rowMode_) c.col = 0;
        if (!(extend && hasSel_)) anchor_ = c;
        active_ = c;
        if (rowMode_) { anchor_.col = 0; active_.col = (int)data_->cols - 1; }
        hasSel_ = true;
        return true;
    }
    void SelectMove(D2D1_POINT_2F pt) override {
        if (!hasSel_) return;
        Cell c = CellAt(D2D1::Point2F(std::max(pt.x, rowNumW_ + 1), std::max(pt.y, kRowH * Z() + 1)));
        if (c.row < 0) { c.row = pt.y > viewH_ / 2 ? Count() - 1 : top_; }
        active_.row = c.row;
        if (!rowMode_) active_.col = c.col;
    }
    void ContextPoint(D2D1_POINT_2F pt) override {
        ctxCol_ = -1;
        if (pt.y < kRowH * Z()) { ctxCol_ = ColAt(pt.x); return; }   // header: Sort applies to that column
        Cell c = CellAt(pt);
        if (c.row < 0) return;
        ctxCol_ = c.col;
        if (hasSel_ && InSel(c.row, c.col)) return;   // keep the selection for Copy
        anchor_ = active_ = c;
        rowMode_ = false;
        hasSel_ = true;
    }
    bool SelectWordAt(D2D1_POINT_2F pt) override { return CellAt(pt).row >= 0; }   // no full screen on a cell
    bool InTextArea(D2D1_POINT_2F) override { return false; }

    // ---- find (cells containing the text)
    SearchFn MakeSearch(const std::wstring& q, bool mc) override {
        auto d = data_;
        if (!d) return {};
        return [d, index = index_, order = order_, n = Count(), q, mc](std::vector<FindMatch>& out, const std::function<bool()>& stop) {
            for (int i = 0; i < n && out.size() < kMaxMatches; ++i) {
                const auto row = ReadRow(*d, index.get(), order ? (*order)[i] : i + 1);
                for (size_t c = 0; c < row.size(); ++c) {
                    bool hit = false;
                    FindAll(row[c].data(), row[c].size(), q, mc, [&](size_t) { hit = true; return false; });
                    if (hit) out.push_back({(int)i, (uint32_t)c, 1});
                }
                if ((i & 511) == 0 && stop()) return;
            }
        };
    }
    std::wstring FindSeed() override {
        if (!hasSel_ || !(anchor_.row == active_.row && anchor_.col == active_.col)) return {};
        const std::wstring& s = CellText(active_.row, active_.col);
        return s.size() <= 100 ? s : std::wstring();
    }
    void RevealMatch(const FindMatch& m) override {
        ScrollView::RevealMatch(m);
        RevealCol((int)m.pos);
    }

    void BeginFrame(ID2D1DeviceContext* dc) override {
        EnsureHitBrushes(dc);
        cache_.Trim(top_, 400, 150);
        decoded_.Trim(top_, 192, 80);
        drawn_.clear();
        dc->PushAxisAlignedClip(D2D1::RectF(rowNumW_, 0, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
    }

    void DrawItem(ID2D1DeviceContext* dc, int i, float y, float h) override {
        const Theme& th = host.GetTheme();
        drawn_.push_back({i, y});
        float x0 = rowNumW_ - scrollX_, right = x0 + ContentWidth();
        if (i & 1) {
            brush_->SetColor(th.dark ? Hex(0xFFFFFF, 0.025f) : Hex(0x000000, 0.025f));
            dc->FillRectangle(D2D1::RectF(rowNumW_, y, std::min(right, viewW_), y + h), brush_.Get());
        }
        // find hits
        auto [m0, m1] = MatchesIn(i);
        int current = -1;
        for (const FindMatch* m = m0; m && m != m1; ++m) {
            if (m->pos + 1 >= colX_.size()) continue;
            if (IsCurrent(m)) current = int(m->pos);
            dc->FillRectangle(D2D1::RectF(x0 + colX_[m->pos], y, x0 + colX_[m->pos + 1] - 1, y + h - 1),
                              IsCurrent(m) ? curHitBrush_.Get() : hitBrush_.Get());
        }
        // selection fill
        if (hasSel_) {
            int r0 = std::min(anchor_.row, active_.row), r1 = std::max(anchor_.row, active_.row);
            if (i >= r0 && i <= r1) {
                int c0 = std::min(anchor_.col, active_.col), c1 = std::max(anchor_.col, active_.col);
                brush_->SetColor(WithAlpha(th.accent, th.dark ? 0.22f : 0.16f));
                dc->FillRectangle(D2D1::RectF(x0 + colX_[c0], y, x0 + colX_[c1 + 1] - 1, y + h - 1), brush_.Get());
            }
        }
        DrawCells(dc, Row(i), cache_, i, x0, y, h, false, current);
        brush_->SetColor(th.border);
        dc->FillRectangle(D2D1::RectF(rowNumW_, y + h - 1, std::min(right, viewW_), y + h), brush_.Get());
    }

    void SayContent(std::vector<std::wstring>& lines) const override {
        if (!data_ || data_->rows.empty()) return;
        SayRow(data_->rows[0], lines);
        ScrollView::SayContent(lines);
    }
    void SayItem(int i, float y, std::vector<std::wstring>& lines) const override {
        if (y > 0 && i >= 0 && i < Count()) SayRow(Row(i), lines);   // not one under the header
    }
    void SayRow(const std::vector<std::wstring>& row, std::vector<std::wstring>& lines) const {   // the columns on screen
        std::wstring t;
        for (size_t c = 0; c + 1 < colX_.size() && t.size() < 2000; ++c) {
            if (colX_[c + 1] <= scrollX_ || colX_[c] >= scrollX_ + viewW_ - rowNumW_) continue;
            if (!t.empty()) t += L", ";
            if (c < row.size()) t.append(row[c], 0, 500);
        }
        Say(lines, t);
    }

    void EndFrame(ID2D1DeviceContext* dc) override {
        if (indexing_ && !indexStarted_) {
            indexStarted_ = true;
            host.Post([this, weak = weak_from_this()] {
                if (auto self = weak.lock(); self && !self->Cancelled()) IndexRows();
            });
        }
        const Theme& th = host.GetTheme();
        float h = kRowH * Z();
        float x0 = rowNumW_ - scrollX_, right = std::min(x0 + ContentWidth(), viewW_);
        // vertical grid lines over the data area
        float bottom = drawn_.empty() ? h : drawn_.back().y + h;
        brush_->SetColor(th.border);
        for (size_t c = 1; c < colX_.size(); ++c) {
            float x = x0 + colX_[c] * 1.f;
            if (x < rowNumW_ || x > viewW_) continue;
            dc->FillRectangle(D2D1::RectF(x - 1, 0, x, bottom), brush_.Get());
        }
        // selection outline (Excel-like), above the grid
        int r0 = 0, r1 = -1, c0 = 0, c1 = -1;
        if (hasSel_) {
            r0 = std::min(anchor_.row, active_.row); r1 = std::max(anchor_.row, active_.row);
            c0 = std::min(anchor_.col, active_.col); c1 = std::max(anchor_.col, active_.col);
            float top = 1e9f, bot = -1e9f;
            for (auto& d : drawn_) if (d.i >= r0 && d.i <= r1) { top = std::min(top, d.y); bot = std::max(bot, d.y + h); }
            if (r0 < (drawn_.empty() ? 0 : drawn_.front().i)) top = -4;
            if (!drawn_.empty() && r1 > drawn_.back().i) bot = viewH_ + 4;
            if (bot > top) {
                brush_->SetColor(th.accent);
                dc->DrawRectangle(D2D1::RectF(x0 + colX_[c0] - 0.5f, top - 0.5f, x0 + colX_[c1 + 1] - 1.5f, bot - 1.5f), brush_.Get(), 2.f);
            }
        }
        // sticky header
        brush_->SetColor(th.panel);
        dc->FillRectangle(D2D1::RectF(rowNumW_, 0, viewW_, h), brush_.Get());
        if (hoverCol_ >= 0 && hoverCol_ + 1 < (int)colX_.size()) {
            brush_->SetColor(th.dark ? Hex(0xFFFFFF, 0.06f) : Hex(0x000000, 0.05f));
            dc->FillRectangle(D2D1::RectF(x0 + colX_[hoverCol_], 0, x0 + colX_[hoverCol_ + 1], h), brush_.Get());
        }
        if (hasSel_) {   // selected columns tinted in the header
            brush_->SetColor(WithAlpha(th.accent, 0.16f));
            dc->FillRectangle(D2D1::RectF(x0 + colX_[c0], 0, x0 + colX_[c1 + 1], h), brush_.Get());
        }
        DrawCells(dc, data_->rows[0], cache_, -1, x0, 0, h, true);
        if (sortCol_ >= 0 && sortCol_ + 1 < (int)colX_.size() && iconFmt_) {
            wchar_t g = sortDir_ > 0 ? ui::Icon::Up : ui::Icon::Down;
            float cr = x0 + colX_[sortCol_ + 1];
            brush_->SetColor(th.accent);
            dc->DrawText(&g, 1, iconFmt_.Get(), D2D1::RectF(cr - 18 * Z(), 0, cr - 2, h), brush_.Get());
        }
        brush_->SetColor(th.border);
        for (size_t c = 1; c < colX_.size(); ++c) {
            float x = x0 + colX_[c];
            if (x >= rowNumW_ && x <= viewW_) dc->FillRectangle(D2D1::RectF(x - 1, 0, x, h), brush_.Get());
        }
        dc->FillRectangle(D2D1::RectF(rowNumW_, h - 1, right, h), brush_.Get());
        dc->PopAxisAlignedClip();
        // row numbers
        brush_->SetColor(th.dark ? WithAlpha(th.panel, 0.55f) : WithAlpha(th.panel, 0.6f));
        dc->FillRectangle(D2D1::RectF(0, 0, rowNumW_, viewH_), brush_.Get());
        brush_->SetColor(th.panel);
        dc->FillRectangle(D2D1::RectF(0, 0, rowNumW_, h), brush_.Get());
        brush_->SetColor(th.border);
        dc->FillRectangle(D2D1::RectF(rowNumW_ - 1, 0, rowNumW_, viewH_), brush_.Get());
        wchar_t num[16];
        for (auto& d : drawn_) {
            if (d.y + h <= h) continue;   // hidden under the header
            bool sel = hasSel_ && d.i >= r0 && d.i <= r1;
            if (sel) {
                brush_->SetColor(WithAlpha(th.accent, 0.16f));
                dc->FillRectangle(D2D1::RectF(0, std::max(d.y, h), rowNumW_ - 1, d.y + h), brush_.Get());
            }
            brush_->SetColor(sel ? th.text : th.textDim);
            int len = swprintf_s(num, L"%d", d.i + 1);
            dc->DrawText(num, len, numFmt_.Get(), D2D1::RectF(0, d.y, rowNumW_ - 8, d.y + h), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

private:
    using RowLayouts = std::vector<ComPtr<IDWriteTextLayout>>;
    struct Drawn { int i; float y; };
    struct Cell { int row = -1, col = 0; };

    float Z() const { return (float)std::pow(1.1, zoom_); }

    int ColAt(float x) const {
        float cx = x - rowNumW_ + scrollX_;
        if (colX_.size() < 2) return -1;
        auto it = std::upper_bound(colX_.begin(), colX_.end(), cx);
        int c = int(it - colX_.begin()) - 1;
        return std::clamp(c, 0, (int)colX_.size() - 2);
    }
    Cell CellAt(D2D1_POINT_2F pt) {
        float hh = kRowH * Z();
        if (pt.y < hh || !data_) return {};
        float top = 0;
        int i = ItemAtY(pt.y, &top);
        if (i < 0) return {};
        return {i, ColAt(pt.x)};
    }
    bool InSel(int r, int c) const {
        return hasSel_ && r >= std::min(anchor_.row, active_.row) && r <= std::max(anchor_.row, active_.row) &&
               c >= std::min(anchor_.col, active_.col) && c <= std::max(anchor_.col, active_.col);
    }
    int MenuCol() const { return ctxCol_ >= 0 ? ctxCol_ : hasSel_ ? active_.col : sortCol_ >= 0 ? sortCol_ : 0; }
    const CsvRow& Row(int i) const {
        const auto key = order_ ? (*order_)[i] : i + 1;
        if (!index_) return data_->rows[key];
        if (auto* row = decoded_.Find(i)) return *row;
        auto row = ReadRow(*data_, index_.get(), key);
        // Keep only the display prefix in the layout cache. Copy, sort and
        // search decode the full cell independently on a worker.
        for (auto& cell : row) if (cell.size() > 2000) cell = cell.substr(0, 2000);
        return decoded_.Put(i, std::move(row));
    }
    const std::wstring& CellText(int row, int col) const {
        static const std::wstring empty;
        const auto& r = Row(row);
        return col < (int)r.size() ? r[col] : empty;
    }
    void SelectAll() {
        if (indexing_) { host.SetStatusNote(L"Still counting rows. Select all once the table is ready."); return; }
        if (!Count()) return;
        anchor_ = {0, 0};
        active_ = {Count() - 1, (int)data_->cols - 1};
        rowMode_ = false;
        hasSel_ = true;
        host.Invalidate();
    }
    void CopyRange(Cell a, Cell b) {
        int r0 = std::min(a.row, b.row), r1 = std::max(a.row, b.row);
        int c0 = std::min(a.col, b.col), c1 = std::max(a.col, b.col);
        constexpr size_t limit = 16u << 20; // UTF-16 units. Reject instead of silently clipping.
        if (uint64_t(r1 - r0 + 1) * (c1 - c0 + 1) > limit) {
            host.SetStatusNote(L"Selection too large. Copy fewer cells."); return;
        }
        const auto gen = ++copyGen_;
        auto text = std::make_shared<std::wstring>();
        auto convert = [=, this, d = data_, index = index_, order = order_] {
            for (int r = r0; r <= r1; ++r) {
                if (Cancelled() || gen != copyGen_) return;
                const auto row = ReadRow(*d, index.get(), order ? (*order)[r] : r + 1);
                for (int c = c0; c <= c1; ++c) {
                    if (size_t(c) < row.size()) {
                        const auto& s = row[c];
                        if ((c1 != c0 || r1 != r0) && s.find_first_of(L"\t\r\n\"") != s.npos) {
                            *text += L'"';
                            for (auto ch : s) { if (ch == L'"') *text += ch; *text += ch; }
                            *text += L'"';
                        } else *text += s;
                    }
                    if (c < c1) *text += L'\t';
                    if (text->size() > limit) return;
                }
                if (r < r1) *text += L"\r\n";
            }
        };
        auto publish = [=, this] {
            if (gen != copyGen_) return;
            if (text->size() > limit) host.SetStatusNote(L"Selection too large. Copy fewer cells.");
            else if (text->find(L'\0') != std::wstring::npos) host.SetStatusNote(L"Cannot copy text containing null characters");
            else if (!CopyTextToClipboard(host.Window(), *text)) host.SetStatusNote(L"Could not copy the selection");
        };
        if (r0 == r1 && !index_ && data_->buf.bytesRead <= kFirstWindow) { convert(); publish(); }
        else Async(convert, publish);
    }
    void CopySelection() { if (hasSel_) CopyRange(anchor_, active_); }
    void RevealCol(int c) {
        if (c < 0 || c + 1 >= (int)colX_.size()) return;
        float avail = viewW_ - rowNumW_ - 14;
        if (colX_[c] < scrollX_ || colX_[c + 1] > scrollX_ + avail) {
            scrollX_ = colX_[c + 1] - colX_[c] > avail ? colX_[c] : colX_[c] - 24;
            ClampX();
        }
    }

    // Number with optional thousands separators, sign/currency and a size/percent suffix
    // ("1.2 GB", "700 MB", "$1,234.50", "-3.5%", "1e6"). False for anything else.
    static bool ParseNumber(const std::wstring& in, double* out) {
        size_t i = 0, n = in.size();
        while (i < n && iswspace(in[i])) ++i;
        bool neg = false;
        if (i < n && (in[i] == L'-' || in[i] == L'+' || in[i] == 0x2212)) { neg = in[i] != L'+'; ++i; }
        if (i < n && (in[i] == L'$' || in[i] == 0x20AC || in[i] == 0xA3 || in[i] == 0xA5)) ++i;
        std::wstring num;
        size_t lastComma = std::wstring::npos, lastDot = std::wstring::npos;
        int digits = 0;
        for (; i < n; ++i) {
            wchar_t c = in[i];
            if (iswdigit(c)) { num += c; ++digits; }
            else if (c == L',') { lastComma = num.size(); num += c; }
            else if (c == L'.') { lastDot = num.size(); num += c; }
            else if ((c == L' ' || c == 0xA0 || c == 0x202F || c == L'\'') && i + 1 < n && iswdigit(in[i + 1]) && digits) continue;
            else if ((c == L'e' || c == L'E') && digits && i + 1 < n && (iswdigit(in[i + 1]) || in[i + 1] == L'-' || in[i + 1] == L'+')) {
                num += L'e';
                ++i;
                num += in[i];
            }
            else break;
        }
        if (!digits) return false;
        // decimal separator: the last of ',' / '.', unless a lone ',' groups exactly 3 digits
        wchar_t dec = L'.';
        if (lastComma != std::wstring::npos && (lastDot == std::wstring::npos || lastComma > lastDot)) {
            size_t after = num.size() - lastComma - 1;
            bool grouping = lastDot == std::wstring::npos && after == 3 && std::count(num.begin(), num.end(), L',') >= 1;
            if (!grouping) dec = L',';
        }
        std::wstring clean;
        for (wchar_t c : num) {
            if (c == dec) clean += L'.';
            else if (c == L',' || c == L'.') continue;
            else clean += c;
        }
        double v = _wtof(clean.c_str());
        while (i < n && iswspace(in[i])) ++i;
        std::wstring unit = ToLower(in.substr(i));
        while (!unit.empty() && iswspace(unit.back())) unit.pop_back();
        static const std::pair<const wchar_t*, double> units[] = {
            {L"", 1}, {L"%", 1}, {L"b", 1}, {L"bytes", 1}, {L"k", 1e3}, {L"kb", 1024.}, {L"kib", 1024.}, {L"m", 1e6},
            {L"mb", 1048576.}, {L"mib", 1048576.}, {L"g", 1e9}, {L"gb", 1073741824.}, {L"gib", 1073741824.},
            {L"t", 1e12}, {L"tb", 1099511627776.}, {L"tib", 1099511627776.}, {L"ms", 1e-3}, {L"s", 1},
        };
        for (auto& u : units)
            if (unit == u.first) { *out = (neg ? -v : v) * u.second; return true; }
        return false;
    }

    void SortBy(int col, int dir) {
        if (!data_ || (dir && (col < 0 || size_t(col) >= data_->cols))) return;
        if (indexing_) { host.SetStatusNote(L"Still counting rows. Sort once the table is ready."); return; }
        const auto gen = ++sortGen_;
        auto order = std::make_shared<std::vector<int>>();
        auto done = [=, this] {
            if (gen != sortGen_) return;
            if (dir && order->empty()) {
                UpdateStatus();
                host.SetStatusNote(L"Column too large to sort in preview");
                return;
            }
            order_ = dir ? order : nullptr;
            sortCol_ = dir ? col : -1;
            sortDir_ = dir;
            hasSel_ = headerValid_ = false;
            decoded_.Clear();
            cache_.Clear();
            matches_.clear();
            curMatch_ = -1;
            UpdateStatus();
            Research();
            host.Invalidate();
        };
        if (!dir) { done(); return; }
        host.SetStatus(L"Sorting…");
        Async([=, this, n = Count(), index = index_, d = data_] {
            if (n > 500000) return;
            std::vector<std::wstring> values(n + 1);
            std::vector<double> num(n + 1);
            bool numeric = true;
            size_t chars = 0;
            std::vector<int> result;
            result.reserve(n);
            for (int i = 1; i <= n; ++i) {
                if (Cancelled() || gen != sortGen_) return;
                result.push_back(i);
                auto row = ReadRow(*d, index.get(), i);
                if (col < int(row.size())) {
                    auto& value = values[i];
                    value = std::move(row[col]);
                    if ((chars += value.size()) > (8u << 20)) return;
                    if (numeric && !value.empty()) numeric = ParseNumber(value, &num[i]);
                }
            }
            struct Stopped {};
            try {
                size_t comparisons = 0;
                std::stable_sort(result.begin(), result.end(), [&](int a, int b) {
                    if ((++comparisons & 4095) == 0 && (Cancelled() || gen != sortGen_)) throw Stopped{};
                    const auto& sa = values[a];
                    const auto& sb = values[b];
                    if (sa.empty() != sb.empty()) return sb.empty();
                    if (sa.empty()) return false;
                    const int c = numeric ? (num[a] < num[b] ? -1 : num[a] > num[b] ? 1 : 0)
                                          : StrCmpLogicalW(sa.c_str(), sb.c_str());
                    return dir > 0 ? c < 0 : c > 0;
                });
            } catch (const Stopped&) { return; }
            *order = std::move(result);
        }, done);
    }

    void IndexRows() {
        auto next = std::make_shared<CsvIndex>();
        Async([this, next, d = data_, path = path_] {
            try {
                if (next->Build(path, d->buf, d->delim, d->skip, [this] { return Cancelled(); }) &&
                    next->spans.size() >= d->rows.size()) return;
            } catch (const std::bad_alloc&) {}
            next->error = L"Only the first rows could be read. Reopen to retry.";
        }, [this, next] {
            indexing_ = false;
            if (!next->error.empty()) {
                limited_ = true;
                UpdateStatus();
                host.SetStatusNote(next->error);
                return;
            }
            const bool wasPartial = PartialSource();
            index_ = next;
            limited_ = index_->limited;
            if (bar_ && wasPartial != PartialSource()) bar_->Invalidate();
            // Keep measured widths and viewport. Late columns use a
            // conservative default without re-measuring earlier cells.
            if (next->cols > data_->cols) {
                data_->cols = next->cols;
                data_->widths.resize(next->cols, 112.f);
                data_->numeric.resize(next->cols, false);
                headerValid_ = false;
                cache_.Clear();
                CreateFormats();
            } else if (data_->buf.kind == TextBuf::Utf8 && index_->codePage != CP_UTF8) {
                cache_.Clear();
            }
            ResetScrollCache();
            if (jumpEnd_) ToBottom();
            else if (!restore_.empty()) ScrollView::RestoreView(restore_);
            restore_.clear();
            UpdateStatus();
            Research();
            host.InfoChanged();
            host.Invalidate();
        });
    }

    void OnLoaded(const std::shared_ptr<CsvData>& d) {
        if (!d->ok) { host.Fail(L"csv: " + d->err); return; }
        data_ = d;
        indexing_ = d->pending;
        InitView();
        CreateFormats();
        UpdateStatus();
        float s = host.Scale();
        float w = std::clamp(rowNumW_ + ContentWidth() + 16.f, 560.f, 1400.f);
        float h = std::clamp((Count() + 1) * kRowH + PadBottom() + 12.f, 320.f, 800.f);
        host.SetContentSize(int(w * s), int(h * s));
        InitView();
        InitTextBar(false);
        SetReady();
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!data_) return;
        auto& d = *data_;
        const wchar_t* dn = d.delim == L'\t' ? L"Tab" : d.delim == L';' ? L"Semicolon" : d.delim == L'|' ? L"Pipe" : L"Comma";
        InfoSection t{L"Table", {}};
        t.rows.push_back({L"Rows", RowCount()});
        t.rows.push_back({L"Columns", FormatCount(d.cols)});
        t.rows.push_back({L"Delimiter", dn});
        if (!d.rows.empty()) {
            std::wstring hdr;
            for (size_t c = 0; c < d.rows[0].size() && c < 8; ++c) hdr += (c ? L", " : L"") + d.rows[0][c].substr(0, 24);
            if (d.rows[0].size() > 8) hdr += L", …";
            t.rows.push_back({L"Header", hdr});
        }
        if (d.buf.truncated) t.rows.push_back({L"Source sample", FormatSize(d.buf.bytesRead) + L" of " + FormatSize(d.buf.fileSize)});
        if (limited_) t.rows.push_back({L"Shown", L"Complete rows within the preview limit"});
        out.push_back(std::move(t));
        out.push_back(TextInfo(d.buf, d.stats, d.delim == L'\t' ? L"TSV" : L"CSV"));
        out.push_back(TextAdvancedInfo(d.buf, d.stats));
    }

    std::wstring RowCount() const {
        if (indexing_) return FormatCount(Count()) + L"+ rows · counting…";
        return (limited_ ? L"First " : std::wstring()) + FormatCount(Count()) + (Count() == 1 ? L" row" : L" rows");
    }

    void UpdateStatus() {
        auto& d = data_;
        const wchar_t* dn = d->delim == L'\t' ? L"Tab" : d->delim == L';' ? L"Semicolon" : d->delim == L'|' ? L"Pipe" : L"Comma";
        std::wstring st = std::wstring(d->delim == L'\t' ? L"TSV" : L"CSV") + L" · " + RowCount() + L" · " + FormatCount(d->cols) +
                          (d->cols == 1 ? L" column" : L" columns") + L" · " + dn + L" · " + d->buf.encoding;
        if (limited_) st += L" · preview limit";
        if (sortCol_ >= 0) {
            std::wstring name = sortCol_ < (int)d->rows[0].size() ? d->rows[0][sortCol_] : Format(L"column %d", sortCol_ + 1);
            st += L" · sorted by " + name.substr(0, 40) + (sortDir_ > 0 ? L" ↑" : L" ↓");
        }
        host.SetStatus(st);
    }

    void CreateFormats() {
        auto* dw = host.DWrite();
        const Theme& th = host.GetTheme();
        float size = kFontSize * Z();
        auto mk = [&](ComPtr<IDWriteTextFormat>& f, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT al) {
            f.Reset();
            dw->CreateTextFormat(th.uiFont, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
            if (!f) return;
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetTextAlignment(al);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            dw->CreateEllipsisTrimmingSign(f.Get(), &ell);
            f->SetTrimming(&tr, ell.Get());
        };
        mk(cellFmt_, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
        mk(numCellFmt_, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
        mk(headFmt_, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
        mk(numFmt_, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
        iconFmt_.Reset();
        dw->CreateTextFormat(th.iconFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             10.f * Z(), L"", &iconFmt_);
        if (iconFmt_) {
            iconFmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            iconFmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        colX_.assign(1, 0.f);
        // +14 DIP per column keeps room for the sort arrow without truncating the header
        for (float w : data_->widths) colX_.push_back(colX_.back() + std::round((w + 14.f) * Z()));
        int digits = 1;
        for (size_t v = data_->pending ? 2000000 : size_t(Count()); v >= 10; v /= 10) ++digits;
        rowNumW_ = std::ceil((std::max(digits, 2) * 7.5f + 18.f) * Z());
    }

    void DrawCells(ID2D1DeviceContext* dc, const std::vector<std::wstring>& row, ItemCache<RowLayouts>& cache, int key,
                   float x0, float y, float h, bool header, int current = -1) {
        RowLayouts* rl = header ? &headerRow_ : cache.Find(key);
        if (header && !headerValid_) { headerRow_.assign(data_->cols, nullptr); headerValid_ = true; }
        if (!rl) rl = &cache.Put(key, RowLayouts(data_->cols));
        const Theme& th = host.GetTheme();
        brush_->SetColor(th.text);
        float z = Z();
        for (size_t c = 0; c < data_->cols && c < row.size(); ++c) {
            float cx = x0 + colX_[c], cw = colX_[c + 1] - colX_[c];
            if (cx + cw < rowNumW_ || cx > viewW_) continue;
            if (row[c].empty()) continue;
            auto& tl = (*rl)[c];
            if (!tl) {
                IDWriteTextFormat* f = header ? headFmt_.Get() : data_->numeric[c] ? numCellFmt_.Get() : cellFmt_.Get();
                UINT32 len = (UINT32)std::min<size_t>(row[c].size(), 2000);
                float lw = cw - kCellPad * 2 * z - (header ? 12.f * z : 0.f);
                std::wstring shown = row[c].substr(0, len);
                for (auto& ch : shown) if (ch == L'\r' || ch == L'\n') ch = L' ';
                host.DWrite()->CreateTextLayout(shown.c_str(), len, f, std::max(1.f, lw), h, &tl);
            }
            if (tl) dc->DrawTextLayout(D2D1::Point2F(cx + kCellPad * z, y), tl.Get(), int(c) == current ? curInk_.Get() : brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    std::shared_ptr<CsvData> data_;
    std::wstring path_;
    std::shared_ptr<const CsvIndex> index_;
    std::shared_ptr<const std::vector<int>> order_;   // null means physical order
    std::atomic<uint64_t> sortGen_{0}, copyGen_{0};
    mutable ItemCache<CsvRow> decoded_;
    std::vector<double> restore_;
    bool indexing_ = false, indexStarted_ = false, limited_ = false, jumpEnd_ = false;
    ComPtr<IDWriteTextFormat> cellFmt_, numCellFmt_, headFmt_, numFmt_, iconFmt_;
    std::vector<float> colX_;
    float rowNumW_ = 40;
    int zoom_ = 0;
    ItemCache<RowLayouts> cache_;   // keyed by data row
    bool headerValid_ = false;
    RowLayouts headerRow_;
    std::vector<Drawn> drawn_;
    bool hasSel_ = false, rowMode_ = false;
    Cell anchor_, active_;
    int sortCol_ = -1, sortDir_ = 0, hoverCol_ = -1, headerDown_ = -1, ctxCol_ = -1;
};

} // namespace

std::shared_ptr<Previewer> CreateCsvPreviewer(IHost& h) { return std::make_shared<CsvPreviewer>(h); }

} // namespace docs
} // namespace glimpse
