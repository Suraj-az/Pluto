// Pluto "model" module - shared helpers: file mapping, normals, colours, number parsing, inflate.
#include "core/deps.h"
#ifdef GLIMPSE_WITH_MEDIA
#include "media/media_proc.h"
#endif
#include "model/model_path.h"
#include "model/model_links.h"
#include "model/model_texmatch.h"
#include "model/model_common.h"
#include "core/ready.h"
#include "model/model_anim.h"
#include "model/model_objgpu.h"
#include "core/util.h"
#include <winnetwk.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#include <cmath>
#include <cstring>
#include <memory>

#pragma comment(lib, "mpr.lib")

namespace glimpse::model {

// =============================================================== files
MappedFile::~MappedFile() {
    if (data_) UnmapViewOfFile(data_);
    if (map_) CloseHandle(map_);
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
}

bool MappedFile::Open(const std::wstring& path) {
    file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(file_, &sz) || sz.QuadPart <= 0) return false;
    if (uint64_t(sz.QuadPart) > (uint64_t(8) << 30)) return false;
    size_ = size_t(sz.QuadPart);
    map_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!map_) return false;
    data_ = static_cast<const uint8_t*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0));
    return data_ != nullptr;
}

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out, size_t maxBytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && uint64_t(sz.QuadPart) <= maxBytes;
    if (ok) {
        out.resize(size_t(sz.QuadPart));
        size_t done = 0;
        while (ok && done < out.size()) {
            DWORD chunk = DWORD(std::min<size_t>(out.size() - done, 1u << 30)), got = 0;
            ok = ReadFile(h, out.data() + done, chunk, &got, nullptr) && got > 0;
            done += got;
        }
    }
    CloseHandle(h);
    return ok;
}

