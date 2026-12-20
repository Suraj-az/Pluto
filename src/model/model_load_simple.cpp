// Pluto "model" module - STL (ascii + binary) and PLY (ascii + binary LE/BE) loaders.
//
// STL is triangle soup: we keep it unindexed (positions only, 12 bytes per corner) and let the pixel
// shader shade each facet flat from derivatives - no welding, no normal generation, so a 1M-triangle
// file is a straight copy out of the memory-mapped file. STL is Z-up by convention (CAD / printing),
// converted to our Y-up.
#include "model/model_common.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::model {

namespace {
inline void ZupToYup(float* p) {   // (x, y, z) Z-up -> (x, z, -y) Y-up
    float y = p[1];
    p[1] = p[2];
    p[2] = -y;
}
} // namespace

// =============================================================== STL
bool LoadStl(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile f;
    if (!f.Open(path)) { err = L"cannot read the file"; return false; }
    const uint8_t* d = f.Data();
    size_t n = f.Size();
    bool binary = false;
    uint32_t tris = 0;
    if (n >= 84) {
        std::memcpy(&tris, d + 80, 4);
        if (uint64_t(84) + uint64_t(tris) * 50 == n) binary = true;
    }
    if (!binary) {
        // ASCII if it starts with "solid" and has a facet soon; else binary with a bad count/trailer.
        size_t probe = std::min<size_t>(n, 4096);
        bool hasSolid = n >= 5 && std::memcmp(d, "solid", 5) == 0;
        bool hasFacet = false;
        for (size_t i = 0; i + 5 <= probe; ++i)
            if (std::memcmp(d + i, "facet", 5) == 0) { hasFacet = true; break; }
        if (!(hasSolid && hasFacet)) {
            if (n < 84) { err = L"not an STL file"; return false; }
            binary = true;
            tris = uint32_t(std::min<uint64_t>(tris, (n - 84) / 50));
        }
    }
    s.meshes = 1;
    if (binary) {
        s.format = L"STL (binary)";
        if (tris == 0) { err = L"empty STL"; return false; }
        s.pos.resize(size_t(tris) * 9);
        float* out = s.pos.data();
        const uint8_t* t = d + 84;
        // Materialise Magics colours: "COLOR=" + RGBA in the header is the default; a facet's 15-bit colour (R in the
        // low bits) is used when its top bit is clear.
        bool colors = false;
        uint32_t defColor = 0xFFCCCCCCu;
        for (size_t i = 0; i + 10 <= 80; ++i)
            if (std::memcmp(d + i, "COLOR=", 6) == 0) { colors = true; std::memcpy(&defColor, d + i + 6, 4); defColor |= 0xFF000000u; break; }
        if (colors) s.col.resize(size_t(tris) * 3);
        for (uint32_t i = 0; i < tris; ++i, t += 50, out += 9) {
            std::memcpy(out, t + 12, 36);   // skip the facet normal (often zero or wrong)
            ZupToYup(out); ZupToYup(out + 3); ZupToYup(out + 6);
            if (colors) {
                uint16_t c = uint16_t(t[48] | (t[49] << 8));
                uint32_t rgba = c & 0x8000 ? defColor : PackColor((c & 31) / 31.f, ((c >> 5) & 31) / 31.f, ((c >> 10) & 31) / 31.f, 1.f);
                for (int k = 0; k < 3; ++k) s.col[size_t(i) * 3 + k] = rgba;
            }
            if ((i & 0xFFFF) == 0) {
                if (ctx.Cancelled()) { err = L"cancelled"; return false; }
                ctx.Progress(float(i) / tris);
            }
        }
    } else {
        s.format = L"STL (ASCII)";
        const char* p = reinterpret_cast<const char*>(d);
        const char* end = p + n;
        s.pos.reserve(std::min<size_t>(n / 40 * 3, size_t(1) << 28));
        size_t count = 0;
        while (p < end) {
            const char* v = static_cast<const char*>(std::memchr(p, 'v', size_t(end - p)));
            if (!v) break;
            if (end - v >= 6 && std::memcmp(v, "vertex", 6) == 0) {
                p = v + 6;
                float xyz[3];
                for (float& c : xyz) p = ParseFloat(p, end, c);
                ZupToYup(xyz);
                s.pos.insert(s.pos.end(), xyz, xyz + 3);
                if ((++count & 0x3FFFF) == 0) {
                    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
                    ctx.Progress(float(p - reinterpret_cast<const char*>(d)) / float(n));
                }
            } else {
                p = v + 1;
            }
        }
        s.pos.resize(s.pos.size() / 9 * 9);
        if (s.pos.empty()) { err = L"no facets in the ASCII STL"; return false; }
    }
    Draw dr;
    dr.first = 0;
    dr.count = uint32_t(s.pos.size() / 3);
    s.draws.push_back(dr);
    return true;
}

