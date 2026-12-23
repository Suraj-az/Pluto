// Pluto - Quick Edit: a workbook while it is edited (see edit_sheet_model.h).
#include "edit/edit_sheet_model.h"
#include <algorithm>
#include <cmath>
#include <thread>

namespace glimpse::edit {

using namespace fil::sheet;
using calc::At;

// ------------------------------------------------------------------ typing
namespace {

struct Country {
    std::wstring dec, group, money;
    int order = 1;                              // 0 m-d-y, 1 d-m-y, 2 y-m-d
    static std::wstring Get(LCTYPE t) { wchar_t b[32]{}; GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, t, b, 32); return b; }
    Country() : dec(Get(LOCALE_SDECIMAL)), group(Get(LOCALE_STHOUSAND)), money(Get(LOCALE_SCURRENCY)) {
        const auto d = Get(LOCALE_SSHORTDATE);
        const size_t a = d.find_first_of(L"dDmMyY");
        if (a != d.npos) order = d[a] == L'M' || d[a] == L'm' ? 0 : d[a] == L'y' || d[a] == L'Y' ? 2 : 1;
        if (dec.empty()) dec = L".";
    }
};
const Country& Here() { static const Country c; return c; }

std::wstring Trim(std::wstring s) {
    while (!s.empty() && (iswspace(s.back()) || s.back() == 0xA0)) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (iswspace(s[i]) || s[i] == 0xA0)) ++i;
    return s.substr(i);
}

bool Plain(std::wstring s, double& v, bool& grouped, int& decimals) {   // 1,234.5 or 1,00,000 or 1.5e-3
    const auto& h = Here();
    grouped = false;
    decimals = 0;
    size_t i = !s.empty() && (s[0] == L'-' || s[0] == L'+') ? 1 : 0;
    const size_t start = i;
    size_t point = s.find(h.dec, i);
    const size_t exp = s.find_first_of(L"eE", i);
    const std::wstring whole = s.substr(i, std::min(point, exp) == s.npos ? s.npos : std::min(point, exp) - i);
    std::wstring sep = h.group;
    if (!sep.empty() && (whole.find(sep) != whole.npos || (sep[0] >= 0x80 && whole.find(L' ') != whole.npos))) {
        if (whole.find(sep) == whole.npos) sep = L" ";
        std::vector<size_t> groups{0};
        std::wstring joined;
        for (size_t k = 0; k < whole.size();) { if (whole.compare(k, sep.size(), sep) == 0) { groups.push_back(0); k += sep.size(); } else { ++groups.back(); joined += whole[k++]; } }
        if (groups.back() != 3 || !groups[0] || groups[0] > 3) return false;
        for (size_t k = 1; k + 1 < groups.size(); ++k) if (groups[k] != 3 && groups[k] != 2) return false;
        s = s.substr(0, start) + joined + s.substr(start + whole.size());
        grouped = true;
        point = s.find(h.dec, i);
    }
    int digits = 0;
    std::string a;
    if (start && s[0] == L'-') a = "-";
    bool dot = false, e = false;
    for (; i < s.size(); ++i) {
        if (s[i] >= L'0' && s[i] <= L'9') { a += char(s[i]); if (!e) { ++digits; if (dot) ++decimals; } continue; }
        if (!dot && !e && s.compare(i, h.dec.size(), h.dec) == 0) { dot = true; a += '.'; i += h.dec.size() - 1; continue; }
        if (!e && digits && (s[i] == L'e' || s[i] == L'E')) { e = true; a += 'e'; if (i + 1 < s.size() && (s[i + 1] == L'-' || s[i + 1] == L'+')) a += char(s[++i]); if (i + 1 == s.size()) return false; continue; }
        return false;
    }
    if (!digits) return false;
    v = strtod(a.c_str(), nullptr);
    return std::isfinite(v);
}

int Month(const std::wstring& w) {
    if (w.size() < 3) return 0;
    static const wchar_t* en[] = {L"january", L"february", L"march", L"april", L"may", L"june", L"july", L"august", L"september", L"october", L"november", L"december"};
    const std::wstring l = ToLower(w);
    for (int m = 0; m < 12; ++m) {
        if (std::wstring_view(en[m]).starts_with(l) || (m == 8 && l == L"sept")) return m + 1;
        for (LCTYPE t : {LOCALE_SMONTHNAME1 + LCTYPE(m), LOCALE_SABBREVMONTHNAME1 + LCTYPE(m)}) if (ToLower(Country::Get(t)) == l) return m + 1;
    }
    return 0;
}

bool Day(int y, int m, int d, bool d1904, double& v) {
    if (y < 100) y += y < 30 ? 2000 : 1900;
    if (y < 1900 || y > 9999 || m < 1 || m > 12 || d < 1) return false;
    static const int len[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (d > len[m - 1] + (m == 2 && (y % 4 == 0 && (y % 100 || y % 400 == 0)))) return false;
    const int a = (14 - m) / 12, yy = y + 4800 - a, mm = m + 12 * a - 3;
    const int64_t julian = d + (153 * mm + 2) / 5 + 365ll * yy + yy / 4 - yy / 100 + yy / 400 - 32045;
    v = double(julian - (d1904 ? 2416481 : 2415019));
    if (!d1904 && v < 61) v -= 1;               // Excel's 29 February 1900
    return v >= 0;
}

bool Clock(const std::wstring& s, double& v, bool& seconds) {   // 9:30, 9:30:15, 9:30 pm
    std::wstring t = ToLower(s);
    int add = -1;
    for (const wchar_t* w : {L"am", L"pm", L"a.m.", L"p.m."}) if (t.ends_with(w)) { add = w[0] == L'p' ? 12 : 0; t = Trim(t.substr(0, t.size() - wcslen(w))); break; }
    int n[3]{}, k = 0;
    size_t len = 0;
    for (wchar_t c : t) {
        if (c == L':') { if (!len || ++k > 2) return false; len = 0; continue; }
        if (c < L'0' || c > L'9' || ++len > 4) return false;
        n[k] = n[k] * 10 + (c - L'0');
    }
    if (!len || (!k && add < 0) || n[1] > 59 || n[2] > 59) return false;
    if (add >= 0) { if (n[0] < 1 || n[0] > 12) return false; n[0] = n[0] % 12 + add; }
    seconds = k == 2;
    v = (n[0] * 3600.0 + n[1] * 60 + n[2]) / 86400;
    return true;
}

bool Date(const std::wstring& s, bool d1904, double& v) {
    std::vector<std::wstring> p;
    wchar_t sep = 0;
    bool names = false;
    std::wstring w;
    for (size_t i = 0; i <= s.size(); ++i) {
        const wchar_t c = i < s.size() ? s[i] : 0;
        if (iswalnum(c)) { if (!w.empty() && (iswalpha(c) != 0) != (iswalpha(w.back()) != 0)) return false; w += c; names |= iswalpha(c) != 0; continue; }
        if (!w.empty()) p.push_back(std::move(w));
        w.clear();
        if (!c) break;
        if (c == L' ' || c == L',') { if (!names && c == L',') return false; if (!names && i + 1 < s.size() && p.size() < 2 && !iswalpha(s[i + 1])) return false; continue; }
        if (c != L'/' && c != L'-' && c != L'.') return false;
        if (sep && sep != c) return false;
        sep = c;
    }
    if (p.size() != 3) return false;
    auto num = [](const std::wstring& x) { for (wchar_t c : x) if (c < L'0' || c > L'9') return -1; return x.size() > 4 ? -1 : _wtoi(x.c_str()); };
    if (names) {
        for (int at : {0, 1}) if (const int m = Month(p[size_t(at)])) { const int d = num(p[at ? 0 : 1]), y = num(p[2]); return d > 0 && y >= 0 && (p[2].size() == 4 || p[2].size() == 2) && Day(y, m, d, d1904, v); }
        return false;
    }
    const int a = num(p[0]), b = num(p[1]), c = num(p[2]);
    if (!sep || a < 0 || b < 0 || c < 0) return false;
    if (p[0].size() == 4) return Day(a, b, c, d1904, v);
    if (p[2].size() != 4 && p[2].size() != 2) return false;
    if (Here().order == 2) return p[2].size() == 4 ? Day(c, b, a, d1904, v) : Day(a, b, c, d1904, v);
    return Here().order == 0 ? Day(c, a, b, d1904, v) : Day(c, b, a, d1904, v);
}

const wchar_t* const kErrors[] = {L"#N/A", L"#VALUE!", L"#REF!", L"#DIV/0!", L"#NUM!", L"#NAME?", L"#NULL!"};

} // namespace

