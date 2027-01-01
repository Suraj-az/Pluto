// Pluto "files" module - Excel workbooks (xlsx, xlsm, xltx): one worksheet with its values, formulas, look and layout.
// Everything comes out of the package itself: nothing is calculated, no link is followed, no macro is looked at.
#include "fil_xl.h"
#include <cmath>
#include <map>

namespace glimpse::fil::sheet {
namespace {

using namespace opc;
constexpr size_t kMaxPart = 192u << 20, kMaxStrings = 96u << 20;
// ---------------------------------------------------------------- colours
// "_x000D_" is how the format writes a character XML can't hold.
std::wstring Escapes(std::wstring s) {
    for (size_t p = 0; (p = s.find(L"_x", p)) != std::wstring::npos; ++p) {
        if (p + 7 > s.size() || s[p + 6] != L'_' || s.find_first_not_of(L"0123456789abcdefABCDEF", p + 2) != p + 6) continue;
        s.replace(p, 7, 1, wchar_t(wcstoul(s.substr(p + 2, 4).c_str(), nullptr, 16)));
    }
    std::erase(s, L'\r');
    return s;
}

// ---------------------------------------------------------------- styles.xml
struct Styles {
    std::vector<Style> dxf;
    std::vector<uint32_t> dxfHas;   // which parts a conditional format sets: 1 fill, 2 colour, 4 bold, 8 italic, 16 underline, 32 strike, 64 borders
};

void ReadStyles(const std::string& xml, const Theme& th, Book& b, Styles& out) {
    struct Fill { uint32_t c = kNone; };
    struct Border { uint32_t c[4] = {kNone, kNone, kNone, kNone}; uint8_t w[4] = {}; };
    std::vector<Style> fonts, cells;
    std::vector<Fill> fills;
    std::vector<Border> borders;
    std::map<int, std::wstring> formats;
    Xml x(xml);
    Tag t;
    std::string_view text;
    std::string group;
    Style* font = nullptr;
    uint32_t* has = nullptr;
    Border* border = nullptr;
    Style dx;
    uint32_t dxHas = 0, fg = kNone, bg = kNone;
    std::string pattern;
    int side = -1;
    bool inDxf = false;
    Border dxBorder;
    auto endFill = [&](bool dxf) {
        // A conditional format keeps its colour in bgColor, a cell in fgColor. Patterns become their mix.
        uint32_t c = kNone;
        if (dxf) c = bg != kNone ? bg : fg;
        else if (pattern == "solid") c = fg;
        else if (!pattern.empty() && pattern != "none") {
            const uint32_t f = fg == kNone ? 0 : fg, g = bg == kNone ? 0xFFFFFF : bg;
            const double k = pattern == "gray0625" ? 0.06 : pattern == "gray125" ? 0.125 : pattern == "lightGray" ? 0.25 : pattern == "darkGray" ? 0.75 : pattern == "mediumGray" ? 0.5 : 0.3;
            auto mix = [&](int s) { return uint32_t((f >> s & 255) * k + (g >> s & 255) * (1 - k)) << s; };
            c = mix(16) | mix(8) | mix(0);
        }
        return c;
    };
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k != 1) continue;
        const auto q = Local(t.qname);
        if (q == "fonts" || q == "fills" || q == "borders" || q == "cellXfs" || q == "cellStyleXfs" || q == "dxfs" || q == "numFmts" || q == "indexedColors") {
            group = t.close || t.self ? "" : std::string(q);
            if (q == "indexedColors") const_cast<Theme&>(th).indexed.clear();
            continue;
        }
        if (q == "rgbColor" && group == "indexedColors") { const_cast<Theme&>(th).indexed.push_back(uint32_t(strtoul(Attr(t.attrs, "rgb").c_str(), nullptr, 16)) & 0xFFFFFF); continue; }
        if (q == "numFmt" && !t.close) {
            if (group == "numFmts") formats[atoi(Attr(t.attrs, "numFmtId").c_str())] = Wide(Attr(t.attrs, "formatCode"));
            continue;
        }
        if (q == "dxf") {
            if (!t.close) { inDxf = true; dx = Style{}; dxHas = 0; dxBorder = {}; }
            if (t.close || t.self) { for (int i = 0; i < 4; ++i) { dx.edge[i] = dxBorder.c[i]; dx.edgeW[i] = dxBorder.w[i]; } out.dxf.push_back(dx); out.dxfHas.push_back(dxHas); inDxf = false; }
            continue;
        }
        if (q == "font") {
            if (!t.close) {
                if (inDxf) { font = &dx; has = &dxHas; }
                else if (group == "fonts") { fonts.emplace_back(); font = &fonts.back(); has = nullptr; }
            }
            if (t.close || t.self) font = nullptr;
            continue;
        }
        if (font && !t.close) {
            const bool on = On(t.attrs, "val", true);
            uint32_t bit = 0;
            if (q == "b") { font->bold = on; bit = 4; }
            else if (q == "i") { font->italic = on; bit = 8; }
            else if (q == "u") { font->underline = Attr(t.attrs, "val") != "none"; bit = 16; }
            else if (q == "strike") { font->strike = on; bit = 32; }
            else if (q == "sz") font->size = float(std::clamp(Num(Attr(t.attrs, "val"), 11), 1.0, 400.0));
            else if (q == "name") font->font = Wide(Attr(t.attrs, "val")).substr(0, 60);
            else if (q == "color") { font->color = th.Of(t.attrs); bit = 2; }
            if (has) *has |= bit;
            continue;
        }
        if (q == "fill") {
            if (!t.close) { fg = bg = kNone; pattern.clear(); }
            if (t.close || t.self) {
                const uint32_t c = endFill(inDxf);
                if (inDxf) { dx.fill = c; if (c != kNone) dxHas |= 1; }
                else if (group == "fills") fills.push_back({c});
            }
            continue;
        }
        if (q == "patternFill" && !t.close) { pattern = Attr(t.attrs, "patternType"); if (pattern.empty() && inDxf) pattern = "solid"; continue; }
        if (q == "gradientFill" && !t.close) { pattern = "solid"; continue; }
        if (q == "fgColor") { if (!t.close) fg = th.Of(t.attrs); continue; }
        if (q == "bgColor") { if (!t.close) bg = th.Of(t.attrs); continue; }
        if (q == "border") {
            if (!t.close) { if (inDxf) { border = &dxBorder; dxHas |= 64; } else if (group == "borders") { borders.emplace_back(); border = &borders.back(); } }
            if (t.close || t.self) border = nullptr;
            continue;
        }
        if (border && (q == "left" || q == "start" || q == "top" || q == "right" || q == "end" || q == "bottom" || q == "diagonal" || q == "vertical" || q == "horizontal")) {
            side = q == "left" || q == "start" ? 0 : q == "top" ? 1 : q == "right" || q == "end" ? 2 : q == "bottom" ? 3 : -1;
            const auto s = Attr(t.attrs, "style");
            if (!t.close && side >= 0 && !s.empty() && s != "none") {
                border->w[side] = s == "thick" || s == "double" ? 3 : s.rfind("medium", 0) == 0 ? 2 : 1;
                border->c[side] = 0x000000;
            }
            if (t.close || t.self) side = -1;
            continue;
        }
        if (q == "color" && !t.close) {
            const uint32_t c = th.Of(t.attrs);
            if (border && side >= 0 && border->w[side]) { if (c != kNone) border->c[side] = c; }
            else if (pattern == "solid" && fg == kNone) fg = c;   // the first stop of a gradient
            continue;
        }
        if (q == "xf" && group == "cellXfs") {
            if (t.close) continue;
            auto idx = [&](const char* a) { return size_t(std::max(0, atoi(Attr(t.attrs, a).c_str()))); };
            const size_t f = idx("fontId"), l = idx("fillId"), bo = idx("borderId");
            Style s = f < fonts.size() ? fonts[f] : Style{};
            if (l < fills.size()) s.fill = fills[l].c;
            if (bo < borders.size()) for (int i = 0; i < 4; ++i) { s.edge[i] = borders[bo].c[i]; s.edgeW[i] = borders[bo].w[i]; }
            const int id = atoi(Attr(t.attrs, "numFmtId").c_str());
            const auto it = formats.find(id);
            s.format = it != formats.end() ? it->second : BuiltinFormat(id);
            if (s.format == L"General") s.format.clear();
            cells.push_back(std::move(s));
            continue;
        }
        if (q == "alignment" && !t.close && group == "cellXfs" && !cells.empty()) {
            Style& s = cells.back();
            const auto h = Attr(t.attrs, "horizontal"), v = Attr(t.attrs, "vertical");
            s.align = h == "left" || h == "justify" || h == "fill" ? 1 : h == "center" || h == "centerContinuous" || h == "distributed" ? 2 : h == "right" ? 3 : 0;
            s.valign = v == "top" || v == "justify" ? 0 : v == "center" || v == "distributed" ? 1 : 2;
            s.wrap = On(t.attrs, "wrapText") || h == "justify" || h == "distributed";
            s.indent = uint8_t(std::clamp(atoi(Attr(t.attrs, "indent").c_str()), 0, 60));
        }
    }
    if (!cells.empty()) b.styles = std::move(cells);
}

