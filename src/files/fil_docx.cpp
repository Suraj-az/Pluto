// Pluto "files" module - Word documents (docx, docm, dotx, dotm) with their styles, lists, tables, pictures and notes.
// Only what is in the file: no field is updated, nothing outside is fetched, macros aren't looked at.
#include "fil_page.h"
#include <iterator>

namespace glimpse::fil::page {
namespace {

using namespace opc;
constexpr size_t kChars = 4000000, kBlocks = 120000;
float Twips(const std::string& s, float missing = 0) { return s.empty() ? missing : float(std::clamp(strtod(s.c_str(), nullptr), -31680.0, 31680.0) / 15); }
std::string Lower(std::string s) { for (auto& c : s) c = char(tolower(static_cast<unsigned char>(c))); return s; }

struct Fonts { std::wstring major, minor; };

struct Format {   // of a paragraph, while styles are put together
    Block b;
    int num = -1, level = 0, outline = 9;
    bool contextual = false;
};
struct StyleDef { uint32_t node = 0; std::string base, name; };
struct Level { std::string kind = "decimal"; std::wstring text; int start = 1; float left = 0, first = 0; bool indent = false; uint32_t rpr = 0; };
struct Numbers { int abstract = -1; std::map<int, int> starts; };

class Docx {
public:
    Docx(Package& p, Page& out) : p_(p), out_(out) {}

    bool Read() {
        std::wstring main = L"word/document.xml";
        for (auto& [id, r] : p_.Links(L"")) if (r.type == "officeDocument") main = r.target;
        std::string xml;
        bool cut = false;
        if (!p_.Read(main, xml, 96u << 20, &cut)) return false;
        rels_ = p_.Links(main);
        Tree doc(std::move(xml));
        if (doc.Name(doc.Root()) != "document") return false;
        std::unique_ptr<Tree> numbering, notes, ends;
        for (auto& [id, r] : rels_) {
            if (r.outside) continue;
            if (r.type == "theme" && p_.Read(r.target, xml)) Theme(xml);
            else if (r.type == "styles" && p_.Read(r.target, xml)) styles_ = std::make_unique<Tree>(std::move(xml));
            else if (r.type == "numbering" && p_.Read(r.target, xml)) numbering = std::make_unique<Tree>(std::move(xml));
            else if (r.type == "footnotes" && p_.Read(r.target, xml)) notes = std::make_unique<Tree>(std::move(xml));
            else if (r.type == "endnotes" && p_.Read(r.target, xml)) ends = std::make_unique<Tree>(std::move(xml));
        }
        if (p_.stop()) return false;
        if (styles_) Styles();
        if (numbering) Numbering(*numbering);
        num_ = numbering.get();
        const uint32_t body = doc.Kid(doc.Root(), "body");
        t_ = &doc;
        Size(body);
        Blocks(body, out_.blocks, nullptr, 0);
        if (!out_.chars && out_.pictures.empty()) Margins();
        Notes(notes.get(), "footnote", feet_);
        Notes(ends.get(), "endnote", ends_);
        if (cut || full_) out_.cut = L"the end of a very long document";
        return true;
    }

public:
    bool onlyMargins = false;

private:
    // Nothing on the pages themselves: a letterhead, a form. Then the headers and footers are what there is to see.
    void Margins() {
        const Tree* was = t_;
        const Rels rels = rels_;
        std::vector<Block> all;
        for (const char* kind : {"header", "footer"}) for (auto& [id, r] : rels) {
            std::string xml;
            if (r.outside || r.type != kind || !p_.Read(r.target, xml)) continue;
            Tree part(std::move(xml));
            t_ = &part;
            rels_ = p_.Links(r.target);
            const size_t before = out_.chars + out_.pictures.size();
            std::vector<Block> b;
            Blocks(part.Root(), b, nullptr, 0);
            if (out_.chars + out_.pictures.size() > before) std::move(b.begin(), b.end(), std::back_inserter(all));
        }
        t_ = was;
        rels_ = rels;
        if (all.empty()) return;
        out_.blocks = std::move(all);
        out_.marks.clear();
        onlyMargins = true;
    }

    // ---------------------------------------------------------------- styles
    void Theme(std::string& xml) {
        Tree t(std::move(xml));
        const uint32_t f = t.Path(t.Root(), {"themeElements", "fontScheme"});
        fonts_.major = Wide(t.At(t.Path(f, {"majorFont", "latin"}), "typeface"));
        fonts_.minor = Wide(t.At(t.Path(f, {"minorFont", "latin"}), "typeface"));
    }
    static uint32_t Hex(const std::string& v) { return v.size() == 6 ? uint32_t(strtoul(v.c_str(), nullptr, 16)) : kNone; }
    static uint32_t Shade(const Tree& t, uint32_t shd) {
        const auto kind = t.At(shd, "w:val"), fill = t.At(shd, "w:fill"), color = t.At(shd, "w:color");
        if (!shd) return kNone;
        if (kind == "solid") return color == "auto" || color.empty() ? 0 : Hex(color);
        return Hex(fill);
    }
    static bool Bool(const Tree& t, uint32_t n) { const auto v = t.At(n, "w:val"); return v.empty() || (v != "0" && v != "false" && v != "off" && v != "none"); }