bool FileExists(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring DirOf(const std::wstring& path) {
    size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? std::wstring() : path.substr(0, p);
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& rel) {
    if (rel.size() >= 2 && (rel[1] == L':' || (rel[0] == L'\\' && rel[1] == L'\\'))) return rel;   // absolute
    if (dir.empty()) return rel;
    std::wstring r = rel;
    while (r.size() >= 2 && r[0] == L'.' && (r[1] == L'/' || r[1] == L'\\')) r.erase(0, 2);
    return dir + L"\\" + r;
}

// A model may name a picture on another computer. Asking Windows for it would sign in there with the user's name, so only
// computers this PC already uses are asked: the one the model is on, and those behind connected drive letters.
static bool Stranger(const std::wstring& dir, const std::wstring& ref) {
    if (ref.size() < 3 || ref[0] != L'\\' || ref[1] != L'\\') return false;
    auto host = [](const std::wstring& p) { const size_t e = p.find(L'\\', 2); return ToLower(p.substr(0, e)); };
    const std::wstring h = host(ref);
    if (h == L"\\\\?" || h == L"\\\\.") return true;
    if (dir.rfind(L"\\\\", 0) == 0 && host(dir) == h) return false;
    for (wchar_t d = L'A'; d <= L'Z'; ++d) {
        const wchar_t root[4] = {d, L':', L'\\', 0}, drive[3] = {d, L':', 0};
        wchar_t remote[1024];
        DWORD n = 1024;
        if (GetDriveTypeW(root) == DRIVE_REMOTE && WNetGetConnectionW(drive, remote, &n) == NO_ERROR && host(remote) == h) return false;
    }
    return true;
}

std::wstring ResolveTexturePath(const std::wstring& dir, const std::wstring& refIn) {
    if (refIn.empty()) return {};
    std::wstring ref = refIn;
    for (auto& c : ref) if (c == L'/') c = L'\\';
    std::wstring p = JoinPath(dir, ref);
    if (!Stranger(dir, ref) && FileExists(p)) return p;
    if (std::wstring hint = FindLinkHint(dir, ref); !hint.empty()) return hint;   // found or picked earlier
    // Exporters often write absolute paths from the artist's machine: try the bare file name
    // next to the model and in the usual texture sub-folders.
    size_t slash = ref.find_last_of(L'\\');
    std::wstring name = slash == std::wstring::npos ? ref : ref.substr(slash + 1);
    // Downloads are often laid out as model\source\x.fbx + model\textures\*.png (Sketchfab), and sites replace
    // spaces in file names with underscores.
    std::wstring parent = dir.substr(0, dir.find_last_of(L'\\'));
    std::wstring names[2] = {name, name};
    for (auto& c : names[1]) if (c == L' ') c = L'_';
    for (const std::wstring& base : {dir, parent}) {
        if (base.empty()) continue;
        for (const wchar_t* sub : {L"", L"textures\\", L"Textures\\", L"texture\\", L"tex\\", L"images\\", L"maps\\", L"materials\\"}) {
            for (int k = 0; k < (names[1] != names[0] ? 2 : 1); ++k) {
                p = base + L"\\" + sub + names[k];
                if (FileExists(p)) return p;
            }
        }
    }
    return {};
}

// =============================================================== scene helpers
void Scene::ComputeBounds() {
    float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
    const float* p = pos.data();
    size_t n = pos.size() / 3;
    for (size_t i = 0; i < n; ++i, p += 3) {
        for (int k = 0; k < 3; ++k) {
            float v = p[k];
            if (!(v == v) || std::fabs(v) > 1e30f) continue;   // NaN / garbage
            mn[k] = std::min(mn[k], v);
            mx[k] = std::max(mx[k], v);
        }
    }
    if (mn[0] > mx[0]) { for (int k = 0; k < 3; ++k) { bmin[k] = fmin[k] = -1; bmax[k] = fmax[k] = 1; } return; }
    for (int k = 0; k < 3; ++k) { bmin[k] = fmin[k] = mn[k]; bmax[k] = fmax[k] = mx[k]; }
    ComputeFocus();
}

// The subject of the scene: the draws holding 95% of the triangles (biggest first), plus every other draw that lies
// inside that box (grown by half its size). Used for framing only when it is much smaller than the whole scene, so a
// normal model is framed exactly as before.
void Scene::ComputeFocus() {
    struct D { float mn[3], mx[3]; uint64_t tris; };
    std::vector<D> ds;
    uint64_t total = 0;
    for (auto& d : draws) {
        D b{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}, d.count / 3};
        for (uint32_t i = 0; i < d.count; ++i) {
            size_t v = idx.empty() ? size_t(d.first) + i : size_t(idx[size_t(d.first) + i]);
            if (v * 3 + 2 >= pos.size()) continue;
            for (int k = 0; k < 3; ++k) {
                float x = pos[v * 3 + k];
                if (!(x == x) || std::fabs(x) > 1e30f) continue;
                b.mn[k] = std::min(b.mn[k], x);
                b.mx[k] = std::max(b.mx[k], x);
            }
        }
        if (b.mn[0] > b.mx[0] || !b.tris) continue;
        total += b.tris;
        ds.push_back(b);
    }
    if (ds.size() < 2 || !total) return;
    std::vector<size_t> order(ds.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return ds[a].tris > ds[b].tris; });
    float cmn[3] = {1e30f, 1e30f, 1e30f}, cmx[3] = {-1e30f, -1e30f, -1e30f};
    std::vector<bool> in(ds.size(), false);
    uint64_t acc = 0;
    for (size_t i : order) {
        if (acc >= total * 95 / 100) break;
        acc += ds[i].tris;
        in[i] = true;
        for (int k = 0; k < 3; ++k) { cmn[k] = std::min(cmn[k], ds[i].mn[k]); cmx[k] = std::max(cmx[k], ds[i].mx[k]); }
    }
    float grow[3], fmn[3], fmx[3];
    for (int k = 0; k < 3; ++k) { grow[k] = (cmx[k] - cmn[k]) * 0.5f; fmn[k] = cmn[k]; fmx[k] = cmx[k]; }
    for (size_t i = 0; i < ds.size(); ++i) {
        if (in[i]) continue;
        bool inside = true;
        for (int k = 0; k < 3; ++k)
            if (ds[i].mn[k] < cmn[k] - grow[k] || ds[i].mx[k] > cmx[k] + grow[k]) inside = false;
        if (!inside) continue;
        for (int k = 0; k < 3; ++k) { fmn[k] = std::min(fmn[k], ds[i].mn[k]); fmx[k] = std::max(fmx[k], ds[i].mx[k]); }
    }
    float fullSize = std::max({bmax[0] - bmin[0], bmax[1] - bmin[1], bmax[2] - bmin[2]});
    float focusSize = std::max({fmx[0] - fmn[0], fmx[1] - fmn[1], fmx[2] - fmn[2]});
    if (!(focusSize > 0) || focusSize * 3.f > fullSize) return;   // nothing stands out: frame everything
    for (int k = 0; k < 3; ++k) { fmin[k] = fmn[k]; fmax[k] = fmx[k]; }
}

void PushNormal(Scene& s, float x, float y, float z) {
    float l = std::sqrt(x * x + y * y + z * z);
    if (l > 1e-20f) { x /= l; y /= l; z /= l; }
    else x = y = z = 0;
    s.nrm.push_back(PackSnorm(x));
    s.nrm.push_back(PackSnorm(y));
    s.nrm.push_back(PackSnorm(z));
    s.nrm.push_back(0);
}

