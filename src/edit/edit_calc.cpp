// Pluto - Quick Edit: recalculates a workbook while it is edited (see edit_calc.h).
#include "edit/edit_calc.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <functional>

namespace glimpse::edit::calc {

using fil::sheet::ColName;
using fil::sheet::FormatNumber;
using fil::sheet::FormatText;
using fil::sheet::Sheet;
using fil::sheet::kSheetCols;
using fil::sheet::kSheetRows;

namespace {

struct Unsupported {};                          // thrown: Excel has to calculate this one
struct Bad { const wchar_t* why; };             // thrown by the parser: not a formula
constexpr int kDepth = 200;

// ------------------------------------------------------------------ values
struct Val {
    enum Kind : uint8_t { Blank, Num, Str, Bool, Err, Area, Array };
    Kind k = Blank;
    double n = 0;
    std::wstring s;                             // Str, Err
    Ref ref;                                    // Area
    std::shared_ptr<std::vector<Val>> m;        // Array, by row
    int rows = 1, cols = 1;
};
Val N(double v) { Val x; x.k = Val::Num; x.n = v; if (!std::isfinite(v)) { x.k = Val::Err; x.s = L"#NUM!"; } return x; }
Val T(std::wstring s) { Val x; x.k = Val::Str; x.s = std::move(s); return x; }
Val B(bool b) { Val x; x.k = Val::Bool; x.n = b; return x; }
Val E(const wchar_t* e) { Val x; x.k = Val::Err; x.s = e; return x; }
bool IsErr(const Val& v) { return v.k == Val::Err; }

// ------------------------------------------------------------------ syntax
struct Ast {
    enum Op : uint8_t { Const, RefTo, Call, Binary, Unary, Percent, Missing, Name, Table, Outside, List };
    Op op = Const;
    wchar_t sign = 0;                           // + - * / ^ & = < > and l (<=) g (>=) n (<>)
    Val v;
    std::wstring name;                          // function, name
    std::vector<int> kids;
};

std::wstring Lower(std::wstring s) { return ToLower(s); }

struct Parser {
    const std::wstring& f;
    std::vector<Ast>& out;
    int sheet;
    const std::map<std::wstring, int>& sheets;
    size_t p = 0;
    int depth = 0;
    bool moves = false;                         // has a reference without $, which in a name means "from here"

    struct Deep { int& d; explicit Deep(int& x) : d(x) { if (++d > kDepth) throw Bad{L"This formula is nested too deeply."}; } ~Deep() { --d; } };
    void Space() { while (p < f.size() && (f[p] == L' ' || f[p] == L'\n' || f[p] == L'\r' || f[p] == L'\t')) ++p; }
    bool Eat(wchar_t c) { Space(); if (p < f.size() && f[p] == c) { ++p; return true; } return false; }
    wchar_t Peek() { Space(); return p < f.size() ? f[p] : 0; }
    int Add(Ast a) { out.push_back(std::move(a)); return int(out.size()) - 1; }
    int Bin(wchar_t s, int a, int b) { Ast x; x.op = Ast::Binary; x.sign = s; x.kids = {a, b}; return Add(std::move(x)); }

    int All() {
        if (Peek() == 0) throw Bad{L"The formula is empty."};
        const int a = Compare();
        if (Peek()) throw Bad{f[p] == L')' ? L"There is a closing bracket too many." : L"Pluto can't read this formula. Check it for a typing mistake."};
        return a;
    }
    int Compare() {
        Deep d(depth);
        int a = Concat();
        for (;;) {
            const wchar_t c = Peek();
            if (c != L'=' && c != L'<' && c != L'>') return a;
            wchar_t s = c;
            ++p;
            if (p < f.size() && c == L'<' && f[p] == L'=') { s = L'l'; ++p; }
            else if (p < f.size() && c == L'<' && f[p] == L'>') { s = L'n'; ++p; }
            else if (p < f.size() && c == L'>' && f[p] == L'=') { s = L'g'; ++p; }
            a = Bin(s, a, Concat());
        }
    }
    int Concat() { int a = Sum(); while (Eat(L'&')) a = Bin(L'&', a, Sum()); return a; }
    int Sum() { int a = Product(); for (;;) { const wchar_t c = Peek(); if (c != L'+' && c != L'-') return a; ++p; a = Bin(c, a, Product()); } }
    int Product() { int a = Power(); for (;;) { const wchar_t c = Peek(); if (c != L'*' && c != L'/') return a; ++p; a = Bin(c, a, Power()); } }
    int Power() { int a = Sign(); while (Eat(L'^')) a = Bin(L'^', a, Sign()); return a; }
    int Sign() {
        Deep d(depth);
        const wchar_t c = Peek();
        if (c == L'-' || c == L'+') { ++p; Ast x; x.op = Ast::Unary; x.sign = c; x.kids = {Sign()}; return Add(std::move(x)); }
        if (c == L'@') { ++p; throw Unsupported{}; }
        int a = Primary();
        while (Eat(L'%')) { Ast x; x.op = Ast::Percent; x.kids = {a}; a = Add(std::move(x)); }
        return a;
    }
    static bool Word(wchar_t c) { return IsCharAlphaNumericW(c) || c == L'_' || c == L'.' || c == L'\\' || c == L'?' || c == L'$'; }

