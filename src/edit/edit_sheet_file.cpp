// Pluto - Quick Edit: reads and writes the package of an Excel workbook (see edit_sheet_file.h).
#include "edit/edit_sheet_file.h"
#include "files/fil_opc.h"
#include "files/fil_xl.h"
#include <shlwapi.h>
#include <xmllite.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <string_view>

namespace glimpse::edit {
namespace {
using zipw::FromUtf8;
using zipw::ToUtf8;
#include "edit_office_xml.h"
#include "edit_office_props.h"
}

namespace sheetfile {

using fil::sheet::Cell;
using fil::sheet::ColName;
using fil::sheet::Key;
using fil::sheet::ParseRef;
using fil::sheet::Sheet;
using fil::sheet::kNone;
using fil::sheet::kSheetCols;
using fil::sheet::kSheetRows;

namespace {

constexpr uint64_t kPart = 200u << 20;

// ------------------------------------------------------------------ tags, by their place in the text
struct Tags {
    std::string_view xml, tag, name;            // name without its prefix
    size_t begin = 0, next = 0;
    bool closing = false, empty = false;

    explicit Tags(std::string_view x, size_t from = 0) : xml(x), next(from) {}
    bool Read() {
        for (;;) {
            begin = xml.find('<', next);
            if (begin == xml.npos) return false;
            const auto tail = xml.substr(begin, 9);
            if (tail.starts_with("<!--") || tail.starts_with("<?") || tail.starts_with("<![CDATA[")) {
                const std::string_view end = tail.starts_with("<!--") ? "-->" : tail.starts_with("<?") ? "?>" : "]]>";
                const auto last = xml.find(end, begin + 2);
                if (last == xml.npos) return false;
                next = last + end.size();
                continue;
            }
            char quote = 0;
            size_t i = begin + 1;
            for (; i < xml.size(); ++i) {
                const char c = xml[i];
                if (quote) { if (c == quote) quote = 0; }
                else if (c == '\'' || c == '"') quote = c;
                else if (c == '>') break;
            }
            if (i == xml.size()) return false;
            next = i + 1;
            tag = xml.substr(begin, next - begin);
            closing = tag[1] == '/';
            empty = xml[i - 1] == '/';
            const size_t start = closing ? 2 : 1;
            name = tag.substr(start, tag.find_first_of(" \t\r\n/>", start) - start);
            if (const size_t p = name.find(':'); p != name.npos) name.remove_prefix(p + 1);
            return true;
        }
    }
    std::string_view Attr(std::string_view key) const { auto [i, n] = AttributeSpan(tag, key); return i == tag.npos ? std::string_view{} : tag.substr(i, n); }
    int Num(std::string_view key, int missing) const { const auto v = Attr(key); int n = 0; return !v.empty() && std::from_chars(v.data(), v.data() + v.size(), n).ec == std::errc() ? n : missing; }
    // After an opening tag: moves behind the element's end and returns where its content stops.
    size_t Skip() {
        if (empty) return next;
        size_t deep = 1, stop = next;
        while (deep && Read()) { stop = begin; if (closing) --deep; else if (!empty) ++deep; }
        return stop;
    }
};

std::string SetAttr(std::string tag, const char* key, const std::string& value) {
    auto [at, n] = AttributeSpan(tag, key);
    if (at != tag.npos) return tag.replace(at, n, value);
    size_t end = tag.size() - 1;
    if (tag[end - 1] == '/') --end;
    while (end && isspace(static_cast<unsigned char>(tag[end - 1]))) --end;
    return tag.insert(end, std::string(" ") + key + "=\"" + value + "\"");
}
std::string DropAttr(std::string tag, const char* key) {
    auto [at, n] = AttributeSpan(tag, key);
    if (at == tag.npos) return tag;
    size_t a = tag.rfind(key, at);
    while (a && isspace(static_cast<unsigned char>(tag[a - 1]))) --a;
    return tag.erase(a, at + n + 1 - a);
}
std::string Prefix(std::string_view xml, std::string_view root) {   // "x:" when the file writes <x:worksheet>
    Tags t(xml);
    while (t.Read()) if (t.name == root) { const auto full = t.tag.substr(1, t.tag.find_first_of(" \t\r\n/>", 1) - 1); return std::string(full.substr(0, full.size() - root.size())); }
    return {};
}
std::string RefOf(int r, int c) { return ToUtf8(ColName(c)) + std::to_string(r + 1); }
std::string RangeText(const Range& r) { const auto a = RefOf(r.r0, r.c0); return r.r0 == r.r1 && r.c0 == r.c1 ? a : a + ":" + RefOf(r.r1, r.c1); }
bool ReadRange(std::string_view s, Range& r) {
    const size_t c = s.find(':');
    if (!ParseRef(s.substr(0, c), r.r0, r.c0)) return false;
    r.r1 = r.r0; r.c1 = r.c0;
    return c == s.npos || ParseRef(s.substr(c + 1), r.r1, r.c1);
}
std::string Number(double v) { char b[40]; const auto e = std::to_chars(b, b + sizeof b, v); std::string s(b, e.ptr); for (auto& c : s) if (c == 'e') c = 'E'; return s; }

std::string Words(const std::wstring& w) {      // cell text: control characters as _x0007_, and a real "_x0007_" kept apart from that
    std::wstring o;
    for (size_t i = 0; i < w.size(); ++i) {
        const wchar_t c = w[i];
        if ((c < 32 && c != L'\n' && c != L'\t') || c == 0xFFFE || c == 0xFFFF) { o += Format(L"_x%04X_", unsigned(c)); continue; }
        if (c >= 0xD800 && c < 0xE000 && !(c < 0xDC00 ? i + 1 < w.size() && IS_LOW_SURROGATE(w[i + 1]) : i > 0 && IS_HIGH_SURROGATE(w[i - 1]))) { o += L'\xFFFD'; continue; }
        if (c == L'_' && i + 6 < w.size() && w[i + 1] == L'x' && w[i + 6] == L'_' && w.substr(i + 2, 4).find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring::npos) { o += L"_x005F_"; continue; }
        o += c;
    }
    return XmlEncode(o);
}

using Parts = Modified;                         // name -> new XML
struct Source {
    zipw::ZipReader& zip;
    Parts& changed;
    std::wstring& err;
    const zipw::ZEntry* Find(const std::wstring& name) const { for (auto& e : zip.Entries()) if (!_wcsicmp(e.name.c_str(), name.c_str())) return &e; return nullptr; }
    bool Read(const std::wstring& name, std::string& out) const {   // as it is by now
        const auto* e = Find(name);
        if (!e) return false;
        if (const auto it = changed.find(e->name); it != changed.end()) { out = it->second; return true; }
        return zip.ExtractToMemory(*e, out, err, kPart);
    }
    void Put(const std::wstring& name, std::string xml) { const auto* e = Find(name); changed[e ? e->name : name] = std::move(xml); }
};

// The parts a part points to: (relationship type's last word, part)
std::vector<std::pair<std::string, std::wstring>> Links(const Source& s, const std::wstring& part) {
    std::vector<std::pair<std::string, std::wstring>> v;
    const size_t p = part.rfind(L'/');
    const std::wstring dir = p == std::wstring::npos ? L"" : part.substr(0, p + 1);
    std::string xml;
    if (!s.Read(dir + L"_rels/" + part.substr(dir.size()) + L".rels", xml)) return v;
    Tags t(xml);
    while (t.Read()) {
        if (t.closing || t.name != "Relationship" || t.Attr("TargetMode") == "External") continue;
        std::wstring to = XmlDecode(std::string(t.Attr("Target")));
        if (!to.empty() && to[0] == L'/') to.erase(0, 1);
        else {
            std::wstring base = dir;
            while (to.starts_with(L"../")) { to.erase(0, 3); const size_t q = base.size() > 1 ? base.rfind(L'/', base.size() - 2) : std::wstring::npos; base.resize(q == std::wstring::npos ? 0 : q + 1); }
            to = base + (to.starts_with(L"./") ? to.substr(2) : to);
        }
        const auto type = t.Attr("Type");
        v.push_back({std::string(type.substr(type.rfind('/') + 1)), to});
    }
    return v;
}

// ------------------------------------------------------------------ rows and columns come and go
std::string MoveList(std::string_view refs, const Op& op) {   // "A1:B2 D4"
    std::string o;
    for (size_t i = 0; i < refs.size();) {
        size_t e = refs.find(' ', i);
        if (e == refs.npos) e = refs.size();
        Range r{};
        if (ReadRange(refs.substr(i, e - i), r) && Move(r, op)) { if (!o.empty()) o += ' '; o += RangeText(r); }
        i = e + 1;
    }
    return o;
}

// Rewrites one part. own: the worksheet (or a table, drawing or comment of it) whose rows or columns moved.
struct Mover {
    const Op& op;
    std::wstring sheet;                         // the moved one
    bool own;

    // anchor: the first cell of the range a condition is written for. If that one goes, the formula is written for the next.
    std::string Formula(std::string_view inner, const Range* anchor = nullptr) const { return XmlEncode(MoveRule(XmlDecode(std::string(inner)), own, sheet, op, anchor)); }

