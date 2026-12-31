// Markdown previewer: a lightweight renderer (not full CommonMark) in a centered reading column.
// Blocks (headings, paragraphs, lists, quotes, code, tables, rules) are parsed on a worker; each
// block becomes one DirectWrite layout, created only when it scrolls into view.
#include "doc_markdown.h"
#include "ui/dialog.h"
#include "ui/ui_tree.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <shlwapi.h>

namespace glimpse {
namespace docs {
namespace {

using namespace markdown;

// ---------------------------------------------------------------- inline parsing
struct InlineOut {
    std::wstring text;
    std::vector<uint8_t> st;
    std::vector<Link> links;
    void Put(wchar_t c, uint8_t s) { text += c; st.push_back(s); }
    void Put(std::wstring_view v, uint8_t s) { text.append(v); st.insert(st.end(), v.size(), s); }
};

bool IsPunct(wchar_t c) { return c < 128 && iswpunct(c); }
bool IsAlnum(wchar_t c) { return iswalnum(c) != 0; }

void ParseInline(const std::wstring& s, size_t a, size_t b, uint8_t style, InlineOut& o, unsigned depth = 0);

// Which bracket closes which, for all of [a, b) in one go when the first one is asked for.
class Brackets {
public:
    Brackets(const std::wstring& s, size_t a, size_t b, wchar_t open, wchar_t close) : s_(s), a_(a), b_(b), open_(open), close_(close) {}
    size_t Close(size_t open) {   // npos: never closed
        if (to_.empty()) {
            to_.assign(b_ - a_, 0);
            std::vector<uint32_t> up;
            for (size_t k = a_; k < b_; ++k) {
                if (s_[k] == L'\\') { ++k; continue; }
                if (s_[k] == open_) up.push_back(uint32_t(k - a_));
                else if (s_[k] == close_ && !up.empty()) { to_[up.back()] = uint32_t(k - a_); up.pop_back(); }
            }
        }
        const uint32_t to = to_[open - a_];
        return to ? a_ + to : std::wstring::npos;
    }

private:
    const std::wstring& s_;
    size_t a_, b_;
    wchar_t open_, close_;
    std::vector<uint32_t> to_;
};

void ParseInline(const std::wstring& s, size_t a, size_t b, uint8_t style, InlineOut& o, unsigned depth) {
    if (depth >= 32) { o.Put(std::wstring_view(s).substr(a, b - a), style); return; }
    size_t i = a;
    Brackets square(s, a, b, L'[', L']'), round(s, a, b, L'(', L')');
    size_t tagEnd = a;                       // the next '>' at or after i
    std::vector<std::pair<wchar_t, size_t>> alone;   // *, _ and ~ runs that nothing closes from here on
    while (i < b) {
        wchar_t c = s[i];
        if (c == L'\\' && i + 1 < b && IsPunct(s[i + 1])) { o.Put(s[i + 1], style); i += 2; continue; }
        if (c == L'`') {
            size_t n = 0;
            while (i + n < b && s[i + n] == L'`') ++n;
            size_t j = i + n;
            while (j < b) {
                size_t k = s.find(std::wstring(n, L'`'), j);
                if (k == std::wstring::npos || k >= b) { j = b; break; }
                size_t m = 0;
                while (k + m < b && s[k + m] == L'`') ++m;
                if (m == n) { j = k; break; }
                j = k + m;
            }
            if (j < b) {
                size_t ca = i + n, cb = j;
                if (cb - ca >= 2 && s[ca] == L' ' && s[cb - 1] == L' ') { ++ca; --cb; }
                o.Put(L' ', style);   // thin spaces keep the code chip off the neighbors
                o.Put(std::wstring_view(s.data() + ca, cb - ca), uint8_t(style | S_Code));
                o.Put(L' ', style);
                i = j + n;
            } else {
                o.Put(std::wstring_view(s.data() + i, n), style);
                i += n;
            }
            continue;
        }
        if ((c == L'!' && i + 1 < b && s[i + 1] == L'[') || c == L'[') {
            size_t lb = c == L'!' ? i + 1 : i;
            size_t k = square.Close(lb);
            if (k != std::wstring::npos) {
                size_t end = std::wstring::npos;
                if (k + 1 < b && s[k + 1] == L'(') {
                    size_t m = round.Close(k + 1);
                    if (m != std::wstring::npos) end = m + 1;
                } else if (k + 1 < b && s[k + 1] == L'[') {
                    size_t m = s.find(L']', k + 2);
                    if (m != std::wstring::npos && m < b) end = m + 1;
                }
                if (end != std::wstring::npos) {
                    if (c == L'!') {
                        o.Put(L"[image: ", uint8_t(style | S_Dim | S_Italic));
                        if (k > lb + 1) o.Put(std::wstring_view(s.data() + lb + 1, k - lb - 1), uint8_t(style | S_Dim | S_Italic));
                        else o.Put(L"image", uint8_t(style | S_Dim | S_Italic));
                        o.Put(L']', uint8_t(style | S_Dim | S_Italic));
                    } else {
                        uint32_t start = (uint32_t)o.text.size();
                        ParseInline(s, lb + 1, k, uint8_t(style | S_Link), o, depth + 1);
                        std::wstring url;
                        if (s[k + 1] == L'(') {
                            // (url "title") / (<url with spaces>)
                            std::wstring in = s.substr(k + 2, end - 1 - (k + 2));
                            size_t a2 = in.find_first_not_of(L" \t");
                            if (a2 != std::wstring::npos) {
                                if (in[a2] == L'<') { size_t e2 = in.find(L'>', a2); url = in.substr(a2 + 1, e2 == std::wstring::npos ? std::wstring::npos : e2 - a2 - 1); }
                                else { size_t e2 = in.find_first_of(L" \t", a2); url = in.substr(a2, e2 == std::wstring::npos ? std::wstring::npos : e2 - a2); }
                            }
                        } else {
                            std::wstring label = s.substr(k + 2, end - 1 - (k + 2));
                            if (label.empty()) label = s.substr(lb + 1, k - lb - 1);
                            url = L"\x01" + ToLower(label);
                        }
                        if (!url.empty() && o.text.size() > start) o.links.push_back({start, uint32_t(o.text.size() - start), url});
                    }
                    i = end;
                    continue;
                }
            }
            o.Put(c, style);
            ++i;
            continue;
        }
        if (c == L'<') {
            if (tagEnd < i || tagEnd == a) tagEnd = s.find(L'>', i);
            const size_t k = tagEnd;
            if (k != std::wstring::npos && k < b) {
                std::wstring_view inner(s.data() + i + 1, k - i - 1);
                if (inner.rfind(L"http", 0) == 0 || inner.rfind(L"mailto:", 0) == 0) {
                    o.links.push_back({(uint32_t)o.text.size(), (uint32_t)inner.size(), std::wstring(inner)});
                    o.Put(inner, uint8_t(style | S_Link));
                    i = k + 1;
                    continue;
                }
                // Strip inline HTML tags; <br> becomes a line break.
                if (!inner.empty() && (iswalpha(inner[0]) || inner[0] == L'/' || inner[0] == L'!') && inner.find(L' ') != 0) {
                    std::wstring tag;
                    for (wchar_t ch : inner) { if (!iswalpha(ch) && ch != L'/') break; tag += (wchar_t)towlower(ch); }
                    if (tag == L"br" || tag == L"br/") o.Put(L'\n', style);
                    i = k + 1;
                    continue;
                }
            }
        }
        if (c == L'&') {
            static const struct { const wchar_t* e; wchar_t c; } ents[] = {
                {L"&amp;", L'&'}, {L"&lt;", L'<'}, {L"&gt;", L'>'}, {L"&quot;", L'"'}, {L"&nbsp;", 0xA0}, {L"&#39;", L'\''},
                {L"&copy;", 0xA9}, {L"&mdash;", 0x2014}, {L"&ndash;", 0x2013}, {L"&hellip;", 0x2026}};
            bool done = false;
            for (auto& e : ents) {
                size_t len = wcslen(e.e);
                if (i + len <= b && s.compare(i, len, e.e) == 0) { o.Put(e.c, style); i += len; done = true; break; }
            }
            if (done) continue;
        }
        if (c == L'*' || c == L'_' || (c == L'~' && i + 1 < b && s[i + 1] == L'~')) {
            size_t n = 0;
            while (i + n < b && s[i + n] == c && n < 3) ++n;
            bool canOpen = i + n < b && !iswspace(s[i + n]) && !(c == L'_' && i > a && IsAlnum(s[i - 1]));
            if (canOpen && std::find(alone.begin(), alone.end(), std::pair{c, n}) == alone.end()) {
                // find a matching closer of the same length
                size_t j = i + n;
                size_t found = std::wstring::npos;
                while (j < b) {
                    size_t k = s.find(std::wstring(n, c), j);
                    if (k == std::wstring::npos || k + n > b) break;
                    bool okPrev = !iswspace(s[k - 1]);
                    bool okNext = !(c == L'_' && k + n < b && IsAlnum(s[k + n]));
                    size_t run = 0;
                    while (k + run < b && s[k + run] == c) ++run;
                    if (okPrev && okNext && k > i + n && (run == n || c == L'~')) { found = k; break; }
                    j = k + run;
                }
                if (found != std::wstring::npos) {
                    uint8_t add = c == L'~' ? S_Strike : n == 1 ? S_Italic : n == 2 ? S_Bold : uint8_t(S_Bold | S_Italic);
                    ParseInline(s, i + n, found, uint8_t(style | add), o, depth + 1);
                    i = found + n;
                    continue;
                }
                alone.push_back({c, n});
            }
            o.Put(std::wstring_view(s.data() + i, n), style);
            i += n;
            continue;
        }
        if ((c == L'h' || c == L'w') && (i == a || !IsAlnum(s[i - 1])) &&
            (s.compare(i, 7, L"http://") == 0 || s.compare(i, 8, L"https://") == 0 || s.compare(i, 4, L"www.") == 0)) {
            size_t k = i;
            while (k < b && !iswspace(s[k]) && s[k] != L'<' && s[k] != L')') ++k;
            while (k > i && wcschr(L".,;:!?'\"", s[k - 1])) --k;
            std::wstring url = s.substr(i, k - i);
            if (url.rfind(L"www.", 0) == 0) url = L"https://" + url;
            o.links.push_back({(uint32_t)o.text.size(), uint32_t(k - i), url});
            o.Put(std::wstring_view(s.data() + i, k - i), uint8_t(style | S_Link));
            i = k;
            continue;
        }
        o.Put(c, style);
        ++i;
    }
}

void SetInline(Block& b, const std::wstring& src) {
    InlineOut o;
    ParseInline(src, 0, src.size(), 0, o);
    b.text = std::move(o.text);
    b.links = std::move(o.links);
    bool any = false;
    for (uint8_t s : o.st) if (s) { any = true; break; }
    if (any) b.styles = std::move(o.st);
}

// "#Some Heading!" -> "some-heading" (GitHub-style anchors)
std::wstring Slug(const std::wstring& s) {
    std::wstring out;
    for (wchar_t c : s) {
        if (c == L' ' || c == L'-') out += L'-';
        else if (c == L'_' || iswalnum(c)) out += (wchar_t)towlower(c);
    }
    return out;
}

// ---------------------------------------------------------------- block parsing
size_t Indent(const std::wstring& l, size_t* firstNonSpace) {
    size_t col = 0, i = 0;
    for (; i < l.size(); ++i) {
        if (l[i] == L' ') ++col;
        else if (l[i] == L'\t') col = (col / 4 + 1) * 4;
        else break;
    }
    *firstNonSpace = i;
    return col;
}

bool IsRule(const std::wstring& t) {
    wchar_t ch = 0;
    int cnt = 0;
    for (wchar_t c : t) {
        if (c == L' ' || c == L'\t') continue;
        if (c != L'-' && c != L'*' && c != L'_') return false;
        if (ch && c != ch) return false;
        ch = c;
        ++cnt;
    }
    return cnt >= 3;
}

// List marker: returns content start (in t) or npos. ordered -> number text in *num.
size_t ListMarker(const std::wstring& t, std::wstring* num) {
    if (t.size() >= 2 && (t[0] == L'-' || t[0] == L'*' || t[0] == L'+') && (t[1] == L' ' || t[1] == L'\t')) { num->clear(); return 2; }
    size_t k = 0;
    while (k < t.size() && k < 9 && iswdigit(t[k])) ++k;
    if (k > 0 && k + 1 < t.size() && (t[k] == L'.' || t[k] == L')') && (t[k + 1] == L' ' || t[k + 1] == L'\t')) {
        *num = t.substr(0, k + 1);
        return k + 2;
    }
    if (k > 0 && k + 1 == t.size() && (t[k] == L'.' || t[k] == L')')) { *num = t.substr(0, k + 1); return k + 1; }
    return std::wstring::npos;
}

bool IsTableSep(const std::wstring& t) {
    bool dash = false, pipe = false;
    for (wchar_t c : t) {
        if (c == L'-') dash = true;
        else if (c == L'|') pipe = true;
        else if (c != L':' && c != L' ' && c != L'\t') return false;
    }
    return dash && pipe;
}

std::vector<std::wstring> SplitRow(std::wstring t) {
    while (!t.empty() && iswspace(t.back())) t.pop_back();
    size_t a = 0;
    while (a < t.size() && iswspace(t[a])) ++a;
    if (a < t.size() && t[a] == L'|') ++a;
    if (!t.empty() && t.back() == L'|' && t.size() > a) t.pop_back();
    std::vector<std::wstring> cells;
    std::wstring cur;
    for (size_t i = a; i < t.size(); ++i) {
        if (t[i] == L'\\' && i + 1 < t.size() && t[i + 1] == L'|') { cur += L"\\|"; ++i; continue; }   // ParseInline unescapes
        if (t[i] == L'`') {
            // A code span keeps its pipes (`a | b` stays one cell) - friendlier than strict GFM.
            size_t n = 0;
            while (i + n < t.size() && t[i + n] == L'`') ++n;
            size_t close = t.find(std::wstring(n, L'`'), i + n);
            if (close != std::wstring::npos) {
                std::wstring span = t.substr(i, close + n - i);
                for (size_t k = span.find(L"\\|"); k != std::wstring::npos; k = span.find(L"\\|", k)) span.erase(k, 1);   // GFM: \| is | even in code
                cur += span;
                i = close + n - 1;
                continue;
            }
            cur.append(n, L'`');
            i += n - 1;
            continue;
        }
        if (t[i] == L'|') { cells.push_back(cur); cur.clear(); continue; }
        cur += t[i];
    }
    cells.push_back(cur);
    for (auto& c : cells) {
        size_t x = c.find_first_not_of(L" \t"), y = c.find_last_not_of(L" \t");
        c = x == std::wstring::npos ? std::wstring() : c.substr(x, y - x + 1);
    }
    return cells;
}

void TokenizeCode(Block& b) {
    if (!b.lang || !LangHighlights(b.lang)) return;
    uint32_t st = 0;
    size_t pos = 0;
    std::vector<Token> t;
    while (pos <= b.text.size()) {
        size_t e = b.text.find(L'\n', pos);
        if (e == std::wstring::npos) e = b.text.size();
        t.clear();
        Tokenize(b.lang, b.text.data() + pos, e - pos, st, &t);
        for (auto& k : t) b.toks.push_back({uint32_t(k.start + pos), k.len, k.kind});
        pos = e + 1;
    }
}

// rows[0] = header line, sep = the |---|:--:| line, rows[1..] = body. The header decides the column count (GFM):
// extra cells are dropped, missing ones are empty.
Block MakeTable(const std::vector<std::wstring>& rows, const std::wstring& sep) {
    Block b;
    b.kind = Block::Table;
    auto t = std::make_shared<TableData>();
    auto head = SplitRow(rows[0]);
    t->cols = std::max<size_t>(1, head.size());
    // Avoid multiplying a very wide first row by many empty body cells.
    if (t->cols > 128 || rows.size() > 65536 / t->cols) {
        b.kind = Block::Code;
        b.text = rows[0] + L"\n" + sep;
        for (size_t i = 1; i < rows.size(); ++i) b.text += L"\n" + rows[i];
        return b;
    }
    for (auto& s : SplitRow(sep)) {
        bool l = !s.empty() && s.front() == L':', r = !s.empty() && s.back() == L':';
        t->align.push_back(l && r ? 1 : r ? 2 : 0);
    }
    t->align.resize(t->cols, 0);
    InlineOut o;
    for (size_t ri = 0; ri < rows.size(); ++ri) {
        auto cs = ri == 0 ? head : SplitRow(rows[ri]);
        cs.resize(t->cols);
        std::vector<TableCell> line;
        for (size_t c = 0; c < t->cols; ++c) {
            InlineOut co;
            ParseInline(cs[c], 0, cs[c].size(), ri == 0 ? S_Bold : 0, co);
            // The thin spaces that keep a code chip off its neighbours are noise at a cell's edges (and the
            // leading one can wrap onto a line of its own in a narrow column).
            if (!co.text.empty() && co.text.back() == 0x2009) { co.text.pop_back(); co.st.pop_back(); }
            if (!co.text.empty() && co.text[0] == 0x2009) {
                co.text.erase(0, 1);
                co.st.erase(co.st.begin());
                for (auto& lk : co.links) if (lk.start > 0) --lk.start;
            }
            uint32_t start = (uint32_t)o.text.size();
            for (auto& lk : co.links) o.links.push_back({lk.start + start, lk.len, lk.url});
            o.text += co.text;
            o.st.insert(o.st.end(), co.st.begin(), co.st.end());
            line.push_back({start, (uint32_t)co.text.size()});
            if (c + 1 < t->cols) o.Put(L'\t', 0);
        }
        t->rows.push_back(std::move(line));
        if (ri + 1 < rows.size()) o.Put(L'\n', 0);
    }
    b.text = std::move(o.text);
    b.styles = std::move(o.st);
    b.links = std::move(o.links);
    b.table = std::move(t);
    return b;
}

// Some rows of a table as a table of its own.
Block RowsOf(const Block& b, const std::vector<size_t>& rows) {
    const TableData& T = *b.table;
    Block o;
    o.sourceLine = b.sourceLine;
    o.kind = Block::Table;
    o.table = std::make_shared<TableData>();
    o.table->cols = T.cols;
    o.table->align = T.align;
    for (size_t r : rows) {
        if (!o.text.empty() || !o.table->rows.empty()) { o.text += L'\n'; o.styles.push_back(0); }
        auto line = T.rows[r];
        const uint32_t from = line.front().start, to = line.back().start + line.back().len, at = uint32_t(o.text.size());
        o.text.append(b.text, from, to - from);
        o.styles.insert(o.styles.end(), b.styles.begin() + from, b.styles.begin() + to);
        for (auto& c : line) c.start = c.start - from + at;
        for (auto l = std::lower_bound(b.links.begin(), b.links.end(), from, [](const Link& k, uint32_t p) { return k.start < p; }); l != b.links.end() && l->start < to; ++l)
            o.links.push_back({l->start - from + at, l->len, l->url});
        o.table->rows.push_back(std::move(line));
    }
    return o;
}

void SplitTables(std::vector<Block>& blocks) {
    constexpr size_t kCells = 600;   // in one block, or eight rows
    if (std::none_of(blocks.begin(), blocks.end(), [](const Block& b) { return b.table && b.table->rows.size() * b.table->cols > 2 * kCells; })) return;
    std::vector<Block> out;
    for (auto& b : blocks) {
        if (!b.table || b.table->rows.size() * b.table->cols <= 2 * kCells) { out.push_back(std::move(b)); continue; }
        const TableData& T = *b.table;
        const size_t step = std::max<size_t>(8, kCells / T.cols), n = T.rows.size();
        std::vector<size_t> some(std::min(step, n));
        std::iota(some.begin(), some.end(), size_t(0));
        for (size_t c = 0; c < T.cols; ++c) {
            size_t best = 0;
            for (size_t r = 1; r < n; ++r) if (T.rows[r][c].len > T.rows[best][c].len) best = r;
            some.push_back(best);
        }
        auto whole = std::make_shared<LongTable>();
        whole->sample = RowsOf(b, some);
        for (size_t r = 0; r < n; r += step) {
            some.resize(std::min(step, n - r));
            std::iota(some.begin(), some.end(), r);
            Block part = RowsOf(b, some);
            part.table->whole = whole;
            part.table->continues = r > 0;
            part.table->goesOn = r + step < n;
            out.push_back(std::move(part));
        }
    }
    blocks = std::move(out);
}

std::vector<Block> ParseMarkdown(const TextBuf& buf, const std::function<bool()>& cancelled) {
    std::vector<Block> out;
    size_t n = buf.Count(), paragraphLine = 0;
    std::vector<std::wstring> para;
    std::vector<size_t> listStack;
    bool prevBlank = false;
    std::map<std::wstring, std::wstring> refs;   // [label]: url definitions

    auto flushPara = [&] {
        if (para.empty()) return;
        std::wstring joined;
        for (size_t k = 0; k < para.size(); ++k) {
            std::wstring l = para[k];
            bool hard = false;
            if (l.size() >= 2 && l[l.size() - 1] == L' ' && l[l.size() - 2] == L' ') hard = true;
            if (!l.empty() && l.back() == L'\\') { hard = true; l.pop_back(); }
            while (!l.empty() && iswspace(l.back())) l.pop_back();
            joined += l;
            if (k + 1 < para.size()) joined += hard ? L'\n' : L' ';
        }
        Block b;
        b.sourceLine = paragraphLine;
        b.kind = Block::Para;
        SetInline(b, joined);
        out.push_back(std::move(b));
        para.clear();
    };

    size_t i = 0;
    // YAML front matter
    if (n > 1 && buf.Line(0) == L"---") {
        for (size_t k = 1; k < std::min<size_t>(n, 80); ++k) {
            if (buf.Line(k) == L"---" || buf.Line(k) == L"...") {
                Block b;
                b.sourceLine = i;
                b.kind = Block::Code;
                b.lang = LangForFence(L"yaml");
                for (size_t m = 1; m < k; ++m) { b.text += buf.Line(m); if (m + 1 < k) b.text += L'\n'; }
                TokenizeCode(b);
                out.push_back(std::move(b));
                i = k + 1;
                break;
            }
        }
    }

    for (; i < n; ++i) {
        if (cancelled && cancelled()) return {};
        std::wstring line(buf.Line(i));
        size_t fns;
        size_t ind = Indent(line, &fns);
        std::wstring t = line.substr(fns);
        bool inList = !out.empty() && out.back().kind == Block::Item && para.empty();

        if (t.empty()) { flushPara(); prevBlank = true; continue; }

        // fenced code
        if (ind < 4 && (t.rfind(L"```", 0) == 0 || t.rfind(L"~~~", 0) == 0)) {
            flushPara();
            wchar_t fc = t[0];
            size_t fl = 0;
            while (fl < t.size() && t[fl] == fc) ++fl;
            Block b;
            b.sourceLine = i;
            b.kind = Block::Code;
            b.lang = LangForFence(t.substr(fl));
            b.level = inList ? out.back().level + 1 : 0;
            size_t k = i + 1;
            for (; k < n; ++k) {
                if (cancelled && cancelled()) return {};
                std::wstring cl(buf.Line(k));
                size_t f2;
                Indent(cl, &f2);
                size_t m = 0;
                while (f2 + m < cl.size() && cl[f2 + m] == fc) ++m;
                if (m >= fl && cl.find_first_not_of(L" \t", f2 + m) == std::wstring::npos) break;
                // strip the fence's indentation
                size_t strip = 0;
                while (strip < fns && strip < cl.size() && cl[strip] == L' ') ++strip;
                if (!b.text.empty() || k > i + 1) b.text += L'\n';
                b.text.append(cl, strip, std::wstring::npos);
            }
            TokenizeCode(b);
            out.push_back(std::move(b));
            i = k;
            prevBlank = false;
            continue;
        }
        // HTML comment
        if (t.rfind(L"<!--", 0) == 0) {
            flushPara();
            size_t k = i;
            while (k < n && buf.Line(k).find(L"-->") == std::wstring_view::npos) ++k;
            i = k;
            if (k == n) continue;
            const std::wstring_view end = buf.Line(k);
            const size_t rest = end.find_first_not_of(L" \t", end.find(L"-->") + 3);
            if (rest == end.npos) continue;
            paragraphLine = k;
            para.emplace_back(end.substr(rest));
            prevBlank = false;
            continue;
        }
        // ATX heading
        if (ind < 4 && t[0] == L'#') {
            size_t h = 0;
            while (h < t.size() && t[h] == L'#') ++h;
            if (h <= 6 && (h == t.size() || t[h] == L' ' || t[h] == L'\t')) {
                flushPara();
                std::wstring ht = h < t.size() ? t.substr(h + 1) : L"";
                while (!ht.empty() && (ht.back() == L'#' || ht.back() == L' ')) ht.pop_back();
                Block b;
                b.sourceLine = i;
                b.kind = Block::Heading;
                b.level = (int)h;
                SetInline(b, ht);
                out.push_back(std::move(b));
                listStack.clear();
                prevBlank = false;
                continue;
            }
        }
        // setext heading
        if (!para.empty() && ind < 4 && (t.find_first_not_of(L'=') == std::wstring::npos ||
                                         (t.find_first_not_of(L'-') == std::wstring::npos && t.size() >= 2))) {
            int level = t[0] == L'=' ? 1 : 2;
            std::wstring joined;
            for (auto& p : para) { if (!joined.empty()) joined += L' '; joined += p; }
            para.clear();
            Block b;
            b.sourceLine = paragraphLine;
            b.kind = Block::Heading;
            b.level = level;
            SetInline(b, joined);
            out.push_back(std::move(b));
            prevBlank = false;
            continue;
        }
        if (ind < 4 && IsRule(t)) {
            flushPara();
            Block b;
            b.sourceLine = i;
            b.kind = Block::Rule;
            out.push_back(std::move(b));
            listStack.clear();
            prevBlank = false;
            continue;
        }
        // link reference definition: [label]: url "title"
        if (ind < 4 && para.empty() && t[0] == L'[') {
            size_t k = t.find(L"]:");
            if (k != std::wstring::npos && k > 1 && t.find(L']') == k) {
                std::wstring rest = t.substr(k + 2);
                size_t a2 = rest.find_first_not_of(L" \t");
                if (a2 != std::wstring::npos) {
                    size_t e2 = rest.find_first_of(L" \t", a2);
                    std::wstring url = rest.substr(a2, e2 == std::wstring::npos ? std::wstring::npos : e2 - a2);
                    if (url.size() > 1 && url.front() == L'<' && url.back() == L'>') url = url.substr(1, url.size() - 2);
                    refs.emplace(ToLower(t.substr(1, k - 1)), url);
                    prevBlank = false;
                    continue;
                }
            }
        }
        // blockquote: consecutive '>' lines become one block
        if (ind < 4 && t[0] == L'>') {
            flushPara();
            std::wstring joined;
            int depth = 1;
            size_t k = i;
            for (; k < n; ++k) {
                if (cancelled && cancelled()) return {};
                std::wstring ql(buf.Line(k));
                size_t f2;
                Indent(ql, &f2);
                if (f2 >= ql.size() || ql[f2] != L'>') break;
                size_t p = f2, d = 0;
                while (p < ql.size() && (ql[p] == L'>' || ql[p] == L' ')) { if (ql[p] == L'>') ++d; ++p; }
                depth = std::max<int>(depth, (int)d);
                std::wstring content = ql.substr(p);
                if (content.empty()) { if (!joined.empty() && joined.back() != L'\n') joined += L'\n'; continue; }
                if (!joined.empty() && joined.back() != L'\n') joined += L' ';
                joined += content;
            }
            while (!joined.empty() && joined.back() == L'\n') joined.pop_back();
            Block b;
            b.sourceLine = i;
            b.kind = Block::Quote;
            b.level = std::min(depth, 4);
            SetInline(b, joined);
            out.push_back(std::move(b));
            i = k - 1;
            prevBlank = false;
            continue;
        }
        // list item
        std::wstring num;
        size_t cs = ListMarker(t, &num);
        if (cs != std::wstring::npos && (para.empty() || !num.empty() || true)) {
            flushPara();
            while (!listStack.empty() && listStack.back() > ind) listStack.pop_back();
            if (listStack.empty() || listStack.back() < ind) listStack.push_back(ind);
            Block b;
            b.sourceLine = i;
            b.kind = Block::Item;
            b.level = std::min<int>((int)listStack.size() - 1, 6);
            std::wstring content = cs < t.size() ? t.substr(cs) : L"";
            if (content.rfind(L"[ ] ", 0) == 0) { b.marker = L"☐"; content.erase(0, 4); }
            else if (content.rfind(L"[x] ", 0) == 0 || content.rfind(L"[X] ", 0) == 0) { b.marker = L"☑"; content.erase(0, 4); }
            else if (!num.empty()) b.marker = num;
            else b.marker = b.level == 0 ? L"•" : b.level == 1 ? L"◦" : L"▪";
            SetInline(b, content);
            out.push_back(std::move(b));
            prevBlank = false;
            continue;
        }
        // table
        if (t.find(L'|') != std::wstring::npos && i + 1 < n && IsTableSep(std::wstring(buf.Line(i + 1)))) {
            flushPara();
            std::vector<std::wstring> rows{t};
            size_t k = i + 2;
            for (; k < n; ++k) {
                if (cancelled && cancelled()) return {};
                std::wstring r(buf.Line(k));
                if (r.find(L'|') == std::wstring::npos || r.find_first_not_of(L" \t") == std::wstring::npos) break;
                rows.push_back(r);
            }
            out.push_back(MakeTable(rows, std::wstring(buf.Line(i + 1))));
            out.back().sourceLine = i;
            i = k - 1;
            prevBlank = false;
            continue;
        }
        // indented code (not inside lists)
        if (ind >= 4 && para.empty() && !inList) {
            Block b;
            b.sourceLine = i;
            b.kind = Block::Code;
            size_t k = i;
            for (; k < n; ++k) {
                if (cancelled && cancelled()) return {};
                std::wstring cl(buf.Line(k));
                size_t f2;
                size_t ci = Indent(cl, &f2);
                if (f2 < cl.size() && ci < 4) break;
                if (!b.text.empty() || k > i) b.text += L'\n';
                size_t strip = 0, col = 0;
                while (strip < cl.size() && col < 4 && (cl[strip] == L' ' || cl[strip] == L'\t')) { col += cl[strip] == L'\t' ? 4 : 1; ++strip; }
                b.text.append(cl, strip, std::wstring::npos);
            }
            while (!b.text.empty() && b.text.back() == L'\n') b.text.pop_back();
            out.push_back(std::move(b));
            i = k - 1;
            prevBlank = false;
            continue;
        }
        // continuation of a list item
        if (inList && (!prevBlank || ind >= 2)) {
            Block& li = out.back();
            InlineOut o;
            ParseInline(t, 0, t.size(), 0, o);
            if (li.styles.empty() && std::any_of(o.st.begin(), o.st.end(), [](uint8_t s) { return s != 0; }))
                li.styles.assign(li.text.size(), 0);
            li.text += prevBlank ? L'\n' : L' ';
            if (!li.styles.empty()) li.styles.push_back(0);
            for (auto& lk : o.links) li.links.push_back({uint32_t(lk.start + li.text.size()), lk.len, lk.url});
            li.text += o.text;
            if (!li.styles.empty()) li.styles.insert(li.styles.end(), o.st.begin(), o.st.end());
            prevBlank = false;
            continue;
        }
        if (prevBlank) listStack.clear();
        if (para.empty()) paragraphLine = i;
        para.push_back(t);
        prevBlank = false;
    }
    flushPara();
    // resolve reference links; drop the ones without a definition
    for (auto& b : out) {
        if (cancelled && cancelled()) return {};
        std::erase_if(b.links, [&](Link& l) {
            if (l.url.empty() || l.url[0] != L'\x01') return false;
            auto r = refs.find(l.url.substr(1));
            if (r != refs.end()) l.url = r->second;
            return r == refs.end();
        });
    }
    return out;
}

struct MdPos {
    int block = 0;
    uint32_t pos = 0;
    bool operator<(const MdPos& o) const { return block < o.block || (block == o.block && pos < o.pos); }
    bool operator==(const MdPos& o) const { return block == o.block && pos == o.pos; }
};

// ---------------------------------------------------------------- previewer
struct MdLoaded {
    TextBuf buf;
    std::vector<Block> blocks;
    TextStats stats;
    bool ok = false;
    std::wstring err;
};

// Per-block layout cache entry (markdown previewer).
struct Cell {
    ComPtr<IDWriteTextLayout> tl;
    float x = 0, y = 0;          // text origin, relative to the block's origin
    uint32_t start = 0, len = 0; // range in Block::text
};
struct Entry {
    ComPtr<IDWriteTextLayout> tl;
    float h = 0, firstLineH = 0;
    bool colored = false;
    std::vector<D2D1_RECT_F> chips;   // inline code backgrounds, layout-relative
    // tables: one layout per cell (row-major), row tops / column lefts (+ end), total width
    std::vector<Cell> cells;
    std::vector<float> rowY, colX;
    float tableW = 0;
};

class MarkdownPreviewer final : public ScrollView {
public:
    using ScrollView::ScrollView;