// ---------------------------------------------------------------- shared formulas
// "B2*$C$1" two rows further down is "B4*$C$1".
std::string Shift(const std::string& f, int dr, int dc) {
    std::string o;
    bool quote = false;
    for (size_t i = 0; i < f.size();) {
        const char c = f[i];
        if (c == '"' || c == '\'') { quote = !quote; o += c; ++i; continue; }
        const bool start = !quote && (c == '$' || isalpha(static_cast<unsigned char>(c))) && (i == 0 || !(isalnum(static_cast<unsigned char>(f[i - 1])) || f[i - 1] == '_' || f[i - 1] == '.' || f[i - 1] == '$'));
        if (!start) { o += c; ++i; continue; }
        size_t e = i;
        while (e < f.size() && (isalnum(static_cast<unsigned char>(f[e])) || f[e] == '$' || f[e] == '_' || f[e] == '.')) ++e;
        const std::string w = f.substr(i, e - i);
        int r = 0, col = 0;
        if ((e < f.size() && (f[e] == '(' || f[e] == '!')) || !ParseRef(w, r, col)) { o += w; i = e; continue; }
        const bool fixC = w[0] == '$', fixR = w.find('$', 1) != std::string::npos;
        r += fixR ? 0 : dr;
        col += fixC ? 0 : dc;
        if (r < 0 || col < 0) o += "#REF!";
        else o += (fixC ? "$" : "") + WideToUtf8(ColName(col)) + (fixR ? "$" : "") + std::to_string(r + 1);
        i = e;
    }
    return o;
}

std::vector<Range> Ranges(const std::string& s) {   // "A1:B2 D4"
    std::vector<Range> v;
    for (size_t i = 0; i < s.size() && v.size() < 4096;) {
        size_t e = s.find(' ', i);
        if (e == std::string::npos) e = s.size();
        const std::string_view one = std::string_view(s).substr(i, e - i);
        const size_t c = one.find(':');
        Range r{};
        if (ParseRef(one.substr(0, c), r.r0, r.c0)) {
            if (c == std::string_view::npos) { r.r1 = r.r0; r.c1 = r.c0; v.push_back(r); }
            else if (ParseRef(one.substr(c + 1), r.r1, r.c1) && r.r1 >= r.r0 && r.c1 >= r.c0) v.push_back(r);
        }
        i = e + 1;
    }
    return v;
}

