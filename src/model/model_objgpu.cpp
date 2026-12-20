// Pluto "model" module - object scenes on the GPU. See model_objgpu.h.
#include "model/model_objgpu.h"
#include "model/model_anim.h"
#include "model/model_graph.h"
#include "core/util.h"
#include "core/storage.h"
#include <d3dcompiler.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <emmintrin.h>
#include <thread>

namespace glimpse::model {

const char* ShaderLib();   // model_render.cpp: the shared part of model_shaders.hlsl

// =============================================================== block compression
namespace {

inline uint16_t To565(const int* c) { return uint16_t(((c[0] * 31 + 127) / 255) << 11 | ((c[1] * 63 + 127) / 255) << 5 | ((c[2] * 31 + 127) / 255)); }
inline void From565(uint16_t v, int* c) {
    int r = v >> 11, g = (v >> 5) & 63, b = v & 31;
    c[0] = r << 3 | r >> 2; c[1] = g << 2 | g >> 4; c[2] = b << 3 | b >> 2;
}

// 16 RGBA texels -> 8 bytes. End points: the box of the block along its main diagonal, pulled in a little; indices by projection.
void Bc1Block(const uint8_t* px, uint8_t* out) {
    __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px)), b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px + 16)),
            c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px + 32)), d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px + 48));
    __m128i mn = _mm_min_epu8(_mm_min_epu8(a, b), _mm_min_epu8(c, d)), mx = _mm_max_epu8(_mm_max_epu8(a, b), _mm_max_epu8(c, d));
    mn = _mm_min_epu8(mn, _mm_srli_si128(mn, 8)); mn = _mm_min_epu8(mn, _mm_srli_si128(mn, 4));
    mx = _mm_max_epu8(mx, _mm_srli_si128(mx, 8)); mx = _mm_max_epu8(mx, _mm_srli_si128(mx, 4));
    uint32_t n32 = uint32_t(_mm_cvtsi128_si32(mn)), x32 = uint32_t(_mm_cvtsi128_si32(mx));
    int lo[3], hi[3];
    for (int k = 0; k < 3; ++k) { lo[k] = (n32 >> (8 * k)) & 255; hi[k] = (x32 >> (8 * k)) & 255; }
    uint32_t idx = 0;
    uint16_t c0, c1;
    if (lo[0] == hi[0] && lo[1] == hi[1] && lo[2] == hi[2]) {
        c0 = c1 = To565(lo);
    } else {
        // Which diagonal: the channel with the largest range leads, the others follow or oppose it.
        int lead = hi[1] - lo[1] >= hi[0] - lo[0] ? (hi[1] - lo[1] >= hi[2] - lo[2] ? 1 : 2) : (hi[0] - lo[0] >= hi[2] - lo[2] ? 0 : 2);
        int mid[3], cov[3] = {0, 0, 0};
        for (int k = 0; k < 3; ++k) mid[k] = (lo[k] + hi[k]) / 2;
        for (int i = 0; i < 16; ++i) {
            int l = px[i * 4 + lead] - mid[lead];
            for (int k = 0; k < 3; ++k) cov[k] += l * (px[i * 4 + k] - mid[k]);
        }
        for (int k = 0; k < 3; ++k) {
            int in = (hi[k] - lo[k]) >> 4;
            lo[k] += in; hi[k] -= in;
            if (k != lead && cov[k] < 0) std::swap(lo[k], hi[k]);
        }
        c0 = To565(hi);
        c1 = To565(lo);
        if (c0 < c1) std::swap(c0, c1);
        if (c0 != c1) {
            int e0[3], e1[3], dir[3], len = 0, base = 0;
            From565(c0, e0);
            From565(c1, e1);
            for (int k = 0; k < 3; ++k) { dir[k] = e0[k] - e1[k]; len += dir[k] * dir[k]; base += e1[k] * dir[k]; }
            if (len > 0) {
                // thresholds at 1/6, 3/6, 5/6 along the line from c1 to c0
                int t1 = len / 6, t2 = len / 2, t3 = len * 5 / 6;
                for (int i = 0; i < 16; ++i) {
                    int t = px[i * 4] * dir[0] + px[i * 4 + 1] * dir[1] + px[i * 4 + 2] * dir[2] - base;
                    uint32_t q = t < t1 ? 1u : t < t2 ? 3u : t < t3 ? 2u : 0u;
                    idx |= q << (2 * i);
                }
            }
        }
    }
    std::memcpy(out, &c0, 2);
    std::memcpy(out + 2, &c1, 2);
    std::memcpy(out + 4, &idx, 4);
}
// One channel of 16 texels -> 8 bytes.
void Bc4Block(const uint8_t* px, int ch, uint8_t* out) {
    int lo = 255, hi = 0;
    for (int i = 0; i < 16; ++i) { int v = px[i * 4 + ch]; lo = std::min(lo, v); hi = std::max(hi, v); }
    out[0] = uint8_t(hi);
    out[1] = uint8_t(lo);
    uint64_t bits = 0;
    if (hi > lo) {
        int r = hi - lo;
        static const uint8_t code[8] = {1, 7, 6, 5, 4, 3, 2, 0};
        for (int i = 0; i < 16; ++i) {
            int t = ((px[i * 4 + ch] - lo) * 14 + r) / (2 * r);   // 0..7
            bits |= uint64_t(code[t]) << (3 * i);
        }
    }
    std::memcpy(out + 2, &bits, 6);
}

} // namespace

