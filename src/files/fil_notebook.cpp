// Jupyter notebooks as a page: the notes, the code with its colours, and the results that were saved with it. Nothing runs, and nothing is
// fetched: a picture is shown only when the notebook holds it.
#include "fil_comic.h"
#include "fil_common.h"
#include "fil_flow.h"
#include "docs/doc_json.h"
#include "docs/doc_markdown.h"
#include <algorithm>

namespace glimpse::fil::notebook {

using namespace page;
namespace json = docs::json;
namespace md = docs::markdown;

namespace {

constexpr const wchar_t* kMono = L"Cascadia Mono";
constexpr size_t kLines = 24, kFolded = 16, kChars = 6000;   // a longer result is folded down to kFolded lines
constexpr size_t kMostText = 4u << 20;                        // of one result, also when it was asked for
constexpr size_t kMostPictures = 256u << 20;
std::wstring g_whole;                                         // UI thread writes, before a reload: the notebook whose results are wanted whole
std::mutex g_mx;

std::string FromBase64(std::wstring_view s) {
    std::string out;
    out.reserve(s.size() * 3 / 4);
    uint32_t v = 0;
    int bits = 0;
    for (wchar_t c : s) {
        const int d = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (c == '=') break;
        if (d < 0) continue;
        v = v << 6 | uint32_t(d);
        if ((bits += 6) >= 8) out.push_back(char(v >> (bits -= 8)));
    }
    return out;
}

class Reader {
public:
    Reader(Page& p, const Stop& stop, bool whole) : p_(p), stop_(stop), whole_(whole) {}

    bool Run(const std::wstring& path, std::wstring& err) {
        if (!docs::LoadText(path, 64ull << 20, docs::LoadMode::Normal, CP_UTF8, b_, err, stop_)) return false;
        if (!json::Parse(b_.text, false, t_, stop_)) { err = L"notebook: " + t_.error; return false; }
        uint32_t cells = Field(0, L"cells");
        const uint32_t meta = Field(0, L"metadata");
        if (cells == kNo) {   // format 3 and older: worksheets
            const uint32_t sheets = Field(0, L"worksheets");
            if (sheets != kNo && t_.nodes[sheets].count) cells = Field(sheets + 1, L"cells");
        }
        if (cells == kNo || t_.nodes[cells].kind != json::Node::Array) { err = L"not a notebook"; return false; }
        std::wstring name = Words(Field(Field(meta, L"language_info"), L"name"));
        if (name.empty()) name = Words(Field(Field(meta, L"kernelspec"), L"language"));
        const std::wstring kernel = Words(Field(Field(meta, L"kernelspec"), L"display_name"));
        lang_ = docs::LangForFence(name.empty() ? L"python" : ToLower(name));

        size_t code = 0, notes = 0;
        for (uint32_t c = cells + 1; c < t_.nodes[cells].after; c = t_.nodes[c].after) {
            if (stop_()) return false;
            if (p_.paragraphs > 60000 || p_.chars > (40u << 20)) { p_.cut = L"the end of a very long notebook"; break; }
            const std::wstring kind = Words(Field(c, L"cell_type"));
            const std::wstring src = Words(Field(c, kind == L"code" && Field(c, L"source") == kNo ? L"input" : L"source"));
            if (kind == L"code") { ++code; Code(c, src); }
            else if (kind == L"markdown") { ++notes; Notes(c, src); }
            else if (kind == L"heading") { ++notes; const int level = std::clamp(_wtoi(std::wstring(Raw(Field(c, L"level"))).c_str()), 1, 6); Notes(c, std::wstring(size_t(level), L'#') + L" " + src); }
            else if (!src.empty()) { Label(L"Raw", 0x808080); Plain(src, kNone, kNone); }
        }
        if (p_.blocks.empty()) Label(L"This notebook is empty", 0x808080);

        p_.width = 860;
        const size_t n = code + notes;
        p_.status = (kernel.empty() ? L"Notebook" : kernel + L" notebook") + L"  ·  " + Group(n) + (n == 1 ? L" cell" : L" cells");
        InfoSection s{L"Notebook", {}};
        if (!kernel.empty()) s.rows.push_back({L"Kernel", kernel});
        if (!name.empty()) s.rows.push_back({L"Language", name + (Words(Field(Field(meta, L"language_info"), L"version")).empty() ? L"" : L" " + Words(Field(Field(meta, L"language_info"), L"version")))});
        s.rows.push_back({L"Code cells", Group(code)});
        s.rows.push_back({L"Notes", Group(notes)});
        if (results_) s.rows.push_back({L"Results", Group(results_) + (errors_ ? L", " + Group(errors_) + (errors_ == 1 ? L" of them an error" : L" of them errors") : L"")});
        if (const auto v = Field(0, L"nbformat"); v != kNo) s.rows.push_back({L"Format", std::wstring(Raw(v)) + (Field(0, L"nbformat_minor") != kNo ? L"." + std::wstring(Raw(Field(0, L"nbformat_minor"))) : L"")});
        p_.info.push_back(std::move(s));
        return true;
    }

private:
    static constexpr uint32_t kNo = UINT32_MAX;
    Page& p_;
    const Stop& stop_;
    bool whole_;
    docs::TextBuf b_;
    json::Tree t_;
    const docs::LangInfo* lang_ = nullptr;
    size_t results_ = 0, errors_ = 0, held_ = 0;