    void Chars(const Tree& t, uint32_t rpr, Look& l) const {
        if (!rpr) return;
        for (uint32_t k = t[rpr].kid; k; k = t[k].next) {
            const auto n = t.Name(k);
            if (n == "b") l.bold = Bool(t, k);
            else if (n == "i") l.italic = Bool(t, k);
            else if (n == "u") l.underline = Bool(t, k);
            else if (n == "strike" || n == "dstrike") l.strike = Bool(t, k);
            else if (n == "caps") l.caps = Bool(t, k);
            else if (n == "vanish") l.hidden = Bool(t, k);
            else if (n == "color") { const auto v = t.At(k, "w:val"); l.color = Hex(v); }
            else if (n == "sz") { if (const double v = Num(t.At(k, "w:val")); v > 0) l.size = float(std::clamp(v / 2, 1.0, 400.0)); }
            else if (n == "shd") l.back = Shade(t, k);
            else if (n == "highlight") {
                static const std::pair<const char*, uint32_t> c[] = {{"yellow", 0xFFFF00}, {"green", 0x00FF00}, {"cyan", 0x00FFFF}, {"magenta", 0xFF00FF}, {"blue", 0x0000FF}, {"red", 0xFF0000},
                    {"darkBlue", 0x00008B}, {"darkCyan", 0x008B8B}, {"darkGreen", 0x006400}, {"darkMagenta", 0x8B008B}, {"darkRed", 0x8B0000}, {"darkYellow", 0x808000}, {"darkGray", 0xA9A9A9}, {"lightGray", 0xD3D3D3}, {"black", 0}, {"white", 0xFFFFFF}};
                l.back = kNone;
                const auto v = t.At(k, "w:val");
                for (auto& x : c) if (v == x.first) l.back = x.second;
            }
            else if (n == "vertAlign") { const auto v = t.At(k, "w:val"); l.script = v == "superscript" ? 1 : v == "subscript" ? -1 : 0; }
            else if (n == "rFonts") {
                const auto theme = t.At(k, "w:asciiTheme"), name = t.At(k, "w:ascii");
                if (!theme.empty()) { const auto& f = theme.rfind("major", 0) == 0 ? fonts_.major : fonts_.minor; if (!f.empty()) l.font = f; }
                else if (!name.empty()) l.font = Wide(name);
            }
        }
    }
    static void Para(const Tree& t, uint32_t ppr, Format& f) {
        if (!ppr) return;
        for (uint32_t k = t[ppr].kid; k; k = t[k].next) {
            const auto n = t.Name(k);
            if (n == "jc") { const auto v = t.At(k, "w:val"); f.b.align = v == "center" ? 1 : v == "right" || v == "end" ? 2 : v == "both" || v == "distribute" ? 3 : 0; }
            else if (n == "ind") {
                auto any = [&](const char* a, const char* b) { auto v = t.At(k, a); return v.empty() ? t.At(k, b) : v; };
                if (const auto v = any("w:left", "w:start"); !v.empty()) f.b.left = Twips(v);
                if (const auto v = any("w:right", "w:end"); !v.empty()) f.b.right = Twips(v);
                if (const auto v = t.At(k, "w:firstLine"); !v.empty()) f.b.first = Twips(v);
                if (const auto v = t.At(k, "w:hanging"); !v.empty()) f.b.first = -Twips(v);
            } else if (n == "spacing") {
                if (const auto v = t.At(k, "w:before"); !v.empty()) f.b.before = Twips(v);
                if (const auto v = t.At(k, "w:after"); !v.empty()) f.b.after = Twips(v);
                if (On(t[k].attrs, "w:beforeAutospacing")) f.b.before = 18;
                if (On(t[k].attrs, "w:afterAutospacing")) f.b.after = 18;
                if (const auto v = t.At(k, "w:line"); !v.empty()) {
                    const auto rule = t.At(k, "w:lineRule");
                    f.b.line = rule == "exact" ? -std::max(1.f, Twips(v)) : rule == "atLeast" ? 1.f : float(std::clamp(Num(v) / 240, 0.5, 5.0));
                }
            }
            else if (n == "bidi") f.b.rtl = Bool(t, k);
            else if (n == "contextualSpacing") f.contextual = Bool(t, k);
            else if (n == "outlineLvl") f.outline = atoi(t.At(k, "w:val").c_str());
            else if (n == "shd") f.b.fill = Shade(t, k);
            else if (n == "pBdr") { if (const uint32_t e = t.Kid(k, "bottom")) { const auto v = t.At(e, "w:val"); f.b.under = v == "nil" || v == "none" ? kNone : Hex(t.At(e, "w:color")) == kNone ? 0 : Hex(t.At(e, "w:color")); } }
            else if (n == "numPr") {
                if (const auto v = t.Val(k, "numId"); !v.empty()) f.num = atoi(v.c_str());
                if (const auto v = t.Val(k, "ilvl"); !v.empty()) f.level = std::clamp(atoi(v.c_str()), 0, 8);
            }
        }
    }
    void Styles() {
        const Tree& s = *styles_;
        const uint32_t root = s.Root();
        base_.size = 10;
        const uint32_t def = s.Kid(root, "docDefaults");
        Chars(s, s.Path(def, {"rPrDefault", "rPr"}), base_);
        Para(s, s.Path(def, {"pPrDefault", "pPr"}), basePara_);
        for (uint32_t k = s[root].kid; k; k = s[k].next) {
            if (s.Name(k) != "style") continue;
            const auto id = s.At(k, "w:styleId");
            if (id.empty()) continue;   // nothing can name it
            defs_[id] = {k, s.Val(k, "basedOn"), Lower(s.Val(k, "name"))};
            if (On(s[k].attrs, "w:default") && s.At(k, "w:type") == "paragraph") normal_ = id;
        }
    }
    std::vector<const StyleDef*> Chain(const std::string& id) const {   // from the oldest ancestor down
        std::vector<const StyleDef*> v;
        for (std::string i = id; v.size() < 20;) { const auto it = defs_.find(i); if (it == defs_.end()) break; v.insert(v.begin(), &it->second); i = it->second.base; }
        return v;
    }
    struct Resolved { Format f; Look look; std::string name; };
    const Resolved& Style(const std::string& id) {
        const auto it = resolved_.find(id);
        if (it != resolved_.end()) return it->second;
        Resolved r{basePara_, base_, {}};
        for (auto d : Chain(id)) {
            const uint32_t ppr = styles_->Kid(d->node, "pPr");
            // The list of a style brings its own indent, which the style's may then change.
            if (const uint32_t n = styles_->Kid(ppr, "numPr")) { Format x = r.f; if (const auto v = styles_->Val(n, "numId"); !v.empty()) x.num = atoi(v.c_str()); if (const auto v = styles_->Val(n, "ilvl"); !v.empty()) x.level = atoi(v.c_str()); Indent(x, r.f); }
            Para(*styles_, ppr, r.f);
            Chars(*styles_, styles_->Kid(d->node, "rPr"), r.look);
            r.name = d->name;
        }
        return resolved_.emplace(id, std::move(r)).first->second;
    }

