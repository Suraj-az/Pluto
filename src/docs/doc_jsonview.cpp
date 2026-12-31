// The tree of a JSON file: fields and items that open and close, with the path of the selected one at the bottom, to copy.
#include "doc_json.h"
#include <algorithm>
#include <map>
#include <unordered_map>

namespace glimpse::docs::json {
namespace {

constexpr uint64_t kCap = 32ull << 20;
constexpr size_t kShown = 400;       // characters of a value in its row
constexpr size_t kMostRows = 1000000;
constexpr float kBar = 34, kStep = 18, kArrow = 16;

struct Doc {
    TextBuf buf;
    Tree tree;
    size_t objects = 0, arrays = 0, repeated = 0, deepest = 0;
    bool ok = false;
    std::wstring err;
    std::wstring_view Key(const Node& n) const { return std::wstring_view(buf.text).substr(n.key, n.keyLen); }
    std::wstring_view Raw(const Node& n) const { return std::wstring_view(buf.text).substr(n.at, n.len); }
};

std::wstring Flat(std::wstring s) {
    for (auto& c : s) if (c < L' ') c = c == L'\n' ? L'\x21B5' : L' ';
    return s;
}

class TreeView final : public ScrollView {
public:
    using ScrollView::ScrollView;

    void Open(const FileInfo& f) override {
        file_ = f;
        if (NotebookAnew(host, f.path)) { host.Post([h = &host, weak = weak_from_this()] { if (const auto p = weak.lock(); p && !p->Cancelled()) h->HostAction(L"reload"); }); return; }
        carried_ = Carried(f.path);
        auto d = std::make_shared<Doc>();
        Async([this, d, path = f.path, lines = IsLines(f.ext)] {
                auto stop = [this] { return Cancelled(); };
                d->ok = LoadText(path, kCap, LoadMode::Normal, CP_ACP, d->buf, d->err, stop);
                if (!d->ok || Cancelled()) return;
                const double t0 = NowMs();
                Parse(d->buf.text, lines, d->tree, stop);
                for (auto& n : d->tree.nodes) { d->objects += n.kind == Node::Object; d->arrays += n.kind == Node::Array; d->repeated += n.repeated; d->deepest = std::max<size_t>(d->deepest, n.depth); }
                Log(L"json: %zu values in %.0f ms %s", d->tree.nodes.size(), NowMs() - t0, d->tree.error.c_str());
            },
            [this, d] {
                if (!d->ok || d->tree.nodes.empty()) { host.Fail(L"json: " + (d->ok ? d->tree.error : d->err)); return; }
                Loaded(d);
            });
    }
    void Close() override {
        ScrollView::Close();
        cache_.Clear();
        rows_.clear();
        doc_.reset();
        HeapCompact(GetProcessHeap(), 0);
    }
    void OnDeviceLost() override {
        cache_.Clear();
        for (auto& b : tok_) b.Reset();
        br_.Reset();
        brush_.Reset();
        ResetHitBrushes();
    }
    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!doc_) return;
        InfoSection s{L"JSON", {}};
        s.rows.push_back({L"Values", FormatCount(doc_->tree.nodes.size())});
        s.rows.push_back({L"Objects", FormatCount(doc_->objects)});
        s.rows.push_back({L"Arrays", FormatCount(doc_->arrays)});
        s.rows.push_back({L"Deepest level", FormatCount(doc_->deepest)});
        if (doc_->repeated) s.rows.push_back({L"Repeated names", FormatCount(doc_->repeated)});
        s.rows.push_back({L"Encoding", doc_->buf.encoding});
        if (!doc_->tree.error.empty()) s.rows.push_back({L"Stops at", Where() + L": " + doc_->tree.error});
        out.push_back(std::move(s));
    }

