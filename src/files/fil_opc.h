// Pluto "files" module - Office Open XML packages: parts, relationships and colours, shared by the Word, Excel and PowerPoint readers.
#pragma once
#include "fil_doc.h"
#include "fil_zip.h"
#include <cmath>
#include <map>
#include <set>

namespace glimpse::fil::opc {

using doc::AppendText;
using doc::Attr;
using doc::Tag;
using doc::Xml;
inline constexpr uint32_t kNone = 0xFFFFFFFF;   // no colour of its own

inline std::wstring Wide(const std::string& s) { return Utf8ToWide(s.c_str(), s.size()); }
inline std::string_view Local(std::string_view q) { const size_t p = q.find(':'); return p == std::string_view::npos ? q : q.substr(p + 1); }
inline bool On(std::string_view attrs, const char* name, bool missing = false) { const auto v = Attr(attrs, name); return v.empty() ? missing : v != "0" && v != "false"; }
inline double Num(const std::string& s, double missing = 0) { return s.empty() ? missing : strtod(s.c_str(), nullptr); }

// r:id="rId5", whatever the prefix is called.
inline std::string RelId(std::string_view attrs, const char* name = "id") {
    if (auto v = Attr(attrs, std::string("r:") + name); !v.empty()) return v;
    const std::string want = std::string(":") + name + "=";
    const size_t p = attrs.find(want);
    if (p == std::string_view::npos) return {};
    const size_t s = attrs.find_last_of(" \t\r\n", p);
    return Attr(attrs, attrs.substr(s + 1, p + want.size() - 2 - s));
}

struct Rel { std::wstring target; bool outside = false; std::string type; };
using Rels = std::map<std::string, Rel>;

struct Package {
    zip::Archive z;
    std::function<bool()> stop;
    explicit Package(std::function<bool()> s) : stop(std::move(s)) {}
    bool Read(const std::wstring& name, std::string& out, size_t cap = 24u << 20, bool* cut = nullptr) {
        out.clear();
        const zip::Entry* e = z.Find(name.c_str());
        return e && z.Extract(*e, out, cap, cut) && !stop();
    }
    // Stop the ZIP stream at the first window. Extract alone would read the
    // entire compressed member even when asked for a few uncompressed rows.
    bool Prefix(const std::wstring& name, std::string& out, size_t bytes) {
        const auto* e = z.Find(name.c_str());
        // A second pass costs more than it saves on small sheets.
        if (!e || e->usize <= std::max<size_t>(bytes, 512u << 10) ||
            e->csize > (256ull << 20) || stop()) return false;
        out.clear();
        z.Stream(*e, [&](const char* p, size_t n) {
            out.append(p, std::min(n, bytes - out.size()));
            return out.size() < bytes;
        }, stop);
        return out.size() == bytes && !stop();
    }
    // The relationships of a part, their targets as names inside the package.
    Rels Links(const std::wstring& part) {
        Rels r;
        const size_t s = part.rfind(L'/');
        const std::wstring dir = s == std::wstring::npos ? L"" : part.substr(0, s + 1);
        std::string xml;
        if (!Read(dir + L"_rels/" + part.substr(dir.size()) + L".rels", xml)) return r;
        Xml x(xml);
        Tag t;
        std::string_view text;
        for (int k; (k = x.Next(t, text)) != 0;) {
            if (k != 1 || t.close || Local(t.qname) != "Relationship") continue;
            Rel l;
            l.outside = Attr(t.attrs, "TargetMode") == "External";
            std::wstring to = Wide(Attr(t.attrs, "Target"));
            if (!l.outside) {
                if (!to.empty() && to[0] == L'/') to.erase(0, 1);
                else {
                    std::wstring base = dir;
                    while (to.starts_with(L"../")) {
                        to.erase(0, 3);
                        const size_t p = base.size() > 1 ? base.rfind(L'/', base.size() - 2) : std::wstring::npos;
                        base.resize(p == std::wstring::npos ? 0 : p + 1);
                    }
                    to = base + to;
                }
            }
            l.target = std::move(to);
            const auto type = Attr(t.attrs, "Type");
            l.type = type.substr(type.rfind('/') + 1);
            r.emplace(Attr(t.attrs, "Id"), std::move(l));
        }
        return r;
    }
};

inline uint32_t Tint(uint32_t rgb, double t) {   // lighter or darker, in HSL as Excel does
    if (t == 0) return rgb;
    double r = (rgb >> 16 & 255) / 255.0, g = (rgb >> 8 & 255) / 255.0, b = (rgb & 255) / 255.0;
    const double hi = std::max({r, g, b}), lo = std::min({r, g, b}), d = hi - lo;
    double h = 0, s = 0, l = (hi + lo) / 2;
    if (d > 0) {
        s = l > 0.5 ? d / (2 - hi - lo) : d / (hi + lo);
        h = hi == r ? (g - b) / d + (g < b ? 6 : 0) : hi == g ? (b - r) / d + 2 : (r - g) / d + 4;
        h /= 6;
    }
    l = std::clamp(t < 0 ? l * (1 + t) : l * (1 - t) + t, 0.0, 1.0);
    const double q = l < 0.5 ? l * (1 + s) : l + s - l * s, p = 2 * l - q;
    auto ch = [&](double x) {
        if (x < 0) x += 1;
        if (x > 1) x -= 1;
        const double v = x < 1 / 6.0 ? p + (q - p) * 6 * x : x < 0.5 ? q : x < 2 / 3.0 ? p + (q - p) * (2 / 3.0 - x) * 6 : p;
        return uint32_t(std::lround(std::clamp(v, 0.0, 1.0) * 255));
    };
    return ch(h + 1 / 3.0) << 16 | ch(h) << 8 | ch(h - 1 / 3.0);
}

// ---------------------------------------------------------------- a part as a tree
// Nodes only point into the text, which the tree owns. Names come without their prefix.
class Tree {
public:
    struct Node { std::string_view name, attrs, text; uint32_t kid = 0, next = 0; bool raw = false; };
    static constexpr size_t kNodes = 4000000, kDepth = 256;

