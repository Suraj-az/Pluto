// Pluto "files" module - what web pages and accounting programs export under the name xls although it is text: Excel's XML of 2003,
// HTML tables, and values with tabs, semicolons or commas between them.
#include "fil_xl.h"

namespace glimpse::fil::sheet {
namespace {

using namespace opc;

std::string Lower(std::string_view s) { std::string o(s); for (char& c : o) c = char(tolower(uint8_t(c))); return o; }

std::string Convert(const std::string& s, UINT cp) {
    const int n = MultiByteToWideChar(cp, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(cp, 0, s.data(), int(s.size()), w.data(), n);
    return WideToUtf8(w);
}

// The file as UTF-8. false: this isn't text.
bool Load(const std::wstring& path, std::string& s, bool& cut) {
    if (!doc::ReadAll(path, 64u << 20, s, &cut) || s.size() < 4) return false;
    const uint8_t a = uint8_t(s[0]), b = uint8_t(s[1]);
    if ((a == 0xFF && b == 0xFE) || (a == 0xFE && b == 0xFF)) {
        std::wstring w((s.size() - 2) / 2, L'\0');
        const size_t hi = a == 0xFE ? 0 : 1;
        for (size_t i = 0; i < w.size(); ++i) w[i] = wchar_t(uint8_t(s[2 + 2 * i + hi]) << 8 | uint8_t(s[3 + 2 * i - hi]));
        s = WideToUtf8(w);
        return true;
    }
    if (memchr(s.data(), 0, std::min<size_t>(s.size(), 65536))) return false;
    if (a == 0xEF && b == 0xBB) { s.erase(0, 3); return true; }
    const std::string head = Lower(std::string_view(s).substr(0, 2000));
    UINT cp = 0;
    size_t p = head.find("charset=");
    p = p != head.npos ? p + 8 : (p = head.find("encoding=")) != head.npos ? p + 9 : head.npos;
    if (p != head.npos) {
        while (p < head.size() && (head[p] == '"' || head[p] == '\'')) ++p;
        const std::string name = head.substr(p, head.find_first_of("\"'> ;?", p) - p);
        cp = name == "iso-8859-1" || name == "latin1" || name == "us-ascii" ? 1252 : name.rfind("windows-", 0) == 0 ? UINT(atoi(name.c_str() + 8)) : name.rfind("iso-8859-", 0) == 0 ? 28590u + UINT(atoi(name.c_str() + 9))
           : name == "gb2312" || name == "gbk" ? 936 : name == "gb18030" ? 54936 : name == "big5" ? 950 : name == "shift_jis" ? 932 : name == "euc-kr" ? 949 : 0;
        if (!IsValidCodePage(cp)) cp = 0;
    }
    if (!cp && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0)) cp = GetACP() == CP_UTF8 ? 1252 : GetACP();
    if (cp) s = Convert(s, cp);
    return true;
}

// A text that is nothing but a number counts as one, in the words it has.
void Put(Book& b, Cell& c, std::wstring w) {
    const size_t a = w.find_first_not_of(L" \t\r\n\x00A0"), z = w.find_last_not_of(L" \t\r\n\x00A0");
    w = a == std::wstring::npos ? std::wstring() : w.substr(a, std::min(z - a + 1, kCellText));
    if (w.empty()) { c.kind = Cell::Empty; return; }
    std::string n;
    bool number = w.size() < 20 && !(w.size() > 1 && w[0] == L'0' && iswdigit(w[1]));      // 007 is a name
    for (wchar_t ch : w) { if (iswdigit(ch) && ch < 128) n += char(ch); else if (ch == L'.' || ((ch == L'-' || ch == L'+') && n.empty())) n += char(ch); else if (ch != L',') number = false; }
    char* end = nullptr;
    c.num = number ? strtod(n.c_str(), &end) : 0;
    number = number && end && end != n.c_str() && !*end;
    c.kind = number ? Cell::Number : Cell::Text;
    c.text = b.Add(std::move(w));
}

uint32_t CssColor(std::string v) {
    while (!v.empty() && v[0] == ' ') v.erase(0, 1);
    if (v.size() >= 7 && v[0] == '#') return uint32_t(strtoul(v.c_str() + 1, nullptr, 16) >> (v.size() > 7 && isxdigit(uint8_t(v[7])) ? 8 : 0)) & 0xFFFFFF;
    if (v.size() >= 4 && v[0] == '#') { const uint32_t x = uint32_t(strtoul(v.substr(1, 3).c_str(), nullptr, 16)); return (x >> 8 & 15) * 0x110000 | (x >> 4 & 15) * 0x1100 | (x & 15) * 0x11; }
    static const std::pair<const char*, uint32_t> names[] = {{"white", 0xFFFFFF}, {"black", 0}, {"red", 0xFF0000}, {"green", 0x008000}, {"blue", 0x0000FF}, {"yellow", 0xFFFF00}, {"gray", 0x808080}, {"grey", 0x808080},
        {"silver", 0xC0C0C0}, {"lightgray", 0xD3D3D3}, {"lightgrey", 0xD3D3D3}, {"navy", 0x000080}, {"orange", 0xFFA500}, {"maroon", 0x800000}};
    for (auto& [n, c] : names) if (v == n) return c;
    return kNone;
}

// HTML writes align=right as well as align="right". a: in small letters.
std::string Tagged(std::string_view a, std::string_view name) {
    if (auto v = Attr(a, name); !v.empty()) return v;
    for (size_t p = a.find(name); p != a.npos; p = a.find(name, p + 1)) {
        const size_t e = p + name.size();
        if ((p && !isspace(uint8_t(a[p - 1]))) || e >= a.size() || a[e] != '=') continue;
        return std::string(a.substr(e + 1, a.find_first_of(" \t\r\n\"'", e + 1) - e - 1));
    }
    return {};
}

// As wide as what is in them: these files don't say.
void Widths(Book& b) {
    Sheet& s = b.sheet;
    std::vector<float> w(size_t(std::min(s.cols, 2000)), 0.f);
    for (int r = 0; r < std::min(s.rows, 1000); ++r) for (auto c = s.RowBegin(r); c != s.RowEnd(r); ++c) {
        if (c->col >= w.size() || std::any_of(s.merges.begin(), s.merges.end(), [&](const Range& m) { return m.r0 == r && m.c0 == c->col && m.c1 > m.c0; })) continue;
        size_t line = 0, best = 0;
        for (wchar_t ch : b.Text(c->text)) { if (ch == L'\n') line = 0; else line += ch >= 0x2E80 ? 2 : 1; best = std::max(best, line); }
        w[c->col] = std::max(w[c->col], std::min(float(best) * 7.6f + 14, 380.f));
    }
    for (auto& x : w) x = x ? std::max(std::round(x), 40.f) : -1.f;
    s.colWidths = std::move(w);
}

struct Looks {                 // each different look once
    Book& b;
    std::unordered_map<std::string, uint32_t> seen;
    uint32_t Of(const std::string& key, const Style& s) {
        const auto it = seen.find(key);
        if (it != seen.end()) return it->second;
        if (b.styles.size() > 60000) return 0;
        b.styles.push_back(s);
        return seen[key] = uint32_t(b.styles.size() - 1);
    }
};

// A line that the program broke only to make its XML readable. A break someone typed is written as &#10;.
std::string Unbroken(std::string_view v) {
    std::string o;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] != '\n' && v[i] != '\r') { o += v[i]; continue; }
        const size_t e = v.find_first_not_of(" \t\r\n", i);
        if (e == v.npos) break;
        if (e == i + 1 || (v[i] == '\r' && e == i + 2)) { o += '\n'; i = e - 1; continue; }
        while (!o.empty() && o.back() == ' ') o.pop_back();
        if (!o.empty()) o += ' ';
        i = e - 1;
    }
    return o;
}

