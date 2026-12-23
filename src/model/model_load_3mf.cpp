// Pluto "model" module - 3MF loader: a minimal ZIP reader (stored / deflate) + a streaming scan of
// the model XML. Supports objects with meshes, components (also from other model parts via the
// production extension's p:path, as Bambu / Prusa slicers write them), build items with transforms,
// base materials (with metallic display properties), colour groups (per corner), textures (m:texture2dgroup) and
// multi-properties (layers mixed in order). 3MF is Z-up (millimetres by default); converted to Y-up.
#include "model/model_common.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <cstring>
#include <map>
#include <memory>
#include <string_view>
#include <tuple>
#include <unordered_map>

namespace glimpse::model {

namespace {
uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
uint64_t U64(const uint8_t* p) { return uint64_t(U32(p)) | (uint64_t(U32(p + 4)) << 32); }

struct ZipEntry {
    std::string name;   // lower-case, '/' separated, no leading '/'
    uint64_t csize = 0, usize = 0, offset = 0;
    uint16_t method = 0, flags = 0;
};

struct Zip {
    const uint8_t* d = nullptr;
    size_t n = 0;
    std::vector<ZipEntry> entries;

    bool Open(const uint8_t* data, size_t size) {
        d = data; n = size;
        if (n < 22) return false;
        size_t tail = std::min<size_t>(n, 65557);
        ptrdiff_t eocd = -1;
        for (ptrdiff_t i = ptrdiff_t(n) - 22; i >= ptrdiff_t(n - tail); --i)
            if (U32(d + i) == 0x06054b50) { eocd = i; break; }
        if (eocd < 0) return false;
        const uint8_t* e = d + eocd;
        uint64_t count = U16(e + 10), cdSize = U32(e + 12), cdOff = U32(e + 16);
        if ((count == 0xFFFF || cdSize == 0xFFFFFFFF || cdOff == 0xFFFFFFFF) && eocd >= 20 && U32(d + eocd - 20) == 0x07064b50) {
            uint64_t z64 = U64(d + eocd - 20 + 8);
            if (z64 + 56 <= n && U32(d + z64) == 0x06064b50) {
                count = U64(d + z64 + 32);
                cdSize = U64(d + z64 + 40);
                cdOff = U64(d + z64 + 48);
            }
        }
        if (cdOff + cdSize > n) return false;
        size_t p = size_t(cdOff), endCd = size_t(cdOff + cdSize);
        while (p + 46 <= endCd) {
            const uint8_t* c = d + p;
            if (U32(c) != 0x02014b50) break;
            ZipEntry en;
            en.flags = U16(c + 8);
            en.method = U16(c + 10);
            en.csize = U32(c + 20);
            en.usize = U32(c + 24);
            size_t nameLen = U16(c + 28), extraLen = U16(c + 30), commentLen = U16(c + 32);
            en.offset = U32(c + 42);
            if (p + 46 + nameLen + extraLen + commentLen > endCd) break;
            en.name.assign(reinterpret_cast<const char*>(c + 46), nameLen);
            const uint8_t* extra = c + 46 + nameLen;
            for (size_t x = 0; x + 4 <= extraLen;) {
                uint16_t id = U16(extra + x), sz = U16(extra + x + 2);
                const uint8_t* xd = extra + x + 4;
                if (x + 4 + sz > extraLen) break;
                if (id == 0x0001) {
                    size_t q = 0;
                    if (en.usize == 0xFFFFFFFF && q + 8 <= sz) { en.usize = U64(xd + q); q += 8; }
                    if (en.csize == 0xFFFFFFFF && q + 8 <= sz) { en.csize = U64(xd + q); q += 8; }
                    if (en.offset == 0xFFFFFFFF && q + 8 <= sz) { en.offset = U64(xd + q); q += 8; }
                }
                x += 4 + size_t(sz);
            }
            for (auto& ch : en.name) { if (ch == '\\') ch = '/'; ch = char(tolower((unsigned char)ch)); }
            while (!en.name.empty() && en.name[0] == '/') en.name.erase(0, 1);
            entries.push_back(std::move(en));
            p += 46 + nameLen + extraLen + commentLen;
        }
        return !entries.empty();
    }

    const ZipEntry* Find(std::string name) const {
        for (auto& ch : name) { if (ch == '\\') ch = '/'; ch = char(tolower((unsigned char)ch)); }
        while (!name.empty() && name[0] == '/') name.erase(0, 1);
        for (auto& e : entries) if (e.name == name) return &e;
        return nullptr;
    }

