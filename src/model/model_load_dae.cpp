// Pluto "model" module - COLLADA (.dae): the geometry of its scene with materials, textures, instanced nodes, skins and
// morphs in the pose the file starts with. Only this file is read, apart from the pictures it names: links into other
// documents and to the internet are left alone. Movement is not played. Anything that isn't COLLADA, or has no triangles,
// goes on to the XML view.
#include "model/model_build.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <string_view>
#include <unordered_map>

namespace glimpse::model {

namespace {
using View = std::string_view;
bool Blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
View Trim(View v) { while (!v.empty() && Blank(v.front())) v.remove_prefix(1); while (!v.empty() && Blank(v.back())) v.remove_suffix(1); return v; }

// ---------------------------------------------------------------- the document: elements with views into the text
struct El { View name, attrs, text; uint32_t child = 0, next = 0; };   // 0 = none (0 is the root's own parent)

std::string Decode(View v) {
    std::string o;
    o.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] != '&') { o += v[i]; continue; }
        const size_t e = v.find(';', i);
        if (e == View::npos || e - i > 10) { o += '&'; continue; }
        const View n = v.substr(i + 1, e - i - 1);
        if (n == "amp") o += '&'; else if (n == "lt") o += '<'; else if (n == "gt") o += '>'; else if (n == "quot") o += '"'; else if (n == "apos") o += '\'';
        else if (n.size() > 1 && n[0] == '#') {
            const std::string s(n.substr(n[1] == 'x' ? 2 : 1));
            const uint32_t c = strtoul(s.c_str(), nullptr, n[1] == 'x' ? 16 : 10);
            if (c < 0x80) o += char(c);
            else if (c < 0x800) { o += char(0xC0 | c >> 6); o += char(0x80 | (c & 63)); }
            else if (c < 0x10000) { o += char(0xE0 | c >> 12); o += char(0x80 | (c >> 6 & 63)); o += char(0x80 | (c & 63)); }
            else { o += char(0xF0 | (c >> 18 & 7)); o += char(0x80 | (c >> 12 & 63)); o += char(0x80 | (c >> 6 & 63)); o += char(0x80 | (c & 63)); }
        } else { o += '&'; continue; }
        i = e;
    }
    return o;
}

class Doc {
public:
    std::vector<El> els;
    std::unordered_map<std::string, uint32_t> ids;

    bool Read(View s, std::wstring& err, const LoadCtx& ctx) {
        els.resize(1);
        std::vector<uint32_t> open, last{0};   // last: the latest child per level
        const char *p = s.data(), *end = p + s.size();
        size_t steps = 0;
        while (p < end) {
            const char* lt = static_cast<const char*>(std::memchr(p, '<', size_t(end - p)));
            if (!lt) break;
            p = lt + 1;
            if (p >= end) break;
            if (!(++steps & 0xFFF)) { if (ctx.Cancelled()) { err = L"cancelled"; return false; } ctx.Progress(.4f * float(p - s.data()) / float(s.size())); }
            auto past = [&](const char* mark) { const size_t l = std::strlen(mark); const View rest(p, size_t(end - p)); const size_t k = rest.find(mark); p = k == View::npos ? end : p + k + l; };
            if (*p == '?') { past("?>"); continue; }
            if (*p == '!') { if (end - p > 3 && p[1] == '-' && p[2] == '-') past("-->"); else if (end - p > 8 && !std::memcmp(p, "![CDATA[", 8)) past("]]>"); else past(">"); continue; }
            if (*p == '/') { past(">"); if (!open.empty()) { open.pop_back(); last.pop_back(); } continue; }
            const char* n0 = p;
            while (p < end && !Blank(*p) && *p != '>' && *p != '/') ++p;
            El e;
            e.name = View(n0, size_t(p - n0));
            if (const size_t c = e.name.find(':'); c != View::npos) e.name.remove_prefix(c + 1);
            const char* a0 = p;
            char quote = 0;
            while (p < end && (quote || *p != '>')) { if (quote) { if (*p == quote) quote = 0; } else if (*p == '"' || *p == '\'') quote = *p; ++p; }
            if (p >= end) break;
            const bool closed = p > a0 && p[-1] == '/';
            e.attrs = View(a0, size_t(p - a0) - closed);
            ++p;
            if (!closed) { const char* t = static_cast<const char*>(std::memchr(p, '<', size_t(end - p))); e.text = View(p, size_t((t ? t : end) - p)); }
            if (els.size() >= 6'000'000 || open.size() > 400) { err = L"the COLLADA file is too large or too deep"; return false; }
            const uint32_t i = uint32_t(els.size());
            if (els.size() == 1 && e.name != "COLLADA") { err = L"not a COLLADA document"; return false; }
            els.push_back(e);
            const uint32_t parent = open.empty() ? 0 : open.back();
            if (last.back()) els[last.back()].next = i; else els[parent].child = i;
            last.back() = i;
            if (const std::string id = Attr(i, "id"); !id.empty()) ids.emplace(id, i);
            if (!closed) { open.push_back(i); last.push_back(0); }
        }
        if (els.size() < 2) { err = L"not a COLLADA document"; return false; }
        return true;
    }
    View Raw(uint32_t i, View name) const {
        const View a = els[i].attrs;
        size_t p = 0;
        while (p < a.size()) {
            while (p < a.size() && Blank(a[p])) ++p;
            const size_t n0 = p;
            while (p < a.size() && a[p] != '=' && !Blank(a[p])) ++p;
            const View n = a.substr(n0, p - n0);
            while (p < a.size() && a[p] != '"' && a[p] != '\'') ++p;
            if (p >= a.size()) break;
            const size_t e = a.find(a[p], p + 1);
            if (e == View::npos) break;
            if (n == name) return a.substr(p + 1, e - p - 1);
            p = e + 1;
        }
        return {};
    }
    std::string Attr(uint32_t i, View name) const { return Decode(Raw(i, name)); }
    int Int(uint32_t i, View name, int fallback = 0) const { const std::string s(Raw(i, name)); return s.empty() ? fallback : atoi(s.c_str()); }
    uint32_t Child(uint32_t i, View name) const { for (uint32_t c = els[i].child; c; c = els[c].next) if (els[c].name == name) return c; return 0; }
    uint32_t Path(uint32_t i, std::initializer_list<View> names) const { for (View n : names) if (i) i = Child(i, n); return i; }
    template <class F> void Each(uint32_t i, View name, F&& f) const { for (uint32_t c = els[i].child; c; c = els[c].next) if (name.empty() || els[c].name == name) f(c); }
    // "#id" inside this document, 0 for anything else.
    uint32_t Link(const std::string& url) const { if (url.size() < 2 || url[0] != '#') return 0; auto it = ids.find(url.substr(1)); return it == ids.end() ? 0 : it->second; }
    std::string Text(uint32_t i) const { return i ? Decode(Trim(els[i].text)) : std::string(); }
};

