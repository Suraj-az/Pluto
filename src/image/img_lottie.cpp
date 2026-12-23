// Pluto image module - vector animations (img_lottie.h).
#include "image/img_lottie.h"
#include "image/img_common.h"
#include "image/img_svg_full.h"
#include "project/proj_io.h"
#include <d2d1effects.h>
#include <d2d1helper.h>
#include <dwrite_1.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <map>

namespace glimpse::img {

namespace {
using proj::Json;
using M = D2D1::Matrix3x2F;
constexpr size_t kMaxBytes = 48u << 20;
std::wstring Wide(const std::string& s) { return Utf8ToWide(s.data(), s.size()); }
constexpr float kRad = 3.14159265f / 180;
struct P2 { float x = 0, y = 0; };
P2 operator+(P2 a, P2 b) { return {a.x + b.x, a.y + b.y}; }
P2 operator-(P2 a, P2 b) { return {a.x - b.x, a.y - b.y}; }
P2 operator*(P2 a, float k) { return {a.x * k, a.y * k}; }
P2 Mix(P2 a, P2 b, float t) { return a + (b - a) * t; }
float Dist(P2 a, P2 b) { return std::hypot(a.x - b.x, a.y - b.y); }
P2 Put(const M& m, P2 p) { const auto q = m.TransformPoint({p.x, p.y}); return {q.x, q.y}; }

// ---------------------------------------------------------------- values that change over time
struct Ease { float ox = 0, oy = 0, ix = 1, iy = 1; };
float Along(const Ease& e, float x) {   // the usual cubic curve from (0, 0) to (1, 1)
    if (x <= 0) return 0;
    if (x >= 1) return 1;
    if (e.ox == e.oy && e.ix == e.iy) return x;
    auto at = [](float a, float b, float t) { const float u = 1 - t; return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t; };
    float lo = 0, hi = 1, t = x;
    for (int i = 0; i < 24; ++i) { const float v = at(e.ox, e.ix, t); if (std::fabs(v - x) < 1e-5f) break; (v < x ? lo : hi) = t; t = (lo + hi) / 2; }
    return at(e.oy, e.iy, t);
}

struct Curve {   // a path: corners with the ends of their tangents (absolute)
    std::vector<P2> v, i, o;
    bool closed = false;
    void Add(P2 p, P2 out, P2 in) { v.push_back(p); o.push_back(out); i.push_back(in); }
    size_t Pieces() const { return v.empty() ? 0 : v.size() - (closed ? 0 : 1); }
};

struct Prop {
    struct Key { float t = 0; bool hold = false; uint32_t s = 0, e = 0; uint8_t eases = 0; Ease ease[3]; bool curved = false; P2 to, ti; };
    int n = 0;                    // numbers per value; 0 = not there
    std::vector<float> num;       // the value, or those of the keys
    std::vector<Curve> shape;     // for paths
    std::vector<Key> keys;

    // The key the frame lies after, and how far it is to the next one.
    const Key* Find(double f, float& t) const {
        t = 0;
        if (f <= keys.front().t) return &keys.front();
        size_t i = size_t(std::upper_bound(keys.begin(), keys.end(), f, [](double a, const Key& k) { return a < k.t; }) - keys.begin()) - 1;
        if (i + 1 >= keys.size()) return &keys.back();
        const Key& k = keys[i];
        if (!k.hold) t = float((f - k.t) / std::max(1e-6f, keys[i + 1].t - k.t));
        return &k;
    }
    void At(double f, float* v, int want, P2* way = nullptr) const {
        const int m = std::min(want, n);
        if (keys.empty()) { for (int k = 0; k < m; ++k) v[k] = num[size_t(k)]; return; }
        float t;
        const Key* k = Find(f, t);
        const float *a = &num[k->s], *b = &num[k->e];
        if (k->curved && m >= 2) {   // along a curve, at even speed
            const P2 p0{a[0], a[1]}, p3{b[0], b[1]}, p1 = p0 + k->to, p2 = p3 + k->ti;
            auto at = [&](float u) { const float w = 1 - u; return p0 * (w * w * w) + p1 * (3 * w * w * u) + p2 * (3 * w * u * u) + p3 * (u * u * u); };
            constexpr int steps = 100;
            float len[steps + 1] = {};
            P2 last = p0;
            for (int i = 1; i <= steps; ++i) { const P2 q = at(float(i) / steps); len[i] = len[i - 1] + Dist(last, q); last = q; }
            const float d = Along(k->ease[0], t) * len[steps];
            int i = int(std::lower_bound(len, len + steps + 1, d) - len);
            i = std::clamp(i, 1, steps);
            const float u = (i - 1 + (len[i] > len[i - 1] ? (d - len[i - 1]) / (len[i] - len[i - 1]) : 0)) / steps;
            const P2 q = at(u);
            v[0] = q.x; v[1] = q.y;
            if (way) { const P2 r = at(std::min(1.f, u + 0.01f)) - at(std::max(0.f, u - 0.01f)); *way = r; }
            if (m > 2) v[2] = a[2] + (b[2] - a[2]) * Along(k->ease[0], t);
            return;
        }
        for (int c = 0; c < m; ++c) v[c] = a[c] + (b[c] - a[c]) * (k->eases ? Along(k->ease[std::min<int>(c, k->eases - 1)], t) : t);
        if (way && m >= 2) *way = {b[0] - a[0], b[1] - a[1]};
    }
    float One(double f, float def) const { float v = def; if (n) At(f, &v, 1); return v; }
    P2 Two(double f, P2 def = {}) const { float v[2] = {def.x, def.y}; if (n) At(f, v, 2); return {v[0], v[1]}; }
    void Shape(double f, Curve& c) const {
        if (keys.empty()) { if (!shape.empty()) c = shape[0]; return; }
        float t;
        const Key* k = Find(f, t);
        const Curve &a = shape[k->s], &b = shape[k->e];
        c = a;
        if (k->eases) t = Along(k->ease[0], t);
        if (t == 0) return;
        for (size_t i = 0; i < c.v.size() && i < b.v.size(); ++i) { c.v[i] = Mix(a.v[i], b.v[i], t); c.i[i] = Mix(a.i[i], b.i[i], t); c.o[i] = Mix(a.o[i], b.o[i], t); }
    }
    bool Moves() const { return !keys.empty(); }
};

using M4 = D2D1::Matrix4x4F;
struct Place {   // a transform
    Prop a, p, px, py, s, r, o, sk, sa;
    Prop rx, ry, ori, pz;         // turned in space
    bool split = false, orient = false, deep = false;
    static M4 Turn(int axis, float deg) {
        const float c = std::cos(deg * kRad), s = std::sin(deg * kRad);
        return axis == 0 ? M4(1, 0, 0, 0, 0, c, -s, 0, 0, s, c, 0, 0, 0, 0, 1) : axis == 1 ? M4(c, 0, s, 0, 0, 1, 0, 0, -s, 0, c, 0, 0, 0, 0, 1) : M4(c, s, 0, 0, -s, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);
    }
    M4 Deep(double f) const {
        float an[3] = {}, sc[3] = {100, 100, 100}, to[3] = {}, q[3] = {};
        if (a.n) a.At(f, an, 3);
        if (s.n) s.At(f, sc, 3);
        if (ori.n) ori.At(f, q, 3);
        if (split) { to[0] = px.One(f, 0); to[1] = py.One(f, 0); to[2] = pz.One(f, 0); }
        else if (p.n) p.At(f, to, 3);
        return M4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -an[0], -an[1], an[2], 1) * M4(sc[0] / 100, 0, 0, 0, 0, sc[1] / 100, 0, 0, 0, 0, sc[2] / 100, 0, 0, 0, 0, 1) * Turn(2, r.One(f, 0)) * Turn(1, ry.One(f, 0)) * Turn(0, rx.One(f, 0)) *
               Turn(2, q[2]) * Turn(1, q[1]) * Turn(0, q[0]) * M4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, to[0], to[1], -to[2], 1);
    }
    M At(double f) const {
        const P2 an = a.Two(f), sc = s.Two(f, {100, 100});
        P2 way;
        P2 to;
        if (split) to = {px.One(f, 0), py.One(f, 0)};
        else if (p.n) { float v[2] = {}; p.At(f, v, 2, orient ? &way : nullptr); to = {v[0], v[1]}; }
        M m = M::Translation(-an.x, -an.y) * M::Scale(sc.x / 100, sc.y / 100);
        if (const float k = sk.One(f, 0)) {
            const float ax = sa.One(f, 0);
            m = m * M::Rotation(ax) * M(1, 0, std::tan(-k * kRad), 1, 0, 0) * M::Rotation(-ax);
        }
        float turn = r.One(f, 0);
        if (orient && (way.x || way.y)) turn += std::atan2(way.y, way.x) / kRad;
        if (turn) m = m * M::Rotation(turn);
        return m * M::Translation(to.x, to.y);
    }
    float Opacity(double f) const { return std::clamp(o.One(f, 100) / 100, 0.f, 1.f); }
};

struct Item {
    enum Kind : uint8_t { Group, Path, Rect, Oval, Star, Fill, Stroke, Trim, Repeat, Round, Merge } kind = Group;
    std::vector<Item> in;         // Group
    Place tr;                     // Group, Repeat
    Prop a, b, c, d, e, g, h;     // by kind
    Prop color;                   // or the stops of a gradient
    int stops = 0, type = 0;      // gradient: its stops; 1 straight, 2 round
    bool even = false, back = false, polygon = false, apart = false;
    int cap = 1, join = 1, order = 1, mode = 1;
    float miter = 4;
    std::vector<Prop> dash;
    Prop dashAt;
};
struct Mask { Prop path, o; char mode = 'a'; bool inv = false; };
struct Words { float t = 0, size = 10, track = 0, lead = 0, shift = 0, stroke = 0; int just = 0; bool filled = false, box = false, over = false; std::wstring text, font; float color[3] = {}, line[3] = {}; P2 at, area; };
struct Layer {
    int ty = 4, ind = -1, parent = -1, asset = -1, matte = 0, from = -1;
    double ip = 0, op = 0, st = 0, sr = 1;
    bool hidden = false, source = false;
    std::string name;
    Place tr;
    std::vector<Mask> masks;
    std::vector<Item> items;
    Prop remap;
    float w = 0, h = 0;
    D2D1_COLOR_F solid{};
    std::vector<Words> words;
};
struct Asset { std::string id; std::vector<Layer> layers; bool comp = false; std::string picture; float w = 0, h = 0; };
struct Glyph { std::vector<Item> items; float w = 0; };
struct Font { std::wstring family, style; float weight = 400, ascent = 75; };

