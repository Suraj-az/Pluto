// Pluto "model" module - one mesh of a .blend file as GPU buffers: corner normals (flat faces, sharp edges, auto smooth),
// vertices merged where everything agrees, triangles grouped by material slot, coarser levels for small pictures.
// Reads the file's arrays in place. Any thread.
#include "model/model_blend_mesh.h"
#include "core/util.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace glimpse::model {
namespace {

using Ref = BlendFile::Ref;
using Block = BlendFile::Block;

// One attribute array: 5.0 attribute storage, before that CustomData layers.
struct Layer {
    const uint8_t* p = nullptr;
    size_t len = 0, stride = 0;
    int type = 0;            // CustomData type numbers (48 float3, 49 float2, 17 / 47 colours, 16 MLoopUV)
    bool single = false;     // one value for all
    bool corner = true;      // per corner, not per vertex
    std::string name;
    explicit operator bool() const { return p != nullptr; }
};

class MeshReader {
public:
    MeshReader(const BlendFile& f, const Block& mesh) : f(f), me(f.Elem(mesh, 0)) {
        if (!me) return;
        nv = Count("totvert", "verts_num");
        nf = Count("totpoly", "faces_num");
        nc = Count("totloop", "corners_num");
        ne = Count("totedge", "edges_num");
    }
    const BlendFile& f;
    Ref me;
    size_t nv = 0, nf = 0, nc = 0, ne = 0;

    size_t Count(const char* a, const char* b) const { return size_t(std::max(0, f.Int(me, f.Has(me, a) ? a : b))); }
    // Every layer of a domain (vdata, edata, pdata, ldata).
    void Layers(const char* domain, std::vector<Layer>& out) const {
        static const char* kDom[] = {"vdata", "edata", "pdata", "ldata"};   // AttrDomain: point, edge, face, corner
        int dom = 0;
        for (int i = 0; i < 4; ++i) if (!std::strcmp(domain, kDom[i])) dom = i;
        Ref st = f.Sub(me, "attribute_storage");
        const Block* ab = f.At(f.Ptr(st, "dna_attributes"));
        for (size_t i = 0; ab && i < size_t(f.Int(st, "dna_attributes_num")); ++i) {
            Ref a = f.Elem(*ab, i);
            if (!a || f.Int(a, "domain") != dom) continue;
            static const int kType[13] = {50, 45, 46, 11, 0, 10, 49, 48, 0, 17, 47, 0, 0};
            static const size_t kSize[13] = {1, 1, 4, 4, 8, 4, 8, 12, 64, 4, 16, 16, 0};
            int t = f.Int(a, "data_type");
            Layer l;
            l.name = f.Str(a, "name");
            if (t >= 0 && t < 13) { l.type = kType[t]; l.stride = kSize[t]; }
            Ref arr = f.Follow(a, "data");
            l.single = f.Int(a, "storage_type") == 1 || f.Int(arr, "is_single") != 0;
            if (const Block* b = f.Peek(f.Ptr(arr, "data"))) { l.p = b->data; l.len = b->len; }
            l.corner = dom == 3;
            if (l.p && l.stride) out.push_back(std::move(l));
        }
        Ref cd = f.Sub(me, domain);
        const Block* lb = f.At(f.Ptr(cd, "layers"));
        for (int i = 0; lb && i < f.Int(cd, "totlayer"); ++i) {
            Ref c = f.Elem(*lb, size_t(i));
            if (!c) break;
            Layer l;
            l.name = f.Str(c, "name");
            l.type = f.Int(c, "type");
            l.stride = l.type == 48 ? 12 : l.type == 49 ? 8 : l.type == 17 ? 4 : l.type == 47 ? 16 : l.type == 16 ? 12 : l.type == 11 ? 4 : l.type == 50 ? 1 : 0;
            if (const Block* b = f.Peek(f.Ptr(c, "data"))) { l.p = b->data; l.len = b->len; }
            l.corner = dom == 3;
            if (l.p) out.push_back(std::move(l));
        }
    }
    static const Layer* Named(const std::vector<Layer>& v, const std::string& n) {
        for (auto& l : v) if (l.name == n) return &l;
        return nullptr;
    }
    static const Layer* Typed(const std::vector<Layer>& v, int t) {
        for (auto& l : v) if (l.type == t) return &l;
        return nullptr;
    }
    // Positions: pointer and distance between two.
    bool Positions(const uint8_t*& p, size_t& stride) const {
        std::vector<Layer> v;
        Layers("vdata", v);
        if (const Layer* l = Named(v, "position"); l && l->len >= nv * 12) { p = l->p; stride = 12; return true; }
        const Block* b = f.Peek(f.Ptr(me, "mvert"));
        if (!b) { if (const Layer* l = Typed(v, 0)) { const BlendFile::Struct* mv = f.Find("MVert"); stride = mv ? size_t(mv->size) : 16; p = l->p; return l->len >= nv * stride; } return false; }
        const BlendFile::Struct* mv = f.Find("MVert");
        stride = mv ? size_t(mv->size) : 16;
        p = b->data;
        return b->len >= nv * stride;
    }
};

inline float Hash01(uint32_t x) { x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16; return float(x >> 8) / 16777216.f; }

// Catmull-Clark, one step at a time, in place. Corner data (UV maps, colours) is interpolated along.
struct Subdiv {
    std::vector<float>* pos = nullptr;
    std::vector<int>*cv = nullptr, *face = nullptr, *mat = nullptr;
    std::vector<uint8_t>* flat = nullptr;
    std::vector<std::vector<float>*> uv;        // 2 per corner
    std::vector<std::vector<uint32_t>*> col;
    bool simple = false;
    int axis = -1;
    std::unordered_map<uint64_t, float> crease;
    static uint64_t Key(int a, int b) { return a < b ? uint64_t(uint32_t(a)) << 32 | uint32_t(b) : uint64_t(uint32_t(b)) << 32 | uint32_t(a); }
    void Crease(int a, int b, float w) { crease[Key(a, b)] = w; }

