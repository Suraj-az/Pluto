// Pluto "model" module - OFF, the Geomview object file: text or binary, with the usual prefixes ST (texture), C (colours),
// N (normals), 4 (homogeneous corners) and nOFF with three dimensions. Colours per corner or per face. The format states no
// unit and no axis: shown as it is, Y up.
#include "model/model_build.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::model {

namespace {
// Numbers separated by white space, '#' comments to the end of the line.
struct Words {
    const char *p, *end;
    bool Skip(bool sameLine) {
        while (p < end) {
            if (*p == '#') { while (p < end && *p != '\n') ++p; continue; }
            if (*p == '\n' && sameLine) return false;
            if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return true;
            ++p;
        }
        return false;
    }
    bool Float(float& v, bool sameLine = false) {
        if (!Skip(sameLine)) return false;
        const char* q = ParseFloat(p, end, v);
        if (q == p) return false;
        p = q;
        return true;
    }
    bool Int(int64_t& v) {
        if (!Skip(false)) return false;
        const char* q = p;
        const bool neg = *q == '-';
        if (neg || *q == '+') ++q;
        const char* d = q;
        v = 0;
        while (q < end && unsigned(*q - '0') < 10 && q - d < 18) v = v * 10 + (*q++ - '0');
        if (q == d) return false;
        p = q;
        if (neg) v = -v;
        return true;
    }
    void Line() { while (p < end && *p != '\n') ++p; }
};
struct Big {   // the binary form: 32-bit, high byte first
    const uint8_t *p, *end;
    bool U32(uint32_t& v) { if (end - p < 4) return false; v = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; p += 4; return true; }
    bool Float(float& v) { uint32_t u; if (!U32(u)) return false; std::memcpy(&v, &u, 4); return true; }
};
// Text files write 0..1 or 0..255, and only the whole file tells which: "1 0 0" is red in one and black in the other.
struct Raw { float v[4]; int n; };
uint32_t ColorOf(const float* c, int n, bool whole) {
    const float k = whole ? 1 / 255.f : 1.f;
    auto f = [&](int i) { return std::clamp(c[i] * k, 0.f, 1.f); };
    return PackColor(f(0), f(1), f(2), n > 3 ? f(3) : 1.f);
}
} // namespace

