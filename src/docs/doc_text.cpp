// Text / code previewer: virtualized DirectWrite rendering (only visible lines get a layout),
// monospace + line numbers + horizontal scrolling for code/logs/data, proportional + word wrap
// for prose. Syntax highlighting per visible line; tokenizer state at each line start is
// precomputed on the worker for languages with multi-line constructs.
#include "doc_json.h"
#include "model/model_path.h"
#include <algorithm>
#include <cmath>

namespace glimpse {
namespace docs {
namespace {

constexpr uint64_t kTextCap = 8ull << 20;   // read at most 8 MB at a time
constexpr float kMonoSize = 13.f, kProseSize = 15.f;

// View preferences chosen from the context menu stick for the rest of the session.
struct TextPrefs { bool wrapCode = false, wrapProse = true, lineNumbers = true; int zoomCode = 0, zoomProse = 0; };
TextPrefs g_prefs;

struct Loaded {
    TextBuf buf;
    std::vector<uint32_t> states;   // tokenizer state at the start of each entry (stateful langs)
    std::wstring original;
    bool ok = false, pretty = false;
    TextStats stats;                // info panel (of the file as read, before JSON pretty-printing)
    TextStats whole;                // ... up to the last line break, at `wholeTo`: a log goes on after it
    size_t wholeTo = 0;
    uint32_t goFrom = 0, goTo = 0;  // the value that was selected in the tree
    std::wstring err;

    void Count(const TextStats& before, size_t from) {
        const std::wstring_view t = buf.text;
        const size_t nl = t.rfind(L'\n');
        whole = before;
        wholeTo = nl == t.npos || nl + 1 < from ? from : nl + 1;
        whole.Add(CountText(t.substr(from, wholeTo - from)));
        stats = whole;
        stats.Add(CountText(t.substr(wholeTo)));
        stats.lines = buf.logicalLines;
    }
};

// Programs add to these while they run.
bool IsLog(const std::wstring& ext, const std::wstring& name) { return ext == L"log" || ext == L"out" || ext == L"err" || name.find(L".log.") != name.npos || name == L"syslog"; }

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
        log_ = follow_ = IsLog(f.ext, ToLower(f.name));
        std::wstring lname = ToLower(f.name);
        lang_ = sniff_ ? LangPlain() : LangForFile(f.ext, lname);
        prose_ = LangProse(lang_) && !host.CanSwitchTextView();
        wrap_ = prose_ ? g_prefs.wrapProse : g_prefs.wrapCode;
        zoom_ = prose_ ? g_prefs.zoomProse : g_prefs.zoomCode;
        if ((f.ext == L"ipynb" || f.ext == L"dae" || f.content == FileInfo::Content::Motion || model::IsPathExt(f.ext)) && json::NotebookAnew(host, f.path)) {
            host.Post([h = &host, weak = weak_from_this()] { if (const auto p = weak.lock(); p && !p->Cancelled()) h->HostAction(L"reload"); });
            return;
        }
        carried_ = json::Carried(f.path);
        TextPart part;
        part.last = log_;   // the end of a long log is what one looks for
        // Small logs historically open at the top. Large logs open at the
        // tail. The first and expanded reads must agree about that choice.
        const bool first = f.size > kProgressiveSize && !sniff_ && carried_ == UINT32_MAX &&
            !json::IsJson(f.ext) && !host.CanSwitchTextView();
        if (first && f.size <= kTextCap) part.last = false;
        Load(part, [this, part, first](const std::shared_ptr<Loaded>& res) {
            expand_ = first && res->ok && res->buf.truncated;
            initial_ = part;
            OnLoaded(res);
        }, first ? kFirstWindow : kTextCap);
    }