std::wstring FileFormula(const std::wstring& s) {
    static const wchar_t* newer[] = {L"IFS", L"SWITCH", L"MAXIFS", L"MINIFS", L"CONCAT", L"TEXTJOIN", L"XLOOKUP", L"XMATCH", L"LET", L"IFNA", L"XOR", L"DAYS", L"ISOWEEKNUM", L"NUMBERVALUE", L"UNICHAR", L"UNICODE",
        L"SHEET", L"SHEETS", L"ISFORMULA", L"FORMULATEXT", L"PDURATION", L"RRI", L"BASE", L"DECIMAL", L"ARABIC", L"COMBINA", L"PERMUTATIONA", L"MUNIT", L"SKEW.P", L"GAMMA", L"GAUSS", L"PHI", L"TEXTBEFORE", L"TEXTAFTER",
        L"VALUETOTEXT", L"ARRAYTOTEXT", L"CEILING.MATH", L"FLOOR.MATH", L"ENCODEURL", L"COT", L"SEC", L"CSC", L"ACOT", L"BITAND", L"BITOR", L"BITXOR", L"BITLSHIFT", L"BITRSHIFT", L"STDEV.S", L"STDEV.P", L"VAR.S", L"VAR.P",
        L"MODE.SNGL", L"RANK.EQ", L"RANK.AVG", L"PERCENTILE.INC", L"PERCENTILE.EXC", L"QUARTILE.INC", L"QUARTILE.EXC", L"PERCENTRANK.INC", L"PERCENTRANK.EXC", L"NORM.DIST", L"NORM.INV", L"NORM.S.DIST", L"NORM.S.INV",
        L"T.DIST", L"T.INV", L"T.TEST", L"CHISQ.DIST", L"CHISQ.INV", L"CHISQ.TEST", L"F.DIST", L"F.INV", L"F.TEST", L"BINOM.DIST", L"BINOM.INV", L"POISSON.DIST", L"EXPON.DIST", L"GAMMA.DIST", L"GAMMA.INV", L"BETA.DIST",
        L"BETA.INV", L"WEIBULL.DIST", L"CONFIDENCE.NORM", L"CONFIDENCE.T", L"COVARIANCE.P", L"COVARIANCE.S", L"HYPGEOM.DIST", L"LOGNORM.DIST", L"LOGNORM.INV", L"NEGBINOM.DIST", L"Z.TEST", L"FORECAST.LINEAR"};
    std::wstring o;
    for (size_t i = 0; i < s.size();) {
        const wchar_t c = s[i];
        if (c == L'"' || c == L'\'') { size_t e = s.find(c, i + 1); e = e == s.npos ? s.size() : e + 1; o.append(s, i, e - i); i = e; continue; }
        if (c == L'[') { size_t e = s.find(L']', i); e = e == s.npos ? s.size() : e + 1; o.append(s, i, e - i); i = e; continue; }
        if (!iswalpha(c) && c != L'_' && c != L'$' && !(c >= L'0' && c <= L'9')) { o += c; ++i; continue; }
        size_t e = i;
        while (e < s.size() && (iswalnum(s[e]) || s[e] == L'_' || s[e] == L'.' || s[e] == L'$')) ++e;
        std::wstring w = s.substr(i, e - i), up = w;
        CharUpperBuffW(up.data(), DWORD(up.size()));
        int r = 0, k = 0;
        const bool call = e < s.size() && s[e] == L'(';
        if (call) { w = up; for (auto* n : newer) if (up == n) { w = L"_xlfn." + up; break; } }
        else if ((e >= s.size() || s[e] != L'!') && (ParseRef(WideToUtf8(up), r, k) || up == L"TRUE" || up == L"FALSE")) w = up;
        o += w;
        i = e;
    }
    return o;
}

Typed ReadTyped(const std::wstring& in, const std::wstring& format, bool d1904) {
    Typed t;
    if (in.empty()) return t;
    auto text = [&](std::wstring s) { t.kind = Cell::Text; t.text = std::move(s); if (t.text.size() > 32767) t.text.resize(32767); if (t.text.empty()) t.kind = Cell::Empty; return t; };
    if (in[0] == L'\'') return text(in.substr(1));
    if (format == L"@") return text(in);
    if (in[0] == L'=' && in.size() > 1) { t.formula = FileFormula(in); return t; }
    const std::wstring s = Trim(in);
    if (s.empty()) return text(in);
    const std::wstring up = [&] { auto u = s; CharUpperBuffW(u.data(), DWORD(u.size())); return u; }();
    if (up == L"TRUE" || up == L"FALSE") { t.kind = Cell::Bool; t.num = up == L"TRUE"; return t; }
    for (auto* e : kErrors) if (up == e) { t.kind = Cell::Error; t.text = e; return t; }
    double v = 0;
    bool grouped = false;
    int decimals = 0;
    const bool general = format.empty() || format == L"General";
    auto number = [&](double n) { t.kind = Cell::Number; t.num = n; return t; };
    // A long number loses digits as one, and one that starts with 0 loses that: account numbers, phone numbers, codes.
    size_t digits = 0;
    while (digits < s.size() && iswdigit(s[digits])) ++digits;
    if (digits == s.size() && (digits > 15 || (digits > 1 && s[0] == L'0'))) return text(in);
    if (Plain(s, v, grouped, decimals)) {
        if (!general && format.find(L'%') != format.npos) return number(v / 100);   // the cell shows percent: 12 means 12 %
        if (general && grouped) t.format = decimals ? L"#,##0.00" : L"#,##0";
        return number(v);
    }
    if (s.back() == L'%' && Plain(Trim(s.substr(0, s.size() - 1)), v, grouped, decimals)) {
        if (general) t.format = decimals ? L"0.00%" : L"0%";
        return number(v / 100);
    }
    for (std::wstring m : {Here().money, std::wstring(L"$"), std::wstring(L"€"), std::wstring(L"£"), std::wstring(L"₹"), std::wstring(L"¥")}) {
        if (m.empty()) continue;
        std::wstring n = s;
        bool minus = n[0] == L'-';
        if (minus) n = Trim(n.substr(1));
        const bool before = n.starts_with(m), after = !before && n.size() > m.size() && n.ends_with(m);
        if (!before && !after) continue;
        n = Trim(before ? n.substr(m.size()) : n.substr(0, n.size() - m.size()));
        if (n.empty() || !iswdigit(n[0]) || !Plain(n, v, grouped, decimals)) continue;
        const std::wstring c = decimals ? L"#,##0.00" : L"#,##0";
        if (general) t.format = before ? L"\"" + m + L"\"" + c : c + L" \"" + m + L"\"";
        return number(minus ? -v : v);
    }
    const bool date = IsDateFormat(format);
    bool sec = false;
    if (Date(s, d1904, v)) { if (!date) t.format = BuiltinFormat(14); return number(v); }
    if (Clock(s, v, sec)) { if (!date) t.format = sec ? L"h:mm:ss" : L"h:mm"; return number(v); }
    if (const size_t p = s.find(L':'); p != s.npos) if (const size_t q = s.rfind(L' ', p); q != s.npos) {
        double h = 0;
        if (Date(Trim(s.substr(0, q)), d1904, v) && Clock(s.substr(q + 1), h, sec)) { if (!date) t.format = BuiltinFormat(22); return number(v + h); }
    }
    return text(in);
}

