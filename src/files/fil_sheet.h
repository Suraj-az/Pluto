// Pluto "files" module - worksheets: what one sheet of a workbook (or one table of a database) holds, and the grid that shows it.
// Read by fil_xlsx.cpp, fil_xlsb.cpp, fil_xls.cpp, fil_ods.cpp and fil_sqlite.cpp, numbers and dates worded by fil_numfmt.cpp, drawn by fil_sheet.cpp.
#pragma once
#include "fil_common.h"
#include <functional>
#include <memory>
#include <unordered_map>

namespace glimpse::fil::sheet {

inline constexpr int kMaxCells = 1500000, kSheetRows = 1048576, kSheetCols = 16384;
inline constexpr uint32_t kNone = 0xFFFFFFFF;   // no colour: the theme's

struct Style {
    uint32_t fill = kNone, color = kNone;       // 0xRRGGBB
    uint32_t edge[4] = {kNone, kNone, kNone, kNone};   // borders: left, top, right, bottom
    uint8_t edgeW[4] = {};                      // 1 thin, 2 medium, 3 thick or double
    std::wstring font;
    float size = 11;                            // points
    std::wstring format;                        // the number format's code, empty = General
    uint8_t align = 0, valign = 2;              // 0 general 1 left 2 centre 3 right; 0 top 1 centre 2 bottom
    uint8_t indent = 0;
    bool bold = false, italic = false, underline = false, strike = false, wrap = false;
};

struct Cell {
    enum Kind : uint8_t { Empty, Number, Text, Bool, Error };
    double num = 0;
    uint32_t text = 0, formula = 0;             // into Book::strings; 0 = none. A number with a text: how its database writes it
    uint32_t style = 0;
    uint16_t col = 0;
    Kind kind = Empty;
};

struct Range { int r0, c0, r1, c1; };           // inclusive
inline uint64_t Key(int r, int c) { return uint64_t(uint32_t(r)) << 16 | uint16_t(c); }

struct Table {                                   // a table of a worksheet, as "Insert > Table" makes it
    std::wstring name, part;
    std::vector<std::wstring> columns;
    Range area{};
    int head = 1, total = 0;                    // rows
};

struct Sheet {
    std::vector<Cell> cells;                    // by row, then column
    std::vector<uint32_t> rowStart;             // rows + 1
    int rows = 0, cols = 0;                     // up to the last cell with something in it
    long long before = 0;                       // rows of the table that come before the first one here (Book::part)
    float colW = 64, rowH = 20;                 // DIPs
    std::vector<float> colWidths;               // 0 = hidden, < 0 = the default
    std::unordered_map<int, float> rowHeights;  // 0 = hidden
    std::vector<Range> merges;
    int freezeRows = 0, freezeCols = 0;
    bool grid = true;
    std::vector<std::wstring> heads;            // a database's column names instead of A B C
    std::unordered_map<uint64_t, std::wstring> links, notes;
    // Only for the editor (Book::edit):
    std::unordered_map<uint64_t, uint32_t> plain, raw;   // a cell's style without its conditional formats, and without its table's look
    std::vector<std::pair<Range, uint32_t>> colStyles;   // empty cells take the style of their column
    std::vector<Range> arrays, pivots;          // cells that belong together
    std::vector<Table> tables;
    std::vector<int> fixedRows;                 // somebody chose their height
    bool locked = false;                        // protected

    const Cell* RowBegin(int r) const { return r >= 0 && r < rows ? cells.data() + rowStart[size_t(r)] : nullptr; }
    const Cell* RowEnd(int r) const { return r >= 0 && r < rows ? cells.data() + rowStart[size_t(r) + 1] : nullptr; }
    const Cell* At(int r, int c) const {
        auto a = RowBegin(r), z = RowEnd(r);
        auto it = std::lower_bound(a, z, c, [](const Cell& x, int v) { return x.col < v; });
        return it != z && it->col == c ? it : nullptr;
    }
};

struct Book {
    std::vector<std::wstring> names;            // the sheets
    std::vector<uint32_t> tabs;                 // their colours
    size_t current = 0;
    Sheet sheet;                                // the chosen one
    std::vector<std::wstring> strings{L""};
    std::vector<Style> styles{Style{}};
    bool date1904 = false;
    // Only the preview requests a first window. Editors always read a whole sheet.
    bool opening = false, preferActive = false, partial = false;
    const wchar_t* chooser = L"Worksheet";
    // A long database table is read in parts. In: where to begin and what earlier parts found out; out: the same, extended.
    struct Part {
        long long first = 0, total = -1;        // rows; -1 = not counted
        bool last = false;                      // the end of the table is wanted, wherever that is
        bool more = false;                      // rows after this part
        std::unordered_map<long long, long long> keys;   // row -> its rowid
    } part;
    std::wstring status, cut;                   // cut: what isn't shown, in words ("" = everything is)
    std::vector<InfoSection> info;
    // For the editor: hidden sheets and every styled cell are kept, too.
    bool edit = false;
    std::vector<std::wstring> parts;            // each sheet's place in the package
    std::vector<uint8_t> hidden;
    struct Name { std::wstring name, text; int sheet = -1; };
    std::vector<Name> defined;
    size_t fileStyles = 0;                      // the styles after these are made up from conditional formats and tables
    std::function<void(Book&, int, int)> recolor;   // conditional formats of these rows, from the cells as they are now
    struct Rule { std::vector<Range> where; std::vector<std::string> formula; };
    std::function<void(std::vector<Rule>&, bool write)> rules;   // what they apply to, for when rows and columns move

    uint32_t Add(std::wstring s) { if (s.empty()) return 0; strings.push_back(std::move(s)); return uint32_t(strings.size() - 1); }
    const std::wstring& Text(uint32_t i) const { return strings[i < strings.size() ? i : 0]; }
    std::wstring Shown(const Cell& c, uint32_t* color = nullptr) const;   // as the program shows it
    std::wstring Value(const Cell& c) const;                              // what is stored: every digit, dates in full
};

// Excel's number format codes. color: set for [Red] and the like.
std::wstring FormatNumber(double v, const std::wstring& code, bool date1904, uint32_t* color = nullptr);
std::wstring FormatText(const std::wstring& s, const std::wstring& code);
std::wstring BuiltinFormat(int id);             // numFmtId below 164
bool IsDateFormat(const std::wstring& code);
std::wstring ColName(int c);                    // 0 = A
bool ParseRef(std::string_view s, int& row, int& col);   // "$B$12" -> 11, 1
std::wstring PlainFormula(std::wstring f);     // without the "_xlfn." a file puts before newer functions
std::string ShiftFormula(const std::string& f, int rows, int cols);   // as copying a formula there does

// Cells come in any order while reading; Finish sorts them into rows and works out the size.
struct Builder {
    std::vector<std::pair<int, Cell>> cells;    // row, cell
    bool sorted = true;
    void Add(int row, const Cell& c) {
        if (!cells.empty() && (row < cells.back().first || (row == cells.back().first && c.col <= cells.back().second.col))) sorted = false;
        cells.push_back({row, c});
    }
    void Finish(Sheet& s);
};

using Stop = std::function<bool()>;
bool ReadXlsx(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop);
bool ReadXlsb(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop);
bool ReadXls(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop);
bool ReadXlsText(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop);
bool ReadOds(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop);
bool ReadSqlite(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop);

using Reader = bool (*)(const std::wstring&, size_t, Book&, std::wstring&, const Stop&);
std::shared_ptr<Previewer> CreateView(IHost& h, Reader read);

} // namespace glimpse::fil::sheet