bool Xml2003(const std::string& s, size_t which, Book& b, const Stop& stop, size_t& formulas, size_t& hidden) {
    auto at = [](std::string_view a, const char* n) { auto v = Attr(a, std::string("ss:") + n); return v.empty() ? Attr(a, n) : v; };
    // Which sheets there are.
    std::vector<size_t> shown;
    {
        Xml x(s);
        Tag t;
        std::string_view text;
        std::string state;
        size_t n = 0;
        bool see = false;
        for (int k; (k = x.Next(t, text)) != 0;) {
            if (k == 1) {
                const auto q = Local(t.qname);
                if (q == "Worksheet") {
                    if (!t.close) { b.names.push_back(Wide(at(t.attrs, "Name")).substr(0, 80)); shown.push_back(n++); state.clear(); }
                    else if (state.find("Hidden") != state.npos && !b.names.empty()) { b.names.pop_back(); shown.pop_back(); ++hidden; }
                }
                see = q == "Visible" && !t.close && !t.self;
            } else if (see) state.append(text);
        }
    }
    if (b.names.empty()) return false;
    b.current = std::min(which, b.names.size() - 1);
    b.tabs.assign(b.names.size(), kNone);
    std::unordered_map<std::string, uint32_t> styles;
    std::string id, val, type, note;
    Style style, base;
    Builder build;
    Sheet& sh = b.sheet;
    Xml x(s);
    Tag t;
    std::string_view text;
    int sheet = -1, row = -1, col = -1, columns = 0, across = 0, down = 0;
    bool inStyle = false, inData = false, inNote = false, wasNote = false;
    Cell c;
    size_t n = 0;
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k != 1) { std::string* to = inData ? &val : inNote ? &note : nullptr; if (to) { if (k == 2) AppendText(*to, Unbroken(text)); else to->append(text); } continue; }
        const auto q = Local(t.qname);
        if (q == "Style") {
            if (!t.close) { id = at(t.attrs, "ID"); const auto p = styles.find(at(t.attrs, "Parent")); style = p != styles.end() ? b.styles[p->second] : base; inStyle = true; }
            if (t.close || t.self) { if (id == "Default") { base = style; b.styles[0] = style; styles[id] = 0; } else { b.styles.push_back(style); styles[id] = uint32_t(b.styles.size() - 1); } inStyle = false; }
        } else if (inStyle && !t.close) {
            if (q == "Font") {
                if (const auto v = at(t.attrs, "FontName"); !v.empty()) style.font = Wide(v).substr(0, 60);
                if (const auto v = at(t.attrs, "Size"); !v.empty()) style.size = float(std::clamp(Num(v), 1.0, 400.0));
                if (const auto v = at(t.attrs, "Color"); !v.empty()) style.color = CssColor(Lower(v));
                style.bold = at(t.attrs, "Bold") == "1"; style.italic = at(t.attrs, "Italic") == "1"; style.strike = at(t.attrs, "StrikeThrough") == "1";
                if (const auto v = at(t.attrs, "Underline"); !v.empty()) style.underline = v != "None";
            } else if (q == "Interior") { if (const auto v = at(t.attrs, "Color"); !v.empty() && at(t.attrs, "Pattern") != "None") style.fill = CssColor(Lower(v)); }
            else if (q == "Alignment") {
                const auto h = at(t.attrs, "Horizontal"), v = at(t.attrs, "Vertical");
                style.align = uint8_t(h == "Left" ? 1 : h == "Center" ? 2 : h == "Right" ? 3 : 0);
                style.valign = uint8_t(v == "Top" ? 0 : v == "Center" ? 1 : 2);
                style.wrap = at(t.attrs, "WrapText") == "1";
            } else if (q == "NumberFormat") {
                const auto f = at(t.attrs, "Format");
                static const std::pair<const char*, const wchar_t*> named[] = {{"General", L""}, {"Fixed", L"0.00"}, {"Standard", L"#,##0.00"}, {"Percent", L"0.00%"}, {"Scientific", L"0.00E+00"}, {"Currency", L"$#,##0.00"},
                    {"General Number", L""}, {"Short Date", L"m/d/yyyy"}, {"Medium Date", L"d-mmm-yy"}, {"Long Date", L"dddd, mmmm d, yyyy"}, {"General Date", L"m/d/yyyy h:mm"}, {"Short Time", L"h:mm"}, {"Medium Time", L"h:mm AM/PM"}, {"Long Time", L"h:mm:ss"}};
                style.format = Wide(f);
                for (auto& [a, z] : named) if (f == a) style.format = z;
            } else if (q == "Border") {
                const auto p = at(t.attrs, "Position"), l = at(t.attrs, "LineStyle");
                const int side = p == "Left" ? 0 : p == "Top" ? 1 : p == "Right" ? 2 : p == "Bottom" ? 3 : -1;
                if (side < 0 || l.empty() || l == "None") continue;
                const uint32_t e = CssColor(Lower(at(t.attrs, "Color")));
                style.edge[side] = e == kNone ? 0 : e;
                style.edgeW[side] = uint8_t(std::clamp(atoi(at(t.attrs, "Weight").c_str()), 1, 3));
            }
        } else if (q == "Worksheet") { if (!t.close) ++sheet; }
        if (sheet < 0 || size_t(sheet) != shown[b.current]) continue;
        if (q == "Column" && !t.close) {
            if (const auto i = at(t.attrs, "Index"); !i.empty()) columns = std::clamp(atoi(i.c_str()) - 1, 0, kSheetCols - 1);
            const int span = std::clamp(atoi(at(t.attrs, "Span").c_str()), 0, 2000);
            const auto w = at(t.attrs, "Width");
            const float px = at(t.attrs, "Hidden") == "1" ? 0.f : w.empty() ? -1.f : float(std::clamp(Num(w), 0.0, 2000.0) * 96 / 72);
            for (int i = 0; i <= span && columns < kSheetCols; ++i, ++columns) { if (sh.colWidths.size() <= size_t(columns)) sh.colWidths.resize(size_t(columns) + 1, -1.f); sh.colWidths[size_t(columns)] = px; }
        } else if (q == "Row" && !t.close) {
            const auto i = at(t.attrs, "Index"), h = at(t.attrs, "Height");
            row = i.empty() ? row + 1 : atoi(i.c_str()) - 1;
            col = -1;
            if (row < 0 || row >= kSheetRows) break;
            if (at(t.attrs, "Hidden") == "1") sh.rowHeights[row] = 0;
            else if (!h.empty()) sh.rowHeights[row] = float(std::clamp(Num(h), 0.0, 409.5) * 96 / 72);
            if (const int span = std::clamp(atoi(at(t.attrs, "Span").c_str()), 0, kSheetRows - row - 1)) row += span;
        } else if (q == "Cell") {
            if (!t.close) {
                const auto i = at(t.attrs, "Index");
                col = i.empty() ? col + 1 : atoi(i.c_str()) - 1;
                c = Cell{};
                const auto st = styles.find(at(t.attrs, "StyleID"));
                c.style = st == styles.end() ? 0 : st->second;
                across = std::clamp(atoi(at(t.attrs, "MergeAcross").c_str()), 0, kSheetCols); down = std::clamp(atoi(at(t.attrs, "MergeDown").c_str()), 0, kSheetRows);
                if (const auto f = at(t.attrs, "Formula"); !f.empty()) { ++formulas; c.formula = b.Add(Wide(f.substr(0, 8192))); }
                val.clear(); type.clear(); note.clear(); wasNote = false;
                if (const auto l = at(t.attrs, "HRef"); !l.empty() && row >= 0 && col >= 0 && col < kSheetCols) sh.links[Key(row, col)] = Wide(l);
            }
            if (t.close || t.self) {
                if (row < 0 || col < 0 || col >= kSheetCols) continue;
                c.col = uint16_t(col);
                if (type == "Number" && !val.empty()) { c.kind = Cell::Number; c.num = Num(val); }
                else if (type == "Boolean") { c.kind = Cell::Bool; c.num = val == "1"; }
                else if (type == "DateTime") { c.num = Serial(val); c.kind = std::isfinite(c.num) ? Cell::Number : Cell::Text; if (c.kind == Cell::Text) { c.num = 0; c.text = b.Add(Wide(val)); } }
                else if (!val.empty()) { c.kind = type == "Error" ? Cell::Error : Cell::Text; c.text = b.Add(Wide(val).substr(0, kCellText)); }
                if (wasNote && !note.empty() && sh.notes.size() < 20000) sh.notes[Key(row, col)] = Wide(note);
                if (across || down) if (sh.merges.size() < 50000) sh.merges.push_back({row, col, std::min(row + down, kSheetRows - 1), std::min(col + across, kSheetCols - 1)});
                if (c.kind != Cell::Empty || c.formula || !Plain(b.styles[c.style])) build.Add(row, c);
                col += across;
                if (!(++n & 8191) && stop()) return false;
                if (build.cells.size() >= size_t(kMaxCells)) { b.cut = L"rows after " + std::to_wstring(row + 1); break; }
            }
        } else if (q == "Comment") { inNote = !t.close && !t.self; wasNote |= inNote; }
        else if (q == "Data") { inData = !t.close && !t.self && !inNote; if (inData) { type = at(t.attrs, "Type"); val.clear(); } }
        else if (q == "Worksheet" && t.close) break;
    }
    build.Finish(sh);
    b.status = L"Excel 2003 XML workbook  ·  " + b.names[b.current];
    return true;
}