void GenerateSmoothNormals(Scene& s, size_t v0, size_t v1, size_t i0, size_t i1) {
    if (v1 <= v0) return;
    std::vector<float> acc((v1 - v0) * 3, 0.f);
    const float* P = s.pos.data();
    for (size_t i = i0; i + 2 < i1; i += 3) {
        uint32_t a = s.idx[i], b = s.idx[i + 1], c = s.idx[i + 2];
        if (a < v0 || b < v0 || c < v0 || a >= v1 || b >= v1 || c >= v1) continue;
        const float* pa = P + size_t(a) * 3; const float* pb = P + size_t(b) * 3; const float* pc = P + size_t(c) * 3;
        float e1[3] = {pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2]};
        float e2[3] = {pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2]};
        // Cross product length = 2 * area: area weighting for free.
        float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        for (uint32_t v : {a, b, c}) {
            float* d = &acc[(v - v0) * 3];
            d[0] += n[0]; d[1] += n[1]; d[2] += n[2];
        }
    }
    if (s.nrm.size() < v1 * 4) s.nrm.resize(v1 * 4, 0);
    for (size_t v = v0; v < v1; ++v) {
        float* d = &acc[(v - v0) * 3];
        float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        int16_t* o = &s.nrm[v * 4];
        if (l > 1e-30f) { o[0] = PackSnorm(d[0] / l); o[1] = PackSnorm(d[1] / l); o[2] = PackSnorm(d[2] / l); }
        else o[0] = o[1] = o[2] = 0;
        o[3] = 0;
    }
}

uint32_t PackColor(float r, float g, float b, float a) {
    auto q = [](float v) { return uint32_t(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f); };
    return q(r) | (q(g) << 8) | (q(b) << 16) | (q(a) << 24);
}

float LinearToSrgb(float v) {
    v = std::clamp(v, 0.f, 1.f);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
}

// =============================================================== numbers
const char* ParseFloat(const char* p, const char* end, float& out) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',')) ++p;
    bool neg = false;
    if (p < end && (*p == '-' || *p == '+')) { neg = *p == '-'; ++p; }
    uint64_t mant = 0;
    int digits = 0, exp10 = 0;
    bool any = false;
    while (p < end && unsigned(*p - '0') < 10) {
        if (digits < 19) { mant = mant * 10 + uint64_t(*p - '0'); ++digits; }
        else ++exp10;
        any = true;
        ++p;
    }
    if (p < end && *p == '.') {
        ++p;
        while (p < end && unsigned(*p - '0') < 10) {
            if (digits < 19) { mant = mant * 10 + uint64_t(*p - '0'); ++digits; --exp10; }
            any = true;
            ++p;
        }
    }
    if (any && p < end && (*p == 'e' || *p == 'E')) {
        const char* q = p + 1;
        bool eneg = false;
        if (q < end && (*q == '-' || *q == '+')) { eneg = *q == '-'; ++q; }
        if (q < end && unsigned(*q - '0') < 10) {
            int e = 0;
            while (q < end && unsigned(*q - '0') < 10) { if (e < 10000) e = e * 10 + (*q - '0'); ++q; }
            exp10 += eneg ? -e : e;
            p = q;
        }
    }
    if (!any) {
        // nan / inf / garbage: skip the token
        while (p < end && !(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '"' || *p == ',')) ++p;
        out = 0;
        return p;
    }
    static const double kPow[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12,
                                  1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    double v = double(mant);
    if (exp10 < 0) v = exp10 >= -22 ? v / kPow[-exp10] : v * std::pow(10.0, exp10);
    else if (exp10 > 0) v = exp10 <= 22 ? v * kPow[exp10] : v * std::pow(10.0, exp10);
    out = float(neg ? -v : v);
    return p;
}

// =============================================================== inflate
// Raw deflate decoder. Canonical Huffman decoding (puff-style) with a 10-bit lookup table in front:
// almost all literal/length and distance codes are <= 10 bits, so most symbols take one table hit.
namespace {
constexpr int kMaxBits = 15, kFastBits = 10;

struct Huff {
    uint16_t count[kMaxBits + 1];
    uint16_t symbol[320];
    uint16_t fast[1 << kFastBits];   // (symbol << 4) | length, 0 = slow path
};

int BuildHuff(Huff& h, const uint8_t* lengths, int n) {
    std::memset(h.count, 0, sizeof h.count);
    std::memset(h.fast, 0, sizeof h.fast);
    for (int s = 0; s < n; ++s) h.count[lengths[s]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= kMaxBits; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left;
    }
    uint16_t offs[kMaxBits + 2];
    offs[1] = 0;
    for (int len = 1; len < kMaxBits; ++len) offs[len + 1] = uint16_t(offs[len] + h.count[len]);
    for (int s = 0; s < n; ++s)
        if (lengths[s]) h.symbol[offs[lengths[s]]++] = uint16_t(s);
    // Fast table: assign canonical codes, bit-reverse (deflate packs codes MSB-first into an LSB-first stream).
    uint16_t next[kMaxBits + 2] = {};
    {
        int c = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            next[len] = uint16_t(c);
            c = (c + h.count[len]) << 1;
        }
    }
    for (int s = 0; s < n; ++s) {
        int len = lengths[s];
        if (!len) continue;
        int c = next[len]++;
        if (len > kFastBits) continue;
        int rev = 0;
        for (int i = 0; i < len; ++i) rev |= ((c >> i) & 1) << (len - 1 - i);
        for (int fill = rev; fill < (1 << kFastBits); fill += (1 << len)) h.fast[fill] = uint16_t((s << 4) | len);
    }
    return left;
}