    // "B2", "$B:$D", "3:7" at p: the cell or the end of a range. what: 1 cell, 2 column, 3 row
    int Corner(size_t& q, int& r, int& c) const {
        size_t i = q;
        r = c = -1;
        if (i < f.size() && f[i] == L'$') ++i;
        size_t a = i;
        int col = 0;
        while (i < f.size() && i - a < 4 && ((f[i] >= L'A' && f[i] <= L'Z') || (f[i] >= L'a' && f[i] <= L'z'))) col = col * 26 + (f[i++] & 31);
        const bool letters = i > a;
        if (letters && (i - a > 3 || col > kSheetCols)) return 0;
        size_t j = i;
        if (letters && j < f.size() && f[j] == L'$') ++j;
        a = j;
        int64_t row = 0;
        while (j < f.size() && j - a < 8 && f[j] >= L'0' && f[j] <= L'9') row = row * 10 + (f[j++] - L'0');
        const bool digits = j > a;
        if (digits && (row < 1 || row > kSheetRows)) return 0;
        if (!letters && !digits) return 0;
        const size_t end = digits ? j : i;
        if (end < f.size() && (Word(f[end]) || f[end] == L'(' || f[end] == L'!' || f[end] == L'[')) return 0;
        q = end;
        if (letters) c = col - 1;
        if (digits) r = int(row) - 1;
        return letters && digits ? 1 : letters ? 2 : 3;
    }
    int Reference(int onSheet) {   // -1: there is none here
        size_t q = p;
        int r0, c0, r1, c1;
        const int k = Corner(q, r0, c0);
        if (!k) return -1;
        if (q < f.size() && f[q] == L':') {
            size_t e = q + 1;
            const int l = Corner(e, r1, c1);
            if (l == k) q = e;
            else if (k != 1) return -1;
            else throw Unsupported{};           // B2:INDEX(...)
        } else { if (k != 1) return -1; r1 = r0; c1 = c0; }
        moves |= std::count(f.begin() + p, f.begin() + q, L'$') < (k == 1 ? 2 : 1) * (f.find(L':', p) < q ? 2 : 1);
        p = q;
        if (k == 2) { r0 = 0; r1 = kSheetRows - 1; }
        if (k == 3) { c0 = 0; c1 = kSheetCols - 1; }
        Ast x;
        x.op = Ast::RefTo;
        x.v.k = Val::Area;
        x.v.ref = {onSheet, {std::min(r0, r1), std::min(c0, c1), std::max(r0, r1), std::max(c0, c1)}};
        if (p < f.size() && f[p] == L'#') { ++p; Ast o; o.op = Ast::Outside; o.kids = {Add(std::move(x))}; return Add(std::move(o)); }
        return Add(std::move(x));
    }
    int Group() {   // after "(": a list of areas is what LARGE((A1,B2),1) uses
        int a = Compare();
        if (Peek() == L',') {
            Ast l; l.op = Ast::List; l.kids = {a};
            while (Eat(L',')) l.kids.push_back(Compare());
            a = Add(std::move(l));
        }
        if (!Eat(L')')) throw Bad{L"A closing bracket is missing."};
        return a;
    }
    int Primary() {
        const wchar_t c = Peek();
        if (!c) throw Bad{L"The formula stops too early."};
        if (c == L'(') { ++p; return Group(); }
        if (c == L'"') {
            std::wstring s;
            for (++p;; ++p) {
                if (p >= f.size()) throw Bad{L"A closing quotation mark is missing."};
                if (f[p] == L'"') { if (p + 1 < f.size() && f[p + 1] == L'"') ++p; else break; }
                s += f[p];
            }
            ++p;
            Ast x; x.v = T(std::move(s));
            return Add(std::move(x));
        }
        if (c == L'{') {
            Ast x; x.v.k = Val::Array; x.v.m = std::make_shared<std::vector<Val>>(); x.v.rows = 1; x.v.cols = 0;
            int col = 0;
            ++p;
            for (;;) {
                const size_t before = out.size();
                const int k = Sign();
                Val v = out[size_t(k)].v;
                if (out[size_t(k)].op == Ast::Unary) { v = out[size_t(out[size_t(k)].kids[0])].v; if (out[size_t(k)].sign == L'-') v.n = -v.n; }
                else if (out[size_t(k)].op != Ast::Const) throw Unsupported{};
                out.resize(before);
                x.v.m->push_back(std::move(v));
                ++col;
                const wchar_t n = Peek();
                ++p;
                if (n == L',') continue;
                if (x.v.cols && x.v.cols != col) throw Bad{L"The rows of an array need the same length."};
                x.v.cols = col;
                col = 0;
                if (n == L';') { ++x.v.rows; continue; }
                if (n == L'}') break;
                throw Bad{L"Pluto can't read this formula. Check it for a typing mistake."};
            }
            return Add(std::move(x));
        }
        if (c == L'#') {
            for (auto e : {L"#NULL!", L"#DIV/0!", L"#VALUE!", L"#REF!", L"#NAME?", L"#NUM!", L"#N/A", L"#GETTING_DATA", L"#SPILL!", L"#CALC!"})
                if (!_wcsnicmp(f.c_str() + p, e, wcslen(e))) { p += wcslen(e); Ast x; x.v = E(e); return Add(std::move(x)); }
            throw Bad{L"Pluto can't read this formula. Check it for a typing mistake."};
        }
        if (c == L'[') throw Unsupported{};     // another workbook, or a table's own row
        if (c == L'\'') {
            std::wstring s;
            for (++p;; ++p) {
                if (p >= f.size()) throw Bad{L"A closing quotation mark is missing."};
                if (f[p] == L'\'') { if (p + 1 < f.size() && f[p + 1] == L'\'') ++p; else break; }
                s += f[p];
            }
            ++p;
            if (!Eat(L'!')) throw Bad{L"Pluto can't read this formula. Check it for a typing mistake."};
            return OnSheet(s);
        }
        if ((c >= L'0' && c <= L'9') || c == L'.') {
            if (const int r = Reference(sheet); r >= 0) return r;   // 3:7
            size_t q = p;
            while (q < f.size() && ((f[q] >= L'0' && f[q] <= L'9') || f[q] == L'.')) ++q;
            if (q < f.size() && (f[q] == L'e' || f[q] == L'E')) {
                size_t e = q + 1;
                if (e < f.size() && (f[e] == L'+' || f[e] == L'-')) ++e;
                if (e < f.size() && f[e] >= L'0' && f[e] <= L'9') { while (e < f.size() && f[e] >= L'0' && f[e] <= L'9') ++e; q = e; }
            }
            Ast x; x.v = N(wcstod(f.substr(p, q - p).c_str(), nullptr));
            if (q == p + 1 && c == L'.') throw Bad{L"Pluto can't read this formula. Check it for a typing mistake."};
            p = q;
            return Add(std::move(x));
        }
        if (const int r = Reference(sheet); r >= 0) return r;
        if (!Word(c)) throw Bad{L"Pluto can't read this formula. Check it for a typing mistake."};
        const size_t a = p;
        while (p < f.size() && Word(f[p])) ++p;
        std::wstring w = f.substr(a, p - a);
        if (p < f.size() && f[p] == L':' && p + 1 < f.size() && Word(f[p + 1])) {   // Jan:Dec!B2
            size_t q = p + 1;
            while (q < f.size() && Word(f[q])) ++q;
            if (q < f.size() && f[q] == L'!') throw Unsupported{};
        }
        if (p < f.size() && f[p] == L'!') { ++p; return OnSheet(w); }
        if (p < f.size() && f[p] == L'(') {
            ++p;
            for (auto& ch : w) ch = wchar_t(towupper(ch));
            for (auto pre : {L"_XLFN.", L"_XLWS."})   // _xludf. marks a function of the workbook's own: never one of ours
                if (w.starts_with(pre)) w.erase(0, wcslen(pre));
            Ast x; x.op = Ast::Call; x.name = std::move(w);
            if (Peek() == L')') { ++p; return Add(std::move(x)); }
            for (;;) {
                if (Peek() == L',' || Peek() == L')') { Ast m; m.op = Ast::Missing; x.kids.push_back(Add(std::move(m))); }
                else x.kids.push_back(Compare());
                if (Eat(L',')) continue;
                if (Eat(L')')) break;
                throw Bad{Peek() ? (Peek() == L';' ? L"Separate the parts of a function with commas." : L"Pluto can't read this formula. Check it for a typing mistake.") : L"A closing bracket is missing."};
            }
            return Add(std::move(x));
        }
        if (p < f.size() && f[p] == L'[') {     // Table1[[#This Row],[Price]]
            const size_t s = p;
            int deep = 0;
            for (; p < f.size(); ++p) {
                if (f[p] == L'\'') { ++p; continue; }
                if (f[p] == L'[') ++deep;
                if (f[p] == L']' && !--deep) break;
            }
            if (p >= f.size()) throw Bad{L"A closing bracket is missing."};
            ++p;
            Ast x; x.op = Ast::Table; x.name = w; x.v.s = f.substr(s + 1, p - s - 2);
            return Add(std::move(x));
        }
        if (!_wcsicmp(w.c_str(), L"TRUE") || !_wcsicmp(w.c_str(), L"FALSE")) { Ast x; x.v = B(towupper(w[0]) == L'T'); return Add(std::move(x)); }
        Ast x; x.op = Ast::Name; x.name = std::move(w); x.v.ref.sheet = -1;
        return Add(std::move(x));
    }
    int OnSheet(const std::wstring& name) {
        if (name.find(L'[') != std::wstring::npos) throw Unsupported{};
        const auto it = sheets.find(Lower(name));
        if (it == sheets.end()) { if (name.find(L':') != std::wstring::npos) throw Unsupported{}; throw Bad{L"There is no sheet with this name."}; }
        if (p < f.size() && f[p] == L'#') return Primary();   // Sheet1!#REF!
        if (const int r = Reference(it->second); r >= 0) return r;
        const size_t a = p;
        while (p < f.size() && Word(f[p])) ++p;
        if (a == p) throw Bad{L"Pluto can't read this formula. Check it for a typing mistake."};
        Ast x; x.op = Ast::Name; x.name = f.substr(a, p - a); x.v.ref.sheet = it->second;
        return Add(std::move(x));
    }
};

const Cell* CellAt(const Engine::Books& b, int sheet, int r, int c) { return b[size_t(sheet)]->sheet.At(r, c); }

bool PlainNumber(const std::wstring& t, double& v) {
    size_t a = t.find_first_not_of(L" \t"), z = t.find_last_not_of(L" \t");
    if (a == std::wstring::npos) return false;
    std::wstring s = t.substr(a, z - a + 1);
    if (s.find_first_not_of(L"0123456789.+-eE") != std::wstring::npos) return false;
    wchar_t* e = nullptr;
    v = wcstod(s.c_str(), &e);
    return e && !*e;
}

int CompareText(const std::wstring& a, const std::wstring& b) {
    const int r = CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, a.c_str(), int(a.size()), b.c_str(), int(b.size()), nullptr, nullptr, 0);
    return r == CSTR_EQUAL ? 0 : r == CSTR_LESS_THAN ? -1 : 1;
}

double Round(double v, double digits, int how) {   // how: 0 nearest, 1 away from zero, -1 towards zero
    const int d = int(std::clamp(digits, -300.0, 300.0));
    if (d > 15 || v == 0) return v;
    const double p = std::pow(10.0, std::abs(d)), y = std::fabs(d >= 0 ? v * p : v / p);
    double q = how == 0 ? std::floor(y + 0.5) : how > 0 ? std::ceil(y) : std::floor(y);
    // 1.005 * 100 is 100.49999999999999 in binary, which nobody means.
    const double half = std::round(y * 2) / 2;
    if (std::fabs(y - half) <= y * 4e-15) q = how == 0 ? std::floor(half + 0.5) : how > 0 ? std::ceil(half) : std::floor(half);
    q = d >= 0 ? q / p : q * p;
    return v < 0 ? -q : q;
}

// ------------------------------------------------------------------ dates: day 60 is Excel's 29 February 1900, which never was
int64_t Civil(int64_t y, int64_t m, int64_t d) { y -= m <= 2; const int64_t e = (y >= 0 ? y : y - 399) / 400, yo = y - e * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1; return e * 146097 + yo * 365 + yo / 4 - yo / 100 + doy - 719468; }
void Days(int64_t z, int64_t& y, int64_t& m, int64_t& d) { z += 719468; const int64_t e = (z >= 0 ? z : z - 146096) / 146097, doe = z - e * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153; d = doy - (153 * mp + 2) / 5 + 1; m = mp < 10 ? mp + 3 : mp - 9; y = yoe + e * 400 + (m <= 2); }
constexpr int64_t kEpoch = -25569;              // 30 December 1899, counted from 1970

} // namespace

