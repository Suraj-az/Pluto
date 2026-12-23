#include "fil_epub.h"
#include "fil_comic.h"
#include "fil_flow.h"
#include "fil_package.h"
#include "core/util.h"
#include <algorithm>
#include <array>
#include <unordered_map>
#include <unordered_set>

namespace glimpse::fil::epub {
namespace {

using namespace page;
using opc::Local;
using opc::Wide;
using page::Block;

constexpr size_t kPartBytes = 24u << 20, kBookBytes = 256u << 20, kBookChars = 40u << 20, kBlocks = 200000, kSpine = 10000;

// ---------------------------------------------------------------- names and characters
std::wstring Unescape(const std::string& s) {   // %20 in a reference
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit(uint8_t(s[i + 1])) && isxdigit(uint8_t(s[i + 2]))) { o += char(strtoul(s.substr(i + 1, 2).c_str(), nullptr, 16)); i += 2; }
        else o += s[i];
    }
    return Wide(o);
}
std::wstring Folder(const std::wstring& part) { const size_t p = part.rfind(L'/'); return p == std::wstring::npos ? L"" : part.substr(0, p + 1); }
// A reference seen from a part, as a part name. "" = leaves the book or isn't inside it. frag: what follows '#'.
std::wstring Resolve(const std::wstring& from, const std::string& ref, std::wstring* frag = nullptr) {
    const size_t h = ref.find('#');
    if (frag) *frag = h == std::string::npos ? L"" : Unescape(ref.substr(h + 1));
    std::string head = ref.substr(0, h);
    if (const size_t q = head.find('?'); q != std::string::npos) head.resize(q);
    if (head.empty()) return h == 0 ? from : L"";
    if (const size_t c = head.find(':'); c != std::string::npos && c < head.find('/')) return {};
    if (head.starts_with("//")) return {};
    const std::wstring all = head[0] == '/' ? Unescape(head.substr(1)) : Folder(from) + Unescape(head);
    std::vector<std::wstring> parts;
    for (size_t p = 0; p <= all.size();) {
        const size_t q = std::min(all.find(L'/', p), all.size());
        const std::wstring one = all.substr(p, q - p);
        p = q + 1;
        if (one == L"..") { if (parts.empty()) return {}; parts.pop_back(); }
        else if (!one.empty() && one != L".") parts.push_back(one);
    }
    std::wstring o;
    for (auto& s : parts) o += (o.empty() ? L"" : L"/") + s;
    return o;
}
std::wstring Trim(std::wstring s) {
    std::wstring o;
    for (const wchar_t c : s) if (iswspace(c) && c != 0xA0) { if (!o.empty() && o.back() != L' ') o += L' '; } else o += c;
    if (!o.empty() && o.back() == L' ') o.pop_back();
    return o;
}

// The names of HTML that XML doesn't know. Those of ISO 8859-1 in order from U+00A0 on, then the others.
uint32_t Entity(std::string_view n) {
    static const auto all = [] {
        std::unordered_map<std::string, uint32_t> m;
        uint32_t c = 0xA0;
        auto each = [](const char* s, auto f) { for (const char* p = s; *p;) { const char* e = p; while (*e && *e != ' ') ++e; f(std::string(p, e)); p = *e ? e + 1 : e; } };
        each("nbsp iexcl cent pound curren yen brvbar sect uml copy ordf laquo not shy reg macr deg plusmn sup2 sup3 acute micro para middot cedil sup1 ordm raquo frac14 frac12 frac34 iquest "
             "Agrave Aacute Acirc Atilde Auml Aring AElig Ccedil Egrave Eacute Ecirc Euml Igrave Iacute Icirc Iuml ETH Ntilde Ograve Oacute Ocirc Otilde Ouml times Oslash Ugrave Uacute Ucirc Uuml Yacute THORN szlig "
             "agrave aacute acirc atilde auml aring aelig ccedil egrave eacute ecirc euml igrave iacute icirc iuml eth ntilde ograve oacute ocirc otilde ouml divide oslash ugrave uacute ucirc uuml yacute thorn yuml",
             [&](std::string s) { m[s] = c++; });
        c = 0x391;
        each("Alpha Beta Gamma Delta Epsilon Zeta Eta Theta Iota Kappa Lambda Mu Nu Xi Omicron Pi Rho - Sigma Tau Upsilon Phi Chi Psi Omega", [&](std::string s) { m[s] = c++; });
        c = 0x3B1;
        each("alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi omicron pi rho sigmaf sigma tau upsilon phi chi psi omega", [&](std::string s) { m[s] = c++; });
        for (auto [k, v] : std::initializer_list<std::pair<const char*, uint32_t>>{{"OElig", 0x152}, {"oelig", 0x153}, {"Scaron", 0x160}, {"scaron", 0x161}, {"Yuml", 0x178}, {"fnof", 0x192}, {"circ", 0x2C6}, {"tilde", 0x2DC},
             {"ensp", 0x2002}, {"emsp", 0x2003}, {"thinsp", 0x2009}, {"zwnj", 0x200C}, {"zwj", 0x200D}, {"lrm", 0x200E}, {"rlm", 0x200F}, {"ndash", 0x2013}, {"mdash", 0x2014}, {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"sbquo", 0x201A},
             {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"bdquo", 0x201E}, {"dagger", 0x2020}, {"Dagger", 0x2021}, {"bull", 0x2022}, {"hellip", 0x2026}, {"permil", 0x2030}, {"prime", 0x2032}, {"Prime", 0x2033}, {"lsaquo", 0x2039},
             {"rsaquo", 0x203A}, {"oline", 0x203E}, {"frasl", 0x2044}, {"euro", 0x20AC}, {"trade", 0x2122}, {"larr", 0x2190}, {"uarr", 0x2191}, {"rarr", 0x2192}, {"darr", 0x2193}, {"harr", 0x2194}, {"rArr", 0x21D2}, {"hArr", 0x21D4},
             {"forall", 0x2200}, {"part", 0x2202}, {"exist", 0x2203}, {"empty", 0x2205}, {"nabla", 0x2207}, {"isin", 0x2208}, {"prod", 0x220F}, {"sum", 0x2211}, {"minus", 0x2212}, {"lowast", 0x2217}, {"radic", 0x221A}, {"infin", 0x221E},
             {"cap", 0x2229}, {"cup", 0x222A}, {"int", 0x222B}, {"there4", 0x2234}, {"sim", 0x223C}, {"cong", 0x2245}, {"asymp", 0x2248}, {"ne", 0x2260}, {"equiv", 0x2261}, {"le", 0x2264}, {"ge", 0x2265}, {"sub", 0x2282}, {"sup", 0x2283},
             {"loz", 0x25CA}, {"spades", 0x2660}, {"clubs", 0x2663}, {"hearts", 0x2665}, {"diams", 0x2666}}) m[k] = v;
        return m;
    }();
    const auto i = all.find(std::string(n));
    return i == all.end() ? 0 : i->second;
}
std::wstring Text(std::string_view t, bool raw) {
    std::string o;
    if (raw) return Utf8ToWide(t.data(), t.size());
    for (size_t p = 0; p < t.size();) {
        const size_t a = std::min(t.find('&', p), t.size());
        o.append(t.substr(p, a - p));
        if (a == t.size()) break;
        const size_t s = t.find(';', a);
        if (s == std::string_view::npos || s - a > 12) { o += '&'; p = a + 1; continue; }
        if (const uint32_t c = Entity(t.substr(a + 1, s - a - 1))) doc::AppendUtf8(o, c);
        else doc::AppendText(o, t.substr(a, s - a + 1));
        p = s + 1;
    }
    return Utf8ToWide(o.c_str(), o.size());
}
// XHTML may come in UTF-16 or in an old code page that its first line names.
bool Has(const std::wstring& list, const wchar_t* word) { return (L" " + list + L" ").find(std::wstring(L" ") + word + L" ") != std::wstring::npos; }

} // namespace

