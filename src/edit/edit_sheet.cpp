// Pluto - Quick Edit: Excel workbooks (edit.sheet) - xlsx, xlsm, xltx.
//
//     +---------------------------------------------------------------+-----------+
//     | B4   | =SUM(B1:B3)                                             |           |   what is in the cell; type here or in the cell
//     | [Find              ] [Replace with        ]   2 of 14           | format,   |   (with the find tool)
//     |      A        B        C                                        | find,     |
//     | 1                                                               | details   |   the grid of the preview (files/fil_grid.h)
//     | Sheet1  Sheet2                          Sum 120  Average 40     |           |
//     +---------------------------------------------------------------+-----------+
//
// Every change goes through SheetModel (edit_sheet_model.h), which also recalculates and hands out the way back.
#include "edit/edit_sheet_model.h"
#include "edit/edit_doc.h"
#include "core/menu.h"
#include "files/fil_grid.h"
#include <shellapi.h>
#include <algorithm>
#include <cmath>

namespace glimpse::edit {
namespace {

using namespace fil::sheet;
using Look = sheetfile::Look;
using sheetfile::Op;
using Want = SheetModel::Want;
using Step = SheetModel::Step;
using RangeOf = fil::sheet::Range;
using doc::TextField;
using doc::ClipboardText;
using doc::CopyToClipboard;

constexpr float kFind = 42;
constexpr const wchar_t* kProp[] = {L"Title", L"Subject", L"Author", L"Keywords", L"Category", L"Comments"};

bool Contains(const RangeOf& a, int r, int c) { return r >= a.r0 && r <= a.r1 && c >= a.c0 && c <= a.c1; }
std::wstring CellName(int r, int c) { return ColName(c) + std::to_wstring(r + 1); }

class SheetEditor final : public EditorWindow, Grid {
    using EditorWindow::Note;
    enum : int { kCells = 1, kFindTool, kDetails, kFormatCells, kStructure };
    enum class Focus { None, Address, Find, Replace };
    struct View { double sx = 0, sy = 0; Cur act, anc; };
    struct Hit { int sheet, r, c; };

protected:
    wchar_t Icon() const override { return ui::Icon::Grid; }

    // ------------------------------------------------------------------ opening
    bool OnOpen(std::wstring& err) override {
        (void)err;
        ext_ = Ext();
        moreRows_ = 1000;
        moreCols_ = 40;
        user_ = true;
        auto m = std::make_shared<SheetModel>();
        RunJob(L"Opening workbook", [m, path = Path()](Job& j, std::wstring& e) { return m->Load(path, j, e); },
            [this, m](bool ok, bool, const std::wstring& e) {
                loaded_ = true;
                if (!ok) { failed_ = true; OpenFailed(e); RebuildPanel(); ContentReady(); Invalidate(); return; }
                m_ = m;
                m_->changed = [this](int sheet) { Refresh(sheet); };
                views_.assign(m_->Sheets().size(), {});
                Log(L"edit.sheet: %zu sheets", m_->Sheets().size());
                Show(m_->First());
                Buttons();
                RebuildPanel();
                ContentReady();
                Invalidate();
            }, JobFlags::Quiet);
        return true;
    }
    void OnClose() override { m_.reset(); book_.reset(); text_.clear(); History().Clear(); }
    void OnDeviceLost() override { br_.Reset(); }
    void OnCanvasResize(D2D1_SIZE_F) override { if (book_) { Measure(); Clamp(); } }

    std::vector<Tool> Tools() override {
        return {{kCells, ui::Icon::Grid, L"Cells", nullptr, false, L"Cells"},
                {kFormatCells, ui::Icon::Text, L"Format cells", nullptr, false, L"Format"},
                {kStructure, ui::Icon::Add, L"Rows and columns", nullptr, false, L"Insert"},
                {kFindTool, ui::Icon::Search, L"Find and replace", nullptr, true, L"Find"},
                {kDetails, ui::Icon::Info, L"Details", nullptr, false, L"Details"}};
    }
    void OnToolChanged(int, int now) override {
        if (now == kFindTool) { FocusOn(Focus::Find); find_.SelectAll(); } else FocusOn(Focus::None);
        if (book_) { Measure(); Clamp(); }
        RebuildPanel();
        Invalidate();
    }

