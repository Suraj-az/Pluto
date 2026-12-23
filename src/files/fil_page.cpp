// Pluto "files" module - the reading view of documents (model: fil_page.h, layout: fil_flow.cpp).
//
// One long column, as wide as the document's own text. Only what is near the window is laid out; the rest has an estimated height until
// an idle moment measures it, so a book opens as fast as a letter.
#include "fil_flow.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "docs/doc_common.h"
#include "ui/ui.h"
#include <cmath>

namespace glimpse::fil::page {
namespace {

using docs::FindBar;
using docs::FindMatch;

class PageView final : public Previewer {
public:
    PageView(IHost& h, Reader r, int w, int hgt) : Previewer(h), read_(r), w0_(w), h0_(hgt), gallery_(h, [this](std::function<void()> work, std::function<void()> done) { Async(std::move(work), std::move(done)); }), flow_(h, gallery_) {}

    void Open(const FileInfo& f) override {
        const float s = host.Scale();
        host.SetContentSize(int(w0_ * s), int(h0_ * s));
        auto p = std::make_shared<Page>();
        auto err = std::make_shared<std::wstring>();
        auto ok = std::make_shared<bool>(false);
        Async([=, this, self = shared_from_this()] {
                const double t0 = NowMs();
                try { *ok = read_(f.path, f.ext, *p, *err, [self] { return self->Cancelled(); }); } catch (const std::exception&) { *ok = false; }
                if (*ok) Log(L"document: %zu paragraphs, %zu tables, %zu pictures in %.0f ms", p->paragraphs, p->tables.size(), p->pictures.size(), NowMs() - t0);
            },
            [=, this] {
                if (!*ok || p->blocks.empty()) { host.Fail(err->empty() ? L"nothing to show" : *err); return; }
                page_ = p;
                gallery_.Open(f.path, &page_->pictures);
                flow_.tables = &page_->tables;
                Number();
                host.SetStatus(page_->status + (page_->cut.empty() ? L"" : L"  ·  not shown: " + page_->cut));
                Dump();
                SetReady();
            });
    }
    void Close() override {
        if (find_) find_->Close();
        gallery_.Close();
        items_.clear();
        leaves_.clear();
        page_.reset();
    }
    void OnDeviceLost() override { br_.Reset(); gallery_.DropDevice(); flow_.DropDevice(); for (auto& i : items_) i.laid.reset(); }

    std::vector<double> SaveView() override {
        if (items_.empty()) return {};
        const size_t i = ItemAt(scroll_.y);
        return {double(i), (scroll_.y - items_[i].y) / std::max(1.f, items_[i].h), double(zoom_)};
    }
    void RestoreView(const std::vector<double>& v) override {
        if (v.size() != 3 || items_.empty()) return;
        zoom_ = std::clamp(int(v[2]), -6, 12);
        layoutW_ = -1;
        want_ = std::clamp(int(v[0]), 0, int(items_.size()) - 1);
        wantPart_ = std::clamp(float(v[1]), 0.f, 1.f);
        host.Invalidate();
    }
    void BuildInfo(std::vector<InfoSection>& out) override { if (page_) out.insert(out.end(), page_->info.begin(), page_->info.end()); }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!page_) return;
        const Theme& th = host.GetTheme();
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        Arrange(rc.right - rc.left, rc.bottom - rc.top);
        const auto marks = [&](const Block& b, std::vector<Span>& out) { Marks(b, th, out); };
        for (size_t i = ItemAt(scroll_.y); i < items_.size() && items_[i].y < scroll_.y + scroll_.view; ++i) {
            Measure(i, true);
            flow_.Draw(dc, *items_[i].laid, x_, items_[i].y - scroll_.y, rc, marks);
        }
        scroll_.DrawBar(dc, rc, br_.Get(), th);
    }