std::wstring TypedText(const Book& b, const Cell* c) {
    if (!c) return {};
    if (c->formula) return PlainFormula(b.Text(c->formula));
    if (c->kind == Cell::Empty) return {};
    const std::wstring& f = b.styles[c->style < b.styles.size() ? c->style : 0].format;
    if (c->kind == Cell::Number) {
        std::wstring s = b.Value(*c);
        const Typed back = ReadTyped(s, f, b.date1904);
        if (back.kind == Cell::Number && back.num == c->num) return s;
        // More digits than that way of writing has room for.
        wchar_t w[64];
        swprintf_s(w, L"%.17g", c->num);
        s = w;
        if (const size_t p = s.find(L'.'); p != s.npos) s.replace(p, 1, Here().dec);
        return s;
    }
    if (c->kind == Cell::Bool) return c->num ? L"TRUE" : L"FALSE";
    const std::wstring& t = b.Text(c->text);
    if (c->kind == Cell::Error) return t;
    const Typed back = ReadTyped(t, f, b.date1904);
    return back.kind == Cell::Text && back.text == t ? t : L"'" + t;
}

// ------------------------------------------------------------------ loading and saving
namespace {
void Compact(Book& b) {                         // each sheet is read with the words of all of them
    std::vector<uint32_t> to(b.strings.size(), 0);
    std::vector<std::wstring> keep{L""};
    auto use = [&](uint32_t& i) { if (!i || i >= to.size()) return; if (!to[i]) { to[i] = uint32_t(keep.size()); keep.push_back(std::move(b.strings[i])); } i = to[i]; };
    for (auto& c : b.sheet.cells) { use(c.text); use(c.formula); }
    b.strings = std::move(keep);
}
}

bool SheetModel::Load(const std::wstring& path, Job& job, std::wstring& err) {
    if (!sheetfile::Open(path, file_, job, err)) return false;
    auto read = [&](size_t i, std::wstring& why) {
        auto b = std::make_shared<Book>();
        b->edit = true;
        try { if (!ReadXlsx(path, i, *b, why, [&] { return job.Cancelled(); })) return std::shared_ptr<Book>(); }
        catch (const std::exception&) { why = L"not enough memory"; return std::shared_ptr<Book>(); }
        return b;
    };
    auto first = read(0, err);
    if (!first) return false;
    const size_t n = first->names.size();
    if (n > 1) Compact(*first);
    books_.assign(n, nullptr);
    books_[0] = first;
    std::atomic<size_t> next{1}, cells{first->sheet.cells.size()}, done{1};
    std::mutex mx;
    std::wstring bad;
    std::vector<std::thread> team;
    for (size_t t = 0; t < std::min<size_t>({n - 1, 4, std::max(1u, std::thread::hardware_concurrency() / 2)}); ++t) team.emplace_back([&] {
        for (size_t i; (i = next++) < n && !job.Cancelled();) {
            { std::lock_guard<std::mutex> l(mx); if (!bad.empty()) return; }
            std::wstring why;
            auto b = cells > kMost ? nullptr : read(i, why);
            if (b) { Compact(*b); cells += b->sheet.cells.size(); }
            std::lock_guard<std::mutex> l(mx);
            if (!b) { if (bad.empty()) bad = why.empty() ? L" " : why; return; }
            books_[i] = b;
            job.Progress(0.7f * float(++done) / float(n));
        }
    });
    for (auto& t : team) t.join();
    if (job.Cancelled()) { err = L"cancelled"; return false; }
    if (cells > kMost) { err = L"it has more than 1.5 million cells. Use Excel for this one"; return false; }
    if (!bad.empty()) { err = bad; return false; }
    edits_.assign(n, {});
    made_.assign(n, {});
    engine_.Build(books_, [&] { return job.Cancelled(); });
    job.Progress(0.95f);
    sheetfile::CheckSheets(file_, books_, job);
    // Formulas without a result: scripts write such files, and Excel fills them in when it opens one.
    std::vector<uint64_t> bare;
    for (size_t i = 0; i < n; ++i) for (int r = 0; r < books_[i]->sheet.rows; ++r) for (auto c = books_[i]->sheet.RowBegin(r); c != books_[i]->sheet.RowEnd(r); ++c)
        if (c->formula && c->kind == Cell::Empty) bare.push_back(calc::At(int(i), r, c->col));
    if (!bare.empty() && !job.Cancelled()) {
        std::vector<CellChange> list;
        Calculate(list, bare);
        Write(list, true);
        Settle(list, true);
    }
    sheetfile::ReadProps(file_, was);
    for (int i = 0; i < 6; ++i) props[i] = was[i];
    return !job.Cancelled();
}

int SheetModel::First() const { for (size_t i = 0; i < books_.size(); ++i) if (!books_[0]->hidden[i]) return int(i); return 0; }

bool SheetModel::Save(const std::wstring& tmp, Job& job, std::wstring& err) const {
    sheetfile::Edits e;
    e.sheets = edits_;
    e.ops = ops_;
    e.stale = StaleCount() != 0;
    e.clearPersonal = clearPersonal;
    for (int i = 0; i < 6; ++i) { e.props[i] = props[i]; e.was[i] = was[i]; }
    for (size_t s = 0; s < edits_.size() && !e.formulas; ++s) for (auto& [k, m] : edits_[s].cells) {
        if (m.value != Mark::Content) continue;
        const int r = int(k >> 16), c = int(k & 0xFFFF);
        const Cell* x = books_[s]->sheet.At(r, c);
        if ((x && x->formula) || hadFormula_.count(calc::At(int(s), r, c))) { e.formulas = true; break; }
    }
    return sheetfile::Save(file_, books_, e, tmp, job, err);
}