// ---------------------------------------------------------------- conditional formats
// The kinds that need no calculation: comparing with a value, words in the cell, and =$C2="Done". The others are left out.
struct Rule {
    std::vector<Range> where;
    std::string type, op, text;
    std::vector<std::string> formula;
    int dxf = -1, priority = 0;
    bool stopIf = false;
};

std::wstring Folded(std::wstring s) { return ToLower(s); }
bool Literal(const std::string& f, std::wstring& text, double& num, bool& isText) {
    if (f.size() >= 2 && f.front() == '"' && f.back() == '"') {
        std::string s = f.substr(1, f.size() - 2);
        for (size_t p = 0; (p = s.find("\"\"", p)) != std::string::npos; ++p) s.erase(p, 1);
        if (f.find('&') != std::string::npos && s.find('"') != std::string::npos) return false;
        text = Folded(Wide(s)); isText = true;
        return true;
    }
    char* e = nullptr;
    num = strtod(f.c_str(), &e);
    isText = false;
    return !f.empty() && e == f.c_str() + f.size();
}

bool Compare(const Book& b, const Cell* c, const std::string& op, const std::string& f, bool* known) {
    std::wstring t;
    double n = 0;
    bool isText = false;
    *known = Literal(f, t, n, isText);
    if (!*known) return false;
    int d;   // Excel's order: numbers before words
    if (isText) {
        if (c && c->kind == Cell::Number) d = -1;
        else d = Folded(c ? b.Shown(*c) : L"").compare(t);
    } else {
        if (c && c->kind == Cell::Text) d = 1;
        else { const double v = c ? c->num : 0; d = v < n ? -1 : v > n ? 1 : 0; }
        if (!c || c->kind == Cell::Empty) { if (op != "notEqual") return false; }
    }
    return op == "equal" ? d == 0 : op == "notEqual" ? d != 0 : op == "greaterThan" ? d > 0 : op == "lessThan" ? d < 0
         : op == "greaterThanOrEqual" ? d >= 0 : op == "lessThanOrEqual" ? d <= 0 : (*known = false);
}

bool Applies(const Book& b, const Sheet& s, const Rule& r, int row, int col, const Cell& c) {
    bool known = false;
    const std::wstring shown = c.kind == Cell::Empty ? L"" : Folded(b.Shown(c)), text = Folded(Wide(r.text));
    if (r.type == "containsText") return !text.empty() && shown.find(text) != std::wstring::npos;
    if (r.type == "notContainsText") return !text.empty() && shown.find(text) == std::wstring::npos;
    if (r.type == "beginsWith") return !text.empty() && shown.starts_with(text);
    if (r.type == "endsWith") return !text.empty() && shown.ends_with(text);
    if (r.type == "containsBlanks") return shown.find_first_not_of(L' ') == std::wstring::npos;
    if (r.type == "notContainsBlanks") return shown.find_first_not_of(L' ') != std::wstring::npos;
    if (r.type == "containsErrors") return c.kind == Cell::Error;
    if (r.type == "notContainsErrors") return c.kind != Cell::Error;
    if (r.type == "cellIs" && !r.formula.empty()) {
        if (r.op == "between" || r.op == "notBetween") {
            if (r.formula.size() < 2) return false;
            const bool in = Compare(b, &c, "greaterThanOrEqual", r.formula[0], &known) && Compare(b, &c, "lessThanOrEqual", r.formula[1], &known);
            return known && in == (r.op == "between");
        }
        return Compare(b, &c, r.op, r.formula[0], &known);
    }
    if (r.type == "expression" && r.formula.size() == 1 && !r.where.empty()) {
        const std::string& f = r.formula[0];
        const size_t e = f.find_first_of("=<>");
        if (e == std::string::npos || e == 0 || e > 10) return false;
        std::string op(1, f[e]);
        if (e + 1 < f.size() && (f[e + 1] == '=' || f[e + 1] == '>')) op += f[e + 1];
        const std::string left = f.substr(0, e);
        int fr = 0, fc = 0;
        if (!ParseRef(left, fr, fc)) return false;
        const bool fixC = left[0] == '$', fixR = left.find('$', 1) != std::string::npos;
        fr += fixR ? 0 : row - r.where[0].r0;
        fc += fixC ? 0 : col - r.where[0].c0;
        const char* name = op == "=" ? "equal" : op == "<>" ? "notEqual" : op == ">" ? "greaterThan" : op == "<" ? "lessThan" : op == ">=" ? "greaterThanOrEqual" : "lessThanOrEqual";
        return Compare(b, s.At(fr, fc), name, f.substr(e + op.size()), &known);
    }
    return false;
}

struct Coloring {
    std::vector<Rule> rules;
    Styles st;
    std::map<std::pair<uint32_t, std::vector<int>>, uint32_t> made;

