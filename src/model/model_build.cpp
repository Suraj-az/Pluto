// Pluto "model" module - see model_build.h.
#include "model/model_build.h"
#include "model/model_blend_mesh.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::model {

namespace {
struct Key { uint32_t p, uv, col; int16_t n[4]; };
uint64_t Mix(uint64_t h) { h ^= h >> 31; h *= 0x7fb5d329728ea185ull; h ^= h >> 27; h *= 0x81dadef4bc2dd44dull; return h ^ (h >> 33); }
uint64_t Hash(const Key& k) {
    uint64_t a, b;
    std::memcpy(&a, &k, 8);
    std::memcpy(&b, k.n, 8);
    return Mix(a * 0x9E3779B97F4A7C15ull ^ b ^ (uint64_t(k.col) << 17));
}
size_t TableSize(size_t n) { size_t c = 16; while (c < n * 2) c <<= 1; return c; }

// Positions that are the same place get the same number (exporters split them along texture seams).
std::vector<uint32_t> Weld(const std::vector<float>& p) {
    const size_t n = p.size() / 3;
    std::vector<uint32_t> id(n), slot(TableSize(n), kNone);
    const size_t mask = slot.size() - 1;
    for (size_t i = 0; i < n; ++i) {
        float q[3] = {p[i * 3] + 0.f, p[i * 3 + 1] + 0.f, p[i * 3 + 2] + 0.f};   // -0 is 0
        uint32_t b[3];
        std::memcpy(b, q, 12);
        size_t h = size_t(Mix(b[0] * 0x9E3779B97F4A7C15ull ^ (uint64_t(b[1]) << 32 | b[2]))) & mask;
        for (;; h = (h + 1) & mask) {
            const uint32_t s = slot[h];
            if (s == kNone) { slot[h] = uint32_t(i); id[i] = uint32_t(i); break; }
            if (p[size_t(s) * 3] == q[0] && p[size_t(s) * 3 + 1] == q[1] && p[size_t(s) * 3 + 2] == q[2]) { id[i] = s; break; }
        }
    }
    return id;
}
} // namespace

void ForEachTriangle(const std::vector<float>& pos, const std::vector<int>& idx, const std::function<void(int, int, int)>& fn) {
    const int n = int(idx.size());
    if (n < 3) return;
    if (n == 3) { fn(0, 1, 2); return; }
    float N[3] = {0, 0, 0};
    for (int k = 0; k < n; ++k) {
        const float* p = &pos[size_t(idx[size_t(k)]) * 3];
        const float* r = &pos[size_t(idx[size_t((k + 1) % n)]) * 3];
        N[0] += (p[1] - r[1]) * (p[2] + r[2]);
        N[1] += (p[2] - r[2]) * (p[0] + r[0]);
        N[2] += (p[0] - r[0]) * (p[1] + r[1]);
    }
    std::vector<Tri3> out;
    std::vector<int> tmp;
    TriangulatePolygon(pos.data(), idx.data(), n, N, out, tmp);
    for (auto& t : out) fn(int(t.a), int(t.b), int(t.c));
}

int AddTexture(Scene& s, const std::wstring& ref, int maxSize) {
    if (ref.empty()) return -1;
    const std::wstring path = ResolveTexturePath(s.dir, ref);
    for (size_t i = 0; i < s.textures.size(); ++i) {
        Texture& t = s.textures[i];
        if (path.empty() ? t.path.empty() && !_wcsicmp(t.ref.c_str(), ref.c_str()) : !_wcsicmp(t.path.c_str(), path.c_str())) { t.maxSize = std::max(t.maxSize, maxSize); return int(i); }
    }
    Texture t;
    t.path = path;
    t.ref = ref;
    t.maxSize = maxSize;
    s.textures.push_back(std::move(t));
    return int(s.textures.size()) - 1;
}