    std::string Run(const std::string& xml) const {
        std::string o;
        o.reserve(xml.size() + xml.size() / 16);
        Tags t(xml);
        size_t at = 0;                          // copied up to here
        int row = -1, col = -1;
        Range rule{};
        bool ruled = false;
        auto keep = [&](size_t to) { o.append(xml, at, to - at); at = to; };
        auto put = [&](const std::string& s) { keep(t.begin); o += s; at = t.next; };
        auto drop = [&] { keep(t.begin); t.Skip(); at = t.next; };
        auto inner = [&](const std::string& s) { const size_t from = t.next; keep(from); const size_t to = xml.find('<', from); o += s; at = to; };
        while (t.Read()) {
            if (t.closing) continue;
            const auto n = t.name;
            if (!t.empty && (n == "f" || n == "formula" || n == "formula1" || n == "formula2" || n == "calculatedColumnFormula" || n == "totalsRowFormula" || n == "definedName")) {
                const size_t to = xml.find('<', t.next);
                if (to == xml.npos || xml[to + 1] != '/') continue;   // CDATA: Excel never writes it
                bool there = ruled && n.starts_with("formula");
                if (own && n == "f" && t.tag.starts_with("<xm:")) {   // these name their cells after the formula
                    const size_t q = xml.find("<xm:sqref>", to), e = q == xml.npos ? q : xml.find_first_of(" <", q + 10);
                    there = e != xml.npos && ReadRange(std::string_view(xml).substr(q + 10, e - q - 10), rule);
                    ruled = false;
                }
                inner(Formula(std::string_view(xml).substr(t.next, to - t.next), there ? &rule : nullptr));
                continue;
            }
            if (n == "worksheetSource" && !own) {   // what a pivot table is made from
                Range r{};
                if (!_wcsicmp(XmlDecode(std::string(t.Attr("sheet"))).c_str(), sheet.c_str()) && ReadRange(t.Attr("ref"), r) && Move(r, op)) put(SetAttr(std::string(t.tag), "ref", RangeText(r)));
                continue;
            }
            if (!own) continue;
            if (n == "row") {
                row = t.Num("r", row + 2) - 1;
                col = -1;
                if (op.rows) { const int to = Move(row, op); if (to < 0) { drop(); continue; } put(SetAttr(std::string(t.tag), "r", std::to_string(to + 1))); }
                else put(DropAttr(std::string(t.tag), "spans"));
            } else if (n == "c" && row >= 0) {
                int r = row, c = col + 1;
                if (const auto ref = t.Attr("r"); !ref.empty()) ParseRef(ref, r, c);
                col = c;
                const int nr = op.rows ? Move(row, op) : row, nc = op.rows ? c : Move(c, op);
                if (nc < 0) { drop(); continue; }
                put(SetAttr(std::string(t.tag), "r", RefOf(nr, nc)));
            } else if (n == "col" && !op.rows) {
                Range r{0, t.Num("min", 1) - 1, 0, t.Num("max", 1) - 1};
                if (!Move(r, op)) { drop(); continue; }
                put(SetAttr(SetAttr(std::string(t.tag), "min", std::to_string(r.c0 + 1)), "max", std::to_string(r.c1 + 1)));
            } else if (n == "dimension" || n == "mergeCell" || n == "hyperlink" || n == "autoFilter" || n == "sortState" || n == "sortCondition" || n == "table" || n == "comment" || n == "threadedComment") {
                Range r{};
                if (!ReadRange(t.Attr("ref"), r)) continue;
                const bool there = Move(r, op);
                if (n == "dimension") { put(SetAttr(std::string(t.tag), "ref", there ? RangeText(r) : "A1")); continue; }
                if (!there || (n == "mergeCell" && r.r0 == r.r1 && r.c0 == r.c1)) { drop(); continue; }
                put(SetAttr(std::string(t.tag), "ref", RangeText(r)));
            } else if (n == "selection" || n == "conditionalFormatting" || n == "dataValidation" || n == "protectedRange" || n == "ignoredError") {
                const auto refs = t.Attr("sqref");
                if (refs.empty()) continue;
                ruled = ReadRange(refs.substr(0, refs.find(' ')), rule);
                std::string to = MoveList(refs, op), tag(t.tag);
                if (to.empty()) { if (n != "selection") { drop(); continue; } to = "A1"; tag = DropAttr(DropAttr(tag, "activeCell"), "activeCellId"); }
                else if (int r = 0, c = 0; n == "selection" && ParseRef(t.Attr("activeCell"), r, c)) {
                    const int a = Move(op.rows ? r : c, op);
                    tag = a < 0 ? DropAttr(DropAttr(tag, "activeCell"), "activeCellId") : SetAttr(tag, "activeCell", op.rows ? RefOf(a, c) : RefOf(r, a));
                }
                put(SetAttr(tag, "sqref", to));
            } else if (n == "sqref" && !t.empty) {   // conditional formats and sparklines of newer versions
                const size_t to = xml.find('<', t.next);
                const std::string moved = MoveList(std::string_view(xml).substr(t.next, to - t.next), op);
                inner(moved.empty() ? RefOf(op.rows ? op.at : 0, op.rows ? 0 : op.at) : moved);
            } else if (n == "brk") {
                continue;                       // Breaks() below
            } else if (!t.empty && (n == "row" || n == "col")) {}
        }
        o.append(xml, at);
        return o;
    }
    // Pictures and charts sit between two cells: <xdr:from><xdr:col>1</xdr:col>...<xdr:row>4</xdr:row>
    std::string Anchors(const std::string& xml) const {
        std::string o;
        Tags t(xml);
        size_t at = 0;
        bool in = false;
        while (t.Read()) {
            if (t.name == "from" || t.name == "to") in = !t.closing;
            if (!in || t.closing || t.name != (op.rows ? "row" : "col")) continue;
            const size_t to = xml.find('<', t.next);
            int v = atoi(xml.c_str() + t.next);
            const int m = Move(v, op);
            o.append(xml, at, t.next - at);
            o += std::to_string(m < 0 ? op.at : m);
            at = to;
        }
        return o.append(xml, at);
    }
    // The yellow notes: a second description of the same comments, in old VML.
    std::string Vml(std::string x) const {
        auto each = [&](const char* open, auto&& fn) {
            for (size_t p = 0; (p = x.find(open, p)) != std::string::npos;) {
                p += strlen(open);
                const size_t e = x.find('<', p);
                if (e == std::string::npos) return;
                const std::string n = fn(x.substr(p, e - p));
                x.replace(p, e - p, n);
                p += n.size();
            }
        };
        auto one = [&](const std::string& s) { const int m = Move(atoi(s.c_str()), op); return std::to_string(m < 0 ? op.at : m); };
        each(op.rows ? "<x:Row>" : "<x:Column>", one);
        each("<x:Anchor>", [&](const std::string& s) {
            std::vector<std::string> v;
            for (size_t i = 0; i <= s.size();) { size_t e = s.find(',', i); if (e == std::string::npos) e = s.size(); v.push_back(s.substr(i, e - i)); i = e + 1; }
            if (v.size() != 8) return s;
            for (int k : {op.rows ? 2 : 0, op.rows ? 6 : 4}) v[size_t(k)] = " " + one(v[size_t(k)]);
            std::string o;
            for (auto& p : v) o += (o.empty() ? "" : ",") + p;
            return o;
        });
        return x;
    }
};

// Page breaks, and lists that lost entries: counts have to fit, and an empty list isn't allowed.
std::string Recount(const std::string& xml, const Op& op) {
    std::string o;
    Tags t(xml);
    size_t at = 0;
    while (t.Read()) {
        const auto n = t.name;
        const bool breaks = n == "rowBreaks" || n == "colBreaks";
        if (t.closing || t.empty || !(breaks || n == "mergeCells" || n == "dataValidations" || n == "hyperlinks" || n == "ignoredErrors" || n == "protectedRanges" || n == "cols")) continue;
        const size_t begin = t.begin, open = t.next;
        std::string head(t.tag), body;
        const bool moves = breaks && (n == "rowBreaks") == op.rows;
        int count = 0, manual = 0;
        size_t copied = open;
        while (t.Read() && !(t.closing && t.name == n)) {
            if (t.closing) continue;
            const size_t b = t.begin;
            std::string tag(t.tag);
            const bool man = t.Attr("man") == "1";
            const int id = t.Num("id", 0);
            const bool self = t.empty;
            if (!self) t.Skip();
            if (moves) {
                const int m = Move(id, op);
                body.append(xml, copied, b - copied);
                copied = t.next;
                if (m <= 0) continue;
                body += SetAttr(tag, "id", std::to_string(m));
                if (!self) body.append(xml, b + tag.size(), t.next - b - tag.size());
            }
            ++count;
            manual += man;
        }
        body.append(xml, copied, t.begin - copied);
        o.append(xml, at, begin - at);
        at = t.next;
        if (!count) continue;
        if (AttributeSpan(head, "count").first != std::string::npos) head = SetAttr(head, "count", std::to_string(count));
        if (breaks) head = SetAttr(head, "manualBreakCount", std::to_string(manual));
        o += head + body + std::string(t.tag);
    }
    return o.append(xml, at);
}

// "The same formula, moved" is short for the file and wrong as soon as one of the cells goes its own way.
std::string PlainFormulas(const std::string& xml, const std::set<int>* only) {
    struct Master { std::string f; int r, c; };
    std::map<int, Master> masters;
    std::string o;
    Tags t(xml);
    size_t at = 0;
    int row = -1, col = -1, r = 0, c = 0;
    while (t.Read()) {
        if (t.closing) continue;
        if (t.name == "row") { row = t.Num("r", row + 2) - 1; col = -1; }
        else if (t.name == "c") { r = row; c = col + 1; if (const auto ref = t.Attr("r"); !ref.empty()) ParseRef(ref, r, c); col = c; }
        else if (t.name == "f" && t.Attr("t") == "shared") {
            const int si = t.Num("si", -1);
            if (only && !only->count(si)) continue;
            const size_t begin = t.begin;
            const std::string open(t.tag.substr(0, t.tag.find_first_of(" \t\r\n/>", 1)));
            std::string text;
            if (!t.empty) { const size_t from = t.next, to = t.Skip(); text = xml.substr(from, to - from); }
            std::string f;
            if (!text.empty()) { f = ToUtf8(XmlDecode(text)); masters[si] = {f, r, c}; }
            else if (auto m = masters.find(si); m != masters.end()) f = fil::sheet::ShiftFormula(m->second.f, r - m->second.r, c - m->second.c);
            else continue;
            o.append(xml, at, begin - at);
            o += open + ">" + XmlEncode(FromUtf8(f)) + "</" + open.substr(1) + ">";
            at = t.next;
        }
    }
    return o.append(xml, at);
}

bool ApplyOp(Source& s, const Books& books, const std::wstring& workbook, const Op& op) {
    const std::wstring moved = books[0]->names[size_t(op.sheet)], part = books[0]->parts[size_t(op.sheet)];
    std::string xml;
    std::set<std::wstring> seen;
    for (size_t i = 0; i < books[0]->parts.size(); ++i) {
        const auto& p = books[0]->parts[i];
        if (!seen.insert(ToLower(p)).second) continue;
        if (!s.Read(p, xml)) return false;
        const bool own = int(i) == op.sheet;
        std::string to = Mover{op, moved, own}.Run(xml);
        if (own) to = Recount(to, op);
        if (to != xml) s.Put(p, std::move(to));
        for (auto& [type, target] : Links(s, p)) {
            const bool notes = type == "comments" || type == "threadedComment";
            if (type != "table" && !(own && (notes || type == "drawing" || type == "vmlDrawing"))) continue;
            if (!seen.insert(ToLower(target)).second || !s.Read(target, xml)) continue;
            const Mover m{op, moved, own};
            std::string n = type == "drawing" ? m.Anchors(xml) : type == "vmlDrawing" ? m.Vml(xml) : m.Run(xml);
            if (n != xml) s.Put(target, std::move(n));
        }
    }
    if (!s.Read(workbook, xml)) return false;
    if (std::string n = Mover{op, moved, false}.Run(xml); n != xml) s.Put(workbook, std::move(n));
    for (auto& e : s.zip.Entries()) {
        const auto n = ToLower(e.name);
        if (!n.ends_with(L".xml") || !(n.starts_with(L"xl/charts/") || n.starts_with(L"xl/pivotcache/pivotcachedefinition")) || !s.Read(e.name, xml)) continue;
        if (std::string to = Mover{op, moved, false}.Run(xml); to != xml) s.Put(e.name, std::move(to));
    }
    return true;
}

// ------------------------------------------------------------------ styles.xml: a cell format is a line of numbers into other lists
class StyleBook {
public:
    explicit StyleBook(std::string xml) : xml_(std::move(xml)) {
        ns_ = Prefix(xml_, "styleSheet");
        Tags t(xml_);
        while (t.Read()) {
            if (t.closing) continue;
            if (t.name == "styleSheet") { root_ = t.next; continue; }
            List* l = t.name == "numFmts" ? &formats_ : t.name == "fonts" ? &fonts_ : t.name == "fills" ? &fills_ : t.name == "borders" ? &borders_ : t.name == "cellXfs" ? &cells_ : nullptr;
            if (!l) { t.Skip(); continue; }
            l->begin = t.begin;
            l->head = t.tag;
            const std::string_view outer = t.name;
            if (!t.empty) while (t.Read() && !(t.closing && t.name == outer)) { const size_t b = t.begin; t.Skip(); l->items.push_back(xml_.substr(b, t.next - b)); }
            l->end = t.next;
            l->old = l->items.size();
        }
    }
    bool Ready() const { return xml_.find("AlternateContent") == xml_.npos && !fonts_.items.empty() && !fills_.items.empty() && !borders_.items.empty() && !cells_.items.empty(); }

