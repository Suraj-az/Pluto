// Pluto image module - see img_svg_full.h.
#include "image/img_svg_full.h"
#include "image/img_common.h"
#ifdef GLIMPSE_WITH_FILES
#include "files/fil_zip.h"
#endif
#ifdef PLUTO_WITH_RUST
#include "image/pluto_formats.h"
#endif
#include <dwrite_3.h>
#include <algorithm>
#include <mutex>
#include <cmath>
#include <string_view>
#include <unordered_map>

namespace glimpse::img {
namespace {

std::wstring FromCodePage(UINT cp, const uint8_t* p, size_t n) {
    const int c = MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(p), int(n), nullptr, 0);
    std::wstring w(size_t(std::max(c, 0)), L'\0');
    if (c > 0) MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(p), int(n), w.data(), c);
    return w;
}

// The declared encoding, 0 = UTF-8 or unknown.
UINT CodePage(std::string_view head) {
    const size_t e = head.find("encoding=");
    if (head.substr(0, 5) != "<?xml" || e == head.npos || e > head.find("?>") || e + 10 >= head.size()) return 0;
    const size_t end = head.find(head[e + 9], e + 10);
    if (end == head.npos) return 0;
    std::string s(head.substr(e + 10, end - e - 10));
    for (char& c : s) c = char(tolower(uint8_t(c)));
    if (s == "iso-8859-1" || s == "latin1" || s == "us-ascii") return 1252;
    if (s.rfind("iso-8859-", 0) == 0) return 28590u + UINT(atoi(s.c_str() + 9));
    if (s.rfind("windows-", 0) == 0) return UINT(atoi(s.c_str() + 8));
    if (s == "shift_jis" || s == "shift-jis") return 932;
    if (s == "gb2312" || s == "gbk") return 936;
    if (s == "euc-kr") return 949;
    if (s == "big5") return 950;
    if (s == "euc-jp") return 20932;
    if (s == "koi8-r") return 20866;
    return 0;
}

} // namespace

std::vector<uint8_t> SvgSource(std::vector<uint8_t> b, uint64_t maxBytes) {
#ifdef GLIMPSE_WITH_FILES
    if (b.size() > 18 && b[0] == 0x1F && b[1] == 0x8B && b[2] == 8) {   // .svgz: gzip
        const uint8_t flags = b[3];
        size_t at = 10;
        if (flags & 4) at += 2 + size_t(b[10] | b[11] << 8);
        for (int bit : {8, 16}) if (flags & bit) { while (at < b.size() && b[at]) ++at; ++at; }
        if (flags & 2) at += 2;
        std::string out;
        bool cut = false;
        if (at >= b.size() || !zip::Inflate(b.data() + at, b.size() - at, out, size_t(maxBytes), &cut) || cut) return {};
        b.assign(out.begin(), out.end());
    }
#endif
    if (b.size() < 5 || b.size() > maxBytes) return {};
    std::wstring w;
    if ((b[0] == 0xFF && b[1] == 0xFE) || (b[0] == 0xFE && b[1] == 0xFF)) {
        const int hi = b[0] == 0xFE ? 0 : 1;
        w.resize((b.size() - 2) / 2);
        for (size_t i = 0; i < w.size(); ++i) w[i] = wchar_t(b[2 + 2 * i + hi] << 8 | b[3 + 2 * i - hi]);
    } else {
        if (b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) b.erase(b.begin(), b.begin() + 3);
        const char* p = reinterpret_cast<const char*>(b.data());
        UINT cp = CodePage({p, std::min<size_t>(b.size(), 400)});
        if (!cp && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, int(b.size()), nullptr, 0)) cp = 1252;   // says UTF-8, but isn't
        if (!cp) return b;
        w = FromCodePage(cp, b.data(), b.size());
        if (w.empty()) return b;
    }
    std::string u = WideToUtf8(w);
    // The declaration no longer holds.
    if (u.rfind("<?xml", 0) == 0) if (size_t e = u.find("?>"); e != u.npos) u.erase(0, e + 2);
    u.erase(0, u.find_first_not_of(" \t\r\n"));
    return {u.begin(), u.end()};
}