bool LoadOff(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile f;
    if (!f.Open(path)) { err = L"cannot read the file"; return false; }
    Words w{reinterpret_cast<const char*>(f.Data()), reinterpret_cast<const char*>(f.Data()) + f.Size()};
    if (f.Size() >= 3 && !std::memcmp(w.p, "\xEF\xBB\xBF", 3)) w.p += 3;
    // ---- [ST][C][N][4][n]OFF [Ndim] [BINARY]; some writers put the counts straight behind it
    if (!w.Skip(false)) { err = L"empty file"; return false; }
    bool st = false, c = false, n = false, four = false, dims = false;
    const char* q = w.p;
    auto take = [&](const char* t) { const size_t l = std::strlen(t); if (size_t(w.end - q) < l || std::memcmp(q, t, l)) return false; q += l; return true; };
    st = take("ST"); c = take("C"); n = take("N"); four = take("4"); dims = take("n");
    const bool bare = !(st || c || n || four || dims) && unsigned(*q - '0') < 10;   // the word may be left out
    if (!bare && !take("OFF")) { err = L"not an OFF file"; return false; }
    w.p = q;
    int64_t dim = 3, nv = 0, nf = 0, ne = 0;
    if (dims && !w.Int(dim)) { err = L"OFF without its number of dimensions"; return false; }
    if (dim != 3) { err = Format(L"an OFF file with %lld dimensions", (long long)dim); return false; }
    w.Skip(true);
    const bool binary = w.end - w.p >= 6 && !std::memcmp(w.p, "BINARY", 6);
    const int corner = four ? 4 : 3;
    MeshIn m;
    bool anyFaceColor = false;
    std::vector<uint32_t> vcol;
    std::vector<int> ring;
    size_t points = 0;
    std::vector<Raw> rawV, rawF;                   // text: colours as written
    std::vector<uint32_t> faceOf;                 // per triangle: rawF + 1, 0 = none
    float most = 0;
    auto raw = [&](const float* x, int k) { Raw r{{0, 0, 0, 1}, k}; for (int i = 0; i < k; ++i) { r.v[i] = x[i]; most = std::max(most, x[i]); } return r; };
    auto room = [&](uint64_t bytes) { return bytes <= f.Size() && nv >= 0 && nf >= 0 && nv < (int64_t(1) << 27) && nf < (int64_t(1) << 28); };
    auto vertex = [&](const float* v) {
        const float d = four && v[3] != 0 ? 1 / v[3] : 1;
        for (int k = 0; k < 3; ++k) m.p.push_back(v[k] * d);
    };
    auto face = [&](uint32_t col) {
        for (int i : ring) if (i < 0 || i >= nv) return false;
        ForEachTriangle(m.p, ring, [&](int a, int b, int d) {
            for (int k : {a, b, d}) {
                const uint32_t v = uint32_t(ring[size_t(k)]);
                m.tri.push_back(v);
                if (n) m.triN.push_back(v);
                if (st) m.triUv.push_back(v);
                m.triCol.push_back(col ? col : vcol.empty() ? 0xFFCCCCCCu : vcol[v]);
            }
        });
        if (col) anyFaceColor = true;
        return true;
    };
    uint64_t badFaces = 0;
    if (binary) {
        w.Line();
        Big b{reinterpret_cast<const uint8_t*>(w.p) + (w.p < w.end), reinterpret_cast<const uint8_t*>(w.end)};
        uint32_t a = 0, d = 0, e = 0;
        if (!b.U32(a) || !b.U32(d) || !b.U32(e)) { err = L"OFF without counts"; return false; }
        nv = a; nf = d; ne = e;
        if (!room(uint64_t(nv) * 12 + uint64_t(nf) * 8)) { err = L"the OFF file is shorter than it says"; return false; }
        for (int64_t i = 0; i < nv; ++i) {
            float v[4]{}, x[4]{};
            for (int k = 0; k < corner; ++k) if (!b.Float(v[k])) { err = L"the OFF file ends early"; return false; }
            vertex(v);
            if (n) for (int k = 0; k < 3; ++k) { b.Float(x[k]); m.n.push_back(x[k]); }
            if (c) { for (int k = 0; k < 4; ++k) b.Float(x[k]); vcol.push_back(ColorOf(x, 4, false)); }
            if (st) { float t[2]{}; b.Float(t[0]); b.Float(t[1]); m.uv.push_back(t[0]); m.uv.push_back(1 - t[1]); }
            if (!(i & 0xFFFF)) { if (ctx.Cancelled()) { err = L"cancelled"; return false; } ctx.Progress(.5f * float(i) / float(nv)); }
        }
        for (int64_t i = 0; i < nf; ++i) {
            uint32_t k = 0, comps = 0;
            if (!b.U32(k) || k > uint64_t(b.end - b.p) / 4) { err = L"the OFF file ends early"; return false; }
            ring.clear();
            for (uint32_t j = 0; j < k; ++j) { uint32_t v; b.U32(v); ring.push_back(int(v & 0x7FFFFFFF)); }
            if (!b.U32(comps) || comps > 4) { err = L"the OFF file ends early"; return false; }
            float x[4]{};
            for (uint32_t j = 0; j < comps; ++j) b.Float(x[j]);
            if (k < 3) { ++points; continue; }
            if (!face(comps >= 3 ? ColorOf(x, int(comps), false) : 0)) ++badFaces;
            if (!(i & 0xFFFF)) { if (ctx.Cancelled()) { err = L"cancelled"; return false; } ctx.Progress(.5f + .4f * float(i) / float(nf)); }
        }
    } else {
        if (!w.Int(nv) || !w.Int(nf)) { err = L"OFF without counts"; return false; }
        float edges = 0;
        if (w.Float(edges, true)) ne = int64_t(edges);
        if (!room(uint64_t(std::max<int64_t>(nv, 0)) * 6 + uint64_t(std::max<int64_t>(nf, 0)) * 4)) { err = L"the OFF file is shorter than it says"; return false; }
        w.Line();
        const char* begin = w.p;
        const float size = float(std::max<ptrdiff_t>(1, w.end - begin));
        for (int64_t i = 0; i < nv; ++i) {
            float v[4]{}, x[16];
            for (int k = 0; k < corner; ++k) if (!w.Float(v[k])) { err = L"the OFF file ends early"; return false; }
            vertex(v);
            int have = 0;
            while (have < 16 && w.Float(x[have], true)) ++have;
            int at = 0;
            if (n) { for (int k = 0; k < 3; ++k) m.n.push_back(at + k < have ? x[at + k] : 0.f); at += 3; }
            const int left = std::max(0, have - at - (st ? 2 : 0));
            if (c || (left >= 3 && !st)) {   // colours without the C in the header are common
                rawV.resize(size_t(i), Raw{{}, 0});
                rawV.push_back(left >= 3 ? raw(x + at, std::min(left, 4)) : Raw{{}, 0});
                at += std::min(left, 4);
            }
            if (st) { m.uv.push_back(at < have ? x[at] : 0.f); m.uv.push_back(at + 1 < have ? 1 - x[at + 1] : 0.f); }
            w.Line();
            if (!(i & 0xFFFF)) { if (ctx.Cancelled()) { err = L"cancelled"; return false; } ctx.Progress(.9f * float(w.p - begin) / size); }
        }
        for (int64_t i = 0; i < nf; ++i) {
            int64_t k = 0, v = 0;
            if (!w.Int(k) || k < 0 || k > (w.end - w.p) / 2 + 1) { err = L"the OFF file ends early"; return false; }
            ring.clear();
            for (int64_t j = 0; j < k; ++j) { if (!w.Int(v)) { err = L"the OFF file ends early"; return false; } ring.push_back(v < 0 || v >= nv ? -1 : int(v)); }
            float x[4]{};
            int have = 0;
            while (have < 4 && w.Float(x[have], true)) ++have;
            w.Line();
            if (k < 3) { ++points; continue; }
            if (!face(0)) { ++badFaces; continue; }
            if (have >= 3) rawF.push_back(raw(x, have));
            if (!rawF.empty()) faceOf.resize(m.Triangles(), have >= 3 ? uint32_t(rawF.size()) : 0);
            if (!(i & 0xFFFF)) { if (ctx.Cancelled()) { err = L"cancelled"; return false; } ctx.Progress(.9f * float(w.p - begin) / size); }
        }
    }
    if (m.tri.empty()) { err = nv && !nf ? L"OFF point clouds are not supported (no faces)" : L"OFF without faces"; return false; }
    if (!rawV.empty()) {
        rawV.resize(size_t(nv), Raw{{}, 0});
        for (auto& r : rawV) vcol.push_back(r.n ? ColorOf(r.v, r.n, most > 1) : 0xFFCCCCCCu);
        for (size_t i = 0; i < m.triCol.size(); ++i) m.triCol[i] = vcol[m.tri[i]];
    }
    for (size_t t = 0; t < faceOf.size(); ++t) if (faceOf[t]) {
        const Raw& r = rawF[faceOf[t] - 1];
        for (int k = 0; k < 3; ++k) m.triCol[t * 3 + size_t(k)] = ColorOf(r.v, r.n, most > 1);
        anyFaceColor = true;
    }
    if (!anyFaceColor && vcol.empty()) std::vector<uint32_t>().swap(m.triCol);
    s.format = std::wstring(L"OFF (") + (binary ? L"binary)" : L"text)");
    MeshBuilder b(s);
    if (!b.Add(m, err, ctx) || !b.Finish(err)) return false;
    s.sourceVerts = uint64_t(nv);
    if (badFaces + b.skipped) s.info.push_back({L"Left out", Some(badFaces + b.skipped, L"face") + L" with corners that aren't in the file"});
    if (points) s.info.push_back({L"Not shown", Format(L"%llu points and lines", (unsigned long long)points)});
    return true;
}

} // namespace glimpse::model
