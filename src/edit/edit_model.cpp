// Pluto - Quick Edit: 3D models (edit.model). Basic, safe edits for the formats the 3D preview opens:
//   - rotate 90° about X / Y / Z, mirror, Z-up -> Y-up, uniform scale (unit conversions), center on the
//     origin, put on the ground;
//   - convert: save as GLB / glTF (embedded), OBJ (+ MTL, textures next to it), STL (binary), PLY (binary,
//     vertex colours) or a PNG snapshot of the view.
//   - animated files: a timeline with an in / out range (play, scrub, loop the range), and exports of the range
//     as MP4 (H.264) / GIF / PNG sequence (offscreen renders on a worker with a private D3D device, piped to ffmpeg),
//     as GLB with the trimmed animation (skins + sampled TRS channels + morph weights), or the pose at the current
//     frame as a static GLB / glTF / OBJ / STL / PLY.
// The view uses the 3D previewer's renderer and studio lighting (model_render.h): frames are rendered offscreen on
// demand (camera / edit / time changes only) and drawn into the editor canvas.
// Edits are a single affine matrix applied to the loaded mesh (undo = previous matrix), so undo never keeps copies of
// the geometry. Animated files apply it after skinning every frame. Memory: the loaded mesh + the transformed copy,
// freed when the editor closes.
#include "edit/edit_shell.h"
#include "edit/edit_save.h"
#include <shobjidl.h>
#ifdef GLIMPSE_WITH_MODEL
#include "core/deps.h"
#include "model/model_anim.h"
#include "model/model_render.h"
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <charconv>
#include <cstring>
#include <map>
#include <set>

namespace glimpse::edit {
namespace {
using namespace glimpse::model;

// ------------------------------------------------------------------ affine transform (row-major 3x4)
struct Xf {
    double m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    Xf Then(const Xf& b) const {   // apply *this, then b
        Xf r;
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 4; ++j) {
                double v = b.m[i][0] * m[0][j] + b.m[i][1] * m[1][j] + b.m[i][2] * m[2][j];
                if (j == 3) v += b.m[i][3];
                r.m[i][j] = v;
            }
        }
        return r;
    }
    double Det() const {
        return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
               m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    }
    bool Identity() const {
        for (int i = 0; i < 3; ++i) for (int j = 0; j < 4; ++j) if (std::fabs(m[i][j] - (i == j ? 1.0 : 0.0)) > 1e-12) return false;
        return true;
    }
    static Xf Rot(int axis, int quarterTurns) {
        Xf r;
        int q = ((quarterTurns % 4) + 4) % 4;
        double c = q == 0 ? 1 : q == 2 ? -1 : 0, s = q == 1 ? 1 : q == 3 ? -1 : 0;
        int a = (axis + 1) % 3, b = (axis + 2) % 3;
        r.m[a][a] = c; r.m[a][b] = -s;
        r.m[b][a] = s; r.m[b][b] = c;
        return r;
    }
    static Xf Mirror(int axis) { Xf r; r.m[axis][axis] = -1; return r; }
    static Xf Scale(double k) { Xf r; r.m[0][0] = r.m[1][1] = r.m[2][2] = k; return r; }
    static Xf Move(double x, double y, double z) { Xf r; r.m[0][3] = x; r.m[1][3] = y; r.m[2][3] = z; return r; }
};

// In-place transform of positions / normals (animated pose after skinning).
void XfArrays(const Xf& x, float* pos, int16_t* nrm, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        double p[3] = {pos[i * 3], pos[i * 3 + 1], pos[i * 3 + 2]};
        for (int r = 0; r < 3; ++r) pos[i * 3 + r] = float(x.m[r][0] * p[0] + x.m[r][1] * p[1] + x.m[r][2] * p[2] + x.m[r][3]);
        if (!nrm) continue;
        int16_t* q = nrm + i * 4;
        double v[3] = {q[0] / 32767.0, q[1] / 32767.0, q[2] / 32767.0}, o[3];
        for (int r = 0; r < 3; ++r) o[r] = x.m[r][0] * v[0] + x.m[r][1] * v[1] + x.m[r][2] * v[2];
        double l = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
        for (int r = 0; r < 3; ++r) q[r] = l > 1e-12 ? PackSnorm(float(o[r] / l)) : 0;
    }
}

// Transformed copy of the loaded scene (positions, normals, winding when mirrored).
std::shared_ptr<Scene> Apply(const Scene& src, const Xf& x) {
    auto s = std::make_shared<Scene>();
    s->pos.resize(src.pos.size());
    for (size_t i = 0; i + 2 < src.pos.size(); i += 3) {
        double p[3] = {src.pos[i], src.pos[i + 1], src.pos[i + 2]};
        for (int r = 0; r < 3; ++r) s->pos[i + r] = float(x.m[r][0] * p[0] + x.m[r][1] * p[1] + x.m[r][2] * p[2] + x.m[r][3]);
    }
    if (!src.nrm.empty()) {
        s->nrm.resize(src.nrm.size());
        for (size_t i = 0; i + 3 < src.nrm.size(); i += 4) {
            double n[3] = {src.nrm[i] / 32767.0, src.nrm[i + 1] / 32767.0, src.nrm[i + 2] / 32767.0}, o[3];
            for (int r = 0; r < 3; ++r) o[r] = x.m[r][0] * n[0] + x.m[r][1] * n[1] + x.m[r][2] * n[2];
            double l = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
            for (int r = 0; r < 3; ++r) s->nrm[i + r] = l > 1e-12 ? PackSnorm(float(o[r] / l)) : 0;
            s->nrm[i + 3] = src.nrm[i + 3];
        }
    }
    s->uv = src.uv;
    s->uv1 = src.uv1;
    s->col = src.col;
    s->idx = src.idx;
    s->draws = src.draws;
    s->materials = src.materials;
    s->textures = src.textures;
    s->dir = src.dir;
    s->format = src.format;
    s->meshes = src.meshes;
    s->sourceVerts = src.sourceVerts;
    if (x.Det() < 0) {   // mirrored: keep faces pointing outwards
        if (!s->idx.empty()) {
            for (size_t i = 0; i + 2 < s->idx.size(); i += 3) std::swap(s->idx[i + 1], s->idx[i + 2]);
        } else {
            auto swapV = [&](size_t a, size_t b) {
                for (int k = 0; k < 3; ++k) std::swap(s->pos[a * 3 + k], s->pos[b * 3 + k]);
                if (!s->nrm.empty()) for (int k = 0; k < 4; ++k) std::swap(s->nrm[a * 4 + k], s->nrm[b * 4 + k]);
                if (!s->uv.empty()) for (int k = 0; k < 2; ++k) std::swap(s->uv[a * 2 + k], s->uv[b * 2 + k]);
                if (!s->uv1.empty()) for (int k = 0; k < 2; ++k) std::swap(s->uv1[a * 2 + k], s->uv1[b * 2 + k]);
                if (!s->col.empty()) std::swap(s->col[a], s->col[b]);
            };
            for (size_t v = 0; v + 2 < s->VertexCount(); v += 3) swapV(v + 1, v + 2);
        }
    }
    s->ComputeBounds();
    return s;
}

// Triangles as vertex index triples (indexed or not).
template <class F> void ForEachTri(const Scene& s, F f) {
    for (auto& d : s.draws) {
        for (uint32_t i = 0; i + 2 < d.count; i += 3) {
            uint32_t a = d.first + i, b = a + 1, c = a + 2;
            if (!s.idx.empty()) { a = s.idx[a]; b = s.idx[b]; c = s.idx[c]; }
            f(a, b, c, d.material);
        }
    }
}

// ------------------------------------------------------------------ writers
class Out {
public:
    explicit Out(const std::wstring& p) { h_ = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr); }
    ~Out() { Flush(); if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }
    bool Ok() const { return h_ != INVALID_HANDLE_VALUE && ok_; }
    void Put(const void* p, size_t n) {
        buf_.append(static_cast<const char*>(p), n);
        if (buf_.size() > (4u << 20)) Flush();
    }
    void Str(const std::string& s) { Put(s.data(), s.size()); }
    void Printf(const char* fmt, ...) {
        char b[256];
        va_list a;
        va_start(a, fmt);
        int n = vsnprintf(b, sizeof b, fmt, a);
        va_end(a);
        if (n > 0) Put(b, size_t(std::min(n, 255)));
    }
    void Flush() {
        if (buf_.empty() || h_ == INVALID_HANDLE_VALUE) return;
        DWORD w = 0;
        if (!WriteFile(h_, buf_.data(), DWORD(buf_.size()), &w, nullptr) || w != buf_.size()) ok_ = false;
        buf_.clear();
    }
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    std::string buf_;
    bool ok_ = true;
};

std::string U8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string o(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), o.data(), n, nullptr, nullptr);
    return o;
}
std::string JsonStr(const std::wstring& s) {
    std::string u = U8(s), o = "\"";
    for (char c : u) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (uint8_t(c) < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", unsigned(uint8_t(c))); o += b; }
        else o += c;
    }
    return o + "\"";
}

bool WriteStl(const Scene& s, double scale, const std::wstring& path, std::wstring& err) {
    Out o(path);
    char header[80] = "Binary STL written by Pluto Quick Edit";
    o.Put(header, 80);
    uint32_t n = uint32_t(s.TriangleCount());
    o.Put(&n, 4);
    ForEachTri(s, [&](uint32_t a, uint32_t b, uint32_t c, int) {
        const float* p0 = &s.pos[a * 3]; const float* p1 = &s.pos[b * 3]; const float* p2 = &s.pos[c * 3];
        Vec3 e1(p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]), e2(p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]);
        Vec3 nn = e1.Cross(e2).Norm();
        float rec[12] = {nn.x, nn.y, nn.z, p0[0], p0[1], p0[2], p1[0], p1[1], p1[2], p2[0], p2[1], p2[2]};
        for (int k = 3; k < 12; ++k) rec[k] = float(rec[k] * scale);
        // The STL loader maps Z-up to the editor's Y-up. Invert that rotation
        // for both the normal and the vertices to avoid rotating every save.
        for (int k = 0; k < 12; k += 3) {
            float y = rec[k + 1];
            rec[k + 1] = -rec[k + 2];
            rec[k + 2] = y;
        }
        o.Put(rec, 48);
        uint16_t attr = 0;
        o.Put(&attr, 2);
    });
    o.Flush();
    if (!o.Ok()) err = L"couldn't write the STL";
    return o.Ok();
}