    // ------------------------------------------------------------------ the grid's window
    IDWriteFactory* GridDWrite() const override { return DWrite(); }
    const Theme& GridTheme() const override { return GetTheme(); }
    void GridInvalidate() override { Invalidate(); }
    void GridTimer(bool on) override { moving_ = on; if (on) { tick_ = 0; Invalidate(); } }
    D2D1_SIZE_F GridSize() const override { return CanvasSize(); }
    float BarH() const override { return kBarH + (CurrentTool() == kFindTool ? kFind : 0); }
    void GridGo(int i) override { if (editing_ && CanPick()) { Show(i); return; } if (Finish()) Show(i); }
    void OnSelection() override { in_.reset(); if (loaded_ && !picking_) { PanelFor(); } }
    Cur Main() const override { return in_ ? *in_ : anc_; }   // typing goes where the selection began
    void OnColumnSize(int col, float) override {
        const float now = ColW(col);
        Take(m_->Width(sheet_, col, sizeWas_, now), L"Column width");
    }
    void DrawOver(ID2D1DeviceContext* dc, const Theme& th) override {
        const float gx = numW_, gy = Top(), gb = Bottom();
        dc->PushAxisAlignedClip(D2D1::RectF(gx, gy, W_, gb), D2D1_ANTIALIAS_MODE_ALIASED);
        // Results that are Excel's to work out: a mark in the corner.
        if (m_->StaleCount()) {
            const int r0 = RowAt(sy_), r1 = std::min(RowAt(sy_ + gb - gy), book_->sheet.rows - 1), c0 = ColAt(sx_), c1 = ColAt(sx_ + W_ - gx);
            for (int r = r0; r <= r1; ++r) for (auto c = book_->sheet.RowBegin(r); c != book_->sheet.RowEnd(r); ++c) {
                if (!c->formula || c->col < c0 || c->col > c1 || !m_->Stale(sheet_, r, c->col)) continue;
                const D2D1_RECT_F q = RectOf({r, c->col, r, c->col});
                for (int i = 0; i < 7; ++i) Fill(dc, D2D1::RectF(q.left, q.top + i, q.left + 7 - i, q.top + i + 1), th.caution);
            }
        }
        // The cells a formula uses, while it is typed.
        if (editing_ && field_.text.starts_with(L"=")) {
            const uint32_t ink[] = {0x3B82F6, 0xE0533D, 0x8B5CF6, 0x16A34A, 0xDB2777};
            int n = 0;
            for (auto& ref : Refs(field_.text)) {
                const D2D1_COLOR_F c = D2D1::ColorF(ink[n++ % 5]);
                if (ref.sheet != sheet_) continue;
                const D2D1_RECT_F q = RectOf(ref.at);
                Fill(dc, q, ui::WithAlpha(c, 0.12f));
                br_->SetColor(c);
                dc->DrawRectangle(D2D1::RectF(q.left + 1, q.top + 1, q.right - 1, q.bottom - 1), br_.Get(), 1.5f);
            }
        }
        // What was copied, until something else is typed.
        if (clip_.on && clip_.sheet == sheet_) {
            const D2D1_RECT_F q = RectOf(clip_.at);
            ComPtr<ID2D1StrokeStyle> dash;
            ComPtr<ID2D1Factory> f;
            dc->GetFactory(&f);
            f->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10, D2D1_DASH_STYLE_DASH), nullptr, 0, &dash);
            br_->SetColor(th.accent);
            dc->DrawRectangle(D2D1::RectF(q.left, q.top, q.right - 1, q.bottom - 1), br_.Get(), 1.5f, dash.Get());
        }
        if (filling_) {
            const D2D1_RECT_F q = RectOf(fillTo_);
            br_->SetColor(th.accent);
            dc->DrawRectangle(D2D1::RectF(q.left - 0.5f, q.top - 0.5f, q.right - 0.5f, q.bottom - 0.5f), br_.Get(), 1.f);
        }
        handle_ = {};
        if (!editing_ && mode_ == Mode::Cells && !Blocked()) {   // drag this corner to fill the cells beside it
            const D2D1_RECT_F q = RectOf(Sel());
            handle_ = D2D1::RectF(q.right - 5, q.bottom - 5, q.right + 2, q.bottom + 2);
            if (q.right < gx + fw_ || q.bottom < gy + fh_) handle_ = {};
            else { Fill(dc, D2D1::RectF(handle_.left - 1, handle_.top - 1, handle_.right + 1, handle_.bottom + 1), th.bg); Fill(dc, handle_, th.accent); }
        }
        if (editing_ && !inBar_ && sheet_ == at_.sheet) {
            D2D1_RECT_F q = RectOf(Merged(at_.r, at_.c));
            ui::Painter p(dc, th, DWrite());
            const float want = p.MeasureText(field_.text.substr(0, 400), ui::Tok::Body) + 34;
            q.right = std::max(q.right, std::min(q.left + want, std::max(q.right, W_ - 14)));
            if (q.bottom - q.top < 26) { const float mid = (q.top + q.bottom) / 2; q.top = mid - 13; q.bottom = mid + 13; }
            else q.bottom = std::min(q.bottom, q.top + 30);
            if (q.right - q.left < 90) q.right = q.left + 90;
            Fill(dc, q, th.bg);
            field_.focused = true;
            field_.Draw(p, dc, DWrite(), q, L"");
            box_ = q;
        }
        dc->PopAxisAlignedClip();
    }
    // Where some cells are on screen.
    D2D1_RECT_F RectOf(const RangeOf& a) const {
        const auto& s = book_->sheet;
        const double ox = a.c0 < s.freezeCols && fw_ > 0 ? 0 : sx_, oy = a.r0 < s.freezeRows && fh_ > 0 ? 0 : sy_;
        const double ex = a.c1 < s.freezeCols && fw_ > 0 ? 0 : sx_, ey = a.r1 < s.freezeRows && fh_ > 0 ? 0 : sy_;
        return D2D1::RectF(std::round(float(numW_ - ox + X(a.c0))), std::round(float(Top() - oy + Y(a.r0))), std::round(float(numW_ - ex + X(a.c1 + 1))), std::round(float(Top() - ey + Y(a.r1 + 1))));
    }

    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!book_) return;
        if (moving_) {
            const double now = NowMs();
            if (now - tick_ >= 14) { tick_ = now; GridTick(); }
            if (moving_) RequestAnimationFrame();
        }
        const Theme& th = GetTheme();
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);
        DrawGrid(dc, rc);
        Bar(dc, p, th);
    }
    void Bar(ID2D1DeviceContext* dc, ui::Painter& p, const Theme& th) {
        const float h = BarH(), aw = std::min(kAddress + 14, W_ * 0.3f);
        Fill(dc, D2D1::RectF(0, 0, W_, h), th.bg);
        Fill(dc, D2D1::RectF(0, h - 1, W_, h), th.border);
        const D2D1_RECT_F a = D2D1::RectF(4, 4, aw, kBarH - 4);
        if (focus_ == Focus::Address) { address_.focused = true; address_.Draw(p, dc, DWrite(), a, L""); }
        else p.Text(Address(), D2D1::RectF(12, 0, aw, kBarH - 1), 13, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        Fill(dc, D2D1::RectF(aw + 4, 9, aw + 5, kBarH - 10), th.border);
        entry_ = D2D1::RectF(aw + 9, 4, W_ - 6, kBarH - 4);
        if (editing_ && (inBar_ || sheet_ != at_.sheet)) { field_.focused = true; field_.Draw(p, dc, DWrite(), entry_, L""); box_ = entry_; }
        else {
            const Cell* c = book_->sheet.At(Main().r, Main().c);
            const std::wstring t = editing_ ? field_.text : TypedText(*book_, c);
            const bool stale = c && c->formula && m_->Stale(sheet_, Main().r, Main().c);
            const std::wstring say = stale ? (entry_.right - entry_.left < 410 ? L"Recalculate in Excel" : L"Excel recalculates on open") : L"";
            const float sw = stale ? std::min(p.MeasureText(say, 12) + 16, (entry_.right-entry_.left)*0.6f) : 0;
            p.Text(OneLine(t.substr(0, 600)), D2D1::RectF(entry_.left + ui::Tok::S3, 0, entry_.right - sw - 6, kBarH - 1), 13, c && c->kind == Cell::Error && !editing_ ? th.critical : th.text);
            if (stale) p.Text(say, D2D1::RectF(entry_.right - sw, 0, entry_.right - 4, kBarH - 1), 12, th.caution, 2);
        }
        if (CurrentTool() != kFindTool) { findBox_ = replaceBox_ = {}; return; }
        const std::wstring count = FindState();
        const float cw = 130, w = std::max(60.f, (W_ - cw - 24) / 2);
        findBox_ = D2D1::RectF(8, kBarH + 3, 8 + w, kBarH + kFind - 6);
        replaceBox_ = D2D1::RectF(16 + w, kBarH + 3, 16 + 2 * w, kBarH + kFind - 6);
        find_.focused = focus_ == Focus::Find;
        replace_.focused = focus_ == Focus::Replace;
        find_.Draw(p, dc, DWrite(), findBox_, L"Find");
        replace_.Draw(p, dc, DWrite(), replaceBox_, L"Replace with");
        p.Text(count, D2D1::RectF(24 + 2 * w, kBarH, W_ - 8, kBarH + kFind - 4), 12, th.textDim, 2);
    }

    // ------------------------------------------------------------------ sheets
    void Show(int i) {
        if (i < 0 || size_t(i) >= m_->Sheets().size()) return;
        if (book_) views_[size_t(sheet_)] = {sx_, sy_, act_, anc_};
        sheet_ = i;
        SetBook(m_->Sheets()[size_t(i)]);
        const View& v = views_[size_t(i)];
        act_ = Within(v.act); anc_ = Within(v.anc);
        sx_ = v.sx; sy_ = v.sy;
        mode_ = Mode::Cells;
        pendX_ = pendY_ = 0;
        tabReveal_ = true;
        Highlights();
        Measure();
        Clamp();
        Changed();
        Invalidate();
    }
    Cur Within(Cur c) const { return {std::clamp(c.r, 0, R_ - 1), std::clamp(c.c, 0, C_ - 1)}; }
    void Refresh(int sheet) {   // the model changed this one
        if (sheet != sheet_ || !book_) return;
        text_.clear();
        formats_.clear();
        widths_ = book_->sheet.colWidths;
        Prefix();
        act_ = Within(act_); anc_ = Within(anc_);
        Clamp();
    }
    void Goto(int sheet, int r, int c) {
        if (sheet != sheet_) Show(sheet);
        if (r < 0) return;
        if (r >= R_ || c >= C_) { moreRows_ = std::max(moreRows_, r + 200 - book_->sheet.rows); moreCols_ = std::max(moreCols_, c + 20 - book_->sheet.cols); Prefix(); }
        act_ = anc_ = Within({r, c});
        mode_ = Mode::Cells;
        Reveal(act_);
        Changed();
    }
    bool Blocked() const { return !m_ || m_->File().readOnly || book_->sheet.locked; }

    // Takes a finished step into the undo list.
    bool Take(Step s, const std::wstring& label) {
        if (!s) { if (!s.why.empty()) Note(s.why, true); return false; }
        auto step = std::make_shared<Step>(std::move(s));
        auto go = [this, step](bool now) {
            Drop();
            (now ? step->redo : step->undo)();
            Goto(step->sheet, step->r, step->c);
            Search(false);
        };
        PushUndo(label, [go] { go(false); }, [go] { go(true); }, {}, step->bytes);
        if (step->skipped) Note(Format(L"%zu cell%s left as %s. ", step->skipped, step->skipped == 1 ? L" was" : L"s were", step->skipped == 1 ? L"it was" : L"they were") + step->why);
        clip_.on = false;
        Search(false);
        Changed();
        PanelFor();
        Invalidate();
        return true;
    }
    void Drop() { editing_ = picking_ = false; focus_ = Focus::None; }

    // ------------------------------------------------------------------ typing
    void Begin(const std::wstring& text, bool typed, bool bar) {
        if (const auto why = m_->Locked(sheet_, Main().r, Main().c); !why.empty()) { Note(why, true); return; }
        FocusOn(Focus::None);
        const auto m = Merged(Main().r, Main().c);
        at_ = {sheet_, m.r0, m.c0};
        Reveal({m.r0, m.c0});
        field_.maxLen = 32767;
        field_.Set(text);
        field_.anchor = field_.caret;
        was_ = text;
        typed_ = typed;
        inBar_ = bar;
        editing_ = true;
        picking_ = false;
        pickAt_ = std::wstring::npos;
        Invalidate();
    }
    void BeginEdit(bool bar) { Begin(TypedText(*book_, book_->sheet.At(Merged(Main().r, Main().c).r0, Merged(Main().r, Main().c).c0)), false, bar); }
    void Cancel() { const int s = at_.sheet; editing_ = picking_ = false; if (sheet_ != s) Show(s); Goto(at_.sheet, at_.r, at_.c); Invalidate(); }
    // Puts what was typed into the cell (all: into every selected one). False: it can't be, and typing goes on.
    bool Finish(bool all = false) {
        if (!editing_) return true;
        Book& b = *m_->Sheets()[size_t(at_.sheet)];
        if (field_.text == was_ && !typed_ && !all) { editing_ = false; if (sheet_ != at_.sheet) Show(at_.sheet); Invalidate(); return true; }
        const Cell* c = b.sheet.At(at_.r, at_.c);
        int base = 0;
        Look look;
        m_->Origin(at_.sheet, at_.r, at_.c, base, look);
        const std::wstring format = c ? b.styles[c->style < b.styles.size() ? c->style : 0].format : look.has & Look::Format ? look.format : b.styles[size_t(base) < b.styles.size() ? size_t(base) : 0].format;
        Typed t = ReadTyped(field_.text, format, b.date1904);
        if (!t.formula.empty()) {
            std::wstring why = Spills(t.formula);
            if (why.empty()) why = m_->Check(at_.sheet, at_.r, at_.c, t.formula);
            if (!why.empty()) { Note(why, true); return false; }
        }
        editing_ = picking_ = false;
        if (sheet_ != at_.sheet) Show(at_.sheet);
        std::vector<Want> wants;
        if (all) {
            const RangeOf q = Sel();
            if (size_t(q.r1 - q.r0 + 1) * size_t(q.c1 - q.c0 + 1) > SheetModel::kTouch) { Note(L"That is too many cells at once.", true); return true; }
            for (int r = q.r0; r <= q.r1; ++r) for (int k = q.c0; k <= q.c1; ++k) {
                Typed n = t;
                if (!n.formula.empty()) n.formula = zipw::FromUtf8(ShiftFormula(zipw::ToUtf8(t.formula), r - at_.r, k - at_.c));
                wants.push_back({sheet_, r, k, n, -1, {}});
            }
        } else wants.push_back({at_.sheet, at_.r, at_.c, t, -1, {}});
        Take(m_->Change(wants), L"Type in " + (all ? Address() : CellName(at_.r, at_.c)));
        if (Contains(Sel(), at_.r, at_.c)) in_ = Cur{at_.r, at_.c};
        Invalidate();
        return true;
    }
    static std::wstring Spills(const std::wstring& f) {
        for (const wchar_t* w : {L"FILTER(", L"SORT(", L"SORTBY(", L"UNIQUE(", L"SEQUENCE(", L"RANDARRAY(", L"LAMBDA(", L"MAP(", L"REDUCE(", L"SCAN(", L"BYROW(", L"BYCOL(", L"MAKEARRAY(", L"VSTACK(", L"HSTACK(", L"TOROW(", L"TOCOL(", L"WRAPROWS(", L"WRAPCOLS(", L"TAKE(", L"DROP(", L"EXPAND(", L"CHOOSEROWS(", L"CHOOSECOLS(", L"TEXTSPLIT(", L"GROUPBY(", L"PIVOTBY("})
            for (size_t p = 0; (p = f.find(w, p)) != f.npos; ++p) if (!iswalnum(f[p - 1]) && f[p - 1] != L'.' && f[p - 1] != L'_') return L"Formulas that fill several cells, such as " + std::wstring(w, wcslen(w) - 1) + L", have to be entered in Excel.";
        return {};
    }
    bool CanPick() const {   // a click on a cell writes its address
        if (!editing_ || field_.text.empty() || field_.text[0] != L'=') return false;
        if (pickAt_ != std::wstring::npos && field_.caret == pickEnd_) return true;
        const size_t c = field_.caret;
        if (!c) return false;
        size_t quotes = 0;
        for (size_t i = 0; i < c; ++i) quotes += field_.text[i] == L'"';
        return quotes % 2 == 0 && wcschr(L"=(,;+-*/^&<>: ", field_.text[c - 1]) != nullptr;
    }
    void PickRef(Cur from, Cur to) {
        std::wstring ref = CellName(std::min(from.r, to.r), std::min(from.c, to.c));
        if (from.r != to.r || from.c != to.c) ref += L":" + CellName(std::max(from.r, to.r), std::max(from.c, to.c));
        if (sheet_ != at_.sheet) {
            std::wstring n = book_->names[size_t(sheet_)];
            bool plain = !n.empty() && !iswdigit(n[0]);
            for (wchar_t ch : n) plain &= iswalnum(ch) || ch == L'_';
            int r = 0, c = 0;
            if (ParseRef(zipw::ToUtf8(n), r, c)) plain = false;
            if (!plain) { for (size_t p = 0; (p = n.find(L'\'', p)) != n.npos; p += 2) n.insert(p, 1, L'\''); n = L"'" + n + L"'"; }
            ref = n + L"!" + ref;
        }
        if (pickAt_ == std::wstring::npos || field_.caret != pickEnd_) { pickAt_ = field_.caret; pickEnd_ = pickAt_; }
        field_.text.replace(pickAt_, pickEnd_ - pickAt_, ref);
        pickEnd_ = field_.caret = field_.anchor = pickAt_ + ref.size();
        Invalidate();
    }
    struct Ref { int sheet; RangeOf at; };
    std::vector<Ref> Refs(const std::wstring& f) const {
        std::vector<Ref> v;
        int on = at_.sheet;
        for (size_t i = 1; i < f.size() && v.size() < 40;) {
            const wchar_t c = f[i];
            if (c == L'"') { i = f.find(L'"', i + 1); if (i == f.npos) break; ++i; continue; }
            std::wstring w;
            size_t e = i;
            if (c == L'\'') { e = f.find(L'\'', i + 1); if (e == f.npos) break; w = f.substr(i + 1, e - i - 1); ++e; }
            else { while (e < f.size() && (iswalnum(f[e]) || f[e] == L'$' || f[e] == L'_' || f[e] == L'.')) ++e; w = f.substr(i, e - i); }
            if (e == i) { ++i; continue; }
            if (e < f.size() && f[e] == L'!') { on = -1; for (size_t s = 0; s < book_->names.size(); ++s) if (!_wcsicmp(book_->names[s].c_str(), w.c_str())) on = int(s); i = e + 1; continue; }
            RangeOf r{};
            if ((e >= f.size() || f[e] != L'(') && ParseRef(zipw::ToUtf8(w), r.r0, r.c0)) {
                r.r1 = r.r0; r.c1 = r.c0;
                if (e < f.size() && f[e] == L':') {
                    size_t z = e + 1;
                    while (z < f.size() && (iswalnum(f[z]) || f[z] == L'$')) ++z;
                    int a = 0, b = 0;
                    if (ParseRef(zipw::ToUtf8(f.substr(e + 1, z - e - 1)), a, b)) { r = {std::min(r.r0, a), std::min(r.c0, b), std::max(r.r0, a), std::max(r.c0, b)}; e = z; }
                }
                if (on >= 0) v.push_back({on, r});
            }
            on = at_.sheet;
            i = e;
        }
        return v;
    }
    void MoveOn(UINT vk) {   // Enter and Tab: the next cell, or the next one of those selected
        const RangeOf q = Sel();
        if (mode_ != Mode::Cells || (q.r0 == q.r1 && q.c0 == q.c1)) { act_ = Main(); GridNav(vk, false, false); return; }
        Cur n = Main();
        const int d = vk == VK_DOWN || vk == VK_RIGHT ? 1 : -1, h = q.r1 - q.r0 + 1, w = q.c1 - q.c0 + 1;
        const bool down = vk == VK_DOWN || vk == VK_UP;
        const long long all = (long long)h * w, at = down ? (long long)(n.c - q.c0) * h + n.r - q.r0 : (long long)(n.r - q.r0) * w + n.c - q.c0, to = ((at + d) % all + all) % all;
        n = down ? Cur{q.r0 + int(to % h), q.c0 + int(to / h)} : Cur{q.r0 + int(to / w), q.c0 + int(to % w)};
        in_ = n;
        Reveal(n);
        PanelFor();
        Invalidate();
    }

    void FocusOn(Focus f) { focus_ = f; address_.focused = find_.focused = replace_.focused = false; Invalidate(); }
    TextField* Focused() { return focus_ == Focus::Address ? &address_ : focus_ == Focus::Find ? &find_ : focus_ == Focus::Replace ? &replace_ : nullptr; }

    // ------------------------------------------------------------------ keys
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!book_) return false;
        const bool alt = GetKeyState(VK_MENU) < 0;
        if (keys::Is(L"doc.find", vk, ctrl, shift) || (ctrl && !shift && !alt && vk == 'H')) {
            if (!Finish()) return true;
            if (CurrentTool() == kFindTool) { FocusOn(vk == 'H' ? Focus::Replace : Focus::Find); find_.SelectAll(); } else SetTool(kFindTool);
            if (vk == 'H') FocusOn(Focus::Replace);
            return true;
        }
        if (TextField* f = Focused()) {
            if (vk == VK_ESCAPE) { if (focus_ != Focus::Address && CurrentTool() == kFindTool) SetTool(kCells); FocusOn(Focus::None); return true; }
            if (focus_ == Focus::Address) {
                if (vk == VK_RETURN) { const auto t = f->text; FocusOn(Focus::None); Address(t); return true; }
            } else {
                if (vk == VK_TAB) { FocusOn(focus_ == Focus::Find ? Focus::Replace : Focus::Find); Focused()->SelectAll(); return true; }
                if (vk == VK_RETURN) { if (focus_ == Focus::Replace) ReplaceOne(); else StepHit(shift ? -1 : 1); return true; }
                if (vk == VK_UP || vk == VK_DOWN) { StepHit(vk == VK_UP ? -1 : 1); return true; }
            }
            if (ctrl && (vk == 'S' || vk == 'Z' || vk == 'Y')) return false;
            bool changed = false;
            f->Key(vk, ctrl, shift, Hwnd(), &changed);
            if (changed && focus_ == Focus::Find) Search(true);
            Invalidate();
            return !ctrl || changed || vk == 'A' || vk == 'C' || vk == 'V' || vk == 'X' || vk == VK_LEFT || vk == VK_RIGHT;
        }
        if (editing_) return EditKey(vk, ctrl, shift);
        if (CurrentTool() == kFindTool && (keys::Is(L"doc.find_next", vk, ctrl, shift) || keys::Is(L"doc.find_prev", vk, ctrl, shift))) { StepHit(keys::Is(L"doc.find_prev", vk, ctrl, shift) ? -1 : 1); return true; }
        if (vk == VK_ESCAPE && (CurrentTool() == kFormatCells || CurrentTool() == kStructure)) {
            SetTool(kCells);
            return true;
        }
        if (vk == VK_ESCAPE && clip_.on) { clip_.on = false; Invalidate(); return true; }
        if (alt) return false;
        if (vk == VK_F2) { BeginEdit(false); return true; }
        if (vk == VK_RETURN) { MoveOn(shift ? VK_UP : VK_DOWN); return true; }
        if (vk == VK_TAB) { MoveOn(shift ? VK_LEFT : VK_RIGHT); return true; }
        if (vk == VK_DELETE && !ctrl && !shift) { Clear(L"Clear"); return true; }
        if (vk == VK_BACK && !ctrl) { Begin(L"", true, false); return true; }
        if (ctrl && !shift) switch (vk) {
        case 'C': CopyCells(false); return true;
        case 'X': CopyCells(true); return true;
        case 'V': Paste(); return true;
        case 'A': SelectAll(); return true;
        case 'D': FillSelection(true); return true;
        case 'R': FillSelection(false); return true;
        case 'B': case 'I': case 'U': Toggle(vk == 'B' ? Look::Bold : vk == 'I' ? Look::Italic : Look::Underline); return true;
        case VK_INSERT: CopyCells(false); return true;
        }
        if (shift && !ctrl && vk == VK_INSERT) { Paste(); return true; }
        if (shift && !ctrl && vk == VK_DELETE) { CopyCells(true); return true; }
        if (shift && !ctrl && vk == VK_SPACE) { mode_ = Mode::Rows; Changed(); return true; }
        if (ctrl && !shift && vk == VK_SPACE) { mode_ = Mode::Cols; Changed(); return true; }
        if (ctrl && (vk == VK_PRIOR || vk == VK_NEXT)) {
            int i = sheet_;
            do i += vk == VK_NEXT ? 1 : -1; while (i >= 0 && size_t(i) < book_->hidden.size() && book_->hidden[size_t(i)]);
            Show(i);
            return true;
        }
        if (!shift) switch (vk) { case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT: case VK_HOME: act_ = Main(); }
        if (!ctrl) return GridNav(vk, ctrl, shift);   // "=", "+" and "-" start a formula here
        if (keys::Is(L"zoom_in", vk, ctrl, shift)) { Scaled(zoom_ + 1); return true; }
        if (keys::Is(L"zoom_out", vk, ctrl, shift)) { Scaled(zoom_ - 1); return true; }
        if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { Scaled(0); return true; }
        return GridNav(vk, ctrl, shift);
    }
    bool EditKey(UINT vk, bool ctrl, bool shift) {
        if (keys::Is(L"edit.cell_newline", vk, ctrl, shift)) { NewLine(); return true; }
        switch (vk) {
        case VK_ESCAPE: Cancel(); return true;
        case VK_RETURN: if (Finish(ctrl) && !ctrl) MoveOn(shift ? VK_UP : VK_DOWN); return true;
        case VK_TAB: if (Finish()) MoveOn(shift ? VK_LEFT : VK_RIGHT); return true;
        case VK_F2: typed_ = !typed_; return true;
        case VK_F4: Fixed(); return true;
        case VK_UP: case VK_DOWN: if (Finish()) MoveOn(vk); return true;
        case VK_LEFT: case VK_RIGHT: if (typed_ && !ctrl && !shift && !inBar_ && field_.caret == field_.text.size()) { if (Finish()) MoveOn(vk); return true; } break;
        case VK_PRIOR: case VK_NEXT: return true;
        }
        if (ctrl && vk == 'S') return !Finish();
        if (ctrl && (vk == 'Z' || vk == 'Y')) { field_.Set(was_); field_.anchor = field_.caret; Invalidate(); return true; }
        bool changed = false;
        field_.Key(vk, ctrl, shift, Hwnd(), &changed);
        if (field_.cut) { field_.cut = false; Note(kCellFull, true); }
        if (changed) typed_ = typed_ || field_.text != was_;
        pickAt_ = std::wstring::npos;
        Invalidate();
        return true;
    }
    void NewLine() {
        if (field_.HasSel()) { bool c = false; field_.Key(VK_DELETE, false, false, Hwnd(), &c); }
        field_.text.insert(field_.caret, 1, L'\n');
        field_.anchor = ++field_.caret;
        Invalidate();
    }
    void Fixed() {   // F4: B2 -> $B$2 -> B$2 -> $B2
        const std::wstring& t = field_.text;
        if (t.empty() || t[0] != L'=') return;
        size_t a = field_.caret, z = a;
        auto word = [&](size_t i) { return iswalnum(t[i]) || t[i] == L'$'; };
        while (a > 1 && word(a - 1)) --a;
        while (z < t.size() && word(z)) ++z;
        const std::wstring w = t.substr(a, z - a);
        int r = 0, c = 0;
        if (!ParseRef(zipw::ToUtf8(w), r, c)) return;
        const bool fc = w[0] == L'$', fr = w.find(L'$', 1) != w.npos;
        const bool nc = !fc && !fr ? true : fc && fr ? false : fr && !fc, nr = !fc && !fr ? true : fc && fr;
        const std::wstring n = (nc ? L"$" : L"") + ColName(c) + (nr ? L"$" : L"") + std::to_wstring(r + 1);
        field_.text.replace(a, z - a, n);
        field_.caret = field_.anchor = a + n.size();
        pickAt_ = std::wstring::npos;
        typed_ = true;
        Invalidate();
    }
    bool OnChar(wchar_t ch) override {
        if (!book_ || ch < 32 || ch == 127) return false;
        bool changed = false;
        if (TextField* f = Focused()) {
            f->Char(ch, &changed);
            if (changed && focus_ == Focus::Find) Search(true);
            Invalidate();
            return true;
        }
        if (GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0) return false;
        if (!editing_) { Begin(L"", true, false); if (!editing_) return true; }
        field_.Char(ch, &changed);
        typed_ = true;
        pickAt_ = std::wstring::npos;
        Invalidate();
        return true;
    }

    // ------------------------------------------------------------------ mouse
    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!book_) return false;
        const bool shift = (wp & MK_SHIFT) != 0, held = (wp & MK_LBUTTON) != 0;
        if (msg == WM_MOUSEMOVE && held && drags_) { drags_->MouseAt(pt, false, true); Invalidate(); return true; }
        if (msg == WM_LBUTTONUP) drags_ = nullptr;
        if (msg == WM_MOUSEMOVE && picking_) { if (!held) picking_ = false; else { PickRef(pickFrom_, CellAt(pt)); return true; } }
        if (msg == WM_LBUTTONUP && picking_) { picking_ = false; return true; }
        if (filling_) {
            if (msg == WM_MOUSEMOVE) { FillTo(pt); return true; }
            if (msg == WM_LBUTTONUP) { filling_ = false; FillNow(Sel(), fillTo_, true); return true; }
        }
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
            const bool dbl = msg == WM_LBUTTONDBLCLK;
            auto into = [&](TextField& f) { if (dbl) f.SelectAll(); else { f.MouseAt(pt, true, shift); drags_ = &f; } Invalidate(); return true; };
            if (editing_ && ui::InRect(box_, pt)) { pickAt_ = std::wstring::npos; typed_ = false; if (field_.text != was_) typed_ = true; return into(field_); }
            if (pt.y < BarH()) {
                if (pt.y < kBarH) {
                    if (pt.x >= entry_.left) { if (!editing_) BeginEdit(true); else { inBar_ = true; Invalidate(); } return true; }
                    if (focus_ == Focus::Address) return into(address_);
                    if (!Finish()) return true;
                    address_.Set(Grid::Address());
                    address_.SelectAll();
                    FocusOn(Focus::Address);
                    return true;
                }
                if (!Finish()) return true;
                if (ui::InRect(findBox_, pt)) { FocusOn(Focus::Find); return into(find_); }
                if (ui::InRect(replaceBox_, pt)) { FocusOn(Focus::Replace); return into(replace_); }
                return true;
            }
            const bool cells = pt.y >= Top() && pt.y < Bottom() && pt.x >= numW_ && !BarAt(pt);
            if (editing_ && cells && CanPick()) { pickFrom_ = CellAt(pt); picking_ = true; PickRef(pickFrom_, pickFrom_); return true; }
            if (editing_ && (cells || (pt.y >= BarH() && pt.y < Top()) || (pt.x < numW_ && pt.y < Bottom())) && !Finish()) return true;
            FocusOn(Focus::None);
            if (handle_.right > handle_.left && pt.x >= handle_.left - 3 && pt.x <= handle_.right + 3 && pt.y >= handle_.top - 3 && pt.y <= handle_.bottom + 3 && !dbl) { filling_ = true; fillTo_ = Sel(); return true; }
            if (dbl && cells) { BeginEdit(false); return true; }
        }
        if (msg == WM_RBUTTONDOWN) { if (!Finish()) return true; GridMouse(msg, pt, wp); PickHeads(pt); return true; }
        if (msg == WM_RBUTTONUP) { if (pt.y >= BarH() && pt.y < Bottom()) Context(); return true; }
        return GridMouse(msg, pt, wp);
    }
    void PickHeads(D2D1_POINT_2F pt) {   // a right click on a letter or number means that column or row
        const RangeOf q = Sel();
        if (pt.y >= BarH() && pt.y < Top() && pt.x >= numW_) { const int c = ColAt(X0(pt.x) + pt.x - numW_); if (mode_ != Mode::Cols || c < q.c0 || c > q.c1) Pick({0, c}, false, Mode::Cols); }
        else if (pt.x < numW_ && pt.y >= Top() && pt.y < Bottom()) { const int r = RowAt(Y0(pt.y) + pt.y - Top()); if (mode_ != Mode::Rows || r < q.r0 || r > q.r1) Pick({r, 0}, false, Mode::Rows); }
        drag_ = Drag::None;
    }
    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
        if (!book_) return nullptr;
        if (editing_ && ui::InRect(box_, pt)) return LoadCursorW(nullptr, IDC_IBEAM);
        if (pt.y < BarH()) return LoadCursorW(nullptr, IDC_IBEAM);
        if (filling_ || (handle_.right > handle_.left && pt.x >= handle_.left - 3 && pt.x <= handle_.right + 3 && pt.y >= handle_.top - 3 && pt.y <= handle_.bottom + 3)) return LoadCursorW(nullptr, IDC_CROSS);
        return GridCursor(pt);
    }
    void FillTo(D2D1_POINT_2F pt) {
        const Cur c = CellAt(pt);
        const RangeOf q = Sel();
        fillTo_ = q;
        const int down = c.r > q.r1 ? c.r - q.r1 : c.r < q.r0 ? c.r - q.r0 : 0, right = c.c > q.c1 ? c.c - q.c1 : c.c < q.c0 ? c.c - q.c0 : 0;
        if (std::abs(down) >= std::abs(right)) { if (down > 0) fillTo_.r1 = c.r; else if (down < 0) fillTo_.r0 = c.r; }
        else if (right > 0) fillTo_.c1 = c.c; else fillTo_.c0 = c.c;
        Invalidate();
    }
    void FillNow(const RangeOf& from, const RangeOf& to, bool series) {
        if (from.r0 == to.r0 && from.r1 == to.r1 && from.c0 == to.c0 && from.c1 == to.c1) { Invalidate(); return; }
        const auto wants = m_->Fill(sheet_, from, to, series);
        if (wants.empty()) { Note(L"That is too many cells at once.", true); return; }
        if (Take(m_->Change(wants), L"Fill")) { anc_ = {to.r0, to.c0}; act_ = {to.r1, to.c1}; mode_ = Mode::Cells; Changed(); }
    }
    void FillSelection(bool down) {   // Ctrl+D, Ctrl+R: the first row or column into the others
        RangeOf q = Used(Sel()), from = q;
        if (down) { if (q.r0 == q.r1) { if (!q.r0) return; from.r0 = from.r1 = q.r0 - 1; q.r0 = from.r0; } else from.r1 = from.r0; }
        else { if (q.c0 == q.c1) { if (!q.c0) return; from.c0 = from.c1 = q.c0 - 1; q.c0 = from.c0; } else from.c1 = from.c0; }
        const auto wants = m_->Fill(sheet_, from, q, false);
        if (wants.empty()) return;
        const Cur a = act_, n = anc_;
        if (Take(m_->Change(wants), down ? L"Fill down" : L"Fill right")) { act_ = a; anc_ = n; Changed(); }
    }

    // ------------------------------------------------------------------ the menu
    void Context() {
        enum : UINT { Cut = 1, Copy, PasteId, ClearId, RowAbove, RowBelow, RowGone, ColLeft, ColRight, ColGone, MergeId, SplitId, LinkId };
        const RangeOf q = Sel();
        const bool can = !Blocked();
        const int rows = q.r1 - q.r0 + 1, cols = q.c1 - q.c0 + 1;
        const std::wstring rn = rows == 1 ? L"row" : Format(L"%d rows", rows), cn = cols == 1 ? L"column" : Format(L"%d columns", cols);
        Menu m;
        m.Add(Cut, L"Cut", L"Ctrl+X", can);
        m.Add(Copy, L"Copy", L"Ctrl+C");
        m.Add(PasteId, L"Paste", L"Ctrl+V", can);
        m.Add(ClearId, L"Clear", L"Delete", can);
        if (mode_ != Mode::Cols) {
            m.Separator();
            m.Add(RowAbove, L"Insert " + rn + L" above", nullptr, can);
            m.Add(RowBelow, L"Insert " + rn + L" below", nullptr, can);
            m.Add(RowGone, L"Delete " + rn, nullptr, can);
        }
        if (mode_ != Mode::Rows) {
            m.Separator();
            m.Add(ColLeft, L"Insert " + cn + L" on the left", nullptr, can);
            m.Add(ColRight, L"Insert " + cn + L" on the right", nullptr, can);
            m.Add(ColGone, L"Delete " + cn, nullptr, can);
        }
        if (mode_ == Mode::Cells) {
            m.Separator();
            m.Add(MergeId, L"Merge cells", nullptr, can && (rows > 1 || cols > 1));
            m.Add(SplitId, L"Unmerge cells", nullptr, can);
        }
        const std::wstring link = LinkOf(Main());
        if (!link.empty()) { m.Separator(); m.Add(LinkId, L"Copy link"); }
        POINT sp;
        GetCursorPos(&sp);
        switch (m.Show(Hwnd(), sp)) {
        case Cut: CopyCells(true); break;
        case Copy: CopyCells(false); break;
        case PasteId: Paste(); break;
        case ClearId: Clear(L"Clear"); break;
        case RowAbove: Rows(true, true, q.r0, rows); break;
        case RowBelow: Rows(true, true, q.r1 + 1, rows); break;
        case RowGone: Rows(true, false, q.r0, rows); break;
        case ColLeft: Rows(false, true, q.c0, cols); break;
        case ColRight: Rows(false, true, q.c1 + 1, cols); break;
        case ColGone: Rows(false, false, q.c0, cols); break;
        case MergeId: Take(m_->Merge(sheet_, q, true), L"Merge cells"); break;
        case SplitId: Take(m_->Merge(sheet_, q, false), L"Unmerge cells"); break;
        case LinkId: CopyToClipboard(Hwnd(), link); break;
        }
        Invalidate();
    }
    void Rows(bool rows, bool insert, int at, int count) {
        if (!Finish()) return;
        count = std::min(count, rows ? 100000 : 2000);
        const wchar_t* what = rows ? (count == 1 ? L"row" : L"rows") : (count == 1 ? L"column" : L"columns");
        const std::wstring label = (insert ? L"Insert " : L"Delete ") + (count == 1 ? std::wstring() : std::to_wstring(count) + L" ") + what;
        const Cur a = act_, n = anc_;
        if (Take(m_->Apply({sheet_, rows, insert, at, count}), label)) { act_ = Within(a); anc_ = Within(n); Changed(); }
    }

    // ------------------------------------------------------------------ copy, paste, clear, look
    RangeOf Used(RangeOf q) const {   // a whole column means as far as there is something
        if (mode_ == Mode::Cols || q.r1 - q.r0 > 200000) q.r1 = std::min(q.r1, std::max(q.r0, book_->sheet.rows - 1));
        if (mode_ == Mode::Rows) q.c1 = std::min(q.c1, std::max(q.c0, book_->sheet.cols - 1));
        return q;
    }
    static size_t Count(const RangeOf& q) { return size_t(q.r1 - q.r0 + 1) * size_t(q.c1 - q.c0 + 1); }
    void Clear(const wchar_t* label) {
        const RangeOf q = Sel();
        std::vector<Want> wants;
        const Sheet& s = book_->sheet;
        for (int r = q.r0; r <= std::min(q.r1, s.rows - 1); ++r) for (auto c = s.RowBegin(r); c != s.RowEnd(r); ++c)
            if (c->col >= q.c0 && c->col <= q.c1 && (c->kind != Cell::Empty || c->formula)) wants.push_back({sheet_, r, c->col, Typed{}, -1, {}});
        if (wants.size() > SheetModel::kTouch) { Note(L"That is too many cells at once.", true); return; }
        const Cur a = act_, n = anc_;
        const Mode m = mode_;
        if (Take(m_->Change(wants), label)) { act_ = a; anc_ = n; mode_ = m; Changed(); }
    }
    void CopyCells(bool cut) {
        const RangeOf q = Used(Sel());
        if (Count(q) > SheetModel::kTouch) { Note(L"That is too many cells at once.", true); return; }
        const std::wstring t = SelectionText();
        if (!CopyToClipboard(Hwnd(), t)) { Note(L"The clipboard is busy. Try again.", true); return; }
        clip_ = {true, cut, sheet_, q, m_->Copy(sheet_, q), ClipboardText(Hwnd())};
        if (cut) { Clear(L"Cut"); clip_.on = true; clip_.on = false; }
        Invalidate();
    }
    void Paste() {
        const std::wstring t = ClipboardText(Hwnd());
        const RangeOf q = Sel();
        std::vector<Want> wants;
        int h = 0, w = 0;
        bool cut = false;
        if (!clip_.cells.empty() && t == clip_.text) {   // our own cells: formulas and looks come along
            h = clip_.at.r1 - clip_.at.r0 + 1; w = clip_.at.c1 - clip_.at.c0 + 1;
            const int th = (q.r1 - q.r0 + 1) % h ? h : q.r1 - q.r0 + 1, tw = (q.c1 - q.c0 + 1) % w ? w : q.c1 - q.c0 + 1;
            if (size_t(th) * size_t(tw) > SheetModel::kTouch) { Note(L"That is too many cells at once.", true); return; }
            for (int r = 0; r < th; ++r) for (int c = 0; c < tw; ++c) {
                const auto& p = clip_.cells[size_t((r % h) * w + c % w)];
                Want n{sheet_, q.r0 + r, q.c0 + c, p.what, p.base, p.look};
                if (!p.what.formula.empty() && !clip_.cut) n.what->formula = zipw::FromUtf8(ShiftFormula(zipw::ToUtf8(p.what.formula), n.r - (clip_.at.r0 + r % h), n.c - (clip_.at.c0 + c % w)));
                wants.push_back(std::move(n));
            }
            h = th; w = tw;
        } else {
            if (t.empty()) { Note(L"There is no text to paste."); return; }
            const auto grid = Split(t);
            size_t many = 0;
            for (auto& r : grid) { many += r.size(); w = std::max(w, int(r.size())); }
            h = int(grid.size());
            const bool one = h == 1 && w == 1;
            const RangeOf to = one ? Used(q) : RangeOf{q.r0, q.c0, q.r0 + h - 1, q.c0 + w - 1};
            if (many > SheetModel::kTouch || Count(to) > 4 * SheetModel::kTouch) { Note(L"That is too many cells at once.", true); return; }
            for (int r = to.r0; r <= to.r1; ++r) for (int c = to.c0; c <= to.c1; ++c) {
                const auto& row = grid[one ? 0 : size_t(r - to.r0)];
                const size_t k = one ? 0 : size_t(c - to.c0);
                if (k >= row.size()) continue;
                cut = cut || row[k].size() > 32767;
                const Cell* x = book_->sheet.At(r, c);
                Typed v = ReadTyped(row[k], x ? StyleOf(*x).format : L"", book_->date1904);
                if (!v.formula.empty() && (!Spills(v.formula).empty() || !m_->Check(sheet_, r, c, v.formula).empty())) { v = {}; v.kind = Cell::Text; v.text = row[k]; }
                wants.push_back({sheet_, r, c, v, -1, {}});
            }
            if (one) { h = to.r1 - to.r0 + 1; w = to.c1 - to.c0 + 1; }
        }
        const bool keep = clip_.on;
        if (Take(m_->Change(wants), L"Paste")) { anc_ = Within({q.r0, q.c0}); act_ = Within({q.r0 + h - 1, q.c0 + w - 1}); mode_ = Mode::Cells; clip_.on = keep; Changed(); }
        if (cut) Note(kCellFull, true);
    }
    static constexpr wchar_t kCellFull[] = L"A cell holds 32,767 characters. The rest was left out.";
    static std::vector<std::vector<std::wstring>> Split(const std::wstring& t) {   // tabs and lines; quotes around cells with either
        std::vector<std::vector<std::wstring>> v{{L""}};
        for (size_t i = 0; i < t.size(); ++i) {
            const wchar_t c = t[i];
            std::wstring& at = v.back().back();
            if (c == L'"' && at.empty()) {
                std::wstring in;
                size_t k = i + 1;
                bool closed = false;
                for (; k < t.size(); ++k) { if (t[k] != L'"') { if (t[k] != L'\r') in += t[k]; continue; } if (k + 1 < t.size() && t[k + 1] == L'"') { in += L'"'; ++k; continue; } closed = true; break; }
                const bool ends = closed && (k + 1 == t.size() || t[k + 1] == L'\t' || t[k + 1] == L'\n' || t[k + 1] == L'\r');
                if (ends && in.find_first_of(L"\t\n\"") != in.npos) { at = in; i = k; continue; }
            }
            if (c == L'\t') v.back().push_back(L"");
            else if (c == L'\n') v.push_back({L""});
            else if (c != L'\r') at += c;
        }
        if (v.size() > 1 && v.back().size() == 1 && v.back()[0].empty()) v.pop_back();
        return v;
    }
    void Restyle(const Look& look, const std::wstring& label) {
        if (!Finish()) return;
        const RangeOf q = Used(Sel());
        if (Count(q) > SheetModel::kTouch) { Note(L"That is too many cells at once.", true); return; }
        std::vector<Want> wants;
        for (int r = q.r0; r <= q.r1; ++r) for (int c = q.c0; c <= q.c1; ++c) wants.push_back({sheet_, r, c, std::nullopt, -1, look});
        const Cur a = act_, n = anc_;
        const Mode m = mode_;
        if (Take(m_->Change(wants), label)) { act_ = a; anc_ = n; mode_ = m; Changed(); }
    }
    Style Now() const {
        const Cell* c = book_->sheet.At(Main().r, Main().c);
        if (c) return StyleOf(*c);
        int base = 0;
        Look look;
        m_->Origin(sheet_, Main().r, Main().c, base, look);
        return book_->styles[size_t(base) < book_->styles.size() ? size_t(base) : 0];
    }
    void Toggle(uint32_t what) {
        const Style s = Now();
        const bool on = what == Look::Bold ? s.bold : what == Look::Italic ? s.italic : what == Look::Underline ? s.underline : what == Look::Strike ? s.strike : s.wrap;
        Look l;
        l.has = what;
        l.on = on ? 0 : what;
        Restyle(l, what == Look::Bold ? L"Bold" : what == Look::Italic ? L"Italic" : what == Look::Underline ? L"Underline" : what == Look::Strike ? L"Strikethrough" : L"Wrap text");
    }

    // ------------------------------------------------------------------ find and replace
    static bool Word(wchar_t c) { return iswalnum(c) || c == L'_'; }
    // Every place of the words in one text.
    std::vector<size_t> Places(const std::wstring& t) const {
        std::vector<size_t> v;
        std::wstring a = t, q = find_.text;
        if (q.empty()) return v;
        if (!matchCase_) { a = ToLower(a); q = ToLower(q); }
        for (size_t p = 0; (p = a.find(q, p)) != a.npos; p += q.size()) if (!whole_ || ((p == 0 || !Word(a[p - 1])) && (p + q.size() >= a.size() || !Word(a[p + q.size()])))) v.push_back(p);
        return v;
    }
    void Search(bool jump) {
        hits_.clear();
        hit_ = -1;
        if (CurrentTool() == kFindTool && !find_.text.empty() && m_) {
            for (size_t i = 0; i < m_->Sheets().size() && hits_.size() < 100000; ++i) {
                if (book_->hidden[i] || (thisSheet_ && int(i) != sheet_)) continue;
                const Book& b = *m_->Sheets()[i];
                for (int r = 0; r < b.sheet.rows; ++r) for (auto c = b.sheet.RowBegin(r); c != b.sheet.RowEnd(r); ++c) {
                    if (c->kind == Cell::Empty && !c->formula) continue;
                    if (!Places(b.Shown(*c)).empty() || (c->formula && !Places(PlainFormula(b.Text(c->formula))).empty())) hits_.push_back({int(i), r, c->col});
                }
            }
            for (size_t i = 0; i < hits_.size() && hit_ < 0; ++i) if (std::tie(hits_[i].sheet, hits_[i].r, hits_[i].c) >= std::tie(sheet_, act_.r, act_.c)) hit_ = int(i);
            if (hit_ < 0 && !hits_.empty()) hit_ = 0;
            if (jump && hit_ >= 0) ShowHit();
        }
        Highlights();
        if (CurrentTool() == kFindTool) RebuildPanel();
        Invalidate();
    }
    void Highlights() {
        matches_.clear();
        cur_ = -1;
        for (size_t i = 0; i < hits_.size(); ++i) if (hits_[i].sheet == sheet_) { if (int(i) == hit_) cur_ = int(matches_.size()); matches_.push_back({hits_[i].r, uint32_t(hits_[i].c), 1}); }
    }
    void ShowHit() {
        const Focus f = focus_;
        const Hit h = hits_[size_t(hit_)];
        Goto(h.sheet, h.r, h.c);
        focus_ = f;
        Highlights();
        RebuildPanel();
        Invalidate();
    }
    void StepHit(int d) {
        if (hits_.empty()) { if (!find_.text.empty()) NoteInfo(L"Nothing found."); return; }
        const int n = int(hits_.size());
        const Hit h = hits_[size_t(hit_)];
        if (h.sheet == sheet_ && h.r == act_.r && h.c == act_.c) hit_ = ((hit_ + d) % n + n) % n;
        ShowHit();
    }
    std::wstring FindState() const { return find_.text.empty() ? L"" : hits_.empty() ? L"Nothing found" : Format(L"%d of %zu cell%s", hit_ + 1, hits_.size(), hits_.size() == 1 ? L"" : L"s"); }
    // The same cell with the words replaced. Results of formulas aren't text one could change.
    bool Replaced(const Hit& h, Want& w) const {
        const Book& b = *m_->Sheets()[size_t(h.sheet)];
        const Cell* c = b.sheet.At(h.r, h.c);
        if (!c) return false;
        const std::wstring old = c->formula ? PlainFormula(b.Text(c->formula)) : c->kind == Cell::Text ? b.Text(c->text) : TypedText(b, c);
        const auto at = Places(old);
        if (at.empty()) return false;
        std::wstring t;
        size_t p = 0;
        for (size_t k : at) { t.append(old, p, k - p); t += replace_.text; p = k + find_.text.size(); }
        t.append(old, p);
        Typed v;
        if (c->kind == Cell::Text && !c->formula) { v.kind = t.empty() ? Cell::Empty : Cell::Text; v.text = t; }   // words stay words, also "12"
        else {
            v = ReadTyped(t, b.styles[c->style < b.styles.size() ? c->style : 0].format, b.date1904);
            if (c->formula && (v.formula.empty() || !Spills(v.formula).empty())) return false;
        }
        w = {h.sheet, h.r, h.c, v, -1, {}};
        return true;
    }
    void ReplaceOne() {
        if (hits_.empty()) { StepHit(1); return; }
        const Hit h = hits_[size_t(hit_)];
        if (h.sheet != sheet_ || h.r != act_.r || h.c != act_.c) { ShowHit(); return; }
        Want w;
        if (!Replaced(h, w)) { Note(L"This is the result of a formula. Change the formula or the cells it uses."); StepHit(1); return; }
        if (!w.what->formula.empty()) if (const auto why = m_->Check(h.sheet, h.r, h.c, w.what->formula); !why.empty()) { Note(why, true); return; }
        const Focus f = focus_;
        if (Take(m_->Change({w}), L"Replace")) { focus_ = f; if (!hits_.empty() && hits_[size_t(hit_)].r == act_.r && hits_[size_t(hit_)].c == act_.c && hits_[size_t(hit_)].sheet == sheet_) StepHit(1); else if (!hits_.empty()) ShowHit(); }
    }
    void ReplaceAll() {
        std::vector<Want> wants;
        size_t left = 0;
        for (auto& h : hits_) {
            Want w;
            if (!Replaced(h, w) || (!w.what->formula.empty() && !m_->Check(h.sheet, h.r, h.c, w.what->formula).empty())) { ++left; continue; }
            wants.push_back(std::move(w));
        }
        if (wants.empty()) { Note(hits_.empty() ? L"Nothing found." : L"Only results of formulas match. Change the formulas or the cells they use."); return; }
        if (wants.size() > SheetModel::kTouch) { Note(L"That is too many cells at once.", true); return; }
        const size_t n = wants.size();
        Step s = m_->Change(wants);
        const size_t skipped = s.skipped;
        if (Take(std::move(s), L"Replace all")) Note(Format(L"Changed %zu cell%s", n - skipped, n - skipped == 1 ? L"" : L"s") + (left + skipped ? Format(L", left %zu as they were (results of formulas or protected)", left + skipped) : L"") + L".");
    }

    // ------------------------------------------------------------------ the panel
    std::wstring PanelTitle() override {
        switch (CurrentTool()) {
        case kFormatCells: return L"Format cells";
        case kStructure: return L"Rows and columns";
        case kFindTool: return L"Find and replace";
        case kDetails: return L"Workbook";
        default: return L"Sheet";
        }
    }
    void PanelFor() {   // rebuilt only when it would say something else
        if (!book_ || (CurrentTool() != kFormatCells && CurrentTool() != kStructure)) return;
        const Style s = Now();
        const RangeOf q = Sel();
        const std::wstring now = Format(L"%d%d%d%d%d|%d|%x|%x|%s|%d|%d|%zu|%g", s.bold, s.italic, s.underline, s.strike, s.wrap, s.align, s.fill, s.color, s.format.c_str(), q.r0 != q.r1 || q.c0 != q.c1, Blocked(), m_->StaleCount(), s.size);
        if (now == panel_) return;
        panel_ = now;
        RebuildPanel();
    }
    static std::vector<std::pair<std::wstring, std::wstring>> Formats() {
        wchar_t money[16] = L"$";
        GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SCURRENCY, money, 16);
        const std::wstring m = std::wstring(L"\"") + money + L"\"";
        return {{L"General", L""}, {L"Number, 1234", L"0"}, {L"Number, 1234.50", L"0.00"}, {L"Thousands, 1,234", L"#,##0"}, {L"Thousands, 1,234.50", L"#,##0.00"},
                {L"Money", m + L"#,##0.00"}, {L"Percent, 12%", L"0%"}, {L"Percent, 12.5%", L"0.0%"}, {L"Date", BuiltinFormat(14)}, {L"Date, 5 Jan 2027", L"d mmm yyyy"},
                {L"Time", L"h:mm"}, {L"Date and time", BuiltinFormat(22)}, {L"Scientific", L"0.00E+00"}, {L"Text", L"@"}};
    }
    void BuildPanel(Panel& p) override {
        if (!book_) return;
        if (!m_->File().message.empty()) p.Label(m_->File().message, false);
        else if (book_->sheet.locked) p.Label(L"This sheet is protected. It can only be read here.", false);
        if (CurrentTool() == kFindTool) { FindPanel(p); return; }
        if (CurrentTool() == kDetails) { DetailsPanel(p); return; }
        // No permanent inspector while working in the grid. Keep document
        // warnings visible even when no formatting commands can be applied.
        if (CurrentTool() != kFormatCells && CurrentTool() != kStructure) return;
        p.Buttons({{0, L"Back to cells", [this] { SetTool(kCells); }}});
        p.Label(book_->names[size_t(sheet_)], false);
        if (Blocked()) return;
        if (CurrentTool() == kFormatCells) {
            const Style s = Now();
            p.Buttons({{0, L"Bold", [this] { Toggle(Look::Bold); }, s.bold}, {0, L"Italic", [this] { Toggle(Look::Italic); }, s.italic}});
            p.Buttons({{0, L"Underline", [this] { Toggle(Look::Underline); }, s.underline}, {0, L"Strike", [this] { Toggle(Look::Strike); }, s.strike}});
            p.Numbers({{L"Text size", s.size, 1, 409, 1, L"pt", [this](double v) { Look l; l.has = Look::Size; l.size = float(v); Restyle(l, L"Text size"); }}});
            p.Segmented(L"Align", {{0, L"Auto"}, {0, L"Left"}, {0, L"Centre"}, {0, L"Right"}}, s.align, [this](int i) { Look l; l.has = Look::Align; l.align = uint8_t(i); Restyle(l, L"Align"); });
            p.Toggle(L"Wrap text", s.wrap, [this](bool on) { Look l; l.has = Look::Wrap; l.on = on ? uint32_t(Look::Wrap) : 0u; Restyle(l, L"Wrap text"); });
            const std::vector<D2D1_COLOR_F> ink{Rgb(0x000000), Rgb(0xC00000), Rgb(0xED7D31), Rgb(0x548235), Rgb(0x2F75B5), Rgb(0x7030A0), Rgb(0xFFFFFF)};
            const std::vector<D2D1_COLOR_F> paint{Rgb(0xFFF2CC), Rgb(0xFFFF00), Rgb(0xF8CBAD), Rgb(0xC6E0B4), Rgb(0xBDD7EE), Rgb(0xD9D2E9), Rgb(0xD9D9D9)};
            p.Swatches(L"Text colour", ink, Rgb(s.color == kNone ? 0 : s.color), [this](D2D1_COLOR_F c, bool final) { if (final) { Look l; l.has = Look::Color; l.color = ToRgb(c); Restyle(l, L"Text colour"); } });
            p.Swatches(L"Fill colour", paint, s.fill == kNone ? D2D1::ColorF(0, 0.f) : Rgb(s.fill), [this](D2D1_COLOR_F c, bool final) { if (final) { Look l; l.has = Look::Fill; l.fill = ToRgb(c); Restyle(l, L"Fill colour"); } });
            p.Buttons({{0, L"No fill", [this] { Look l; l.has = Look::Fill; l.fill = kNone; Restyle(l, L"No fill"); }, false, s.fill != kNone},
                       {0, L"Borders", [this] { const bool on = Now().edgeW[0] && Now().edgeW[2]; Look l; l.has = Look::Border; l.on = on ? 0u : uint32_t(Look::Border); Restyle(l, on ? L"No borders" : L"Borders"); }, s.edgeW[0] && s.edgeW[2]}});
            auto formats = Formats();
            std::vector<std::wstring> names;
            int at = -1;
            const std::wstring now = s.format == L"General" ? L"" : s.format;
            for (size_t i = 0; i < formats.size(); ++i) { names.push_back(formats[i].first); if (at < 0 && formats[i].second == now) at = int(i); }
            if (at < 0) { at = int(names.size()); names.push_back(L"Custom, " + now.substr(0, 40)); formats.push_back({L"", now}); }
            p.Dropdown(L"Number format", names, at, [this, formats](int i) { Look l; l.has = Look::Format; l.format = formats.at(size_t(i)).second; Restyle(l, L"Number format"); });
        } else {
            p.Label(L"Changes apply to the selected rows or columns on this sheet.");
            p.Buttons({{0, L"Insert row", [this] { const RangeOf q = Sel(); Rows(true, true, q.r0, mode_ == Mode::Cols ? 1 : q.r1 - q.r0 + 1); }}, {0, L"Delete row", [this] { const RangeOf q = Sel(); Rows(true, false, q.r0, mode_ == Mode::Cols ? 1 : q.r1 - q.r0 + 1); }}});
            p.Buttons({{0, L"Insert column", [this] { const RangeOf q = Sel(); Rows(false, true, q.c0, mode_ == Mode::Rows ? 1 : q.c1 - q.c0 + 1); }}, {0, L"Delete column", [this] { const RangeOf q = Sel(); Rows(false, false, q.c0, mode_ == Mode::Rows ? 1 : q.c1 - q.c0 + 1); }}});
        }
        if (const size_t n = m_->StaleCount()) {
            p.Section(Format(L"%zu result%s for Excel", n, n == 1 ? L"" : L"s"));
            p.Label(L"These formulas use something Pluto doesn't calculate. They are marked in the corner, keep their last value, and Excel works them out when it opens the file.");
        }
        if (!book_->cut.empty()) p.Label(L"Not shown here, kept in the file: " + book_->cut + L".");
    }
    void FindPanel(Panel& p) {
        p.Toggle(L"Match case", matchCase_, [this](bool on) { matchCase_ = on; Search(false); });
        p.Toggle(L"Whole words", whole_, [this](bool on) { whole_ = on; Search(false); });
        p.Toggle(L"This sheet only", thisSheet_, [this](bool on) { thisSheet_ = on; Search(false); });
        if (find_.text.empty()) { p.Label(L"Type what to look for above the cells. It is searched in what the cells show and in formulas."); return; }
        p.Label(FindState(), false);
        p.Buttons({{ui::Icon::Prev, L"Previous", [this] { StepHit(-1); }, false, !hits_.empty()}, {ui::Icon::Next, L"Next", [this] { StepHit(1); }, false, !hits_.empty()}});
        if (m_->File().readOnly) return;
        p.Buttons({{0, L"Replace this", [this] { ReplaceOne(); }, true, !hits_.empty()}});
        p.Buttons({{0, Format(L"Replace all (%zu)", hits_.size()), [this] { ReplaceAll(); }, false, !hits_.empty()}});
    }
    void DetailsPanel(Panel& p) {
        if (!m_->File().readOnly) {
            for (int i = 0; i < 6; ++i) p.TextBox(kProp[i], m_->props[i], [this, i](const std::wstring& v) { SetProp(i, v); });
            p.Section(L"Privacy");
            p.Buttons({{0, L"Clear personal info", [this] { ClearPersonal(); }, false, !m_->clearPersonal || !m_->props[2].empty()}});
            if (m_->clearPersonal) p.Label(L"Author and \"last modified by\" are removed when you save.");
        }
        p.Section(L"Charts, pivot tables, macros");
        p.Label(L"They stay in the file as they are. Use Excel to change them.");
        p.Buttons({{ui::Icon::Open, L"Open in default app", [this] { OpenOriginal(); }}});
    }
    void SetProp(int i, const std::wstring& v) {
        const std::wstring old = m_->props[i];
        if (old == v || m_->File().readOnly) return;
        m_->props[i] = v;
        PushUndo(kProp[i], [this, i, old] { m_->props[i] = old; }, [this, i, v] { m_->props[i] = v; });
    }
    void ClearPersonal() {
        const std::wstring author = m_->props[2];
        const bool before = m_->clearPersonal;
        auto now = [this] { m_->props[2].clear(); m_->clearPersonal = true; };
        now();
        PushUndo(L"Clear personal info", [this, author, before] { m_->props[2] = author; m_->clearPersonal = before; }, now);
        RebuildPanel();
    }
    void OpenOriginal() {
        if (TestMode() || JobRunning()) return;
        RunJob(L"Opening workbook", [path = Path()](Job&, std::wstring& err) {
            SHELLEXECUTEINFOW se{sizeof(se)};
            se.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
            se.lpVerb = L"open";
            se.lpFile = path.c_str();
            se.nShow = SW_SHOWNORMAL;
            if (ShellExecuteExW(&se)) return true;
            err = L"Choose a default app for workbooks in Windows.";
            return false;
        }, [this](bool ok, bool, const std::wstring& err) { if (!ok) Note(err, true); }, JobFlags::NoCancel);
    }
    void Scaled(int z) { Zoom(z); Buttons(); }
    void Buttons() {
        SetStatusButtons({{ui::Icon::ZoomOut, L"Zoom out", [this] { Scaled(zoom_ - 1); }, L"", true}, {0, L"100%", [this] { Scaled(0); }, Format(L"%.0f%%", Z() * 100), true}, {ui::Icon::ZoomIn, L"Zoom in", [this] { Scaled(zoom_ + 1); }, L"", true}});
    }
    std::wstring ContentText() override {
        if (!book_) return {};
        const Cell* c = book_->sheet.At(Main().r, Main().c);
        std::wstring s = Address() + L", ", v = editing_ ? field_.text : c ? OneLine(book_->Shown(*c)) : L"";
        s += v.empty() ? L"empty" : v;
        if (!editing_ && c && c->formula) s += L", formula " + OneLine(TypedText(*book_, c));
        return s;
    }
    std::wstring StatusText() override {
        if (!book_) return {};
        const Sheet& s = book_->sheet;
        return (editing_ ? L"Editing " : L"") + Address() + L"  ·  " + book_->names[size_t(sheet_)] +
               (m_->StaleCount() ? Format(L"  ·  %zu pending in Excel", m_->StaleCount()) : L"") +
               Format(L"  ·  %d row%s × %d column%s", s.rows, s.rows == 1 ? L"" : L"s", s.cols, s.cols == 1 ? L"" : L"s");
    }
    void Address(const std::wstring& typed) {   // the box on the left: go there
        std::wstring t = typed;
        int sheet = sheet_;
        if (const size_t b = t.rfind(L'!'); b != t.npos) {
            std::wstring n = t.substr(0, b);
            if (n.size() > 1 && n.front() == L'\'' && n.back() == L'\'') n = n.substr(1, n.size() - 2);
            sheet = -1;
            for (size_t i = 0; i < book_->names.size(); ++i) if (!book_->hidden[i] && !_wcsicmp(book_->names[i].c_str(), n.c_str())) sheet = int(i);
            t = t.substr(b + 1);
        }
        const size_t c = t.find(L':');
        int r0 = 0, c0 = 0, r1 = 0, c1 = 0;
        if (sheet < 0 || !ParseRef(zipw::ToUtf8(t.substr(0, c)), r0, c0) || (c != t.npos && !ParseRef(zipw::ToUtf8(t.substr(c + 1)), r1, c1))) { Note(L"Type a cell, such as B12."); return; }
        Goto(sheet, r0, c0);
        if (c != t.npos) { act_ = Within({r1, c1}); Changed(); }
    }
    using Grid::Address;

    // ------------------------------------------------------------------ saving
    std::vector<SaveFormat> SaveFormats() override {
        std::wstring up = ext_;
        for (auto& c : up) c = wchar_t(towupper(c));
        return {{up + L" workbook (same type)", ext_}, {L"This sheet as CSV", L"csv"}, {L"Plain text", L"txt"}};
    }
    int FormatForExt(const std::wstring& e) override { return failed_ ? -1 : e == L"csv" ? 1 : e == L"txt" ? 2 : e == ext_ ? 0 : -1; }
    bool NewCopyOnly() const override { return m_ && m_->File().copyOnly; }
    const wchar_t* SaveBlockedReason() const override {
        if (failed_) return L"Could not open this workbook.";
        return m_ && m_->File().readOnly ? (m_->File().damaged ? L"Damaged document. Repair it in Excel first." : L"Protected document. Use Excel to edit.") : nullptr;
    }
    bool CommitTyping() override { return Finish(); }   // a formula that isn't finished stays open
    bool RetainSourceAfterCopy(const SaveRequest& r) const override { return r.format != 0; }   // CSV and text hold only a part
    std::wstring Words(int i, wchar_t sep) const {
        const Book& b = *m_->Sheets()[size_t(i)];
        std::wstring o;
        for (int r = 0; r < b.sheet.rows; ++r) {
            int at = 0;
            for (auto c = b.sheet.RowBegin(r); c != b.sheet.RowEnd(r); ++c) {
                if (c->kind == Cell::Empty) continue;
                while (at < c->col) { o += sep; ++at; }
                std::wstring t = b.Shown(*c);
                if (sep != L'\t' && t.find_first_of(L"\",\r\n") != t.npos) { for (size_t p = 0; (p = t.find(L'"', p)) != t.npos; p += 2) t.insert(p, 1, L'"'); t = L"\"" + t + L"\""; }
                else if (sep == L'\t') t = OneLine(t);
                o += t;
            }
            o += L"\r\n";
        }
        return o;
    }
    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (!book_ || failed_) { err = L"nothing to save"; return {}; }
        if (auto why = SaveBlockedReason()) { err = why; return {}; }
        if (editing_ && !Finish()) { err = L"finish the formula first"; return {}; }
        if (ExtOf(r.path) != (r.format == 1 ? L"csv" : r.format == 2 ? L"txt" : ext_)) { err = L"choose the original type, CSV or plain text"; return {}; }
        // The shared DocumentSave job excludes input and joins before Close.
        return [this, f = r.format, sheet = sheet_](const std::wstring& tmp, Job& job, std::wstring& e) {
            if (!f) return m_->Save(tmp, job, e);
            std::wstring t;
            if (f == 1) t = Words(sheet, L',');
            else for (size_t i = 0; i < m_->Sheets().size(); ++i) if (!m_->Sheets()[0]->hidden[i]) t += (t.empty() ? L"" : L"\r\n") + m_->Sheets()[0]->names[i] + L"\r\n" + Words(int(i), L'\t');
            return doc::WriteFileBytes(tmp, "\xEF\xBB\xBF" + zipw::ToUtf8(t), e);
        };
    }
    void OnSaved(const SaveRequest&) override { RebuildPanel(); }   // the opened package stays what every save starts from

    // ------------------------------------------------------------------ tests
    D2D1_RECT_F TestArea() override { return target_ && book_ ? RectOf(aim_) : EditorWindow::TestArea(); }
    std::wstring TestCommand(const std::wstring& cmd) override {
        if (!book_) return L"not loaded";
        if (cmd == L"policy") return m_->File().message;
        const size_t eq = cmd.find(L'=');
        const std::wstring k = cmd.substr(0, eq);
        std::wstring v = eq == cmd.npos ? L"" : cmd.substr(eq + 1);
        for (size_t p = 0; (p = v.find(L"\\t", p)) != v.npos; ++p) v.replace(p, 2, L"\t");
        for (size_t p = 0; (p = v.find(L"\\n", p)) != v.npos; ++p) v.replace(p, 2, L"\n");
        auto info = [this] { return Format(L"at %s!%s sheets %zu stale %zu hits %zu", book_->names[size_t(sheet_)].c_str(), Grid::Address().c_str(), book_->names.size(), m_->StaleCount(), hits_.size()); };
        if (k == L"go") { if (editing_) Cancel(); Address(v); return info(); }
        if (k == L"target") {   // clicks and drags are then inside these cells
            RangeOf q{};
            const size_t c = v.find(L':');
            target_ = ParseRef(zipw::ToUtf8(v.substr(0, c)), q.r0, q.c0);
            if (c == v.npos) { q.r1 = q.r0; q.c1 = q.c0; } else target_ = target_ && ParseRef(zipw::ToUtf8(v.substr(c + 1)), q.r1, q.c1);
            aim_ = q;
            return target_ || v.empty() ? L"set" : L"FAIL bad range";
        }
        if (k == L"info") return info();
        if (k == L"cell") {   // cell=A1: value | formula | what one would type | look
            int r = 0, c = 0;
            if (!ParseRef(zipw::ToUtf8(v), r, c)) return L"FAIL bad cell";
            const Cell* x = book_->sheet.At(r, c);
            if (!x) return v + L" = empty";
            const Style& s = StyleOf(*x);
            return v + L" = " + OneLine(book_->Shown(*x)) + L" | " + book_->Text(x->formula) + L" | " + OneLine(TypedText(*book_, x)) +
                   Format(L" |%s%s%s%s fill %06X color %06X align %d format %s%s", s.bold ? L" bold" : L"", s.italic ? L" italic" : L"", s.underline ? L" underline" : L"", s.wrap ? L" wrap" : L"", s.fill & 0xFFFFFF, s.color & 0xFFFFFF, s.align,
                          s.format.c_str(), m_->Stale(sheet_, r, c) ? L" | STALE" : L"");
        }
        if (k == L"rows" || k == L"cols" || k == L"-rows" || k == L"-cols") {
            const auto q = Sel();
            Rows(k.ends_with(L"rows"), k[0] != L'-', k.ends_with(L"rows") ? q.r0 : q.c0, std::max(1, _wtoi(v.c_str())));
            return info();
        }
        if (k == L"enter") { Begin(v, true, false); const bool ok = editing_ && Finish(); if (editing_) Cancel(); return ok ? L"entered" : L"refused"; }
        if (k == L"entry") return editing_ ? L"entry " + OneLine(field_.text) : L"no entry";
        if (k == L"clipboard") { CopyToClipboard(Hwnd(), v); return L"set"; }
        if (k == L"copied") return OneLine(ClipboardText(Hwnd()));
        if (k == L"width") { const float was = ColW(act_.c); sizeWas_ = was; Take(m_->Width(sheet_, act_.c, was, float(_wtof(v.c_str()))), L"Column width"); return info(); }
        if (k == L"merge" || k == L"unmerge") { Take(m_->Merge(sheet_, Sel(), k == L"merge"), L"Merge cells"); return info(); }
        if (k == L"fill") {   // fill=A1:A9, from the selection
            const RangeOf from = Sel();
            RangeOf to{};
            const size_t c = v.find(L':');
            if (c == v.npos || !ParseRef(zipw::ToUtf8(v.substr(0, c)), to.r0, to.c0) || !ParseRef(zipw::ToUtf8(v.substr(c + 1)), to.r1, to.c1)) return L"FAIL bad range";
            FillNow(from, to, true);
            return info();
        }
        if (k == L"format") { Look l; l.has = Look::Format; l.format = v; Restyle(l, L"Number format"); return info(); }
        if (k == L"find") { if (CurrentTool() != kFindTool) SetTool(kFindTool); find_.Set(v); Search(true); return info(); }
        if (k == L"replace") { replace_.Set(v); return L"set"; }
        if (k == L"replace_all") { ReplaceAll(); return info(); }
        if (k == L"results") { std::wstring o; for (size_t i = 0; i < hits_.size() && i < 40; ++i) o += book_->names[size_t(hits_[i].sheet)] + L"!" + CellName(hits_[i].r, hits_[i].c) + L" "; return o; }
        if (k == L"clear_personal") { ClearPersonal(); return info(); }
        if (cmd.starts_with(L"expect:matches=")) { const size_t n = size_t(_wtoi(cmd.c_str() + 15)); return Format(L"%s matches %zu", hits_.size() == n ? L"PASS" : L"FAIL", hits_.size()); }
        for (int i = 0; i < 6; ++i) if (!_wcsicmp(k.c_str(), kProp[i])) { SetProp(i, v); return L"set"; }
        return L"unknown command " + cmd;
    }