// ------------------------------------------------------------------ what may be changed
std::wstring SheetModel::Locked(int sheet, int r, int c) const {
    if (file_.readOnly) return file_.message;
    const Sheet& s = books_[size_t(sheet)]->sheet;
    if (s.locked) return L"This sheet is protected. Unprotect it in Excel first.";
    auto in = [&](const Range& a) { return r >= a.r0 && r <= a.r1 && c >= a.c0 && c <= a.c1; };
    for (auto& a : s.arrays) if (in(a)) return L"This cell belongs to an array formula or data table. Change it in Excel.";
    for (auto& a : s.pivots) if (in(a)) return L"This cell belongs to a pivot table. Change it in Excel.";
    for (auto& t : s.tables) if (t.total && in(t.area) && r > t.area.r1 - t.total) return L"This is the total row of a table. Change it in Excel.";
    return {};
}

std::wstring SheetModel::Blocked(const Op& op) const {
    if (file_.readOnly) return file_.message;
    const Sheet& s = books_[size_t(op.sheet)]->sheet;
    if (s.locked) return L"This sheet is protected. Unprotect it in Excel first.";
    const std::wstring what = op.rows ? L"rows" : L"columns";
    if (const auto& why = file_.fixed[size_t(op.sheet)]; !why.empty()) return L"Pluto can't move " + what + L" here: " + why + L".";
    if (op.insert && (op.rows ? s.rows + op.count > kSheetRows : s.cols + op.count > kSheetCols)) return L"There is no room for more " + what + L".";
    const int end = op.at + op.count;
    for (auto& t : s.tables) {
        const Range& a = t.area;
        if (op.rows) {
            if (op.insert || end <= a.r0 || op.at > a.r1) continue;
            if (op.at < a.r0 + t.head || end > a.r1 + 1 - t.total) return L"The first or last row of the table \"" + t.name + L"\" can only be deleted in Excel.";
            if (op.at <= a.r0 + t.head && end >= a.r1 + 1 - t.total) return L"A table needs at least one row.";
        } else if (op.insert ? op.at > a.c0 && op.at <= a.c1 : op.at <= a.c1 && end > a.c0) return L"The columns of the table \"" + t.name + L"\" can only be changed in Excel.";
    }
    return {};
}

int SheetModel::ColStyle(int sheet, int c) const { for (auto& [r, s] : books_[size_t(sheet)]->sheet.colStyles) if (c >= r.c0 && c <= r.c1) return int(s); return 0; }

uint32_t SheetModel::StyleOf(int sheet, uint32_t base, const Look& look) {
    if (!look.has) return base;
    Book& b = *books_[size_t(sheet)];
    auto [it, fresh] = made_[size_t(sheet)].try_emplace({base, look}, 0u);
    if (fresh) {
        Style s = b.styles[base < b.styles.size() ? base : 0];
        look.To(s);
        it->second = uint32_t(b.styles.size());
        b.styles.push_back(std::move(s));
    }
    return it->second;
}

void SheetModel::Origin(int sheet, int r, int c, int& base, Look& look) const {
    look = {};
    const State s = At(sheet, r, c);
    if (s.marked && s.mark.base >= 0) { base = s.mark.base; look = s.mark.look; return; }
    base = !s.there ? ColStyle(sheet, c) : s.raw >= 0 ? int(s.raw) : int(s.cell.style);
    if (size_t(base) >= books_[size_t(sheet)]->fileStyles) base = 0;
}

// ------------------------------------------------------------------ cells
SheetModel::State SheetModel::At(int sheet, int r, int c) const {
    State s;
    const Sheet& sh = books_[size_t(sheet)]->sheet;
    const uint64_t k = Key(r, c);
    if (const Cell* x = sh.At(r, c)) {
        s.there = true;
        s.cell = *x;
        if (auto p = sh.plain.find(k); p != sh.plain.end()) s.cell.style = p->second;
        if (auto p = sh.raw.find(k); p != sh.raw.end()) s.raw = p->second;
    }
    s.cell.col = uint16_t(c);
    const auto& m = edits_[size_t(sheet)].cells;
    if (auto it = m.find(k); it != m.end()) { s.marked = true; s.mark = it->second; }
    return s;
}

void SheetModel::Write(std::vector<CellChange>& list, bool now) {
    std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return std::tie(a.sheet, a.r, a.c) < std::tie(b.sheet, b.r, b.c); });
    for (size_t i = 0; i < list.size();) {
        const int sheet = list[i].sheet;
        size_t end = i;
        Sheet& s = books_[size_t(sheet)]->sheet;
        auto& marks = edits_[size_t(sheet)].cells;
        bool build = false;
        for (; end < list.size() && list[end].sheet == sheet; ++end) {
            const auto& ch = list[end];
            const State& st = now ? ch.now : ch.was;
            const uint64_t k = Key(ch.r, ch.c);
            if (st.marked) marks[k] = st.mark; else marks.erase(k);
            s.plain.erase(k);
            if (st.raw >= 0) s.raw[k] = uint32_t(st.raw); else s.raw.erase(k);
            const Cell* x = s.At(ch.r, ch.c);
            if (x && st.there) *const_cast<Cell*>(x) = st.cell;
            else build |= (x != nullptr) != st.there;
        }
        if (build) {
            std::vector<Cell> cells;
            cells.reserve(s.cells.size() + (end - i));
            const int rows = std::max(s.rows, list[end - 1].r + 1);
            std::vector<uint32_t> start;
            start.reserve(size_t(rows) + 1);
            size_t at = i;
            for (int r = 0; r < rows; ++r) {
                start.push_back(uint32_t(cells.size()));
                auto x = s.RowBegin(r), z = s.RowEnd(r);
                if (at == end || list[at].r != r) { if (x != z) cells.insert(cells.end(), x, z); continue; }
                for (;;) {
                    const bool mine = at < end && list[at].r == r;
                    if (!mine) { cells.insert(cells.end(), x, z); break; }
                    if (x != z && x->col < list[at].c) { cells.push_back(*x++); continue; }
                    if (x != z && x->col == list[at].c) ++x;
                    const State& st = now ? list[at].now : list[at].was;
                    if (st.there) cells.push_back(st.cell);
                    ++at;
                }
            }
            start.push_back(uint32_t(cells.size()));
            while (start.size() > 1 && start[start.size() - 2] == start.back()) start.pop_back();
            s.cells = std::move(cells);
            s.rowStart = std::move(start);
            s.rows = int(s.rowStart.size()) - 1;
            s.cols = 0;
            for (auto& c : s.cells) s.cols = std::max(s.cols, int(c.col) + 1);
        }
        i = end;
    }
}

// Everything that follows from the cells: which formulas there are, colours, heights, the names of table columns.
void SheetModel::Settle(const std::vector<CellChange>& list, bool now) {
    std::set<int> sheets;
    std::set<std::pair<int, int>> rows;
    for (auto& ch : list) {
        const State &to = now ? ch.now : ch.was, &from = now ? ch.was : ch.now;
        if (to.cell.formula != from.cell.formula || to.there != from.there) engine_.Update(ch.sheet, ch.r, ch.c);
        sheets.insert(ch.sheet);
        if (rows.size() < 2000) rows.insert({ch.sheet, ch.r});
    }
    for (int i : sheets) {
        Book& b = *books_[size_t(i)];
        if (b.recolor) {
            if (b.sheet.cells.size() < 150000) b.recolor(b, 0, b.sheet.rows - 1);
            else for (auto& ch : list) if (ch.sheet == i) b.recolor(b, ch.r, ch.r);
        }
        Headings(i);
    }
    for (auto& [s, r] : rows) FitRow(s, r);
    if (changed) for (int i : sheets) changed(i);
}

