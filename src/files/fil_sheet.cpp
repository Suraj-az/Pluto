// Pluto "files" module - the grid of a worksheet or a database table (model: fil_sheet.h).
//
// Top: the selected cell's address and everything in it. Middle: the cells, with the frozen rows and columns of the file. Bottom: the
// sheets, and count / sum / average of the selection. Only the cells on screen are laid out, so a million rows scroll like ten.
#include "fil_grid.h"
#include "core/keymap.h"
#include "core/menu.h"

namespace glimpse::fil::sheet {
namespace {

using docs::FindBar;
using page::TestDump;
using page::WebLink;

class SheetView final : public Previewer, Grid {
public:
    SheetView(IHost& h, Reader r) : Previewer(h), read_(r) {}

    void Open(const FileInfo& f) override {
        const float s = host.Scale();
        host.SetContentSize(int(1180 * s), int(780 * s));
        file_ = f;
        Load(0, true);
    }
    void Close() override {
        if (find_) find_->Close();
        gen_->fetch_add(1);
        ++loadGen_;
        text_.clear();
        book_.reset();
    }
    void OnDeviceLost() override { br_.Reset(); }
    void OnResize(const RECT&) override { if (book_) { Measure(); Clamp(); host.Invalidate(); } }

    std::vector<double> SaveView() override { return {double(book_ ? book_->current : 0), sx_, sy_, double(act_.r), double(act_.c), double(user_), double(zoom_), double(book_ ? book_->part.first : 0)}; }
    void RestoreView(const std::vector<double>& v) override {
        if (v.size() != 8 || !book_) return;
        State s{v[1], v[2], {int(v[3]), int(v[4])}, {int(v[3]), int(v[4])}, v[5] != 0, {}};
        zoom_ = std::clamp(int(v[6]), -6, 12);
        const size_t which = size_t(v[0]);
        Book::Part part;
        part.first = std::max(0ll, (long long)v[7]);
        if (which < book_->names.size() && (which != book_->current || part.first != book_->part.first || book_->partial)) {
            states_[which] = s;
            Load(which, false, part);
        }
        else Apply(s);
    }
    void BuildInfo(std::vector<InfoSection>& out) override { if (book_) out.insert(out.end(), book_->info.begin(), book_->info.end()); }

    // ---------------------------------------------------------------- drawing
    void SayContent(std::vector<std::wstring>& lines) const override { SayGrid(lines); }
    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!book_) return;
        DrawGrid(dc, rc);
        CellBar(dc, host.GetTheme());
    }

