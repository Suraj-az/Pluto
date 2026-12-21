// Native Office reader: text-only reading view of docx / xlsx / pptx /
// odt, extracted with the native zip reader and a tiny XML tag scanner.
#include "fil_common.h"
#include "fil_zip.h"
#include "core/menu.h"
#include <string_view>

namespace glimpse {
namespace {

constexpr size_t kMaxXml = 24u << 20;      // decompressed XML cap per part
constexpr size_t kMaxChars = 400000;       // text shown
constexpr size_t kMaxBlocks = 4000;
constexpr int kMaxRows = 500, kMaxCols = 40;

// ---------------------------------------------------------------- XML scanning
struct Tag {
    std::string_view qname, attrs;
    bool close = false, self = false;
};

class Xml {
public:
    explicit Xml(const std::string& s) : s_(s) {}
    // 0 end, 1 tag, 2 text (entity-encoded), 3 CDATA (raw)
    int Next(Tag& t, std::string_view& text) {
        const size_t n = s_.size();
        while (p_ < n) {
            if (s_[p_] != '<') {
                size_t q = s_.find('<', p_);
                if (q == std::string::npos) q = n;
                text = std::string_view(s_).substr(p_, q - p_);
                p_ = q;
                return 2;
            }
            if (s_.compare(p_, 4, "<!--") == 0) {
                size_t q = s_.find("-->", p_ + 4);
                p_ = q == std::string::npos ? n : q + 3;
                continue;
            }
            if (s_.compare(p_, 9, "<![CDATA[") == 0) {
                size_t q = s_.find("]]>", p_ + 9);
                if (q == std::string::npos) q = n;
                text = std::string_view(s_).substr(p_ + 9, q - p_ - 9);
                p_ = q == n ? n : q + 3;
                return 3;
            }
            size_t q = s_.find('>', p_);
            if (q == std::string::npos) { p_ = n; return 0; }
            if (s_[p_ + 1] == '?' || s_[p_ + 1] == '!') { p_ = q + 1; continue; }
            std::string_view in = std::string_view(s_).substr(p_ + 1, q - p_ - 1);
            p_ = q + 1;
            t = Tag{};
            if (!in.empty() && in[0] == '/') { t.close = true; in.remove_prefix(1); }
            if (!in.empty() && in.back() == '/') { t.self = true; in.remove_suffix(1); }
            size_t e = in.find_first_of(" \t\r\n");
            t.qname = in.substr(0, e);
            t.attrs = e == std::string_view::npos ? std::string_view() : in.substr(e);
            return 1;
        }
        return 0;
    }

private:
    const std::string& s_;
    size_t p_ = 0;
};

void AppendUtf8(std::string& o, uint32_t cp) {
    if (cp < 0x80) o += char(cp);
    else if (cp < 0x800) { o += char(0xC0 | (cp >> 6)); o += char(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { o += char(0xE0 | (cp >> 12)); o += char(0x80 | ((cp >> 6) & 63)); o += char(0x80 | (cp & 63)); }
    else { o += char(0xF0 | (cp >> 18)); o += char(0x80 | ((cp >> 12) & 63)); o += char(0x80 | ((cp >> 6) & 63)); o += char(0x80 | (cp & 63)); }
}

void AppendText(std::string& o, std::string_view t) {
    for (size_t i = 0; i < t.size(); ++i) {
        char c = t[i];
        if (c != '&') { o += c; continue; }
        size_t semi = t.find(';', i);
        if (semi == std::string_view::npos || semi - i > 10) { o += c; continue; }
        std::string_view ent = t.substr(i + 1, semi - i - 1);
        if (ent == "amp") o += '&';
        else if (ent == "lt") o += '<';
        else if (ent == "gt") o += '>';
        else if (ent == "quot") o += '"';
        else if (ent == "apos") o += '\'';
        else if (!ent.empty() && ent[0] == '#') {
            uint32_t cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')
                ? uint32_t(strtoul(std::string(ent.substr(2)).c_str(), nullptr, 16))
                : uint32_t(strtoul(std::string(ent.substr(1)).c_str(), nullptr, 10));
            AppendUtf8(o, cp);
        } else {
            o.append(t.substr(i, semi - i + 1));
        }
        i = semi;
    }
}

std::string Attr(std::string_view attrs, std::string_view name) {
    size_t p = 0;
    while ((p = attrs.find(name, p)) != std::string_view::npos) {
        bool startOk = p == 0 || attrs[p - 1] == ' ' || attrs[p - 1] == '\t' || attrs[p - 1] == '\n' || attrs[p - 1] == '\r';
        size_t e = p + name.size();
        if (startOk && e + 1 < attrs.size() && attrs[e] == '=' && (attrs[e + 1] == '"' || attrs[e + 1] == '\'')) {
            char quote = attrs[e + 1];
            size_t end = attrs.find(quote, e + 2);
            if (end == std::string_view::npos) return {};
            std::string out;
            AppendText(out, attrs.substr(e + 2, end - e - 2));
            return out;
        }
        p = e;
    }
    return {};
}

// ---------------------------------------------------------------- document model
struct Table {
    std::vector<std::vector<std::wstring>> rows;
    size_t cols = 0;
    bool sheet = false;   // spreadsheet: draw A B C / 1 2 3 headers
};

struct Block {
    enum Kind { Title, Heading, Sub, Label, Para, Rule, Grid } kind = Para;
    std::wstring text;
    int table = -1;
};

struct Doc {
    std::vector<Block> blocks;
    std::vector<Table> tables;
    std::wstring status;
    std::vector<std::wstring> sheets;
    size_t sheet = 0;
    size_t chars = 0;
    bool truncated = false;
    std::vector<InfoSection> info;   // document properties (fil::ReadOfficeInfo)

    void Add(Block::Kind k, const std::string& utf8) {
        if (blocks.size() >= kMaxBlocks || chars >= kMaxChars) { truncated = true; return; }
        std::wstring w = Utf8ToWide(utf8.c_str(), utf8.size());
        while (!w.empty() && (w.back() == L' ' || w.back() == L'\n')) w.pop_back();
        if (w.empty() && k != Block::Rule) return;
        chars += w.size();
        blocks.push_back(Block{k, std::move(w), -1});
    }
    void AddTable(Table&& t) {
        if (t.rows.empty()) return;
        if (blocks.size() >= kMaxBlocks) { truncated = true; return; }
        tables.push_back(std::move(t));
        blocks.push_back(Block{Block::Grid, L"", int(tables.size() - 1)});
    }
};

bool ReadPart(zip::Archive& z, const std::wstring& name, std::string& out) {
    const zip::Entry* e = z.Find(name.c_str());
    return e && z.Extract(*e, out, kMaxXml);
}

// rels: Id -> Target, resolved against baseDir ("xl/", "ppt/").
std::vector<std::pair<std::string, std::wstring>> ReadRels(zip::Archive& z, const std::wstring& relsPath,
                                                           const std::wstring& baseDir) {
    std::vector<std::pair<std::string, std::wstring>> out;
    std::string xml;
    if (!ReadPart(z, relsPath, xml)) return out;
    Xml x(xml);
    Tag t;
    std::string_view text;
    int k;
    while ((k = x.Next(t, text)) != 0) {
        if (k != 1 || t.close || t.qname != "Relationship") continue;
        std::string target = Attr(t.attrs, "Target");
        std::wstring w = Utf8ToWide(target.c_str(), target.size());
        if (!w.empty() && w[0] == L'/') w = w.substr(1);
        else w = baseDir + w;
        out.push_back({Attr(t.attrs, "Id"), w});
    }
    return out;
}

std::wstring Lookup(const std::vector<std::pair<std::string, std::wstring>>& rels, const std::string& id) {
    for (auto& r : rels)
        if (r.first == id) return r.second;
    return {};
}

// ---------------------------------------------------------------- docx
void ParseDocx(zip::Archive& z, Doc& d) {
    std::string xml;
    if (!ReadPart(z, L"word/document.xml", xml)) return;
    Xml x(xml);
    Tag t;
    std::string_view text;
    std::string para, style, cell;
    bool inT = false;
    int fallback = 0, tbl = 0;
    Table table;
    std::vector<std::wstring> row;
    int k;
    while ((k = x.Next(t, text)) != 0) {
        if (k == 1) {
            const auto& q = t.qname;
            if (q == "mc:Fallback") {   // alternate content is duplicated in Choice/Fallback
                if (!t.self) fallback += t.close ? -1 : 1;
                continue;
            }
            if (fallback > 0) continue;
            if (q == "w:t") { inT = !t.close && !t.self; continue; }
            if (q == "w:p") {
                if (!t.close) { para.clear(); style.clear(); }
                if (t.close || t.self) {
                    if (tbl > 0) {
                        if (!cell.empty() && !para.empty()) cell += ' ';
                        cell += para;
                    } else {
                        Block::Kind kind = Block::Para;
                        if (style == "Title") kind = Block::Title;
                        else if (style == "Heading1" || style == "heading1") kind = Block::Heading;
                        else if (style.rfind("Heading", 0) == 0 || style == "Subtitle") kind = Block::Sub;
                        d.Add(kind, para);
                    }
                    para.clear();
                }
                continue;
            }
            if (q == "w:pStyle") { style = Attr(t.attrs, "w:val"); continue; }
            if (q == "w:tab" && t.self && t.attrs.find("w:pos") == std::string_view::npos) { para += '\t'; continue; }
            if (q == "w:br" || q == "w:cr") { para += '\n'; continue; }
            if (q == "w:tbl") {
                if (t.close) {
                    if (--tbl == 0) { d.AddTable(std::move(table)); table = Table{}; }
                } else if (!t.self && tbl++ == 0) {
                    table = Table{};
                }
                continue;
            }
            if (tbl == 1 && q == "w:tr") {
                if (!t.close) row.clear();
                else if (int(table.rows.size()) < kMaxRows) {
                    table.cols = std::max(table.cols, row.size());
                    table.rows.push_back(std::move(row));
                    row.clear();
                }
                continue;
            }
            if (tbl == 1 && q == "w:tc") {
                if (!t.close) cell.clear();
                else if (int(row.size()) < kMaxCols) { row.push_back(Utf8ToWide(cell.c_str(), cell.size())); cell.clear(); }
                continue;
            }
        } else if (inT && fallback == 0) {
            if (k == 2) AppendText(para, text);
            else para.append(text);
        }
        if (d.truncated) break;
    }
}

// ---------------------------------------------------------------- xlsx
int ColIndex(const std::string& ref, int& row) {
    int col = 0;
    size_t i = 0;
    while (i < ref.size() && isalpha((unsigned char)ref[i])) {
        col = col * 26 + (toupper((unsigned char)ref[i]) - 'A' + 1);
        if (col > kMaxCols) return kMaxCols;
        ++i;
    }
    row = atoi(ref.c_str() + i);
    return col - 1;
}

std::wstring ColName(size_t c) {
    std::wstring s;
    ++c;
    while (c) { s.insert(s.begin(), wchar_t(L'A' + (c - 1) % 26)); c = (c - 1) / 26; }
    return s;
}

void ParseXlsx(zip::Archive& z, Doc& d, size_t selected) {
    std::vector<std::string> shared;
    std::string xml;
    if (ReadPart(z, L"xl/sharedStrings.xml", xml)) {
        Xml x(xml);
        Tag t;
        std::string_view text;
        std::string cur;
        bool inT = false;
        int rph = 0, k;
        while ((k = x.Next(t, text)) != 0) {
            if (k == 1) {
                if (t.qname == "si") { if (!t.close) cur.clear(); if (t.close || t.self) shared.push_back(cur); }
                else if (t.qname == "rPh") { if (!t.self) rph += t.close ? -1 : 1; }   // phonetic hints
                else if (t.qname == "t") inT = !t.close && !t.self;
            } else if (inT && rph == 0) {
                if (k == 2) AppendText(cur, text); else cur.append(text);
            }
        }
    }
    // Sheets in workbook order.
    std::vector<std::pair<std::string, std::wstring>> sheets;   // name, part
    auto rels = ReadRels(z, L"xl/_rels/workbook.xml.rels", L"xl/");
    if (ReadPart(z, L"xl/workbook.xml", xml)) {
        Xml x(xml);
        Tag t;
        std::string_view text;
        int k;
        while ((k = x.Next(t, text)) != 0)
            if (k == 1 && !t.close && t.qname == "sheet") {
                auto state = Attr(t.attrs, "state");
                if (state == "hidden" || state == "veryHidden") continue;
                auto part = Lookup(rels, Attr(t.attrs, "r:id"));
                if (part.empty() || !part.starts_with(L"xl/worksheets/")) continue;
                if (sheets.size() == 128) { d.truncated = true; break; }
                sheets.push_back({Attr(t.attrs, "name"), std::move(part)});
            }
    } else sheets.emplace_back("Sheet1", L"xl/worksheets/sheet1.xml");
    if (selected >= sheets.size() || !ReadPart(z, sheets[selected].second, xml)) return;
    // Decompress only the chosen worksheet. Large workbooks stay bounded.
    d.sheet = selected;
    for (const auto& sheet : sheets) {
        auto name = Utf8ToWide(sheet.first.c_str(), std::min<size_t>(sheet.first.size(), 256));
        d.sheets.push_back(name.empty() ? Format(L"Sheet %zu", d.sheets.size() + 1) : std::move(name));
    }

    Table tb;
    tb.sheet = true;
    std::vector<std::vector<std::wstring>> grid;
    {
        Xml x(xml);
        Tag t;
        std::string_view text;
        std::string val, type, ref;
        bool inV = false;
        int row = 0, col = 0, nextCol = 0, k;
        while ((k = x.Next(t, text)) != 0) {
            if (k == 1) {
                if (t.qname == "row" && !t.close) {
                    std::string r = Attr(t.attrs, "r");
                    row = r.empty() ? row + 1 : atoi(r.c_str());
                    nextCol = 0;
                    if (row > kMaxRows) { d.truncated = true; break; }
                } else if (t.qname == "c" && !t.close) {
                    ref = Attr(t.attrs, "r");
                    type = Attr(t.attrs, "t");
                    int rr = row;
                    col = ref.empty() ? nextCol : ColIndex(ref, rr);
                    nextCol = col + 1;
                    val.clear();
                    if (t.self) continue;
                } else if (t.qname == "v" || t.qname == "t") {
                    inV = !t.close && !t.self;
                    continue;
                }
                if (t.qname == "c" && (t.close)) {
                    std::string shown = val;
                    if (type == "s") {
                        size_t i = size_t(atoi(val.c_str()));
                        shown = i < shared.size() ? shared[i] : std::string();
                    } else if (type == "b") {
                        shown = val == "1" ? "TRUE" : "FALSE";
                    }
                    if (!shown.empty() && row >= 1 && row <= kMaxRows && col >= 0 && col < kMaxCols) {
                        if (grid.size() < size_t(row)) grid.resize(size_t(row));
                        auto& r = grid[size_t(row) - 1];
                        if (r.size() <= size_t(col)) r.resize(size_t(col) + 1);
                        r[size_t(col)] = Utf8ToWide(shown.c_str(), shown.size());
                    }
                }
            } else if (inV) {
                if (k == 2) AppendText(val, text); else val.append(text);
            }
        }
    }
    for (auto& r : grid) tb.cols = std::max(tb.cols, r.size());
    const auto& name = d.sheets[selected];
    d.Add(Block::Heading, sheets[selected].first.empty() ? "Sheet " + std::to_string(selected + 1)
                                                        : sheets[selected].first.substr(0, 256));
    if (sheets.size() > 1) d.Add(Block::Label, "Right-click and choose Worksheet to switch sheets.");
    size_t nrows = grid.size();
    tb.rows = std::move(grid);
    if (tb.rows.empty()) d.Add(Block::Para, "This sheet is empty.");
    else d.AddTable(std::move(tb));
    d.status = L"Excel workbook  ·  " + name + Format(L"  ·  %zu × %zu", nrows, d.tables.empty() ? 0 : d.tables[0].cols);
}

// ---------------------------------------------------------------- pptx
void ParseSlide(const std::string& xml, Doc& d) {
    Xml x(xml);
    Tag t;
    std::string_view text;
    std::string para;
    bool inT = false, title = false;
    int fallback = 0, k;
    while ((k = x.Next(t, text)) != 0) {
        if (k == 1) {
            const auto& q = t.qname;
            if (q == "mc:Fallback") { if (!t.self) fallback += t.close ? -1 : 1; continue; }
            if (fallback > 0) continue;
            if (q == "p:sp" && !t.close) title = false;
            else if (q == "p:ph" && !t.close) {
                std::string type = Attr(t.attrs, "type");
                title = type == "title" || type == "ctrTitle";
            } else if (q == "a:t") inT = !t.close && !t.self;
            else if (q == "a:br") para += '\n';
            else if (q == "a:p") {
                if (!t.close) para.clear();
                if (t.close || t.self) { d.Add(title ? Block::Sub : Block::Para, para); para.clear(); }
            }
        } else if (inT && fallback == 0) {
            if (k == 2) AppendText(para, text); else para.append(text);
        }
    }
}

void ParsePptx(zip::Archive& z, Doc& d) {
    auto rels = ReadRels(z, L"ppt/_rels/presentation.xml.rels", L"ppt/");
    std::vector<std::wstring> slides;
    std::string xml;
    if (ReadPart(z, L"ppt/presentation.xml", xml)) {
        Xml x(xml);
        Tag t;
        std::string_view text;
        int k;
        while ((k = x.Next(t, text)) != 0)
            if (k == 1 && !t.close && t.qname == "p:sldId") {
                std::wstring part = Lookup(rels, Attr(t.attrs, "r:id"));
                if (!part.empty()) slides.push_back(part);
            }
    }
    if (slides.empty()) {   // no presentation.xml order: slide1, slide2, ...
        for (int i = 1; i < 1000; ++i) {
            std::wstring n = Format(L"ppt/slides/slide%d.xml", i);
            if (!z.Find(n.c_str())) break;
            slides.push_back(n);
        }
    }
    for (size_t i = 0; i < slides.size() && !d.truncated; ++i) {
        if (i) d.Add(Block::Rule, " ");
        d.Add(Block::Label, "SLIDE " + std::to_string(i + 1));
        size_t before = d.blocks.size();
        if (ReadPart(z, slides[i], xml)) ParseSlide(xml, d);
        if (d.blocks.size() == before) d.Add(Block::Para, "(no text)");
    }
    d.status = Format(L"PowerPoint presentation  ·  %zu slides", slides.size());
}

// ---------------------------------------------------------------- odt
void ParseOdt(zip::Archive& z, Doc& d) {
    std::string xml;
    if (!ReadPart(z, L"content.xml", xml)) return;
    Xml x(xml);
    Tag t;
    std::string_view text;
    std::string para;
    int depth = 0, k;
    Block::Kind kind = Block::Para;
    while ((k = x.Next(t, text)) != 0 && !d.truncated) {
        if (k == 1) {
            const auto& q = t.qname;
            if (q == "text:p" || q == "text:h") {
                if (t.self) { if (depth == 0) d.Add(Block::Para, ""); continue; }
                if (!t.close) {
                    if (depth++ == 0) {
                        para.clear();
                        kind = Block::Para;
                        if (q == "text:h") kind = Attr(t.attrs, "text:outline-level") == "1" ? Block::Heading : Block::Sub;
                    }
                } else if (depth > 0 && --depth == 0) {
                    d.Add(kind, para);
                }
            } else if (depth > 0) {
                if (q == "text:tab") para += '\t';
                else if (q == "text:line-break") para += '\n';
                else if (q == "text:s") {
                    std::string c = Attr(t.attrs, "text:c");
                    para.append(size_t(std::clamp(c.empty() ? 1 : atoi(c.c_str()), 1, 200)), ' ');
                }
            }
        } else if (depth > 0) {
            if (k == 2) AppendText(para, text); else para.append(text);
        }
    }
}

// ---------------------------------------------------------------- previewer
bool IsNumber(const std::wstring& s) {
    if (s.empty() || s.size() > 30) return false;
    for (wchar_t c : s)
        if (!(iswdigit(c) || c == L'.' || c == L'-' || c == L'E' || c == L'e' || c == L'+')) return false;
    return iswdigit(s[0]) || s[0] == L'-' || s[0] == L'.';
}

class OfficePreviewer final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        float s = host.Scale();
        bool wide = ExtIn(f.ext, {L"xlsx", L"xlsm", L"pptx", L"pptm", L"ppsx"});
        host.SetContentSize(int((wide ? 1040 : 900) * s), int((wide ? 760 : 1000) * s));
        file_ = f;
        LoadSheet(0, true);
    }

    void LoadSheet(size_t sheet, bool first) {
        loading_ = true;
        auto doc = std::make_shared<Doc>();
        auto err = std::make_shared<std::wstring>();
        Async(
            [doc, err, fi = file_, sheet] {
                zip::Archive z;
                if (!z.Open(fi.path, 100000, err.get())) return;
                const std::wstring& e = fi.ext;
                if (ExtIn(e, {L"docx", L"docm", L"dotx", L"dotm"})) {
                    ParseDocx(z, *doc);
                    doc->status = L"Word document";
                } else if (ExtIn(e, {L"xlsx", L"xlsm", L"xltx"})) {
                    ParseXlsx(z, *doc, sheet);
                } else if (ExtIn(e, {L"pptx", L"pptm", L"ppsx", L"potx"})) {
                    ParsePptx(z, *doc);
                } else {
                    ParseOdt(z, *doc);
                    doc->status = L"OpenDocument text";
                }
                if (doc->blocks.empty() && doc->tables.empty()) *err = L"no text found in document";
                else doc->info = fil::ReadOfficeInfo(fi.path);   // properties for the info panel (two small parts)
            },
            [this, doc, err, first] {
                loading_ = false;
                if (doc->blocks.empty()) {
                    if (first) host.Fail(err->empty() ? L"not an Office document" : *err);
                    else host.SetStatus(L"Could not read that worksheet");
                    return;
                }
                lay_.clear();
                layoutW_ = -1;
                scroll_.y = 0;
                dragging_ = false;
                anchor_ = focus_ = {};
                doc_ = std::move(*doc);
                host.SetStatus(doc_.status + L"  ·  text only" + (doc_.truncated ? L" (truncated)" : L""));
                if (first) SetReady();
                else host.Invalidate();
            });
    }

    void BuildInfo(std::vector<InfoSection>& out) override { out.insert(out.end(), doc_.info.begin(), doc_.info.end()); }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!ui_.Ensure(host, dc)) return;
        const Theme& th = host.GetTheme();
        float W = rc.right - rc.left;
        if (W != layoutW_) Layout(W);
        scroll_.view = rc.bottom - rc.top;
        scroll_.content = contentH_;
        scroll_.Clamp();
        float oy = rc.top - scroll_.y;
        Pos a, z;
        bool sel = SelRange(a, z);
        for (size_t li = 0; li < lay_.size(); ++li) {
            auto& b = lay_[li];
            float y = oy + b.y;
            if (y > rc.bottom || y + b.h < rc.top) continue;
            const Block& blk = doc_.blocks[b.block];
            if (sel && li >= a.lay && li <= z.lay) DrawSelection(dc, li, a, z, b.x, y, th);
            if (blk.kind == Block::Rule) {
                ui_.br->SetColor(th.border);
                dc->DrawLine(D2D1::Point2F(b.x, y + b.h / 2), D2D1::Point2F(b.x + b.w, y + b.h / 2), ui_.br.Get(), 1.f);
            } else if (blk.kind == Block::Grid) {
                DrawTable(dc, doc_.tables[size_t(blk.table)], b, y, rc, th);
            } else if (b.tl) {
                ui_.br->SetColor(blk.kind == Block::Label ? th.textDim : th.text);
                dc->DrawTextLayout(D2D1::Point2F(b.x, y), b.tl.Get(), ui_.br.Get());
            }
        }
        scroll_.DrawBar(dc, rc, ui_.br.Get(), th);
    }