    // ---------------------------------------------------------------- the file
    std::wstring_view Raw(uint32_t n) const { return n == kNo ? std::wstring_view() : std::wstring_view(b_.text).substr(t_.nodes[n].at, t_.nodes[n].len); }
    uint32_t Field(uint32_t of, std::wstring_view name) const {
        if (of == kNo || t_.nodes[of].kind != json::Node::Object) return kNo;
        for (uint32_t c = of + 1; c < t_.nodes[of].after; c = t_.nodes[c].after)
            if (const json::Node& n = t_.nodes[c]; n.keyLen >= name.size() + 2 && json::Plain(std::wstring_view(b_.text).substr(n.key, n.keyLen)) == name) return c;
        return kNo;
    }
    std::wstring Words(uint32_t n, size_t most = SIZE_MAX) const {   // a string, or a list of lines
        if (n == kNo) return {};
        if (t_.nodes[n].kind == json::Node::String) return json::Plain(Raw(n));
        std::wstring all;
        if (t_.nodes[n].kind == json::Node::Array)
            for (uint32_t c = n + 1; c < t_.nodes[n].after && all.size() < most; c = t_.nodes[c].after) if (t_.nodes[c].kind == json::Node::String) all += json::Plain(Raw(c));
        return all;
    }

    // ---------------------------------------------------------------- what goes on the page
    Block Text(std::wstring&& s, const Look& l) {
        Block b;
        b.text = std::move(s);
        b.runs.push_back({0, uint32_t(b.text.size()), l});
        return b;
    }
    void Add(Block&& b) {
        b.leaf = int(p_.paragraphs++);
        p_.chars += b.text.size();
        p_.blocks.push_back(std::move(b));
    }
    void Label(const std::wstring& s, uint32_t color, float before = 14) {
        Look l;
        l.size = 8.5f;
        l.color = color;
        l.font = kMono;
        Block b = Text(std::wstring(s), l);
        b.kind = Block::Label;
        b.before = before;
        b.after = 3;
        Add(std::move(b));
    }
    int Link(const std::wstring& url) {
        for (size_t i = 0; i < p_.links.size(); ++i) if (p_.links[i] == url) return int(i);
        if (p_.links.size() > 20000) return -1;
        p_.links.push_back(url);
        return int(p_.links.size()) - 1;
    }
    // Fixed-width lines on a quiet ground. Long ones in pieces, so only what is on screen is laid out.
    void Lines(std::wstring_view s, uint32_t fill, const std::vector<docs::Token>* toks, uint32_t color, float left = 0) {
        while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r')) s.remove_suffix(1);
        size_t from = 0, tok = 0;
        while (from < s.size() || !from) {
            size_t end = from;
            for (int n = 0; n < 60 && end < s.size() && end - from < 20000; ++n) { const size_t e = s.find(L'\n', end); end = e == s.npos ? s.size() : e + 1; }
            if (end - from > 40000) end = from + 40000;
            std::wstring_view part = s.substr(from, end - from);
            const bool last = end >= s.size();
            if (!last && !part.empty() && part.back() == L'\n') part.remove_suffix(1);
            Look l;
            l.font = kMono;
            l.size = 9.5f;
            l.color = color;
            Block b = Text(std::wstring(part), l);
            if (toks) {
                b.runs.clear();
                uint32_t at = 0;
                auto put = [&](uint32_t to, uint32_t c) { if (to > at) { Look k = l; k.color = c; b.runs.push_back({at, to - at, k}); at = to; } };
                for (; tok < toks->size() && (*toks)[tok].start < from + part.size(); ++tok) {
                    const auto& k = (*toks)[tok];
                    if (k.start < from) continue;
                    put(uint32_t(k.start - from), color);
                    put(uint32_t(std::min<size_t>(k.start + k.len - from, part.size())), k.kind == docs::TK_Text ? color : kToken | uint32_t(k.kind));
                }
                put(uint32_t(part.size()), color);
                if (b.runs.empty()) b.runs.push_back({0, uint32_t(part.size()), l});
            }
            b.fill = fill;
            b.left = left + 10;
            b.right = 10;
            b.line = 1.15f;
            b.after = last ? 6 : 0;
            Add(std::move(b));
            from = end;
            if (from >= s.size()) break;
        }
    }
    void Plain(const std::wstring& s, uint32_t fill, uint32_t color) { Lines(s, fill, nullptr, color); }

