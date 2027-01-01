// Pluto "files" module - Excel's binary workbooks (xlsb): the same package as xlsx, its parts made of numbered records ([MS-XLSB]).
#include "fil_xl.h"
#include <map>

namespace glimpse::fil::sheet {
namespace {

using namespace opc;
constexpr size_t kMaxPart = 192u << 20;

// One record after the other; reading past a record's end gives zeros.
struct Records {
    explicit Records(const std::string& s) : p(reinterpret_cast<const uint8_t*>(s.data())), end(p + s.size()) {}
    const uint8_t *p, *end;
    const uint8_t* d = nullptr;
    size_t n = 0, at = 0;
    uint32_t id = 0;
    bool Next() {
        if (p >= end) return false;
        id = *p++;
        if (id & 0x80) { if (p >= end) return false; id = (id & 0x7F) | uint32_t(*p++ & 0x7F) << 7; }
        n = 0;
        for (int s = 0; s < 28; s += 7) { if (p >= end) return false; const uint8_t b = *p++; n |= size_t(b & 0x7F) << s; if (!(b & 0x80)) break; }
        if (n > size_t(end - p)) return false;
        d = p; p += n; at = 0;
        return true;
    }
    template <class T> T Get() { T v{}; if (at + sizeof v <= n) memcpy(&v, d + at, sizeof v); at += sizeof v; return v; }
    template <class T> T At(size_t o) const { T v{}; if (o + sizeof v <= n) memcpy(&v, d + o, sizeof v); return v; }
    std::wstring Str() {
        const uint32_t c = Get<uint32_t>();
        if (c == 0xFFFFFFFF || at > n || c > (n - at) / 2) return {};
        std::wstring s(reinterpret_cast<const wchar_t*>(d + at), std::min<size_t>(c, kCellText));
        at += size_t(c) * 2;
        std::erase(s, L'\r');
        return s;
    }
    uint32_t Color(const Theme& th) {
        const uint8_t kind = Get<uint8_t>() >> 1, i = Get<uint8_t>();
        const double tint = Get<int16_t>() / 32767.0;
        const uint8_t r = Get<uint8_t>(), g = Get<uint8_t>(), b = Get<uint8_t>();
        Get<uint8_t>();
        const auto& list = kind == 3 ? th.colors : th.indexed;
        if (kind == 2) return Tint(uint32_t(r) << 16 | uint32_t(g) << 8 | b, tint);
        return (kind == 1 || kind == 3) && i < list.size() ? Tint(list[i], tint) : kNone;
    }
};

void ReadStyles(const std::string& bin, const Theme& th, Book& b) {
    struct Edge { uint32_t c[4] = {kNone, kNone, kNone, kNone}; uint8_t w[4] = {}; };
    std::map<int, std::wstring> formats;
    std::vector<Style> fonts, cells;
    std::vector<uint32_t> fills;
    std::vector<Edge> borders;
    bool xfs = false, dxf = false;
    for (Records r(bin); r.Next();) {
        if (r.id == 505) dxf = true;
        else if (r.id == 506) dxf = false;
        else if (r.id == 617) xfs = true;
        else if (r.id == 618) xfs = false;
        else if (dxf) continue;
        else if (r.id == 44) { const int i = r.Get<uint16_t>(); formats[i] = r.Str(); }
        else if (r.id == 43) {
            Style s;
            s.size = std::clamp(r.Get<uint16_t>() / 20.f, 1.f, 400.f);
            const uint16_t f = r.Get<uint16_t>();
            s.italic = f & 2; s.strike = f & 8;
            s.bold = r.Get<uint16_t>() >= 600;
            r.at += 2;
            s.underline = r.Get<uint8_t>() != 0;
            r.at += 3;
            s.color = r.Color(th);
            r.at += 1;
            s.font = r.Str().substr(0, 60);
            fonts.push_back(std::move(s));
        } else if (r.id == 45) {
            const int kind = int(r.Get<uint32_t>());
            const uint32_t fg = r.Color(th), bg = r.Color(th);
            fills.push_back(kind == 0x28 ? fg : Fill(kind, fg, bg));    // 0x28: a gradient
        } else if (r.id == 46) {
            Edge e;
            r.at = 1;
            for (int side : {1, 3, 0, 2}) {      // top, bottom, left, right
                const int kind = r.Get<uint8_t>();
                r.at += 1;
                const uint32_t c = r.Color(th);
                e.w[side] = LineWidth(kind);
                e.c[side] = !kind ? kNone : c == kNone ? 0 : c;
            }
            borders.push_back(e);
        } else if (r.id == 47 && xfs) {
            r.at = 2;
            const int f = r.Get<uint16_t>(), font = r.Get<uint16_t>(), fill = r.Get<uint16_t>(), border = r.Get<uint16_t>();
            r.at += 1;
            const int indent = r.Get<uint8_t>(), a = r.Get<uint16_t>();
            Style s = size_t(font) < fonts.size() ? fonts[size_t(font)] : Style{};
            if (size_t(fill) < fills.size()) s.fill = fills[size_t(fill)];
            if (size_t(border) < borders.size()) for (int i = 0; i < 4; ++i) { s.edge[i] = borders[size_t(border)].c[i]; s.edgeW[i] = borders[size_t(border)].w[i]; }
            const auto it = formats.find(f);
            s.format = it != formats.end() ? it->second : BuiltinFormat(f);
            if (s.format == L"General") s.format.clear();
            s.align = Horizontal(a & 7); s.valign = Vertical(a >> 3 & 7); s.wrap = a & 0x40; s.indent = uint8_t(std::min(indent, 60));
            cells.push_back(std::move(s));
        }
    }
    if (!cells.empty()) b.styles = std::move(cells);
}

} // namespace

bool ReadXlsb(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop) {
    Package p(stop);
    if (!p.z.Open(path, 100000, &err)) return false;
    std::wstring book = L"xl/workbook.bin";
    for (auto& [id, r] : p.Links(L"")) if (r.type == "officeDocument") book = r.target;
    std::string bin;
    if (book.size() < 4 || _wcsicmp(book.c_str() + book.size() - 4, L".bin") || !p.Read(book, bin)) { err = L"not a binary Excel workbook"; return false; }
    const Rels rels = p.Links(book);
    std::vector<std::wstring> parts;
    size_t hidden = 0, ordinal = 0, active = SIZE_MAX;
    for (Records r(bin); r.Next();) {
        if (r.id == 153) b.date1904 = r.Get<uint32_t>() & 1;
        // BrtBookView.itabCur counts every tab, including charts and hidden tabs.
        if (r.id == 158 && r.n >= 29 && active == SIZE_MAX) active = r.At<uint32_t>(24);
        if (r.id != 156) continue;
        const bool selected = ordinal++ == active;
        const uint32_t state = r.Get<uint32_t>();
        r.at += 4;
        const auto id = WideToUtf8(r.Str());
        std::wstring name = r.Str().substr(0, 80);
        const auto it = rels.find(id);
        if (it == rels.end() || it->second.outside) continue;
        if (state) { ++hidden; continue; }
        if (it->second.type != "worksheet" || parts.size() >= 1000) continue;
        b.names.push_back(name.empty() ? Format(L"Sheet %zu", b.names.size() + 1) : name);
        if (b.preferActive && selected) which = parts.size();
        parts.push_back(it->second.target);
    }
    if (parts.empty()) { err = L"no worksheets in it"; return false; }
    b.current = std::min(which, parts.size() - 1);
    b.tabs.assign(parts.size(), kNone);

    Theme th;
    std::vector<uint32_t> shared;
    for (auto& [id, r] : rels) if (r.type == "theme" && p.Read(r.target, bin)) ReadTheme(bin, th);
    std::wstring sharedPart;
    for (auto& [id, r] : rels) {
        if (r.type == "styles" && p.Read(r.target, bin)) ReadStyles(bin, th, b);
        if (r.type == "sharedStrings") sharedPart = r.target;
    }
    if (stop()) return false;
    const float digit = Digit(b);
    const std::wstring part = parts[b.current];
    bool cut = false;
    if (b.opening && !b.edit && p.Prefix(part, bin, 128u << 10)) {
        // A BrtRowHdr starts a row. Only its successor proves it complete.
        Records r(bin);
        const auto* start = r.p;
        size_t end = 0;
        bool rowSeen = false;
        for (;;) {
            const auto* before = r.p;
            if (!r.Next()) break;
            if (r.id == 0) {
                if (rowSeen) end = size_t(before - start);
                rowSeen = true;
            }
        }
        if (end) { bin.resize(end); b.partial = true; }
    }
    if (stop()) return false;
    if (!b.partial && !p.Read(part, bin, kMaxPart, &cut)) { err = L"the worksheet can't be read"; return false; }
    bool prefix = false;
    auto readStrings = [&](bool first) {
        std::string data;
        bool shortTable = false;
        prefix = first && p.Prefix(sharedPart, data, 512u << 10);
        if (!prefix && (!p.Read(sharedPart, data, kMaxPart, &shortTable) || shortTable)) b.cut = L"some text";
        size_t pos = 0;
        for (Records r(data); r.Next();) if (r.id == 19) {
            if (!(pos & 4095) && stop()) return false;
            r.at = 1;
            if (pos++ >= shared.size()) shared.push_back(b.Add(r.Str()));
        }
        return !stop();
    };
    if (!sharedPart.empty() && !readStrings(b.partial)) return false;
    const Rels own = b.partial ? Rels{} : p.Links(part);
    Sheet& s = b.sheet;
    Builder build;
    int row = -1;
    size_t n = 0, formulas = 0;
    std::vector<std::pair<Range, std::wstring>> links;
    auto range = [](Records& r) { const int a = r.Get<int32_t>(), z = r.Get<int32_t>(), c = r.Get<int32_t>(), e = r.Get<int32_t>(); return Range{a, c, z, e}; };
    auto fits = [](const Range& r) { return r.r0 >= 0 && r.c0 >= 0 && r.r1 >= r.r0 && r.c1 >= r.c0 && r.r1 < kSheetRows && r.c1 < kSheetCols; };
    for (Records r(bin); r.Next();) {
        if (r.id == 0) {
            row = r.Get<int32_t>();
            const uint32_t height = r.At<uint16_t>(8), flags = r.At<uint8_t>(11);
            if (row < 0 || row >= kSheetRows) { row = -1; continue; }
            if (flags & 0x10) s.rowHeights[row] = 0;
            else if (flags & 0x20) s.rowHeights[row] = float(std::min(height, 8190u)) / 20 * 96 / 72;
        } else if ((r.id >= 1 && r.id <= 11) || r.id == 62) {
            const uint32_t col = r.Get<uint32_t>();
            Cell c;
            c.style = r.Get<uint32_t>() & 0xFFFFFF;
            if (row < 0 || col >= uint32_t(kSheetCols)) continue;
            c.col = uint16_t(col);
            auto text = [&](std::wstring w) { c.text = b.Add(std::move(w)); c.kind = c.text ? Cell::Text : Cell::Empty; };
            switch (r.id) {
            case 2: c.kind = Cell::Number; c.num = Rk(r.Get<uint32_t>()); break;
            case 5: case 9: c.kind = Cell::Number; c.num = r.Get<double>(); break;
            case 4: case 10: c.kind = Cell::Bool; c.num = r.Get<uint8_t>() != 0; break;
            case 3: case 11: c.kind = Cell::Error; c.text = b.Add(ErrorName(r.Get<uint8_t>())); break;
            case 6: case 8: text(r.Str()); break;
            case 62: r.at += 1; text(r.Str()); break;
            case 7: {
                const uint32_t i = r.Get<uint32_t>();
                if (prefix && i >= shared.size() && !readStrings(false)) return false;
                c.text = i < shared.size() ? shared[i] : 0;
                c.kind = c.text ? Cell::Text : Cell::Empty;
                break;
            }
            default: break;
            }
            formulas += r.id >= 8 && r.id <= 11;
            if (c.kind == Cell::Empty && Plain(b.styles[c.style < b.styles.size() ? c.style : 0])) continue;
            build.Add(row, c);
            if (!(++n & 8191) && stop()) return false;
            if (build.cells.size() >= size_t(kMaxCells)) { b.cut = L"rows after " + std::to_wstring(row + 1); break; }
        } else if (r.id == 60) {
            const int a = std::clamp(r.Get<int32_t>(), 0, kSheetCols - 1), z = std::clamp(r.Get<int32_t>(), a, kSheetCols - 1);
            const float w = float(std::min(r.Get<uint32_t>(), 65280u)) / 256;
            r.at += 4;
            const float px = r.Get<uint16_t>() & 1 ? 0.f : std::round(w * digit);
            for (int c = a; c <= std::min(z, a + 1999); ++c) { if (s.colWidths.size() <= size_t(c)) s.colWidths.resize(size_t(c) + 1, -1.f); s.colWidths[size_t(c)] = px; }
        } else if (r.id == 485) {
            const uint32_t w = r.Get<uint32_t>(), chars = r.Get<uint16_t>(), h = r.Get<uint16_t>();
            s.colW = w != 0xFFFFFFFF && w ? std::round(float(std::min(w, 65280u)) / 256 * digit) : std::ceil((float(std::clamp(chars, 1u, 255u)) * digit + 5) / 8) * 8;
            if (h) s.rowH = std::max(4.f, float(std::min(h, 8190u)) / 20 * 96 / 72);
        } else if (r.id == 137) s.grid = r.Get<uint16_t>() & 4;
        else if (r.id == 151 && (r.At<uint8_t>(28) & 1)) {
            s.freezeCols = int(std::clamp(r.Get<double>(), 0.0, 200.0));
            s.freezeRows = int(std::clamp(r.Get<double>(), 0.0, 500.0));
        } else if (r.id == 147) { r.at = 3; b.tabs[b.current] = r.Color(th); }
        else if (r.id == 176) { const Range m = range(r); if (fits(m) && s.merges.size() < 50000) s.merges.push_back(m); }
        else if (r.id == 494) {
            const Range m = range(r);
            const auto id = WideToUtf8(r.Str());
            const auto place = r.Str();
            const auto it = own.find(id);
            if (fits(m)) links.push_back({m, it != own.end() ? it->second.target : place.empty() ? L"" : L"#" + place});
        }
    }
    if (cut && b.cut.empty()) b.cut = L"rows after " + std::to_wstring(row + 1);
    build.Finish(s);
    for (auto& [m, url] : links) if (!url.empty() && (m.r1 - m.r0 + 1) * int64_t(m.c1 - m.c0 + 1) <= 2000) for (int r = m.r0; r <= m.r1; ++r) for (int c = m.c0; c <= m.c1; ++c) s.links[Key(r, c)] = url;
    size_t pictures = 0, graphs = 0;
    for (auto& [id, l] : own) {
        if (l.type == "comments" && p.Read(l.target, bin)) {
            Range at{-1, 0, 0, 0};
            for (Records r(bin); r.Next() && s.notes.size() < 20000;) {
                if (r.id == 635) { r.at = 4; at = range(r); }
                else if (r.id == 637 && fits(at)) { r.at = 1; if (auto w = r.Str(); !w.empty()) s.notes[Key(at.r0, at.c0)] = std::move(w); }
            }
        } else if (l.type == "drawing") for (auto& [i, d] : p.Links(l.target)) { pictures += d.type == "image"; graphs += d.type == "chart" || d.type == "chartEx"; }
    }
    Heights(b, stop);
    if (stop()) return false;
    std::wstring more;
    if (graphs) more += Format(graphs == 1 ? L"%zu chart" : L"%zu charts", graphs);
    if (pictures) more += (more.empty() ? L"" : L" and ") + Format(pictures == 1 ? L"%zu picture" : L"%zu pictures", pictures);
    if (!more.empty()) b.cut += (b.cut.empty() ? L"" : L", ") + more;
    b.status = L"Excel binary workbook  ·  " + b.names[b.current];
    if (b.partial) return true;
    b.info = ReadOfficeInfo(path);
    SheetInfo(b, formulas, hidden);
    return true;
}

} // namespace glimpse::fil::sheet