    // ---------------------------------------------------------------- lists
    void Numbering(const Tree& t) {
        const uint32_t root = t.Root();
        for (uint32_t k = t[root].kid; k; k = t[k].next) {
            if (t.Name(k) == "abstractNum") {
                auto& levels = abstract_[atoi(t.At(k, "w:abstractNumId").c_str())];
                for (uint32_t l = t[k].kid; l; l = t[l].next) if (t.Name(l) == "lvl") ReadLevel(t, l, levels[std::clamp(atoi(t.At(l, "w:ilvl").c_str()), 0, 8)]);
            } else if (t.Name(k) == "num") {
                Numbers n;
                n.abstract = atoi(t.Val(k, "abstractNumId").c_str());
                for (uint32_t o = t[k].kid; o; o = t[o].next) if (t.Name(o) == "lvlOverride") if (const auto v = t.Val(o, "startOverride"); !v.empty()) n.starts[atoi(t.At(o, "w:ilvl").c_str())] = atoi(v.c_str());
                nums_[atoi(t.At(k, "w:numId").c_str())] = n;
            }
        }
    }
    static void ReadLevel(const Tree& t, uint32_t l, Level& v) {
        v.kind = t.Val(l, "numFmt");
        v.text = Wide(t.Val(l, "lvlText"));
        const auto s = t.Val(l, "start");
        v.start = s.empty() ? 0 : atoi(s.c_str());
        v.rpr = t.Kid(l, "rPr");
        if (const uint32_t i = t.Path(l, {"pPr", "ind"})) {
            Format f;
            Para(t, t.Kid(l, "pPr"), f);
            v.left = f.b.left; v.first = f.b.first; v.indent = true;
            (void)i;
        }
    }
    const Level* LevelOf(int num, int level) const {
        const auto n = nums_.find(num);
        if (num <= 0 || n == nums_.end()) return nullptr;
        const auto a = abstract_.find(n->second.abstract);
        if (a == abstract_.end()) return nullptr;
        const auto l = a->second.find(level);
        return l == a->second.end() ? nullptr : &l->second;
    }
    void Indent(const Format& of, Format& to) const { if (auto l = LevelOf(of.num, of.level); l && l->indent) { to.b.left = l->left; to.b.first = l->first; } }

    static std::wstring Count(int n, const std::string& kind) {
        if (kind == "lowerLetter" || kind == "upperLetter") { std::wstring s(size_t(std::max(0, (n - 1) / 26) % 20 + 1), wchar_t((kind[0] == 'l' ? L'a' : L'A') + std::max(0, n - 1) % 26)); return s; }
        if (kind == "lowerRoman" || kind == "upperRoman") {
            static const std::pair<int, const wchar_t*> r[] = {{1000, L"m"}, {900, L"cm"}, {500, L"d"}, {400, L"cd"}, {100, L"c"}, {90, L"xc"}, {50, L"l"}, {40, L"xl"}, {10, L"x"}, {9, L"ix"}, {5, L"v"}, {4, L"iv"}, {1, L"i"}};
            std::wstring s;
            for (int left = std::clamp(n, 0, 9999); auto& x : r) while (left >= x.first) { s += x.second; left -= x.first; }
            if (kind[0] == 'u') for (auto& c : s) c = towupper(c);
            return s;
        }
        if (kind == "decimalZero") return Format2(n);
        if (kind == "none") return {};
        return std::to_wstring(n);
    }
    static std::wstring Format2(int n) { return n < 10 ? L"0" + std::to_wstring(n) : std::to_wstring(n); }
    // What symbol fonts keep in their private places, as characters every font has.
    static wchar_t Symbol(wchar_t c, const std::wstring& font) {
        const wchar_t k = c >= 0xF000 && c <= 0xF0FF ? wchar_t(c - 0xF000) : c;
        if (_wcsicmp(font.c_str(), L"Symbol") == 0) return k == 0xB7 ? 0x2022 : k == 0xA8 ? 0x2666 : k == 0xAE ? 0x2192 : k == 0xD8 ? 0x00AC : k == 0xB0 ? 0x00B0 : k == 0xB1 ? 0x00B1 : k == 0xB3 ? 0x2265 : k == 0xA3 ? 0x2264 : k == 0x6D ? 0x03BC : k == 0x61 ? 0x03B1 : k == 0x62 ? 0x03B2 : k == 0x44 ? 0x0394 : k == 0x57 ? 0x03A9 : c >= 0xF000 && c <= 0xF0FF ? 0x2022 : c;
        if (_wcsnicmp(font.c_str(), L"Wingdings", 9) == 0) {
            switch (k) {
            case 0xA7: return 0x25AA; case 0xD8: return 0x27A2; case 0xFC: return 0x2713; case 0xFB: return 0x2717; case 0x76: return 0x2756; case 0xE0: case 0xE8: return 0x2192; case 0xDF: return 0x2190;
            case 0x71: return 0x2751; case 0x6E: return 0x25A0; case 0x6C: return 0x25CF; case 0xA8: case 0x6F: return 0x2610; case 0xFE: return 0x2611; case 0xFD: return 0x2612; case 0x4A: return 0x263A; case 0x9F: return 0x2022; case 0x75: return 0x25C6;
            }
            return 0x25AA;
        }
        return c >= 0xF000 && c <= 0xF0FF ? 0x2022 : c;
    }
    void Bullet(const Format& f, Block& b, Look look) {
        const Level* l = LevelOf(f.num, f.level);
        if (!l) return;
        const auto& n = nums_[f.num];
        auto& c = counts_[n.abstract];
        if (seen_.insert({f.num, f.level}).second) if (auto s = n.starts.find(f.level); s != n.starts.end()) c[f.level] = s->second - 1;
        if (!c.count(f.level)) c[f.level] = l->start - 1;
        ++c[f.level];
        for (auto it = c.upper_bound(f.level); it != c.end();) it = c.erase(it);
        if (num_) Chars(*num_, l->rpr, look);
        look.underline = false;
        std::wstring s;
        if (l->kind == "bullet") { for (wchar_t ch : l->text) s += Symbol(ch, look.font); look.font.clear(); if (s.empty()) s = L"\x2022"; }
        else for (size_t i = 0; i < l->text.size(); ++i) {
            if (l->text[i] != L'%' || i + 1 >= l->text.size() || !iswdigit(l->text[i + 1])) { s += l->text[i]; continue; }
            const int lv = l->text[++i] - L'1';
            const Level* o = LevelOf(f.num, lv);
            const auto v = c.find(lv);
            s += Count(v != c.end() ? v->second : o ? o->start : 1, o ? o->kind : "decimal");
        }
        b.label = s;
        b.labelLook = look;
    }

