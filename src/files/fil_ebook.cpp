// Pluto "files" module - other e-books: FictionBook (.fb2) and Mobipocket / Kindle (.mobi, .azw3). Each is turned into the pages the EPUB
// reader (fil_epub.cpp) writes down, so they look and behave alike. Books locked by a shop stay locked: the text isn't touched.
#include "fil_epub.h"
#include "fil_package.h"
#include "fil_picture.h"
#include "fil_flow.h"
#include "core/util.h"
#include <algorithm>
#include <bit>
#include <unordered_map>

namespace glimpse::fil::epub {
namespace {

using opc::Local;
using opc::Wide;
using page::Stop;

constexpr size_t kText = 64u << 20;

std::string Esc(std::string_view s) {
    std::string o;
    for (const char c : s) { if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '"') o += "&quot;"; else o += c; }
    return o;
}
std::wstring Trim(std::wstring s) {
    std::wstring o;
    for (const wchar_t c : s) if (c <= L' ') { if (!o.empty() && o.back() != L' ') o += L' '; } else o += c;
    while (!o.empty() && o.back() == L' ') o.pop_back();
    return o;
}
std::wstring NoTags(const std::wstring& s) { bool in = false; std::wstring o; for (const wchar_t c : s) { if (c == L'<') in = true; if (!in) o += c; if (c == L'>') { in = false; o += L' '; } } return Trim(o); }
void Facts(Book& b, std::initializer_list<std::pair<const wchar_t*, std::wstring>> rows) {
    InfoSection s;
    s.title = L"Book";
    for (auto& [k, v] : rows) if (const auto t = Trim(v); !t.empty()) s.rows.push_back({k, t.size() > 1500 ? t.substr(0, 1500) + L"…" : t});
    if (!s.rows.empty()) b.info.push_back(std::move(s));
}
std::string Base64(std::string_view s) {
    std::string o;
    o.reserve(s.size() * 3 / 4);
    uint32_t v = 0;
    int bits = 0;
    for (const char c : s) {
        const int d = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (c == '=') break;
        if (d < 0) continue;
        v = v << 6 | uint32_t(d);
        if ((bits += 6) >= 8) { bits -= 8; o += char(v >> bits & 255); }
    }
    return o;
}

// ---------------------------------------------------------------- FictionBook: XML with its own names, pictures in it as text
struct Fb2 {
    std::string xml;
    bool Load(const std::wstring& path, std::wstring& err, const Stop& stop) {
        std::string head;
        if (!doc::ReadAll(path, 256u << 20, xml)) { err = L"couldn't read the file"; return false; }
        if (xml.compare(0, 2, "PK") == 0) {   // the book on its own in a ZIP file
            zip::Archive z;
            xml.clear();
            if (!z.Open(path, 1000, &err)) return false;
            for (auto& e : z.Entries()) if (e.name.size() > 4 && _wcsicmp(e.name.c_str() + e.name.size() - 4, L".fb2") == 0) { if (!z.Extract(e, xml, 256u << 20) || stop()) return false; break; }
        }
        ToUtf8(xml);
        const std::string_view first(xml.data(), std::min<size_t>(xml.size(), 4096));
        if (first.find("FictionBook") == first.npos) { err = L"not a FictionBook"; return false; }
        return true;
    }
    static std::string Href(std::string_view a) {   // l:href, xlink:href, href
        const size_t p = a.find("href=");
        if (p == a.npos || p + 6 >= a.size()) return {};
        const size_t e = a.find(a[p + 5], p + 6);
        return e == a.npos ? std::string() : std::string(a.substr(p + 6, e - p - 6));
    }
    std::string Cover() const {
        const size_t p = xml.find("<coverpage"), e = xml.find("</coverpage", p == xml.npos ? 0 : p);
        if (p == xml.npos || e == xml.npos) return {};
        const std::string h = Href(std::string_view(xml).substr(p, e - p));
        return h.size() > 1 && h[0] == '#' ? h.substr(1) : std::string();
    }
    std::string Binary(const std::string& id) const {
        for (size_t p = 0; (p = xml.find("<binary", p)) != xml.npos;) {
            const size_t e = xml.find('>', p), end = e == xml.npos ? e : xml.find("</binary", e);
            if (end == xml.npos) return {};
            if (doc::Attr(std::string_view(xml).substr(p + 7, e - p - 7), "id") == id) return Base64(std::string_view(xml).substr(e + 1, end - e - 1));
            p = end;
        }
        return {};
    }
};

bool ReadFb2(const std::wstring& path, Book& b, Loose& out, std::wstring& err, const Stop& stop) {
    Fb2 f;
    if (!f.Load(path, err, stop)) return false;
    doc::Xml x(f.xml);
    doc::Tag t;
    std::string_view text;
    std::string html = "<html><body>";
    std::map<std::string, std::wstring> meta;   // of the description
    std::vector<std::string> at;
    std::wstring person, name;
    int section = 0, titles = 0, bodies = 0, steps = 0;
    bool described = false, inTitle = false, line = false, notes = false;
    std::string heading;
    if (const auto c = f.Cover(); !c.empty()) html += "<div><img src=\"bin/" + Esc(c) + "\"/></div>";
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (!(++steps & 1023) && stop()) return false;
        const std::string q(k == 1 ? Local(t.qname) : std::string_view());
        if (q == "description") { described = !t.close; continue; }
        if (described) {
            if (k != 1) { if (!at.empty()) { std::string s; if (k == 2) doc::AppendText(s, text); else s = text; meta[at.back()] += Wide(s); } continue; }
            if (t.self) { if (q == "sequence" && meta["series"].empty()) meta["series"] = Wide(doc::Attr(t.attrs, "name") + " " + doc::Attr(t.attrs, "number")); continue; }
            const std::string in = at.empty() ? "" : at.front();
            if (!t.close) { at.push_back(at.empty() ? q : at.front() + (q == "p" || at.size() > 2 ? "/annotation" : "/" + q)); if (q == "author" && in == "title-info") for (auto* n : {"first-name", "middle-name", "last-name", "nickname"}) meta["title-info/" + std::string(n)].clear(); if (q == "sequence" && meta["series"].empty()) meta["series"] = Wide(doc::Attr(t.attrs, "name") + " " + doc::Attr(t.attrs, "number")); }
            else if (!at.empty()) {
                at.pop_back();
                if (q == "author" && in == "title-info") {
                    std::wstring n = Trim(meta["title-info/first-name"] + L" " + meta["title-info/middle-name"] + L" " + meta["title-info/last-name"]);
                    if (n.empty()) n = Trim(meta["title-info/nickname"]);
                    if (!n.empty()) meta["by"] += (meta["by"].empty() ? L"" : L", ") + n;
                }
            }
            continue;
        }
        if (k != 1) { if (bodies) { html += k == 2 ? std::string(text) : Esc(text); if (inTitle) heading += k == 2 ? std::string(text) : Esc(text); } continue; }
        if (q == "body") {
            if (t.self) continue;
            if (!t.close) {
                ++bodies;
                section = 0;
                const auto n = doc::Attr(t.attrs, "name");
                notes = bodies > 1 || !n.empty();
                html += "<div>";
                if (notes) { html += "<hr/><h2 id=\"pluto-notes" + std::to_string(bodies) + "\">" + std::string(n == "comments" ? "Comments" : "Notes") + "</h2>"; b.toc.push_back({n == "comments" ? L"Comments" : L"Notes", L"book.html#pluto-notes" + std::to_wstring(bodies), 0}); }
            } else html += "</div>";
            continue;
        }
        if (q == "binary") { if (!t.close && !t.self) { const size_t from = size_t(t.qname.data() - f.xml.data()), end = f.xml.find("</binary", from), s = f.xml.find('>', from); if (end != f.xml.npos && s < end) out.parts[L"bin/" + Wide(doc::Attr(t.attrs, "id"))] = std::make_shared<std::string>(Base64(std::string_view(f.xml).substr(s + 1, end - s - 1))); } bodies = 0; continue; }
        if (!bodies) continue;
        const auto id = doc::Attr(t.attrs, "id");
        const std::string named = id.empty() ? "" : " id=\"" + Esc(id) + "\"", end = t.self ? "/>" : ">";
        auto wrap = [&](const char* open, const char* close) { html += t.close ? close : open; if (t.self) html += close; };
        if (q == "section") { if (!t.self) section += t.close ? -1 : 1; if (t.close) html += "</div>"; else html += "<div" + named + end; }
        else if (q == "title") {
            const bool inner = notes && section > 0;      // the number of a note
            const std::string h = inner ? "h6" : "h" + std::to_string(std::clamp(section + 1, 1, 5));
            if (t.self) continue;
            if (!t.close) { inTitle = true; line = false; heading.clear(); html += "<" + h + " id=\"pluto-t" + std::to_string(++titles) + "\">"; }
            else {
                inTitle = false;
                html += "</" + h + ">";
                std::string plain;
                doc::AppendText(plain, heading);
                if (auto words = Trim(Wide(plain)); !words.empty() && !inner && b.toc.size() < 20000) b.toc.push_back({words.substr(0, 300), L"book.html#pluto-t" + std::to_wstring(titles), std::max(0, section - 1)});
            }
        }
        else if (q == "p") { if (inTitle) { if (!t.close) { if (line) { html += "<br/>"; heading += " "; } line = true; } } else if (t.close) html += "</p>"; else html += "<p" + named + end; }
        else if (q == "subtitle") { if (t.close) html += "</h5>"; else html += "<h5" + named + end; }
        else if (q == "empty-line") { if (!t.close) html += inTitle ? "<br/>" : "<p>&#160;</p>"; }
        else if (q == "epigraph" || q == "cite" || q == "poem" || q == "annotation") { if (t.close) html += "</blockquote>"; else html += "<blockquote" + named + end; }
        else if (q == "stanza") wrap("<p>", "</p>");
        else if (q == "v") { if (t.close) html += "<br/>"; }
        else if (q == "text-author" || q == "date") wrap("<p align=\"right\"><i>", "</i></p>");
        else if (q == "emphasis") wrap("<i>", "</i>");
        else if (q == "strong") wrap("<b>", "</b>");
        else if (q == "strikethrough") wrap("<s>", "</s>");
        else if (q == "sup" || q == "sub" || q == "code") wrap(("<" + q + ">").c_str(), ("</" + q + ">").c_str());
        else if (q == "a") { if (t.close) html += "</a>"; else html += "<a href=\"" + Fb2::Href(t.attrs) + "\"" + end; }
        else if (q == "image") { if (!t.close) if (const auto h = Fb2::Href(t.attrs); h.size() > 1 && h[0] == '#') html += "<img" + named + " src=\"bin/" + h.substr(1) + "\"/>"; }
        else if (q == "table" || q == "tr" || q == "td" || q == "th") html += t.close ? "</" + q + ">" : "<" + q + std::string(t.attrs) + end;
    }
    html += "</body></html>";
    out.parts[L"book.html"] = std::make_shared<std::string>(std::move(html));
    b.items["book"] = {L"book.html", L"application/xhtml+xml", L""};
    b.spine.push_back("book");
    auto m = [&](const char* k) { const auto i = meta.find(k); return i == meta.end() ? std::wstring() : i->second; };
    b.title = Trim(m("title-info/book-title"));
    b.author = m("by");
    Facts(b, {{L"Title", b.title}, {L"Author", b.author}, {L"Series", m("series")}, {L"Publisher", m("publish-info/publisher")}, {L"Date", m("title-info/date").empty() ? m("publish-info/year") : m("title-info/date")}, {L"Language", m("title-info/lang")}, {L"ISBN", m("publish-info/isbn")}, {L"Description", m("title-info/annotation")}});
    return true;
}