// =============================================================== PLY
namespace {
enum class PT : uint8_t { None, I8, U8, I16, U16, I32, U32, F32, F64 };

PT ParseType(const std::string& t) {
    if (t == "char" || t == "int8") return PT::I8;
    if (t == "uchar" || t == "uint8") return PT::U8;
    if (t == "short" || t == "int16") return PT::I16;
    if (t == "ushort" || t == "uint16") return PT::U16;
    if (t == "int" || t == "int32") return PT::I32;
    if (t == "uint" || t == "uint32") return PT::U32;
    if (t == "float" || t == "float32") return PT::F32;
    if (t == "double" || t == "float64") return PT::F64;
    return PT::None;
}
int TypeSize(PT t) {
    switch (t) {
    case PT::I8: case PT::U8: return 1;
    case PT::I16: case PT::U16: return 2;
    case PT::I32: case PT::U32: case PT::F32: return 4;
    case PT::F64: return 8;
    default: return 0;
    }
}

struct Prop {
    std::string name;
    PT type = PT::None, countType = PT::None;
    bool list = false;
};
struct Element {
    std::string name;
    uint64_t count = 0;
    std::vector<Prop> props;
};

struct PlyReader {
    const uint8_t* p;
    const uint8_t* end;
    int mode;   // 0 ascii, 1 LE, 2 BE
    bool bad = false;