void BcEncode(const uint8_t* rgba, int w, int h, BcKind kind, BcImage& out) {
    out.kind = kind;
    out.w = w;
    out.h = h;
    out.levels.clear();
    std::vector<uint8_t> cur, next;
    const uint8_t* src = rgba;
    const size_t bs = kind == BcKind::Color ? 8 : 16;
    for (;;) {
        int bw = (w + 3) / 4, bh = (h + 3) / 4;
        std::vector<uint8_t> lv(size_t(bw) * size_t(bh) * bs);
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x) {
                uint8_t px[64];
                for (int j = 0; j < 4; ++j) {
                    const uint8_t* row = src + size_t(std::min(y * 4 + j, h - 1)) * size_t(w) * 4;
                    if (x * 4 + 4 <= w) std::memcpy(px + j * 16, row + size_t(x) * 16, 16);
                    else for (int i = 0; i < 4; ++i) std::memcpy(px + j * 16 + i * 4, row + size_t(std::min(x * 4 + i, w - 1)) * 4, 4);
                }
                uint8_t* o = &lv[(size_t(y) * size_t(bw) + size_t(x)) * bs];
                if (kind == BcKind::Color) Bc1Block(px, o);
                else if (kind == BcKind::ColorAlpha) { Bc4Block(px, 3, o); Bc1Block(px, o + 8); }
                else { Bc4Block(px, 0, o); Bc4Block(px, 1, o + 8); }
            }
        out.levels.push_back(std::move(lv));
        if (w == 1 && h == 1) break;
        int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
        next.resize(size_t(nw) * size_t(nh) * 4);
        for (int y = 0; y < nh; ++y) {
            const uint8_t* r0 = src + size_t(std::min(y * 2, h - 1)) * size_t(w) * 4;
            const uint8_t* r1 = src + size_t(std::min(y * 2 + 1, h - 1)) * size_t(w) * 4;
            uint8_t* o = &next[size_t(y) * size_t(nw) * 4];
            for (int x = 0; x < nw; ++x) {
                size_t x0 = size_t(std::min(x * 2, w - 1)) * 4, x1 = size_t(std::min(x * 2 + 1, w - 1)) * 4;
                for (size_t k = 0; k < 4; ++k) o[size_t(x) * 4 + k] = uint8_t((r0[x0 + k] + r0[x1 + k] + r1[x0 + k] + r1[x1 + k] + 2) >> 2);
            }
        }
        cur.swap(next);
        src = cur.data();
        w = nw;
        h = nh;
    }
}