    bool Extract(const ZipEntry& e, std::vector<uint8_t>& out) const {
        out.clear();
        if (e.usize > kModelDecodedBytes || e.csize > kModelInputBytes) return false;
        if (e.flags & 1) return false;
        if (e.method != 0 && e.method != 8) return false;
        if (e.offset + 30 > n || U32(d + e.offset) != 0x04034b50) return false;
        uint64_t data = e.offset + 30 + U16(d + e.offset + 26) + U16(d + e.offset + 28);
        if (data > n || e.csize > n - data) return false;
        if (e.method == 0) { if (e.usize != e.csize) return false; out.assign(d + data, d + data + e.csize); return true; }
        // Unlike a capped reader we let the output grow to wherever the stream ends, so an entry
        // whose size matches the header exactly is not mistaken for a truncated one.
        return Inflate(d + data, size_t(e.csize), out, size_t(e.usize)) && out.size() == e.usize;
    }
};

// ---------------------------------------------------------------- XML scanning
inline bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// Calls fn(name, value) for each attribute in [p, end) (the inside of a start tag after its name).
template <class F> void ForEachAttr(const char* p, const char* end, F&& fn) {
    while (p < end) {
        while (p < end && (IsSpace(*p) || *p == '/')) ++p;
        const char* n0 = p;
        while (p < end && *p != '=' && !IsSpace(*p)) ++p;
        std::string_view name(n0, size_t(p - n0));
        while (p < end && *p != '"' && *p != '\'') ++p;
        if (p >= end) break;
        char q = *p++;
        const char* v0 = p;
        while (p < end && *p != q) ++p;
        std::string_view val(v0, size_t(p - v0));
        if (p < end) ++p;
        size_t colon = name.find(':');
        if (colon != std::string_view::npos && name.substr(0, colon) != "xmlns") name = name.substr(colon + 1);
        fn(name, val);
    }
}

int ToInt(std::string_view v) {
    int r = 0;
    bool neg = false;
    size_t i = 0;
    if (i < v.size() && v[i] == '-') { neg = true; ++i; }
    for (; i < v.size() && unsigned(v[i] - '0') < 10; ++i) r = r * 10 + (v[i] - '0');
    return neg ? -r : r;
}
float ToFloat(std::string_view v) {
    float f = 0;
    ParseFloat(v.data(), v.data() + v.size(), f);
    return f;
}

struct Xform {
    float m[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};   // row-vector 4x3: rows are m0x, m1x, m2x, m3x
    void Apply(const float* p, float* o) const {
        o[0] = p[0] * m[0] + p[1] * m[3] + p[2] * m[6] + m[9];
        o[1] = p[0] * m[1] + p[1] * m[4] + p[2] * m[7] + m[10];
        o[2] = p[0] * m[2] + p[1] * m[5] + p[2] * m[8] + m[11];
    }
    // this, then b
    Xform Then(const Xform& b) const {
        Xform r;
        for (int row = 0; row < 4; ++row)
            for (int c = 0; c < 3; ++c) {
                float v = (row == 3 ? b.m[9 + c] : 0.f);
                for (int k = 0; k < 3; ++k) v += m[row * 3 + k] * b.m[k * 3 + c];
                r.m[row * 3 + c] = v;
            }
        return r;
    }
};
Xform ParseXform(std::string_view v) {
    Xform x;
    const char* p = v.data();
    const char* e = p + v.size();
    for (int i = 0; i < 12; ++i) p = ParseFloat(p, e, x.m[i]);
    return x;
}

uint32_t ParseColor(std::string_view v) {
    // #RRGGBB or #RRGGBBAA
    auto hx = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : 0; };
    if (v.empty() || v[0] != '#') return 0xFFCCCCCCu;
    uint32_t r = 0, g = 0, b = 0, a = 255;
    if (v.size() >= 7) {
        r = uint32_t(hx(v[1]) * 16 + hx(v[2]));
        g = uint32_t(hx(v[3]) * 16 + hx(v[4]));
        b = uint32_t(hx(v[5]) * 16 + hx(v[6]));
    }
    if (v.size() >= 9) a = uint32_t(hx(v[7]) * 16 + hx(v[8]));
    return r | (g << 8) | (b << 16) | (a << 24);
}

struct Component {
    std::string path;   // "" = same part
    int objectId = 0;
    Xform xf;
};
struct TriProp { int pid = -1, p[3] = {0, 0, 0}; };   // property group + index per corner (pid -1 = object default)
// The five named entities; anything else stays as it is.
std::string Unescape(std::string_view v) {
    static const struct { std::string_view from; char to; } k[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
    std::string o;
    for (size_t i = 0; i < v.size();) {
        bool hit = false;
        if (v[i] == '&') for (auto& e : k) if (v.substr(i, e.from.size()) == e.from) { o += e.to; i += e.from.size(); hit = true; break; }
        if (!hit) o += v[i++];
    }
    return o;
}
struct Object {
    std::vector<float> v;
    std::vector<uint32_t> t;
    std::vector<TriProp> prop;     // per triangle, may be shorter than t / 3 (missing = default)
    int pid = -1, pindex = 0;      // object default property
    std::vector<Component> comps;
    std::string name;
};
// A property resource of the materials extension (or core base materials).
struct Group {
    enum Kind { Base, Colors, Tex, Multi } kind = Base;
    std::vector<uint32_t> colors;              // Base / Colors: RGBA8 sRGB
    std::vector<int> display;                  // Base: displaypropertiesid per entry (-1 = none)
    std::vector<float> uv;                     // Tex: u, v per entry (v up)
    int texId = -1;                            // Tex: texture2d id
    std::vector<int> pids;                     // Multi: layered groups, bottom first
    std::vector<std::vector<int>> indices;     // Multi: one index per layer
};
struct Part {
    std::unordered_map<int, Object> objects;
    std::unordered_map<int, Group> groups;
    std::unordered_map<int, std::string> textures;                          // texture2d id -> package path
    std::unordered_map<int, std::vector<std::pair<float, float>>> metallic;  // pbmetallicdisplayproperties
    std::vector<std::pair<int, Xform>> build;
    std::string unit;
};

std::vector<int> ToInts(std::string_view v) {
    std::vector<int> r;
    size_t i = 0;
    while (i < v.size()) {
        while (i < v.size() && IsSpace(v[i])) ++i;
        size_t j = i;
        while (j < v.size() && !IsSpace(v[j])) ++j;
        if (j > i) r.push_back(ToInt(v.substr(i, j - i)));
        i = j;
    }
    return r;
}

bool ParsePart(const std::vector<uint8_t>& xml, Part& part, const LoadCtx& ctx, bool reportProgress) {
    const char* p = reinterpret_cast<const char*>(xml.data());
    const char* end = p + xml.size();
    const char* begin = p;
    Object* cur = nullptr;
    Group* group = nullptr;
    std::vector<std::pair<float, float>>* pbm = nullptr;
    size_t tick = 0;
    while (p < end) {
        const char* lt = static_cast<const char*>(std::memchr(p, '<', size_t(end - p)));
        if (!lt) break;
        const char* gt = static_cast<const char*>(std::memchr(lt, '>', size_t(end - lt)));
        if (!gt) break;
        p = gt + 1;
        const char* t = lt + 1;
        if (t < gt && (*t == '?' || *t == '!')) continue;
        bool closing = *t == '/';
        if (closing) ++t;
        const char* n0 = t;
        while (t < gt && !IsSpace(*t) && *t != '/' && *t != '>') ++t;
        std::string_view name(n0, size_t(t - n0));
        size_t colon = name.find(':');
        if (colon != std::string_view::npos) name = name.substr(colon + 1);
        if (closing) {
            if (name == "object") cur = nullptr;
            else if (name == "basematerials" || name == "colorgroup" || name == "texture2dgroup" || name == "multiproperties") group = nullptr;
            else if (name == "pbmetallicdisplayproperties") pbm = nullptr;
            continue;
        }
        if ((++tick & 0x3FFFF) == 0) {
            if (ctx.Cancelled()) return false;
            if (reportProgress) ctx.Progress(0.2f + 0.7f * float(p - begin) / float(end - begin));
        }
        if (name == "vertex") {
            if (!cur) continue;
            float xyz[3] = {0, 0, 0};
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an.size() == 1) {
                    if (an[0] == 'x') xyz[0] = ToFloat(av);
                    else if (an[0] == 'y') xyz[1] = ToFloat(av);
                    else if (an[0] == 'z') xyz[2] = ToFloat(av);
                }
            });
            cur->v.insert(cur->v.end(), xyz, xyz + 3);
        } else if (name == "triangle") {
            if (!cur) continue;
            uint32_t v[3] = {0, 0, 0};
            int pid = -1, pi[3] = {-1, -1, -1};
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "v1") v[0] = uint32_t(ToInt(av));
                else if (an == "v2") v[1] = uint32_t(ToInt(av));
                else if (an == "v3") v[2] = uint32_t(ToInt(av));
                else if (an == "pid") pid = ToInt(av);
                else if (an == "p1") pi[0] = ToInt(av);
                else if (an == "p2") pi[1] = ToInt(av);
                else if (an == "p3") pi[2] = ToInt(av);
            });
            cur->t.insert(cur->t.end(), v, v + 3);
            if (pid < 0 && pi[0] >= 0) pid = cur->pid;   // p1 without pid: the object's group
            if (pid >= 0) {
                cur->prop.resize(cur->t.size() / 3);
                TriProp& tp = cur->prop.back();
                tp.pid = pid;
                for (int k = 0; k < 3; ++k) tp.p[k] = std::max(pi[k] >= 0 ? pi[k] : pi[0], 0);
            }
        } else if (name == "object") {
            int id = 0, pid = -1, pindex = 0;
            std::string called;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "id") id = ToInt(av);
                else if (an == "name") called = Unescape(av);
                else if (an == "pid") pid = ToInt(av);
                else if (an == "pindex") pindex = ToInt(av);
            });
            cur = &part.objects[id];
            cur->pid = pid;
            cur->name = std::move(called);
            cur->pindex = std::max(pindex, 0);
        } else if (name == "component") {
            if (!cur) continue;
            Component c;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "objectid") c.objectId = ToInt(av);
                else if (an == "transform") c.xf = ParseXform(av);
                else if (an == "path") c.path.assign(av);
            });
            cur->comps.push_back(std::move(c));
        } else if (name == "item") {
            int id = 0;
            Xform xf;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "objectid") id = ToInt(av);
                else if (an == "transform") xf = ParseXform(av);
            });
            part.build.push_back({id, xf});
        } else if (name == "model") {
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) { if (an == "unit") part.unit.assign(av); });
        } else if (name == "texture2d") {
            int id = -1;
            std::string path;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "id") id = ToInt(av);
                else if (an == "path") path.assign(av);
            });
            if (id >= 0) part.textures[id] = path;
        } else if (name == "basematerials" || name == "colorgroup" || name == "texture2dgroup" || name == "multiproperties") {
            int id = -1;
            Group g;
            g.kind = name == "basematerials" ? Group::Base : name == "colorgroup" ? Group::Colors
                   : name == "texture2dgroup" ? Group::Tex : Group::Multi;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "id") id = ToInt(av);
                else if (an == "texid") g.texId = ToInt(av);
                else if (an == "pids") g.pids = ToInts(av);
            });
            group = id >= 0 ? &(part.groups[id] = std::move(g)) : nullptr;   // node-based map: the pointer stays valid
        } else if ((name == "base" || name == "color") && group) {
            uint32_t c = 0xFFCCCCCCu;
            int disp = -1;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "displaycolor" || an == "color") c = ParseColor(av);
                else if (an == "displaypropertiesid") disp = ToInt(av);
            });
            group->colors.push_back(c);
            group->display.push_back(disp);
        } else if (name == "tex2coord" && group) {
            float u = 0, v = 0;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "u") u = ToFloat(av);
                else if (an == "v") v = ToFloat(av);
            });
            group->uv.push_back(u);
            group->uv.push_back(v);
        } else if (name == "multi" && group) {
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) { if (an == "pindices") group->indices.push_back(ToInts(av)); });
        } else if (name == "pbmetallicdisplayproperties") {
            int id = -1;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) { if (an == "id") id = ToInt(av); });
            pbm = id >= 0 ? &part.metallic[id] : nullptr;
        } else if (name == "pbmetallic" && pbm) {
            float m = 0, r = 1;
            ForEachAttr(t, gt, [&](std::string_view an, std::string_view av) {
                if (an == "metallicness") m = ToFloat(av);
                else if (an == "roughness") r = ToFloat(av);
            });
            pbm->push_back({m, r});
        }
    }
    return true;
}
} // namespace