    // ---- selection: drag to select across paragraphs (tables select as a whole), double-click
    // selects a word, Ctrl+C / Ctrl+A, right-click menu Copy / Select all.
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        switch (msg) {
        case WM_MOUSEWHEEL:
            if (scroll_.Wheel(wp)) {
                if (dragging_) focus_ = HitPos(pt, false);
                host.Invalidate();
            }
            return true;
        case WM_LBUTTONDOWN:
            if (GetKeyState(VK_SHIFT) < 0 && HasSelection()) focus_ = HitPos(pt, false);
            else anchor_ = focus_ = HitPos(pt, true);
            dragging_ = true;
            host.Invalidate();
            return true;
        case WM_MOUSEMOVE:
            if (!dragging_ || !(wp & MK_LBUTTON)) { dragging_ = false; return false; }
            // Auto-scroll while dragging past the top / bottom edge.
            if (pt.y < 0) scroll_.y += pt.y * 0.5f;
            else if (pt.y > scroll_.view) scroll_.y += (pt.y - scroll_.view) * 0.5f;
            scroll_.Clamp();
            focus_ = HitPos(pt, false);
            host.Invalidate();
            return true;
        case WM_LBUTTONUP:
            if (dragging_) { focus_ = HitPos(pt, false); dragging_ = false; host.Invalidate(); }
            return true;
        case WM_LBUTTONDBLCLK: {
            Pos p = HitPos(pt, true);
            if (p.lay >= lay_.size() || !lay_[p.lay].tl || !OverText(pt)) return false;   // margins: host fullscreen
            const std::wstring& t = doc_.blocks[lay_[p.lay].block].text;
            UINT32 s0 = std::min<UINT32>(p.ch, UINT32(t.size())), e = s0;
            auto word = [](wchar_t c) { return iswalnum(c) || c == L'_' || c == L'\'' || c > 0x2000; };
            if (s0 < t.size() && !word(t[s0]) && s0 > 0 && word(t[s0 - 1])) e = --s0;
            while (s0 > 0 && word(t[s0 - 1])) --s0;
            while (e < t.size() && word(t[e])) ++e;
            if (e == s0 && e < t.size()) ++e;
            anchor_ = {p.lay, s0};
            focus_ = {p.lay, e};
            dragging_ = false;
            host.Invalidate();
            return true;
        }
        }
        return false;
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override { return OverText(pt) ? LoadCursorW(nullptr, IDC_IBEAM) : nullptr; }
    bool OnKey(UINT vk, bool ctrl, bool) override {
        if (ctrl && vk == 'C') { CopySelection(); return true; }
        if (ctrl && vk == 'A') { SelectAll(); return true; }
        if (scroll_.Key(vk, ctrl)) { host.Invalidate(); return true; }
        return false;
    }
    enum : UINT { kMiCopy = 1, kMiSelectAll, kSheet = 100 };
    void BuildMenu(Menu& m) override {
        if (doc_.sheets.size() > 1) {
            auto& sub = m.Sub(L"Worksheet", !loading_);
            for (UINT i = 0; i < doc_.sheets.size(); ++i)
                sub.Radio(kSheet + i, doc_.sheets[i], i == doc_.sheet);
            m.Separator();
        }
        m.Add(kMiCopy, L"Copy", L"Ctrl+C", HasSelection());
        m.Add(kMiSelectAll, L"Select all", L"Ctrl+A");
    }
    void OnMenu(UINT id) override {
        if (id == kMiCopy) CopySelection();
        else if (id == kMiSelectAll) SelectAll();
        else if (!loading_ && id >= kSheet && id - kSheet < doc_.sheets.size() && id - kSheet != doc_.sheet) {
            host.SetStatus(L"Loading worksheet...");
            LoadSheet(id - kSheet, false);
        }
    }
    void OnDeviceLost() override { ui_.DropDevice(); }
    void Close() override {
        lay_.clear();
        doc_ = Doc{};
    }

private:
    struct Pos {
        size_t lay = 0;
        UINT32 ch = 0;
        bool operator<(const Pos& o) const { return lay != o.lay ? lay < o.lay : ch < o.ch; }
        bool operator==(const Pos& o) const { return lay == o.lay && ch == o.ch; }
    };
    // Selectable length of a laid block: text chars; a table counts as one unit; rules as nothing.
    UINT32 Len(size_t li) const {
        const Block& b = doc_.blocks[lay_[li].block];
        return b.kind == Block::Grid ? 1u : lay_[li].tl ? UINT32(b.text.size()) : 0u;
    }
    bool SelRange(Pos& a, Pos& z) const {
        if (anchor_ == focus_ || lay_.empty()) return false;
        a = std::min(anchor_, focus_);
        z = std::max(anchor_, focus_);
        if (z.lay >= lay_.size()) { z.lay = lay_.size() - 1; z.ch = Len(z.lay); }
        return a < z;
    }
    bool HasSelection() const { Pos a, z; return SelRange(a, z); }
    bool OverText(D2D1_POINT_2F pt) const {
        float cy = pt.y + scroll_.y;
        for (auto& l : lay_)
            if (l.tl && cy >= l.y && cy < l.y + l.h && pt.x >= l.x - 4 && pt.x < l.x + l.w + 4) return true;
        return false;
    }
    // Content position under a point (view DIPs). Tables: the anchor sits before them and the
    // moving end past them (when dragging downwards), so dragging across a table selects it whole.
    Pos HitPos(D2D1_POINT_2F pt, bool anchor) const {
        if (lay_.empty()) return {};
        float cy = pt.y + scroll_.y;
        if (cy < lay_[0].y) return {0, 0};
        size_t i = 0;
        while (i + 1 < lay_.size() && lay_[i + 1].y <= cy) ++i;
        const Laid& l = lay_[i];
        if (!l.tl) {
            if (anchor) return {i, 0};
            return {i, anchor_.lay <= i ? Len(i) : 0u};
        }
        if (cy >= l.y + l.h) return {i, Len(i)};
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS m{};
        l.tl->HitTestPoint(pt.x - l.x, cy - l.y, &trailing, &inside, &m);
        return {i, std::min(Len(i), m.textPosition + (trailing ? m.length : 0))};
    }
    void SelectAll() {
        if (lay_.empty()) return;
        anchor_ = {0, 0};
        focus_ = {lay_.size() - 1, Len(lay_.size() - 1)};
        host.Invalidate();
    }
    void CopySelection() {
        Pos a, z;
        if (!SelRange(a, z)) return;
        std::wstring out;
        for (size_t li = a.lay; li <= z.lay; ++li) {
            const Block& b = doc_.blocks[lay_[li].block];
            UINT32 from = li == a.lay ? a.ch : 0, to = li == z.lay ? z.ch : Len(li);
            if (to <= from) continue;
            if (!out.empty()) out += L"\r\n";
            if (b.kind == Block::Grid) {   // tables as TSV (pastes into Excel as cells)
                const Table& t = doc_.tables[size_t(b.table)];
                for (size_t r = 0; r < t.rows.size(); ++r) {
                    for (size_t c = 0; c < t.rows[r].size(); ++c) out += (c ? L"\t" : L"") + t.rows[r][c];
                    if (r + 1 < t.rows.size()) out += L"\r\n";
                }
            } else {
                out += b.text.substr(from, to - from);
            }
        }
        if (!out.empty()) fil::CopyText(host.Window(), out);
    }
    void DrawSelection(ID2D1DeviceContext* dc, size_t li, const Pos& a, const Pos& z, float x, float y, const Theme& th) {
        UINT32 from = li == a.lay ? a.ch : 0, to = li == z.lay ? z.ch : Len(li);
        if (to <= from) return;
        D2D1_COLOR_F c = th.accent;
        c.a = th.dark ? 0.38f : 0.3f;
        ui_.br->SetColor(c);
        const Laid& l = lay_[li];
        if (!l.tl) {   // whole table
            dc->FillRectangle(D2D1::RectF(l.x, y, l.x + l.w, y + l.h), ui_.br.Get());
            return;
        }
        UINT32 n = 0;
        l.tl->HitTestTextRange(from, to - from, 0, 0, nullptr, 0, &n);
        if (!n) return;
        std::vector<DWRITE_HIT_TEST_METRICS> ms(n);
        if (FAILED(l.tl->HitTestTextRange(from, to - from, 0, 0, ms.data(), n, &n))) return;
        for (UINT32 k = 0; k < n; ++k)
            dc->FillRectangle(D2D1::RectF(x + ms[k].left, y + ms[k].top, x + ms[k].left + std::max(ms[k].width, 3.f),
                                          y + ms[k].top + ms[k].height), ui_.br.Get());
    }