    void Open(const FileInfo& f) override {
        file_ = f;
        auto res = std::make_shared<MdLoaded>();
        std::wstring path = f.path;
        Async(
            [this, res, path] {
                auto cancelled = [this] { return Cancelled(); };
                res->ok = LoadText(path, 8ull << 20, LoadMode::Normal, CP_ACP, res->buf, res->err, cancelled);
                if (!res->ok) return;
                res->stats = CountText(res->buf);
                res->blocks = ParseMarkdown(res->buf, cancelled);
                SplitTables(res->blocks);
            },
            [this, res] {
                if (!res->ok) { host.Fail(L"markdown: " + res->err); return; }
                blocks_ = std::make_shared<std::vector<Block>>(std::move(res->blocks));
                stats_ = res->stats;
                textMeta_.text = std::move(res->buf.text);
                textMeta_.encoding = res->buf.encoding;
                textMeta_.bom = res->buf.bom;
                textMeta_.truncated = res->buf.truncated;
                textMeta_.bytesRead = res->buf.bytesRead;
                textMeta_.fileSize = res->buf.fileSize;
                std::wstring st = L"Markdown · " + res->buf.encoding + L" · " + FormatCount(res->buf.logicalLines) + L" lines";
                if (res->buf.truncated) st += L" · Showing first " + FormatSize(res->buf.bytesRead) + L" of " + FormatSize(res->buf.fileSize);
                status_ = st;
                host.SetStatus(st);
                float s = host.Scale();
                host.SetContentSize(int(900 * s), int(800 * s));
                InitView();
                CreateFormats();
                InitTextBar(false);
                SetReady();
            });
    }