bool TooManySvgParts(const std::vector<uint8_t>& b) {
    const std::string_view t(reinterpret_cast<const char*>(b.data()), b.size());
    // Every element with an id: how many elements it holds itself, and which other ones it holds or refers to.
    struct Part { double own = 0; std::vector<std::string_view> refs; std::vector<size_t> in; double all = -1; };
    std::vector<Part> parts(1);
    std::unordered_map<std::string_view, size_t> ids;
    std::vector<size_t> open{0};     // the part each open element belongs to
    bool uses = false;
    size_t longest = 0;              // id
    for (size_t p = t.find('<'); p != t.npos && p + 1 < t.size(); p = t.find('<', p + 1)) {
        if (t[p + 1] == '/') { if (open.size() > 1) open.pop_back(); continue; }
        if (t[p + 1] == '?') continue;
        if (t[p + 1] == '!') { if (!t.compare(p, 4, "<!--") && (p = t.find("-->", p)) == t.npos) break; continue; }
        const size_t e = t.find('>', p);
        if (e == t.npos) break;
        const std::string_view tag = t.substr(p, e - p);
        size_t part = open.back();
        if (const size_t i = tag.find(" id="); i != tag.npos && i + 5 < tag.size()) {
            const size_t end = tag.find(tag[i + 4], i + 5);
            if (end != tag.npos) {
                parts.emplace_back();
                parts[part].in.push_back(parts.size() - 1);
                part = parts.size() - 1;
                longest = std::max(longest, end - i - 5);
                ids.emplace(tag.substr(i + 5, end - i - 5), part);
            }
        }
        ++parts[part].own;
        size_t stop = 0;      // where the reference ends; for "url(#url(#..." it is the same place each time
        for (size_t r = tag.find('#'); r != tag.npos; r = tag.find('#', r + 1))
            if (r > 4 && (tag.substr(r - 4, 4) == "url(" || tag.substr(r - 4, 3) == "ef=")) {
                if (stop <= r) stop = std::min(tag.find_first_of(")\"' ", r), tag.size());
                parts[part].refs.push_back(tag.substr(r + 1, stop - r - 1));
                uses = true;
            }
        if (tag.back() != '/') open.push_back(part);
        p = e;                // nothing inside a tag is another tag
    }
    if (!uses) return false;
    // Depth first without recursion. -2 marks a part that is being counted: a circle counts nothing.
    std::vector<size_t> todo{0};
    while (!todo.empty()) {
        const size_t i = todo.back();
        Part& p = parts[i];
        if (p.all >= 0) { todo.pop_back(); continue; }
        const bool second = p.all == -2;
        p.all = -2;
        double sum = p.own;
        auto child = [&](size_t c) { if (second) sum += std::max(0.0, parts[c].all); else if (parts[c].all == -1) todo.push_back(c); };
        for (size_t c : p.in) child(c);
        for (auto r : p.refs) if (r.size() <= longest) if (const auto it = ids.find(r); it != ids.end()) child(it->second);
        if (second) { p.all = std::min(sum, 1e18); todo.pop_back(); }
    }
    return parts[0].all > 4e6;
}