    int Get(int base, const Look& look) {
        if (!look.has) return base;
        auto [it, fresh] = made_.try_emplace({base, look}, 0);
        if (!fresh) return it->second;
        std::string xf = cells_.items[size_t(base) < cells_.items.size() ? size_t(base) : 0];
        auto head = [&]() { return xf.substr(0, xf.find('>') + 1); };
        auto number = [&](const char* k) { const std::string h = head(); auto [i, n] = AttributeSpan(h, k); return i == h.npos ? 0 : atoi(h.c_str() + i); };
        auto set = [&](const char* k, int v, const char* apply) { const std::string h = head(); xf = SetAttr(SetAttr(h, k, std::to_string(v)), apply, "1") + xf.substr(h.size()); };
        if (look.has & (Look::Bold | Look::Italic | Look::Underline | Look::Strike | Look::Color | Look::Size)) set("fontId", Add(fonts_, Font(fonts_.items[Clip(fonts_, number("fontId"))], look)), "applyFont");
        if (look.has & Look::Fill) set("fillId", look.fill == kNone ? 0 : Add(fills_, "<" + ns_ + "fill><" + ns_ + "patternFill patternType=\"solid\"><" + ns_ + "fgColor rgb=\"" + Rgb(look.fill) + "\"/><" + ns_ + "bgColor indexed=\"64\"/></" + ns_ + "patternFill></" + ns_ + "fill>"), "applyFill");
        if (look.has & Look::Border) {
            std::string b = "<" + ns_ + "border>";
            for (const char* e : {"left", "right", "top", "bottom"}) b += "<" + ns_ + e + (look.on & Look::Border ? " style=\"thin\"><" + ns_ + "color indexed=\"64\"/></" + ns_ + e + ">" : "/>");
            set("borderId", Add(borders_, b + "<" + ns_ + "diagonal/></" + ns_ + "border>"), "applyBorder");
        }
        if (look.has & Look::Format) set("numFmtId", FormatId(look.format), "applyNumberFormat");
        if (look.has & (Look::Align | Look::VAlign | Look::Wrap)) {
            const std::string h = head();
            std::string body = h.ends_with("/>") ? "" : xf.substr(h.size(), xf.rfind("</") - h.size()), al = "<" + ns_ + "alignment/>";
            Tags t(body);
            while (t.Read()) if (t.name == "alignment" && !t.closing) { const size_t b = t.begin; al = t.tag; if (!t.empty) { al = al.substr(0, al.size() - 1) + "/>"; t.Skip(); } body.erase(b, t.next - b); break; }
            if (look.has & Look::Align) al = look.align ? SetAttr(al, "horizontal", look.align == 1 ? "left" : look.align == 2 ? "center" : "right") : DropAttr(al, "horizontal");
            if (look.has & Look::VAlign) al = look.valign == 2 ? DropAttr(al, "vertical") : SetAttr(al, "vertical", look.valign ? "center" : "top");
            if (look.has & Look::Wrap) al = look.on & Look::Wrap ? SetAttr(al, "wrapText", "1") : DropAttr(al, "wrapText");
            std::string open = SetAttr(h, "applyAlignment", "1");
            if (open.ends_with("/>")) open = open.substr(0, open.size() - 2) + ">";
            xf = open + al + body + "</" + ns_ + "xf>";
        }
        cells_.items.push_back(xf);
        return it->second = int(cells_.items.size()) - 1;
    }
    std::string Finish() {
        std::string x = xml_;
        std::vector<List*> v;
        for (List* l : {&formats_, &fonts_, &fills_, &borders_, &cells_}) if (l->items.size() != l->old) v.push_back(l);
        std::sort(v.begin(), v.end(), [](auto a, auto b) { return a->begin > b->begin; });   // from the end, so the places before stay right
        for (List* l : v) {
            std::string more;
            for (size_t i = l->old; i < l->items.size(); ++i) more += l->items[i];
            if (!l->end) { x.insert(root_, "<" + ns_ + "numFmts count=\"" + std::to_string(l->items.size()) + "\">" + more + "</" + ns_ + "numFmts>"); continue; }
            const std::string head = SetAttr(l->head, "count", std::to_string(l->items.size()));
            if (head.ends_with("/>")) { x.replace(l->begin, l->end - l->begin, head.substr(0, head.size() - 2) + ">" + more + "</" + head.substr(1, head.find_first_of(" />", 1) - 1) + ">"); continue; }
            x.insert(x.rfind("</", l->end - 1), more);
            x.replace(l->begin, l->head.size(), head);
        }
        return x;
    }

private:
    struct List { size_t begin = 0, end = 0, old = 0; std::string head; std::vector<std::string> items; };
    static size_t Clip(const List& l, int i) { return size_t(i) < l.items.size() ? size_t(i) : 0; }
    static std::string Rgb(uint32_t c) { char b[12]; snprintf(b, sizeof b, "FF%06X", c & 0xFFFFFF); return b; }
    static int Add(List& l, const std::string& item) {
        for (size_t i = 0; i < l.items.size(); ++i) if (l.items[i] == item) return int(i);
        l.items.push_back(item);
        return int(l.items.size()) - 1;
    }
    int FormatId(const std::wstring& code) {
        if (code.empty()) return 0;
        for (int i = 1; i < 50; ++i) if (fil::sheet::BuiltinFormat(i) == code && i != 5 && i != 6 && i != 7 && i != 8 && (i < 15 || i > 19) && i < 37) return i;   // the others look different in each country
        int next = 164;
        for (auto& f : formats_.items) {
            Tags t(f);
            t.Read();
            const int id = t.Num("numFmtId", 0);
            if (XmlDecode(std::string(t.Attr("formatCode"))) == code) return id;
            next = std::max(next, id + 1);
        }
        formats_.items.push_back("<" + ns_ + "numFmt numFmtId=\"" + std::to_string(next) + "\" formatCode=\"" + XmlEncode(code) + "\"/>");
        return next;
    }
    std::string Font(const std::string& font, const Look& look) const {
        std::map<std::string, std::string> kids;
        Tags t(font);
        t.Read();
        if (!t.empty) while (t.Read() && !(t.closing && t.name == "font")) { const std::string k(t.name); const size_t b = t.begin; t.Skip(); kids[k] = font.substr(b, t.next - b); }
        auto flag = [&](uint32_t bit, const char* name) { if (look.has & bit) { if (look.on & bit) kids[name] = "<" + ns_ + name + "/>"; else kids.erase(name); } };
        flag(Look::Bold, "b");
        flag(Look::Italic, "i");
        flag(Look::Underline, "u");
        flag(Look::Strike, "strike");
        if (look.has & Look::Color) { if (look.color == kNone) kids["color"] = "<" + ns_ + "color theme=\"1\"/>"; else kids["color"] = "<" + ns_ + "color rgb=\"" + Rgb(look.color) + "\"/>"; }
        if (look.has & Look::Size) kids["sz"] = "<" + ns_ + "sz val=\"" + Number(look.size) + "\"/>";
        std::string o = "<" + ns_ + "font>";
        for (const char* k : {"b", "i", "strike", "condense", "extend", "outline", "shadow", "u", "vertAlign", "sz", "color", "name", "family", "charset", "scheme"}) if (auto it = kids.find(k); it != kids.end()) { o += it->second; kids.erase(it); }
        for (auto& [k, v] : kids) o += v;
        return o + "</" + ns_ + "font>";
    }
    std::string xml_, ns_;
    size_t root_ = 0;
    List formats_, fonts_, fills_, borders_, cells_;
    std::map<std::pair<int, Look>, int> made_;
};

// ------------------------------------------------------------------ words with several looks: what was typed takes the look around it
struct Strings {                                // sharedStrings.xml
    std::wstring part;
    std::string xml;
    std::vector<std::pair<size_t, size_t>> items;
    bool Read(const Source& s, const std::wstring& name) {
        part = name;
        if (!s.Read(name, xml)) return false;
        Tags t(xml);
        while (t.Read()) if (t.name == "si" && !t.closing) { const size_t b = t.begin; t.Skip(); items.push_back({b, t.next}); }
        return true;
    }
};
std::string RichText(std::string_view item, const std::wstring& now) {   // "" = there is only one look
    struct Run { std::string look; std::wstring text; };
    std::vector<Run> runs;
    Tags t(item);
    t.Read();
    if (t.tag.find(':') != t.tag.npos && t.tag.find(':') < t.tag.find_first_of(" />")) return {};
    while (t.Read()) {
        if (t.closing) continue;
        if (t.name == "r") runs.push_back({});
        else if (t.name == "rPr" && !runs.empty()) { const size_t b = t.begin; t.Skip(); runs.back().look = std::string(item.substr(b, t.next - b)); }
        else if (t.name == "t") { if (runs.empty()) return {}; const size_t from = t.next, to = t.Skip(); if (!t.empty || to > from) runs.back().text = XmlDecode(std::string(item.substr(from, to - from))); }
        else t.Skip();                          // hints how to say it no longer fit
    }
    if (runs.size() < 2) return {};
    std::wstring was;
    for (auto& r : runs) was += r.text;
    size_t a = 0, z = 0;
    while (a < was.size() && a < now.size() && was[a] == now[a]) ++a;
    while (z < was.size() - a && z < now.size() - a && was[was.size() - 1 - z] == now[now.size() - 1 - z]) ++z;
    if (!a && !z) return {};
    const std::wstring typed = now.substr(a, now.size() - a - z);
    std::string o;
    size_t at = 0;
    bool done = false;
    for (size_t i = 0; i < runs.size(); ++i) {
        const size_t end = at + runs[i].text.size(), stop = was.size() - z;
        std::wstring left = runs[i].text.substr(0, a > at ? std::min(a - at, runs[i].text.size()) : 0);
        const std::wstring right = end > stop ? runs[i].text.substr(stop > at ? stop - at : 0) : L"";
        const bool here = !done && (a < end || i + 1 == runs.size() || (a == end && stop == a));   // where the first replaced letter was
        if (here) { left += typed; done = true; }
        left += right;
        at = end;
        if (!left.empty()) o += "<r>" + runs[i].look + "<t xml:space=\"preserve\">" + Words(left) + "</t></r>";
    }
    return o;
}

// ------------------------------------------------------------------ one worksheet
struct Writer {
    const Book& book;
    const SheetEdits& edits;
    StyleBook* styles;
    const Strings* strings;
    std::set<size_t> freed;                     // shared texts that lost a cell
    size_t lost = 0;
    std::string ns;

