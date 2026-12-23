// Pluto - Quick Edit: reads and writes the package of an Excel workbook for the sheet editor (edit_sheet.cpp).
//
// A save starts from the opened file and changes only what was edited: single cells inside a worksheet's XML, the styles they
// need, and whatever has to move when rows or columns were inserted or deleted. Every other part is copied byte for byte. The
// finished file is opened again, and every cell of a changed sheet compared, before it replaces anything.
#pragma once
#include "edit/edit_shell.h"
#include "edit/edit_zip.h"
#include "files/fil_sheet.h"
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::edit::sheetfile {

using fil::sheet::Book;
using fil::sheet::Range;
using fil::sheet::Style;

// What was changed about a cell's look. Only the parts in `has` count, the rest stays as the file has it.
struct Look {
    enum : uint32_t { Bold = 1, Italic = 2, Underline = 4, Strike = 8, Color = 16, Fill = 32, Align = 64, VAlign = 128, Wrap = 256, Format = 512, Size = 1024, Border = 2048 };
    uint32_t has = 0, on = 0;                   // on: Bold, Italic, Underline, Strike, Wrap, Border (thin lines all around, else none)
    uint32_t color = 0, fill = 0;               // 0xRRGGBB or kNone
    uint8_t align = 0, valign = 2;
    float size = 11;
    std::wstring format;                        // empty = General
    auto Key() const { return std::tie(has, on, color, fill, align, valign, size, format); }
    bool operator<(const Look& o) const { return Key() < o.Key(); }
    bool operator==(const Look& o) const { return Key() == o.Key(); }
    void Add(const Look& o);                    // o was chosen after this
    void To(Style& s) const;
};

struct Mark {
    enum : uint8_t { Same, Result, Content };   // Result: only the value of its formula was calculated anew
    uint8_t value = Same;
    int base = -1;                              // a style of the file to start from, instead of the cell's own (pasted cells)
    Look look;
    bool operator==(const Mark& o) const { return value == o.value && base == o.base && look == o.look; }
};

struct Op { int sheet = 0; bool rows = true, insert = true; int at = 0, count = 1; };

struct SheetEdits {
    std::map<uint64_t, Mark> cells;             // fil::sheet::Key(row, column), where the cell is now
    std::map<int, float> widths;                // columns, DIPs
    bool merges = false;
    bool Empty() const { return cells.empty() && widths.empty() && !merges; }
};

struct Package {
    std::shared_ptr<zipw::ZipReader> zip;
    std::wstring workbook;                      // its part
    bool readOnly = false, copyOnly = false;    // the whole workbook is protected; only a new file may be written
    std::wstring message;
    bool damaged = false;                       // a sheet can't be read whole
    bool looks = true;                          // its styles can be added to
    std::vector<std::wstring> fixed;            // by sheet: why rows and columns can't be inserted or deleted ("" = they can)
    std::wstring metaName;
    std::string meta;
};

using Books = std::vector<std::shared_ptr<Book>>;

bool Open(const std::wstring& path, Package& out, Job& job, std::wstring& err);
void CheckSheets(Package& p, const Books& books, Job& job);

struct Edits {
    std::vector<SheetEdits> sheets;
    std::vector<Op> ops;                        // in the order they were made
    bool formulas = false;                      // some were added or removed
    bool stale = false;                         // some results are for Excel to calculate
    std::wstring props[6], was[6];              // title, subject, author, keywords, category, comments
    bool clearPersonal = false;
};
bool Save(const Package& p, const Books& books, const Edits& e, const std::wstring& tmp, Job& job, std::wstring& err);
void ReadProps(const Package& p, std::wstring (&props)[6]);

// Inserting and deleting rows and columns, also used on the sheets in memory.
bool Move(Range& r, const Op& op);              // false: all of it was deleted
int Move(int at, const Op& op);                 // -1: deleted
std::wstring MoveRule(const std::wstring& formula, bool own, const std::wstring& moved, const Op& op, const Range* anchor);   // a conditional format's
std::wstring MoveRefs(const std::wstring& formula, bool own, const std::wstring& moved, const Op& op);   // own: the formula is on the moved sheet

} // namespace glimpse::edit::sheetfile