// ---------------------------------------------------------------- Mobipocket and Kindle: a Palm database of numbered records
uint32_t B16(std::string_view s, size_t p) { return p + 2 <= s.size() ? uint32_t(uint8_t(s[p])) << 8 | uint8_t(s[p + 1]) : 0; }
uint32_t B32(std::string_view s, size_t p) { return B16(s, p) << 16 | B16(s, p + 2); }

class Mobi {
public:
    explicit Mobi(const std::wstring& path) : f_(path) {}

    bool Open(std::wstring& err) {
        const std::string h = f_.At(0, 78);
        const std::string kind = h.size() == 78 ? h.substr(60, 8) : "";
        if (kind != "BOOKMOBI" && kind != "TEXtREAd") { err = f_.At(0, 4) == "CONT" || f_.At(0, 8) == "\xEA" "DRMION\xEE" ? L"a newer Kindle book (KFX), which Pluto can't read" : L"not a Kindle book"; return false; }
        const uint32_t n = B16(h, 76);
        const std::string list = f_.At(78, n * 8ull);
        for (size_t i = 0; i + 8 <= list.size(); i += 8) at_.push_back(B32(list, i));
        at_.push_back(uint32_t(std::min<uint64_t>(f_.Size(), UINT32_MAX)));
        if (at_.size() < 3 || !Head(0)) { err = L"the book is damaged"; return false; }
        first_ = firstImage_;
        if (kind == "BOOKMOBI") if (const uint32_t k = Number(121); k && k != UINT32_MAX && k < at_.size() - 1 && !locked && s_.version != 8) {   // both kinds in one file: the newer one looks better
            const State keep = s_;
            if (!Head(k) || s_.version != 8) s_ = keep; else base_ = k;
        }
        return true;
    }
    bool locked = false;
    std::wstring Word(uint32_t id) const {   // what the header says; several of a kind in a row
        std::wstring o;
        for (auto& [k, v] : s_.extra) if (k == id) o += (o.empty() ? L"" : L", ") + Text(v);
        return o;
    }
    std::wstring Title() const { const auto t = Word(503); return t.empty() ? Text(s_.name) : t; }
    std::wstring Text(const std::string& s) const {
        const UINT cp = s_.cp == 65001 || !IsValidCodePage(s_.cp) ? 65001 : s_.cp;
        const int n = MultiByteToWideChar(cp, 0, s.data(), int(s.size()), nullptr, 0);
        std::wstring w(size_t(std::max(n, 0)), 0);
        MultiByteToWideChar(cp, 0, s.data(), int(s.size()), w.data(), n);
        while (!w.empty() && !w.back()) w.pop_back();
        return w;
    }
    // Where a picture lies in the file. n: from 0.
    std::pair<uint64_t, uint32_t> Picture(uint32_t n) const { const size_t i = size_t(first_) + n; return i + 1 < at_.size() && at_[i + 1] > at_[i] ? std::pair{uint64_t(at_[i]), at_[i + 1] - at_[i]} : std::pair{uint64_t(0), 0u}; }
    std::string Cover() const {
        for (const uint32_t k : {201u, 202u}) if (const uint32_t n = Number(k, UINT32_MAX); n != UINT32_MAX) if (const auto [p, size] = Picture(n); size && size <= kMaxPicture) return f_.At(p, size);
        return {};
    }