bool CreateBcTexture(ID3D11Device* dev, const BcImage& bc, ComPtr<ID3D11ShaderResourceView>& srgb, ComPtr<ID3D11ShaderResourceView>& lin) {
    const size_t bs = bc.kind == BcKind::Color ? 8 : 16;
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    for (size_t k = 0; k < bc.levels.size(); ++k) init.push_back({bc.levels[k].data(), UINT(size_t((std::max(1, bc.w >> k) + 3) / 4) * bs), 0});
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(bc.w);
    td.Height = UINT(bc.h);
    td.MipLevels = UINT(bc.levels.size());
    td.ArraySize = 1;
    td.Format = bc.kind == BcKind::Color ? DXGI_FORMAT_BC1_TYPELESS : bc.kind == BcKind::ColorAlpha ? DXGI_FORMAT_BC3_TYPELESS : DXGI_FORMAT_BC5_TYPELESS;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(dev->CreateTexture2D(&td, init.data(), &t))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = UINT(-1);
    sd.Format = bc.kind == BcKind::Color ? DXGI_FORMAT_BC1_UNORM : bc.kind == BcKind::ColorAlpha ? DXGI_FORMAT_BC3_UNORM : DXGI_FORMAT_BC5_UNORM;
    if (FAILED(dev->CreateShaderResourceView(t.Get(), &sd, &lin))) return false;
    if (bc.kind == BcKind::Normal) { srgb = lin; return true; }
    sd.Format = bc.kind == BcKind::Color ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM_SRGB;
    return SUCCEEDED(dev->CreateShaderResourceView(t.Get(), &sd, &srgb));
}

// =============================================================== ObjGpu
std::shared_ptr<ObjGpu> ObjGpu::Create(ID3D11Device* dev, const Scene& s) {
    auto g = std::make_shared<ObjGpu>();
    g->dev_ = dev;
    g->scene = s.obj;
    for (size_t i = 0; i < s.obj->meshes.size(); ++i) g->meshes.push_back(std::make_unique<Mesh>());
    for (size_t i = 0; i < s.obj->graphs.size(); ++i) g->mats.push_back(std::make_unique<Mat>());
    g->tex_.resize(s.textures.size());
    g->boxes.resize(s.obj->insts.size());
    for (size_t i = 0; i < s.obj->insts.size(); ++i) g->MakeBox(i);
    return g;
}

void ObjGpu::MakeBox(size_t i) {
    const ObjInst& in = scene->insts[i];
    const ObjMesh& m = scene->meshes[size_t(in.mesh)];
    M4 w = M4::From(in.world);
    Box& b = boxes[i];
    for (int k = 0; k < 3; ++k) { b.lo[k] = 1e30f; b.hi[k] = -1e30f; }
    for (int c = 0; c < 8; ++c) {
        float q[3], p[3] = {c & 1 ? m.hi[0] : m.lo[0], c & 2 ? m.hi[1] : m.lo[1], c & 4 ? m.hi[2] : m.lo[2]};
        w.Point(p, q);
        for (int k = 0; k < 3; ++k) { b.lo[k] = std::min(b.lo[k], q[k]); b.hi[k] = std::max(b.hi[k], q[k]); }
    }
    b.scale = 0;
    for (int c = 0; c < 3; ++c) b.scale = std::max(b.scale, std::sqrt(in.world[c * 4] * in.world[c * 4] + in.world[c * 4 + 1] * in.world[c * 4 + 1] + in.world[c * 4 + 2] * in.world[c * 4 + 2]));
}

void ObjGpu::SetWorlds(const std::vector<std::pair<size_t, std::array<float, 16>>>& w) {
    for (auto& [i, m] : w) {
        std::memcpy(scene->insts[i].world, m.data(), sizeof(float) * 16);
        MakeBox(i);
    }
}

bool ObjGpu::AddMesh(size_t i, const MeshBuf& m) {
    if (i >= meshes.size()) return false;
    Mesh& g = *meshes[i];
    auto buf = [&](const void* p, size_t bytes, UINT bind, ComPtr<ID3D11Buffer>& out) {
        if (!bytes) return true;
        if (bytes > 0xFFFFFFFFull) return false;
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = UINT(bytes);
        b.Usage = D3D11_USAGE_IMMUTABLE;
        b.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA d{p, 0, 0};
        bytes_ += bytes;
        return SUCCEEDED(dev_->CreateBuffer(&b, &d, &out));
    };
    const UINT V = D3D11_BIND_VERTEX_BUFFER;
    bool ok = buf(m.pos.data(), m.pos.size() * 4, V, g.pos) && buf(m.vtx.data(), m.vtx.size() * sizeof(ObjVtx), V, g.vtx);
    for (int k = 0; k < 3; ++k) { ok = ok && buf(m.uv[k].data(), m.uv[k].size() * 4, V, g.uv[k]); g.uvSame[k] = m.uvSame[k]; }
    for (int k = 0; k < 2; ++k) ok = ok && buf(m.col[k].data(), m.col[k].size() * 4, V, g.col[k]);
    if (m.vtx.size() < 65536) {
        std::vector<uint16_t> s(m.idx.size());
        for (size_t k = 0; k < s.size(); ++k) s[k] = uint16_t(m.idx[k]);
        ok = ok && buf(s.data(), s.size() * 2, D3D11_BIND_INDEX_BUFFER, g.idx);
        g.idx16 = true;
    } else ok = ok && buf(m.idx.data(), m.idx.size() * 4, D3D11_BIND_INDEX_BUFFER, g.idx);
    if (!ok) return false;
    g.lods = m.lods;
    g.ready = true;
    return true;
}