    // The style of a cell once every rule that applies has had its say.
    uint32_t Of(Book& b, int r, const Cell& c, std::vector<int>& hits) {
        hits.clear();
        for (auto& rule : rules) {
            if (rule.dxf < 0 || size_t(rule.dxf) >= st.dxf.size()) continue;
            if (!std::any_of(rule.where.begin(), rule.where.end(), [&](const Range& w) { return r >= w.r0 && r <= w.r1 && c.col >= w.c0 && c.col <= w.c1; })) continue;
            if (!Applies(b, b.sheet, rule, r, c.col, c)) continue;
            hits.push_back(rule.dxf);
            if (rule.stopIf) break;
        }
        if (hits.empty()) return c.style;
        auto [it, fresh] = made.try_emplace({c.style, hits}, 0u);
        if (fresh) {
            Style n = b.styles[c.style < b.styles.size() ? c.style : 0];
            uint32_t set = 0;
            for (int h : hits) {   // the first rule that says something about a part wins
                const Style& d = st.dxf[size_t(h)];
                const uint32_t has = st.dxfHas[size_t(h)] & ~set;
                if (has & 1) n.fill = d.fill;
                if (has & 2) n.color = d.color;
                if (has & 4) n.bold = d.bold;
                if (has & 8) n.italic = d.italic;
                if (has & 16) n.underline = d.underline;
                if (has & 32) n.strike = d.strike;
                if (has & 64) for (int e = 0; e < 4; ++e) if (d.edgeW[e]) { n.edge[e] = d.edge[e]; n.edgeW[e] = d.edgeW[e]; }
                set |= has;
            }
            it->second = uint32_t(b.styles.size());
            b.styles.push_back(std::move(n));
        }
        return it->second;
    }
    void Rows(Book& b, int r0, int r1, const Stop& stop) {
        Sheet& s = b.sheet;
        std::vector<int> hits;
        for (int r = std::max(r0, 0); r <= std::min(r1, s.rows - 1); ++r) {
            if (!(r & 255) && stop()) return;
            for (uint32_t i = s.rowStart[size_t(r)]; i < s.rowStart[size_t(r) + 1]; ++i) {
                Cell& c = s.cells[i];
                if (b.edit) if (const auto p = s.plain.find(Key(r, c.col)); p != s.plain.end()) { c.style = p->second; s.plain.erase(p); }
                const uint32_t n = Of(b, r, c, hits);
                if (n == c.style) continue;
                if (b.edit) s.plain[Key(r, c.col)] = c.style;
                c.style = n;
            }
        }
    }
};

void Conditional(Book& b, std::vector<Rule>& rules, const Styles& st, const Stop& stop) {
    std::stable_sort(rules.begin(), rules.end(), [](const Rule& x, const Rule& y) { return x.priority < y.priority; });
    auto c = std::make_shared<Coloring>();
    c->rules = std::move(rules);
    c->st = st;
    c->Rows(b, 0, b.sheet.rows - 1, stop);
    if (!b.edit) return;
    b.recolor = [c](Book& to, int r0, int r1) { c->Rows(to, r0, r1, [] { return false; }); };
    b.rules = [c](std::vector<Book::Rule>& v, bool write) {
        if (!write) { v.clear(); for (auto& r : c->rules) v.push_back({r.where, r.formula}); return; }
        for (size_t i = 0; i < std::min(v.size(), c->rules.size()); ++i) { c->rules[i].where = v[i].where; c->rules[i].formula = v[i].formula; }
    };
}

// ---------------------------------------------------------------- tables: Excel keeps their colours only as a style's name
void TableLook(const std::string& xml, const std::wstring& part, const Theme& th, Book& b) {
    Xml x(xml);
    Tag t;
    std::string_view text;
    std::vector<Range> area;
    int head = 1;
    std::string style;
    bool bands = false;
    Table keep;
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k != 1 || t.close) continue;
        const auto q = Local(t.qname);
        if (q == "table") {
            if (!area.empty()) continue;        // its alternative text comes in a second element of this name
            area = Ranges(Attr(t.attrs, "ref"));
            const auto h = Attr(t.attrs, "headerRowCount");
            if (!h.empty()) head = atoi(h.c_str());
            keep.name = Wide(Attr(t.attrs, "displayName"));
            keep.total = atoi(Attr(t.attrs, "totalsRowCount").c_str());
        } else if (q == "tableColumn") keep.columns.push_back(Escapes(Wide(Attr(t.attrs, "name"))));
        else if (q == "tableStyleInfo") { style = Attr(t.attrs, "name"); bands = On(t.attrs, "showRowStripes"); }
    }
    if (b.edit && !area.empty()) { keep.area = area[0]; keep.head = head; keep.part = part; b.sheet.tables.push_back(std::move(keep)); }
    const bool medium = style.rfind("TableStyleMedium", 0) == 0, dark = style.rfind("TableStyleDark", 0) == 0;
    if (area.empty() || style.rfind("TableStyle", 0) != 0) return;
    const int n = atoi(style.c_str() + (medium ? 16 : dark ? 14 : 15));
    const uint32_t accent = n % 7 == 1 || n < 1 ? 0x000000 : th.colors[size_t(4 + (n + 5) % 7) < th.colors.size() ? size_t(4 + (n + 5) % 7) : 4];
    const Range a = area[0];
    Sheet& s = b.sheet;
    std::map<std::pair<uint32_t, int>, uint32_t> made;
    for (int r = a.r0; r <= std::min(a.r1, s.rows - 1); ++r) {
        const int band = r < a.r0 + head ? 0 : (r - a.r0 - head) % 2 == 0 ? 1 : 2;
        if (band == 2 || (band == 1 && !bands)) continue;
        for (uint32_t i = s.rowStart[size_t(r)]; i < s.rowStart[size_t(r) + 1]; ++i) {
            Cell& c = s.cells[i];
            if (c.col < a.c0 || c.col > a.c1) continue;
            const Style& old = b.styles[c.style < b.styles.size() ? c.style : 0];
            if (old.fill != kNone) continue;
            auto [it, fresh] = made.try_emplace({c.style, band}, 0u);
            if (fresh) {
                Style st = old;
                if (band == 0) {
                    st.bold = true;
                    if (medium || dark) { st.fill = accent; if (st.color == kNone || st.color == th.colors[1]) st.color = 0xFFFFFF; }
                    else { st.edge[3] = accent; st.edgeW[3] = 1; }
                } else st.fill = Tint(accent == 0 ? 0x808080 : accent, 0.8);
                it->second = uint32_t(b.styles.size());
                b.styles.push_back(std::move(st));
            }
            if (b.edit) b.sheet.raw.try_emplace(Key(r, c.col), c.style);
            c.style = it->second;
        }
    }
}