    // ---------------------------------------------------------------- input
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!page_ || items_.empty()) return false;
        if (msg == WM_LBUTTONDOWN && find_) find_->SetFocus(false);
        switch (msg) {
        case WM_MOUSEWHEEL:
            if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) {
                wheel_ += GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
                while (std::fabs(wheel_) >= 1) { Zoom(zoom_ + (wheel_ > 0 ? 1 : -1)); wheel_ += wheel_ > 0 ? -1 : 1; }
                return true;
            }
            if (scroll_.Wheel(wp)) { if (drag_ == Drag::Text) focus_ = HitPos(pt); host.Invalidate(); }
            return true;
        case WM_LBUTTONDOWN: {
            last_ = pt;
            if (pt.x > W_ - 14 && scroll_.content > scroll_.view + 1) {
                const auto [top, h] = Thumb();
                if (pt.y < top || pt.y > top + h) scroll_.y = (pt.y - h / 2) / std::max(1.f, scroll_.view - h) * scroll_.Max();
                scroll_.Clamp();
                grab_ = pt.y - Thumb().first;
                drag_ = Drag::Bar;
                host.Invalidate();
                return true;
            }
            const Pos p = HitPos(pt);
            if (GetKeyState(VK_SHIFT) >= 0 || anchor_ == focus_) anchor_ = p;
            focus_ = p;
            down_ = LinkAt(pt);
            moved_ = false;
            drag_ = Drag::Text;
            host.Invalidate();
            return true;
        }
        case WM_MOUSEMOVE:
            if (drag_ == Drag::None) return false;
            if (!(wp & MK_LBUTTON)) { drag_ = Drag::None; return false; }
            if (drag_ == Drag::Bar) {
                scroll_.y = (pt.y - grab_) / std::max(1.f, scroll_.view - Thumb().second) * scroll_.Max();
                scroll_.Clamp();
            } else {
                if (std::fabs(pt.x - last_.x) + std::fabs(pt.y - last_.y) > 4) moved_ = true;
                if (moved_) {
                    last_ = pt;
                    if (pt.y < 0 || pt.y > scroll_.view) Tick();
                    focus_ = HitPos(pt);
                }
            }
            host.Invalidate();
            return true;
        case WM_LBUTTONUP:
            if (drag_ == Drag::None) return false;
            if (drag_ == Drag::Text && !moved_) { focus_ = anchor_ = HitPos(pt); if (down_ >= 0 && LinkAt(pt) == down_) Follow(down_); }
            drag_ = Drag::None;
            host.Invalidate();
            return true;
        case WM_LBUTTONDBLCLK: {
            const Pos p = HitPos(pt);
            bool over = false;
            PieceAt(pt, &over);
            if (!over) return false;   // the margins: the host's full screen
            const std::wstring& t = leaves_[size_t(p.leaf)].b->text;
            uint32_t a = std::min<uint32_t>(p.at, uint32_t(t.size())), e = a;
            auto word = [](wchar_t c) { return iswalnum(c) || c == L'_' || c == L'\'' || (c > 0x2000 && c != 0xFFFC); };
            if (a > 0 && (a == t.size() || !word(t[a])) && word(t[a - 1])) e = --a;
            while (a > 0 && word(t[a - 1])) --a;
            while (e < t.size() && word(t[e])) ++e;
            if (e == a && e < t.size()) ++e;
            anchor_ = {p.leaf, a};
            focus_ = {p.leaf, e};
            drag_ = Drag::None;
            host.Invalidate();
            return true;
        }
        }
        return false;
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override {
        if (!page_ || pt.x > W_ - 14) return nullptr;
        if (drag_ != Drag::Text && LinkAt(pt) >= 0) return LoadCursorW(nullptr, IDC_HAND);
        bool over = false;
        PieceAt(pt, &over);
        return over ? LoadCursorW(nullptr, IDC_IBEAM) : nullptr;
    }
    bool WantsKey(UINT vk) override { return find_ && find_->WantsKey(vk); }
    bool OnChar(wchar_t ch) override { return find_ && find_->OnChar(ch); }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!page_) return false;
        if (find_ && find_->IsOpen() && find_->OnKey(vk, ctrl, shift)) return true;
        if (keys::Is(L"doc.find", vk, ctrl, shift)) { if (find_ && find_->Focused()) find_->Close(); else OpenFind(); return true; }
        const bool next = keys::Is(L"doc.find_next", vk, ctrl, shift), prev = keys::Is(L"doc.find_prev", vk, ctrl, shift);
        if (next || prev) { if (!find_ || !find_->IsOpen()) OpenFind(); else Step(prev ? -1 : 1); return true; }
        if (keys::Is(L"doc.select_all", vk, ctrl, shift)) { SelectAll(); return true; }
        if (keys::Is(L"doc.copy", vk, ctrl, shift)) { if (!Selected()) return false; Copy(); return true; }   // nothing selected: the host copies the file
        if (keys::Is(L"zoom_in", vk, ctrl, shift)) { Zoom(zoom_ + 1); return true; }
        if (keys::Is(L"zoom_out", vk, ctrl, shift)) { Zoom(zoom_ - 1); return true; }
        if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { Zoom(0); return true; }
        if (scroll_.Key(vk, ctrl)) { host.Invalidate(); return true; }
        return false;
    }
    void OnTimer() override {
        bool more = false;
        if (drag_ == Drag::Text && moved_ && (last_.y < 0 || last_.y > scroll_.view)) {
            scroll_.y += std::clamp(last_.y < 0 ? last_.y : last_.y - scroll_.view, -80.f, 80.f) * 0.5f;
            scroll_.Clamp();
            focus_ = HitPos(last_);
            more = true;
            host.Invalidate();
        }
        // Real heights for what is not on screen yet, a few milliseconds at a time.
        if (layoutW_ > 0 && next_ < items_.size()) {
            const double t0 = NowMs();
            const size_t top = ItemAt(scroll_.y);
            const float part = scroll_.y - items_[top].y;
            while (next_ < items_.size() && NowMs() - t0 < 7) { if (!items_[next_].known) Measure(next_, false); ++next_; }
            Heights();
            scroll_.y = items_[top].y + part;
            more = true;
            if (next_ >= items_.size()) host.Invalidate();
        }
        if (!more) { host.StopTimer(); ticking_ = false; }
    }

    enum : UINT { kCopy = 1, kAll, kFind, kOpen, kCopyLink, kHeading = 1000 };
    void BuildMenu(Menu& m) override {
        if (!page_) return;
        m.Add(kCopy, L"Copy", keys::First(L"doc.copy"), Selected());
        m.Add(kAll, L"Select all", keys::First(L"doc.select_all"));
        m.Add(kFind, L"Find...", keys::First(L"doc.find"));
        POINT p{};
        GetCursorPos(&p);
        ScreenToClient(host.ContentWindow(), &p);
        const float s = host.Scale();
        menuLink_ = LinkAt(D2D1::Point2F(p.x / s, p.y / s));
        if (menuLink_ >= 0) { m.Separator(); m.Add(kOpen, page_->links[size_t(menuLink_)][0] == L'#' ? L"Go to" : L"Open link"); m.Add(kCopyLink, L"Copy link"); }
        std::vector<size_t> heads;
        for (size_t i = 0; i < leaves_.size() && heads.size() < 60; ++i) if (auto k = leaves_[i].b->kind; (k == Block::Heading || k == Block::Sub) && !leaves_[i].b->text.empty()) heads.push_back(i);
        if (heads.size() > 1 && !page_->plain) {
            m.Separator();
            auto& sub = m.Sub(L"Go to heading");
            for (size_t i : heads) { const Block& b = *leaves_[i].b; std::wstring t = (b.kind == Block::Sub ? L"    " : L"") + (b.label.empty() ? L"" : b.label + L" ") + Flat(b.text).substr(0, 60); for (size_t q = 0; (q = t.find(L'&', q)) != std::wstring::npos; q += 2) t.insert(q, 1, L'&'); sub.Add(UINT(kHeading + i), t); }
        }
    }
    void OnMenu(UINT id) override {
        if (!page_) return;
        if (id == kCopy) Copy();
        else if (id == kAll) SelectAll();
        else if (id == kFind) OpenFind();
        else if (id == kOpen) { if (menuLink_ >= 0) Follow(menuLink_); }
        else if (id == kCopyLink) { if (menuLink_ >= 0) CopyText(host.Window(), page_->links[size_t(menuLink_)]); }
        else if (id >= kHeading) Reveal({int(id - kHeading), 0}, 24);
    }