// ------------------------------------------------------------------ evaluation
struct Eval {
    Engine& e;
    int sheet, row, col;
    std::vector<Ast> ast;
    int depth = 0;
    bool arrays = false;                        // inside SUMPRODUCT and its like: whole ranges are calculated with

    const Engine::Books& books() const { return e.books_; }
    bool d1904() const { return books()[0]->date1904; }

    Val Read(int s, int r, int c) {
        if (e.stale_.count(At(s, r, c))) throw Unsupported{};
        const Cell* x = CellAt(books(), s, r, c);
        return x ? Of(s, *x) : Val{};
    }
    Val Of(int s, const Cell& c) const {
        switch (c.kind) {
        case Cell::Number: return N(c.num);
        case Cell::Bool: return B(c.num != 0);
        case Cell::Text: return T(books()[size_t(s)]->Text(c.text));
        case Cell::Error: return E(books()[size_t(s)]->Text(c.text).c_str());
        default: if (c.formula) return T(L""); return {};
        }
    }
    // Every cell with something in it, by row.
    template <class F> void Each(const Ref& f, F&& fn) {
        const Sheet& s = books()[size_t(f.sheet)]->sheet;
        for (int r = f.a.r0; r <= std::min(f.a.r1, s.rows - 1); ++r)
            for (auto c = std::lower_bound(s.RowBegin(r), s.RowEnd(r), f.a.c0, [](const Cell& x, int v) { return x.col < v; }); c != s.RowEnd(r) && c->col <= f.a.c1; ++c) {
                if (c->kind == Cell::Empty && !c->formula) continue;
                if (!e.stale_.empty() && e.stale_.count(At(f.sheet, r, c->col))) throw Unsupported{};
                fn(r, int(c->col), *c);
            }
    }
    Val Single(Val v) {
        if (v.k == Val::Area) {
            if (v.ref.a.r0 != v.ref.a.r1 || v.ref.a.c0 != v.ref.a.c1) throw Unsupported{};
            return Read(v.ref.sheet, v.ref.a.r0, v.ref.a.c0);
        }
        if (v.k == Val::Array) { if (v.m->size() != 1) throw Unsupported{}; return (*v.m)[0]; }
        return v;
    }
    // An area as an array, cut to the used part of the sheet when both its ends may go.
    Val Matrix(Val v, bool cut = false) {
        if (v.k == Val::Array) return v;
        Val o;
        o.k = Val::Array;
        o.m = std::make_shared<std::vector<Val>>();
        if (v.k != Val::Area) { o.m->push_back(std::move(v)); return o; }
        Range a = v.ref.a;
        const Sheet& s = books()[size_t(v.ref.sheet)]->sheet;
        if (cut) { a.r1 = std::min(a.r1, std::max(a.r0, s.rows - 1)); a.c1 = std::min(a.c1, std::max(a.c0, s.cols - 1)); }
        o.rows = a.r1 - a.r0 + 1;
        o.cols = a.c1 - a.c0 + 1;
        if (int64_t(o.rows) * o.cols > 2000000) throw Unsupported{};
        o.m->resize(size_t(o.rows) * size_t(o.cols));
        Each({v.ref.sheet, a}, [&](int r, int c, const Cell& x) { (*o.m)[size_t(r - a.r0) * size_t(o.cols) + size_t(c - a.c0)] = Of(v.ref.sheet, x); });
        return o;
    }