void ToUtf8(std::string& s) {
    UINT cp = 0;
    std::wstring w;
    if (s.size() > 3 && (uint8_t(s[0]) == 0xFF || uint8_t(s[0]) == 0xFE) && (uint8_t(s[1]) == 0xFE || uint8_t(s[1]) == 0xFF)) {
        const bool big = uint8_t(s[0]) == 0xFE;
        for (size_t i = 2; i + 1 < s.size(); i += 2) w += big ? wchar_t(uint8_t(s[i]) << 8 | uint8_t(s[i + 1])) : wchar_t(uint8_t(s[i + 1]) << 8 | uint8_t(s[i]));
    } else {
        const std::string head = s.substr(0, 200);
        const size_t e = head.find("encoding=");
        if (e == std::string::npos || head.find("?>") < e) return;
        std::string n = head.substr(e + 10, head.find_first_of("\"'", e + 10) - e - 10);
        for (auto& c : n) c = char(tolower(uint8_t(c)));
        if (n == "iso-8859-1" || n == "latin1" || n == "us-ascii") cp = 1252;
        else if (n.starts_with("iso-8859-")) cp = 28590 + UINT(atoi(n.c_str() + 9));
        else if (n.starts_with("windows-")) cp = UINT(atoi(n.c_str() + 8));
        else if (n == "koi8-r") cp = 20866;
        else if (n == "koi8-u") cp = 21866;
        else if (n == "shift_jis") cp = 932;
        else if (n == "gb2312" || n == "gbk") cp = 936;
        else if (n == "big5") cp = 950;
        if (!cp || !IsValidCodePage(cp)) return;
        const int k = MultiByteToWideChar(cp, 0, s.data(), int(s.size()), nullptr, 0);
        w.resize(size_t(std::max(k, 0)));
        MultiByteToWideChar(cp, 0, s.data(), int(s.size()), w.data(), k);
    }
    s = WideToUtf8(w);
}

// ---------------------------------------------------------------- the package
bool Open(opc::Package& z, Book& b, std::wstring& err, bool toc) {
    std::string xml;
    std::wstring opf;
    doc::Tag t;
    std::string_view text;
    if (z.Read(L"META-INF/container.xml", xml, 1u << 20)) {
        ToUtf8(xml);
        doc::Xml x(xml);
        for (int k; opf.empty() && (k = x.Next(t, text)) != 0;) if (k == 1 && Local(t.qname) == "rootfile") opf = Resolve(L"", doc::Attr(t.attrs, "full-path"));
    }
    if (opf.empty() || !z.z.Find(opf.c_str())) for (auto& e : z.z.Entries()) if (e.name.size() > 4 && _wcsicmp(e.name.c_str() + e.name.size() - 4, L".opf") == 0) { opf = e.name; break; }
    if (opf.empty() || !z.Read(opf, xml, kPartBytes)) { err = L"no book in it"; return false; }
    ToUtf8(xml);
    std::string at, value, ncx, coverId;
    std::wstring guide, creators;
    InfoSection s;
    s.title = L"Book";
    std::map<std::string, std::wstring> meta;
    doc::Xml x(xml);
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k != 1) { if (!at.empty() && value.size() < 20000) { if (k == 2) doc::AppendText(value, text); else value.append(text); } continue; }
        const auto name = Local(t.qname);
        if (t.close) {
            if (!at.empty() && at == name) { const std::wstring v = Trim(Wide(value)); if (!v.empty()) { auto& m = meta[at]; if (at == "creator" || at == "subject" || at == "contributor") m += (m.empty() ? L"" : L", ") + v; else if (m.empty()) m = v; } }
            at.clear();
            continue;
        }
        value.clear();
        if (name == "item") {
            Item i{Resolve(opf, doc::Attr(t.attrs, "href")), Wide(doc::Attr(t.attrs, "media-type")), Wide(doc::Attr(t.attrs, "properties"))};
            if (Has(i.props, L"cover-image")) b.cover = i.part;
            b.items.emplace(doc::Attr(t.attrs, "id"), std::move(i));
        } else if (name == "itemref") {
            auto& to = doc::Attr(t.attrs, "linear") == "no" ? b.aside : b.spine;
            if (to.size() < kSpine) to.push_back(doc::Attr(t.attrs, "idref"));
        } else if (name == "spine") {
            ncx = doc::Attr(t.attrs, "toc");
            b.rightToLeft = doc::Attr(t.attrs, "page-progression-direction") == "rtl";
        } else if (name == "reference") { if (doc::Attr(t.attrs, "type") == "cover") guide = Resolve(opf, doc::Attr(t.attrs, "href")); }
        else if (name == "meta") {
            const auto n = doc::Attr(t.attrs, "name"), prop = doc::Attr(t.attrs, "property"), c = doc::Attr(t.attrs, "content");
            if (n == "cover") coverId = c;
            else if (n == "fixed-layout" && c == "true") b.fixed = true;
            else if (n == "calibre:series") meta["series"] = Wide(c);
            else if (n == "calibre:series_index") meta["number"] = Wide(c);
            at = prop == "rendition:layout" ? "layout" : "";
            if (!at.empty()) at = "meta";   // closes as </meta>
        } else at = t.self ? "" : std::string(name);
    }
    if (meta["meta"] == L"pre-paginated") b.fixed = true;
    if (b.cover.empty()) if (const auto i = b.items.find(coverId); i != b.items.end()) b.cover = i->second.part;
    if (b.cover.empty()) b.cover = guide;
    b.title = meta["title"];
    b.author = meta["creator"];
    if (!meta["number"].empty() && !meta["series"].empty()) meta["series"] += L" " + (meta["number"].ends_with(L".0") ? meta["number"].substr(0, meta["number"].size() - 2) : meta["number"]);
    for (auto [k2, n] : {std::pair{"title", L"Title"}, {"creator", L"Author"}, {"series", L"Series"}, {"publisher", L"Publisher"}, {"date", L"Date"}, {"language", L"Language"}, {"subject", L"Subject"}, {"identifier", L"Identifier"}, {"rights", L"Rights"}, {"description", L"Description"}}) {
        std::wstring v = meta[k2];
        if (k2 == std::string("description")) { bool in = false; std::wstring o; for (const wchar_t c : v) { if (c == L'<') in = true; if (!in) o += c; if (c == L'>') { in = false; o += L' '; } } v = Trim(o); }
        if (k2 == std::string("date") && v.size() > 10 && v[10] == L'T') v.resize(10);
        if (v.size() > 1500) v = v.substr(0, 1500) + L"…";
        if (!v.empty()) s.rows.push_back({n, v});
    }
    if (!s.rows.empty()) b.info.push_back(std::move(s));
    std::erase_if(b.spine, [&](const std::string& i) { return !b.items.count(i); });
    std::erase_if(b.aside, [&](const std::string& i) { return !b.items.count(i); });
    if (b.spine.empty()) { err = L"the book lists no pages"; return false; }

    // Fonts are often scrambled, which doesn't matter here. Anything else that is encrypted belongs to a shop's reader.
    if (z.Read(L"META-INF/encryption.xml", xml, 4u << 20)) {
        std::unordered_set<std::wstring> texts;
        for (auto& i : b.spine) texts.insert(ToLower(b.items[i].part));
        std::string how;
        doc::Xml e(xml);
        for (int k; (k = e.Next(t, text)) != 0;) {
            if (k != 1 || t.close) continue;
            if (Local(t.qname) == "EncryptionMethod") how = doc::Attr(t.attrs, "Algorithm");
            else if (Local(t.qname) == "CipherReference" && how.find("obfuscation") == std::string::npos && how.find("RC") == std::string::npos && texts.count(ToLower(Resolve(L"", doc::Attr(t.attrs, "URI"))))) b.locked = true;
        }
        if (b.locked) { err = kShop; return false; }
    }
    if (!toc) return true;

    // The table of contents: a page of the book with nested lists, or the older .ncx file.
    std::wstring nav, old;
    for (auto& [id, i] : b.items) { if (Has(i.props, L"nav")) nav = i.part; if (id == ncx || (old.empty() && i.type == L"application/x-dtbncx+xml")) old = i.part; }
    if (!nav.empty() && z.Read(nav, xml, kPartBytes)) {
        ToUtf8(xml);
        doc::Xml n(xml);
        int depth = 0, in = 0;
        std::string href;
        std::wstring words;
        bool link = false;
        for (int k; (k = n.Next(t, text)) != 0 && b.toc.size() < 20000;) {
            if (k != 1) { if (link) words += Text(text, k == 3); continue; }
            const auto name = Local(t.qname);
            if (name == "nav") { if (t.close) { if (in) break; } else { const auto type = doc::Attr(t.attrs, "epub:type"); in = type.empty() || type.find("toc") != std::string::npos; depth = 0; } }
            else if (!in) continue;
            else if (name == "ol") depth += t.close ? -1 : 1;
            else if (name == "a" && !t.close) { href = doc::Attr(t.attrs, "href"); link = true; words.clear(); }
            else if (name == "a" && link) {
                link = false;
                std::wstring frag;
                const std::wstring part = Resolve(nav, href, &frag);
                if (words = Trim(words); !words.empty() && !part.empty()) b.toc.push_back({words, part + (frag.empty() ? L"" : L"#" + frag), std::max(0, depth - 1)});
            }
        }
    }
    if (b.toc.empty() && !old.empty() && z.Read(old, xml, kPartBytes)) {
        ToUtf8(xml);
        doc::Xml n(xml);
        int depth = 0;
        bool words = false;
        std::wstring name;
        for (int k; (k = n.Next(t, text)) != 0 && b.toc.size() < 20000;) {
            if (k != 1) { if (words) name += Text(text, k == 3); continue; }
            const auto q = Local(t.qname);
            if (q == "navPoint") { depth += t.close ? -1 : 1; if (!t.close) name.clear(); }
            else if (q == "text") words = !t.close && depth > 0;
            else if (q == "content" && !t.close && depth > 0) {
                std::wstring frag;
                const std::wstring part = Resolve(old, doc::Attr(t.attrs, "src"), &frag);
                if (name = Trim(name); !name.empty() && !part.empty()) b.toc.push_back({name, part + (frag.empty() ? L"" : L"#" + frag), depth - 1});
            }
        }
    }
    return true;
}