bool WritePly(const Scene& s, double scale, const std::wstring& path, std::wstring& err) {
    Out o(path);
    size_t nv = s.VertexCount();
    bool hasN = !s.nrm.empty(), hasC = !s.col.empty(), hasUv = !s.uv.empty();
    std::string h = "ply\nformat binary_little_endian 1.0\ncomment Pluto Quick Edit\nelement vertex " + std::to_string(nv) +
                    "\nproperty float x\nproperty float y\nproperty float z\n";
    if (hasN) h += "property float nx\nproperty float ny\nproperty float nz\n";
    if (hasUv) h += "property float s\nproperty float t\n";
    if (hasC) h += "property uchar red\nproperty uchar green\nproperty uchar blue\nproperty uchar alpha\n";
    h += "element face " + std::to_string(s.TriangleCount()) + "\nproperty list uchar int vertex_indices\nend_header\n";
    o.Str(h);
    for (size_t v = 0; v < nv; ++v) {
        float xyz[3];
        for (int k = 0; k < 3; ++k) xyz[k] = float(s.pos[v * 3 + k] * scale);
        o.Put(xyz, 12);
        if (hasN) { float n[3] = {s.nrm[v * 4] / 32767.f, s.nrm[v * 4 + 1] / 32767.f, s.nrm[v * 4 + 2] / 32767.f}; o.Put(n, 12); }
        if (hasUv) { float t[2] = {s.uv[v * 2], 1.f - s.uv[v * 2 + 1]}; o.Put(t, 8); }
        if (hasC) o.Put(&s.col[v], 4);   // RGBA8 bytes in memory order
    }
    ForEachTri(s, [&](uint32_t a, uint32_t b, uint32_t c, int) {
        uint8_t three = 3;
        int32_t t[3] = {int32_t(a), int32_t(b), int32_t(c)};
        o.Put(&three, 1);
        o.Put(t, 12);
    });
    o.Flush();
    if (!o.Ok()) err = L"couldn't write the PLY";
    return o.Ok();
}

float SrgbToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

#include "edit_model_export.h"

std::string B64(const std::string& in) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
        o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += t[v & 63];
    }
    if (i + 1 == in.size()) { uint32_t v = uint8_t(in[i]) << 16; o += t[v >> 18]; o += t[(v >> 12) & 63]; o += "=="; }
    else if (i + 2 == in.size()) { uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8); o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += '='; }
    return o;
}

// Shared glTF document builder: binary buffer, buffer views, accessors, materials, textures.
struct GltfDoc {
    std::string bin, views, accessors;
    int nViews = 0, nAcc = 0;
    void Align() { while (bin.size() % 4) bin += '\0'; }
    int View(const void* data, size_t bytes, int target) {
        Align();
        size_t off = bin.size();
        bin.append(static_cast<const char*>(data), bytes);
        if (nViews) views += ",";
        views += "{\"buffer\":0,\"byteOffset\":" + std::to_string(off) + ",\"byteLength\":" + std::to_string(bytes) +
                 (target ? ",\"target\":" + std::to_string(target) : std::string()) + "}";
        return nViews++;
    }
    int Acc(int view, size_t byteOff, int compType, size_t count, const char* type, const std::string& extra = {}) {
        if (nAcc) accessors += ",";
        accessors += "{\"bufferView\":" + std::to_string(view) + ",\"byteOffset\":" + std::to_string(byteOff) + ",\"componentType\":" +
                     std::to_string(compType) + ",\"count\":" + std::to_string(count) + ",\"type\":\"" + type + "\"" + extra + "}";
        return nAcc++;
    }
    int Floats(const std::vector<float>& v, size_t count, const char* type, int target = 0, const std::string& extra = {}) {
        return Acc(View(v.data(), v.size() * 4, target), 0, 5126, count, type, extra);
    }
    // materials + textures ("materials":[...],"images":...,"textures":...,"samplers":...)
    std::string Materials(const Scene& s, const ExportTextures& slots, Job& job, std::wstring& err) {
        std::string images, textures;
        std::vector<int> texIndex(s.textures.size(), -1);
        int nTex = 0;
        for (size_t i = 0; i < s.textures.size(); ++i) {
            std::vector<uint8_t> bytes;
            if (job.Cancelled()) return {};
            if (i >= slots.size() || slots[i].ext.empty()) continue;
            if (!slots[i].Read(s.textures[i], bytes, err)) return {};
            std::string mime = slots[i].ext == L".png" ? "image/png" : "image/jpeg";
            int v = View(bytes.data(), bytes.size(), 0);
            if (nTex) images += ",";
            images += "{\"bufferView\":" + std::to_string(v) + ",\"mimeType\":\"" + mime + "\"}";
            texIndex[i] = nTex++;
        }
        // One texture entry per picture and way of repeating it: how it repeats belongs to the sampler.
        std::vector<std::pair<int, int>> used;
        std::vector<int> samplers;
        auto texRef = [&](const TexRef& r) -> std::string {
            if (r.tex < 0 || size_t(r.tex) >= texIndex.size() || texIndex[size_t(r.tex)] < 0) return {};
            const std::pair<int, int> key{texIndex[size_t(r.tex)], r.wrapU * 3 + r.wrapV};
            size_t at = std::find(used.begin(), used.end(), key) - used.begin();
            if (at == used.size()) {
                size_t how = std::find(samplers.begin(), samplers.end(), key.second) - samplers.begin();
                if (how == samplers.size()) samplers.push_back(key.second);
                textures += std::string(used.empty() ? "" : ",") + "{\"source\":" + std::to_string(key.first) + ",\"sampler\":" + std::to_string(how) + "}";
                used.push_back(key);
            }
            std::string one = "{\"index\":" + std::to_string(at) + (r.uv ? ",\"texCoord\":1" : "");
            UvPlace p;
            if (UvPlace::Of(r, p) && !p.Plain()) {
                char b[256];
                snprintf(b, sizeof b, ",\"extensions\":{\"KHR_texture_transform\":{\"offset\":[%.9g,%.9g],\"rotation\":%.9g,\"scale\":[%.9g,%.9g]}}",
                         p.offset[0], p.offset[1], p.rotation, p.scale[0], p.scale[1]);
                one += b;
                extensions.insert("KHR_texture_transform");
            }
            return one + "}";
        };
        std::string mats;
        for (size_t i = 0; i < s.materials.size(); ++i) {
            const Material& m = s.materials[i];
            char b[512];
            snprintf(b, sizeof b, "\"pbrMetallicRoughness\":{\"baseColorFactor\":[%.6g,%.6g,%.6g,%.6g],\"metallicFactor\":%.4g,\"roughnessFactor\":%.4g",
                     m.base[0], m.base[1], m.base[2], m.base[3], m.specGloss ? 0.f : m.metallic, m.specGloss ? 1.f - m.roughness : m.roughness);
            std::string one = "{" + (m.name.empty() ? std::string() : "\"name\":" + JsonStr(m.name) + ",") + b;
            std::string bt = texRef(m.map[kTexBase]);
            if (!bt.empty()) one += ",\"baseColorTexture\":" + bt;
            // glTF's metallic-roughness map is one image (G roughness, B metal): only when both come from it.
            if (OneMetalRoughMap(m))
                if (std::string mr = texRef(m.map[kTexRough]); !mr.empty()) one += ",\"metallicRoughnessTexture\":" + mr;
            one += "}";
            if (std::string nt = texRef(m.map[kTexNormal]); !nt.empty()) {
                nt.pop_back();
                snprintf(b, sizeof b, ",\"scale\":%.4g}", m.normalScale);
                one += ",\"normalTexture\":" + nt + b;
            }
            if (std::string ot = texRef(m.map[kTexOcclusion]); !ot.empty() && m.map[kTexOcclusion].channel == 0) {
                ot.pop_back();
                snprintf(b, sizeof b, ",\"strength\":%.4g}", std::clamp(m.occlusion, 0.f, 1.f));
                one += ",\"occlusionTexture\":" + ot + b;
            }
            if (std::string et = texRef(m.map[kTexEmissive]); !et.empty()) one += ",\"emissiveTexture\":" + et;
            std::string extra;
            if (m.unlit) { extra = "\"KHR_materials_unlit\":{}"; extensions.insert("KHR_materials_unlit"); }
            float em = std::max({m.emissive[0], m.emissive[1], m.emissive[2]});
            if (em > 0) {
                float k = em > 1 ? em : 1.f;   // > 1: KHR_materials_emissive_strength
                snprintf(b, sizeof b, ",\"emissiveFactor\":[%.6g,%.6g,%.6g]", m.emissive[0] / k, m.emissive[1] / k, m.emissive[2] / k);
                one += b;
                if (k > 1) {
                    snprintf(b, sizeof b, "\"KHR_materials_emissive_strength\":{\"emissiveStrength\":%.6g}", k);
                    extra += (extra.empty() ? "" : ",") + std::string(b);
                    extensions.insert("KHR_materials_emissive_strength");
                }
            }
            if (!extra.empty()) one += ",\"extensions\":{" + extra + "}";
            if (m.alpha == AlphaMode::Blend) one += ",\"alphaMode\":\"BLEND\"";
            else if (m.alpha == AlphaMode::Mask) { snprintf(b, sizeof b, ",\"alphaMode\":\"MASK\",\"alphaCutoff\":%.4g", m.cutoff); one += b; }
            one += m.doubleSided ? ",\"doubleSided\":true}" : "}";
            if (i) mats += ",";
            mats += one;
        }
        std::string out;
        if (!mats.empty()) out += ",\"materials\":[" + mats + "]";
        if (nTex) out += ",\"images\":[" + images + "]";
        if (!used.empty()) {
            out += ",\"textures\":[" + textures + "],\"samplers\":[";
            static constexpr int kWrap[3] = {10497, 33071, 33648};   // repeat, clamp, mirror
            for (size_t i = 0; i < samplers.size(); ++i)
                out += std::string(i ? "," : "") + "{\"magFilter\":9729,\"minFilter\":9987,\"wrapS\":" + std::to_string(kWrap[samplers[i] / 3 % 3]) +
                       ",\"wrapT\":" + std::to_string(kWrap[samplers[i] % 3]) + "}";
            out += "]";
        }
        return out;
    }
    std::set<std::string> extensions;
    bool Write(const std::wstring& path, std::string json, bool binary, std::wstring& err) {
        Align();
        json += ",\"accessors\":[" + accessors + "],\"bufferViews\":[" + views + "],\"buffers\":[{\"byteLength\":" + std::to_string(bin.size());
        if (!binary) json += ",\"uri\":\"data:application/octet-stream;base64," + B64(bin) + "\"";
        json += "}]}";
        Out o(path);
        if (binary) {
            while (json.size() % 4) json += ' ';
            uint32_t head[3] = {0x46546C67u, 2u, uint32_t(12 + 8 + json.size() + 8 + bin.size())};
            o.Put(head, 12);
            uint32_t jc[2] = {uint32_t(json.size()), 0x4E4F534Au};
            o.Put(jc, 8);
            o.Str(json);
            uint32_t bc[2] = {uint32_t(bin.size()), 0x004E4942u};
            o.Put(bc, 8);
            o.Str(bin);
        } else {
            o.Str(json);
        }
        o.Flush();
        if (!o.Ok()) err = L"couldn't write the glTF file";
        return o.Ok();
    }
    std::string Asset() const {
        std::string a = "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Pluto Quick Edit\"}";
        std::string list;
        for (auto& name : extensions) list += (list.empty() ? "\"" : ",\"") + name + "\"";
        if (!list.empty()) a += ",\"extensionsUsed\":[" + list + "]";
        return a;
    }
};

