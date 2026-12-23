// Pluto "model" module - 3DS, the exchange file of 3D Studio: nested chunks, objects of at most 65536 corners, materials
// with 8.3 texture names. Corners are stored where they stand in the scene, so the placement in the keyframe part is only
// needed for further copies of an object. Z up. Movement is not played.
#include "model/model_build.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

namespace glimpse::model {

namespace {
struct Span {
    const uint8_t *p, *end;
    size_t Left() const { return size_t(end - p); }
    bool U16(uint16_t& v) { if (Left() < 2) return false; std::memcpy(&v, p, 2); p += 2; return true; }
    bool U32(uint32_t& v) { if (Left() < 4) return false; std::memcpy(&v, p, 4); p += 4; return true; }
    bool Floats(float* v, int n) { if (Left() < size_t(n) * 4) return false; std::memcpy(v, p, size_t(n) * 4); p += size_t(n) * 4; return true; }
    std::string Text() {
        const uint8_t* q = p;
        while (q < end && *q && q - p < 512) ++q;
        std::string s(reinterpret_cast<const char*>(p), size_t(q - p));
        p = q < end ? q + 1 : end;
        return s;
    }
    // The next chunk inside this one. A length that doesn't fit ends with this chunk.
    bool Next(uint16_t& id, Span& in) {
        uint32_t len = 0;
        if (Left() < 6 || !U16(id) || !U32(len)) return false;
        const size_t body = len < 6 || len - 6 > Left() ? Left() : len - 6;
        in = {p, p + body};
        p += body;
        return true;
    }
};

struct Mat4 {   // column vectors, last row 0 0 0 1
    double m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    Mat4 operator*(const Mat4& b) const {
        Mat4 r;
        for (int i = 0; i < 3; ++i) for (int j = 0; j < 4; ++j) r.m[i][j] = m[i][0] * b.m[0][j] + m[i][1] * b.m[1][j] + m[i][2] * b.m[2][j] + (j == 3 ? m[i][3] : 0);
        return r;
    }
    double Det() const {
        return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    }
    bool Inverse(Mat4& r) const {
        const double d = Det();
        if (!(std::fabs(d) > 1e-18) || !std::isfinite(d)) return false;
        for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
            const int a = (j + 1) % 3, b = (j + 2) % 3, c = (i + 1) % 3, e = (i + 2) % 3;
            r.m[i][j] = (m[a][c] * m[b][e] - m[a][e] * m[b][c]) / d;
        }
        for (int i = 0; i < 3; ++i) r.m[i][3] = -(r.m[i][0] * m[0][3] + r.m[i][1] * m[1][3] + r.m[i][2] * m[2][3]);
        return true;
    }
};

struct Object {
    MeshIn mesh;                                  // Z up until it is placed
    std::vector<std::pair<std::string, std::vector<uint16_t>>> groups;
    Mat4 at;                                      // its own axes in the scene
    bool hidden = false;
};
struct Node { std::string name; uint16_t id = 0, parent = 0xFFFF; float pivot[3]{}, pos[3]{}, rot[4]{0, 0, 0, 1}, scale[3]{1, 1, 1}; int keys = 0; };

void ReadColor(Span c, float out[3]) {
    uint16_t id; Span in;
    while (c.Next(id, in)) {
        if (id == 0x0010 || id == 0x0013) { float v[3]; if (in.Floats(v, 3)) { for (int k = 0; k < 3; ++k) out[k] = SrgbToLinear(v[k]); if (id == 0x0010) return; } }
        else if ((id == 0x0011 || id == 0x0012) && in.Left() >= 3) { for (int k = 0; k < 3; ++k) out[k] = SrgbToLinear(in.p[k] / 255.f); if (id == 0x0011) return; }
    }
}
float ReadPercent(Span c, float fallback) {
    uint16_t id; Span in;
    while (c.Next(id, in)) {
        if (id == 0x0030) { uint16_t v; if (in.U16(v)) return int16_t(v) / 100.f; }
        if (id == 0x0031) { float v; if (in.Floats(&v, 1)) return v; }
    }
    return fallback;
}
int ReadMap(Scene& s, Span c, int maxSize, float xf[6]) {
    uint16_t id; Span in;
    std::string name;
    float su = 1, sv = 1, ou = 0, ov = 0;
    while (c.Next(id, in)) {
        if (id == 0xA300) name = in.Text();
        else if (id == 0xA354) in.Floats(&sv, 1);
        else if (id == 0xA356) in.Floats(&su, 1);
        else if (id == 0xA358) in.Floats(&ou, 1);
        else if (id == 0xA35A) in.Floats(&ov, 1);
    }
    auto fine = [](float v) { return std::isfinite(v) && std::fabs(v) < 1e4f; };
    if (su && sv && fine(su) && fine(sv) && fine(ou) && fine(ov)) { const float t[6] = {su, 0, ou, 0, sv, 1 - sv - ov}; std::memcpy(xf, t, sizeof t); }
    return AddTexture(s, FromFileBytes(name), maxSize);
}

void ReadMaterial(Scene& s, Span c, std::map<std::string, int>& byName) {
    Material m;
    std::string name;
    float shine = 0.2f, clear = 0, glow = 0, xf[6] = {1, 0, 0, 0, 1, 0}, other[6];
    int opacity = -1;
    uint16_t id; Span in;
    while (c.Next(id, in)) {
        switch (id) {
        case 0xA000: name = in.Text(); break;
        case 0xA020: ReadColor(in, m.base); break;
        case 0xA040: shine = ReadPercent(in, shine); break;
        case 0xA050: clear = ReadPercent(in, 0); break;
        case 0xA080: glow = std::max(glow, 1.f); break;
        case 0xA084: glow = ReadPercent(in, glow); break;
        case 0xA200: m.map[kTexBase].tex = ReadMap(s, in, 2048, xf); break;
        case 0xA210: opacity = ReadMap(s, in, 2048, other); break;
        case 0xA230: m.map[kTexNormal].tex = ReadMap(s, in, 2048, other); break;
        }
    }
    m.name = FromFileBytes(name);
    if (glow > 0) for (int k = 0; k < 3; ++k) m.emissive[k] = m.base[k] * std::min(glow, 1.f);
    if (m.tex() >= 0) m.base[0] = m.base[1] = m.base[2] = 1;   // the picture instead of the colour, as renderers of the time did
    m.roughness = std::clamp(1 - 0.8f * std::clamp(shine, 0.f, 1.f), 0.15f, 1.f);
    m.base[3] = 1 - std::clamp(clear, 0.f, 1.f);
    if (m.base[3] < 0.99f) m.alpha = AlphaMode::Blend;
    if (opacity >= 0 && m.tex() >= 0) {
        if (opacity != m.tex() && !s.textures[size_t(opacity)].path.empty()) s.textures[size_t(m.tex())].alphaPath = s.textures[size_t(opacity)].path;
        m.alpha = AlphaMode::Mask;
    }
    for (auto& r : m.map) std::memcpy(r.xf, xf, sizeof xf);
    byName.emplace(name, int(s.materials.size()));
    s.materials.push_back(std::move(m));
}

bool ReadMesh(Span c, Object& o) {
    uint16_t id; Span in;
    while (c.Next(id, in)) {
        uint16_t n = 0;
        if (id == 0x4110 && o.mesh.p.empty() && in.U16(n)) {
            const size_t have = std::min<size_t>(n, in.Left() / 12);
            o.mesh.p.resize(have * 3);
            if (have) std::memcpy(o.mesh.p.data(), in.p, have * 12);
        } else if (id == 0x4140 && o.mesh.uv.empty() && in.U16(n)) {
            const size_t have = std::min<size_t>(n, in.Left() / 8);
            o.mesh.uv.resize(have * 2);
            if (have) std::memcpy(o.mesh.uv.data(), in.p, have * 8);
            for (size_t i = 0; i < have; ++i) o.mesh.uv[i * 2 + 1] = 1 - o.mesh.uv[i * 2 + 1];
        } else if (id == 0x4120 && o.mesh.tri.empty() && in.U16(n)) {
            const size_t have = std::min<size_t>(n, in.Left() / 8);
            for (size_t i = 0; i < have; ++i, in.p += 8) { uint16_t f[3]; std::memcpy(f, in.p, 6); for (uint16_t v : f) o.mesh.tri.push_back(v); }
            uint16_t sub; Span q;
            while (in.Next(sub, q)) {
                if (sub == 0x4130) {
                    std::string name = q.Text();
                    uint16_t k = 0;
                    q.U16(k);
                    std::vector<uint16_t> faces(std::min<size_t>(k, q.Left() / 2));
                    if (!faces.empty()) std::memcpy(faces.data(), q.p, faces.size() * 2);
                    o.groups.emplace_back(std::move(name), std::move(faces));
                } else if (sub == 0x4150) {
                    o.mesh.smooth.assign(have, 0);
                    std::memcpy(o.mesh.smooth.data(), q.p, std::min(have, q.Left() / 4) * 4);
                }
            }
        } else if (id == 0x4160) {
            float m[12];
            if (in.Floats(m, 12)) for (int col = 0; col < 4; ++col) for (int row = 0; row < 3; ++row) o.at.m[row][col] = m[col * 3 + row];
        }
    }
    return !o.mesh.tri.empty() && !o.mesh.p.empty();
}

// The first key of a track, which is where the object starts.
int FirstKey(Span c, float* v, int n) {
    uint32_t keys = 0, frame = 0;
    uint16_t flags = 0;
    if (c.Left() < 10) return 0;
    c.p += 10;
    if (!c.U32(keys) || !keys || !c.U32(frame) || !c.U16(flags)) return 0;
    for (int b = 0; b < 5; ++b) if (flags >> b & 1) { if (c.Left() < 4) return 0; c.p += 4; }
    float t[4];
    if (!c.Floats(t, n)) return 0;
    for (int k = 0; k < n; ++k) if (!std::isfinite(t[k])) return 0;
    std::memcpy(v, t, size_t(n) * 4);
    return int(std::min<uint32_t>(keys, 1 << 20));
}
Mat4 Local(const Node& n) {
    double x = n.rot[1], y = n.rot[2], z = n.rot[3];
    const double l = std::sqrt(x * x + y * y + z * z), a = l > 1e-9 ? -double(n.rot[0]) : 0;
    if (l > 1e-9) { x /= l; y /= l; z /= l; }
    const double c = std::cos(a), s = std::sin(a), C = 1 - c;
    const double r[3][3] = {{c + x * x * C, x * y * C - z * s, x * z * C + y * s}, {y * x * C + z * s, c + y * y * C, y * z * C - x * s}, {z * x * C - y * s, z * y * C + x * s, c + z * z * C}};
    Mat4 m;
    for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) m.m[i][j] = r[i][j] * n.scale[j]; m.m[i][3] = n.pos[i]; }
    return m;
}
} // namespace