bool Load3mf(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile f;
    if (!f.Open(path)) { err = L"cannot read the file"; return false; }
    Zip zip;
    if (!zip.Open(f.Data(), f.Size())) { err = L"not a ZIP / 3MF package"; return false; }
    s.format = L"3MF";

    // Root model part from the package relationships (default /3D/3dmodel.model).
    std::string rootName = "3d/3dmodel.model";
    if (const ZipEntry* rels = zip.Find("_rels/.rels")) {
        std::vector<uint8_t> x;
        if (zip.Extract(*rels, x)) {
            std::string_view sv(reinterpret_cast<const char*>(x.data()), x.size());
            size_t at = 0;
            while ((at = sv.find("<Relationship", at)) != std::string_view::npos) {
                size_t e = sv.find('>', at);
                if (e == std::string_view::npos) break;
                std::string_view tag = sv.substr(at, e - at);
                at = e;
                if (tag.find("3dmodel") == std::string_view::npos) continue;
                size_t tp = tag.find("Target=\"");
                if (tp == std::string_view::npos) continue;
                tp += 8;
                size_t te = tag.find('"', tp);
                if (te != std::string_view::npos) { rootName.assign(tag.substr(tp, te - tp)); break; }
            }
        }
    }
    std::map<std::string, std::unique_ptr<Part>> parts;
    auto norm = [](std::string n) {
        for (auto& ch : n) { if (ch == '\\') ch = '/'; ch = char(tolower((unsigned char)ch)); }
        while (!n.empty() && n[0] == '/') n.erase(0, 1);
        return n;
    };
    auto getPart = [&](const std::string& nameIn, bool root) -> Part* {
        std::string name = norm(nameIn);
        auto it = parts.find(name);
        if (it != parts.end()) return it->second.get();
        auto part = std::make_unique<Part>();
        const ZipEntry* e = zip.Find(name);
        std::vector<uint8_t> xml;
        if (!e || !zip.Extract(*e, xml)) { parts[name] = nullptr; return nullptr; }
        if (root) ctx.Progress(0.2f);
        if (!ParsePart(xml, *part, ctx, root)) return nullptr;
        Part* raw = part.get();
        parts[name] = std::move(part);
        return raw;
    };
    Part* root = getPart(rootName, true);
    if (!root) { err = ctx.Cancelled() ? L"cancelled" : L"no 3D model part in the package"; return false; }

    // ---- appearance: a triangle resolves to layers (solid colour / per-corner colours / texture), bottom first. One draw
    // per distinct layer; layers above the first (multi-properties) are blended over the same triangles.
    struct Look {
        int level = 0, tex = -1;       // tex >= 0: texture; otherwise a solid colour or per-corner colours
        bool corner = false;
        uint32_t rgba = 0xFFFFFFFFu;
        float metal = 0, rough = 0.55f;
        bool operator<(const Look& o) const {
            return std::tie(level, tex, corner, rgba, metal, rough) < std::tie(o.level, o.tex, o.corner, o.rgba, o.metal, o.rough);
        }
    };
    struct Layer { Look look; float uv[6] = {0, 0, 0, 0, 0, 0}; uint32_t col[3] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}; };
    std::map<std::string, int> texOfPath;
    auto textureIndex = [&](Part* part, int id) -> int {
        auto t = part->textures.find(id);
        if (t == part->textures.end()) return -1;
        std::string name = norm(t->second);
        auto it = texOfPath.find(name);
        if (it != texOfPath.end()) return it->second;
        int idx = -1;
        Texture tex;
        tex.maxSize = 2048;
        const ZipEntry* e = zip.Find(name);
        if (e && zip.Extract(*e, tex.encoded) && !tex.encoded.empty()) {
            s.textures.push_back(std::move(tex));
            idx = int(s.textures.size()) - 1;
        }
        texOfPath[name] = idx;
        return idx;
    };
    std::function<void(Part*, int, const int*, std::vector<Layer>&, int)> resolve =
        [&](Part* part, int pid, const int* p, std::vector<Layer>& out, int depth) {
            auto gi = part->groups.find(pid);
            if (gi == part->groups.end() || depth > 1 || out.size() >= 8) return;
            const Group& g = gi->second;
            Layer l;
            l.look.level = int(out.size());
            if (g.kind == Group::Base) {
                size_t i = size_t(p[0]);
                if (i >= g.colors.size()) return;
                l.look.rgba = g.colors[i];
                auto m = part->metallic.find(g.display[i]);
                if (m != part->metallic.end() && !m->second.empty()) {
                    auto& mr = m->second[std::min(i, m->second.size() - 1)];
                    l.look.metal = mr.first;
                    l.look.rough = mr.second;
                }
                out.push_back(l);
            } else if (g.kind == Group::Colors) {
                for (int k = 0; k < 3; ++k) l.col[k] = size_t(p[k]) < g.colors.size() ? g.colors[size_t(p[k])] : 0xFFCCCCCCu;
                if (l.col[0] == l.col[1] && l.col[1] == l.col[2]) l.look.rgba = l.col[0];
                else {
                    l.look.corner = true;
                    if (((l.col[0] & l.col[1] & l.col[2]) >> 24) != 255) l.look.rgba = 0x00FFFFFFu;   // marks translucent corners
                }
                out.push_back(l);
            } else if (g.kind == Group::Tex) {
                l.look.tex = textureIndex(part, g.texId);
                if (l.look.tex < 0) return;
                for (int k = 0; k < 3; ++k)
                    if (size_t(p[k]) * 2 + 1 < g.uv.size()) {
                        l.uv[k * 2] = g.uv[size_t(p[k]) * 2];
                        l.uv[k * 2 + 1] = 1.f - g.uv[size_t(p[k]) * 2 + 1];   // 3MF v points up
                    }
                out.push_back(l);
            } else {
                for (size_t layer = 0; layer < g.pids.size(); ++layer) {
                    int q[3];
                    for (int k = 0; k < 3; ++k) {
                        const std::vector<int>* ix = size_t(p[k]) < g.indices.size() ? &g.indices[size_t(p[k])] : nullptr;
                        q[k] = ix && layer < ix->size() ? std::max((*ix)[layer], 0) : 0;   // missing indices are 0 (spec)
                    }
                    resolve(part, g.pids[layer], q, out, depth + 1);
                }
            }
        };

    // Instantiate build items (components resolved recursively, depth-limited).
    std::map<std::pair<Look, int>, std::vector<uint32_t>> byLook;   // and the part they belong to
    std::map<int, std::vector<uint32_t>> plain;   // triangles without any property
    std::vector<Layer> layers;
    uint64_t meshInstances = 0, workBytes = 0;
    size_t visits = 0;
    bool overBudget = false;
    std::function<void(Part*, const std::string&, int, const Xform&, int)> emit =
        [&](Part* part, const std::string& partName, int id, const Xform& xf, int depth) {
            if (overBudget || ctx.Cancelled() || !part || depth > 16) return;
            if (++visits > 100000) { overBudget = true; return; }
            auto it = part->objects.find(id);
            if (it == part->objects.end()) return;
            const Object& o = it->second;
            if (!o.v.empty() && !o.t.empty()) {
                // Per-corner properties can split every triangle into three distinct vertices.
                workBytes += uint64_t(o.v.size() / 3) * 64 + uint64_t(o.t.size()) * 64;
                if (workBytes > kModelDecodedBytes) { overBudget = true; return; }
                ++meshInstances;
                const int partOf = s.AddPart(Utf8ToWide(o.name.c_str()));
                uint32_t base = uint32_t(s.pos.size() / 3);
                size_t nv = o.v.size() / 3;
                s.pos.resize(s.pos.size() + nv * 3);
                float* out = &s.pos[size_t(base) * 3];
                for (size_t i = 0; i < nv; ++i, out += 3) {
                    float w[3];
                    xf.Apply(&o.v[i * 3], w);
                    out[0] = w[0]; out[1] = w[2]; out[2] = -w[1];   // Z-up -> Y-up
                }
                size_t nt = o.t.size() / 3;
                for (size_t tIdx = 0; tIdx < nt; ++tIdx) {
                    if ((tIdx & 1023) == 0 && ctx.Cancelled()) return;
                    const uint32_t* tv = &o.t[tIdx * 3];
                    if (tv[0] >= nv || tv[1] >= nv || tv[2] >= nv) continue;
                    TriProp tp;
                    if (tIdx < o.prop.size() && o.prop[tIdx].pid >= 0) tp = o.prop[tIdx];
                    else { tp.pid = o.pid; tp.p[0] = tp.p[1] = tp.p[2] = o.pindex; }
                    layers.clear();
                    if (tp.pid >= 0) resolve(part, tp.pid, tp.p, layers, 0);
                    if (layers.empty()) { for (int k = 0; k < 3; ++k) plain[partOf].push_back(base + tv[k]); continue; }
                    if (layers.size() > 1) workBytes += (layers.size() - 1) * uint64_t(192);
                    if (workBytes > kModelDecodedBytes) { overBudget = true; return; }
                    for (const Layer& l : layers) {
                        auto& dst = byLook[{l.look, partOf}];
                        if (l.look.tex < 0 && !l.look.corner) {   // solid: the shared vertices
                            for (int k = 0; k < 3; ++k) dst.push_back(base + tv[k]);
                            continue;
                        }
                        for (int k = 0; k < 3; ++k) {   // per-corner data: own vertices
                            size_t src = size_t(base + tv[k]) * 3;
                            uint32_t nvI = uint32_t(s.pos.size() / 3);
                            float q[3] = {s.pos[src], s.pos[src + 1], s.pos[src + 2]};
                            s.pos.insert(s.pos.end(), q, q + 3);
                            if (l.look.tex >= 0) {
                                s.uv.resize(size_t(nvI) * 2, 0.f);
                                s.uv.push_back(l.uv[k * 2]);
                                s.uv.push_back(l.uv[k * 2 + 1]);
                            } else {
                                s.col.resize(nvI, 0xFFFFFFFFu);
                                s.col.push_back(l.col[k]);
                            }
                            dst.push_back(nvI);
                        }
                    }
                }
            }
            for (auto& c : o.comps) {
                if (overBudget || ctx.Cancelled()) return;
                Part* cp = c.path.empty() ? part : getPart(c.path, false);
                emit(cp, c.path.empty() ? partName : c.path, c.objectId, c.xf.Then(xf), depth + 1);
            }
        };
    if (root->build.empty()) {
        for (auto& [id, o] : root->objects) emit(root, rootName, id, Xform{}, 0);
    } else {
        for (auto& [id, xf] : root->build) emit(root, rootName, id, xf, 0);
    }
    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
    if (overBudget) { err = L"3MF instances exceed the preview budget"; return false; }
    if (s.pos.empty()) { err = L"3MF without meshes"; return false; }
    s.meshes = meshInstances;

    s.units = root->unit == "micron" ? L"micrometres" : root->unit == "centimeter" ? L"centimetres" : root->unit == "inch" ? L"inches"
            : root->unit == "foot" ? L"feet" : root->unit == "meter" ? L"metres" : L"millimetres";
    auto addDraw = [&](const std::vector<uint32_t>& ind, int material, int partOf) {
        if (ind.empty()) return;
        Draw dr;
        dr.first = uint32_t(s.idx.size());
        dr.count = uint32_t(ind.size());
        dr.material = material;
        dr.part = partOf;
        s.idx.insert(s.idx.end(), ind.begin(), ind.end());
        s.draws.push_back(dr);
    };
    for (auto& [p, ind] : plain) addDraw(ind, -1, p);
    auto lin = [](uint32_t v) { float x = (v & 255) / 255.f; return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f); };
    const Look* last = nullptr;
    for (auto& [key, ind] : byLook) {   // sorted by level: overlays come after what they cover
        const Look& k = key.first;
        if (last && !(*last < k)) { addDraw(ind, int(s.materials.size()) - 1, key.second); continue; }
        last = &k;
        Material mat;
        if (k.tex >= 0 || k.corner) {
            mat.base[0] = mat.base[1] = mat.base[2] = mat.base[3] = 1.f;
            mat.map[kTexBase].tex = k.tex;
        } else {
            for (int c = 0; c < 3; ++c) mat.base[c] = lin(k.rgba >> (8 * c));   // sRGB display colour -> linear factor
            mat.base[3] = (k.rgba >> 24) / 255.f;
        }
        if (k.level > 0 || (k.tex < 0 && (k.rgba >> 24) < 252)) mat.alpha = AlphaMode::Blend;
        mat.metallic = k.metal;
        mat.roughness = std::clamp(k.rough, 0.06f, 1.f);
        s.materials.push_back(mat);
        addDraw(ind, int(s.materials.size()) - 1, key.second);
    }
    // Printing / CAD meshes: facets shaded flat (zero normals -> derivative normals in the shader).
    return true;
}

} // namespace glimpse::model