// ---------------------------------------------------------------- the file
class File final : public Lottie {
public:
    std::vector<Layer> layers;
    std::vector<Asset> assets;
    std::map<std::pair<std::wstring, wchar_t>, Glyph> glyphs;   // font name, character
    std::map<std::wstring, Font> fonts;
    std::map<std::wstring, uint32_t> missing;                   // what isn't shown, how often
    std::vector<InfoRow> rows, markers;
    size_t layerCount = 0;
    const Json* slots = nullptr;     // while reading
    int depth = 0;
    int version = 0;                 // 40799 = 4.7.99
    bool glyph = false;              // while reading letters

    void Miss(const wchar_t* w) { ++missing[w]; }

    // ---- reading
    static double Num(const Json& j, double def = 0) { return j.type == Json::JArr ? (j.arr.empty() ? def : j.arr[0].Number(def)) : j.Number(def); }
    static bool Yes(const Json& j) { return j.Number(0) != 0; }

    bool ReadCurve(const Json& j0, bool closed, Curve& c) {
        const Json& j = j0.IsArr() && !j0.arr.empty() ? j0.arr[0] : j0;
        const Json &v = j["v"], &i = j["i"], &o = j["o"];
        if (!v.IsArr()) return false;
        c.closed = j.Get("c") ? Yes(j["c"]) : closed;
        auto at = [](const Json& a, size_t k) { return P2{float(a.At(k).At(0).Number()), float(a.At(k).At(1).Number())}; };
        bool whole = false;   // letters of old files: tangents as places, not as distances, sometimes both in one letter
        if (glyph && version && version < 40799) {
            double off = 0, place = 0;
            for (size_t k = 0; k < v.arr.size(); ++k) { off += Dist(at(i, k), {}); place += Dist(at(i, k), at(v, k)); }
            whole = place < off;
        }
        for (size_t k = 0; k < v.arr.size(); ++k) {
            auto p = [&](const Json& a) { return at(a, k); };
            const P2 q = p(v);
            if (whole) c.Add(q, p(o), p(i));
            else c.Add(q, q + p(o), q + p(i));
        }
        return true;
    }
    static void ReadEase(const Json& k, Prop::Key& key) {
        const Json &i = k["i"], &o = k["o"];
        if (!i.IsObj() || !o.IsObj()) return;
        const size_t n = i["x"].IsArr() ? std::clamp<size_t>(i["x"].arr.size(), 1, 3) : 1;
        auto at = [](const Json& j, size_t c, double def) { return float(j.IsArr() ? j.arr.empty() ? def : j.arr[std::min(c, j.arr.size() - 1)].Number(def) : j.Number(def)); };
        key.eases = uint8_t(n);
        for (size_t c = 0; c < n; ++c) key.ease[c] = {at(o["x"], c, 0), at(o["y"], c, 0), at(i["x"], c, 1), at(i["y"], c, 1)};
    }
    Prop Read(const Json& j0, bool path = false, bool closed = true) {
        Prop p;
        const Json* jp = &j0;
        if (j0.IsObj() && !j0["sid"].s.empty() && slots) if (const Json& s = (*slots)[j0["sid"].s]["p"]; s.IsObj()) jp = &s;
        const Json& j = *jp;
        if (j.type == Json::JNum) { p.n = 1; p.num = {float(j.n)}; return p; }
        if (!j.IsObj()) return p;
        if (j["x"].type == Json::JStr) Miss(L"expressions");
        const Json& k = j["k"];
        const bool keyed = k.IsArr() && !k.arr.empty() && k.arr[0].IsObj() && k.arr[0].Get("t");
        if (path) {
            if (!keyed) { Curve c; if (ReadCurve(k, closed, c)) { p.n = 1; p.shape.push_back(std::move(c)); } return p; }
        } else if (!keyed) {
            if (k.IsArr()) { for (auto& v : k.arr) if (v.type == Json::JNum || v.type == Json::JBool) p.num.push_back(float(v.Number())); }
            else if (k.type == Json::JNum || k.type == Json::JBool) p.num.push_back(float(k.Number()));
            p.n = int(p.num.size());
            return p;
        }
        auto value = [&](const Json& v) -> uint32_t {
            if (path) { Curve c; if (!ReadCurve(v, closed, c)) return UINT32_MAX; p.shape.push_back(std::move(c)); return uint32_t(p.shape.size() - 1); }
            const size_t at = p.num.size(), n = v.IsArr() ? v.arr.size() : v.type == Json::JNum ? 1 : 0;
            if (!n || (p.n && n < size_t(p.n))) return UINT32_MAX;
            if (!p.n) p.n = int(n);
            for (int c = 0; c < p.n; ++c) p.num.push_back(float(v.IsArr() ? v.arr[size_t(c)].Number() : v.n));
            return uint32_t(at);
        };
        for (auto& q : k.arr) {
            Prop::Key key;
            key.t = float(q["t"].Number());
            key.hold = Yes(q["h"]);
            key.s = q.Get("s") ? value(q["s"]) : UINT32_MAX;
            key.e = q.Get("e") ? value(q["e"]) : UINT32_MAX;
            ReadEase(q, key);
            if (q["to"].IsArr() && q["ti"].IsArr()) {
                key.to = {float(q["to"].At(0).Number()), float(q["to"].At(1).Number())};
                key.ti = {float(q["ti"].At(0).Number()), float(q["ti"].At(1).Number())};
                key.curved = key.to.x || key.to.y || key.ti.x || key.ti.y;
            }
            if (key.s == UINT32_MAX) { if (p.keys.empty()) continue; key.s = p.keys.back().e != UINT32_MAX ? p.keys.back().e : p.keys.back().s; }
            p.keys.push_back(key);
        }
        for (size_t i = 0; i < p.keys.size(); ++i) {
            auto& a = p.keys[i];
            if (a.e == UINT32_MAX) a.e = i + 1 < p.keys.size() ? p.keys[i + 1].s : a.s;
        }
        if (!p.keys.empty() && path) p.n = 1;
        if (p.keys.empty()) p.n = 0;
        return p;
    }
    Place ReadPlace(const Json& j) {
        Place t;
        t.a = Read(j["a"]);
        const Json& p = j["p"];
        if (p.IsObj() && (Yes(p["s"]) || (p.Get("x") && p["x"].IsObj()))) { t.split = true; t.px = Read(p["x"]); t.py = Read(p["y"]); }
        else t.p = Read(p);
        t.s = Read(j["s"]);
        t.r = Read(j.Get("r") ? j["r"] : j["rz"]);
        t.o = Read(j["o"]);
        t.sk = Read(j["sk"]);
        t.sa = Read(j["sa"]);
        t.rx = Read(j["rx"]); t.ry = Read(j["ry"]); t.ori = Read(j["or"]);
        if (t.split) t.pz = Read(p["z"]);
        auto turns = [](const Prop& q) { return q.Moves() || std::any_of(q.num.begin(), q.num.end(), [](float v) { return v != 0; }); };
        t.deep = turns(t.rx) || turns(t.ry) || turns(t.ori);
        return t;
    }
    void ReadItems(const Json& list, std::vector<Item>& out) {
        if (!list.IsArr() || ++depth > 40) { --depth; return; }
        for (auto& j : list.arr) {
            const std::string ty = j["ty"].Str();
            if (Yes(j["hd"])) { continue; }
            Item it;
            it.back = j["d"].type == Json::JNum && int(j["d"].n) == 3;
            if (ty == "gr") {
                const Json& in = j["it"];
                if (in.IsArr()) for (auto& q : in.arr) if (q["ty"].Str() == "tr") it.tr = ReadPlace(q);
                ReadItems(in, it.in);
                if (j["bm"].Number() > 0) Miss(L"blend modes");
            } else if (ty == "sh") { it.kind = Item::Path; it.a = Read(j["ks"], true, j.Get("closed") ? Yes(j["closed"]) : true); }
            else if (ty == "rc") { it.kind = Item::Rect; it.a = Read(j["p"]); it.b = Read(j["s"]); it.c = Read(j["r"]); }
            else if (ty == "el") { it.kind = Item::Oval; it.a = Read(j["p"]); it.b = Read(j["s"]); }
            else if (ty == "sr") { it.kind = Item::Star; it.polygon = int(j["sy"].Number(1)) == 2; it.a = Read(j["p"]); it.b = Read(j["pt"]); it.c = Read(j["r"]); it.d = Read(j["or"]); it.e = Read(j["os"]); it.g = Read(j["ir"]); it.h = Read(j["is"]); }
            else if (ty == "fl" || ty == "gf" || ty == "st" || ty == "gs") {
                it.kind = ty == "fl" || ty == "gf" ? Item::Fill : Item::Stroke;
                it.a = Read(j["o"]);
                it.even = int(j["r"].Number(1)) == 2;
                if (ty[0] == 'g') {
                    it.type = std::clamp(int(j["t"].Number(1)), 1, 2);
                    it.stops = std::clamp(int(j["g"]["p"].Number()), 0, 64);
                    it.color = Read(j["g"]["k"]);
                    it.c = Read(j["s"]); it.d = Read(j["e"]); it.e = Read(j["h"]); it.g = Read(j["a"]);
                } else it.color = Read(j["c"]);
                if (it.kind == Item::Stroke) {
                    it.b = Read(j["w"]);
                    it.cap = int(j["lc"].Number(1)); it.join = int(j["lj"].Number(1));
                    it.miter = float(j["ml"].Number(4));
                    if (j["d"].IsArr()) for (auto& d : j["d"].arr) { if (d["n"].Str() == "o") it.dashAt = Read(d["v"]); else it.dash.push_back(Read(d["v"])); }
                    if (it.dash.size() > 16) it.dash.resize(16);
                }
                if (j["bm"].Number() > 0) Miss(L"blend modes");
            } else if (ty == "tm") { it.kind = Item::Trim; it.a = Read(j["s"]); it.b = Read(j["e"]); it.c = Read(j["o"]); it.apart = int(j["m"].Number(1)) != 2; }
            else if (ty == "rp") { it.kind = Item::Repeat; it.a = Read(j["c"]); it.b = Read(j["o"]); it.order = int(j["m"].Number(1)); it.tr = ReadPlace(j["tr"]); it.c = Read(j["tr"]["so"]); it.d = Read(j["tr"]["eo"]); }
            else if (ty == "rd") { it.kind = Item::Round; it.a = Read(j["r"]); }
            else if (ty == "mm") { it.kind = Item::Merge; it.mode = int(j["mm"].Number(1)); }
            else if (ty == "pb" || ty == "zz" || ty == "tw" || ty == "op") { Miss(ty == "pb" ? L"pucker and bloat" : ty == "zz" ? L"zig zags" : ty == "tw" ? L"twists" : L"offset paths"); continue; }
            else continue;
            out.push_back(std::move(it));
        }
        --depth;
    }
    static D2D1_COLOR_F Hex(const std::string& s) {
        const unsigned v = s.size() > 6 ? unsigned(std::strtoul(s.c_str() + 1, nullptr, 16)) : 0;
        return D2D1::ColorF(v & 0xFFFFFF);
    }
    void ReadLayers(const Json& list, std::vector<Layer>& out) {
        if (!list.IsArr()) return;
        for (auto& j : list.arr) {
            if (!j.IsObj()) continue;
            Layer l;
            l.ty = int(j["ty"].Number(-1));
            l.ind = int(j["ind"].Number(-1));
            l.parent = int(j["parent"].Number(-1));
            l.ip = j["ip"].Number(); l.op = j["op"].Number(1e9); l.st = j["st"].Number(); l.sr = std::max(1e-3, std::fabs(j["sr"].Number(1)));
            l.name = j["nm"].Str();
            l.hidden = Yes(j["hd"]);
            l.source = Yes(j["td"]);
            l.matte = std::clamp(int(j["tt"].Number()), 0, 4);
            l.from = int(j["tp"].Number(-1));
            l.tr = ReadPlace(j["ks"]);
            l.tr.orient = Yes(j["ao"]);
            if (!l.hidden) {
                if (j["ef"].IsArr()) for (auto& e : j["ef"].arr) if (e["ty"].Number() >= 20 && (!e.Get("en") || Yes(e["en"]))) Miss(L"effects");
                if (j["sy"].IsArr() && !j["sy"].arr.empty()) Miss(L"layer styles");
                if (j["bm"].Number() > 0) Miss(L"blend modes");
                if (Yes(j["ddd"])) Miss(L"perspective of 3D layers");
            }
            if (j["masksProperties"].IsArr()) for (auto& m : j["masksProperties"].arr) {
                Mask k;
                const std::string mode = m["mode"].Str("a");
                k.mode = mode.empty() ? 'a' : mode[0];
                if (k.mode == 'n') continue;
                k.inv = Yes(m["inv"]);
                k.path = Read(m["pt"], true, m.Get("cl") ? Yes(m["cl"]) : true);
                k.o = Read(m["o"]);
                if (const Prop x = Read(m["x"]); x.Moves() || (x.n && x.num[0])) Miss(L"mask expansion");
                if (k.path.n) l.masks.push_back(std::move(k));
            }
            const std::string ref = j["refId"].Str();
            if (!ref.empty()) for (size_t a = 0; a < assets.size(); ++a) if (assets[a].id == ref) l.asset = int(a);
            l.w = float(j["w"].Number(j["sw"].Number())); l.h = float(j["h"].Number(j["sh"].Number()));
            switch (l.ty) {
            case 0: l.remap = Read(j["tm"]); break;
            case 1: l.solid = Hex(j["sc"].Str()); l.w = float(j["sw"].Number()); l.h = float(j["sh"].Number()); break;
            case 2: if (!l.hidden && (l.asset < 0 || assets[size_t(l.asset)].picture.empty())) Miss(L"pictures outside the file"); break;
            case 4: ReadItems(j["shapes"], l.items); break;
            case 5: ReadWords(j["t"], l); break;
            case 6: Miss(L"sound"); break;
            default: break;
            }
            ++layerCount;
            out.push_back(std::move(l));
        }
    }
    void ReadWords(const Json& t, Layer& l) {
        if (t["a"].IsArr() && !t["a"].arr.empty()) Miss(L"moving letters");
        if (t["p"].IsObj() && t["p"].Get("m")) Miss(L"text along a path");
        const Json& k = t["d"]["k"];
        const std::vector<Json> old(1, t["d"]);   // very old files have one text and no list
        if (!k.IsArr() && !t["d"].Get("t")) return;
        for (auto& d : k.IsArr() ? k.arr : old) {
            const Json& s = k.IsArr() ? d["s"] : d;
            Words w;
            w.t = k.IsArr() ? float(d["t"].Number()) : 0;
            w.text = Wide(s["t"].Str()); w.font = Wide(s["f"].Str());
            w.size = float(s["s"].Number(10)); w.track = float(s["tr"].Number()); w.lead = float(s["lh"].Number(w.size * 1.2)); w.shift = float(s["ls"].Number());
            w.just = int(s["j"].Number());
            if (int(s["ca"].Number()) == 1) for (auto& c : w.text) c = towupper(c);
            if (s["fc"].IsArr()) { w.filled = true; for (size_t i = 0; i < 3; ++i) w.color[i] = float(s["fc"].At(i).Number()); }
            if (s["sc"].IsArr()) { w.stroke = float(s["sw"].Number()); w.over = !s.Get("of") || Yes(s["of"]); for (size_t i = 0; i < 3; ++i) w.line[i] = float(s["sc"].At(i).Number()); }
            if (s["sz"].IsArr()) { w.box = true; w.area = {float(s["sz"].At(0).Number()), float(s["sz"].At(1).Number())}; w.at = {float(s["ps"].At(0).Number()), float(s["ps"].At(1).Number())}; }
            l.words.push_back(std::move(w));
        }
    }
    bool Take(const Json& r, const std::function<std::string(const std::string&)>& inside, std::wstring& err) {
        if (!r.IsObj() || !r["layers"].IsArr() || !r.Get("op") || !r.Get("w") || !r.Get("h")) { err = L"not a Lottie animation"; return false; }
        w = float(r["w"].Number()); h = float(r["h"].Number());
        in = r["ip"].Number(); out = r["op"].Number(); fps = r["fr"].Number(30);
        if (!(w > 0 && h > 0 && w < 32000 && h < 32000)) { err = L"an animation without a size"; return false; }
        if (!(fps > 0.01 && fps <= 1000)) fps = 30;
        if (!(out > in)) out = in + 1;
        if (!(std::fabs(in) < 1e9 && out - in < 1e9)) { err = L"an animation without an end"; return false; }
        slots = r.Get("slots");
        if (int a = 0, b = 0, c = 0; sscanf_s(r["v"].Str().c_str(), "%d.%d.%d", &a, &b, &c) == 3) version = a * 10000 + b * 100 + c;
        size_t pictures = 0;
        if (r["assets"].IsArr()) for (auto& a : r["assets"].arr) { Asset x; x.id = a["id"].type == Json::JNum ? std::to_string(int(a["id"].n)) : a["id"].Str(); x.comp = a["layers"].IsArr(); assets.push_back(std::move(x)); }
        if (r["fonts"]["list"].IsArr()) for (auto& f : r["fonts"]["list"].arr) {
            Font x{Wide(f["fFamily"].Str()), Wide(f["fStyle"].Str()), 400, float(f["ascent"].Number(75))};
            const std::wstring st = ToLower(x.style);
            auto has = [&](const wchar_t* w2) { return st.find(w2) != std::wstring::npos; };
            x.weight = has(L"thin") ? 100.f : has(L"extralight") ? 200.f : has(L"light") ? 300.f : has(L"medium") ? 500.f : has(L"semi") || has(L"demi") ? 600.f : has(L"black") || has(L"heavy") ? 900.f : has(L"bold") ? 700.f : 400.f;
            fonts[Wide(f["fName"].Str())] = x;
        }
        if (r["chars"].IsArr()) for (auto& c : r["chars"].arr) {
            const std::wstring ch = Wide(c["ch"].Str());
            if (ch.size() != 1) continue;
            Glyph g;
            g.w = float(c["w"].Number());
            glyph = true;
            Json first;   // what comes after the first group is a second copy
            first.type = Json::JArr;
            if (const Json& all = c["data"]["shapes"]; all.IsArr() && !all.arr.empty()) first.arr.push_back(all.arr[0]);
            ReadItems(first, g.items);
            glyph = false;
            glyphs[{Wide(c["fFamily"].Str()) + L"|" + Wide(c["style"].Str()), ch[0]}] = std::move(g);
        }
        size_t i = 0;
        if (r["assets"].IsArr()) for (auto& a : r["assets"].arr) {
            Asset& x = assets[i++];
            x.w = float(a["w"].Number()); x.h = float(a["h"].Number());
            if (x.comp) continue;
            const std::string p = a["p"].Str();
            if (p.rfind("data:", 0) == 0) { if (const size_t c = p.find("base64,"); c != std::string::npos) x.picture = From64(p.substr(c + 7)); }
            else if (!p.empty() && inside) x.picture = inside(p);
            pictures += !x.picture.empty();
        }
        i = 0;
        if (r["assets"].IsArr()) for (auto& a : r["assets"].arr) { Asset& x = assets[i++]; if (x.comp) { std::vector<Layer> l; ReadLayers(a["layers"], l); x.layers = std::move(l); } }
        ReadLayers(r["layers"], layers);
        if (r["markers"].IsArr()) for (auto& m : r["markers"].arr) if (markers.size() < 40) markers.push_back({Wide(m["cm"].Str()).substr(0, 60), Format(L"%.2f s", (m["tm"].Number() - in) / fps)});
        rows.push_back({L"Format", kind});
        rows.push_back({L"Size", Format(L"%g × %g", w, h)});
        rows.push_back({L"Length", Format(L"%.2f s", (out - in) / fps)});
        rows.push_back({L"Frames", Format(L"%u at %g per second", Count(), std::round(fps * 1000) / 1000)});
        rows.push_back({L"Layers", std::to_wstring(layerCount)});
        if (pictures) rows.push_back({L"Pictures inside", std::to_wstring(pictures)});
        if (const std::string g = r["meta"]["g"].Str(); !g.empty()) rows.push_back({L"Made by", Wide(g).substr(0, 80)});
        if (const std::string g = r["meta"]["a"].Str(); !g.empty()) rows.push_back({L"Author", Wide(g).substr(0, 80)});
        if (const std::string g = r["v"].Str(); !g.empty()) rows.push_back({L"Lottie version", Wide(g).substr(0, 20)});
        slots = nullptr;
        return true;
    }
    static std::string From64(const std::string& s) {
        std::string o;
        o.reserve(s.size() * 3 / 4);
        uint32_t v = 0;
        int n = 0;
        for (char c : s) {
            const int d = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : -1;
            if (d < 0) continue;
            v = v << 6 | uint32_t(d);
            if (++n == 4) { o += char(v >> 16); o += char(v >> 8); o += char(v); n = 0; v = 0; }
        }
        if (n == 3) { o += char(v >> 10); o += char(v >> 2); }
        else if (n == 2) o += char(v >> 4);
        return o;
    }

