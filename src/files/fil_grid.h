// Pluto "files" module - the grid of a worksheet, shared by the preview (fil_sheet.cpp) and the workbook editor (edit/edit_sheet.cpp):
// geometry, selection, scrolling, drawing. What is around it (the bar on top, finding, loading) belongs to its owner.
#pragma once
#include "fil_flow.h"
#include "fil_sheet.h"
#include "docs/doc_common.h"
#include "ui/ui.h"
#include <cmath>
#include <map>

namespace glimpse::fil::sheet {

using docs::FindMatch;

inline constexpr float kBarH = 36, kHeadH = 22, kTabsH = 34, kPad = 3, kAddress = 92;
inline std::wstring OneLine(std::wstring s) { std::erase(s, L'\r'); for (auto& c : s) if (c == L'\n' || c == L'\t') c = L' '; return s; }

class Grid {
public:
    virtual ~Grid() = default;

protected:
    struct Cur { int r = 0, c = 0; };
    struct Laid { ComPtr<IDWriteTextLayout> tl; float w = 0, h = 0; uint32_t color = kNone; bool number = false; };
    enum class Mode { Cells, Rows, Cols };
    enum class Drag { None, Select, VBar, HBar, Size };

    // ---------------------------------------------------------------- the window around it
    virtual IDWriteFactory* GridDWrite() const = 0;
    virtual const Theme& GridTheme() const = 0;
    virtual void GridInvalidate() = 0;
    virtual void GridTimer(bool on) = 0;           // on: call GridTick about every 15 ms
    virtual D2D1_SIZE_F GridSize() const = 0;      // DIPs
    virtual void GridGo(int sheet) = 0;            // a tab was clicked
    virtual Cur Main() const { return act_; }   // of the selected cells the one that is meant: its content is shown
    virtual void OnSelection() {}
    virtual void OnColumnSize(int col, float was) { (void)col; (void)was; }
    virtual void DrawOver(ID2D1DeviceContext*, const Theme&) {}   // over the cells, under headings and bars

    // ---------------------------------------------------------------- drawing
    void DrawGrid(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
        const Theme& th = GridTheme();
        W_ = rc.right - rc.left;
        H_ = rc.bottom - rc.top;
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        Measure();
        Clamp();
        if (text_.size() > 6000) text_.clear();
        const float gx = numW_, gy = Top(), gr = W_, gb = Bottom();
        const float fx = std::min(gx + fw_, gr), fy = std::min(gy + fh_, gb);
        dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        Pane(dc, th, D2D1::RectF(fx, fy, gr, gb), gx - float(sx_), gy - float(sy_));
        if (fw_ > 0) Pane(dc, th, D2D1::RectF(gx, fy, fx, gb), gx, gy - float(sy_));
        if (fh_ > 0) Pane(dc, th, D2D1::RectF(fx, gy, gr, fy), gx - float(sx_), gy);
        if (fw_ > 0 && fh_ > 0) Pane(dc, th, D2D1::RectF(gx, gy, fx, fy), gx, gy);
        const D2D1_COLOR_F strong = ui::Mix(th.border, th.textDim, 0.45f);
        if (fw_ > 0) Fill(dc, D2D1::RectF(fx - 1, gy, fx, gb), strong);
        if (fh_ > 0) Fill(dc, D2D1::RectF(gx, fy - 1, gr, fy), strong);
        DrawOver(dc, th);
        Headers(dc, th);
        Note(dc, th);
        Bars(dc, th);
        TabStrip(dc, th);
    }

    // ---------------------------------------------------------------- input
    bool GridNav(UINT vk, bool ctrl, bool shift) {
        const float page = std::max(40.f, Bottom() - Top() - fh_ - 30);
        if (!user_) {
            if (vk == VK_PRIOR || vk == VK_NEXT) { Push(0, vk == VK_NEXT ? page : -page); return true; }
            if (vk == VK_HOME) { sx_ = sy_ = 0; GridInvalidate(); return true; }
            if (vk == VK_END) { sy_ = 1e12; Clamp(); GridInvalidate(); return true; }
            if (ctrl && (vk == VK_UP || vk == VK_DOWN)) { Push(0, vk == VK_DOWN ? 60.f : -60.f); return true; }
            if (ctrl && (vk == VK_LEFT || vk == VK_RIGHT)) { Push(vk == VK_RIGHT ? 90.f : -90.f, 0); return true; }
            return false;
        }
        const Sheet& s = book_->sheet;
        Cur to = act_;
        const Range m = Merged(act_.r, act_.c);
        switch (vk) {
        case VK_LEFT: to.c = ctrl ? Edge(to, 0, -1).c : m.c0 - 1; break;
        case VK_RIGHT: to.c = ctrl ? Edge(to, 0, 1).c : m.c1 + 1; break;
        case VK_UP: to.r = ctrl ? Edge(to, -1, 0).r : m.r0 - 1; break;
        case VK_DOWN: to.r = ctrl ? Edge(to, 1, 0).r : m.r1 + 1; break;
        case VK_PRIOR: case VK_NEXT: to.r = RowAt(std::max(0.0, Y(to.r) + (vk == VK_NEXT ? page : -page) + 1)); break;
        case VK_HOME: to.c = 0; if (ctrl) to.r = 0; break;
        case VK_END: if (ctrl) to = {std::max(0, s.rows - 1), std::max(0, s.cols - 1)}; else to.c = std::max(0, LastIn(to.r)); break;
        default: return false;
        }
        // Hidden rows and columns are stepped over.
        while (to.r > 0 && to.r < R_ - 1 && RowH(to.r) <= 0) to.r += vk == VK_UP || vk == VK_PRIOR ? -1 : 1;
        while (to.c > 0 && to.c < C_ - 1 && ColW(to.c) <= 0) to.c += vk == VK_LEFT ? -1 : 1;
        to.r = std::clamp(to.r, 0, R_ - 1);
        to.c = std::clamp(to.c, 0, C_ - 1);
        mode_ = Mode::Cells;
        act_ = to;
        if (!shift) anc_ = to;
        Reveal(to);
        Changed();
        return true;
    }

