// Pluto "files" module - OpenDocument spreadsheets (ods, ots): one table with its values as they were shown, formulas, look and layout.
#include "fil_odf.h"
#include "fil_sheet.h"
#include "fil_xl.h"

namespace glimpse::fil::sheet {
namespace {

using odf::Document;
using odf::Length;
using opc::Num;
using opc::Tree;
using opc::Wide;

std::wstring Formula(std::string f) {     // "of:=SUM([.A1:.B2];[$Other.C3])" -> "=SUM(A1:B2;$Other.C3)"
    if (const size_t p = f.find(":="); p != f.npos && p < 8) f.erase(0, p + 1);
    std::string o;
    bool quote = false, ref = false;
    for (size_t i = 0; i < f.size() && i < 8192; ++i) {
        const char c = f[i];
        if (c == '"') quote = !quote;
        if (!quote && c == '[') { ref = true; continue; }
        if (!quote && c == ']') { ref = false; continue; }
        if (ref && c == '.' && (f[i - 1] == '[' || f[i - 1] == ':')) continue;
        o += c;
    }
    return Wide(o);
}

struct TableReader {
    Document& d;
    const Tree& t;
    Book& b;
    const Stop& stop;
    Builder build;
    std::unordered_map<std::string, uint32_t> styles;
    std::vector<std::string> columnStyle;     // what cells without a style of their own look like
    std::string rowStyle;
    int row = 0, col = 0;
    size_t formulas = 0, pictures = 0, charts = 0, steps = 0;
    bool stopped = false, full = false;

    uint32_t StyleOf(const std::string& name, int col) {
        const std::string& n = !name.empty() ? name : !rowStyle.empty() ? rowStyle : size_t(col) < columnStyle.size() ? columnStyle[size_t(col)] : name;
        if (n.empty()) return 0;
        const auto it = styles.find(n);
        if (it != styles.end()) return it->second;
        const auto chain = d.Chain("table-cell", n);
        odf::Look l;
        l.size = 10;
        d.Chars(chain, l);
        Style s;
        s.bold = l.bold; s.italic = l.italic; s.underline = l.underline; s.strike = l.strike;
        s.color = l.color; s.font = l.font.substr(0, 60); s.size = l.size;
        auto cell = [&](const char* a) { return d.Prop(chain, "table-cell-properties", a); };
        s.fill = odf::Color(cell("fo:background-color"));
        const odf::Border all = odf::Line(cell("fo:border"));
        const char* sides[4] = {"fo:border-left", "fo:border-top", "fo:border-right", "fo:border-bottom"};
        for (int i = 0; i < 4; ++i) {
            odf::Border e = odf::Line(cell(sides[i]));
            if (!e.set) e = all;
            if (e.color == kNone || e.width <= 0) continue;
            s.edge[i] = e.color;
            s.edgeW[i] = uint8_t(e.width > 3 ? 3 : e.width > 1.6f ? 2 : 1);
        }
        const auto h = d.Prop(chain, "paragraph-properties", "fo:text-align"), v = cell("style:vertical-align");
        s.align = cell("style:text-align-source") == "value-type" ? uint8_t(0) : uint8_t(h == "center" ? 2 : h == "end" || h == "right" ? 3 : h == "start" || h == "left" || h == "justify" ? 1 : 0);
        s.valign = uint8_t(v == "top" ? 0 : v == "middle" ? 1 : 2);
        s.wrap = cell("fo:wrap-option") == "wrap";
        if (b.styles.size() >= 60000) return 0;
        b.styles.push_back(std::move(s));
        return styles[n] = uint32_t(b.styles.size() - 1);
    }

    // The words of a paragraph with their blanks, tabs and breaks.
    void Words(uint32_t n, std::string& out, std::string& link, int depth = 0) {
        if (depth > 40) return;
        for (uint32_t k = t[n].kid; k; k = t[k].next) {
            const auto name = t.Name(k);
            if (name.empty()) { if (t[k].raw) out.append(t[k].text); else opc::AppendText(out, t[k].text); }
            else if (name == "s") { const auto c = t.At(k, "text:c"); out.append(size_t(std::clamp(c.empty() ? 1 : atoi(c.c_str()), 1, 500)), ' '); }
            else if (name == "tab") out += '\t';
            else if (name == "line-break") out += '\n';
            else if (name == "annotation" || name == "ruby-text") continue;
            else { if (name == "a" && link.empty()) link = t.At(k, "xlink:href"); Words(k, out, link, depth + 1); }
        }
    }
    std::string Text(uint32_t cell, std::string& link) {
        std::string s;
        bool first = true;
        for (uint32_t k = t[cell].kid; k; k = t[k].next) if (t.Name(k) == "p") { if (!first) s += '\n'; first = false; Words(k, s, link); }
        return s;
    }