    bool Step() {
        const std::vector<float>& P = *pos;
        const std::vector<int>&C = *cv, &F = *face;
        const size_t nv = P.size() / 3, nf = F.size() - 1, nc = C.size();
        if (nc > (size_t(1) << 27)) return false;
        struct E { int a, b, f0, f1, n; float w; };
        std::vector<E> es;
        std::unordered_map<uint64_t, int> em;
        em.reserve(nc);
        std::vector<int> ce(nc, -1);             // the edge that starts at a corner
        std::vector<float> fp(nf * 3, 0.f);
        for (size_t i = 0; i < nf; ++i) {
            int a = F[i], n = F[i + 1] - a;
            if (n < 3) continue;
            for (int k = 0; k < n; ++k) {
                const float* p = &P[size_t(C[size_t(a + k)]) * 3];
                for (int q = 0; q < 3; ++q) fp[i * 3 + size_t(q)] += p[q] / float(n);
                int v0 = C[size_t(a + k)], v1 = C[size_t(a + (k + 1) % n)];
                auto [it, fresh] = em.emplace(Key(v0, v1), int(es.size()));
                if (fresh) es.push_back({v0, v1, int(i), -1, 1, 0});
                else { E& e = es[size_t(it->second)]; if (e.f1 < 0) e.f1 = int(i); ++e.n; }
                ce[size_t(a + k)] = it->second;
            }
        }
        for (auto& [k, w] : crease) if (auto it = em.find(k); it != em.end()) es[size_t(it->second)].w = std::min(w, 1.f);
        // On the mirror plane the other half is there, only not in this mesh.
        float ext = 0;
        for (float v : P) ext = std::max(ext, std::fabs(v));
        const float eps = std::max(ext * 1e-4f, 1e-7f);
        auto onPlane = [&](int v) { return axis >= 0 && std::fabs(P[size_t(v) * 3 + size_t(axis)]) < eps; };
        std::vector<float> np(nv * 3 + es.size() * 3 + nf * 3);
        std::vector<int> cnt(nv, 0), bnd(nv, 0), ecnt(nv, 0);
        std::vector<float> Q(nv * 3, 0.f), R(nv * 3, 0.f), B(nv * 3, 0.f);
        std::vector<uint8_t> plane(nv, 0);
        for (size_t v = 0; v < nv; ++v) plane[v] = onPlane(int(v));
        for (size_t i = 0; i < nf; ++i) for (int k = F[i]; k < F[i + 1]; ++k) {
            size_t v = size_t(C[size_t(k)]);
            for (size_t q = 0; q < 3; ++q) Q[v * 3 + q] += fp[i * 3 + q];
            ++cnt[v];
        }
        for (size_t ei = 0; ei < es.size(); ++ei) {
            E& e = es[ei];
            const float *a = &P[size_t(e.a) * 3], *b = &P[size_t(e.b) * 3];
            float* o = &np[(nv + ei) * 3];
            bool mirror = e.n == 1 && plane[size_t(e.a)] && plane[size_t(e.b)];
            float w = e.n == 1 && !mirror ? 1.f : e.n > 2 ? 1.f : e.w;
            if (simple) w = 1;
            for (size_t q = 0; q < 3; ++q) {
                float mid = (a[q] + b[q]) / 2, sm = mid;
                if (e.n == 2) sm = (a[q] + b[q] + fp[size_t(e.f0) * 3 + q] + fp[size_t(e.f1) * 3 + q]) / 4;
                else if (mirror) sm = int(q) == axis ? 0.f : (a[q] + b[q] + 2 * fp[size_t(e.f0) * 3 + q]) / 4;
                o[q] = sm + (mid - sm) * w;
                for (int v : {e.a, e.b}) R[size_t(v) * 3 + q] += mid;
                if (w > 0.5f) for (int v : {e.a, e.b}) B[size_t(v) * 3 + q] += mid;
            }
            // An edge off the plane also exists mirrored.
            ++ecnt[size_t(e.a)];
            ++ecnt[size_t(e.b)];
            if (w > 0.5f) { ++bnd[size_t(e.a)]; ++bnd[size_t(e.b)]; }
            if (axis >= 0)
                for (int v : {e.a, e.b}) if (plane[size_t(v)] && !(plane[size_t(e.a)] && plane[size_t(e.b)])) {
                    for (size_t q = 0; q < 3; ++q) R[size_t(v) * 3 + q] += int(q) == axis ? -(a[q] + b[q]) / 2 : (a[q] + b[q]) / 2;
                    ++ecnt[size_t(v)];
                }
        }
        for (size_t v = 0; v < nv; ++v) {
            const float* p = &P[v * 3];
            float* o = &np[v * 3];
            if (plane[v] && axis >= 0) { for (size_t q = 0; q < 3; ++q) Q[v * 3 + q] = int(q) == axis ? 0.f : Q[v * 3 + q] * 2; cnt[v] *= 2; }
            if (simple || bnd[v] > 2 || !cnt[v] || ecnt[v] < 2) { std::memcpy(o, p, 12); continue; }
            if (bnd[v] == 2) { for (size_t q = 0; q < 3; ++q) o[q] = (B[v * 3 + q] * 0.5f + p[q]) / 2; continue; }   // (m0 + m1 + 2 S) / 4
            float n = float(cnt[v]);
            for (size_t q = 0; q < 3; ++q) o[q] = (Q[v * 3 + q] / n + 2 * R[v * 3 + q] / float(ecnt[v]) + (n - 3) * p[q]) / n;
            if (plane[v] && axis >= 0) o[axis] = 0;
        }
        std::copy(fp.begin(), fp.end(), np.begin() + ptrdiff_t((nv + es.size()) * 3));
        // ---- every corner becomes a quad: corner, next edge, face, previous edge
        std::vector<int> C2, F2{0}, M2;
        std::vector<uint8_t> S2;
        C2.reserve(nc * 4);
        F2.reserve(nc + 1);
        M2.reserve(nc);
        S2.reserve(nc);
        std::vector<std::vector<float>> U2(uv.size());
        std::vector<std::vector<uint32_t>> K2(col.size());
        for (auto& u : U2) u.reserve(nc * 8);
        for (auto& k : K2) k.reserve(nc * 4);
        auto mix = [](uint32_t a, uint32_t b) { return ((a ^ b) >> 1 & 0x7F7F7F7Fu) + (a & b); };
        for (size_t i = 0; i < nf; ++i) {
            int a = F[i], n = F[i + 1] - a;
            if (n < 3) continue;
            std::vector<std::array<float, 2>> ctr(uv.size(), {0.f, 0.f});
            for (size_t u = 0; u < uv.size(); ++u) for (int k = 0; k < n; ++k) for (size_t q = 0; q < 2; ++q) ctr[u][q] += (*uv[u])[size_t(a + k) * 2 + q] / float(n);
            std::vector<uint32_t> kc(col.size());
            for (size_t u = 0; u < col.size(); ++u) {
                uint32_t sum[4] = {};
                for (int k = 0; k < n; ++k) for (int q = 0; q < 4; ++q) sum[q] += (*col[u])[size_t(a + k)] >> (8 * q) & 255;
                for (int q = 0; q < 4; ++q) kc[u] |= (sum[q] / uint32_t(n)) << (8 * q);
            }
            for (int k = 0; k < n; ++k) {
                int c0 = a + k, cn = a + (k + 1) % n, cp = a + (k + n - 1) % n;
                C2.push_back(C[size_t(c0)]);
                C2.push_back(int(nv) + ce[size_t(c0)]);
                C2.push_back(int(nv + es.size() + i));
                C2.push_back(int(nv) + ce[size_t(cp)]);
                F2.push_back(int(C2.size()));
                M2.push_back((*mat)[i]);
                S2.push_back((*flat)[i]);
                for (size_t u = 0; u < uv.size(); ++u) {
                    const float *x = &(*uv[u])[size_t(c0) * 2], *y = &(*uv[u])[size_t(cn) * 2], *z = &(*uv[u])[size_t(cp) * 2];
                    U2[u].insert(U2[u].end(), {x[0], x[1], (x[0] + y[0]) / 2, (x[1] + y[1]) / 2, ctr[u][0], ctr[u][1], (x[0] + z[0]) / 2, (x[1] + z[1]) / 2});
                }
                for (size_t u = 0; u < col.size(); ++u) {
                    uint32_t x = (*col[u])[size_t(c0)];
                    K2[u].insert(K2[u].end(), {x, mix(x, (*col[u])[size_t(cn)]), kc[u], mix(x, (*col[u])[size_t(cp)])});
                }
            }
        }
        std::unordered_map<uint64_t, float> cr2;
        for (size_t ei = 0; ei < es.size(); ++ei) if (es[ei].w > 0.05f) {
            float w = es[ei].w;
            cr2[Key(es[ei].a, int(nv + ei))] = w;
            cr2[Key(es[ei].b, int(nv + ei))] = w;
        }
        crease.swap(cr2);
        pos->swap(np);
        cv->swap(C2);
        face->swap(F2);
        mat->swap(M2);
        flat->swap(S2);
        for (size_t u = 0; u < uv.size(); ++u) uv[u]->swap(U2[u]);
        for (size_t u = 0; u < col.size(); ++u) col[u]->swap(K2[u]);
        return nc > 0;
    }
};

// A coarser copy of the previous level: vertices that fall into the same cell become one of them.
void AddLod(MeshBuf& m, float cell, const float lo[3], std::vector<uint32_t>& live, std::vector<uint32_t>& rep) {
    size_t cap = 1024;
    while (cap < live.size() * 2) cap <<= 1;
    std::vector<uint64_t> key(cap, ~0ull);
    std::vector<uint32_t> val(cap);
    const float inv = 1 / cell;
    std::vector<uint32_t> kept;
    for (uint32_t i : live) {
        const float* p = &m.pos[size_t(i) * 3];
        // Opposite sides of thin parts stay apart.
        const int16_t* n = m.vtx[i].n;
        int ax = std::abs(n[0]) > std::abs(n[1]) ? (std::abs(n[0]) > std::abs(n[2]) ? 0 : 2) : (std::abs(n[1]) > std::abs(n[2]) ? 1 : 2);
        uint64_t k = uint64_t((p[0] - lo[0]) * inv) | uint64_t((p[1] - lo[1]) * inv) << 20 | uint64_t((p[2] - lo[2]) * inv) << 40 | uint64_t(ax * 2 + (n[ax] < 0)) << 60;
        size_t h = size_t((k * 0x9E3779B97F4A7C15ull) >> 32) & (cap - 1);
        while (key[h] != ~0ull && key[h] != k) h = (h + 1) & (cap - 1);
        if (key[h] == ~0ull) { key[h] = k; val[h] = i; kept.push_back(i); }
        rep[i] = val[h];
    }
    size_t start = m.idx.size(), full = 0, got = 0;
    MeshBuf::Lod l;
    l.cell = cell;
    const std::vector<MeshPart> src = m.lods.back().parts;
    for (auto& p : src) full += p.count;
    m.idx.reserve(start + full / 2);
    for (auto& p : src) {
        MeshPart o{uint32_t(m.idx.size()), 0, p.slot};
        for (uint32_t i = p.first; i + 2 < p.first + p.count; i += 3) {
            uint32_t a = rep[m.idx[i]], b = rep[m.idx[i + 1]], c = rep[m.idx[i + 2]];
            if (a == b || b == c || a == c) continue;
            m.idx.push_back(a); m.idx.push_back(b); m.idx.push_back(c);
        }
        o.count = uint32_t(m.idx.size()) - o.first;
        got += o.count;
        if (o.count) l.parts.push_back(o);
    }
    if (got * 10 > full * 6 || !got) { m.idx.resize(start); for (uint32_t i : live) rep[i] = i; return; }   // saves too little
    m.lods.push_back(std::move(l));
    live.swap(kept);
}

} // namespace

