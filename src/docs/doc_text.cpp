// Text / code previewer: virtualized DirectWrite rendering (only visible lines get a layout),
// monospace + line numbers + horizontal scrolling for code/logs/data, proportional + word wrap
// for prose. Syntax highlighting per visible line; tokenizer state at each line start is
// precomputed on the worker for languages with multi-line constructs.
#include "doc_common.h"
#include <algorithm>
#include <cmath>

namespace glimpse {
namespace docs {
namespace {

constexpr uint64_t kTextCap = 8ull << 20;   // read at most the first 8 MB
constexpr float kMonoSize = 13.f, kProseSize = 15.f;

// View preferences chosen from the context menu stick for the rest of the session.
struct TextPrefs { bool wrapCode = false, wrapProse = true, lineNumbers = true; int zoomCode = 0, zoomProse = 0; };
TextPrefs g_prefs;

struct Loaded {
    TextBuf buf;
    std::vector<uint32_t> states;   // tokenizer state at the start of each entry (stateful langs)
    bool ok = false, pretty = false;
    TextStats stats;                // info panel (of the file as read, before JSON pretty-printing)
    std::wstring err;
};

struct SelPos {
    int line = 0;
    uint32_t pos = 0;
    bool operator<(const SelPos& o) const { return line < o.line || (line == o.line && pos < o.pos); }
    bool operator==(const SelPos& o) const { return line == o.line && pos == o.pos; }
};

class TextPreviewer final : public ScrollView {
public:
    TextPreviewer(IHost& h, bool sniff) : ScrollView(h), sniff_(sniff) {}

    void Open(const FileInfo& f) override {
        file_ = f;
        std::wstring lname = ToLower(f.name);
        lang_ = sniff_ ? LangPlain() : LangForFile(f.ext, lname);
        prose_ = LangProse(lang_);
        wrap_ = prose_ ? g_prefs.wrapProse : g_prefs.wrapCode;
        zoom_ = prose_ ? g_prefs.zoomProse : g_prefs.zoomCode;
        UINT cp = (f.ext == L"nfo" || f.ext == L"diz") ? 437 : CP_ACP;
        bool json = !sniff_ && std::wstring(LangName(lang_)) == L"JSON" && f.ext != L"jsonl" && f.ext != L"ndjson";
        const LangInfo* lang = lang_;
        bool sniff = sniff_;
        auto res = std::make_shared<Loaded>();
        std::wstring path = f.path;
        Async(
            [this, res, path, cp, json, lang, sniff] {
                auto cancelled = [this] { return Cancelled(); };
                res->ok = LoadText(path, kTextCap, sniff ? LoadMode::Sniff : LoadMode::Normal, cp, res->buf, res->err, cancelled);
                if (!res->ok) return;
                TextBuf& b = res->buf;
                res->stats = CountText(b);
                // Minified JSON: one huge line is unreadable; pretty-print it (only whole files < 4 MB).
                if (json && !b.truncated && b.text.size() < (4u << 20) &&
                    (b.logicalLines <= 3 || b.text.size() / std::max<uint32_t>(b.logicalLines, 1) > 300)) {
                    std::wstring pretty;
                    if (PrettyJson(b.text, pretty)) {
                        b.text.swap(pretty);
                        BuildLineIndex(b);
                        res->pretty = true;
                    }
                }
                if (LangStateful(lang) && !Cancelled()) {
                    size_t n = b.Count();
                    res->states.resize(n);
                    uint32_t st = 0;
                    for (size_t i = 0; i < n; ++i) {
                        res->states[i] = st;
                        std::wstring_view l = b.Line(i);
                        Tokenize(lang, l.data(), l.size(), st, nullptr);
                        if ((i & 0xFFFF) == 0 && Cancelled()) return;
                    }
                }
            },
            [this, res] { OnLoaded(res); });
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!buf_) return;
        InfoSection s = TextInfo(*buf_, stats_, sniff_ ? L"Plain text (detected)" : LangName(lang_));
        if (pretty_) s.rows.push_back({L"Shown", L"Pretty-printed (minified JSON)"});
        out.push_back(std::move(s));
        out.push_back(TextAdvancedInfo(*buf_, stats_));   // 2.2 advanced: BOM, longest line, indentation
    }

    void Close() override {
        ScrollView::Close();
        cache_.Clear();
        for (auto& b : tok_) b.Reset();
        buf_.reset();
        states_.clear();
        states_.shrink_to_fit();
        HeapCompact(GetProcessHeap(), 0);   // give the freed line index / text back to the OS
    }