    // ---------------------------------------------------------------- input
    bool WantsKey(UINT vk) override {
        if (find_ && find_->WantsKey(vk)) return true;
        return user_ && (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_ESCAPE);
    }
    bool OnChar(wchar_t ch) override { return find_ && find_->OnChar(ch); }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!book_) return false;
        if (find_ && find_->IsOpen() && find_->OnKey(vk, ctrl, shift)) return true;
        if (keys::Is(L"doc.find", vk, ctrl, shift)) { if (find_ && find_->Focused()) find_->Close(); else OpenFind(); return true; }
        const bool next = keys::Is(L"doc.find_next", vk, ctrl, shift), prev = keys::Is(L"doc.find_prev", vk, ctrl, shift);
        if (next || prev) { if (!find_ || !find_->IsOpen()) OpenFind(); else Step(prev ? -1 : 1); return true; }
        if (vk != VK_END) endPending_ = false;
        if (keys::Is(L"doc.select_all", vk, ctrl, shift)) { SelectSheet(); return true; }
        if (user_ && keys::Is(L"doc.copy", vk, ctrl, shift)) { Copy(); return true; }   // else the host copies the file
        if (ctrl && (vk == VK_PRIOR || vk == VK_NEXT)) { Go(int(loading_ ? requested_ : book_->current) + (vk == VK_NEXT ? 1 : -1)); return true; }
        if (keys::Is(L"zoom_in", vk, ctrl, shift)) { Zoom(zoom_ + 1); return true; }
        if (keys::Is(L"zoom_out", vk, ctrl, shift)) { Zoom(zoom_ - 1); return true; }
        if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { Zoom(0); return true; }
        if (user_ && vk == VK_ESCAPE) { user_ = false; anc_ = act_; Changed(); return true; }
        if (vk == VK_END && book_->partial && !loading_) {
            endPending_ = true;
            endCtrl_ = ctrl;
            endShift_ = shift;
        }
        return GridNav(vk, ctrl, shift);
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!book_) return false;
        if (msg == WM_LBUTTONDOWN || msg == WM_MOUSEWHEEL) endPending_ = false;
        if (msg == WM_LBUTTONDOWN && find_) find_->SetFocus(false);
        if (more_.Track(msg, pt)) { open_ = !open_; barY_ = 0; host.Invalidate(); return true; }
        if (link_.Track(msg, pt)) { OpenLink(); return true; }
        if (back_.Track(msg, pt)) { Turn(-1); return true; }
        if (on_.Track(msg, pt)) { Turn(1); return true; }
        if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE) {
            const bool hot = more_.hover || link_.hover || back_.hover || on_.hover;
            if (hot || moreWas_) host.Invalidate();
            moreWas_ = hot;
        }
        if (msg == WM_MOUSEWHEEL && open_ && pt.y < BarH() && !(GET_KEYSTATE_WPARAM(wp) & MK_CONTROL)) { barY_ -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 40; host.Invalidate(); return true; }
        if (msg == WM_LBUTTONDBLCLK && pt.y < BarH() && more_.enabled) { open_ = !open_; barY_ = 0; host.Invalidate(); return true; }
        if (msg == WM_RBUTTONDOWN && find_) find_->SetFocus(false);
        if (msg == WM_LBUTTONDOWN && book_->partial && pt.y >= BarH() && pt.y < Top() && pt.x < numW_) {
            SelectSheet();
            return true;
        }
        return GridMouse(msg, pt, wp);
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override { return book_ ? GridCursor(pt) : nullptr; }
    void OnTimer() override { GridTick(); }

    enum : UINT { kCopy = 1, kCopyShown, kAll, kFind, kOpen, kCopyLink, kFirst, kBefore, kAfter, kLast, kSheet = 100 };
    void BuildMenu(Menu& m) override {
        if (!book_) return;
        m.Add(kCopy, L"Copy", m.Shortcut(L"doc.copy", user_), user_);
        const Cell* c = book_->sheet.At(act_.r, act_.c);
        if (c && c->formula) m.Add(kCopyShown, L"Copy formula", nullptr, user_);
        m.Add(kAll, L"Select all", keys::First(L"doc.select_all"));
        m.Add(kFind, L"Find...", keys::First(L"doc.find"));
        if (user_ && !LinkOf(act_).empty()) { m.Separator(); m.Add(kOpen, L"Open link"); m.Add(kCopyLink, L"Copy link"); }
        if (Parts()) {
            const auto& p = book_->part;
            m.Separator();
            m.Add(kFirst, L"First rows", nullptr, !loading_ && p.first > 0);
            m.Add(kBefore, L"Previous rows", nullptr, !loading_ && p.first > 0);
            m.Add(kAfter, L"Next rows", nullptr, !loading_ && p.more);
            m.Add(kLast, L"Last rows", nullptr, !loading_ && p.more);
        }
        if (book_->names.size() > 1) {
            m.Separator();
            auto& sub = m.Sub(book_->chooser, !loading_);
            for (size_t i = 0; i < book_->names.size() && i < 2000; ++i) sub.Radio(UINT(kSheet + i), book_->names[i], i == book_->current);
        }
    }
    void OnMenu(UINT id) override {
        if (!book_) return;
        if (id == kCopy) Copy();
        else if (id == kCopyShown) { if (auto c = book_->sheet.At(act_.r, act_.c)) CopyText(host.Window(), PlainFormula(book_->Text(c->formula))); }
        else if (id == kAll) SelectSheet();
        else if (id == kFind) OpenFind();
        else if (id == kOpen) OpenLink();
        else if (id == kCopyLink) CopyText(host.Window(), LinkOf(act_));
        else if (id == kFirst) Turn(-2);
        else if (id == kBefore) Turn(-1);
        else if (id == kAfter) Turn(1);
        else if (id == kLast) Turn(2);
        else if (id >= kSheet) Go(int(id - kSheet));
    }