// Unit normals or none: glTF needs unit normals everywhere; a mesh with "flat" (zero) normals leaves them out.
bool NormalsOk(const std::vector<int16_t>& nrm, size_t v0, size_t v1) {
    if (nrm.size() < v1 * 4) return false;
    for (size_t v = v0; v < v1; ++v) if (!nrm[v * 4] && !nrm[v * 4 + 1] && !nrm[v * 4 + 2]) return false;
    return true;
}
std::vector<float> UnitNormals(const std::vector<int16_t>& nrm, size_t v0, size_t v1) {
    std::vector<float> n((v1 - v0) * 3);
    for (size_t v = v0; v < v1; ++v) {
        Vec3 q(nrm[v * 4] / 32767.f, nrm[v * 4 + 1] / 32767.f, nrm[v * 4 + 2] / 32767.f);
        q = q.Norm();
        n[(v - v0) * 3] = q.x; n[(v - v0) * 3 + 1] = q.y; n[(v - v0) * 3 + 2] = q.z;
    }
    return n;
}
std::string MinMax(const float* p, size_t n, double scale = 1, char* scaled = nullptr) {
    float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
    for (size_t i = 0; i < n; ++i) for (int k = 0; k < 3; ++k) {
        const float value = float(p[i * 3 + k] * scale);
        if (scaled) std::memcpy(scaled + sizeof(float) * (i * 3 + k), &value, sizeof value);
        mn[k] = std::min(mn[k], value); mx[k] = std::max(mx[k], value);
    }
    if (!n) for (int k = 0; k < 3; ++k) mn[k] = mx[k] = 0;
    char b[256];
    snprintf(b, sizeof b, ",\"min\":[%.9g,%.9g,%.9g],\"max\":[%.9g,%.9g,%.9g]", mn[0], mn[1], mn[2], mx[0], mx[1], mx[2]);
    return b;
}

// Vertex attributes of [v0, v1) (uv / colour / normals from the arrays given).
std::string Attributes(GltfDoc& d, const Scene& s, const float* pos, const std::vector<int16_t>& nrm, size_t v0, size_t v1, double scale = 1) {
    size_t nv = v1 - v0;
    int view = d.View(pos + v0 * 3, nv * 12, 34962);
    // Scale the existing export buffer while computing its bounds. The live
    // mesh is shared with the renderer and must never be mutated by Save.
    auto bounds = MinMax(pos + v0 * 3, nv, scale, scale == 1 ? nullptr : d.bin.data() + (d.bin.size() - nv * 12));
    std::string attrs = "\"POSITION\":" + std::to_string(d.Acc(view, 0, 5126, nv, "VEC3", bounds));
    if (NormalsOk(nrm, v0, v1)) attrs += ",\"NORMAL\":" + std::to_string(d.Floats(UnitNormals(nrm, v0, v1), nv, "VEC3", 34962));
    if (s.uv.size() >= v1 * 2) attrs += ",\"TEXCOORD_0\":" + std::to_string(d.Acc(d.View(&s.uv[v0 * 2], nv * 8, 34962), 0, 5126, nv, "VEC2"));
    if (s.uv1.size() >= v1 * 2) attrs += ",\"TEXCOORD_1\":" + std::to_string(d.Acc(d.View(&s.uv1[v0 * 2], nv * 8, 34962), 0, 5126, nv, "VEC2"));
    if (s.col.size() >= v1) {
        std::vector<float> c(nv * 4);
        for (size_t v = 0; v < nv; ++v)
            for (int k = 0; k < 4; ++k) {
                float x = ((s.col[v0 + v] >> (8 * k)) & 0xFF) / 255.f;
                c[v * 4 + k] = k < 3 ? SrgbToLinear(x) : x;
            }
        attrs += ",\"COLOR_0\":" + std::to_string(d.Floats(c, nv, "VEC4", 34962));
    }
    return attrs;
}

// glTF 2.0 static mesh: binary (.glb) or text with the buffer embedded as base64 (.gltf).
bool WriteGltf(const Scene& s, double scale, const std::wstring& path, bool binary, const ExportTextures& slots, Job& job, std::wstring& err) {
    GltfDoc d;
    size_t nv = s.VertexCount();
    std::string attrs = Attributes(d, s, s.pos.data(), s.nrm, 0, nv, scale);
    std::vector<uint32_t> seq;
    const std::vector<uint32_t>* idx = &s.idx;
    if (s.idx.empty()) { seq.resize(nv); for (size_t i = 0; i < nv; ++i) seq[i] = uint32_t(i); idx = &seq; }
    int ib = d.View(idx->data(), idx->size() * 4, 34963);
    std::string prims;
    for (auto& dr : s.draws) {
        if (!dr.count) continue;
        int a = d.Acc(ib, size_t(dr.first) * 4, 5125, dr.count, "SCALAR");
        if (!prims.empty()) prims += ",";
        prims += "{\"attributes\":{" + attrs + "},\"indices\":" + std::to_string(a) +
                 (dr.material >= 0 && size_t(dr.material) < s.materials.size() ? ",\"material\":" + std::to_string(dr.material) : std::string()) + "}";
    }
    std::string mats = d.Materials(s, slots, job, err);
    if (job.Cancelled() || !err.empty()) return false;
    std::string json = d.Asset() + ",\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0}],\"meshes\":[{\"primitives\":[" + prims + "]}]" + mats;
    return d.Write(path, json, binary, err);
}