    void Close() override { ScrollView::Close(); cache_.Clear(); blocks_.reset(); HeapCompact(GetProcessHeap(), 0); }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!blocks_) return;
        InfoSection s = TextInfo(textMeta_, stats_, L"Markdown");
        int headings = 0, tables = 0, code = 0, links = 0;
        for (auto& b : *blocks_) {
            headings += b.kind == Block::Heading;
            tables += b.kind == Block::Table && !b.table->continues;
            code += b.kind == Block::Code;
            links += (int)b.links.size();
        }
        s.rows.push_back({L"Headings", FormatCount(headings)});
        if (tables) s.rows.push_back({L"Tables", FormatCount(tables)});
        if (code) s.rows.push_back({L"Code blocks", FormatCount(code)});
        if (links) s.rows.push_back({L"Links", FormatCount(links)});
        out.push_back(std::move(s));
        out.push_back(TextAdvancedInfo(textMeta_, stats_));   // 2.2 advanced
    }
    void OnDeviceLost() override {
        cache_.Clear();
        brush_.Reset();
        for (auto& b : tok_) b.Reset();
        linkBrush_.Reset(); dimBrush_.Reset(); selBrush_.Reset(); ResetHitBrushes();
    }

    void BuildMenu(Menu& m) override {
        if (!ctxLink_.empty()) {
            m.Add(kCmdOpenLink, L"Open link");
            m.Add(kCmdCopyLink, L"Copy link address");
            m.Separator();
        }
        m.Add(kCmdCopy, L"Copy", m.Shortcut(L"doc.copy", HasSelection()), HasSelection());
        m.Add(kCmdSelectAll, L"Select all", keys::First(L"doc.select_all").c_str(), Count() > 0);
        m.Separator();
        AddTextActions(m);
        AddFindItem(m);
        m.Separator();
        AddFontMenu(m);
    }