namespace {

// What a page of the book shows, at a glance: its pictures and how much text there is.
void Glance(const std::wstring& part, const std::string& xml, std::vector<std::wstring>& pics, size_t& letters) {
    doc::Xml x(xml);
    doc::Tag t;
    std::string_view text;
    int off = 0;
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k != 1) { if (!off) for (const char c : text) letters += uint8_t(c) > ' '; continue; }
        const auto n = Local(t.qname);
        if (n == "head" || n == "script" || n == "style") { if (!t.self) off += t.close ? -1 : 1; }
        else if (!t.close && (n == "img" || n == "image")) {
            auto ref = doc::Attr(t.attrs, n == "img" ? "src" : "xlink:href");
            if (ref.empty()) ref = doc::Attr(t.attrs, "href");
            if (const auto p = Resolve(part, ref); !p.empty()) pics.push_back(p);
        }
    }
}
bool IsPicture(const std::wstring& type) { return type.starts_with(L"image/"); }

} // namespace

std::vector<std::wstring> Pictures(opc::Package& z, const Book& b) {
    std::vector<std::wstring> all;
    std::string xml;
    if (b.spine.size() < 3 && !b.fixed) return {};
    size_t bare = 0;
    for (auto& id : b.spine) {
        const Item& i = b.items.at(id);
        if (IsPicture(i.type)) { if (i.type == L"image/svg+xml") return {}; all.push_back(i.part); continue; }
        std::vector<std::wstring> pics;
        size_t letters = 0;
        if (!z.Read(i.part, xml, kPartBytes)) return {};
        if (Has(i.props, L"nav")) continue;
        ToUtf8(xml);
        Glance(i.part, xml, pics, letters);
        if (letters > 80 || pics.size() > 1 || (pics.empty() && ++bare > 2)) return {};
        if (!pics.empty()) { if (!comic::IsPage(pics[0])) return {}; all.push_back(pics[0]); }
    }
    return all.size() < 3 ? std::vector<std::wstring>() : all;
}

std::wstring CoverPart(opc::Package& z, const Book& b) {
    std::string xml;
    auto first = [&](const std::wstring& part) -> std::wstring {   // of a page
        std::vector<std::wstring> pics;
        size_t letters = 0;
        if (!z.Read(part, xml, 4u << 20)) return {};
        ToUtf8(xml);
        Glance(part, xml, pics, letters);
        return pics.empty() ? std::wstring() : pics[0];
    };
    auto isPage = [](const std::wstring& p) { const auto l = ToLower(p); return l.ends_with(L"html") || l.ends_with(L".htm") || l.ends_with(L".xml"); };
    if (!b.cover.empty()) { if (!isPage(b.cover)) return b.cover; if (auto p = first(b.cover); !p.empty()) return p; }
    const Item& i = b.items.at(b.spine[0]);
    return IsPicture(i.type) ? i.part : first(i.part);
}