std::vector<float> Floats(View t, size_t most = size_t(1) << 29) {
    std::vector<float> o;
    std::string dots;                             // "0,5 1,25": written on a PC with decimal commas
    if (t.find(',') != View::npos && t.find('.') == View::npos) { dots = t; std::replace(dots.begin(), dots.end(), ',', '.'); t = dots; }
    const char *p = t.data(), *e = p + t.size();
    while (o.size() < most) {
        while (p < e && Blank(*p)) ++p;
        if (p >= e) break;
        float v = 0;
        const char* q = ParseFloat(p, e, v);
        if (q == p) ++q;
        p = q;
        o.push_back(v);
    }
    return o;
}
struct Ints {   // one whole number after the other
    const char *p, *e;
    explicit Ints(View t) : p(t.data()), e(t.data() + t.size()) {}
    bool Next(int64_t& v) {
        while (p < e && Blank(*p)) ++p;
        if (p >= e) return false;
        const bool neg = *p == '-';
        if (neg || *p == '+') ++p;
        v = 0;
        const char* d = p;
        while (p < e && unsigned(*p - '0') < 10) { if (v < (int64_t(1) << 40)) v = v * 10 + (*p - '0'); ++p; }
        if (p == d) { while (p < e && !Blank(*p)) ++p; v = -1; return true; }
        if (neg) v = -v;
        return true;
    }
};

// ---------------------------------------------------------------- places
struct M4 {   // column vectors, last row 0 0 0 1
    double m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    static M4 Of(const std::vector<float>& f, size_t at = 0) { M4 r; if (f.size() >= at + 12) for (int i = 0; i < 12; ++i) r.m[i / 4][i % 4] = f[at + size_t(i)]; return r; }
    M4 operator*(const M4& b) const {
        M4 r;
        for (int i = 0; i < 3; ++i) for (int j = 0; j < 4; ++j) r.m[i][j] = m[i][0] * b.m[0][j] + m[i][1] * b.m[1][j] + m[i][2] * b.m[2][j] + (j == 3 ? m[i][3] : 0);
        return r;
    }
    double Det() const {
        return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    }
    void Apply(const float* v, float* o) const { double r[3]; for (int i = 0; i < 3; ++i) r[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2] + m[i][3]; for (int i = 0; i < 3; ++i) o[i] = float(r[i]); }
    // Directions of a surface: the cofactors, which also keep them right under uneven scale.
    void Normal(const float* v, float* o) const {
        double r[3];
        for (int i = 0; i < 3; ++i) {
            const int a = (i + 1) % 3, b = (i + 2) % 3;
            r[i] = 0;
            for (int j = 0; j < 3; ++j) { const int c = (j + 1) % 3, d = (j + 2) % 3; r[i] += (m[a][c] * m[b][d] - m[a][d] * m[b][c]) * v[j]; }
        }
        const double s = Det() < 0 ? -1 : 1, l = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        for (int i = 0; i < 3; ++i) o[i] = l > 0 ? float(r[i] * s / l) : 0.f;
    }
};

// A mesh in its own space, ready to be placed as often as the scene wants it.
struct Geometry {
    MeshIn mesh;                                  // mat: index into symbols
    std::vector<std::string> symbols;             // material names, bound where the mesh is used
    uint64_t lines = 0;
};

class Reader {
public:
    Reader(const Doc& d, Scene& s, const LoadCtx& ctx) : d_(d), s_(s), ctx_(ctx), b_(s) {}