    void About(std::vector<InfoSection>& s) const override {
        s.push_back({L"Animation", rows});
        if (!markers.empty()) s.push_back({L"Markers", markers});
        if (!missing.empty()) {
            InfoSection m{L"Not shown", {}};
            for (auto& k : missing) { std::wstring n = k.first; n[0] = towupper(n[0]); m.rows.push_back({n, Format(L"%u ×", k.second)}); }
            s.push_back(std::move(m));
        }
    }
    std::wstring NotShown() const override {
        std::wstring o;
        for (auto& k : missing) o += (o.empty() ? L"" : L", ") + k.first;
        return o;
    }
    bool Draw(ID2D1DeviceContext* dc, Kept& kept, double frame, double mostMs) const override;
    unsigned Best(ID2D1Factory* d2d, IWICImagingFactory* wic) const override;
};
} // namespace

struct Lottie::Kept {
    ComPtr<ID2D1DeviceContext> side;     // records mattes; they belong to the same device
    ComPtr<ID2D1Factory> factory;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IDWriteFactory> dw;
    std::map<int, ComPtr<ID2D1Bitmap>> pictures;
};

std::shared_ptr<Lottie::Kept> Lottie::Keep(ID2D1DeviceContext* dc, IWICImagingFactory* wic, IDWriteFactory* dw) {
    auto k = std::make_shared<Kept>();
    dc->GetFactory(&k->factory);
    k->wic = wic;
    k->dw = dw;
    if (!dw) DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(k->dw.GetAddressOf()));
    return k;
}

