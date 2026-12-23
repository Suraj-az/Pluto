// Reads JSON into a list of values (doc_json.h). No recursion: a file can be nested as deep as it likes.
#include "doc_json.h"
#include "core/config.h"
#include <algorithm>

namespace glimpse::docs::json {
namespace {

class Reader {
public:
    Reader(std::wstring_view s, Tree& t, const std::function<bool()>& stop, size_t most) : s_(s), t_(t), stop_(stop), most_(most) {}

    bool Run(bool lines) {
        if (lines) return Lines();
        Skip();
        if (pos_ == s_.size()) return Fail(L"There is nothing here");
        if (!One(UINT32_MAX, 0)) return false;
        Skip();
        return pos_ == s_.size() || Fail(L"There is more text after the end");
    }

private:
    struct Open { uint32_t node; bool object; };
    std::wstring_view s_;
    Tree& t_;
    const std::function<bool()>& stop_;
    size_t most_, pos_ = 0;
    std::vector<std::wstring_view> names_;

    wchar_t Peek() const { return pos_ < s_.size() ? s_[pos_] : 0; }
    bool Fail(const wchar_t* why) {
        if (t_.error.empty()) { t_.error = why; t_.errorAt = uint32_t(std::min(pos_, s_.size())); }
        return false;
    }
    void Skip() {
        for (;;) {
            while (pos_ < s_.size() && (s_[pos_] <= L' ' || s_[pos_] == 0xFEFF || s_[pos_] == 0xA0)) ++pos_;
            if (Peek() != L'/' || pos_ + 1 >= s_.size()) return;
            if (s_[pos_ + 1] == L'/') { while (pos_ < s_.size() && s_[pos_] != L'\n') ++pos_; }
            else if (s_[pos_ + 1] == L'*') { const size_t e = s_.find(L"*/", pos_ + 2); pos_ = e == s_.npos ? s_.size() : e + 2; }
            else return;
        }
    }
    bool Quoted() {
        const wchar_t q = s_[pos_];
        const size_t from = pos_++;
        for (; pos_ < s_.size(); ++pos_) {
            const wchar_t c = s_[pos_];
            if (c == q) { ++pos_; return true; }
            if (c == L'\\') ++pos_;
            else if (c == L'\n') break;
        }
        pos_ = from;
        return Fail(L"A closing quote is missing");
    }
    size_t Token() {
        const size_t from = pos_;
        while (pos_ < s_.size() && s_[pos_] > L' ' && !wcschr(L",:[]{}\"'/", s_[pos_])) ++pos_;
        return pos_ - from;
    }
    // A value that isn't a container, or the beginning of one.
    bool Begin(Node& n) {
        const wchar_t c = Peek();
        n.at = uint32_t(pos_);
        if (c == L'{' || c == L'[') { n.kind = c == L'{' ? Node::Object : Node::Array; ++pos_; return true; }
        if (c == L'"' || c == L'\'') { n.kind = Node::String; if (!Quoted()) return false; }
        else {
            const size_t len = Token();
            const std::wstring_view w = s_.substr(n.at, len);
            if (w == L"true" || w == L"false" || w == L"null" || w == L"undefined" || w == L"NaN" || w == L"Infinity" || w == L"-Infinity") n.kind = Node::Word;
            else if (len && (iswdigit(w[0]) || (len > 1 && wcschr(L"-+.", w[0]) && (iswdigit(w[1]) || w[1] == L'.')))) n.kind = Node::Number;
            else { pos_ = n.at; return Fail(!len ? L"A value is missing" : L"This isn't a value. Is it text without quotes?"); }
        }
        n.len = uint32_t(pos_ - n.at);
        return true;
    }
    void Close(uint32_t i) {
        Node& n = t_.nodes[i];
        n.after = uint32_t(t_.nodes.size());
        n.len = uint32_t(std::min(pos_, s_.size()) - n.at);
        if (n.kind != Node::Object || n.count < 2) return;
        // Names that come twice: sorted, so a file made to be slow can't be.
        std::vector<std::pair<std::wstring_view, uint32_t>> k;
        k.reserve(n.count);
        for (uint32_t c = i + 1; c < n.after; c = t_.nodes[c].after) k.push_back({s_.substr(t_.nodes[c].key, t_.nodes[c].keyLen), c});
        std::sort(k.begin(), k.end());
        for (size_t a = 1; a < k.size(); ++a) if (k[a].first == k[a - 1].first) t_.nodes[k[a].second].repeated = true;
    }
    // One value with everything in it.
    bool One(uint32_t up, int depth) {
        std::vector<Open> open;
        const bool ok = Values(open, up, depth);
        while (!open.empty()) { Close(open.back().node); open.pop_back(); }   // the end is missing, or something is wrong in there
        return ok;
    }
    bool Values(std::vector<Open>& open, uint32_t up, int depth) {
        for (;;) {   // a value is due
            Node n;
            n.up = open.empty() ? up : open.back().node;
            n.depth = uint16_t(depth + int(open.size()));
            if (!open.empty() && open.back().object) {
                n.key = uint32_t(pos_);
                if (Peek() == L'"' || Peek() == L'\'') { if (!Quoted()) return false; }
                else if (!Token()) return Fail(L"The name of a field is missing");
                n.keyLen = uint32_t(pos_ - n.key);
                Skip();
                if (Peek() != L':') return Fail(L"A colon is missing after the name");
                ++pos_;
                Skip();
            }
            if (t_.nodes.size() >= most_) return Fail(L"There are too many values to show the rest");
            if (!(t_.nodes.size() & 4095) && stop_()) return Fail(L"Stopped");
            if (!Begin(n)) return false;
            const uint32_t me = uint32_t(t_.nodes.size());
            n.after = me + 1;
            if (n.up != UINT32_MAX) ++t_.nodes[n.up].count;
            t_.nodes.push_back(n);
            if (n.Holds()) {
                if (open.size() >= 5000) return Fail(L"This is nested too deeply to show the rest");
                open.push_back({me, n.kind == Node::Object});
                Skip();
                if (Peek() != (n.kind == Node::Object ? L'}' : L']')) continue;
                ++pos_;
                Close(me);
                open.pop_back();
            }
            for (;;) {   // after a value
                if (open.empty()) return true;
                Skip();
                const wchar_t end = open.back().object ? L'}' : L']';
                if (Peek() == L',') { ++pos_; Skip(); if (Peek() != end) break; }
                if (Peek() != end) return Fail(pos_ >= s_.size() ? L"The end of the file is missing" : L"A comma is missing");
                ++pos_;
                Close(open.back().node);
                open.pop_back();
            }
        }
    }
    bool Lines() {
        t_.lines = true;
        Node root;
        root.kind = Node::Array;
        t_.nodes.push_back(root);
        const std::wstring_view all = s_;
        for (size_t from = 0; from < all.size();) {
            size_t end = all.find(L'\n', from);
            if (end == all.npos) end = all.size();
            s_ = all.substr(0, end);
            pos_ = from;
            Skip();
            if (pos_ < end) {
                const uint32_t me = uint32_t(t_.nodes.size()), at = uint32_t(pos_), had = t_.nodes[0].count;
                bool ok = One(0, 1);
                if (ok) { Skip(); ok = pos_ >= end; }
                if (stop_() || t_.nodes.size() >= most_) break;
                if (!ok) {   // this line only
                    t_.nodes.resize(me);
                    Node n;
                    n.up = 0; n.depth = 1; n.at = at; n.len = uint32_t(end - at); n.after = me + 1;
                    while (n.len && all[n.at + n.len - 1] <= L' ') --n.len;
                    t_.nodes.push_back(n);
                    t_.nodes[0].count = had + 1;
                    if (++bad_ > 1000) { t_.error.clear(); pos_ = from; Fail(L"These lines aren't JSON"); break; }
                    t_.error.clear();
                }
            }
            from = end + 1;
        }
        t_.nodes[0].after = uint32_t(t_.nodes.size());
        t_.nodes[0].len = uint32_t(all.size());
        return t_.error.empty();
    }
    int bad_ = 0;
};

std::wstring g_as, g_carry;
As g_asWhat = As::Cells;
unsigned g_asIn = 0;
uint32_t g_carryNode = UINT32_MAX;

} // namespace

bool Parse(std::wstring_view text, bool lines, Tree& out, const std::function<bool()>& stop, size_t most) {
    out = {};
    return Reader(text, out, stop, most).Run(lines);
}

std::wstring Plain(std::wstring_view w) {
    if (w.size() < 2 || (w[0] != L'"' && w[0] != L'\'')) return std::wstring(w);
    w = w.substr(1, w.size() - 2);
    std::wstring o;
    o.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i) {
        if (w[i] != L'\\' || i + 1 >= w.size()) { o += w[i]; continue; }
        const wchar_t c = w[++i];
        switch (c) {
        case L'n': o += L'\n'; break;
        case L't': o += L'\t'; break;
        case L'r': o += L'\r'; break;
        case L'b': o += L'\b'; break;
        case L'f': o += L'\f'; break;
        case L'u': {
            unsigned v = 0;
            size_t k = 0;
            for (; k < 4 && i + 1 + k < w.size() && iswxdigit(w[i + 1 + k]); ++k) { const wchar_t h = w[i + 1 + k]; v = v * 16 + unsigned(h <= L'9' ? h - L'0' : (h | 32) - L'a' + 10); }
            if (k == 4) { o += wchar_t(v); i += 4; } else o += L"\\u";
            break;
        }
        default: o += c;
        }
    }
    return o;
}