    void Load(const TextPart& part, std::function<void(const std::shared_ptr<Loaded>&)> done,
              uint64_t cap = kTextCap, bool background = false) {
        const auto request = ++request_;
        expand_ = false;
        background_ = background;
        loading_ = true;
        const FileInfo& f = file_;
        UINT cp = (f.ext == L"nfo" || f.ext == L"diz") ? 437 : CP_ACP;
        bool json = !sniff_ && std::wstring(LangName(lang_)) == L"JSON" && f.ext != L"jsonl" && f.ext != L"ndjson";
        const LangInfo* lang = lang_;
        bool sniff = sniff_;
        auto res = std::make_shared<Loaded>();
        std::wstring path = f.path;
        Async(
            [this, res, path, cp, json, lang, sniff, part, cap, request, carried = std::exchange(carried_, UINT32_MAX), lines = json::IsLines(f.ext)] {
                auto cancelled = [this, request] { return Cancelled() || request_ != request; };
                res->ok = LoadText(path, cap, sniff ? LoadMode::Sniff : LoadMode::Normal, cp, res->buf, res->err, cancelled, &part);
                if (!res->ok) return;
                TextBuf& b = res->buf;
                res->Count({}, 0);
                // Minified JSON: one huge line is unreadable; pretty-print it (only whole files < 4 MB).
                if (json && !b.truncated && b.text.size() < (4u << 20) &&
                    (b.logicalLines <= 3 || b.text.size() / std::max<uint32_t>(b.logicalLines, 1) > 300)) {
                    std::wstring pretty;
                    if (PrettyJson(b.text, pretty)) {
                        res->original = std::move(b.text);
                        b.text = std::move(pretty);
                        BuildLineIndex(b);
                        res->pretty = true;
                    }
                }
                if (carried != UINT32_MAX) {
                    json::Tree t;
                    json::Parse(b.text, lines, t, cancelled);
                    if (carried < t.nodes.size()) {
                        const auto& v = t.nodes[carried];
                        res->goFrom = v.keyLen ? v.key : v.at;
                        res->goTo = v.at + (v.Holds() ? 1 : v.len);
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
                        if ((i & 1023) == 0 && cancelled()) return;
                    }
                }
            },
            [this, res, done, request] {
                if (request_ != request) return;
                background_ = loading_ = false;
                done(res);
            });
    }

    bool Grew(uint64_t size) override {
        if (!buf_ || pretty_ || (!follow_ && !log_)) return false;
        grown_ = std::max(grown_, size);
        if (!loading_ && !expand_) ReadNew();
        return true;
    }

    // The part of the file, and whether its end is followed: also when the file was replaced by a new one (a log that starts over).
    std::vector<double> SaveView() override {
        auto v = ScrollView::SaveView();
        v.push_back(buf_ ? double(buf_->begin) : 0);
        v.push_back(follow_ ? AtBottom() ? 2 : 1 : 0);
        DumpForTest();
        return v;
    }
    void RestoreView(const std::vector<double>& v) override {
        if (v.size() != 5 || !buf_) return;
        follow_ = v[4] > 0;
        const std::vector<double> at(v.begin(), v.begin() + 3);
        if (v[4] == 2) { GoEnd(); return; }
        TextPart part;
        part.from = uint64_t(v[3]);
        part.exact = true;
        // A saved anchor can be past the opening sample. Load its original
        // window before clamping the line, otherwise a refresh jumps up.
        if ((part.from == buf_->begin && at[0] < Count()) || part.from >= buf_->fileSize) ScrollView::RestoreView(at);
        else Load(part, [this, at](const std::shared_ptr<Loaded>& res) { if (Show(res)) ScrollView::RestoreView(at); });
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
        checkpoints_.clear();
    }

    void OnDeviceLost() override {
        cache_.Clear();   // layouts hold brushes as drawing effects
        for (auto& b : tok_) b.Reset();
        brush_.Reset();
        selBrush_.Reset();
        ResetHitBrushes();
    }