    void Picture_(std::shared_ptr<std::string> data, float left = 0) {
        if (data->empty()) return;
        if ((held_ += data->size()) > kMostPictures) { p_.cut = L"some pictures of a very large notebook"; return; }
        float w = 0, h = 0;
        UINT pw = 0, ph = 0;
        const std::string head = data->substr(0, 8192);
        if (comic::PicSize(head, pw, ph) || comic::PicSize(*data, pw, ph)) { w = float(pw); h = float(ph); }
        else if (const size_t s = head.find("<svg"); s != std::string::npos) {
            const std::string_view tag = std::string_view(head).substr(s, head.find('>', s) - s);
            const std::string sw = doc::Attr(tag, "width"), sh = doc::Attr(tag, "height");
            const float unit = sw.find("pt") != std::string::npos ? 96.f / 72 : 1;
            float v[4]{};
            if (sw.find('%') == std::string::npos) { w = strtof(sw.c_str(), nullptr) * unit; h = strtof(sh.c_str(), nullptr) * unit; }
            if ((w <= 0 || h <= 0) && sscanf_s(doc::Attr(tag, "viewBox").c_str(), "%f%*[ ,]%f%*[ ,]%f%*[ ,]%f", &v[0], &v[1], &v[2], &v[3]) == 4) { w = v[2]; h = v[3]; }
        }
        if (w <= 0 || h <= 0 || !std::isfinite(w / h) || w / h > 60 || h / w > 60) { w = 480; h = 320; }
        const float k = std::min({1.f, (860 - left) / w, 900 / h});
        page::Picture q;
        q.data = std::move(data);
        const int n = int(p_.pictures.size());
        p_.pictures.push_back(std::move(q));
        Look l;
        l.size = 10;
        Block b = Text(L"\xFFFC", l);
        b.pictures.push_back({0, n, std::max(1.f, w * k), std::max(1.f, h * k)});
        b.left = left;
        b.after = 8;
        Add(std::move(b));
    }