// ---------------------------------------------------------------- style sheets: the part of CSS that matters for reading
namespace {

enum Prop : uint8_t { Align, FontStyle, Weight, Size, Family, Indent, Left, Right, Top, Bottom, Color, Display, Deco, Variant, White, Valign, Direction, ListType, Transform };
struct Decl { Prop p; std::string v; bool strong; };
struct Compound { std::string tag, id; std::vector<std::string> classes; };
struct Rule { std::vector<Compound> chain; int weight = 0; std::shared_ptr<std::vector<Decl>> decls; };
struct Sheet { std::vector<Rule> rules; std::unordered_map<std::string, std::vector<uint32_t>> by; };

std::string Lower(std::string_view s) { std::string o(s); for (auto& c : o) c = char(tolower(uint8_t(c))); return o; }
std::string Strip(std::string_view s) { while (!s.empty() && uint8_t(s.front()) <= ' ') s.remove_prefix(1); while (!s.empty() && uint8_t(s.back()) <= ' ') s.remove_suffix(1); return std::string(s); }

void Declarations(std::string_view s, std::vector<Decl>& out) {
    static const std::unordered_map<std::string, Prop> names = {{"text-align", Align}, {"font-style", FontStyle}, {"font-weight", Weight}, {"font-size", Size}, {"font-family", Family}, {"text-indent", Indent}, {"margin-left", Left},
        {"margin-right", Right}, {"margin-top", Top}, {"margin-bottom", Bottom}, {"padding-left", Left}, {"color", Color}, {"display", Display}, {"text-decoration", Deco}, {"text-decoration-line", Deco}, {"font-variant", Variant},
        {"white-space", White}, {"vertical-align", Valign}, {"direction", Direction}, {"list-style-type", ListType}, {"list-style", ListType}, {"text-transform", Transform}};
    for (size_t p = 0; p < s.size();) {
        const size_t e = std::min(s.find(';', p), s.size()), c = s.find(':', p);
        if (c < e) {
            const std::string n = Lower(Strip(s.substr(p, c - p)));
            std::string v = Lower(Strip(s.substr(c + 1, e - c - 1)));
            bool strong = false;
            if (const size_t i = v.find('!'); i != std::string::npos) { strong = true; v = Strip(v.substr(0, i)); }
            if (n == "margin") {
                std::vector<std::string> q(1);
                for (const char ch : v) if (ch == ' ') { if (!q.back().empty()) q.emplace_back(); } else q.back() += ch;
                if (q.back().empty() && q.size() > 1) q.pop_back();
                const size_t k = q.size();
                out.push_back({Top, q[0], strong});
                out.push_back({Right, q[k > 1], strong});
                out.push_back({Bottom, q[k > 2 ? 2 : 0], strong});
                out.push_back({Left, q[k > 3 ? 3 : k > 1], strong});
            } else if (n == "font") {
                if (v.find("italic") != std::string::npos) out.push_back({FontStyle, "italic", strong});
                if (v.find("bold") != std::string::npos) out.push_back({Weight, "bold", strong});
            } else if (const auto i = names.find(n); i != names.end() && !v.empty()) out.push_back({i->second, v, strong});
        }
        p = e + 1;
    }
}
bool Selector(std::string_view s, Rule& r) {
    if (s.find_first_of(":[+~*") != std::string_view::npos) return false;   // siblings, attributes, states: rare in books
    for (size_t p = 0; p < s.size();) {
        while (p < s.size() && (uint8_t(s[p]) <= ' ' || s[p] == '>')) ++p;
        size_t e = p;
        while (e < s.size() && uint8_t(s[e]) > ' ' && s[e] != '>') ++e;
        if (e == p) break;
        Compound c;
        std::string* to = &c.tag;
        for (size_t i = p; i < e; ++i) {
            if (s[i] == '.') { c.classes.emplace_back(); to = &c.classes.back(); r.weight += 10; }
            else if (s[i] == '#') { to = &c.id; r.weight += 100; }
            else *to += s[i];
        }
        c.tag = Lower(c.tag);
        r.weight += !c.tag.empty();
        r.chain.push_back(std::move(c));
        p = e;
    }
    return !r.chain.empty() && r.chain.size() <= 8;
}
void Parse(std::string css, Sheet& to) {
    for (size_t p = 0; (p = css.find("/*", p)) != std::string::npos;) { const size_t e = css.find("*/", p + 2); css.erase(p, e == std::string::npos ? std::string::npos : e + 2 - p); }
    std::string_view s(css);
    for (size_t p = 0; p < s.size() && to.rules.size() < 20000;) {
        const size_t o = s.find_first_of("{;}", p);
        if (o == std::string_view::npos) break;
        if (s[o] != '{') { p = o + 1; continue; }   // @import, @charset, the end of a @media block
        const std::string head = Strip(s.substr(p, o - p));
        if (!head.empty() && head[0] == '@') {
            const std::string l = Lower(head);
            if (l.starts_with("@media") && l.find("print") == std::string::npos && l.find("amzn") == std::string::npos && l.find("width") == std::string::npos && l.find("scheme") == std::string::npos) { p = o + 1; continue; }   // its rules count
            int deep = 1;
            size_t q = o + 1;
            for (; q < s.size() && deep; ++q) deep += s[q] == '{' ? 1 : s[q] == '}' ? -1 : 0;
            p = q;
            continue;
        }
        const size_t e = std::min(s.find('}', o), s.size());
        auto d = std::make_shared<std::vector<Decl>>();
        Declarations(s.substr(o + 1, e - o - 1), *d);
        if (!d->empty())
            for (size_t a = 0; a <= head.size();) {
                const size_t c = std::min(head.find(',', a), head.size());
                Rule r;
                if (Selector(std::string_view(head).substr(a, c - a), r)) {
                    r.decls = d;
                    const Compound& last = r.chain.back();
                    to.by[!last.id.empty() ? "#" + last.id : !last.classes.empty() ? "." + last.classes[0] : last.tag].push_back(uint32_t(to.rules.size()));
                    to.rules.push_back(std::move(r));
                }
                a = c + 1;
            }
        p = e + 1;
    }
}

// ---------------------------------------------------------------- pages into paragraphs
struct Style {
    Look look;
    uint8_t align = 0;
    float indent = 0, left = 0, right = 0;
    bool pre = false, hidden = false, rtl = false, upper = false;
};
struct Open_ {   // an element that isn't closed yet
    std::string tag, id;
    std::vector<std::string> classes;
    Style was;                 // of what surrounds it
    float bottom = 0;
    bool block = false, link = false;
    int list = -1;
};

constexpr float kBase = 12;    // points

class Writer {
public:
    Writer(opc::Package& z, const Book& b, Page& p, const Loose* loose = nullptr) : z_(z), b_(b), p_(p), loose_(loose) { base_.look.size = kBase; base_.look.font = L"Georgia"; }

    bool Full() const { return p_.chars > kBookChars || p_.paragraphs > kBlocks || bytes_ > kBookBytes; }
    void Part(const Item& i) {
        if (Full()) { cut_ = true; return; }
        place_.push_back({i.part, p_.paragraphs});
        gap_ = p_.blocks.empty() ? 0.f : 64.f;
        if (IsPicture(i.type)) { Picture_(i.part, nullptr, 0, 0); End(); return; }
        if (!Get(i.part, xml_, kPartBytes)) { missing_ = true; return; }
        bytes_ += xml_.size();
        ToUtf8(xml_);
        part_ = i.part;
        sheets_.clear();
        now_ = base_;
        open_.clear();
        tables_.clear();
        lists_.clear();
        Walk();
        End();
        while (!tables_.empty()) CloseTable();
    }
    void Finish(const std::vector<TocEntry>& toc) {
        std::unordered_set<std::wstring> want;
        for (auto& l : p_.links) if (l[0] == L'#') want.insert(ToLower(l.substr(1)));
        for (auto& t : toc) want.insert(ToLower(t.target));
        std::unordered_map<std::wstring, size_t> at;
        for (auto& [n, leaf] : place_) { auto l = ToLower(n); if (want.count(l) && at.emplace(l, leaf).second) p_.marks.push_back({n, leaf}); }
        for (auto& t : toc) {
            auto i = at.find(ToLower(t.target));
            if (i == at.end()) if (const size_t h = t.target.find(L'#'); h != std::wstring::npos) {   // the place is missing: its page
                const auto page = ToLower(t.target.substr(0, h));
                for (auto& [n, leaf] : place_) if (ToLower(n) == page) { p_.chapters.push_back({t.title, leaf, t.depth}); break; }
                continue;
            }
            if (i != at.end()) p_.chapters.push_back({t.title, i->second, t.depth});
        }
        if (p_.chapters.empty())   // no table of contents: the files the book is made of
            for (auto& [n, leaf] : place_) if (n.find(L'#') == std::wstring::npos) p_.chapters.push_back({L"Section " + std::to_wstring(p_.chapters.size() + 1), leaf, 0});
        std::stable_sort(p_.chapters.begin(), p_.chapters.end(), [](auto& a, auto& b) { return a.leaf < b.leaf; });
        if (cut_) p_.cut = L"the end of a very long book";
        else if (media_) p_.cut = L"sound and video";
        else if (missing_) p_.cut = L"pages missing in the file";
    }

private:
    bool Get(const std::wstring& part, std::string& out, size_t cap) {
        if (!loose_) return z_.Read(part, out, cap);
        const auto i = loose_->parts.find(part);
        out = i == loose_->parts.end() ? std::string() : *i->second;
        return i != loose_->parts.end();
    }
    struct Grid { Table t; std::vector<int> held; int col = 0; Style was; bool cell = false; };
    struct List { bool numbered = false; int n = 0; char kind = 0; };

    std::vector<Block>& Sink() {
        if (tables_.empty() || !tables_.back().cell) return p_.blocks;
        return tables_.back().t.rows.back().cells.back().blocks;
    }
    float Em() const { return now_.look.size * 96 / 72; }
    float Length(const std::string& v, float missing, float whole) const {
        char* e = nullptr;
        const float n = strtof(v.c_str(), &e);
        if (e == v.c_str() || !std::isfinite(n)) return missing;
        const std::string_view u(e);
        const float d = u.starts_with("rem") ? n * kBase * 96 / 72 : u.starts_with("em") ? n * Em() : u.starts_with("ex") ? n * Em() / 2 : u.starts_with("pt") ? n * 96 / 72 : u.starts_with("%") ? n * whole / 100 : u.starts_with("px") ? n
                      : u.starts_with("in") ? n * 96 : u.starts_with("cm") ? n * 37.8f : u.starts_with("mm") ? n * 3.78f : n == 0 ? 0 : missing;
        return std::clamp(d, -200.f, 400.f);
    }