    void OnMenu(UINT id) override {
        switch (id) {
        case kCmdOpenLink: OpenLink(ctxLink_); return;
        case kCmdCopyLink: CopyTextToClipboard(host.Window(), ctxLink_); return;
        case kCmdCopy: CopySelection(); return;
        case kCmdSelectAll: SelectAll(); return;
        }
        ScrollView::OnMenu(id);
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (msg == WM_LBUTTONDOWN) {
            LeaveLinks();
            downLink_ = LinkAt(pt);
            downPt_ = pt;
        }
        bool r = ScrollView::OnMouse(msg, pt, wp);
        if (msg == WM_LBUTTONUP && !downLink_.empty()) {
            std::wstring url;
            url.swap(downLink_);
            if (std::fabs(pt.x - downPt_.x) + std::fabs(pt.y - downPt_.y) < 5 && LinkAt(pt) == url) {
                hasSel_ = false;
                host.Invalidate();
                OpenLink(url);
                return true;
            }
        }
        return r;
    }

    HCURSOR CursorAt(D2D1_POINT_2F pt) override {
        if (!LinkAt(pt).empty()) return LoadCursor(nullptr, IDC_HAND);
        return ScrollView::CursorAt(pt);
    }

    // F6 goes to the links; from there the arrows move between them, Enter follows one and Esc goes back.
    bool WantsKey(UINT vk) override {
        if (ScrollView::WantsKey(vk)) return true;
        if (keyBlock_ >= 0) return vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_RETURN || vk == VK_ESCAPE;
        return keys::Is(L"view.focus_controls", vk, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0) && blocks_ &&
               std::any_of(blocks_->begin(), blocks_->end(), [](const Block& b) { return !b.links.empty(); });
    }
    void LeaveLinks() {
        if (keyBlock_ < 0) return;
        keyBlock_ = -1;
        host.SetStatus(status_);
        host.Invalidate();
    }
    void StepLink(int dir) {
        int i = keyBlock_ < 0 ? top_ : keyBlock_, k = keyBlock_ < 0 ? 0 : keyLink_ + dir;
        while (k < 0 || k >= (int)(*blocks_)[i].links.size()) {   // there is at least one
            i = (i + dir + Count()) % Count();
            k = dir > 0 ? 0 : (int)(*blocks_)[i].links.size() - 1;
        }
        keyBlock_ = i; keyLink_ = k;
        const Block& b = (*blocks_)[i];
        const Link& l = b.links[k];
        RevealMatch({i, l.start, l.len});
        host.SetStatus(l.url);
        ui::Announce(host.Window(), b.text.substr(l.start, l.len) + L", link");
        host.Invalidate();
    }