struct Bits {
    const uint8_t* p;
    const uint8_t* end;
    uint64_t buf = 0;
    int cnt = 0;
    int pad = 0;
    void Refill() {
        while (cnt <= 56) {
            uint64_t b = 0;
            if (p < end) b = *p++;
            else ++pad;
            buf |= b << cnt;
            cnt += 8;
        }
    }
    uint32_t Get(int n) {
        if (n == 0) return 0;
        if (cnt < n) Refill();
        uint32_t v = uint32_t(buf & ((uint64_t(1) << n) - 1));
        buf >>= n;
        cnt -= n;
        return v;
    }
    bool Overrun() const { return pad * 8 > cnt + 64; }
};

inline int Decode(Bits& b, const Huff& h) {
    if (b.cnt < kMaxBits) b.Refill();
    uint16_t f = h.fast[b.buf & ((1u << kFastBits) - 1)];
    if (f) {
        int len = f & 15;
        b.buf >>= len;
        b.cnt -= len;
        return f >> 4;
    }
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= kMaxBits; ++len) {
        code |= int(b.buf & 1);
        b.buf >>= 1;
        b.cnt--;
        int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                               35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
const uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

constexpr size_t kMaxOut = kModelDecodedBytes;

bool Codes(Bits& b, std::vector<uint8_t>& out, const Huff& lc, const Huff& dc) {
    for (;;) {
        int sym = Decode(b, lc);
        if (sym < 0 || b.Overrun()) return false;
        if (sym < 256) {
            if (out.size() >= kMaxOut) return false;
            out.push_back(uint8_t(sym));
        } else if (sym == 256) {
            return true;
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            size_t len = kLenBase[sym] + b.Get(kLenExtra[sym]);
            int ds = Decode(b, dc);
            if (ds < 0 || ds >= 30) return false;
            size_t dist = kDistBase[ds] + b.Get(kDistExtra[ds]);
            if (dist > out.size() || out.size() + len > kMaxOut) return false;
            size_t from = out.size() - dist, at = out.size();
            out.resize(at + len);
            uint8_t* o = out.data();
            for (size_t i = 0; i < len; ++i) o[at + i] = o[from + i];   // may overlap: byte by byte
        }
    }
}

bool FixedHuff(Huff*& lc, Huff*& dc) {
    static Huff l, d;
    static bool built = [] {
        uint8_t len[288];
        int s = 0;
        for (; s < 144; ++s) len[s] = 8;
        for (; s < 256; ++s) len[s] = 9;
        for (; s < 280; ++s) len[s] = 7;
        for (; s < 288; ++s) len[s] = 8;
        BuildHuff(l, len, 288);
        for (s = 0; s < 30; ++s) len[s] = 5;
        BuildHuff(d, len, 30);
        return true;
    }();
    (void)built;
    lc = &l; dc = &d;
    return true;
}

bool Dynamic(Bits& b, std::vector<uint8_t>& out) {
    int nlen = int(b.Get(5)) + 257, ndist = int(b.Get(5)) + 1, ncode = int(b.Get(4)) + 4;
    if (nlen > 286 || ndist > 30) return false;
    uint8_t lengths[320] = {};
    for (int i = 0; i < ncode; ++i) lengths[kOrder[i]] = uint8_t(b.Get(3));
    auto lencode = std::make_unique<Huff>();
    auto distcode = std::make_unique<Huff>();
    if (BuildHuff(*lencode, lengths, 19) != 0) return false;
    int idx = 0;
    while (idx < nlen + ndist) {
        int sym = Decode(b, *lencode);
        if (sym < 0 || b.Overrun()) return false;
        if (sym < 16) {
            lengths[idx++] = uint8_t(sym);
        } else {
            uint8_t len = 0;
            int rep;
            if (sym == 16) {
                if (idx == 0) return false;
                len = lengths[idx - 1];
                rep = 3 + int(b.Get(2));
            } else if (sym == 17) rep = 3 + int(b.Get(3));
            else rep = 11 + int(b.Get(7));
            if (idx + rep > nlen + ndist) return false;
            while (rep--) lengths[idx++] = len;
        }
    }
    if (lengths[256] == 0) return false;
    int err = BuildHuff(*lencode, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lencode->count[0] != 1)) return false;
    uint8_t dl[30];
    std::memcpy(dl, lengths + nlen, size_t(ndist));
    err = BuildHuff(*distcode, dl, ndist);
    if (err < 0 || (err > 0 && ndist - distcode->count[0] != 1)) return false;
    return Codes(b, out, *lencode, *distcode);
}