    bool Raw(std::string& out, const Stop& stop, std::wstring& err) {
        if (s_.packing != 1 && s_.packing != 2 && s_.packing != 17480) { err = L"packed in a way Pluto doesn't know"; return false; }
        if (s_.packing == 17480 && !Huff()) { err = L"the book is damaged"; return false; }
        for (uint32_t i = 1; i <= s_.records; ++i) {
            if (!(i & 15) && stop()) return false;
            std::string r = Rec(base_ + i);
            for (uint32_t bits = s_.tails >> 1; bits; bits >>= 1) if (bits & 1) {   // things after the text, their size written backwards at the end
                uint32_t n = 0;
                for (size_t k = r.size() < 4 ? 0 : r.size() - 4; k < r.size(); ++k) { if (uint8_t(r[k]) & 0x80) n = 0; n = n << 7 | (uint8_t(r[k]) & 0x7F); }
                r.resize(r.size() - std::min<size_t>(n, r.size()));
            }
            if ((s_.tails & 1) && !r.empty()) r.resize(r.size() - std::min<size_t>((uint8_t(r.back()) & 3) + 1, r.size()));
            const size_t was = out.size();
            if (s_.packing == 1) out += r;
            else if (s_.packing == 2) Palm(r, out);
            else if (!Unhuff(r, out, 0)) { out.resize(was); damaged = true; }
            if (out.size() > kText) { cut = true; break; }
        }
        return !out.empty();
    }
    bool damaged = false, cut = false;
    bool Newer() const { return s_.version == 8; }
    UINT CodePage() const { return s_.cp; }

