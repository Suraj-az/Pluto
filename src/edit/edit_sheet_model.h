// Pluto - Quick Edit: a workbook while it is edited - its cells, what was changed about them, and every step back (edit_sheet.cpp
// is the window around it, edit_calc the arithmetic, edit_sheet_file the package).
#pragma once
#include "edit/edit_calc.h"
#include "edit/edit_sheet_file.h"
#include <optional>

namespace glimpse::edit {

// What somebody typed, as Excel would take it. format: set when it says how to show the number ("12%", "5 Jan 2027").
struct Typed { fil::sheet::Cell::Kind kind = fil::sheet::Cell::Empty; double num = 0; std::wstring text, formula; std::optional<std::wstring> format; };
Typed ReadTyped(const std::wstring& s, const std::wstring& format, bool date1904);
std::wstring TypedText(const fil::sheet::Book& b, const fil::sheet::Cell* c);   // the other way: what to put into the entry box
std::wstring FileFormula(const std::wstring& typed);                            // =sum(a1) -> =SUM(A1), and the prefixes newer functions have in a file

class SheetModel {
public:
    using Book = fil::sheet::Book;
    using Cell = fil::sheet::Cell;
    using Range = fil::sheet::Range;
    using Look = sheetfile::Look;
    using Mark = sheetfile::Mark;
    using Op = sheetfile::Op;
    static constexpr size_t kMost = 1500000, kTouch = 200000;   // cells of a workbook, and of one change

    struct Piece { int r = 0, c = 0; Typed what; int base = 0; Look look; };             // a copied cell
    struct Want { int sheet = 0, r = 0, c = 0; std::optional<Typed> what; int base = -1; Look look; };   // base: with this style of the file and look

    bool Load(const std::wstring& path, Job& job, std::wstring& err);                    // worker
    bool Save(const std::wstring& tmp, Job& job, std::wstring& err) const;               // worker, nobody edits meanwhile

    const sheetfile::Books& Sheets() const { return books_; }
    const sheetfile::Package& File() const { return file_; }
    int First() const;                                                                    // the first sheet that isn't hidden
    bool Stale(int sheet, int r, int c) const { return engine_.Stale(sheet, r, c); }
    size_t StaleCount() const { return engine_.AllStale().size(); }
    std::wstring Locked(int sheet, int r, int c) const;                                   // why this cell can't be changed, "" = it can
    std::wstring Blocked(const Op& op) const;                                             // the same for rows and columns

    // Each of these makes one step: done at once, undone and redone by the functions it hands out.
    struct Step { std::function<void()> undo, redo; int sheet = 0, r = 0, c = 0; size_t bytes = 0; size_t skipped = 0; std::wstring why; explicit operator bool() const { return bool(undo); } };
    Step Change(const std::vector<Want>& wants);                                          // err in Step::why when nothing was possible
    Step Apply(const Op& op);
    Step Width(int sheet, int col, float was, float now);
    Step Merge(int sheet, const Range& r, bool on);

    std::wstring Check(int sheet, int r, int c, const std::wstring& formula) { return engine_.Check(sheet, r, c, formula); }
    std::vector<Piece> Copy(int sheet, const Range& r) const;
    std::vector<Want> Fill(int sheet, const Range& from, const Range& to, bool series) const;
    void Origin(int sheet, int r, int c, int& base, Look& look) const;                    // the style of the file a cell starts from

    std::wstring props[6], was[6];
    bool clearPersonal = false;
    std::function<void(int sheet)> changed;                                               // UI: this sheet has to be drawn afresh

private:
    struct State { Cell cell; bool there = false, marked = false; int64_t raw = -1; Mark mark; };
    struct CellChange { int sheet, r, c; State was, now; };
    using Stales = std::shared_ptr<std::unordered_set<uint64_t>>;
    struct Cells { std::vector<CellChange> list; Stales staleWas, staleNow; };

    State At(int sheet, int r, int c) const;
    void Write(std::vector<CellChange>& list, bool now);
    void Settle(const std::vector<CellChange>& list, bool now);
    void Calculate(std::vector<CellChange>& list, const std::vector<uint64_t>& keys);
    void Flip(Cells& c, bool now);
    void FitRow(int sheet, int r);
    void Headings(int sheet);
    uint32_t StyleOf(int sheet, uint32_t base, const Look& look);
    int ColStyle(int sheet, int c) const;

    sheetfile::Books books_;
    sheetfile::Package file_;
    calc::Engine engine_;
    std::vector<sheetfile::SheetEdits> edits_;
    std::vector<Op> ops_;
    std::unordered_set<uint64_t> hadFormula_;
    std::vector<std::map<std::pair<uint32_t, Look>, uint32_t>> made_;
};

} // namespace glimpse::edit