    void Cells(uint32_t r, int repeat) {
        col = 0;
        const size_t before = build.cells.size();
        for (uint32_t k = t[r].kid; k && col < kSheetCols; k = t[k].next) {
            const auto name = t.Name(k);
            if (name != "table-cell" && name != "covered-table-cell") continue;
            if (!(++steps & 4095) && stop()) { stopped = true; return; }
            const auto many = t.At(k, "table:number-columns-repeated");
            const int n = std::clamp(many.empty() ? 1 : atoi(many.c_str()), 1, kSheetCols - col);
            Cell c;
            std::string link;
            const auto type = t.At(k, t.At(k, "office:value-type").empty() ? "table:value-type" : "office:value-type");
            c.style = StyleOf(t.At(k, "table:style-name"), col);
            const std::wstring shown = Wide(Text(k, link)).substr(0, kCellText);
            double v = NAN;
            if (type == "float" || type == "percentage" || type == "currency") v = Num(t.At(k, "office:value"), NAN);
            else if (type == "date") v = Serial(t.At(k, "office:date-value"));
            else if (type == "time") { int h = 0, m = 0; double s = 0; if (sscanf_s(t.At(k, "office:time-value").c_str(), "PT%dH%dM%lfS", &h, &m, &s) >= 2) v = (h * 3600.0 + m * 60 + s) / 86400; }
            if (type == "boolean") { c.kind = Cell::Bool; c.num = t.At(k, "office:boolean-value") == "true"; }
            else if (std::isfinite(v)) { c.kind = Cell::Number; c.num = v; c.text = b.Add(shown); }   // its own words, the format needn't be known
            else if (!shown.empty()) { c.kind = shown[0] == L'#' && t.At(k, "table:formula").size() ? Cell::Error : Cell::Text; c.text = b.Add(shown); }
            if (const auto f = t.At(k, "table:formula"); !f.empty()) { ++formulas; c.formula = b.Add(Formula(f)); }
            const int across = atoi(t.At(k, "table:number-columns-spanned").c_str()), down = atoi(t.At(k, "table:number-rows-spanned").c_str());
            if ((across > 1 || down > 1) && b.sheet.merges.size() < 50000)
                b.sheet.merges.push_back({row, col, std::min(row + std::max(down, 1), kSheetRows) - 1, std::min(col + std::max(across, 1), kSheetCols) - 1});
            for (uint32_t a = t[k].kid; a; a = t[a].next) {
                if (t.Name(a) == "annotation") { std::string none; if (auto w = Wide(Text(a, none)); !w.empty() && b.sheet.notes.size() < 20000) b.sheet.notes[Key(row, col)] = std::move(w); }
                else if (t.Name(a) == "frame") Frame(a);
            }
            if (!link.empty()) b.sheet.links[Key(row, col)] = Wide(link);
            const bool keep = c.kind != Cell::Empty || c.formula || !Plain(b.styles[c.style]);
            // A look that runs to the end of the sheet is no reason to show 16,000 columns.
            if (keep) for (int i = 0; i < (c.kind == Cell::Empty ? std::min(n, 200) : n); ++i) {
                c.col = uint16_t(col + i);
                build.Add(row, c);
                if (build.cells.size() >= size_t(kMaxCells)) { full = true; return; }
            }
            col += n;
        }
        const size_t made = build.cells.size() - before;
        if (!made) return;
        bool words = false;
        for (size_t i = before; i < before + made; ++i) words |= build.cells[i].second.kind != Cell::Empty;
        for (int i = 1; i < (words ? repeat : std::min(repeat, 200)); ++i) for (size_t j = 0; j < made; ++j) {
            if (build.cells.size() >= size_t(kMaxCells)) { full = true; return; }
            const Cell c = build.cells[before + j].second;
            build.Add(row + i, c);
        }
    }
    void Frame(uint32_t n) {
        if (t.Kid(n, "object")) ++charts;
        else if (t.Kid(n, "image")) ++pictures;
    }
    void Rows(uint32_t n, int depth = 0) {
        if (depth > 40) return;
        for (uint32_t k = t[n].kid; k && !stopped && !full && row < kSheetRows; k = t[k].next) {
            const auto name = t.Name(k);
            if (name == "table-row-group" || name == "table-header-rows" || name == "table-rows" || name == "table-column-group" || name == "table-columns" || name == "table-header-columns") Rows(k, depth + 1);
            else if (name == "shapes") for (uint32_t f = t[k].kid; f; f = t[f].next) { if (t.Name(f) == "frame") Frame(f); }
            else if (name == "table-column") {
                const auto many = t.At(k, "table:number-columns-repeated");
                const int r = std::clamp(many.empty() ? 1 : atoi(many.c_str()), 1, kSheetCols);
                const auto see = t.At(k, "table:visibility");
                const float w = !see.empty() && see != "visible" ? 0.f : Length(d.Prop(d.Chain("table-column", t.At(k, "table:style-name")), "table-column-properties", "style:column-width"), -1);
                const auto look = t.At(k, "table:default-cell-style-name");
                auto& widths = b.sheet.colWidths;
                for (int i = 0; i < std::min(r, 2000) && widths.size() < size_t(kSheetCols); ++i) { widths.push_back(w > 0 ? std::round(w) : w); columnStyle.push_back(look); }
            } else if (name == "table-row") {
                const auto many = t.At(k, "table:number-rows-repeated");
                const int r = std::clamp(many.empty() ? 1 : atoi(many.c_str()), 1, kSheetRows - row);
                rowStyle = t.At(k, "table:default-cell-style-name");
                Cells(k, r);
                const auto chain = d.Chain("table-row", t.At(k, "table:style-name"));
                const auto see = t.At(k, "table:visibility");
                const bool off = !see.empty() && see != "visible";
                const float h = off ? 0.f : Length(d.Prop(chain, "table-row-properties", "style:row-height"), -1);
                if (h >= 0 && (off || std::fabs(h - b.sheet.rowH) > .5f)) for (int i = 0; i < std::min(r, 5000); ++i) b.sheet.rowHeights[row + i] = h;
                row += r;
            }
        }
    }
};

} // namespace

bool ReadOds(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop) {
    opc::Package p(stop);
    if (!p.z.Open(path, 100000, &err)) return false;
    {
        std::string m;
        if (p.Read(L"META-INF/manifest.xml", m) && m.find("encryption-data") != m.npos) { err = L"password protected"; return false; }
    }
    Document d(p);
    if (!d.Open("spreadsheet")) { err = stop() ? L"" : L"not an OpenDocument spreadsheet"; return false; }
    const Tree& t = d.Content();
    std::vector<uint32_t> tables;
    size_t hidden = 0;
    for (uint32_t k = t[d.Body()].kid; k; k = t[k].next) {
        if (t.Name(k) != "table") continue;
        if (d.Prop(d.Chain("table", t.At(k, "table:style-name")), "table-properties", "table:display") == "false") { ++hidden; continue; }
        if (tables.size() >= 1000) break;
        tables.push_back(k);
        auto name = Wide(t.At(k, "table:name")).substr(0, 80);
        b.names.push_back(name.empty() ? Format(L"Sheet %zu", tables.size()) : name);
        auto look = d.Prop(d.Chain("table", t.At(k, "table:style-name")), "table-properties", "table:tab-color");
        if (look.empty()) look = d.Prop(d.Chain("table", t.At(k, "table:style-name")), "table-properties", "tableooo:tab-color");
        b.tabs.push_back(odf::Color(look));
    }
    if (tables.empty()) { err = L"no worksheets in it"; return false; }
    b.current = std::min(which, tables.size() - 1);
    b.styles[0].size = 10;
    Sheet& s = b.sheet;
    s.colW = 85;      // 2.258 cm, and rows of 0.452 cm
    s.rowH = 17;
    TableReader r{d, t, b, stop};
    r.Rows(tables[b.current]);
    if (r.stopped || stop()) return false;
    if (r.full || d.cut) b.cut = L"rows after " + std::to_wstring(r.row + 1);
    r.build.Finish(s);
    // Rows and columns kept fixed are a setting of the program, by the table's name.
    std::string xml;
    if (p.Read(L"settings.xml", xml)) {
        const Tree set(std::move(xml));
        std::function<void(uint32_t, bool, int)> look = [&](uint32_t n, bool mine, int depth) {
            int at[2] = {}, mode[2] = {};
            for (uint32_t k = set[n].kid; k && depth < 40; k = set[k].next) {
                const auto item = set.At(k, "config:name");
                if (set.Name(k) == "config-item" && mine) {
                    std::string v;
                    set.Words(k, v);
                    for (int i = 0; i < 2; ++i) { if (item == (i ? "VerticalSplitMode" : "HorizontalSplitMode")) mode[i] = atoi(v.c_str()); if (item == (i ? "VerticalSplitPosition" : "HorizontalSplitPosition")) at[i] = atoi(v.c_str()); }
                    if (item == "ShowGrid") s.grid = v != "false";
                } else if (set.Name(k) != "config-item") look(k, Wide(item) == b.names[b.current] && set.Name(k) == "config-item-map-entry", depth + 1);
            }
            if (mode[0] == 2) s.freezeCols = std::clamp(at[0], 0, 200);
            if (mode[1] == 2) s.freezeRows = std::clamp(at[1], 0, 500);
        };
        look(set.Root(), false, 0);
    }
    std::wstring more;
    if (r.charts) more += Format(r.charts == 1 ? L"%zu chart" : L"%zu charts", r.charts);
    if (r.pictures) more += (more.empty() ? L"" : L" and ") + Format(r.pictures == 1 ? L"%zu picture" : L"%zu pictures", r.pictures);
    if (!more.empty()) b.cut += (b.cut.empty() ? L"" : L", ") + more;
    b.status = L"OpenDocument spreadsheet  ·  " + b.names[b.current];
    b.info = ReadOfficeInfo(path);
    SheetInfo(b, r.formulas, hidden);
    return true;
}

} // namespace glimpse::fil::sheet