// glTF with the skeleton / node hierarchy, skins, morph targets and the clip trimmed to frames [f0, f1] (sampled per
// frame, linear). xf = the editor's transform, as a root node above everything.
bool WriteAnimatedGlb(const Scene& s, const ExportTextures& slots, const Xf& xf, int clip, int f0, int f1, const std::wstring& path, Job& job, std::wstring& err) {
    const Anim& a = *s.anim;
    GltfDoc d;
    size_t nNodes = a.nodes.size();
    // draws -> piece (by their first vertex)
    std::vector<std::vector<const Draw*>> drawsOf(a.pieces.size());
    for (auto& dr : s.draws) {
        if (!dr.count) continue;
        uint32_t v = s.idx.empty() ? dr.first : s.idx[dr.first];
        for (size_t p = 0; p < a.pieces.size(); ++p)
            if (v >= a.pieces[p].v0 && v < a.pieces[p].v1) { drawsOf[p].push_back(&dr); break; }
    }
    std::string meshes, skins;
    std::vector<std::string> nodeExtra(nNodes + a.pieces.size());   // ,"mesh":..,"skin":..
    std::vector<int> pieceNode(a.pieces.size(), -1);
    int nMesh = 0;
    for (size_t p = 0; p < a.pieces.size(); ++p) {
        const Piece& pc = a.pieces[p];
        if (drawsOf[p].empty()) continue;
        job.Progress(0.05f + 0.35f * float(p) / float(a.pieces.size()), L"Meshes");
        std::string attrs = Attributes(d, s, a.bindPos.data(), a.bindNrm, pc.v0, pc.v1);
        size_t nv = pc.v1 - pc.v0;
        if (pc.skin >= 0) {
            std::vector<uint16_t> j(a.joints.begin() + pc.v0 * 4, a.joints.begin() + pc.v1 * 4);
            std::vector<float> w(a.weights.begin() + pc.v0 * 4, a.weights.begin() + pc.v1 * 4);
            attrs += ",\"JOINTS_0\":" + std::to_string(d.Acc(d.View(j.data(), j.size() * 2, 34962), 0, 5123, nv, "VEC4"));
            attrs += ",\"WEIGHTS_0\":" + std::to_string(d.Floats(w, nv, "VEC4", 34962));
        }
        std::string targets;
        bool anyTargetNormals = false;
        for (auto& t : pc.targets) if (!t.dnrm.empty()) anyTargetNormals = true;
        anyTargetNormals = anyTargetNormals && NormalsOk(a.bindNrm, pc.v0, pc.v1);
        for (auto& t : pc.targets) {
            std::vector<float> dp(nv * 3, 0.f), dn;
            if (anyTargetNormals) dn.assign(nv * 3, 0.f);
            for (size_t e = 0; e < t.vtx.size(); ++e) {
                if (t.vtx[e] >= nv) continue;
                for (int k = 0; k < 3; ++k) dp[t.vtx[e] * 3 + k] = t.dpos[e * 3 + k];
                if (anyTargetNormals && !t.dnrm.empty()) for (int k = 0; k < 3; ++k) dn[t.vtx[e] * 3 + k] = t.dnrm[e * 3 + k];
            }
            if (!targets.empty()) targets += ",";
            targets += "{\"POSITION\":" + std::to_string(d.Floats(dp, nv, "VEC3", 34962, MinMax(dp.data(), nv)));
            if (anyTargetNormals) targets += ",\"NORMAL\":" + std::to_string(d.Floats(dn, nv, "VEC3", 34962));
            targets += "}";
        }
        std::string prims;
        for (const Draw* dr : drawsOf[p]) {
            std::vector<uint32_t> local(dr->count);
            for (uint32_t i = 0; i < dr->count; ++i) {
                uint32_t v = s.idx.empty() ? dr->first + i : s.idx[dr->first + i];
                local[i] = v >= pc.v0 && v < pc.v1 ? v - pc.v0 : 0;
            }
            int ia = d.Acc(d.View(local.data(), local.size() * 4, 34963), 0, 5125, local.size(), "SCALAR");
            if (!prims.empty()) prims += ",";
            prims += "{\"attributes\":{" + attrs + "},\"indices\":" + std::to_string(ia) +
                     (dr->material >= 0 && size_t(dr->material) < s.materials.size() ? ",\"material\":" + std::to_string(dr->material) : std::string()) +
                     (targets.empty() ? std::string() : ",\"targets\":[" + targets + "]") + "}";
        }
        std::string mesh = "{\"primitives\":[" + prims + "]";
        if (pc.morph >= 0 && size_t(pc.morph) < a.morphWeights.size() && !pc.targets.empty()) {
            mesh += ",\"weights\":[";
            for (size_t k = 0; k < pc.targets.size(); ++k) {
                char b[32];
                const auto& w = a.morphWeights[size_t(pc.morph)];
                snprintf(b, sizeof b, "%s%.6g", k ? "," : "", k < w.size() ? w[k] : 0.f);
                mesh += b;
            }
            mesh += "]";
        }
        mesh += "}";
        if (nMesh) meshes += ",";
        meshes += mesh;
        size_t node = nNodes + p;
        pieceNode[p] = int(node);
        nodeExtra[node] = ",\"mesh\":" + std::to_string(nMesh);
        if (pc.skin >= 0) nodeExtra[node] += ",\"skin\":" + std::to_string(pc.skin);
        ++nMesh;
    }
    if (!nMesh) { err = L"nothing to export"; return false; }
    for (size_t k = 0; k < a.skins.size(); ++k) {
        const Skin& sk = a.skins[k];
        std::string joints;
        for (size_t j = 0; j < sk.joints.size(); ++j) joints += (j ? "," : "") + std::to_string(std::max(0, sk.joints[j]));
        int ibm = d.Floats(sk.invBind, sk.joints.size(), "MAT4");
        if (k) skins += ",";
        skins += "{\"joints\":[" + joints + "],\"inverseBindMatrices\":" + std::to_string(ibm) + "}";
    }
    // ---- animation: sample every frame of [f0, f1]
    const Clip& c = a.clips[size_t(clip)];
    int frames = std::max(1, f1 - f0 + 1);
    std::vector<bool> nodeT(nNodes), nodeR(nNodes), nodeS(nNodes), setW(a.morphWeights.size());
    for (auto& t : c.tracks) {
        if (t.path == Track::Weights) { if (t.node >= 0 && size_t(t.node) < setW.size()) setW[size_t(t.node)] = true; continue; }
        if (t.node < 0 || size_t(t.node) >= nNodes) continue;
        (t.path == Track::T ? nodeT : t.path == Track::R ? nodeR : nodeS)[size_t(t.node)] = true;
    }
    std::vector<std::vector<float>> outT(nNodes), outR(nNodes), outS(nNodes), outW(a.morphWeights.size());
    std::vector<float> keyTimes(static_cast<size_t>(frames), 0.f);
    PoseState pose;
    for (int f = 0; f < frames; ++f) {
        if (job.Cancelled()) return false;
        if ((f & 15) == 0) job.Progress(0.4f + 0.5f * float(f) / float(frames), L"Sampling the animation");
        float t = c.start + float(f0 + f) / a.fps;
        keyTimes[size_t(f)] = float(f) / a.fps;
        EvalPose(a, clip, t, pose);
        for (size_t n = 0; n < nNodes; ++n) {
            if (nodeT[n]) outT[n].insert(outT[n].end(), pose.local[n].t, pose.local[n].t + 3);
            if (nodeR[n]) outR[n].insert(outR[n].end(), pose.local[n].r, pose.local[n].r + 4);
            if (nodeS[n]) outS[n].insert(outS[n].end(), pose.local[n].s, pose.local[n].s + 3);
        }
        for (size_t m = 0; m < setW.size(); ++m) if (setW[m]) outW[m].insert(outW[m].end(), pose.weights[m].begin(), pose.weights[m].end());
    }
    char mm[96];
    snprintf(mm, sizeof mm, ",\"min\":[0],\"max\":[%.9g]", keyTimes.back());
    int input = d.Floats(keyTimes, keyTimes.size(), "SCALAR", 0, mm);
    std::string samplers, channels;
    int ns = 0;
    auto channel = [&](int node, const char* path, const std::vector<float>& v, const char* type, size_t count) {
        int out = d.Floats(v, count, type);
        if (ns) { samplers += ","; channels += ","; }
        samplers += "{\"input\":" + std::to_string(input) + ",\"output\":" + std::to_string(out) + ",\"interpolation\":\"LINEAR\"}";
        channels += "{\"sampler\":" + std::to_string(ns) + ",\"target\":{\"node\":" + std::to_string(node) + ",\"path\":\"" + path + "\"}}";
        ++ns;
    };
    for (size_t n = 0; n < nNodes; ++n) {
        if (nodeT[n]) channel(int(n), "translation", outT[n], "VEC3", size_t(frames));
        if (nodeR[n]) channel(int(n), "rotation", outR[n], "VEC4", size_t(frames));
        if (nodeS[n]) channel(int(n), "scale", outS[n], "VEC3", size_t(frames));
    }
    for (size_t m = 0; m < setW.size(); ++m) {
        if (!setW[m] || outW[m].empty()) continue;
        for (size_t p = 0; p < a.pieces.size(); ++p)
            if (a.pieces[p].morph == int(m) && pieceNode[p] >= 0) channel(pieceNode[p], "weights", outW[m], "SCALAR", outW[m].size());
    }
    // ---- nodes: the file's hierarchy, one node per mesh piece, and a root carrying the editor transform
    std::vector<std::vector<int>> kids(nNodes + a.pieces.size() + 1);
    std::vector<int> roots;
    for (size_t n = 0; n < nNodes; ++n) {
        if (a.nodes[n].parent >= 0) kids[size_t(a.nodes[n].parent)].push_back(int(n));
        else roots.push_back(int(n));
    }
    for (size_t p = 0; p < a.pieces.size(); ++p) {
        if (pieceNode[p] < 0) continue;
        const Piece& pc = a.pieces[p];
        if (pc.skin < 0 && pc.node >= 0 && size_t(pc.node) < nNodes) kids[size_t(pc.node)].push_back(pieceNode[p]);
        else roots.push_back(pieceNode[p]);   // skinned meshes ignore their node's transform
    }
    std::string nodes;
    auto children = [&](const std::vector<int>& k) {
        if (k.empty()) return std::string();
        std::string o = ",\"children\":[";
        for (size_t i = 0; i < k.size(); ++i) o += (i ? "," : "") + std::to_string(k[i]);
        return o + "]";
    };
    for (size_t n = 0; n < nNodes; ++n) {
        const AnimNode& an = a.nodes[n];
        char b[400];
        snprintf(b, sizeof b, ",\"translation\":[%.9g,%.9g,%.9g],\"rotation\":[%.9g,%.9g,%.9g,%.9g],\"scale\":[%.9g,%.9g,%.9g]", an.rest.t[0],
                 an.rest.t[1], an.rest.t[2], an.rest.r[0], an.rest.r[1], an.rest.r[2], an.rest.r[3], an.rest.s[0], an.rest.s[1], an.rest.s[2]);
        nodes += (n ? "," : "") + std::string("{\"name\":") + JsonStr(an.name.empty() ? Format(L"node%zu", n) : an.name) + b + children(kids[n]) + "}";
    }
    for (size_t p = 0; p < a.pieces.size(); ++p)
        nodes += ",{\"name\":\"mesh" + std::to_string(p) + "\"" + nodeExtra[nNodes + p] + "}";
    size_t rootNode = nNodes + a.pieces.size();
    {
        char b[600];
        snprintf(b, sizeof b, ",\"matrix\":[%.9g,%.9g,%.9g,0,%.9g,%.9g,%.9g,0,%.9g,%.9g,%.9g,0,%.9g,%.9g,%.9g,1]", xf.m[0][0], xf.m[1][0], xf.m[2][0],
                 xf.m[0][1], xf.m[1][1], xf.m[2][1], xf.m[0][2], xf.m[1][2], xf.m[2][2], xf.m[0][3], xf.m[1][3], xf.m[2][3]);
        nodes += ",{\"name\":\"Pluto root\"" + std::string(xf.Identity() ? "" : b) + children(roots) + "}";
    }
    job.Progress(0.92f, L"Writing");
    std::string mats = d.Materials(s, slots, job, err);
    if (job.Cancelled() || !err.empty()) return false;
    std::string json = d.Asset() + ",\"scene\":0,\"scenes\":[{\"nodes\":[" + std::to_string(rootNode) + "]}],\"nodes\":[" + nodes +
                       "],\"meshes\":[" + meshes + "]";
    if (!skins.empty()) json += ",\"skins\":[" + skins + "]";
    json += ",\"animations\":[{\"name\":" + JsonStr(c.name + Format(L" (frames %d-%d)", f0 + 1, f1 + 1)) + ",\"samplers\":[" + samplers +
            "],\"channels\":[" + channels + "]}]" + mats;
    return d.Write(path, json, true, err);
}

bool WritePng(IWICImagingFactory* wic, const std::vector<uint8_t>& bgra, int w, int h, const std::wstring& path, std::wstring& err) {
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    HRESULT hr = wic->CreateStream(&st);
    if (SUCCEEDED(hr)) hr = st->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&fr, nullptr);
    if (SUCCEEDED(hr)) hr = fr->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = fr->SetSize(UINT(w), UINT(h));
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = fr->SetPixelFormat(&pf);
    if (SUCCEEDED(hr)) hr = fr->WritePixels(UINT(h), UINT(w * 4), UINT(bgra.size()), const_cast<BYTE*>(bgra.data()));
    if (SUCCEEDED(hr)) hr = fr->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    if (FAILED(hr)) {
        Log(L"edit.model: PNG not written (0x%08X)", unsigned(hr));
        err = L"The picture couldn't be written.";
    }
    return SUCCEEDED(hr);
}

// ------------------------------------------------------------------ ffmpeg pipe (raw BGRA frames on stdin)
class FfmpegPipe {
public:
    ~FfmpegPipe() { Abort(); }
    bool Start(const std::wstring& exe, const std::wstring& args, const std::wstring& logPath, Job& job) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE rd = nullptr;
        if (!CreatePipe(&rd, &wr_, &sa, 1 << 20)) return false;
        SetHandleInformation(wr_, HANDLE_FLAG_INHERIT, 0);
        HANDLE log = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        STARTUPINFOW si{sizeof si};
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = rd;
        si.hStdOutput = log;
        si.hStdError = log;
        std::wstring cmd = L"\"" + exe + L"\" " + args;
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                                 nullptr, &si, &pi);
        CloseHandle(rd);
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        if (!ok) { CloseHandle(wr_); wr_ = nullptr; return false; }
        CloseHandle(pi.hThread);
        proc_ = pi.hProcess;
        // A synchronous pipe write can wait on a stalled encoder. Observe
        // cancellation independently and only stop the child we just created.
        monitor_ = std::jthread([child = proc_, &job](std::stop_token stop) {
            while (!stop.stop_requested() && WaitForSingleObject(child, 75) == WAIT_TIMEOUT) {
                if (job.Cancelled()) { TerminateProcess(child, ERROR_CANCELLED); break; }
            }
        });
        return true;
    }
    bool Write(const void* p, size_t n) {
        const char* c = static_cast<const char*>(p);
        while (n) {
            DWORD w = 0;
            if (!WriteFile(wr_, c, DWORD(std::min<size_t>(n, 1 << 24)), &w, nullptr) || !w) return false;
            c += w;
            n -= w;
        }
        return true;
    }
    int Finish() {   // exit code
        if (wr_) { CloseHandle(wr_); wr_ = nullptr; }
        if (!proc_) return -1;
        if (WaitForSingleObject(proc_, 600000) != WAIT_OBJECT_0) { Abort(); return -1; }
        if (monitor_.joinable()) monitor_.join();
        DWORD code = 1;
        GetExitCodeProcess(proc_, &code);
        CloseHandle(proc_);
        proc_ = nullptr;
        return int(code);
    }
    void Abort() {
        if (wr_) { CloseHandle(wr_); wr_ = nullptr; }
        if (monitor_.joinable()) { monitor_.request_stop(); monitor_.join(); }
        if (proc_) { TerminateProcess(proc_, 1); WaitForSingleObject(proc_, 5000); CloseHandle(proc_); proc_ = nullptr; }
    }
private:
    HANDLE wr_ = nullptr, proc_ = nullptr;
    std::jthread monitor_;
};

