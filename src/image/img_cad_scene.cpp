// Pluto image module - unfolds the blocks of a drawing into one flat list, as seen from one direction (img_cad.h).
#include "image/img_cad.h"
#include <algorithm>

namespace glimpse::cad {
namespace {

constexpr size_t kMaxItems = 3'000'000, kMaxPts = 14'000'000, kMaxSteps = 6'000'000;

class Folder {
    const Doc& d;
    Scene& s;
    const Stop& stop;
    P3 toward_;
    std::vector<uint8_t> seen_;      // per layer: visible as saved
    std::vector<uint8_t> inside_;    // blocks being unfolded, against a block that holds itself
    std::map<std::pair<uint16_t, uint16_t>, uint16_t> chainAt_;
    size_t steps_ = 0;
    double near_ = 1e300, far_ = -1e300;
    bool counts_ = true;

    struct Above { uint16_t layer = 0, chain = 0; int colour = 7; int16_t line = 0, weight = -3; float dash = 1; };

    P2 Flat2(P3 p) const { return {Dot(p, s.right), Dot(p, s.up)}; }
    P2 See(P3 p) {
        const P2 q = Flat2(p);
        if (counts_) { const double z = Dot(p, toward_); near_ = std::min(near_, z); far_ = std::max(far_, z); }
        return q;
    }
    void Push(Item& i, const Box& b) {
        i.lo = b.lo; i.hi = b.hi;
        s.items.push_back(i);
    }

    bool Full() {
        if (s.items.size() >= kMaxItems || s.pts.size() >= kMaxPts || ++steps_ > kMaxSteps) { s.cut = true; return true; }
        return (steps_ & 0x3FFF) == 0 && stop && stop();
    }

    void Walk(int block, const Frame& f, const Above& up, int depth) {
        if (block < 0 || size_t(block) >= d.blocks.size() || depth > 24 || inside_[size_t(block)]) return;
        inside_[size_t(block)] = 1;
        const auto& b = d.blocks[size_t(block)];
        std::vector<uint32_t> order;
        if (!b.order.empty()) {   // "bring to front": the parts swap places
            order.resize(b.parts.size());
            std::vector<uint64_t> key(b.parts.size());
            for (size_t i = 0; i < b.parts.size(); ++i) { order[i] = uint32_t(i); const auto k = b.order.find(b.parts[i].handle); key[i] = k == b.order.end() ? b.parts[i].handle : k->second; }
            std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t c) { return key[a] < key[c]; });
        }
        for (size_t i = 0; i < b.parts.size() && !Full(); ++i) One(b.parts[order.empty() ? i : order[i]], f, up, depth);
        inside_[size_t(block)] = 0;
    }

