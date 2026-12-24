// Pluto "model" module - animation evaluation and CPU skinning (see model_anim.h).
#include "model/model_anim.h"
#include "model/model_common.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

namespace glimpse::model {

// =============================================================== matrices
M4 M4::operator*(const M4& b) const {
    M4 r;
    for (int c = 0; c < 4; ++c)
        for (int rr = 0; rr < 4; ++rr) {
            float v = 0;
            for (int k = 0; k < 4; ++k) v += m[k * 4 + rr] * b.m[c * 4 + k];
            r.m[c * 4 + rr] = v;
        }
    return r;
}
void M4::Point(const float* p, float* o) const {
    float x = p[0], y = p[1], z = p[2];
    o[0] = m[0] * x + m[4] * y + m[8] * z + m[12];
    o[1] = m[1] * x + m[5] * y + m[9] * z + m[13];
    o[2] = m[2] * x + m[6] * y + m[10] * z + m[14];
}
void M4::Dir(const float* p, float* o) const {
    float x = p[0], y = p[1], z = p[2];
    o[0] = m[0] * x + m[4] * y + m[8] * z;
    o[1] = m[1] * x + m[5] * y + m[9] * z;
    o[2] = m[2] * x + m[6] * y + m[10] * z;
}
M4 M4::From(const float* c) { M4 r; std::memcpy(r.m, c, sizeof r.m); return r; }
M4 M4::FromTrs(const Trs& t) {
    float x = t.r[0], y = t.r[1], z = t.r[2], w = t.r[3];
    M4 r;
    r.m[0] = (1 - 2 * (y * y + z * z)) * t.s[0];
    r.m[1] = (2 * (x * y + z * w)) * t.s[0];
    r.m[2] = (2 * (x * z - y * w)) * t.s[0];
    r.m[4] = (2 * (x * y - z * w)) * t.s[1];
    r.m[5] = (1 - 2 * (x * x + z * z)) * t.s[1];
    r.m[6] = (2 * (y * z + x * w)) * t.s[1];
    r.m[8] = (2 * (x * z + y * w)) * t.s[2];
    r.m[9] = (2 * (y * z - x * w)) * t.s[2];
    r.m[10] = (1 - 2 * (x * x + y * y)) * t.s[2];
    r.m[12] = t.t[0]; r.m[13] = t.t[1]; r.m[14] = t.t[2];
    return r;
}
void M4::ToTrs(Trs& o) const {
    o.t[0] = m[12]; o.t[1] = m[13]; o.t[2] = m[14];
    float sx = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
    float sy = std::sqrt(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
    float sz = std::sqrt(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
    float det = m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) + m[8] * (m[1] * m[6] - m[5] * m[2]);
    if (det < 0) sx = -sx;
    o.s[0] = sx; o.s[1] = sy; o.s[2] = sz;
    float r[9] = {m[0] / (sx ? sx : 1), m[1] / (sx ? sx : 1), m[2] / (sx ? sx : 1), m[4] / (sy ? sy : 1), m[5] / (sy ? sy : 1),
                  m[6] / (sy ? sy : 1), m[8] / (sz ? sz : 1), m[9] / (sz ? sz : 1), m[10] / (sz ? sz : 1)};
    // r is column-major 3x3: r[c*3+row]
    float tr = r[0] + r[4] + r[8];
    float q[4];
    if (tr > 0) {
        float s = std::sqrt(tr + 1.f) * 2;
        q[3] = 0.25f * s; q[0] = (r[5] - r[7]) / s; q[1] = (r[6] - r[2]) / s; q[2] = (r[1] - r[3]) / s;
    } else if (r[0] > r[4] && r[0] > r[8]) {
        float s = std::sqrt(1.f + r[0] - r[4] - r[8]) * 2;
        q[3] = (r[5] - r[7]) / s; q[0] = 0.25f * s; q[1] = (r[3] + r[1]) / s; q[2] = (r[6] + r[2]) / s;
    } else if (r[4] > r[8]) {
        float s = std::sqrt(1.f + r[4] - r[0] - r[8]) * 2;
        q[3] = (r[6] - r[2]) / s; q[0] = (r[3] + r[1]) / s; q[1] = 0.25f * s; q[2] = (r[7] + r[5]) / s;
    } else {
        float s = std::sqrt(1.f + r[8] - r[0] - r[4]) * 2;
        q[3] = (r[1] - r[3]) / s; q[0] = (r[6] + r[2]) / s; q[1] = (r[7] + r[5]) / s; q[2] = 0.25f * s;
    }
    float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (int k = 0; k < 4; ++k) o.r[k] = l > 0 ? q[k] / l : (k == 3 ? 1.f : 0.f);
}
M4 M4::Inverse() const {
    const float* a = m;
    float inv[16];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    float det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    M4 r;
    if (std::fabs(det) < 1e-30f) return r;
    for (int i = 0; i < 16; ++i) r.m[i] = inv[i] / det;
    return r;
}

// =============================================================== sampling
namespace {
void Normalize4(float* q) {
    float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (l > 1e-20f) for (int k = 0; k < 4; ++k) q[k] /= l;
}

// out[width] = track value at time t.
void Sample(const Track& tr, float t, float* out) {
    size_t n = tr.times.size();
    int w = tr.width;
    bool cubic = tr.interp == Track::Cubic;
    size_t stride = cubic ? size_t(w) * 3 : size_t(w);
    auto val = [&](size_t k) { return &tr.values[k * stride + (cubic ? w : 0)]; };
    if (!n || tr.values.size() < n * stride) return;
    // Written this way round so that a time that is no number ends here too.
    if (!(t > tr.times[0]) || n == 1) { std::memcpy(out, val(0), sizeof(float) * w); return; }
    if (!(t < tr.times[n - 1])) { std::memcpy(out, val(n - 1), sizeof(float) * w); return; }
    size_t hi = size_t(std::upper_bound(tr.times.begin(), tr.times.end(), t) - tr.times.begin());
    size_t lo = hi - 1;
    float t0 = tr.times[lo], t1 = tr.times[hi], dt = t1 - t0;
    float u = dt > 0 ? (t - t0) / dt : 0;
    if (tr.interp == Track::Step) { std::memcpy(out, val(lo), sizeof(float) * w); return; }
    if (cubic) {
        const float* p0 = val(lo);
        const float* m0 = &tr.values[lo * stride + 2 * w];   // out-tangent of lo
        const float* p1 = val(hi);
        const float* m1 = &tr.values[hi * stride];           // in-tangent of hi
        float u2 = u * u, u3 = u2 * u;
        float h00 = 2 * u3 - 3 * u2 + 1, h10 = u3 - 2 * u2 + u, h01 = -2 * u3 + 3 * u2, h11 = u3 - u2;
        for (int k = 0; k < w; ++k) out[k] = h00 * p0[k] + h10 * dt * m0[k] + h01 * p1[k] + h11 * dt * m1[k];
        if (tr.path == Track::R) Normalize4(out);
        return;
    }
    const float* a = val(lo);
    const float* b = val(hi);
    if (tr.path == Track::R) {
        // slerp, shortest arc
        float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
        float s = d < 0 ? -1.f : 1.f;
        d = std::fabs(d);
        float k0, k1;
        if (d > 0.9995f) { k0 = 1 - u; k1 = u; }
        else {
            float th = std::acos(d), sn = std::sin(th);
            k0 = std::sin((1 - u) * th) / sn;
            k1 = std::sin(u * th) / sn;
        }
        for (int k = 0; k < 4; ++k) out[k] = k0 * a[k] + s * k1 * b[k];
        Normalize4(out);
        return;
    }
    for (int k = 0; k < w; ++k) out[k] = a[k] + (b[k] - a[k]) * u;
}
} // namespace

void EvalPose(const Anim& a, int clip, float t, PoseState& p) {
    size_t n = a.nodes.size();
    p.local.resize(n);
    for (size_t i = 0; i < n; ++i) p.local[i] = a.nodes[i].rest;
    p.weights = a.morphWeights;
    if (clip >= 0 && clip < (int)a.clips.size()) {
        const Clip& c = a.clips[size_t(clip)];
        t = std::clamp(t, c.start, c.end);
        float tmp[64];
        for (const Track& tr : c.tracks) {
            if (tr.width > 64) continue;
            if (tr.path == Track::Weights) {
                if (tr.node < 0 || size_t(tr.node) >= p.weights.size()) continue;
                Sample(tr, t, tmp);
                auto& w = p.weights[size_t(tr.node)];
                for (size_t k = 0; k < w.size() && k < tr.width; ++k) w[k] = tmp[k];
                continue;
            }
            if (tr.node < 0 || size_t(tr.node) >= n) continue;
            Sample(tr, t, tmp);
            Trs& l = p.local[size_t(tr.node)];
            if (tr.path == Track::T) std::memcpy(l.t, tmp, 12);
            else if (tr.path == Track::R) std::memcpy(l.r, tmp, 16);
            else std::memcpy(l.s, tmp, 12);
        }
    }
    p.world.resize(n);
    for (size_t i = 0; i < n; ++i) {
        M4 l = M4::FromTrs(p.local[i]);
        int par = a.nodes[i].parent;
        p.world[i] = par >= 0 && size_t(par) < i ? p.world[size_t(par)] * l : l;
    }
}

// =============================================================== skinning
namespace {
struct PieceJob {
    const Piece* piece;
    std::vector<M4> joints;   // world * invBind per skin joint (skinned)
    M4 rigid;
    const std::vector<float>* weights;
};

void DeformRange(const Anim& a, const PieceJob& j, uint32_t v0, uint32_t v1, float* pos, int16_t* nrm, std::vector<float>& tmpP,
                 std::vector<float>& tmpN) {
    const Piece& pc = *j.piece;
    bool hasN = nrm && !a.bindNrm.empty();
    const float* srcP = &a.bindPos[size_t(v0) * 3];
    std::vector<float>* morphedN = nullptr;
    // Morph targets (sparse adds on a copy of the range).
    bool morphed = false;
    if (pc.morph >= 0 && j.weights && !pc.targets.empty()) {
        for (size_t k = 0; k < pc.targets.size() && k < j.weights->size(); ++k) if ((*j.weights)[k] != 0) morphed = true;
    }
    if (morphed) {
        tmpP.assign(srcP, srcP + size_t(v1 - v0) * 3);
        if (hasN) {
            tmpN.resize(size_t(v1 - v0) * 3);
            for (uint32_t v = v0; v < v1; ++v)
                for (int k = 0; k < 3; ++k) tmpN[size_t(v - v0) * 3 + k] = a.bindNrm[size_t(v) * 4 + k] / 32767.f;
            morphedN = &tmpN;
        }
        for (size_t k = 0; k < pc.targets.size() && k < j.weights->size(); ++k) {
            float w = (*j.weights)[k];
            if (w == 0) continue;
            const MorphTarget& mt = pc.targets[k];
            for (size_t e = 0; e < mt.vtx.size(); ++e) {
                uint32_t v = pc.v0 + mt.vtx[e];
                if (v < v0 || v >= v1) continue;
                float* d = &tmpP[size_t(v - v0) * 3];
                d[0] += w * mt.dpos[e * 3]; d[1] += w * mt.dpos[e * 3 + 1]; d[2] += w * mt.dpos[e * 3 + 2];
                if (morphedN && !mt.dnrm.empty()) {
                    float* dn = &tmpN[size_t(v - v0) * 3];
                    dn[0] += w * mt.dnrm[e * 3]; dn[1] += w * mt.dnrm[e * 3 + 1]; dn[2] += w * mt.dnrm[e * 3 + 2];
                }
            }
        }
        srcP = tmpP.data();
    }
    for (uint32_t v = v0; v < v1; ++v) {
        const float* p = srcP + size_t(v - v0) * 3;
        float n[3] = {0, 0, 0};
        if (hasN) {
            if (morphedN) std::memcpy(n, &tmpN[size_t(v - v0) * 3], 12);
            else for (int k = 0; k < 3; ++k) n[k] = a.bindNrm[size_t(v) * 4 + k] / 32767.f;
        }
        float* op = pos + size_t(v) * 3;
        float on[3];
        if (pc.skin >= 0) {
            const uint16_t* ji = &a.joints[size_t(v) * 4];
            const float* jw = &a.weights[size_t(v) * 4];
            float acc[12] = {0};   // blended 3x4 (column-major cols 0..3)
            float tw = 0;
            for (int k = 0; k < 4; ++k) {
                float w = jw[k];
                if (w <= 0 || ji[k] >= j.joints.size()) continue;
                const float* m = j.joints[ji[k]].m;
                for (int c = 0; c < 4; ++c)
                    for (int r = 0; r < 3; ++r) acc[c * 3 + r] += w * m[c * 4 + r];
                tw += w;
            }
            if (tw <= 0) { std::memcpy(op, p, 12); if (hasN) std::memcpy(on, n, 12); }
            else {
                if (std::fabs(tw - 1) > 1e-3f) for (float& x : acc) x /= tw;
                for (int r = 0; r < 3; ++r) op[r] = acc[r] * p[0] + acc[3 + r] * p[1] + acc[6 + r] * p[2] + acc[9 + r];
                if (hasN) for (int r = 0; r < 3; ++r) on[r] = acc[r] * n[0] + acc[3 + r] * n[1] + acc[6 + r] * n[2];
            }
        } else {
            j.rigid.Point(p, op);
            if (hasN) j.rigid.Dir(n, on);
        }
        if (hasN) {
            int16_t* o = nrm + size_t(v) * 4;
            float l = std::sqrt(on[0] * on[0] + on[1] * on[1] + on[2] * on[2]);
            if (l > 1e-20f) { o[0] = PackSnorm(on[0] / l); o[1] = PackSnorm(on[1] / l); o[2] = PackSnorm(on[2] / l); }
            else o[0] = o[1] = o[2] = 0;
            o[3] = 0;
        }
    }
}
} // namespace

void ApplyPose(const Anim& a, const PoseState& p, float* pos, int16_t* nrm, bool staticToo) {
    std::vector<PieceJob> jobs;
    size_t total = 0;
    for (const Piece& pc : a.pieces) {
        if (!staticToo && !pc.dynamic) continue;
        PieceJob j;
        j.piece = &pc;
        j.weights = pc.morph >= 0 && size_t(pc.morph) < p.weights.size() ? &p.weights[size_t(pc.morph)] : nullptr;
        if (pc.skin >= 0 && size_t(pc.skin) < a.skins.size()) {
            const Skin& s = a.skins[size_t(pc.skin)];
            j.joints.resize(s.joints.size());
            for (size_t k = 0; k < s.joints.size(); ++k) {
                int nd = s.joints[k];
                M4 w = nd >= 0 && size_t(nd) < p.world.size() ? p.world[size_t(nd)] : M4{};
                j.joints[k] = w * M4::From(&s.invBind[k * 16]);
            }
        } else if (pc.node >= 0 && size_t(pc.node) < p.world.size()) {
            j.rigid = p.world[size_t(pc.node)];
        }
        total += pc.v1 - pc.v0;
        jobs.push_back(std::move(j));
    }
    if (jobs.empty()) return;
    unsigned threads = total > 60000 ? std::min(8u, std::max(1u, std::thread::hardware_concurrency())) : 1u;
    if (threads <= 1) {
        std::vector<float> tp, tn;
        for (auto& j : jobs) DeformRange(a, j, j.piece->v0, j.piece->v1, pos, nrm, tp, tn);
        return;
    }
    // Split every piece into chunks so one big mesh also spreads over the threads. Morphed pieces stay whole
    // (their sparse targets are indexed per piece).
    struct Chunk { const PieceJob* j; uint32_t v0, v1; };
    std::vector<Chunk> chunks;
    uint32_t step = uint32_t(std::max<size_t>(total / (threads * 4), 4096));
    for (auto& j : jobs) {
        bool morph = j.piece->morph >= 0 && !j.piece->targets.empty();
        for (uint32_t v = j.piece->v0; v < j.piece->v1; v += morph ? (j.piece->v1 - j.piece->v0) : step)
            chunks.push_back({&j, v, morph ? j.piece->v1 : std::min(j.piece->v1, v + step)});
    }
    std::atomic<size_t> next{0};
    RunParallel(threads, [&](bool) {
        std::vector<float> tp, tn;
        for (size_t i; (i = next.fetch_add(1)) < chunks.size();) DeformRange(a, *chunks[i].j, chunks[i].v0, chunks[i].v1, pos, nrm, tp, tn);
    });
}

void AnimBounds(const Anim& a, int clip, float bmin[3], float bmax[3], int count) {
    size_t nv = a.bindPos.size() / 3;
    std::vector<float> pos(nv * 3);
    for (int k = 0; k < 3; ++k) { bmin[k] = 1e30f; bmax[k] = -1e30f; }
    PoseState p;
    int samples = clip >= 0 ? std::max(1, count) : 1;
    for (int i = 0; i < samples; ++i) {
        float t = clip >= 0 ? a.clips[size_t(clip)].start + ClipDuration(a, clip) * float(i) / float(std::max(1, samples - 1)) : 0;
        EvalPose(a, clip, t, p);
        ApplyPose(a, p, pos.data(), nullptr, true);
        size_t stride = nv > 200000 ? 7 : 1;
        for (size_t v = 0; v < nv; v += stride)
            for (int k = 0; k < 3; ++k) {
                float x = pos[v * 3 + k];
                if (!(x == x) || std::fabs(x) > 1e30f) continue;
                bmin[k] = std::min(bmin[k], x);
                bmax[k] = std::max(bmax[k], x);
            }
    }
    if (bmin[0] > bmax[0]) for (int k = 0; k < 3; ++k) { bmin[k] = -1; bmax[k] = 1; }
}

void BuildBones(const Anim& a, const PoseState& p, const Basis& cam, float camDist, float pxAtTarget, std::vector<OverVtx>& out) {
    out.clear();
    const uint32_t lineC = 0xE6FFB43Cu;   // ABGR in memory: RGBA8 (60, 180, 255, 230) accent blue
    const uint32_t dotC = 0xFFFFFFFFu, dotRim = 0xF0FF9A2Au;
    auto world = [&](size_t i, float* o) { o[0] = p.world[i].m[12]; o[1] = p.world[i].m[13]; o[2] = p.world[i].m[14]; };
    auto px = [&](const float* q) {   // world size of a pixel at q
        Vec3 d = Vec3(q[0], q[1], q[2]) - cam.eye;
        float along = std::max(d.Dot(cam.f), camDist * 0.01f);
        return pxAtTarget * along / std::max(camDist, 1e-12f);
    };
    auto push = [&](const Vec3& v, uint32_t c) { out.push_back(OverVtx{{v.x, v.y, v.z}, c}); };
    for (size_t i = 0; i < a.nodes.size() && i < p.world.size(); ++i) {
        if (!a.nodes[i].joint) continue;
        int par = a.nodes[i].parent;
        if (par < 0 || !a.nodes[size_t(par)].joint) continue;
        float pa[3], pb[3];
        world(size_t(par), pa);
        world(i, pb);
        Vec3 A(pa[0], pa[1], pa[2]), B(pb[0], pb[1], pb[2]);
        Vec3 d = B - A;
        if (d.Len() < 1e-12f) continue;
        // Side vector perpendicular to the bone and the view direction: a 2 px wide ribbon facing the camera.
        Vec3 side = d.Cross(cam.f).Norm();
        if (side.Len() < 0.5f) side = cam.r;
        Vec3 sa = side * px(pa), sb = side * px(pb);
        push(A - sa, lineC); push(A + sa, lineC); push(B + sb, lineC);
        push(A - sa, lineC); push(B + sb, lineC); push(B - sb, lineC);
    }
    // Joint dots: an 8-sided disc (white core over an accent rim).
    for (size_t i = 0; i < a.nodes.size() && i < p.world.size(); ++i) {
        if (!a.nodes[i].joint) continue;
        float q[3];
        world(i, q);
        Vec3 C(q[0], q[1], q[2]);
        float s = px(q);
        for (int ring = 0; ring < 2; ++ring) {
            float r = s * (ring ? 2.2f : 3.6f);
            uint32_t c = ring ? dotC : dotRim;
            for (int k = 0; k < 8; ++k) {
                float a0 = k * 0.785398f, a1 = (k + 1) * 0.785398f;
                Vec3 p0 = C + cam.r * (std::cos(a0) * r) + cam.u * (std::sin(a0) * r);
                Vec3 p1 = C + cam.r * (std::cos(a1) * r) + cam.u * (std::sin(a1) * r);
                push(C, c); push(p1, c); push(p0, c);
            }
        }
    }
}

void MarkDynamicPieces(Anim& a) {
    std::vector<bool> moving(a.nodes.size(), false), morphMoving(a.morphWeights.size(), false);
    for (auto& c : a.clips)
        for (auto& t : c.tracks) {
            if (t.path == Track::Weights) { if (t.node >= 0 && size_t(t.node) < morphMoving.size()) morphMoving[size_t(t.node)] = true; }
            else if (t.node >= 0 && size_t(t.node) < moving.size()) moving[size_t(t.node)] = true;
        }
    for (size_t i = 0; i < a.nodes.size(); ++i) {   // parents come first
        int par = a.nodes[i].parent;
        if (par >= 0 && moving[size_t(par)]) moving[i] = true;
    }
    for (auto& pc : a.pieces) {
        bool d = false;
        if (pc.skin >= 0 && size_t(pc.skin) < a.skins.size())
            for (int j : a.skins[size_t(pc.skin)].joints) if (j >= 0 && size_t(j) < moving.size() && moving[size_t(j)]) { d = true; break; }
        if (!d && pc.skin < 0 && pc.node >= 0 && size_t(pc.node) < moving.size()) d = moving[size_t(pc.node)];
        if (!d && pc.morph >= 0 && size_t(pc.morph) < morphMoving.size()) d = morphMoving[size_t(pc.morph)];
        pc.dynamic = d;
    }
}

void SortNodes(Anim& a) {
    size_t n = a.nodes.size();
    std::vector<int> order, newIdx(n, -1);
    std::vector<std::vector<int>> kids(n);
    std::vector<int> roots;
    for (size_t i = 0; i < n; ++i) {
        int p = a.nodes[i].parent;
        if (p >= 0 && size_t(p) < n && size_t(p) != i) kids[size_t(p)].push_back(int(i));
        else roots.push_back(int(i));
    }
    std::vector<int> stack(roots.rbegin(), roots.rend());
    while (!stack.empty()) {
        int i = stack.back();
        stack.pop_back();
        if (newIdx[size_t(i)] >= 0) continue;   // cycle guard
        newIdx[size_t(i)] = int(order.size());
        order.push_back(i);
        for (auto it = kids[size_t(i)].rbegin(); it != kids[size_t(i)].rend(); ++it) stack.push_back(*it);
    }
    for (size_t i = 0; i < n; ++i) if (newIdx[i] < 0) { newIdx[i] = int(order.size()); order.push_back(int(i)); }   // cycles
    bool same = true;
    for (size_t i = 0; i < n; ++i) if (order[i] != int(i)) same = false;
    if (same) return;
    std::vector<AnimNode> nodes(n);
    for (size_t i = 0; i < n; ++i) {
        nodes[i] = std::move(a.nodes[size_t(order[i])]);
        if (nodes[i].parent >= 0) {
            nodes[i].parent = newIdx[size_t(nodes[i].parent)];
            if (nodes[i].parent >= int(i)) nodes[i].parent = -1;
        }
    }
    a.nodes = std::move(nodes);
    auto remap = [&](int& x) { if (x >= 0 && size_t(x) < n) x = newIdx[size_t(x)]; };
    for (auto& c : a.clips) for (auto& t : c.tracks) if (t.path != Track::Weights) remap(t.node);
    for (auto& s : a.skins) for (int& j : s.joints) remap(j);
    for (auto& pc : a.pieces) remap(pc.node);
    for (int& m : a.morphNode) remap(m);
}

} // namespace glimpse::model