bool Html(const std::string& s, Book& b, const Stop& stop) {
    Looks looks{b, {}};
    Builder build;
    Sheet& sh = b.sheet;
    Xml x(s);
    Tag t;
    std::string_view text;
    int row = -1, col = -1, tables = 0, depth = 0, across = 1, down = 1;
    bool cell = false, head = false, skip = false;
    std::string val, link;
    Style style;
    std::string key;
    std::unordered_map<int, int> busy;      // columns a taller cell from above still covers: the last such row
    uint32_t rowFill = kNone;
    size_t n = 0;
    auto end = [&] {
        if (!cell) return;
        cell = false;
        Cell c;
        c.col = uint16_t(col);
        std::string one;
        for (char ch : val) { if (ch == '\r' || ch == '\t') ch = ' '; if (ch == ' ' && (one.empty() || one.back() == ' ' || one.back() == '\n')) continue; one += ch; }
        Put(b, c, Wide(one));
        c.style = looks.Of(key, style);
        if (!link.empty()) sh.links[Key(row, col)] = Wide(link);
        if (c.kind != Cell::Empty || style.fill != kNone) build.Add(row, c);
        if ((across > 1 || down > 1) && sh.merges.size() < 50000) sh.merges.push_back({row, col, std::min(row + down, kSheetRows) - 1, std::min(col + across, kSheetCols) - 1});
        if (down > 1) for (int i = 0; i < across; ++i) busy[col + i] = row + down - 1;
        col += across - 1;
    };
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k != 1) {
            if (cell && !skip) {
                std::string raw;
                if (k == 2) AppendText(raw, text); else raw.assign(text);
                for (size_t p; (p = raw.find("&nbsp;")) != raw.npos;) raw.replace(p, 6, " ");
                for (char& ch : raw) if (ch == '\n') ch = ' ';
                val += raw;
            }
            continue;
        }
        const std::string q = Lower(t.qname);
        if (q == "style" || q == "script") { skip = !t.close && !t.self; continue; }
        if (q == "table") {
            if (t.close) { if (depth) --depth; if (!depth) end(); continue; }
            if (depth++) continue;
            if (tables++) ++row;       // a blank row between two of them
            continue;
        }
        if (!depth || depth > 1) continue;     // a table inside a cell: its words only
        if (q == "tr") {
            end();
            if (t.close) continue;
            if (++row >= kSheetRows - 1) break;
            col = -1;
            const std::string a = Lower(t.attrs);
            rowFill = CssColor(Tagged(a, "bgcolor"));
        } else if (q == "td" || q == "th") {
            end();
            if (t.close) continue;
            if (row < 0) row = 0;
            ++col;
            for (auto it = busy.find(col); it != busy.end() && it->second >= row; it = busy.find(col)) ++col;
            if (col >= kSheetCols) break;
            cell = true;
            head = q == "th";
            val.clear(); link.clear();
            const std::string a = Lower(t.attrs), css = Tagged(a, "style"), al = Tagged(a, "align");
            across = std::clamp(atoi(Tagged(a, "colspan").c_str()), 1, 1000); down = std::clamp(atoi(Tagged(a, "rowspan").c_str()), 1, 10000);
            auto prop = [&](const char* name) { size_t p = css.find(name); while (p != css.npos && p && isalpha(uint8_t(css[p - 1]))) p = css.find(name, p + 1); if (p == css.npos || (p && css[p - 1] == '-')) return std::string(); p = css.find(':', p); return p == css.npos ? std::string() : css.substr(p + 1, css.find(';', p) - p - 1); };
            style = Style{};
            style.bold = head || prop("font-weight").find("bold") != std::string::npos;
            style.fill = CssColor(Tagged(a, "bgcolor"));
            if (style.fill == kNone) style.fill = CssColor(prop("background-color"));
            if (style.fill == kNone) style.fill = CssColor(prop("background"));
            if (style.fill == kNone) style.fill = rowFill;
            style.color = CssColor(prop("color"));
            const std::string side = al.empty() ? prop("text-align") : al;
            style.align = uint8_t(side.find("center") != side.npos || (side.empty() && head) ? 2 : side.find("right") != side.npos ? 3 : side.find("left") != side.npos ? 1 : 0);
            style.valign = 1;
            key = std::to_string(style.fill) + "/" + std::to_string(style.color) + "/" + std::to_string(style.align) + (style.bold ? "b" : "");
            if (!(++n & 4095) && stop()) return false;
            if (build.cells.size() >= size_t(kMaxCells)) { b.cut = L"rows after " + std::to_wstring(row + 1); break; }
        } else if (cell && !t.close) {
            if (q == "br" || q == "p" || q == "div") { if (!val.empty()) val += '\n'; }
            else if ((q == "b" || q == "strong") && val.empty()) { style.bold = true; key += "b"; }
            else if (q == "a" && link.empty()) { link = Attr(t.attrs, "href"); if (link.rfind("http", 0) != 0) link.clear(); }
        }
    }
    end();
    if (build.cells.empty()) return false;
    build.Finish(sh);
    b.names = {L"Sheet"};
    b.tabs = {kNone};
    Widths(b);
    b.status = L"HTML table saved as a workbook";
    return true;
}