    struct Laid {
        size_t block;
        ComPtr<IDWriteTextLayout> tl;
        float x, y, w, h;
        std::vector<float> colX;   // grids: column edges
    };

    void EnsureFormats() {
        if (fTitle_) return;
        const Theme& th = host.GetTheme();
        fTitle_ = fil::MakeFormat(host, th.uiFont, ui::Tok::Title, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        fH1_ = fil::MakeFormat(host, th.uiFont, 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        fH2_ = fil::MakeFormat(host, th.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        fLabel_ = fil::MakeFormat(host, th.uiFont, ui::Tok::Caption, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        fBody_ = fil::MakeFormat(host, th.uiFont, 14.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        if (fBody_) fBody_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, 1.25f, 1.f);
        fCellNum_ = fil::MakeFormat(host, th.uiFont, 13.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, false);
        if (fCellNum_) fCellNum_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fCell_ = fil::MakeFormat(host, th.uiFont, 13.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
        if (fCell_) fCell_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fHead_ = fil::MakeFormat(host, th.uiFont, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false);
        if (fHead_) fHead_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    void Layout(float W) {
        EnsureFormats();
        layoutW_ = W;
        lay_.clear();
        float m = W > 700 ? 40.f : 18.f;
        // Workbooks are left-aligned with their grid; documents get a centered reading column.
        bool sheet = std::any_of(doc_.tables.begin(), doc_.tables.end(), [](const Table& t) { return t.sheet; });
        float colW = std::min(W - 2 * m, 760.f), x = sheet ? m : std::max(m, (W - colW) / 2);
        float y = 28;
        for (size_t i = 0; i < doc_.blocks.size(); ++i) {
            const Block& b = doc_.blocks[i];
            Laid l{i, nullptr, x, y, colW, 0, {}};
            IDWriteTextFormat* f = nullptr;
            float before = 0, after = 10;
            switch (b.kind) {
            case Block::Title: f = fTitle_.Get(); after = 16; break;
            case Block::Heading: f = fH1_.Get(); before = 14; after = 8; break;
            case Block::Sub: f = fH2_.Get(); before = 8; after = 6; break;
            case Block::Label: f = fLabel_.Get(); before = 4; after = 4; break;
            case Block::Para: f = fBody_.Get(); break;
            case Block::Rule: l.h = 24; break;
            case Block::Grid: {
                const Table& t = doc_.tables[size_t(b.table)];
                // Spreadsheets use the full width; document tables sit in the text column.
                float gx = t.sheet ? m : x, avail = t.sheet ? W - 2 * m : colW;
                float numW = t.sheet ? 44.f : 0.f;
                l.colX.push_back(gx);
                l.colX.push_back(gx + numW);
                for (size_t c = 0; c < t.cols; ++c) {
                    size_t chars = 1;
                    for (size_t r = 0; r < t.rows.size() && r < 200; ++r)
                        if (c < t.rows[r].size()) chars = std::max(chars, t.rows[r][c].size());
                    float w = std::clamp(chars * 7.2f + 16.f, t.sheet ? 64.f : 80.f, 280.f);
                    if (!t.sheet) w = std::min(w, std::max(80.f, avail / std::max<size_t>(1, t.cols)));
                    l.colX.push_back(l.colX.back() + w);
                }
                l.x = gx;
                l.w = std::min(avail, l.colX.back() - gx);
                l.h = (t.rows.size() + (t.sheet ? 1 : 0)) * 24.f;
                after = 16;
                break;
            }
            }
            if (f) {
                if (FAILED(host.DWrite()->CreateTextLayout(b.text.c_str(), UINT32(b.text.size()), f, colW, 100000.f, &l.tl)))
                    continue;
                DWRITE_TEXT_METRICS tm{};
                l.tl->GetMetrics(&tm);
                l.h = tm.height;
            }
            if (i) y += before;
            l.y = y;
            y += l.h + after;
            lay_.push_back(std::move(l));
        }
        if (doc_.truncated) contentH_ = y + 40; else contentH_ = y + 28;
    }

    void DrawTable(ID2D1DeviceContext* dc, const Table& t, const Laid& l, float y0, const D2D1_RECT_F& rc, const Theme& th) {
        const float rh = 24;
        float right = std::min(l.colX.back(), rc.right - 8);
        size_t hdr = t.sheet ? 1 : 0;
        size_t n = t.rows.size() + hdr;
        size_t first = size_t(std::max(0.f, (rc.top - y0) / rh));
        D2D1_COLOR_F headBg = th.panel;
        for (size_t r = first; r < n; ++r) {
            float y = y0 + r * rh;
            if (y > rc.bottom) break;
            bool isHead = t.sheet && r == 0;
            if (t.sheet) {   // spreadsheet chrome: header row + row-number column
                ui_.br->SetColor(headBg);
                if (isHead) dc->FillRectangle(D2D1::RectF(l.colX[0], y, right, y + rh), ui_.br.Get());
                dc->FillRectangle(D2D1::RectF(l.colX[0], y, l.colX[1], y + rh), ui_.br.Get());
            }
            if (t.sheet) {
                std::wstring num = isHead ? L"" : std::to_wstring(r);
                fil::DrawStr(dc, num, fHead_.Get(), D2D1::RectF(l.colX[0], y, l.colX[1], y + rh), ui_.br.Get(), th.textDim);
            }
            for (size_t c = 0; c < t.cols; ++c) {
                float x0 = l.colX[c + 1], x1 = l.colX[c + 2];
                if (x0 > right) break;
                D2D1_RECT_F cr = D2D1::RectF(x0 + 6, y, std::min(x1, right) - 6, y + rh);
                if (isHead) {
                    fil::DrawStr(dc, ColName(c), fHead_.Get(), D2D1::RectF(x0, y, std::min(x1, right), y + rh), ui_.br.Get(), th.textDim);
                    continue;
                }
                const auto& row = t.rows[r - hdr];
                if (c < row.size() && !row[c].empty())
                    fil::DrawStr(dc, row[c], IsNumber(row[c]) ? fCellNum_.Get() : fCell_.Get(), cr, ui_.br.Get(), th.text);
            }
            ui_.br->SetColor(th.border);
            dc->DrawLine(D2D1::Point2F(l.colX[0], y + rh - 0.5f), D2D1::Point2F(right, y + rh - 0.5f), ui_.br.Get(), 1.f);
        }
        // Column lines.
        float top = std::max(y0, rc.top), bottom = std::min(y0 + n * rh, rc.bottom);
        if (bottom > top) {
            ui_.br->SetColor(th.border);
            for (size_t c = 1; c < l.colX.size(); ++c) {
                if (l.colX[c] > right) break;
                dc->DrawLine(D2D1::Point2F(l.colX[c] - 0.5f, top), D2D1::Point2F(l.colX[c] - 0.5f, bottom), ui_.br.Get(), 1.f);
            }
            if (!t.sheet) {
                dc->DrawLine(D2D1::Point2F(l.colX[0], top), D2D1::Point2F(l.colX[0], bottom), ui_.br.Get(), 1.f);
                if (y0 >= rc.top) dc->DrawLine(D2D1::Point2F(l.colX[0], y0), D2D1::Point2F(right, y0), ui_.br.Get(), 1.f);
            }
        }
    }

    Doc doc_;
    FileInfo file_;
    bool loading_ = false;
    std::vector<Laid> lay_;
    float layoutW_ = -1, contentH_ = 0;
    ComPtr<IDWriteTextFormat> fTitle_, fH1_, fH2_, fLabel_, fBody_, fCell_, fCellNum_, fHead_;
    fil::Ui ui_;
    fil::Scroller scroll_;
    Pos anchor_, focus_;
    bool dragging_ = false;
};

} // namespace

// ---------------------------------------------------------------- 2.2 document properties (info panel)
namespace {
std::wstring XmlDecode(std::string_view s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { o += s[i]; continue; }
        size_t e = s.find(';', i);
        if (e == std::string_view::npos || e - i > 8) { o += '&'; continue; }
        std::string_view ent = s.substr(i + 1, e - i - 1);
        if (ent == "amp") o += '&'; else if (ent == "lt") o += '<'; else if (ent == "gt") o += '>';
        else if (ent == "quot") o += '"'; else if (ent == "apos") o += '\'';
        else if (!ent.empty() && ent[0] == '#') {
            unsigned cp = ent.size() > 1 && ent[1] == 'x' ? (unsigned)strtoul(std::string(ent.substr(2)).c_str(), nullptr, 16)
                                                          : (unsigned)strtoul(std::string(ent.substr(1)).c_str(), nullptr, 10);
            if (cp < 0x80) o += char(cp);
            else if (cp < 0x800) { o += char(0xC0 | (cp >> 6)); o += char(0x80 | (cp & 0x3F)); }
            else { o += char(0xE0 | (cp >> 12)); o += char(0x80 | ((cp >> 6) & 0x3F)); o += char(0x80 | (cp & 0x3F)); }
        }
        i = e;
    }
    return Utf8ToWide(o.c_str());
}
// Text of the first <tag ...>text</tag> (tag with its prefix, e.g. "dc:creator").
std::wstring TagValue(const std::string& x, const char* tag) {
    std::string open = std::string("<") + tag;
    for (size_t p = x.find(open); p != std::string::npos; p = x.find(open, p + 1)) {
        char c = p + open.size() < x.size() ? x[p + open.size()] : 0;
        if (c != '>' && c != ' ' && c != '/') continue;
        size_t gt = x.find('>', p);
        if (gt == std::string::npos || x[gt - 1] == '/') return L"";
        size_t end = x.find(std::string("</") + tag, gt);
        if (end == std::string::npos) return L"";
        std::wstring v = XmlDecode(std::string_view(x).substr(gt + 1, end - gt - 1));
        while (!v.empty() && iswspace(v.back())) v.pop_back();
        return v;
    }
    return L"";
}
std::wstring AttrValue(const std::string& x, const char* tag, const char* attr) {
    size_t p = x.find(std::string("<") + tag);
    if (p == std::string::npos) return L"";
    size_t gt = x.find('>', p);
    std::string a = std::string(" ") + attr + "=\"";
    size_t q = x.find(a, p);
    if (q == std::string::npos || q > gt) return L"";
    size_t e = x.find('"', q + a.size());
    return e == std::string::npos ? L"" : XmlDecode(std::string_view(x).substr(q + a.size(), e - q - a.size()));
}
std::wstring IsoDate(std::wstring d) {   // "2024-05-01T10:20:30Z" -> "2024-05-01 10:20:30 UTC"
    if (d.size() >= 19 && d[10] == L'T') {
        std::wstring o = d.substr(0, 10) + L" " + d.substr(11, 8);
        if (d.back() == L'Z') o += L" UTC";
        return o;
    }
    return d;
}
std::wstring Minutes(const std::wstring& m) {
    long v = wcstol(m.c_str(), nullptr, 10);
    if (v <= 0) return m.empty() ? L"" : L"Under a minute";
    return v < 60 ? Format(L"%ld min", v) : Format(L"%ld h %ld min", v / 60, v % 60);
}
std::wstring OdfDuration(const std::wstring& d) {   // "PT1H2M3S"
    int h = 0, m = 0, s = 0;
    if (swscanf_s(d.c_str(), L"PT%dH%dM%dS", &h, &m, &s) == 3 || swscanf_s(d.c_str(), L"P0DT%dH%dM%dS", &h, &m, &s) == 3)
        return h ? Format(L"%d h %d min", h, m) : Format(L"%d min %d s", m, s);
    return d;
}
} // namespace

bool fil::IsOfficeZip(const std::wstring& ext) {
    return ExtIn(ext, {L"docx", L"docm", L"dotx", L"dotm", L"xlsx", L"xlsm", L"xltx", L"pptx", L"pptm", L"ppsx", L"potx",
                       L"odt", L"ods", L"odp", L"odg", L"ott"});
}

std::vector<InfoSection> fil::ReadOfficeInfo(const std::wstring& path) {
    std::vector<InfoSection> out;
    zip::Archive z;
    if (!z.Open(path, 100000)) return out;
    auto part = [&](const wchar_t* name) {
        std::string s;
        if (const zip::Entry* e = z.Find(name)) z.Extract(*e, s, 1u << 20);
        return s;
    };
    InfoSection d{L"Document", {}}, a{L"Document details", {}, true};
    auto add = [](InfoSection& s, const wchar_t* k, const std::wstring& v) { if (!v.empty()) s.rows.push_back({k, v}); };
    std::string core = part(L"docProps/core.xml"), app = part(L"docProps/app.xml");
    if (!core.empty() || !app.empty()) {
        add(d, L"Title", TagValue(core, "dc:title"));
        add(d, L"Subject", TagValue(core, "dc:subject"));
        add(d, L"Author", TagValue(core, "dc:creator"));
        add(d, L"Last saved by", TagValue(core, "cp:lastModifiedBy"));
        add(d, L"Created", IsoDate(TagValue(core, "dcterms:created")));
        add(d, L"Modified", IsoDate(TagValue(core, "dcterms:modified")));
        std::wstring appName = TagValue(app, "Application"), ver = TagValue(app, "AppVersion");
        add(d, L"Application", appName + (ver.empty() ? L"" : L" (version " + ver + L")"));
        add(a, L"Revision", TagValue(core, "cp:revision"));
        add(a, L"Total editing time", Minutes(TagValue(app, "TotalTime")));
        add(a, L"Last printed", IsoDate(TagValue(core, "cp:lastPrinted")));
        add(a, L"Keywords", TagValue(core, "cp:keywords"));
        add(a, L"Category", TagValue(core, "cp:category"));
        add(a, L"Status", TagValue(core, "cp:contentStatus"));
        add(a, L"Template", TagValue(app, "Template"));
        add(a, L"Company", TagValue(app, "Company"));
        add(a, L"Manager", TagValue(app, "Manager"));
        for (auto [tag, key] : {std::pair{"Pages", L"Pages"}, {"Words", L"Words"}, {"Characters", L"Characters"},
                                {"CharactersWithSpaces", L"Characters with spaces"}, {"Lines", L"Lines"}, {"Paragraphs", L"Paragraphs"},
                                {"Slides", L"Slides"}, {"Notes", L"Slides with notes"}, {"HiddenSlides", L"Hidden slides"},
                                {"MMClips", L"Media clips"}})
            add(a, key, TagValue(app, tag));
        std::wstring sec = TagValue(app, "DocSecurity");
        if (!sec.empty() && sec != L"0")
            add(a, L"Security", sec == L"1" ? L"Password protected" : sec == L"2" ? L"Recommended read-only" : sec == L"4" ? L"Read-only (enforced)" : sec);
        if (z.Find(L"word/vbaProject.bin") || z.Find(L"xl/vbaProject.bin") || z.Find(L"ppt/vbaProject.bin")) add(a, L"Macros", L"Yes (VBA project)");
        if (z.Find(L"customXml/item1.xml")) add(a, L"Custom XML", L"Yes");
        add(a, L"Parts in the package", Format(L"%zu", z.Entries().size()));
    } else {
        std::string meta = part(L"meta.xml");
        if (meta.empty()) return out;
        add(d, L"Title", TagValue(meta, "dc:title"));
        add(d, L"Author", TagValue(meta, "meta:initial-creator"));
        add(d, L"Last saved by", TagValue(meta, "dc:creator"));
        add(d, L"Created", IsoDate(TagValue(meta, "meta:creation-date")));
        add(d, L"Modified", IsoDate(TagValue(meta, "dc:date")));
        add(d, L"Application", TagValue(meta, "meta:generator"));
        add(a, L"Revision", TagValue(meta, "meta:editing-cycles"));
        add(a, L"Total editing time", OdfDuration(TagValue(meta, "meta:editing-duration")));
        for (auto [attr, key] : {std::pair{"meta:page-count", L"Pages"}, {"meta:word-count", L"Words"}, {"meta:character-count", L"Characters"},
                                 {"meta:paragraph-count", L"Paragraphs"}, {"meta:table-count", L"Tables"}, {"meta:image-count", L"Images"},
                                 {"meta:cell-count", L"Cells"}, {"meta:object-count", L"Objects"}})
            add(a, key, AttrValue(meta, "meta:document-statistic", attr));
        add(a, L"Parts in the package", Format(L"%zu", z.Entries().size()));
    }
    if (!d.rows.empty()) out.push_back(std::move(d));
    if (!a.rows.empty()) out.push_back(std::move(a));
    return out;
}

void RegisterOfficePreviewer() {
    PreviewerDesc d{L"files.office", kPrioHandler - 5,
                    [](const FileInfo& f) {
                        return !f.isDir && ExtIn(f.ext, {L"docx", L"docm", L"dotx", L"dotm", L"xlsx", L"xlsm", L"xltx",
                                                         L"pptx", L"pptm", L"ppsx", L"potx", L"odt"});
                    },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<OfficePreviewer>(h); }};
    d.category = L"Office";
    d.exts = L"docx docm dotx dotm xlsx xlsm xltx pptx pptm ppsx potx odt";
    d.about = L"Pluto reads modern Word, Excel, PowerPoint and OpenDocument text files directly. "
              L"See headings, paragraphs, tables, worksheets as grids and each "
              L"slide's text, extracted natively from the file - nothing is launched. Drag to select text, double-click "
              L"a word, Ctrl+C or right-click to copy.";
    AddPreviewer(d);
}

} // namespace glimpse