    bool Run(std::wstring& err) {
        const uint32_t root = d_.els[0].child, asset = d_.Child(root, "asset");
        std::string up = d_.Text(d_.Child(asset, "up_axis"));
        const uint32_t unit = d_.Child(asset, "unit");
        if (up == "Z_UP") { turn_ = M4::Of({1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0}); s_.upAxis = L"Z up"; }
        else if (up == "X_UP") { turn_ = M4::Of({0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0}); s_.upAxis = L"X up"; }
        else s_.upAxis = up.empty() ? L"" : L"Y up";
        if (const std::string v = unit ? d_.Attr(unit, "meter") : ""; !v.empty()) {
            const double m = atof(v.c_str());
            if (const wchar_t* n = UnitName(m)) s_.units = n;
            else if (m > 0) s_.units = Format(L"× %g m", m);
        } else if (asset) s_.units = L"metres";   // what the format says when the file doesn't
        for (uint32_t c = d_.els[asset].child; c; c = d_.els[c].next)
            if (d_.els[c].name == "contributor" && s_.creator.empty()) s_.creator = Utf8ToWide(d_.Text(d_.Child(c, "authoring_tool")).c_str());
        const std::string version = d_.Attr(root, "version");
        s_.format = L"COLLADA" + (version.empty() ? L"" : L" " + Utf8ToWide(version.c_str()));

        uint32_t scene = d_.Path(root, {"scene", "instance_visual_scene"});
        scene = scene ? d_.Link(d_.Attr(scene, "url")) : 0;
        if (!scene) scene = d_.Path(root, {"library_visual_scenes", "visual_scene"});
        if (scene) {
            Place(scene, turn_, 0);                // where every joint stands
            visits_ = 0;
            if (!Draw(scene, turn_, 0)) { err = err_; return false; }
        }
        if (!drawn_ && !skeleton_) {               // a library without a scene
            for (uint32_t l = d_.els[root].child; l; l = d_.els[l].next) {
                if (d_.els[l].name != "library_geometries") continue;
                for (uint32_t g = d_.els[l].child; g; g = d_.els[g].next) if (!Use(g, 0, 0, turn_)) { err = err_; return false; }
            }
        }
        if (!b_.Finish(err)) { if (outside_) err = L"its meshes are in other files"; return false; }
        if (outside_) s_.info.push_back({L"In other files", Some(outside_, L"part") + L" of the scene, not loaded"});
        if (lines_) s_.info.push_back({L"Not shown", Some(lines_, L"line")});
        if (b_.skipped) s_.info.push_back({L"Left out", Some(b_.skipped, L"triangle") + L" with corners that aren't in the file"});
        for (uint32_t l = d_.els[root].child; l; l = d_.els[l].next)
            if (d_.els[l].name == "library_animations" && d_.els[l].child) { s_.info.push_back({L"Animation", L"In the file. Pluto shows the start"}); break; }
        return true;
    }

private:
    const Doc& d_;
    Scene& s_;
    const LoadCtx& ctx_;
    MeshBuilder b_;
    M4 turn_;
    std::wstring err_;
    std::unordered_map<uint32_t, std::vector<float>> sources_;
    std::unordered_map<uint32_t, int> dims_, materials_;
    std::unordered_map<uint32_t, std::shared_ptr<Geometry>> geometry_;
    std::unordered_map<uint32_t, M4> places_;
    std::unordered_map<std::string, uint32_t> bySid_;
    uint64_t outside_ = 0, lines_ = 0;
    size_t visits_ = 0, drawn_ = 0;
    uint32_t user_ = 0;                           // the node that is being drawn
    bool skeleton_ = false;

    bool Stop() { if (!ctx_.Cancelled()) return false; err_ = L"cancelled"; return true; }

    // ---- numbers of a <source>, one after the other without gaps; dims: how many per entry
    const std::vector<float>& Source(uint32_t src, int& dims) {
        auto it = sources_.find(src);
        if (it != sources_.end()) { dims = dims_[src]; return it->second; }
        std::vector<float> out;
        dims = 0;
        const uint32_t acc = d_.Path(src, {"technique_common", "accessor"});
        uint32_t arr = acc ? d_.Link(d_.Attr(acc, "source")) : 0;
        if (!arr) arr = d_.Child(src, "float_array");
        if (arr && d_.els[arr].name == "float_array") {
            std::vector<float> all = Floats(d_.els[arr].text);
            std::vector<int> pick;                 // parameters without a name are skipped
            int n = 0, unnamed = 0;
            if (acc) d_.Each(acc, "param", [&](uint32_t p) { if (!d_.Raw(p, "name").empty()) pick.push_back(n); else ++unnamed; ++n; });
            const int stride = std::max(1, acc ? d_.Int(acc, "stride", std::max(1, n)) : 3);
            const size_t offset = size_t(std::max(0, acc ? d_.Int(acc, "offset") : 0));
            if (pick.empty()) { pick.clear(); for (int k = 0; k < std::min(stride, 16); ++k) pick.push_back(k); }
            if (acc && n == 1 && stride == 16) { pick.clear(); for (int k = 0; k < 16; ++k) pick.push_back(k); }   // float4x4
            size_t count = all.size() > offset ? (all.size() - offset + size_t(stride) - size_t(pick.back()) - 1) / size_t(stride) : 0;
            if (acc) if (const int c = d_.Int(acc, "count", -1); c >= 0) count = std::min(count, size_t(c));
            dims = int(pick.size());
            if (dims == stride && !offset) { all.resize(count * size_t(stride)); out = std::move(all); }
            else {
                out.reserve(count * pick.size());
                for (size_t i = 0; i < count; ++i) for (int k : pick) out.push_back(all[offset + i * size_t(stride) + size_t(k)]);
            }
        }
        dims_[src] = dims;
        return sources_[src] = std::move(out);
    }
    std::vector<std::string> Names(uint32_t src) const {
        std::vector<std::string> o;
        uint32_t arr = d_.Child(src, "Name_array");
        if (!arr) arr = d_.Child(src, "IDREF_array");
        if (!arr) return o;
        View t = d_.els[arr].text;
        for (size_t i = 0; i < t.size();) {
            while (i < t.size() && Blank(t[i])) ++i;
            const size_t a = i;
            while (i < t.size() && !Blank(t[i])) ++i;
            if (i > a) o.push_back(Decode(t.substr(a, i - a)));
        }
        return o;
    }