    // ---------------------------------------------------------------- the text
    void Size(uint32_t body) {
        const uint32_t s = t_->Kid(body, "sectPr"), size = t_->Kid(s, "pgSz"), m = t_->Kid(s, "pgMar");
        const float w = Twips(t_->At(size, "w:w"), 816), l = Twips(t_->At(m, "w:left"), 96), r = Twips(t_->At(m, "w:right"), 96);
        out_.width = std::clamp(w - l - r, 280.f, 1500.f);
        const uint32_t cols = t_->Kid(s, "cols");
        (void)cols;
    }
    struct TableCtx { const Look* look = nullptr; };   // what a table's style says about its words

    void Blocks(uint32_t n, std::vector<Block>& to, const TableCtx* tc, int depth) {
        if (!n || depth > 40) return;
        std::string last;
        bool lastCtx = false;
        for (uint32_t k = (*t_)[n].kid; k; k = (*t_)[k].next) {
            if (full_ || (!(++steps_ & 255) && p_.stop())) return;
            const auto name = t_->Name(k);
            if (name == "p") {
                std::string style;
                bool ctx = false;
                Paragraph(k, to, tc, depth, style, ctx);
                // "Don't add space between paragraphs of the same style"
                if (lastCtx && ctx && style == last && to.size() >= 2) { to[to.size() - 2].after = 0; to.back().before = 0; }
                last = style; lastCtx = ctx;
            } else if (name == "tbl") { TableAt(k, to, depth); last.clear(); lastCtx = false; }
            else if (name == "sdt") Blocks(t_->Kid(k, "sdtContent"), to, tc, depth + 1);
            else if (name == "AlternateContent") Blocks(t_->Kid(k, "Choice"), to, tc, depth + 1);
            else if (name == "ins" || name == "smartTag" || name == "customXml" || name == "moveTo") Blocks(k, to, tc, depth + 1);
            else if (name == "altChunk") Note(to, L"[Embedded document]");
        }
    }
    void Note(std::vector<Block>& to, const wchar_t* text) {
        Block b;
        b.text = text;
        Look l = base_;
        l.italic = true;
        b.runs.push_back({0, uint32_t(b.text.size()), l});
        b.after = 8;
        Push(to, std::move(b));
    }
    void Push(std::vector<Block>& to, Block&& b) {
        out_.chars += b.text.size();
        ++out_.paragraphs;
        to.push_back(std::move(b));
        if (out_.chars > kChars || out_.paragraphs > kBlocks) full_ = true;
    }