    // The text of a newer book is stored as page frames followed by the pieces that go into them.
    struct Piece { uint32_t into, from, len; };
    std::vector<Piece> pieces;
    std::vector<std::pair<uint32_t, uint32_t>> pages;    // from, to
    std::vector<std::string> flows;                       // style sheets and drawings; [0] is empty
    void Assemble(std::string& raw) {
        if (const std::string d = Rec(base_ + s_.flows); s_.flows != UINT32_MAX && d.compare(0, 4, "FDST") == 0) {
            const uint32_t n = std::min(B32(d, 8), 5000u);
            uint32_t end = UINT32_MAX;
            for (uint32_t i = 0; i < n && 12 + i * 8 + 8 <= d.size(); ++i) {
                const uint32_t a = B32(d, 12 + i * 8), z = B32(d, 16 + i * 8);
                if (!i) { end = z; flows.emplace_back(); } else flows.push_back(a < z && z <= raw.size() ? raw.substr(a, z - a) : std::string());
            }
            if (end < raw.size()) raw.resize(end);
        }
        std::vector<Entry> frames, parts;
        std::vector<std::string> names;
        if (!Index(s_.frames, frames, names) || !Index(s_.pieces, parts, names)) return;
        size_t next = 0;
        std::string all;
        for (auto& e : frames) {
            const uint32_t count = e.Value(1), from = e.Value(6), len = e.Value(6, 1);
            if (from != all.size() || uint64_t(from) + len > raw.size()) return;   // not as expected: the text stays in the order it has
            std::string page = raw.substr(from, len);
            size_t read = size_t(from) + len;
            for (uint32_t i = 0; i < count && next < parts.size(); ++i, ++next) {
                const uint32_t into = uint32_t(strtoul(parts[next].name.c_str(), nullptr, 10)), n = parts[next].Value(6, 1);
                pieces.push_back({into, uint32_t(read), n});
                if (into < from || into - from > page.size() || read + n > raw.size()) return;
                page.insert(into - from, raw, read, n);
                read += n;
            }
            pages.push_back({from, uint32_t(read)});
            all += page;
        }
        if (!all.empty()) raw = std::move(all);
    }
    struct Place { std::wstring title; uint32_t pos; int depth; };
    std::vector<Place> Contents() {
        std::vector<Entry> e;
        std::vector<std::string> names;
        std::vector<Place> o;
        if (!Index(s_.contents, e, names)) return o;
        for (auto& i : e) {
            const uint32_t w = i.Value(3), r = w >> 16, p = w & 65535;
            if (!i.Has(3) || r >= names.size()) continue;
            size_t at = p;
            const uint32_t n = Varint(names[r], at);
            if (at + n > names[r].size()) continue;
            uint32_t pos = i.Value(1);
            if (i.Has(6)) pos = i.Value(6) < pieces.size() ? pieces[i.Value(6)].into + i.Value(6, 1) : UINT32_MAX;
            if (pos != UINT32_MAX) o.push_back({Trim(Text(names[r].substr(at, n))), pos, int(std::min(i.Value(4), 8u))});
        }
        std::stable_sort(o.begin(), o.end(), [](auto& a, auto& b) { return a.pos < b.pos; });
        return o;
    }

private:
    struct State {
        uint32_t packing = 0, records = 0, cp = 1252, version = 0, huff = 0, huffs = 0, tails = 0, contents = UINT32_MAX, flows = UINT32_MAX, pieces = UINT32_MAX, frames = UINT32_MAX;
        std::string name;
        std::vector<std::pair<uint32_t, std::string>> extra;
    } s_;
    package::File f_;
    std::vector<uint32_t> at_;
    uint32_t base_ = 0, firstImage_ = 0, first_ = 0;