void SheetModel::Headings(int sheet) {
    Book& b = *books_[size_t(sheet)];
    for (auto& t : b.sheet.tables) if (t.head) for (int c = t.area.c0; c <= t.area.c1; ++c) {
        const size_t i = size_t(c - t.area.c0);
        if (const Cell* x = b.sheet.At(t.area.r0, c); x && x->kind == Cell::Text && i < t.columns.size()) t.columns[i] = b.Text(x->text);
    }
}

// Rows grow with wrapped words, unless somebody chose their height. A good guess is enough: Excel measures again.
void SheetModel::FitRow(int sheet, int r) {
    Book& b = *books_[size_t(sheet)];
    Sheet& s = b.sheet;
    if (std::find(s.fixedRows.begin(), s.fixedRows.end(), r) != s.fixedRows.end()) return;
    if (auto it = s.rowHeights.find(r); it != s.rowHeights.end() && it->second <= 0) return;
    float h = 0;
    for (auto c = s.RowBegin(r); c != s.RowEnd(r); ++c) {
        const Style& st = b.styles[c->style < b.styles.size() ? c->style : 0];
        if (!st.wrap || c->kind != Cell::Text) continue;
        bool merged = false;
        for (auto& m : s.merges) merged |= r >= m.r0 && r <= m.r1 && c->col >= m.c0 && c->col <= m.c1;
        if (merged) continue;
        const float px = st.size * 96 / 72, w = c->col < s.colWidths.size() && s.colWidths[c->col] >= 0 ? s.colWidths[c->col] : s.colW;
        const float chars = std::max(1.f, (w - 6) / (px * 0.5f));
        float lines = 0;
        const std::wstring& t = b.Text(c->text);
        for (size_t i = 0; i <= t.size();) { size_t e = t.find(L'\n', i); if (e == t.npos) e = t.size(); lines += std::max(1.f, std::ceil(float(e - i) / chars)); i = e + 1; }
        h = std::max(h, std::min(lines * px * 1.33f + 2, 546.f));
    }
    if (h > s.rowH + 1) s.rowHeights[r] = h;
    else if (h > 0) s.rowHeights.erase(r);
}

// Works out the formulas behind these cells and adds what they changed to the list.
void SheetModel::Calculate(std::vector<CellChange>& list, const std::vector<uint64_t>& keys) {
    std::unordered_map<uint64_t, size_t> index;
    for (size_t i = 0; i < list.size(); ++i) index[calc::At(list[i].sheet, list[i].r, list[i].c)] = i;
    for (auto& ch : engine_.Recalc(keys)) {
        const auto it = index.find(calc::At(ch.sheet, ch.r, ch.c));
        if (it != index.end()) { auto& n = list[it->second].now; n.cell.kind = ch.now.kind; n.cell.num = ch.now.num; n.cell.text = ch.now.text; if (!n.marked) { n.marked = true; n.mark.value = Mark::Result; } continue; }
        CellChange c{ch.sheet, ch.r, ch.c, At(ch.sheet, ch.r, ch.c), {}};
        c.now = c.was;
        c.was.cell.kind = ch.was.kind; c.was.cell.num = ch.was.num; c.was.cell.text = ch.was.text;
        c.now.marked = true;
        if (c.now.mark.value == Mark::Same) c.now.mark.value = Mark::Result;
        list.push_back(c);
    }
}

void SheetModel::Flip(Cells& c, bool now) {
    Write(c.list, now);
    Settle(c.list, now);
    if (c.staleWas) engine_.SetStale(now ? *c.staleNow : *c.staleWas);
}