    // Scroll position, the selected value and what is open: by path, the file may have changed.
    std::vector<double> SaveView() override {
        auto v = ScrollView::SaveView();
        if (!doc_) return v;
        const auto h = Marks();
        v.push_back(user_ && size_t(sel_) < rows_.size() ? double(h.at(rows_[size_t(sel_)].node)) : 0);
        for (auto& [node, mark] : h) if (open_[node] && v.size() < 5000) v.push_back(double(mark));
        return v;
    }
    void RestoreView(const std::vector<double>& v) override {
        if (v.size() < 4 || !doc_) return;
        std::unordered_map<uint32_t, bool> want;
        for (size_t i = 4; i < v.size(); ++i) want[uint32_t(v[i])] = true;
        std::fill(open_.begin(), open_.end(), false);
        uint32_t sel = UINT32_MAX;
        // Level by level: the mark of a value is made from the one of its container.
        std::vector<std::pair<uint32_t, uint32_t>> todo{{0u, 1u}};
        while (!todo.empty()) {
            const auto [i, mark] = todo.back();
            todo.pop_back();
            if (v[3] && mark == uint32_t(v[3])) sel = i;
            if (!want.count(mark) || !Holds(i)) continue;
            open_[i] = true;
            Each(i, mark, [&](uint32_t c, uint32_t m) { todo.push_back({c, m}); });
        }
        Rebuild();
        user_ = sel != UINT32_MAX;
        if (user_) sel_ = RowOf(sel);
        ScrollView::RestoreView({v[0], v[1], v[2]});
        Changed();
    }

    bool WantsKey(UINT vk) override { return ScrollView::WantsKey(vk) || (user_ && (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_ESCAPE)); }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!doc_) return false;
        if (user_ && copy_.Track(msg, pt)) { CopyPath(); return true; }
        if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE) { if (copy_.hover != copyWas_) host.Invalidate(); copyWas_ = copy_.hover; }
        if (user_ && pt.y >= viewH_ - kBar && (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)) return true;
        return ScrollView::OnMouse(msg, pt, wp);
    }

    enum : UINT { kValue = 800, kKey, kPath, kOpenAll, kCloseAll, kText, kCells };
    void BuildMenu(Menu& m) override {
        if (!doc_) return;
        const Node* n = user_ ? &At(sel_) : nullptr;
        m.Add(kValue, L"Copy value", m.Shortcut(L"doc.copy", n != nullptr), n != nullptr);
        m.Add(kKey, L"Copy name", nullptr, n && n->keyLen);
        m.Add(kPath, L"Copy path", nullptr, n != nullptr);
        m.Separator();
        AddFindItem(m);
        m.Add(kOpenAll, n && n->Holds() ? L"Open everything in it" : L"Open everything");
        m.Add(kCloseAll, L"Close everything");
        m.Separator();
        m.Add(kText, L"Show as text");
        if (file_.ext == L"ipynb") m.Add(kCells, L"Show as notebook");
        if (file_.content == FileInfo::Content::Motion) m.Add(kCells, L"Show as animation");
        AddFontMenu(m);
    }
    void OnMenu(UINT id) override {
        if (!doc_) return;
        switch (id) {
        case kValue: CopyValue(); return;
        case kKey: if (user_) CopyTextToClipboard(host.Window(), Plain(doc_->Key(At(sel_)))); return;
        case kPath: CopyPath(); return;
        case kOpenAll: OpenAll(user_ && At(sel_).Holds() ? rows_[size_t(sel_)].node : 0); return;
        case kCloseAll: {
            const uint32_t at = rows_.empty() ? 0 : rows_[size_t(sel_)].node;
            std::fill(open_.begin(), open_.end(), false);
            open_[0] = true;
            Rebuild();
            uint32_t up = at;   // what held it is still there
            while (up && doc_->tree.nodes[up].up) up = doc_->tree.nodes[up].up;
            sel_ = RowOf(up);
            ShowRow(sel_);
            Changed();
            return;
        }
        case kText:
            Carry(file_.path, user_ ? rows_[size_t(sel_)].node : UINT32_MAX);
            if (file_.ext == L"ipynb") SetNotebookAs(host, file_.path, As::Text); else SetTreeOn(false);
            host.HostAction(L"reload");
            return;
        case kCells: SetNotebookAs(host, file_.path, As::Cells); host.HostAction(L"reload"); return;
        }
        ScrollView::OnMenu(id);
    }