    std::string Rec(size_t i) const { return i + 1 < at_.size() && at_[i + 1] > at_[i] ? f_.At(at_[i], std::min<uint32_t>(at_[i + 1] - at_[i], 64u << 20)) : std::string(); }
    uint32_t Number(uint32_t id, uint32_t none = 0) const { for (auto& [k, v] : s_.extra) if (k == id && v.size() == 4) return B32(v, 0); return none; }
    bool Head(uint32_t rec) {
        const std::string h = Rec(rec);
        if (h.size() < 16) return false;
        State s;
        s.packing = B16(h, 0);
        s.records = B16(h, 8);
        if (B16(h, 12)) locked = true;
        if (h.compare(16, 4, "MOBI") == 0) {
            const uint32_t len = B32(h, 20);
            auto n = [&](size_t p) { return p + 4 <= size_t(len) + 16 ? B32(h, p) : UINT32_MAX; };
            s.cp = n(28);
            s.version = n(36);
            firstImage_ = n(108);
            s.huff = n(112); s.huffs = n(116);
            if (len >= 228 && s.version >= 5) s.tails = B16(h, 242);
            if (len >= 232) s.contents = n(244);
            if (s.version == 8) { s.flows = n(192); s.pieces = n(248); s.frames = n(252); }
            if (const uint32_t p = n(84), m = n(88); p < h.size() && m < 2000) s.name = h.substr(p, m);
            if (n(128) != UINT32_MAX && (n(128) & 0x40)) if (const size_t x = 16 + size_t(len); h.compare(std::min(x, h.size()), 4, "EXTH") == 0) {
                size_t p = x + 12;
                for (uint32_t i = 0, c = std::min(B32(h, x + 8), 5000u); i < c && p + 8 <= h.size(); ++i) { const uint32_t m = B32(h, p + 4); if (m < 8 || p + m > h.size()) break; s.extra.push_back({B32(h, p), h.substr(p + 8, m - 8)}); p += m; }
            }
        }
        s_ = std::move(s);
        return true;
    }

    static void Palm(const std::string& s, std::string& out) {
        const size_t start = out.size();
        for (size_t i = 0; i < s.size();) {
            const uint8_t c = uint8_t(s[i++]);
            if (c >= 1 && c <= 8) { const size_t n = std::min<size_t>(c, s.size() - i); out.append(s, i, n); i += n; }
            else if (c < 0x80) out += char(c);
            else if (c >= 0xC0) { out += ' '; out += char(c ^ 0x80); }
            else {
                if (i >= s.size()) return;
                const uint32_t w = uint32_t(c) << 8 | uint8_t(s[i++]), back = w >> 3 & 0x7FF;
                if (!back || back > out.size() - start) continue;
                for (uint32_t n = (w & 7) + 3; n; --n) out += out[out.size() - back];
            }
        }
    }

    struct Word_ { std::string s; bool done = false, busy = false; };
    uint32_t dict_[256]{};
    uint64_t low_[33]{}, high_[33]{};
    std::vector<Word_> words_;
    size_t steps_ = 0;
    bool Huff() {
        const std::string h = Rec(base_ + s_.huff);
        if (h.compare(0, 4, "HUFF") || s_.huffs < 2 || s_.huffs > 5000) return false;
        const uint32_t a = B32(h, 8), b = B32(h, 12);
        if (uint64_t(a) + 1024 > h.size() || uint64_t(b) + 256 > h.size()) return false;
        for (size_t i = 0; i < 256; ++i) dict_[i] = B32(h, a + i * 4);
        for (size_t i = 1; i <= 32; ++i) { low_[i] = uint64_t(B32(h, b + (i - 1) * 8)) << (32 - i); high_[i] = ((uint64_t(B32(h, b + (i - 1) * 8 + 4)) + 1) << (32 - i)) - 1; }
        for (uint32_t k = 1; k < s_.huffs; ++k) {
            const std::string c = Rec(size_t(base_) + s_.huff + k);
            if (c.compare(0, 4, "CDIC") || c.size() < 16) return false;
            const uint32_t total = B32(c, 8), bits = B32(c, 12);
            if (bits > 20 || total > (1u << 22) || total < words_.size()) return false;
            for (uint32_t i = 0, n = std::min(1u << bits, total - uint32_t(words_.size())); i < n; ++i) {
                const size_t p = 16 + size_t(B16(c, 16 + size_t(i) * 2));
                const uint32_t len = B16(c, p);
                Word_ w;
                if (p + 2 <= c.size()) w.s = c.substr(p + 2, len & 0x7FFF);
                w.done = (len & 0x8000) != 0;
                words_.push_back(std::move(w));
            }
        }
        return true;
    }
    bool Unhuff(const std::string& s, std::string& out, int depth) {
        if (depth > 32) return false;
        int64_t left = int64_t(s.size()) * 8;
        size_t bit = 0;
        while (left > 0) {
            if (++steps_ > 400000000 || out.size() > kText + (1u << 20)) return false;
            uint64_t v = 0;
            for (size_t i = 0, p = bit >> 3; i < 5; ++i, ++p) v = v << 8 | (p < s.size() ? uint8_t(s[p]) : 0);
            const uint32_t code = uint32_t(v >> (8 - (bit & 7)));
            const uint32_t d = dict_[code >> 24];
            uint32_t len = d & 31;
            uint64_t high = ((uint64_t(d >> 8) + 1) << (32 - len)) - 1;
            if (!len) return false;
            if (!(d & 0x80)) { while (len <= 32 && code < low_[len]) ++len; if (len > 32) return false; high = high_[len]; }
            bit += len;
            if ((left -= len) < 0) break;
            if (high < code) return false;
            const uint64_t r = (high - code) >> (32 - len);
            if (r >= words_.size()) return false;
            Word_& w = words_[size_t(r)];
            if (!w.done) {
                if (w.busy) return false;
                w.busy = true;
                std::string open;
                const bool ok = Unhuff(w.s, open, depth + 1);
                w.busy = false;
                if (!ok || open.size() > (1u << 20)) return false;
                w.s = std::move(open);
                w.done = true;
            }
            out += w.s;
        }
        return true;
    }