bool Delimited(const std::string& s, Book& b, const Stop& stop) {
    size_t count[3] = {}, lines = 0;
    bool quote = false;
    for (size_t i = 0; i < s.size() && lines < 30; ++i) {
        if (s[i] == '"') quote = !quote;
        else if (!quote) { if (s[i] == '\n') ++lines; for (int k = 0; k < 3; ++k) count[k] += s[i] == "\t;,"[k]; }
    }
    const int best = count[0] >= std::max<size_t>(lines, 1) ? 0 : count[1] >= std::max<size_t>(lines, 1) ? 1 : 2;
    if (count[best] < std::max<size_t>(lines, 1)) return false;
    const char sep = "\t;,"[best];
    Builder build;
    std::string val;
    int row = 0, col = 0;
    quote = false;
    auto end = [&] { if (!val.empty() && col < kSheetCols) { Cell c; c.col = uint16_t(col); Put(b, c, Wide(val)); if (c.kind != Cell::Empty) build.Add(row, c); } val.clear(); ++col; };
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (quote) { if (c != '"') val += c; else if (i + 1 < s.size() && s[i + 1] == '"') { val += c; ++i; } else quote = false; }
        else if (c == '"' && val.empty()) quote = true;
        else if (c == sep) end();
        else if (c == '\n') {
            end(); col = 0;
            if (++row >= kSheetRows || build.cells.size() >= size_t(kMaxCells)) { b.cut = L"rows after " + std::to_wstring(row); break; }
            if (!(row & 4095) && stop()) return false;
        } else if (c != '\r') val += c;
    }
    if (!val.empty()) end();
    if (build.cells.empty()) return false;
    build.Finish(b.sheet);
    b.names = {L"Sheet"};
    b.tabs = {kNone};
    Widths(b);
    b.status = L"Text saved as a workbook";
    return true;
}

} // namespace