    const Cell* Now(int r, int c) const { return book.sheet.At(r, c); }

    // <c> with new content. was: the old element, "" for a new one.
    std::string Make(int r, int c, const Mark& m, std::string_view was) {
        Tags t(was);
        std::string open = "<" + ns + "c r=\"" + RefOf(r, c) + "\"/>", inner, type;
        bool had = false;
        if (!was.empty() && t.Read()) { open = t.tag; had = true; type = t.Attr("t"); if (!t.empty) { const size_t from = t.next, to = t.Skip(); inner = was.substr(from, to - from); } }
        const Cell* now = Now(r, c);
        int style = 0;
        { Tags h(open); h.Read(); style = h.Num("s", had ? 0 : ColStyle(c)); if (AttributeSpan(open, "r").first == std::string::npos) open = SetAttr(open, "r", RefOf(r, c)); }
        if (m.base >= 0) style = m.base;
        if (styles) style = styles->Get(style, m.look);
        open = style ? SetAttr(open, "s", std::to_string(style)) : DropAttr(open, "s");
        if (m.value == Mark::Same) return open.ends_with("/>") ? open : open + inner + "</" + ns + "c>";
        // the old content goes
        std::string formula, item;
        if (!inner.empty()) {
            Tags i(inner);
            while (i.Read()) {
                if (i.closing) continue;
                const size_t b = i.begin, from = i.next;
                const std::string k(i.name);
                const size_t to = i.Skip();
                if (k == "f") formula = inner.substr(b, i.next - b);
                else if (k == "is") item = inner.substr(b, i.next - b);
                else if (k == "v" && type == "s") { const size_t n = size_t(atoi(inner.substr(from, to - from).c_str())); freed.insert(n); ++lost; if (strings && n < strings->items.size()) item = strings->xml.substr(strings->items[n].first, strings->items[n].second - strings->items[n].first); }
            }
        }
        if (open.ends_with("/>")) open = open.substr(0, open.size() - 2) + ">";
        open = DropAttr(open, "t");
        if (m.value == Mark::Content) {
            open = DropAttr(DropAttr(DropAttr(open, "cm"), "vm"), "ph");
            formula = now && now->formula ? "<" + ns + "f>" + XmlEncode(book.Text(now->formula).substr(1)) + "</" + ns + "f>" : "";
        }
        std::string value;
        const char* kind = nullptr;
        const std::string v = "<" + ns + "v>", ve = "</" + ns + "v>";
        switch (now ? now->kind : Cell::Empty) {
        case Cell::Number: value = v + Number(now->num) + ve; break;
        case Cell::Bool: kind = "b"; value = v + (now->num ? "1" : "0") + ve; break;
        case Cell::Error: kind = "e"; value = v + XmlEncode(book.Text(now->text)) + ve; break;
        case Cell::Text:
            if (!formula.empty()) { kind = "str"; value = v + Words(book.Text(now->text)) + ve; }
            else {
                kind = "inlineStr";
                const std::wstring& w = book.Text(now->text);
                const std::string rich = ns.empty() && !item.empty() ? RichText(item, w) : "";
                value = "<" + ns + "is>" + (rich.empty() ? "<" + ns + "t xml:space=\"preserve\">" + Words(w) + "</" + ns + "t>" : rich) + "</" + ns + "is>";
            }
            break;
        default: if (!formula.empty() && m.value == Mark::Result) { kind = "str"; value = v + ve; } break;   // a formula that says ""
        }
        if (kind) open = SetAttr(open, "t", kind);
        if (formula.empty() && value.empty()) return open.substr(0, open.size() - 1) + "/>";
        return open + formula + value + "</" + ns + "c>";
    }
    int ColStyle(int c) const { for (auto& [r, s] : book.sheet.colStyles) if (c >= r.c0 && c <= r.c1) return int(s); return 0; }