    // Lists of named entries with numbered values: the contents and the pieces of the pages.
    struct Entry {
        std::string name;
        std::vector<std::pair<uint8_t, std::vector<uint32_t>>> tags;
        bool Has(uint8_t t) const { for (auto& [k, v] : tags) if (k == t && !v.empty()) return true; return false; }
        uint32_t Value(uint8_t t, size_t i = 0) const { for (auto& [k, v] : tags) if (k == t && i < v.size()) return v[i]; return 0; }
    };
    static uint32_t Varint(const std::string& s, size_t& p) { uint32_t v = 0; for (int i = 0; i < 5 && p < s.size(); ++i) { const uint8_t c = uint8_t(s[p++]); v = v << 7 | (c & 0x7F); if (c & 0x80) break; } return v; }
    bool Index(uint32_t rec, std::vector<Entry>& out, std::vector<std::string>& names) const {
        if (rec == UINT32_MAX) return false;
        const std::string h = Rec(size_t(base_) + rec);
        if (h.compare(0, 4, "INDX") || h.size() < 56) return false;
        const uint32_t tagAt = B32(h, 4), count = std::min(B32(h, 24), 5000u), extra = std::min(B32(h, 52), 500u);
        if (tagAt + 12ull > h.size() || h.compare(tagAt, 4, "TAGX")) return false;
        struct Kind { uint8_t tag, values, mask, end; };
        std::vector<Kind> kinds;
        const uint32_t control = std::min(B32(h, tagAt + 8), 16u), stopAt = B32(h, tagAt + 4);
        for (size_t p = 12; p + 4 <= stopAt && tagAt + p + 4 <= h.size() && kinds.size() < 200; p += 4) kinds.push_back({uint8_t(h[tagAt + p]), uint8_t(h[tagAt + p + 1]), uint8_t(h[tagAt + p + 2]), uint8_t(h[tagAt + p + 3])});
        for (uint32_t i = 0; i < extra; ++i) names.push_back(Rec(size_t(base_) + rec + count + 1 + i));
        for (uint32_t i = 1; i <= count; ++i) {
            const std::string d = Rec(size_t(base_) + rec + i);
            if (d.compare(0, 4, "INDX")) return false;
            const uint32_t list = B32(d, 20), n = std::min(B32(d, 24), 65535u);
            for (uint32_t j = 0; j < n && out.size() < 500000; ++j) {
                size_t p = B16(d, size_t(list) + 4 + j * 2ull);
                const size_t end = j + 1 < n ? B16(d, size_t(list) + 6 + j * 2ull) : list;
                if (p >= end || end > d.size()) continue;
                Entry e;
                const size_t len = uint8_t(d[p++]);
                e.name = d.substr(p, len);
                p += len;
                size_t c = p, v = p + control;
                struct Want { uint8_t tag; uint32_t count, bytes; uint8_t values; };
                std::vector<Want> want;
                for (auto& k : kinds) {
                    if (k.end == 1) { ++c; continue; }
                    uint32_t x = c < end ? uint8_t(d[c]) & k.mask : 0;
                    if (!x) continue;
                    if (x == k.mask && std::popcount(k.mask) > 1) want.push_back({k.tag, 0, Varint(d, v), k.values});
                    else want.push_back({k.tag, x == k.mask ? 1 : x >> std::countr_zero(k.mask), 0, k.values});
                }
                for (auto& w : want) {
                    std::vector<uint32_t> got;
                    if (w.count) for (uint32_t q = 0; q < w.count * w.values && v < end; ++q) got.push_back(Varint(d, v));
                    else for (const size_t to = std::min<size_t>(end, v + w.bytes); v < to;) got.push_back(Varint(d, v));
                    e.tags.push_back({w.tag, std::move(got)});
                }
                out.push_back(std::move(e));
            }
        }
        return !out.empty();
    }
};

uint32_t Base32(std::string_view s) { uint32_t v = 0; for (const char c : s) { const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'V' ? c - 'A' + 10 : c >= 'a' && c <= 'v' ? c - 'a' + 10 : -1; if (d < 0) break; v = v * 32 + uint32_t(d); } return v; }

// The tags of these books as tidy ones: every value in quotes, places and pictures by name.
class Tidy {
public:
    Tidy(const std::string& s, const Mobi& m, bool newer) : s_(s), m_(m), newer_(newer) {}
    std::vector<uint32_t> places;    // where links lead, sorted