double Serial(const std::string& iso) {
    int y = 0, m = 0, d = 0, h = 0, mi = 0;
    double s = 0;
    if (sscanf_s(iso.c_str(), "%d-%d-%dT%d:%d:%lf", &y, &m, &d, &h, &mi, &s) < 3 || m < 1 || m > 12 || y < 0 || y > 9999) return NAN;
    const int a = (14 - m) / 12, yy = y + 4800 - a, mm = m + 12 * a - 3;   // Julian day number
    const int64_t j = d + (153 * mm + 2) / 5 + 365ll * yy + yy / 4 - yy / 100 + yy / 400 - 32045;
    return double(j - 2415019) + (h * 3600 + mi * 60 + s) / 86400;
}

bool ReadXlsText(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop) {
    std::string s;
    bool cut = false;
    size_t formulas = 0, hidden = 0;
    if (!Load(path, s, cut)) { err = L"not a workbook"; return false; }
    const std::string head = Lower(std::string_view(s).substr(0, 65536));
    if (head.find("schemas-microsoft-com:office:spreadsheet") != head.npos && head.find("workbook") != head.npos) { if (!Xml2003(s, which, b, stop, formulas, hidden)) { err = L"no worksheets in it"; return false; } }
    else if (head.find("<table") != head.npos || head.find("<html") != head.npos) { if (!Html(s, b, stop)) { err = L"no table in it"; return false; } }
    else if (head[0] == '<' || !Delimited(s, b, stop)) { err = L"not a workbook"; return false; }
    if (cut && b.cut.empty()) b.cut = L"what follows the first 64 MB";
    Heights(b, stop);
    if (stop()) return false;
    SheetInfo(b, formulas, hidden);
    return true;
}

} // namespace glimpse::fil::sheet
