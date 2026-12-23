// Pluto "files" module - OpenDocument styles and text (see fil_odf.h), and the reader of odt.
#include "fil_odf.h"

namespace glimpse::fil::odf {
namespace {
constexpr size_t kChars = 4000000, kBlocks = 120000;
}

float Length(const std::string& v, float missing) {
    char* e = nullptr;
    const double n = strtod(v.c_str(), &e);
    if (e == v.c_str()) return missing;
    const std::string u(e);
    const double k = u == "cm" ? 96 / 2.54 : u == "mm" ? 96 / 25.4 : u == "in" || u == "inch" ? 96 : u == "pt" ? 96 / 72.0 : u == "pc" ? 16 : u == "px" ? 1 : 0;
    return k ? float(std::clamp(n * k, -20000.0, 20000.0)) : missing;
}
uint32_t Color(const std::string& v) { return v.size() == 7 && v[0] == '#' ? uint32_t(strtoul(v.c_str() + 1, nullptr, 16)) : kNone; }
Border Line(const std::string& v) {
    Border b;
    if (v.empty()) return b;
    b.set = true;
    if (v == "none" || v == "hidden") return b;
    const size_t c = v.find('#');
    b.color = c == std::string::npos ? 0 : Color(v.substr(c, 7));
    b.width = Length(v.substr(0, v.find(' ')), 1);
    if (b.width <= 0) b.color = kNone;
    return b;
}
std::wstring Count(int n, const std::string& f) {
    if (f == "a" || f == "A") return std::wstring(size_t(std::max(0, (n - 1) / 26) % 20 + 1), wchar_t((f[0] == 'a' ? L'a' : L'A') + std::max(0, n - 1) % 26));
    if (f == "i" || f == "I") {
        static const std::pair<int, const wchar_t*> r[] = {{1000, L"m"}, {900, L"cm"}, {500, L"d"}, {400, L"cd"}, {100, L"c"}, {90, L"xc"}, {50, L"l"}, {40, L"xl"}, {10, L"x"}, {9, L"ix"}, {5, L"v"}, {4, L"iv"}, {1, L"i"}};
        std::wstring s;
        for (int left = std::clamp(n, 0, 9999); auto& x : r) while (left >= x.first) { s += x.second; left -= x.first; }
        if (f[0] == 'I') for (auto& c : s) c = page::Upper(c);
        return s;
    }
    return f.empty() ? std::wstring() : std::to_wstring(n);
}

// ---------------------------------------------------------------- styles
bool Document::Open(std::string_view kind) {
    std::string xml;
    if (!p_.Read(L"content.xml", xml, 192u << 20, &cut)) return false;
    content_ = std::make_unique<Tree>(std::move(xml));
    if (p_.Read(L"styles.xml", xml)) { styles_ = std::make_unique<Tree>(std::move(xml)); Collect(*styles_); }
    Collect(*content_);
    const uint32_t b = content_->Kid(content_->Root(), "body");
    for (uint32_t k = b ? (*content_)[b].kid : 0; k; k = (*content_)[k].next) if (!content_->Name(k).empty() && (kind.empty() || content_->Name(k) == kind)) { body_ = k; break; }
    return body_ != 0;
}
void Document::Collect(const Tree& t) {
    for (uint32_t s = t[t.Root()].kid; s; s = t[s].next) {
        const auto part = t.Name(s);
        if (part == "font-face-decls") for (uint32_t k = t[s].kid; k; k = t[k].next) { auto f = Wide(t.At(k, "svg:font-family")); std::erase(f, L'\''); if (const size_t c = f.find(L','); c != std::wstring::npos) f.resize(c); fonts_[t.At(k, "style:name")] = f; }
        if (part != "styles" && part != "automatic-styles" && part != "master-styles") continue;
        for (uint32_t k = t[s].kid; k; k = t[k].next) {
            const auto n = t.Name(k);
            if (n.empty()) continue;
            if (n == "default-style") { defaults_[t.At(k, "style:family")] = {&t, k}; continue; }
            auto name = t.At(k, "style:name");
            if (name.empty()) name = t.At(k, "draw:name");
            if (n == "style") named_[t.At(k, "style:family") + "/" + name] = {&t, k};
            else named_["<" + std::string(n) + "/" + name] = {&t, k};
        }
    }
}
std::vector<Ref> Document::Chain(std::string_view family, const std::string& name, bool fallback) const {
    std::vector<Ref> v;
    const std::string f(family);
    for (std::string i = name; !i.empty() && v.size() < 20;) {
        const auto it = named_.find(f + "/" + i);
        if (it == named_.end()) break;
        v.insert(v.begin(), it->second);
        i = it->second.t->At(it->second.n, "style:parent-style-name");
    }
    if (fallback) if (const auto d = defaults_.find(f); d != defaults_.end()) v.insert(v.begin(), d->second);
    return v;
}
std::string Document::Prop(const std::vector<Ref>& chain, std::string_view element, std::string_view attr) const {
    for (size_t i = chain.size(); i-- > 0;) if (const uint32_t e = chain[i].t->Kid(chain[i].n, element)) if (auto v = chain[i].t->At(e, attr); !v.empty()) return v;
    return {};
}
Ref Document::Named(std::string_view element, const std::string& name) const { const auto i = named_.find("<" + std::string(element) + "/" + name); return i == named_.end() ? Ref{} : i->second; }
Ref Document::ListLevel(const std::string& list, int level) const {
    const Ref l = Named("list-style", list);
    if (l) for (uint32_t k = (*l.t)[l.n].kid; k; k = (*l.t)[k].next) if (atoi(l.t->At(k, "text:level").c_str()) == level) return {l.t, k};
    return {};
}
std::wstring Document::FontOf(const std::string& name) const { const auto i = fonts_.find(name); return i == fonts_.end() ? Wide(name) : i->second; }

void Document::Chars(const std::vector<Ref>& chain, Look& l) const {
    for (auto& r : chain) {
        const uint32_t e = r.n ? r.t->Kid(r.n, "text-properties") : 0;
        if (!e) continue;
        auto at = [&](const char* a) { return r.t->At(e, a); };
        if (const auto v = at("fo:color"); !v.empty()) l.color = Color(v);
        if (at("style:use-window-font-color") == "true") l.color = kNone;
        if (const auto v = at("fo:background-color"); !v.empty()) l.back = Color(v);
        if (const auto v = at("fo:font-size"); !v.empty()) { if (v.back() == '%') l.size *= float(std::clamp(Num(v) / 100, 0.1, 5.0)); else if (const float s = Length(v); s > 0) l.size = std::clamp(s * 72 / 96, 1.f, 800.f); }
        if (const auto v = at("fo:font-weight"); !v.empty()) l.bold = v == "bold" || atoi(v.c_str()) >= 600;
        if (const auto v = at("fo:font-style"); !v.empty()) l.italic = v != "normal";
        if (const auto v = at("style:text-underline-style"); !v.empty()) l.underline = v != "none";
        if (const auto v = at("style:text-line-through-style"); !v.empty()) l.strike = v != "none";
        if (const auto v = at("fo:text-transform"); !v.empty()) l.caps = v == "uppercase";
        if (const auto v = at("text:display"); !v.empty()) l.hidden = v == "none";
        if (const auto v = at("style:text-position"); !v.empty()) l.script = v.rfind("super", 0) == 0 ? 1 : v.rfind("sub", 0) == 0 ? -1 : atoi(v.c_str()) > 0 ? 1 : atoi(v.c_str()) < 0 ? -1 : 0;
        if (const auto v = at("style:font-name"); !v.empty()) l.font = FontOf(v);
        else if (auto w = Wide(at("fo:font-family")); !w.empty()) { std::erase(w, L'\''); l.font = w; }
    }
}
void Document::Para(const std::vector<Ref>& chain, Block& b) const {
    for (auto& r : chain) {
        const uint32_t e = r.n ? r.t->Kid(r.n, "paragraph-properties") : 0;
        if (!e) continue;
        auto at = [&](const char* a) { return r.t->At(e, a); };
        if (const auto v = at("fo:text-align"); !v.empty()) b.align = v == "center" ? 1 : v == "end" || v == "right" ? 2 : v == "justify" ? 3 : 0;
        if (const auto v = at("fo:margin"); !v.empty()) b.left = b.right = b.before = b.after = Length(v);
        b.left = Length(at("fo:margin-left"), b.left);
        b.right = Length(at("fo:margin-right"), b.right);
        b.before = Length(at("fo:margin-top"), b.before);
        b.after = Length(at("fo:margin-bottom"), b.after);
        b.first = Length(at("fo:text-indent"), b.first);
        if (const auto v = at("fo:line-height"); !v.empty()) b.line = v.back() == '%' ? float(std::clamp(Num(v) / 100, 0.5, 5.0)) : v == "normal" ? 1.f : -std::max(1.f, Length(v, 1));
        if (const auto v = at("fo:background-color"); !v.empty()) b.fill = Color(v);
        if (const auto v = at("style:writing-mode"); !v.empty() && v != "page") b.rtl = v.rfind("rl", 0) == 0;
        for (const char* a : {"fo:border", "fo:border-bottom"}) if (const auto x = Line(at(a)); x.set) b.under = x.color;
    }
}

// ---------------------------------------------------------------- text
void Writer::Put(Text& x, const Look& l, std::wstring s) {
    if (s.empty() || l.hidden) return;
    Block& b = *x.b;
    const uint32_t at = uint32_t(b.text.size());
    if (l.caps) for (auto& c : s) c = page::Upper(c);
    b.text += s;
    if (!b.runs.empty() && b.runs.back().look == l && b.runs.back().start + b.runs.back().len == at) b.runs.back().len += uint32_t(s.size());
    else b.runs.push_back({at, uint32_t(s.size()), l});
}
int Writer::Link(const std::string& to) {
    if (to.empty()) return -1;
    std::wstring w = Wide(to);
    if (const size_t p = w.find(L'|'); w[0] == L'#' && p != std::wstring::npos) w.resize(p);   // "#Chapter 1|outline"
    if (!out_.links.empty() && out_.links.back() == w) return int(out_.links.size()) - 1;
    out_.links.push_back(w);
    return int(out_.links.size()) - 1;
}
void Writer::Spans(const Tree& t, uint32_t n, Text& x, const Look& l) {
    if (++x.depth > 80) { --x.depth; return; }
    for (uint32_t k = t[n].kid; k; k = t[k].next) {
        const auto name = t.Name(k);
        if (name.empty()) {   // white space folds to one blank, as in the format
            std::string s;
            if (t[k].raw) s.assign(t[k].text); else AppendText(s, t[k].text);
            std::wstring w = Wide(s), o;
            bool blank = x.b->text.empty() || x.b->text.back() == L' ';
            for (wchar_t c : w) { if (c == L' ' || c == L'\n' || c == L'\t' || c == L'\r') { if (!blank) o += L' '; blank = true; } else { o += c == 0xFFFC || c < L' ' ? L' ' : c; blank = false; } }
            Put(x, l, std::move(o));
        }
        else if (name == "span") { Look s = l; d_.Chars(d_.Chain("text", t.At(k, "text:style-name"), false), s); Spans(t, k, x, s); }
        else if (name == "a") { Look s = l; s.link = Link(t.At(k, "xlink:href")); Spans(t, k, x, s); }
        else if (name == "s") { const auto c = t.At(k, "text:c"); Put(x, l, std::wstring(size_t(std::clamp(c.empty() ? 1 : atoi(c.c_str()), 1, 500)), L'\x00A0')); if (!x.b->text.empty()) for (size_t i = x.b->text.size(); i-- > 0 && x.b->text[i] == L'\x00A0';) x.b->text[i] = L' '; }
        else if (name == "tab") Put(x, l, L"\t");
        else if (name == "line-break") Put(x, l, L"\n");
        else if (name == "note") {
            const bool end = t.At(k, "text:note-class") == "endnote";
            std::string mark;
            if (const uint32_t c = t.Kid(k, "note-citation")) t.Words(c, mark);
            notes_.push_back({&t, t.Kid(k, "note-body")});
            marks_.push_back(mark.empty() ? std::to_wstring(marks_.size() + 1) : Wide(mark));
            (void)end;
            Look s = l;
            s.script = 1;
            Put(x, s, marks_.back());
        }
        else if (name == "bookmark" || name == "bookmark-start" || name == "reference-mark-start") out_.marks.push_back({Wide(t.At(k, "text:name")), out_.paragraphs});
        else if (name == "frame") { if (frames) Frame(t, k, x, l); }
        else if (name == "custom-shape" || name == "text-box") { if (frames && x.boxes.size() < 200) x.boxes.push_back({&t, k}); }
        else if (name == "annotation" || name == "annotation-end" || name == "tracked-changes" || name == "ruby-text" || name == "desc" || name == "title" || name == "change" || name == "forms") continue;
        else if (const auto f = fields.find(std::string(name)); f != fields.end()) Put(x, l, f->second);
        else Spans(t, k, x, l);   // fields, ruby, meta ...
    }
    --x.depth;
}
void Writer::Frame(const Tree& t, uint32_t n, Text& x, const Look& l) {
    if (const uint32_t box = t.Kid(n, "text-box")) { if (x.boxes.size() < 200) x.boxes.push_back({&t, box}); return; }
    const float w = Length(t.At(n, "svg:width")), h = Length(t.At(n, "svg:height"));
    for (uint32_t k = t[n].kid; k; k = t[k].next) {   // the first picture that can be shown; others are the same one in another format
        if (t.Name(k) != "image") continue;
        std::wstring part = Wide(t.At(k, "xlink:href"));
        if (part.rfind(L"./", 0) == 0) part.erase(0, 2);
        if (part.empty() || !p_.z.Find(part.c_str()) || (part.size() > 4 && !_wcsicmp(part.c_str() + part.size() - 4, L".svg") && t[k].next)) continue;
        if (out_.pictures.size() >= 4000) return;
        out_.pictures.push_back({part, {}});
        x.b->pictures.push_back({uint32_t(x.b->text.size()), int(out_.pictures.size()) - 1, w > 1 ? w : 320, h > 1 ? h : 200});
        Put(x, l, L"\xFFFC");
        return;
    }
    if (const uint32_t o = t.Kid(n, "object")) { Look s = l; s.italic = true; (void)o; Put(x, s, L"[Embedded object]"); }
}
void Writer::Paragraph(const Tree& t, uint32_t n, std::vector<Block>& to, int depth) {
    Block b;
    Look l = base;
    auto chain = d_.Chain("paragraph", t.At(n, "text:style-name"));
    if (!shape.empty()) { d_.Chars(shape, l); d_.Para(shape, b); chain = d_.Chain("paragraph", t.At(n, "text:style-name"), false); }
    d_.Chars(chain, l);
    d_.Para(chain, b);
    const auto lv = t.At(n, "text:outline-level");
    std::string style = chain.empty() ? std::string() : chain.back().t->At(chain.back().n, "style:name"), parent = chain.empty() ? std::string() : chain.back().t->At(chain.back().n, "style:parent-style-name");
    if (t.Name(n) == "h") b.kind = lv.empty() || lv == "1" ? Block::Heading : Block::Sub;
    else if (style == "Title" || parent == "Title") b.kind = Block::Title;
    if (t.Name(n) == "h" && !lv.empty()) out_.marks.push_back({L"", out_.paragraphs});
    Text x{&b};
    Spans(t, n, x, l);
    while (!b.text.empty() && b.text.back() == L' ') { b.text.pop_back(); if (!b.runs.empty() && --b.runs.back().len == 0) b.runs.pop_back(); }
    if (b.runs.empty()) b.runs.push_back({0, 0, l});
    if (t.Name(n) == "h" && !lv.empty()) out_.marks.back().first = b.text;   // links in a contents list say the heading itself
    out_.chars += b.text.size();
    ++out_.paragraphs;
    if (out_.chars > kChars || out_.paragraphs > kBlocks) full_ = true;
    to.push_back(std::move(b));
    for (auto [bt, bn] : x.boxes) Blocks(*bt, bn, to, depth + 1);
}
void Writer::Label(Block& b, const std::string& list, int level, const Look& l, bool count) {
    const Ref r = d_.ListLevel(list, level);
    auto& c = counts_[list];
    if (count) { const auto s = r ? r.t->At(r.n, "text:start-value") : std::string(); if (!c.count(level)) c[level] = (s.empty() ? 1 : atoi(s.c_str())) - 1; ++c[level]; for (auto i = c.upper_bound(level); i != c.end();) i = c.erase(i); }
    float left = 24.f * level, hang = -18;
    if (r) {
        if (const uint32_t p = r.t->Kid(r.n, "list-level-properties")) {
            if (const uint32_t a = r.t->Kid(p, "list-level-label-alignment")) { left = Length(r.t->At(a, "fo:margin-left"), left); hang = Length(r.t->At(a, "fo:text-indent"), hang); }
            else { const float before = Length(r.t->At(p, "text:space-before")), width = Length(r.t->At(p, "text:min-label-width"), 18); left = before + width; hang = -width; }
        }
    }
    b.left += left;
    b.first = hang;
    if (!count) { b.first = 0; return; }
    b.labelLook = l;
    b.labelLook.underline = false;
    b.labelLook.link = -1;
    if (!r) { b.label = L"\x2022"; return; }
    d_.Chars({r}, b.labelLook);
    if (r.t->Name(r.n) == "list-level-style-bullet") {
        b.label = Wide(r.t->At(r.n, "text:bullet-char"));
        for (auto& ch : b.label) if (ch >= 0xE000 && ch <= 0xF8FF) ch = 0x2022;   // symbol fonts' private places
        b.labelLook.font.clear();
    } else if (r.t->Name(r.n) == "list-level-style-number") {
        const int show = std::clamp(atoi(r.t->At(r.n, "text:display-levels").c_str()), 1, level);
        std::wstring s;
        for (int i = level - show + 1; i <= level; ++i) { const Ref q = d_.ListLevel(list, i); const auto v = c.find(i); if (!s.empty()) s += L'.'; s += Count(v == c.end() ? 1 : v->second, q ? q.t->At(q.n, "style:num-format") : "1"); }
        if (!s.empty()) b.label = Wide(r.t->At(r.n, "style:num-prefix")) + s + Wide(r.t->At(r.n, "style:num-suffix"));
    } else b.label = L"\x2022";
}
void Writer::List(const Tree& t, uint32_t n, std::vector<Block>& to, int depth, const std::string& style, int level) {
    if (depth > 40) return;
    const auto own = t.At(n, "text:style-name");
    const std::string list = own.empty() ? style : own;
    if (level == 1 && t.At(n, "text:continue-numbering") != "true" && t.At(n, "text:continue-list").empty()) counts_[list].clear();
    for (uint32_t i = t[n].kid; i && !full_; i = t[i].next) {
        const auto name = t.Name(i);
        if (name != "list-item" && name != "list-header") continue;
        if (const auto s = t.At(i, "text:start-value"); !s.empty()) counts_[list][level] = atoi(s.c_str()) - 1;
        bool first = name == "list-item";
        for (uint32_t k = t[i].kid; k; k = t[k].next) {
            const auto kn = t.Name(k);
            if (kn == "list") List(t, k, to, depth + 1, list, level + 1);
            else if (kn == "p" || kn == "h") {
                const size_t at = to.size();
                Paragraph(t, k, to, depth + 1);
                if (at < to.size()) Label(to[at], list, level, to[at].runs[0].look, first);
                first = false;
            }
        }
    }
}
void Writer::Table(const Tree& t, uint32_t n, std::vector<Block>& to, int depth) {
    page::Table tb;
    tb.pad = 4;
    std::vector<uint32_t> rows;
    // Columns and rows may be grouped; repeats are written once.
    auto walk = [&](auto&& self, uint32_t at, int d) -> void {
        for (uint32_t k = t[at].kid; k && d < 20; k = t[k].next) {
            const auto name = t.Name(k);
            if (name == "table-column") {
                const auto rep = t.At(k, "table:number-columns-repeated");
                const float w = Length(d_.Prop(d_.Chain("table-column", t.At(k, "table:style-name")), "table-column-properties", "style:column-width"));
                for (int i = 0; i < std::clamp(rep.empty() ? 1 : atoi(rep.c_str()), 1, 256) && tb.cols.size() < 256; ++i) tb.cols.push_back(std::max(0.f, w));
            } else if (name == "table-row") { const auto rep = t.At(k, "table:number-rows-repeated"); for (int i = 0; i < std::clamp(rep.empty() ? 1 : atoi(rep.c_str()), 1, 100) && rows.size() < 20000; ++i) rows.push_back(k); }
            else if (name == "table-columns" || name == "table-rows" || name == "table-header-rows" || name == "table-header-columns" || name == "table-column-group" || name == "table-row-group") self(self, k, d + 1);
        }
    };
    walk(walk, n, 0);
    const auto align = d_.Prop(d_.Chain("table", t.At(n, "table:style-name")), "table-properties", "table:align");
    tb.align = align == "center" ? 1 : align == "right" ? 2 : 0;
    for (uint32_t r : rows) {
        if (full_) break;
        page::Row row;
        const auto rs = d_.Chain("table-row", t.At(r, "table:style-name"));
        row.height = std::max(Length(d_.Prop(rs, "table-row-properties", "style:min-row-height")), Length(d_.Prop(rs, "table-row-properties", "style:row-height")));
        int col = 0;
        for (uint32_t c = t[r].kid; c && col < 256; c = t[c].next) {
            const auto name = t.Name(c);
            if (name != "table-cell" && name != "covered-table-cell") continue;
            const auto rep = t.At(c, "table:number-columns-repeated");
            for (int i = 0; i < std::clamp(rep.empty() ? 1 : atoi(rep.c_str()), 1, 256) && col < 256; ++i, ++col) {
                while (tb.cols.size() <= size_t(col)) tb.cols.push_back(0);
                if (name != "table-cell") continue;
                page::Cell cell;
                cell.col = col;
                const auto cs = t.At(c, "table:number-columns-spanned"), rw = t.At(c, "table:number-rows-spanned");
                cell.span = std::clamp(cs.empty() ? 1 : atoi(cs.c_str()), 1, 256 - col);
                cell.rows = std::clamp(rw.empty() ? 1 : atoi(rw.c_str()), 1, 1000);
                while (tb.cols.size() < size_t(col + cell.span)) tb.cols.push_back(0);
                const auto st = d_.Chain("table-cell", t.At(c, "table:style-name"));
                auto p = [&](const char* a) { return d_.Prop(st, "table-cell-properties", a); };
                cell.fill = Color(p("fo:background-color"));
                const auto va = p("style:vertical-align");
                cell.valign = va == "middle" ? 1 : va == "bottom" ? 2 : 0;
                const Border all = Line(p("fo:border"));
                const char* e[] = {"fo:border-left", "fo:border-top", "fo:border-right", "fo:border-bottom"};
                for (int s = 0; s < 4; ++s) { const Border one = Line(p(e[s])); cell.edge[s] = one.set ? one.color : all.color; }
                Blocks(t, c, cell.blocks, depth + 1);
                if (cell.blocks.empty()) { Block b; b.runs.push_back({0, 0, base}); ++out_.paragraphs; cell.blocks.push_back(std::move(b)); }
                row.cells.push_back(std::move(cell));
            }
        }
        tb.rows.push_back(std::move(row));
    }
    if (tb.rows.empty()) return;
    Block b;
    b.kind = Block::Grid;
    out_.tables.push_back(std::move(tb));
    b.table = int(out_.tables.size()) - 1;
    to.push_back(std::move(b));
}
void Writer::Blocks(const Tree& t, uint32_t n, std::vector<Block>& to, int depth) {
    if (!n || depth > 40) return;
    for (uint32_t k = t[n].kid; k; k = t[k].next) {
        if (full_ || (!(++steps_ & 255) && p_.stop())) return;
        const auto name = t.Name(k);
        if (name == "p" || name == "h") Paragraph(t, k, to, depth);
        else if (name == "list") List(t, k, to, depth, "", 1);
        else if (name == "table") Table(t, k, to, depth);
        else if (name == "frame" && frames) { Block b; Text x{&b}; Frame(t, k, x, base); if (!b.text.empty()) { ++out_.paragraphs; to.push_back(std::move(b)); } for (auto [bt, bn] : x.boxes) Blocks(*bt, bn, to, depth + 1); }
        else if (name.empty() || name == "tracked-changes" || name == "forms" || name == "sequence-decls" || name == "variable-decls" || name == "user-field-decls" || name == "annotation" || name == "index-title-template" || name.ends_with("-source")) continue;
        else Blocks(t, k, to, depth + 1);   // sections, indexes, numbered paragraphs
    }
}
void Writer::Notes() {
    if (notes_.empty()) return;
    Block rule;
    rule.kind = Block::Rule;
    out_.blocks.push_back(rule);
    for (size_t i = 0; i < notes_.size() && !full_; ++i) {
        const size_t at = out_.blocks.size();
        Blocks(*notes_[i].first, notes_[i].second, out_.blocks, 1);
        if (at >= out_.blocks.size() || out_.blocks[at].kind == Block::Grid) continue;
        Block& b = out_.blocks[at];
        b.label = marks_[i];
        b.labelLook = b.runs[0].look;
        b.left = std::max(b.left, 24.f);
        b.first = -24;
    }
}

} // namespace glimpse::fil::odf