// ---------------------------------------------------------------- the strings all sheets share
bool SharedStrings(Package& p, const std::wstring& part, std::vector<uint32_t>& at, Book& b, bool first, bool& prefix) {
    std::string xml;
    bool cut = false;
    prefix = first && p.Prefix(part, xml, 512u << 10);
    if (!prefix && !p.Read(part, xml, kMaxStrings, &cut)) return false;
    Xml x(xml);
    Tag t;
    std::string_view text;
    std::string cur;
    bool inT = false;
    int hint = 0;
    size_t n = 0;
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k == 1) {
            const auto q = Local(t.qname);
            if (q == "si") {
                if (!t.close) cur.clear();
                if (t.close || t.self) {
                    if (cur.size() > kCellText * 3) cur.resize(kCellText * 3);
                    if (n >= at.size()) at.push_back(b.Add(Escapes(Wide(cur))));
                    if (!(++n & 4095) && p.stop()) return false;
                }
            } else if (q == "rPh") { if (!t.self) hint += t.close ? -1 : 1; }   // how to pronounce it
            else if (q == "t") inT = !t.close && !t.self;
        } else if (inT && !hint) {
            if (k == 2) AppendText(cur, text); else cur.append(text);
        }
    }
    return !cut;
}

std::wstring NoteText(std::string s) {
    // Excel puts a notice for old versions before the words of a threaded comment.
    if (s.rfind("[Threaded comment]", 0) == 0) if (const size_t c = s.find("Comment:"); c != std::string::npos) s = s.substr(c + 8);
    std::wstring w = Wide(s.substr(0, 6000));
    const size_t a = w.find_first_not_of(L" \t\r\n"), z = w.find_last_not_of(L" \t\r\n");
    return a == std::wstring::npos ? std::wstring() : w.substr(a, z - a + 1);
}

void ReadNotes(const std::string& xml, Sheet& s) {
    Xml x(xml);
    Tag t;
    std::string_view text;
    std::string cur;
    int r = -1, c = -1;
    bool inT = false;
    for (int k; (k = x.Next(t, text)) != 0 && s.notes.size() < 20000;) {
        if (k == 1) {
            const auto q = Local(t.qname);
            if (q == "comment") {
                if (!t.close) { cur.clear(); if (!ParseRef(Attr(t.attrs, "ref"), r, c)) r = -1; }
                else if (r >= 0) if (auto w = NoteText(cur); !w.empty()) s.notes[Key(r, c)] = std::move(w);
            } else if (q == "t") inT = !t.close && !t.self;
        } else if (inT) { if (k == 2) AppendText(cur, text); else cur.append(text); }
    }
}

} // namespace

std::string ShiftFormula(const std::string& f, int rows, int cols) { return Shift(f, rows, cols); }

uint32_t Theme::Of(std::string_view attrs) const {
    const auto rgb = Attr(attrs, "rgb"), theme = Attr(attrs, "theme"), index = Attr(attrs, "indexed");
    const double tint = Num(Attr(attrs, "tint"));
    if (rgb.size() >= 6) return Tint(uint32_t(strtoul(rgb.c_str() + rgb.size() - 6, nullptr, 16)), tint);
    if (!theme.empty()) { const size_t i = size_t(atoi(theme.c_str())); return i < colors.size() ? Tint(colors[i], tint) : kNone; }
    if (!index.empty()) { const size_t i = size_t(atoi(index.c_str())); return i < indexed.size() ? Tint(indexed[i], tint) : kNone; }   // 64, 65: automatic
    return kNone;
}

void ReadTheme(const std::string& xml, Theme& th) {
    Xml x(xml);
    Tag t;
    std::string_view text;
    std::vector<uint32_t> c;
    bool in = false;
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k != 1) continue;
        const auto q = Local(t.qname);
        if (q == "clrScheme") { if (t.close) break; in = true; }
        else if (in && !t.close && q == "srgbClr") c.push_back(uint32_t(strtoul(Attr(t.attrs, "val").c_str(), nullptr, 16)) & 0xFFFFFF);
        else if (in && !t.close && q == "sysClr") { const auto v = Attr(t.attrs, "lastClr"); c.push_back(v.empty() ? (Attr(t.attrs, "val") == "window" ? 0xFFFFFF : 0) : uint32_t(strtoul(v.c_str(), nullptr, 16)) & 0xFFFFFF); }
    }
    if (c.size() < 12) return;
    std::swap(c[0], c[1]);   // the file lists dark 1, light 1, dark 2, light 2; cells count light first
    std::swap(c[2], c[3]);
    th.colors = std::move(c);
}

// Rows without a height of their own grow with their wrapped text when Excel opens them.
void Heights(Book& b, const Stop& stop) {
    Sheet& s = b.sheet;
    for (int r = 0; r < s.rows; ++r) {
        if (!(r & 1023) && stop()) return;
        if (s.rowHeights.count(r)) continue;
        float h = 0;
        for (auto c = s.RowBegin(r); c != s.RowEnd(r); ++c) {
            const Style& st = b.styles[c->style < b.styles.size() ? c->style : 0];
            const float line = st.size * 96 / 72 * 1.3f;
            if (c->kind == Cell::Empty) continue;
            h = std::max(h, line + 2);
            if (!st.wrap || c->kind != Cell::Text) continue;
            float w = c->col < s.colWidths.size() && s.colWidths[c->col] >= 0 ? s.colWidths[c->col] : s.colW;
            bool merged = false;
            for (auto& m : s.merges) if (r >= m.r0 && r <= m.r1 && c->col >= m.c0 && c->col <= m.c1) { merged = true; break; }
            if (merged || w < 8) continue;
            const float chars = std::max(1.f, (w - 6) / (st.size * 96 / 72 * 0.52f));
            float lines = 0;
            const std::wstring& t = b.Text(c->text);
            for (size_t i = 0; i <= t.size();) {
                size_t e = t.find(L'\n', i);
                if (e == std::wstring::npos) e = t.size();
                lines += std::max(1.f, std::ceil(float(e - i) / chars));
                i = e + 1;
            }
            h = std::max(h, std::min(lines * line + 2, 546.f));
        }
        if (h > s.rowH + 1) s.rowHeights[r] = h;
    }
}