    struct Text {   // a paragraph being put together
        Block* b;
        std::vector<uint32_t> boxes;   // text boxes come after it
        int field = 0;                 // inside the code of a field
        std::vector<bool> fields;
        std::wstring code;
        int link = -1;
        int depth = 0;
    };
    void Paragraph(uint32_t p, std::vector<Block>& to, const TableCtx* tc, int depth, std::string& style, bool& ctx) {
        const Tree& t = *t_;
        const uint32_t ppr = t.Kid(p, "pPr");
        style = t.Val(ppr, "pStyle");
        if (style.empty() || !defs_.count(style)) style = normal_;
        const Resolved& r = Style(style);
        Format f = r.f;
        Look look = r.look;
        if (tc && tc->look) {   // the table's style lies under the paragraph's, which shows where both say something
            const Look& a = *tc->look;
            if (a.bold) look.bold = true;
            if (a.italic) look.italic = true;
            if (a.color != kNone && look.color == base_.color) look.color = a.color;
        }
        if (const uint32_t n = t.Kid(ppr, "numPr")) {
            if (const auto v = t.Val(n, "numId"); !v.empty()) f.num = atoi(v.c_str());
            if (const auto v = t.Val(n, "ilvl"); !v.empty()) f.level = std::clamp(atoi(v.c_str()), 0, 8);
            Indent(f, f);
        }
        const int num = f.num, level = f.level;
        Para(t, ppr, f);
        f.num = num; f.level = level;
        ctx = f.contextual;
        Block b = f.b;
        const std::string& name = r.name;
        const int out = name.rfind("heading ", 0) == 0 ? atoi(name.c_str() + 8) - 1 : f.outline;
        b.kind = name == "title" ? Block::Title : out == 0 ? Block::Heading : out > 0 && out < 9 ? Block::Sub : Block::Para;
        Text x;
        x.b = &b;
        x.depth = depth;
        Runs(p, x, look);
        // A paragraph in the paragraph's own look keeps its mark's size when it is empty.
        if (b.text.empty()) { Chars(t, t.Kid(ppr, "rPr"), look); b.runs.push_back({0, 0, look}); }
        if (f.num > 0 && !(b.text.empty() && b.pictures.empty())) { Look l = b.runs.empty() ? look : r.look; Chars(t, t.Kid(ppr, "rPr"), l); l.link = -1; Bullet(f, b, l); }
        for (uint32_t k = t[p].kid; k; k = t[k].next) if (t.Name(k) == "bookmarkStart") if (auto n = t.At(k, "w:name"); !n.empty()) out_.marks.push_back({Wide(n), out_.paragraphs});
        const uint32_t brk = t.Kid(ppr, "sectPr");
        Push(to, std::move(b));
        for (uint32_t box : x.boxes) Blocks(box, to, nullptr, depth + 1);
        (void)brk;
    }
    void Put(Text& x, const Look& l, std::wstring_view s) {
        if (s.empty() || l.hidden) return;
        Block& b = *x.b;
        const uint32_t at = uint32_t(b.text.size());
        b.text += s;
        if (l.caps) for (size_t i = at; i < b.text.size(); ++i) b.text[i] = towupper(b.text[i]);
        if (!b.runs.empty() && b.runs.back().look == l && b.runs.back().start + b.runs.back().len == at) b.runs.back().len += uint32_t(s.size());
        else b.runs.push_back({at, uint32_t(s.size()), l});
    }
    void Runs(uint32_t n, Text& x, const Look& base) {
        const Tree& t = *t_;
        if (++x.depth > 80) { --x.depth; return; }
        for (uint32_t k = t[n].kid; k; k = t[k].next) {
            const auto name = t.Name(k);
            if (name == "r") Run_(k, x, base);
            else if (name == "hyperlink") {
                const int was = x.link;
                std::wstring to;
                if (auto it = rels_.find(RelId(t[k].attrs)); it != rels_.end()) to = it->second.target;
                if (const auto a = t.At(k, "w:anchor"); !a.empty() && to.empty()) to = L"#" + Wide(a);
                x.link = Link(to);
                Runs(k, x, base);
                x.link = was;
            }
            else if (name == "del" || name == "moveFrom" || name == "pPr" || name == "Fallback" || name == "rPr" || name == "sdtPr") continue;
            else if (name == "oMathPara" || name == "oMath") { std::string s; t.Words(k, s); Look l = base; l.font = L"Cambria Math"; Put(x, l, Wide(s)); }
            else if (!t[k].name.empty()) Runs(k, x, base);   // ins, sdt, smartTag, fldSimple, AlternateContent ...
        }
        --x.depth;
    }
    int Link(const std::wstring& to) {
        if (to.empty()) return -1;
        if (!out_.links.empty() && out_.links.back() == to) return int(out_.links.size()) - 1;
        out_.links.push_back(to);
        return int(out_.links.size()) - 1;
    }
    void Run_(uint32_t r, Text& x, const Look& base) {
        const Tree& t = *t_;
        Look l = base;
        const uint32_t rpr = t.Kid(r, "rPr");
        if (rpr) {
            if (const auto s = t.Val(rpr, "rStyle"); !s.empty()) for (auto d : Chain(s)) Chars(*styles_, styles_->Kid(d->node, "rPr"), l);
            Chars(t, rpr, l);
        }
        l.link = x.link;
        Pieces(r, x, l);
    }
    void Pieces(uint32_t r, Text& x, const Look& l) {
        const Tree& t = *t_;
        for (uint32_t k = t[r].kid; k; k = t[k].next) {
            const auto name = t.Name(k);
            if (name == "t") { std::string s; t.Words(k, s); if (!x.field) Put(x, l, Clean(Wide(s))); }
            else if (name == "tab" || name == "ptab") { if (!x.field) Put(x, l, L"\t"); }
            else if (name == "br" || name == "cr") { if (!x.field) Put(x, l, t.At(k, "w:type") == "page" ? L"" : L"\n"); }
            else if (name == "noBreakHyphen") Put(x, l, L"\x2011");
            else if (name == "sym") {
                const wchar_t c = wchar_t(strtoul(t.At(k, "w:char").c_str(), nullptr, 16));
                if (c) Put(x, l, std::wstring(1, Symbol(c, Wide(t.At(k, "w:font")))));
            }
            else if (name == "fldChar") {
                const auto type = t.At(k, "w:fldCharType");
                if (type == "begin") { x.fields.push_back(true); ++x.field; x.code.clear(); }
                else if (type == "separate") { if (!x.fields.empty() && x.fields.back()) { x.fields.back() = false; --x.field; FieldLink(x); } }
                else if (type == "end" && !x.fields.empty()) { if (x.fields.back()) --x.field; x.fields.pop_back(); if (x.fields.empty()) x.link = -1; }
            }
            else if (name == "instrText") { std::string s; t.Words(k, s); x.code += Wide(s); }
            else if (name == "footnoteReference" || name == "endnoteReference") {
                auto& list = name[0] == 'f' ? feet_ : ends_;
                list.push_back(t.At(k, "w:id"));
                Look s = l;
                s.script = 1;
                Put(x, s, name[0] == 'f' ? std::to_wstring(list.size()) : Count(int(list.size()), "lowerRoman"));
            }
            else if (name == "drawing" || name == "pict" || name == "object") Drawing(k, x, l);
            else if (name == "AlternateContent") { const uint32_t c = t.Kid(k, "Choice"); if (c) Pieces(c, x, l); }
            else if (name == "ruby") { if (const uint32_t b = t.Kid(k, "rubyBase")) Runs(b, x, l); }
        }
    }
    static std::wstring Clean(std::wstring s) { for (auto& c : s) if (c < L' ' && c != L'\t' && c != L'\n') c = L' '; else if (c == 0xFFFC) c = L' '; return s; }
    void FieldLink(Text& x) {   // HYPERLINK "address"
        const size_t h = x.code.find(L"HYPERLINK");
        if (h == std::wstring::npos) return;
        const bool local = x.code.find(L"\\l", h) != std::wstring::npos;
        const size_t a = x.code.find(L'"', h), z = a == std::wstring::npos ? a : x.code.find(L'"', a + 1);
        if (z != std::wstring::npos) x.link = Link((local ? L"#" : L"") + x.code.substr(a + 1, z - a - 1));
    }