// =============================================================== shaders
namespace {
pD3DCompile Compiler() {
    static pD3DCompile fn = [] {
        HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);   // part of Windows
        return m ? reinterpret_cast<pD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
    }();
    return fn;
}
std::wstring CacheDir() {
    std::wstring logs = LogDir();
    return logs.substr(0, logs.find_last_of(L'\\')) + L"\\shader-cache";
}
} // namespace

bool ObjGpu::Compile(size_t i, const std::vector<uint8_t>& use) {
    const GraphMat& g = scene->graphs[i];
    Mat& m = *mats[i];
    if (g.code.empty()) return false;
    if (!g.k.empty()) {
        std::vector<float> k = g.k;
        k.resize((k.size() + 3) / 4 * 4, 0.f);
        if (k.size() > 4096 * 4) return false;
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = UINT(k.size() * 4);
        b.Usage = D3D11_USAGE_IMMUTABLE;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA d{k.data(), 0, 0};
        if (FAILED(dev_->CreateBuffer(&b, &d, &m.k))) return false;
    }
    bool sm5 = dev_->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0;
    std::string src = std::string(sm5 ? "#define SM5 1\n" : "#define SM5 0\n") + ShaderLib() + GraphShaderSource(g, use);
    uint64_t h = sm5 ? 1469598103934665603ull : 1469598103934665604ull;
    for (char c : src) { h ^= uint8_t(c); h *= 1099511628211ull; }
    std::shared_ptr<Shared> sh;
    {
        std::lock_guard<std::mutex> lk(lock_);
        auto& p = shaders_[h];
        if (!p) p = std::make_shared<Shared>();
        sh = p;
    }
    std::lock_guard<std::mutex> lk(sh->m);
    if (!sh->done) {
        sh->done = true;
        std::wstring dir = CacheDir(), file = dir + Format(L"\\%016llx.cso", (unsigned long long)h);
        std::vector<uint8_t> code;
        if (!ReadWholeFile(file, code, size_t(4) << 20) || FAILED(dev_->CreatePixelShader(code.data(), code.size(), nullptr, &sh->ps))) {
            auto compile = Compiler();
            if (!compile) return false;
            wchar_t dump[MAX_PATH] = {};
            if (GetEnvironmentVariableW(L"PLUTO_SHADER_DUMP", dump, MAX_PATH)) {
                FILE* fp = nullptr;
                if (!_wfopen_s(&fp, Format(L"%s\\%016llx.hlsl", dump, (unsigned long long)h).c_str(), L"wb") && fp) { fwrite(src.data(), 1, src.size(), fp); fclose(fp); }
            }
            double t0 = NowMs();
            ComPtr<ID3DBlob> out, err;
            HRESULT hr = compile(src.data(), src.size(), nullptr, nullptr, nullptr, "PSGraph", sm5 ? "ps_5_0" : "ps_4_0", D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_SKIP_VALIDATION, 0, &out, &err);
            if (FAILED(hr)) {
                std::string e = err ? std::string(static_cast<const char*>(err->GetBufferPointer()), std::min<size_t>(err->GetBufferSize(), 400)) : "";
                Log(L"model: material shader %016llx not compiled (0x%08X): %S", (unsigned long long)h, unsigned(hr), e.c_str());
                return false;
            }
            if (FAILED(dev_->CreatePixelShader(out->GetBufferPointer(), out->GetBufferSize(), nullptr, &sh->ps))) return false;
            if (NowMs() - t0 > 400) Log(L"model: material shader %016llx: %.0f ms", (unsigned long long)h, NowMs() - t0);
            // Keep the compiled shader in memory even if disk admission fails.
            storage::Caches().Shader(file,out->GetBufferPointer(),uint32_t(out->GetBufferSize()));
        }
    }
    if (!sh->ps) return false;
    m.ps = sh->ps;
    m.ready = true;
    return true;
}