    explicit Tree(std::string&& xml) : xml_(std::move(xml)) {
        nodes_.reserve(std::min(kNodes, xml_.size() / 24 + 16));
        nodes_.push_back({});
        std::vector<std::pair<uint32_t, uint32_t>> open{{0, 0}};   // node, its last child
        Xml x(xml_);
        Tag t;
        std::string_view text;
        size_t deep = 0;   // elements below kDepth are left out
        for (int k; (k = x.Next(t, text)) != 0 && nodes_.size() < kNodes;) {
            if (k == 1 && t.close) { if (deep) --deep; else if (open.size() > 1) open.pop_back(); continue; }
            if (deep || (k == 1 && open.size() >= kDepth)) { if (k == 1 && !t.self) ++deep; continue; }
            const uint32_t n = uint32_t(nodes_.size());
            Node d;
            if (k == 1) { d.name = Local(t.qname); d.attrs = t.attrs; } else { d.text = text; d.raw = k == 3; }
            nodes_.push_back(d);
            auto& [parent, last] = open.back();
            (last ? nodes_[last].next : nodes_[parent].kid) = n;
            last = n;
            if (k == 1 && !t.self) open.push_back({n, 0});
        }
    }
    Tree(const Tree&) = delete;
    Tree& operator=(const Tree&) = delete;

    const Node& operator[](uint32_t n) const { return nodes_[n]; }
    std::string_view Name(uint32_t n) const { return nodes_[n].name; }
    // The first child called so; 0 = there is none, and a question about node 0's children finds nothing below the root's.
    uint32_t Kid(uint32_t n, std::string_view name) const {
        if (!n) return 0;
        for (uint32_t k = nodes_[n].kid; k; k = nodes_[k].next) if (nodes_[k].name == name) return k;
        return 0;
    }
    uint32_t Path(uint32_t n, std::initializer_list<std::string_view> names) const { for (auto s : names) n = Kid(n, s); return n; }
    uint32_t Root() const { for (uint32_t k = nodes_[0].kid; k; k = nodes_[k].next) if (!nodes_[k].name.empty()) return k; return 0; }
    std::string At(uint32_t n, std::string_view attr) const { return n ? Attr(nodes_[n].attrs, attr) : std::string(); }
    std::string Val(uint32_t n, std::string_view kid) const { return At(Kid(n, kid), "w:val"); }
    // Any descendant, in document order.
    uint32_t Find(uint32_t n, std::string_view name) const {
        if (!n) return 0;
        for (uint32_t k = nodes_[n].kid; k; k = nodes_[k].next) {
            if (nodes_[k].name == name) return k;
            if (const uint32_t f = Find(k, name)) return f;
        }
        return 0;
    }
    void Words(uint32_t n, std::string& out) const {
        for (uint32_t k = nodes_[n].kid; k; k = nodes_[k].next) {
            if (!nodes_[k].name.empty()) Words(k, out);
            else if (nodes_[k].raw) out.append(nodes_[k].text);
            else AppendText(out, nodes_[k].text);
        }
    }

private:
    std::string xml_;
    std::vector<Node> nodes_;
};

} // namespace glimpse::fil::opc