namespace {
// ---------------------------------------------------------------- drawing one frame
struct Way { Curve c; M m; };        // a path, and where it stands in the space of what paints it

// Collects the outlines of a line of text.
struct Outlines final : IDWriteTextRenderer {
    explicit Outlines(ID2D1GeometrySink* s) : sink(s) {}
    ID2D1GeometrySink* sink;
    struct Moved final : ID2D1SimplifiedGeometrySink {   // glyph runs start at 0, 0
        ID2D1GeometrySink* s; float x, y;
        Moved(ID2D1GeometrySink* q, float a, float b) : s(q), x(a), y(b) {}
        D2D1_POINT_2F P(D2D1_POINT_2F p) const { return {p.x + x, p.y + y}; }
        STDMETHOD_(void, SetFillMode)(D2D1_FILL_MODE) override {}
        STDMETHOD_(void, SetSegmentFlags)(D2D1_PATH_SEGMENT f) override { s->SetSegmentFlags(f); }
        STDMETHOD_(void, BeginFigure)(D2D1_POINT_2F p, D2D1_FIGURE_BEGIN b) override { s->BeginFigure(P(p), b); }
        STDMETHOD_(void, AddLines)(const D2D1_POINT_2F* p, UINT32 n) override { for (UINT32 i = 0; i < n; ++i) s->AddLine(P(p[i])); }
        STDMETHOD_(void, AddBeziers)(const D2D1_BEZIER_SEGMENT* b, UINT32 n) override { for (UINT32 i = 0; i < n; ++i) s->AddBezier({P(b[i].point1), P(b[i].point2), P(b[i].point3)}); }
        STDMETHOD_(void, EndFigure)(D2D1_FIGURE_END e) override { s->EndFigure(e); }
        STDMETHOD(Close)() override { return S_OK; }
        STDMETHOD(QueryInterface)(REFIID, void** v) override { *v = this; return S_OK; }
        STDMETHOD_(ULONG, AddRef)() override { return 1; }
        STDMETHOD_(ULONG, Release)() override { return 1; }
    };
    STDMETHOD(DrawGlyphRun)(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* r, const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override {
        Moved m(sink, x, y);
        return r->fontFace->GetGlyphRunOutline(r->fontEmSize, r->glyphIndices, r->glyphAdvances, r->glyphOffsets, r->glyphCount, r->isSideways, r->bidiLevel & 1, &m);
    }
    STDMETHOD(DrawUnderline)(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    STDMETHOD(DrawStrikethrough)(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    STDMETHOD(DrawInlineObject)(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }
    STDMETHOD(IsPixelSnappingDisabled)(void*, BOOL* b) override { *b = TRUE; return S_OK; }
    STDMETHOD(GetCurrentTransform)(void*, DWRITE_MATRIX* m) override { *m = {1, 0, 0, 1, 0, 0}; return S_OK; }
    STDMETHOD(GetPixelsPerDip)(void*, FLOAT* p) override { *p = 1; return S_OK; }
    STDMETHOD(QueryInterface)(REFIID i, void** v) override { *v = nullptr; if (i != __uuidof(IUnknown) && i != __uuidof(IDWritePixelSnapping) && i != __uuidof(IDWriteTextRenderer)) return E_NOINTERFACE; *v = this; return S_OK; }
    STDMETHOD_(ULONG, AddRef)() override { return 1; }
    STDMETHOD_(ULONG, Release)() override { return 1; }
};

struct Painter {
    const File& f;
    Lottie::Kept& k;
    ID2D1DeviceContext* dc;
    double until = 0;                 // a small file can ask for a lot
    int budget = 60000, deep = 0, looked = 0;
    ComPtr<ID2D1SolidColorBrush> solid;

    bool Spend(int n = 1) {
        if (++looked % 32 == 0 && NowMs() > until) budget = 0;
        return (budget -= n) > 0;
    }

    // ---- paths
    static void Oval(P2 c, P2 s, bool back, Curve& o) {
        if (!s.x && !s.y) return;
        const float x = s.x / 2, y = s.y / 2, kx = x * 0.5519f, ky = y * 0.5519f, d = back ? -1.f : 1.f;
        o.closed = true;
        o.Add({c.x, c.y - y}, {c.x + d * kx, c.y - y}, {c.x - d * kx, c.y - y});
        o.Add({c.x + d * x, c.y}, {c.x + d * x, c.y + ky}, {c.x + d * x, c.y - ky});
        o.Add({c.x, c.y + y}, {c.x - d * kx, c.y + y}, {c.x + d * kx, c.y + y});
        o.Add({c.x - d * x, c.y}, {c.x - d * x, c.y - ky}, {c.x - d * x, c.y + ky});
    }
    static void Rect(P2 c, P2 s, float r, bool back, Curve& o) {
        if (!s.x && !s.y) return;
        const float x = s.x / 2, y = s.y / 2;
        r = std::min({std::fabs(x), std::fabs(y), std::max(0.f, r)});
        const float q = r * (1 - 0.5519f);
        const float L = c.x - x, R = c.x + x, T = c.y - y, B = c.y + y;
        o.closed = true;
        if (r <= 0) { for (P2 p : {P2{R, T}, P2{R, B}, P2{L, B}, P2{L, T}}) o.Add(p, p, p); }
        else {
            o.Add({R, T + r}, {R, T + r}, {R, T + q}); o.Add({R, B - r}, {R, B - q}, {R, B - r});
            o.Add({R - r, B}, {R - r, B}, {R - q, B}); o.Add({L + r, B}, {L + q, B}, {L + r, B});
            o.Add({L, B - r}, {L, B - r}, {L, B - q}); o.Add({L, T + r}, {L, T + q}, {L, T + r});
            o.Add({L + r, T}, {L + r, T}, {L + q, T}); o.Add({R - r, T}, {R - q, T}, {R - r, T});
        }
        if (back) Reverse(o);
    }
    static void Reverse(Curve& c) {   // the same start
        if (c.v.size() < 2) return;
        std::swap(c.i, c.o);
        const size_t from = c.closed ? 1 : 0;
        std::reverse(c.v.begin() + from, c.v.end()); std::reverse(c.i.begin() + from, c.i.end()); std::reverse(c.o.begin() + from, c.o.end());
    }
    static void Star(const Item& it, double t, Curve& o) {
        const P2 c = it.a.Two(t);
        const int n = std::clamp(int(it.b.One(t, 5)), 0, 500) * (it.polygon ? 1 : 2);
        const float R = it.d.One(t, 0), r = it.g.One(t, 0), so = it.e.One(t, 0) / 100, si = it.h.One(t, 0) / 100, dir = it.back ? -1.f : 1.f;
        float a = -90 * kRad + it.c.One(t, 0) * kRad;
        o.closed = true;
        for (int i = 0; i < n; ++i) {
            const bool lng = it.polygon || !(i & 1);
            const float q = lng ? R : r, seg = 6.2831853f * q / float(n * (it.polygon ? 4 : 2)) * (lng ? so : si);
            const P2 p{q * std::cos(a), q * std::sin(a)};
            const float l = std::hypot(p.x, p.y);
            const P2 u = l > 0 ? P2{p.y / l, -p.x / l} : P2{};
            const P2 v = c + p;
            o.Add(v, v - u * (seg * dir), v + u * (seg * dir));
            a += 6.2831853f / float(n) * dir;
        }
    }
    static void RoundOff(Curve& c, float r) {
        if (r <= 0 || c.v.size() < 2) return;
        Curve o;
        o.closed = c.closed;
        const size_t n = c.v.size();
        for (size_t i = 0; i < n; ++i) {
            const P2 p = c.v[i];
            const bool corner = Dist(c.i[i], p) < 1e-3f && Dist(c.o[i], p) < 1e-3f;
            if (!corner || (!c.closed && (i == 0 || i == n - 1))) { o.Add(p, c.o[i], c.i[i]); continue; }
            const P2 a = c.v[(i + n - 1) % n], b = c.v[(i + 1) % n];
            const float da = Dist(a, p), db = Dist(b, p), ka = da > 0 ? std::min(da / 2, r) / da : 0, kb = db > 0 ? std::min(db / 2, r) / db : 0;
            const P2 u = Mix(p, a, ka), w = Mix(p, b, kb);
            o.Add(u, Mix(u, p, 0.5519f), u);
            o.Add(w, w, Mix(w, p, 0.5519f));
        }
        c = std::move(o);
    }
    static void Split(P2 a, P2 b, P2 c, P2 d, float t0, float t1, P2 q[4]) {
        auto at = [&](float t) { const float u = 1 - t; return a * (u * u * u) + b * (3 * u * u * t) + c * (3 * u * t * t) + d * (t * t * t); };
        auto way = [&](float t) { const float u = 1 - t; return (b - a) * (3 * u * u) + (c - b) * (6 * u * t) + (d - c) * (3 * t * t); };
        q[0] = at(t0); q[3] = at(t1);
        q[1] = q[0] + way(t0) * ((t1 - t0) / 3); q[2] = q[3] - way(t1) * ((t1 - t0) / 3);
    }
    struct Measured { std::vector<float> len; float all = 0; };   // 32 steps per piece
    static constexpr int kSteps = 32;
    static Measured Measure(const Curve& c) {
        Measured m;
        m.len.push_back(0);
        const size_t n = c.v.size();
        for (size_t i = 0; i < c.Pieces(); ++i) {
            const P2 a = c.v[i], b = c.o[i], q = c.i[(i + 1) % n], d = c.v[(i + 1) % n];
            P2 last = a;
            for (int s = 1; s <= kSteps; ++s) {
                const float t = float(s) / kSteps, u = 1 - t;
                const P2 p = a * (u * u * u) + b * (3 * u * u * t) + q * (3 * u * t * t) + d * (t * t * t);
                m.all += Dist(last, p); last = p;
                m.len.push_back(m.all);
            }
        }
        return m;
    }
    // The stretch from a to b (lengths), appended to o.
    static void Cut(const Curve& c, const Measured& m, float a, float b, Curve& o) {
        const size_t n = c.v.size(), pieces = c.Pieces();
        auto where = [&](float l) {
            const size_t i = size_t(std::lower_bound(m.len.begin() + 1, m.len.end() - 1, l) - m.len.begin());
            const float d = m.len[i] - m.len[i - 1];
            return float(i - 1) + (d > 0 ? std::clamp((l - m.len[i - 1]) / d, 0.f, 1.f) : 0.f);
        };
        const float ta = where(a) / kSteps, tb = where(b) / kSteps;
        for (size_t i = size_t(ta); i < pieces && float(i) < tb; ++i) {
            const float t0 = std::max(0.f, ta - float(i)), t1 = std::min(1.f, tb - float(i));
            if (t1 - t0 < 1e-6f) continue;
            P2 q[4];
            Split(c.v[i], c.o[i], c.i[(i + 1) % n], c.v[(i + 1) % n], t0, t1, q);
            if (o.v.empty()) o.Add(q[0], q[1], q[0]);
            else o.o.back() = q[1];
            o.Add(q[3], q[3], q[2]);
        }
    }
    static void TrimAll(const Item& it, double t, std::vector<Way>& w) {
        float s = std::clamp(it.a.One(t, 0) / 100, 0.f, 1.f), e = std::clamp(it.b.One(t, 100) / 100, 0.f, 1.f), o = std::fmod(it.c.One(t, 0) / 360, 1.f);
        if (s > e) std::swap(s, e);
        if (e - s >= 0.99999f) return;
        if (e - s < 1e-5f) { w.clear(); return; }
        if (o < 0) o += 1;
        s += o; e += o;
        if (s >= 1) { s -= 1; e -= 1; }
        std::vector<Measured> m;
        float all = 0;
        for (auto& x : w) { m.push_back(Measure(x.c)); all += m.back().all; }
        std::vector<Way> out;
        float before = 0;
        for (size_t i = 0; i < w.size(); ++i) {
            const float len = m[i].all;
            if (len <= 0) continue;
            const float base = it.apart ? 0 : before, whole = it.apart ? len : all;
            before += len;
            std::vector<std::pair<float, float>> cut;
            auto add = [&](float a, float b) { a = std::max(0.f, a * whole - base); b = std::min(len, b * whole - base); if (b - a > len * 1e-5f) cut.push_back({a, b}); };
            if (e <= 1) add(s, e);
            else { add(s, 1); add(0, e - 1); }
            if (cut.size() == 1 && cut[0].first <= 0 && cut[0].second >= len) { out.push_back(std::move(w[i])); continue; }
            Curve c;
            const bool joined = cut.size() == 2 && w[i].c.closed && cut[0].second >= len && cut[1].first <= 0;
            for (auto& q : cut) {
                Cut(w[i].c, m[i], q.first, q.second, c);
                if (!joined) { if (!c.v.empty()) out.push_back({std::move(c), w[i].m}); c = {}; }
            }
            if (joined && !c.v.empty()) out.push_back({std::move(c), w[i].m});
        }
        w = std::move(out);
    }

    // The paths of a list, up to an item, as the modifiers behind them leave them.
    void Collect(const std::vector<Item>& list, size_t to, const M& m, double t, std::vector<Way>& out) {
        if (++deep > 40) { --deep; return; }
        std::vector<Way> got;
        for (size_t i = 0; i < to && i < list.size(); ++i) {
            const Item& it = list[i];
            Way w;
            w.m = m;
            switch (it.kind) {
            case Item::Path: it.a.Shape(t, w.c); if (it.back) Reverse(w.c); break;
            case Item::Rect: Rect(it.a.Two(t), it.b.Two(t), it.c.One(t, 0), it.back, w.c); break;
            case Item::Oval: Oval(it.a.Two(t), it.b.Two(t), it.back, w.c); break;
            case Item::Star: Star(it, t, w.c); break;
            case Item::Group: { std::vector<Way> in; Collect(it.in, it.in.size(), it.tr.At(t) * m, t, in); got.insert(got.end(), std::make_move_iterator(in.begin()), std::make_move_iterator(in.end())); break; }
            case Item::Trim: TrimAll(it, t, got); break;
            case Item::Round: for (auto& g : got) RoundOff(g.c, it.a.One(t, 0)); break;
            case Item::Repeat: {
                std::vector<Way> all;
                Copies(it, t, [&](const M& c, float) { for (auto& g : got) if (Spend()) all.push_back({g.c, c * g.m}); });
                got = std::move(all);
                break;
            }
            default: break;
            }
            if (!w.c.v.empty() && Spend()) got.push_back(std::move(w));
        }
        out.insert(out.end(), std::make_move_iterator(got.begin()), std::make_move_iterator(got.end()));
        --deep;
    }
    template <class F> static void Copies(const Item& it, double t, F&& each) {
        const float n = std::clamp(it.a.One(t, 0), 0.f, 1000.f), off = it.b.One(t, 0), so = it.c.One(t, 100) / 100, eo = it.d.One(t, 100) / 100;
        const int c = int(std::ceil(n));
        const P2 an = it.tr.a.Two(t), p = it.tr.p.Two(t), s = it.tr.s.Two(t, {100, 100});
        const float r = it.tr.r.One(t, 0);
        for (int q = 0; q < c; ++q) {
            const int i = it.order == 2 ? q : c - 1 - q;   // the first copy on top, or below
            const float x = float(i) + off;
            const M m = M::Translation(-an.x, -an.y) * M::Scale(std::copysign(std::pow(std::fabs(s.x) / 100, x), s.x), std::copysign(std::pow(std::fabs(s.y) / 100, x), s.y)) * M::Rotation(r * x) * M::Translation(an.x + p.x * x, an.y + p.y * x);
            each(m, so + (eo - so) * (c > 1 ? float(i) / float(c) : 0));
        }
    }

    ComPtr<ID2D1PathGeometry> Geometry(const std::vector<Way>& ways, bool even) {
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1GeometrySink> s;
        if (FAILED(k.factory->CreatePathGeometry(&g)) || FAILED(g->Open(&s))) return nullptr;
        s->SetFillMode(even ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING);
        auto pt = [](const M& m, P2 p) { auto q = m.TransformPoint({p.x, p.y}); if (!std::isfinite(q.x) || !std::isfinite(q.y)) q = {0, 0}; q.x = std::clamp(q.x, -1e6f, 1e6f); q.y = std::clamp(q.y, -1e6f, 1e6f); return q; };
        for (auto& w : ways) {
            const Curve& c = w.c;
            if (c.v.empty() || !Spend(int(c.v.size() / 16))) continue;
            s->BeginFigure(pt(w.m, c.v[0]), D2D1_FIGURE_BEGIN_FILLED);
            for (size_t i = 0, n = c.v.size(); i < c.Pieces(); ++i) {
                const size_t j = (i + 1) % n;
                if (Dist(c.o[i], c.v[i]) < 1e-5f && Dist(c.i[j], c.v[j]) < 1e-5f) s->AddLine(pt(w.m, c.v[j]));
                else s->AddBezier({pt(w.m, c.o[i]), pt(w.m, c.i[j]), pt(w.m, c.v[j])});
            }
            s->EndFigure(c.closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        }
        return SUCCEEDED(s->Close()) ? g : nullptr;
    }

    // ---- paint
    static float Tone(float v, bool bytes) { return std::clamp(bytes ? v / 255 : v, 0.f, 1.f); }
    ComPtr<ID2D1Brush> Brush(const Item& it, double t, float opacity) {
        if (!it.type) {
            float c[4] = {0, 0, 0, 1};
            if (it.color.n) it.color.At(t, c, 4);
            const bool bytes = c[0] > 1 || c[1] > 1 || c[2] > 1 || (f.version && f.version < 40109);   // very old files
            solid->SetColor(D2D1::ColorF(Tone(c[0], bytes), Tone(c[1], bytes), Tone(c[2], bytes), opacity));
            return solid;
        }
        std::vector<float> v(size_t(std::max(it.color.n, 1)));
        if (it.color.n) it.color.At(t, v.data(), it.color.n);
        const size_t n = std::min(size_t(it.stops), v.size() / 4), alphas = (v.size() - n * 4) / 2;
        if (!n) return nullptr;
        // Colours and transparency have stops of their own, and either can jump: a value just before and just after each place.
        const auto side = [](const float* s, size_t count, size_t width, float at, bool after, float* o) {
            size_t i = 0;   // the first stop beyond
            while (i < count && (after ? s[i * width] <= at : s[i * width] < at)) ++i;
            const float *q = s + (i ? i - 1 : 0) * width, *r = s + std::min(i, count - 1) * width, d = r[0] - q[0], x = d > 0 ? std::clamp((at - q[0]) / d, 0.f, 1.f) : 0;
            for (size_t c = 1; c < width; ++c) o[c - 1] = q[c] + (r[c] - q[c]) * x;
        };
        std::vector<float> places;
        for (size_t i = 0; i < n; ++i) places.push_back(v[i * 4]);
        for (size_t i = 0; i < alphas; ++i) places.push_back(v[n * 4 + i * 2]);
        std::sort(places.begin(), places.end());
        places.erase(std::unique(places.begin(), places.end()), places.end());
        std::vector<D2D1_GRADIENT_STOP> st;
        for (float at : places) for (bool after : {false, true}) {
            float c[3], o = 1;
            side(v.data(), n, 4, at, after, c);
            if (alphas) side(v.data() + n * 4, alphas, 2, at, after, &o);
            const D2D1_GRADIENT_STOP q{std::clamp(at, 0.f, 1.f), D2D1::ColorF(std::clamp(c[0], 0.f, 1.f), std::clamp(c[1], 0.f, 1.f), std::clamp(c[2], 0.f, 1.f), std::clamp(o, 0.f, 1.f) * opacity)};
            if (!after || memcmp(&q, &st.back(), sizeof q)) st.push_back(q);
        }
        ComPtr<ID2D1GradientStopCollection1> sc;
        if (FAILED(dc->CreateGradientStopCollection(st.data(), UINT32(st.size()), D2D1_COLOR_SPACE_SRGB, D2D1_COLOR_SPACE_SRGB, D2D1_BUFFER_PRECISION_8BPC_UNORM, D2D1_EXTEND_MODE_CLAMP, D2D1_COLOR_INTERPOLATION_MODE_STRAIGHT, &sc))) return nullptr;
        const P2 a = it.c.Two(t), b = it.d.Two(t);
        ComPtr<ID2D1Brush> o;
        if (it.type == 1) {
            ComPtr<ID2D1LinearGradientBrush> l;
            dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({a.x, a.y}, {b.x, b.y}), sc.Get(), &l);
            o = l;
        } else {
            const float r = std::max(Dist(a, b), 1e-3f), hl = std::clamp(it.e.One(t, 0) / 100, -0.99f, 0.99f), ang = std::atan2(b.y - a.y, b.x - a.x) + it.g.One(t, 0) * kRad;
            ComPtr<ID2D1RadialGradientBrush> q;
            dc->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({a.x, a.y}, {std::cos(ang) * hl * r, std::sin(ang) * hl * r}, r, r), sc.Get(), &q);
            o = q;
        }
        return o;
    }
    void Paint(const std::vector<Item>& list, size_t i, const M& m, double t, float opacity) {
        const Item& it = list[i];
        opacity *= std::clamp(it.a.One(t, 100) / 100, 0.f, 1.f);
        if (opacity <= 0) return;
        std::vector<Way> ways;
        Collect(list, i, M::Identity(), t, ways);
        // Modifiers further down the list work on the same paths.
        for (size_t j = i + 1; j < list.size(); ++j) {
            if (list[j].kind == Item::Trim) TrimAll(list[j], t, ways);
            else if (list[j].kind == Item::Round) for (auto& g : ways) RoundOff(g.c, list[j].a.One(t, 0));
        }
        for (const auto* up : above) for (auto* q : *up) if (q->kind == Item::Trim) TrimAll(*q, t, ways); else for (auto& g : ways) RoundOff(g.c, q->a.One(t, 0));
        if (ways.empty() || !Spend()) return;
        const auto g = Geometry(ways, it.even);
        const auto br = Brush(it, t, opacity);
        if (!g || !br) return;
        dc->SetTransform(m);
        if (it.kind == Item::Fill) { dc->FillGeometry(g.Get(), br.Get()); return; }
        const float w = it.b.One(t, 0);
        if (w <= 0) return;
        const auto cap = it.cap == 2 ? D2D1_CAP_STYLE_ROUND : it.cap == 3 ? D2D1_CAP_STYLE_SQUARE : D2D1_CAP_STYLE_FLAT;
        const auto join = it.join == 2 ? D2D1_LINE_JOIN_ROUND : it.join == 3 ? D2D1_LINE_JOIN_BEVEL : D2D1_LINE_JOIN_MITER_OR_BEVEL;
        std::vector<float> dash;
        float sum = 0;
        for (auto& d : it.dash) { dash.push_back(std::max(0.f, d.One(t, 0)) / w); sum += dash.back(); }
        if (dash.size() & 1) dash.insert(dash.end(), dash.begin(), dash.begin() + ptrdiff_t(dash.size()));
        if (sum < 1e-3f) dash.clear();
        ComPtr<ID2D1StrokeStyle> st;
        k.factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(cap, cap, cap, join, std::max(1.f, it.miter), dash.empty() ? D2D1_DASH_STYLE_SOLID : D2D1_DASH_STYLE_CUSTOM, it.dashAt.One(t, 0) / w), dash.empty() ? nullptr : dash.data(), UINT32(dash.size()), &st);
        dc->DrawGeometry(g.Get(), br.Get(), w, st.Get());
    }
    std::vector<std::vector<const Item*>*> above;   // trims and rounded corners of the groups around

    void Shapes(const std::vector<Item>& list, size_t to, const M& m, double t, float opacity) {
        if (opacity <= 0 || ++deep > 40) { if (opacity > 0) --deep; return; }
        for (size_t i = to; i-- > 0 && budget > 0;) {
            const Item& it = list[i];
            if (it.kind == Item::Fill || it.kind == Item::Stroke) Paint(list, i, m, t, opacity);
            else if (it.kind == Item::Group) {
                std::vector<const Item*> mods;
                for (size_t j = i + 1; j < list.size(); ++j) if (list[j].kind == Item::Trim || list[j].kind == Item::Round) mods.push_back(&list[j]);
                if (!mods.empty()) above.insert(above.begin(), &mods);
                const float o = it.tr.Opacity(t);
                size_t paints = 0;
                for (auto& q : it.in) paints += q.kind == Item::Fill || q.kind == Item::Stroke ? 1 : q.kind == Item::Group || q.kind == Item::Repeat ? 2 : 0;
                const bool layer = o < 1 && o > 0 && paints > 1;   // what overlaps in it must not show through
                if (layer) Push(nullptr, o, nullptr);
                Shapes(it.in, it.in.size(), it.tr.At(t) * m, t, layer ? opacity : opacity * o);
                if (layer) dc->PopLayer();
                if (!mods.empty()) above.erase(above.begin());
            } else if (it.kind == Item::Repeat) {
                Copies(it, t, [&](const M& c, float o) { if (Spend()) Shapes(list, i, c * m, t, opacity * std::clamp(o, 0.f, 1.f)); });
                break;
            }
        }
        --deep;
    }

    void Push(ID2D1Geometry* mask, float opacity, ID2D1Brush* brush) {
        dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), mask, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), opacity, brush, D2D1_LAYER_OPTIONS1_NONE), nullptr);
    }

    // ---- layers
    static const Layer* ByIndex(const std::vector<Layer>& ls, int ind) { if (ind >= 0) for (auto& l : ls) if (l.ind == ind) return &l; return nullptr; }
    static M Stand(const std::vector<Layer>& ls, const Layer& l, double t) {
        const Layer* p = ByIndex(ls, l.parent);
        bool deep = l.tr.deep;
        for (int i = 0; p && i < 64 && !deep; ++i) { deep = p->tr.deep; p = ByIndex(ls, p->parent); }
        p = ByIndex(ls, l.parent);
        if (deep) {   // all in space, then seen straight on
            auto of = [&](const Layer& q) { if (q.tr.deep) return q.tr.Deep(t); const M f = q.tr.At(t); return M4(f._11, f._12, 0, 0, f._21, f._22, 0, 0, 0, 0, 1, 0, f._31, f._32, 0, 1); };
            M4 d = of(l);
            for (int i = 0; p && i < 64; ++i) { d = d * of(*p); p = ByIndex(ls, p->parent); }
            return M(d._11, d._12, d._21, d._22, d._41, d._42);
        }
        M m = l.tr.At(t);
        for (int i = 0; p && i < 64; ++i) { m = m * p->tr.At(t); p = ByIndex(ls, p->parent); }
        return m;
    }
    void Comp(const std::vector<Layer>& ls, double t, const M& m, float opacity) {
        if (++deep > 24) { --deep; return; }
        for (size_t i = ls.size(); i-- > 0 && budget > 0;) {
            const Layer& l = ls[i];
            if (l.source || l.hidden) continue;
            const Layer* matte = nullptr;
            if (l.matte) { matte = ByIndex(ls, l.from); if (!matte && i > 0) matte = &ls[i - 1]; }
            One(ls, l, matte, t, m, opacity);
        }
        --deep;
    }
    ComPtr<ID2D1Brush> MatteBrush(const std::vector<Layer>& ls, const Layer& src, int how, double t, const M& m) {
        if (!k.side) {
            ComPtr<ID2D1Device> dev;
            dc->GetDevice(&dev);
            if (!dev || FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &k.side))) return nullptr;
        }
        ComPtr<ID2D1DeviceContext> rec;   // a matte may have a matte
        ComPtr<ID2D1Device> dev;
        k.side->GetDevice(&dev);
        ComPtr<ID2D1CommandList> cl;
        if (FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &rec)) || FAILED(rec->CreateCommandList(&cl))) return nullptr;
        float dx, dy;
        dc->GetDpi(&dx, &dy);
        rec->SetDpi(dx, dy);
        rec->SetTarget(cl.Get());
        rec->BeginDraw();
        ID2D1DeviceContext* was = dc;
        auto ink = solid;
        dc = rec.Get();
        dc->CreateSolidColorBrush(D2D1::ColorF(0), solid.ReleaseAndGetAddressOf());
        // A matte can have one of its own.
        const Layer* own = nullptr;
        if (src.matte) { own = ByIndex(ls, src.from); if (!own && &src > ls.data()) own = &src - 1; }
        One(ls, src, own, t, m, 1);
        rec->EndDraw();
        cl->Close();
        dc = was;
        solid = ink;
        ComPtr<ID2D1Image> img = cl;
        ComPtr<ID2D1Effect> lum, inv, flood;
        if (how >= 3) {
            if (FAILED(dc->CreateEffect(CLSID_D2D1LuminanceToAlpha, &lum))) return nullptr;
            lum->SetInput(0, img.Get());
            lum->GetOutput(img.ReleaseAndGetAddressOf());
        }
        if (how == 2 || how == 4) {
            // Everything except the matte, also outside its edges.
            ComPtr<ID2D1Image> all;
            if (FAILED(dc->CreateEffect(CLSID_D2D1Flood, &flood)) || FAILED(dc->CreateEffect(CLSID_D2D1Composite, &inv))) return nullptr;
            flood->SetValue(D2D1_FLOOD_PROP_COLOR, D2D1::Vector4F(1, 1, 1, 1));
            flood->GetOutput(&all);
            inv->SetValue(D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_DESTINATION_OUT);
            inv->SetInput(0, all.Get());
            inv->SetInput(1, img.Get());
            inv->GetOutput(img.ReleaseAndGetAddressOf());
        }
        ComPtr<ID2D1ImageBrush> b;
        const D2D1_SIZE_F sz = dc->GetSize();
        dc->CreateImageBrush(img.Get(), D2D1::ImageBrushProperties(D2D1::RectF(0, 0, sz.width, sz.height)), &b);
        return b;
    }
    // Several masks, some of them half transparent: put together as pictures.
    ComPtr<ID2D1Brush> MaskBrush(const Layer& l, double t, const M& at) {
        ComPtr<ID2D1Device> dev;
        ComPtr<ID2D1DeviceContext> rec;
        dc->GetDevice(&dev);
        if (!dev || FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &rec))) return nullptr;
        float dx, dy;
        dc->GetDpi(&dx, &dy);
        rec->SetDpi(dx, dy);
        const D2D1_SIZE_F sz = dc->GetSize();
        const D2D1_RECT_F whole = D2D1::RectF(-1, -1, sz.width + 1, sz.height + 1);
        ComPtr<ID2D1SolidColorBrush> ink;
        rec->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &ink);
        ComPtr<ID2D1CommandList> sofar;
        for (auto& mk : l.masks) {
            ComPtr<ID2D1CommandList> one, next;
            if (FAILED(rec->CreateCommandList(&one)) || FAILED(rec->CreateCommandList(&next))) return nullptr;
            const float o = std::clamp(mk.o.One(t, 100) / 100, 0.f, 1.f);
            Way w;
            mk.path.Shape(t, w.c);
            w.m = at;
            w.c.closed = true;
            ComPtr<ID2D1Geometry> g = Geometry({w}, false);
            if (!g) return nullptr;
            rec->SetTarget(one.Get());
            rec->BeginDraw();
            ink->SetOpacity(o);
            if (mk.inv) {
                ComPtr<ID2D1RectangleGeometry> r;
                ComPtr<ID2D1GeometryGroup> all;
                k.factory->CreateRectangleGeometry(whole, &r);
                ID2D1Geometry* two[] = {r.Get(), g.Get()};
                k.factory->CreateGeometryGroup(D2D1_FILL_MODE_ALTERNATE, two, 2, &all);
                if (all) rec->FillGeometry(all.Get(), ink.Get());
            } else rec->FillGeometry(g.Get(), ink.Get());
            rec->EndDraw();
            one->Close();
            rec->SetTarget(next.Get());
            rec->BeginDraw();
            ink->SetOpacity(1);
            if (sofar) rec->DrawImage(sofar.Get());
            else if (mk.mode == 's' || mk.mode == 'i') rec->FillRectangle(whole, ink.Get());
            rec->DrawImage(one.Get(), nullptr, nullptr, D2D1_INTERPOLATION_MODE_LINEAR, mk.mode == 's' ? D2D1_COMPOSITE_MODE_DESTINATION_OUT : mk.mode == 'i' ? D2D1_COMPOSITE_MODE_DESTINATION_IN : mk.mode == 'f' ? D2D1_COMPOSITE_MODE_XOR : D2D1_COMPOSITE_MODE_SOURCE_OVER);
            rec->EndDraw();
            next->Close();
            sofar = next;
        }
        ComPtr<ID2D1ImageBrush> b;
        if (sofar) dc->CreateImageBrush(sofar.Get(), D2D1::ImageBrushProperties(D2D1::RectF(0, 0, sz.width, sz.height)), &b);
        return b;
    }
    ComPtr<ID2D1Geometry> MaskShape(const Layer& l, double t, float& opacity) {
        ComPtr<ID2D1Geometry> all;
        opacity = 1;
        size_t used = 0;
        for (auto& mk : l.masks) {
            const float o = std::clamp(mk.o.One(t, 100) / 100, 0.f, 1.f);
            Way w;
            mk.path.Shape(t, w.c);
            w.m = M::Identity();
            w.c.closed = true;
            if (o <= 0) w.c = {};
            ComPtr<ID2D1Geometry> g = Geometry({w}, false);
            if (!g) continue;
            auto combine = [&](ID2D1Geometry* a, ID2D1Geometry* b, D2D1_COMBINE_MODE mode) {
                ComPtr<ID2D1PathGeometry> r;
                ComPtr<ID2D1GeometrySink> s;
                if (FAILED(k.factory->CreatePathGeometry(&r)) || FAILED(r->Open(&s))) return ComPtr<ID2D1Geometry>();
                a->CombineWithGeometry(b, mode, nullptr, 0.05f, s.Get());
                s->Close();
                return ComPtr<ID2D1Geometry>(r);
            };
            auto everything = [&] { ComPtr<ID2D1RectangleGeometry> r; k.factory->CreateRectangleGeometry(D2D1::RectF(-1e5f, -1e5f, 1e5f, 1e5f), &r); return ComPtr<ID2D1Geometry>(r); };
            if (mk.inv) g = combine(everything().Get(), g.Get(), D2D1_COMBINE_MODE_EXCLUDE);
            if (!all) all = mk.mode == 's' ? combine(everything().Get(), g.Get(), D2D1_COMBINE_MODE_EXCLUDE) : g;
            else all = combine(all.Get(), g.Get(), mk.mode == 's' ? D2D1_COMBINE_MODE_EXCLUDE : mk.mode == 'i' ? D2D1_COMBINE_MODE_INTERSECT : mk.mode == 'f' ? D2D1_COMBINE_MODE_XOR : D2D1_COMBINE_MODE_UNION);
            if (++used == 1 && mk.mode != 's') opacity = o; else opacity = 1;
        }
        return all;
    }
    void One(const std::vector<Layer>& ls, const Layer& l, const Layer* matte, double t, const M& m, float opacity) {
        if (t < l.ip || t >= l.op || !Spend()) return;
        const float o = l.tr.Opacity(t) * opacity;
        if (o <= 0 || l.ty == 3) return;
        const M at = Stand(ls, l, t) * m;
        int pushed = 0;
        if (matte) {
            const auto b = MatteBrush(ls, *matte, l.matte, t, m);
            if (!b) return;
            dc->SetTransform(D2D1::IdentityMatrix());
            Push(nullptr, 1, b.Get());
            ++pushed;
        }
        if (!l.masks.empty()) {
            float mo = 1;
            bool part = false;   // anything but one mask that adds
            for (auto& q : l.masks) part |= q.o.One(t, 100) < 100 && (l.masks.size() > 1 || q.mode == 's');
            if (part) { if (const auto b = MaskBrush(l, t, at)) { dc->SetTransform(D2D1::IdentityMatrix()); Push(nullptr, 1, b.Get()); ++pushed; } }
            else if (const auto g = MaskShape(l, t, mo)) { dc->SetTransform(at); Push(g.Get(), mo, nullptr); ++pushed; }
        }
        float inner = o;
        if (o < 1 && (l.ty == 0 || l.ty == 4)) { Push(nullptr, o, nullptr); ++pushed; inner = 1; }
        dc->SetTransform(at);
        switch (l.ty) {
        case 0:
            if (l.asset >= 0 && f.assets[size_t(l.asset)].comp) {
                double g = (t - l.st) / l.sr;
                if (l.remap.n) {
                    g = double(l.remap.One(t, 0)) * f.fps;
                    double end = 0;   // the very end still shows the last frame
                    for (auto& q : f.assets[size_t(l.asset)].layers) end = std::max(end, std::min(q.op, 1e9));
                    if (std::fabs(g - end) < 1e-3 || std::fabs(g - l.op) < 1e-3) g -= 1;
                }
                dc->PushAxisAlignedClip(D2D1::RectF(0, 0, l.w, l.h), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                Comp(f.assets[size_t(l.asset)].layers, g, at, inner);
                dc->PopAxisAlignedClip();
            }
            break;
        case 1: { auto c = l.solid; c.a = inner; solid->SetColor(c); dc->FillRectangle(D2D1::RectF(0, 0, l.w, l.h), solid.Get()); break; }
        case 2: Picture(l, inner); break;
        case 4: Shapes(l.items, l.items.size(), at, t, inner); break;
        case 5: Text(l, at, t, inner); break;
        default: break;
        }
        while (pushed--) dc->PopLayer();
    }
    void Picture(const Layer& l, float opacity) {
        if (l.asset < 0) return;
        const Asset& a = f.assets[size_t(l.asset)];
        if (a.picture.empty()) return;
        auto& b = k.pictures[l.asset];
        if (!b) {
            ComPtr<IStream> st;
            ComPtr<IWICBitmapDecoder> d;
            ComPtr<IWICBitmapFrameDecode> fr;
            std::vector<uint32_t> px;
            UINT w = 0, h = 0;
            st.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(a.picture.data()), UINT(a.picture.size())));
            if (!st || FAILED(k.wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &d)) || FAILED(d->GetFrame(0, &fr)) || FAILED(CopyToPbgra(k.wic.Get(), fr.Get(), w, h, px, 1ull << 25))) return;
            dc->CreateBitmap(D2D1::SizeU(w, h), px.data(), w * 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &b);
            if (!b) return;
        }
        // The picture keeps its shape within the size the file gives it.
        const D2D1_SIZE_F s = b->GetSize();
        const float w = a.w > 0 ? a.w : s.width, h = a.h > 0 ? a.h : s.height, q = std::min(w / s.width, h / s.height);
        const float x = (w - s.width * q) / 2, y = (h - s.height * q) / 2;
        // Drawn very small, the good filter asks for more room than there is and the whole frame fails.
        M m;
        dc->GetTransform(&m);
        const float least = std::min(std::hypot(m._11, m._12), std::hypot(m._21, m._22)) * q;
        dc->DrawBitmap(b.Get(), D2D1::RectF(x, y, x + s.width * q, y + s.height * q), opacity, least < 0.05f ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }
    // Letters drawn from the file when it brings them, else with a font of this PC.
    void Text(const Layer& l, const M& at, double t, float opacity) {
        const Words* w = nullptr;
        for (auto& q : l.words) if (!w || q.t <= t) w = &q;
        if (!w || w->text.empty() || w->size <= 0) return;
        const auto fi = f.fonts.find(w->font);
        const Font font = fi != f.fonts.end() ? fi->second : Font{w->font, L"", 400, 75};
        const std::wstring key = font.family + L"|" + font.style;
        const float k100 = w->size / 100, track = w->track / 1000 * w->size;
        ComPtr<IDWriteTextFormat> tf;
        const bool slant = font.style.find(L"talic") != std::wstring::npos;
        if (k.dw) k.dw->CreateTextFormat(font.family.empty() ? L"Segoe UI" : font.family.c_str(), nullptr, DWRITE_FONT_WEIGHT(int(font.weight)), slant ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, w->size, L"", &tf);
        if (tf) tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        auto layout = [&](const std::wstring& s) {
            ComPtr<IDWriteTextLayout> tl;
            ComPtr<IDWriteTextLayout1> t1;
            if (!tf || FAILED(k.dw->CreateTextLayout(s.c_str(), UINT32(s.size()), tf.Get(), 1e6f, 1e6f, &tl))) return tl;
            if (track && SUCCEEDED(tl.As(&t1))) t1->SetCharacterSpacing(0, track, 0, {0, UINT32(s.size())});
            return tl;
        };
        auto measure = [&](const std::wstring& s) { DWRITE_TEXT_METRICS tm{}; if (auto tl = layout(s)) tl->GetMetrics(&tm); return tm.widthIncludingTrailingWhitespace; };
        auto glyph = [&](wchar_t c) { const auto g = f.glyphs.find({key, c}); return g == f.glyphs.end() ? nullptr : &g->second; };
        // The file brings its own letters: only what it left out comes from this PC. Else whole lines do.
        bool own = false;
        for (wchar_t c : w->text) own |= c > L' ' && glyph(c);
        std::map<wchar_t, float> widths;
        auto width = [&](wchar_t c) {
            if (const Glyph* g = glyph(c)) return g->w * k100 + track;
            auto& x = widths[c];
            if (!x) x = std::max(1e-3f, measure(std::wstring(1, c)));
            return x;
        };
        std::vector<std::pair<std::wstring, float>> lines(1);
        size_t gap = std::wstring::npos;    // where the line can be broken
        for (wchar_t c : w->text) {
            if (c == L'\r' || c == L'\n' || c == 3) { lines.emplace_back(); gap = std::wstring::npos; continue; }
            if (c == L' ') gap = lines.back().first.size();
            const float a = width(c);
            if (w->box && w->area.x > 0 && c != L' ' && lines.back().second + a - track > w->area.x && gap != std::wstring::npos) {
                std::wstring rest = lines.back().first.substr(gap + 1);
                lines.back().first.resize(gap);
                lines.back().second = 0;
                for (wchar_t q : lines.back().first) lines.back().second += width(q);
                lines.emplace_back(rest, 0.f);
                for (wchar_t q : rest) lines.back().second += width(q);
                gap = std::wstring::npos;
            }
            lines.back().first += c;
            lines.back().second += a;
        }
        const D2D1_COLOR_F fill = D2D1::ColorF(w->color[0], w->color[1], w->color[2], opacity), line = D2D1::ColorF(w->line[0], w->line[1], w->line[2], opacity);
        float y = -w->shift + (w->box ? w->at.y + w->size * font.ascent / 100 : 0);
        for (auto& ln : lines) {
            const float full = (own ? ln.second : measure(ln.first)) - track, a = w->box ? w->at.x : 0, area = w->box ? w->area.x : 0;
            float x = a + (w->just == 1 ? area - full : w->just == 2 ? (area - full) / 2 : 0);
            auto put = [&](ID2D1Geometry* g, const M& where) {
                dc->SetTransform(where * at);
                auto stroke = [&] { if (w->stroke > 0) { solid->SetColor(line); dc->DrawGeometry(g, solid.Get(), w->stroke); } };
                if (!w->over) stroke();
                if (w->filled) { solid->SetColor(fill); dc->FillGeometry(g, solid.Get()); }
                if (w->over) stroke();
            };
            auto system = [&](const std::wstring& s) {
                auto tl = layout(s);
                ComPtr<ID2D1PathGeometry> pg;
                ComPtr<ID2D1GeometrySink> sink;
                DWRITE_LINE_METRICS lm{};
                UINT32 n = 0;
                if (!tl || !Spend(int(s.size())) || FAILED(k.factory->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sink))) return;
                Outlines o(sink.Get());
                sink->SetFillMode(D2D1_FILL_MODE_WINDING);
                tl->GetLineMetrics(&lm, 1, &n);
                tl->Draw(nullptr, &o, 0, -lm.baseline);
                if (SUCCEEDED(sink->Close())) put(pg.Get(), M::Translation(x, y));
            };
            if (!own) { system(ln.first); y += w->lead; continue; }
            for (wchar_t c : ln.first) {
                if (!Spend()) return;
                if (const Glyph* gl = glyph(c)) {
                    std::vector<Way> ways;
                    Collect(gl->items, gl->items.size(), M::Scale(k100, k100), t, ways);
                    if (!ways.empty()) if (auto g = Geometry(ways, false)) put(g.Get(), M::Translation(x, y));
                } else if (c != L' ') system(std::wstring(1, c));
                x += width(c);
            }
            y += w->lead;
        }
    }
};