void TriangulatePolygon(const float* pos, const int* cv, int n, const float* N, std::vector<Tri3>& out, std::vector<int>& poly) {
    out.clear();
    auto P = [&](int k) { return pos + size_t(cv[k]) * 3; };
    int ax = std::fabs(N[0]) > std::fabs(N[1]) ? (std::fabs(N[0]) > std::fabs(N[2]) ? 0 : 2) : (std::fabs(N[1]) > std::fabs(N[2]) ? 1 : 2);
    int u = (ax + 1) % 3, v = (ax + 2) % 3;
    float sg = N[ax] >= 0 ? 1.f : -1.f;
    auto area = [&](int x, int y, int z) {
        const float *A = P(x), *B = P(y), *C = P(z);
        return sg * ((B[u] - A[u]) * (C[v] - A[v]) - (B[v] - A[v]) * (C[u] - A[u]));
    };
    if (n == 4) {   // along the shorter diagonal, unless a corner points inwards
        bool d02 = area(0, 1, 2) > 0 && area(0, 2, 3) > 0, d13 = area(1, 2, 3) > 0 && area(1, 3, 0) > 0;
        if (d02 && d13) {
            const float *a = P(0), *b = P(1), *c = P(2), *d = P(3);
            float l0 = 0, l1 = 0;
            for (int k = 0; k < 3; ++k) { l0 += (a[k] - c[k]) * (a[k] - c[k]); l1 += (b[k] - d[k]) * (b[k] - d[k]); }
            d02 = l0 <= l1 * 1.0001f;
        }
        if (d02 || !d13) { out.push_back({0, 1, 2}); out.push_back({0, 2, 3}); }
        else { out.push_back({0, 1, 3}); out.push_back({1, 2, 3}); }
        return;
    }
    if (n > 200) { for (int k = 1; k + 1 < n; ++k) out.push_back({0, k, k + 1}); return; }
    poly.resize(size_t(n));
    for (int k = 0; k < n; ++k) poly[size_t(k)] = k;
    while (poly.size() > 3) {
        size_t c = poly.size();
        bool cut = false;
        for (size_t k = 0; k < c && !cut; ++k) {
            int x = poly[(k + c - 1) % c], y = poly[k], z = poly[(k + 1) % c];
            if (area(x, y, z) <= 0) continue;
            bool inside = false;
            for (size_t q = 0; q < c && !inside; ++q) {
                int w = poly[q];
                if (w == x || w == y || w == z) continue;
                inside = area(x, y, w) > 0 && area(y, z, w) > 0 && area(z, x, w) > 0;
            }
            if (inside) continue;
            out.push_back({x, y, z});
            poly.erase(poly.begin() + ptrdiff_t(k));
            cut = true;
        }
        if (!cut) break;   // degenerate
    }
    for (size_t k = 1; k + 1 < poly.size(); ++k) out.push_back({poly[0], poly[k], poly[k + 1]});
}