bool Stored(Bits& b, std::vector<uint8_t>& out) {
    b.Get(b.cnt & 7);
    uint32_t len = b.Get(16), nlen = b.Get(16);
    if (out.size() > kMaxOut || len > kMaxOut - out.size()) return false;
    if ((len ^ 0xFFFF) != nlen) return false;
    while (len && b.cnt >= 8) { out.push_back(uint8_t(b.Get(8))); --len; }
    if (b.pad) return len == 0;   // the buffer ran past the end
    size_t avail = size_t(b.end - b.p);
    if (len > avail) return false;
    out.insert(out.end(), b.p, b.p + len);
    b.p += len;
    return true;
}
} // namespace

bool Inflate(const uint8_t* src, size_t len, std::vector<uint8_t>& out, size_t expected) {
    if (expected) out.reserve(out.size() + std::min(expected, kMaxOut));
    Bits b{src, src + len};
    for (;;) {
        uint32_t last = b.Get(1);
        uint32_t type = b.Get(2);
        bool ok;
        if (type == 0) ok = Stored(b, out);
        else if (type == 1) { Huff *l, *d; FixedHuff(l, d); ok = Codes(b, out, *l, *d); }
        else if (type == 2) ok = Dynamic(b, out);
        else return false;
        if (!ok) return false;
        if (last) return true;
        if (b.Overrun()) return false;
    }
}

// =============================================================== dispatch
// One image through ffmpeg as raw RGBA (size from the PNG it would make is not needed: ffmpeg prints it as rawvideo of a
// known box). Only for formats WIC has no codec for.
static bool FfmpegImage(const std::wstring& path, const std::wstring& ext, bool data, int maxSize, const std::function<bool()>& stop, std::vector<uint8_t>& rgba, int& w, int& h) {
#ifdef GLIMPSE_WITH_MEDIA
    std::wstring ff = FindTool(L"ffmpeg.exe");
    if (ff.empty()) return false;
    std::wstring vf = !data && (ext == L"exr" || ext == L"hdr") ? L"zscale=transferin=linear:transfer=iec61966-2-1," : L"";
    vf += Format(L"scale=w='min(%d,iw)':h='min(%d,ih)':force_original_aspect_ratio=decrease,format=rgba", maxSize, maxSize);
    media::ChildProc p;
    if (!p.Start(ff, {L"-hide_banner", L"-nostdin", L"-v", L"error", L"-i", path, L"-frames:v", L"1", L"-vf", vf, L"-c:v", L"pam", L"-f", L"image2pipe", L"-"}, false, false, true)) return false;   // normal priority: someone looks at the model
    std::string out = p.ReadAllOut(stop);   // PAM: text header with the size, then RGBA
    size_t e = out.find("ENDHDR\n"), wi = out.find("WIDTH "), hi = out.find("HEIGHT ");
    if (e == std::string::npos || wi == std::string::npos || hi == std::string::npos) { p.Wait(1000); return false; }   // it lets go of the (temporary) file
    w = atoi(out.c_str() + wi + 6);
    h = atoi(out.c_str() + hi + 7);
    e += 7;
    if (w <= 0 || h <= 0 || out.size() - e < size_t(w) * size_t(h) * 4) return false;
    rgba.assign(out.begin() + ptrdiff_t(e), out.begin() + ptrdiff_t(e + size_t(w) * size_t(h) * 4));
    return true;
#else
    (void)path; (void)ext; (void)data; (void)maxSize; (void)stop; (void)rgba; (void)w; (void)h;
    return false;
#endif
}

// The same for a picture inside the model file: ffmpeg gets it as a temporary file.
static bool FfmpegImage(const std::vector<uint8_t>& bytes, bool data, int maxSize, const std::function<bool()>& stop, std::vector<uint8_t>& rgba, int& w, int& h) {
    auto starts = [&](const char* m, size_t n) { return bytes.size() > n && !std::memcmp(bytes.data(), m, n); };
    const wchar_t* ext = starts("\x76\x2f\x31\x01", 4) ? L"exr" : starts("#?RADIANCE", 10) || starts("#?RGBE", 6) ? L"hdr" : starts("8BPS", 4) ? L"psd" :
                         starts("\xff\x0a", 2) || starts("\0\0\0\x0cJXL ", 8) ? L"jxl" : starts("\0\0\0\x0cjP  ", 8) ? L"jp2" :
                         starts("SDPX", 4) || starts("XPDS", 4) ? L"dpx" : nullptr;
    if (!ext) return false;
    static std::atomic<unsigned> count{0};
    wchar_t dir[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, dir);
    if (!n || n > MAX_PATH) return false;
    std::wstring tmp = Format(L"%sPlutoTex-%lu-%u.%s", dir, GetCurrentProcessId(), ++count, ext);
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    for (size_t at = 0; ok && at < bytes.size();) {
        DWORD put = 0;
        ok = WriteFile(f, bytes.data() + at, DWORD(std::min<size_t>(bytes.size() - at, size_t(64) << 20)), &put, nullptr) && put;
        at += put;
    }
    CloseHandle(f);
    ok = ok && FfmpegImage(tmp, ext, data, maxSize, stop, rgba, w, h);
    DeleteFileW(tmp.c_str());
    return ok;
}