    // First go: where the links lead.
    void Look(const std::vector<Mobi::Place>& toc) {
        for (auto& t : toc) places.push_back(t.pos);
        for (size_t p = 0; (p = s_.find(newer_ ? "kindle:pos:fid:" : "filepos=", p)) != s_.npos && places.size() < 400000;) { places.push_back(Target(std::string_view(s_).substr(p, 60))); p += 8; }
        std::sort(places.begin(), places.end());
        places.erase(std::unique(places.begin(), places.end()), places.end());
    }
    std::string Piece(size_t from, size_t to, const std::function<std::string(uint32_t)>& name) {
        std::string o;
        size_t next = size_t(std::lower_bound(places.begin(), places.end(), uint32_t(from)) - places.begin());
        for (size_t p = from; p < to;) {
            const bool tag = s_[p] == '<';
            size_t e = tag ? s_.find('>', p) : s_.find('<', p);
            e = e == s_.npos || e >= to ? to : tag ? e + 1 : e;
            if (tag) {
                for (; next < places.size() && places[next] < e; ++next) o += "<a id=\"p" + std::to_string(places[next]) + "\"/>";
                One(std::string_view(s_).substr(p, e - p), o, name);
            } else {
                size_t q = p;
                for (; next < places.size() && places[next] < e; ++next) { const size_t at = std::max<size_t>(places[next], q); o.append(s_, q, at - q); q = at; o += "<a id=\"p" + std::to_string(places[next]) + "\"/>"; }
                o.append(s_, q, e - q);
            }
            p = e;
        }
        return o;
    }

private:
    uint32_t Target(std::string_view v) const {
        if (!newer_) { size_t p = v.find_first_of("0123456789"); return p == v.npos ? UINT32_MAX : uint32_t(strtoul(std::string(v.substr(p, 12)).c_str(), nullptr, 10)); }
        const size_t f = v.find("fid:"), o = v.find(":off:");
        if (f == v.npos || o == v.npos) return UINT32_MAX;
        const uint32_t row = Base32(v.substr(f + 4)), off = Base32(v.substr(o + 5));
        return row < m_.pieces.size() ? m_.pieces[row].into + off : UINT32_MAX;
    }
    void One(std::string_view t, std::string& o, const std::function<std::string(uint32_t)>& name) {
        if (t.size() < 3 || t[1] == '/' || t[1] == '!' || t[1] == '?') { o += t; return; }
        const bool self = t[t.size() - 2] == '/';
        const std::string_view in = t.substr(1, t.size() - (self ? 3 : 2));
        size_t p = std::min(in.find_first_of(" \t\r\n"), in.size());
        const std::string tag(in.substr(0, p));
        if (tag == "mbp:pagebreak") { o += "<div style=\"margin-top:28px\"></div>"; return; }
        o += "<" + tag;
        std::string style;
        while (p < in.size()) {
            while (p < in.size() && (in[p] == ' ' || in[p] == '\t' || in[p] == '\r' || in[p] == '\n')) ++p;
            size_t e = std::min(in.find_first_of("= \t\r\n", p), in.size());
            std::string key(in.substr(p, e - p)), v;
            if (key.empty()) break;
            for (char& c : key) c = char(tolower(uint8_t(c)));
            p = e;
            if (p < in.size() && in[p] == '=') {
                ++p;
                if (p < in.size() && (in[p] == '"' || in[p] == '\'')) { const size_t q = std::min(in.find(in[p], p + 1), in.size()); v = in.substr(p + 1, q - p - 1); p = q + 1; }
                else { e = std::min(in.find_first_of(" \t\r\n", p), in.size()); v = in.substr(p, e - p); p = e; }
            }
            if (key == "filepos") { key = "href"; v = name(Target(v)); }
            else if (key == "recindex") { key = "src"; v = "img/" + std::to_string(atoi(v.c_str())); }
            else if (v.starts_with("kindle:pos:")) v = name(Target(v));
            else if (v.starts_with("kindle:embed:")) v = "img/" + std::to_string(Base32(std::string_view(v).substr(13)));
            else if (v.starts_with("kindle:flow:")) v = "flow/" + std::to_string(Base32(std::string_view(v).substr(12)));
            else if (!newer_ && (tag == "p" || tag == "div" || tag == "blockquote") && (key == "width" || key == "height")) { if (v != "0" && v != "0pt" && v != "0em") style += (key == "width" ? "text-indent:" : "margin-top:") + v + (isdigit(uint8_t(v.empty() ? 'x' : v.back())) ? "px;" : ";"); continue; }
            if (key == "style") { style += v + ";"; continue; }
            for (char& c : v) if (c == '"') c = '\'';
            o += " " + key + "=\"" + v + "\"";
        }
        for (char& c : style) if (c == '"') c = '\'';
        if (!style.empty()) o += " style=\"" + style + "\"";
        o += self ? "/>" : ">";
    }
    const std::string& s_;
    const Mobi& m_;
    bool newer_;
};