    std::string Run(const std::string& xml) {
        ns = Prefix(xml, "worksheet");
        std::string o;
        o.reserve(xml.size() + edits.cells.size() * 60);
        Tags t(xml);
        size_t at = 0;
        auto it = edits.cells.begin();
        const auto end = edits.cells.end();
        auto rowOf = [](uint64_t k) { return int(k >> 16); };
        auto colOf = [](uint64_t k) { return int(k & 0xFFFF); };
        auto useful = [&](const Mark& m, int r, int c) { return m.value != Mark::Result && (m.base > 0 || m.look.has || (Now(r, c) && (Now(r, c)->kind != Cell::Empty || Now(r, c)->formula))); };
        auto newRows = [&](int before) {        // rows the file doesn't have yet
            while (it != end && rowOf(it->first) < before) {
                const int r = rowOf(it->first);
                std::string cells;
                for (; it != end && rowOf(it->first) == r; ++it) if (useful(it->second, r, colOf(it->first))) cells += Make(r, colOf(it->first), it->second, {});
                if (!cells.empty()) o += "<" + ns + "row r=\"" + std::to_string(r + 1) + "\">" + cells + "</" + ns + "row>";
            }
        };
        int row = -1;
        while (t.Read()) {
            if (t.name == "dimension" && !t.closing && !edits.cells.empty()) {
                const Sheet& s = book.sheet;
                int r1 = 0, c1 = 0, r0 = kSheetRows, c0 = kSheetCols;
                for (int r = 0; r < s.rows; ++r) for (auto c = s.RowBegin(r); c != s.RowEnd(r); ++c) { r0 = std::min(r0, r); r1 = std::max(r1, r); c0 = std::min<int>(c0, c->col); c1 = std::max<int>(c1, c->col); }
                Range was{};
                if (r0 <= r1 && ReadRange(t.Attr("ref"), was)) {
                    const Range n{std::min(r0, was.r0), std::min(c0, was.c0), std::max(r1, was.r1), std::max(c1, was.c1)};
                    o.append(xml, at, t.begin - at);
                    o += SetAttr(std::string(t.tag), "ref", RangeText(n));
                    at = t.next;
                }
                continue;
            }
            if (t.name != "sheetData" || t.closing) continue;
            if (t.empty) {
                o.append(xml, at, t.begin - at);
                o += "<" + ns + "sheetData>";
                newRows(INT_MAX);
                o += "</" + ns + "sheetData>";
                at = t.next;
                break;
            }
            while (t.Read()) {
                if (t.closing) {                // </sheetData>
                    o.append(xml, at, t.begin - at);
                    at = t.begin;
                    newRows(INT_MAX);
                    break;
                }
                if (t.name != "row") { t.Skip(); continue; }
                row = t.Num("r", row + 2) - 1;
                const size_t begin = t.begin;
                std::string open(t.tag);
                const bool empty = t.empty;
                if (it == end || rowOf(it->first) > row) { t.Skip(); if (it == end) { row = INT_MAX - 2; } continue; }
                o.append(xml, at, begin - at);
                newRows(row);
                if (it == end || rowOf(it->first) != row) { at = begin; t.Skip(); continue; }
                std::string body;
                bool wider = false, content = false;
                int col = -1;
                size_t from = t.next;
                if (!empty) {
                    while (t.Read() && !t.closing) {
                        const size_t cb = t.begin;
                        if (t.name != "c") { t.Skip(); continue; }
                        int r = row, c = col + 1;
                        if (const auto ref = t.Attr("r"); !ref.empty()) ParseRef(ref, r, c);
                        col = c;
                        t.Skip();
                        body.append(xml, from, cb - from);
                        for (; it != end && rowOf(it->first) == row && colOf(it->first) < c; ++it) if (useful(it->second, row, colOf(it->first))) { body += Make(row, colOf(it->first), it->second, {}); wider = true; content |= it->second.value == Mark::Content; }
                        if (it != end && rowOf(it->first) == row && colOf(it->first) == c) { body += Make(row, c, it->second, std::string_view(xml).substr(cb, t.next - cb)); content |= it->second.value == Mark::Content; ++it; }
                        else body.append(xml, cb, t.next - cb);
                        from = t.next;
                    }
                    body.append(xml, from, t.begin - from);
                }
                for (; it != end && rowOf(it->first) == row; ++it) if (useful(it->second, row, colOf(it->first))) { body += Make(row, colOf(it->first), it->second, {}); wider = true; content |= it->second.value == Mark::Content; }
                if (wider) open = DropAttr(open, "spans");
                // A height nobody chose is measured again, so longer words get their second line.
                if (content) { const std::string h = open; Tags q(h); q.Read(); if (q.Attr("customHeight") != "1" && q.Attr("customHeight") != "true" && q.Attr("hidden").empty()) open = DropAttr(open, "ht"); }
                if (open.ends_with("/>")) open = open.substr(0, open.size() - 2) + ">";
                o += open + body + "</" + ns + "row>";
                at = t.next;
            }
            break;
        }
        o.append(xml, at);
        if (!edits.widths.empty()) o = Widths(o);
        if (edits.merges) o = Merges(o);
        return o;
    }