SheetModel::Step SheetModel::Change(const std::vector<Want>& wants) {
    Step step;
    auto cells = std::make_shared<Cells>();
    auto stale = std::make_shared<std::unordered_set<uint64_t>>(engine_.AllStale());
    std::vector<uint64_t> keys;
    std::unordered_map<uint64_t, size_t> seen;
    for (auto& w : wants) {
        if (w.r < 0 || w.c < 0 || w.r >= kSheetRows || w.c >= kSheetCols) { ++step.skipped; continue; }
        Book& b = *books_[size_t(w.sheet)];
        if (auto why = Locked(w.sheet, w.r, w.c); !why.empty()) { ++step.skipped; step.why = std::move(why); continue; }
        if (w.what && (w.what->kind != Cell::Empty || !w.what->formula.empty())) {
            bool inside = false;                // of a merged cell, where nobody would see it
            for (auto& m : b.sheet.merges) inside |= w.r >= m.r0 && w.r <= m.r1 && w.c >= m.c0 && w.c <= m.c1 && (w.r != m.r0 || w.c != m.c0);
            if (inside) { ++step.skipped; step.why = L"Merged cells hold one value, in the first of them."; continue; }
        }
        std::optional<Typed> what = w.what;
        if (what) for (auto& t : b.sheet.tables) if (t.head && w.r == t.area.r0 && w.c >= t.area.c0 && w.c <= t.area.c1) {
            // The heading of a table column is its name.
            const size_t i = size_t(w.c - t.area.c0);
            const std::wstring now = what->kind == Cell::Number ? FormatNumber(what->num, L"", false) : what->kind == Cell::Bool ? (what->num ? L"TRUE" : L"FALSE") : what->text;
            std::wstring why;
            if (!what->formula.empty() || now.empty()) why = L"The heading of a table column has to be a word.";
            for (size_t k = 0; k < t.columns.size(); ++k) if (k != i && !_wcsicmp(t.columns[k].c_str(), now.c_str())) why = L"This table already has a column with this name.";
            if (why.empty() && i < t.columns.size() && t.columns[i] != now)
                for (auto& o : books_) for (auto& f : o->strings) if (f.size() > 1 && f[0] == L'=' && f.find(L"[") != f.npos && f.find(t.columns[i] + L"]") != f.npos) { why = L"Formulas use the name of this column. Rename it in Excel."; break; }
            if (!why.empty()) { ++step.skipped; step.why = why; what.reset(); }
            else { what->kind = Cell::Text; what->num = 0; what->text = now; what->format.reset(); }
        }
        if (!what && w.base < 0 && !w.look.has) continue;
        const uint64_t key = calc::At(w.sheet, w.r, w.c);
        const auto [it, fresh] = seen.try_emplace(key, cells->list.size());
        if (fresh) { CellChange n{w.sheet, w.r, w.c, At(w.sheet, w.r, w.c), {}}; n.now = n.was; cells->list.push_back(std::move(n)); }
        CellChange& ch = cells->list[it->second];
        State& n = ch.now;
        if (!n.there) n.cell.style = uint32_t(ColStyle(w.sheet, w.c));
        Look look = w.look;
        if (what && what->format && w.base < 0) { look.Add({}); look.has |= Look::Format; look.format = *what->format; }
        if (what && what->kind == Cell::Text && what->text.find(L'\n') != what->text.npos) { look.has |= Look::Wrap; look.on |= Look::Wrap; }
        if (look.has && !file_.looks) {   // no styles one could add to
            look = {};
            if (!what && w.base < 0) { ++step.skipped; step.why = L"Change the look of this workbook in Excel."; continue; }
        }
        if (w.base >= 0) {
            n.mark.base = w.base; n.mark.look = look; n.marked = true; n.there = true; n.raw = -1;
            n.cell.style = StyleOf(w.sheet, uint32_t(w.base), look);
        } else if (look.has) {
            if (n.mark.base < 0) { Look none; Origin(w.sheet, w.r, w.c, n.mark.base, none); }
            n.mark.look.Add(look); n.marked = true; n.there = true;
            if (n.raw >= 0) n.raw = StyleOf(w.sheet, uint32_t(n.raw), look);
            n.cell.style = StyleOf(w.sheet, n.cell.style, look);
        }
        if (what) {
            Cell c = n.cell;
            c.kind = what->kind; c.num = what->num;
            const std::wstring f = c.formula ? b.Text(c.formula) : L"", t = c.text ? b.Text(c.text) : L"";
            if (f != what->formula) c.formula = b.Add(what->formula);
            if (t != what->text) c.text = b.Add(what->text);
            if (c.formula) { const bool same = ch.was.cell.formula == c.formula; c.kind = same ? ch.was.cell.kind : Cell::Empty; c.num = same ? ch.was.cell.num : 0; c.text = same ? ch.was.cell.text : 0; }
            if (c.kind != n.cell.kind || c.num != n.cell.num || c.text != n.cell.text || c.formula != n.cell.formula) {
                if (n.cell.formula) hadFormula_.insert(key);
                n.cell = c; n.marked = true; n.mark.value = Mark::Content;
                if (c.kind != Cell::Empty || c.formula) n.there = true;
                keys.push_back(key);
            }
        }
    }
    std::erase_if(cells->list, [](const CellChange& c) { return c.was.there == c.now.there && c.was.marked == c.now.marked && c.was.mark == c.now.mark && c.was.cell.kind == c.now.cell.kind && c.was.cell.num == c.now.cell.num && c.was.cell.text == c.now.cell.text && c.was.cell.formula == c.now.cell.formula && c.was.cell.style == c.now.cell.style; });
    if (cells->list.empty()) return step;
    step.sheet = cells->list[0].sheet; step.r = cells->list[0].r; step.c = cells->list[0].c;
    Write(cells->list, true);
    for (auto& ch : cells->list) if (ch.was.cell.formula != ch.now.cell.formula || ch.was.there != ch.now.there) engine_.Update(ch.sheet, ch.r, ch.c);
    if (!keys.empty()) Calculate(cells->list, keys);
    Write(cells->list, true);
    if (*stale != engine_.AllStale()) { cells->staleWas = stale; cells->staleNow = std::make_shared<std::unordered_set<uint64_t>>(engine_.AllStale()); }
    Settle(cells->list, true);
    if (cells->staleNow) engine_.SetStale(*cells->staleNow);
    step.bytes = cells->list.size() * sizeof(CellChange) + (cells->staleWas ? (cells->staleWas->size() + cells->staleNow->size()) * 24 : 0);
    step.undo = [this, cells] { Flip(*cells, false); };
    step.redo = [this, cells] { Flip(*cells, true); };
    return step;
}

// ------------------------------------------------------------------ copying and filling
std::vector<SheetModel::Piece> SheetModel::Copy(int sheet, const Range& a) const {
    std::vector<Piece> v;
    const Book& b = *books_[size_t(sheet)];
    for (int r = a.r0; r <= a.r1; ++r) for (int c = a.c0; c <= a.c1; ++c) {
        Piece p{r - a.r0, c - a.c0, {}, 0, {}};
        if (const Cell* x = b.sheet.At(r, c)) { p.what.kind = x->kind; p.what.num = x->num; p.what.text = b.Text(x->text); p.what.formula = b.Text(x->formula); }
        Origin(sheet, r, c, p.base, p.look);
        v.push_back(std::move(p));
    }
    return v;
}

std::vector<SheetModel::Want> SheetModel::Fill(int sheet, const Range& from, const Range& to, bool series) const {
    std::vector<Want> v;
    const Book& b = *books_[size_t(sheet)];
    const auto src = Copy(sheet, from);
    const int h = from.r1 - from.r0 + 1, w = from.c1 - from.c0 + 1;
    const bool down = to.r0 != from.r0 || to.r1 != from.r1;
    auto at = [&](int r, int c) -> const Piece& { return src[size_t(r * w + c)]; };
    // One line of cells across the fill goes on by itself: 1, 2 -> 3, 4; a single date -> the next days; "Week 1" -> "Week 2".
    struct Line { bool on = false; double first = 0, step = 0; std::wstring head; int digits = 0; const std::vector<std::wstring>* names = nullptr; };
    const int lines = down ? w : h, len = down ? h : w;
    std::vector<Line> line(static_cast<size_t>(lines));
    static const auto lists = [] {   // names that follow each other
        std::vector<std::vector<std::wstring>> v;
        for (const wchar_t* where : {L"en-US", static_cast<const wchar_t*>(LOCALE_NAME_USER_DEFAULT)}) for (auto [from, n] : {std::pair<LCTYPE, int>{LOCALE_SDAYNAME1, 7}, {LOCALE_SABBREVDAYNAME1, 7}, {LOCALE_SMONTHNAME1, 12}, {LOCALE_SABBREVMONTHNAME1, 12}}) {
            std::vector<std::wstring> l;
            for (int i = 0; i < n; ++i) { wchar_t w[80] = L""; GetLocaleInfoEx(where, from + LCTYPE(i), w, 80); l.push_back(w); }
            v.push_back(std::move(l));
        }
        return v;
    }();
    if (series) for (int l = 0; l < lines; ++l) {
        Line& s = line[size_t(l)];
        for (auto& names : lists) {
            std::vector<int> at_;
            for (int i = 0; i < len; ++i) {
                const Typed& t = (down ? at(i, l) : at(l, i)).what;
                for (size_t k = 0; k < names.size() && t.kind == Cell::Text && t.formula.empty() && !t.text.empty(); ++k) if (!_wcsicmp(names[k].c_str(), t.text.c_str())) { at_.push_back(int(k)); break; }
            }
            if (at_.size() != size_t(len)) continue;
            s.first = at_[0];
            s.step = len == 1 ? 1 : at_[1] - at_[0];
            s.on = true;
            for (size_t i = 1; i < at_.size(); ++i) if ((at_[i] - at_[i - 1] - int(s.step)) % int(names.size())) s.on = false;
            if (s.on) { s.names = &names; break; }
        }
        if (s.names) continue;
        std::vector<double> n;
        std::wstring head;
        for (int i = 0; i < len; ++i) {
            const Typed& t = (down ? at(i, l) : at(l, i)).what;
            if (!t.formula.empty()) break;
            if (t.kind == Cell::Number && head.empty()) { n.push_back(t.num); continue; }
            if (t.kind != Cell::Text || (i && n.size() != size_t(i))) break;
            size_t d = t.text.size();
            while (d && iswdigit(t.text[d - 1])) --d;
            if (d == t.text.size() || !d || t.text.size() - d > 9 || (i && t.text.substr(0, d) != head) || (!i && !n.empty())) break;
            head = t.text.substr(0, d);
            if (t.text[d] == L'0') s.digits = int(t.text.size() - d);
            n.push_back(_wtoi(t.text.c_str() + d));
        }
        if (n.size() != size_t(len)) continue;
        const Piece& p = down ? at(0, l) : at(l, 0);
        const bool date = head.empty() && IsDateFormat(p.look.has & Look::Format ? p.look.format : b.styles[size_t(p.base) < b.styles.size() ? size_t(p.base) : 0].format);
        if (len == 1 && !date && head.empty()) continue;
        s.first = n[0];
        s.step = len == 1 ? 1 : n[1] - n[0];
        s.head = head;
        s.on = true;
        for (size_t i = 1; i < n.size(); ++i) if (std::fabs(n[i] - n[i - 1] - s.step) > 1e-9 * std::max(1.0, std::fabs(n[i]))) s.on = false;
    }
    for (int r = to.r0; r <= to.r1; ++r) for (int c = to.c0; c <= to.c1; ++c) {
        if (r >= from.r0 && r <= from.r1 && c >= from.c0 && c <= from.c1) continue;
        if (v.size() > kTouch) return {};
        const int dr = r - from.r0, dc = c - from.c0, sr = ((dr % h) + h) % h, sc = ((dc % w) + w) % w;
        const Piece& p = at(sr, sc);
        Want n{sheet, r, c, p.what, p.base, p.look};
        const Line& s = line[size_t(down ? sc : sr)];
        if (!p.what.formula.empty()) n.what->formula = zipw::FromUtf8(ShiftFormula(zipw::ToUtf8(p.what.formula), dr - sr, dc - sc));
        else if (s.on) {
            const double x = s.first + s.step * (down ? dr : dc);
            if (s.names) { const int k = int(s.names->size()); n.what->text = (*s.names)[size_t(((int(x) % k) + k) % k)]; }
            else if (s.head.empty()) n.what->num = std::fabs(x) < 1e15 ? std::round(x * 1e9) / 1e9 : x;
            else if (x < 0) n.what->text = s.head + std::to_wstring(int(-x));
            else n.what->text = s.head + Format(L"%0*d", std::max(1, s.digits), int(x));
        }
        v.push_back(std::move(n));
    }
    return v;
}