    bool Match(const Rule& r, size_t depth) const {   // the element open_[depth - 1] and what is around it
        auto fits = [](const Compound& c, const Open_& e) {
            if ((!c.tag.empty() && c.tag != e.tag) || (!c.id.empty() && c.id != e.id)) return false;
            for (auto& k : c.classes) if (std::find(e.classes.begin(), e.classes.end(), k) == e.classes.end()) return false;
            return true;
        };
        size_t k = r.chain.size() - 1, d = depth - 1;
        if (!fits(r.chain[k], open_[d])) return false;
        while (k > 0) { --k; bool ok = false; while (d > 0 && !ok) ok = fits(r.chain[k], open_[--d]); if (!ok) return false; }
        return true;
    }
    void Styled(std::string_view attrs, float& top, float& bottom, bool& block) {
        struct Hit { int weight; size_t order; const std::vector<Decl>* d; };
        std::vector<Hit> hits;
        const Open_& e = open_.back();
        size_t order = 0;
        for (auto& s : sheets_) {
            auto look = [&](const std::string& key) {
                const auto i = s->by.find(key);
                if (i != s->by.end()) for (const uint32_t n : i->second) if (Match(s->rules[n], open_.size())) hits.push_back({s->rules[n].weight, order + n, s->rules[n].decls.get()});
            };
            look(e.tag);
            if (!e.id.empty()) look("#" + e.id);
            for (auto& c : e.classes) look("." + c);
            order += s->rules.size();
        }
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.weight != b.weight ? a.weight < b.weight : a.order < b.order; });
        std::vector<Decl> own;
        if (const auto st = doc::Attr(attrs, "style"); !st.empty()) Declarations(st, own);
        hits.push_back({1 << 20, 0, &own});
        for (const bool strong : {false, true}) {
            for (auto& h : hits) for (auto& d : *h.d) if (d.strong == strong && d.p == Size) Set(d, top, bottom, block);   // em counts from it
            for (auto& h : hits) for (auto& d : *h.d) if (d.strong == strong && d.p != Size) Set(d, top, bottom, block);
        }
    }
    void Set(const Decl& d, float& top, float& bottom, bool& block) {
        const std::string& v = d.v;
        const Style& was = open_.back().was;
        Look& l = now_.look;
        const auto page = [&] { return open_.back().tag == "body" || open_.back().tag == "html"; };   // the window has margins of its own
        switch (d.p) {
        case Align: now_.align = v == "center" ? 1 : v == "end" ? 2 : v == "justify" ? 3 : v == "left" ? 4 : v == "right" ? 5 : 0; break;
        case FontStyle: l.italic = v == "italic" || v == "oblique"; break;
        case Weight: l.bold = v == "bold" || v == "bolder" || atoi(v.c_str()) >= 600; break;
        case Size: {
            static const std::map<std::string, float> names = {{"xx-small", 0.6f}, {"x-small", 0.75f}, {"small", 0.89f}, {"medium", 1}, {"large", 1.2f}, {"x-large", 1.5f}, {"xx-large", 2}};
            float s = l.size;
            if (const auto i = names.find(v); i != names.end()) s = kBase * i->second;
            else if (v == "smaller") s = was.look.size * 0.85f;
            else if (v == "larger") s = was.look.size * 1.2f;
            else {
                char* e = nullptr;
                const float n = strtof(v.c_str(), &e);
                if (e == v.c_str() || n <= 0) break;
                const std::string_view u(e);
                s = u.starts_with("rem") ? n * kBase : u.starts_with("em") ? n * was.look.size : u.starts_with("%") ? n * was.look.size / 100 : u.starts_with("px") ? n * 0.75f : u.starts_with("pt") ? n : s;
            }
            l.size = std::clamp(s, 7.f, 40.f);
            break;
        }
        case Family: l.font = v.find("mono") != std::string::npos || v.find("courier") != std::string::npos ? L"Cascadia Mono" : v.find("sans-serif") != std::string::npos ? L"Segoe UI" : v.find("serif") != std::string::npos ? L"Georgia" : l.font; break;
        case Indent: now_.indent = Length(v, 0, 500); break;
        case Left: if (block && !page()) now_.left = std::clamp(was.left + std::max(-24.f, Length(v, 0, 560)), 0.f, 260.f); break;
        case Right: if (block && !page()) now_.right = std::clamp(was.right + Length(v, 0, 560), 0.f, 200.f); break;
        case Top: top = std::max(0.f, Length(v, 0, 560)); break;
        case Bottom: bottom = std::max(0.f, Length(v, 0, 560)); break;
        case Color: {
            uint32_t c = kNone;
            if (v[0] == '#' && v.size() == 7) c = uint32_t(strtoul(v.c_str() + 1, nullptr, 16));
            else if (v[0] == '#' && v.size() == 4) { const uint32_t q = uint32_t(strtoul(v.c_str() + 1, nullptr, 16)); c = (q >> 8 & 15) * 0x110000 | (q >> 4 & 15) * 0x1100 | (q & 15) * 0x11; }
            else if (int r = 0, g = 0, b = 0; sscanf_s(v.c_str(), "rgb(%d,%d,%d)", &r, &g, &b) == 3) c = uint32_t((r & 255) << 16 | (g & 255) << 8 | (b & 255));
            else if (v == "red") c = 0xFF0000; else if (v == "blue") c = 0x0000FF; else if (v == "green") c = 0x008000; else if (v == "gray" || v == "grey") c = 0x808080; else if (v == "maroon") c = 0x800000; else if (v == "navy") c = 0x000080;
            l.color = c == 0 || c == 0xFFFFFF || (c != kNone && Grey(c) && Lum(D2D1::ColorF(c)) < 0.1) ? kNone : c;   // black and white: the page's own colour
            break;
        }
        case Display: if (v == "none") now_.hidden = true; else if (v == "block") { if (!block) Flush(); block = true; } break;
        case Deco: l.underline = v.find("underline") != std::string::npos; l.strike = v.find("line-through") != std::string::npos; break;
        case Variant: l.caps = v.find("small-caps") != std::string::npos; break;
        case Transform: now_.upper = v == "uppercase"; break;
        case White: now_.pre = v.starts_with("pre"); break;
        case Valign: l.script = v == "super" ? 1 : v == "sub" ? -1 : l.script; break;
        case Direction: now_.rtl = v == "rtl"; break;
        case ListType: if (!lists_.empty() && v.find("none") != std::string::npos) lists_.back().kind = 'n'; break;
        }
    }

    // ---- text
    void Put(const std::wstring& s) {
        if (now_.hidden || s.empty()) return;
        for (wchar_t c : s) {
            if (!now_.pre) {
                if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
                if (c == L' ' && (cur_.text.empty() || cur_.text.back() == L' ' || cur_.text.back() == L'\n')) continue;
            } else if (c == L'\r') continue;
            else if (c == L'\t') { for (int k = 0; k < 4; ++k) Letter(L' '); continue; }
            Letter(now_.upper ? wchar_t(towupper(c)) : c);
        }
    }
    void Letter(wchar_t c) {
        if (c == 0xAD) return;   // where a word may be divided: it would be, without a hyphen
        if (cur_.text.empty()) Begin();
        Look l = now_.look;
        l.size = std::min(l.size, lead_ * 1.5f);   // drop caps
        if (l.caps) { if (iswlower(c)) { c = wchar_t(towupper(c)); l.size *= 0.8f; } l.caps = false; }
        if (cur_.runs.empty() || !(cur_.runs.back().look == l)) cur_.runs.push_back({uint32_t(cur_.text.size()), 0, l});
        cur_.text += c;
        ++cur_.runs.back().len;
    }
    void Begin() {   // the paragraph looks like what surrounds its first letter
        lead_ = now_.look.size;
        for (size_t i = open_.size(); i-- > 0 && !open_[i].block;) lead_ = open_[i].was.look.size;
        cur_.rtl = now_.rtl;
        cur_.align = now_.align < 4 ? now_.align : (now_.align == 5) == now_.rtl ? 0 : 2;   // left and right -> start and end
        cur_.left = now_.rtl ? now_.right : now_.left;
        cur_.right = now_.rtl ? now_.left : now_.right;
        cur_.first = now_.pre || cur_.align == 1 ? 0 : std::clamp(now_.indent, -now_.left, 120.f);
        cur_.line = kind_ == Block::Para ? 1.28f : 1.1f;
        cur_.kind = kind_;
        cur_.before = std::min(gap_, 160.f);
        gap_ = 0;
        if (label_.empty()) return;
        const std::wstring label = std::exchange(label_, L"");
        if (!now_.rtl) { cur_.label = label; cur_.labelLook = now_.look; cur_.labelLook.link = -1; cur_.labelLook.color = kNone; cur_.labelLook.bold = cur_.labelLook.italic = false; cur_.first = -std::min(20.f, cur_.left); return; }
        cur_.first = 0;   // hanging labels are for text from the left
        cur_.text = label + L" ";
        cur_.runs.push_back({0, uint32_t(cur_.text.size()), now_.look});
    }
    void Flush() {
        while (!cur_.text.empty() && !now_.pre && cur_.text.back() == L' ') { cur_.text.pop_back(); if (!--cur_.runs.back().len) cur_.runs.pop_back(); }
        while (!cur_.text.empty() && cur_.text.back() == L'\n') { cur_.text.pop_back(); if (!--cur_.runs.back().len) cur_.runs.pop_back(); }
        if (cur_.text.empty()) { cur_ = {}; return; }
        if (cur_.text.size() == 1 && !cur_.pictures.empty() && cur_.align == 0) { cur_.align = 1; cur_.left = cur_.right = 0; }
        p_.chars += cur_.text.size();
        ++p_.paragraphs;
        Sink().push_back(std::move(cur_));
        cur_ = {};
    }
    void End() { Flush(); label_.clear(); }

    void Picture_(const std::wstring& part, std::shared_ptr<std::string> inside, float w, float h) {
        if (now_.hidden) return;
        // Its own size, from its first bytes.
        float ow = 0, oh = 0;
        std::string head;
        std::pair<uint64_t, uint32_t> place{0, 0};
        if (!inside && loose_) {
            if (const auto i = loose_->parts.find(part); i != loose_->parts.end()) inside = i->second;
            else if (loose_->place) place = loose_->place(part);
            if (!inside && !place.second) { missing_ = true; return; }
        }
        if (inside) head = inside->substr(0, 64 << 10);
        else if (place.second) head = package::File(loose_->path).At(place.first, std::min(place.second, 64u << 10));
        else if (const zip::Entry* e = z_.z.Find(part.c_str()); !e || e->isDir) { missing_ = true; return; }
        else { bool cut = false; z_.z.Extract(*e, head, 64 << 10, &cut); }
        UINT pw = 0, ph = 0;
        if (comic::PicSize(head, pw, ph)) { ow = float(pw); oh = float(ph); }
        else if (const size_t s = head.find("<svg"); s != std::string::npos) {
            const std::string_view tag = std::string_view(head).substr(s, head.find('>', s) - s);
            const std::string sw = doc::Attr(tag, "width"), sh = doc::Attr(tag, "height");
            float v[4]{};
            if (sw.find('%') == std::string::npos) { ow = strtof(sw.c_str(), nullptr); oh = strtof(sh.c_str(), nullptr); }
            if ((ow <= 0 || oh <= 0) && (sscanf_s(doc::Attr(tag, "viewBox").c_str(), "%f%*[ ,]%f%*[ ,]%f%*[ ,]%f", &v[0], &v[1], &v[2], &v[3]) == 4)) { ow = v[2]; oh = v[3]; }
        } else if (z_.z.Find(part.c_str()) && !inside) {   // another kind: decoded once for its size
            std::string all;
            if (z_.z.Extract(*z_.z.Find(part.c_str()), all, kMaxPicture)) comic::PicSize(all, pw, ph);
            ow = float(pw); oh = float(ph);
        }
        if (ow <= 0 || oh <= 0 || !std::isfinite(ow / oh) || ow / oh > 60 || oh / ow > 60) { ow = w > 0 ? w : 320; oh = h > 0 ? h : 240; }
        if (w > 0 && h <= 0) h = w * oh / ow;
        else if (h > 0 && w <= 0) w = h * ow / oh;
        else if (w <= 0) { w = ow; h = oh; }
        const float room = std::max(60.f, p_.width - now_.left - now_.right), k = std::min({1.f, room / w, 860 / h});
        const int n = int(p_.pictures.size());
        page::Picture q;
        q.part = part;
        q.data = std::move(inside);
        q.at = place.first;
        q.size = place.second;
        p_.pictures.push_back(std::move(q));
        Letter(0xFFFC);
        cur_.pictures.push_back({uint32_t(cur_.text.size() - 1), n, std::max(1.f, w * k), std::max(1.f, h * k)});
    }

    // ---- elements
    static bool IsBlock(const std::string& t) {
        static const std::unordered_set<std::string> all = {"html", "body", "p", "div", "section", "article", "aside", "header", "footer", "main", "nav", "h1", "h2", "h3", "h4", "h5", "h6", "blockquote", "ul", "ol", "li", "dl", "dt", "dd", "pre", "figure",
                                                            "figcaption", "table", "caption", "thead", "tbody", "tfoot", "tr", "td", "th", "address", "hr", "center", "fieldset", "form", "details", "summary", "hgroup"};
        return all.count(t) != 0;
    }
    void Walk() {
        doc::Xml x(xml_);
        doc::Tag t;
        std::string_view text;
        std::string skip;
        int deep = 0;
        for (int k; (k = x.Next(t, text)) != 0;) {
            if ((++steps_ & 1023) == 0 && z_.stop()) return;
            if (!skip.empty()) {   // left out with everything in it
                if (k == 1 && Lower(Local(t.qname)) == skip && !t.self) { deep += t.close ? -1 : 1; if (!deep) { if (skip == "style") Parse(xml_.substr(size_t(start_ - xml_.data()), size_t(t.qname.data() - start_) - 2), *Own()); skip.clear(); } }
                continue;
            }
            if (k != 1) { if (!inHead_) Put(Text(text, k == 3)); continue; }
            const std::string n = Lower(Local(t.qname));
            if (n == "head") { inHead_ = !t.close && !t.self; continue; }
            if (n == "link" && !t.close && doc::Attr(t.attrs, "rel").find("stylesheet") != std::string::npos && doc::Attr(t.attrs, "rel").find("alternate") == std::string::npos) { Load(Resolve(part_, doc::Attr(t.attrs, "href"))); continue; }
            if (!t.close && !t.self && (n == "style" || n == "script" || n == "title" || n == "audio" || n == "video" || n == "math" || n == "svg" || n == "rp" || n == "iframe" || n == "template")) {
                if (n == "svg") Drawing(t);
                else if (n == "math") Formula(t);
                else if (n == "audio" || n == "video") media_ = true;
                skip = n;
                deep = 1;
                start_ = t.qname.data() + t.qname.size() + t.attrs.size() + 1;
                continue;
            }
            if (inHead_) continue;
            if (t.close) Close(n);
            else { Enter(n, t); if (t.self || n == "br" || n == "img" || n == "hr" || n == "wbr" || n == "col" || n == "input" || n == "image" || n == "meta") if (!open_.empty() && open_.back().tag == n) Close(n); }
        }
        while (!open_.empty()) Close(open_.back().tag);
    }
    Sheet* Own() { sheets_.push_back(std::make_shared<Sheet>()); return sheets_.back().get(); }
    void Load(const std::wstring& part) {
        if (part.empty()) return;
        auto& s = loaded_[part];
        if (!s) { s = std::make_shared<Sheet>(); std::string css; if (Get(part, css, 4u << 20)) Parse(std::move(css), *s); }
        sheets_.push_back(s);
    }
    // From the tag that opens it to the one that closes it, for elements handed on or read in one go.
    std::string_view Whole(const doc::Tag& t) const {
        const char* a = t.qname.data() - 1;
        const std::string q(t.qname);
        const size_t from = size_t(a - xml_.data());
        size_t p = from + 1;
        for (int deep = 1; deep;) {
            const size_t o = xml_.find("<" + q, p), c = xml_.find("</" + q, p);
            if (c == std::string::npos) return {};
            if (o < c) { const size_t e = xml_.find('>', o); if (e == std::string::npos) return {}; if (xml_[e - 1] != '/') ++deep; p = e; }
            else { --deep; p = c + 2; }
        }
        const size_t e = xml_.find('>', p);
        return e == std::string::npos ? std::string_view() : std::string_view(xml_).substr(from, e + 1 - from);
    }
    void Formula(const doc::Tag& t) {
        const std::string all(Whole(t));
        doc::Xml x(all);
        doc::Tag q;
        std::string_view text;
        std::wstring s;
        int off = 0;
        for (int k; (k = x.Next(q, text)) != 0;) {
            if (k == 1) { const auto n = Local(q.qname); if (n.starts_with("annotation") && !q.self) off += q.close ? -1 : 1; if (!q.close && (n == "mo" || n == "mtd" || n == "mtr") && !s.empty()) s += L' '; continue; }
            if (!off) s += Trim(Text(text, k == 3));
        }
        if (s.empty()) s = Wide(doc::Attr(t.attrs, "alttext"));
        const Look keep = now_.look;
        now_.look.font = L"Cambria Math";
        Put(Trim(s));
        now_.look = keep;
    }
    void Drawing(const doc::Tag& t) {
        const std::string all(Whole(t));
        std::vector<std::wstring> pics;
        size_t letters = 0;
        Glance(part_, all, pics, letters);
        if (pics.size() == 1 && letters < 4) { Picture_(pics[0], nullptr, 0, 0); return; }   // only wraps a picture
        if (!pics.empty() || all.size() > (8u << 20) || all.empty()) return;
        std::string d = all;
        if (d.find("xmlns=") == std::string::npos || d.find("xmlns=") > d.find('>')) d.insert(1 + t.qname.size(), " xmlns=\"http://www.w3.org/2000/svg\"");
        if (d.find("xlink:") != std::string::npos && d.find("xmlns:xlink") == std::string::npos) d.insert(1 + t.qname.size(), " xmlns:xlink=\"http://www.w3.org/1999/xlink\"");
        Picture_(L"", std::make_shared<std::string>(std::move(d)), 0, 0);
    }

    void Enter(const std::string& n, const doc::Tag& t) {
        if (loose_ && !open_.empty() && ((open_.back().tag == "p" && IsBlock(n)) || (n == "li" && open_.back().tag == "li"))) Close(open_.back().tag);   // older HTML leaves these open
        if (open_.size() > 400) return;
        Open_ e;
        e.tag = n;
        e.id = doc::Attr(t.attrs, "id");
        if (e.id.empty() && n == "a") e.id = doc::Attr(t.attrs, "name");
        for (const auto& c = doc::Attr(t.attrs, "class"); const char ch : c) { if (ch == ' ' || ch == '\n' || ch == '\t') { if (!e.classes.empty() && !e.classes.back().empty()) e.classes.emplace_back(); } else { if (e.classes.empty()) e.classes.emplace_back(); e.classes.back() += ch; } }
        e.was = now_;
        bool block = IsBlock(n);
        if (block) { Flush(); now_.indent = open_.empty() ? 0 : now_.indent; }
        const std::string id = e.id;
        open_.push_back(std::move(e));
        if (doc::Attr(t.attrs, "epub:type") == "pagebreak" || doc::Attr(t.attrs, "role") == "doc-pagebreak" || Bare(t.attrs, " hidden")) now_.hidden = true;
        if (const auto dir = doc::Attr(t.attrs, "dir"); !dir.empty()) now_.rtl = dir == "rtl";
        if (block) if (const auto a = doc::Attr(t.attrs, "align"); !a.empty()) now_.align = a == "center" ? 1 : a == "right" ? 5 : a == "justify" ? 3 : 0;

        // What HTML looks like without a style sheet.
        float top = 0, bottom = 0;
        Look& l = now_.look;
        const float em = Em();
        if (n == "p" || n == "dl" || n == "figure") { top = bottom = em * 0.7f; }
        else if (n.size() == 2 && n[0] == 'h' && n[1] >= '1' && n[1] <= '6') { static constexpr float size[6] = {1.7f, 1.45f, 1.25f, 1.1f, 1, 0.95f}; l.size = kBase * size[n[1] - '1']; l.bold = true; top = Em() * 0.9f; bottom = Em() * 0.5f; now_.indent = 0; heading_ = n[1] - '0'; }
        else if (n == "blockquote") { now_.left += 32; now_.right += 24; top = bottom = em * 0.7f; }
        else if (n == "ul" || n == "ol") { now_.left = std::min(now_.left + 28, 260.f); if (lists_.empty()) top = bottom = em * 0.5f; List li; li.numbered = n == "ol"; if (const auto s = doc::Attr(t.attrs, "start"); !s.empty()) li.n = atoi(s.c_str()) - 1; const auto ty = doc::Attr(t.attrs, "type"); li.kind = ty.empty() ? 0 : ty[0]; lists_.push_back(li); open_.back().list = 1; }
        else if (n == "dd") now_.left += 28;
        else if (n == "b" || n == "strong" || n == "th" || n == "dt") l.bold = true;
        else if (n == "i" || n == "em" || n == "cite" || n == "dfn" || n == "var") l.italic = true;
        else if (n == "u" || n == "ins") l.underline = true;
        else if (n == "s" || n == "strike" || n == "del") l.strike = true;
        else if (n == "code" || n == "kbd" || n == "samp" || n == "tt") { l.font = L"Cascadia Mono"; l.size *= 0.92f; }
        else if (n == "pre") { l.font = L"Cascadia Mono"; l.size *= 0.88f; now_.pre = true; now_.align = 0; now_.indent = 0; top = bottom = em * 0.7f; }
        else if (n == "small") l.size *= 0.85f;
        else if (n == "big") l.size *= 1.2f;
        else if (n == "sup" || n == "rt") l.script = 1;
        else if (n == "sub") l.script = -1;
        else if (n == "center" || n == "caption") now_.align = 1;
        else if (n == "a") {
            if (const auto href = doc::Attr(t.attrs, "href"); !href.empty()) {
                std::wstring frag, to;
                if (const std::wstring w = Wide(href); page::WebLink(w)) to = w;
                else if (const std::wstring part = Resolve(part_, href, &frag); !part.empty()) to = L"#" + part + (frag.empty() ? L"" : L"#" + frag);
                if (!to.empty()) {
                    const auto [i, fresh] = links_.try_emplace(to, int(p_.links.size()));
                    if (fresh) p_.links.push_back(to);
                    l.link = i->second;
                    if (l.color == kNone) l.color = 0x0B62C4;
                }
            }
        }
        Styled(t.attrs, top, bottom, block);
        open_.back().block = block;
        open_.back().bottom = bottom;
        if (block) { gap_ = std::max(gap_, top); if (heading_) kind_ = heading_ <= 2 ? Block::Heading : Block::Sub; }
        if (!id.empty()) place_.push_back({part_ + L"#" + Wide(id), p_.paragraphs});

        if (n == "li") {
            if (!lists_.empty()) {
                List& li = lists_.back();
                if (const auto v = doc::Attr(t.attrs, "value"); !v.empty()) li.n = atoi(v.c_str()) - 1;
                ++li.n;
                label_ = li.kind == 'n' ? L"" : !li.numbered ? (lists_.size() % 2 ? L"•" : L"–") : Number(li.n, li.kind) + L".";
            }
        } else if (n == "br") { if (cur_.text.size() > 3000) Flush(); else if (!cur_.text.empty()) Letter(L'\n'); }
        else if (n == "hr") { Block r; r.kind = Block::Rule; r.before = gap_; Sink().push_back(std::move(r)); }
        else if (n == "img" || n == "image") {
            auto ref = doc::Attr(t.attrs, n == "img" ? "src" : "xlink:href");
            if (ref.empty()) ref = doc::Attr(t.attrs, "href");
            if (ref.starts_with("data:")) {}
            else if (const auto part = Resolve(part_, ref); !part.empty()) {
                float w = 0, h = 0;
                if (const auto v = doc::Attr(t.attrs, "width"); !v.empty() && v.find('%') == std::string::npos) w = strtof(v.c_str(), nullptr);
                if (const auto v = doc::Attr(t.attrs, "height"); !v.empty() && v.find('%') == std::string::npos) h = strtof(v.c_str(), nullptr);
                Picture_(part, nullptr, w, h);
            }
        } else if (n == "table") { tables_.emplace_back(); tables_.back().was = now_; now_.align = 0; now_.indent = 0; now_.left = now_.right = 0; }
        else if (n == "tr" && !tables_.empty()) {
            Grid& g = tables_.back();
            g.cell = false;
            if (g.t.rows.size() < 20000) g.t.rows.emplace_back();
            g.col = 0;
            for (auto& q : g.held) if (q) --q;
        } else if ((n == "td" || n == "th") && !tables_.empty() && !tables_.back().t.rows.empty()) {
            Grid& g = tables_.back();
            if (g.col >= 200) return;   // the rest of a very wide row stays in its last cell
            while (size_t(g.col) < g.held.size() && g.held[size_t(g.col)]) ++g.col;
            Cell c;
            c.col = g.col;
            c.span = std::clamp(atoi(doc::Attr(t.attrs, "colspan").c_str()), 1, 60);
            c.rows = std::clamp(atoi(doc::Attr(t.attrs, "rowspan").c_str()), 1, 500);
            c.edge[3] = 0xC8C8C8;
            if (g.held.size() < size_t(g.col + c.span)) g.held.resize(size_t(g.col + c.span));
            for (int k = 0; k < c.span; ++k) g.held[size_t(g.col + k)] = c.rows;
            g.col += c.span;
            g.t.rows.back().cells.push_back(std::move(c));
            g.cell = true;
            gap_ = 0;
        }
    }
    static bool Bare(std::string_view a, std::string_view word) {   // an attribute, with or without a value
        const size_t p = a.find(word);
        if (p == std::string_view::npos || std::count(a.begin(), a.begin() + ptrdiff_t(p), '"') % 2) return false;
        const char next = p + word.size() < a.size() ? a[p + word.size()] : ' ';
        return next == ' ' || next == '=' || next == '\n';
    }
    static std::wstring Number(int n, char kind) {
        if (n > 0 && (kind == 'a' || kind == 'A') && n < 27) return std::wstring(1, wchar_t(kind + n - 1));
        if (n > 0 && n < 4000 && (kind == 'i' || kind == 'I')) {
            std::wstring o;
            for (auto [v, s] : {std::pair{1000, L"m"}, {900, L"cm"}, {500, L"d"}, {400, L"cd"}, {100, L"c"}, {90, L"xc"}, {50, L"l"}, {40, L"xl"}, {10, L"x"}, {9, L"ix"}, {5, L"v"}, {4, L"iv"}, {1, L"i"}}) while (n >= v) { o += s; n -= v; }
            if (kind == 'I') for (auto& c : o) c = wchar_t(towupper(c));
            return o;
        }
        return std::to_wstring(n);
    }
    void CloseTable() {
        Grid g = std::move(tables_.back());
        tables_.pop_back();
        size_t cols = 0, blocks = 0;
        for (auto& r : g.t.rows) for (auto& c : r.cells) { cols = std::max(cols, size_t(c.col + c.span)); blocks += c.blocks.size(); }
        std::erase_if(g.t.rows, [](const Row& r) { return r.cells.empty(); });
        if (!cols || !blocks) return;
        for (size_t r = 0; r < g.t.rows.size(); ++r) for (auto& c : g.t.rows[r].cells) c.rows = std::min(c.rows, int(g.t.rows.size() - r));
        g.t.cols.assign(cols, 0);
        g.t.left = g.was.left;
        Block b;
        b.kind = Block::Grid;
        b.table = int(p_.tables.size());
        p_.tables.push_back(std::move(g.t));
        Sink().push_back(std::move(b));
        gap_ = std::max(gap_, 10.f);
    }
    void Close(const std::string& n) {
        size_t at = open_.size();
        while (at > 0 && open_[at - 1].tag != n) --at;
        if (!at) return;   // closes nothing
        while (open_.size() >= at) {
            Open_ e = std::move(open_.back());
            open_.pop_back();
            if (e.block) { Flush(); gap_ = std::max(gap_, e.bottom); }
            if (e.list > 0 && !lists_.empty()) lists_.pop_back();
            if (e.tag.size() == 2 && e.tag[0] == 'h' && e.tag[1] >= '1' && e.tag[1] <= '6') { heading_ = 0; kind_ = Block::Para; }
            if (e.tag == "li") label_.clear();
            if ((e.tag == "td" || e.tag == "th") && !tables_.empty()) { tables_.back().cell = false; gap_ = 0; }
            if (e.tag == "table" && !tables_.empty()) CloseTable();
            now_ = std::move(e.was);
        }
    }

    opc::Package& z_;
    const Book& b_;
    Page& p_;
    const Loose* loose_ = nullptr;
    Style base_, now_;
    Block cur_;
    Block::Kind kind_ = Block::Para;
    std::wstring label_, part_;
    std::string xml_;
    std::vector<Open_> open_;
    std::vector<Grid> tables_;
    std::vector<List> lists_;
    std::vector<std::shared_ptr<Sheet>> sheets_;
    std::map<std::wstring, std::shared_ptr<Sheet>> loaded_;
    std::unordered_map<std::wstring, int> links_;
    std::vector<std::pair<std::wstring, size_t>> place_;   // every place that has a name
    const char* start_ = nullptr;
    float gap_ = 0, lead_ = kBase;
    int heading_ = 0;
    size_t bytes_ = 0, steps_ = 0;
    bool inHead_ = false, cut_ = false, media_ = false, missing_ = false;
};

} // namespace