    std::string Widths(const std::string& xml) const {
        struct Col { int a, z; std::string tag; };
        std::vector<Col> cols;
        Tags t(xml);
        size_t begin = 0, end = 0;
        while (t.Read()) {
            if (t.closing) continue;
            if (t.name == "cols") begin = t.begin;
            else if (t.name == "col") cols.push_back({t.Num("min", 1) - 1, t.Num("max", 1) - 1, std::string(t.tag)});
            else if (t.name == "sheetData") { if (!begin) begin = end = t.begin; break; }
        }
        if (!end) end = xml.find('>', xml.find("</" + ns + "cols", begin)) + 1;
        const float digit = fil::sheet::Digit(book);
        for (auto& [c, w] : edits.widths) {
            std::string tag = "<" + ns + "col/>";
            for (size_t i = 0; i < cols.size(); ++i) {
                if (c < cols[i].a || c > cols[i].z) continue;
                const Col old = cols[i];
                tag = old.tag;
                std::vector<Col> parts;
                if (old.a < c) parts.push_back({old.a, c - 1, old.tag});
                if (old.z > c) parts.push_back({c + 1, old.z, old.tag});
                cols.erase(cols.begin() + ptrdiff_t(i));
                cols.insert(cols.begin() + ptrdiff_t(i), parts.begin(), parts.end());
                break;
            }
            tag = DropAttr(DropAttr(tag, "hidden"), "bestFit");
            cols.push_back({c, c, SetAttr(SetAttr(tag, "width", Number(std::round(double(w) / digit * 256) / 256)), "customWidth", "1")});
        }
        std::sort(cols.begin(), cols.end(), [](auto& x, auto& y) { return x.a < y.a; });
        std::string s = "<" + ns + "cols>";
        for (auto& c : cols) {
            std::string tag = SetAttr(SetAttr(c.tag, "min", std::to_string(c.a + 1)), "max", std::to_string(c.z + 1));
            if (!tag.ends_with("/>")) tag = tag.substr(0, tag.size() - 1) + "/>";
            s += tag;
        }
        return xml.substr(0, begin) + s + "</" + ns + "cols>" + xml.substr(end);
    }
    std::string Merges(const std::string& xml) const {
        std::string list;
        if (!book.sheet.merges.empty()) {
            list = "<" + ns + "mergeCells count=\"" + std::to_string(book.sheet.merges.size()) + "\">";
            for (auto& m : book.sheet.merges) list += "<" + ns + "mergeCell ref=\"" + RangeText(m) + "\"/>";
            list += "</" + ns + "mergeCells>";
        }
        Tags t(xml);
        bool after = false;
        while (t.Read()) {
            if (t.name == "sheetData" && !t.closing) { t.Skip(); after = true; continue; }
            if (!after) continue;
            if (t.name == "mergeCells") { const size_t b = t.begin; t.Skip(); return xml.substr(0, b) + list + xml.substr(t.next); }
            const bool before = t.name == "sheetCalcPr" || t.name == "sheetProtection" || t.name == "protectedRanges" || t.name == "scenarios" || t.name == "autoFilter" || t.name == "sortState" || t.name == "dataConsolidate" || t.name == "customSheetViews";
            if (before) { t.Skip(); continue; }
            return xml.substr(0, t.begin) + list + xml.substr(t.begin);
        }
        return xml;
    }
};

// ------------------------------------------------------------------ the smaller parts
std::string Recalculate(const std::string& xml) {   // Excel works everything out again when it opens the file
    const std::string ns = Prefix(xml, "workbook");
    Tags t(xml);
    size_t after = 0, deep = 0;
    while (t.Read()) {
        if (t.closing) { --deep; continue; }
        if (deep == 1) {
            if (t.name == "calcPr") return xml.substr(0, t.begin) + SetAttr(std::string(t.tag), "fullCalcOnLoad", "1") + xml.substr(t.next);
            const bool before = t.name == "sheets" || t.name == "functionGroups" || t.name == "externalReferences" || t.name == "definedNames";
            t.Skip();
            if (before) after = t.next;
            continue;
        }
        if (!t.empty) ++deep;
    }
    return after ? xml.substr(0, after) + "<" + ns + "calcPr fullCalcOnLoad=\"1\"/>" + xml.substr(after) : xml;
}

std::string TableNames(const std::string& xml, const std::vector<std::wstring>& names) {
    std::string o;
    Tags t(xml);
    size_t at = 0, i = 0;
    while (t.Read()) {
        if (t.closing || t.name != "tableColumn") continue;
        if (i < names.size()) {
            std::string v = Words(names[i]);
            for (size_t p = 0; (p = v.find('\n', p)) != v.npos; p += 7) v.replace(p, 1, "_x000a_");
            if (XmlDecode(std::string(t.Attr("name"))) != XmlDecode(v)) { o.append(xml, at, t.begin - at); o += SetAttr(std::string(t.tag), "name", v); at = t.next; }
        }
        ++i;
    }
    return o.append(xml, at);
}

std::string DropElement(const std::string& xml, std::string_view element, const std::function<bool(Tags&)>& which) {
    Tags t(xml);
    while (t.Read()) if (!t.closing && t.name == element && which(t)) { const size_t b = t.begin; t.Skip(); return xml.substr(0, b) + xml.substr(t.next); }
    return xml;
}

// The words of a cell that no longer exist shouldn't stay behind in the file for others to find.
bool ForgetStrings(Source& s, const Books& books, const Strings& strings, std::set<size_t> freed, size_t lost) {
    std::string xml;
    std::set<std::wstring> sheets;
    for (auto& p : books[0]->parts) sheets.insert(ToLower(p));
    for (auto& e : s.zip.Entries()) if (ToLower(e.name).starts_with(L"xl/worksheets/") && ToLower(e.name).ends_with(L".xml")) sheets.insert(ToLower(e.name));
    for (auto& p : sheets) {
        if (freed.empty()) break;
        if (!s.Read(p, xml)) return false;
        Tags t(xml);
        bool text = false;
        while (t.Read()) {
            if (t.closing) continue;
            if (t.name == "c") text = t.Attr("t") == "s";
            else if (text && t.name == "v" && !t.empty) freed.erase(size_t(atoi(xml.c_str() + t.next)));
        }
    }
    const std::string ns = Prefix(strings.xml, "sst");
    std::string o;
    size_t at = 0;
    for (size_t i : freed) {
        if (i >= strings.items.size()) continue;
        o.append(strings.xml, at, strings.items[i].first - at);
        o += "<" + ns + "si><" + ns + "t/></" + ns + "si>";
        at = strings.items[i].second;
    }
    o.append(strings.xml, at);
    Tags t(o);
    while (t.Read()) if (t.name == "sst") { if (const int n = t.Num("count", -1); n >= int(lost)) { const size_t b = t.begin, len = t.tag.size(); const std::string tag = SetAttr(std::string(t.tag), "count", std::to_string(n - int(lost))); o.replace(b, len, tag); } break; }
    s.Put(strings.part, std::move(o));
    return true;
}

// XML turns every end of line into the same one.
bool SameText(const std::wstring& a, const std::wstring& b) {
    if (a == b) return true;
    auto plain = [](std::wstring s) { std::erase(s, L'\r'); return s; };
    return plain(a) == plain(b);
}

bool Verify(const std::wstring& path, const Package& p, const Books& books, const Edits& e, const Modified& changed,
            const std::vector<std::pair<std::wstring, std::string>>& added, const std::set<std::wstring>& gone, Job& job, std::wstring& err) {
    zipw::ZipReader saved;
    if (!saved.Open(path, err)) return false;
    err = L"The saved workbook has an unexpected part list. Keep the original.";
    std::vector<const zipw::ZEntry*> old;
    for (auto& x : p.zip->Entries()) if (!gone.count(x.name)) old.push_back(&x);
    const auto& now = saved.Entries();
    if (now.size() != old.size() + added.size()) return false;
    PartNames names;
    for (size_t i = 0; i < now.size(); ++i) {
        if (!names.insert(now[i].name).second) return false;
        if (i >= old.size()) { if (now[i].name != added[i - old.size()].first) return false; continue; }
        const auto& a = now[i];
        const auto& b = *old[i];
        if (a.name != b.name || (!changed.contains(a.name) && (a.crc != b.crc || a.method != b.method || a.csize != b.csize || a.usize != b.usize))) return false;
    }
    for (size_t i = 0; i < now.size(); ++i) {
        if (job.Cancelled()) return false;
        const auto& n = now[i].name;
        const auto it = changed.find(n);
        const std::string* want = i >= old.size() ? &added[i - old.size()].second : it != changed.end() ? &it->second : nullptr;
        if (!want) continue;
        const bool index = n.ends_with(L".rels") || n == L"[Content_Types].xml";
        err = L"Could not verify " + n + L". Check the workbook in Excel.";
        std::string data;
        if (!saved.ExtractToMemory(now[i], data, err, kPart) || data != *want) return false;
        if (!index || CheckIndex(n, data, names, p.workbook, job)) continue;
        // Some files name parts they don't have. That is no worse than before.
        std::string was;
        std::wstring why;
        PartNames had;
        for (auto& x : p.zip->Entries()) had.insert(x.name);
        for (auto& x : p.zip->Entries()) if (x.name == n && p.zip->ExtractToMemory(x, was, why, kPart)) break;
        if (was.empty() || CheckIndex(n, was, had, p.workbook, job)) { err = L"Could not verify " + n + L". Check the workbook in Excel."; return false; }
    }
    saved.Close();
    // Read back as anyone else would: does the file say what the screen says?
    for (size_t i = 0; i < books.size(); ++i) {
        if (i >= e.sheets.size() || (e.sheets[i].Empty() && std::none_of(e.ops.begin(), e.ops.end(), [&](const Op& o) { return o.sheet == int(i); }))) continue;
        Book b;
        b.edit = true;
        err = L"Could not verify the sheet " + books[0]->names[i] + L". Your file was not changed.";
        std::wstring why;
        if (!fil::sheet::ReadXlsx(path, i, b, why, [&] { return job.Cancelled(); })) return false;
        const Sheet &x = books[i]->sheet, &y = b.sheet;
        for (int r = 0; r < std::max(x.rows, y.rows); ++r) {
            auto a = x.RowBegin(r), az = x.RowEnd(r), c = y.RowBegin(r), cz = y.RowEnd(r);
            for (;;) {
                auto blank = [](const Cell& v) { return v.kind == Cell::Empty && !v.formula; };
                while (a != az && blank(*a)) ++a;
                while (c != cz && blank(*c)) ++c;
                if (a == az || c == cz) { if (a != az || c != cz) { err = L"Could not verify " + books[0]->names[i] + L"!" + ColName(a != az ? a->col : c->col) + std::to_wstring(r + 1) + L". Your file was not changed."; return false; } break; }
                if (a->col != c->col || a->kind != c->kind || (a->num != c->num && !(std::isnan(a->num) && std::isnan(c->num))) || !SameText(books[i]->Text(a->text), b.Text(c->text)) || !SameText(books[i]->Text(a->formula), b.Text(c->formula))) {
                    err = L"Could not verify " + books[0]->names[i] + L"!" + ColName(std::min(a->col, c->col)) + std::to_wstring(r + 1) + L". Your file was not changed.";
                    return false;
                }
                ++a; ++c;
            }
        }
    }
    err.clear();
    return true;
}

} // namespace

// ------------------------------------------------------------------ public
void Look::Add(const Look& o) {
    has |= o.has;
    on = (on & ~o.has) | (o.on & o.has);
    if (o.has & Color) color = o.color;
    if (o.has & Fill) fill = o.fill;
    if (o.has & Align) align = o.align;
    if (o.has & VAlign) valign = o.valign;
    if (o.has & Size) size = o.size;
    if (o.has & Format) format = o.format;
}
void Look::To(Style& s) const {
    if (has & Bold) s.bold = (on & Bold) != 0;
    if (has & Italic) s.italic = (on & Italic) != 0;
    if (has & Underline) s.underline = (on & Underline) != 0;
    if (has & Strike) s.strike = (on & Strike) != 0;
    if (has & Wrap) s.wrap = (on & Wrap) != 0;
    if (has & Color) s.color = color;
    if (has & Fill) s.fill = fill;
    if (has & Align) s.align = align;
    if (has & VAlign) s.valign = valign;
    if (has & Size) s.size = size;
    if (has & Format) s.format = format;
    if (has & Border) for (int i = 0; i < 4; ++i) { s.edgeW[i] = on & Border ? 1 : 0; s.edge[i] = on & Border ? 0 : kNone; }
}

int Move(int at, const Op& op) {
    if (at < op.at) return at;
    if (op.insert) return at + op.count;
    return at < op.at + op.count ? -1 : at - op.count;
}
bool Move(Range& r, const Op& op) {
    int &a = op.rows ? r.r0 : r.c0, &z = op.rows ? r.r1 : r.c1;
    const int last = (op.rows ? kSheetRows : kSheetCols) - 1;
    if (a == 0 && z == last) return true;       // whole columns stay whole
    if (op.insert) {
        if (a >= op.at) a += op.count;
        if (z >= op.at) z = std::min(z + op.count, last);
        return a <= last;
    }
    const int end = op.at + op.count;
    if (a >= op.at && z < end) return false;
    if (a >= end) a -= op.count; else if (a >= op.at) a = op.at;
    if (z >= end) z -= op.count; else if (z >= op.at) z = op.at - 1;
    return true;
}

std::wstring MoveRefs(const std::wstring& f, bool own, const std::wstring& moved, const Op& op) {
    std::wstring o;
    size_t i = 0;
    const size_t n = f.size();
    auto word = [&](wchar_t c) { return IsCharAlphaNumericW(c) || c == L'_' || c == L'.' || c == L'$' || c == L'\\' || c == L'?'; };
    // One corner: "$B$12", "B", "12"
    struct Corner { int r = -1, c = -1; bool fr = false, fc = false; };
    auto corner = [&](size_t& p, Corner& k) {
        size_t q = p;
        bool dollar = q < n && f[q] == L'$';
        if (dollar) ++q;
        size_t a = q;
        int c = 0;
        while (q < n && q - a < 4 && ((f[q] >= L'A' && f[q] <= L'Z') || (f[q] >= L'a' && f[q] <= L'z'))) c = c * 26 + (f[q++] & 31);
        if (q > a) {
            if (q - a > 3 || c > kSheetCols) return false;
            k.c = c - 1; k.fc = dollar;
            dollar = q < n && f[q] == L'$' && q + 1 < n && iswdigit(f[q + 1]);
            if (dollar) ++q;
        }
        a = q;
        int64_t r = 0;
        while (q < n && q - a < 8 && f[q] >= L'0' && f[q] <= L'9') r = r * 10 + (f[q++] - L'0');
        if (q > a) { if (r < 1 || r > kSheetRows) return false; k.r = int(r) - 1; k.fr = dollar; }
        if (k.r < 0 && k.c < 0) return false;
        if (q < n && (word(f[q]) || f[q] == L'(' || f[q] == L'!' || f[q] == L'[')) return false;
        p = q;
        return true;
    };
    bool here = own;                            // whether the next reference is on the moved sheet
    auto text = [&](const Corner& k) { return (k.c >= 0 ? (k.fc ? L"$" : L"") + ColName(k.c) : L"") + (k.r >= 0 ? (k.fr ? L"$" : L"") + std::to_wstring(k.r + 1) : L""); };
    while (i < n) {
        const wchar_t c = f[i];
        if (c == L'"') { size_t e = i + 1; while (e < n && f[e] != L'"') ++e; e = std::min(n, e + 1); o.append(f, i, e - i); i = e; continue; }
        if (c == L'[') { int deep = 0; size_t e = i; for (; e < n; ++e) { if (f[e] == L'\'') { ++e; continue; } deep += f[e] == L'[' ? 1 : f[e] == L']' ? -1 : 0; if (!deep) break; } e = std::min(n, e + 1); o.append(f, i, e - i); const bool out = e < n && word(f[e]); i = e; if (out) { while (i < n && f[i] != L'!') o += f[i++]; if (i < n) { o += f[i++]; here = false; Corner k; size_t p = i; if (corner(p, k)) { if (p < n && f[p] == L':') { Corner l; size_t q = p + 1; if (corner(q, l)) p = q; } o.append(f, i, p - i); i = p; } } here = own; } continue; }
        if (c == L'\'') {
            size_t e = i + 1;
            std::wstring name;
            for (; e < n; ++e) { if (f[e] == L'\'') { if (e + 1 < n && f[e + 1] == L'\'') ++e; else break; } name += f[e]; }
            e = std::min(n, e + 1);
            o.append(f, i, e - i);
            i = e;
            if (i < n && f[i] == L'!') { o += L'!'; ++i; here = !_wcsicmp(name.c_str(), moved.c_str()); }
            else continue;
        } else if (word(c)) {
            Corner k;
            size_t p = i;
            const bool start = i == 0 || !word(f[i - 1]);
            if (!(start && corner(p, k))) {
                size_t e = i;
                while (e < n && word(f[e])) ++e;
                const std::wstring name = f.substr(i, e - i);
                o += name;
                i = e;
                if (i < n && f[i] == L'!') { o += L'!'; ++i; here = !_wcsicmp(name.c_str(), moved.c_str()); } else continue;
            } else {
                here = own;
            }
        } else { o += c; ++i; continue; }
        // here a reference may start
        Corner a, b;
        size_t p = i;
        if (!corner(p, a)) { here = own; continue; }
        bool span = false;
        if (p < n && f[p] == L':') { size_t q = p + 1; if (corner(q, b) && (a.r < 0) == (b.r < 0) && (a.c < 0) == (b.c < 0)) { span = true; p = q; } }
        const bool cell = a.r >= 0 && a.c >= 0;
        if (!cell && !span) { o.append(f, i, p - i); i = p; here = own; continue; }   // a name or a number
        if (!here || (op.rows ? a.r < 0 : a.c < 0)) { o.append(f, i, p - i); i = p; here = own; continue; }
        if (!span) b = a;
        const bool turned = op.rows ? a.r > b.r : a.c > b.c;
        if (turned) std::swap(op.rows ? a.r : a.c, op.rows ? b.r : b.c);
        Range r{op.rows ? a.r : 0, op.rows ? 0 : a.c, op.rows ? b.r : 0, op.rows ? 0 : b.c};
        if (!Move(r, op)) o += L"#REF!";
        else {
            if (op.rows) { a.r = r.r0; b.r = r.r1; } else { a.c = r.c0; b.c = r.c1; }
            if (turned) std::swap(op.rows ? a.r : a.c, op.rows ? b.r : b.c);
            o += text(a);
            if (span) o += L":" + text(b);
        }
        i = p;
        here = own;
    }
    return o;
}

std::wstring MoveRule(const std::wstring& f, bool own, const std::wstring& moved, const Op& op, const Range* anchor) {
    if (own && anchor && !op.insert) {
        const int at = op.rows ? anchor->r0 : anchor->c0;
        if (at >= op.at && at < op.at + op.count) return MoveRefs(FromUtf8(fil::sheet::ShiftFormula(ToUtf8(f), op.rows ? op.at + op.count - at : 0, op.rows ? 0 : op.at + op.count - at)), own, moved, op);
    }
    return MoveRefs(f, own, moved, op);
}

bool Open(const std::wstring& path, Package& out, Job& job, std::wstring& err) {
    out.zip = std::make_shared<zipw::ZipReader>();
    auto& zr = *out.zip;
    if (!zr.Open(path, err)) { err = L"not an Excel workbook (" + err + L")"; return false; }
    PackagePolicy policy;
    const auto ext = ExtOf(path);
    policy.macros = ext == L"xlsm" || ext == L"xltm";
    const auto attributes = GetFileAttributesW(path.c_str());
    policy.readOnlyFile = attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_READONLY);
    std::set<std::wstring> names;
    Modified none;
    Source s{zr, none, err};
    for (auto& [type, target] : Links(s, L"")) { if (type == "officeDocument") out.workbook = target; if (type == "core-properties") out.metaName = target; }
    if (out.workbook.empty()) out.workbook = L"xl/workbook.xml";
    if (const auto* e = s.Find(out.workbook)) out.workbook = e->name; else { err = L"the workbook part is missing"; return false; }
    if (const auto* e = s.Find(out.metaName)) out.metaName = e->name; else out.metaName.clear();
    for (auto& e : zr.Entries()) {
        if (job.Cancelled()) { err = L"cancelled"; return false; }
        const auto name = ToLower(e.name);
        if (!names.insert(name).second) { err = L"ambiguous duplicate package part: " + e.name; return false; }
        if (name.starts_with(L"_xmlsignatures/") || name.starts_with(L"package/services/digital-signature/")) policy.signatures = true;
        if (name.ends_with(L"/vbaproject.bin")) policy.macros = true;
        if ((e.flags & 1) || (e.csize > e.usize && e.csize - e.usize > (8ull << 20))) { err = L"Use Excel for this encrypted or unsupported workbook."; return false; }
        if (name != L"[content_types].xml" && e.name != out.workbook && e.name != out.metaName) continue;
        std::string xml;
        if (!zr.ExtractToMemory(e, xml, err, 16ull << 20)) return false;
        if (xml.find('\0') != xml.npos || (!xml.empty() && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, xml.data(), int(xml.size()), nullptr, 0)) || !policy.Inspect(xml, job)) {
            err = L"Quick Edit requires well-formed UTF-8 XML in " + e.name; return false;
        }
        if (name == L"[content_types].xml") {
            if (xml.find("digital-signature") != xml.npos) policy.signatures = true;
            if (xml.find("vbaProject") != xml.npos || xml.find("macroEnabled") != xml.npos) policy.macros = true;
        }
        if (e.name == out.metaName) out.meta = std::move(xml);
    }
    out.readOnly = policy.protectedContent;
    out.copyOnly = policy.CopyOnly();
    out.message = policy.Message();
    return true;
}