// ------------------------------------------------------------------ columns, merged cells, rows that come and go
SheetModel::Step SheetModel::Width(int sheet, int col, float before, float now) {
    Step step;
    if (file_.readOnly || books_[size_t(sheet)]->sheet.locked) { step.why = file_.readOnly ? file_.message : L"This sheet is protected."; return step; }
    auto& w = edits_[size_t(sheet)].widths;
    const std::optional<float> edit = w.count(col) ? std::optional<float>(w[col]) : std::nullopt;
    const auto& widths = books_[size_t(sheet)]->sheet.colWidths;
    const float old = size_t(col) < widths.size() ? widths[size_t(col)] : -1.f;
    (void)before;
    auto put = [this, sheet, col](std::optional<float> e, float px) {
        auto& s = books_[size_t(sheet)]->sheet;
        if (s.colWidths.size() <= size_t(col)) s.colWidths.resize(size_t(col) + 1, -1.f);
        s.colWidths[size_t(col)] = px;
        if (e) edits_[size_t(sheet)].widths[col] = *e; else edits_[size_t(sheet)].widths.erase(col);
        if (changed) changed(sheet);
    };
    step.sheet = sheet; step.r = -1;
    step.undo = [put, edit, old] { put(edit, old); };
    step.redo = [put, now] { put(now, now); };
    step.redo();
    return step;
}

SheetModel::Step SheetModel::Merge(int sheet, const Range& r, bool on) {
    Step step;
    Sheet& s = books_[size_t(sheet)]->sheet;
    step.sheet = sheet; step.r = r.r0; step.c = r.c0;
    if (step.why = Locked(sheet, r.r0, r.c0); !step.why.empty()) return step;
    auto hits = [&](const Range& m) { return m.r1 >= r.r0 && m.r0 <= r.r1 && m.c1 >= r.c0 && m.c0 <= r.c1; };
    for (auto& t : s.tables) if (on && hits(t.area)) { step.why = L"Cells of a table can't be merged."; return step; }
    for (auto& a : s.arrays) if (hits(a)) { step.why = L"Cells of an array formula can't be merged."; return step; }
    auto old = s.merges;
    auto now = old;
    std::erase_if(now, hits);
    Step clear;
    if (on) {
        if (r.r0 == r.r1 && r.c0 == r.c1) { step.why = L"Choose more than one cell to merge."; return step; }
        now.push_back(r);
        std::vector<Want> wants;                // only the first cell keeps its words
        for (int i = r.r0; i <= std::min(r.r1, s.rows - 1); ++i) for (auto c = s.RowBegin(i); c != s.RowEnd(i); ++c) if (c->col >= r.c0 && c->col <= r.c1 && (i != r.r0 || c->col != r.c0) && (c->kind != Cell::Empty || c->formula)) wants.push_back({sheet, i, c->col, Typed{}, -1, {}});
        clear = Change(wants);
        if (clear.skipped) { if (clear) clear.undo(); step.why = clear.why; return step; }
    } else if (now.size() == old.size()) { step.why = L"There are no merged cells here."; return step; }
    const bool edited = edits_[size_t(sheet)].merges;
    auto put = [this, sheet](const std::vector<Range>& m, bool e) { books_[size_t(sheet)]->sheet.merges = m; edits_[size_t(sheet)].merges = e; if (changed) changed(sheet); };
    step.undo = [=] { put(old, edited); if (clear) clear.undo(); };
    step.redo = [=] { if (clear) clear.redo(); put(now, true); };
    put(now, true);
    step.bytes = clear.bytes + (old.size() + now.size()) * sizeof(Range);
    return step;
}