    void Formatted(const std::wstring& src) {
        docs::TextBuf t;
        t.text = src;
        docs::BuildLineIndex(t);
        for (md::Block& m : md::Parse(t, stop_)) {
            if (m.kind == md::Block::Rule) { Block r; r.kind = Block::Rule; r.before = r.after = 8; Add(std::move(r)); continue; }
            if (m.kind == md::Block::Code) { Lines(m.text, kGround, &m.toks, kNone); continue; }
            const size_t place = p_.blocks.size();
            static const float sizes[] = {20, 16, 13, 11.5f, 11, 10.5f};
            Look base;
            base.size = m.kind == md::Block::Heading ? sizes[std::clamp(m.level, 1, 6) - 1] : 10.5f;
            base.bold = m.kind == md::Block::Heading;
            if (m.kind == md::Block::Quote) base.color = 0x606060;
            auto styled = [&](uint32_t from, uint32_t len) {
                Block b;
                b.text = m.text.substr(from, len);
                auto look = [&](uint32_t i) {
                    Look l = base;
                    const uint8_t s = from + i < m.styles.size() ? m.styles[from + i] : 0;
                    l.bold = l.bold || (s & md::S_Bold);
                    l.italic = (s & md::S_Italic) != 0;
                    l.strike = (s & md::S_Strike) != 0;
                    if (s & md::S_Code) { l.font = kMono; l.size *= 0.92f; l.color = kToken | docs::TK_Type; }
                    if (s & md::S_Dim) l.color = 0x808080;
                    for (auto& k : m.links) if (from + i >= k.start && from + i < k.start + k.len && !k.url.empty() && k.url[0] != 1) { l.link = Link(k.url); l.color = 0x0563C1; l.underline = true; break; }
                    return l;
                };
                for (uint32_t i = 0; i < b.text.size();) {
                    const Look l = look(i);
                    uint32_t e = i + 1;
                    while (e < b.text.size() && look(e) == l) ++e;
                    b.runs.push_back({i, e - i, l});
                    i = e;
                }
                if (b.runs.empty()) b.runs.push_back({0, 0, base});
                return b;
            };
            if (m.kind == md::Block::Table && m.table) {
                Table g;
                g.cols.assign(std::max<size_t>(1, m.table->cols), 0.f);
                for (size_t r = 0; r < m.table->rows.size(); ++r) {
                    page::Row row;
                    base.bold = r == 0;
                    for (size_t c = 0; c < m.table->rows[r].size() && c < g.cols.size(); ++c) {
                        page::Cell cell;
                        cell.col = int(c);
                        for (auto& e : cell.edge) e = 0xC0C0C0;
                        Block b = styled(m.table->rows[r][c].start, m.table->rows[r][c].len);
                        b.align = c < m.table->align.size() ? m.table->align[c] : 0;
                        b.leaf = int(p_.paragraphs++);
                        p_.chars += b.text.size();
                        cell.blocks.push_back(std::move(b));
                        row.cells.push_back(std::move(cell));
                    }
                    g.rows.push_back(std::move(row));
                }
                Block b;
                b.kind = Block::Grid;
                b.table = int(p_.tables.size());
                b.before = 4;
                b.after = 10;
                p_.tables.push_back(std::move(g));
                p_.blocks.push_back(std::move(b));
                continue;
            }
            Block b = styled(0, uint32_t(m.text.size()));
            b.line = 1.2f;
            b.after = 8;
            if (m.kind == md::Block::Heading) { b.kind = m.level <= 2 ? Block::Heading : Block::Sub; b.before = place ? 16.f : 0.f; b.line = 1.1f; }
            else if (m.kind == md::Block::Item) { b.left = 24.f * std::max(1, m.level); b.first = 0; b.label = m.marker; b.labelLook = base; b.after = 4; }
            else if (m.kind == md::Block::Quote) b.left = 20.f * std::max(1, m.level);
            Add(std::move(b));
        }
    }

    // ---------------------------------------------------------------- cells
    void Notes(uint32_t cell, const std::wstring& src) {
        // Pictures inside the notebook: ![..](attachment:name) and ![..](data:image/..;base64,..). Others stay a name.
        const uint32_t held = Field(cell, L"attachments");
        size_t from = 0;
        for (size_t at = 0; (at = src.find(L"](", at)) != src.npos; at += 2) {
            const size_t open = src.rfind(L"![", at), end = src.find(L')', at);
            if (open == src.npos || open < from || end == src.npos || src.find(L'\n', open) < at) continue;
            std::wstring url = src.substr(at + 2, end - at - 2);
            std::string data;
            if (url.starts_with(L"attachment:")) {
                url = url.substr(11, url.find_first_of(L" \t", 11) == url.npos ? url.npos : url.find_first_of(L" \t", 11) - 11);
                const uint32_t kinds = Field(held, url) != kNo ? Field(held, url) : Field(held, Unescaped(url));
                if (kinds == kNo || !t_.nodes[kinds].count) continue;
                data = PictureOf(kinds);
            } else if (url.starts_with(L"data:image/") && url.find(L";base64,") != url.npos) data = FromBase64(std::wstring_view(url).substr(url.find(L";base64,") + 8));
            if (data.empty()) continue;
            Formatted(src.substr(from, open - from));
            Picture_(std::make_shared<std::string>(std::move(data)));
            from = end + 1;
            at = end;
        }
        Formatted(src.substr(from));
    }
    static std::wstring Unescaped(const std::wstring& s) {
        std::string o;
        const std::string u = WideToUtf8(s);
        for (size_t i = 0; i < u.size(); ++i) {
            if (u[i] == '%' && i + 2 < u.size() && isxdigit(uint8_t(u[i + 1])) && isxdigit(uint8_t(u[i + 2]))) { o += char(strtol(u.substr(i + 1, 2).c_str(), nullptr, 16)); i += 2; }
            else o += u[i];
        }
        return Utf8ToWide(o.c_str(), o.size());
    }
    // The first picture of an output (or attachment) that can be drawn; plain names are from format 3.
    std::string PictureOf(uint32_t kinds) const {
        for (const wchar_t* k : {L"image/png", L"image/jpeg", L"image/gif", L"image/webp", L"image/bmp", L"png", L"jpeg"})
            if (const uint32_t n = Field(kinds, k); n != kNo) if (std::string d = FromBase64(Words(n)); !d.empty()) return d;
        for (const wchar_t* k : {L"image/svg+xml", L"svg"}) if (const uint32_t n = Field(kinds, k); n != kNo) return WideToUtf8(Words(n));
        return {};
    }