    // ---- <geometry> with its triangles, whatever they are called there
    std::shared_ptr<Geometry> Load(uint32_t geo) {
        auto& slot = geometry_[geo];
        if (slot) return slot;
        auto g = std::make_shared<Geometry>();
        slot = g;
        const uint32_t mesh = d_.Child(geo, "mesh");
        if (!mesh) return g;
        MeshIn& m = g->mesh;
        uint32_t posSrc = 0;
        std::map<uint32_t, uint32_t> uvBase, nBase;   // where a source begins in the mesh's own lists
        for (uint32_t prim = d_.els[mesh].child; prim; prim = d_.els[prim].next) {
            const View kind = d_.els[prim].name;
            if (kind == "lines" || kind == "linestrips") { g->lines += uint64_t(std::max(0, d_.Int(prim, "count"))); continue; }
            const bool list = kind == "polylist", polys = kind == "polygons", tris = kind == "triangles", fans = kind == "trifans", strips = kind == "tristrips";
            if (!list && !polys && !tris && !fans && !strips) continue;
            struct In { uint32_t src = 0; int offset = 0, set = 0; };
            In pos, nrm, col, uv;
            bool haveUv = false;
            int stride = 1;
            auto input = [&](uint32_t e, int offset, auto&& self) -> void {
                const std::string sem = d_.Attr(e, "semantic");
                // A mesh has one <vertices>. Its id isn't always unique in the file.
                const uint32_t own = sem == "VERTEX" ? d_.Child(mesh, "vertices") : 0, src = own ? own : d_.Link(d_.Attr(e, "source"));
                const int set = d_.Int(e, "set");
                if (!src) return;
                if (sem == "VERTEX") { d_.Each(src, "input", [&](uint32_t v) { self(v, offset, self); }); return; }
                if (sem == "POSITION") pos = {src, offset, set};
                else if (sem == "NORMAL" && !nrm.src) nrm = {src, offset, set};
                else if (sem == "COLOR" && !col.src) col = {src, offset, set};
                else if (sem == "TEXCOORD" && (!haveUv || set < uv.set)) { uv = {src, offset, set}; haveUv = true; }
            };
            d_.Each(prim, "input", [&](uint32_t e) { const int o = std::clamp(d_.Int(e, "offset"), 0, 63); stride = std::max(stride, o + 1); input(e, o, input); });
            if (!pos.src) continue;
            int dims = 0;
            if (!posSrc) {
                const auto& p = Source(pos.src, dims);
                if (dims < 2) continue;
                posSrc = pos.src;
                m.p.reserve(p.size() / size_t(dims) * 3);
                for (size_t i = 0; i + size_t(dims) <= p.size(); i += size_t(dims)) { m.p.push_back(p[i]); m.p.push_back(p[i + 1]); m.p.push_back(dims > 2 ? p[i + 2] : 0.f); }
            } else if (pos.src != posSrc) continue;   // the format allows one list of corners per mesh
            uint32_t uvAt = 0, nAt = 0;
            if (haveUv) {
                auto [it, fresh] = uvBase.try_emplace(uv.src, uint32_t(m.uv.size() / 2));
                const auto& t = Source(uv.src, dims);
                if (fresh && dims >= 2) for (size_t i = 0; i + size_t(dims) <= t.size(); i += size_t(dims)) { m.uv.push_back(t[i]); m.uv.push_back(1 - t[i + 1]); }
                haveUv = dims >= 2;
                uvAt = it->second;
            }
            if (nrm.src) {
                auto [it, fresh] = nBase.try_emplace(nrm.src, uint32_t(m.n.size() / 3));
                const auto& t = Source(nrm.src, dims);
                if (fresh && dims == 3) m.n.insert(m.n.end(), t.begin(), t.end());
                if (dims != 3) nrm.src = 0;
                nAt = it->second;
            }
            int colDims = 0;
            const std::vector<float>* colors = col.src ? &Source(col.src, colDims) : nullptr;
            if (colDims < 3) colors = nullptr;
            const int symbol = int(g->symbols.size());
            g->symbols.push_back(d_.Attr(prim, "material"));

            std::vector<int64_t> idx;              // the corners of one run, stride numbers each
            std::vector<int> ring;
            auto emit = [&](size_t a, size_t b, size_t c) {   // corner numbers inside idx
                const size_t before = m.Triangles();
                for (size_t k : {a, b, c}) {
                    const int64_t* q = &idx[k * size_t(stride)];
                    auto at = [&](int offset, uint32_t base) { const int64_t v = q[offset]; return v < 0 || v > 0x7FFFFFFF ? kNone : uint32_t(v) + base; };
                    m.tri.push_back(at(pos.offset, 0));
                    if (haveUv) { m.triUv.resize(before * 3, kNone); }
                    if (nrm.src) { m.triN.resize(before * 3, kNone); }
                    if (colors) m.triCol.resize(before * 3, 0xFFFFFFFFu);
                }
                for (size_t k : {a, b, c}) {
                    const int64_t* q = &idx[k * size_t(stride)];
                    auto at = [&](int offset, uint32_t base) { const int64_t v = q[offset]; return v < 0 || v > 0x7FFFFFFF ? kNone : uint32_t(v) + base; };
                    if (haveUv) m.triUv.push_back(at(uv.offset, uvAt));
                    if (nrm.src) m.triN.push_back(at(nrm.offset, nAt));
                    if (colors) {
                        const size_t c0 = size_t(std::max<int64_t>(0, q[col.offset])) * size_t(colDims);
                        m.triCol.push_back(c0 + 3 <= colors->size() ? PackColor((*colors)[c0], (*colors)[c0 + 1], (*colors)[c0 + 2], 1.f) : 0xFFFFFFFFu);
                    }
                }
                m.mat.push_back(symbol);
            };
            auto polygon = [&] {
                const size_t n = idx.size() / size_t(stride);
                if (n < 3) return;
                if (n == 3) { emit(0, 1, 2); return; }
                ring.clear();
                for (size_t k = 0; k < n; ++k) { const int64_t v = idx[k * size_t(stride) + size_t(pos.offset)]; if (v < 0 || size_t(v) >= m.p.size() / 3) { b_.skipped += n - 2; return; } ring.push_back(int(v)); }
                ForEachTriangle(m.p, ring, [&](int a, int b, int c) { emit(size_t(a), size_t(b), size_t(c)); });
            };
            size_t steps = 0;
            auto runs = [&](uint32_t p) {
                Ints in(d_.els[p].text);
                int64_t v = 0;
                if (tris) {
                    for (;;) {
                        idx.clear();
                        while (idx.size() < size_t(stride) * 3 && in.Next(v)) idx.push_back(v);
                        if (idx.size() < size_t(stride) * 3) break;
                        emit(0, 1, 2);
                        if (!(++steps & 0x3FFF) && ctx_.Cancelled()) return;
                    }
                    return;
                }
                idx.clear();
                while (in.Next(v)) idx.push_back(v);
                const size_t n = idx.size() / size_t(stride);
                if (polys) polygon();
                else for (size_t k = 0; k + 2 < n; ++k) { if (fans) emit(0, k + 1, k + 2); else if (k & 1) emit(k + 1, k, k + 2); else emit(k, k + 1, k + 2); }
            };
            if (list) {
                const uint32_t vc = d_.Child(prim, "vcount"), p = d_.Child(prim, "p");
                if (!vc || !p) continue;
                Ints counts(d_.els[vc].text), in(d_.els[p].text);
                int64_t n = 0, v = 0;
                while (counts.Next(n)) {
                    if (n < 0 || n > 1'000'000) break;
                    idx.clear();
                    while (idx.size() < size_t(n) * size_t(stride) && in.Next(v)) idx.push_back(v);
                    if (idx.size() < size_t(n) * size_t(stride)) break;
                    polygon();
                    if (!(++steps & 0x3FFF) && ctx_.Cancelled()) break;
                }
            } else {
                d_.Each(prim, "p", runs);
                if (polys) d_.Each(prim, "ph", [&](uint32_t ph) { if (const uint32_t p = d_.Child(ph, "p")) runs(p); });   // holes stay filled
            }
        }
        if (!m.triUv.empty()) m.triUv.resize(m.tri.size(), kNone);
        if (!m.triN.empty()) m.triN.resize(m.tri.size(), kNone);
        if (!m.triCol.empty()) m.triCol.resize(m.tri.size(), 0xFFFFFFFFu);
        return g;
    }