    void BuildMenu(Menu& m) override {
        m.Add(kCmdCopy, L"Copy", m.Shortcut(L"doc.copy", HasSelection()), HasSelection());
        m.Add(kCmdSelectAll, L"Select all", keys::First(L"doc.select_all").c_str(), Count() > 0);
        if (Json()) {
            m.Add(kJsonPath, L"Copy JSON path", nullptr, hasSel_);
            m.Separator();
            m.Add(kJsonTree, L"Show as tree");
            if (file_.ext == L"ipynb") m.Add(kNotebook, L"Show as notebook");
        }
        if (file_.content == FileInfo::Content::Motion) { m.Separator(); m.Add(kNotebook, L"Show as animation"); }
        if (file_.ext == L"dae" && json::NotebookAs(file_.path) == json::As::Text) { m.Separator(); m.Add(kNotebook, L"Show as 3D model"); }
        if (model::IsPathExt(file_.ext) && json::NotebookAs(file_.path) == json::As::Text) { m.Separator(); m.Add(kNotebook, L"Show as tool path"); }
        m.Separator();
        AddTextActions(m);
        AddFindItem(m);
        m.Separator();
        if (buf_ && buf_->truncated) {
            const bool more = MoreAfter();
            auto& sub = m.Sub(L"Part of the file", !loading_ || background_);
            sub.Add(kPartFirst, L"Beginning", keys::First(L"doc.top").c_str(), buf_->begin > 0);
            sub.Add(kPartBefore, L"Before this", nullptr, buf_->begin > 0);
            sub.Add(kPartAfter, L"After this", nullptr, more);
            sub.Add(kPartLast, L"End", keys::First(L"doc.bottom").c_str(), more);
        }
        auto& display = m.Sub(L"Text display");
        if (buf_ && !pretty_) display.Add(kFollow, L"Follow new lines", nullptr, true, follow_);
        display.Add(kCmdWrap, L"Word wrap", nullptr, true, wrap_);
        display.Add(kCmdLineNumbers, L"Line numbers", nullptr, !prose_, !prose_ && g_prefs.lineNumbers);
        AddFontMenu(m);
    }