    // ---- conversions. An error comes back in `err`.
    bool Number(const Val& v, double& n, Val& err) {
        switch (v.k) {
        case Val::Num: case Val::Bool: n = v.n; return true;
        case Val::Blank: n = 0; return true;
        case Val::Err: err = v; return false;
        case Val::Str:
            if (PlainNumber(v.s, n)) return true;
            if (std::any_of(v.s.begin(), v.s.end(), [](wchar_t c) { return iswdigit(c); })) throw Unsupported{};   // a date or an amount in words
            err = E(L"#VALUE!");
            return false;
        default: throw Unsupported{};
        }
    }
    std::wstring Words(const Val& v) const {
        if (v.k == Val::Num) return Digits(v.n);
        if (v.k == Val::Bool) return v.n ? L"TRUE" : L"FALSE";
        return v.s;
    }
    static const std::wstring& Decimal() { static const std::wstring d = [] { wchar_t b[8] = {}; GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SDECIMAL, b, 8); return std::wstring(b); }(); return d; }
    static std::wstring Digits(double v) {      // joined to a text a number has up to 15 digits, not the 11 a cell shows
        const double a = std::fabs(v);
        if (v == std::floor(v) && a < 1e15) return Format(L"%.0f", v == 0 ? 0.0 : v);
        if (a >= 1e-4 && a < 1e15) {
            wchar_t b[64];
            swprintf_s(b, L"%.*f", std::clamp(14 - int(std::floor(std::log10(a))), 0, 20), v);
            std::wstring s = b;
            if (const size_t dot = s.find(L'.'); dot != std::wstring::npos) { while (s.back() == L'0') s.pop_back(); if (s.back() == L'.') s.pop_back(); else s.replace(dot, 1, Decimal()); }
            return s;
        }
        throw Unsupported{};                    // 1E-07 or 0.0000001: Excel's rules for it are its own
    }

    int Less(const Val& a, const Val& b) {      // numbers before words before TRUE and FALSE
        auto rank = [](const Val& v) { return v.k == Val::Str ? 1 : v.k == Val::Bool ? 2 : 0; };
        Val x = a, y = b;
        if (x.k == Val::Blank) { if (y.k == Val::Str) x = T(L""); else if (y.k == Val::Bool) x = B(false); }
        if (y.k == Val::Blank) { if (x.k == Val::Str) y = T(L""); else if (x.k == Val::Bool) y = B(false); }
        if (rank(x) != rank(y)) return rank(x) < rank(y) ? -1 : 1;
        if (x.k == Val::Str) return CompareText(x.s, y.s);
        const double d = x.n - y.n;
        return std::fabs(d) <= std::max(std::fabs(x.n), std::fabs(y.n)) * 1e-15 ? 0 : d < 0 ? -1 : 1;
    }
    Val Apply(wchar_t s, const Val& a, const Val& b) {
        if (IsErr(a)) return a;
        if (IsErr(b)) return b;
        if (s == L'&') return T(Words(a) + Words(b));
        if (wcschr(L"=<>lgn", s)) {
            const int c = Less(a, b);
            return B(s == L'=' ? c == 0 : s == L'n' ? c != 0 : s == L'<' ? c < 0 : s == L'>' ? c > 0 : s == L'l' ? c <= 0 : c >= 0);
        }
        double x = 0, y = 0;
        Val err;
        if (!Number(a, x, err) || !Number(b, y, err)) return err;
        switch (s) {
        case L'+': case L'-': {
            const double r = s == L'+' ? x + y : x - y;
            return N(std::fabs(r) < std::max(std::fabs(x), std::fabs(y)) * 1.5e-15 ? 0 : r);   // 0.3 - 0.1 - 0.2 is nothing
        }
        case L'*': return N(x * y);
        case L'/': return y == 0 ? E(L"#DIV/0!") : N(x / y);
        default:
            if (x == 0 && y == 0) return E(L"#NUM!");
            if (x == 0 && y < 0) return E(L"#DIV/0!");
            return N(std::pow(x, y));
        }
    }
    Val Many(const Val& a, const Val& b, const std::function<Val(const Val&, const Val&)>& fn) {
        const bool ma = a.k == Val::Area || a.k == Val::Array, mb = b.k == Val::Area || b.k == Val::Array;
        const bool one = (!ma || (a.k == Val::Area && a.ref.a.r0 == a.ref.a.r1 && a.ref.a.c0 == a.ref.a.c1)) && (!mb || (b.k == Val::Area && b.ref.a.r0 == b.ref.a.r1 && b.ref.a.c0 == b.ref.a.c1));
        if (one) return fn(Single(a), Single(b));
        if (!arrays) throw Unsupported{};
        // Whole columns are cut to what is used, which must stay the same length for both.
        const bool cut = (!ma || (a.k == Val::Area && a.ref.a.r1 == kSheetRows - 1)) && (!mb || (b.k == Val::Area && b.ref.a.r1 == kSheetRows - 1));
        if (cut) throw Unsupported{};
        const Val x = Matrix(a), y = Matrix(b);
        Val o;
        o.k = Val::Array;
        o.rows = std::max(x.rows, y.rows);
        o.cols = std::max(x.cols, y.cols);
        o.m = std::make_shared<std::vector<Val>>();
        o.m->reserve(size_t(o.rows) * size_t(o.cols));
        for (int r = 0; r < o.rows; ++r) for (int c = 0; c < o.cols; ++c) {
            auto at = [&](const Val& m) -> const Val* { const int i = m.rows == 1 ? 0 : r, j = m.cols == 1 ? 0 : c; return i < m.rows && j < m.cols ? &(*m.m)[size_t(i) * size_t(m.cols) + size_t(j)] : nullptr; };
            const Val *p = at(x), *q = at(y);
            o.m->push_back(p && q ? fn(*p, *q) : E(L"#N/A"));
        }
        return o;
    }

    // Table1[[#This Row],[Price]]
    bool TableArea(const std::wstring& table, const std::wstring& spec, Ref& out) const {
        for (size_t i = 0; i < books().size(); ++i) for (auto& t : books()[i]->sheet.tables) {
            if (_wcsicmp(t.name.c_str(), table.c_str())) continue;
            std::vector<std::wstring> items;
            std::wstring s = spec;
            bool span = false;
            if (s.empty()) items.push_back(L"#Data");
            else if (s[0] != L'[') items.push_back(s);
            else for (size_t p = 0; p < s.size();) {
                if (s[p] == L',' || s[p] == L' ') { ++p; continue; }
                if (s[p] == L':') { span = true; ++p; continue; }
                if (s[p] != L'[') return false;
                std::wstring w;
                for (++p; p < s.size() && s[p] != L']'; ++p) { if (s[p] == L'\'' && p + 1 < s.size()) ++p; w += s[p]; }
                ++p;
                items.push_back(std::move(w));
            }
            int c0 = -1, c1 = -1;
            const int top = t.area.r0 + t.head, bottom = t.area.r1 - t.total;
            int r0 = top, r1 = bottom;
            bool rows = false;
            for (auto w : items) {
                if (!w.empty() && w[0] == L'@') { w.erase(0, 1); r0 = r1 = row; rows = true; if (row < top || row > bottom) return false; if (w.empty()) continue; }
                if (!w.empty() && w[0] == L'#') {
                    int a, z;
                    if (!_wcsicmp(w.c_str(), L"#All")) { a = t.area.r0; z = t.area.r1; }
                    else if (!_wcsicmp(w.c_str(), L"#Data")) { a = top; z = bottom; }
                    else if (!_wcsicmp(w.c_str(), L"#Headers") && t.head) a = z = t.area.r0;
                    else if (!_wcsicmp(w.c_str(), L"#Totals") && t.total) a = z = t.area.r1;
                    else if (!_wcsicmp(w.c_str(), L"#This Row") && row >= top && row <= bottom && int(i) == sheet) a = z = row;
                    else return false;
                    r0 = rows ? std::min(r0, a) : a;
                    r1 = rows ? std::max(r1, z) : z;
                    rows = true;
                    continue;
                }
                int k = -1;
                for (size_t n = 0; n < t.columns.size(); ++n) if (!_wcsicmp(t.columns[n].c_str(), w.c_str())) k = t.area.c0 + int(n);
                if (k < 0) return false;
                if (c0 < 0) c0 = c1 = k; else if (span) { c1 = std::max(c1, k); c0 = std::min(c0, k); } else return false;
            }
            if (c0 < 0) { c0 = t.area.c0; c1 = t.area.c1; }
            if (r1 < r0) return false;
            out = {int(i), {r0, c0, r1, c1}};
            return true;
        }
        return false;
    }
    const Book::Name* Defined(const std::wstring& name, int on) const {
        const Book::Name* found = nullptr;
        for (auto& n : books()[0]->defined) if (!_wcsicmp(n.name.c_str(), name.c_str())) { if (n.sheet == on) return &n; if (n.sheet < 0) found = &n; }
        return found;
    }

    Val Run(int i) {
        struct Deep { int& d; explicit Deep(int& x) : d(x) { if (++d > kDepth * 2) throw Unsupported{}; } ~Deep() { --d; } } deep(depth);
        const Ast& a = ast[size_t(i)];
        switch (a.op) {
        case Ast::Const: return a.v;
        case Ast::RefTo: return a.v;
        case Ast::Missing: return {};
        case Ast::Percent: return Many(Run(a.kids[0]), N(100), [&](const Val& x, const Val& y) { return Apply(L'/', x, y); });
        case Ast::Unary: {
            const Val v = Run(a.kids[0]);
            if (a.sign == L'+') return v;
            return Many(v, N(-1), [&](const Val& x, const Val& y) { return Apply(L'*', x, y); });
        }
        case Ast::Binary: { const wchar_t s = a.sign; const Val x = Run(a.kids[0]), y = Run(ast[size_t(i)].kids[1]); return Many(x, y, [&](const Val& p, const Val& q) { return Apply(s, p, q); }); }
        case Ast::Table: { Ref r; if (!TableArea(a.name, a.v.s, r)) throw Unsupported{}; Val v; v.k = Val::Area; v.ref = r; return v; }
        case Ast::Name: {
            const Book::Name* n = Defined(a.name, a.v.ref.sheet >= 0 ? a.v.ref.sheet : sheet);
            if (!n) return E(L"#NAME?");
            Eval in{e, sheet, row, col, {}, depth, arrays};
            Parser p{n->text, in.ast, sheet, e.sheets_};
            try { const int top = p.All(); if (p.moves) throw Unsupported{}; return in.Run(top); } catch (const Bad&) { throw Unsupported{}; }
        }
        case Ast::Call: return Call(a.name, std::vector<int>(a.kids));
        default: throw Unsupported{};
        }
    }