namespace glimpse::fil::page {

bool ReadOdt(const std::wstring& path, Page& p, std::wstring& err, const Stop& stop) {
    opc::Package z(stop);
    if (!z.z.Open(path, 100000, &err)) return false;
    odf::Document d(z);
    if (!d.Open("text")) { err = L"not an OpenDocument text"; return false; }
    // The width of the text on the first page style
    if (const Tree* s = d.Styles()) {
        const uint32_t masters = s->Kid(s->Root(), "master-styles"), m = s->Kid(masters, "master-page");
        const odf::Ref l = d.Named("page-layout", s->At(m, "style:page-layout-name"));
        const std::vector<odf::Ref> chain{l};
        if (l) {
            const float w = odf::Length(d.Prop(chain, "page-layout-properties", "fo:page-width"), 794), all = odf::Length(d.Prop(chain, "page-layout-properties", "fo:margin"), 76);
            p.width = std::clamp(w - odf::Length(d.Prop(chain, "page-layout-properties", "fo:margin-left"), all) - odf::Length(d.Prop(chain, "page-layout-properties", "fo:margin-right"), all), 280.f, 1500.f);
        }
    }
    odf::Writer w(z, d, p);
    w.base.size = 12;
    w.Blocks(d.Content(), d.Body(), p.blocks);
    w.Notes();
    if (stop()) return false;
    if (d.cut || w.Full()) p.cut = L"the end of a very long document";
    p.status = L"OpenDocument text";
    p.info = ReadOfficeInfo(path);
    return true;
}

} // namespace glimpse::fil::page