    void OnDeviceLost() override {
        cache_.Clear();   // layouts hold brushes as drawing effects
        for (auto& b : tok_) b.Reset();
        brush_.Reset();
        selBrush_.Reset();
        hitBrush_.Reset();
        curHitBrush_.Reset();
    }

    void BuildMenu(Menu& m) override {
        m.Add(kCmdCopy, L"Copy", keys::First(L"doc.copy").c_str(), HasSelection());
        m.Add(kCmdSelectAll, L"Select all", keys::First(L"doc.select_all").c_str(), Count() > 0);
        m.Separator();
        AddFindItem(m);
        m.Separator();
        m.Add(kCmdWrap, L"Word wrap", nullptr, true, wrap_);
        m.Add(kCmdLineNumbers, L"Line numbers", nullptr, !prose_, !prose_ && g_prefs.lineNumbers);
        AddFontMenu(m);
    }

    void OnMenu(UINT id) override {
        switch (id) {
        case kCmdCopy: CopySelection(); return;
        case kCmdSelectAll: SelectAll(); return;
        case kCmdWrap: SetWrap(!wrap_); return;
        case kCmdLineNumbers:
            g_prefs.lineNumbers = !g_prefs.lineNumbers;
            cache_.Clear();
            ResetScrollCache();
            ScrollBy(0);
            ClampX();
            host.Invalidate();
            return;
        }
        ScrollView::OnMenu(id);
    }

protected:
    int Count() const override { return buf_ ? (int)buf_->Count() : 0; }
    float PadTop() const override { return prose_ ? 14.f : 6.f; }
    float PadBottom() const override { return prose_ ? 24.f : 16.f; }
    float LineStep() const override { return lineH_; }
    float FixedLeft() const override { return Gutter() ? gutterW_ : 0.f; }
    float ContentWidth() const override {
        if (wrap_ || !buf_) return 0;
        return std::max(estW_, measuredW_) + kTextPad * 2 + 12 + (prose_ ? 16.f : 0.f);
    }

    float ItemHeight(int i) override {
        if (!wrap_) return lineH_;
        return Layout(i).h;
    }

    void OnWidthChanged() override {
        if (wrap_) cache_.Clear();
    }

    void Zoom(int steps) override {
        float old = lineH_;
        zoom_ = steps == 0 ? 0 : std::clamp(zoom_ + steps, -6, 14);
        (prose_ ? g_prefs.zoomProse : g_prefs.zoomCode) = zoom_;
        CreateFormats();
        cache_.Clear();
        ResetScrollCache();
        if (old > 0) topOff_ *= lineH_ / old;
        ScrollBy(0);
        ClampX();
        UpdateStatus();
    }