// A worksheet can hold things whose place Pluto doesn't know how to move.
void CheckSheets(Package& p, const Books& books, Job& job) {
    Modified none;
    std::wstring err;
    Source s{*p.zip, none, err};
    p.fixed.assign(books.size(), L"");
    bool all = !books.empty(), any = false, damaged = false;
    p.looks = false;
    for (auto& [type, target] : Links(s, p.workbook)) if (type == "styles") { std::string xml; const auto* x = s.Find(target); p.looks = x && s.Read(x->name, xml) && StyleBook(xml).Ready(); }
    for (size_t i = 0; i < books.size() && !job.Cancelled(); ++i) {
        const Sheet& sh = books[i]->sheet;
        if (!books[0]->hidden[i]) { any = true; all &= sh.locked; }
        std::string xml;
        auto& why = p.fixed[i];
        if (!s.Read(books[0]->parts[i], xml)) { damaged = true; why = L"this sheet is damaged"; continue; }
        const size_t data = xml.find("sheetData>");
        auto has = [&](const char* w) { const size_t at = xml.find(w); return at != xml.npos && (at < data || xml.find(w, xml.rfind("sheetData")) != xml.npos); };
        if (!sh.pivots.empty()) why = L"there is a pivot table on this sheet";
        else if (has("<controls") || has("<oleObjects")) why = L"there are buttons or embedded objects on this sheet";
        else if (has("<customSheetViews")) why = L"this sheet has custom views";
        else if (!sh.arrays.empty()) why = L"there are array formulas on this sheet";
    }
    if (damaged && !p.readOnly) { p.damaged = p.readOnly = p.copyOnly = true; p.message = L"Part of this workbook is damaged. It can only be read here. " + p.message; }
    if (any && all && !p.readOnly) {
        p.readOnly = p.copyOnly = true;
        PackagePolicy policy;
        policy.protectedContent = true;
        p.message = policy.Message() + p.message;
    }
}