bool BlendMeshBounds(const BlendFile& f, const BlendFile::Block& mp, ObjMesh& o) {
    MeshReader r(f, mp);
    if (!r.me || !r.nv || !r.nf || r.nc < 3) return false;
    const uint8_t* p;
    size_t st;
    if (!r.Positions(p, st)) return false;
    f.Ensure(p, r.nv * st);
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (size_t i = 0; i < r.nv; ++i) {
        float q[3];
        std::memcpy(q, p + i * st, 12);
        for (int k = 0; k < 3; ++k) { if (q[k] < lo[k]) lo[k] = q[k]; if (q[k] > hi[k]) hi[k] = q[k]; }
    }
    for (int k = 0; k < 3; ++k) { o.lo[k] = lo[k] <= hi[k] ? lo[k] : 0; o.hi[k] = lo[k] <= hi[k] ? hi[k] : 0; }
    o.verts = r.nv;
    o.tris = r.nc > 2 * r.nf ? r.nc - 2 * r.nf : 0;
    return true;
}
void BlendMeshRange(const BlendFile& f, const BlendFile::Block& mp, std::vector<BlendFile::Range>& out) {
    MeshReader r(f, mp);
    const uint8_t* p;
    size_t st;
    if (r.me && r.nv && r.Positions(p, st)) out.push_back({p, r.nv * st});
}