#include "edit/edit_calc_functions.h"
};

// ------------------------------------------------------------------ the workbook
void Engine::Read(Node& n, const std::wstring& formula) {
    n.refs.clear();
    n.always = false;
    std::function<void(const std::wstring&, int)> look = [&](const std::wstring& f, int deep) {
        Eval in{*this, n.sheet, n.r, n.c, {}, 0, false};
        const std::wstring body = !f.empty() && f[0] == L'=' ? f.substr(1) : f;
        Parser p{body, in.ast, n.sheet, sheets_};
        try { p.All(); if (deep && p.moves) n.always = true; } catch (const Unsupported&) { n.always = true; } catch (const Bad&) { n.always = true; }
        for (auto& a : in.ast) {
            if (a.op == Ast::RefTo) n.refs.push_back(a.v.ref);
            else if (a.op == Ast::Table) { Ref r; if (in.TableArea(a.name, a.v.s, r)) n.refs.push_back(r); else n.always = true; }
            else if (a.op == Ast::Name) { const Book::Name* d = in.Defined(a.name, a.v.ref.sheet >= 0 ? a.v.ref.sheet : n.sheet); if (d && deep < 8) look(d->text, deep + 1); else if (d) n.always = true; }
            else if (a.op == Ast::Call && (a.name == L"INDIRECT" || a.name == L"OFFSET" || a.name == L"CELL")) n.always = true;
        }
    };
    look(formula, 0);
}

