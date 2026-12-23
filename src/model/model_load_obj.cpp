// Pluto "model" module - Wavefront OBJ: the geometry by a parser of our own that works on all cores (files of several hundred
// MB are common), the .mtl through tinyobjloader (fed from memory, so Unicode paths work).
// OBJ indexes position / texcoord / normal separately: we weld the (v, vt, vn) triples into one
// vertex each. Without normals in the file, smooth normals are accumulated per *position* so UV
// seams don't show as creases.
#define TINYOBJLOADER_IMPLEMENTATION
#include "tinyobj/tiny_obj_loader.h"
#include "model/model_links.h"
#include "model/model_texmatch.h"
#include "model/model_blend_mesh.h"
#include "model/model_common.h"
#include "core/util.h"
#include <algorithm>
#include <cstring>
#include <cmath>
#include <atomic>
#include <map>
#include <thread>
#include <streambuf>
#include <istream>

namespace glimpse::model {

std::wstring FromFileBytes(const std::string& s) {
    // Paths inside OBJ/MTL are usually UTF-8, sometimes the ANSI code page.
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    UINT cp = n > 0 ? CP_UTF8 : AnsiCodePage();
    n = MultiByteToWideChar(cp, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(cp, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

namespace {
struct MemBuf : std::streambuf {
    MemBuf(const char* b, size_t n) { char* p = const_cast<char*>(b); setg(p, p, p + n); }
};

// A material guessed from its name, for OBJ files whose .mtl didn't come along ("Gloss_Red", "Matte_Black",
// "Windows", "Chrome" ...): better than an all-white model. Colours are sRGB like an .mtl's Kd.
tinyobj::material_t GuessMaterial(const std::string& name) {
    std::string n = name;
    for (auto& c : n) c = char(tolower(uint8_t(c)));
    auto has = [&](const char* w) { return n.find(w) != std::string::npos; };
    tinyobj::material_t m;
    m.name = name;
    float c[3] = {0.72f, 0.72f, 0.72f};
    auto set = [&](float r, float g, float b) { c[0] = r; c[1] = g; c[2] = b; };
    float rough = 0.5f, metal = 0.f, dissolve = 1.f;
    struct W { const char* w; float r, g, b; };
    static const W colors[] = {
        {"black", 0.03f, 0.03f, 0.035f}, {"white", 0.92f, 0.92f, 0.92f}, {"red", 0.72f, 0.04f, 0.04f}, {"green", 0.08f, 0.5f, 0.12f},
        {"blue", 0.05f, 0.2f, 0.7f}, {"yellow", 0.95f, 0.78f, 0.08f}, {"orange", 0.95f, 0.42f, 0.05f}, {"purple", 0.4f, 0.12f, 0.6f},
        {"pink", 0.95f, 0.45f, 0.65f}, {"brown", 0.4f, 0.24f, 0.12f}, {"grey", 0.42f, 0.42f, 0.42f}, {"gray", 0.42f, 0.42f, 0.42f},
        {"silver", 0.8f, 0.8f, 0.82f}, {"gold", 1.f, 0.77f, 0.34f}, {"copper", 0.95f, 0.64f, 0.54f}, {"wood", 0.55f, 0.36f, 0.2f},
    };
    for (auto& w : colors) if (has(w.w)) { set(w.r, w.g, w.b); break; }
    if (has("gloss") || has("paint") || has("car")) rough = 0.2f;
    if (has("matte") || has("rubber") || has("tyre") || has("tire") || has("plastic")) rough = 0.85f;
    if (has("rubber") || has("tyre") || has("tire")) set(0.04f, 0.04f, 0.04f);
    if (has("chrome") || has("mirror") || has("metal") || has("steel") || has("alumin") || has("silver") || has("gold") || has("copper")) {
        metal = 1.f;
        rough = has("brushed") ? 0.35f : 0.12f;
        if (has("chrome") || has("mirror")) set(0.95f, 0.95f, 0.97f);
    }
    if (has("glass") || has("window") || has("windscreen") || has("windshield")) { set(0.12f, 0.14f, 0.16f); rough = 0.05f; dissolve = 0.35f; }
    if (has("light") || has("lamp") || has("emiss") || has("glow")) { m.emission[0] = c[0] > 0.5f ? 1.f : 0.6f; m.emission[1] = m.emission[0]; m.emission[2] = m.emission[0]; }
    for (int k = 0; k < 3; ++k) m.diffuse[k] = c[k];
    m.roughness = rough;
    m.metallic = metal;
    m.dissolve = dissolve;
    return m;
}

class MtlReader : public tinyobj::MaterialReader {
public:
    MtlReader(std::wstring dir, const std::wstring& file, std::vector<std::string> used) : dir_(std::move(dir)), file_(file), used_(std::move(used)) {}
    bool missing = false;
    std::vector<std::wstring> missingNames;
    bool operator()(const std::string& matId, std::vector<tinyobj::material_t>* materials,
                    std::map<std::string, int>* matMap, std::string* warn, std::string* err) override {
        std::wstring name = FromFileBytes(matId);
        while (!name.empty() && (name.back() == L' ' || name.back() == L'\r')) name.pop_back();
        std::wstring p = ResolveTexturePath(dir_, name);   // same lookup rules work for .mtl files
        if (p.empty()) {   // renamed together with the model, or the only one there is
            std::wstring own = file_.substr(0, file_.find_last_of(L'.')) + L".mtl";
            if (FileExists(own)) p = own;
            else {
                WIN32_FIND_DATAW fd;
                HANDLE h = FindFirstFileW((dir_ + L"\\*.mtl").c_str(), &fd);
                if (h != INVALID_HANDLE_VALUE) {
                    std::wstring one = dir_ + L"\\" + fd.cFileName;
                    if (!FindNextFileW(h, &fd)) p = one;
                    FindClose(h);
                }
            }
        }
        std::vector<uint8_t> data;
        if (p.empty() || !ReadWholeFile(p, data, size_t(64) << 20)) {
            if (warn) *warn += "material file not found\n";
            missing = true;
            missingNames.push_back(name);
            // Guess every material the OBJ uses from its name.
            for (auto& mn : used_) if (!mn.empty() && !matMap->count(mn)) { (*matMap)[mn] = int(materials->size()); materials->push_back(GuessMaterial(mn)); }
            return !materials->empty();
        }
        MemBuf mb(reinterpret_cast<const char*>(data.data()), data.size());
        std::istream is(&mb);
        tinyobj::LoadMtl(matMap, materials, &is, warn, err);
        return true;
    }
private:
    std::wstring dir_, file_;
    std::vector<std::string> used_;
};

float SrgbToLinear(float x) {
    x = std::clamp(x, 0.f, 1.f);
    return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
}

// Open-addressing map (v, vt, vn) -> welded vertex index.
struct TripleMap {
    struct Slot { int v, t, n; uint32_t out; };
    std::vector<Slot> slots;
    size_t mask = 0;
    explicit TripleMap(size_t expected) {
        size_t cap = 1024;
        while (cap < expected * 2) cap <<= 1;
        slots.assign(cap, Slot{-2, 0, 0, 0});
        mask = cap - 1;
    }
    // Returns a pointer to the slot; slot.v == -2 means newly inserted (caller fills out).
    Slot* Find(int v, int t, int n, bool& inserted) {
        uint64_t h = (uint64_t(uint32_t(v)) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(uint32_t(t)) * 0xC2B2AE3D27D4EB4Full) ^
                     (uint64_t(uint32_t(n)) * 0x165667B19E3779F9ull);
        size_t i = size_t(h ^ (h >> 29)) & mask;
        for (;;) {
            Slot& s = slots[i];
            if (s.v == -2) { s.v = v; s.t = t; s.n = n; inserted = true; return &s; }
            if (s.v == v && s.t == t && s.n == n) { inserted = false; return &s; }
            i = (i + 1) & mask;
        }
    }
};

// ---- the geometry of a piece of the file. Indices: > 0 absolute (from 1), 0 none, kRel + k: k from the piece's own start.
constexpr int kRel = -(1 << 30);
constexpr size_t kMaxObjStatement = 8u << 20;

struct ObjPiece {
    bool oversizedStatement = false;
    std::vector<float> v, c, vt, vn;        // c: colours, only when a vertex has them (then for all)
    std::vector<int> idx;                   // v, vt, vn per corner
    std::vector<uint32_t> start;            // first corner of every face
    struct Use { uint32_t face; std::string name; };
    std::vector<Use> use, object, group;    // usemtl, o and g: from which face on
    std::vector<std::string> libs;
    size_t objects = 0, groups = 0;
};

const char* ParseInt(const char* p, const char* e, int& v) {
    bool neg = p < e && *p == '-';
    if (neg || (p < e && *p == '+')) ++p;
    long long x = 0;
    while (p < e && unsigned(*p - '0') < 10) { if (x < 1000000000000ll) x = x * 10 + (*p - '0'); ++p; }
    if (x > (1 << 29)) x = 0;
    v = int(neg ? -x : x);
    return p;
}

void ParsePiece(const char* p, const char* end, ObjPiece& o, const LoadCtx& ctx) {
    size_t lines = 0;
    while (p < end) {
        const char* nl = static_cast<const char*>(memchr(p, '\n', std::min(size_t(end - p), kMaxObjStatement + 1)));
        if (!nl && size_t(end - p) > kMaxObjStatement) { o.oversizedStatement = true; return; }
        const char* e = nl ? nl : end;
        const char* next = nl ? nl + 1 : end;
        if ((++lines & 0x3FF) == 0 && ctx.Cancelled()) return;
        while (p < e && (*p == ' ' || *p == '\t')) ++p;
        while (e > p && (e[-1] == '\r' || e[-1] == ' ')) --e;
        if (e - p >= 2) {
            char a = p[0], b = p[1];
            auto word = [&](const char* w, size_t n) { return size_t(e - p) > n && memcmp(p, w, n) == 0 && (p[n] == ' ' || p[n] == '\t'); };
            auto rest = [&](size_t n) { const char* q = p + n; while (q < e && (*q == ' ' || *q == '\t')) ++q; return std::string(q, e); };
            if (a == 'v' && (b == ' ' || b == '\t')) {
                float f[7] = {0, 0, 0, 1, 1, 1, 1};
                const char* q = p + 1;
                int n = 0;
                for (; n < 7; ++n) {
                    while (q < e && (*q == ' ' || *q == '\t')) ++q;
                    if (q >= e) break;
                    q = ParseFloat(q, e, f[n]);
                }
                o.v.insert(o.v.end(), f, f + 3);
                if (n >= 6 || !o.c.empty()) {
                    if (o.c.empty()) o.c.assign(o.v.size() - 3, 1.f);
                    const float* k = n >= 7 ? f + 4 : f + 3;
                    static const float one[3] = {1, 1, 1};
                    if (n < 6) k = one;
                    o.c.insert(o.c.end(), k, k + 3);
                }
            } else if (a == 'v' && b == 't') {
                float f[2] = {0, 0};
                const char* q = p + 2;
                for (int n = 0; n < 2; ++n) { while (q < e && (*q == ' ' || *q == '\t')) ++q; if (q < e) q = ParseFloat(q, e, f[n]); }
                o.vt.insert(o.vt.end(), f, f + 2);
            } else if (a == 'v' && b == 'n') {
                float f[3] = {0, 0, 0};
                const char* q = p + 2;
                for (int n = 0; n < 3; ++n) { while (q < e && (*q == ' ' || *q == '\t')) ++q; if (q < e) q = ParseFloat(q, e, f[n]); }
                o.vn.insert(o.vn.end(), f, f + 3);
            } else if (a == 'f' && (b == ' ' || b == '\t')) {
                const char* q = p + 1;
                size_t at = o.idx.size();
                auto fix = [](int i, size_t have) { return i < 0 ? kRel + int(have) + i : i; };
                for (;;) {
                    while (q < e && (*q == ' ' || *q == '\t')) ++q;
                    if (q >= e || !(*q == '-' || unsigned(*q - '0') < 10)) break;
                    int i[3] = {0, 0, 0};
                    q = ParseInt(q, e, i[0]);
                    for (int k = 1; k < 3 && q < e && *q == '/'; ++k) { ++q; if (q < e && *q != '/') q = ParseInt(q, e, i[k]); }
                    o.idx.push_back(fix(i[0], o.v.size() / 3));
                    o.idx.push_back(fix(i[1], o.vt.size() / 2));
                    o.idx.push_back(fix(i[2], o.vn.size() / 3));
                    while (q < e && *q != ' ' && *q != '\t') ++q;
                }
                if (o.idx.size() - at >= 9) o.start.push_back(uint32_t(at / 3));
                else o.idx.resize(at);
            } else if (word("usemtl", 6)) o.use.push_back({uint32_t(o.start.size()), rest(6)});
            else if (word("mtllib", 6)) o.libs.push_back(rest(6));
            else if (a == 'o' && b == ' ') { ++o.objects; o.object.push_back({uint32_t(o.start.size()), rest(1)}); }
            else if (a == 'g' && b == ' ') { ++o.groups; o.group.push_back({uint32_t(o.start.size()), rest(1)}); }
        }
        p = next;
    }
}
} // namespace

bool LoadObj(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile file;
    if (!file.Open(path) || file.Size() < 8) { err = L"cannot read the file"; return false; }
    ctx.Progress(0.05f);
    // ---- parse in pieces that end at line ends
    const char* data = reinterpret_cast<const char*>(file.Data());
    const size_t size = file.Size();
    size_t threads = std::clamp<size_t>(std::thread::hardware_concurrency() * 3 / 4, 1, 12);
    size_t n = std::clamp<size_t>(size / (size_t(1) << 20), 1, threads * 4);
    std::vector<size_t> cut{0};
    for (size_t i = 1; i < n; ++i) {
        size_t at = std::max(cut.back(), size / n * i);
        if (ctx.Cancelled()) { err = L"cancelled"; return false; }
        const void* q = memchr(data + at, '\n', std::min(size - at, kMaxObjStatement + 1));
        at = q ? size_t(static_cast<const char*>(q) - data) + 1 : size;
        if (at > cut.back() && at < size) cut.push_back(at);
    }
    cut.push_back(size);
    std::vector<ObjPiece> pieces(cut.size() - 1);
    auto parallel = [&](size_t count, auto fn) {
        std::atomic<size_t> next{0};
        std::atomic<bool> bad{false};
        RunParallel(std::min(threads, count), [&](bool) {
            for (size_t i; (i = next++) < count && !ctx.Cancelled();) {
                try { fn(i); } catch (const std::bad_alloc&) { bad = true; }
            }
        });
        return !bad;
    };
    std::atomic<size_t> parsed{0};
    if (!parallel(pieces.size(), [&](size_t i) { ParsePiece(data + cut[i], data + cut[i + 1], pieces[i], ctx); ctx.Progress(0.05f + 0.5f * float(++parsed) / float(pieces.size())); })) { err = L"not enough memory"; return false; }
    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
    if (std::any_of(pieces.begin(), pieces.end(), [](const ObjPiece& part) { return part.oversizedStatement; })) {
        err = L"OBJ statement exceeds the 8 MiB preview limit"; return false;
    }
    // ---- one list of positions, texture coordinates and normals
    std::vector<size_t> vb(pieces.size() + 1, 0), tb(vb), nb(vb);
    bool anyC = false;
    for (size_t i = 0; i < pieces.size(); ++i) {
        vb[i + 1] = vb[i] + pieces[i].v.size() / 3;
        tb[i + 1] = tb[i] + pieces[i].vt.size() / 2;
        nb[i + 1] = nb[i] + pieces[i].vn.size() / 3;
        anyC |= !pieces[i].c.empty();
    }
    struct { std::vector<float> vertices, colors, texcoords, normals; } attrib;
    if (vb.back() * uint64_t(anyC ? 24 : 12) + tb.back() * 8 + nb.back() * 12 > kModelDecodedBytes) {
        err = L"OBJ attribute data exceed the preview budget"; return false;
    }
    attrib.vertices.resize(vb.back() * 3);
    attrib.texcoords.resize(tb.back() * 2);
    attrib.normals.resize(nb.back() * 3);
    if (anyC) attrib.colors.assign(vb.back() * 3, 1.f);
    std::vector<std::string> used, libs;
    size_t corners = 0, objects = 0, groups = 0;
    for (auto& q : pieces) {
        for (auto& u : q.use) if (std::find(used.begin(), used.end(), u.name) == used.end()) used.push_back(u.name);
        for (auto& l : q.libs) if (std::find(libs.begin(), libs.end(), l) == libs.end()) libs.push_back(l);
        corners += q.idx.size() / 3;
        objects += q.objects;
        groups += q.groups;
    }
    if (!corners) { err = L"OBJ without faces"; return false; }
    parallel(pieces.size(), [&](size_t i) {
        auto& q = pieces[i];
        if (!q.v.empty()) std::memcpy(&attrib.vertices[vb[i] * 3], q.v.data(), q.v.size() * 4);
        if (!q.vt.empty()) std::memcpy(&attrib.texcoords[tb[i] * 2], q.vt.data(), q.vt.size() * 4);
        if (!q.vn.empty()) std::memcpy(&attrib.normals[nb[i] * 3], q.vn.data(), q.vn.size() * 4);
        if (!q.c.empty()) std::memcpy(&attrib.colors[vb[i] * 3], q.c.data(), q.c.size() * 4);
        std::vector<float>().swap(q.v); std::vector<float>().swap(q.vt); std::vector<float>().swap(q.vn); std::vector<float>().swap(q.c);
    });
    for (float& f : attrib.vertices) if (!std::isfinite(f)) f = 0;
    // ---- the .mtl
    std::vector<tinyobj::material_t> mats;
    std::map<std::string, int> matMap;
    MtlReader mtl(s.dir, path, used);
    if (libs.empty() && !used.empty()) libs.push_back("");   // none named: the one called like the model
    std::string warn, terr;
    for (auto& l : libs) mtl(l, &mats, &matMap, &warn, &terr);
    ctx.Progress(0.6f);
    s.format = L"OBJ";
    s.sourceVerts = attrib.vertices.size() / 3;
    s.meshes = std::max<size_t>(1, objects ? objects : groups);
    s.missingFiles = mtl.missingNames;
    s.missingFiles.erase(std::remove(s.missingFiles.begin(), s.missingFiles.end(), std::wstring()), s.missingFiles.end());

    // ---- materials
    std::map<std::wstring, int> texOfPath;
    for (auto& m : mats) {
        Material mat;
        mat.name = FromFileBytes(m.name);
        for (int k = 0; k < 3; ++k) mat.base[k] = SrgbToLinear(m.diffuse[k]);
        mat.base[3] = std::clamp(float(m.dissolve), 0.f, 1.f);
        for (int k = 0; k < 3; ++k) mat.emissive[k] = SrgbToLinear(m.emission[k]);
        mat.metallic = std::clamp(float(m.metallic), 0.f, 1.f);
        mat.roughness = m.roughness > 0 ? std::clamp(float(m.roughness), 0.04f, 1.f)
                                        : std::clamp(std::sqrt(2.f / (std::max(float(m.shininess), 0.f) + 2.f)), 0.08f, 1.f);
        if (mat.base[3] < 0.99f) mat.alpha = AlphaMode::Blend;
        auto texFor = [&](const std::string& name, int maxSize) -> int {
            if (name.empty()) return -1;
            std::wstring ref = FromFileBytes(name), tp = ResolveTexturePath(s.dir, ref);
            std::wstring key = tp.empty() ? L"?" + ToLower(LinkName(ref)) : tp;   // a missing link keeps its slot
            auto it = texOfPath.find(key);
            if (it == texOfPath.end()) {
                Texture t;
                t.path = tp;
                t.ref = ref;
                t.maxSize = maxSize;
                s.textures.push_back(std::move(t));
                it = texOfPath.emplace(key, int(s.textures.size()) - 1).first;
            }
            Texture& t = s.textures[size_t(it->second)];
            t.maxSize = std::max(t.maxSize, maxSize);
            return it->second;
        };
        mat.map[kTexBase].tex = texFor(m.diffuse_texname, 2048);
        // Exporters write Kd 0.8 (or 0) alongside map_Kd; viewers show the texture as is.
        if (mat.tex() >= 0) mat.base[0] = mat.base[1] = mat.base[2] = 1.f;
        // PBR extension of MTL (map_Pr / map_Pm / norm) and the classic bump slot, which most exporters fill with a
        // tangent-space normal map ("map_Bump -bm 1 x_normal.png").
        mat.map[kTexNormal].tex = texFor(!m.normal_texname.empty() ? m.normal_texname : m.bump_texname, 2048);
        if (m.bump_texopt.bump_multiplier > 0 && m.bump_texopt.bump_multiplier != 1.f) mat.normalScale = m.bump_texopt.bump_multiplier;
        if ((mat.map[kTexRough].tex = texFor(m.roughness_texname, 1024)) >= 0) mat.roughness = 1.f;
        if ((mat.map[kTexMetal].tex = texFor(m.metallic_texname, 1024)) >= 0) mat.metallic = 1.f;
        // map_Ns / map_refl: what Blender writes its roughness and metal maps into. The names say what is inside.
        if (mat.map[kTexRough].tex < 0 && !m.specular_highlight_texname.empty()) {
            TexRole role = ParseTexName(FromFileBytes(m.specular_highlight_texname)).role;
            if (role == TexRole::Rough || role == TexRole::Gloss || role == TexRole::None) {
                mat.map[kTexRough].tex = texFor(m.specular_highlight_texname, 1024);
                mat.glossMap = role != TexRole::Rough;
                mat.roughness = 1.f;
            }
        }
        if (mat.map[kTexMetal].tex < 0 && !m.reflection_texname.empty() && ParseTexName(FromFileBytes(m.reflection_texname)).role == TexRole::Metal) {
            mat.map[kTexMetal].tex = texFor(m.reflection_texname, 1024);
            mat.metallic = 1.f;
        }
        if ((mat.map[kTexEmissive].tex = texFor(m.emissive_texname, 1024)) >= 0 &&
            mat.emissive[0] + mat.emissive[1] + mat.emissive[2] <= 0)
            mat.emissive[0] = mat.emissive[1] = mat.emissive[2] = 1.f;
        // map_d that is the diffuse map itself: alpha cut-outs (foliage, decals).
        if (!m.alpha_texname.empty() && mat.tex() >= 0) {
            int ai = texFor(m.alpha_texname, 2048);
            if (ai >= 0 && ai != mat.tex() && !s.textures[size_t(ai)].path.empty()) s.textures[size_t(mat.tex())].alphaPath = s.textures[size_t(ai)].path;
            if (ai >= 0) mat.alpha = AlphaMode::Mask;
            if (mat.alpha == AlphaMode::Mask) mat.cutoff = 0.5f;
        }
        // -s / -o of the colour map (tiling, offset), for all maps of the material.
        {
            const auto& o = m.diffuse_texopt;
            float su = o.scale[0], sv = o.scale[1];
            if (su > 0 && sv > 0 && (su != 1 || sv != 1 || o.origin_offset[0] != 0 || o.origin_offset[1] != 0)) {
                float xf[6] = {su, 0, o.origin_offset[0], 0, sv, 1 - sv - o.origin_offset[1]};
                for (auto& r : mat.map) std::memcpy(r.xf, xf, sizeof xf);
            }
        }
        s.materials.push_back(mat);
    }

    bool hasN = !attrib.normals.empty(), hasT = !attrib.texcoords.empty();
    bool hasC = attrib.colors.size() == attrib.vertices.size() && !attrib.colors.empty();
    if (hasC) {
        bool anyNonWhite = false;
        for (float c : attrib.colors) if (c < 0.999f) { anyNonWhite = true; break; }
        hasC = anyNonWhite;
    }
    // ---- vertices and triangles, piece by piece on all cores
    struct Out { std::vector<float> pos, uv; std::vector<int16_t> nrm; std::vector<uint32_t> col; std::vector<int> posOf; std::map<std::pair<int, int>, std::vector<uint32_t>> byMat; };   // material, part
    std::vector<Out> outs(pieces.size());
    // The objects it is made of: "o" lines, or "g" where there are none. More than a few thousand are no use to anybody.
    std::map<std::string, int> partMap;
    for (auto& q : pieces) {
        if (!objects) q.object.swap(q.group);
        std::vector<ObjPiece::Use>().swap(q.group);
        for (auto& u : q.object) if (partMap.size() <= 4096) partMap.emplace(u.name, 0);
    }
    if (partMap.size() < 2 || partMap.size() > 4096) { partMap.clear(); for (auto& q : pieces) q.object.clear(); }
    std::vector<int> firstPart(pieces.size(), -1);
    {
        int cur = -1;
        for (size_t i = 0; i < pieces.size(); ++i) {
            firstPart[i] = cur;
            for (auto& u : pieces[i].object) { int& id = partMap[u.name]; if (!id) id = s.AddPart(FromFileBytes(u.name)) + 1; cur = id - 1; }
        }
        if (!s.parts.empty()) for (int& p : firstPart) if (p < 0) { const int none = s.AddPart(L""); for (int& q : firstPart) if (q < 0) q = none; break; }
    }
    std::vector<int> firstMat(pieces.size(), -1);   // the material a piece starts with
    {
        int cur = -1;
        for (size_t i = 0; i < pieces.size(); ++i) {
            firstMat[i] = cur;
            if (!pieces[i].use.empty()) { auto it = matMap.find(pieces[i].use.back().name); cur = it == matMap.end() ? -1 : it->second; }
        }
    }
    std::atomic<size_t> built{0};
    bool mem = parallel(pieces.size(), [&](size_t pi) {
        ObjPiece& q = pieces[pi];
        Out& o = outs[pi];
        TripleMap map(q.idx.size() / 3 / 2 + 16);
        auto res = [](int i, size_t base, size_t total) {   // 0-based, -1 = none
            long long k = i > 0 ? i - 1 : i == 0 ? -1 : (long long)(i) - kRel + (long long)(base);
            return k >= 0 && size_t(k) < total ? int(k) : -1;
        };
        const size_t nv = attrib.vertices.size() / 3, nt = attrib.texcoords.size() / 2, nn = attrib.normals.size() / 3;
        std::vector<uint32_t> ring;
        std::vector<int> cv, tmp;
        std::vector<Tri3> tris;
        size_t useAt = 0, partAt = 0;
        int mat = firstMat[pi], part = firstPart[pi];
        std::vector<uint32_t>* dst = nullptr;
        size_t filled = 0;
        for (size_t f = 0; f < q.start.size(); ++f) {
            if (!(f & 1023) && ctx.Cancelled()) return;
            while (useAt < q.use.size() && q.use[useAt].face <= f) {
                auto it = matMap.find(q.use[useAt].name);
                mat = it == matMap.end() ? -1 : it->second;
                dst = nullptr;
                ++useAt;
            }
            while (partAt < q.object.size() && q.object[partAt].face <= f) { part = partMap.at(q.object[partAt++].name) - 1; dst = nullptr; }
            if (!dst) dst = &o.byMat[{mat, part}];
            size_t a = q.start[f], e = f + 1 < q.start.size() ? q.start[f + 1] : q.idx.size() / 3;
            ring.clear();
            cv.clear();
            for (size_t k = a; k < e; ++k) {
                int v = res(q.idx[k * 3], vb[pi], nv);
                if (v < 0) continue;
                int t = res(q.idx[k * 3 + 1], tb[pi], nt), m = res(q.idx[k * 3 + 2], nb[pi], nn);
                if (map.slots.size() < (filled + 1) * 2) {   // too small after all: twice the size
                    TripleMap big(map.slots.size());
                    for (auto& sl : map.slots) if (sl.v != -2) { bool ins; *big.Find(sl.v, sl.t, sl.n, ins) = sl; }
                    map = std::move(big);
                }
                bool ins = false;
                auto* slot = map.Find(v, t, m, ins);
                if (ins) {
                    ++filled;
                    slot->out = uint32_t(o.pos.size() / 3);
                    const float* p = &attrib.vertices[size_t(v) * 3];
                    o.pos.insert(o.pos.end(), p, p + 3);
                    o.posOf.push_back(v);
                    if (hasN) {
                        float x = 0, y = 0, z = 0;
                        if (m >= 0) { x = attrib.normals[size_t(m) * 3]; y = attrib.normals[size_t(m) * 3 + 1]; z = attrib.normals[size_t(m) * 3 + 2]; }
                        float l = std::sqrt(x * x + y * y + z * z);
                        l = l > 1e-20f ? 1 / l : 0;
                        o.nrm.insert(o.nrm.end(), {PackSnorm(x * l), PackSnorm(y * l), PackSnorm(z * l), int16_t(0)});
                    }
                    if (hasT) { o.uv.push_back(t >= 0 ? attrib.texcoords[size_t(t) * 2] : 0.f); o.uv.push_back(t >= 0 ? 1.f - attrib.texcoords[size_t(t) * 2 + 1] : 0.f); }
                    if (hasC) { const float* k3 = &attrib.colors[size_t(v) * 3]; o.col.push_back(PackColor(k3[0], k3[1], k3[2], 1.f)); }
                }
                ring.push_back(slot->out);
                cv.push_back(v);
            }
            size_t n3 = ring.size();
            if (n3 < 3) continue;
            if (n3 == 3) { dst->insert(dst->end(), ring.begin(), ring.end()); continue; }
            float N[3] = {0, 0, 0};
            for (size_t k = 0; k < n3; ++k) {
                const float* p = &attrib.vertices[size_t(cv[k]) * 3];
                const float* r = &attrib.vertices[size_t(cv[(k + 1) % n3]) * 3];
                N[0] += (p[1] - r[1]) * (p[2] + r[2]);
                N[1] += (p[2] - r[2]) * (p[0] + r[0]);
                N[2] += (p[0] - r[0]) * (p[1] + r[1]);
            }
            TriangulatePolygon(attrib.vertices.data(), cv.data(), int(n3), N, tris, tmp);
            for (auto& t : tris) { dst->push_back(ring[size_t(t.a)]); dst->push_back(ring[size_t(t.b)]); dst->push_back(ring[size_t(t.c)]); }
        }
        std::vector<int>().swap(q.idx);
        std::vector<uint32_t>().swap(q.start);
        ctx.Progress(0.6f + 0.3f * float(++built) / float(pieces.size()));
    });
    if (!mem) { err = L"not enough memory"; return false; }
    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
    // ---- together
    std::vector<size_t> base(outs.size() + 1, 0);
    for (size_t i = 0; i < outs.size(); ++i) base[i + 1] = base[i] + outs[i].pos.size() / 3;
    if (base.back() > kModelDecodedBytes / 64) { err = L"model too large"; return false; }
    s.pos.resize(base.back() * 3);
    if (hasN) s.nrm.resize(base.back() * 4);
    if (hasT) s.uv.resize(base.back() * 2);
    if (hasC) s.col.resize(base.back());
    std::vector<int> posOf(base.back());
    std::map<std::pair<int, int>, size_t> total;
    for (auto& o : outs) for (auto& [m, v] : o.byMat) total[m] += v.size();
    std::map<std::pair<int, int>, size_t> start;
    size_t sum = 0;
    for (auto& [m, k] : total) {
        if (!k) continue;
        Draw d;
        d.first = uint32_t(sum);
        d.count = uint32_t(k);
        d.material = m.first;
        d.part = m.second;
        s.draws.push_back(d);
        start[m] = sum;
        sum += k;
    }
    if (sum > (kModelDecodedBytes - base.back() * 64) / 8) { err = L"model too large"; return false; }
    s.idx.resize(sum);
    std::vector<std::map<std::pair<int, int>, size_t>> at(outs.size());
    for (size_t i = 0; i < outs.size(); ++i) for (auto& [m, v] : outs[i].byMat) { at[i][m] = start[m]; start[m] += v.size(); }
    parallel(outs.size(), [&](size_t i) {
        Out& o = outs[i];
        if (!o.pos.empty()) {
            std::memcpy(&s.pos[base[i] * 3], o.pos.data(), o.pos.size() * 4);
            std::memcpy(&posOf[base[i]], o.posOf.data(), o.posOf.size() * 4);
            if (hasN) std::memcpy(&s.nrm[base[i] * 4], o.nrm.data(), o.nrm.size() * 2);
            if (hasT) std::memcpy(&s.uv[base[i] * 2], o.uv.data(), o.uv.size() * 4);
            if (hasC) std::memcpy(&s.col[base[i]], o.col.data(), o.col.size() * 4);
        }
        for (auto& [m, v] : o.byMat) { size_t k = at[i][m]; for (uint32_t x : v) s.idx[k++] = x + uint32_t(base[i]); }
        o = Out{};
    });
    if (s.idx.empty()) { err = L"OBJ without faces"; return false; }

    // ---- smooth normals per position where the file has none
    bool needGen = !hasN;
    if (!needGen) {
        for (size_t v = 0; v < posOf.size(); ++v) if (s.nrm[v * 4] == 0 && s.nrm[v * 4 + 1] == 0 && s.nrm[v * 4 + 2] == 0) { needGen = true; break; }
    }
    if (needGen) {
        size_t np = attrib.vertices.size() / 3;
        std::vector<float> acc(np * 3, 0.f);
        const float* P = s.pos.data();
        for (size_t i = 0; i + 2 < s.idx.size(); i += 3) {
            uint32_t a = s.idx[i], b = s.idx[i + 1], c = s.idx[i + 2];
            const float* pa = P + size_t(a) * 3; const float* pb = P + size_t(b) * 3; const float* pc = P + size_t(c) * 3;
            float e1[3] = {pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2]};
            float e2[3] = {pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2]};
            float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
            for (uint32_t v : {a, b, c}) {
                float* d = &acc[size_t(posOf[v]) * 3];
                d[0] += n[0]; d[1] += n[1]; d[2] += n[2];
            }
        }
        size_t nv = s.pos.size() / 3;
        if (s.nrm.size() < nv * 4) s.nrm.resize(nv * 4, 0);
        for (size_t v = 0; v < nv; ++v) {
            int16_t* o = &s.nrm[v * 4];
            if (hasN && (o[0] || o[1] || o[2])) continue;
            const float* d = &acc[size_t(posOf[v]) * 3];
            float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (l > 1e-30f) { o[0] = PackSnorm(d[0] / l); o[1] = PackSnorm(d[1] / l); o[2] = PackSnorm(d[2] / l); }
        }
    }
    return true;
}

} // namespace glimpse::model