bool BuildBlendMesh(const BlendFile& f, const BlendFile::Block& mp, const BlendMeshOpts& opt, MeshBuf& m) {
    MeshReader r(f, mp);
    size_t nv = r.nv, nf = r.nf, nc = r.nc;
    if (!r.me || !nv || !nf || nc < 3 || nv > (size_t(1) << 30) || nc > (size_t(1) << 31) - 8) return false;
    std::vector<BlendFile::Range> used;   // given back at the end
    auto need = [&](const uint8_t* p, size_t n) { f.Ensure(p, n); used.push_back({p, n}); };
    const uint8_t* pp;
    size_t ps;
    if (!r.Positions(pp, ps)) return false;
    need(pp, nv * ps);
    m.pos.clear();
    std::vector<float> pos(nv * 3);
    if (ps == 12) std::memcpy(pos.data(), pp, nv * 12);
    else for (size_t i = 0; i < nv; ++i) std::memcpy(&pos[i * 3], pp + i * ps, 12);
    for (float& v : pos) if (!std::isfinite(v)) v = 0;

    std::vector<Layer> ldata, pdata, vdata;
    r.Layers("ldata", ldata);
    r.Layers("pdata", pdata);
    r.Layers("vdata", vdata);
    // ---- corners and faces
    std::vector<int> cv(nc), face(nf + 1);
    const Layer* l = MeshReader::Named(ldata, ".corner_vert");
    const uint8_t* edges = nullptr;   // edge per corner
    size_t edgeStride = 0;
    if (l && l->len >= nc * 4) { need(l->p, nc * 4); std::memcpy(cv.data(), l->p, nc * 4); }
    else {
        const Block* b = f.Peek(f.Ptr(r.me, "mloop"));
        const uint8_t* p = b ? b->data : nullptr;
        size_t len = b ? b->len : 0;
        if (!p) if (const Layer* t = MeshReader::Typed(ldata, 26)) { p = t->p; len = t->len; }
        if (!p || len < nc * 8) return false;
        need(p, nc * 8);
        for (size_t i = 0; i < nc; ++i) std::memcpy(&cv[i], p + i * 8, 4);
        edges = p + 4;
        edgeStride = 8;
    }
    std::vector<int> mat(nf, 0);
    std::vector<uint8_t> flat(nf, 0);
    const Block* off = f.Peek(f.Ptr(r.me, f.Has(r.me, "poly_offset_indices") ? "poly_offset_indices" : "face_offset_indices"));
    if (off && off->len >= (nf + 1) * 4) { f.Ensure(*off); std::memcpy(face.data(), off->data, (nf + 1) * 4); }
    else {
        const Block* b = f.Peek(f.Ptr(r.me, "mpoly"));
        const uint8_t* p = b ? b->data : nullptr;
        size_t len = b ? b->len : 0;
        if (!p) if (const Layer* t = MeshReader::Typed(pdata, 25)) { p = t->p; len = t->len; }
        if (!p || len < nf * 12) return false;
        need(p, nf * 12);
        for (size_t i = 0; i < nf; ++i) {
            int32_t a, n;
            int16_t mt;
            std::memcpy(&a, p + i * 12, 4);
            std::memcpy(&n, p + i * 12 + 4, 4);
            std::memcpy(&mt, p + i * 12 + 8, 2);
            if (a < 0 || n < 0) return false;
            face[i] = a;
            face[i + 1] = a + n;
            mat[i] = mt;
            flat[i] = !(p[i * 12 + 10] & 1);
        }
    }
    if (const Layer* t = MeshReader::Named(pdata, "material_index"); t && t->len >= (t->single ? 4 : nf * 4)) {
        need(t->p, t->single ? 4 : nf * 4);
        if (t->single) { int v; std::memcpy(&v, t->p, 4); std::fill(mat.begin(), mat.end(), v); }
        else std::memcpy(mat.data(), t->p, nf * 4);
    }
    if (const Layer* t = MeshReader::Named(pdata, "sharp_face"); t && t->len >= (t->single ? 1 : nf)) {
        need(t->p, t->single ? 1 : nf);
        if (t->single) std::fill(flat.begin(), flat.end(), t->p[0]);
        else std::memcpy(flat.data(), t->p, nf);
    }
    for (size_t i = 0; i < nf; ++i) if (face[i] < 0 || face[i + 1] < face[i] || size_t(face[i + 1]) > nc) return false;
    for (int c : cv) if (c < 0 || size_t(c) >= nv) return false;

    // ---- UV maps and colours
    struct Src { const uint8_t* p = nullptr; size_t stride = 0; bool corner = true; int type = 0; };
    std::vector<const Layer*> uvs;
    for (auto& x : ldata) if ((x.type == 49 || x.type == 16) && !x.single && (x.name.empty() || x.name[0] != '.')) uvs.push_back(&x);
    const Layer* uv0 = nullptr;
    std::string uvName = f.Str(r.me, "default_uv_map_attribute");
    for (auto* x : uvs) if (!uvName.empty() && x->name == uvName) uv0 = x;
    if (!uv0 && !uvs.empty()) {   // the layer marked for rendering
        size_t k = 0;
        Ref cd = f.Sub(r.me, "ldata");
        const Block* lb = f.At(f.Ptr(cd, "layers"));
        for (int i = 0; lb && i < f.Int(cd, "totlayer"); ++i) {
            Ref c = f.Elem(*lb, size_t(i));
            int t = f.Int(c, "type");
            if (t != 49 && t != 16) continue;
            k = size_t(std::max(0, f.Int(c, "active_rnd")));
            break;
        }
        uv0 = uvs[k < uvs.size() ? k : 0];
    }
    auto uvSrc = [&](const Layer* x) {
        Src s;
        if (x && x->len >= nc * x->stride) { need(x->p, nc * x->stride); s.p = x->p; s.stride = x->stride; }
        return s;
    };
    Src u0 = uvSrc(uv0), ux[3];
    for (size_t i = 0; i < opt.uvNames.size() && i < 3; ++i) {
        const Layer* x = nullptr;
        for (auto* q : uvs) if (q->name == opt.uvNames[i]) x = q;
        if (!x || !(opt.uvMask >> i & 1)) continue;
        if (x == uv0) m.uvSame[i] = true;
        else ux[i] = uvSrc(x);
    }
    Src cs[2];
    for (size_t i = 0; i < opt.colNames.size() && i < 2; ++i) {
        if (!(opt.colMask >> i & 1)) continue;
        std::string want = opt.colNames[i];
        if (want.empty()) want = f.Str(r.me, "default_color_attribute");
        if (want.empty()) want = f.Str(r.me, "active_color_attribute");
        const Layer* x = nullptr;
        for (auto* set : {&ldata, &vdata}) for (auto& q : *set) if (!x && (q.type == 17 || q.type == 47 || q.type == 10) && (q.name == want || (want.empty() && q.name[0] != '.')) && !q.single) x = &q;
        size_t n = x && x->corner ? nc : nv;
        if (!x || x->len < n * x->stride) continue;
        need(x->p, n * x->stride);
        cs[i] = {x->p, x->stride, x->corner, x->type};
    }
    auto color = [&](const Src& s, size_t c) -> uint32_t {
        const uint8_t* p = s.p + (s.corner ? c : size_t(cv[c])) * s.stride;
        uint32_t v;
        if (s.type == 17) { std::memcpy(&v, p, 4); return v; }
        float q[4];
        if (s.type == 10) { std::memcpy(q, p, 4); q[1] = q[2] = q[0]; q[3] = 1; }
        else std::memcpy(q, p, 16);
        return PackColor(LinearToSrgb(q[0]), LinearToSrgb(q[1]), LinearToSrgb(q[2]), q[3]);
    };

    // ---- subdivision surface
    bool subdivided = false;
    std::vector<float> own[4];
    std::vector<uint32_t> ownC[2];
    if (opt.subdiv > 0) {
        Subdiv sd;
        sd.pos = &pos; sd.cv = &cv; sd.face = &face; sd.mat = &mat; sd.flat = &flat;
        sd.simple = opt.subdivSimple;
        sd.axis = opt.mirrorAxis;
        Src* us[4] = {&u0, &ux[0], &ux[1], &ux[2]};
        for (int k = 0; k < 4; ++k) {
            if (!us[k]->p) continue;
            own[k].resize(nc * 2);
            for (size_t i = 0; i < nc; ++i) std::memcpy(&own[k][i * 2], us[k]->p + i * us[k]->stride, 8);
            sd.uv.push_back(&own[k]);
        }
        for (int k = 0; k < 2; ++k) {
            if (!cs[k].p) continue;
            ownC[k].resize(nc);
            for (size_t i = 0; i < nc; ++i) ownC[k][i] = color(cs[k], i);
            sd.col.push_back(&ownC[k]);
        }
        // Creased edges stay sharp.
        std::vector<Layer> ed;
        r.Layers("edata", ed);
        const uint8_t* ce = edges;
        size_t cst = edgeStride;
        if (!ce) if (const Layer* t = MeshReader::Named(ldata, ".corner_edge"); t && t->len >= nc * 4) { need(t->p, nc * 4); ce = t->p; cst = 4; }
        const Layer* cr = MeshReader::Named(ed, "crease_edge");
        if (ce && cr && !cr->single && cr->len >= r.ne * 4) {
            need(cr->p, r.ne * 4);
            for (size_t i = 0; i < nf; ++i) for (int q = face[i]; q < face[i + 1]; ++q) {
                uint32_t e;
                std::memcpy(&e, ce + size_t(q) * cst, 4);
                float w = 0;
                if (e < r.ne) std::memcpy(&w, cr->p + size_t(e) * 4, 4);
                if (w > 0.05f) sd.Crease(cv[size_t(q)], cv[size_t(q + 1 < face[i + 1] ? q + 1 : face[i])], w);
            }
        }
        for (int k = 0; k < std::min(opt.subdiv, 3) && nf < 250000; ++k) { if (!sd.Step()) break; subdivided = true; nv = pos.size() / 3; nf = face.size() - 1; nc = cv.size(); }
        if (subdivided) {
            edges = nullptr;
            for (int k = 0; k < 4; ++k) if (us[k]->p) { us[k]->p = reinterpret_cast<const uint8_t*>(own[k].data()); us[k]->stride = 8; }
            for (int k = 0; k < 2; ++k) if (cs[k].p) cs[k] = {reinterpret_cast<const uint8_t*>(ownC[k].data()), 4, true, 17};
        }
    }

    // ---- face and vertex normals (area weighted)
    std::vector<float> fn(nf * 3, 0.f), vn(nv * 3, 0.f);
    for (size_t i = 0; i < nf; ++i) {
        int a = face[i], n = face[i + 1] - a;
        float N[3] = {0, 0, 0};   // Newell
        const float* p = n > 0 ? &pos[size_t(cv[size_t(a + n - 1)]) * 3] : nullptr;
        for (int k = 0; k < n; ++k) {
            const float* q = &pos[size_t(cv[size_t(a + k)]) * 3];
            N[0] += (p[1] - q[1]) * (p[2] + q[2]);
            N[1] += (p[2] - q[2]) * (p[0] + q[0]);
            N[2] += (p[0] - q[0]) * (p[1] + q[1]);
            p = q;
        }
        for (int k = 0; k < n; ++k) { float* v = &vn[size_t(cv[size_t(a + k)]) * 3]; v[0] += N[0]; v[1] += N[1]; v[2] += N[2]; }
        std::memcpy(&fn[i * 3], N, 12);
    }

    // ---- sharp edges: corners around a vertex fall into groups, each with its own normal
    std::vector<float> cn;   // 3 per corner, only when there are sharp edges
    std::vector<Layer> edata;
    const Layer* sharpL = nullptr;
    bool old = f.Has(r.me, "smoothresh") && f.version < 401;
    bool autoSmooth = old ? (f.Int(r.me, "flag") & (1 << 5)) != 0 : opt.autoSmooth;
    float cosT = old ? std::cos(float(f.Num(r.me, "smoothresh", 0, 0.5236))) : opt.smoothCos;
    if (old && autoSmooth && float(f.Num(r.me, "smoothresh")) > 3.1f) cosT = -2;
    if (!old || autoSmooth) { r.Layers("edata", edata); sharpL = MeshReader::Named(edata, "sharp_edge"); }
    if ((autoSmooth || sharpL) && !subdivided) {
        if (!edges) if (const Layer* t = MeshReader::Named(ldata, ".corner_edge"); t && t->len >= nc * 4) { need(t->p, nc * 4); edges = t->p; edgeStride = 4; }
        const uint8_t* sharp = nullptr;
        size_t sharpStride = 1;
        uint8_t sharpBit = 1;
        if (sharpL && !sharpL->single && sharpL->len >= r.ne) { need(sharpL->p, r.ne); sharp = sharpL->p; }
        else if (old && autoSmooth) {   // MEdge flags
            const Block* b = f.Peek(f.Ptr(r.me, "medge"));
            const BlendFile::Struct* es = f.Find("MEdge");
            const uint8_t* p = b ? b->data : nullptr;
            size_t len = b ? b->len : 0;
            if (!p) if (const Layer* t = MeshReader::Typed(edata, 3)) { p = t->p; len = t->len; }
            if (p && es && len >= r.ne * size_t(es->size)) {
                auto it = es->fields.find("flag");
                if (it != es->fields.end() && it->second.size == 2) { need(p, r.ne * size_t(es->size)); sharp = p + it->second.offset + 1; sharpStride = size_t(es->size); sharpBit = 2; }   // ME_SHARP = 1 << 9
            }
        }
        if (edges && r.ne) {
            std::vector<int> ec(r.ne * 2, -1);   // the two corners that start this edge
            std::vector<uint8_t> hard(r.ne, 0);
            std::vector<int> cf(nc);
            bool ok = true;
            for (size_t i = 0; i < nf; ++i) for (int c = face[i]; c < face[i + 1]; ++c) {
                cf[size_t(c)] = int(i);
                uint32_t e;
                std::memcpy(&e, edges + size_t(c) * edgeStride, 4);
                if (e >= r.ne) { ok = false; continue; }
                if (ec[e * 2] < 0) ec[e * 2] = c;
                else if (ec[e * 2 + 1] < 0) ec[e * 2 + 1] = c;
                else hard[e] = 1;   // more than two faces
            }
            std::vector<uint8_t> split(nv, 0);
            size_t nSharp = 0;
            auto nextC = [&](int c) { int fi = cf[size_t(c)]; return c + 1 < face[size_t(fi) + 1] ? c + 1 : face[size_t(fi)]; };
            for (size_t e = 0; ok && e < r.ne; ++e) {
                int a = ec[e * 2], b = ec[e * 2 + 1];
                if (a < 0 || b < 0) continue;
                int fa = cf[size_t(a)], fb = cf[size_t(b)];
                bool s = hard[e] || (sharp && (sharp[e * sharpStride] & sharpBit)) || flat[size_t(fa)] || flat[size_t(fb)];
                if (!s && autoSmooth && cosT > -1.5f) {
                    const float *x = &fn[size_t(fa) * 3], *y = &fn[size_t(fb) * 3];
                    float d = x[0] * y[0] + x[1] * y[1] + x[2] * y[2], lx = x[0] * x[0] + x[1] * x[1] + x[2] * x[2], ly = y[0] * y[0] + y[1] * y[1] + y[2] * y[2];
                    s = d < cosT * std::sqrt(lx * ly);
                }
                hard[e] = s;
                if (s) { ++nSharp; split[size_t(cv[size_t(a)])] = 1; split[size_t(cv[size_t(nextC(a))])] = 1; }
            }
            if (ok && nSharp) {
                std::vector<int> up(nc, -1);   // union-find over corners
                auto find = [&](int c) { while (up[size_t(c)] >= 0) { int p = up[size_t(c)]; if (up[size_t(p)] >= 0) up[size_t(c)] = up[size_t(p)]; c = p; } return c; };
                auto join = [&](int x, int y) { x = find(x); y = find(y); if (x != y) up[size_t(y)] = x; };
                for (size_t e = 0; e < r.ne; ++e) {
                    int a = ec[e * 2], b = ec[e * 2 + 1];
                    if (a < 0 || b < 0 || hard[e]) continue;
                    int an = nextC(a), bn = nextC(b);
                    // Edges run in opposite directions in neighbouring faces; flipped neighbours share the start.
                    if (cv[size_t(a)] == cv[size_t(bn)]) {
                        if (split[size_t(cv[size_t(a)])]) join(a, bn);
                        if (split[size_t(cv[size_t(an)])]) join(an, b);
                    } else if (cv[size_t(a)] == cv[size_t(b)]) {
                        if (split[size_t(cv[size_t(a)])]) join(a, b);
                        if (split[size_t(cv[size_t(an)])]) join(an, bn);
                    }
                }
                cn.assign(nc * 3, 0.f);
                for (size_t c = 0; c < nc; ++c) {
                    if (!split[size_t(cv[c])]) continue;
                    float* t = &cn[size_t(find(int(c))) * 3];
                    const float* n = &fn[size_t(cf[c]) * 3];
                    t[0] += n[0]; t[1] += n[1]; t[2] += n[2];
                }
                for (size_t c = 0; c < nc; ++c) {
                    if (!split[size_t(cv[c])]) std::memcpy(&cn[c * 3], &vn[size_t(cv[c]) * 3], 12);
                    else if (int q = find(int(c)); q != int(c)) std::memcpy(&cn[c * 3], &cn[size_t(q) * 3], 12);
                }
            }
        }
    }

    // ---- islands
    std::vector<int> island;
    if (opt.island) {
        island.assign(nv, -1);
        auto find = [&](int c) { while (island[size_t(c)] >= 0) { int p = island[size_t(c)]; if (island[size_t(p)] >= 0) island[size_t(c)] = island[size_t(p)]; c = p; } return c; };
        for (size_t i = 0; i < nf; ++i) for (int c = face[i] + 1; c < face[i + 1]; ++c) {
            int x = find(cv[size_t(c - 1)]), y = find(cv[size_t(c)]);
            if (x != y) { if (x < y) island[size_t(y)] = x; else island[size_t(x)] = y; }
        }
        for (size_t v = 0; v < nv; ++v) island[v] = island[v] < 0 ? -int(v) - 1 : island[v];
        auto root = [&](size_t v) { while (island[v] >= 0) v = size_t(island[v]); return v; };
        std::vector<int> r2(nv);
        for (size_t v = 0; v < nv; ++v) r2[v] = int(root(v));
        island.swap(r2);
    }

    // ---- vertices: corners that agree in everything share one
    std::vector<uint32_t> out(nc);
    std::vector<int> first(nv, -1), next;
    size_t guess = nv + nv / 4;
    m.pos.reserve(guess * 3);
    m.vtx.reserve(guess);
    next.reserve(guess);
    std::vector<uint32_t> from;   // the corner a vertex was made from
    from.reserve(guess);
    for (size_t i = 0; i < nf; ++i) {
        for (int ci = face[i]; ci < face[i + 1]; ++ci) {
            size_t c = size_t(ci);
            const float* n = flat[i] ? &fn[i * 3] : !cn.empty() ? &cn[c * 3] : &vn[size_t(cv[c]) * 3];
            float len = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
            float inv = len > 1e-38f ? 1 / std::sqrt(len) : 0;
            ObjVtx x;
            x.n[0] = PackSnorm(n[0] * inv); x.n[1] = PackSnorm(n[1] * inv); x.n[2] = PackSnorm(n[2] * inv);
            x.n[3] = island.empty() ? 0 : PackSnorm(Hash01(uint32_t(island[size_t(cv[c])]) * 2654435761u + 77u));
            x.uv[0] = x.uv[1] = 0;
            if (u0.p) std::memcpy(x.uv, u0.p + c * u0.stride, 8);
            int v = first[size_t(cv[c])];
            for (; v >= 0; v = next[size_t(v)]) {
                if (std::memcmp(&m.vtx[size_t(v)], &x, sizeof x) != 0) continue;
                bool same = true;
                size_t q = from[size_t(v)];
                for (int k = 0; k < 3 && same; ++k) if (ux[k].p) same = std::memcmp(ux[k].p + c * ux[k].stride, ux[k].p + q * ux[k].stride, 8) == 0;
                for (int k = 0; k < 2 && same; ++k) if (cs[k].p && cs[k].corner) same = std::memcmp(cs[k].p + c * cs[k].stride, cs[k].p + q * cs[k].stride, cs[k].stride) == 0;
                if (same) break;
            }
            if (v < 0) {
                v = int(m.vtx.size());
                m.vtx.push_back(x);
                const float* p = &pos[size_t(cv[c]) * 3];
                m.pos.insert(m.pos.end(), p, p + 3);
                next.push_back(first[size_t(cv[c])]);
                first[size_t(cv[c])] = v;
                from.push_back(uint32_t(c));
            }
            out[c] = uint32_t(v);
        }
    }
    for (int k = 0; k < 3; ++k) {
        if (!ux[k].p) continue;
        m.uv[k].resize(from.size() * 2);
        for (size_t v = 0; v < from.size(); ++v) std::memcpy(&m.uv[k][v * 2], ux[k].p + size_t(from[v]) * ux[k].stride, 8);
    }
    for (int k = 0; k < 2; ++k) {
        if (!cs[k].p) continue;
        m.col[k].resize(from.size());
        for (size_t v = 0; v < from.size(); ++v) m.col[k][v] = color(cs[k], from[v]);
    }

    // ---- triangles by material slot
    int maxSlot = 0;
    for (int& x : mat) { if (x < 0 || x > 32767) x = 0; maxSlot = std::max(maxSlot, x); }
    std::vector<uint32_t> count(size_t(maxSlot) + 1, 0);
    for (size_t i = 0; i < nf; ++i) { int n = face[i + 1] - face[i]; if (n >= 3) count[size_t(mat[i])] += uint32_t(n - 2) * 3; }
    MeshBuf::Lod base;
    std::vector<uint32_t> at(count.size(), 0);
    uint32_t total = 0;
    for (size_t s = 0; s < count.size(); ++s) {
        at[s] = total;
        if (count[s]) base.parts.push_back({total, count[s], int(s)});
        total += count[s];
    }
    m.idx.resize(total);
    std::vector<uint32_t> begin = at;
    std::vector<Tri3> tris;
    std::vector<int> poly;
    for (size_t i = 0; i < nf; ++i) {
        int a = face[i], n = face[i + 1] - a;
        if (n < 3) continue;
        uint32_t& o = at[size_t(mat[i])];
        const uint32_t* q = &out[size_t(a)];
        if (n == 3) { m.idx[o] = q[0]; m.idx[o + 1] = q[1]; m.idx[o + 2] = q[2]; o += 3; continue; }
        TriangulatePolygon(pos.data(), &cv[size_t(a)], n, &fn[i * 3], tris, poly);
        for (auto& t : tris) { m.idx[o] = q[t.a]; m.idx[o + 1] = q[t.b]; m.idx[o + 2] = q[t.c]; o += 3; }
    }
    for (auto& p : base.parts) p.count = at[size_t(p.slot)] - begin[size_t(p.slot)];
    m.lods.clear();
    m.lods.push_back(std::move(base));
    // ---- coarser levels
    if (opt.lods && total > 6000) {
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (size_t i = 0; i < m.pos.size(); ++i) { lo[i % 3] = std::min(lo[i % 3], m.pos[i]); hi[i % 3] = std::max(hi[i % 3], m.pos[i]); }
        float ext = std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]});
        if (ext > 0) {
            std::vector<uint32_t> live(m.vtx.size()), rep(m.vtx.size());
            for (size_t i = 0; i < live.size(); ++i) live[i] = rep[i] = uint32_t(i);
            for (float n : {512.f, 160.f, 48.f}) AddLod(m, ext / n, lo, live, rep);
        }
    }
    for (auto& u : used) f.Drop(u.p, u.n);
    return total > 0;
}

} // namespace glimpse::model
