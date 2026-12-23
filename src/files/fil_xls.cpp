// Pluto "files" module - workbooks of Excel 5 to 2003 (xls): records inside an OLE file ([MS-XLS]). Values, look and layout of one
// worksheet. Formulas show their saved result, their text isn't decoded.
#include "fil_xl.h"
#include <objidl.h>
#include <map>

namespace glimpse::fil::sheet {
namespace {

constexpr size_t kMaxStream = 256u << 20;

// A record and the CONTINUE records after it. Text that runs over a border starts there with a new flag byte.
struct Record {
    int id = 0;
    std::vector<std::pair<const uint8_t*, size_t>> part;
    size_t in = 0, at = 0;

    const uint8_t* D() const { return part[0].first; }
    size_t N() const { return part[0].second; }
    template <class T> T At(size_t o) const { T v{}; if (o + sizeof v <= N()) memcpy(&v, D() + o, sizeof v); return v; }
    bool End() const { return in >= part.size(); }
    uint8_t Byte() {
        while (in < part.size() && at >= part[in].second) { ++in; at = 0; }
        return in < part.size() ? part[in].first[at++] : uint8_t(0);
    }
    uint16_t U16() { const uint16_t a = Byte(); return uint16_t(a | Byte() << 8); }
    uint32_t U32() { const uint32_t a = U16(); return a | uint32_t(U16()) << 16; }
    void Skip(size_t n) { while (n && in < part.size()) { const size_t k = std::min(n, part[in].second - std::min(at, part[in].second)); at += k; n -= k; if (n) { ++in; at = 0; } } }
    std::wstring Chars(size_t n, bool wide) {
        std::wstring s;
        while (n && in < part.size()) {
            if (at >= part[in].second) {
                ++in; at = 0;
                if (in >= part.size() || part[in].second == 0) break;
                wide = part[in].first[at++] & 1;
                continue;
            }
            const size_t left = (part[in].second - at) / (wide ? 2 : 1), k = std::min(n, left);
            if (!k) { at = part[in].second; continue; }
            const uint8_t* p = part[in].first + at;
            if (s.size() < kCellText) for (size_t i = 0; i < k; ++i) s += wide ? wchar_t(p[2 * i] | p[2 * i + 1] << 8) : wchar_t(p[i]);
            at += k * (wide ? 2 : 1);
            n -= k;
        }
        std::erase(s, L'\r');
        return s;
    }
    std::wstring Text(size_t n) {   // flags, sizes of what follows, characters, formats, phonetics
        const uint8_t f = Byte();
        const size_t runs = f & 8 ? U16() : 0, ext = f & 4 ? U32() : 0;
        auto s = Chars(n, f & 1);
        Skip(runs * 4 + ext);
        return s;
    }
};

struct Stream {
    const uint8_t* p;
    size_t n, at = 0;
    bool Next(Record& r) {
        if (at + 4 > n) return false;
        auto head = [&](int& id, size_t& len) { id = p[at] | p[at + 1] << 8; len = size_t(p[at + 2] | p[at + 3] << 8); };
        size_t len = 0;
        head(r.id, len);
        if (at + 4 + len > n) return false;
        r.part.assign(1, {p + at + 4, len});
        r.in = r.at = 0;
        at += 4 + len;
        while (at + 4 <= n) {
            int id = 0;
            head(id, len);
            if (id != 0x3C || at + 4 + len > n) break;
            r.part.push_back({p + at + 4, len});
            at += 4 + len;
        }
        return true;
    }
};

bool Load(const std::wstring& path, std::vector<uint8_t>& out) {
    ComPtr<IStorage> root;
    std::string raw;
    if (doc::ReadAll(path, 4, raw) && raw.rfind("\x09\x08", 0) == 0 && doc::ReadAll(path, kMaxStream, raw)) { out.assign(raw.begin(), raw.end()); return true; }   // the records without a file around them
    if (FAILED(StgOpenStorage(path.c_str(), nullptr, STGM_READ | STGM_TRANSACTED | STGM_SHARE_DENY_NONE, nullptr, 0, &root))) return false;
    for (const wchar_t* name : {L"Workbook", L"Book"}) {
        ComPtr<IStream> st;
        STATSTG info{};
        if (FAILED(root->OpenStream(name, nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &st)) || FAILED(st->Stat(&info, STATFLAG_NONAME))) continue;
        out.resize(size_t(std::min<uint64_t>(info.cbSize.QuadPart, kMaxStream)));
        size_t at = 0;
        for (ULONG got = 1; at < out.size() && got;) { if (FAILED(st->Read(out.data() + at, ULONG(std::min<size_t>(out.size() - at, 8u << 20)), &got))) break; at += got; }
        out.resize(at);
        if (at > 20) return true;
    }
    return false;
}

struct Look {
    bool old = false;       // Excel 5 and 95: text in the code page of the PC it was written on
    UINT cp = 1252;
    std::vector<uint32_t> palette{kIndexed, kIndexed + 64};
    uint32_t Color(int i) const { return i >= 0 && i < 64 ? palette[size_t(i)] : kNone; }
    std::wstring Old(const uint8_t* p, size_t n) const {
        const int c = MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(p), int(n), nullptr, 0);
        std::wstring s(size_t(std::max(c, 0)), L'\0');
        if (c > 0) MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(p), int(n), s.data(), c);
        std::erase(s, L'\r');
        return s;
    }
    // A text with its length in front, one byte or two.
    std::wstring Text(Record& r, size_t at, int lengthBytes) const {
        r.in = 0; r.at = at;
        const size_t n = lengthBytes == 1 ? r.Byte() : r.U16();
        if (!old) return r.Text(n);
        return r.at < r.N() ? Old(r.D() + r.at, std::min(n, r.N() - r.at)) : std::wstring();
    }
};

} // namespace