bool Load3ds(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile f;
    if (!f.Open(path)) { err = L"cannot read the file"; return false; }
    Span all{f.Data(), f.Data() + f.Size()}, main{};
    uint16_t id = 0;
    if (!all.Next(id, main) || id != 0x4D4D) { err = L"not a 3D Studio file"; return false; }
    uint32_t says = 0;
    std::memcpy(&says, f.Data() + 2, 4);           // how long the file says it is
    std::map<std::string, int> materials;
    std::vector<std::pair<std::string, Object>> objects;
    std::vector<Node> nodes;
    uint32_t version = 0;
    Span in, c, q;
    while (main.Next(id, in)) {
        if (id == 0x0002) in.U32(version);
        else if (id == 0x3D3D) {
            while (in.Next(id, c)) {
                if (ctx.Cancelled()) { err = L"cancelled"; return false; }
                if (id == 0xAFFF && s.materials.size() < 20000) ReadMaterial(s, c, materials);
                else if (id == 0x4000) {
                    Object o;
                    std::string name = c.Text();
                    bool mesh = false;
                    while (c.Next(id, q)) {
                        if (id == 0x4100 && !mesh) mesh = ReadMesh(q, o);
                        else if (id == 0x4010) o.hidden = true;
                    }
                    if (mesh) objects.emplace_back(std::move(name), std::move(o));
                }
            }
        } else if (id == 0xB000) {
            while (in.Next(id, c)) {
                if (id != 0xB002 || nodes.size() > 0xFFFF) continue;
                Node n;
                n.id = uint16_t(nodes.size());
                while (c.Next(id, q)) {
                    if (id == 0xB030) q.U16(n.id);
                    else if (id == 0xB010) { n.name = q.Text(); uint16_t skip; q.U16(skip); q.U16(skip); q.U16(n.parent); }
                    else if (id == 0xB013) q.Floats(n.pivot, 3);
                    else if (id == 0xB020) n.keys = std::max(n.keys, FirstKey(q, n.pos, 3));
                    else if (id == 0xB021) n.keys = std::max(n.keys, FirstKey(q, n.rot, 4));
                    else if (id == 0xB022) n.keys = std::max(n.keys, FirstKey(q, n.scale, 3));
                }
                nodes.push_back(std::move(n));
            }
        }
    }
    if (objects.empty()) { err = L"no triangle meshes in the file"; return false; }
    std::map<uint16_t, size_t> byId;
    for (size_t i = 0; i < nodes.size(); ++i) byId.emplace(nodes[i].id, i);
    auto world = [&](size_t i) {
        Mat4 m = Local(nodes[i]);
        for (int depth = 0; depth < 100 && nodes[i].parent != 0xFFFF; ++depth) {
            auto it = byId.find(nodes[i].parent);
            if (it == byId.end() || it->second == i) break;
            i = it->second;
            m = Local(nodes[i]) * m;
        }
        return m;
    };
    const bool allHidden = std::all_of(objects.begin(), objects.end(), [](auto& o) { return o.second.hidden; });
    MeshBuilder b(s);
    size_t done = 0, hidden = 0;
    int keys = 0;
    for (auto& n : nodes) keys = std::max(keys, n.keys);
    for (auto& [name, o] : objects) {
        ctx.Progress(.1f + .9f * float(done++) / float(objects.size()));
        if (o.hidden && !allHidden) { ++hidden; continue; }
        MeshIn& m = o.mesh;
        m.mat.assign(m.Triangles(), -1);
        for (auto& [mat, faces] : o.groups) {
            auto it = materials.find(mat);
            if (it == materials.end()) continue;
            for (uint16_t k : faces) if (k < m.mat.size()) m.mat[k] = it->second;
            if (s.materials[size_t(it->second)].mesh.empty()) s.materials[size_t(it->second)].mesh = FromFileBytes(name);
        }
        if (m.uv.size() / 2 == m.p.size() / 3) m.triUv = m.tri;
        // The object itself where its corners say, then the copies the keyframe part places.
        std::vector<Mat4> places(1);
        bool first = true;
        Mat4 inv;
        const bool can = o.at.Inverse(inv);
        for (size_t i = 0; i < nodes.size() && can && places.size() < 4096; ++i) {
            if (nodes[i].name != name) continue;
            if (std::exchange(first, false)) continue;
            Mat4 pivot;
            for (int k = 0; k < 3; ++k) pivot.m[k][3] = -nodes[i].pivot[k];
            places.push_back(world(i) * pivot * inv);
        }
        const std::vector<float> corners = m.p;
        m.name = FromFileBytes(name);
        for (auto& at : places) {
            for (size_t i = 0; i + 2 < corners.size(); i += 3) {
                double v[3];
                for (int k = 0; k < 3; ++k) v[k] = at.m[k][0] * corners[i] + at.m[k][1] * corners[i + 1] + at.m[k][2] * corners[i + 2] + at.m[k][3];
                m.p[i] = float(v[0]); m.p[i + 1] = float(v[2]); m.p[i + 2] = float(-v[1]);
            }
            m.flip = at.Det() < 0;
            if (!b.Add(m, err, ctx)) return false;
        }
        m = MeshIn{};
    }
    if (!b.Finish(err)) return false;
    s.format = version ? Format(L"3D Studio 3DS (version %u)", version) : L"3D Studio 3DS";
    s.upAxis = L"Z up";
    if (says > f.Size()) s.info.push_back({L"Damaged", L"The end of the file is missing"});
    if (hidden) s.info.push_back({L"Hidden", Some(hidden, L"object") + L" the file hides"});
    if (keys > 1) s.info.push_back({L"Animation", L"In the file. Pluto shows the start"});
    if (b.skipped) s.info.push_back({L"Left out", Some(b.skipped, L"triangle") + L" with corners that aren't in the file"});
    return true;
}

} // namespace glimpse::model