// =============================================================== textures
bool ObjGpu::AddTexture(size_t i, const uint8_t* rgba, int w, int h) {
    if (i >= tex_.size() || w <= 0 || h <= 0) return false;
    uint8_t use = i < scene->texUse.size() ? scene->texUse[i] : uint8_t(1 | 8);
    bool normal = (use & kUseNormal) && !(use & kUseColor), alpha = false;
    if (use & kUseAlpha) for (size_t k = 3, n = size_t(w) * size_t(h) * 4; k < n && !alpha; k += 4) alpha = rgba[k] < 250;
    // Block compressed textures come in multiples of 4.
    std::vector<uint8_t> pad;
    int pw = (w + 3) & ~3, ph = (h + 3) & ~3;
    if (pw != w || ph != h) {
        pad.resize(size_t(pw) * size_t(ph) * 4);
        for (int y = 0; y < ph; ++y) for (int x = 0; x < pw; ++x)   // nearest: a stretch of at most three pixels
            std::memcpy(&pad[(size_t(y) * size_t(pw) + size_t(x)) * 4], rgba + (size_t(int64_t(y) * h / ph) * size_t(w) + size_t(int64_t(x) * w / pw)) * 4, 4);
        rgba = pad.data();
        w = pw;
        h = ph;
    }
    double tb = NowMs();
    BcImage bc;
    BcEncode(rgba, w, h, normal ? BcKind::Normal : alpha ? BcKind::ColorAlpha : BcKind::Color, bc);
    bcMs_ = bcMs_ + (NowMs() - tb);
    Tex v;
    if (!CreateBcTexture(dev_.Get(), bc, v.srgb, v.lin)) return false;
    uint64_t total = 0;
    for (auto& l : bc.levels) total += l.size();
    bytes_ += total;
    std::lock_guard<std::mutex> lk(lock_);
    tex_[i] = v;
    return true;
}

// JPEG decoded straight at half, quarter or eighth size: many times faster than full size + scaling down.
bool FastJpeg(IWICImagingFactory* wic, const std::vector<uint8_t>& bytes, int maxSize, std::vector<uint8_t>& rgba, int& outW, int& outH) {
    if (bytes.size() < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) return false;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    ComPtr<IWICBitmapSourceTransform> tf;
    if (FAILED(wic->CreateStream(&st)) || FAILED(st->InitializeFromMemory(const_cast<BYTE*>(bytes.data()), DWORD(bytes.size()))) ||
        FAILED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrame(0, &fr)) || FAILED(fr.As(&tf))) return false;
    UINT w = 0, h = 0;
    if (FAILED(fr->GetSize(&w, &h)) || !w || !h) return false;
    if (int(std::max(w, h)) <= maxSize) return false;
    UINT k = 1;
    while (int(std::max(w, h) / (k * 2)) >= maxSize && k < 8) k *= 2;
    if (k == 1) return false;
    UINT tw = (w + k - 1) / k, th = (h + k - 1) / k;
    if (FAILED(tf->GetClosestSize(&tw, &th)) || tw >= w || int(std::max(tw, th)) > maxSize * 2) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (FAILED(tf->GetClosestPixelFormat(&pf))) return false;
    bool grey = pf == GUID_WICPixelFormat8bppGray;
    if (!grey && pf != GUID_WICPixelFormat24bppBGR) return false;
    UINT bpp = grey ? 1 : 3, stride = (tw * bpp + 3) & ~3u;
    std::vector<uint8_t> raw(size_t(stride) * th);
    if (FAILED(tf->CopyPixels(nullptr, tw, th, &pf, WICBitmapTransformRotate0, stride, UINT(raw.size()), raw.data()))) return false;
    rgba.resize(size_t(tw) * th * 4);
    for (UINT y = 0; y < th; ++y) {
        const uint8_t* s = &raw[size_t(y) * stride];
        uint8_t* d = &rgba[size_t(y) * tw * 4];
        if (grey) for (UINT x = 0; x < tw; ++x, d += 4) { d[0] = d[1] = d[2] = s[x]; d[3] = 255; }
        else for (UINT x = 0; x < tw; ++x, d += 4, s += 3) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255; }
    }
    outW = int(tw);
    outH = int(th);
    // A size in between (3000 px): the last step by averaging.
    while (int(std::max(outW, outH)) > maxSize + maxSize / 2) {
        int nw = std::max(1, outW / 2), nh = std::max(1, outH / 2);
        for (int y = 0; y < nh; ++y) for (int x = 0; x < nw; ++x) for (int c = 0; c < 4; ++c) {
            size_t a = (size_t(y) * 2 * size_t(outW) + size_t(x) * 2) * 4 + size_t(c);
            rgba[(size_t(y) * size_t(nw) + size_t(x)) * 4 + size_t(c)] = uint8_t((rgba[a] + rgba[a + 4] + rgba[a + size_t(outW) * 4] + rgba[a + size_t(outW) * 4 + 4] + 2) >> 2);
        }
        outW = nw;
        outH = nh;
    }
    return true;
}