std::string ReadSmallText(const std::wstring& path) {
    std::vector<uint8_t> b;
    if (!ReadWholeFile(path, b, 1 << 20)) return {};
    std::string s(b.begin(), b.end());
    return s.size() > 400 ? s.substr(s.size() - 400) : s;
}

// ------------------------------------------------------------------ the editor
enum Fmt { kGlb, kGltf, kObj, kStl, kPly, kPng, kGlbAnim, kMp4, kGif, kPngSeq };
constexpr float kTimelineH = 56;   // DIPs at the bottom of the canvas (animated files)

struct ExportSize { int w, h; };
const ExportSize kVideoSizes[] = {{1280, 720}, {1920, 1080}, {3840, 2160}, {0, 0}};
const ExportSize kGifSizes[] = {{480, 270}, {640, 360}, {960, 540}, {0, 0}};

class ModelEditor final : public EditorWindow {
protected:
    wchar_t Icon() const override { return ui::Icon::Cube; }

    bool OnOpen(std::wstring& err) override {
        (void)err;
        auto scene = std::make_shared<Scene>();
        auto r = std::make_shared<Renderer>();
        std::wstring path = Path(), ext = Ext();
        IWICImagingFactory* wic = WIC();
        auto slots = std::make_shared<ExportTextures>();
        RunJob(L"Loading " + FileName(), [scene, r, path, ext, wic, slots](Job& j, std::wstring& e) {
                std::atomic<float> prog{0.f};
                LoadCtx ctx;
                ctx.cancelled = [&j] { return j.Cancelled(); };
                ctx.progress = &prog;
                if (!LoadModel(path, ext, *scene, e, ctx)) return false;
                if (!scene->standIn.empty()) { e = L"there is no mesh in it"; return false; }
                if (!r->CreateDevice(e) || !r->Upload(*scene, e)) return false;
                slots->resize(scene->textures.size());
                for (size_t i = 0; i < scene->textures.size(); ++i) {
                    if (j.Cancelled()) return false;
                    std::vector<uint8_t> px;
                    int w = 0, h = 0;
                    if (DecodeTexture(wic, scene->textures[i], px, w, h)) r->UploadTexture(i, px.data(), w, h);
                    else scene->textures[i].failed = true;
                    (*slots)[i].Inspect(scene->textures[i]);
                }
                return true;
            },
            [this, scene, r, slots](bool ok, bool, const std::wstring& e) {
                if (!ok) { Note(L"Couldn't open " + FileName() + L": " + e, true); failed_ = true; }
                else {
                    orig_ = scene;
                    slots_ = std::move(*slots);
                    ReadUnits(*scene);
                    r_ = r;
                    if (scene->anim) {
                        cur_ = std::make_shared<Scene>(*scene);   // pose arrays (shares the Anim)
                        if (Animated()) {
                            out_ = ClipFrames(*scene->anim, 0) - 1;
                            time_ = scene->anim->clips[0].start;
                        }
                        RefreshPose();
                    } else {
                        cur_ = scene;
                    }
                    FitView();
                    Log(L"edit.model: %s %zu verts, %llu tris, %zu materials, %zu textures, %s%s", FileName().c_str(), scene->VertexCount(),
                        (unsigned long long)scene->TriangleCount(), scene->materials.size(), scene->textures.size(), r->Warp() ? L"WARP" : L"GPU",
                        Animated() ? Format(L", %zu clips", scene->anim->clips.size()).c_str() : L"");
                }
                loaded_ = true;
                RebuildPanel();
                ContentReady();
                Invalidate();
            });
        return true;
    }

    // ------------------------------------------------------------------ animation
    bool Animated() const { return orig_ && orig_->anim && !orig_->anim->clips.empty(); }
    const Anim& A() const { return *orig_->anim; }
    int Frames() const { return Animated() ? ClipFrames(A(), clip_) : 0; }
    int FrameAt(float t) const {
        if (!Animated()) return 0;
        return std::clamp(int(std::floor((t - A().clips[size_t(clip_)].start) * A().fps + 0.5f)), 0, Frames() - 1);
    }
    float TimeOf(int f) const { return Animated() ? A().clips[size_t(clip_)].start + float(f) / A().fps : 0.f; }
    // Evaluates the current time into cur_ (pose, then the editor transform) and streams it to the GPU.
    void RefreshPose() {
        if (!orig_ || !orig_->anim || !cur_) return;
        measuredPose_ = false;
        EvalPose(A(), Animated() ? clip_ : -1, time_, pose_);
        ApplyPose(A(), pose_, cur_->pos.data(), cur_->nrm.empty() ? nullptr : cur_->nrm.data(), true);
        if (!xf_.Identity()) XfArrays(xf_, cur_->pos.data(), cur_->nrm.empty() ? nullptr : cur_->nrm.data(), cur_->VertexCount());
        if (r_) r_->UpdatePose(cur_->pos.data(), cur_->nrm.empty() ? nullptr : cur_->nrm.data(), cur_->VertexCount());
        frameDirty_ = true;
    }
    void Seek(float t) {
        if (!Animated()) return;
        const Clip& c = A().clips[size_t(clip_)];
        time_ = std::clamp(t, c.start, c.end);
        RefreshPose();
        Invalidate();
    }
    void SeekFrame(int f) { Seek(TimeOf(std::clamp(f, 0, Frames() - 1))); }
    void SetPlaying(bool on) {
        if (!Animated()) return;
        playing_ = on;
        if (on) {
            int f = FrameAt(time_);
            if (f < in_ || f >= out_) SeekFrame(in_);
            lastTick_ = NowMs();
        }
        RebuildPanel();
        Invalidate();
    }
    void SetRange(int in, int out, bool undoable = true) {
        int n = Frames();
        in = std::clamp(in, 0, n - 1);
        out = std::clamp(out, in, n - 1);
        if (in == in_ && out == out_) return;
        int oi = in_, oo = out_;
        in_ = in;
        out_ = out;
        if (undoable)
            PushUndo(L"Animation range", [this, oi, oo] { in_ = oi; out_ = oo; Invalidate(); }, [this, in, out] { in_ = in; out_ = out; Invalidate(); },
                     L"range");
        RebuildPanel();
        Invalidate();
    }
    void SelectClip(int c) {
        if (!Animated() || c < 0 || c >= (int)A().clips.size() || c == clip_) return;
        clip_ = c;
        in_ = 0;
        out_ = Frames() - 1;
        time_ = A().clips[size_t(c)].start;
        RefreshPose();
        RebuildPanel();
        Invalidate();
    }

#include "edit_model_dimensions_ui.h"
#include "edit_model_capture_ui.h"
#include "edit_model_review_ui.h"

    // ------------------------------------------------------------------ edits
    void SetXf(const Xf& x, const std::wstring& label) {
        Xf before = xf_;
        ApplyXf(x);
        PushUndo(label, [this, before] { ApplyXf(before); }, [this, x] { ApplyXf(x); });
        RebuildPanel();
    }
    void ApplyXf(const Xf& x) {
        xf_ = x;
        if (orig_->anim) {
            RefreshPose();   // the transform rides on top of the skinned pose
            cur_->ComputeBounds();
            measuredPose_ = true;
        } else {
            cur_ = xf_.Identity() ? orig_ : Apply(*orig_, xf_);
            std::wstring e;
            if (r_ && !r_->Upload(*cur_, e, true)) Note(L"GPU upload failed: " + e, true);
        }
        frameDirty_ = true;
        RebuildPanel();
        Invalidate();
    }
    void Op(const Xf& op, const std::wstring& label) { if (cur_) SetXf(xf_.Then(op), label); }
    void Center() {
        if (!cur_) return;
        Op(Xf::Move(-(cur_->bmin[0] + cur_->bmax[0]) / 2, -(cur_->bmin[1] + cur_->bmax[1]) / 2, -(cur_->bmin[2] + cur_->bmax[2]) / 2), L"Centre");
    }
    void Ground() {
        if (!cur_) return;
        Op(Xf::Move(-(cur_->bmin[0] + cur_->bmax[0]) / 2, -cur_->bmin[1], -(cur_->bmin[2] + cur_->bmax[2]) / 2), L"Place on ground");
    }

    // ------------------------------------------------------------------ view
    D2D1_RECT_F ViewRect() const {
        D2D1_SIZE_F sz = CanvasSize();
        return D2D1::RectF(0, 0, sz.width, std::max(1.f, sz.height - (Animated() ? kTimelineH : 0.f)));
    }
    void FitView() {
        if (!cur_) return;
        cam_ = Cam{};
        // Animated: frame the whole motion (loader bounds of clip 0), static: the model.
        const float* mn = orig_->anim ? orig_->fmin : cur_->fmin;
        const float* mx = orig_->anim ? orig_->fmax : cur_->fmax;
        float fmn[3], fmx[3];
        std::memcpy(fmn, mn, sizeof fmn);
        std::memcpy(fmx, mx, sizeof fmx);
        if (orig_->anim && !xf_.Identity()) { std::memcpy(fmn, cur_->fmin, sizeof fmn); std::memcpy(fmx, cur_->fmax, sizeof fmx); }
        cam_.target = Vec3((fmn[0] + fmx[0]) / 2, (fmn[1] + fmx[1]) / 2, (fmn[2] + fmx[2]) / 2);
        D2D1_RECT_F v = ViewRect();
        cam_.dist = FitBounds(cam_, fmn, fmx, std::max(v.right, 1.f) / std::max(v.bottom, 1.f));
        std::memcpy(frameMin_, fmn, sizeof frameMin_);
        std::memcpy(frameMax_, fmx, sizeof frameMax_);
        frameDirty_ = true;
        Invalidate();
    }
    FrameCB Frame(int w, int h) const {
        return StudioFrame(cam_, frameMin_, frameMax_, GetTheme().dark, w, h);
    }