private:
    // ---------------------------------------------------------------- the grid's window
    IDWriteFactory* GridDWrite() const override { return host.DWrite(); }
    const Theme& GridTheme() const override { return host.GetTheme(); }
    void GridInvalidate() override { host.Invalidate(); }
    void GridTimer(bool on) override { if (on) host.StartTimer(15); else host.StopTimer(); }
    D2D1_SIZE_F GridSize() const override { const RECT r = host.ContentRectPx(); const float s = host.Scale(); return {r.right / s, r.bottom / s}; }
    void GridGo(int i) override { Go(i); }
    float BarH() const override { return open_ ? std::min(kBarH + 110.f, std::max(kBarH, H_ * 0.45f)) : kBarH; }
    void OnSelection() override {   // what the bar at the top shows
        barY_ = 0;
        if (!TestDump()) return;
        const Cell* c = book_->sheet.At(act_.r, act_.c);
        const std::wstring link = LinkOf(act_), note = NoteOf(act_);
        Out(L"sheet select = %s | %s | %s | count %zu sum %g%s%s", Address().c_str(), c ? OneLine(book_->Value(*c)).substr(0, 300).c_str() : L"",
            c && c->formula ? book_->Text(c->formula).c_str() : L"", count_, sum_, link.empty() ? L"" : (L" | link " + link).c_str(), note.empty() ? L"" : (L" | note " + OneLine(note)).c_str());
    }
    void SelectSheet() {
        if (book_->partial) host.SetStatusNote(L"Wait for the remaining rows before selecting the entire sheet.");
        else SelectAll();
    }
    void Copy() {
        if (book_->partial && mode_ == Mode::Cols) {
            host.SetStatusNote(L"Wait for the remaining rows before copying entire columns.");
            return;
        }
        if (const std::wstring o = SelectionText(); !o.empty()) CopyText(host.Window(), o);
    }

    struct State { double sx = 0, sy = 0; Cur act, anc; bool user = false; Book::Part part; };

    // ---------------------------------------------------------------- loading
    bool Parts() const { return book_->part.first > 0 || book_->part.more; }
    void Turn(int d) {   // -2 first, -1 previous, 1 next, 2 last rows of a long table
        if (loading_ || !book_ || (d < 0 ? book_->part.first <= 0 : !book_->part.more)) return;
        Book::Part p = book_->part;
        const long long step = d < 0 ? 20000 : book_->sheet.rows;
        p.last = d == 2;
        p.first = d == -2 ? 0 : std::max(0ll, p.first + (d < 0 ? -step : step));
        p.more = false;
        states_[book_->current] = {sx_, 0, {0, act_.c}, {0, act_.c}, user_, {}};
        host.SetStatus(L"Loading…");
        Load(book_->current, false, std::move(p));
    }
    void Load(size_t which, bool first, Book::Part part = {}, bool extend = false) {
        const auto id = ++loadGen_;
        loading_ = !extend;
        requested_ = which;
        if (!extend) endPending_ = false;
        auto b = std::make_shared<Book>();
        // Returning to a remembered position must never clamp it to a short prefix.
        b->opening = !extend && (first || !states_.count(which));
        b->preferActive = first;
        b->part = std::move(part);
        auto err = std::make_shared<std::wstring>();
        auto ok = std::make_shared<bool>(false);
        Async([=, this, self = shared_from_this()] {
                const double t0 = NowMs();
                auto stopped = [this, self, id] { return self->Cancelled() || id != loadGen_.load(); };
                try { *ok = read_(file_.path, which, *b, *err, stopped); } catch (const std::exception&) { *ok = false; }
                if (stopped()) return;
                if (*ok) Log(L"sheet: %zu cells, %d x %d in %.0f ms", b->sheet.cells.size(), b->sheet.rows, b->sheet.cols, NowMs() - t0);
                else if (*err != doc::kLocked && !self->Cancelled() && doc::Locked(file_.path)) *err = doc::kLocked;
            },
            [=, this] {
                if (id != loadGen_.load()) return;
                loading_ = false;
                if (extend && (!*ok || b->current != book_->current || b->names != book_->names)) {
                    host.SetStatus(book_->status + L"  ·  First rows only. Reopen to retry.");
                    return;
                }
                if (!*ok) {
                    if (first) host.Fail(err->empty() ? L"not a workbook" : *err, *err == doc::kLocked ? PreviewIssue::Encrypted : PreviewIssue::None);
                    else { Status(); host.SetStatusNote(err->empty() ? L"Could not read this sheet" : *err); }
                    return;
                }
                // Read the live selection here, not when the worker started.
                State state;
                if (extend) state = {sx_, sy_, act_, anc_, user_, {}};
                else {
                    open_ = false;
                    if (auto it = states_.find(b->current); it != states_.end()) state = it->second;
                }
                gen_->fetch_add(1);
                const auto mode = extend ? mode_ : Mode::Cells;
                if (extend && widths_ != book_->sheet.colWidths) {
                    auto& cols = b->sheet.colWidths;
                    if (cols.size() < widths_.size()) cols.resize(widths_.size(), -1.f);
                    std::copy(widths_.begin(), widths_.end(), cols.begin());
                }
                SetBook(b);
                Status();
                Apply(state, mode);
                if (extend && endPending_) { endPending_ = false; GridNav(VK_END, endCtrl_, endShift_); }
                if (!extend) tabReveal_ = true;
                if (find_ && find_->IsOpen()) Search();
                if (TestDump() && Parts()) Out(L"doc part = %lld more %d total %lld", book_->part.first, int(book_->part.more), book_->part.total);
                Dump();
                if (first) SetReady(); else { host.InfoChanged(); host.Invalidate(); }
                if (b->partial && !Cancelled() && id == loadGen_.load()) Load(b->current, false, {}, true);
            });
    }
    void Status() {
        const Sheet& s = book_->sheet;
        std::wstring t = book_->status;
        if (book_->partial) t += L"  ·  Loading remaining rows…";
        else if (Parts()) {
            const auto& p = book_->part;
            t += L"  ·  " + RowsHere() + (p.total >= 0 ? L" of " + Group(uint64_t(p.total)) : p.more ? std::wstring(L" of many") : L"") + L" × " + Group(uint64_t(s.cols)) + (s.cols == 1 ? L" column" : L" columns");
        } else if (s.rows) t += L"  ·  " + Group(uint64_t(s.rows)) + (s.rows == 1 ? L" row × " : L" rows × ") + Group(uint64_t(s.cols)) + (s.cols == 1 ? L" column" : L" columns");
        else t += L"  ·  empty";
        if (!book_->cut.empty()) t += L"  ·  not shown: " + book_->cut;
        host.SetStatus(t);
    }
    std::wstring RowsHere() const { const long long b = book_->sheet.before; return L"rows " + Group(uint64_t(b + (book_->sheet.rows > 0))) + L"–" + Group(uint64_t(b + book_->sheet.rows)); }
    void Go(int i) {
        if (i < 0 || size_t(i) >= book_->names.size() || size_t(i) == (loading_ ? requested_ : book_->current)) return;
        if (loading_ && Parts()) return;
        states_[book_->current] = {sx_, sy_, act_, anc_, user_, book_->part};
        host.SetStatus(L"Loading…");
        const auto st = states_.find(size_t(i));
        Load(size_t(i), false, st == states_.end() ? Book::Part{} : st->second.part);
    }
    void Apply(const State& s, Mode mode = Mode::Cells) {
        sx_ = s.sx; sy_ = s.sy;
        act_ = {std::clamp(s.act.r, 0, R_ - 1), std::clamp(s.act.c, 0, C_ - 1)};
        anc_ = {std::clamp(s.anc.r, 0, R_ - 1), std::clamp(s.anc.c, 0, C_ - 1)};
        user_ = s.user;
        mode_ = mode;
        pendX_ = pendY_ = 0;
        Changed();
    }

    void OpenLink() {
        const std::wstring l = LinkOf(act_);
        if (WebLink(l)) { docs::LaunchUrl(host, l); return; }
        if (l.empty() || l[0] != L'#') { host.SetStatusNote(L"This link points to a file. Right-click to copy it."); return; }
        // A place in this workbook: 'Sheet 2'!B4
        size_t b = l.rfind(L'!');
        std::wstring name = b == std::wstring::npos ? book_->names[book_->current] : l.substr(1, b - 1);
        if (name.size() > 1 && name.front() == L'\'' && name.back() == L'\'') name = name.substr(1, name.size() - 2);
        std::string ref = WideToUtf8(l.substr(b == std::wstring::npos ? 1 : b + 1));
        State s;
        s.user = true;
        if (!ParseRef(std::string_view(ref).substr(0, ref.find(':')), s.act.r, s.act.c)) return;
        s.anc = s.act;
        for (size_t i = 0; i < book_->names.size(); ++i) {
            if (_wcsicmp(book_->names[i].c_str(), name.c_str())) continue;
            if (i == book_->current) { Apply(s); Reveal(act_); }
            else { states_[i] = s; Go(int(i)); revealAfter_ = true; }
            return;
        }
    }
    void CellBar(ID2D1DeviceContext* dc, const Theme& th) {
        ui::Painter p(dc, th, host.DWrite());
        const float h = BarH();
        Fill(dc, D2D1::RectF(0, 0, W_, h), th.bg);
        Fill(dc, D2D1::RectF(0, h - 1, W_, h), th.border);
        const float aw = std::min(kAddress, W_ * 0.3f);
        p.Text(Address(), D2D1::RectF(10, 0, aw, kBarH - 1), 13, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        Fill(dc, D2D1::RectF(aw + 4, 9, aw + 5, kBarH - 10), th.border);
        const Cell* c = book_->sheet.At(act_.r, act_.c);
        std::wstring t = !c ? L"" : c->formula ? PlainFormula(book_->Text(c->formula)) : book_->Value(*c);
        const std::wstring link = LinkOf(act_);
        float right = W_ - 8;
        link_.enabled = !link.empty() && user_;
        if (link_.enabled) {
            const std::wstring label = link[0] == L'#' ? L"Go to" : L"Open link";
            const float w = p.TextButtonWidth(label);
            link_.rect = D2D1::RectF(right - w, 4, right, kBarH - 5);
            p.TextButton(link_, label, ui::BtnKind::Secondary);
            right -= w + 8;
        }
        back_.enabled = on_.enabled = false;
        if (Parts()) {   // a long table: the part of it that is loaded, with the ones before and after
            std::wstring label = RowsHere();
            label[0] = L'R';
            const float w = 24 + label.size() * 7.2f;
            on_.rect = D2D1::RectF(right - 28, 4, right, kBarH - 5);
            back_.rect = D2D1::RectF(right - 56 - w, 4, right - 28 - w, kBarH - 5);
            back_.enabled = book_->part.first > 0 && !loading_;
            on_.enabled = book_->part.more && !loading_;
            p.IconButton(back_, ui::Icon::Left, 12);
            p.Text(label, D2D1::RectF(back_.rect.right, 0, on_.rect.left, kBarH - 1), 13, th.text, 1);
            p.IconButton(on_, ui::Icon::Right, 12);
            right -= w + 64;
        }
        const float x = aw + 14;
        // Everything in the cell, also when the grid had no room for it.
        ComPtr<IDWriteTextFormat> f;
        host.DWrite()->CreateTextFormat(th.uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13, L"", &f);
        bool fits = true;
        if (f && !t.empty()) {
            ComPtr<IDWriteTextLayout> tl;
            if (!open_) f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            const std::wstring shown = open_ ? t : OneLine(t.substr(0, 600));
            const float room = std::max(10.f, right - 32 - x);
            host.DWrite()->CreateTextLayout(shown.c_str(), UINT32(shown.size()), f.Get(), open_ ? room : 100000.f, 100000.f, &tl);
            DWRITE_TEXT_METRICS m{};
            if (tl) tl->GetMetrics(&m);
            fits = m.width <= room && t.find(L'\n') == std::wstring::npos && t.size() <= 600;
            if (tl) {
                const float view = h - 18;
                barY_ = open_ ? std::clamp(barY_, 0.f, std::max(0.f, m.height - view)) : 0;
                dc->PushAxisAlignedClip(D2D1::RectF(x, 4, x + room, h - 4), D2D1_ANTIALIAS_MODE_ALIASED);
                br_->SetColor(c && c->kind == Cell::Error ? th.critical : th.text);
                dc->DrawTextLayout(D2D1::Point2F(x, open_ ? 9 - barY_ : (kBarH - 1 - m.height) / 2), tl.Get(), br_.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                dc->PopAxisAlignedClip();
                if (open_ && m.height > view) {
                    const float len = std::max(20.f, view * view / m.height), at = 6 + barY_ / (m.height - view) * (h - 12 - len);
                    ui::DrawScrollThumb(dc, br_.Get(), th, D2D1::RectF(x + room - 2, at, x + room + 6, at + len), false);
                }
            }
        }
        more_.enabled = open_ || !fits;
        more_.rect = D2D1::RectF(right - 26, 5, right, kBarH - 5);
        if (more_.enabled) p.IconButton(more_, open_ ? ui::Icon::Up : ui::Icon::Down, 11);
    }

    // ---------------------------------------------------------------- find
    void OpenFind() {
        if (!find_) {
            find_ = std::make_unique<FindBar>(host);
            find_->onChange = [this] { Search(); };
            find_->onStep = [this](int d) { Step(d); };
            find_->onClosed = [this] { gen_->fetch_add(1); matches_.clear(); cur_ = -1; host.Invalidate(); };
        }
        const Cell* c = user_ ? book_->sheet.At(act_.r, act_.c) : nullptr;
        const std::wstring seed = c ? book_->Shown(*c) : L"";
        find_->Open(seed.size() <= 60 && seed.find(L'\n') == std::wstring::npos ? seed : L"");
        host.Invalidate();
    }
    void Search() {
        if (Parts()) host.SetStatusNote(L"Find looks through " + RowsHere());
        const uint64_t gen = gen_->fetch_add(1) + 1;
        std::wstring q = find_->Query();
        const bool mc = find_->MatchCase();
        if (q.empty()) { matches_.clear(); cur_ = -1; find_->SetResult(-1, 0, false, false); host.Invalidate(); return; }
        if (!mc) for (auto& ch : q) ch = docs::Fold(ch);
        find_->SetResult(cur_, int(matches_.size()), true, false);
        auto out = std::make_shared<std::vector<FindMatch>>();
        Async([b = book_, out, live = gen_, gen, q, mc] {
                const Sheet& s = b->sheet;
                for (int r = 0; r < s.rows && out->size() < docs::kMaxMatches; ++r) {
                    if (!(r & 255) && live->load() != gen) return;
                    for (auto c = s.RowBegin(r); c != s.RowEnd(r); ++c) {
                        if (c->kind == Cell::Empty) continue;
                        const std::wstring t = b->Shown(*c);
                        docs::FindAll(t.data(), t.size(), q, mc, [&](size_t) { out->push_back({r, c->col, 1}); return false; });
                    }
                }
            },
            [this, out, gen] {
                if (gen_->load() != gen || !find_ || !find_->IsOpen()) return;
                matches_ = std::move(*out);
                cur_ = -1;
                if (!matches_.empty()) {
                    auto it = std::lower_bound(matches_.begin(), matches_.end(), FindMatch{act_.r, uint32_t(act_.c), 0});
                    cur_ = it == matches_.end() ? 0 : int(it - matches_.begin());
                    Show();
                }
                // Only this one was searched: the others may have it.
                const wchar_t* none = book_->names.size() < 2 ? L"No results" : wcscmp(book_->chooser, L"Table") == 0 ? L"Not in this table" : L"Not on this sheet";
                find_->SetResult(cur_, int(matches_.size()), false, matches_.size() >= docs::kMaxMatches, none);
                host.Invalidate();
            });
    }
    void Step(int d) {
        if (matches_.empty()) return;
        const int n = int(matches_.size());
        cur_ = ((cur_ + d) % n + n) % n;
        Show();
        find_->SetResult(cur_, n, false, matches_.size() >= docs::kMaxMatches);
    }
    void Show() {   // the found cell becomes the selected one, so the bar shows all of it
        const auto& m = matches_[size_t(cur_)];
        act_ = anc_ = {m.item, int(m.pos)};
        mode_ = Mode::Cells;
        Reveal(act_);
        Changed();
    }

    // PLUTO_TEST_DUMP_INFO=1 (tests): the words themselves, a picture says too little about them.
    void Dump() {
        if (revealAfter_) { revealAfter_ = false; Reveal(act_); }
        if (!TestDump()) return;
        const Sheet& s = book_->sheet;
        auto flat = [](std::wstring t) { for (auto& c : t) if (c < L' ') c = c == L'\n' ? L'\x21B5' : L' '; return t.substr(0, 700); };
        Out(L"doc status = %s", book_->status.c_str());
        if (book_->partial) Out(L"sheet opening rows = %d", s.rows);
        if (!book_->cut.empty()) Out(L"doc cut = %s", book_->cut.c_str());
        for (size_t i = 0; i < book_->names.size(); ++i) Out(L"doc sheet = %s%s", book_->names[i].c_str(), i == book_->current ? L" *" : L"");
        Out(L"sheet size = %d x %d, frozen %d x %d, merged %zu, grid %d", s.rows, s.cols, s.freezeRows, s.freezeCols, s.merges.size(), int(s.grid));
        std::wstring h;
        for (auto& c : s.heads) h += c + L" | ";
        if (!h.empty()) Out(L"doc heads = %s", h.c_str());
        for (int r = 0; r < s.rows; r = r == 259 && s.rows > 261 ? s.rows - 1 : r + 1) {   // and the very last one
            std::wstring l;
            for (int c = 0; c <= LastIn(r); ++c) { auto x = s.At(r, c); l += (x ? book_->Shown(*x) : L"") + L" | "; }
            Out(L"doc row = %s", flat(l).c_str());
        }
        for (int r = 0; r < s.rows && r < 60; ++r) for (auto c = s.RowBegin(r); c != s.RowEnd(r) && c->col < 40; ++c) {
            const Style& y = StyleOf(*c);
            if (y.fill == kNone && y.color == kNone && !y.bold && !y.wrap && !c->formula) continue;
            Out(L"sheet look = %s%d fill %06X color %06X%s%s%s align %d,%d %s", ColName(c->col).c_str(), r + 1, y.fill & 0xFFFFFF, y.color & 0xFFFFFF, y.bold ? L" bold" : L"", y.italic ? L" italic" : L"",
                y.wrap ? L" wrap" : L"", y.align, y.valign, c->formula ? book_->Text(c->formula).c_str() : L"");
        }
        fil::DumpInfoForTest(*this);
    }

    Reader read_;
    FileInfo file_;
    std::atomic<uint64_t> loadGen_{0};
    size_t requested_ = 0;
    bool endPending_ = false, endCtrl_ = false, endShift_ = false;
    bool loading_ = false, revealAfter_ = false;
    std::map<size_t, State> states_;

    float barY_ = 0;
    ui::Button more_, link_, back_, on_;
    bool open_ = false, moreWas_ = false;

    std::unique_ptr<FindBar> find_;
    std::shared_ptr<std::atomic<uint64_t>> gen_ = std::make_shared<std::atomic<uint64_t>>(0);

};

} // namespace

std::shared_ptr<Previewer> CreateView(IHost& h, Reader read) { return std::make_shared<SheetView>(h, read); }

} // namespace glimpse::fil::sheet