    // ---- materials
    int MaterialOf(uint32_t mat) {
        if (!mat) return -1;
        auto [it, fresh] = materials_.try_emplace(mat, -1);
        if (!fresh) return it->second;
        Material m;
        std::string name = d_.Attr(mat, "name");
        m.name = Utf8ToWide((name.empty() ? d_.Attr(mat, "id") : name).c_str());
        uint32_t fx = d_.Child(mat, "instance_effect");
        fx = fx ? d_.Link(d_.Attr(fx, "url")) : 0;
        const uint32_t prof = fx ? d_.Child(fx, "profile_COMMON") : 0, tech = prof ? d_.Child(prof, "technique") : 0;
        std::map<std::string, uint32_t> params;
        for (uint32_t at : {fx, prof, tech}) if (at) d_.Each(at, "newparam", [&](uint32_t p) { params[d_.Attr(p, "sid")] = p; });
        uint32_t shade = 0;
        if (tech) for (uint32_t c = d_.els[tech].child; c && !shade; c = d_.els[c].next) { const View n = d_.els[c].name; if (n == "phong" || n == "lambert" || n == "blinn" || n == "constant") shade = c; }
        const bool flat = shade && d_.els[shade].name == "constant";
        auto value = [&](uint32_t e, float* v, int n) {
            uint32_t f = 0;
            if (!e) return false;
            if (n == 1) f = d_.Child(e, "float"); else f = d_.Child(e, "color");
            if (!f) if (const uint32_t p = d_.Child(e, "param")) if (auto q = params.find(d_.Attr(p, "ref")); q != params.end()) f = d_.els[q->second].child;
            if (!f) return false;
            const std::vector<float> t = Floats(d_.els[f].text, 4);
            if (t.empty()) return false;
            for (int k = 0; k < n && size_t(k) < t.size(); ++k) v[k] = t[size_t(k)];
            return true;
        };
        auto texture = [&](uint32_t e, int size) {
            const uint32_t t = e ? d_.Child(e, "texture") : 0;
            if (!t) return -1;
            std::string sid = d_.Attr(t, "texture");
            uint32_t img = 0;
            for (int hop = 0; hop < 4; ++hop) {   // sampler -> surface -> image, or the image itself
                auto p = params.find(sid);
                if (p == params.end()) break;
                if (const uint32_t sm = d_.Child(p->second, "sampler2D")) {
                    if (const uint32_t ii = d_.Child(sm, "instance_image")) { img = d_.Link(d_.Attr(ii, "url")); break; }
                    sid = d_.Text(d_.Child(sm, "source"));
                } else if (const uint32_t sf = d_.Child(p->second, "surface")) { sid = d_.Text(d_.Child(sf, "init_from")); break; }
                else break;
            }
            if (!img) img = d_.Link("#" + sid);
            if (!img || d_.els[img].name != "image") return -1;
            const uint32_t from = d_.Child(img, "init_from");
            std::string ref = d_.Text(from);
            if (ref.empty() && from) ref = d_.Text(d_.Child(from, "ref"));
            return AddTexture(s_, Path(ref), size);
        };
        if (shade) {
            const uint32_t diffuse = d_.Child(shade, "diffuse"), glow = d_.Child(shade, "emission"), spec = d_.Child(shade, "specular"), clear = d_.Child(shade, "transparent");
            float c[4] = {.7f, .7f, .7f, 1}, e[4] = {0, 0, 0, 1};
            if (value(diffuse, c, 4)) for (int k = 0; k < 3; ++k) m.base[k] = SrgbToLinear(c[k]);
            if ((m.map[kTexBase].tex = texture(diffuse, 2048)) >= 0) m.base[0] = m.base[1] = m.base[2] = 1;
            if (value(glow, e, 4)) for (int k = 0; k < 3; ++k) m.emissive[k] = SrgbToLinear(e[k]);
            const int gt = texture(glow, 1024);
            if (flat && gt >= 0 && m.tex() < 0) { m.map[kTexBase].tex = gt; m.base[0] = m.base[1] = m.base[2] = 1; for (float& k : m.emissive) k = 0; }
            else if (gt >= 0) { m.map[kTexEmissive].tex = gt; for (float& k : m.emissive) k = 1; }
            else if (flat) { for (int k = 0; k < 3; ++k) { m.base[k] = std::max(m.base[k] * (diffuse ? 1.f : 0.f), m.emissive[k]); m.emissive[k] = 0; } }
            m.unlit = flat;
            float shine = 0, sp[4] = {0, 0, 0, 1};
            value(d_.Child(shade, "shininess"), &shine, 1);
            const bool gloss = (value(spec, sp, 4) && sp[0] + sp[1] + sp[2] > 0.02f) || texture(spec, 512) >= 0;
            if (shine > 0 && shine <= 1) shine *= 128;   // some exporters write 0..1
            m.roughness = gloss && std::isfinite(shine) ? std::clamp(std::sqrt(2.f / (std::max(shine, 0.f) + 2.f)), 0.12f, 1.f) : 0.9f;
            // ---- how clear it is: two ways to say it, and exporters that mean "solid" when the numbers say invisible
            float t[4] = {1, 1, 1, 1}, amount = 1, a = 1;
            const bool haveT = value(clear, t, 4), haveA = value(d_.Child(shade, "transparency"), &amount, 1);
            const std::string how = clear ? d_.Attr(clear, "opaque") : "";
            const int cut = texture(clear, 2048);
            if (how == "RGB_ZERO") a = haveT ? 1 - (t[0] * .2126f + t[1] * .7152f + t[2] * .0722f) * amount : 1;
            else if (haveT || (haveA && !clear)) a = t[3] * amount;
            if (!(a > 0.001f) || !(a < 0.999f)) a = 1;
            if (cut >= 0) {
                if (cut != m.tex() && m.tex() >= 0 && how != "RGB_ZERO" && !s_.textures[size_t(cut)].path.empty()) s_.textures[size_t(m.tex())].alphaPath = s_.textures[size_t(cut)].path;
                if (m.tex() >= 0) m.alpha = AlphaMode::Mask;
            } else if (a < 1) { m.base[3] = a; m.alpha = AlphaMode::Blend; }
        }
        for (uint32_t at : {tech, fx}) {   // <extra><technique><bump>
            if (!at || m.map[kTexNormal].tex >= 0) continue;
            d_.Each(at, "extra", [&](uint32_t x) { d_.Each(x, "technique", [&](uint32_t t) { if (const uint32_t bump = d_.Child(t, "bump")) m.map[kTexNormal].tex = texture(bump, 2048); }); });
        }
        it->second = int(s_.materials.size());
        s_.materials.push_back(std::move(m));
        return it->second;
    }
    // file:///C:/a%20b.png, ./a.png, http://… (never fetched, shown as missing)
    static std::wstring Path(const std::string& ref) {
        std::string s = ref;
        if (!s.rfind("file://", 0)) { s.erase(0, 7); if (s.size() > 2 && s[0] == '/' && s[2] == ':') s.erase(0, 1); }
        std::string o;
        auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; };
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) { o += char(hex(s[i + 1]) * 16 + hex(s[i + 2])); i += 2; }
            else o += s[i];
        }
        return Utf8ToWide(o.c_str());
    }

    // ---- the scene
    M4 Local(uint32_t node) const {
        M4 r;
        for (uint32_t c = d_.els[node].child; c; c = d_.els[c].next) {
            const View n = d_.els[c].name;
            const bool turn = n == "rotate", move = n == "translate", size = n == "scale", all = n == "matrix", look = n == "lookat", skew = n == "skew";
            if (!turn && !move && !size && !all && !look && !skew) continue;
            const std::vector<float> f = Floats(d_.els[c].text, 16);
            M4 t;
            if (all && f.size() >= 12) t = M4::Of(f);
            else if (move && f.size() >= 3) for (int k = 0; k < 3; ++k) t.m[k][3] = f[size_t(k)];
            else if (size && f.size() >= 3) for (int k = 0; k < 3; ++k) t.m[k][k] = f[size_t(k)];
            else if (turn && f.size() >= 4) {
                double x = f[0], y = f[1], z = f[2];
                const double l = std::sqrt(x * x + y * y + z * z), a = f[3] * 3.14159265358979323846 / 180;
                if (!(l > 1e-9)) continue;
                x /= l; y /= l; z /= l;
                const double co = std::cos(a), si = std::sin(a), C = 1 - co;
                const double q[3][3] = {{co + x * x * C, x * y * C - z * si, x * z * C + y * si}, {y * x * C + z * si, co + y * y * C, y * z * C - x * si}, {z * x * C - y * si, z * y * C + x * si, co + z * z * C}};
                for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) t.m[i][j] = q[i][j];
            } else if (skew && f.size() >= 7) {   // angle, across, along: moved along the second axis by the distance on the first
                double a[3] = {f[1], f[2], f[3]}, b[3] = {f[4], f[5], f[6]};
                const double la = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]), lb = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
                if (!(la > 1e-9) || !(lb > 1e-9) || !(std::fabs(f[0]) < 89.9f)) continue;
                const double s = std::tan(f[0] * 3.14159265358979323846 / 180) / (la * lb);
                for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) t.m[i][j] += s * b[i] * a[j];
            } else if (look && f.size() >= 9) {
                double z[3], x[3], y[3], up[3] = {f[6], f[7], f[8]};
                auto unit = [](double* v) { const double l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (l > 0) for (int k = 0; k < 3; ++k) v[k] /= l; return l > 0; };
                for (int k = 0; k < 3; ++k) z[k] = f[size_t(k)] - f[size_t(k) + 3];
                if (!unit(z)) continue;
                for (int k = 0; k < 3; ++k) x[k] = up[(k + 1) % 3] * z[(k + 2) % 3] - up[(k + 2) % 3] * z[(k + 1) % 3];
                if (!unit(x)) continue;
                for (int k = 0; k < 3; ++k) y[k] = z[(k + 1) % 3] * x[(k + 2) % 3] - z[(k + 2) % 3] * x[(k + 1) % 3];
                for (int k = 0; k < 3; ++k) { t.m[k][0] = x[k]; t.m[k][1] = y[k]; t.m[k][2] = z[k]; t.m[k][3] = f[size_t(k)]; }
            }
            r = r * t;
        }
        return r;
    }
    // Notes where every node stands, for skins. Each is noted once: a node used several times keeps its first place.
    void Place(uint32_t at, const M4& w, int depth) {
        if (depth > 100 || ++visits_ > 2'000'000) return;
        for (uint32_t c = d_.els[at].child; c; c = d_.els[c].next) {
            if (d_.els[c].name == "node") {
                const M4 m = w * Local(c);
                places_.emplace(c, m);
                if (const std::string sid = d_.Attr(c, "sid"); !sid.empty()) bySid_.emplace(sid, c);
                if (const std::string name = d_.Attr(c, "name"); !name.empty()) bySid_.emplace("\1" + name, c);
                Place(c, m, depth + 1);
            } else if (d_.els[c].name == "instance_node") {
                if (const uint32_t n = d_.Link(d_.Attr(c, "url")); n && d_.els[n].name == "node") { const M4 m = w * Local(n); places_.emplace(n, m); Place(n, m, depth + 1); }
            }
        }
    }
    bool Draw(uint32_t at, const M4& w, int depth) {
        if (depth > 100) return true;             // a node that contains itself
        if (++visits_ > 400'000) return true;
        if (!(visits_ & 63) && Stop()) return false;
        for (uint32_t c = d_.els[at].child; c; c = d_.els[c].next) {
            const View n = d_.els[c].name;
            if (n == "node") {
                if (d_.Raw(c, "type") == "JOINT") skeleton_ = true;
                if (!Draw(c, w * Local(c), depth + 1)) return false;
            } else if (n == "instance_node" || n == "instance_geometry" || n == "instance_controller") {
                const std::string url = d_.Attr(c, "url");
                const uint32_t to = d_.Link(url);
                if (!to) { ++outside_; continue; }
                if (n == "instance_node") { if (d_.els[to].name == "node" && !Draw(to, w * Local(to), depth + 1)) return false; }
                else { user_ = at; if (!Use(to, c, 0, w)) return false; }
            }
        }
        return true;
    }

    // Draws a geometry or controller at a place. use: the element that asked for it (materials), 0 = none.
    bool Use(uint32_t what, uint32_t use, int depth, const M4& w) {
        if (Stop()) return false;
        std::vector<float> moved;                  // corners after morph and skin, when there are any
        uint32_t geo = what;
        std::vector<uint32_t> chain;
        while (d_.els[geo].name == "controller" && chain.size() < 8) {
            uint32_t k = d_.Child(geo, "skin");
            if (!k) k = d_.Child(geo, "morph");
            if (!k) return true;
            chain.push_back(k);
            geo = d_.Link(d_.Attr(k, "source"));
            if (!geo) { ++outside_; return true; }
        }
        if (d_.els[geo].name != "geometry") return true;
        auto g = Load(geo);
        if (Stop()) return false;
        lines_ += g->lines;
        if (g->mesh.tri.empty()) return true;
        MeshIn m = g->mesh;
        bool inWorld = false;
        for (size_t i = chain.size(); i-- > 0;) {
            if (d_.els[chain[i]].name == "morph") Morph(chain[i], m);
            else if (Skin(chain[i], m)) inWorld = true;
        }
        if (!inWorld) {
            for (size_t i = 0; i + 2 < m.p.size(); i += 3) w.Apply(&m.p[i], &m.p[i]);
            for (size_t i = 0; i + 2 < m.n.size(); i += 3) w.Normal(&m.n[i], &m.n[i]);
            m.flip = w.Det() < 0;
        } else m.flip = false;
        // ---- symbol -> material here
        std::vector<int> bound(g->symbols.size(), -1);
        const uint32_t common = use ? d_.Path(use, {"bind_material", "technique_common"}) : 0;
        for (size_t i = 0; i < bound.size(); ++i) {
            uint32_t mat = 0;
            if (common) d_.Each(common, "instance_material", [&](uint32_t im) { if (!mat && d_.Attr(im, "symbol") == g->symbols[i]) mat = d_.Link(d_.Attr(im, "target")); });
            if (!mat && !g->symbols[i].empty()) if (const uint32_t direct = d_.Link("#" + g->symbols[i]); direct && d_.els[direct].name == "material") mat = direct;
            bound[i] = MaterialOf(mat);
            if (bound[i] >= 0 && s_.materials[size_t(bound[i])].mesh.empty()) {
                const std::string name = d_.Attr(geo, "name");
                s_.materials[size_t(bound[i])].mesh = Utf8ToWide((name.empty() ? d_.Attr(geo, "id") : name).c_str());
            }
        }
        for (int& k : m.mat) k = bound[size_t(k)];
        for (const uint32_t from : {user_, geo}) for (const char* k : {"name", "id"}) if (m.name.empty() && from) m.name = Utf8ToWide(d_.Attr(from, k).c_str());
        ++drawn_;
        ctx_.Progress(std::min(.95f, .4f + .55f * float(drawn_) / float(drawn_ + 20)));
        return b_.Add(m, err_, ctx_);
    }
    void Morph(uint32_t morph, MeshIn& m) {
        std::vector<std::string> targets;
        std::vector<float> weights;
        if (const uint32_t t = d_.Child(morph, "targets")) d_.Each(t, "input", [&](uint32_t in) {
            const uint32_t src = d_.Link(d_.Attr(in, "source"));
            int dims = 0;
            if (!src) return;
            if (d_.Attr(in, "semantic") == "MORPH_TARGET") targets = Names(src);
            else if (d_.Attr(in, "semantic") == "MORPH_WEIGHT") weights = Source(src, dims);
        });
        const bool relative = d_.Raw(morph, "method") == "RELATIVE";
        const std::vector<float> base = m.p;
        for (size_t i = 0; i < targets.size() && i < weights.size(); ++i) {
            const uint32_t geo = d_.Link("#" + targets[i]);
            if (!geo || weights[i] == 0 || !std::isfinite(weights[i]) || d_.els[geo].name != "geometry") continue;
            auto g = Load(geo);
            if (g->mesh.p.size() != base.size()) continue;
            for (size_t k = 0; k < base.size(); ++k) m.p[k] += weights[i] * (g->mesh.p[k] - (relative ? 0.f : base[k]));
        }
    }
    // Bends the mesh the way its joints stand in the file. false: a joint is missing, the mesh stays in its own space.
    bool Skin(uint32_t skin, MeshIn& m) {
        if (const uint32_t bs = d_.Child(skin, "bind_shape_matrix")) {
            const M4 shape = M4::Of(Floats(d_.els[bs].text, 16));
            for (size_t i = 0; i + 2 < m.p.size(); i += 3) shape.Apply(&m.p[i], &m.p[i]);
            for (size_t i = 0; i + 2 < m.n.size(); i += 3) shape.Normal(&m.n[i], &m.n[i]);
        }
        std::vector<std::string> names;
        std::vector<float> inverse, weights;
        int dims = 0, jointAt = 0, weightAt = 0, stride = 1;
        if (const uint32_t j = d_.Child(skin, "joints")) d_.Each(j, "input", [&](uint32_t in) {
            const uint32_t src = d_.Link(d_.Attr(in, "source"));
            if (!src) return;
            if (d_.Attr(in, "semantic") == "JOINT") names = Names(src);
            else if (d_.Attr(in, "semantic") == "INV_BIND_MATRIX") inverse = Source(src, dims);
        });
        const uint32_t vw = d_.Child(skin, "vertex_weights"), vc = vw ? d_.Child(vw, "vcount") : 0, v = vw ? d_.Child(vw, "v") : 0;
        if (!vc || !v || names.empty() || inverse.size() < names.size() * 16) return false;
        d_.Each(vw, "input", [&](uint32_t in) {
            const int o = std::clamp(d_.Int(in, "offset"), 0, 63);
            stride = std::max(stride, o + 1);
            if (d_.Attr(in, "semantic") == "JOINT") jointAt = o;
            else if (d_.Attr(in, "semantic") == "WEIGHT") { weightAt = o; if (const uint32_t src = d_.Link(d_.Attr(in, "source"))) weights = Source(src, dims); }
        });
        std::vector<M4> joint;
        for (size_t i = 0; i < names.size(); ++i) {
            uint32_t node = 0;
            if (auto it = bySid_.find(names[i]); it != bySid_.end()) node = it->second;
            else if (const uint32_t byId = d_.Link("#" + names[i]); byId && d_.els[byId].name == "node") node = byId;
            else if (auto by = bySid_.find("\1" + names[i]); by != bySid_.end()) node = by->second;
            auto at = places_.find(node);
            if (at == places_.end()) return false;
            joint.push_back(at->second * M4::Of(inverse, i * 16));
        }
        Ints counts(d_.els[vc].text), in(d_.els[v].text);
        const size_t corners = m.p.size() / 3;
        std::vector<M4> bend(corners);
        for (size_t i = 0; i < corners; ++i) {
            int64_t n = 0, x = 0;
            if (!counts.Next(n) || n < 0 || n > 4096) return false;
            M4 sum;
            for (auto& r : sum.m) for (double& k : r) k = 0;
            double total = 0;
            for (int64_t k = 0; k < n; ++k) {
                int64_t e[64]{};
                for (int q = 0; q < stride; ++q) if (!in.Next(x)) return false; else e[q] = x;
                const double wt = e[weightAt] >= 0 && size_t(e[weightAt]) < weights.size() ? weights[size_t(e[weightAt])] : 0;
                if (e[jointAt] < 0 || size_t(e[jointAt]) >= joint.size() || !std::isfinite(wt)) continue;   // -1: the shape itself
                const M4& j = joint[size_t(e[jointAt])];
                for (int a = 0; a < 3; ++a) for (int b = 0; b < 4; ++b) sum.m[a][b] += j.m[a][b] * wt;
                total += wt;
            }
            if (total > 1e-6) { for (auto& r : sum.m) for (double& k : r) k /= total; bend[i] = sum; }
            else bend[i] = joint[0];
        }
        // Normals have lists of their own: each follows one of the corners that use it.
        if (!m.n.empty() && !m.triN.empty()) {
            std::vector<uint32_t> of(m.n.size() / 3, kNone);
            for (size_t k = 0; k < m.triN.size(); ++k) if (m.triN[k] < of.size() && m.tri[k] < corners) of[m.triN[k]] = m.tri[k];
            for (size_t i = 0; i < of.size(); ++i) if (of[i] != kNone) bend[of[i]].Normal(&m.n[i * 3], &m.n[i * 3]);
        }
        for (size_t i = 0; i < corners; ++i) bend[i].Apply(&m.p[i * 3], &m.p[i * 3]);
        return true;
    }
};
} // namespace

bool LoadDae(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile f;
    if (!f.Open(path)) { err = L"cannot read the file"; return false; }
    View text(reinterpret_cast<const char*>(f.Data()), f.Size());
    std::string wide;
    if (text.size() > 4 && (text.substr(0, 2) == "\xFF\xFE" || text.substr(0, 2) == "\xFE\xFF")) {
        if (text.size() > (size_t(256) << 20)) { err = L"the COLLADA file is too large"; return false; }
        std::wstring w(text.size() / 2 - 1, 0);
        std::memcpy(w.data(), text.data() + 2, w.size() * 2);
        if (text[0] == '\xFE') for (wchar_t& c : w) c = wchar_t(_byteswap_ushort(c));
        wide.resize(size_t(WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr)));
        WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), wide.data(), int(wide.size()), nullptr, nullptr);
        text = wide;
    }
    Doc d;
    return d.Read(text, err, ctx) && Reader(d, s, ctx).Run(err);
}

} // namespace glimpse::model