    std::wstring PanelTitle() override { return L"3D model"; }
    void BuildPanel(Panel& p) override {
        if (!loaded_ || failed_ || !cur_) return;
        if (Animated()) {
            p.Section(L"Animation");
            if (A().clips.size() > 1) {
                std::vector<std::wstring> names;
                for (auto& c : A().clips) names.push_back(c.name);
                p.Dropdown(L"Clip", names, clip_, [this](int i) { SelectClip(i); });
            }
            int n = Frames();
            p.Numbers({{L"In", double(in_ + 1), 1, double(n), 0, L"", [this](double v) { SetRange(int(v) - 1, out_); }},
                       {L"Out", double(out_ + 1), 1, double(n), 0, L"", [this](double v) { SetRange(in_, int(v) - 1); }}});
            p.Buttons({{0, L"Set in", [this] { SetRange(FrameAt(time_), std::max(out_, FrameAt(time_))); }, false, true, L"In point = current frame"},
                       {0, L"Set out", [this] { SetRange(std::min(in_, FrameAt(time_)), FrameAt(time_)); }, false, true, L"Out point = current frame"},
                       {0, L"Full", [this] { SetRange(0, Frames() - 1); }, false, true, L"Whole clip"}});
            p.Buttons({{playing_ ? ui::Icon::Pause : ui::Icon::Play, playing_ ? L"Pause" : L"Play", [this] { SetPlaying(!playing_); }}});
            p.Toggle(L"Loop the range", loopRange_, [this](bool on) { loopRange_ = on; });
            p.Label(Format(L"%d of %d frames · %s · %.2f s", out_ - in_ + 1, n, Format(L"%.4g fps", A().fps).c_str(),
                           float(out_ - in_ + 1) / A().fps) +
                    (poseOnly_ ? L"\nSave a still image or static model of the current frame." :
                                 L"\nMP4, GIF, PNG and GLB use this range. Other formats save the current pose."));
        }
        CapturePanel(p);
        ExportReviewPanel(p);
        SizePanel(p);
        p.Section(L"Rotate 90°");
        p.Buttons({{0, L"X −", [this] { Op(Xf::Rot(0, -1), L"Rotate X"); }}, {0, L"X +", [this] { Op(Xf::Rot(0, 1), L"Rotate X"); }},
                   {0, L"Y −", [this] { Op(Xf::Rot(1, -1), L"Rotate Y"); }}, {0, L"Y +", [this] { Op(Xf::Rot(1, 1), L"Rotate Y"); }}});
        p.Buttons({{0, L"Z −", [this] { Op(Xf::Rot(2, -1), L"Rotate Z"); }}, {0, L"Z +", [this] { Op(Xf::Rot(2, 1), L"Rotate Z"); }}});
        p.Buttons({{0, L"Z-up → Y-up", [this] { Op(Xf::Rot(0, -1), L"Z-up to Y-up"); }, false, true, L"Models from CAD / 3D printing are often Z-up"}});
        p.Section(L"Mirror");
        p.Buttons({{0, L"X", [this] { Op(Xf::Mirror(0), L"Mirror X"); }}, {0, L"Y", [this] { Op(Xf::Mirror(1), L"Mirror Y"); }},
                   {0, L"Z", [this] { Op(Xf::Mirror(2), L"Mirror Z"); }}});
        p.Section(L"Position");
        p.Buttons({{0, L"Centre", [this] { Center(); }}, {0, L"On the ground", [this] { Ground(); }}});
        p.Section(L"Scale");
        p.Buttons({{0, L"× 0.001", [this] { Resize(sizeScale_ * .001); }, false, true, L"Divide coordinates by 1,000"},
                   {0, L"× 1,000", [this] { Resize(sizeScale_ * 1000); }},
                   {0, L"× 25.4", [this] { Resize(sizeScale_ * 25.4); }}});
        p.Buttons({{0, L"× 0.5", [this] { Resize(sizeScale_ * .5); }}, {0, L"× 2", [this] { Resize(sizeScale_ * 2); }},
                   {0, L"× 10", [this] { Resize(sizeScale_ * 10); }}, {0, L"× 0.1", [this] { Resize(sizeScale_ * .1); }}});
        p.Buttons({{ui::Icon::Undo, L"Reset all", [this] { ResetTransforms(); }, false, !xf_.Identity() || sizeScale_ != 1}});
        p.Section(L"View");
        p.Toggle(L"Wireframe", opts_.wireframe, [this](bool on) { opts_.wireframe = on; frameDirty_ = true; Invalidate(); });
        p.Toggle(L"Grid", opts_.grid, [this](bool on) { opts_.grid = on; frameDirty_ = true; Invalidate(); });
        p.Buttons({{ui::Icon::FitPage, L"Fit", [this] { FitView(); }}});
        if (!orig_->anim || measuredPose_)
            p.Label(Format(L"Size %.6g × %.6g × %.6g (%s)", Measurement(0), Measurement(1), Measurement(2),
                           displayUnit_ ? units[displayUnit_].symbol : L"file units"));
        p.Label(Format(L"%llu triangles · %zu vertices · %zu materials", (unsigned long long)cur_->TriangleCount(),
                       cur_->VertexCount(), cur_->materials.size()));
        p.Label(L"Drag to orbit, right-drag to pan, wheel to zoom, double-click to fit. Save as converts to GLB, glTF, OBJ, STL, "
                L"PLY or a PNG snapshot. OBJ also writes a material (.mtl) file and may write texture images alongside it. "
                L"Use a fresh folder for OBJ exports. STL stores geometry only.");
    }

