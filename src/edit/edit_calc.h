// Pluto - Quick Edit: recalculates a workbook while it is edited (edit_sheet.cpp).
//
// Not a second Excel: the common functions, and nothing guessed. A formula with anything unknown in it keeps the value the
// file had until one of the cells it uses changes. From then on it is "stale": still shown, marked, and left to Excel, which
// recalculates the workbook when it opens it. So a value is either right or marked.
#pragma once
#include "files/fil_sheet.h"
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace glimpse::edit::calc {

using fil::sheet::Book;
using fil::sheet::Cell;
using fil::sheet::Range;

struct Ref { int sheet = 0; Range a{}; };
inline uint64_t At(int sheet, int r, int c) { return uint64_t(sheet) << 34 | uint64_t(r) << 14 | uint64_t(c); }

struct Changed { int sheet, r, c; Cell was, now; };

class Engine {
public:
    // One Book for each sheet, in the order of the workbook. They are read and, with the results, written.
    using Books = std::vector<std::shared_ptr<Book>>;
    void Build(const Books& books, const std::function<bool()>& stop);
    // The formulas of these cells were typed, replaced or removed. False: one of them would need its own result.
    void Update(int sheet, int r, int c);
    bool Circular(int sheet, int r, int c, const std::wstring& formula);
    // Recalculates what depends on these cells (and the cells themselves). The books hold the results afterwards.
    std::vector<Changed> Recalc(const std::vector<uint64_t>& cells);
    // Checks a typed formula: empty = fine, else what is wrong with it.
    std::wstring Check(int sheet, int r, int c, const std::wstring& formula);

    bool Stale(int sheet, int r, int c) const { return stale_.count(At(sheet, r, c)) != 0; }
    const std::unordered_set<uint64_t>& AllStale() const { return stale_; }
    void SetStale(std::unordered_set<uint64_t> s) { stale_ = std::move(s); }
    size_t Formulas() const { return nodes_.size(); }
    // For tests: evaluates one cell afresh. 1 = same as the file's value, 0 = different, -1 = not calculated by Pluto.
    int Compare(int sheet, int r, int c, std::wstring* got = nullptr);

    struct Node { std::vector<Ref> refs; Range array{-1, 0, 0, 0}; bool always = false, circular = false; int sheet = 0, r = 0, c = 0; };

private:
    friend struct Eval;
    void Read(Node& n, const std::wstring& formula);
    void Order();
    bool Compute(const Node& n, Cell& out);

    Books books_;
    std::unordered_map<uint64_t, Node> nodes_;
    std::vector<const Node*> order_;
    bool sorted_ = false;
    std::unordered_set<uint64_t> stale_;
    std::map<std::wstring, int> sheets_;   // lower case name -> index
};

} // namespace glimpse::edit::calc