protected:
    int Count() const override { return int(rows_.size()) + (doc_ && !doc_->tree.error.empty()); }
    float ItemHeight(int) override { return lineH_; }
    float LineStep() const override { return lineH_; }
    float PadTop() const override { return 8; }
    float PadBottom() const override { return user_ ? kBar + 8 : 12; }
    float ContentWidth() const override { return wide_ + 24; }
    int FindFrom() override { return rows_.empty() ? 0 : int(rows_[size_t(std::clamp(top_, 0, int(rows_.size()) - 1))].node); }

    void BeginFrame(ID2D1DeviceContext* dc) override {
        const Theme& th = host.GetTheme();
        if (!tok_[0]) for (int k = 0; k < TK_Count; ++k) dc->CreateSolidColorBrush(k == TK_Text ? th.text : TokenColor(TokKind(k), th.dark), &tok_[k]);
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        EnsureHitBrushes(dc);
        cache_.Trim(top_, 600, 200);
    }
    void DrawItem(ID2D1DeviceContext* dc, int i, float y, float h) override {
        const Theme& th = host.GetTheme();
        if (size_t(i) >= rows_.size()) {   // where reading stopped
            br_->SetColor(th.critical);
            const std::wstring t = L"Stops at " + Where() + L": " + doc_->tree.error;
            dc->DrawText(t.c_str(), UINT32(t.size()), fmt_.Get(), D2D1::RectF(12 - scrollX_, y, 4000, y + h), br_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            return;
        }
        const uint32_t node = rows_[size_t(i)].node;
        const Node& n = doc_->tree.nodes[node];
        if (user_ && i == sel_) { br_->SetColor(WithAlpha(th.accent, th.dark ? 0.32f : 0.25f)); dc->FillRectangle(D2D1::RectF(0, y, viewW_, y + h), br_.Get()); }
        const auto [m0, m1] = MatchesIn(int(node));
        const float x = X(n);
        IDWriteTextLayout* tl = Layout(i);
        if (m0 != m1 && tl) {
            DWRITE_TEXT_METRICS m{};
            tl->GetMetrics(&m);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x - 3, y + 1, x + m.width + 3, y + h - 1), 3, 3), IsCurrent(m0) ? curHitBrush_.Get() : hitBrush_.Get());
        }
        if (n.Holds() && n.count) {
            ui::Painter p(dc, th, host.DWrite());
            p.Glyph(open_[node] ? L'\xE70D' : L'\xE76C', D2D1::RectF(x - kArrow - 2, y, x - 2, y + h), 9 * Scale(), th.textDim);
        }
        std::optional<HitInk> ink;
        if (tl && m0 != m1 && IsCurrent(m0)) ink.emplace(tl, 0, 1u << 30, curInk_.Get());
        if (tl) dc->DrawTextLayout(D2D1::Point2F(x, y), tl, tok_[TK_Text].Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }
    void SayItem(int i, float, std::vector<std::wstring>& lines) const override {
        if (size_t(i) >= rows_.size()) { Say(lines, L"Stops at " + Where() + L": " + doc_->tree.error); return; }
        size_t name = 0, value = 0;
        Say(lines, Words(i, &name, &value) + (user_ && i == sel_ ? L", selected" : L""));
    }
    void EndFrame(ID2D1DeviceContext* dc) override {
        if (!user_ || size_t(sel_) >= rows_.size()) return;
        const Theme& th = host.GetTheme();
        ui::Painter p(dc, th, host.DWrite());
        br_->SetColor(th.panel);
        dc->FillRectangle(D2D1::RectF(0, viewH_ - kBar, viewW_, viewH_), br_.Get());
        br_->SetColor(th.border);
        dc->FillRectangle(D2D1::RectF(0, viewH_ - kBar, viewW_, viewH_ - kBar + 1), br_.Get());
        const float w = p.TextButtonWidth(L"Copy path");
        copy_.rect = D2D1::RectF(viewW_ - w - 16, viewH_ - kBar + 4, viewW_ - 16, viewH_ - 3);
        // The end of a long path says more than its beginning.
        std::wstring t = path_;
        const float room = copy_.rect.left - 24;
        if (p.MeasureText(t, 13, DWRITE_FONT_WEIGHT_NORMAL, true) > room) {
            size_t cut = t.size() > 600 ? t.size() - 600 : 0;
            while (cut < t.size() && p.MeasureText(L"…" + t.substr(cut), 13, DWRITE_FONT_WEIGHT_NORMAL, true) > room) cut += 4;
            t = L"…" + t.substr(std::min(cut, t.size()));
        }
        p.Text(t, D2D1::RectF(12, viewH_ - kBar, copy_.rect.left - 8, viewH_), 13, th.text, 0, DWRITE_FONT_WEIGHT_NORMAL, false, true);
        p.TextButton(copy_, L"Copy path", ui::BtnKind::Secondary);
    }

    bool InTextArea(D2D1_POINT_2F) override { return false; }
    bool SelectBegin(D2D1_POINT_2F pt, bool) override {
        const int i = Row(pt);
        if (i < 0) return false;
        const Node& n = At(i);
        if (n.Holds() && n.count && pt.x >= X(n) - kArrow - 6 && pt.x < X(n)) { Toggle(i); return true; }
        Select(i);
        return true;
    }
    bool SelectWordAt(D2D1_POINT_2F pt) override {
        const int i = Row(pt);
        if (i < 0 || !At(i).count || pt.x < X(At(i))) return i >= 0;
        Toggle(i);
        return true;
    }
    void ContextPoint(D2D1_POINT_2F pt) override { if (const int i = Row(pt); i >= 0) Select(i); }

    bool DocKey(UINT vk, bool ctrl, bool shift) override {
        if (!doc_) return false;
        if (user_ && keys::Is(L"doc.copy", vk, ctrl, shift)) { CopyValue(); return true; }
        if (!user_ || ctrl || shift || rows_.empty()) return false;
        const Node& n = At(sel_);
        const uint32_t node = rows_[size_t(sel_)].node;
        switch (vk) {
        case VK_HOME: Select(0); return true;
        case VK_END: Select(int(rows_.size()) - 1); return true;
        case VK_UP: Select(std::max(0, sel_ - 1)); return true;
        case VK_DOWN: Select(std::min(int(rows_.size()) - 1, sel_ + 1)); return true;
        case VK_RIGHT:
            if (n.count && !open_[node]) Toggle(sel_);
            else if (n.count) Select(sel_ + 1);
            return true;
        case VK_LEFT:
            if (n.count && open_[node]) Toggle(sel_);
            else if (n.up != UINT32_MAX) Select(RowOf(n.up));
            return true;
        case VK_ESCAPE: user_ = false; ResetScrollCache(); ScrollBy(0); host.Invalidate(); return true;
        }
        return false;
    }

    void Zoom(int steps) override {
        zoom_ = steps == 0 ? 0 : std::clamp(zoom_ + steps, -6, 14);
        g_zoom = zoom_;
        Format();
        ResetScrollCache();
        ScrollBy(0);
    }

    SearchFn MakeSearch(const std::wstring& q, bool mc) override {
        if (!doc_) return {};
        return [d = doc_, q, mc](std::vector<FindMatch>& out, const std::function<bool()>& stop) {
            const auto& nodes = d->tree.nodes;
            for (uint32_t i = 0; i < nodes.size() && out.size() < kMaxMatches; ++i) {
                if (!(i & 4095) && stop()) return;
                bool hit = false;
                auto in = [&](std::wstring_view w) {
                    if (hit || w.empty()) return;
                    std::wstring plain;
                    if (w.find(L'\\') != w.npos) { plain = Plain(w); w = plain; }
                    FindAll(w.data(), w.size(), q, mc, [&](size_t) { hit = true; return false; });
                };
                in(d->Key(nodes[i]));
                if (!nodes[i].Holds()) in(d->Raw(nodes[i]));
                if (hit) out.push_back({int(i), 0, 1});
            }
        };
    }
    void RevealMatch(const FindMatch& m) override { GoTo(uint32_t(m.item)); }