bool NeedsFullSvg(const std::vector<uint8_t>& b) {
    const std::string_view t(reinterpret_cast<const char*>(b.data()), b.size());
    // What Direct2D draws. Anything else needs the other renderer, except what isn't drawn at all.
    static constexpr std::string_view plain[] = {"svg", "g", "defs", "path", "rect", "circle", "ellipse", "line", "polyline", "polygon", "linearGradient",
                                                 "radialGradient", "stop", "clipPath", "use", "title", "desc", "metadata"};
    int roots = 0;
    // A tag ends at the next < too, if nothing closes it, so that no text is read again for every tag before it.
    for (size_t p = t.find('<'); p != t.npos; p = t.find('<', p + 1)) {
        if (p + 1 >= t.size()) break;
        const char c = t[p + 1];
        if (c == '/' || c == '?') continue;
        if (t.compare(p, 4, "<!--") == 0) { p = t.find("-->", p); if (p == t.npos) break; continue; }
        if (c == '!') { if (t.compare(p, 9, "<!DOCTYPE") || t.substr(p, t.find_first_of("<>", p + 1) - p).find('[') != t.npos) return true; continue; }   // entities, CDATA
        size_t e = p + 1;
        while (e < t.size() && !strchr(" \t\r\n/<>", t[e])) ++e;
        std::string_view name = t.substr(p + 1, e - p - 1);
        if (const size_t colon = name.find(':'); colon != name.npos) {
            if (name.substr(0, colon) != "svg") continue;     // an editor's own notes
            return true;
        }
        if (std::find(std::begin(plain), std::end(plain), name) == std::end(plain) || (name == "svg" && ++roots > 1)) return true;
        // Values Direct2D reads wrongly, though it knows the attribute.
        const std::string_view tag = t.substr(e, t.find_first_of("<>", e) - e);
        if (tag.find(" href=") != tag.npos) return true;                        // it wants xlink:href
        if (name == "svg" && tag.find(" transform=") != tag.npos) return true;
        if (tag.find("url(") != tag.npos && tag.find("-opacity") != tag.npos) return true;
        if (name.ends_with("Gradient") && (tag.find(" fr=") != tag.npos || (tag.find("href=") != tag.npos && tag.find("gradientTransform") == tag.npos))) return true;
        if (name == "ellipse" && (tag.find(" rx=") == tag.npos || tag.find(" ry=") == tag.npos)) return true;
        for (size_t o = tag.find("opacity"); o != tag.npos; o = tag.find("opacity", o + 7)) {
            const auto value = tag.substr(o, 200);
            if (const size_t v = value.find_first_of(";%\"'<", value.find_first_of("0123456789.")); v != value.npos && value[v] == '%') return true;
        }
        for (size_t s = tag.find("style="); s != tag.npos; s = tag.npos) if (tag.find("transform:", s) != tag.npos || tag.find("/*", s) != tag.npos) return true;
        for (size_t o = tag.find("rgb("); o != tag.npos; o = tag.find("rgb(", o + 4)) if (const auto value = tag.substr(o, 200); value.substr(0, value.find(')')).find_first_of("./") != value.npos) return true;
        for (size_t o = tag.find('#'); o != tag.npos; o = tag.find('#', o + 1)) {   // #RGBA and #RRGGBBAA
            const size_t n = std::min(tag.find_first_not_of("0123456789abcdefABCDEF", o + 1), tag.size()) - o - 1;
            if ((n == 4 || n == 8) && o && strchr("\"': ", tag[o - 1]) && (o < 6 || tag.compare(o - 6, 5, "href="))) return true;
        }
    }
    for (std::string_view s : {"filter", "mask", "marker", "blend-mode", "isolation", "rgba(", "hsl", "var(", "light-dark(", "calc(", "transform-origin", "transform-box", "paint-order",
                               "vector-effect", "shape-rendering", "pathLength", "systemLanguage", "transparent", "background", "em\"", "ex\"", "url('", "url(&quot;", "context-", "rotate:", "translate:", "scale:", "linearRGB", "!important", "clip-path:path", "clip-path:circle"})
        if (t.find(s) != t.npos) return true;
    return false;
}

namespace {

// Where the bracket that opens at `open` closes, npos = nowhere.
size_t Closing(std::string_view t, size_t open) {
    int depth = 0;
    for (size_t i = open; i < t.size() && i < open + 4000; ++i) {
        if (t[i] == '(') ++depth;
        else if (t[i] == ')' && !--depth) return i;
        else if (t[i] == '<' || t[i] == '{') break;
    }
    return std::string_view::npos;
}
std::string_view Trimmed(std::string_view s) {
    while (!s.empty() && isspace(uint8_t(s.front()))) s.remove_prefix(1);
    while (!s.empty() && isspace(uint8_t(s.back()))) s.remove_suffix(1);
    return s;
}

// light-dark(a, b) is a. var(--n, x) is what the drawing says for --n, else x.
struct Css {
    std::string_view all;
    std::unordered_map<std::string_view, std::string_view> known;
    size_t budget;
    int steps = 200000;       // a value can be made of values made of values