void RunParallel(size_t n, const std::function<void(bool)>& work) {
    // Never join a helper: on a busy PC a new thread can take many seconds to start (see OnBigStack), and waiting for it
    // here once blocked all of the host's workers.
    struct Gate {
        std::mutex m;
        std::condition_variable cv;
        const std::function<void(bool)>* work;
        int running = 0;
        bool closed = false;
    };
    static std::atomic<int> unstarted{0};
    auto g = std::make_shared<Gate>();
    g->work = &work;
    for (size_t i = 1; i < n && unstarted < 24; ++i) {
        ++unstarted;
        try {
            std::thread([g] {
                --unstarted;
                {
                    std::lock_guard<std::mutex> lk(g->m);
                    if (g->closed) return;
                    ++g->running;
                }
                (*g->work)(true);
                std::lock_guard<std::mutex> lk(g->m);
                if (--g->running == 0) g->cv.notify_all();
            }).detach();
        } catch (const std::system_error&) { --unstarted; break; }
    }
    struct Close {
        Gate& g;
        ~Close() {
            std::unique_lock<std::mutex> lk(g.m);
            g.closed = true;
            g.cv.wait(lk, [&] { return g.running == 0; });
        }
    } close{*g};
    work(false);
}

void OnBigStack(const std::function<void()>& fn) {
    // A fiber, not a thread: a new thread waits for the loader lock, and the graphics driver's idle-priority threads can
    // hold that for many seconds while the PC is busy.
    struct Call { const std::function<void()>* fn; void* back; std::exception_ptr error; } call{&fn, nullptr, nullptr};
    const bool was = IsThreadAFiber();
    call.back = was ? GetCurrentFiber() : ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
    if (!call.back) { fn(); return; }
    void* fiber = CreateFiberEx(0, size_t(64) << 20, FIBER_FLAG_FLOAT_SWITCH, [](void* p) {
        auto* c = static_cast<Call*>(p);
        try { (*c->fn)(); } catch (...) { c->error = std::current_exception(); }
        SwitchToFiber(c->back);
    }, &call);
    if (fiber) {
        SwitchToFiber(fiber);
        DeleteFiber(fiber);
    }
    if (!was) ConvertFiberToThread();
    if (!fiber) { fn(); return; }
    if (call.error) std::rethrow_exception(call.error);
}