    bool DocKey(UINT vk, bool ctrl, bool shift) override {
        if (!ctrl && !shift && WantsKey(vk)) {
            if (vk == VK_ESCAPE) LeaveLinks();
            else if (vk == VK_RETURN) OpenLink((*blocks_)[keyBlock_].links[keyLink_].url);
            else StepLink(keyBlock_ >= 0 && (vk == VK_UP || vk == VK_LEFT) ? -1 : 1);
            return true;
        }
        if (keys::Is(L"doc.select_all", vk, ctrl, shift)) { SelectAll(); return true; }
        if (HasSelection() && keys::Is(L"doc.copy", vk, ctrl, shift)) { CopySelection(); return true; }   // else the host copies the file
        return false;
    }

protected:
    const std::wstring& SourceText() const override { return textMeta_.text; }
    bool PartialSource() const override { return textMeta_.truncated; }
    int Count() const override { return blocks_ ? (int)blocks_->size() : 0; }
    float PadTop() const override { return 28.f; }
    float PadBottom() const override { return 40.f; }
    float LineStep() const override { return 22.f * Z(); }
    void OnWidthChanged() override { cache_.Clear(); }
    void Zoom(int steps) override {
        zoom_ = steps == 0 ? 0 : std::clamp(zoom_ + steps, -5, 12);
        CreateFormats();
        cache_.Clear();
        ResetScrollCache();
        ScrollBy(0);
        std::wstring st = status_;
        if (zoom_) st += Format(L" · %d%%", int(std::lround(Z() * 100)));
        host.SetStatus(st);
    }

    bool MeasureScrollExtent() const override {
        if (!blocks_ || blocks_->size() > 128 || textMeta_.bytesRead > 32768) return false;
        size_t cells = 0;
        for (const Block& b : *blocks_)
            if (b.table && (cells += b.table->rows.size() * b.table->cols) > 512) return false;
        return true;
    }

    float ItemHeight(int i) override {
        const Block& b = (*blocks_)[i];
        if (b.kind == Block::Rule) return 30.f * Z();
        Entry& e = Layout(i);
        return MarginTop(i) + e.h + BoxPad(b) * 2 + MarginBottom(i);
    }

    // ---- selection
    bool InTextArea(D2D1_POINT_2F pt) override {
        return blocks_ && pt.x >= ColLeft() - 30 && pt.x <= ColLeft() + ColW() + 20 && pt.x < viewW_ - 12;
    }
    bool SelectBegin(D2D1_POINT_2F pt, bool extend) override {
        if (!blocks_ || blocks_->empty() || pt.x >= viewW_ - 12) return false;
        MdPos p = HitTest(pt);
        if (extend && hasSel_) selB_ = p;
        else selA_ = selB_ = p;
        hasSel_ = true;
        return true;
    }
    void SelectMove(D2D1_POINT_2F pt) override { if (hasSel_) selB_ = HitTest(pt); }

    void ContextPoint(D2D1_POINT_2F pt) override {
        ctxLink_ = LinkAt(pt);
        if (!blocks_ || !InTextArea(pt)) return;
        MdPos p = HitTest(pt);
        if (HasSelection()) {
            MdPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
            if (!(p < a) && !(b < p)) return;
        }
        selA_ = selB_ = p;
        hasSel_ = true;
    }

    bool SelectWordAt(D2D1_POINT_2F pt) override {
        if (!blocks_ || !InTextArea(pt)) return false;
        MdPos p = HitTest(pt);
        const std::wstring& t = (*blocks_)[p.block].text;
        uint32_t a = p.pos, b = p.pos;
        if (a < t.size() && IsWordChar(t[a])) {
            while (a > 0 && IsWordChar(t[a - 1])) --a;
            while (b < t.size() && IsWordChar(t[b])) ++b;
        } else if (a > 0 && IsWordChar(t[a - 1])) {
            while (a > 0 && IsWordChar(t[a - 1])) --a;
        } else if (b < t.size()) ++b;
        selA_ = {p.block, a};
        selB_ = {p.block, b};
        hasSel_ = true;
        return true;
    }

    // ---- find
    SearchFn MakeSearch(const std::wstring& q, bool mc) override {
        auto blocks = blocks_;
        if (!blocks) return {};
        return [blocks, q, mc](std::vector<FindMatch>& out, const std::function<bool()>& stop) {
            for (size_t i = 0; i < blocks->size() && out.size() < kMaxMatches; ++i) {
                const std::wstring& t = (*blocks)[i].text;
                FindAll(t.data(), t.size(), q, mc, [&](size_t off) {
                    out.push_back({(int)i, (uint32_t)off, (uint32_t)q.size()});
                    return out.size() < kMaxMatches;
                });
                if ((i & 255) == 0 && stop()) return;
            }
        };
    }
    std::wstring FindSeed() override {
        if (!HasSelection()) return {};
        MdPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
        if (a.block != b.block || b.pos - a.pos > 100) return {};
        std::wstring s = (*blocks_)[a.block].text.substr(a.pos, b.pos - a.pos);
        return s.find(L'\n') == std::wstring::npos ? s : std::wstring();
    }

    std::pair<float, float> MatchSpan(const FindMatch& m) override {
        const Block& b = (*blocks_)[m.item];
        if (b.kind == Block::Rule) return ScrollView::MatchSpan(m);
        Entry& e = Layout(m.item);
        const Cell* c = b.table ? CellOf(e, m.pos) : nullptr;
        IDWriteTextLayout* tl = c ? c->tl.Get() : e.tl.Get();
        if (!tl) return ScrollView::MatchSpan(m);
        float px = 0, py = 0;
        DWRITE_HIT_TEST_METRICS hm{};
        tl->HitTestTextPosition(m.pos - (c ? c->start : 0), FALSE, &px, &py, &hm);
        const float y = MarginTop(m.item) + BoxPad(b) + (c ? c->y : 0) + hm.top;
        return {y, y + hm.height};
    }

    void BeginFrame(ID2D1DeviceContext* dc) override {
        const Theme& th = host.GetTheme();
        if (!selBrush_) dc->CreateSolidColorBrush(WithAlpha(th.accent, th.dark ? 0.32f : 0.25f), &selBrush_);
        EnsureHitBrushes(dc);
        if (!tok_[0])
            for (int k = 0; k < TK_Count; ++k) dc->CreateSolidColorBrush(k == TK_Text ? th.text : TokenColor(TokKind(k), th.dark), &tok_[k]);
        if (!linkBrush_) dc->CreateSolidColorBrush(th.accent, &linkBrush_);
        if (!dimBrush_) dc->CreateSolidColorBrush(th.textDim, &dimBrush_);
        cache_.Trim(top_, 600, 200);
        if (tableCells_ > 5000) { cache_.Trim(top_, 0, 6); tableCells_ = 0; }   // a layout each
    }

    void SayItem(int i, float y, std::vector<std::wstring>& lines) const override {
        const Block& b = (*blocks_)[size_t(i)];
        const Entry* e = cache_.Find(i);
        y += MarginTop(i) + BoxPad(b);
        if (b.table) {
            for (size_t r = 0; r < b.table->rows.size(); ++r) {
                if (e && r + 1 < e->rowY.size() && (y + e->rowY[r + 1] <= 0 || y + e->rowY[r] >= viewH_)) continue;
                std::wstring t;
                for (auto& c : b.table->rows[r]) t += (t.empty() ? L"" : L", ") + b.text.substr(c.start, std::min(c.len, 500u));
                Say(lines, t);
            }
        } else if (b.kind == Block::Code) {   // can be long: only its lines on screen
            size_t from = 0, to = b.text.size();
            const auto at = [&](float py) { BOOL in = FALSE, on = FALSE; DWRITE_HIT_TEST_METRICS m{}; return SUCCEEDED(e->tl->HitTestPoint(0, py, &in, &on, &m)) ? size_t(m.textPosition) : 0; };
            if (e && e->tl && y < 0) from = b.text.rfind(L'\n', std::max<size_t>(at(-y), 1) - 1) + 1;
            if (e && e->tl && y + e->h > viewH_) to = std::min(to, b.text.find(L'\n', at(viewH_ - y)));
            while (from < to && lines.size() < 300) {
                const size_t end = std::min(to, b.text.find(L'\n', from));
                Say(lines, std::wstring_view(b.text).substr(from, end - from));
                from = end + 1;
            }
        } else if (b.kind != Block::Rule) Say(lines, b.kind == Block::Item ? b.marker + L" " + b.text : b.text);
    }