    std::string Value(std::string_view name) {   // the first "--name: value" of the drawing, all of them found in one go
        for (size_t p = known.empty() ? all.find("--") : all.npos; p != all.npos; p = all.find("--", p)) {
            const size_t from = p;
            p = std::min(all.find_first_of(" \t\r\n:;,()<>{}\"'", p), all.size());
            size_t e = p;
            while (e < all.size() && isspace(uint8_t(all[e]))) ++e;
            if (e >= all.size() || all[e] != ':') continue;
            const std::string_view v = all.substr(e + 1, 400);
            const size_t end = v.find_first_of(";}\"<");
            known.try_emplace(all.substr(from, p - from), end == v.npos ? std::string_view() : Trimmed(v.substr(0, end)));
        }
        known.try_emplace(std::string_view());
        const auto it = known.find(name);
        return it == known.end() ? std::string() : std::string(it->second);
    }
    std::string Plain(std::string_view s, int depth = 0) {
        std::string out;
        size_t at = 0, a = 0, b = 0;
        while (at < s.size()) {
            if (a <= at) a = s.find("light-dark(", at);
            if (b <= at) b = s.find("var(--", at);
            const size_t p = std::min(a, b);
            if (p == s.npos || depth > 8 || out.size() > budget || --steps < 0) break;
            const size_t open = s.find('(', p), close = Closing(s, open);
            if (close == s.npos) { out += s.substr(at, open + 1 - at); at = open + 1; continue; }
            const std::string_view in = s.substr(open + 1, close - open - 1);
            size_t comma = 0;
            for (int d = 0; comma < in.size() && (in[comma] != ',' || d); ++comma) d += in[comma] == '(' ? 1 : in[comma] == ')' ? -1 : 0;
            const std::string_view first = Trimmed(in.substr(0, comma)), rest = comma < in.size() ? Trimmed(in.substr(comma + 1)) : std::string_view();
            out += s.substr(at, p - at);
            if (p == a) out += Plain(first, depth + 1);
            else {
                const std::string v = Value(first);
                out += v.empty() ? Plain(rest, depth + 1) : Plain(v, depth + 1);
            }
            at = close + 1;
        }
        out += s.substr(std::min(at, s.size()));
        return out;
    }
};

// The number of attribute or CSS property `name` in s, -1 = none or not a plain length.
double Number(std::string_view s, std::string_view name) {
    for (size_t p = s.find(name); p != s.npos; p = s.find(name, p + 1)) {
        if (p && !strchr(" \t\r\n;\"'", s[p - 1])) continue;
        size_t e = p + name.size();
        while (e < s.size() && strchr(" =:\"'", s[e])) ++e;
        char* end = nullptr;
        const std::string num(s.substr(e, 24));
        const double v = strtod(num.c_str(), &end);
        if (end == num.c_str() || *end == '%') return -1;
        return v;
    }
    return -1;
}

// The words of a piece of HTML, a line per paragraph. false = more than words.
bool HtmlText(std::string_view h, std::vector<std::string>& lines) {
    std::string cur;
    auto done = [&] { if (!cur.empty() && cur.back() == ' ') cur.pop_back(); if (!cur.empty()) lines.push_back(cur); cur.clear(); };
    for (size_t i = 0; i < h.size();) {
        if (h[i] == '<') {
            const size_t e = h.find('>', i);
            if (e == h.npos) return false;
            std::string tag;
            for (size_t k = i + 1 + (h[i + 1] == '/'); k < e && isalnum(uint8_t(h[k])); ++k) tag += char(tolower(uint8_t(h[k])));
            for (const char* no : {"img", "math", "svg", "table", "input", "button", "iframe", "canvas", "video", "style", "script", "select", "textarea"}) if (tag == no) return false;
            for (const char* block : {"br", "p", "div", "li", "h1", "h2", "h3", "h4"}) if (tag == block) done();
            i = e + 1;
        } else {
            if (!isspace(uint8_t(h[i]))) cur += h[i];
            else if (!cur.empty() && cur.back() != ' ') cur += ' ';
            ++i;
        }
    }
    done();
    return lines.size() <= 40;
}

} // namespace