bool DecodeTexture(IWICImagingFactory* wic, const Texture& t, std::vector<uint8_t>& px, int& outW, int& outH) {
    using Microsoft::WRL::ComPtr;
    if (t.alphaPath.empty() && t.alphaEncoded.empty()) {   // JPEG: at the size it is needed
        auto jpg = [](const std::wstring& p) { size_t d = p.find_last_of(L'.'); std::wstring e = d == std::wstring::npos ? L"" : ToLower(p.substr(d)); return e == L".jpg" || e == L".jpeg"; };
        std::vector<uint8_t> bytes;
        bool ok = !t.encoded.empty() ? FastJpeg(wic, t.encoded, std::clamp(t.maxSize, 128, 2048), px, outW, outH)
                                     : jpg(t.path) && ReadWholeFile(t.path, bytes, size_t(256) << 20) && FastJpeg(wic, bytes, std::clamp(t.maxSize, 128, 2048), px, outW, outH);
        if (ok) {
            if (t.flipGreen) for (size_t i = 1; i < px.size(); i += 4) px[i] = uint8_t(255 - px[i]);
            return true;
        }
    }
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmap> plain;
    HRESULT hr = E_FAIL;
    if (t.flat && t.encoded.empty() && t.path.empty()) {   // a plain colour; as large as its opacity picture needs
        int n = t.alphaPath.empty() && t.alphaEncoded.empty() ? 4 : 512;
        std::vector<uint32_t> c(size_t(n) * size_t(n), t.flat);
        hr = wic->CreateBitmapFromMemory(UINT(n), UINT(n), GUID_WICPixelFormat32bppRGBA, UINT(n * 4), UINT(c.size() * 4), reinterpret_cast<BYTE*>(c.data()), &plain);
    } else if (!t.encoded.empty()) {
        hr = wic->CreateStream(&stream);
        if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(const_cast<BYTE*>(t.encoded.data()), DWORD(t.encoded.size()));
        if (SUCCEEDED(hr)) hr = wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec);
    } else if (!t.path.empty()) {
        hr = wic->CreateDecoderFromFilename(t.path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (SUCCEEDED(hr) && !plain) hr = dec->GetFrame(0, &frame);
    UINT w = 0, h = 0;
    ComPtr<IWICBitmapSource> src = plain ? ComPtr<IWICBitmapSource>(plain) : ComPtr<IWICBitmapSource>(frame);
    if (SUCCEEDED(hr)) hr = src->GetSize(&w, &h);
    if (FAILED(hr) || !w || !h) {
        // No WIC codec: TGA ourselves, the rest (PSD, EXR, JPEG XL ...) through ffmpeg.
        std::vector<uint8_t> data, rgba;
        int tw = 0, th = 0;
        bool ok = false;
        if (!t.encoded.empty()) ok = DecodeTga(t.encoded, rgba, tw, th) || FfmpegImage(t.encoded, t.data, t.maxSize, t.stop, rgba, tw, th);
        else {
            size_t dot = t.path.find_last_of(L'.');
            std::wstring ext = dot == std::wstring::npos ? L"" : ToLower(t.path.substr(dot + 1));
            if (ext == L"tga" && ReadWholeFile(t.path, data, size_t(512) << 20)) ok = DecodeTga(data, rgba, tw, th);
            if (!ok) ok = FfmpegImage(t.path, ext, t.data, t.maxSize, t.stop, rgba, tw, th);
        }
        ComPtr<IWICBitmap> mem;
        if (!ok || FAILED(wic->CreateBitmapFromMemory(UINT(tw), UINT(th), GUID_WICPixelFormat32bppRGBA, UINT(tw * 4), UINT(rgba.size()), rgba.data(), &mem)))
            return false;
        src = mem;
        w = UINT(tw);
        h = UINT(th);
    }
    const UINT kMax = UINT(std::clamp(t.maxSize, 128, 2048));   // display-ish size, never the full 8K map
    if (w > kMax || h > kMax) {
        double k = double(kMax) / std::max(w, h);
        UINT nw = std::max(1u, UINT(w * k + 0.5)), nh = std::max(1u, UINT(h * k + 0.5));
        ComPtr<IWICBitmapScaler> sc;
        if (SUCCEEDED(wic->CreateBitmapScaler(&sc)) && SUCCEEDED(sc->Initialize(src.Get(), nw, nh, WICBitmapInterpolationModeFant))) {
            src = sc;
            w = nw; h = nh;
        } else return false;
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    px.resize(size_t(w) * h * 4);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, UINT(px.size()), px.data()))) return false;
    outW = int(w);
    outH = int(h);
    if (t.flipGreen) for (size_t i = 1; i < px.size(); i += 4) px[i] = uint8_t(255 - px[i]);
    if (!t.alphaPath.empty() || !t.alphaEncoded.empty()) {   // opacity image: its brightness (or its own alpha) is our alpha
        Texture a;
        a.path = t.alphaPath;
        a.encoded = t.alphaEncoded;
        a.maxSize = t.maxSize;
        std::vector<uint8_t> ap;
        int aw = 0, ah = 0;
        if (DecodeTexture(wic, a, ap, aw, ah)) {
            bool own = false;
            for (size_t i = 3; i < ap.size(); i += 4) if (ap[i] < 250) { own = true; break; }
            for (int y = 0; y < outH; ++y)
                for (int x = 0; x < outW; ++x) {
                    const uint8_t* q = &ap[(size_t(y * int64_t(ah) / outH) * size_t(aw) + size_t(x * int64_t(aw) / outW)) * 4];
                    px[(size_t(y) * size_t(outW) + size_t(x)) * 4 + 3] = own ? q[3] : uint8_t((q[0] * 54 + q[1] * 183 + q[2] * 19) >> 8);
                }
        }
    }
    return true;
}