    double Bin(PT t) {
        int sz = TypeSize(t);
        if (end - p < sz) { bad = true; p = end; return 0; }
        uint8_t b[8];
        std::memcpy(b, p, size_t(sz));
        p += sz;
        if (mode == 2) std::reverse(b, b + sz);
        switch (t) {
        case PT::I8: return double(int8_t(b[0]));
        case PT::U8: return double(b[0]);
        case PT::I16: { int16_t v; std::memcpy(&v, b, 2); return v; }
        case PT::U16: { uint16_t v; std::memcpy(&v, b, 2); return v; }
        case PT::I32: { int32_t v; std::memcpy(&v, b, 4); return v; }
        case PT::U32: { uint32_t v; std::memcpy(&v, b, 4); return v; }
        case PT::F32: { float v; std::memcpy(&v, b, 4); return v; }
        case PT::F64: { double v; std::memcpy(&v, b, 8); return v; }
        default: return 0;
        }
    }
    double Ascii() {
        const char* c = reinterpret_cast<const char*>(p);
        const char* e = reinterpret_cast<const char*>(end);
        while (c < e && (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n')) ++c;
        if (c >= e) { bad = true; p = end; return 0; }
        // Integers (indices) exactly; everything else through the float parser.
        const char* q = c;
        bool neg = false;
        if (*q == '-' || *q == '+') { neg = *q == '-'; ++q; }
        int64_t iv = 0;
        const char* digits = q;
        while (q < e && unsigned(*q - '0') < 10) iv = iv * 10 + (*q++ - '0');
        if (q > digits && (q >= e || *q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) {
            p = reinterpret_cast<const uint8_t*>(q);
            return double(neg ? -iv : iv);
        }
        float f;
        c = ParseFloat(c, e, f);
        p = reinterpret_cast<const uint8_t*>(c);
        return f;
    }
    double Read(PT t) { return mode == 0 ? Ascii() : Bin(t); }
};

double ColorScale(PT t) {
    switch (t) {
    case PT::U8: case PT::I8: return 1.0 / 255.0;
    case PT::U16: case PT::I16: return 1.0 / 65535.0;
    case PT::F32: case PT::F64: return 1.0;
    default: return 1.0 / 255.0;
    }
}
} // namespace

bool LoadPly(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile f;
    if (!f.Open(path)) { err = L"cannot read the file"; return false; }
    const uint8_t* d = f.Data();
    size_t n = f.Size();
    if (n < 10 || std::memcmp(d, "ply", 3) != 0) { err = L"not a PLY file"; return false; }
    // ---- header
    size_t hdrEnd = 0;
    for (size_t i = 0; i + 10 <= n && i < (1u << 20); ++i) {
        if (std::memcmp(d + i, "end_header", 10) == 0) {
            size_t j = i + 10;
            while (j < n && d[j] != '\n') ++j;
            hdrEnd = j + 1;
            break;
        }
    }
    if (!hdrEnd) { err = L"PLY header not terminated"; return false; }
    std::string hdr(reinterpret_cast<const char*>(d), hdrEnd);
    std::vector<Element> elems;
    int mode = -1;
    size_t ls = 0;
    while (ls < hdr.size()) {
        size_t le = hdr.find('\n', ls);
        if (le == std::string::npos) le = hdr.size();
        std::string line = hdr.substr(ls, le - ls);
        ls = le + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> tok;
        size_t a = 0;
        while (a < line.size()) {
            while (a < line.size() && (line[a] == ' ' || line[a] == '\t')) ++a;
            size_t b = a;
            while (b < line.size() && line[b] != ' ' && line[b] != '\t') ++b;
            if (b > a) tok.push_back(line.substr(a, b - a));
            a = b;
        }
        if (tok.empty()) continue;
        if (tok[0] == "format" && tok.size() >= 2) {
            mode = tok[1] == "ascii" ? 0 : tok[1] == "binary_little_endian" ? 1 : tok[1] == "binary_big_endian" ? 2 : -1;
        } else if (tok[0] == "element" && tok.size() >= 3) {
            Element e;
            e.name = tok[1];
            e.count = _strtoui64(tok[2].c_str(), nullptr, 10);
            elems.push_back(e);
        } else if (tok[0] == "property" && !elems.empty()) {
            Prop pr;
            if (tok.size() >= 5 && tok[1] == "list") {
                pr.list = true;
                pr.countType = ParseType(tok[2]);
                pr.type = ParseType(tok[3]);
                pr.name = tok[4];
            } else if (tok.size() >= 3) {
                pr.type = ParseType(tok[1]);
                pr.name = tok[2];
            }
            if (pr.type == PT::None || (pr.list && pr.countType == PT::None)) { err = L"unsupported PLY property type"; return false; }
            elems.back().props.push_back(pr);
        }
    }
    if (mode < 0) { err = L"unknown PLY format"; return false; }
    s.format = mode == 0 ? L"PLY (ASCII)" : L"PLY (binary)";
    s.meshes = 1;

    PlyReader r{d + hdrEnd, d + n, mode};
    uint64_t vertexCount = 0;
    bool haveNormals = false, haveColors = false, haveUV = false;
    for (auto& e : elems) {
        if (r.bad) break;
        bool isVertex = e.name == "vertex", isFace = e.name == "face";
        int ix = -1, iy = -1, iz = -1, inx = -1, iny = -1, inz = -1, ir = -1, ig = -1, ib = -1, ia = -1, iu = -1, iv = -1, ifl = -1;
        for (int k = 0; k < (int)e.props.size(); ++k) {
            const std::string& nm = e.props[k].name;
            if (nm == "x") ix = k; else if (nm == "y") iy = k; else if (nm == "z") iz = k;
            else if (nm == "nx") inx = k; else if (nm == "ny") iny = k; else if (nm == "nz") inz = k;
            else if (nm == "red" || nm == "r" || nm == "diffuse_red") ir = k;
            else if (nm == "green" || nm == "g" || nm == "diffuse_green") ig = k;
            else if (nm == "blue" || nm == "b" || nm == "diffuse_blue") ib = k;
            else if (nm == "alpha" || nm == "a" || nm == "diffuse_alpha") ia = k;
            else if (nm == "u" || nm == "s" || nm == "texture_u" || nm == "texture_s") iu = k;
            else if (nm == "v" || nm == "t" || nm == "texture_v" || nm == "texture_t") iv = k;
            else if ((nm == "vertex_indices" || nm == "vertex_index") && e.props[k].list) ifl = k;
        }
        // Fast path: binary little-endian vertex element of plain float properties (most scanners).
        bool allFloatLE = isVertex && mode == 1;
        for (auto& pr : e.props) if (pr.list || pr.type != PT::F32) allFloatLE = false;
        if (isVertex) {
            if (ix < 0 || iy < 0 || iz < 0) { err = L"PLY vertices without x/y/z"; return false; }
            if (e.count > (uint64_t(1) << 28)) { err = L"PLY too large"; return false; }
            vertexCount = e.count;
            haveNormals = inx >= 0 && iny >= 0 && inz >= 0;
            haveColors = ir >= 0 && ig >= 0 && ib >= 0;
            haveUV = iu >= 0 && iv >= 0;
            s.pos.resize(size_t(e.count) * 3);
            if (haveNormals) s.nrm.reserve(size_t(e.count) * 4);
            if (haveColors) s.col.resize(size_t(e.count));
            if (haveUV) s.uv.resize(size_t(e.count) * 2);
            double cs = haveColors ? ColorScale(e.props[ir].type) : 1.0;
            std::vector<double> vals(e.props.size());
            std::vector<float> fv(e.props.size());
            size_t stride = e.props.size() * 4;
            for (uint64_t i = 0; i < e.count; ++i) {
                if (allFloatLE) {
                    if (size_t(r.end - r.p) < stride) { r.bad = true; break; }
                    std::memcpy(fv.data(), r.p, stride);
                    r.p += stride;
                    for (size_t k = 0; k < fv.size(); ++k) vals[k] = fv[k];
                } else {
                    for (size_t k = 0; k < e.props.size(); ++k) {
                        const Prop& pr = e.props[k];
                        if (pr.list) {
                            uint64_t cnt = uint64_t(r.Read(pr.countType));
                            for (uint64_t c = 0; c < cnt && !r.bad; ++c) r.Read(pr.type);
                            vals[k] = 0;
                        } else vals[k] = r.Read(pr.type);
                    }
                }
                if (r.bad) break;
                float* o = &s.pos[size_t(i) * 3];
                o[0] = float(vals[ix]); o[1] = float(vals[iy]); o[2] = float(vals[iz]);
                if (haveNormals) PushNormal(s, float(vals[inx]), float(vals[iny]), float(vals[inz]));
                if (haveColors)
                    s.col[size_t(i)] = PackColor(float(vals[ir] * cs), float(vals[ig] * cs), float(vals[ib] * cs),
                                                 ia >= 0 ? float(vals[ia] * cs) : 1.f);
                if (haveUV) { s.uv[size_t(i) * 2] = float(vals[iu]); s.uv[size_t(i) * 2 + 1] = 1.f - float(vals[iv]); }
                if ((i & 0xFFFF) == 0) {
                    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
                    ctx.Progress(0.5f * float(r.p - d) / float(n));
                }
            }
        } else if (isFace && ifl >= 0) {
            s.idx.reserve(size_t(std::min<uint64_t>(e.count * 3, uint64_t(1) << 29)));
            uint32_t poly[256];
            for (uint64_t i = 0; i < e.count && !r.bad; ++i) {
                for (size_t k = 0; k < e.props.size(); ++k) {
                    const Prop& pr = e.props[k];
                    if (!pr.list) { r.Read(pr.type); continue; }
                    uint64_t cnt = uint64_t(r.Read(pr.countType));
                    if (int(k) != ifl) { for (uint64_t c = 0; c < cnt && !r.bad; ++c) r.Read(pr.type); continue; }
                    uint32_t m = 0;
                    for (uint64_t c = 0; c < cnt && !r.bad; ++c) {
                        double v = r.Read(pr.type);
                        if (m < 256) poly[m++] = uint32_t(v);
                    }
                    bool okFace = m >= 3;
                    for (uint32_t c = 0; c < m && okFace; ++c) okFace = poly[c] < vertexCount;
                    if (okFace)
                        for (uint32_t c = 1; c + 1 < m; ++c) {   // fan
                            s.idx.push_back(poly[0]);
                            s.idx.push_back(poly[c]);
                            s.idx.push_back(poly[c + 1]);
                        }
                }
                if ((i & 0xFFFF) == 0) {
                    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
                    ctx.Progress(0.5f + 0.5f * float(r.p - d) / float(n));
                }
            }
        } else {
            // Skip an element we don't use.
            bool fixed = mode != 0;
            size_t rec = 0;
            for (auto& pr : e.props) { if (pr.list) fixed = false; rec += size_t(TypeSize(pr.type)); }
            if (fixed) {
                uint64_t bytes = uint64_t(rec) * e.count;
                if (bytes > uint64_t(r.end - r.p)) { r.bad = true; break; }
                r.p += bytes;
            } else {
                for (uint64_t i = 0; i < e.count && !r.bad; ++i)
                    for (auto& pr : e.props) {
                        if (pr.list) {
                            uint64_t cnt = uint64_t(r.Read(pr.countType));
                            for (uint64_t c = 0; c < cnt && !r.bad; ++c) r.Read(pr.type);
                        } else r.Read(pr.type);
                    }
            }
        }
    }
    if (s.pos.empty()) { err = L"PLY without vertices"; return false; }
    if (s.idx.empty()) {
        // Point cloud: nothing to rasterise as triangles in this viewer.
        err = L"PLY point clouds are not supported (no faces)";
        return false;
    }
    if (!haveNormals) GenerateSmoothNormals(s, 0, s.VertexCount(), 0, s.idx.size());
    Draw dr;
    dr.count = uint32_t(s.idx.size());
    s.draws.push_back(dr);
    return true;
}

} // namespace glimpse::model