std::vector<uint8_t> PlainSvg(const std::vector<uint8_t>& b, bool& missing) {
    missing = false;
    std::string_view src(reinterpret_cast<const char*>(b.data()), b.size());
    std::string css;
    if (src.find("light-dark(") != src.npos || src.find("var(--") != src.npos) {
        css = Css{src, {}, src.size() * 2 + 4096}.Plain(src);
        src = css;
    }
    std::string out;
    int inSwitch = 0;
    size_t from = 0;
    for (size_t p = src.find('<'); p != src.npos; p = src.find('<', p + 1)) {
        if (!src.compare(p, 7, "<switch")) ++inSwitch;
        else if (!src.compare(p, 8, "</switch")) --inSwitch;
        if (inSwitch > 0 || src.compare(p, 14, "<foreignObject")) continue;   // in a switch something else stands in for it
        const size_t head = src.find('>', p);
        if (head == src.npos) break;
        if (src[head - 1] == '/') continue;
        const size_t end = src.find("</foreignObject", p);
        if (end == src.npos) break;
        if (end < head) { p = head; continue; }
        const std::string_view attrs = src.substr(p, head - p), html = src.substr(head + 1, end - head - 1);
        const double w = Number(attrs, "width"), h = Number(attrs, "height"), x = std::max(0.0, Number(attrs, "x")), y = std::max(0.0, Number(attrs, "y"));
        std::vector<std::string> lines;
        const bool words = HtmlText(html, lines);
        if (words && lines.empty()) { p = end; continue; }
        if (!words || w <= 0 || h <= 0) { missing = true; p = end; continue; }
        double size = Number(html, "font-size");
        if (size <= 0) size = 16;
        // HTML wraps at the width of its box: as many rows as fit the height, about the same length each.
        const size_t rows = size_t(std::clamp(std::lround(h / (size * 1.5)), 1l, 40l));
        while (lines.size() < rows) {
            size_t big = 0;
            for (size_t i = 1; i < lines.size(); ++i) if (lines[i].size() > lines[big].size()) big = i;
            const std::string s = lines[big];
            size_t cut = s.npos;
            if (s.size() * size * .45 > w)
                for (size_t i = s.find(' '); i != s.npos; i = s.find(' ', i + 1)) if (cut == s.npos || std::max(i, s.size() - i) < std::max(cut, s.size() - cut)) cut = i;
            if (cut == s.npos) break;
            lines[big] = s.substr(0, cut);
            lines.insert(lines.begin() + ptrdiff_t(big) + 1, s.substr(cut + 1));
        }
        const double step = std::min(h / double(lines.size()), size * 1.5), top = y + h / 2 - step * double(lines.size() - 1) / 2;
        out += src.substr(from, p - from);
        std::string color = "currentColor";
        for (size_t c = html.find("color:"); c != html.npos; c = html.find("color:", c + 1)) {
            if (c && !strchr(" \t;\"'", html[c - 1])) continue;
            const std::string_view v = Trimmed(html.substr(c + 6, html.find_first_of(";\"'", c) - c - 6));
            if (!v.empty() && v.size() < 40) color = v;
            break;
        }
        for (size_t i = 0; i < lines.size(); ++i) {
            char pos[160];
            snprintf(pos, sizeof pos, "<text x=\"%.2f\" y=\"%.2f\" text-anchor=\"middle\" dominant-baseline=\"central\" style=\"stroke:none;fill:", x + w / 2, top + step * double(i));
            out += pos + color + (Number(html, "font-size") > 0 ? ";font-size:" + std::to_string(size) + "px" : "") + "\">" + lines[i] + "</text>";
        }
        from = src.find('>', end);
        if (from == src.npos) return b;
        p = from++;
    }
    out += src.substr(from);
    return {out.begin(), out.end()};
}

#ifdef PLUTO_WITH_RUST
// The fonts a drawing asks for, from DirectWrite. The files are mapped, not copied, and stay until the drawing is closed.
struct FullSvg::Fonts {
    struct Face {
        ComPtr<IDWriteFontFace> face;
        ComPtr<IDWriteFontFileStream> stream;
        void* ctx = nullptr;
        const void* data = nullptr;
        uint64_t size = 0;
    };
    ComPtr<IDWriteFactory2> dw;
    ComPtr<IDWriteFontCollection> all;
    ComPtr<IDWriteFontFallback> fallback;
    std::vector<Face> faces;     // key - 1
    std::mutex m;