    void Code(uint32_t cell, const std::wstring& src) {
        uint32_t count = Field(cell, L"execution_count");
        if (count == kNo) count = Field(cell, L"prompt_number");
        const std::wstring n = count != kNo && t_.nodes[count].kind == json::Node::Number ? std::wstring(Raw(count)) : L" ";
        Label(L"In [" + n + L"]:", 0x303F9F);
        std::vector<docs::Token> toks;
        if (lang_) {
            uint32_t state = 0;
            std::vector<docs::Token> line;
            for (size_t at = 0; at < src.size();) {
                size_t e = src.find(L'\n', at);
                if (e == src.npos) e = src.size();
                line.clear();
                docs::Tokenize(lang_, src.data() + at, e - at, state, &line);
                for (auto& t : line) { t.start += uint32_t(at); toks.push_back(t); }
                at = e + 1;
            }
        }
        Lines(src, kGround, &toks, kNone);
        const uint32_t outs = Field(cell, L"outputs");
        if (outs == kNo) return;
        // Pieces of the same stream belong together.
        std::wstring stream, streamName;
        auto flush = [&] { if (!stream.empty()) Result(std::exchange(stream, {}), streamName == L"stderr" ? kAlarm : kNone); };
        size_t shown = 0;
        for (uint32_t o = outs + 1; o < t_.nodes[outs].after; o = t_.nodes[o].after) {
            if (stop_()) return;
            ++results_;
            const std::wstring kind = Words(Field(o, L"output_type"));
            if (kind == L"stream") {
                std::wstring name = Words(Field(o, L"name"));
                if (name.empty()) name = Words(Field(o, L"stream"));
                if (name != streamName) flush();
                streamName = name;
                if (stream.size() < kMostText) stream += Words(Field(o, L"text"), kMostText);
                continue;
            }
            flush();
            if (++shown > 200 && !whole_) { More(L"More results are folded away here"); break; }
            if (kind == L"error" || kind == L"pyerr") {
                ++errors_;
                std::wstring all;
                if (const uint32_t t = Field(o, L"traceback"); t != kNo) for (uint32_t c = t + 1; c < t_.nodes[t].after && all.size() < kMostText; c = t_.nodes[c].after) all += Words(c) + L"\n";
                if (all.empty()) all = Words(Field(o, L"ename")) + L": " + Words(Field(o, L"evalue"));
                Result(std::move(all), kAlarm);
                continue;
            }
            uint32_t data = Field(o, L"data");
            if (data == kNo) data = o;   // format 3
            if (kind == L"execute_result" || kind == L"pyout") {
                uint32_t c = Field(o, L"execution_count");
                if (c == kNo) c = Field(o, L"prompt_number");
                if (c != kNo && t_.nodes[c].kind == json::Node::Number) Label(L"Out [" + std::wstring(Raw(c)) + L"]:", 0xBF5B3D, 4);
            }
            if (std::string pic = PictureOf(data); !pic.empty()) { Picture_(std::make_shared<std::string>(std::move(pic))); continue; }
            const uint32_t text = Field(data, L"text/markdown") != kNo ? Field(data, L"text/markdown") : kNo;
            if (text != kNo && t_.nodes[text].len < (1u << 20)) { Formatted(Words(text)); continue; }
            std::wstring words;
            for (const wchar_t* k : {L"text/plain", L"text", L"text/latex", L"latex"}) if (words.empty()) words = Words(Field(data, k), kMostText);
            const bool widget = Field(data, L"application/vnd.jupyter.widget-view+json") != kNo;
            const bool page = Field(data, L"text/html") != kNo || Field(data, L"html") != kNo || Field(data, L"application/javascript") != kNo || Field(data, L"javascript") != kNo;
            if (!words.empty()) Result(std::move(words), kNone);
            if (widget || (page && words.empty())) Label(widget ? L"An interactive result: it needs Jupyter" : L"A result made as a web page isn't shown", 0x808080, 2);
        }
        flush();
    }
    // Printed words: without terminal colours, and a progress bar only as it was in the end.
    void Result(std::wstring s, uint32_t fill) {
        std::wstring o;
        o.reserve(s.size());
        size_t line = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            const wchar_t c = s[i];
            if (c == 0x1B) {
                if (i + 1 < s.size() && s[i + 1] == L'[') { i += 2; while (i < s.size() && (s[i] < 0x40 || s[i] > 0x7E)) ++i; }
                else if (i + 1 < s.size() && s[i + 1] == L']') { while (i < s.size() && s[i] != 7 && s[i] != L'\\') ++i; }
                continue;
            }
            if (c == L'\r') { if (i + 1 < s.size() && s[i + 1] != L'\n' && s[i + 1] != L'\r') o.resize(line); continue; }
            if (c == L'\b') { if (o.size() > line) o.pop_back(); continue; }
            if (c < L' ' && c != L'\n' && c != L'\t') continue;
            o += c;
            if (c == L'\n') line = o.size();
        }
        while (!o.empty() && iswspace(o.back())) o.pop_back();
        if (o.empty()) return;
        size_t lines = 1 + size_t(std::count(o.begin(), o.end(), L'\n')), cut = 0;
        if (whole_ ? o.size() > kMostText : lines > kLines || o.size() > kChars) {
            for (size_t n = 0; n < (whole_ ? SIZE_MAX : kFolded); ++n) {
                const size_t e = o.find(L'\n', cut);
                if (e == o.npos || e > (whole_ ? kMostText : kChars)) break;
                cut = e + 1;
            }
            if (!cut) cut = whole_ ? kMostText : kChars;
        }
        if (!cut) { Plain(o, fill, kNone); return; }
        const size_t rest = lines - size_t(std::count(o.begin(), o.begin() + cut, L'\n'));
        Plain(o.substr(0, cut), fill, kNone);
        if (whole_) Label(L"… this result is too long to show whole", 0x808080, 2);
        else More(rest > 1 ? L"Show " + Group(rest) + L" more lines" : L"Show the rest");
    }
    void More(const std::wstring& words) {
        Look l;
        l.size = 9.5f;
        l.link = Link(kShowWhole);
        l.color = 0x0563C1;
        l.underline = true;
        Block b = Text(std::wstring(words), l);
        b.left = 10;
        b.after = 8;
        Add(std::move(b));
    }
};

} // namespace

bool Read(const std::wstring& path, const std::wstring&, Page& p, std::wstring& err, const Stop& stop) {
    bool whole;
    { std::lock_guard lock(g_mx); whole = path == g_whole; }
    return Reader(p, stop, whole).Run(path, err);
}
void ShowWhole(const std::wstring& path, bool on) { std::lock_guard lock(g_mx); g_whole = on ? path : L""; }

} // namespace glimpse::fil::notebook

namespace glimpse {

void RegisterNotebookPreviewer() {
    PreviewerDesc d{L"files.notebook", kPrioDocument + 1, [](const FileInfo& f) { return !f.isDir && f.ext == L"ipynb" && docs::json::NotebookAs(f.path) == docs::json::As::Cells; },
                    [](IHost& h) { return fil::page::CreateView(h, fil::notebook::Read, 940, 900); }};
    d.category = L"Text & code";
    d.exts = L"ipynb";
    d.about = L"Jupyter notebooks as they look when read: notes, code with its colours, and the results and pictures saved in the file. Long results are "
              L"folded; click the line below one to see all of it. Nothing runs and nothing is fetched. Right-click for the notebook as text or as a tree.";
    AddPreviewer(d);
}

} // namespace glimpse