bool ReadXls(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop) {
    std::vector<uint8_t> file;
    if (!Load(path, file)) {
        err = L"not an Excel 97-2003 workbook";
        return false;
    }
    struct Place { size_t at; };
    Look look;
    std::vector<Place> places;
    std::vector<uint32_t> shared;
    std::vector<Style> fonts;
    std::map<int, std::wstring> formats;
    struct Xf { uint16_t font, format; uint8_t h, v, indent, pattern; bool wrap; uint8_t line[4]; int color[4], fg, bg; };
    std::vector<Xf> xfs;
    size_t hidden = 0, charts = 0;
    Stream st{file.data(), file.size()};
    Record r;
    if (!st.Next(r) || (r.id & 0xFF) != 0x09) { err = L"not an Excel workbook"; return false; }
    look.old = r.At<uint16_t>(0) < 0x600;
    if (r.id != 0x809) { err = L"saved by Excel 4 or older"; return false; }
    while (st.Next(r) && r.id != 0x0A) {
        if (stop()) return false;
        switch (r.id) {
        case 0x2F: err = L"password protected"; return false;
        case 0x42: if (const UINT c = r.At<uint16_t>(0); c != 1200 && IsValidCodePage(c)) look.cp = c; break;
        case 0x22: b.date1904 = r.At<uint16_t>(0) == 1; break;
        case 0x85: {
            const uint8_t state = r.At<uint8_t>(4) & 3, kind = r.At<uint8_t>(5);
            if (kind == 2) { ++charts; break; }
            if (kind) break;
            if (state) { ++hidden; break; }
            if (places.size() >= 1000) break;
            auto name = look.Text(r, 6, 1).substr(0, 80);
            b.names.push_back(name.empty() ? Format(L"Sheet %zu", b.names.size() + 1) : name);
            places.push_back({r.At<uint32_t>(0)});
            break;
        }
        case 0x31: {
            Style s;
            s.size = std::clamp(r.At<uint16_t>(0) / 20.f, 1.f, 400.f);
            s.italic = r.At<uint16_t>(2) & 2; s.strike = r.At<uint16_t>(2) & 8;
            s.indent = 0;
            s.color = r.At<uint16_t>(4);     // its number for now, the palette can come later
            s.bold = r.At<uint16_t>(6) >= 600;
            s.underline = r.At<uint8_t>(10) != 0;
            s.font = look.Text(r, 14, 1).substr(0, 60);
            fonts.push_back(std::move(s));
            break;
        }
        case 0x41E: formats[r.At<uint16_t>(0)] = look.Text(r, 2, look.old ? 1 : 2); break;
        case 0x92: for (size_t i = 0; i < std::min<size_t>(r.At<uint16_t>(0), 56); ++i) look.palette[8 + i] = uint32_t(r.At<uint8_t>(2 + 4 * i)) << 16 | uint32_t(r.At<uint8_t>(3 + 4 * i)) << 8 | r.At<uint8_t>(4 + 4 * i); break;
        case 0xE0: {
            Xf x{};
            x.font = r.At<uint16_t>(0); x.format = r.At<uint16_t>(2);
            const uint8_t a = r.At<uint8_t>(6);
            x.h = a & 7; x.wrap = a & 8; x.v = a >> 4 & 7;
            if (look.old) {
                const uint32_t f = r.At<uint32_t>(8), l = r.At<uint32_t>(12);
                x.fg = f & 0x7F; x.bg = f >> 7 & 0x7F; x.pattern = f >> 16 & 0x3F;
                x.line[3] = f >> 22 & 7; x.color[3] = f >> 25 & 0x7F;
                x.line[1] = l & 7; x.line[0] = l >> 3 & 7; x.line[2] = l >> 6 & 7;
                x.color[1] = l >> 9 & 0x7F; x.color[0] = l >> 16 & 0x7F; x.color[2] = l >> 23 & 0x7F;
            } else {
                const uint32_t p = r.At<uint32_t>(10), q = r.At<uint32_t>(14), f = r.At<uint16_t>(18);
                x.indent = r.At<uint8_t>(8) & 15;
                x.line[0] = p & 15; x.line[2] = p >> 4 & 15; x.line[1] = p >> 8 & 15; x.line[3] = p >> 12 & 15;
                x.color[0] = p >> 16 & 0x7F; x.color[2] = p >> 23 & 0x7F; x.color[1] = q & 0x7F; x.color[3] = q >> 7 & 0x7F;
                x.pattern = q >> 26 & 0x3F; x.fg = f & 0x7F; x.bg = f >> 7 & 0x7F;
            }
            xfs.push_back(x);
            break;
        }
        case 0xFC: {
            r.Skip(4);
            const uint32_t n = r.U32();
            for (uint32_t i = 0; i < n && !r.End(); ++i) { const size_t c = r.U16(); shared.push_back(b.Add(r.Text(c))); if (!(i & 8191) && stop()) return false; }
            break;
        }
        }
    }
    if (places.empty()) { err = L"no worksheets in it"; return false; }
    b.current = std::min(which, places.size() - 1);
    b.tabs.assign(places.size(), kNone);
    b.styles.clear();
    for (auto& x : xfs) {
        const size_t f = x.font >= 4 ? size_t(x.font - 1) : x.font;   // number 4 doesn't exist
        Style s = f < fonts.size() ? fonts[f] : Style{};
        s.color = f < fonts.size() ? look.Color(int(s.color)) : kNone;
        s.fill = Fill(x.pattern, look.Color(x.fg), look.Color(x.bg));
        for (int i = 0; i < 4; ++i) { s.edgeW[i] = LineWidth(x.line[i]); const uint32_t c = look.Color(x.color[i]); s.edge[i] = !x.line[i] ? kNone : c == kNone ? 0 : c; }
        const auto it = formats.find(x.format);
        s.format = it != formats.end() ? it->second : BuiltinFormat(x.format);
        if (s.format == L"General" || s.format == L"GENERAL") s.format.clear();
        s.align = Horizontal(x.h); s.valign = Vertical(x.v); s.wrap = x.wrap; s.indent = x.indent;
        b.styles.push_back(std::move(s));
    }
    if (b.styles.empty()) b.styles.push_back(Style{});
    const float digit = Digit(b);

    Sheet& s = b.sheet;
    Builder build;
    st.at = places[b.current].at;
    if (!st.Next(r) || r.id != 0x809) { err = L"the worksheet can't be read"; return false; }
    int depth = 1, lastRow = 0, note = -1;
    size_t n = 0, formulas = 0, pictures = 0;
    bool frozen = false, full = false;
    int pane[2] = {};
    std::map<int, std::wstring> boxes;       // the texts of notes, by the number of their object
    std::vector<std::pair<uint64_t, int>> notes;
    std::pair<int, Cell> waiting{-1, {}};    // a formula whose text follows
    auto add = [&](int row, Cell c) {
        if (row < 0 || row >= 65536 || c.col >= 256) return;
        if (c.kind == Cell::Empty && Plain(b.styles[c.style < b.styles.size() ? c.style : 0])) return;
        if (build.cells.size() >= size_t(kMaxCells)) { full = true; return; }
        lastRow = row;
        build.Add(row, c);
    };
    auto cell = [&](int col, int xf) { Cell c; c.col = uint16_t(col); c.style = uint32_t(xf); return c; };
    auto text = [&](Cell& c, std::wstring w) { c.text = b.Add(std::move(w)); c.kind = c.text ? Cell::Text : Cell::Empty; };
    while (depth && st.Next(r)) {
        if (!(++n & 8191) && stop()) return false;
        if (r.id == 0x809) { if (depth++ == 1) charts += r.At<uint16_t>(2) == 0x20; continue; }
        if (r.id == 0x0A) { --depth; continue; }
        if (depth > 1) continue;           // a chart in the sheet
        const int row = r.At<uint16_t>(0), col = r.At<uint16_t>(2), xf = r.At<uint16_t>(4);
        switch (r.id) {
        case 0x203: { Cell c = cell(col, xf); c.kind = Cell::Number; c.num = r.At<double>(6); add(row, c); break; }
        case 0x27E: { Cell c = cell(col, xf); c.kind = Cell::Number; c.num = Rk(r.At<uint32_t>(6)); add(row, c); break; }
        case 0xBD: for (size_t i = 0; 4 + 6 * (i + 1) + 2 <= r.N(); ++i) { Cell c = cell(col + int(i), r.At<uint16_t>(4 + 6 * i)); c.kind = Cell::Number; c.num = Rk(r.At<uint32_t>(6 + 6 * i)); add(row, c); } break;
        case 0xFD: { Cell c = cell(col, xf); const uint32_t i = r.At<uint32_t>(6); c.text = i < shared.size() ? shared[i] : 0; c.kind = c.text ? Cell::Text : Cell::Empty; add(row, c); break; }
        case 0x204: case 0xD6: { Cell c = cell(col, xf); text(c, look.Text(r, 6, 2)); add(row, c); break; }
        case 0x201: add(row, cell(col, xf)); break;
        case 0xBE: for (size_t i = 0; 4 + 2 * (i + 1) + 2 <= r.N(); ++i) add(row, cell(col + int(i), r.At<uint16_t>(4 + 2 * i))); break;
        case 0x205: { Cell c = cell(col, xf); const int v = r.At<uint8_t>(6); if (r.At<uint8_t>(7)) { c.kind = Cell::Error; c.text = b.Add(ErrorName(v)); } else { c.kind = Cell::Bool; c.num = v != 0; } add(row, c); break; }
        case 0x06: case 0x206: case 0x406: {
            Cell c = cell(col, xf);
            ++formulas;
            if (r.At<uint16_t>(12) != 0xFFFF) { c.kind = Cell::Number; c.num = r.At<double>(6); add(row, c); break; }
            const int kind = r.At<uint8_t>(6), v = r.At<uint8_t>(8);
            if (kind == 1) { c.kind = Cell::Bool; c.num = v != 0; }
            else if (kind == 2) { c.kind = Cell::Error; c.text = b.Add(ErrorName(v)); }
            if (kind == 0) waiting = {row, c}; else add(row, c);
            break;
        }
        case 0x207: if (waiting.first >= 0) { text(waiting.second, look.Text(r, 0, 2)); add(waiting.first, waiting.second); waiting.first = -1; } break;
        case 0x208: {
            const uint16_t h = r.At<uint16_t>(6);
            const uint32_t f = r.At<uint32_t>(12);
            if (f & 0x20) s.rowHeights[row] = 0;
            else if ((f & 0x40) && !(h & 0x8000)) s.rowHeights[row] = float(std::min<int>(h, 8190)) / 20 * 96 / 72;
            break;
        }
        case 0x225: if (const int h = r.At<uint16_t>(2)) s.rowH = std::clamp(h / 20.f * 96 / 72, 4.f, 546.f); break;
        case 0x55: s.colW = std::ceil((float(std::clamp<int>(r.At<uint16_t>(0), 1, 255)) * digit + 5) / 8) * 8; break;
        case 0x99: s.colW = std::round(std::min<int>(r.At<uint16_t>(0), 65280) / 256.f * digit); break;
        case 0x7D: {
            const float px = r.At<uint16_t>(8) & 1 ? 0.f : std::round(std::min<int>(r.At<uint16_t>(4), 65280) / 256.f * digit);
            for (int c = row; c <= std::min(col, 255); ++c) { if (s.colWidths.size() <= size_t(c)) s.colWidths.resize(size_t(c) + 1, -1.f); s.colWidths[size_t(c)] = px; }
            break;
        }
        case 0xE5: for (size_t i = 0; i < size_t(row) && 2 + 8 * (i + 1) <= r.N() && s.merges.size() < 50000; ++i) {
                const Range m{r.At<uint16_t>(2 + 8 * i), r.At<uint16_t>(6 + 8 * i), r.At<uint16_t>(4 + 8 * i), r.At<uint16_t>(8 + 8 * i)};
                if (m.r1 >= m.r0 && m.c1 >= m.c0 && (m.r1 > m.r0 || m.c1 > m.c0)) s.merges.push_back(m);
            } break;
        case 0x23E: s.grid = row & 2; frozen = row & 8; break;
        case 0x41: pane[0] = row; pane[1] = col; break;
        case 0x862: if (const int c = r.At<uint8_t>(16) & 0x7F; r.N() >= 20 && c < 64) b.tabs[b.current] = look.Color(c); break;
        case 0x5D: {
            const int kind = r.At<uint16_t>(4);
            note = r.At<uint16_t>(0) == 0x15 && kind == 0x19 ? int(r.At<uint16_t>(6)) : -1;
            pictures += r.At<uint16_t>(0) == 0x15 && kind == 8;
            break;
        }
        case 0x1B6: if (note >= 0 && r.part.size() > 1) {
                const size_t len = r.At<uint16_t>(10);
                r.in = 1; r.at = 0;
                const bool wide = r.Byte() & 1;
                boxes[note] = r.Chars(len, wide);
                note = -1;
            } break;
        case 0x1C:
            if (look.old) { if (r.N() > 6 && row != 0xFFFF) s.notes[Key(row, col)] = look.Old(r.D() + 6, std::min<size_t>(r.At<uint16_t>(4), r.N() - 6)); }
            else notes.push_back({Key(row, col), r.At<uint16_t>(6)});
            break;
        case 0x1B8: {
            const int r1 = r.At<uint16_t>(2), c0 = r.At<uint16_t>(4), c1 = r.At<uint16_t>(6);
            const uint32_t flags = r.At<uint32_t>(28);
            size_t at = 32;
            auto word = [&](size_t chars) { std::wstring w; for (size_t i = 0; i < chars && at + 2 <= r.N() && w.size() < 4000; ++i, at += 2) if (const wchar_t c = r.At<uint16_t>(at)) w += c; return w; };
            if (flags & 0x10) word(std::min<size_t>(r.At<uint32_t>((at += 4) - 4), 4000));    // the shown words
            if (flags & 0x80) word(std::min<size_t>(r.At<uint32_t>((at += 4) - 4), 4000));    // the frame it opens in
            std::wstring url;
            if ((flags & 1) && !(flags & 0x100)) {
                const uint32_t kind = r.At<uint32_t>(at);
                at += 16;
                if (kind == 0x79EAC9E0) { const uint32_t bytes = r.At<uint32_t>(at); at += 4; const size_t end = at + bytes; url = word(std::min<size_t>(bytes / 2, 4000)); at = end; }
                else at = r.N();       // a file on that PC
            } else if (flags & 0x100) { const uint32_t c = r.At<uint32_t>(at); at += 4; url = word(std::min<size_t>(c, 4000)); }
            if ((flags & 8) && at < r.N()) { const uint32_t c = r.At<uint32_t>(at); at += 4; const auto place = word(std::min<size_t>(c, 4000)); if (!place.empty()) url += L"#" + place; }
            if (!url.empty() && r1 >= row && c1 >= c0 && (r1 - row + 1) * (c1 - c0 + 1) <= 2000) for (int y = row; y <= r1; ++y) for (int x = c0; x <= c1; ++x) s.links[Key(y, x)] = url;
            break;
        }
        }
        if (full) break;
    }
    if (frozen) { s.freezeCols = std::min(pane[0], 200); s.freezeRows = std::min(pane[1], 500); }
    for (auto& [key, id] : notes) if (const auto it = boxes.find(id); it != boxes.end() && !it->second.empty()) s.notes[key] = it->second;
    if (full) b.cut = L"rows after " + std::to_wstring(lastRow + 1);
    build.Finish(s);
    Heights(b, stop);
    if (stop()) return false;
    std::wstring more;
    if (charts) more += Format(charts == 1 ? L"%zu chart" : L"%zu charts", charts);
    if (pictures) more += (more.empty() ? L"" : L" and ") + Format(pictures == 1 ? L"%zu picture" : L"%zu pictures", pictures);
    if (!more.empty()) b.cut += (b.cut.empty() ? L"" : L", ") + more;
    b.status = (look.old ? L"Excel 5 / 95 workbook  ·  " : L"Excel 97-2003 workbook  ·  ") + b.names[b.current];
    SheetInfo(b, formulas, hidden);
    return true;
}

} // namespace glimpse::fil::sheet