bool Cover(IWICImagingFactory* wic, const std::wstring& path, int px, const Stop& stop, thumbs::Pixels& out) {
    opc::Package z(stop ? stop : Stop([] { return false; }));
    Book b;
    std::wstring err;
    std::string raw;
    if (!z.z.Open(path, 100000, &err, 32u << 20) || !Open(z, b, err, false)) return false;
    const std::wstring part = CoverPart(z, b);
    return !part.empty() && z.Read(part, raw, kMaxPicture) && DecodeAny(wic, raw, px, out);
}

bool ReadEpub(const std::wstring& path, const std::wstring&, Page& p, std::wstring& err, const Stop& stop) {
    opc::Package z(stop);
    if (!z.z.Open(path, 100000, &err, 32u << 20)) return false;
    Book b;
    if (!Open(z, b, err)) return false;
    p.width = 620;
    p.book = true;
    p.status = L"E-book";
    Writer w(z, b, p);
    for (auto* list : {&b.spine, &b.aside}) for (auto& id : *list) { if (stop()) return false; w.Part(b.items[id]); }
    w.Finish(b.toc);
    p.info = std::move(b.info);
    if (p.blocks.empty()) { err = L"the book has no text that can be shown"; return false; }
    return true;
}

bool Compose(Book& b, const Loose& parts, Page& p, std::wstring& err, const Stop& stop) {
    opc::Package none(stop);
    p.width = 620;
    p.book = true;
    p.status = L"E-book";
    Writer w(none, b, p, &parts);
    for (auto& id : b.spine) { if (stop()) return false; w.Part(b.items[id]); }
    w.Finish(b.toc);
    if (p.chapters.size() == 1 && b.toc.empty()) p.chapters.clear();
    if (parts.cut) p.cut = L"the end of a very long book"; else if (parts.damaged) p.cut = L"pages that are damaged in the file";
    p.info = std::move(b.info);
    if (p.blocks.empty()) { err = L"the book has no text that can be shown"; return false; }
    return true;
}

} // namespace glimpse::fil::epub