bool LoadModel(const std::wstring& path, const std::wstring& ext, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr)) { err = L"Cannot read model"; return false; }
    uint64_t input = (uint64_t(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
    const bool tight = MemoryNow().tight;
    if (tight && input > kModelInputBytes / 4) { err = L"Too little available memory for this model"; return false; }
    if (input > kModelInputBytes) { err = L"Model exceeds the 2 GB input limit"; return false; }
    s.dir = DirOf(path);
    bool ok = false;
    if (ext == L"gltf" || ext == L"glb") ok = LoadGltf(path, s, err, ctx);
    else if (ext == L"fbx") ok = LoadFbx(path, s, err, ctx);
    else if (ext == L"obj") ok = LoadObj(path, s, err, ctx);
    else if (ext == L"stl") ok = LoadStl(path, s, err, ctx);
    else if (ext == L"ply") ok = LoadPly(path, s, err, ctx);
    else if (ext == L"off") ok = LoadOff(path, s, err, ctx);
    else if (ext == L"3ds") ok = Load3ds(path, s, err, ctx);
    else if (ext == L"dae") ok = LoadDae(path, s, err, ctx);
    else if (ext == L"3mf") ok = Load3mf(path, s, err, ctx);
    else if (IsBlendExt(ext)) ok = LoadBlend(path, s, err, ctx);
    else if (IsPathExt(ext)) return LoadGcode(path, s, err, ctx) && !ctx.Cancelled();   // no triangles and no textures
    else err = L"unknown 3D format";
    if (!ok) return false;
    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
    if (!s.obj && (s.pos.empty() || s.draws.empty())) { err = L"no triangle meshes in the file"; return false; }
    // FBX vertex colours next to a colour map are masks (moss, dirt, colour ids) for the shader of some engine, not a tint.
    if (ext == L"fbx" && !s.col.empty() && !s.idx.empty())
        for (auto& d : s.draws)
            if (d.material >= 0 && s.materials[size_t(d.material)].map[kTexBase].tex >= 0)
                for (uint32_t k = d.first; k < d.first + d.count; ++k) s.col[s.idx[k]] = 0xFFFFFFFFu;
    if (s.standIn.empty() && (ext == L"fbx" || ext == L"obj" || ext == L"gltf" || ext == L"glb" || ext == L"dae" || ext == L"3ds")) {
        TexMatchResult r = ConnectTextures(s, path, ctx);
        s.autoTextures = r.textures;
        if (r.textures) Log(L"model: %d textures connected by name to %d materials", r.textures, r.materials);
    }
    for (auto& m : s.materials)
        for (int k = 0; k < kTexSlots; ++k)
            if (int i = m.map[k].tex; i >= 0 && size_t(i) < s.textures.size()) s.textures[size_t(i)].data = true;
    for (auto& m : s.materials)   // also used as a colour: that wins
        for (int k : {int(kTexBase), int(kTexSpecular), int(kTexEmissive)})
            if (int i = m.map[k].tex; i >= 0 && size_t(i) < s.textures.size()) s.textures[size_t(i)].data = false;
    // Estimate the geometry streams, upload copy and texture sources before allocating more.
    uint64_t geometry = s.VertexCount() * uint64_t(s.anim ? 128 : 64) + s.idx.size() * uint64_t(8);
    if (s.obj) for (const auto& mesh : s.obj->meshes) geometry += mesh.verts * 64 + mesh.tris * 12;
    uint64_t textures = 0;
    for (const auto& t : s.textures) textures += t.encoded.size() + t.alphaEncoded.size();
    // Reserve display-size texture space and shader work alongside input and decoded geometry.
    uint64_t display = std::min<uint64_t>(kModelTextureBytes, s.textures.size() * (uint64_t(2048) * 2048 * 6));
    uint64_t shaders = s.obj ? std::min<size_t>(s.obj->graphs.size(), kModelShaders) * (uint64_t(64) << 10) : 0;
    uint64_t projected = input + geometry + textures + display + shaders;
    if (projected > (uint64_t(tight ? 512 : 4096) << 20) || geometry + textures > kModelDecodedBytes / (tight ? 4 : 1) || s.textures.size() > 512) {
        err = L"Geometry and textures exceed the model preview budget"; return false;
    }
    if (s.obj) {
        for (auto& i : s.obj->insts) s.sourceVerts += s.obj->meshes[size_t(i.mesh)].verts;
        return true;   // the loader knows the bounds
    }
    // Streams that exist must cover every vertex (loaders may add them part-way through).
    size_t n = s.VertexCount();
    if (!s.nrm.empty()) s.nrm.resize(n * 4, 0);
    if (!s.uv.empty()) s.uv.resize(n * 2, 0.f);
    if (!s.col.empty()) s.col.resize(n, 0xFFFFFFFFu);
    if (!s.uv1.empty()) s.uv1.resize(n * 2, 0.f);
    if (!s.tan.empty()) s.tan.resize(n * 4, 0);
    s.ComputeBounds();
    if (s.anim) {
        Anim& a = *s.anim;
        if (a.bindPos.size() != s.pos.size()) a.bindPos = s.pos;   // defensive: every vertex needs a source
        if (!a.bindNrm.empty() && a.bindNrm.size() != s.nrm.size()) a.bindNrm.resize(s.nrm.size(), 0);
        a.joints.resize(n * 4, 0);
        a.weights.resize(n * 4, 0.f);
        // Frame the whole motion of the first clip (a walk cycle that leaves the rest-pose box stays in view).
        float mn[3], mx[3];
        AnimBounds(a, a.clips.empty() ? -1 : 0, mn, mx);
        for (int k = 0; k < 3; ++k) {
            s.bmin[k] = std::min(s.bmin[k], mn[k]); s.bmax[k] = std::max(s.bmax[k], mx[k]);
            s.fmin[k] = std::min(s.fmin[k], mn[k]); s.fmax[k] = std::max(s.fmax[k], mx[k]);
        }
    }
    return true;
}

} // namespace glimpse::model