bool File::Draw(ID2D1DeviceContext* dc, Kept& kept, double frame, double mostMs) const {
    Painter p{*this, kept, dc, NowMs() + mostMs};
    if (FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(0), &p.solid))) return false;
    M base;
    dc->GetTransform(&base);
    dc->PushAxisAlignedClip(D2D1::RectF(0, 0, w, h), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    p.Comp(layers, in + frame, base, 1);
    dc->SetTransform(base);
    dc->PopAxisAlignedClip();
    return p.budget > 0;
}

unsigned File::Best(ID2D1Factory* d2d, IWICImagingFactory* wic) const {
    const unsigned n = Count();
    if (n < 2) return 0;
    unsigned best = n / 2;
    uint64_t most = 0;
    for (unsigned part : {6u, 9u, 3u, 11u, 1u}) {   // twelfths of the way
        const unsigned at = std::min(n - 1, unsigned(uint64_t(n) * part / 12));
        ComPtr<IWICBitmap> b;
        std::vector<uint32_t> px;
        UINT pw = 0, ph = 0;
        const float k = 48 / std::max(w, h);
        if (FAILED(LottiePicture(*this, d2d, wic, at, std::max(1u, unsigned(w * k)), std::max(1u, unsigned(h * k)), b)) || FAILED(CopyToPbgra(wic, b.Get(), pw, ph, px))) continue;
        uint64_t sum = 0;
        for (size_t i = 0; i < px.size(); ++i) sum += (px[i] >> 24) + (i && ((px[i] ^ px[i - 1]) & 0xE0E0E0) ? 60 : 0);
        if (sum > most * 5 / 4) { most = sum; best = at; }
    }
    return best;
}
} // namespace