    Fonts() {
        if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2), reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) {
            dw->GetSystemFontCollection(&all);
            dw->GetSystemFontFallback(&fallback);
        }
    }
    ~Fonts() { for (auto& f : faces) if (f.stream && f.ctx) f.stream->ReleaseFileFragment(f.ctx); }

    ComPtr<IDWriteFont> Family(const std::wstring& name, UINT32 weight, UINT32 style, UINT32 stretch) const {
        UINT32 i = 0;
        BOOL there = FALSE;
        ComPtr<IDWriteFontFamily> fam;
        ComPtr<IDWriteFont> font;
        if (all && SUCCEEDED(all->FindFamilyName(name.c_str(), &i, &there)) && there && SUCCEEDED(all->GetFontFamily(i, &fam)))
            fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT(std::clamp(weight, 1u, 999u)), DWRITE_FONT_STRETCH(stretch), DWRITE_FONT_STYLE(style), &font);
        return font;
    }
    // The names browsers use for fonts Windows has under another one.
    static const wchar_t* Real(const std::wstring& n) {
        static const struct { const wchar_t *css, *real; } t[] = {
            {L"serif", L"Times New Roman"}, {L"sans-serif", L"Arial"}, {L"monospace", L"Consolas"}, {L"cursive", L"Comic Sans MS"}, {L"fantasy", L"Impact"},
            {L"system-ui", L"Segoe UI"}, {L"ui-sans-serif", L"Segoe UI"}, {L"ui-monospace", L"Consolas"}, {L"ui-serif", L"Times New Roman"}, {L"-apple-system", L"Segoe UI"},
            {L"BlinkMacSystemFont", L"Segoe UI"}, {L"Helvetica", L"Arial"}, {L"Helvetica Neue", L"Arial"}, {L"Times", L"Times New Roman"}, {L"Courier", L"Courier New"}};
        for (auto& e : t) if (CompareStringOrdinal(n.c_str(), -1, e.css, -1, TRUE) == CSTR_EQUAL) return e.real;
        return nullptr;
    }
    uint64_t Key(IDWriteFont* font) {
        ComPtr<IDWriteFontFace> face;
        ComPtr<IDWriteFontFile> file;
        UINT32 n = 1;
        if (!font || FAILED(font->CreateFontFace(&face)) || FAILED(face->GetFiles(&n, &file)) || n != 1) return 0;
        const void* ref = nullptr;
        UINT32 len = 0;
        file->GetReferenceKey(&ref, &len);
        for (size_t i = 0; i < faces.size(); ++i) {
            ComPtr<IDWriteFontFile> f;
            const void* r = nullptr;
            UINT32 one = 1, l = 0;
            if (faces[i].face->GetIndex() == face->GetIndex() && SUCCEEDED(faces[i].face->GetFiles(&one, &f)) && SUCCEEDED(f->GetReferenceKey(&r, &l)) && l == len && !memcmp(r, ref, l))
                return i + 1;
        }
        ComPtr<IDWriteFontFileLoader> loader;
        Face f;
        if (faces.size() >= 64 || FAILED(file->GetLoader(&loader)) || FAILED(loader->CreateStreamFromKey(ref, len, &f.stream))) return 0;
        f.face = face;
        faces.push_back(std::move(f));
        return faces.size();
    }
    // The text of one character, for DirectWrite's fallback.
    struct Text final : IDWriteTextAnalysisSource {
        std::wstring s;
        STDMETHODIMP QueryInterface(REFIID id, void** p) override {
            *p = id == __uuidof(IUnknown) || id == __uuidof(IDWriteTextAnalysisSource) ? this : nullptr;
            return *p ? S_OK : E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return 1; }
        STDMETHODIMP_(ULONG) Release() override { return 1; }
        STDMETHODIMP GetTextAtPosition(UINT32 at, const WCHAR** t, UINT32* n) override { *t = at < s.size() ? s.c_str() + at : nullptr; *n = at < s.size() ? UINT32(s.size()) - at : 0; return S_OK; }
        STDMETHODIMP GetTextBeforePosition(UINT32 at, const WCHAR** t, UINT32* n) override { *t = at && at <= s.size() ? s.c_str() : nullptr; *n = *t ? at : 0; return S_OK; }
        STDMETHODIMP_(DWRITE_READING_DIRECTION) GetParagraphReadingDirection() override { return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT; }
        STDMETHODIMP GetLocaleName(UINT32, UINT32* n, const WCHAR** l) override { *n = UINT32(s.size()); *l = L""; return S_OK; }
        STDMETHODIMP GetNumberSubstitution(UINT32, UINT32* n, IDWriteNumberSubstitution** o) override { *n = UINT32(s.size()); *o = nullptr; return S_OK; }
    };

    uint64_t Select(const std::wstring& names, UINT32 weight, UINT32 style, UINT32 stretch, UINT32 ch) {
        std::wstring first = L"Times New Roman";
        for (size_t at = 0; at <= names.size();) {
            const size_t e = std::min(names.find(L'\n', at), names.size());
            std::wstring n = names.substr(at, e - at);
            at = e + 1;
            const wchar_t* real = Real(n);
            for (const std::wstring& name : {n, std::wstring(real ? real : L"")}) {
                ComPtr<IDWriteFont> f = name.empty() ? nullptr : Family(name, weight, style, stretch);
                BOOL has = TRUE;
                if (!f || (ch && (FAILED(f->HasCharacter(ch, &has)) || !has))) continue;
                if (uint64_t k = Key(f.Get())) return k;
            }
            if (real) first = real;
        }
        if (!ch) return Key(Family(first, weight, style, stretch).Get());
        Text t;
        if (ch > 0xFFFF) t.s = {wchar_t(0xD7C0 + (ch >> 10)), wchar_t(0xDC00 + (ch & 0x3FF))};
        else t.s = wchar_t(ch);
        UINT32 n = 0;
        float scale = 1;
        ComPtr<IDWriteFont> f;
        if (!fallback || FAILED(fallback->MapCharacters(&t, 0, UINT32(t.s.size()), all.Get(), first.c_str(), DWRITE_FONT_WEIGHT(std::clamp(weight, 1u, 999u)),
                                                        DWRITE_FONT_STYLE(style), DWRITE_FONT_STRETCH(stretch), &n, &f, &scale))) return 0;
        return Key(f.Get());
    }

    static uint64_t SelectC(void* ctx, const uint8_t* names, size_t len, uint32_t weight, uint32_t style, uint32_t stretch, uint32_t ch) {
        auto* self = static_cast<Fonts*>(ctx);
        std::lock_guard lock(self->m);
        try {
            return self->Select(FromCodePage(CP_UTF8, names, std::min<size_t>(len, 4096)), weight, style, stretch, ch);
        } catch (...) { return 0; }
    }
    static int32_t LoadC(void* ctx, uint64_t key, const uint8_t** data, size_t* len, uint32_t* index) {
        auto* self = static_cast<Fonts*>(ctx);
        std::lock_guard lock(self->m);
        if (!key || key > self->faces.size()) return 0;
        Face& f = self->faces[size_t(key - 1)];
        if (!f.data && (FAILED(f.stream->GetFileSize(&f.size)) || !f.size || f.size > (256u << 20) || FAILED(f.stream->ReadFileFragment(&f.data, 0, f.size, &f.ctx)))) return 0;
        *data = static_cast<const uint8_t*>(f.data);
        *len = size_t(f.size);
        *index = f.face->GetIndex();
        return 1;
    }
};