    // ------------------------------------------------------------------ canvas
    struct TlLayout { D2D1_RECT_F bar, play, track, text; };
    TlLayout Timeline() const {
        D2D1_SIZE_F sz = CanvasSize();
        TlLayout l;
        l.bar = D2D1::RectF(ui::Tok::S2, sz.height - kTimelineH + ui::Tok::S1, sz.width - ui::Tok::S2, sz.height - ui::Tok::S1);
        float cy = (l.bar.top + l.bar.bottom) / 2;
        l.play = D2D1::RectF(l.bar.left + ui::Tok::PillPad, cy - ui::Tok::Btn / 2, l.bar.left + ui::Tok::PillPad + ui::Tok::Btn, cy + ui::Tok::Btn / 2);
        l.text = D2D1::RectF(l.bar.right - ui::Tok::PillPad - 150, cy - 10, l.bar.right - ui::Tok::PillPad, cy + 10);
        l.track = D2D1::RectF(l.play.right + ui::Tok::GroupGap + 6, cy - 14, l.text.left - ui::Tok::GroupGap - 6, cy + 14);
        return l;
    }
    float XOfFrame(const TlLayout& l, float f) const {
        int n = std::max(1, Frames() - 1);
        return l.track.left + (l.track.right - l.track.left) * f / float(n);
    }
    int FrameOfX(const TlLayout& l, float x) const {
        int n = std::max(1, Frames() - 1);
        return std::clamp(int(std::round((x - l.track.left) / std::max(1.f, l.track.right - l.track.left) * n)), 0, Frames() - 1);
    }

    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!loaded_) return;
        const Theme& th = GetTheme();
        ui::Painter p(dc, th, DWrite());
        if (failed_ || !r_ || !cur_) {
            p.Text(L"This model couldn't be opened", D2D1::RectF(0, rc.bottom / 2 - 12, rc.right, rc.bottom / 2 + 12), 14.f, th.textDim, 1);
            return;
        }
        if (playing_ && Animated()) {
            double now = NowMs();
            float dt = float(std::clamp(now - lastTick_, 0.0, 100.0)) / 1000.f;
            lastTick_ = now;
            float t = time_ + dt;
            float tIn = TimeOf(in_), tOut = TimeOf(out_);
            if (t > tOut) {
                if (loopRange_ && tOut > tIn) t = tIn + std::fmod(t - tIn, tOut - tIn + 1.f / A().fps);
                else { t = tOut; playing_ = false; }
            }
            if (t > tOut) t = tIn;
            time_ = t;
            RefreshPose();
            if (playing_) RequestAnimationFrame(); else RebuildPanel();
        }
        D2D1_RECT_F view = ViewRect();
        int w = std::max(1, int(view.right * Scale())), h = std::max(1, int(view.bottom * Scale()));
        if (frameDirty_ || !frame_ || w != fw_ || h != fh_) {
            std::vector<uint8_t>& px = framePx_;
            double tf = NowMs();
            if (r_->Snapshot(Frame(w, h), opts_, w, h, px, true) &&
                (!frame_ || w != fw_ || h != fh_ || FAILED(frame_->CopyFromMemory(nullptr, px.data(), UINT(w * 4))))) {
                frame_.Reset();
                D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f * Scale(), 96.f * Scale());
                dc->CreateBitmap(D2D1::SizeU(UINT(w), UINT(h)), px.data(), UINT(w * 4), bp, &frame_);
                fw_ = w;
                fh_ = h;
            }
            frameDirty_ = false;
            costMs_ += NowMs() - tf;
            if (++costN_ == 120) { LogDebug(L"edit.model: %dx%d frame %.1f ms average", w, h, costMs_ / costN_); costN_ = 0; costMs_ = 0; }
        }
        if (frame_) dc->DrawBitmap(frame_.Get(), view);
        if (!Animated()) return;
        // ---- timeline: [play] |---[in====playhead====out]---| frame 12 / 300
        TlLayout l = Timeline();
        p.Card(l.bar, ui::Tok::Radius);
        bPlay_.rect = l.play;
        p.IconButton(bPlay_, playing_ ? ui::Icon::Pause : ui::Icon::Play, ui::Tok::Icon);
        float cy = (l.track.top + l.track.bottom) / 2;
        D2D1_RECT_F rail = D2D1::RectF(l.track.left, cy - 2, l.track.right, cy + 2);
        p.FillRound(rail, 2, ui::WithAlpha(th.text, 0.14f));
        float xi = XOfFrame(l, float(in_)), xo = XOfFrame(l, float(out_));
        p.FillRound(D2D1::RectF(xi, cy - 3, std::max(xi + 2, xo), cy + 3), 3, ui::WithAlpha(th.accent, 0.55f));
        auto handle = [&](float x, bool hot) {
            p.FillRound(D2D1::RectF(x - 3, l.track.top + 2, x + 3, l.track.bottom - 2), 2, hot ? th.accent : ui::Mix(th.accent, th.text, 0.25f));
        };
        handle(xi, drag_ == 3);
        handle(xo, drag_ == 4);
        float xp = XOfFrame(l, float(FrameAt(time_)));
        p.FillRound(D2D1::RectF(xp - 1, l.track.top - 2, xp + 1, l.track.bottom + 2), 1, th.text);
        p.FillRound(D2D1::RectF(xp - 6, l.track.top - 4, xp + 6, l.track.top + 6), 6, th.text);
        p.Text(Format(L"frame %d / %d", FrameAt(time_) + 1, Frames()), l.text, ui::Tok::Caption, th.text, 2);
    }

    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!cur_) return false;
        if (Animated()) {
            TlLayout l = Timeline();
            bool inBar = ui::InRect(l.bar, pt);
            if (bPlay_.Track(msg, inBar ? pt : D2D1::Point2F(-1000, -1000))) { SetPlaying(!playing_); return true; }
            if (msg == WM_LBUTTONDOWN && inBar) {
                if (ui::InRect(D2D1::RectF(l.track.left - 8, l.track.top - 6, l.track.right + 8, l.track.bottom + 6), pt)) {
                    float xi = XOfFrame(l, float(in_)), xo = XOfFrame(l, float(out_));
                    if (std::fabs(pt.x - xi) <= 6 && std::fabs(pt.x - xi) <= std::fabs(pt.x - xo)) drag_ = 3;
                    else if (std::fabs(pt.x - xo) <= 6) drag_ = 4;
                    else { drag_ = 5; playing_ = false; SeekFrame(FrameOfX(l, pt.x)); }
                    rangeAtDrag_[0] = in_;
                    rangeAtDrag_[1] = out_;
                }
                Invalidate();
                return true;
            }
            if (drag_ >= 3) {
                if (msg == WM_MOUSEMOVE) {
                    int f = FrameOfX(l, pt.x);
                    if (drag_ == 3) { in_ = std::min(f, out_); SeekFrame(in_); }
                    else if (drag_ == 4) { out_ = std::max(f, in_); SeekFrame(out_); }
                    else SeekFrame(f);
                    Invalidate();
                    return true;
                }
                if (msg == WM_LBUTTONUP) {
                    if (drag_ != 5 && (rangeAtDrag_[0] != in_ || rangeAtDrag_[1] != out_)) {
                        int ni = in_, no = out_;
                        in_ = rangeAtDrag_[0];
                        out_ = rangeAtDrag_[1];
                        SetRange(ni, no);
                    }
                    drag_ = 0;
                    RebuildPanel();
                    Invalidate();
                    return true;
                }
            }
            if (inBar && (msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP)) { Invalidate(); return true; }
        }
        switch (msg) {
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
            drag_ = msg == WM_LBUTTONDOWN && !(wp & MK_SHIFT) ? 1 : 2;
            last_ = pt;
            return true;
        case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
            drag_ = 0;
            return true;
        case WM_LBUTTONDBLCLK:
            FitView();
            return true;
        case WM_MOUSEMOVE: {
            if (drag_ != 1 && drag_ != 2) return false;
            float dx = pt.x - last_.x, dy = pt.y - last_.y;
            last_ = pt;
            if (drag_ == 1) {
                cam_.yaw -= dx * 0.008f;
                cam_.pitch = std::clamp(cam_.pitch + dy * 0.008f, -1.55f, 1.55f);
            } else {
                Basis b = MakeBasis(cam_);
                float k = 2.f * cam_.dist * std::tan(kFovY / 2) / std::max(ViewRect().bottom, 1.f);
                cam_.target = cam_.target + b.r * (-dx * k) + b.u * (dy * k);
            }
            frameDirty_ = true;
            Invalidate();
            return true;
        }
        case WM_MOUSEWHEEL: {
            float notches = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
            cam_.dist *= std::pow(0.85f, notches);
            frameDirty_ = true;
            Invalidate();
            return true;
        }
        }
        return false;
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!Animated()) return false;
        if (keys::Is(L"model.anim_play", vk, ctrl, shift)) { SetPlaying(!playing_); return true; }
        if (keys::Is(L"model.anim_prev_frame", vk, ctrl, shift)) { playing_ = false; SeekFrame(FrameAt(time_) - 1); RebuildPanel(); return true; }
        if (keys::Is(L"model.anim_next_frame", vk, ctrl, shift)) { playing_ = false; SeekFrame(FrameAt(time_) + 1); RebuildPanel(); return true; }
        return false;
    }
    void OnDeviceLost() override { frame_.Reset(); frameDirty_ = true; }
    void OnThemeChanged() override {
        frameDirty_ = true;
        if (reviewing_ && loaded_) RebuildPanel();
    }
    void OnCanvasResize(D2D1_SIZE_F) override {
        frameDirty_ = true;
        if (reviewing_ && loaded_) RebuildPanel();
    }
    std::wstring StatusText() override {
        if (!cur_) return {};
        std::wstring s = Format(L"%s  ·  %llu triangles", cur_->format.c_str(), (unsigned long long)cur_->TriangleCount());
        if (Animated()) s += Format(L"  ·  frames %d–%d of %d", in_ + 1, out_ + 1, Frames());
        if (!xf_.Identity()) s += L"  ·  transformed";
        if (sizeScale_ != 1.) s += Format(L"  ·  Scale × %.6g", sizeScale_);
        return s;
    }

    // ------------------------------------------------------------------ saving
    std::vector<int> fmts_;   // SaveFormats index -> Fmt
    std::vector<SaveFormat> SaveFormats() override {
        std::vector<std::wstring> video = {L"1280 × 720", L"1920 × 1080", L"3840 × 2160", L"Same as the view"};
        std::vector<std::wstring> gif = {L"480 × 270", L"640 × 360", L"960 × 540", L"Same as the view"};
        std::vector<SaveFormat> f;
        fmts_.clear();
        auto add = [&](int id, SaveFormat s) { fmts_.push_back(id); f.push_back(std::move(s)); };
        if (Animated() && !poseOnly_) {
            add(kGlbAnim, {L"GLB with the animation (frames in–out)", L"glb"});
            add(kMp4, {L"MP4 video, H.264 (frames in–out)", L"mp4", L"Size", video, movieSize_});
            add(kGif, {L"GIF animation (frames in–out)", L"gif", L"Size", gif, 1});
            add(kPngSeq, {L"PNG sequence (first frame, then _0002.png …)", L"png", L"Size", video, movieSize_});
            add(kGltf, {L"glTF (embedded), pose at the current frame", L"gltf"});
            add(kObj, {L"Wavefront OBJ (+ MTL), pose at the current frame", L"obj"});
            add(kStl, {L"STL (binary), pose at the current frame", L"stl"});
            add(kPly, {L"PLY (binary), pose at the current frame", L"ply"});
            return f;
        }
        add(kGlb, {L"glTF binary (GLB)", L"glb"});
        add(kGltf, {L"glTF (embedded)", L"gltf"});
        add(kObj, {L"Wavefront OBJ (+ MTL)", L"obj"});
        add(kStl, {L"STL (binary)", L"stl"});
        add(kPly, {L"PLY (binary)", L"ply"});
        add(kPng, {L"PNG snapshot of the view", L"png"});
        return f;
    }
    int FormatForExt(const std::wstring& ext) override {
        if (failed_) return -1;
        SaveFormats();
        static const struct { const wchar_t* e; int id; } m[] = {{L"glb", kGlbAnim}, {L"glb", kGlb}, {L"gltf", kGltf}, {L"obj", kObj},
                                                                  {L"stl", kStl}, {L"ply", kPly}};
        for (auto& x : m) {
            if (ext != x.e) continue;
            for (size_t i = 0; i < fmts_.size(); ++i) if (fmts_[i] == x.id) return int(i);
        }
        return -1;   // FBX / 3MF can't be written: Save becomes Save as
    }
    std::wstring SuggestedSaveName() override {
        std::wstring n = FileName();
        std::wstring stem = n.substr(0, n.find_last_of(L'.'));
        if (Animated() && poseOnly_) return stem + Format(L" (pose %d).glb", FrameAt(time_) + 1);
        if (Animated()) return stem + Format(L" (frames %d-%d).glb", in_ + 1, out_ + 1);
        return stem + (FormatForExt(Ext()) >= 0 ? L" (edited)." + Ext() : L".glb");
    }

    // Offscreen render of frames [in, out] on the worker with a private device; each frame goes to emit().
    using EmitFn = std::function<bool(const std::vector<uint8_t>& bgra, int frame, std::wstring& err)>;
    struct RenderJob {
        std::shared_ptr<Scene> scene;
        Xf xf;
        Cam cam;
        float fmin[3], fmax[3];
        RenderOpts opts;
        bool dark, transparent;
        int clip, in, out, w, h;
        float fps;
    };
    static bool RenderRange(const RenderJob& rj, IWICImagingFactory* wic, Job& job, std::wstring& err, const EmitFn& emit) {
        Renderer r;
        if (!UploadOutput(r, *rj.scene, wic, job, err)) return false;
        const Anim& a = *rj.scene->anim;
        std::vector<float> pos = rj.scene->pos;
        std::vector<int16_t> nrm = rj.scene->nrm;
        PoseState pose;
        std::vector<uint8_t> bgra;
        FrameCB fr = StudioFrame(rj.cam, rj.fmin, rj.fmax, rj.dark, rj.w, rj.h);
        int n = rj.out - rj.in + 1;
        for (int f = rj.in; f <= rj.out; ++f) {
            if (job.Cancelled()) { err = L"cancelled"; return false; }
            job.Progress(0.05f + 0.9f * float(f - rj.in) / float(n), Format(L"Frame %d of %d", f - rj.in + 1, n));
            EvalPose(a, rj.clip, a.clips[size_t(rj.clip)].start + float(f) / a.fps, pose);
            ApplyPose(a, pose, pos.data(), nrm.empty() ? nullptr : nrm.data(), true);
            if (!rj.xf.Identity()) XfArrays(rj.xf, pos.data(), nrm.empty() ? nullptr : nrm.data(), pos.size() / 3);
            if (!r.UpdatePose(pos.data(), nrm.empty() ? nullptr : nrm.data(), pos.size() / 3)) {
                err = L"Cannot upload the animated pose."; return false;
            }
            if (!CaptureFrame(r, fr, rj.opts, rj.w, rj.h, rj.transparent, bgra, job, err)) return false;
            if (!emit(bgra, f, err)) return false;
        }
        r.Release();
        return true;
    }

    // A picture or a film of the model isn't the model: it is still being edited.
    bool RetainSourceAfterCopy(const SaveRequest& r) const override {
        const int f = r.format >= 0 && size_t(r.format) < fmts_.size() ? fmts_[size_t(r.format)] : -1;
        return f == kPng || f == kPngSeq || f == kGif || f == kMp4;
    }
    void OnCopied(const SaveRequest& r) override { ShowResult(r); }
    SaveWork PrepareSave(const SaveRequest& req, std::wstring& err) override {
        if (!cur_ || failed_) { err = L"nothing to save"; return {}; }
        SaveFormats();
        int fmt = req.format >= 0 && req.format < (int)fmts_.size() ? fmts_[size_t(req.format)] : -1;
        std::wstring finalPath = req.path;
        if (playing_) SetPlaying(false); // pin cur_ throughout the worker's pose read
        if (Animated() && fmt != kGlbAnim && req.overwrite) {
            err = L"Use Save a copy for a static pose to preserve the animation."; return {};
        }
        if (!ReviewOutput(fmt, finalPath, err)) return {};
        if (fmt == kPng || fmt == kPngSeq || fmt == kGif || fmt == kMp4) {
            if (fmt == kPngSeq && out_ - in_ > 1024) {
                err = L"Choose up to 1,025 frames per PNG sequence or export a video."; return {};
            }
            auto text = CaptureText(fmt, req.option);
            if (fmt == kPngSeq) text += L"\nThe first frame uses the chosen filename. Subsequent frames start at _0002.png. Existing companions stop the export.";
            if (Ask(L"Review rendered output", text, {L"&Export"}, L"", nullptr, 0) < 0) {
                err = L"Export cancelled."; return {};
            }
        }
        if (fmt == kPng) return CaptureStill();
        if (fmt == kGlbAnim) {
            auto s = orig_;
            Xf x = xf_.Then(Xf::Scale(ExportScale(true)));
            int clip = clip_, f0 = in_, f1 = out_;
            return [s, x, clip, f0, f1, slots = slots_](const std::wstring& tmp, Job& j, std::wstring& e) { return WriteAnimatedGlb(*s, slots, x, clip, f0, f1, tmp, j, e); };
        }
        if (fmt == kMp4 || fmt == kGif || fmt == kPngSeq) {
            RenderJob rj;
            rj.scene = orig_;
            rj.xf = xf_;
            rj.cam = cam_;
            std::memcpy(rj.fmin, frameMin_, sizeof rj.fmin);
            std::memcpy(rj.fmax, frameMax_, sizeof rj.fmax);
            rj.opts = opts_;
            rj.dark = DarkOutput();
            rj.transparent = background_ == 3 && fmt == kPngSeq;
            rj.clip = clip_;
            rj.in = in_;
            rj.out = out_;
            rj.fps = A().fps;
            auto size = RangeSize(fmt, req.option);
            rj.w = size.w;
            rj.h = size.h;
            IWICImagingFactory* wic = WIC();
            if (fmt == kPngSeq) {
                return [rj, wic, finalPath](const std::wstring& tmp, Job& j, std::wstring& e) {
                    std::wstring name = NameOf(finalPath);
                    std::wstring stem = name.substr(0, name.find_last_of(L'.'));
                    std::vector<std::wstring> outputs{tmp};
                    for (int i = 2; i <= rj.out - rj.in + 1; ++i) {
                        if (j.Cancelled()) return false;
                        auto path = j.StageCompanion(stem + Format(L"_%04d.png", i), e);
                        if (path.empty()) return false;
                        outputs.push_back(std::move(path));
                    }
                    return RenderRange(rj, wic, j, e, [&](const std::vector<uint8_t>& px, int f, std::wstring& er) {
                        return !j.Cancelled() && WritePng(wic, px, rj.w, rj.h, outputs[size_t(f - rj.in)], er);
                    });
                };
            }
            std::wstring ffmpeg = FindTool(L"ffmpeg.exe");
            if (ffmpeg.empty()) { err = MissingDepText(Dep::Ffmpeg); return {}; }
            bool gif = fmt == kGif;
            return [rj, wic, ffmpeg, gif](const std::wstring& tmp, Job& j, std::wstring& e) {
                std::wstring log = tmp + L".log";
                std::wstring in = Format(L"-hide_banner -loglevel error -y -f rawvideo -pix_fmt bgra -s %dx%d -r %.6g -i - ", rj.w, rj.h, rj.fps);
                std::vector<std::wstring> tries;
                if (gif) {
                    tries.push_back(in + L"-filter_complex \"[0:v]split[a][b];[a]palettegen=stats_mode=diff[p];[b][p]paletteuse=dither=bayer:bayer_scale=3\" "
                                         L"-loop 0 -f gif \"" + tmp + L"\"");
                } else {
                    tries.push_back(in + L"-c:v libx264 -preset medium -crf 18 -pix_fmt yuv420p -movflags +faststart -f mp4 \"" + tmp + L"\"");
                    tries.push_back(in + L"-c:v h264_mf -b:v 12M -pix_fmt nv12 -movflags +faststart -f mp4 \"" + tmp + L"\"");   // no libx264
                }
                // Frames go straight into the pipe (no frame cache in memory); if the encoder fails (an ffmpeg build
                // without libx264), the range is rendered again for the next encoder.
                for (size_t t = 0; t < tries.size(); ++t) {
                    FfmpegPipe pipe;
                    if (j.Cancelled()) { DeleteFileW(log.c_str()); return false; }
                    if (!pipe.Start(ffmpeg, tries[t], log, j)) { DeleteFileW(log.c_str()); e = L"couldn't start ffmpeg"; return false; }
                    bool ok = RenderRange(rj, wic, j, e, [&](const std::vector<uint8_t>& px, int, std::wstring& er) {
                        if (!j.Cancelled() && pipe.Write(px.data(), px.size())) return true;
                        er = L"ffmpeg stopped";
                        return false;
                    });
                    if (j.Cancelled()) { pipe.Abort(); DeleteFileW(log.c_str()); return false; }
                    int code = pipe.Finish();
                    if (j.Cancelled()) { DeleteFileW(log.c_str()); return false; }
                    if (ok && code == 0) { DeleteFileW(log.c_str()); return true; }
                    std::string msg = ReadSmallText(log);
                    Log(L"edit.model: ffmpeg export failed (%d): %s", code, Utf8ToWide(msg.c_str()).c_str());
                    e = L"ffmpeg failed: " + Utf8ToWide(msg.c_str());
                    while (!e.empty() && (e.back() == L'\n' || e.back() == L'\r')) e.pop_back();
                }
                DeleteFileW(log.c_str());
                return false;
            };
        }
        auto s = cur_;
        double scale = ExportScale(fmt == kGlb || fmt == kGltf);
        return [s, fmt, scale, finalPath, slots = slots_](const std::wstring& tmp, Job& j, std::wstring& e) {
            if (scale != 1) {
                for (size_t i = 0; i < s->pos.size(); ++i) {
                    if (!(i & 65535) && j.Cancelled()) return false;
                    auto value = s->pos[i] * scale;
                    if (!std::isfinite(value) || std::abs(value) > 1e30 || (value != 0 && float(value) == 0)) {
                        e = L"Coordinates cannot be represented at this size."; return false;
                    }
                }
            }
            j.Progress(0.1f, L"Writing");
            switch (fmt) {
            case kGlb: return WriteGltf(*s, scale, tmp, true, slots, j, e);
            case kGltf: return WriteGltf(*s, scale, tmp, false, slots, j, e);
            case kObj: return WriteObj(*s, scale, tmp, ObjFiles(*s, slots, finalPath), slots, j, e);
            case kStl: return WriteStl(*s, scale, tmp, e);
            case kPly: return WritePly(*s, scale, tmp, e);
            }
            e = L"unknown format";
            return false;
        };
    }
    void OnClose() override {
        playing_ = false;
        frame_.Reset();
        cur_.reset();
        orig_.reset();
        pose_ = PoseState{};
        if (r_) r_->Release();
        r_.reset();
        History().Clear();
    }

    std::wstring TestCommand(const std::wstring& cmd) override {
        if (cmd == L"rotx") { Op(Xf::Rot(0, 1), L"Rotate X"); return Info(); }
        if (cmd == L"roty") { Op(Xf::Rot(1, 1), L"Rotate Y"); return Info(); }
        if (cmd == L"zup") { Op(Xf::Rot(0, -1), L"Z-up to Y-up"); return Info(); }
        if (cmd == L"mirrorx") { Op(Xf::Mirror(0), L"Mirror X"); return Info(); }
        if (cmd == L"scale1000") { Resize(sizeScale_ * 1000); return Info(); }
        if (cmd == L"dimensions") return DimensionInfo();
        if (cmd == L"capture") return CaptureText(Animated() && !poseOnly_ ? kPngSeq : kPng, movieSize_);
        if (cmd == L"manifest") return Manifest(reviewFormat_, FileName());
        if (cmd.starts_with(L"relink ") && TestMode()) { Relink(cmd.substr(7)); return L"Relinking"; }
        if (cmd == L"center") { Center(); return Info(); }
        if (cmd == L"ground") { Ground(); return Info(); }
        if (cmd == L"info") return Info();
        if (cmd == L"play") { SetPlaying(true); return Info(); }
        if (cmd == L"pause") { SetPlaying(false); return Info(); }
        auto num = [&](const wchar_t* prefix, int& v) {
            size_t n = wcslen(prefix);
            if (cmd.compare(0, n, prefix) != 0) return false;
            v = _wtoi(cmd.c_str() + n);
            return true;
        };
        int v = 0;
        if (num(L"frame:", v)) { playing_ = false; SeekFrame(v - 1); RebuildPanel(); return Info(); }
        if (num(L"in:", v)) { SetRange(v - 1, std::max(out_, v - 1)); return Info(); }
        if (num(L"out:", v)) { SetRange(std::min(in_, v - 1), v - 1); return Info(); }
        if (num(L"clip:", v)) { SelectClip(v - 1); return Info(); }
        return L"unknown command " + cmd;
    }
    std::wstring Info() {
        if (!cur_) return L"not loaded";
        std::wstring s = Format(L"%zu verts %llu tris, bounds (%.4g %.4g %.4g)-(%.4g %.4g %.4g), det %.3g", cur_->VertexCount(),
                                (unsigned long long)cur_->TriangleCount(), cur_->bmin[0] * sizeScale_, cur_->bmin[1] * sizeScale_,
                                cur_->bmin[2] * sizeScale_, cur_->bmax[0] * sizeScale_, cur_->bmax[1] * sizeScale_,
                                cur_->bmax[2] * sizeScale_, xf_.Det() * sizeScale_ * sizeScale_ * sizeScale_);
        if (Animated()) s += Format(L", clip %d/%zu, frame %d/%d, range %d-%d, %s", clip_ + 1, A().clips.size(), FrameAt(time_) + 1, Frames(),
                                    in_ + 1, out_ + 1, playing_ ? L"playing" : L"paused");
        return s;
    }