    bool GridMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE) {
            const int tab = msg == WM_MOUSELEAVE ? -1 : TabAt(pt), hot = msg == WM_MOUSELEAVE ? 0 : BarAt(pt);
            if (tab != hoverTab_ || hot != hotBar_) { hoverTab_ = tab; hotBar_ = hot; }
            if (hotWas_ || tab >= 0 || hot || drag_ != Drag::None) GridInvalidate();
            hotWas_ = tab >= 0 || hot;
        }
        switch (msg) {
        case WM_MOUSEWHEEL: {
            const float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
            const UINT k = GET_KEYSTATE_WPARAM(wp);
            if (k & MK_CONTROL) { wheel_ += d; while (std::fabs(wheel_) >= 1) { Zoom(zoom_ + (wheel_ > 0 ? 1 : -1)); wheel_ += wheel_ > 0 ? -1 : 1; } return true; }
            if (pt.y >= Bottom()) { tabX_ -= d * 90; GridInvalidate(); return true; }
            if (k & MK_SHIFT) Push(-d * 120, 0); else Push(0, -d * 63);
            return true;
        }
        case WM_MOUSEHWHEEL: Push(GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 120, 0); return true;
        case WM_LBUTTONDOWN: {
            last_ = pt;
            moved_ = false;
            if (const int t = TabAt(pt); t >= 0) { GridGo(t); return true; }
            if (const int b = BarAt(pt)) {
                const auto& th = b == 1 ? vthumb_ : hthumb_;
                const float at = b == 1 ? pt.y : pt.x, a = b == 1 ? th.top : th.left, z = b == 1 ? th.bottom : th.right;
                if (at >= a && at <= z) { drag_ = b == 1 ? Drag::VBar : Drag::HBar; grab_ = at - a; }
                else if (b == 1) Push(0, (at < a ? -1 : 1) * (Bottom() - Top()) * 0.85f);
                else Push((at < a ? -1 : 1) * (W_ - numW_) * 0.8f, 0);
                GridInvalidate();
                return true;
            }
            if (pt.y < BarH() || pt.y >= Bottom()) return true;
            const bool shift = GetKeyState(VK_SHIFT) < 0 && user_;
            if (pt.y < Top()) {   // the letters
                if (pt.x < numW_) { SelectAll(); return true; }
                if (const int e = EdgeAt(pt.x); e >= 0) { drag_ = Drag::Size; sizeCol_ = e; sizeWas_ = ColW(e); grab_ = pt.x - ColW(e) * Z(); return true; }
                Pick({0, ColAt(X0(pt.x) + pt.x - numW_)}, shift, Mode::Cols);
                return true;
            }
            if (pt.x < numW_) { Pick({RowAt(Y0(pt.y) + pt.y - Top()), 0}, shift, Mode::Rows); return true; }
            Pick(CellAt(pt), shift, Mode::Cells);
            return true;
        }
        case WM_LBUTTONDBLCLK:
            if (pt.y >= BarH() && pt.y < Top() && pt.x >= numW_) { if (const int e = EdgeAt(pt.x); e >= 0) FitCol(e); }
            return true;   // no full screen from the middle of a table
        case WM_RBUTTONDOWN: {
            if (pt.x < numW_ || pt.y < Top() || pt.y >= Bottom()) return false;
            const Cur c = CellAt(pt);
            const Range r = Sel();
            if (!user_ || c.r < r.r0 || c.r > r.r1 || c.c < r.c0 || c.c > r.c1) { Pick(c, false, Mode::Cells); drag_ = Drag::None; }
            return false;   // the host shows the menu
        }
        case WM_MOUSEMOVE:
            last_ = pt;
            if (drag_ == Drag::None) return false;
            if (!(wp & MK_LBUTTON)) { drag_ = Drag::None; return false; }
            moved_ = true;
            if (drag_ == Drag::Size) {
                if (widths_.size() <= size_t(sizeCol_)) widths_.resize(size_t(sizeCol_) + 1, -1.f);
                widths_[size_t(sizeCol_)] = std::max(4.f, (pt.x - grab_) / Z());
                Prefix();
                text_.clear();
            } else if (drag_ == Drag::VBar) {
                const float track = Bottom() - Top() - fh_ - 8 - (vthumb_.bottom - vthumb_.top);
                if (track > 0) sy_ = std::clamp((pt.y - grab_ - Top() - fh_ - 4) / track, 0.f, 1.f) * MaxY();
                pendY_ = 0;
            } else if (drag_ == Drag::HBar) {
                const float track = W_ - numW_ - fw_ - 20 - (hthumb_.right - hthumb_.left);
                if (track > 0) sx_ = std::clamp((pt.x - grab_ - numW_ - fw_ - 4) / track, 0.f, 1.f) * MaxX();
                pendX_ = 0;
            } else {
                DragTo(pt);
                if (pt.y < Top() + fh_ || pt.y > Bottom() || pt.x < numW_ + fw_ || pt.x > W_) Tick();
            }
            GridInvalidate();
            return true;
        case WM_LBUTTONUP:
            if (drag_ == Drag::None) return false;
            if (drag_ == Drag::Size && moved_) OnColumnSize(sizeCol_, sizeWas_);
            drag_ = Drag::None;
            GridInvalidate();
            return true;
        }
        return false;
    }

    HCURSOR GridCursor(D2D1_POINT_2F pt) {
        if (drag_ == Drag::Size || (pt.y >= BarH() && pt.y < Top() && pt.x >= numW_ && EdgeAt(pt.x) >= 0)) return LoadCursorW(nullptr, IDC_SIZEWE);
        return nullptr;
    }

    void GridTick() {
        bool on = false;
        auto ease = [&](float& p, double& v) {
            if (std::fabs(p) < 0.5f) { p = 0; return; }
            float step = p * 0.32f;
            if (std::fabs(step) < 1) step = std::copysign(std::min(1.f, std::fabs(p)), p);
            const double was = v;
            v += step;
            p -= step;
            Clamp();
            if (was == v) p = 0; else on = true;
        };
        ease(pendX_, sx_);
        ease(pendY_, sy_);
        if (drag_ == Drag::Select) {
            const float dy = last_.y < Top() + fh_ && mode_ != Mode::Cols ? last_.y - Top() - fh_ : last_.y > Bottom() ? last_.y - Bottom() : 0;
            const float dx = last_.x < numW_ + fw_ && mode_ != Mode::Rows ? last_.x - numW_ - fw_ : last_.x > W_ ? last_.x - W_ : 0;
            if (dx || dy) { sx_ += std::clamp(dx, -60.f, 60.f) * 0.5f; sy_ += std::clamp(dy, -60.f, 60.f) * 0.5f; Clamp(); DragTo(last_); on = true; }
        }
        if (!on) { GridTimer(false); ticking_ = false; }
        GridInvalidate();
    }

    // ---------------------------------------------------------------- geometry. Sheet coordinates are DIPs at 100 %.
    float Z() const { return float(std::pow(1.1, zoom_)); }
    virtual float BarH() const { return kBarH; }
    float Top() const { return BarH() + std::round(kHeadH * std::max(0.8f, Z())); }
    float Bottom() const { return H_ - kTabsH; }
    float ColW(int c) const { return size_t(c) < widths_.size() && widths_[size_t(c)] >= 0 ? widths_[size_t(c)] : book_->sheet.colW; }
    float RowH(int r) const {
        const auto& h = book_->sheet.rowHeights;
        if (h.empty()) return book_->sheet.rowH;
        const auto it = h.find(r);
        return it == h.end() ? book_->sheet.rowH : it->second;
    }
    double X(int c) const { return colX_[size_t(std::clamp(c, 0, C_))] * Z(); }
    double Y(int r) const { return rowY_[size_t(std::clamp(r, 0, R_))] * Z(); }
    int ColAt(double x) const { return std::clamp(int(std::upper_bound(colX_.begin(), colX_.end(), x / Z()) - colX_.begin()) - 1, 0, C_ - 1); }
    int RowAt(double y) const { return std::clamp(int(std::upper_bound(rowY_.begin(), rowY_.end(), y / Z()) - rowY_.begin()) - 1, 0, R_ - 1); }
    double X0(float x) const { return x < numW_ + fw_ ? 0 : sx_; }   // what is scrolled away under this point
    double Y0(float y) const { return y < Top() + fh_ ? 0 : sy_; }
    double MaxX() const { return std::max(0.0, X(C_) - (W_ - numW_) + 14); }
    double MaxY() const { return std::max(0.0, Y(R_) - (Bottom() - Top()) + 14); }
    void Clamp() { if (!book_) return; sx_ = std::clamp(sx_, 0.0, MaxX()); sy_ = std::clamp(sy_, 0.0, MaxY()); }

    void Prefix() {
        const Sheet& s = book_->sheet;
        const bool table = !s.heads.empty();
        // A sheet goes on a little after its last cell, and fills the window like in Excel.
        C_ = table ? std::max(1, s.cols) : std::clamp(s.cols + moreCols_, 26, kSheetCols);
        R_ = table ? std::max(1, s.rows) : std::clamp(s.rows + moreRows_, 50, kSheetRows);
        colX_.assign(1, 0);
        for (int c = 0; c < C_; ++c) colX_.push_back(colX_.back() + ColW(c));
        rowY_.assign(1, 0);
        rowY_.reserve(size_t(R_) + 1);
        for (int r = 0; r < R_; ++r) rowY_.push_back(rowY_.back() + RowH(r));
        while (!table && C_ < 400 && colX_.back() * Z() < 2600) { colX_.push_back(colX_.back() + ColW(C_)); ++C_; }
        while (!table && R_ < 2000 && rowY_.back() * Z() < 1800) { rowY_.push_back(rowY_.back() + RowH(R_)); ++R_; }
    }
    void Measure() {
        const D2D1_SIZE_F size = GridSize();
        W_ = size.width;
        H_ = size.height;
        int digits = 1;
        for (long long v = std::max(R_, 1) + book_->sheet.before; v >= 10; v /= 10) ++digits;
        numW_ = std::ceil((std::max(digits, 3) * 7.2f + 14) * std::max(0.8f, Z()));
        const Sheet& sh = book_->sheet;
        const float w = float(X(std::min(sh.freezeCols, C_))), h = float(Y(std::min(sh.freezeRows, R_)));
        fw_ = w < (W_ - numW_) * 0.7f ? w : 0;    // a frozen part that fills the window would leave nothing to scroll
        fh_ = h < (Bottom() - Top()) * 0.7f ? h : 0;
        Clamp();
    }
    Cur CellAt(D2D1_POINT_2F pt) const {
        const float x = std::clamp(pt.x, numW_, std::max(numW_, W_ - 1)), y = std::clamp(pt.y, Top(), std::max(Top(), Bottom() - 1));
        Cur c{RowAt(Y0(y) + y - Top()), ColAt(X0(x) + x - numW_)};
        const Range m = Merged(c.r, c.c);
        return {m.r0, m.c0};
    }
    int EdgeAt(float x) const {   // the column whose right edge is under the mouse
        if (x < numW_) return -1;
        const double at = X0(x) + x - numW_;
        const int c = ColAt(at);
        if (X(c + 1) - at < 4) return c;
        return c > 0 && at - X(c) < 4 ? c - 1 : -1;
    }
    Range Merged(int r, int c) const {
        for (auto& m : book_->sheet.merges) if (r >= m.r0 && r <= m.r1 && c >= m.c0 && c <= m.c1) return m;
        return {r, c, r, c};
    }
    Range Sel() const {
        Range s{std::min(act_.r, anc_.r), std::min(act_.c, anc_.c), std::max(act_.r, anc_.r), std::max(act_.c, anc_.c)};
        if (mode_ == Mode::Rows) { s.c0 = 0; s.c1 = C_ - 1; return s; }
        if (mode_ == Mode::Cols) { s.r0 = 0; s.r1 = R_ - 1; return s; }
        for (bool more = true; more;) {   // merged cells are in or out as a whole
            more = false;
            for (auto& m : book_->sheet.merges) {
                if (m.r1 < s.r0 || m.r0 > s.r1 || m.c1 < s.c0 || m.c0 > s.c1) continue;
                if (m.r0 < s.r0 || m.r1 > s.r1 || m.c0 < s.c0 || m.c1 > s.c1) { s = {std::min(s.r0, m.r0), std::min(s.c0, m.c0), std::max(s.r1, m.r1), std::max(s.c1, m.c1)}; more = true; }
            }
        }
        return s;
    }
    int LastIn(int r) const { auto a = book_->sheet.RowBegin(r), z = book_->sheet.RowEnd(r); while (z != a) if ((--z)->kind != Cell::Empty) return z->col; return -1; }
    bool Filled(int r, int c) const { auto x = book_->sheet.At(r, c); return x && x->kind != Cell::Empty; }
    Cur Edge(Cur c, int dr, int dc) const {   // Ctrl + arrow: the end of the filled block, or the next one
        const Sheet& s = book_->sheet;
        const int lr = std::max(0, s.rows - 1), lc = std::max(0, s.cols - 1);
        auto in = [&](Cur x) { return x.r >= 0 && x.c >= 0 && x.r <= lr && x.c <= lc; };
        Cur n{c.r + dr, c.c + dc};
        if (!in(n)) return {std::clamp(c.r, 0, R_ - 1), std::clamp(c.c, 0, C_ - 1)};
        if (Filled(c.r, c.c) && Filled(n.r, n.c)) { while (in({n.r + dr, n.c + dc}) && Filled(n.r + dr, n.c + dc)) { n.r += dr; n.c += dc; } return n; }
        while (in(n) && !Filled(n.r, n.c)) { n.r += dr; n.c += dc; }
        return {std::clamp(n.r, 0, lr), std::clamp(n.c, 0, lc)};
    }

    void Push(float dx, float dy) { pendX_ += dx; pendY_ += dy; Tick(); }
    void Tick() { if (!ticking_) { GridTimer(true); ticking_ = true; } }
    void Zoom(int z) {
        z = std::clamp(z, -6, 12);
        if (z == zoom_) return;
        const double k = std::pow(1.1, z - zoom_);
        zoom_ = z;
        sx_ *= k; sy_ *= k;
        text_.clear();
        formats_.clear();
        Prefix();
        Measure();
        GridInvalidate();
    }
    void Reveal(Cur c) {
        Measure();
        const Range m = Merged(c.r, c.c);
        const double x0 = X(m.c0), x1 = X(m.c1 + 1), y0 = Y(m.r0), y1 = Y(m.r1 + 1), vw = W_ - numW_ - 14, vh = Bottom() - Top() - 14;
        if (x0 >= fw_ || fw_ == 0) { if (x1 - sx_ > vw) sx_ = x1 - vw; if (x0 - sx_ < fw_) sx_ = x0 - fw_; }
        if (y0 >= fh_ || fh_ == 0) { if (y1 - sy_ > vh) sy_ = y1 - vh; if (y0 - sy_ < fh_) sy_ = y0 - fh_; }
        pendX_ = pendY_ = 0;
        Clamp();
    }
    void Pick(Cur c, bool extend, Mode m) {
        act_ = c;
        if (!extend || mode_ != m) anc_ = c;
        mode_ = m;
        user_ = true;
        drag_ = Drag::Select;
        Changed();
    }
    void DragTo(D2D1_POINT_2F pt) {
        const Cur was = act_;
        if (mode_ == Mode::Cols) act_.c = ColAt(X0(pt.x) + std::clamp(pt.x, numW_, W_) - numW_);
        else if (mode_ == Mode::Rows) act_.r = RowAt(Y0(pt.y) + std::clamp(pt.y, Top(), Bottom()) - Top());
        else act_ = CellAt(pt);
        if (was.r != act_.r || was.c != act_.c) Changed();
    }
    void SelectAll() {
        anc_ = {0, 0};
        act_ = {std::max(0, book_->sheet.rows - 1), std::max(0, book_->sheet.cols - 1)};
        mode_ = Mode::Cells;
        user_ = true;
        Changed();
    }

    // The selection moved: the numbers at the bottom, and what the bar at the top shows.
    void Changed() {
        const Sheet& s = book_->sheet;
        const Range r = Sel();
        count_ = numbers_ = 0;
        sum_ = 0;
        for (int i = r.r0; i <= std::min(r.r1, s.rows - 1); ++i)
            for (auto c = std::lower_bound(s.RowBegin(i), s.RowEnd(i), r.c0, [](const Cell& x, int v) { return x.col < v; }); c != s.RowEnd(i) && c->col <= r.c1; ++c) {
                if (c->kind == Cell::Empty) continue;
                ++count_;
                if (c->kind == Cell::Number) { ++numbers_; sum_ += c->num; }
            }
        OnSelection();
        GridInvalidate();
    }
    std::wstring Address() const {
        const Range r = Sel(), m = Merged(Main().r, Main().c);
        const auto& heads = book_->sheet.heads;
        auto name = [&](int c) { return heads.empty() ? ColName(c) : size_t(c) < heads.size() ? heads[size_t(c)] : L""; };
        if (mode_ == Mode::Cols) return r.c0 == r.c1 ? name(r.c0) : name(r.c0) + L":" + name(r.c1);
        if (mode_ == Mode::Rows) { const long long b = book_->sheet.before + 1; return r.r0 == r.r1 ? std::to_wstring(b + r.r0) : std::to_wstring(b + r.r0) + L":" + std::to_wstring(b + r.r1); }
        if (!heads.empty()) return r.r0 == r.r1 && r.c0 == r.c1 ? name(r.c0) : Format(L"%d × %d", r.r1 - r.r0 + 1, r.c1 - r.c0 + 1);
        const bool one = r.r0 == m.r0 && r.r1 == m.r1 && r.c0 == m.c0 && r.c1 == m.c1;
        const std::wstring a = name(r.c0) + std::to_wstring(r.r0 + 1);
        return one ? a : a + L":" + name(r.c1) + std::to_wstring(r.r1 + 1);
    }
    std::wstring LinkOf(Cur c) const { auto it = book_->sheet.links.find(Key(c.r, c.c)); return it == book_->sheet.links.end() ? std::wstring() : it->second; }
    std::wstring NoteOf(Cur c) const { auto it = book_->sheet.notes.find(Key(c.r, c.c)); return it == book_->sheet.notes.end() ? std::wstring() : it->second; }
    std::wstring SelectionText() const {   // tabs and lines, as Excel puts it on the clipboard
        const Sheet& s = book_->sheet;
        Range r = Sel();
        r.r1 = std::min(r.r1, std::max(r.r0, s.rows - 1));   // whole columns: only as far as there is something
        r.c1 = std::min(r.c1, std::max(r.c0, s.cols - 1));
        std::wstring o;
        for (int i = r.r0; i <= r.r1; ++i) {
            if (RowH(i) <= 0) continue;   // what is hidden isn't copied unseen
            if (!o.empty()) o += L"\r\n";
            bool first = true;
            for (int c = r.c0; c <= r.c1; ++c) {
                if (ColW(c) <= 0) continue;
                if (!first) o += L'\t';
                first = false;
                const Cell* x = s.At(i, c);
                if (!x) continue;
                std::wstring t = book_->Shown(*x);
                if (r.r0 == r.r1 && r.c0 == r.c1) { o += t; continue; }
                if (t.find_first_of(L"\t\n\r") != std::wstring::npos) {   // as Excel puts it on the clipboard
                    for (size_t p = 0; (p = t.find(L'"', p)) != std::wstring::npos; p += 2) t.insert(p, 1, L'"');
                    t = L"\"" + t + L"\"";
                }
                o += t;
            }
            if (o.size() > 60u << 20) break;
        }
        return o;
    }


    // ---------------------------------------------------------------- text
    std::wstring Font(const std::wstring& want) {
        auto [it, fresh] = fonts_.try_emplace(want, L"");
        if (!fresh) return it->second;
        ComPtr<IDWriteFontCollection> all;
        GridDWrite()->GetSystemFontCollection(&all);
        for (const std::wstring& f : {want, std::wstring(L"Aptos"), std::wstring(L"Calibri"), std::wstring(L"Segoe UI")}) {
            UINT32 i = 0;
            BOOL has = FALSE;
            if (!f.empty() && all && SUCCEEDED(all->FindFamilyName(f.c_str(), &i, &has)) && has) return it->second = f;
        }
        return it->second = GridTheme().uiFont;
    }
    const Style& StyleOf(const Cell& c) const { return book_->styles[c.style < book_->styles.size() ? c.style : 0]; }
    IDWriteTextFormat* FormatOf(uint32_t style) {
        auto& f = formats_[style];
        if (f) return f.Get();
        const Style& s = book_->styles[style < book_->styles.size() ? style : 0];
        GridDWrite()->CreateTextFormat(Font(s.font).c_str(), nullptr, s.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, s.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, std::max(1.f, s.size * 96 / 72 * Z()), L"", &f);
        if (f) f->SetWordWrapping(s.wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        return f.Get();
    }
    const Laid* Text(int r, const Cell& c, float width) {
        auto [it, fresh] = text_.try_emplace(Key(r, c.col));
        Laid& l = it->second;
        if (!fresh) return l.tl ? &l : nullptr;
        const Style& s = StyleOf(c);
        std::wstring t = book_->Shown(c, &l.color);
        if (t.size() > 8192) t.resize(8192);
        if (!s.wrap) t = OneLine(std::move(t));
        l.number = c.kind == Cell::Number;
        IDWriteTextFormat* f = t.empty() ? nullptr : FormatOf(c.style);
        if (!f) return nullptr;
        GridDWrite()->CreateTextLayout(t.c_str(), UINT32(t.size()), f, s.wrap ? std::max(1.f, width - 2 * kPad * Z()) : 100000.f, 100000.f, &l.tl);
        if (!l.tl) return nullptr;
        if (s.wrap && s.align > 1) l.tl->SetTextAlignment(s.align == 2 ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_TRAILING);
        const DWRITE_TEXT_RANGE all{0, UINT32(t.size())};
        if (s.underline) l.tl->SetUnderline(TRUE, all);
        if (s.strike) l.tl->SetStrikethrough(TRUE, all);
        DWRITE_TEXT_METRICS m{};
        l.tl->GetMetrics(&m);
        l.w = s.wrap ? std::max(1.f, width - 2 * kPad * Z()) : m.widthIncludingTrailingWhitespace;
        l.h = m.height;
        return &l;
    }

    // ---------------------------------------------------------------- colours: the file's on Pluto's page, light or dark
    uint32_t FillOf(const Style& s) const { return page::FillOn(GridTheme(), s.fill); }
    D2D1_COLOR_F Ink(uint32_t color, uint32_t fill) const { return page::InkOn(GridTheme(), color, fill); }
    D2D1_COLOR_F Line(uint32_t c) const { return page::LineOn(GridTheme(), c); }
    void Fill(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, D2D1_COLOR_F c) { br_->SetColor(c); dc->FillRectangle(r, br_.Get()); }

    // The rows on screen for Previewer::SayContent, their filled cells joined; the frozen part first.
    void SayGrid(std::vector<std::wstring>& lines) const {
        if (!book_ || W_ <= 0) return;
        const Sheet& s = book_->sheet;
        const float w = W_ - numW_ - 0.01f, h = Bottom() - Top() - 0.01f;
        if (w <= fw_ || h <= fh_) return;
        const int fc = fw_ > 0 ? ColAt(fw_ - 0.01) : -1, c0 = ColAt(fw_ + sx_), c1 = ColAt(w + sx_);
        std::wstring t;
        const auto add = [&](int c, const std::wstring& one) {
            if ((c > fc && c < c0) || c > c1 || ColW(c) <= 0 || one.empty()) return;
            t += (t.empty() ? L"" : L", ") + one.substr(0, 500);
        };
        const auto row = [&](int r) {
            if (RowH(r) <= 0) return;
            t.clear();
            for (const Cell* c = s.RowBegin(r); c != s.RowEnd(r) && c->col <= c1 && t.size() < 2000; ++c) if (c->col <= fc || c->col >= c0) add(c->col, book_->Shown(*c));
            if (!t.empty()) docs::Say(lines, t);
        };
        for (size_t c = 0; c < s.heads.size() && t.size() < 2000; ++c) add(int(c), s.heads[c]);   // a database's column names
        if (!t.empty()) docs::Say(lines, t);
        const int fr = fh_ > 0 ? RowAt(fh_ - 0.01) : -1;
        for (int r = 0; r <= fr; ++r) row(r);
        for (int r = std::max(fr + 1, RowAt(fh_ + sy_)); r <= RowAt(h + sy_); ++r) row(r);
    }

    // ---------------------------------------------------------------- one quarter of the grid. ox, oy: where cell A1 would be.
    void Pane(ID2D1DeviceContext* dc, const Theme& th, const D2D1_RECT_F& p, float ox, float oy) {
        if (p.right <= p.left || p.bottom <= p.top) return;
        const Sheet& s = book_->sheet;
        const int c0 = ColAt(p.left - ox), c1 = ColAt(p.right - ox - 0.01), r0 = RowAt(p.top - oy), r1 = RowAt(p.bottom - oy - 0.01);
        auto xOf = [&](int c) { return std::round(float(ox + X(c))); };
        auto yOf = [&](int r) { return std::round(float(oy + Y(r))); };
        dc->PushAxisAlignedClip(p, D2D1_ANTIALIAS_MODE_ALIASED);
        const float right = xOf(c1 + 1), bottom = yOf(r1 + 1);
        if (s.grid) {
            br_->SetColor(th.border);
            for (int c = c0; c <= c1; ++c) { const float x = xOf(c + 1); dc->FillRectangle(D2D1::RectF(x - 1, p.top, x, std::min(bottom, p.bottom)), br_.Get()); }
            for (int r = r0; r <= r1; ++r) { const float y = yOf(r + 1); dc->FillRectangle(D2D1::RectF(p.left, y - 1, std::min(right, p.right), y), br_.Get()); }
        }
        auto first = [&](int r, int c) { return std::lower_bound(s.RowBegin(r), s.RowEnd(r), c, [](const Cell& x, int v) { return x.col < v; }); };
        std::vector<const Range*> merges;
        for (auto& m : s.merges) if (m.r1 >= r0 && m.r0 <= r1 && m.c1 >= c0 && m.c0 <= c1) merges.push_back(&m);
        auto covered = [&](int r, int c) { for (auto m : merges) if (r >= m->r0 && r <= m->r1 && c >= m->c0 && c <= m->c1) return true; return false; };

        for (int r = r0; r <= std::min(r1, s.rows - 1); ++r) {
            const float y = yOf(r), y1 = yOf(r + 1);
            if (y1 <= y) continue;
            for (auto c = first(r, c0); c != s.RowEnd(r) && c->col <= c1; ++c) {
                const uint32_t f = FillOf(StyleOf(*c));
                if (f != kNone) Fill(dc, D2D1::RectF(xOf(c->col) - 1, y - 1, xOf(c->col + 1), y1), D2D1::ColorF(f));
            }
        }
        // Found text and the selection lie over the fills, under the words.
        for (auto it = std::lower_bound(matches_.begin(), matches_.end(), FindMatch{r0, 0, 0}); it != matches_.end() && it->item <= r1; ++it) {
            const int c = int(it->pos);
            if (c < c0 || c > c1) continue;
            const bool now = cur_ >= 0 && &*it == &matches_[size_t(cur_)];
            Fill(dc, D2D1::RectF(xOf(c), yOf(it->item), xOf(c + 1) - 1, yOf(it->item + 1) - 1), now ? th.findCurrent : th.findHit);
        }
        for (int r = r0; r <= std::min(r1, s.rows - 1); ++r) {
            if (yOf(r + 1) <= yOf(r)) continue;
            // Long words run over empty cells beside them, so the row starts with the last filled cell before the view.
            auto c = first(r, c0);
            for (int back = 0; c != s.RowBegin(r) && back < 1; ++back) { auto b = c - 1; if (c0 - b->col < 60) c = b; }
            for (; c != s.RowEnd(r); ++c) {
                if (c->col > c1 && !(StyleOf(*c).align >= 2 && c->col < c1 + 20)) break;
                if (c->kind != Cell::Empty && !covered(r, c->col)) Words(dc, th, r, *c, xOf(c->col), yOf(r), xOf(c->col + 1), yOf(r + 1), true, xOf);
            }
            for (c = first(r, c0); c != s.RowEnd(r) && c->col <= c1; ++c) Edges(dc, *c, xOf(c->col), yOf(r), xOf(c->col + 1), yOf(r + 1));
        }
        for (auto m : merges) {
            const D2D1_RECT_F q = D2D1::RectF(xOf(m->c0), yOf(m->r0), xOf(m->c1 + 1), yOf(m->r1 + 1));
            const Cell* c = s.At(m->r0, m->c0);
            const uint32_t f = c ? FillOf(StyleOf(*c)) : kNone;
            Fill(dc, D2D1::RectF(q.left, q.top, q.right - 1, q.bottom - 1), th.bg);
            if (f != kNone) Fill(dc, D2D1::RectF(q.left - 1, q.top - 1, q.right, q.bottom), D2D1::ColorF(f));
            if (Current(m->r0, m->c0)) Fill(dc, D2D1::RectF(q.left, q.top, q.right - 1, q.bottom - 1), th.findCurrent);
            if (!c) continue;
            if (c->kind != Cell::Empty) Words(dc, th, m->r0, *c, q.left, q.top, q.right, q.bottom, false, xOf);
            for (int r = m->r0; r <= m->r1; ++r) for (int k : {m->c0, m->c1}) if (auto e = s.At(r, k)) Edges(dc, *e, xOf(k), yOf(r), xOf(k + 1), yOf(r + 1), r == m->r0, r == m->r1, k == m->c0, k == m->c1);
            for (int k = m->c0; k <= m->c1; ++k) for (int r : {m->r0, m->r1}) if (auto e = s.At(r, k)) Edges(dc, *e, xOf(k), yOf(r), xOf(k + 1), yOf(r + 1), r == m->r0, r == m->r1, k == m->c0, k == m->c1);
        }
        if (!s.notes.empty())
            for (int r = r0; r <= r1; ++r) for (int c = c0; c <= c1; ++c) if (s.notes.count(Key(r, c))) {
                const float x = xOf(Merged(r, c).c1 + 1) - 1, y = yOf(r);
                for (int i = 0; i < 6; ++i) Fill(dc, D2D1::RectF(x - 6 + i, y + i, x, y + i + 1), D2D1::ColorF(0xE0533D));
            }
        // The selection: a frame, a tint, and the active cell left clear.
        const Range q = Sel(), a = Merged(Main().r, Main().c);
        if (q.r1 >= r0 && q.r0 <= r1 && q.c1 >= c0 && q.c0 <= c1) {
            const D2D1_RECT_F f = D2D1::RectF(xOf(q.c0) - 1, yOf(q.r0) - 1, xOf(q.c1 + 1), yOf(q.r1 + 1));
            if (q.r0 != a.r0 || q.r1 != a.r1 || q.c0 != a.c0 || q.c1 != a.c1) {
                const D2D1_RECT_F n = D2D1::RectF(xOf(a.c0), yOf(a.r0), xOf(a.c1 + 1) - 1, yOf(a.r1 + 1) - 1);
                const D2D1_COLOR_F t = ui::WithAlpha(th.accent, th.dark ? 0.24f : 0.15f);
                Fill(dc, D2D1::RectF(f.left, f.top, f.right, std::max(f.top, n.top)), t);
                Fill(dc, D2D1::RectF(f.left, std::min(f.bottom, n.bottom), f.right, f.bottom), t);
                Fill(dc, D2D1::RectF(f.left, n.top, std::max(f.left, n.left), n.bottom), t);
                Fill(dc, D2D1::RectF(std::min(f.right, n.right), n.top, f.right, n.bottom), t);
            }
            br_->SetColor(user_ ? th.accent : ui::WithAlpha(th.accent, 0.6f));
            const float w = user_ ? 2.f : 1.f;
            dc->DrawRectangle(D2D1::RectF(f.left + w / 2, f.top + w / 2, f.right - w / 2, f.bottom - w / 2), br_.Get(), w);
        }
        dc->PopAxisAlignedClip();
    }

    template <class XOf> void Words(ID2D1DeviceContext* dc, const Theme& th, int r, const Cell& c, float x0, float y0, float x1, float y1, bool spill, XOf&& xOf) {
        if (x1 <= x0 || y1 <= y0) return;
        const Style& s = StyleOf(c);
        const Laid* l = Text(r, c, x1 - x0);
        if (!l) return;
        const D2D1_COLOR_F ink = Current(r, c.col) ? ui::OnFindCurrent(th) : Ink(l->color != kNone ? l->color : s.color, FillOf(s));
        const float pad = kPad * Z(), in = s.indent * 9 * Z(), room = x1 - x0 - 2 * pad - in;
        const int align = s.align ? s.align : c.kind == Cell::Number ? 3 : c.kind == Cell::Bool || c.kind == Cell::Error ? 2 : 1;
        float left = x0, right = x1;
        if (l->w > room && !s.wrap) {
            if (l->number) {   // half a number would be a wrong one
                const float k = room / l->w;
                if (k < 0.72f) {
                    br_->SetColor(ink);
                    const std::wstring h(size_t(std::max(1.f, room / (8 * Z()))), L'#');
                    if (auto f = FormatOf(c.style)) dc->DrawText(h.c_str(), UINT32(h.size()), f, D2D1::RectF(x0 + pad, std::max(y0, y1 - l->h), x1, y1), br_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    return;
                }
                D2D1_MATRIX_3X2_F was;
                dc->GetTransform(&was);
                dc->SetTransform(D2D1::Matrix3x2F::Scale(k, k, D2D1::Point2F(x1 - pad, (y0 + y1) / 2)) * was);
                br_->SetColor(ink);
                dc->DrawTextLayout(D2D1::Point2F(x1 - pad - l->w, (y0 + y1 - l->h) / 2), l->tl.Get(), br_.Get());
                dc->SetTransform(was);
                return;
            }
            if (spill && c.kind == Cell::Text) {
                const Sheet& sh = book_->sheet;
                auto beside = [&](int k) { auto x = sh.At(r, k); return k >= 0 && k < C_ && (!x || x->kind == Cell::Empty) && Merged(r, k).c0 == Merged(r, k).c1; };
                const float more = l->w - room;
                if (align != 3) for (int k = c.col + 1; k < C_ && right < x1 + (align == 2 ? more / 2 : more) + pad && beside(k); ++k) right = xOf(k + 1);
                if (align != 1) for (int k = c.col - 1; k >= 0 && left > x0 - (align == 2 ? more / 2 : more) - pad && beside(k); --k) left = xOf(k);
            }
        }
        const float x = align == 3 ? x1 - pad - in - l->w : align == 2 ? (x0 + x1 - l->w) / 2 : x0 + pad + in;
        float y = s.valign == 0 ? y0 + 1 : s.valign == 1 ? (y0 + y1 - l->h) / 2 : y1 - l->h - 1;
        if (l->h > y1 - y0) y = s.wrap || s.valign == 0 ? y0 + 1 : (y0 + y1 - l->h) / 2;   // the first line first
        br_->SetColor(ink);
        const bool clip = x < left || x + l->w > right || l->h > y1 - y0;
        if (clip) dc->PushAxisAlignedClip(D2D1::RectF(left, y0, right - 1, y1), D2D1_ANTIALIAS_MODE_ALIASED);
        dc->DrawTextLayout(D2D1::Point2F(x, y), l->tl.Get(), br_.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        if (clip) dc->PopAxisAlignedClip();
    }
    bool Current(int r, int c) const { return cur_ >= 0 && matches_[size_t(cur_)].item == r && int(matches_[size_t(cur_)].pos) == c; }   // the find result the view stands at
    void Edges(ID2D1DeviceContext* dc, const Cell& c, float x0, float y0, float x1, float y1, bool top = true, bool bottom = true, bool left = true, bool right = true) {
        const Style& s = StyleOf(c);
        if (x1 <= x0 || !(s.edgeW[0] | s.edgeW[1] | s.edgeW[2] | s.edgeW[3])) return;
        const float a = x0 - 1, b = y0 - 1, w0 = s.edgeW[0], w1 = s.edgeW[1], w2 = s.edgeW[2], w3 = s.edgeW[3];
        if (w0 && left) Fill(dc, D2D1::RectF(a, b, a + w0, y1), Line(s.edge[0]));
        if (w1 && top) Fill(dc, D2D1::RectF(a, b, x1, b + w1), Line(s.edge[1]));
        if (w2 && right) Fill(dc, D2D1::RectF(x1 - w2, b, x1, y1), Line(s.edge[2]));
        if (w3 && bottom) Fill(dc, D2D1::RectF(a, y1 - w3, x1, y1), Line(s.edge[3]));
    }

    void Headers(ID2D1DeviceContext* dc, const Theme& th) {
        ui::Painter p(dc, th, GridDWrite());
        const float top = BarH(), bot = Top(), gb = Bottom(), z = std::clamp(Z(), 0.8f, 1.6f);
        const Range q = Sel();
        const D2D1_COLOR_F back = ui::Mix(th.bg, th.text, th.dark ? 0.06f : 0.04f), on = ui::Mix(back, th.accent, 0.28f), line = ui::Mix(th.border, th.text, 0.08f);
        const auto& heads = book_->sheet.heads;
        Fill(dc, D2D1::RectF(0, top, W_, bot), back);
        Fill(dc, D2D1::RectF(0, bot, numW_, gb), back);
        auto cols = [&](float l, float r, float ox) {
            if (r <= l) return;
            dc->PushAxisAlignedClip(D2D1::RectF(l, top, r, bot), D2D1_ANTIALIAS_MODE_ALIASED);
            for (int c = ColAt(l - ox); c < C_; ++c) {
                const float x0 = std::round(float(ox + X(c))), x1 = std::round(float(ox + X(c + 1)));
                if (x0 >= r) break;
                if (x1 <= x0) continue;
                const bool sel = c >= q.c0 && c <= q.c1;
                if (sel) Fill(dc, D2D1::RectF(x0, top, x1 - 1, bot), on);
                Fill(dc, D2D1::RectF(x1 - 1, top + 4, x1, bot - 1), line);
                if (heads.empty()) p.Text(ColName(c), D2D1::RectF(x0, top, x1, bot), 12 * z, sel ? th.text : th.textDim, 1);
                else p.Text(size_t(c) < heads.size() ? heads[size_t(c)] : L"", D2D1::RectF(x0 + 4, top, x1 - 4, bot), 12 * z, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            }
            dc->PopAxisAlignedClip();
        };
        cols(numW_ + fw_, W_, numW_ - float(sx_));
        if (fw_ > 0) cols(numW_, numW_ + fw_, numW_);
        auto rows = [&](float t, float b, float oy) {
            if (b <= t) return;
            dc->PushAxisAlignedClip(D2D1::RectF(0, t, numW_, b), D2D1_ANTIALIAS_MODE_ALIASED);
            for (int r = RowAt(t - oy); r < R_; ++r) {
                const float y0 = std::round(float(oy + Y(r))), y1 = std::round(float(oy + Y(r + 1)));
                if (y0 >= b) break;
                if (y1 <= y0) continue;
                const bool sel = r >= q.r0 && r <= q.r1;
                if (sel) Fill(dc, D2D1::RectF(0, y0, numW_ - 1, y1 - 1), on);
                Fill(dc, D2D1::RectF(6, y1 - 1, numW_ - 1, y1), line);
                const float h = std::min(y1 - y0, 22 * z), mid = std::clamp((y0 + y1) / 2, std::min(y1 - h / 2, t + h / 2), std::max(y0 + h / 2, b - h / 2));   // a tall row keeps its number in view
                p.Text(std::to_wstring(book_->sheet.before + r + 1), D2D1::RectF(0, mid - h / 2, numW_ - 2, mid + h / 2), 12 * z, sel ? th.text : th.textDim, 1);
            }
            dc->PopAxisAlignedClip();
        };
        rows(bot + fh_, gb, bot - float(sy_));
        if (fh_ > 0) rows(bot, bot + fh_, bot);
        Fill(dc, D2D1::RectF(0, top, numW_, bot), back);
        for (int i = 0; i < 8; ++i) Fill(dc, D2D1::RectF(numW_ - 5 - i, bot - 12 + i, numW_ - 4, bot - 11 + i), ui::WithAlpha(th.textDim, 0.45f));   // all cells
        Fill(dc, D2D1::RectF(0, bot - 1, W_, bot), line);
        Fill(dc, D2D1::RectF(numW_ - 1, top, numW_, gb), line);
    }

    void Bars(ID2D1DeviceContext* dc, const Theme& th) {
        const float top = Top() + fh_, h = Bottom() - top, left = numW_ + fw_, w = W_ - left;
        vthumb_ = hthumb_ = {};
        if (const double m = MaxY(); m > 0 && h > 60) {
            const float len = std::max(28.f, float(h * h / (m + h))), y = top + 4 + float(sy_ / m) * (h - 8 - len);
            vthumb_ = D2D1::RectF(W_ - 12, y, W_, y + len);
            ui::DrawScrollThumb(dc, br_.Get(), th, vthumb_, hotBar_ == 1 || drag_ == Drag::VBar);
        }
        if (const double m = MaxX(); m > 0 && w > 60) {
            const float len = std::max(28.f, float(w * w / (m + w))), x = left + 4 + float(sx_ / m) * (w - 20 - len);
            hthumb_ = D2D1::RectF(x, Bottom() - 12, x + len, Bottom());
            br_->SetColor(th.bg);   // its own strip: the line never runs through the last row's text
            dc->FillRectangle(D2D1::RectF(0, Bottom() - 12, W_, Bottom()), br_.Get());
            ui::DrawScrollThumb(dc, br_.Get(), th, hthumb_, hotBar_ == 2 || drag_ == Drag::HBar, true);
        }
    }
    int BarAt(D2D1_POINT_2F pt) const {
        if (pt.y < Top() + fh_ || pt.y >= Bottom() || pt.x < numW_ + fw_) return 0;
        return vthumb_.bottom > 0 && pt.x >= W_ - 13 ? 1 : hthumb_.right > 0 && pt.y >= Bottom() - 13 ? 2 : 0;
    }

    void Note(ID2D1DeviceContext* dc, const Theme& th) {   // the note of the selected cell, beside it
        const std::wstring t = user_ ? NoteOf(act_) : std::wstring();
        if (t.empty() || drag_ != Drag::None) return;
        const Range m = Merged(Main().r, Main().c);
        const float x1 = float(numW_ - (m.c0 * 1.0 < book_->sheet.freezeCols && fw_ > 0 ? 0 : sx_) + X(m.c1 + 1)), y0 = float(Top() - (m.r0 < book_->sheet.freezeRows && fh_ > 0 ? 0 : sy_) + Y(m.r0));
        if (y0 < Top() - 4 || y0 > Bottom() - 20) return;
        ComPtr<IDWriteTextFormat> f;
        ComPtr<IDWriteTextLayout> tl;
        GridDWrite()->CreateTextFormat(th.uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13, L"", &f);
        if (f) GridDWrite()->CreateTextLayout(t.c_str(), UINT32(std::min<size_t>(t.size(), 1500)), f.Get(), 270, 260, &tl);
        if (!tl) return;
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        const float w = tm.width + 24, h = std::min(tm.height, 260.f) + 18;
        float x = x1 + 8, y = std::min(y0, Bottom() - h - 8);
        if (x + w > W_ - 16) x = std::max(numW_ + 4, float(numW_ - sx_ + X(m.c0)) - w - 8);
        ui::Painter p(dc, th, GridDWrite());
        p.Panel(D2D1::RectF(x, y, x + w, y + h));
        br_->SetColor(th.text);
        dc->DrawTextLayout(D2D1::Point2F(x + 12, y + 8), tl.Get(), br_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    void TabStrip(ID2D1DeviceContext* dc, const Theme& th) {
        ui::Painter p(dc, th, GridDWrite());
        const float top = Bottom();
        Fill(dc, D2D1::RectF(0, top, W_, H_), ui::Mix(th.bg, th.text, th.dark ? 0.06f : 0.04f));
        Fill(dc, D2D1::RectF(0, top, W_, top + 1), th.border);
        std::wstring stats;
        if (count_ > 1) {
            if (numbers_) stats = L"Average  " + FormatNumber(sum_ / double(numbers_), L"#,##0.##", false) + L"      ";
            stats += L"Count  " + Group(count_);
            if (numbers_) stats += L"      Sum  " + FormatNumber(sum_, L"#,##0.##", false);
            for (size_t i = 0; i < stats.size(); ++i) if ((stats[i] == L'.' || stats[i] == L',') && (i + 1 == stats.size() || stats[i + 1] == L' ')) stats.erase(i, 1);
        }
        const float sw = stats.empty() ? 0 : p.MeasureText(stats, 12) + 24, room = W_ - sw - 8;
        if (sw) p.Text(stats, D2D1::RectF(W_ - sw, top, W_ - 12, H_), 12, th.textDim, 2);
        tabs_.clear();
        float x = 8;
        for (auto& n : book_->names) {
            if (const size_t i = tabs_.size(); i < book_->hidden.size() && book_->hidden[i]) { tabs_.push_back(D2D1::RectF(x, top + 1, x, H_)); continue; }
            const float w = std::clamp(p.MeasureText(n, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD) + 26, 48.f, 260.f); tabs_.push_back(D2D1::RectF(x, top + 1, x + w, H_));
            x += w + 2;
        }
        const auto& at = tabs_[book_->current];
        if (tabReveal_) { if (at.right - tabX_ > room - 30) tabX_ = at.right - room + 30; if (at.left - tabX_ < 30) tabX_ = at.left - 30; tabReveal_ = false; }
        tabX_ = std::clamp(tabX_, 0.f, std::max(0.f, x - room));
        dc->PushAxisAlignedClip(D2D1::RectF(0, top + 1, std::max(0.f, room), H_), D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t i = 0; i < tabs_.size(); ++i) {
            auto& r = tabs_[i];
            r.left -= tabX_; r.right -= tabX_;
            if (r.right < 0 || r.left > room || r.right <= r.left) continue;
            const bool now = i == book_->current;
            if (now) { Fill(dc, r, th.bg); Fill(dc, D2D1::RectF(r.left + 10, H_ - 5, r.right - 10, H_ - 2), book_->tabs.size() > i && book_->tabs[i] != kNone ? D2D1::ColorF(book_->tabs[i]) : th.accent); }
            else if (int(i) == hoverTab_) p.FillRound(D2D1::RectF(r.left, r.top + 4, r.right, r.bottom - 4), 4, th.subtleHover);
            p.Text(book_->names[i], D2D1::RectF(r.left + 12, r.top, r.right - 12, r.bottom - 2), 13, now ? th.text : th.textDim, 1, now ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
        }
        dc->PopAxisAlignedClip();
        tabRoom_ = room;
    }
    int TabAt(D2D1_POINT_2F pt) const {
        if (pt.y < Bottom() || pt.x > tabRoom_) return -1;
        for (size_t i = 0; i < tabs_.size(); ++i) if (pt.x >= tabs_[i].left && pt.x < tabs_[i].right) return int(i);
        return -1;
    }
    void FitCol(int c) {
        const Sheet& s = book_->sheet;
        if (widths_.size() <= size_t(c)) widths_.resize(size_t(c) + 1, -1.f);
        float w = 24;
        if (size_t(c) < s.heads.size()) w = std::max(w, s.heads[size_t(c)].size() * 7.5f + 14);
        for (int r = 0; r < std::min(s.rows, 3000); ++r) if (auto x = s.At(r, c); x && x->kind != Cell::Empty && Merged(r, c).c0 == Merged(r, c).c1) {
            if (auto l = Text(r, *x, 700)) { DWRITE_TEXT_METRICS m{}; l->tl->GetMetrics(&m); w = std::max(w, m.width / Z() + 2 * kPad + 3); }
        }
        widths_[size_t(c)] = std::min(w, 700.f);
        text_.clear();
        Prefix();
        GridInvalidate();
    }

    void SetBook(std::shared_ptr<Book> b) {
        book_ = std::move(b);
        text_.clear();
        formats_.clear();
        matches_.clear();
        cur_ = -1;
        if (book_) { widths_ = book_->sheet.colWidths; Prefix(); }
    }

    std::shared_ptr<Book> book_;
    int moreRows_ = 10, moreCols_ = 2;   // a sheet goes on this far after its last cell

    float W_ = 0, H_ = 0, numW_ = 40, fw_ = 0, fh_ = 0;
    int R_ = 1, C_ = 1, zoom_ = 0;
    std::vector<double> colX_{0, 1}, rowY_{0, 1};
    std::vector<float> widths_;
    double sx_ = 0, sy_ = 0;
    float pendX_ = 0, pendY_ = 0, wheel_ = 0;
    bool ticking_ = false;

    Cur act_, anc_;
    Mode mode_ = Mode::Cells;
    bool user_ = false;   // clicked into the grid: the arrow keys and Ctrl+C belong to it until Esc
    size_t count_ = 0, numbers_ = 0;
    double sum_ = 0;

    Drag drag_ = Drag::None;
    int sizeCol_ = -1, hotBar_ = 0, hoverTab_ = -1;
    float grab_ = 0, sizeWas_ = 0, tabX_ = 0, tabRoom_ = 0;
    bool moved_ = false, hotWas_ = false, tabReveal_ = false;
    D2D1_POINT_2F last_{};
    D2D1_RECT_F vthumb_{}, hthumb_{};
    std::vector<D2D1_RECT_F> tabs_;

    std::vector<FindMatch> matches_;
    int cur_ = -1;

    std::unordered_map<uint64_t, Laid> text_;
    std::unordered_map<uint32_t, ComPtr<IDWriteTextFormat>> formats_;
    std::unordered_map<std::wstring, std::wstring> fonts_;
    ComPtr<ID2D1SolidColorBrush> br_;
};

} // namespace glimpse::fil::sheet