    void OnMenu(UINT id) override {
        switch (id) {
        case kCmdCopy: CopySelection(); return;
        case kCmdSelectAll: SelectAll(); return;
        case kCmdWrap: SetWrap(!wrap_); return;
        case kJsonPath: AtCaret(false); return;
        case kJsonTree: AtCaret(true); return;
        case kNotebook: json::SetNotebookAs(host, file_.path, json::As::Cells); host.HostAction(L"reload"); return;
        case kPartFirst: GoPart(-2); return;
        case kPartBefore: GoPart(-1); return;
        case kPartAfter: GoPart(1); return;
        case kPartLast: GoEnd(); return;
        case kFollow:
            follow_ = !follow_;
            if (follow_) GoEnd();
            UpdateStatus();
            return;
        case kCmdLineNumbers:
            g_prefs.lineNumbers = !g_prefs.lineNumbers;
            CountBefore();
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
    const std::wstring& SourceText() const override { return pretty_ ? original_ : buf_->text; }
    bool PartialSource() const override { return buf_->truncated || buf_->begin != 0; }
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
        std::optional<HitInk> ink;
        for (const FindMatch* m = m0; m && m != m1; ++m) {
            for (auto& r : RangeBoxes(e.tl.Get(), m->pos, m->len, x, y))
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left - 1, r.top, r.left + r.width + 1, r.top + r.height), 2, 2),
                                         IsCurrent(m) ? curHitBrush_.Get() : hitBrush_.Get());
            if (IsCurrent(m)) ink.emplace(e.tl.Get(), m->pos, m->len, curInk_.Get());
        }
        // selection
        if (hasSel_ && !(selA_ == selB_)) {
            SelPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
            if (i >= a.line && i <= b.line) {
                uint32_t len = (uint32_t)buf_->Line(i).size();
                uint32_t s0 = i == a.line ? a.pos : 0, s1 = i == b.line ? b.pos : len;
                if (s1 > s0)
                    for (auto& r : RangeBoxes(e.tl.Get(), s0, s1 - s0, x, y))
                        dc->FillRectangle(D2D1::RectF(r.left, r.top, r.left + r.width, r.top + r.height), selBrush_.Get());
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

    void SayItem(int i, float, std::vector<std::wstring>& lines) const override { Say(lines, buf_->Line(size_t(i))); }

    void EndFrame(ID2D1DeviceContext* dc) override {
        if (clipped_) { dc->PopAxisAlignedClip(); clipped_ = false; }
        if (expand_) {
            expand_ = false;
            host.Post([this, weak = weak_from_this(), request = request_.load()] {
                auto self = weak.lock();
                if (self && !self->Cancelled() && request_ == request && !loading_) Expand();
            });
        }
        if (Following() != following_) { auto self = weak_from_this(); host.Post([this, self] { if (const auto p = self.lock(); p && !p->Cancelled()) UpdateStatus(); }); }
        if (!Gutter() || !buf_) return;
        const Theme& th = host.GetTheme();
        // gutter with line numbers
        brush_->SetColor(th.dark ? WithAlpha(th.panel, 0.55f) : WithAlpha(th.panel, 0.6f));
        dc->FillRectangle(D2D1::RectF(0, 0, gutterW_, viewH_), brush_.Get());
        brush_->SetColor(th.border);
        dc->FillRectangle(D2D1::RectF(gutterW_ - 1, 0, gutterW_, viewH_), brush_.Get());
        brush_->SetColor(WithAlpha(th.textDim, 0.85f));
        wchar_t num[24];
        for (auto& d : drawn_) {
            uint32_t ln = buf_->LineNumber(d.i);
            if (!ln || before_ < 0) continue;
            int len = swprintf_s(num, L"%lld", (long long)(before_ + ln));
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

    std::pair<float, float> MatchSpan(const FindMatch& m) override {
        if (!wrap_) return ScrollView::MatchSpan(m);
        float px = 0, py = 0;
        DWRITE_HIT_TEST_METRICS hm{};
        Layout(m.item).tl->HitTestTextPosition(m.pos, FALSE, &px, &py, &hm);
        return {hm.top, hm.top + hm.height};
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
        if (!buf_ || (loading_ && !background_)) return false;
        // Past the edges of the part that is loaded.
        if (buf_->begin > 0 && keys::Is(L"doc.top", vk, ctrl, shift)) { GoPart(-2); return true; }
        if (buf_->begin > 0 && AtTop() && keys::Is(L"doc.page_up", vk, ctrl, shift)) { GoPart(-1); return true; }
        if (MoreAfter() && keys::Is(L"doc.bottom", vk, ctrl, shift)) { GoEnd(); return true; }
        if (MoreAfter() && AtBottom() && keys::Is(L"doc.page_down", vk, ctrl, shift)) { GoPart(1); return true; }
        return false;
    }

private:
    struct Entry { ComPtr<IDWriteTextLayout> tl; float h = 0; };
    struct Drawn { int i; float y; };
    static constexpr float kTextPad = 10.f;

    enum : UINT { kPartFirst = 700, kPartBefore, kPartAfter, kPartLast, kFollow, kJsonPath, kJsonTree, kNotebook };

    // PLUTO_TEST_DUMP_INFO=1 (tests): which part is shown, its words as a checksum, and the first and last lines on screen.
    void DumpForTest() {
        wchar_t v[4];
        if (!GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4) || !buf_) return;
        using Crc = DWORD(NTAPI*)(DWORD, const void*, INT);
        const auto crc = Crc(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlComputeCrc32"));
        const DWORD sum = crc ? crc(0, buf_->text.data(), INT(buf_->text.size() * 2)) : 0;
        const int last = drawn_.empty() ? 0 : std::min(drawn_.back().i, Count() - 1);
        auto words = [&](int i) { return i < Count() ? WideToUtf8(std::wstring(buf_->Line(size_t(i)).substr(0, 60))) : std::string(); };
        printf("text part %llu %llu of %llu lines %u before %lld entries %d sum %08lx follow %d stats %llu %llu %llu find %d of %zu\ntext top %lld %s\ntext end %lld %s\n", buf_->begin, buf_->end, buf_->fileSize, buf_->logicalLines,
               (long long)before_, Count(), sum, int(Following()), stats_.rows, stats_.words, stats_.chars, curMatch_, matches_.size(), (long long)(before_ + (Count() ? buf_->LineNumber(size_t(top_)) : 0)), words(top_).c_str(),
               (long long)(before_ + (Count() ? buf_->LineNumber(size_t(last)) : 0)), words(last).c_str());
        fflush(stdout);
    }

    // ---------------------------------------------------------------- parts of a long file, and files that grow
    bool MoreAfter() const { return buf_ && buf_->end + 4 < std::max(buf_->fileSize, grown_); }
    bool Following() { return follow_ && grew_ && !MoreAfter() && AtBottom(); }

    void GoPart(int d) {   // -2 the beginning, -1 before, 1 after
        if ((loading_ && !background_) || !buf_) return;
        TextPart p;
        if (d == -1) { p.to = buf_->begin; p.from = p.to > kTextCap ? p.to - kTextCap : 0; }
        else if (d == 1) { p.from = buf_->end; p.exact = true; }
        Load(p, [this, d](const std::shared_ptr<Loaded>& res) {
            if (!Show(res)) return;
            if (d == -1) ToBottom(); else ScrollToItem(0);
        });
        host.SetStatus(L"Loading…");
    }
    void GoEnd() {
        if (!buf_) return;
        if (!MoreAfter()) { ToBottom(); return; }
        if (loading_ && !background_) return;
        TextPart p;
        p.last = true;
        Load(p, [this](const std::shared_ptr<Loaded>& res) { if (Show(res)) ToBottom(); });
        host.SetStatus(L"Loading…");
    }
    bool Show(const std::shared_ptr<Loaded>& res) {
        if (!res->ok) { UpdateStatus(); host.SetStatusNote(L"Could not read this part"); return false; }
        Take(*res);
        hasSel_ = false;
        cache_.Clear();
        ResetScrollCache();
        measuredW_ = 0;
        Widths();
        top_ = 0; topOff_ = 0;
        UpdateStatus();
        FindInNew(0);
        host.InfoChanged();
        host.Invalidate();
        return true;
    }
    void Expand() {
        // The viewport remains usable while building the full navigable
        // part. A Home/End request supersedes this job immediately.
        Load(initial_, [this, old = buf_](const std::shared_ptr<Loaded>& res) {
            if (!res->ok || buf_ != old) { CountBefore(); ReadNew(); return; }
            const auto& b = res->buf;
            const bool tail = initial_.last;
            const bool bottom = tail && AtBottom();
            const size_t shift = tail && b.text.size() >= old->text.size() ? b.text.size() - old->text.size() : 0;
            // Never transfer a selection to unrelated bytes after rotation,
            // growth, or an encoding change beyond the initial sample.
            if (!SameSource(b.source, old->source) || b.kind != old->kind ||
                b.text.compare(shift, old->text.size(), old->text) != 0 || b.head != old->head) {
                if (Show(res) && bottom) ToBottom();
            } else {
                auto offset = [&](SelPos p) { return uint32_t(shift + old->starts[p.line] + p.pos); };
                const auto top = offset({std::clamp(top_, 0, Count() - 1), 0});
                Take(*res);
                if (hasSel_) { selA_ = PosAt(offset(selA_)); selB_ = PosAt(offset(selB_)); }
                cache_.Clear();
                drawn_.clear();
                ResetScrollCache();
                Widths();
                top_ = PosAt(top).line;
                if (bottom) ToBottom();
                matches_.clear();
                curMatch_ = -1;
                Research();
                UpdateStatus();
                host.InfoChanged();
                host.Invalidate();
            }
            ReadNew();
        }, kTextCap, true);
    }
    void Take(Loaded& res) {
        const bool wasPartial = buf_ && PartialSource();
        if (buf_ && (!SameSource(buf_->source, res.buf.source) || buf_->kind != res.buf.kind)) checkpoints_.clear();
        buf_ = std::make_shared<TextBuf>(std::move(res.buf));
        if (bar_ && wasPartial != PartialSource()) bar_->Invalidate();
        states_ = std::move(res.states);
        stats_ = res.stats; whole_ = res.whole; wholeTo_ = res.wholeTo;
        grown_ = std::max(grown_, buf_->fileSize);
        before_ = buf_->linesBefore;
        lost_ = 0;
        part_->fetch_add(1);
        if (!expand_) CountBefore();
    }
    void CountBefore() {
        if (!buf_ || before_ >= 0 || !Gutter() || GetDriveTypeW(file_.path.substr(0, 3).c_str()) == DRIVE_REMOTE || file_.path.rfind(L"\\\\", 0) == 0) return;
        // Line numbers: the lines before this part are counted while it is shown.
        auto n = std::make_shared<int64_t>(-1);
        auto index = std::make_shared<std::vector<LineCheckpoint>>(checkpoints_);
        Async([this, n, index, b = buf_, path = file_.path, live = part_, gen = part_->load()] {
                  *n = CountLinesBefore(path, *b, *index, [&] { return Cancelled() || live->load() != gen; }); },
              [this, n, index, live = part_, gen = part_->load()] {
                  if (*n < 0 || live->load() != gen) return;
                  checkpoints_ = std::move(*index);
                  before_ = *n + lost_;
                  Widths();
                  UpdateStatus();
                  host.Invalidate();
              });
    }

    void ReadNew() {
        if (!buf_ || grown_ <= buf_->fileSize) return;
        const bool stay = follow_ && AtBottom();
        // Someone reads further up: nothing is taken away there, and when much has come the rest waits until they go to the end.
        if (!stay && buf_->text.size() > kTextCap * 3) { UpdateStatus(); return; }
        loading_ = true;
        auto res = std::make_shared<Loaded>();
        auto how = std::make_shared<Growth>(Growth::None);
        auto dropped = std::make_shared<size_t>(0);
        Async([this, res, how, dropped, stay, old = buf_, states = states_, whole = whole_, wholeTo = wholeTo_, path = file_.path, lang = lang_]() mutable {
                *how = ReadGrowth(path, *old, kTextCap, stay ? size_t(kTextCap) : 0, res->buf, *dropped);
                if (*how != Growth::More) return;
                if (*dropped) res->Count({}, 0); else res->Count(whole, wholeTo);
                if (!LangStateful(lang)) return;
                const TextBuf& b = res->buf;
                states.erase(states.begin(), states.begin() + std::min(*dropped, states.size()));
                size_t i = states.empty() ? 0 : std::min(states.size(), b.Count()) - 1;
                uint32_t st = states.empty() ? 0 : states[i];
                states.resize(b.Count());
                for (; i < b.Count(); ++i) {
                    states[i] = st;
                    const std::wstring_view l = b.Line(i);
                    Tokenize(lang, l.data(), l.size(), st, nullptr);
                }
                res->states = std::move(states);
            },
            [this, res, how, dropped, stay, had = grown_] {
                loading_ = false;
                if (*how == Growth::Replaced) { host.HostAction(L"reload_live"); return; }
                if (*how == Growth::TooMuch) { if (stay) GoEnd(); else UpdateStatus(); return; }
                if (*how == Growth::More) {
                    // Scrolled up meanwhile, and what was looked at went: the new part can wait for the next look.
                    const bool end = follow_ && AtBottom();
                    const int gone = int(*dropped), last = Count() - 1;
                    const int64_t lines = gone ? int64_t(buf_->LineNumber(size_t(gone))) - 1 : 0;
                    lost_ += lines;
                    if (before_ >= 0) before_ += lines;
                    if (gone || (last >= 0 && !buf_->LineNumber(size_t(last)))) cache_.Clear();
                    else cache_.Erase(last);   // it may go on now
                    buf_ = std::make_shared<TextBuf>(std::move(res->buf));
                    states_ = std::move(res->states);
                    stats_ = res->stats; whole_ = res->whole; wholeTo_ = res->wholeTo;
                    if (gone) {
                        top_ = std::max(0, top_ - gone);
                        for (SelPos* p : {&selA_, &selB_}) { if (p->line < gone) *p = {0, 0}; else p->line -= gone; }
                    }
                    grew_ = true;
                    ResetScrollCache();
                    Widths();
                    if (end) ToBottom();
                    UpdateStatus();
                    FindInNew(gone);
                    host.InfoChanged();
                    host.Invalidate();
                }
                if (grown_ > had) ReadNew();
            });
    }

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
        if (expand_ || background_) {
            host.SetStatusNote(L"Wait for this part to finish loading before selecting all.");
            return;
        }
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
        if (bar_) bar_->Invalidate();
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
        Take(*res);
        pretty_ = res->pretty;
        original_ = std::move(res->original);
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
        if (buf_->begin > 0) ToBottom();
        if (res->goTo) {
            selA_ = PosAt(res->goFrom);
            selB_ = PosAt(res->goTo);
            hasSel_ = true;
            ScrollToItem(std::max(0, selA_.line - int(viewH_ / lineH_ / 3)));
        }
        UpdateStatus();
        InitTextBar(true, &wrap_);
        SetReady();
    }

    SelPos PosAt(uint32_t offset) const {
        const auto it = std::upper_bound(buf_->starts.begin(), buf_->starts.end() - 1, offset);
        const int line = int(it - buf_->starts.begin()) - 1;
        return {std::max(0, line), offset - buf_->starts[size_t(std::max(0, line))]};
    }
    bool Json() const { return !sniff_ && json::IsJson(file_.ext) && buf_ && !buf_->truncated; }
    // The value at the caret, then: 0 its path to the clipboard, 1 the tree with it selected.
    void AtCaret(bool tree) {
        const bool any = hasSel_;
        const SelPos p = std::min(selA_, selB_);
        const uint32_t at = any ? buf_->starts[size_t(p.line)] + p.pos : 0;
        auto node = std::make_shared<uint32_t>(UINT32_MAX);
        auto path = std::make_shared<std::wstring>();
        Async([this, buf = buf_, at, node, path, lines = json::IsLines(file_.ext)] {
                json::Tree t;
                json::Parse(buf->text, lines, t, [this] { return Cancelled(); });
                // Between two values, or past what could be read: no path rather than a wrong one.
                if (t.error.empty() || at < t.errorAt) *node = json::At(t, at);
                *path = json::PathOf(buf->text, t, *node);
            },
            [this, node, path, tree, any] {
                if (tree) {
                    json::Carry(file_.path, any ? *node : UINT32_MAX);
                    if (file_.ext == L"ipynb") json::SetNotebookAs(host, file_.path, json::As::Tree); else json::SetTreeOn(true);
                    host.HostAction(L"reload");
                    return;
                }
                if (path->empty()) { host.SetStatusNote(L"There is no readable JSON here"); return; }
                CopyTextToClipboard(host.Window(), *path);
                host.SetStatusNote(L"Copied: " + *path);
            });
    }

    static std::wstring PartSize(const TextBuf& b) {
        if (b.end + 4 > b.fileSize) return FormatSize(b.bytesRead) + L" of " + FormatSize(b.fileSize);
        return Format(L"%d%% to %d%% of ", int(b.begin * 100 / b.fileSize), int(b.end * 100 / b.fileSize)) + FormatSize(b.fileSize);
    }
    void UpdateStatus() {
        if (!buf_) return;
        following_ = Following();
        const uint64_t lines = buf_->logicalLines + (MoreAfter() ? 0 : uint64_t(std::max<int64_t>(0, before_)));
        std::wstring st;   // the title bar has little room: what isn't usual comes first
        if (following_) st = L"Following · ";
        else if (grew_ && follow_ && MoreAfter()) st = L"New lines at the end · ";
        if (buf_->begin > 0) st += (MoreAfter() ? L"" : L"Last ") + PartSize(*buf_) + L" · ";
        st += buf_->encoding + L" · " + FormatCount(lines) + (lines == 1 ? L" line" : L" lines");
        st += L" · ";
        st += sniff_ ? L"Text" : LangName(lang_);
        if (pretty_) st += L" (formatted)";
        if (zoom_) st += Format(L" · %d%%", int(std::lround(std::pow(1.1, zoom_) * 100)));
        if (buf_->truncated && !buf_->begin) st += L" · Showing " + PartName(*buf_);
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
            Widths();
        }
        measuredW_ = 0;
    }
    void Widths() {
        if (prose_) return;
        uint64_t lines = buf_ ? buf_->logicalLines : 1;
        if (buf_ && buf_->begin) lines += before_ >= 0 ? uint64_t(before_) : uint64_t(double(buf_->begin) / std::max<uint64_t>(1, buf_->bytesRead) * buf_->logicalLines);
        int digits = 1;
        for (uint64_t v = lines; v >= 10; v /= 10) ++digits;
        gutterW_ = std::ceil(std::max(digits, 3) * charW_ * 0.92f + 22.f);
        estW_ = buf_ ? buf_->maxLen * charW_ : 0;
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
    std::wstring original_;
    bool prose_ = false, pretty_ = false;
    std::shared_ptr<TextBuf> buf_;
    TextStats stats_, whole_;
    size_t wholeTo_ = 0;
    bool log_ = false, follow_ = false;       // a log; new lines at the end are kept in view while the end is in view
    uint32_t carried_ = UINT32_MAX;           // a value from the tree
    bool loading_ = false, grew_ = false, following_ = false;
    std::atomic<uint64_t> request_{0};
    TextPart initial_{};
    bool expand_ = false, background_ = false;
    std::vector<LineCheckpoint> checkpoints_;
    uint64_t grown_ = 0;                      // size of the file as last heard
    int64_t before_ = 0, lost_ = 0;           // lines before the first one here (-1 = not counted); lines that went at the front since the part was loaded
    std::shared_ptr<std::atomic<uint64_t>> part_ = std::make_shared<std::atomic<uint64_t>>(0);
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