    void BeginFrame(ID2D1DeviceContext* dc) override {
        const Theme& th = host.GetTheme();
        if (!tok_[0]) {
            for (int k = 0; k < TK_Count; ++k)
                dc->CreateSolidColorBrush(k == TK_Text ? th.text : TokenColor(TokKind(k), th.dark), &tok_[k]);
        }
        if (!selBrush_) dc->CreateSolidColorBrush(WithAlpha(th.accent, th.dark ? 0.32f : 0.25f), &selBrush_);
        EnsureHitBrushes(dc);
        cache_.Trim(top_, 1200, 300);
        drawn_.clear();
        if (FixedLeft() > 0) {
            dc->PushAxisAlignedClip(D2D1::RectF(FixedLeft(), 0, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
            clipped_ = true;
        }
    }

    void DrawItem(ID2D1DeviceContext* dc, int i, float y, float h) override {
        (void)h;
        Entry& e = Layout(i);
        float x = TextX();
        drawn_.push_back({i, y});
        // find matches
        auto [m0, m1] = MatchesIn(i);
        for (const FindMatch* m = m0; m && m != m1; ++m) {
            DWRITE_HIT_TEST_METRICS hm[16];
            UINT32 cnt = 0;
            if (SUCCEEDED(e.tl->HitTestTextRange(m->pos, m->len, x, y, hm, 16, &cnt)))
                for (UINT32 k = 0; k < cnt; ++k)
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hm[k].left - 1, hm[k].top, hm[k].left + hm[k].width + 1, hm[k].top + hm[k].height), 2, 2),
                                             IsCurrent(m) ? curHitBrush_.Get() : hitBrush_.Get());
        }
        // selection
        if (hasSel_ && !(selA_ == selB_)) {
            SelPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
            if (i >= a.line && i <= b.line) {
                uint32_t len = (uint32_t)buf_->Line(i).size();
                uint32_t s0 = i == a.line ? a.pos : 0, s1 = i == b.line ? b.pos : len;
                if (s1 > s0) {
                    DWRITE_HIT_TEST_METRICS hm[32];
                    UINT32 cnt = 0;
                    if (SUCCEEDED(e.tl->HitTestTextRange(s0, s1 - s0, x, y, hm, 32, &cnt)))
                        for (UINT32 k = 0; k < cnt; ++k)
                            dc->FillRectangle(D2D1::RectF(hm[k].left, hm[k].top, hm[k].left + hm[k].width, hm[k].top + hm[k].height), selBrush_.Get());
                }
                if (i < b.line) {   // line break of a selected line
                    DWRITE_TEXT_METRICS m{};
                    e.tl->GetMetrics(&m);
                    float ex = x + (wrap_ ? 0 : m.widthIncludingTrailingWhitespace);
                    if (wrap_) {
                        DWRITE_HIT_TEST_METRICS hm{}; float px, py;
                        e.tl->HitTestTextPosition(len, FALSE, &px, &py, &hm);
                        ex = x + px;
                        dc->FillRectangle(D2D1::RectF(ex, y + py, ex + 6, y + py + hm.height), selBrush_.Get());
                    } else {
                        dc->FillRectangle(D2D1::RectF(ex, y, ex + 6, y + lineH_), selBrush_.Get());
                    }
                }
            }
        }
        dc->DrawTextLayout(D2D1::Point2F(x, y), e.tl.Get(), tok_[TK_Text].Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }

    void EndFrame(ID2D1DeviceContext* dc) override {
        if (clipped_) { dc->PopAxisAlignedClip(); clipped_ = false; }
        if (!Gutter() || !buf_) return;
        const Theme& th = host.GetTheme();
        // gutter with line numbers
        brush_->SetColor(th.dark ? WithAlpha(th.panel, 0.55f) : WithAlpha(th.panel, 0.6f));
        dc->FillRectangle(D2D1::RectF(0, 0, gutterW_, viewH_), brush_.Get());
        brush_->SetColor(th.border);
        dc->FillRectangle(D2D1::RectF(gutterW_ - 1, 0, gutterW_, viewH_), brush_.Get());
        brush_->SetColor(WithAlpha(th.textDim, 0.85f));
        wchar_t num[16];
        for (auto& d : drawn_) {
            uint32_t ln = buf_->LineNumber(d.i);
            if (!ln) continue;
            int len = swprintf_s(num, L"%u", ln);
            dc->DrawText(num, len, gutterFmt_.Get(), D2D1::RectF(0, d.y, gutterW_ - 10, d.y + lineH_), brush_.Get(),
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    bool InTextArea(D2D1_POINT_2F pt) override { return buf_ && pt.x >= FixedLeft() && pt.x < viewW_ - 12; }

    void ContextPoint(D2D1_POINT_2F pt) override {
        // Right-click inside the selection keeps it (for Copy); elsewhere it moves the caret there.
        if (!buf_ || !InTextArea(pt)) return;
        SelPos p = HitTest(pt);
        if (HasSelection()) {
            SelPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
            if (!(p < a) && !(b < p)) return;
        }
        selA_ = selB_ = p;
        hasSel_ = true;
    }

    bool SelectWordAt(D2D1_POINT_2F pt) override {
        if (!buf_ || !InTextArea(pt)) return false;
        SelPos p = HitTest(pt);
        std::wstring_view l = buf_->Line(p.line);
        uint32_t a = p.pos, b = p.pos;
        if (a < l.size() && IsWordChar(l[a])) {
            while (a > 0 && IsWordChar(l[a - 1])) --a;
            while (b < l.size() && IsWordChar(l[b])) ++b;
        } else if (a > 0 && IsWordChar(l[a - 1])) {
            while (a > 0 && IsWordChar(l[a - 1])) --a;
        } else if (b < l.size()) {
            ++b;
        }
        selA_ = {p.line, a};
        selB_ = {p.line, b};
        hasSel_ = true;
        return true;
    }

    SearchFn MakeSearch(const std::wstring& q, bool mc) override {
        auto buf = buf_;
        if (!buf) return {};
        return [buf, q, mc](std::vector<FindMatch>& out, const std::function<bool()>& stop) {
            const std::wstring& t = buf->text;
            const auto& st = buf->starts;
            size_t n = buf->Count(), line = 0, checked = 0;
            bool aborted = false;
            FindAll(t.data(), t.size(), q, mc, [&](size_t off) {
                while (line + 1 < n && st[line + 1] <= off) ++line;
                uint32_t pos = uint32_t(off - st[line]);
                size_t ll = buf->Line(line).size();
                uint32_t len = (uint32_t)std::min<size_t>(q.size(), ll > pos ? ll - pos : 0);
                if (len) out.push_back({(int)line, pos, len});
                if ((++checked & 1023) == 0 && stop()) { aborted = true; return false; }
                return out.size() < kMaxMatches;
            });
            (void)aborted;
        };
    }

    std::wstring FindSeed() override {
        if (!HasSelection()) return {};
        SelPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
        if (a.line != b.line || b.pos - a.pos > 100) return {};
        return std::wstring(buf_->Line(a.line).substr(a.pos, b.pos - a.pos));
    }

    void RevealMatch(const FindMatch& m) override {
        ScrollView::RevealMatch(m);
        if (wrap_ || !buf_) return;
        // horizontal: bring the match into the text area
        Entry& e = Layout(m.item);
        float px = 0, py = 0;
        DWRITE_HIT_TEST_METRICS hm{};
        e.tl->HitTestTextPosition(m.pos, FALSE, &px, &py, &hm);
        float avail = viewW_ - FixedLeft() - kTextPad * 2 - 16;
        float rel = px - scrollX_;
        if (rel < 0 || rel + 40 > avail) { scrollX_ = std::max(0.f, px - avail / 3); ClampX(); }
    }

    bool SelectBegin(D2D1_POINT_2F pt, bool extend) override {
        if (!InTextArea(pt)) return false;
        SelPos p = HitTest(pt);
        if (extend && hasSel_) selB_ = p;
        else { selA_ = selB_ = p; }
        hasSel_ = true;
        return true;
    }
    void SelectMove(D2D1_POINT_2F pt) override { if (hasSel_) selB_ = HitTest(pt); }

    bool DocKey(UINT vk, bool ctrl, bool shift) override {
        (void)shift;
        if (buf_ && keys::Is(L"doc.select_all", vk, ctrl, shift)) { SelectAll(); return true; }
        if (HasSelection() && keys::Is(L"doc.copy", vk, ctrl, shift)) { CopySelection(); return true; }   // else the host copies the file
        return false;
    }

private:
    struct Entry { ComPtr<IDWriteTextLayout> tl; float h = 0; };
    struct Drawn { int i; float y; };
    static constexpr float kTextPad = 10.f;

    bool Gutter() const { return !prose_ && g_prefs.lineNumbers; }
    float TextX() const {
        if (prose_) return wrap_ ? std::max(16.f, (viewW_ - ProseWidth()) / 2) : 16.f - scrollX_;
        return FixedLeft() + kTextPad - scrollX_;
    }
    float ProseWidth() const { return std::max(60.f, std::min(viewW_ - 40.f, 980.f)); }
    float WrapWidth() const {
        if (prose_) return ProseWidth();
        return std::max(60.f, viewW_ - FixedLeft() - kTextPad * 2 - 14.f);
    }
    bool HasSelection() const { return hasSel_ && !(selA_ == selB_); }
    void SelectAll() {
        if (!buf_ || !Count()) return;
        int n = Count();
        selA_ = {0, 0};
        selB_ = {n - 1, (uint32_t)buf_->Line(n - 1).size()};
        hasSel_ = true;
        host.Invalidate();
    }
    DWRITE_WORD_WRAPPING WrapMode() const {
        return wrap_ ? (prose_ ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_EMERGENCY_BREAK) : DWRITE_WORD_WRAPPING_NO_WRAP;
    }
    void SetWrap(bool on) {
        wrap_ = on;
        (prose_ ? g_prefs.wrapProse : g_prefs.wrapCode) = on;
        if (fmt_) fmt_->SetWordWrapping(WrapMode());
        cache_.Clear();
        measuredW_ = 0;
        scrollX_ = 0;
        topOff_ = 0;
        ResetScrollCache();
        ScrollBy(0);
        host.Invalidate();
    }

    void OnLoaded(const std::shared_ptr<Loaded>& res) {
        if (!res->ok) { host.Fail(L"text: " + res->err); return; }
        buf_ = std::make_shared<TextBuf>(std::move(res->buf));
        states_ = std::move(res->states);
        pretty_ = res->pretty;
        stats_ = res->stats;
        InitView();
        CreateFormats();
        // Window size: wide enough for the longest line (within reason), tall enough for short files.
        float s = host.Scale();
        int lines = Count();
        float w, h;
        if (prose_) {
            w = std::clamp(buf_->maxLen * charW_ * 0.9f + 60.f, 560.f, 1000.f);
            h = lines < 40 ? std::clamp(lines * lineH_ * 1.3f + PadTop() + PadBottom(), 320.f, 760.f) : 760.f;
        } else {
            w = std::clamp(gutterW_ + buf_->maxLen * charW_ + kTextPad * 2 + 24.f, 560.f, 1000.f);
            h = std::clamp(lines * lineH_ + PadTop() + PadBottom(), 320.f, 760.f);
        }
        host.SetContentSize(int(w * s), int(h * s));
        InitView();   // SetContentSize may have resized the window synchronously
        UpdateStatus();
        SetReady();

    }

    void UpdateStatus() {
        if (!buf_) return;
        std::wstring st = buf_->encoding + L" · " + FormatCount(buf_->logicalLines) + (buf_->logicalLines == 1 ? L" line" : L" lines");
        st += L" · ";
        st += sniff_ ? L"Text" : LangName(lang_);
        if (pretty_) st += L" (formatted)";
        if (zoom_) st += Format(L" · %d%%", int(std::lround(std::pow(1.1, zoom_) * 100)));
        if (buf_->truncated) st += L" · Showing first " + FormatSize(buf_->bytesRead) + L" of " + FormatSize(buf_->fileSize);
        host.SetStatus(st);
    }

    void CreateFormats() {
        auto* dw = host.DWrite();
        const Theme& th = host.GetTheme();
        float size = (prose_ ? kProseSize : kMonoSize) * (float)std::pow(1.1, zoom_);
        const wchar_t* fam = prose_ ? th.uiFont : th.monoFont;
        fmt_.Reset();
        gutterFmt_.Reset();
        dw->CreateTextFormat(fam, nullptr, prose_ ? DWRITE_FONT_WEIGHT_NORMAL : th.monoWeight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             size, L"", &fmt_);
        if (!fmt_) return;
        // Metrics from a sample layout: char width (mono) and natural line height.
        ComPtr<IDWriteTextLayout> tl;
        const wchar_t* sample = L"0000000000";
        dw->CreateTextLayout(sample, 10, fmt_.Get(), 10000, 1000, &tl);
        DWRITE_TEXT_METRICS m{};
        DWRITE_LINE_METRICS lm{};
        UINT32 cnt = 0;
        if (tl) { tl->GetMetrics(&m); tl->GetLineMetrics(&lm, 1, &cnt); }
        charW_ = m.widthIncludingTrailingWhitespace > 0 ? m.widthIncludingTrailingWhitespace / 10 : size * 0.6f;
        float natural = lm.height > 0 ? lm.height : size * 1.3f;
        float base = lm.baseline > 0 ? lm.baseline : size;
        lineH_ = std::ceil(natural * (prose_ ? 1.22f : 1.12f));
        // Uniform spacing: fallback fonts (CJK, emoji) must not change the line height.
        fmt_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineH_, base + (lineH_ - natural) / 2);
        fmt_->SetWordWrapping(WrapMode());
        float spaceW = charW_;
        if (prose_) {
            ComPtr<IDWriteTextLayout> sp;
            dw->CreateTextLayout(L"    ", 4, fmt_.Get(), 1000, 100, &sp);
            DWRITE_TEXT_METRICS sm{};
            if (sp) { sp->GetMetrics(&sm); spaceW = sm.widthIncludingTrailingWhitespace / 4; }
        }
        fmt_->SetIncrementalTabStop(std::max(1.f, spaceW * 4));
        if (!prose_) {
            dw->CreateTextFormat(th.monoFont, nullptr, th.monoWeight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 size * 0.92f, L"", &gutterFmt_);
            if (gutterFmt_) {
                gutterFmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                gutterFmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                gutterFmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
            int digits = 1;
            for (uint32_t v = buf_ ? buf_->logicalLines : 1; v >= 10; v /= 10) ++digits;
            gutterW_ = std::ceil(std::max(digits, 3) * charW_ * 0.92f + 22.f);
            estW_ = buf_ ? buf_->maxLen * charW_ : 0;
        }
        measuredW_ = 0;
    }

    Entry& Layout(int i) {
        if (Entry* e = cache_.Find(i)) return *e;
        Entry e;
        std::wstring_view line = buf_->Line(i);
        float maxW = wrap_ ? WrapWidth() : 200000.f;
        host.DWrite()->CreateTextLayout(line.data(), (UINT32)line.size(), fmt_.Get(), maxW, lineH_, &e.tl);
        if (!e.tl) {   // should not happen; keep the view consistent
            host.DWrite()->CreateTextLayout(L"", 0, fmt_.Get(), maxW, lineH_, &e.tl);
        }
        if (LangHighlights(lang_) && tok_[0] && e.tl) {
            uint32_t st = states_.empty() ? 0 : states_[i];
            toks_.clear();
            Tokenize(lang_, line.data(), line.size(), st, &toks_);
            for (auto& t : toks_) e.tl->SetDrawingEffect(tok_[t.kind].Get(), DWRITE_TEXT_RANGE{t.start, t.len});
        }
        DWRITE_TEXT_METRICS m{};
        if (e.tl) e.tl->GetMetrics(&m);
        e.h = wrap_ ? std::max(lineH_, m.height) : lineH_;
        if (!wrap_) measuredW_ = std::max(measuredW_, m.widthIncludingTrailingWhitespace);
        // Built before the first frame created the brushes: usable for measuring, but don't cache
        // it uncolored.
        if (LangHighlights(lang_) && !tok_[0]) { tmp_ = std::move(e); return tmp_; }
        return cache_.Put(i, std::move(e));
    }

    SelPos HitTest(D2D1_POINT_2F pt) {
        int n = Count();
        if (n == 0) return {};
        float top = 0;
        int i = ItemAtY(std::max(pt.y, 0.f), &top);
        if (i < 0) return {n - 1, (uint32_t)buf_->Line(n - 1).size()};
        if (pt.y < 0 && i == top_ && topOff_ <= 0) return {i, 0};
        Entry& e = Layout(i);
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS m{};
        e.tl->HitTestPoint(pt.x - TextX(), pt.y - top - ItemTopPad(i), &trailing, &inside, &m);
        uint32_t pos = m.textPosition + (trailing ? m.length : 0);
        return {i, std::min<uint32_t>(pos, (uint32_t)buf_->Line(i).size())};
    }

    void CopySelection() {
        if (!hasSel_ || selA_ == selB_ || !buf_) return;
        SelPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
        std::wstring out;
        for (int i = a.line; i <= b.line; ++i) {
            std::wstring_view l = buf_->Line(i);
            uint32_t s0 = i == a.line ? a.pos : 0, s1 = i == b.line ? b.pos : (uint32_t)l.size();
            if (s1 > s0) out.append(l.substr(s0, s1 - s0));
            if (i < b.line && buf_->LineNumber(i + 1) != 0) out += L"\r\n";
        }
        CopyTextToClipboard(host.Window(), out);
    }

    bool sniff_;
    FileInfo file_;
    const LangInfo* lang_ = nullptr;
    bool prose_ = false, pretty_ = false;
    std::shared_ptr<TextBuf> buf_;
    TextStats stats_;
    std::vector<uint32_t> states_;
    ComPtr<IDWriteTextFormat> fmt_, gutterFmt_;
    ComPtr<ID2D1SolidColorBrush> tok_[TK_Count];
    ComPtr<ID2D1SolidColorBrush> selBrush_;
    float charW_ = 7, lineH_ = 18, gutterW_ = 0, estW_ = 0, measuredW_ = 0;
    int zoom_ = 0;
    ItemCache<Entry> cache_;
    Entry tmp_;
    std::vector<Token> toks_;
    std::vector<Drawn> drawn_;
    bool clipped_ = false;
    bool wrap_ = false;
    bool hasSel_ = false;

    SelPos selA_, selB_;
};

} // namespace

std::shared_ptr<Previewer> CreateTextPreviewer(IHost& h) { return std::make_shared<TextPreviewer>(h, false); }
std::shared_ptr<Previewer> CreateSniffPreviewer(IHost& h) { return std::make_shared<TextPreviewer>(h, true); }

} // namespace docs
} // namespace glimpse