void Engine::Build(const Books& books, const std::function<bool()>& stop) {
    books_ = books;
    nodes_.clear();
    stale_.clear();
    sheets_.clear();
    sorted_ = false;
    if (books_.empty()) return;
    for (size_t i = 0; i < books_[0]->names.size(); ++i) sheets_.emplace(Lower(books_[0]->names[i]), int(i));
    for (size_t i = 0; i < books_.size(); ++i) {
        const Sheet& s = books_[i]->sheet;
        for (int r = 0; r < s.rows; ++r) {
            if (!(r & 255) && stop()) return;
            for (auto c = s.RowBegin(r); c != s.RowEnd(r); ++c) if (c->formula) Update(int(i), r, c->col);
        }
    }
    Order();
}

void Engine::Update(int sheet, int r, int c) {
    const uint64_t k = At(sheet, r, c);
    const Cell* x = CellAt(books_, sheet, r, c);
    sorted_ = false;
    if (!x || !x->formula) { nodes_.erase(k); stale_.erase(k); return; }
    Node& n = nodes_[k];
    n.sheet = sheet; n.r = r; n.c = c;
    n.array = {-1, 0, 0, 0};
    for (auto& a : books_[size_t(sheet)]->sheet.arrays) if (a.r0 == r && a.c0 == c) n.array = a;
    Read(n, books_[size_t(sheet)]->Text(x->formula));
}