bool LoadObjectTexture(ObjGpu& gpu, Scene& s, size_t i, int maxSize, IWICImagingFactory* wic, const std::function<bool()>& stop) {
    const Texture& src = s.textures[i];
    if (src.grid) {
        std::vector<uint32_t> px(512 * 512);
        for (int y = 0; y < 512; ++y) for (int x = 0; x < 512; ++x) {
            bool dark = ((x >> 5) ^ (y >> 5)) & 1, line = !(x & 63) || !(y & 63);
            float h = float((x >> 6) + (y >> 6)) / 14.f * 6.f, v = line ? 0.95f : dark ? 0.35f : 0.65f;
            float r = v, g = v, b = v;
            if (src.grid == 2 && !line) {
                auto k = [&](float n) { float q = std::fmod(n + h, 6.f); return v - v * 0.6f * std::max(0.f, std::min({q, 4 - q, 1.f})); };
                r = k(5); g = k(3); b = k(1);
            }
            px[size_t(y) * 512 + size_t(x)] = PackColor(r, g, b, 1);
        }
        return gpu.AddTexture(i, reinterpret_cast<uint8_t*>(px.data()), 512, 512);
    }
    if (src.flat) {
        uint32_t px[16];
        for (auto& p : px) p = src.flat;
        return gpu.AddTexture(i, reinterpret_cast<uint8_t*>(px), 4, 4);
    }
    Texture t;
    t.path = src.path;
    t.maxSize = maxSize;
    t.stop = stop;
    t.data = i < s.obj->texUse.size() && s.obj->texUse[i] && !(s.obj->texUse[i] & kUseSrgb);
    if (src.packed) { if (!gpu.scene->packed || !gpu.scene->packed(i, t.encoded)) return false; t.path.clear(); }
    else if (t.path.empty()) return false;
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    if (!src.packed) {
        std::wstring e = ToLower(t.path.substr(t.path.find_last_of(L'.') == std::wstring::npos ? t.path.size() : t.path.find_last_of(L'.')));
        if (e == L".jpg" || e == L".jpeg") { if (ReadWholeFile(t.path, t.encoded, size_t(256) << 20)) t.path.clear(); else t.encoded.clear(); }
    }
    if (!FastJpeg(wic, t.encoded, maxSize, px, w, h) && !DecodeTexture(wic, t, px, w, h)) { if (!stop || !stop()) Log(L"model: texture %zu not decoded (%s)", i, src.name.c_str()); return false; }
    std::vector<uint8_t>().swap(t.encoded);
    return gpu.AddTexture(i, px.data(), w, h);
}