    // ---------------------------------------------------------------- pictures and text boxes
    void Drawing(uint32_t n, Text& x, const Look& l) {
        const Tree& t = *t_;
        std::vector<uint32_t> boxes, blips;
        Collect(n, boxes, blips, 0);
        const uint32_t holder = t.Kid(n, "inline") ? t.Kid(n, "inline") : t.Kid(n, "anchor");
        const uint32_t ext = t.Kid(holder, "extent");
        float w = float(Num(t.At(ext, "cx")) / 9525), h = float(Num(t.At(ext, "cy")) / 9525);
        const bool one = blips.size() == 1;
        for (uint32_t b : blips) {
            const bool old = t.Name(b) == "imagedata";
            const auto it = rels_.find(old ? RelId(t[b].attrs) : RelId(t[b].attrs, "embed"));
            if (it == rels_.end() || it->second.outside) continue;
            Picture p;
            p.part = it->second.target;
            float pw = one ? w : 0, ph = one ? h : 0;
            if (old) {   // <v:shape style="width:468pt;height:3in">
                if (const uint32_t s = Shape(n, b)) { const auto css = t.At(s, "style"); pw = Css(css, "width"); ph = Css(css, "height"); }
            } else if (const uint32_t pic = Pic(n, b)) {
                if (const uint32_t s = t.Path(pic, {"blipFill", "srcRect"})) { const char* e[] = {"l", "t", "r", "b"}; for (int i = 0; i < 4; ++i) p.crop[i] = float(std::clamp(Num(t.At(s, e[i])) / 100000, 0.0, 0.95)); }
                if (!one) { const uint32_t e = t.Path(pic, {"spPr", "xfrm", "ext"}); pw = float(Num(t.At(e, "cx")) / 9525); ph = float(Num(t.At(e, "cy")) / 9525); }
            }
            if (pw <= 0 || ph <= 0) { pw = 320; ph = 200; }
            if (pw < 2 || ph < 2 || out_.pictures.size() >= 2000) continue;
            out_.pictures.push_back(p);
            x.b->pictures.push_back({uint32_t(x.b->text.size()), int(out_.pictures.size()) - 1, pw, ph});
            Put(x, l, L"\xFFFC");
        }
        if (blips.empty() && boxes.empty() && w > 20 && h > 20) {
            const char* what = t.Find(n, "chart") ? "[Chart]" : t.Find(n, "relIds") ? "[Diagram]" : nullptr;
            if (what) { Look d = l; d.italic = true; Put(x, d, Wide(what)); }
        }
        for (uint32_t b : boxes) if (x.boxes.size() < 200) x.boxes.push_back(b);
    }
    void Collect(uint32_t n, std::vector<uint32_t>& boxes, std::vector<uint32_t>& blips, int depth) const {
        if (depth > 60) return;
        for (uint32_t k = (*t_)[n].kid; k; k = (*t_)[k].next) {
            const auto name = t_->Name(k);
            if (name == "Fallback") continue;
            if (name == "txbxContent") { boxes.push_back(k); continue; }
            if (name == "blip" || name == "imagedata") blips.push_back(k);
            Collect(k, boxes, blips, depth + 1);
        }
    }
    uint32_t Holder(uint32_t n, uint32_t child, std::string_view name, uint32_t best) const {   // the closest ancestor called so
        for (uint32_t k = (*t_)[n].kid; k; k = (*t_)[k].next) {
            if (k == child) return best ? best : uint32_t(-1);
            if ((*t_)[k].kid) if (const uint32_t f = Holder(k, child, name, t_->Name(k) == name ? k : best)) return f;
        }
        return 0;
    }
    uint32_t Shape(uint32_t n, uint32_t c) const { const uint32_t h = Holder(n, c, "shape", 0); if (h && h != uint32_t(-1)) return h; const uint32_t r = Holder(n, c, "rect", 0); return r == uint32_t(-1) ? 0 : r; }
    uint32_t Pic(uint32_t n, uint32_t c) const { const uint32_t h = Holder(n, c, "pic", 0); return h == uint32_t(-1) ? 0 : h; }
    static float Css(const std::string& css, const char* key) {
        for (size_t p = 0; (p = css.find(key, p)) != std::string::npos; ++p) {
            if (p && css[p - 1] != ';' && css[p - 1] != ' ') continue;   // "mso-width-percent"
            const size_t c = p + strlen(key);
            if (c >= css.size() || css[c] != ':') continue;
            char* e = nullptr;
            const double v = strtod(css.c_str() + c + 1, &e);
            const std::string u(e, std::min<size_t>(2, strlen(e)));
            return float(std::clamp(v * (u == "pt" ? 96 / 72.0 : u == "in" ? 96 : u == "cm" ? 37.8 : u == "mm" ? 3.78 : u == "pc" ? 16 : 1), 0.0, 5000.0));
        }
        return 0;
    }