private:
    struct Pos { int leaf = 0; uint32_t at = 0; auto operator<=>(const Pos&) const = default; };
    enum class Sep : uint8_t { None, Paragraph, Line, Cell, Row };   // what divides a paragraph from the one before it
    struct Leaf { const Block* b; int item; Sep sep; };
    struct Item { const Block* b; int r0, r1; float y = 0, h = 0; bool known = false; std::unique_ptr<Laid> laid; };   // a paragraph, or rows of a table
    enum class Drag { None, Text, Bar };

    // ---------------------------------------------------------------- the paragraphs in reading order
    void Walk(Block& b, int item, Sep sep) {
        if (b.kind == Block::Rule) return;
        if (b.kind != Block::Grid) { b.leaf = int(leaves_.size()); leaves_.push_back({&b, item, sep}); return; }
        if (b.table < 0) return;
        Table& t = page_->tables[size_t(b.table)];
        for (size_t r = 0; r < t.rows.size(); ++r) WalkRow(t, r, item, r ? Sep::Row : sep);
    }
    void WalkRow(Table& t, size_t r, int item, Sep sep) {
        for (size_t c = 0; c < t.rows[r].cells.size(); ++c) {
            bool first = true;
            for (auto& b : t.rows[r].cells[c].blocks) { Walk(b, item, first ? (c ? Sep::Cell : sep) : Sep::Line); first = false; }
        }
    }
    void Number() {
        for (auto& b : page_->blocks) {
            if (b.kind != Block::Grid) { items_.push_back({&b, 0, 0}); Walk(b, int(items_.size()) - 1, Sep::Paragraph); continue; }
            if (b.table < 0) continue;
            Table& t = page_->tables[size_t(b.table)];
            for (auto [r0, r1] : Flow::Groups(t)) {
                items_.push_back({&b, r0, r1});
                for (int r = r0; r < r1; ++r) WalkRow(t, size_t(r), int(items_.size()) - 1, r ? Sep::Row : Sep::Paragraph);
            }
        }
    }

    // ---------------------------------------------------------------- geometry
    float Z() const { return float(std::pow(1.1, zoom_)); }
    float Guess(const Item& i) const {
        const float z = Z();
        if (i.b->kind == Block::Rule) return 24 * z;
        if (i.b->kind == Block::Grid) {
            float h = 0;
            const Table& t = page_->tables[size_t(i.b->table)];
            for (int r = i.r0; r < i.r1; ++r) h += std::max(t.rows[size_t(r)].height, 24.f);
            return h * z;
        }
        const Block& b = *i.b;
        const float size = (b.runs.empty() ? 11 : b.runs[0].look.size) * 96 / 72 * z, per = std::max(4.f, colW_ / (size * 0.5f));
        float h = std::ceil(std::max<size_t>(1, b.text.size()) / per) * size * 1.35f * (b.line > 0 ? b.line : 1) + (b.before + b.after) * z;
        for (auto& p : b.pictures) h += p.h * z;
        return h;
    }
    void Heights() {
        float y = kTop;
        for (auto& i : items_) { i.y = y; y += i.h; }
        scroll_.content = y + kTop;
        scroll_.Clamp();
    }
    void Measure(size_t n, bool keep) {
        Item& i = items_[n];
        if (i.laid) return;
        auto l = std::make_unique<Laid>();
        float y = 0;
        if (i.b->kind == Block::Grid) {
            const Table& t = page_->tables[size_t(i.b->table)];
            flow_.AddRows(*l, t, size_t(i.r0), size_t(i.r1), 0, y, colW_);
            if (size_t(i.r1) == t.rows.size() && page_->plain) y += 12;
        } else flow_.Add(*l, *i.b, 0, y, colW_);
        i.h = y;
        i.known = true;
        if (keep) { i.laid = std::move(l); ++live_; }
    }
    // Sizes for this window; what is on screen gets its real height without moving what is at the top.
    void Arrange(float W, float H) {
        if (W != layoutW_) {
            if (layoutW_ > 0 && want_ < 0 && !items_.empty()) { want_ = int(ItemAt(scroll_.y)); wantPart_ = std::clamp((scroll_.y - items_[size_t(want_)].y) / std::max(1.f, items_[size_t(want_)].h), 0.f, 1.f); if (scroll_.y < 1) want_ = -1; }
            layoutW_ = W;
            W_ = W;
            const float m = W > 700 ? 40.f : 18.f, z = Z();
            colW_ = std::max(60.f, std::min(W - 2 * m, page_->width * z));
            x_ = std::round((W - colW_) / 2);
            flow_.zoom = z;
            flow_.Reset();
            live_ = 0;
            next_ = 0;
            for (auto& i : items_) { i.laid.reset(); i.known = false; i.h = Guess(i); }
            scroll_.view = H;
            Heights();
            if (want_ >= 0) { Measure(size_t(want_), true); Heights(); scroll_.y = items_[size_t(want_)].y + wantPart_ * items_[size_t(want_)].h; scroll_.Clamp(); want_ = -1; }
            Tick();
        }
        scroll_.view = H;
        for (int turn = 0; turn < 4 && !items_.empty(); ++turn) {
            const size_t top = ItemAt(scroll_.y);
            const float part = scroll_.y - items_[top].y;
            bool changed = false;
            float y = items_[top].y;
            for (size_t i = top; i < items_.size() && y < scroll_.y + H + 60; ++i) { const float was = items_[i].h; Measure(i, true); if (items_[i].h != was) changed = true; y += items_[i].h; }
            if (!changed) break;
            Heights();
            scroll_.y = items_[top].y + part;
            scroll_.Clamp();
        }
        if (live_ > 600) {   // far away: only the height is worth keeping
            live_ = 0;
            for (auto& i : items_) if (i.laid) { if (i.y + i.h < scroll_.y - 3 * H || i.y > scroll_.y + 4 * H) i.laid.reset(); else ++live_; }
        }
        scroll_.Clamp();
    }
    size_t ItemAt(float y) const {
        size_t a = 0, z = items_.size();
        while (z - a > 1) { const size_t m = (a + z) / 2; if (items_[m].y <= y) a = m; else z = m; }
        return a;
    }
    std::pair<float, float> Thumb() const {   // as Scroller::DrawBar draws it
        const float h = std::max(28.f, scroll_.view * scroll_.view / std::max(1.f, scroll_.content));
        return {(scroll_.view - h) * scroll_.y / std::max(1.f, scroll_.Max()), h};
    }
    void Tick() { if (!ticking_) { host.StartTimer(15); ticking_ = true; } }
    void Zoom(int z) {
        z = std::clamp(z, -6, 12);
        if (z == zoom_ || items_.empty()) return;
        want_ = int(ItemAt(scroll_.y));
        wantPart_ = std::clamp((scroll_.y - items_[size_t(want_)].y) / std::max(1.f, items_[size_t(want_)].h), 0.f, 1.f);
        zoom_ = z;
        layoutW_ = -1;
        host.Invalidate();
    }
    const Piece* PieceOf(int leaf) {
        Item& i = items_[size_t(leaves_[size_t(leaf)].item)];
        Measure(size_t(leaves_[size_t(leaf)].item), true);
        for (auto& p : i.laid->pieces) if (p.block->leaf == leaf) return &p;
        return nullptr;
    }
    // The paragraph under or closest to a point.
    const Piece* PieceAt(D2D1_POINT_2F pt, bool* over = nullptr, size_t* item = nullptr) {
        if (items_.empty() || layoutW_ <= 0) return nullptr;
        const float y = pt.y + scroll_.y, x = pt.x - x_;
        size_t i = ItemAt(y);
        const Piece* best = nullptr;
        for (int back = 0; back < 50; ++back) {
            Measure(i, true);
            float d = 1e9f;
            for (auto& p : items_[i].laid->pieces) {
                const float py = items_[i].y + p.y, dy = y < py ? py - y : y > py + p.h ? y - py - p.h : 0, dx = x < p.x ? p.x - x : x > p.x + p.w ? x - p.x - p.w : 0;
                if (const float v = dy * 1000 + dx; v < d) { d = v; best = &p; }
            }
            if (best || !i) { if (over) *over = best && d < 4; break; }
            --i;
        }
        if (item) *item = i;
        return best;
    }
    Pos HitPos(D2D1_POINT_2F pt) {
        size_t i = 0;
        const Piece* p = PieceAt(pt, nullptr, &i);
        if (!p) return {};
        const float y = pt.y + scroll_.y - items_[i].y;
        if (y > p->y + p->h + 2 && items_[i].b->kind != Block::Grid) return {p->block->leaf, uint32_t(p->block->text.size())};
        return {p->block->leaf, Flow::Hit(*p, pt.x - x_, std::clamp(y, p->y, p->y + p->h - 0.5f))};
    }
    int LinkAt(D2D1_POINT_2F pt) {
        bool over = false, in = false;
        size_t i = 0;
        const Piece* p = PieceAt(pt, &over, &i);
        if (!p || !over) return -1;
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS m{};
        p->tl->HitTestPoint(pt.x - x_ - p->x, pt.y + scroll_.y - items_[i].y - p->y, &trailing, &inside, &m);
        in = inside != FALSE;
        const Look* l = in && m.textPosition >= p->lead ? Flow::LookAt(*p->block, m.textPosition - p->lead) : nullptr;
        return l && l->link >= 0 && size_t(l->link) < page_->links.size() && !page_->links[size_t(l->link)].empty() ? l->link : -1;
    }
    void Follow(int link) {
        const std::wstring& l = page_->links[size_t(link)];
        if (TestDump()) Out(L"doc follow = %s", l.c_str());
        if (WebLink(l)) { docs::LaunchUrl(host, l); return; }
        if (l[0] != L'#') { host.SetStatusNote(L"This link points to a file. Right-click to copy it."); return; }
        for (auto& [name, leaf] : page_->marks) if (_wcsicmp(name.c_str(), l.c_str() + 1) == 0 && !leaves_.empty()) { Reveal({int(std::min(leaf, leaves_.size() - 1)), 0}, 24); return; }
    }
    void Reveal(Pos p, float above) {   // above: how far from the top of the window
        if (p.leaf < 0 || size_t(p.leaf) >= leaves_.size()) return;
        for (int turn = 0; turn < 3; ++turn) {
            const Piece* q = PieceOf(p.leaf);
            if (!q) return;
            Heights();
            const auto r = Flow::Where(*q, p.at);
            scroll_.y = items_[size_t(leaves_[size_t(p.leaf)].item)].y + r.top - above;
            scroll_.Clamp();
            if (layoutW_ > 0) Arrange(layoutW_, scroll_.view);
        }
        if (TestDump()) Out(L"doc top = %d of %zu", leaves_.empty() ? 0 : p.leaf, leaves_.size());
        host.Invalidate();
    }

    // ---------------------------------------------------------------- selection
    bool Selected() const { return anchor_ != focus_; }
    void SelectAll() { if (leaves_.empty()) return; anchor_ = {}; focus_ = {int(leaves_.size()) - 1, uint32_t(leaves_.back().b->text.size())}; host.Invalidate(); }
    void Marks(const Block& b, const Theme& th, std::vector<Span>& out) const {
        for (auto it = std::lower_bound(matches_.begin(), matches_.end(), FindMatch{b.leaf, 0, 0}); it != matches_.end() && it->item == b.leaf; ++it) {
            const bool now = cur_ >= 0 && &*it == &matches_[size_t(cur_)];
            out.push_back({it->pos, it->pos + it->len, now ? ui::WithAlpha(D2D1::ColorF(0xFF9800), 0.75f) : th.findHit});
        }
        const Pos a = std::min(anchor_, focus_), z = std::max(anchor_, focus_);
        if (a == z || b.leaf < a.leaf || b.leaf > z.leaf) return;
        out.push_back({b.leaf == a.leaf ? a.at : 0, b.leaf == z.leaf ? z.at : uint32_t(b.text.size()), ui::WithAlpha(th.accent, th.dark ? 0.38f : 0.3f)});
    }
    std::wstring SelectedText() const {
        const Pos a = std::min(anchor_, focus_), z = std::max(anchor_, focus_);
        std::wstring o;
        if (a == z) return o;
        for (int i = a.leaf; i <= z.leaf && o.size() < 30u << 20; ++i) {
            const Leaf& l = leaves_[size_t(i)];
            const uint32_t from = i == a.leaf ? a.at : 0, to = i == z.leaf ? z.at : uint32_t(l.b->text.size());
            if (i > a.leaf) o += l.sep == Sep::Cell ? L"\t" : l.sep == Sep::Line ? L" " : L"\r\n";
            if (!from && to && !l.b->label.empty()) o += l.b->label + L"\t";
            for (uint32_t k = from; k < to; ++k) if (const wchar_t c = l.b->text[k]; c == L'\n') o += L"\r\n"; else if (c != 0xFFFC) o += c;
        }
        return o;
    }
    void Copy() {
        const std::wstring t = SelectedText();
        if (TestDump()) Out(L"doc copy = %s", Flat(t).c_str());
        if (!t.empty()) CopyText(host.Window(), t);
    }

    // ---------------------------------------------------------------- find
    void OpenFind() {
        if (!find_) {
            find_ = std::make_unique<FindBar>(host);
            find_->onChange = [this] { Search(); };
            find_->onStep = [this](int d) { Step(d); };
            find_->onClosed = [this] { matches_.clear(); cur_ = -1; host.Invalidate(); };
        }
        const std::wstring seed = Selected() && anchor_.leaf == focus_.leaf ? SelectedText() : L"";
        find_->Open(seed.size() <= 60 && seed.find(L'\n') == std::wstring::npos ? seed : L"");
        host.Invalidate();
    }
    void Search() {
        std::wstring q = find_->Query();
        const bool mc = find_->MatchCase();
        matches_.clear();
        cur_ = -1;
        if (!q.empty()) {
            if (!mc) for (auto& ch : q) ch = docs::Fold(ch);
            for (size_t i = 0; i < leaves_.size() && matches_.size() < docs::kMaxMatches; ++i) {
                const std::wstring& t = leaves_[i].b->text;
                docs::FindAll(t.data(), t.size(), q, mc, [&](size_t p) { matches_.push_back({int(i), uint32_t(p), uint32_t(q.size())}); return true; });
            }
            if (!matches_.empty()) {   // the first one from what is on screen on
                int leaf = 0;
                if (const Piece* p = PieceAt(D2D1::Point2F(x_, 0))) leaf = p->block->leaf;
                const auto it = std::lower_bound(matches_.begin(), matches_.end(), FindMatch{leaf, 0, 0});
                cur_ = it == matches_.end() ? 0 : int(it - matches_.begin());
                Show();
            }
        }
        find_->SetResult(cur_, int(matches_.size()), false, matches_.size() >= docs::kMaxMatches);
        host.Invalidate();
    }
    void Step(int d) {
        if (matches_.empty()) return;
        const int n = int(matches_.size());
        cur_ = ((cur_ + d) % n + n) % n;
        Show();
        find_->SetResult(cur_, n, false, matches_.size() >= docs::kMaxMatches);
    }
    void Show() {
        const auto& m = matches_[size_t(cur_)];
        if (TestDump()) Out(L"doc found = %d of %zu: %s", cur_ + 1, matches_.size(), Flat(leaves_[size_t(m.item)].b->text).substr(0, 120).c_str());
        const Piece* p = PieceOf(m.item);
        if (!p) return;
        const auto r = Flow::Where(*p, m.pos);
        const float y = items_[size_t(leaves_[size_t(m.item)].item)].y + r.top - scroll_.y;
        if (y < 60 || y > scroll_.view - 60) Reveal({m.item, m.pos}, scroll_.view * 0.35f);
        host.Invalidate();
    }

    // PLUTO_TEST_DUMP_INFO=1 (tests): the words themselves, a picture says too little about them.
    static std::wstring Flat(std::wstring s) {
        for (size_t p = 0; (p = s.find(L'\xFFFC', p)) != std::wstring::npos;) s.replace(p, 1, L"[picture]");
        std::erase(s, L'\r');
        for (auto& c : s) if (c < L' ') c = c == L'\n' ? L'\x21B5' : L' ';
        return s.substr(0, 700);
    }
    std::wstring CellText(const Cell& c) const {
        std::wstring s;
        for (auto& b : c.blocks) {
            if (!s.empty()) s += L' ';
            if (b.kind == Block::Grid && b.table >= 0) { for (auto& r : page_->tables[size_t(b.table)].rows) for (auto& k : r.cells) s += L"[" + CellText(k) + L"]"; }
            else s += (b.label.empty() ? L"" : b.label + L" ") + b.text;
        }
        return s;
    }
    void Dump() {
        if (!TestDump()) return;
        static const wchar_t* kinds[] = {L"para", L"title", L"heading", L"sub", L"label", L"rule", L"grid"};
        Out(L"doc status = %s", page_->status.c_str());
        if (!page_->cut.empty()) Out(L"doc cut = %s", page_->cut.c_str());
        Out(L"doc size = %zu paragraphs, %zu tables, %zu pictures, width %.0f", leaves_.size(), page_->tables.size(), page_->pictures.size(), page_->width);
        size_t looks = 0;
        for (size_t i = 0; i < page_->blocks.size() && i < 1500; ++i) {
            const Block& b = page_->blocks[i];
            if (b.kind == Block::Grid) {
                const Table& t = page_->tables[size_t(b.table)];
                for (size_t r = 0; r < t.rows.size() && r < 260; ++r) {
                    std::wstring l;
                    for (auto& c : t.rows[r].cells) l += CellText(c) + L" | ";
                    Out(L"doc row = %s", Flat(l).c_str());
                }
                continue;
            }
            Out(L"doc %s = %s%s", kinds[b.kind], b.label.empty() ? L"" : (b.label + L" > ").c_str(), Flat(b.text).c_str());
            if (page_->plain) continue;
            for (auto& r : b.runs) {
                if (++looks > 400 || !r.len) break;
                const Look& k = r.look;
                Out(L"doc look = %s | %s %.1f color %06X back %06X%s%s%s%s%s%s align %d indent %.0f,%.0f", Flat(b.text.substr(r.start, r.len)).substr(0, 40).c_str(), k.font.c_str(), k.size, k.color & 0xFFFFFF, k.back & 0xFFFFFF, k.bold ? L" bold" : L"", k.italic ? L" italic" : L"",
                    k.underline ? L" underline" : L"", k.strike ? L" strike" : L"", k.script > 0 ? L" super" : k.script < 0 ? L" sub" : L"", k.link >= 0 ? (L" link " + page_->links[size_t(k.link)]).c_str() : L"", b.align, b.left, b.first);
            }
        }
        fil::DumpInfoForTest(*this);
    }

    static constexpr float kTop = 28;
    Reader read_;
    int w0_, h0_;
    std::shared_ptr<Page> page_;
    Gallery gallery_;
    Flow flow_;
    std::vector<Item> items_;
    std::vector<Leaf> leaves_;
    ComPtr<ID2D1SolidColorBrush> br_;
    fil::Scroller scroll_;
    float layoutW_ = -1, W_ = 0, colW_ = 600, x_ = 0, grab_ = 0, wheel_ = 0, wantPart_ = 0;
    int zoom_ = 0, want_ = -1, down_ = -1, menuLink_ = -1;
    size_t next_ = 0, live_ = 0;
    bool ticking_ = false, moved_ = false;
    Pos anchor_, focus_;
    Drag drag_ = Drag::None;
    D2D1_POINT_2F last_{};
    std::unique_ptr<FindBar> find_;
    std::vector<FindMatch> matches_;
    int cur_ = -1;
};

} // namespace