HRESULT LottiePicture(const Lottie& l, ID2D1Factory* d2d, IWICImagingFactory* wic, unsigned frame, unsigned w, unsigned h, ComPtr<IWICBitmap>& out) {
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<ID2D1DeviceContext> dc;
    HRESULT hr = wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &out);
    if (SUCCEEDED(hr)) hr = d2d->CreateWicBitmapRenderTarget(out.Get(), D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96), &rt);
    if (SUCCEEDED(hr)) hr = rt.As(&dc);
    if (FAILED(hr)) return hr;
    auto kept = Lottie::Keep(dc.Get(), wic, nullptr);
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    dc->SetTransform(D2D1::Matrix3x2F::Scale(w / l.w, h / l.h));
    l.Draw(dc.Get(), *kept, frame);
    hr = dc->EndDraw();
    if (FAILED(hr)) Log(L"image.lottie: frame %u can't be drawn (0x%08X)", frame, hr);
    return hr;
}

std::shared_ptr<Lottie> Lottie::Open(const std::wstring& path, const std::wstring& ext, std::wstring& err, size_t which) {
    auto f = std::make_shared<File>();
    std::string text;
    std::function<std::string(const std::string&)> inside;
    auto zip = std::make_shared<proj::ZipReader>();
    std::vector<InfoRow> more;
    if (ext == L"lottie" && zip->OpenFile(path, &err)) {
        f->kind = L"dotLottie";
        std::string man, id;
        Json m;
        if (const auto* e = zip->Find("manifest.json"); e && zip->Read(*e, man, 1 << 20) && proj::ParseJson(man, m) && m["animations"].IsArr()) {
            // The one the file asks for comes first.
            const std::string first = m["initial"]["animation"].Str(m["activeAnimationId"].Str());
            std::vector<std::string> ids;
            for (auto& a : m["animations"].arr) if (const std::string s = a["id"].Str(); !s.empty() && ids.size() < 1000) ids.insert(s == first ? ids.begin() : ids.end(), s);
            if (which < ids.size()) id = ids[which];
            for (auto& s : ids) f->all.push_back(Wide(s).substr(0, 60));
            f->which = which;
            if (const std::string g = m["generator"].Str(); !g.empty()) more.push_back({L"Packed by", Wide(g).substr(0, 80)});
        }
        const proj::ZipEntry* e = nullptr;
        for (const std::string& d : {std::string("animations/"), std::string("a/")}) {
            if (!id.empty() && !e) e = zip->Find(d + id + ".json");
            if (!e) for (auto& z : zip->Entries()) if (!e && z.name.rfind(d, 0) == 0 && z.name.size() > 5 && z.name.compare(z.name.size() - 5, 5, ".json") == 0) e = &z;
        }
        if (!e || !zip->Read(*e, text, kMaxBytes)) { err = L"no animation in the file"; return nullptr; }
        if (f->all.size() > 1) more.push_back({L"Shown", Format(L"%s, %zu of %zu", f->all[std::min(which, f->all.size() - 1)].c_str(), which + 1, f->all.size())});
        inside = [zip](const std::string& p) {
            std::string o;
            const std::string n = p.substr(p.find_last_of("/\\") + 1);
            for (const char* d : {"images/", "i/"}) if (const auto* z = zip->Find(d + n)) { zip->Read(*z, o, 32u << 20); break; }
            return o;
        };
    } else {
        err.clear();   // a .lottie can be plain text too
        f->kind = ext == L"tgs" ? L"Telegram sticker" : L"Lottie";
        std::vector<uint8_t> b;
        if (!ReadWholeFile(path, b, kMaxBytes)) { err = L"can't read the file"; return nullptr; }
        b = SvgSource(std::move(b), kMaxBytes);   // unpacked, UTF-8
        text.assign(b.begin(), b.end());
    }
    Json j;
    const size_t a = text.rfind("\xEF\xBB\xBF", 0) == 0 ? 3 : 0;
    if (text.empty() || !proj::ParseJson(std::string_view(text).substr(a), j)) { err = L"the animation can't be read"; return nullptr; }
    if (!f->Take(j, inside, err)) return nullptr;
    for (auto& r : more) f->rows.push_back(std::move(r));
    return f;
}

} // namespace glimpse::img