// Every formula after the ones it uses. Those that need their own result are left to Excel.
void Engine::Order() {
    if (sorted_) return;
    sorted_ = true;
    order_.clear();
    order_.reserve(nodes_.size());
    struct Col { std::vector<std::pair<int, Node*>> f; std::vector<uint32_t> next; std::set<int> open; };   // next: the first one not looked at yet
    std::map<uint32_t, Col> cols;
    for (auto& [k, n] : nodes_) { n.circular = false; cols[uint32_t(n.sheet) << 14 | uint32_t(n.c)].f.push_back({n.r, &n}); }
    for (auto& [k, c] : cols) {
        std::sort(c.f.begin(), c.f.end(), [](auto& a, auto& b) { return a.first < b.first; });
        c.next.resize(c.f.size() + 1);
        for (size_t i = 0; i < c.next.size(); ++i) c.next[i] = uint32_t(i);
    }
    auto find = [](Col& c, uint32_t i) { while (c.next[i] != i) { c.next[i] = c.next[c.next[i]]; i = c.next[i]; } return i; };
    struct Frame { Node* n; size_t ref; };
    std::vector<Frame> stack;
    auto enter = [&](Col& c, uint32_t i) { c.next[i] = i + 1; c.open.insert(c.f[i].first); stack.push_back({c.f[i].second, 0}); };
    for (auto& [key, col] : cols) for (uint32_t s = 0; s < col.f.size(); ++s) {
        if (find(col, s) != s) continue;
        enter(col, s);
        while (!stack.empty()) {
            Node* n = stack.back().n;
            bool down = false;
            while (stack.back().ref < n->refs.size()) {
                const Ref& f = n->refs[stack.back().ref];
                const uint32_t base = uint32_t(f.sheet) << 14;
                for (auto it = cols.lower_bound(base | uint32_t(f.a.c0)); it != cols.end() && it->first <= (base | uint32_t(f.a.c1)); ++it) {
                    Col& c = it->second;
                    if (auto o = c.open.lower_bound(f.a.r0); o != c.open.end() && *o <= f.a.r1) n->circular = true;
                    const auto first = std::lower_bound(c.f.begin(), c.f.end(), f.a.r0, [](auto& a, int v) { return a.first < v; });
                    const uint32_t i = find(c, uint32_t(first - c.f.begin()));
                    if (i < c.f.size() && c.f[i].first <= f.a.r1) { enter(c, i); down = true; break; }
                }
                if (down) break;
                ++stack.back().ref;
            }
            if (down) continue;
            order_.push_back(n);
            cols[uint32_t(n->sheet) << 14 | uint32_t(n->c)].open.erase(n->r);
            stack.pop_back();
        }
    }
}

bool Engine::Compute(const Node& n, Cell& out) {
    if (n.array.r0 >= 0 || n.circular) return false;
    Book& b = *books_[size_t(n.sheet)];
    const Cell* x = b.sheet.At(n.r, n.c);
    if (!x) return false;
    const std::wstring f = b.Text(x->formula).substr(1);
    Eval v{*this, n.sheet, n.r, n.c, {}, 0, false};
    try {
        Parser p{f, v.ast, n.sheet, sheets_};
        const Val r = v.Single(v.Run(p.All()));
        out = *x;
        out.num = 0;
        out.text = 0;
        switch (r.k) {
        case Val::Blank: out.kind = Cell::Number; break;
        case Val::Num: out.kind = Cell::Number; out.num = r.n; break;
        case Val::Bool: out.kind = Cell::Bool; out.num = r.n; break;
        case Val::Err: out.kind = Cell::Error; out.text = x->kind == Cell::Error && b.Text(x->text) == r.s ? x->text : b.Add(r.s); break;
        default: out.kind = r.s.empty() ? Cell::Empty : Cell::Text; out.text = x->kind == Cell::Text && b.Text(x->text) == r.s ? x->text : b.Add(r.s.substr(0, 32767)); break;
        }
        return true;
    } catch (const Unsupported&) {} catch (const Bad&) {}
    return false;
}