bool ReadMobi(const std::wstring& path, Book& b, Loose& out, std::wstring& err, const Stop& stop) {
    const auto book = std::make_shared<Mobi>(path);
    Mobi& m = *book;
    if (!m.Open(err)) return false;
    if (m.locked) { err = kShop; return false; }
    std::string raw;
    if (!m.Raw(raw, stop, err)) { if (err.empty()) err = L"the book has no text"; return false; }
    if (raw.compare(0, 4, "%MOP") == 0) { err = L"a Kindle copy of a printed book, which is a PDF inside"; return false; }
    const bool newer = m.Newer();
    if (newer) m.Assemble(raw);
    if (m.pages.empty()) m.pages.push_back({0, uint32_t(raw.size())});
    m.pages.back().second = uint32_t(raw.size());
    if (raw.find('<') == raw.npos || (raw.find("</") == raw.npos && raw.find("<p") == raw.npos)) {   // plain words
        std::string h;
        for (const char c : raw) { if (c == '<') h += "&lt;"; else if (c == '&') h += "&amp;"; else if (c == '\n') h += "<br/>"; else h += c; }
        raw = std::move(h);
        m.pages = {{0, uint32_t(raw.size())}};
    }
    const auto toc = m.Contents();
    Tidy tidy(raw, m, newer);
    tidy.Look(toc);
    auto page = [&](uint32_t pos) { const auto i = std::upper_bound(m.pages.begin(), m.pages.end(), pos, [](uint32_t p, auto& r) { return p < r.first; }); return size_t(i == m.pages.begin() ? 0 : i - m.pages.begin() - 1); };
    auto name = [&](uint32_t pos) { return pos == UINT32_MAX || pos >= raw.size() ? std::string() : "t" + std::to_string(page(pos)) + ".html#p" + std::to_string(pos); };
    for (size_t i = 0; i < m.pages.size(); ++i) {
        if (stop()) return false;
        const auto [from, to] = m.pages[i];
        if (from >= to || to > raw.size()) continue;
        std::string h = tidy.Piece(from, to, name);
        if (m.CodePage() != 65001) h = WideToUtf8(m.Text(h));
        const std::string id = "t" + std::to_string(i);
        out.parts[Wide(id) + L".html"] = std::make_shared<std::string>(std::move(h));
        b.items[id] = {Wide(id) + L".html", L"application/xhtml+xml", L""};
        b.spine.push_back(id);
    }
    for (size_t i = 1; i < m.flows.size(); ++i) out.parts[L"flow/" + std::to_wstring(i)] = std::make_shared<std::string>(std::move(m.flows[i]));
    out.path = path;
    out.place = [book](const std::wstring& part) {
        const int n = part.starts_with(L"img/") ? _wtoi(part.c_str() + 4) : 0;
        return n > 0 ? book->Picture(uint32_t(n - 1)) : std::pair{uint64_t(0), 0u};
    };
    for (auto& t : toc) if (const auto n = name(t.pos); !n.empty() && !t.title.empty()) b.toc.push_back({t.title, Wide(n), t.depth});
    b.title = Trim(m.Title());
    b.author = m.Word(100);
    std::wstring date = m.Word(106);
    if (date.size() > 10 && date[10] == L'T') date.resize(10);
    Facts(b, {{L"Title", b.title}, {L"Author", b.author}, {L"Publisher", m.Word(101)}, {L"Date", date}, {L"Language", m.Word(524)}, {L"Subject", m.Word(105)}, {L"ISBN", m.Word(104)}, {L"Rights", m.Word(109)}, {L"Description", NoTags(m.Word(103))},
              {L"Format", newer ? L"Kindle (KF8)" : L"Mobipocket"}});
    out.damaged = m.damaged;
    out.cut = m.cut;
    return true;
}

bool IsFb2(const std::wstring& path) { const auto l = ToLower(path); return l.ends_with(L".fb2") || l.ends_with(L".fbz") || l.ends_with(L".fb2.zip"); }

} // namespace

bool OtherCover(IWICImagingFactory* wic, const std::wstring& path, int px, const Stop& stop, thumbs::Pixels& out) {
    std::wstring err;
    std::string raw;
    if (IsFb2(path)) { Fb2 f; if (f.Load(path, err, stop ? stop : Stop([] { return false; }))) if (const auto c = f.Cover(); !c.empty()) raw = f.Binary(c); }
    else { Mobi m(path); if (m.Open(err)) raw = m.Cover(); }
    return !raw.empty() && !(stop && stop()) && page::DecodeAny(wic, raw, px, out);
}

bool ReadOther(const std::wstring& path, const std::wstring&, page::Page& p, std::wstring& err, const Stop& stop) {
    Book b;
    Loose parts;
    if (!(IsFb2(path) ? ReadFb2(path, b, parts, err, stop) : ReadMobi(path, b, parts, err, stop))) return false;
    return Compose(b, parts, p, err, stop);
}

} // namespace glimpse::fil::epub

namespace glimpse {

void RegisterEbookPreviewer() {
    PreviewerDesc d{L"files.ebook", kPrioDocument + 1, [](const FileInfo& f) { return !f.isDir && (ExtIn(f.ext, {L"fb2", L"fbz", L"mobi", L"azw", L"azw3", L"prc"}) || (f.ext == L"zip" && ToLower(f.name).ends_with(L".fb2.zip"))); },
                    [](IHost& h) { return fil::page::CreateView(h, fil::epub::ReadOther, 780, 980); }};
    d.category = L"Books";
    d.exts = L"fb2 fbz mobi azw azw3 prc";
    d.about = L"FictionBook, Mobipocket and Kindle books as one long page with their pictures, tables, notes and links, and the chapters to choose "
              L"from. Books protected by a shop show their details, and so does the newest Kindle format, KFX.";
    AddPreviewer(d);
}

} // namespace glimpse