std::wstring PathOf(std::wstring_view text, const Tree& t, uint32_t node) {
    if (node >= t.nodes.size()) return {};
    std::vector<std::wstring> parts;
    size_t size = 1;
    for (uint32_t i = node; t.nodes[i].up != UINT32_MAX; i = t.nodes[i].up) {
        const Node& n = t.nodes[i];
        const uint32_t up = n.up;
        std::wstring p;
        if (t.nodes[up].kind == Node::Array) {
            size_t at = 0;
            for (uint32_t c = up + 1; c < i; c = t.nodes[c].after) ++at;
            p = L"[" + std::to_wstring(at) + L"]";
        } else {
            const std::wstring k = Plain(text.substr(n.key, n.keyLen));
            bool simple = !k.empty() && !iswdigit(k[0]);
            for (wchar_t c : k) simple = simple && (c == L'_' || c == L'$' || iswalnum(c));
            if (simple) p = L"." + k;
            else {
                p = L"[\"";
                for (wchar_t c : k) {
                    if (c == L'"' || c == L'\\') { p += L'\\'; p += c; }
                    else if (c == L'\n') p += L"\\n";
                    else if (c == L'\t') p += L"\\t";
                    else if (c < 32) p += Format(L"\\u%04x", unsigned(c));
                    else p += c;
                }
                p += L"\"]";
            }
        }
        size += p.size();
        parts.push_back(std::move(p));
    }
    std::wstring o = L"$";
    o.reserve(size);
    for (size_t i = parts.size(); i-- > 0;) o += parts[i];
    return o;
}