private:
    std::shared_ptr<SheetModel> m_;
    std::wstring ext_, panel_;
    bool loaded_ = false, failed_ = false;
    int sheet_ = 0;
    std::vector<View> views_;
    std::optional<Cur> in_;                     // while Enter goes through the selected cells
    bool moving_ = false;
    double tick_ = 0;

    // typing
    bool editing_ = false, typed_ = false, inBar_ = false, picking_ = false;
    Hit at_{0, 0, 0};
    std::wstring was_;
    TextField field_, address_, find_, replace_;
    TextField* drags_ = nullptr;
    Focus focus_ = Focus::None;
    size_t pickAt_ = std::wstring::npos, pickEnd_ = 0;
    Cur pickFrom_;
    D2D1_RECT_F box_{}, entry_{}, findBox_{}, replaceBox_{}, handle_{};

    bool filling_ = false;
    RangeOf fillTo_{};
    struct Clip { bool on = false, cut = false; int sheet = 0; RangeOf at{}; std::vector<SheetModel::Piece> cells; std::wstring text; } clip_;

    bool target_ = false;
    RangeOf aim_{};

    bool matchCase_ = false, whole_ = false, thisSheet_ = false;
    std::vector<Hit> hits_;
    int hit_ = -1;
};

bool MatchSheet(const FileInfo& f) { return !f.isDir && (f.ext == L"xlsx" || f.ext == L"xlsm" || f.ext == L"xltx"); }

} // namespace

void RegisterSheetEditor() {
    RegisterEditor({L"edit.sheet", L"Office", L"xlsx xlsm xltx",
                    L"Edit cells in the grid: type values and formulas (results are recalculated; what Pluto can't calculate is marked and left to Excel), "
                    L"copy, paste and fill, bold, colours, borders and number formats, insert and delete rows and columns, merge cells, column widths, find and replace, "
                    L"document properties, clear personal info. Save the workbook, one sheet as CSV, or plain text. Charts, pictures and everything else are copied unchanged.",
                    MatchSheet, [](const EditorContext& c) { return Launch(std::make_unique<SheetEditor>(), c); }});
}

} // namespace glimpse::edit