// =============================================================== everything
void LoadObjects(ObjGpu& gpu, Scene& s, IWICImagingFactory* wic, const ObjLoadOpts& o) {
    double t0 = NowMs();
    ObjScene& sc = *gpu.scene;
    std::vector<std::function<void()>> tasks;
    auto stop = [&] { return o.cancelled && o.cancelled(); };
    auto changed = [&] { if (o.changed) o.changed(); };
    // Meshes by the space they take: the big shapes are there first, and the long builds do not come last.
    std::vector<double> size(sc.meshes.size(), -1);
    for (size_t i = 0; i < sc.insts.size(); ++i) {
        auto& b = gpu.boxes[i];
        double d = 0;
        for (int k = 0; k < 3; ++k) d += double(b.hi[k] - b.lo[k]) * double(b.hi[k] - b.lo[k]);
        size[size_t(sc.insts[i].mesh)] = std::max(size[size_t(sc.insts[i].mesh)], std::sqrt(d) * (1 + std::sqrt(double(sc.meshes[size_t(sc.insts[i].mesh)].tris)) / 500));
    }
    std::vector<size_t> order, shaders;
    for (size_t i = 0; i < size.size(); ++i) if (size[i] >= 0) order.push_back(i);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return size[a] > size[b]; });
    std::vector<uint64_t> seen;
    std::vector<size_t> later;
    for (size_t i = 0; i < sc.graphs.size(); ++i) {
        if (sc.graphs[i].code.empty()) continue;
        if (std::find(seen.begin(), seen.end(), sc.graphs[i].hash) == seen.end()) {
            if (seen.size() == kModelShaders) continue; // retain the ordinary material
            seen.push_back(sc.graphs[i].hash);
            shaders.push_back(i);
        }
        else later.push_back(i);   // another material with the same code: free once that is compiled
    }
    std::atomic<double> meshEnd{0}, shaderEnd{0};
    auto mesh = [&](size_t i) {
        MeshBuf b;
        try {
            if (!stop() && sc.build(i, b)) { gpu.AddMesh(i, b); changed(); }
        } catch (const std::bad_alloc&) { Log(L"model: not enough memory for a mesh"); }
        if (o.meshesDone) ++*o.meshesDone;
        meshEnd = NowMs();
    };
    auto shader = [&](size_t i) { if (!stop()) { gpu.Compile(i, sc.texUse); changed(); } shaderEnd = NowMs(); };
    size_t a = 0, b = 0;
    while (a < order.size() || b < shaders.size()) {
        if (a < order.size()) { size_t i = order[a++]; tasks.push_back([&, i] { mesh(i); }); }
        if (b < shaders.size()) { size_t i = shaders[b++]; tasks.push_back([&, i] { shader(i); }); }
    }
    for (size_t i : later) tasks.push_back([&, i] { shader(i); });
    // Colour pictures first, then what gives them relief. Many textures: at half size at first.
    std::vector<size_t> tex;
    auto col = [&](size_t i) { return i < sc.texUse.size() && (sc.texUse[i] & kUseSrgb); };
    for (size_t i = 0; i < s.textures.size(); ++i) if (!s.textures[i].Missing()) tex.push_back(i);
    std::stable_sort(tex.begin(), tex.end(), [&](size_t a, size_t b) { return col(a) > col(b); });
    int firstSize = o.preview && tex.size() > 24 ? std::min(o.texMax, 1024) : o.texMax;
    for (size_t i : tex) tasks.push_back([&, i] { if (!stop()) { LoadObjectTexture(gpu, s, i, firstSize, wic, o.cancelled); if (o.texturesDone) ++*o.texturesDone; changed(); } });
    std::atomic<size_t> next{0};
    auto work = [&](bool helper) {
        if (helper) CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (size_t i; (i = next++) < tasks.size() && !stop();) tasks[i]();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        if (helper) CoUninitialize();
    };
    auto run = [&](unsigned n) {
        next = 0;
        RunParallel(std::min<size_t>(n, tasks.size()), work);
    };
    run(o.threads);
    double tAll = NowMs();
    if (firstSize < o.texMax && !stop()) {   // the full size, quietly
        if (o.allShown) o.allShown();
        tasks.clear();
        for (size_t i : tex) tasks.push_back([&, i] { if (!stop()) { LoadObjectTexture(gpu, s, i, o.texMax, wic, o.cancelled); changed(); } });
        run(std::max(2u, o.threads / 3));
    }
    if (!stop()) { sc.build = nullptr; sc.packed = nullptr; }   // lets go of the file
    Log(L"model: block compression %.0f ms of CPU time", gpu.bcMs_.load());
    Log(L"model: objects: %zu meshes %.0f ms, %zu shaders (%zu distinct) %.0f ms, %zu textures first %.0f ms, all %.0f ms, %.0f MB video memory%s", order.size(),
        meshEnd.load() - t0, sc.graphs.size(), shaders.size(), shaders.empty() ? 0.0 : shaderEnd.load() - t0, tex.size(), tAll - t0, NowMs() - t0,
        double(gpu.gpuBytes()) / 1048576, stop() ? L" (cancelled)" : L"");
}

} // namespace glimpse::model