private:
    std::shared_ptr<Scene> orig_, cur_;
    std::shared_ptr<Renderer> r_;
    Xf xf_;
    Cam cam_;
    float frameMin_[3] = {-1, -1, -1}, frameMax_[3] = {1, 1, 1};
    RenderOpts opts_;
    ComPtr<ID2D1Bitmap1> frame_;   // canvas picture, reused frame to frame
    std::vector<uint8_t> framePx_;
    double costMs_ = 0;
    int costN_ = 0;
    int fw_ = 0, fh_ = 0, drag_ = 0;   // drag: 1 orbit, 2 pan, 3 in handle, 4 out handle, 5 playhead
    D2D1_POINT_2F last_{};
    bool loaded_ = false, failed_ = false, frameDirty_ = true;
    // animation
    PoseState pose_;
    int clip_ = 0, in_ = 0, out_ = 0, rangeAtDrag_[2] = {0, 0};
    float time_ = 0;
    bool playing_ = false, loopRange_ = true;
    double lastTick_ = 0;
    ui::Button bPlay_;
};

bool MatchModel(const FileInfo& f) {
    if (f.isDir) return false;
    static const wchar_t* e[] = {L"gltf", L"glb", L"fbx", L"obj", L"stl", L"ply", L"3mf"};
    for (auto* x : e) if (f.ext == x) return true;
    return false;
}

} // namespace

void RegisterModelEditor() {
    RegisterEditor({L"edit.model", L"3D models", L"gltf glb fbx obj stl ply 3mf",
                    L"3D models: rotate 90° about X / Y / Z, Z-up to Y-up, mirror, resize with linked dimensions and units, centre, "
                    L"place on the ground; convert to GLB, glTF, OBJ (+ MTL and textures), STL or PLY, or save a PNG snapshot. "
                    L"Animated FBX / glTF: pick a clip and a frame range (in / out), play or loop it, export it as MP4, GIF, a PNG "
                    L"sequence or GLB with the trimmed animation, or save the pose at the current frame as a static mesh. "
                    L"FBX and 3MF are read-only (saved as one of those formats).",
                    MatchModel, [](const EditorContext& c) { return Launch(std::make_unique<ModelEditor>(), c); }});
}

} // namespace glimpse::edit

#else
namespace glimpse::edit { void RegisterModelEditor() {} }   // needs the model module
#endif