uint32_t At(const Tree& t, uint32_t offset) {
    // The last value that begins (with its name) at or before the place, then outwards until one reaches that far.
    const auto from = [](const Node& n) { return n.keyLen ? n.key : n.at; };
    auto it = std::upper_bound(t.nodes.begin(), t.nodes.end(), offset, [&](uint32_t o, const Node& n) { return o < from(n); });
    if (it == t.nodes.begin()) return t.nodes.empty() ? UINT32_MAX : 0;
    uint32_t i = uint32_t(it - t.nodes.begin()) - 1;
    while (t.nodes[i].up != UINT32_MAX && offset > t.nodes[i].at + t.nodes[i].len) i = t.nodes[i].up;
    return i;
}

bool IsLines(const std::wstring& e) { return e == L"jsonl" || e == L"ndjson"; }
bool IsJson(const std::wstring& e) {
    static const wchar_t* const all[] = {L"json", L"jsonc", L"json5", L"geojson", L"webmanifest", L"har", L"code-workspace", L"ipynb", L"jsonl", L"ndjson"};
    return std::any_of(std::begin(all), std::end(all), [&](const wchar_t* a) { return e == a; });
}
// PLUTO_TEST_JSON=text|tree: tests choose without changing the saved setting.
static int& TestTree() { static int on = [] { const wchar_t* e = _wgetenv(L"PLUTO_TEST_JSON"); return !e ? -1 : e[0] == L't' && e[1] == L'r'; }(); return on; }
bool TreeOn() { return TestTree() >= 0 ? TestTree() == 1 : CfgBool(L"json.tree", false); }
void SetTreeOn(bool on) { if (TestTree() >= 0) TestTree() = on; else CfgSetInt(L"json.tree", on); }
bool MatchTree(const FileInfo& f) { return !f.isDir && f.size && IsJson(f.ext) && (f.ext == L"ipynb" ? NotebookAs(f.path) == As::Tree : TreeOn()); }

As NotebookAs(const std::wstring& path) { return path == g_as ? g_asWhat : As::Cells; }
void SetNotebookAs(IHost& h, const std::wstring& path, As as) { g_as = path; g_asWhat = as; g_asIn = h.Session(); }
bool NotebookAnew(IHost& h, const std::wstring& path) {
    if (path != g_as || g_asWhat == As::Cells || g_asIn == h.Session()) return false;
    g_as.clear();
    return true;
}
void Carry(const std::wstring& path, uint32_t node) { g_carry = path; g_carryNode = node; }
uint32_t Carried(const std::wstring& path) {
    const uint32_t n = path == g_carry ? g_carryNode : UINT32_MAX;
    g_carry.clear();
    return n;
}

} // namespace glimpse::docs::json