bool MeshBuilder::Add(MeshIn& m, std::wstring& err, const LoadCtx& ctx) {
    const size_t np = m.p.size() / 3, nt = m.Triangles(), nuv = m.uv.size() / 2, nn = m.n.size() / 3;
    if (!np || !nt) return true;
    indices_ += nt * 3;
    if (indices_ > (uint64_t(1) << 28) || (s_.VertexCount() + indices_) * 48 > kModelDecodedBytes * 2ull) { err = L"model too large"; return false; }
    // ---- triangles that exist, and which way they face
    std::vector<float> fn(nt * 3, 0.f);
    std::vector<uint8_t> ok(nt, 0);
    bool make = m.triN.empty();
    for (size_t t = 0; t < nt; ++t) {
        uint32_t* c = &m.tri[t * 3];
        if (c[0] >= np || c[1] >= np || c[2] >= np) { ++skipped; continue; }
        const float *a = &m.p[size_t(c[0]) * 3], *b = &m.p[size_t(c[1]) * 3], *d = &m.p[size_t(c[2]) * 3];
        bool finite = true;
        for (int k = 0; k < 3; ++k) finite = finite && std::fabs(a[k]) < 1e30f && std::fabs(b[k]) < 1e30f && std::fabs(d[k]) < 1e30f;
        if (!finite) { ++skipped; continue; }
        ok[t] = 1;
        const double e1[3] = {double(b[0]) - a[0], double(b[1]) - a[1], double(b[2]) - a[2]}, e2[3] = {double(d[0]) - a[0], double(d[1]) - a[1], double(d[2]) - a[2]};
        const double x = e1[1] * e2[2] - e1[2] * e2[1], y = e1[2] * e2[0] - e1[0] * e2[2], z = e1[0] * e2[1] - e1[1] * e2[0], s = m.flip ? -1 : 1;
        fn[t * 3] = float(x * s); fn[t * 3 + 1] = float(y * s); fn[t * 3 + 2] = float(z * s);
        if (!make) for (int k = 0; k < 3; ++k) if (m.triN[t * 3 + k] >= nn) make = true;
    }
    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
    // ---- the triangles around each place
    std::vector<uint32_t> id, first, around;
    if (make) {
        id = Weld(m.p);
        first.assign(np + 1, 0);
        for (size_t t = 0; t < nt; ++t) if (ok[t]) for (int k = 0; k < 3; ++k) ++first[size_t(id[m.tri[t * 3 + k]]) + 1];
        for (size_t i = 0; i < np; ++i) first[i + 1] += first[i];
        around.resize(first[np]);
        std::vector<uint32_t> at(first.begin(), first.end() - 1);
        for (size_t t = 0; t < nt; ++t) if (ok[t]) for (int k = 0; k < 3; ++k) around[at[id[m.tri[t * 3 + k]]]++] = uint32_t(t);
    }
    auto normal = [&](size_t t, int k, float out[3]) {
        if (!m.triN.empty()) {
            const uint32_t i = m.triN[t * 3 + size_t(k)];
            if (i < nn) {
                const float* v = &m.n[size_t(i) * 3];
                const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                if (l > 1e-20f && l < 1e30f) { for (int j = 0; j < 3; ++j) out[j] = v[j] / l; return; }
            }
        }
        const float* f = &fn[t * 3];
        double sum[3] = {f[0], f[1], f[2]};
        const uint32_t v = make ? id[m.tri[t * 3 + size_t(k)]] : 0;
        const bool groups = !m.smooth.empty();
        if (make && first[size_t(v) + 1] - first[v] <= 512 && !(groups && !m.smooth[t])) {
            const double l0 = double(f[0]) * f[0] + double(f[1]) * f[1] + double(f[2]) * f[2];
            for (uint32_t i = first[v]; i < first[size_t(v) + 1]; ++i) {
                const uint32_t o = around[i];
                if (o == t) continue;
                const float* g = &fn[size_t(o) * 3];
                if (groups) { if (!(m.smooth[t] & m.smooth[o])) continue; }
                else {   // an edge of more than about 40 degrees stays an edge
                    const double d = double(f[0]) * g[0] + double(f[1]) * g[1] + double(f[2]) * g[2], l1 = double(g[0]) * g[0] + double(g[1]) * g[1] + double(g[2]) * g[2];
                    if (d <= 0 || d * d < 0.587 * l0 * l1) continue;
                }
                for (int j = 0; j < 3; ++j) sum[j] += g[j];
            }
        }
        const double l = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
        for (int j = 0; j < 3; ++j) out[j] = l > 0 ? float(sum[j] / l) : 0.f;
    };
    // ---- corners that are the same become one vertex
    const size_t base = s_.VertexCount();
    const bool uv = !m.triUv.empty() && nuv, col = !m.triCol.empty();
    if (uv && s_.uv.empty()) s_.uv.assign(base * 2, 0.f);
    if (col && s_.col.empty()) s_.col.assign(base, 0xFFFFFFFFu);
    const bool uvs = uv || !s_.uv.empty(), cols = col || !s_.col.empty();   // the first mesh has nothing before it
    std::vector<Key> keys;
    std::vector<uint32_t> slot(TableSize(nt + np), kNone);
    std::vector<uint32_t>* dst = nullptr;
    int cur = 0;
    const int part = s_.AddPart(m.name);
    for (size_t t = 0; t < nt; ++t) {
        if (!(t & 0xFFFF) && ctx.Cancelled()) { err = L"cancelled"; return false; }
        if (!ok[t]) continue;
        const int mat = m.mat.empty() ? -1 : m.mat[t];
        if (!dst || mat != cur) { dst = &byMat_[{mat, part}]; cur = mat; }
        uint32_t made[3];
        for (int k = 0; k < 3; ++k) {
            const size_t c = t * 3 + size_t(k);
            float n[3];
            normal(t, k, n);
            Key key{m.tri[c], uv && m.triUv[c] < nuv ? m.triUv[c] : kNone, col ? m.triCol[c] : 0xFFFFFFFFu, {PackSnorm(n[0]), PackSnorm(n[1]), PackSnorm(n[2]), 0}};
            if (keys.size() * 2 >= slot.size()) {
                slot.assign(slot.size() * 2, kNone);
                for (size_t i = 0; i < keys.size(); ++i) {
                    size_t h = size_t(Hash(keys[i])) & (slot.size() - 1);
                    while (slot[h] != kNone) h = (h + 1) & (slot.size() - 1);
                    slot[h] = uint32_t(i);
                }
            }
            size_t h = size_t(Hash(key)) & (slot.size() - 1);
            while (slot[h] != kNone && std::memcmp(&keys[slot[h]], &key, sizeof key)) h = (h + 1) & (slot.size() - 1);
            if (slot[h] == kNone) {
                slot[h] = uint32_t(keys.size());
                keys.push_back(key);
                const float* p = &m.p[size_t(key.p) * 3];
                s_.pos.insert(s_.pos.end(), p, p + 3);
                s_.nrm.insert(s_.nrm.end(), key.n, key.n + 4);
                if (uvs) { const bool has = key.uv != kNone; s_.uv.push_back(has ? m.uv[size_t(key.uv) * 2] : 0.f); s_.uv.push_back(has ? m.uv[size_t(key.uv) * 2 + 1] : 0.f); }
                if (cols) s_.col.push_back(key.col);
            }
            made[k] = uint32_t(base + slot[h]);
        }
        if (m.flip) std::swap(made[1], made[2]);
        dst->insert(dst->end(), made, made + 3);
    }
    ++s_.meshes;
    s_.sourceVerts += np;
    return true;
}

bool MeshBuilder::Finish(std::wstring& err) {
    size_t total = 0;
    for (auto& [m, v] : byMat_) total += v.size();
    if (!total) { err = L"no triangle meshes in the file"; return false; }
    s_.idx.reserve(total);
    for (auto& [m, v] : byMat_) {
        if (v.empty()) continue;
        Draw d;
        d.first = uint32_t(s_.idx.size());
        d.count = uint32_t(v.size());
        d.material = m.first;
        d.part = m.second;
        s_.draws.push_back(d);
        s_.idx.insert(s_.idx.end(), v.begin(), v.end());
        std::vector<uint32_t>().swap(v);
    }
    return true;
}

} // namespace glimpse::model