private:
    struct RowAt { uint32_t node, index; };

    // ---------------------------------------------------------------- the rows
    const Node& At(int row) const { return doc_->tree.nodes[rows_[size_t(row)].node]; }
    bool Holds(uint32_t node) const { return doc_->tree.nodes[node].Holds() && doc_->tree.nodes[node].count; }
    float Scale() const { return float(std::pow(1.1, zoom_)); }
    float X(const Node& n) const { return 12 + kArrow + std::min<int>(n.depth, 200) * kStep * Scale() - scrollX_; }
    int Row(D2D1_POINT_2F pt) {
        if (user_ && pt.y >= viewH_ - kBar) return -1;
        float top = 0;
        const int i = ItemAtY(std::max(0.f, pt.y), &top);
        return i >= 0 && size_t(i) < rows_.size() && pt.y < top + ItemTopPad(i) + lineH_ ? i : -1;
    }
    int RowOf(uint32_t node) const {
        const auto it = std::lower_bound(rows_.begin(), rows_.end(), node, [](const RowAt& r, uint32_t n) { return r.node < n; });
        return int(std::min<size_t>(size_t(it - rows_.begin()), rows_.empty() ? 0 : rows_.size() - 1));
    }
    void Rebuild() {
        rows_.clear();
        const auto& nodes = doc_->tree.nodes;
        std::vector<uint32_t> at(1);
        for (uint32_t i = 0; i < nodes.size() && rows_.size() < kMostRows;) {
            const Node& n = nodes[i];
            if (at.size() <= size_t(n.depth) + 1) at.resize(size_t(n.depth) + 2);
            rows_.push_back({i, at[n.depth]++});
            at[size_t(n.depth) + 1] = 0;
            i = open_[i] ? i + 1 : n.after;
        }
        cache_.Clear();
        wide_ = 0;
        ResetScrollCache();
        ScrollBy(0);
        ClampX();
        host.Invalidate();
    }
    void Toggle(int row) {
        const uint32_t node = rows_[size_t(row)].node;
        const uint32_t was = rows_[size_t(sel_)].node;
        open_[node] = !open_[node];
        Rebuild();
        // Closed around the selected value: its container is the selected one now.
        sel_ = !open_[node] && was > node && was < doc_->tree.nodes[node].after ? RowOf(node) : RowOf(was);
        if (!user_) sel_ = RowOf(node);
        Changed();
    }
    void OpenAll(uint32_t node) {
        const uint32_t was = rows_[size_t(sel_)].node;
        size_t n = rows_.size();
        for (uint32_t i = node; i < doc_->tree.nodes[node].after; ++i) {
            if (!Holds(i) || open_[i]) continue;
            n += doc_->tree.nodes[i].count;
            if (n > kMostRows) { host.SetStatusNote(L"The rest stays closed: that would be over a million rows"); break; }
            open_[i] = true;
        }
        Rebuild();
        sel_ = RowOf(was);
        Changed();
    }
    void Select(int row) {
        const bool first = !user_;
        user_ = true;
        sel_ = row;
        if (first) ResetScrollCache();
        ShowRow(row);
        Changed();
    }
    void ShowRow(int row) {
        if (row < top_ || (row == top_ && topOff_ > PadTop())) ScrollToItem(row);
        else {
            const float y = (row - top_) * lineH_ - topOff_ + PadTop(), over = y + lineH_ * 1.5f + (user_ ? kBar : 0) - viewH_;
            if (over > 0) ScrollBy(over);
        }
        host.Invalidate();
    }
    void GoTo(uint32_t node) {
        bool any = false;
        for (uint32_t i = doc_->tree.nodes[node].up; i != UINT32_MAX; i = doc_->tree.nodes[i].up) if (!open_[i]) { open_[i] = true; any = true; }
        if (any) Rebuild();
        const int row = RowOf(node);
        user_ = true;
        sel_ = row;
        ResetScrollCache();
        const float y = (row - top_) * lineH_ - topOff_;
        if (y < 60 || y > viewH_ - kBar - lineH_ * 2) { ScrollToItem(row); ScrollBy(-viewH_ / 3); }
        Changed();
        host.Invalidate();
    }
    void Changed() {
        path_ = user_ && size_t(sel_) < rows_.size() ? PathOf(doc_->buf.text, doc_->tree, rows_[size_t(sel_)].node) : L"";
        host.Invalidate();
        if (!Testing() || !user_) return;
        const Node& n = At(sel_);
        Out(L"json select = " + path_ + L" | " + Flat(n.Holds() ? What(n) : Plain(doc_->Raw(n))).substr(0, 300));
    }

    // ---------------------------------------------------------------- what a row says
    std::wstring What(const Node& n) const {
        const bool o = n.kind == Node::Object;
        if (!n.count) return o ? L"{ }" : L"[ ]";
        return (o ? L"{ } " : L"[ ] ") + FormatCount(n.count) + (o ? n.count == 1 ? L" field" : L" fields" : n.count == 1 ? L" item" : L" items");
    }
    std::wstring Words(int row, size_t* name, size_t* extra) const {
        const RowAt& r = rows_[size_t(row)];
        const Node& n = doc_->tree.nodes[r.node];
        std::wstring t;
        if (n.up == UINT32_MAX) t = doc_->tree.lines ? L"Lines" : n.Holds() ? L"$" : L"";
        else if (doc_->tree.nodes[n.up].kind == Node::Array) t = std::to_wstring(r.index);
        else { t = Flat(Plain(doc_->Key(n).substr(0, kShown))); if (t.empty()) t = L"\"\""; }
        *name = t.size();
        if (!t.empty()) t += L":  ";
        *extra = t.size();
        if (n.Holds()) t += What(n);
        else {
            const std::wstring_view raw = doc_->Raw(n);
            if (n.kind == Node::String) { std::wstring s = Plain(raw.size() > kShown * 2 ? std::wstring(raw.substr(0, kShown * 2)) + raw[0] : std::wstring(raw)); if (s.size() > kShown) s = s.substr(0, kShown) + L"…"; t += L"\"" + Flat(std::move(s)) + L"\""; }
            else t += Flat(std::wstring(raw.substr(0, kShown)));
        }
        if (n.repeated) t += L"   (this name comes twice)";
        return t;
    }
    IDWriteTextLayout* Layout(int row) {
        if (auto* e = cache_.Find(row)) return e->Get();
        size_t name = 0, value = 0;
        const std::wstring t = Words(row, &name, &value);
        const Node& n = At(row);
        ComPtr<IDWriteTextLayout> tl;
        host.DWrite()->CreateTextLayout(t.c_str(), UINT32(t.size()), fmt_.Get(), 100000, lineH_, &tl);
        if (!tl) return nullptr;
        const bool item = n.up == UINT32_MAX || doc_->tree.nodes[n.up].kind == Node::Array;
        tl->SetDrawingEffect(tok_[item ? TK_Punct : TK_Attr].Get(), {0, UINT32(value)});
        const TokKind k = n.Holds() ? TK_Punct : n.kind == Node::String ? TK_String : n.kind == Node::Number ? TK_Number : n.kind == Node::Word ? TK_Keyword : TK_Error;
        tl->SetDrawingEffect(tok_[k].Get(), {UINT32(value), UINT32(t.size() - value)});
        if (n.repeated) tl->SetDrawingEffect(tok_[TK_Warn].Get(), {UINT32(t.size() - 24), 24});
        DWRITE_TEXT_METRICS m{};
        tl->GetMetrics(&m);
        const float w = m.width + X(n) + scrollX_;
        if (w > wide_) { wide_ = w; }
        return cache_.Put(row, tl).Get();
    }
    void Format() {
        const Theme& th = host.GetTheme();
        fmt_.Reset();
        host.DWrite()->CreateTextFormat(th.monoFont, nullptr, th.monoWeight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.f * Scale(), L"", &fmt_);
        lineH_ = std::ceil(21 * Scale());
        if (fmt_) {
            fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        cache_.Clear();
        wide_ = 0;
    }

    void Loaded(const std::shared_ptr<Doc>& d) {
        doc_ = d;
        open_.assign(d->tree.nodes.size(), false);
        InitView();
        zoom_ = g_zoom;
        Format();
        const float s = host.Scale();
        host.SetContentSize(int(900 * s), int(760 * s));
        InitView();
        // The first levels are open, as far as they fit.
        const auto& nodes = d->tree.nodes;
        size_t shown = 1;
        for (int level = 0; level < 6; ++level) {
            size_t more = 0;
            std::vector<uint32_t> at;
            for (uint32_t i = 0; i < nodes.size() && at.size() < 200; i = open_[i] ? i + 1 : nodes[i].after) if (!open_[i] && Holds(i)) { at.push_back(i); more += nodes[i].count; }
            if (at.empty() || (level && shown + more > 60)) break;
            for (uint32_t i : at) open_[i] = true;
            shown += more;
        }
        Rebuild();
        if (Testing()) {
            for (size_t i = 0; i < rows_.size() && i < 400; ++i) { size_t a, b; Out(L"json row = " + std::to_wstring(At(int(i)).depth) + L" | " + Words(int(i), &a, &b)); }
            if (!d->tree.error.empty()) Out(L"json error = " + Where() + L" | " + d->tree.error);
        }
        std::wstring st = d->tree.lines ? L"JSON Lines" : L"JSON";
        st += L" · " + FormatCount(nodes.size()) + (nodes.size() == 1 ? L" value" : L" values");
        if (d->buf.truncated) st += L" · Showing " + PartName(d->buf);
        else if (!d->tree.error.empty()) st += L" · stops at " + Where();
        host.SetStatus(st);
        if (carried_ < nodes.size()) GoTo(carried_);
        SetReady();
    }
    std::wstring Where() const {
        const auto& b = doc_->buf;
        const auto it = std::upper_bound(b.starts.begin(), b.starts.end(), doc_->tree.errorAt);
        const size_t line = it == b.starts.begin() ? 0 : std::min<size_t>(size_t(it - b.starts.begin()) - 1, b.Count() ? b.Count() - 1 : 0);
        return L"line " + FormatCount(b.Count() ? b.LineNumber(line) : 1) + L", column " + FormatCount(doc_->tree.errorAt - (b.Count() ? b.starts[line] : 0) + 1);
    }
    void CopyValue() {
        if (!user_) return;
        const Node& n = At(sel_);
        CopyTextToClipboard(host.Window(), n.kind == Node::String ? Plain(doc_->Raw(n)) : std::wstring(doc_->Raw(n)));
        host.SetStatusNote(L"Value copied");
    }
    void CopyPath() {
        if (!user_) return;
        CopyTextToClipboard(host.Window(), path_);
        host.SetStatusNote(L"Path copied");
    }

    // ---------------------------------------------------------------- places that survive a change of the file
    template <class F> void Each(uint32_t node, uint32_t mark, F fn) const {
        const auto& nodes = doc_->tree.nodes;
        uint32_t k = 0;
        for (uint32_t c = node + 1; c < nodes[node].after; c = nodes[c].after, ++k) {
            uint32_t h = mark * 16777619u ^ 0x9E3779B9u;
            if (nodes[node].kind == Node::Array) h = (h ^ k) * 16777619u;
            else for (wchar_t w : doc_->Key(nodes[c])) h = (h ^ w) * 16777619u;
            fn(c, h ? h : 1u);
        }
    }
    std::map<uint32_t, uint32_t> Marks() const {   // of the values whose containers are open
        std::map<uint32_t, uint32_t> m;
        std::vector<std::pair<uint32_t, uint32_t>> todo{{0u, 1u}};
        while (!todo.empty() && m.size() < 200000) {
            const auto [i, mark] = todo.back();
            todo.pop_back();
            m[i] = mark;
            if (open_[i] && Holds(i)) Each(i, mark, [&](uint32_t c, uint32_t h) { todo.push_back({c, h}); });
        }
        if (user_ && size_t(sel_) < rows_.size()) m.emplace(rows_[size_t(sel_)].node, 0u);
        return m;
    }

    static bool Testing() { wchar_t v[4]; return GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4) != 0; }
    static void Out(const std::wstring& s) { const std::string u = WideToUtf8(s) + "\n"; fwrite(u.data(), 1, u.size(), stdout); fflush(stdout); }

    static inline int g_zoom = 0;
    FileInfo file_;
    std::shared_ptr<Doc> doc_;
    std::vector<RowAt> rows_;
    std::vector<bool> open_;
    int sel_ = 0, zoom_ = 0;
    bool user_ = false, copyWas_ = false;   // user_: a value was chosen, the arrow keys move on from it
    uint32_t carried_ = UINT32_MAX;
    std::wstring path_;
    ui::Button copy_;
    float lineH_ = 21, wide_ = 0;
    ComPtr<IDWriteTextFormat> fmt_;
    ComPtr<ID2D1SolidColorBrush> tok_[TK_Count], br_;
    ItemCache<ComPtr<IDWriteTextLayout>> cache_;
};

} // namespace

std::shared_ptr<Previewer> CreateTreePreviewer(IHost& h) { return std::make_shared<TreeView>(h); }

} // namespace glimpse::docs::json