    // ---------------------------------------------------------------- tables
    struct Edge { bool set = false; uint32_t color = kNone; };
    static Edge Line(const Tree& t, uint32_t n) {
        if (!n) return {};
        const auto v = t.At(n, "w:val");
        if (v == "nil" || v == "none") return {true, kNone};
        const uint32_t c = Hex(t.At(n, "w:color"));
        return {true, c == kNone ? 0 : c};
    }
    struct Edges { Edge e[6]; };   // left, top, right, bottom, between rows, between columns
    static void Lines(const Tree& t, uint32_t b, Edges& o) {
        static const std::string_view names[6][2] = {{"left", "start"}, {"top", "top"}, {"right", "end"}, {"bottom", "bottom"}, {"insideH", "insideH"}, {"insideV", "insideV"}};
        for (int i = 0; b && i < 6; ++i) { Edge e = Line(t, t.Kid(b, names[i][0])); if (!e.set) e = Line(t, t.Kid(b, names[i][1])); if (e.set) o.e[i] = e; }
    }
    struct Part { uint32_t fill = kNone; Look look; bool words = false; Edges lines; };

    void TableAt(uint32_t n, std::vector<Block>& to, int depth) {
        const Tree& t = *t_;
        const uint32_t pr = t.Kid(n, "tblPr");
        Edges all;
        Part whole;
        std::map<std::string, Part> parts;
        whole.look = base_;
        float pad = 7.2f;
        for (auto d : Chain(t.Val(pr, "tblStyle"))) {
            const Tree& s = *styles_;
            Lines(s, s.Path(d->node, {"tblPr", "tblBorders"}), all);
            if (const auto v = s.At(s.Path(d->node, {"tblPr", "tblCellMar", "left"}), "w:w"); !v.empty()) pad = Twips(v);
            if (const uint32_t c = s.Path(d->node, {"tcPr", "shd"})) whole.fill = Shade(s, c);
            if (const uint32_t r = s.Kid(d->node, "rPr")) { Chars(s, r, whole.look); whole.words = true; }
            for (uint32_t k = s[d->node].kid; k; k = s[k].next) {
                if (s.Name(k) != "tblStylePr") continue;
                Part& p = parts.try_emplace(s.At(k, "w:type"), whole).first->second;
                if (const uint32_t c = s.Path(k, {"tcPr", "shd"})) p.fill = Shade(s, c);
                if (const uint32_t r = s.Kid(k, "rPr")) { Chars(s, r, p.look); p.words = true; }
                Lines(s, s.Path(k, {"tcPr", "tcBorders"}), p.lines);
            }
        }
        Lines(t, t.Kid(pr, "tblBorders"), all);
        if (const auto v = t.At(t.Path(pr, {"tblCellMar", "left"}), "w:w"); !v.empty()) pad = Twips(v);
        // Which of a style's parts are switched on
        const uint32_t lookNode = t.Kid(pr, "tblLook");
        const long bits = strtol(t.At(lookNode, "w:val").c_str(), nullptr, 16);
        auto on = [&](const char* a, long bit, bool inverse = false) { const auto v = t.At(lookNode, a); const bool y = v.empty() ? (bits & bit) != 0 : v != "0" && v != "false"; return y != inverse; };
        const bool head = lookNode && on("w:firstRow", 0x20), foot = lookNode && on("w:lastRow", 0x40), firstCol = lookNode && on("w:firstColumn", 0x80), lastCol = lookNode && on("w:lastColumn", 0x100), bands = lookNode && on("w:noHBand", 0x200, true);

        Table tb;
        tb.pad = std::clamp(pad, 2.f, 40.f);
        tb.left = Twips(t.At(t.Kid(pr, "tblInd"), "w:w"));
        const auto jc = t.Val(pr, "jc");
        tb.align = jc == "center" ? 1 : jc == "right" || jc == "end" ? 2 : 0;
        if (const uint32_t g = t.Kid(n, "tblGrid")) for (uint32_t k = t[g].kid; k && tb.cols.size() < 256; k = t[k].next) if (t.Name(k) == "gridCol") tb.cols.push_back(std::max(0.f, Twips(t.At(k, "w:w"))));
        std::vector<uint32_t> rows;
        Rows(n, rows, 0);
        std::map<int, std::pair<size_t, size_t>> open;   // column -> the cell that goes on downwards
        for (size_t r = 0; r < rows.size() && !full_; ++r) {
            const uint32_t rp = t.Kid(rows[r], "trPr");
            if (t.Kid(rp, "del")) continue;
            Row row;
            row.height = std::max(0.f, Twips(t.At(t.Kid(rp, "trHeight"), "w:val")));
            int col = atoi(t.Val(rp, "gridBefore").c_str());
            std::vector<uint32_t> cells;
            CellsOf(rows[r], cells, 0);
            for (size_t c = 0; c < cells.size() && col < 256; ++c) {
                const uint32_t cp = t.Kid(cells[c], "tcPr");
                const auto span = t.Val(cp, "gridSpan");
                Cell cell;
                cell.col = col;
                cell.span = std::clamp(span.empty() ? 1 : atoi(span.c_str()), 1, 256 - col);
                col += cell.span;
                while (tb.cols.size() < size_t(col)) tb.cols.push_back(Twips(t.At(t.Kid(cp, "tcW"), "w:w")) / cell.span);
                const uint32_t merge = t.Kid(cp, "vMerge");
                if (merge && t.At(merge, "w:val") != "restart") {
                    if (auto o = open.find(cell.col); o != open.end()) ++tb.rows[o->second.first].cells[o->second.second].rows;
                    continue;
                }
                const Part* p = &whole;
                auto use = [&](const char* k) { if (auto i = parts.find(k); i != parts.end()) p = &i->second; };
                if (bands) use((r - (head ? 1 : 0)) % 2 == 0 ? "band1Horz" : "band2Horz");
                if (firstCol && c == 0) use("firstCol");
                if (lastCol && c + 1 == cells.size()) use("lastCol");
                if (foot && r + 1 == rows.size()) use("lastRow");
                if (head && r == 0) use("firstRow");
                cell.fill = p->fill;
                if (const uint32_t s = t.Kid(cp, "shd")) cell.fill = Shade(t, s);
                const auto va = t.Val(cp, "vAlign");
                cell.valign = va == "center" ? 1 : va == "bottom" ? 2 : 0;
                Edges own = p->lines;
                Lines(t, t.Kid(cp, "tcBorders"), own);
                const bool outer[4] = {cell.col == 0, r == 0, c + 1 == cells.size(), r + 1 == rows.size()};
                for (int i = 0; i < 4; ++i) { const Edge& e = own.e[i].set ? own.e[i] : outer[i] ? all.e[i] : all.e[i == 0 || i == 2 ? 5 : 4]; cell.edge[i] = e.color; }
                const TableCtx tc{p->words ? &p->look : nullptr};
                Blocks(cells[c], cell.blocks, &tc, depth + 1);
                if (merge) open[cell.col] = {tb.rows.size(), row.cells.size()}; else open.erase(cell.col);
                row.cells.push_back(std::move(cell));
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
    void Rows(uint32_t n, std::vector<uint32_t>& out, int depth) const {
        for (uint32_t k = (*t_)[n].kid; k && depth < 20 && out.size() < 20000; k = (*t_)[k].next) {
            if (t_->Name(k) == "tr") out.push_back(k);
            else if (t_->Name(k) == "sdt") Rows(t_->Kid(k, "sdtContent"), out, depth + 1);
            else if (t_->Name(k) == "ins" || t_->Name(k) == "customXml") Rows(k, out, depth + 1);
        }
    }
    void CellsOf(uint32_t n, std::vector<uint32_t>& out, int depth) const {
        for (uint32_t k = n ? (*t_)[n].kid : 0; k && depth < 20; k = (*t_)[k].next) {
            if (t_->Name(k) == "tc") out.push_back(k);
            else if (t_->Name(k) == "sdt") CellsOf(t_->Kid(k, "sdtContent"), out, depth + 1);
            else if (t_->Name(k) == "customXml") CellsOf(k, out, depth + 1);
        }
    }

    void Notes(const Tree* t, const char* name, const std::vector<std::string>& used) {
        if (!t || used.empty()) return;
        Block rule;
        rule.kind = Block::Rule;
        out_.blocks.push_back(rule);
        t_ = t;
        std::map<std::string, uint32_t> all;
        for (uint32_t k = (*t)[t->Root()].kid; k; k = (*t)[k].next) if (t->Name(k) == name) all[t->At(k, "w:id")] = k;
        const Rels was = std::move(rels_);
        rels_.clear();
        for (size_t i = 0; i < used.size() && !full_; ++i) {
            const auto it = all.find(used[i]);
            if (it == all.end()) continue;
            const size_t at = out_.blocks.size();
            Blocks(it->second, out_.blocks, nullptr, 0);
            if (at < out_.blocks.size() && out_.blocks[at].kind != Block::Grid) {
                Block& b = out_.blocks[at];
                b.label = name[0] == 'f' ? std::to_wstring(i + 1) : Count(int(i) + 1, "lowerRoman");
                b.labelLook = b.runs.empty() ? base_ : b.runs[0].look;
                b.left = std::max(b.left, 24.f);
                b.first = -24;
            }
        }
        rels_ = was;
    }

    Package& p_;
    Page& out_;
    Rels rels_;
    const Tree* t_ = nullptr;
    const Tree* num_ = nullptr;
    std::unique_ptr<Tree> styles_;
    Fonts fonts_;
    Look base_;
    Format basePara_;
    std::string normal_;
    std::map<std::string, StyleDef> defs_;
    std::map<std::string, Resolved> resolved_;
    std::map<int, std::map<int, Level>> abstract_;
    std::map<int, Numbers> nums_;
    std::map<int, std::map<int, int>> counts_;
    std::set<std::pair<int, int>> seen_;
    std::vector<std::string> feet_, ends_;
    size_t steps_ = 0;
    bool full_ = false;
};

} // namespace

bool ReadDocx(const std::wstring& path, Page& p, std::wstring& err, const Stop& stop) {
    Package z(stop);
    if (!z.z.Open(path, 100000, &err)) return false;
    Docx d(z, p);
    if (!d.Read()) { err = L"not a Word document"; return false; }
    if (stop()) return false;
    p.status = d.onlyMargins ? L"Word document  ·  only headers and footers" : !p.chars && p.pictures.empty() ? L"Word document  ·  empty" : L"Word document";
    if (p.blocks.empty()) p.blocks.emplace_back();
    p.info = ReadOfficeInfo(path);
    return true;
}

} // namespace glimpse::fil::page