    void One(const Part& p, const Frame& f, const Above& up, int depth) {
        Item i;
        i.kind = p.kind;
        i.layer = p.look.layer == 0 && depth ? up.layer : p.look.layer;
        const Layer& l = d.layers[i.layer];
        i.chain = up.chain;
        i.colour = p.look.colour == kByLayer ? l.colour : p.look.colour == kByBlock ? up.colour : p.look.colour;
        i.line = p.look.line == -1 ? l.line : p.look.line == -2 ? up.line : p.look.line;
        i.weight = p.look.weight == -1 ? l.weight : p.look.weight == -2 ? up.weight : p.look.weight;
        i.dash = p.look.ltScale * up.dash;
        const bool before = counts_;
        counts_ = counts_ && seen_[i.layer];
        Box box;
        switch (p.kind) {
        case Kind::Line: case Kind::Loop:
            i.at = uint32_t(s.pts.size()); i.n = p.n;
            for (uint32_t k = 0; k < p.n; ++k) { const P2 q = See(f.At(d.pts[p.at + k])); s.pts.push_back(q); box.Add(q); }
            i.width = p.width > 0 ? float(p.width * std::sqrt(std::abs(f.x.x * f.y.y - f.x.y * f.y.x) + 1e-300)) : 0;
            if (i.width > 0) { const double h = i.width / 2; box.Add({box.lo.x - h, box.lo.y - h}); box.Add({box.hi.x + h, box.hi.y + h}); }
            Push(i, box);
            break;
        case Kind::Arc: {
            const ArcDef& a = d.arcs[p.at];
            const Arc2 q{See(f.At(a.c)), Flat2(f.Dir(a.u)), Flat2(f.Dir(a.v)), a.a0, a.a1};
            if (a.a1 - a.a0 > 6.28318) {
                const double x = std::hypot(q.u.x, q.v.x), y = std::hypot(q.u.y, q.v.y);
                box.Add({q.c.x - x, q.c.y - y}); box.Add({q.c.x + x, q.c.y + y});
            } else for (int k = 0; k <= 24; ++k) { const double t = a.a0 + (a.a1 - a.a0) * k / 24; box.Add({q.c.x + q.u.x * std::cos(t) + q.v.x * std::sin(t), q.c.y + q.u.y * std::cos(t) + q.v.y * std::sin(t)}); }
            i.at = uint32_t(s.arcs.size());
            s.arcs.push_back(q);
            Push(i, box);
            break;
        }
        case Kind::Fill: case Kind::Mask: case Kind::Hatch: {
            const HatchDef* h = p.kind == Kind::Hatch ? &d.hatches[p.at] : nullptr;
            const uint32_t from = h ? h->loop : p.at, count = h ? h->loops : p.n;
            const Frame g = h ? f.Of(h->frame) : f;
            const auto at = uint32_t(s.loops.size());
            for (uint32_t k = 0; k < count; ++k) {
                const LoopDef& q = d.loops[from + k];
                s.loops.push_back({uint32_t(s.pts.size()), q.n});
                for (uint32_t m = 0; m < q.n; ++m) { const P2 v = See(g.At(d.pts[q.at + m])); s.pts.push_back(v); box.Add(v); }
            }
            i.n = count;
            if (h) { i.at = uint32_t(s.flats.size()); s.flats.push_back({Flat2(g.o), Flat2(g.x), Flat2(g.y), p.at}); i.width = 0; i.n = at; }
            else i.at = at;
            Push(i, box);
            break;
        }
        case Kind::Text: {
            const TextDef& t = d.texts[p.at];
            const Flat q{See(f.At(t.at)), Flat2(f.Dir(t.x)), Flat2(f.Dir(t.y)), p.at};
            // Its real size is known once it is laid out. This is close enough to find it.
            size_t lines = 1, most = 0, run = 0;
            for (wchar_t c : t.s) { if (c == L'\n') { ++lines; most = std::max(most, run); run = 0; } else ++run; }
            most = std::max(most, run);
            double w = double(most) * t.height * t.widen * 0.85, h = t.height * (1 + double(lines - 1) * 1.67 * t.spacing);
            if (t.block && t.wrap > 0 && w > t.wrap) { h = t.height * (1 + (double(lines) + std::ceil(w / t.wrap) - 2) * 1.67 * t.spacing); w = t.wrap; }
            const int side = t.h == 1 || t.h == 4 ? 1 : t.h == 2 ? 2 : 0;
            const double x0 = side == 1 ? -w / 2 : side == 2 ? -w : 0, y0 = t.h == 4 || t.v == 2 ? -h / 2 : t.v == 3 ? -h : 0;
            for (const P2 c : {P2{x0, y0}, P2{x0 + w, y0}, P2{x0, y0 + h}, P2{x0 + w, y0 + h}}) box.Add({q.o.x + q.x.x * c.x + q.y.x * c.y, q.o.y + q.x.y * c.x + q.y.y * c.y});
            if (t.h == 3 || t.h == 5) box.Add(Flat2(f.At(t.to)));
            i.at = uint32_t(s.flats.size());
            s.flats.push_back(q);
            Push(i, box);
            break;
        }
        case Kind::Dot:
            i.at = uint32_t(s.pts.size()); i.n = 1;
            s.pts.push_back(See(f.At(d.pts[p.at]))); box.Add(s.pts.back());
            Push(i, box);
            break;
        case Kind::Ray: {
            const RayDef& r = d.rays[p.at];
            i.at = uint32_t(s.pts.size()); i.n = r.both ? 2 : 1;
            s.pts.push_back(Flat2(f.At(r.from))); s.pts.push_back(Flat2(f.Dir(r.dir)));
            i.lo = {-1e300, -1e300}; i.hi = {1e300, 1e300};
            s.items.push_back(i);
            break;
        }
        case Kind::View: {
            const ViewDef& v = d.views[p.at];
            box.Add({v.at.x - v.w / 2, v.at.y - v.h / 2}); box.Add({v.at.x + v.w / 2, v.at.y + v.h / 2});
            i.at = p.at;
            Push(i, box);
            break;
        }
        case Kind::Insert: {
            const InsertDef& n = d.inserts[p.at];
            if (n.block < 0 || size_t(n.block) >= d.blocks.size()) break;
            Above in;
            in.layer = i.layer; in.colour = i.colour; in.line = i.line; in.weight = i.weight; in.dash = up.dash;
            counts_ = before && !l.frozen && !(n.whole && l.off);   // switched off: what lies on other layers stays
            const uint16_t link = i.layer | (n.whole ? kWhole : 0);
            const auto [c, fresh] = chainAt_.try_emplace({up.chain, link}, uint16_t(s.chains.size()));
            if (fresh) {
                if (s.chains.size() < 65000) { auto v = s.chains[up.chain]; if (std::find(v.begin(), v.end(), link) == v.end()) v.push_back(link); s.chains.push_back(std::move(v)); }
                else c->second = up.chain;
            }
            in.chain = c->second;
            const Frame g = f.Of(n.frame);
            const P3 base = d.blocks[size_t(n.block)].base;
            const bool spread = n.dx != 0 || n.dy != 0;
            for (int r = 0; r < (n.dy != 0 ? n.rows : 1) && !Full(); ++r)
                for (int k = 0; k < (n.dx != 0 ? n.cols : 1) && !Full(); ++k) {
                    Frame at = g;
                    at.o = g.At((spread ? P3{n.dx * k, n.dy * r, 0} : P3{}) - base);
                    Walk(n.block, at, in, depth + 1);
                }
            break;
        }
        }
        counts_ = before;
    }

public:
    Folder(const Doc& doc, Scene& scene, const Stop& st) : d(doc), s(scene), stop(st), inside_(doc.blocks.size()) {
        for (auto& l : d.layers) seen_.push_back(!l.off && !l.frozen);
        s.chains.push_back({});
    }
    bool Run(int block, P3 dir) {
        toward_ = Unit(dir);
        const bool top = std::abs(toward_.x) < 1e-6 && std::abs(toward_.y) < 1e-6;
        s.right = top ? P3{toward_.z < 0 ? -1. : 1., 0, 0} : Unit(Cross({0, 0, 1}, toward_));
        s.up = Cross(toward_, s.right);
        Walk(block, {}, {}, 0);
        s.depth = far_ > near_ ? far_ - near_ : 0;
        return !(stop && stop());
    }
};

} // namespace