void ReadProps(const Package& p, std::wstring (&props)[6]) { for (int i = 0; i < kNumProps; ++i) props[i] = GetElem(p.meta, kProps[i].ooxml); }

bool Save(const Package& p, const Books& books, const Edits& e, const std::wstring& tmp, Job& job, std::wstring& err) {
    Modified changed;
    std::vector<std::pair<std::wstring, std::string>> added;
    std::set<std::wstring> gone;
    if (!ChangeProps(false, *p.zip, p.metaName, p.meta, e.props, e.was, e.clearPersonal, changed, added, err)) return false;
    Source s{*p.zip, changed, err};
    const auto links = Links(s, p.workbook);
    auto part = [&](const char* type) { for (auto& [t, n] : links) if (t == type) if (const auto* x = s.Find(n)) return x->name; return std::wstring(); };
    std::string xml;
    if (!e.ops.empty()) {
        for (auto& name : books[0]->parts) { if (!s.Read(name, xml)) return false; if (xml.find("shared") != xml.npos) if (std::string n = PlainFormulas(xml, nullptr); n != xml) s.Put(name, std::move(n)); }
        for (auto& op : e.ops) { if (job.Cancelled()) return false; if (!ApplyOp(s, books, p.workbook, op)) return false; }
    }
    job.Progress(0.2f);

    std::unique_ptr<StyleBook> styles;
    bool looks = false;
    for (auto& sh : e.sheets) for (auto& [k, m] : sh.cells) looks |= m.look.has != 0;
    const std::wstring stylePart = part("styles");
    if (looks) {
        if (stylePart.empty() || !s.Read(stylePart, xml)) { err = L"this workbook has no styles to add to. Change its look in Excel"; return false; }
        styles = std::make_unique<StyleBook>(xml);
        if (!styles->Ready()) { err = L"the styles of this workbook can't be extended. Change its look in Excel"; return false; }
    }
    Strings strings;
    if (const auto n = part("sharedStrings"); !n.empty()) strings.Read(s, n);
    std::set<size_t> freed;
    size_t lost = 0;
    for (size_t i = 0; i < e.sheets.size(); ++i) {
        if (job.Cancelled()) return false;
        if (e.sheets[i].Empty()) continue;
        const std::wstring& name = books[0]->parts[i];
        if (!s.Read(name, xml)) return false;
        // Formulas written as copies of an edited one get their own words first.
        std::set<int> shared;
        {
            Tags t(xml);
            int row = -1, col = -1;
            bool hit = false;
            while (t.Read()) {
                if (t.closing) continue;
                if (t.name == "row") { row = t.Num("r", row + 2) - 1; col = -1; }
                else if (t.name == "c") { int r = row, c = col + 1; if (const auto ref = t.Attr("r"); !ref.empty()) ParseRef(ref, r, c); col = c; const auto it = e.sheets[i].cells.find(Key(r, c)); hit = it != e.sheets[i].cells.end() && it->second.value == Mark::Content; }
                else if (hit && t.name == "f" && t.Attr("t") == "shared" && !t.empty) shared.insert(t.Num("si", -1));
            }
        }
        if (!shared.empty()) xml = PlainFormulas(xml, &shared);
        Writer w{*books[i], e.sheets[i], styles.get(), &strings};
        std::string n = w.Run(xml);
        freed.insert(w.freed.begin(), w.freed.end());
        lost += w.lost;
        if (n.size() > kPart) { err = L"this sheet is too large to save from Pluto"; return false; }
        s.Put(name, std::move(n));
        for (auto& t : books[i]->sheet.tables) {
            if (!t.head) continue;
            bool head = false;
            for (int c = t.area.c0; c <= t.area.c1; ++c) if (const auto it = e.sheets[i].cells.find(Key(t.area.r0, c)); it != e.sheets[i].cells.end()) head |= it->second.value == Mark::Content;
            if (head && s.Read(t.part, xml)) if (std::string to = TableNames(xml, t.columns); to != xml) s.Put(t.part, std::move(to));
        }
        job.Progress(0.2f + 0.4f * float(i + 1) / float(e.sheets.size()));
    }
    if (styles) s.Put(stylePart, styles->Finish());
    if (lost && !strings.xml.empty() && !ForgetStrings(s, books, strings, freed, lost)) return false;
    if (e.stale && s.Read(p.workbook, xml)) s.Put(p.workbook, Recalculate(xml));
    if (const auto chain = part("calcChain"); !chain.empty() && (e.formulas || !e.ops.empty())) {   // Excel's own list of the formulas: it makes a new one
        const size_t cut = p.workbook.rfind(L'/');
        const std::wstring dir = p.workbook.substr(0, cut + 1), rels = dir + L"_rels/" + p.workbook.substr(cut + 1) + L".rels";
        if (!s.Read(L"[Content_Types].xml", xml)) return false;
        s.Put(L"[Content_Types].xml", DropElement(xml, "Override", [&](Tags& t) { return XmlDecode(std::string(t.Attr("PartName"))) == L"/" + chain; }));
        if (!s.Read(rels, xml)) return false;
        s.Put(rels, DropElement(xml, "Relationship", [](Tags& t) { return t.Attr("Type").ends_with("/calcChain"); }));
        gone.insert(chain);
    }
    // Parts that came out as they were needn't be written anew.
    for (auto it = changed.begin(); it != changed.end();) { const auto* x = s.Find(it->first); if (x && it->second.size() == x->usize && zipw::Crc32(0, it->second.data(), it->second.size()) == x->crc) it = changed.erase(it); else ++it; }
    for (const auto& [name, data] : changed) if (!ValidXml(data) && !name.ends_with(L".vml")) { err = L"could not validate " + name; return false; }
    for (const auto& [name, data] : added) if (!ValidXml(data)) { err = L"could not validate " + name; return false; }

    zipw::ZipWriter w;
    if (!w.Create(tmp, err)) return false;
    const auto& es = p.zip->Entries();
    for (size_t i = 0; i < es.size(); ++i) {
        job.Progress(0.6f + 0.25f * float(i) / float(es.size()));
        if (job.Cancelled()) { err = L"cancelled"; return false; }
        if (gone.count(es[i].name)) continue;
        const auto it = changed.find(es[i].name);
        if (!(it == changed.end() ? w.AddRaw(*p.zip, es[i], err) : w.AddData(es[i].name, it->second, true, nullptr, err))) return false;
    }
    for (auto& [name, data] : added) if (!w.AddData(name, data, true, nullptr, err)) return false;
    return w.Finish(err) && Verify(tmp, p, books, e, changed, added, gone, job, err);
}

} // namespace sheetfile
} // namespace glimpse::edit