std::shared_ptr<Previewer> CreateView(IHost& h, Reader read, int w, int hgt) { return std::make_shared<PageView>(h, read, w, hgt); }

// ---------------------------------------------------------------- mail, contact cards and rich text: plain blocks in Pluto's own look
Page FromPlain(doc::Doc&& d) {
    Page p;
    p.plain = true;
    p.width = 760;
    p.status = d.status + (d.textOnly ? L"  ·  text only" : L"");
    p.info = std::move(d.info);
    if (d.truncated) p.cut = L"the end of a very long document";
    auto text = [&](std::wstring&& s, float size, bool bold) {
        Block b;
        b.text = std::move(s);
        Look l;
        l.size = size;
        l.bold = bold;
        b.runs.push_back({0, uint32_t(b.text.size()), l});
        p.chars += b.text.size();
        ++p.paragraphs;
        return b;
    };
    for (auto& s : d.blocks) {
        if (s.kind == doc::Block::Grid) {
            const doc::Table& t = d.tables[size_t(s.table)];
            Table o;
            o.cols.assign(std::max<size_t>(1, t.cols), 0.f);
            for (auto& r : t.rows) {
                Row row;
                for (size_t c = 0; c < r.size() && c < o.cols.size(); ++c) {
                    Cell cell;
                    cell.col = int(c);
                    for (auto& e : cell.edge) e = 0xC0C0C0;
                    cell.blocks.push_back(text(std::wstring(r[c]), 9.75f, false));
                    row.cells.push_back(std::move(cell));
                }
                o.rows.push_back(std::move(row));
            }
            Block b;
            b.kind = Block::Grid;
            b.table = int(p.tables.size());
            p.tables.push_back(std::move(o));
            p.blocks.push_back(std::move(b));
            continue;
        }
        Block b;
        switch (s.kind) {
        case doc::Block::Title: b = text(std::move(s.text), 21, true); b.kind = Block::Title; b.after = 16; break;
        case doc::Block::Heading: b = text(std::move(s.text), 15, true); b.kind = Block::Heading; b.before = 14; b.after = 8; break;
        case doc::Block::Sub: b = text(std::move(s.text), 11, true); b.kind = Block::Sub; b.before = 8; b.after = 6; break;
        case doc::Block::Label: b = text(std::move(s.text), 9, true); b.kind = Block::Label; b.before = 4; b.after = 4; b.runs[0].look.color = 0x808080; break;
        case doc::Block::Rule: b.kind = Block::Rule; break;
        default: b = text(std::move(s.text), 10.5f, false); b.after = 10; b.line = 1.2f; break;
        }
        p.blocks.push_back(std::move(b));
    }
    return p;
}

} // namespace glimpse::fil::page