std::shared_ptr<Scene> Unfold(const Doc& d, int block, P3 dir, const Stop& stop) {
    auto s = std::make_shared<Scene>();
    return Folder(d, *s, stop).Run(block, dir) ? s : nullptr;
}

Shown AsSaved(const Doc& d) {
    Shown s;
    for (auto& l : d.layers) { s.off.push_back(l.off); s.frozen.push_back(l.frozen); }
    return s;
}

P3 FirstView(const Doc& d) {
    // A drawing that was last looked at from the side is one with height. A flat one is shown from the top whatever it says.
    if (std::abs(d.saved.z) > 0.9999 || Len(d.saved) < 0.5) return {0, 0, 1};
    P3 lo{1e300, 1e300, 1e300}, hi = lo * -1;
    auto add = [&](P3 p) { lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)}; hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)}; };
    for (auto& p : d.pts) add(p);
    for (auto& a : d.arcs) add(a.c);
    return lo.x <= hi.x && hi.z - lo.z > std::max(hi.x - lo.x, hi.y - lo.y) * 0.02 ? d.saved : P3{0, 0, 1};
}

std::shared_ptr<Sheet> OpenSheet(Tools& t, std::shared_ptr<const Doc> d, int space, P3 dir, const Stop& stop) {
    auto r = std::make_shared<Sheet>();
    const Space& sp = d->spaces[size_t(space)];
    r->doc = d;
    r->paper = sp.paper;
    auto own = Unfold(*d, sp.block, sp.paper ? P3{0, 0, 1} : dir, stop);
    if (!own) return nullptr;
    Measure(t, *d, *own, stop);
    r->scene = own;
    Box b = r->scene->box;
    if (sp.paper) {
        r->through.resize(d->views.size());
        std::vector<std::shared_ptr<const Scene>> done;
        std::vector<P3> dirs;
        for (auto& i : r->scene->items) {
            if (i.kind != Kind::View) continue;
            const P3 want = d->views[i.at].dir;
            size_t k = 0;
            while (k < dirs.size() && Len(dirs[k] - want) > 1e-6) ++k;
            if (k == dirs.size()) {
                if (dirs.size() >= 8) continue;
                auto m = Unfold(*d, 0, want, stop);
                if (!m) return nullptr;
                dirs.push_back(want); done.push_back(m);
            }
            r->through[i.at] = done[k];
        }
    }
    if (b.Empty()) for (auto& i : r->scene->items) if (i.lo.x > -1e299) { b.Add(i.lo); b.Add(i.hi); }   // everything is switched off
    if (b.Empty()) b = {{0, 0}, {1, 1}};
    double w = b.hi.x - b.lo.x, h = b.hi.y - b.lo.y;
    const double most = std::max({w, h, 1e-9});
    const double pad = most * 0.03, least = most / 12;   // one long line is still a picture
    if (w < least) { b.lo.x -= (least - w) / 2; b.hi.x += (least - w) / 2; }
    if (h < least) { b.lo.y -= (least - h) / 2; b.hi.y += (least - h) / 2; }
    b.lo.x -= pad; b.lo.y -= pad; b.hi.x += pad; b.hi.y += pad;
    r->box = b;
    return r;
}

} // namespace glimpse::cad