SheetModel::Step SheetModel::Apply(const Op& op) {
    Step step;
    if (step.why = Blocked(op); !step.why.empty()) return step;
    step.sheet = op.sheet; step.r = op.rows ? op.at : 0; step.c = op.rows ? 0 : op.at;
    const std::wstring moved = books_[0]->names[size_t(op.sheet)];
    auto same = [](const Range& a, const Range& b) { return a.r0 == b.r0 && a.r1 == b.r1 && a.c0 == b.c0 && a.c1 == b.c1; };

    struct Words { int sheet, r, c; uint32_t was, now; };
    struct All {
        Sheet was, now;
        sheetfile::SheetEdits editsWas, editsNow;
        std::vector<Words> words;               // formulas of the other sheets
        std::vector<std::vector<Book::Name>> namesWas, namesNow;
        std::vector<Book::Rule> rulesWas, rulesNow;
        std::unordered_set<uint64_t> staleWas, staleNow, hadWas, hadNow;
        Cells after;
    };
    auto a = std::make_shared<All>();
    Book& b = *books_[size_t(op.sheet)];
    a->was = b.sheet;
    a->editsWas = edits_[size_t(op.sheet)];
    a->staleWas = engine_.AllStale();
    a->hadWas = hadFormula_;
    std::vector<uint64_t> touched;

    // The sheet itself.
    Sheet n = b.sheet;
    Builder build;
    for (int r = 0; r < b.sheet.rows; ++r) {
        const int nr = op.rows ? Move(r, op) : r;
        if (nr < 0) continue;
        for (auto x = b.sheet.RowBegin(r); x != b.sheet.RowEnd(r); ++x) {
            const int nc = op.rows ? x->col : Move(int(x->col), op);
            if (nc < 0) continue;
            Cell c = *x;
            c.col = uint16_t(nc);
            if (c.formula) {
                const std::wstring f = b.Text(c.formula), to = sheetfile::MoveRefs(f, true, moved, op);
                if (to != f) { c.formula = b.Add(to); touched.push_back(calc::At(op.sheet, nr, nc)); }
            }
            build.Add(nr, c);
        }
    }
    n.cells.clear(); n.rowStart.clear(); n.rows = n.cols = 0;
    build.Finish(n);
    auto keyed = [&](auto& m) {
        std::remove_reference_t<decltype(m)> to;
        for (auto& [k, v] : m) { int r = int(k >> 16), c = int(k & 0xFFFF); (op.rows ? r : c) = Move(op.rows ? r : c, op); if (r >= 0 && c >= 0) to[Key(r, c)] = v; }
        m = std::move(to);
    };
    keyed(n.links); keyed(n.notes); keyed(n.plain); keyed(n.raw);
    auto ranges = [&](std::vector<Range>& v) { std::erase_if(v, [&](Range& r) { return !Move(r, op); }); };
    ranges(n.merges);
    std::erase_if(n.merges, [](const Range& r) { return r.r0 == r.r1 && r.c0 == r.c1; });
    for (auto& t : n.tables) Move(t.area, op);
    if (op.rows) {
        n.rowHeights.clear();
        for (auto& [r, h] : b.sheet.rowHeights) if (const int to = Move(r, op); to >= 0) n.rowHeights[to] = h;
        n.fixedRows.clear();
        for (int r : b.sheet.fixedRows) if (const int to = Move(r, op); to >= 0) n.fixedRows.push_back(to);
    } else {
        if (op.at < int(n.colWidths.size())) {
            if (op.insert) n.colWidths.insert(n.colWidths.begin() + op.at, size_t(op.count), op.at && n.colWidths[size_t(op.at) - 1] == n.colWidths[size_t(op.at)] ? n.colWidths[size_t(op.at)] : -1.f);
            else n.colWidths.erase(n.colWidths.begin() + op.at, n.colWidths.begin() + std::min(op.at + op.count, int(n.colWidths.size())));
        }
        std::erase_if(n.colStyles, [&](auto& s) { return !Move(s.first, op); });
    }
    a->now = std::move(n);
    a->editsNow = a->editsWas;
    { std::map<uint64_t, Mark> to; for (auto& [k, v] : a->editsWas.cells) { int r = int(k >> 16), c = int(k & 0xFFFF); (op.rows ? r : c) = Move(op.rows ? r : c, op); if (r >= 0 && c >= 0) to[Key(r, c)] = v; } a->editsNow.cells = std::move(to); }
    if (!op.rows) { a->editsNow.widths.clear(); for (auto& [c, w] : a->editsWas.widths) if (const int to = Move(c, op); to >= 0) a->editsNow.widths[to] = w; }

    // Conditional formats, the formulas of the others, and the names.
    if (b.rules) {
        b.rules(a->rulesWas, false);
        a->rulesNow = a->rulesWas;
        for (auto& r : a->rulesNow) {
            const Range first = r.where.empty() ? Range{} : r.where[0];
            for (auto& f : r.formula) f = zipw::ToUtf8(sheetfile::MoveRule(zipw::FromUtf8(f), true, moved, op, &first));
            ranges(r.where);
        }
    }
    for (size_t i = 0; i < books_.size(); ++i) {
        Book& o = *books_[i];
        a->namesWas.push_back(o.defined);
        for (auto& d : o.defined) d.text = sheetfile::MoveRefs(d.text, false, moved, op);
        a->namesNow.push_back(o.defined);
        if (int(i) == op.sheet) continue;
        for (int r = 0; r < o.sheet.rows; ++r) for (auto x = o.sheet.RowBegin(r); x != o.sheet.RowEnd(r); ++x) {
            if (!x->formula || o.Text(x->formula).find(L'!') == std::wstring::npos) continue;
            const std::wstring f = o.Text(x->formula), to = sheetfile::MoveRefs(f, false, moved, op);
            if (to != f) { a->words.push_back({int(i), r, x->col, x->formula, o.Add(to)}); touched.push_back(calc::At(int(i), r, x->col)); }
        }
    }
    auto shift = [&](const std::unordered_set<uint64_t>& v) {
        std::unordered_set<uint64_t> to;
        for (uint64_t k : v) {
            if (int(k >> 34) != op.sheet) { to.insert(k); continue; }
            int r = int(k >> 14 & 0xFFFFF), c = int(k & 0x3FFF);
            (op.rows ? r : c) = Move(op.rows ? r : c, op);
            if (r >= 0 && c >= 0) to.insert(calc::At(op.sheet, r, c));
        }
        return to;
    };
    a->hadNow = shift(a->hadWas);
    a->staleNow = shift(a->staleWas);
    (void)same;

    auto put = [this, a, op](bool now) {
        Book& s = *books_[size_t(op.sheet)];
        s.sheet = now ? a->now : a->was;
        edits_[size_t(op.sheet)] = now ? a->editsNow : a->editsWas;
        for (auto& w : a->words) const_cast<Cell*>(books_[size_t(w.sheet)]->sheet.At(w.r, w.c))->formula = now ? w.now : w.was;
        for (size_t i = 0; i < books_.size(); ++i) books_[i]->defined = now ? a->namesNow[i] : a->namesWas[i];
        if (s.rules) { auto r = now ? a->rulesNow : a->rulesWas; s.rules(r, true); }
        hadFormula_ = now ? a->hadNow : a->hadWas;
        if (now) ops_.push_back(op); else ops_.pop_back();
        engine_.Build(books_, [] { return false; });
        engine_.SetStale(now ? a->staleNow : a->staleWas);
        if (s.recolor) s.recolor(s, 0, s.sheet.rows - 1);
    };
    put(true);
    Calculate(a->after.list, touched);
    Write(a->after.list, true);
    a->staleNow = engine_.AllStale();
    Settle(a->after.list, true);
    if (changed) for (size_t i = 0; i < books_.size(); ++i) changed(int(i));
    step.bytes = 2 * a->was.cells.size() * sizeof(Cell);
    step.undo = [this, a, put] { Write(a->after.list, false); put(false); if (changed) for (size_t i = 0; i < books_.size(); ++i) changed(int(i)); };
    step.redo = [this, a, put] { put(true); Write(a->after.list, true); Settle(a->after.list, true); engine_.SetStale(a->staleNow); if (changed) for (size_t i = 0; i < books_.size(); ++i) changed(int(i)); };
    return step;
}

} // namespace glimpse::edit