bool FullSvg::Available() { return pluto_formats_abi() == kPlutoFormatsAbi; }

std::shared_ptr<FullSvg> FullSvg::Open(const std::vector<uint8_t>& utf8, std::wstring& err) {
    if (!Available()) { err = L"the SVG renderer has another version"; return nullptr; }
    auto s = std::make_shared<FullSvg>();
    s->fonts_ = std::make_unique<Fonts>();
    PfFontHost host{s->fonts_.get(), &Fonts::SelectC, &Fonts::LoadC};
    PfDrawing* d = nullptr;
    float size[2] = {};
    const int32_t r = pluto_svg_open(utf8.data(), utf8.size(), &host, &d, size);
    if (r != kPfOk || !d) { err = r == kPfNotADrawing ? L"not a drawing, or damaged" : L"the drawing is too complex"; return nullptr; }
    s->drawing_ = d;
    s->w_ = size[0];
    s->h_ = size[1];
    return s;
}
FullSvg::~FullSvg() { if (drawing_) pluto_svg_close(static_cast<PfDrawing*>(drawing_)); }
bool FullSvg::Draw(float sx, float sy, float dx, float dy, uint32_t w, uint32_t h, std::vector<uint32_t>& px) const {
    if (uint64_t(w) * h > (1ull << 28)) return false;
    px.assign(size_t(w) * h, 0);
    return pluto_svg_draw(static_cast<const PfDrawing*>(drawing_), sx, sy, dx, dy, w, h, reinterpret_cast<uint8_t*>(px.data()), px.size() * 4) == kPfOk;
}
#else
struct FullSvg::Fonts {};
bool FullSvg::Available() { return false; }
std::shared_ptr<FullSvg> FullSvg::Open(const std::vector<uint8_t>&, std::wstring& err) { err = L"built without the full SVG renderer"; return nullptr; }
FullSvg::~FullSvg() = default;
bool FullSvg::Draw(float, float, float, float, uint32_t, uint32_t, std::vector<uint32_t>&) const { return false; }
#endif

} // namespace glimpse::img