std::vector<Changed> Engine::Recalc(const std::vector<uint64_t>& cells) {
    Order();
    std::vector<Changed> out;
    std::map<uint32_t, std::set<int>> dirty;
    auto mark = [&](int sheet, int r, int c) { dirty[uint32_t(sheet) << 14 | uint32_t(c)].insert(r); };
    std::unordered_set<uint64_t> own(cells.begin(), cells.end());
    for (uint64_t k : cells) mark(int(k >> 34), int(k >> 14 & 0xFFFFF), int(k & 0x3FFF));
    auto hit = [&](const Ref& f) {
        const uint32_t base = uint32_t(f.sheet) << 14;
        for (auto it = dirty.lower_bound(base | uint32_t(f.a.c0)); it != dirty.end() && it->first <= (base | uint32_t(f.a.c1)); ++it)
            if (auto r = it->second.lower_bound(f.a.r0); r != it->second.end() && *r <= f.a.r1) return true;
        return false;
    };
    for (const Node* n : order_) {
        const uint64_t k = At(n->sheet, n->r, n->c);
        if (!n->always && !own.count(k) && !std::any_of(n->refs.begin(), n->refs.end(), hit)) continue;
        Book& b = *books_[size_t(n->sheet)];
        Cell now;
        const Cell* was = b.sheet.At(n->r, n->c);
        if (!was) continue;
        if (Compute(*n, now)) {
            stale_.erase(k);
            const bool same = was->kind == now.kind && was->num == now.num && was->text == now.text;
            if (same && !own.count(k)) continue;   // nothing after it changes either
            if (!same) { out.push_back({n->sheet, n->r, n->c, *was, now}); *const_cast<Cell*>(was) = now; }
            mark(n->sheet, n->r, n->c);
            continue;
        }
        stale_.insert(k);
        mark(n->sheet, n->r, n->c);
        if (n->array.r0 >= 0) for (int r = n->array.r0; r <= std::min(n->array.r1, b.sheet.rows - 1); ++r) for (int c = n->array.c0; c <= std::min(n->array.c1, b.sheet.cols - 1); ++c) { stale_.insert(At(n->sheet, r, c)); mark(n->sheet, r, c); }
    }
    return out;
}

bool Engine::Circular(int sheet, int r, int c, const std::wstring& formula) {
    Node n;
    n.sheet = sheet; n.r = r; n.c = c;
    Read(n, formula);
    std::unordered_set<uint64_t> seen;
    std::vector<const Node*> todo{&n};
    std::map<uint32_t, std::vector<const Node*>> cols;
    for (auto& [k, x] : nodes_) cols[uint32_t(x.sheet) << 14 | uint32_t(x.c)].push_back(&x);
    while (!todo.empty()) {
        const Node* x = todo.back();
        todo.pop_back();
        for (auto& f : x->refs) {
            if (f.sheet == sheet && r >= f.a.r0 && r <= f.a.r1 && c >= f.a.c0 && c <= f.a.c1) return true;
            const uint32_t base = uint32_t(f.sheet) << 14;
            for (auto it = cols.lower_bound(base | uint32_t(f.a.c0)); it != cols.end() && it->first <= (base | uint32_t(f.a.c1)); ++it)
                std::erase_if(it->second, [&](const Node* y) { if (y->r < f.a.r0 || y->r > f.a.r1) return false; if (seen.insert(At(y->sheet, y->r, y->c)).second) todo.push_back(y); return true; });
        }
    }
    return false;
}

std::wstring Engine::Check(int sheet, int r, int c, const std::wstring& formula) {
    std::vector<Ast> ast;
    const std::wstring f = formula.substr(1);
    try { Parser p{f, ast, sheet, sheets_}; p.All(); }
    catch (const Bad& b) { return b.why; }
    catch (const Unsupported&) {
        int deep = 0;   // Excel will read it; at least it must be whole
        bool quote = false;
        for (wchar_t ch : f) { if (ch == L'"') quote = !quote; if (!quote) deep += ch == L'(' ? 1 : ch == L')' ? -1 : 0; if (deep < 0) break; }
        if (quote) return L"A closing quotation mark is missing.";
        if (deep) return deep > 0 ? L"A closing bracket is missing." : L"There is a closing bracket too many.";
        return {};
    }
    return Circular(sheet, r, c, formula) ? L"This formula uses its own cell, so it has no result." : L"";
}

int Engine::Compare(int sheet, int r, int c, std::wstring* got) {
    const auto it = nodes_.find(At(sheet, r, c));
    Cell now;
    if (it == nodes_.end() || !Compute(it->second, now)) return -1;
    const Book& b = *books_[size_t(sheet)];
    const Cell& was = *b.sheet.At(r, c);
    if (got) *got = now.kind == Cell::Number ? Format(L"%.15g", now.num) : now.kind == Cell::Bool ? (now.num ? L"TRUE" : L"FALSE") : b.Text(now.text);
    if (was.kind == Cell::Number && now.kind == Cell::Number) return std::fabs(was.num - now.num) <= std::max(std::fabs(was.num), 1e-6) * 1e-9;
    return was.kind == now.kind && was.num == now.num && b.Text(was.text) == b.Text(now.text);
}

} // namespace glimpse::edit::calc