    void DrawItem(ID2D1DeviceContext* dc, int i, float y, float h) override {
        const Theme& th = host.GetTheme();
        const Block& b = (*blocks_)[i];
        float colL = ColLeft(), colW = ColW();
        float x = colL + IndentOf(b);
        if (b.kind == Block::Rule) {
            brush_->SetColor(th.border);
            dc->FillRectangle(D2D1::RectF(colL, y + h / 2 - 1, colL + colW, y + h / 2 + 1), brush_.Get());
            return;
        }
        Entry& e = Layout(i);
        ApplyColors(i, e);
        y += MarginTop(i);
        float pad = BoxPad(b);
        if (b.kind == Block::Code) {
            brush_->SetColor(th.dark ? Hex(0xFFFFFF, 0.055f) : Hex(0x000000, 0.045f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, colL + colW, y + e.h + pad * 2), ui::Tok::RadiusSm, ui::Tok::RadiusSm), brush_.Get());
        } else if (b.kind == Block::Table) {
            // Header tint, one firm rule under the header, light rules between body rows. No vertical lines.
            size_t rows = e.rowY.size() - 1;
            const bool head = !b.table->continues;
            if (head) {
                brush_->SetColor(th.dark ? Hex(0xFFFFFF, 0.04f) : Hex(0x000000, 0.03f));
                dc->FillRectangle(D2D1::RectF(x, y, x + e.tableW, y + e.rowY[1]), brush_.Get());
                brush_->SetColor(WithAlpha(th.textDim, 0.55f));
                dc->FillRectangle(D2D1::RectF(x, y + e.rowY[1] - 1, x + e.tableW, y + e.rowY[1]), brush_.Get());
            }
            brush_->SetColor(th.border);
            for (size_t r = head ? 2 : 1; r < rows; ++r) dc->FillRectangle(D2D1::RectF(x, y + e.rowY[r] - 0.5f, x + e.tableW, y + e.rowY[r] + 0.5f), brush_.Get());
            if (rows > 1 || !head) dc->FillRectangle(D2D1::RectF(x, y + e.h - 1, x + e.tableW, y + e.h), brush_.Get());
        } else if (b.kind == Block::Quote) {
            brush_->SetColor(WithAlpha(th.textDim, 0.45f));
            for (int q = 0; q < b.level; ++q)
                dc->FillRectangle(D2D1::RectF(colL + q * 14.f * Z(), y, colL + q * 14.f * Z() + 3, y + e.h), brush_.Get());
        } else if (b.kind == Block::Item) {
            float mw = 26.f * Z();
            D2D1_RECT_F mr = D2D1::RectF(x - mw - 4, y, x - 6, y + e.firstLineH);
            brush_->SetColor(b.marker.size() > 1 || iswdigit(b.marker[0]) ? th.text : th.textDim);
            dc->DrawText(b.marker.c_str(), (UINT32)b.marker.size(), markerFmt_.Get(), mr, brush_.Get());
        }
        float tx = x + pad, ty = y + pad;
        // find matches and selection, under the text
        auto fillIn = [&](IDWriteTextLayout* tl, uint32_t s0, uint32_t len, float ox, float oy, ID2D1Brush* br, bool round) {
            for (auto& b : RangeBoxes(tl, s0, len, ox, oy)) {
                D2D1_RECT_F r = D2D1::RectF(b.left, b.top, b.left + std::max(b.width, 4.f), b.top + b.height);
                if (round) dc->FillRoundedRectangle(D2D1::RoundedRect(r, 2, 2), br);
                else dc->FillRectangle(r, br);
            }
        };
        // Tables: the block-text range is cut per cell, and each cell highlights its own lines - so a selection
        // across a table reads as tidy per-cell bands instead of one ragged block.
        auto fill = [&](uint32_t s0, uint32_t len, ID2D1Brush* br, bool round) {
            if (!b.table) { fillIn(e.tl.Get(), s0, len, tx, ty, br, round); return; }
            uint32_t s1 = s0 + len;
            for (auto& c : e.cells) {
                uint32_t a = std::max(s0, c.start), z = std::min(s1, c.start + c.len);
                if (z > a) fillIn(c.tl.Get(), a - c.start, z - a, tx + c.x, ty + c.y, br, round);
            }
        };
        if (i == keyBlock_) fill(b.links[keyLink_].start, b.links[keyLink_].len, selBrush_.Get(), true);
        auto [m0, m1] = MatchesIn(i);
        std::optional<HitInk> ink;
        for (const FindMatch* m = m0; m && m != m1; ++m) {
            fill(m->pos, m->len, IsCurrent(m) ? curHitBrush_.Get() : hitBrush_.Get(), true);
            if (!IsCurrent(m)) continue;
            if (!b.table) ink.emplace(e.tl.Get(), m->pos, m->len, curInk_.Get());
            else if (const Cell* c = CellOf(e, m->pos)) ink.emplace(c->tl.Get(), m->pos - c->start, m->len, curInk_.Get());
        }
        if (HasSelection()) {
            MdPos a = std::min(selA_, selB_), z = std::max(selA_, selB_);
            if (i >= a.block && i <= z.block) {
                uint32_t s0 = i == a.block ? a.pos : 0, s1 = i == z.block ? z.pos : (uint32_t)b.text.size();
                if (s1 > s0) fill(s0, s1 - s0, selBrush_.Get(), false);
                else if (i < z.block && b.text.empty()) fill(0, 0, selBrush_.Get(), false);
            }
        }
        if (!e.chips.empty()) {
            brush_->SetColor(th.dark ? Hex(0xFFFFFF, 0.09f) : Hex(0x000000, 0.06f));
            for (auto& r : e.chips)
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tx + r.left, ty + r.top, tx + r.right, ty + r.bottom), 3, 3), brush_.Get());
        }
        if (b.table) {
            for (auto& c : e.cells)
                dc->DrawTextLayout(D2D1::Point2F(tx + c.x, ty + c.y), c.tl.Get(), tok_[TK_Text].Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        } else {
            dc->DrawTextLayout(D2D1::Point2F(tx, ty), e.tl.Get(), b.kind == Block::Quote ? dimBrush_.Get() : tok_[TK_Text].Get(),
                               D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
        if (b.kind == Block::Heading && b.level <= 2) {
            brush_->SetColor(th.border);
            float ly = y + e.h + 7 * Z();
            dc->FillRectangle(D2D1::RectF(colL, ly, colL + colW, ly + 1), brush_.Get());
        }
    }

private:
    static const Cell* CellOf(const Entry& e, uint32_t pos) {
        const auto it = std::upper_bound(e.cells.begin(), e.cells.end(), pos, [](uint32_t p, const Cell& c) { return p < c.start; });
        return it == e.cells.begin() || !(it - 1)->tl ? nullptr : &*(it - 1);
    }
    bool HasSelection() const { return hasSel_ && !(selA_ == selB_); }
    void SelectAll() {
        if (!Count()) return;
        selA_ = {0, 0};
        selB_ = {Count() - 1, (uint32_t)blocks_->back().text.size()};
        hasSel_ = true;
        host.Invalidate();
    }
    // Position of the layout origin of block i, given its item top from ItemAtY.
    D2D1_POINT_2F Origin(int i, float itemTop) {
        const Block& b = (*blocks_)[i];
        return D2D1::Point2F(ColLeft() + IndentOf(b) + BoxPad(b), itemTop + ItemTopPad(i) + MarginTop(i) + BoxPad(b));
    }
    MdPos HitTest(D2D1_POINT_2F pt) {
        int n = Count();
        if (!n) return {};
        float top = 0;
        int i = ItemAtY(std::max(pt.y, 0.f), &top);
        if (i < 0) return {n - 1, (uint32_t)(*blocks_)[n - 1].text.size()};
        if ((*blocks_)[i].kind == Block::Rule) return {i, 0};
        Entry& e = Layout(i);
        D2D1_POINT_2F o = Origin(i, top);
        int onChar = -1;
        uint32_t pos = PosIn(e, D2D1::Point2F(pt.x - o.x, pt.y - o.y), &onChar);
        return {i, std::min<uint32_t>(pos, (uint32_t)(*blocks_)[i].text.size())};
    }
    // Caret position for a point relative to the block's text origin; *onChar = the character under it or -1.
    uint32_t PosIn(Entry& e, D2D1_POINT_2F p, int* onChar) {
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS m{};
        if (e.cells.empty()) {
            e.tl->HitTestPoint(p.x, p.y, &trailing, &inside, &m);
            *onChar = inside ? (int)m.textPosition : -1;
            return m.textPosition + (trailing ? m.length : 0);
        }
        size_t rows = e.rowY.size() - 1, cols = e.colX.size() - 1;
        size_t r = 0, c = 0;
        while (r + 1 < rows && p.y >= e.rowY[r + 1]) ++r;
        while (c + 1 < cols && p.x >= e.colX[c + 1]) ++c;
        Cell& cl = e.cells[r * cols + c];
        cl.tl->HitTestPoint(p.x - cl.x, p.y - cl.y, &trailing, &inside, &m);
        uint32_t local = std::min<uint32_t>(m.textPosition + (trailing ? m.length : 0), cl.len);
        *onChar = inside && m.textPosition < cl.len ? int(cl.start + m.textPosition) : -1;
        return cl.start + local;
    }
    // URL of the link under pt (empty = none)
    std::wstring LinkAt(D2D1_POINT_2F pt) {
        if (!blocks_ || pt.y < 0 || pt.y > viewH_) return {};
        float top = 0;
        int i = ItemAtY(pt.y, &top);
        if (i < 0) return {};
        const Block& b = (*blocks_)[i];
        if (b.links.empty()) return {};
        Entry& e = Layout(i);
        D2D1_POINT_2F o = Origin(i, top);
        int at = -1;
        PosIn(e, D2D1::Point2F(pt.x - o.x, pt.y - o.y), &at);
        if (at < 0) return {};
        for (auto& l : b.links)
            if ((uint32_t)at >= l.start && (uint32_t)at < l.start + l.len) return l.url;
        return {};
    }
    void CopySelection() {
        if (!HasSelection()) return;
        MdPos a = std::min(selA_, selB_), z = std::max(selA_, selB_);
        std::wstring out;
        for (int i = a.block; i <= z.block; ++i) {
            const Block& b = (*blocks_)[i];
            uint32_t s0 = i == a.block ? a.pos : 0, s1 = i == z.block ? z.pos : (uint32_t)b.text.size();
            if (b.kind == Block::Item && s0 == 0 && s1 > 0) out += b.marker + L" ";
            for (uint32_t k = s0; k < s1 && k < b.text.size(); ++k) {
                if (b.text[k] == L'\n') out += L"\r\n";
                else if (b.text[k] != 0x2009) out += b.text[k];   // drop the code-chip thin spaces
            }
            if (i < z.block) out += L"\r\n";
        }
        CopyTextToClipboard(host.Window(), out);
    }
    void OpenLink(const std::wstring& url) {
        if (url.empty()) return;
        if (url[0] == L'#') {   // in-document anchor
            std::wstring want = ToLower(url.substr(1));
            for (int i = 0; i < Count(); ++i) {
                const Block& b = (*blocks_)[i];
                if (b.kind == Block::Heading && Slug(b.text) == want) { ScrollToItem(i); host.Invalidate(); return; }
            }
            return;
        }
        std::wstring low = ToLower(url);
        for (const wchar_t* scheme : {L"http://", L"https://", L"mailto:", L"ftp://"})
            if (low.rfind(scheme, 0) == 0) { LaunchUrl(host, url); return; }
        if (low.find(L':') != std::wstring::npos && low.rfind(L"file:", 0) != 0 && !(low.size() > 1 && low[1] == L':')) {
            Log(L"markdown: link scheme not opened: %s", url.c_str());
            return;
        }
        // local file, relative to the markdown file: preview it in place (Backspace returns)
        std::wstring p = url;
        if (low.rfind(L"file:", 0) == 0) {
            wchar_t buf[MAX_PATH * 2];
            DWORD n = MAX_PATH * 2;
            if (SUCCEEDED(PathCreateFromUrlW(url.c_str(), buf, &n, 0))) p = buf;
        } else {
            size_t h = p.find(L'#');
            if (h != std::wstring::npos) p.resize(h);
            wchar_t buf[MAX_PATH * 2];
            DWORD n = MAX_PATH * 2;
            std::wstring tmp = p;
            if (SUCCEEDED(UrlUnescapeW(tmp.data(), buf, &n, 0))) p = buf;
            for (auto& c : p) if (c == L'/') c = L'\\';
            if (PathIsRelativeW(p.c_str())) {
                std::wstring dir = file_.path.substr(0, file_.path.find_last_of(L"\\/") + 1);
                p = dir + p;
            }
        }
        wchar_t full[MAX_PATH * 2];
        if (GetFullPathNameW(p.c_str(), MAX_PATH * 2, full, nullptr)) p = full;
        if (!Elsewhere(p)) { OpenFile(p, url); return; }
        // Even a look at a file on another computer signs in there, so say first which one it is.
        Log(L"markdown: link to another computer, asking first: %s", p.c_str());
        if (TestNoLaunch()) { host.SetStatus(L"Asks before opening " + p); return; }
        std::weak_ptr<Previewer> self = shared_from_this();
        host.Post([this, self, p, url] {   // not inside the click
            const auto alive = self.lock();
            if (!alive || Cancelled()) return;
            ui::DialogOptions d;
            d.owner = host.Window();
            d.title = L"Open a file on another computer?";
            d.fileName = p;
            d.body = L"Windows connects to that computer to open it, and may sign in there with your account.";
            d.buttons = {L"Open", L"Cancel"};
            d.primary = d.cancel = 1;
            if (ui::ShowDialog(d) == 0 && !Cancelled()) OpenFile(p, url);
        });
    }
    void OpenFile(const std::wstring& p, const std::wstring& url) {
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
            Log(L"markdown: linked file not found: %s", p.c_str());
            host.SetStatus(L"Link target not found: " + url);
            return;
        }
        Log(L"markdown: previewing linked file %s", p.c_str());
        host.PreviewPath(p);
    }

    // On a network drive or share, unless this file came from the same one.
    bool Elsewhere(const std::wstring& path) const {
        auto root = [](const std::wstring& p) {
            if (p.rfind(L"\\\\", 0) != 0) return ToLower(p.substr(0, 3));
            const size_t share = p.find(L'\\', 2);
            return ToLower(p.substr(0, share == p.npos ? share : p.find(L'\\', share + 1)));
        };
        const std::wstring there = root(path);
        if (there.rfind(L"\\\\?", 0) != 0 && there == root(file_.path)) return false;
        return there.rfind(L"\\\\", 0) == 0 || GetDriveTypeW(there.c_str()) == DRIVE_REMOTE;
    }

    float Z() const { return (float)std::pow(1.1, zoom_); }
    float ColW() const { return std::max(120.f, std::min(800.f * Z(), viewW_ - 56.f)); }
    float ColLeft() const { return std::max(20.f, (viewW_ - ColW()) / 2); }
    float IndentOf(const Block& b) const {
        switch (b.kind) {
        case Block::Item: return (b.level + 1) * 26.f * Z();
        case Block::Quote: return b.level * 14.f * Z() + 6.f * Z();
        case Block::Code: return b.level * 26.f * Z();
        default: return 0;
        }
    }
    float BoxPad(const Block& b) const { return b.kind == Block::Code ? 12.f * Z() : 0.f; }
    float MarginTop(int i) const {
        const Block& b = (*blocks_)[i];
        if (i == 0) return 0;
        if (b.kind == Block::Heading) return (b.level <= 2 ? 20.f : 14.f) * Z();
        return 0;
    }
    float MarginBottom(int i) const {
        const Block& b = (*blocks_)[i];
        bool nextItem = i + 1 < (int)blocks_->size() && (*blocks_)[i + 1].kind == Block::Item;
        switch (b.kind) {
        case Block::Heading: return (b.level <= 2 ? 16.f : 8.f) * Z();
        case Block::Item: return (nextItem ? 4.f : 14.f) * Z();
        case Block::Table: if (b.table->goesOn) return 0; [[fallthrough]];
        case Block::Code: return 16.f * Z();
        default: return 14.f * Z();
        }
    }

    void CreateFormats() {
        auto* dw = host.DWrite();
        const Theme& th = host.GetTheme();
        float z = Z();
        auto mk = [&](ComPtr<IDWriteTextFormat>& f, const wchar_t* fam, float size, DWRITE_FONT_WEIGHT w, float spacing) {
            f.Reset();
            dw->CreateTextFormat(fam, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size * z, L"", &f);
            if (f && spacing > 0) f->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, spacing, 0.8f * spacing);
        };
        mk(body_, th.uiFont, 15.f, DWRITE_FONT_WEIGHT_NORMAL, 1.25f);
        mk(code_, th.monoFont, 13.f, th.monoWeight, 1.15f);
        if (code_) code_->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        static const float hs[6] = {28, 22, 18.5f, 16.5f, 15, 14};
        for (int k = 0; k < 6; ++k) mk(h_[k], th.uiFont, hs[k], k < 2 ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_SEMI_BOLD, 1.1f);
        mk(markerFmt_, th.uiFont, 15.f, DWRITE_FONT_WEIGHT_NORMAL, 1.25f);
        mk(cellFmt_, th.uiFont, 14.f, DWRITE_FONT_WEIGHT_NORMAL, 1.2f);
        if (cellFmt_) cellFmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        if (markerFmt_) markerFmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (code_) {
            ComPtr<IDWriteTextLayout> sp;
            dw->CreateTextLayout(L"    ", 4, code_.Get(), 1000, 100, &sp);
            DWRITE_TEXT_METRICS sm{};
            if (sp) { sp->GetMetrics(&sm); code_->SetIncrementalTabStop(std::max(1.f, sm.widthIncludingTrailingWhitespace)); }
        }
    }

    // Font styles of runs in st[0..n) onto tl (positions relative to tl). codeFont: inline code in the mono font.
    void ApplyStyles(IDWriteTextLayout* tl, const uint8_t* st, size_t n, bool codeFont) {
        const Theme& th = host.GetTheme();
        size_t k = 0;
        while (k < n) {
            uint8_t s = st[k];
            size_t j = k;
            while (j < n && st[j] == s) ++j;
            DWRITE_TEXT_RANGE r{uint32_t(k), uint32_t(j - k)};
            if (s & S_Bold) tl->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, r);
            if (s & S_Italic) tl->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, r);
            if (s & S_Strike) tl->SetStrikethrough(TRUE, r);
            if (s & S_Link) tl->SetUnderline(TRUE, r);
            if ((s & S_Code) && codeFont) {
                tl->SetFontFamilyName(th.monoFont, r);
                tl->SetFontWeight(th.monoWeight, r);
                FLOAT size = 15.f;
                tl->GetFontSize(uint32_t(k), &size);
                tl->SetFontSize(size * 0.87f, r);
            }
            k = j;
        }
    }
    // Inline code chip rectangles of tl, offset by (ox, oy).
    static void AddChips(IDWriteTextLayout* tl, const uint8_t* st, size_t n, float ox, float oy, std::vector<D2D1_RECT_F>& out) {
        size_t k = 0;
        while (k < n) {
            if (!(st[k] & S_Code)) { ++k; continue; }
            size_t j = k;
            while (j < n && (st[j] & S_Code)) ++j;
            for (auto& r : RangeBoxes(tl, uint32_t(k), uint32_t(j - k), ox, oy))
                out.push_back(D2D1::RectF(r.left - 3, r.top + 1, r.left + r.width + 3, r.top + r.height - 1));
            k = j;
        }
    }
    void ApplyRunColors(IDWriteTextLayout* tl, const uint8_t* st, size_t n) {
        size_t k = 0;
        while (k < n) {
            uint8_t s = st[k];
            size_t j = k;
            while (j < n && st[j] == s) ++j;
            if (s & S_Link) tl->SetDrawingEffect(linkBrush_.Get(), DWRITE_TEXT_RANGE{uint32_t(k), uint32_t(j - k)});
            else if (s & S_Dim) tl->SetDrawingEffect(dimBrush_.Get(), DWRITE_TEXT_RANGE{uint32_t(k), uint32_t(j - k)});
            k = j;
        }
    }

    Entry& Layout(int i) {
        if (Entry* e = cache_.Find(i)) return *e;
        const Block& b = (*blocks_)[i];
        if (b.table) {
            tableCells_ += b.table->rows.size() * b.table->cols;
            return cache_.Put(i, LayoutTable(b));
        }
        Entry e;
        IDWriteTextFormat* fmt = body_.Get();
        if (b.kind == Block::Heading) fmt = h_[std::clamp(b.level, 1, 6) - 1].Get();
        else if (b.kind == Block::Code) fmt = code_.Get();
        float w = std::max(40.f, ColW() - IndentOf(b) - BoxPad(b) * 2);
        const std::wstring& t = b.text;
        host.DWrite()->CreateTextLayout(t.c_str(), (UINT32)t.size(), fmt, w, 100000.f, &e.tl);
        if (!e.tl) host.DWrite()->CreateTextLayout(L" ", 1, body_.Get(), w, 1000.f, &e.tl);
        bool prose = b.kind != Block::Code;
        if (!b.styles.empty() && e.tl) ApplyStyles(e.tl.Get(), b.styles.data(), b.styles.size(), prose);
        DWRITE_TEXT_METRICS m{};
        if (e.tl) e.tl->GetMetrics(&m);
        e.h = m.height;
        DWRITE_LINE_METRICS lm{};
        UINT32 cnt = 0;
        if (e.tl) e.tl->GetLineMetrics(&lm, 1, &cnt);
        e.firstLineH = lm.height > 0 ? lm.height : e.h;
        if (!b.styles.empty() && prose && e.tl) AddChips(e.tl.Get(), b.styles.data(), b.styles.size(), 0, 0, e.chips);
        return cache_.Put(i, std::move(e));
    }

    // GitHub-style table layout. Column widths come from the content, like an HTML auto table: every column gets
    // at least its longest word (capped, so one URL can't take the page) and the rest of the width is shared in
    // proportion to how much more each column would like (its unwrapped width). A table that fits stays content-
    // sized; cells word-wrap in the proportional font inside their column.
    Entry LayoutTable(const Block& b) {
        Entry e;
        const TableData& T = *b.table;
        size_t rows = T.rows.size(), cols = T.cols;
        float z = Z(), padX = 10.f * z, padY = 6.f * z;
        float W = std::max(80.f, ColW());
        std::vector<float> w;
        if (T.whole) {   // part of a long table: the same columns in every part
            if (T.whole->width != W || T.whole->zoom != z) {
                Entry sample;
                T.whole->widths = MakeCells(T.whole->sample, sample, true, 1.08f);   // as many letters can be a little wider
                T.whole->width = W; T.whole->zoom = z;
            }
            w = T.whole->widths;
            MakeCells(b, e, false);
        } else w = MakeCells(b, e, true);
        e.colX.assign(cols + 1, 0.f);
        for (size_t c = 0; c < cols; ++c) e.colX[c + 1] = e.colX[c] + w[c] + 2 * padX;
        e.tableW = e.colX[cols];
        e.rowY.assign(rows + 1, 0.f);
        for (size_t r = 0; r < rows; ++r) {
            float rh = 0;
            for (size_t c = 0; c < cols; ++c) {
                Cell& cl = e.cells[r * cols + c];
                if (!cl.tl) continue;
                cl.tl->SetMaxWidth(w[c] + 0.5f);   // +0.5: the measured width must not wrap through rounding
                cl.tl->SetTextAlignment(T.align[c] == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : T.align[c] == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                                                                                       : DWRITE_TEXT_ALIGNMENT_LEADING);
                DWRITE_TEXT_METRICS m{};
                cl.tl->GetMetrics(&m);
                rh = std::max(rh, m.height);
                cl.x = e.colX[c] + padX;
                cl.y = e.rowY[r] + padY;
            }
            e.rowY[r + 1] = e.rowY[r] + rh + 2 * padY;
        }
        for (auto& cl : e.cells)
            if (cl.tl && cl.len) AddChips(cl.tl.Get(), b.styles.data() + cl.start, cl.len, cl.x, cl.y, e.chips);
        e.h = e.rowY[rows];
        e.firstLineH = rows ? e.rowY[1] : e.h;
        return e;
    }

    // A layout for every cell of b, in e. measure: also the widths the columns should have.
    std::vector<float> MakeCells(const Block& b, Entry& e, bool measure, float spare = 1) {
        const TableData& T = *b.table;
        size_t rows = T.rows.size(), cols = T.cols;
        float z = Z(), padX = 10.f * z;
        float W = std::max(80.f, ColW());
        std::vector<float> minW(cols, 0.f), maxW(cols, 0.f);
        e.cells.resize(rows * cols);
        for (size_t r = 0; r < rows; ++r)
            for (size_t c = 0; c < cols; ++c) {
                Cell& cl = e.cells[r * cols + c];
                const TableCell& tc = T.rows[r][c];
                cl.start = tc.start;
                cl.len = tc.len;
                const wchar_t* s = b.text.c_str() + tc.start;
                host.DWrite()->CreateTextLayout(tc.len ? s : L"", tc.len, cellFmt_.Get(), 100000.f, 100000.f, &cl.tl);
                if (!cl.tl) host.DWrite()->CreateTextLayout(L"", 0, body_.Get(), 100000.f, 1000.f, &cl.tl);
                if (!cl.tl) continue;
                if (tc.len) ApplyStyles(cl.tl.Get(), b.styles.data() + tc.start, tc.len, true);
                if (!measure) continue;
                DWRITE_TEXT_METRICS m{};
                cl.tl->GetMetrics(&m);
                FLOAT mw = 0;
                cl.tl->DetermineMinWidth(&mw);
                // Code spans (--verbose, src/app) shouldn't break at their hyphens / slashes when there is room:
                // count each one as unbreakable for the column minimum.
                const uint8_t* st = b.styles.data() + tc.start;
                for (uint32_t k = 0; k < tc.len;) {
                    if (!(st[k] & S_Code)) { ++k; continue; }
                    uint32_t j = k;
                    while (j < tc.len && (st[j] & S_Code)) ++j;
                    DWRITE_HIT_TEST_METRICS hm[4];
                    UINT32 cnt = 0;
                    if (SUCCEEDED(cl.tl->HitTestTextRange(k, j - k, 0, 0, hm, 4, &cnt)) && cnt == 1) mw = std::max(mw, hm[0].width + 6);
                    k = j;
                }
                minW[c] = std::max(minW[c], std::min(mw, W * 0.35f));
                maxW[c] = std::max(maxW[c], m.widthIncludingTrailingWhitespace);
            }
        if (!measure) return {};
        float avail = W - cols * 2 * padX, sumMin = 0, sumMax = 0;
        for (size_t c = 0; c < cols; ++c) { maxW[c] = std::max(maxW[c] * spare, minW[c]); sumMin += minW[c]; sumMax += maxW[c]; }
        std::vector<float> w(cols);
        for (size_t c = 0; c < cols; ++c) {
            if (sumMax <= avail) w[c] = maxW[c];
            else if (sumMin >= avail) w[c] = std::max(16.f * z, avail * (sumMin > 0 ? minW[c] / sumMin : 1.f / cols));
            else w[c] = minW[c] + (avail - sumMin) * (sumMax > sumMin ? (maxW[c] - minW[c]) / (sumMax - sumMin) : 0.f);
            w[c] = std::ceil(w[c]);
        }
        return w;
    }

    // Color ranges need device brushes; apply them on first draw.
    void ApplyColors(int i, Entry& e) {
        if (e.colored) return;
        e.colored = true;
        const Block& b = (*blocks_)[i];
        if (b.table) {
            for (auto& cl : e.cells)
                if (cl.tl && cl.len) ApplyRunColors(cl.tl.Get(), b.styles.data() + cl.start, cl.len);
            return;
        }
        if (!e.tl) return;
        for (auto& t : b.toks) e.tl->SetDrawingEffect(tok_[t.kind].Get(), DWRITE_TEXT_RANGE{t.start, t.len});
        if (!b.styles.empty()) ApplyRunColors(e.tl.Get(), b.styles.data(), b.styles.size());
    }

    std::shared_ptr<std::vector<Block>> blocks_;
    TextStats stats_;
    TextBuf textMeta_;   // retain the loaded Markdown for Copy, without the line index
    FileInfo file_;
    bool hasSel_ = false;
    MdPos selA_, selB_;
    std::wstring ctxLink_, downLink_;
    int keyBlock_ = -1, keyLink_ = 0;   // the link the keyboard is on
    D2D1_POINT_2F downPt_{};
    ComPtr<ID2D1SolidColorBrush> selBrush_;
    std::wstring status_;

    int zoom_ = 0;
    ComPtr<IDWriteTextFormat> body_, code_, h_[6], markerFmt_, cellFmt_;
    ComPtr<ID2D1SolidColorBrush> tok_[TK_Count], linkBrush_, dimBrush_;
    ItemCache<Entry> cache_;
    size_t tableCells_ = 0;      // laid out since the last clean-up
};

} // namespace

std::vector<markdown::Block> markdown::Parse(const TextBuf& buf, const std::function<bool()>& cancelled) {
    return ParseMarkdown(buf, cancelled);
}

std::shared_ptr<Previewer> CreateMarkdownPreviewer(IHost& h) { return std::make_shared<MarkdownPreviewer>(h); }

} // namespace docs
} // namespace glimpse