void SheetInfo(Book& b, size_t formulas, size_t hidden) {
    const Sheet& s = b.sheet;
    InfoSection w{L"Worksheet", {}};
    w.rows.push_back({L"Name", b.names[b.current]});
    w.rows.push_back({L"Rows", Group(uint64_t(s.rows))});
    w.rows.push_back({L"Columns", Group(uint64_t(s.cols))});
    if (formulas) w.rows.push_back({L"Formulas", Group(formulas)});
    if (!s.notes.empty()) w.rows.push_back({L"Notes", Group(s.notes.size())});
    if (!s.links.empty()) w.rows.push_back({L"Links", Group(s.links.size())});
    if (hidden) w.rows.push_back({L"Hidden sheets", Group(hidden)});
    b.info.insert(b.info.begin(), std::move(w));
}

bool ReadXlsx(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop) {
    Package p(stop);
    if (!p.z.Open(path, 100000, &err)) return false;
    // Where the workbook is: the package says it, and not every program calls it xl/workbook.xml.
    std::wstring book = L"xl/workbook.xml";
    for (auto& [id, r] : p.Links(L"")) if (r.type == "officeDocument") book = r.target;
    std::string xml;
    if (!p.Read(book, xml)) { err = L"not an Excel workbook"; return false; }
    const Rels rels = p.Links(book);

    std::vector<std::wstring> parts;
    std::vector<size_t> charts;
    size_t hidden = 0, ordinal = 0, active = SIZE_MAX;
    {
        Xml x(xml);
        Tag t;
        std::string_view text;
        for (int k; (k = x.Next(t, text)) != 0;) {
            if (k != 1 || t.close) continue;
            const auto q = Local(t.qname);
            if (q == "workbookView" && active == SIZE_MAX)
                active = strtoul(Attr(t.attrs, "activeTab").c_str(), nullptr, 10);
            if (q == "workbookPr") b.date1904 = On(t.attrs, "date1904");
            if (q == "definedName" && b.edit && !t.self) {
                Book::Name n{Wide(Attr(t.attrs, "name")), {}, Attr(t.attrs, "localSheetId").empty() ? -1 : atoi(Attr(t.attrs, "localSheetId").c_str())};
                std::string f;
                while ((k = x.Next(t, text)) > 1) { if (k == 2) AppendText(f, text); else f.append(text); }
                n.text = Wide(f);
                b.defined.push_back(std::move(n));
                if (!k) break;
                continue;
            }
            if (q != "sheet") continue;
            // activeTab includes hidden sheets and non-worksheet tabs.
            const bool selected = ordinal++ == active;
            const auto state = Attr(t.attrs, "state");
            auto it = rels.find(RelId(t.attrs));
            if (it == rels.end() || it->second.outside) continue;
            const bool out = state == "hidden" || state == "veryHidden";
            if (out) ++hidden;
            if (out && !b.edit) continue;
            if (it->second.type != "worksheet") continue;   // a sheet that is one chart, old dialog sheets
            std::wstring name = Wide(Attr(t.attrs, "name")).substr(0, 80);
            b.names.push_back(name.empty() ? Format(L"Sheet %zu", b.names.size() + 1) : name);
            if (b.preferActive && selected) which = parts.size();
            parts.push_back(it->second.target);
            b.hidden.push_back(out);
            if (parts.size() >= 1000) break;
        }
    }
    if (parts.empty()) { err = L"no worksheets in it"; return false; }
    b.current = std::min(which, parts.size() - 1);
    b.tabs.assign(parts.size(), kNone);
    b.parts = parts;

    Theme th;
    Styles st;
    std::vector<uint32_t> shared;
    std::wstring sharedPart;
    for (auto& [id, r] : rels) if (r.type == "theme" && p.Read(r.target, xml)) ReadTheme(xml, th);
    for (auto& [id, r] : rels) {
        if (r.type == "styles" && p.Read(r.target, xml)) ReadStyles(xml, th, b, st);
        if (r.type == "sharedStrings") sharedPart = r.target;
    }
    b.fileStyles = b.styles.size();

    if (stop()) return false;
    // The size a column width counts in: the widest digit of the default font.
    const float digit = Digit(b);

    const std::wstring part = parts[b.current];
    bool cut = false;
    if (b.opening && !b.edit && p.Prefix(part, xml, 128u << 10)) {
        // Ignore a trailing incomplete row, even when all its cells so far
        // were well formed. A row split inside an inline string must wait.
        Xml x(xml);
        Tag t;
        std::string_view text;
        size_t end = 0;
        for (int k; (k = x.Next(t, text)) != 0;)
            if (k == 1 && (t.close || t.self) && Local(t.qname) == "row") end = x.Position();
        if (end) { xml.resize(end); b.partial = true; }
    }
    if (stop()) return false;
    if (!b.partial && !p.Read(part, xml, kMaxPart, &cut)) { err = L"the worksheet can't be read"; return false; }
    bool prefix = false;
    if (!sharedPart.empty() && !SharedStrings(p, sharedPart, shared, b, b.partial, prefix)) b.cut = L"some text";
    if (stop()) return false;
    const Rels own = b.partial ? Rels{} : p.Links(part);
    Sheet& s = b.sheet;
    Builder build;
    std::vector<Rule> rules;
    std::vector<std::pair<std::string, std::string>> links;   // where, relationship or place
    size_t formulas = 0, drawings = 0;
    int rowsSeen = 0;
    {
        struct Master { std::string f; int r, c; };
        std::unordered_map<int, Master> masters;
        Xml x(xml);
        Tag t;
        std::string_view text;
        std::string val, type, formula, ftype;
        std::vector<Range> cfWhere;
        int row = -1, col = -1, si = -1, hint = 0;
        size_t n = 0;
        enum { None, V, F, T, CF } in = None;
        Cell cell;
        auto flush = [&] {
            if (row < 0 || row >= kSheetRows || col < 0 || col >= kSheetCols) return;
            cell.col = uint16_t(col);
            if (ftype == "shared" && si >= 0) {
                if (!formula.empty()) masters[si] = {formula, row, col};
                else if (auto m = masters.find(si); m != masters.end()) formula = Shift(m->second.f, row - m->second.r, col - m->second.c);
            }
            if (!formula.empty()) { ++formulas; cell.formula = b.Add(L"=" + Wide(formula.substr(0, 8192))); }
            if (type == "s") {
                const size_t i = size_t(strtoul(val.c_str(), nullptr, 10));
                if (prefix && i >= shared.size()) {
                    // A first-row string can live at the very end of the table.
                    // Keep the existing cell IDs valid while extending the map.
                    if (!SharedStrings(p, sharedPart, shared, b, false, prefix)) b.cut = L"some text";
                }
                cell.text = !val.empty() && i < shared.size() ? shared[i] : 0;
                cell.kind = cell.text ? Cell::Text : Cell::Empty;
            } else if (type == "str" || type == "inlineStr") {
                cell.text = b.Add(Escapes(Wide(val.substr(0, kCellText * 3))));
                cell.kind = cell.text ? Cell::Text : Cell::Empty;
            } else if (type == "b") { cell.kind = val.empty() ? Cell::Empty : Cell::Bool; cell.num = val == "1" || val == "true"; }
            else if (type == "e") { cell.kind = Cell::Error; cell.text = b.Add(Wide(val)); }
            else if (type == "d") { cell.kind = Cell::Text; cell.text = b.Add(Wide(val)); }
            else if (!val.empty()) { cell.kind = Cell::Number; cell.num = strtod(val.c_str(), nullptr); }
            if (cell.kind == Cell::Empty && !cell.formula) {   // worth keeping only for its look
                const Style& y = b.styles[cell.style < b.styles.size() ? cell.style : 0];
                if (!(b.edit && cell.style) && y.fill == kNone && !(y.edgeW[0] | y.edgeW[1] | y.edgeW[2] | y.edgeW[3])) return;
            }
            build.Add(row, cell);
        };
        for (int k; (k = x.Next(t, text)) != 0;) {
            if (k != 1) {
                if (in == None || hint) continue;
                std::string& to = in == F || in == CF ? formula : val;
                if (k == 2) AppendText(to, text); else to.append(text);
                continue;
            }
            const auto q = Local(t.qname);
            if (q == "c") {
                if (!t.close) {
                    const auto ref = Attr(t.attrs, "r");
                    int r = row, c = col + 1;
                    if (!ref.empty() && ParseRef(ref, r, c)) row = r;
                    col = c;
                    type = Attr(t.attrs, "t");
                    val.clear(); formula.clear(); ftype.clear(); si = -1;
                    cell = Cell{};
                    cell.style = uint32_t(std::max(0, atoi(Attr(t.attrs, "s").c_str())));
                }
                if (t.close || t.self) {
                    flush();
                    if (!(++n & 8191) && stop()) return false;
                    if (build.cells.size() >= size_t(kMaxCells)) { b.cut = L"rows after " + std::to_wstring(row + 1); break; }
                }
            } else if (q == "v") in = t.close || t.self ? None : V;
            else if (q == "t") in = t.close || t.self ? None : T;
            else if (q == "rPh") { if (!t.self) hint += t.close ? -1 : 1; }
            else if (q == "f") {
                if (!t.close) { ftype = Attr(t.attrs, "t"); const auto i = Attr(t.attrs, "si"); si = i.empty() ? -1 : atoi(i.c_str()); }
                if (!t.close && b.edit && (ftype == "array" || ftype == "dataTable")) for (auto& a : Ranges(Attr(t.attrs, "ref"))) s.arrays.push_back(a);
                in = t.close || t.self ? None : F;
            } else if (q == "row") {
                if (t.close) continue;
                const auto r = Attr(t.attrs, "r");
                row = r.empty() ? row + 1 : atoi(r.c_str()) - 1;
                col = -1;
                rowsSeen = std::max(rowsSeen, row + 1);
                if (b.edit && On(t.attrs, "customHeight")) s.fixedRows.push_back(row);
                if (On(t.attrs, "hidden")) s.rowHeights[row] = 0;
                else if (const auto h = Attr(t.attrs, "ht"); !h.empty()) s.rowHeights[row] = float(std::clamp(Num(h), 0.0, 409.5) * 96 / 72);
            } else if (q == "col") {
                if (t.close) continue;
                const int a = std::clamp(atoi(Attr(t.attrs, "min").c_str()), 1, kSheetCols), z = std::clamp(atoi(Attr(t.attrs, "max").c_str()), a, kSheetCols);
                const auto w = Attr(t.attrs, "width");
                if (const int own = atoi(Attr(t.attrs, "style").c_str()); own > 0 && b.edit) s.colStyles.push_back({{0, a - 1, kSheetRows - 1, z - 1}, uint32_t(own)});
                const float px = On(t.attrs, "hidden") ? 0.f : w.empty() ? -1.f : std::round(float(std::clamp(Num(w), 0.0, 255.0)) * digit);
                // One entry often covers every column to the end; the columns that hold nothing needn't have a width of their own.
                for (int c = a - 1; c < std::min(z, a + 2000); ++c) { if (s.colWidths.size() <= size_t(c)) s.colWidths.resize(size_t(c) + 1, -1.f); s.colWidths[size_t(c)] = px; }
            } else if (q == "sheetFormatPr" && !t.close) {
                if (const auto w = Attr(t.attrs, "defaultColWidth"); !w.empty()) s.colW = std::round(float(std::clamp(Num(w), 0.0, 255.0)) * digit);
                else s.colW = std::ceil((float(std::clamp(Num(Attr(t.attrs, "baseColWidth"), 8), 1.0, 255.0)) * digit + 5) / 8) * 8;
                if (const auto h = Attr(t.attrs, "defaultRowHeight"); !h.empty()) s.rowH = std::max(4.f, float(std::clamp(Num(h), 0.0, 409.5) * 96 / 72));
            } else if (q == "sheetView" && !t.close) s.grid = On(t.attrs, "showGridLines", true);
            else if (q == "pane" && !t.close && Attr(t.attrs, "state").rfind("frozen", 0) == 0) {
                s.freezeCols = std::clamp(int(Num(Attr(t.attrs, "xSplit"))), 0, 200);
                s.freezeRows = std::clamp(int(Num(Attr(t.attrs, "ySplit"))), 0, 500);
            } else if (q == "tabColor" && !t.close) b.tabs[b.current] = th.Of(t.attrs);
            else if (q == "mergeCell" && !t.close) { if (s.merges.size() < 50000) for (auto& r : Ranges(Attr(t.attrs, "ref"))) if (r.r1 > r.r0 || r.c1 > r.c0) s.merges.push_back(r); }
            else if (q == "hyperlink" && !t.close) {
                auto to = RelId(t.attrs);
                const auto place = Attr(t.attrs, "location");
                if (!to.empty()) links.push_back({Attr(t.attrs, "ref"), to});
                else if (!place.empty()) links.push_back({Attr(t.attrs, "ref"), "#" + place});
            } else if (q == "conditionalFormatting") { if (!t.close) cfWhere = Ranges(Attr(t.attrs, "sqref")); }
            else if (q == "cfRule") {
                if (!t.close && rules.size() < 500 && !cfWhere.empty()) {
                    Rule r;
                    r.where = cfWhere;
                    r.type = Attr(t.attrs, "type"); r.op = Attr(t.attrs, "operator"); r.text = Attr(t.attrs, "text");
                    const auto d = Attr(t.attrs, "dxfId");
                    r.dxf = d.empty() ? -1 : atoi(d.c_str());
                    r.priority = atoi(Attr(t.attrs, "priority").c_str());
                    r.stopIf = On(t.attrs, "stopIfTrue");
                    rules.push_back(std::move(r));
                }
            } else if (q == "formula") {
                if (!t.close) formula.clear();
                else if (!rules.empty()) rules.back().formula.push_back(formula);
                in = t.close || t.self ? None : CF;
            } else if (q == "sheetProtection" && !t.close) s.locked = On(t.attrs, "sheet");
            else if (q == "drawing" && !t.close) ++drawings;
            if (s.rows == 0 && q == "sheetData" && t.close) in = None;
        }
        if (cut && b.cut.empty()) b.cut = L"rows after " + std::to_wstring(row + 1);
    }
    xml.clear();
    xml.shrink_to_fit();
    build.Finish(s);
    if (stop()) return false;
    for (auto& [where, to] : links) {
        std::wstring url;
        if (to[0] == '#') url = Wide(to);
        else if (auto it = own.find(to); it != own.end()) url = it->second.target;
        if (url.empty()) continue;
        for (auto& r : Ranges(where)) if ((r.r1 - r.r0 + 1) * int64_t(r.c1 - r.c0 + 1) <= 2000) for (int a = r.r0; a <= r.r1; ++a) for (int c = r.c0; c <= r.c1; ++c) s.links[Key(a, c)] = url;
    }
    size_t pictures = 0, graphs = 0;
    for (auto& [id, r] : own) {
        if (r.type == "comments" && p.Read(r.target, xml)) ReadNotes(xml, s);
        else if (r.type == "table" && p.Read(r.target, xml)) TableLook(xml, r.target, th, b);
        else if (r.type == "pivotTable" && b.edit && p.Read(r.target, xml)) {
            Xml x(xml);
            Tag t;
            std::string_view text;
            for (int k; (k = x.Next(t, text)) != 0;) if (k == 1 && !t.close && Local(t.qname) == "location") for (auto& a : Ranges(Attr(t.attrs, "ref"))) s.pivots.push_back(a);
        }
        else if (r.type == "drawing") for (auto& [i, d] : p.Links(r.target)) { pictures += d.type == "image"; graphs += d.type == "chart" || d.type == "chartEx"; }
    }
    if (!rules.empty()) Conditional(b, rules, st, stop);
    Heights(b, stop);
    if (stop()) return false;

    // The frozen part ends inside the sheet, and columns nobody uses don't count.
    std::wstring more;
    if (graphs) more += Format(graphs == 1 ? L"%zu chart" : L"%zu charts", graphs);
    if (pictures) more += (more.empty() ? L"" : L" and ") + Format(pictures == 1 ? L"%zu picture" : L"%zu pictures", pictures);
    if (!more.empty()) b.cut += (b.cut.empty() ? L"" : L", ") + more;
    b.status = L"Excel workbook  ·  " + b.names[b.current];
    if (b.partial) return true;
    b.info = ReadOfficeInfo(path);
    SheetInfo(b, formulas, hidden);
    return true;
}

} // namespace glimpse::fil::sheet
