#include "fil_xcf.h"
#include "fil_layers.h"
#include "fil_package.h"
#include "fil_shrink.h"
#include "fil_zip.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <thread>

namespace glimpse::fil::xcf {
namespace {

using img::PsdDoc;
using img::PsdLayer;
using package::File;
constexpr int kTile = 64;
constexpr size_t kLayers = 3000;

// The same work on several pieces at once.
template <class F> void Together(size_t n, F&& work) {
    const size_t many = std::max<size_t>(1, std::min<size_t>(n, std::clamp(std::thread::hardware_concurrency(), 1u, 8u)));
    auto part = [&](size_t i) { try { for (size_t k = i; k < n; k += many) work(k); } catch (const std::exception&) {} };      // out of memory: that piece stays empty
    std::vector<std::thread> t;
    for (size_t i = 1; i < many; ++i) t.emplace_back(part, i);
    part(0);
    for (auto& x : t) x.join();
}

uint64_t Be(const char* p, int n) { uint64_t v = 0; for (int i = 0; i < n; ++i) v = v << 8 | uint8_t(p[i]); return v; }

// Reads forward through the file in small steps.
class Cursor {
public:
    Cursor(const File& f, uint64_t at, bool wide) : f_(f), at_(at), wide_(wide) {}
    std::string Take(size_t n) {
        if (at_ < base_ || at_ + n > base_ + buf_.size()) { buf_ = f_.At(at_, std::max<size_t>(n, 4096)); base_ = at_; }
        const size_t p = size_t(at_ - base_);
        at_ += n;
        if (p + n > buf_.size()) { bad = true; return std::string(n, 0); }
        return buf_.substr(p, n);
    }
    uint32_t U32() { return uint32_t(Be(Take(4).data(), 4)); }
    uint64_t Ptr() { return wide_ ? Be(Take(8).data(), 8) : U32(); }
    std::string Str() { const uint32_t n = U32(); if (!n || n > 100000) { bad |= n != 0; return {}; } std::string s = Take(n); while (!s.empty() && !s.back()) s.pop_back(); return s; }
    void Skip(uint64_t n) { at_ += n; }
    uint64_t At() const { return at_; }
    bool bad = false;

private:
    const File& f_;
    uint64_t at_, base_ = 0;
    std::string buf_;
    bool wide_;
};

struct Layer {
    int w = 0, h = 0, x = 0, y = 0;
    uint32_t type = 0, mode = 0, composite = 0, space = 0, blend = 0;
    std::string name;
    float opacity = 1;
    bool visible = true, group = false, masked = true, text = false;
    size_t depth = 0;
    uint64_t pixels = 0, mask = 0;
};
struct Doc {
    int w = 0, h = 0;
    uint32_t base = 0, version = 0, precision = 150;
    uint8_t packing = 0;
    bool wide = false;
    std::vector<uint8_t> colours;
    std::string icc;
    std::vector<Layer> layers;        // the top one first; what is in a folder follows it
    int Bytes() const { return precision < 200 ? 1 : precision < 300 ? 2 : precision < 400 ? 4 : precision < 600 ? 2 : precision < 700 ? 4 : 8; }
    bool Float() const { return precision >= 500; }
    bool Linear() const { return precision % 100 == 0; }
};

bool Parse(const File& f, Doc& d, const std::function<bool()>& stop) {
    const std::string head = f.At(0, 14);
    if (head.size() != 14 || head.compare(0, 9, "gimp xcf ") || head[13]) return false;
    d.version = head[9] == 'v' ? uint32_t(atoi(head.c_str() + 10)) : 0;
    d.wide = d.version >= 11;
    Cursor c(f, 14, d.wide);
    d.w = int(c.U32()); d.h = int(c.U32());
    d.base = c.U32();
    if (c.bad || d.w <= 0 || d.h <= 0 || d.w > 524288 || d.h > 524288 || d.base > 2) return false;
    if (d.version >= 4) {
        d.precision = c.U32();
        static constexpr uint32_t v4[] = {150, 250, 300, 500, 600}, v5[] = {500, 550, 600, 650};
        if (d.version == 4) d.precision = d.precision < 5 ? v4[d.precision] : 0;
        else if (d.version < 7 && d.precision >= 400) d.precision = d.precision <= 550 && d.precision % 50 == 0 ? v5[(d.precision - 400) / 50] : 0;
        if (d.precision < 100 || d.precision > 799) return false;
    }
    for (;;) {
        const uint32_t type = c.U32(), len = c.U32();
        if (c.bad) return false;
        if (!type) break;
        const uint64_t next = c.At() + len;
        if (type == 1) {      // the colours of an indexed picture
            const uint32_t n = c.U32();
            if (n <= 256) { const std::string s = c.Take(n * 3); d.colours.assign(s.begin(), s.end()); }
        }
        if (type == 17) d.packing = uint8_t(c.Take(1)[0]);
        else if (type == 21) while (!c.bad && c.At() + 12 < next) {
            const std::string name = c.Str();
            c.U32();
            const uint32_t n = c.U32();
            if (name == "icc-profile" && n < (16u << 20)) d.icc = c.Take(n); else c.Skip(n);
        }
        c.Skip(next - c.At());
    }
    if (d.packing > 2) return false;
    std::vector<uint64_t> at;
    for (uint64_t p; (p = c.Ptr()) != 0 && !c.bad && at.size() < kLayers;) at.push_back(p);
    for (const uint64_t p : at) {
        if (stop()) return false;
        Cursor k(f, p, d.wide);
        Layer l;
        l.w = int(k.U32()); l.h = int(k.U32()); l.type = k.U32(); l.name = k.Str();
        if (k.bad || l.w <= 0 || l.h <= 0 || l.w > 524288 || l.h > 524288 || l.type > 5) continue;
        for (;;) {
            const uint32_t type = k.U32(), len = k.U32();
            if (k.bad || !type) break;
            const uint64_t next = k.At() + len;
            if (type == 6) l.opacity = float(std::min(k.U32(), 255u)) / 255;
            else if (type == 33) { const uint32_t v = k.U32(); float o; memcpy(&o, &v, 4); if (o >= 0 && o <= 1) l.opacity = o; }
            else if (type == 7) l.mode = k.U32();
            else if (type == 8) l.visible = k.U32() != 0;
            else if (type == 11) l.masked = k.U32() != 0;
            else if (type == 15) { l.x = int(k.U32()); l.y = int(k.U32()); }
            else if (type == 29) l.group = true;
            else if (type == 30) l.depth = std::clamp<size_t>(len / 4, 1, 64) - 1;
            else if (type == 35) l.composite = uint32_t(std::abs(std::clamp(int(k.U32()), -9, 9)));      // below zero: chosen by GIMP itself
            else if (type == 36) l.space = uint32_t(std::abs(std::clamp(int(k.U32()), -9, 9)));
            else if (type == 37) l.blend = uint32_t(std::abs(std::clamp(int(k.U32()), -9, 9)));
            else if (type == 21) { const std::string s = f.At(k.At(), std::min(len, 64u)); l.text = s.find("gimp-text-layer") != s.npos; }
            k.Skip(next - k.At());
        }
        l.pixels = k.Ptr();
        if (const uint64_t at = k.Ptr()) {      // a mask is a channel with a name and properties of its own
            Cursor m(f, at, d.wide);
            const uint32_t w = m.U32(), h = m.U32();
            m.Str();
            for (uint32_t type; !m.bad && (type = m.U32()) != 0;) { const uint32_t len = m.U32(); m.Skip(len); }
            m.U32();
            if (!m.bad && w == uint32_t(l.w) && h == uint32_t(l.h)) l.mask = m.Ptr();
        }
        if (!k.bad && std::abs(int64_t(l.x)) < 10000000 && std::abs(int64_t(l.y)) < 10000000) d.layers.push_back(std::move(l));
    }
    return !d.layers.empty();
}

// ---------------------------------------------------------------- colours
float ToLinear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
float ToGamma(float v) { return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f; }
struct Curves {
    std::array<float, 4098> dec, enc;      // enc over the square root, where it is nearly straight
    Curves() { for (size_t i = 0; i < dec.size(); ++i) { const float t = float(i) / 4096; dec[i] = ToLinear(t); enc[i] = ToGamma(t * t); } }
    static float Look(const std::array<float, 4098>& a, float t) { t = std::clamp(t, 0.f, 1.f) * 4096; const size_t i = size_t(t); return a[i] + (a[i + 1] - a[i]) * (t - float(i)); }
    float Dec(float v) const { return Look(dec, v); }
    float Enc(float v) const { return Look(enc, std::sqrt(std::max(v, 0.f))); }
};
const Curves& Curve() { static const Curves c; return c; }

struct Px { float c[3], a; };     // red, green, blue in linear light, not multiplied

// ---------------------------------------------------------------- the tiles of a layer or a mask
class Tiles {
public:
    Tiles(const File& f, const Doc& d, uint64_t at, int w, int h) : f_(f), packing_(d.packing) {
        Cursor c(f, at, d.wide);
        w_ = int(c.U32()); h_ = int(c.U32()); bpp = int(c.U32());
        const uint64_t level = c.Ptr();
        if (c.bad || w_ != w || h_ != h || bpp < 1 || bpp > 32) return;
        Cursor l(f, level, d.wide);
        l.U32(); l.U32();
        cols_ = (w + kTile - 1) / kTile;
        const size_t n = size_t(cols_) * size_t((h + kTile - 1) / kTile);
        if (uint64_t(n) * 4 > f.Size()) return;
        at_.reserve(n);
        for (size_t i = 0; i < n; ++i) { const uint64_t p = l.Ptr(); if (!p || l.bad) return; at_.push_back(p); }
        ok = true;
    }
    bool ok = false;
    int bpp = 0;
    // Tile col of row, its pixels one after another.
    bool Get(int col, int row, std::string& out, int& w, int& h) const {
        w = std::min(kTile, w_ - col * kTile);
        h = std::min(kTile, h_ - row * kTile);
        const size_t n = size_t(w) * size_t(h), all = n * size_t(bpp);
        const uint64_t at = at_[size_t(row) * size_t(cols_) + size_t(col)];
        out.assign(all, 0);
        const std::string s = f_.At(at, packing_ ? all + all / 2 + 1024 : all);
        if (packing_ == 0) { if (s.size() < all) return false; out = s; return true; }
        if (packing_ == 2) { out.clear(); return s.size() > 2 && zip::Inflate(reinterpret_cast<const uint8_t*>(s.data()) + 2, s.size() - 2, out, all) && out.size() == all; }
        size_t p = 0;
        const size_t step = size_t(bpp);
        for (int b = 0; b < bpp; ++b) for (size_t i = 0; i < n;) {      // every byte of the pixels on its own
            if (p >= s.size()) return false;
            const uint8_t op = uint8_t(s[p++]);
            size_t len = op >= 128 ? 256u - op : op + 1u;
            if (len == 128) { if (p + 2 > s.size()) return false; len = size_t(Be(&s[p], 2)); p += 2; }
            if (len > n - i || p + (op >= 128 ? len : 1) > s.size()) return false;
            char* o = &out[i * step + size_t(b)];
            if (op >= 128) { for (size_t k = 0; k < len; ++k) o[k * step] = s[p + k]; p += len; }
            else { for (size_t k = 0; k < len; ++k) o[k * step] = s[p]; ++p; }
            i += len;
        }
        return true;
    }

private:
    const File& f_;
    uint8_t packing_;
    int w_ = 0, h_ = 0, cols_ = 0;
    std::vector<uint64_t> at_;
};

float Half(uint32_t h) {
    const uint32_t e = h >> 10 & 31, m = h & 1023;
    const float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? 1.f : std::ldexp(float(m | 1024), int(e) - 25);
    return h & 0x8000 ? -v : v;
}

class Painter {
public:
    Painter(const File& f, const Doc& d, UINT w, UINT h, const std::function<bool()>& stop) : f_(f), d_(d), w_(w), h_(h), stop_(stop) {
        for (int i = 0; i < 256; ++i) { const float t = float(i) / 255; plain_[size_t(i)] = uint8_t(i); light_[size_t(i)] = uint8_t(std::lround(ToGamma(t) * 255)); }
    }
    HRESULT hr = S_OK;

    // A layer on the whole canvas, premultiplied and at the size asked for. lone: as it is, without its mask.
    bool Pixels(const Layer& l, bool lone, std::vector<uint8_t>& out) {
        Tiles t(f_, d_, l.pixels, l.w, l.h);
        const int size = d_.Bytes(), n = l.type == 0 ? 3 : l.type == 1 ? 4 : l.type == 2 || l.type == 4 ? 1 : 2;
        const bool mask = l.mask && l.masked && !lone;
        if (!t.ok || t.bpp != n * (l.type >= 4 ? 1 : size)) return false;
        std::unique_ptr<Tiles> m;
        if (mask) { m = std::make_unique<Tiles>(f_, d_, l.mask, l.w, l.h); if (!m->ok || m->bpp != size) m.reset(); }
        Shrink to(d_.w, d_.h, w_, h_);
        const size_t row = size_t(d_.w) * 4;
        constexpr int kAtOnce = 16;                      // bands of tiles
        std::vector<uint8_t> strip(row * kTile * kAtOnce);
        const bool easy = l.type < 2 && size == 1 && !d_.Linear();
        const int c0 = l.x < 0 ? -l.x / kTile : 0, c1 = (std::min<int64_t>(l.w, int64_t(d_.w) - l.x) + kTile - 1) / kTile > 0 ? int((std::min<int64_t>(l.w, int64_t(d_.w) - l.x) + kTile - 1) / kTile) : 0;
        int have = -1;
        for (int y = 0; y < d_.h; ++y) {
            const int64_t ly = int64_t(y) - l.y;
            if (ly < 0 || ly >= l.h) { to.Row(y, nullptr); continue; }
            const int band = int(ly / kTile), first = band / kAtOnce * kAtOnce;
            if (first != have) {
                if (stop_()) { hr = E_ABORT; return false; }
                have = first;
                Together(size_t(std::min(kAtOnce, (l.h + kTile - 1) / kTile - first)), [&](size_t which) {
                const int now = first + int(which);
                uint8_t* const base = &strip[which * row * kTile];
                std::string a, b;
                std::fill(base, base + row * kTile, uint8_t(0));
                for (int c = c0; c < c1; ++c) {
                    int w = 0, h = 0;
                    if (!t.Get(c, now, a, w, h)) continue;           // a damaged tile stays empty
                    const bool cover = m && m->Get(c, now, b, w, h);
                    const int64_t x0 = int64_t(l.x) + c * kTile;
                    if (easy && !cover) {
                        for (int j = 0; j < h; ++j) {
                            const int i0 = int(std::max<int64_t>(0, -x0)), i1 = int(std::min<int64_t>(w, d_.w - x0));
                            const auto* s = reinterpret_cast<const uint8_t*>(a.data()) + (size_t(j) * size_t(w) + size_t(i0)) * size_t(n);
                            uint8_t* o = base + size_t(j) * row + size_t(x0 + i0) * 4;
                            for (int i = i0; i < i1; ++i, s += n, o += 4) {
                                const uint32_t v = n == 4 ? s[3] : 255;
                                if (v == 255) { o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = 255; }
                                else if (v) { o[0] = uint8_t((s[2] * v + 127) / 255); o[1] = uint8_t((s[1] * v + 127) / 255); o[2] = uint8_t((s[0] * v + 127) / 255); o[3] = uint8_t(v); }
                            }
                        }
                        continue;
                    }
                    for (int j = 0; j < h; ++j) for (int i = int(std::max<int64_t>(0, -x0)); i < w && x0 + i < d_.w; ++i) {
                        const size_t at = size_t(j) * size_t(w) + size_t(i);
                        Pixel(l.type, n, size, a.data() + at * size_t(t.bpp), cover ? Sample(b.data() + at * size_t(size), true) : 255, base + size_t(j) * row + size_t(x0 + i) * 4);
                    }
                }
                });
            }
            to.Row(y, &strip[size_t(ly - int64_t(first) * kTile) * row]);
        }
        to.Flush();
        out = std::move(to.px);
        return true;
    }

    // Layers [i, end) of one folder onto what is there.
    bool Paint(size_t i, size_t end, size_t depth, std::vector<Px>& on, int nest = 0) {
        std::vector<std::pair<size_t, size_t>> kids;
        while (i < end) { size_t e = i + 1; while (e < end && d_.layers[e].depth > depth) ++e; kids.push_back({i, e}); i = e; }
        for (size_t k = kids.size(); k-- > 0;) {
            const auto [at, to] = kids[k];
            const Layer& l = d_.layers[at];
            if (!l.visible || l.opacity <= 0) continue;
            if (stop_()) { hr = E_ABORT; return false; }
            std::vector<uint8_t> px;
            if (l.group) {
                if (nest > 12) { hr = E_OUTOFMEMORY; return false; }
                const bool through = l.mode == 61;
                std::vector<Px> in = through ? on : std::vector<Px>(on.size(), Px{});
                if (!Paint(at + 1, to, depth + 1, in, nest + 1)) return false;
                if (l.mask && l.masked) { Layer m = l; m.type = 100; if (!Mask(m, px)) px.clear(); }
                Rows(on.size(), [&](size_t from, size_t till) { for (size_t p = from; p < till; ++p) {
                    const float share = px.empty() ? l.opacity : l.opacity * float(px[p * 4 + 3]) / 255;
                    if (through) Mix(on[p], in[p], share); else Lay(l, on[p], in[p], share);
                } });
                continue;
            }
            if (!Pixels(l, false, px)) { if (FAILED(hr)) return false; continue; }
            const Curves& c = Curve();
            static const std::array<float, 256> lin = [] { std::array<float, 256> t{}; for (size_t v = 0; v < 256; ++v) t[v] = ToLinear(float(v) / 255); return t; }();
            Rows(on.size(), [&](size_t from, size_t till) { for (size_t p = from; p < till; ++p) {
                const uint8_t* s = &px[p * 4];
                if (!s[3]) { if (l.composite > 2) on[p].a = 0; continue; }
                Px q;
                q.a = float(s[3]) / 255;
                for (int n = 0; n < 3; ++n) q.c[n] = s[3] == 255 ? lin[s[2 - n]] : c.Dec(float(s[2 - n]) / float(s[3]));
                Lay(l, on[p], q, l.opacity);
            } });
        }
        return true;
    }

private:
    const File& f_;
    const Doc& d_;
    UINT w_, h_;
    const std::function<bool()>& stop_;
    std::array<uint8_t, 256> plain_, light_;

    uint8_t Sample(const char* p, bool alpha) const {   // to 8 bits with the usual curve
        const bool curve = d_.Linear() && !alpha;
        float v;
        switch (d_.Bytes()) {
        case 1: return curve ? light_[uint8_t(*p)] : uint8_t(*p);
        case 2: v = d_.Float() ? Half(uint32_t(Be(p, 2))) : float(Be(p, 2)) / 65535; break;
        case 4: if (d_.Float()) { const uint32_t u = uint32_t(Be(p, 4)); memcpy(&v, &u, 4); } else v = float(double(Be(p, 4)) / 4294967295.0); break;
        default: { const uint64_t u = Be(p, 8); double w; memcpy(&w, &u, 8); v = float(w); }
        }
        if (!(v > 0)) return 0;
        return uint8_t(std::min(v >= 1 ? 1.f : curve ? Curve().Enc(v) : v, 1.f) * 255 + .5f);
    }
    void Pixel(uint32_t type, int n, int size, const char* p, uint32_t cover, uint8_t* o) const {
        uint32_t a = 255, r, g, b;
        if (type >= 4) {
            const size_t i = size_t(uint8_t(p[0])) * 3;
            if (type == 5) a = uint8_t(p[1]) > 127 ? 255 : 0;
            if (i + 3 <= d_.colours.size()) { r = d_.colours[i]; g = d_.colours[i + 1]; b = d_.colours[i + 2]; } else r = g = b = uint8_t(p[0]);
        } else {
            r = Sample(p, false);
            if (n >= 3) { g = Sample(p + size, false); b = Sample(p + size * 2, false); } else g = b = r;
            if (n == 2 || n == 4) a = Sample(p + size * (n - 1), true);
        }
        a = (a * cover + 127) / 255;
        o[0] = uint8_t((b * a + 127) / 255); o[1] = uint8_t((g * a + 127) / 255); o[2] = uint8_t((r * a + 127) / 255); o[3] = uint8_t(a);
    }
    bool Mask(const Layer& l, std::vector<uint8_t>& out) {   // of a folder: how much of it shows
        Tiles m(f_, d_, l.mask, l.w, l.h);
        if (!m.ok || m.bpp != d_.Bytes()) return false;
        Shrink to(d_.w, d_.h, w_, h_);
        std::vector<uint8_t> strip(size_t(d_.w) * 4 * kTile);
        std::string b;
        int have = -1;
        for (int y = 0; y < d_.h; ++y) {
            const int64_t ly = int64_t(y) - l.y;
            if (ly < 0 || ly >= l.h) { to.Row(y, nullptr); continue; }
            if (int(ly / kTile) != have) {
                have = int(ly / kTile);
                std::fill(strip.begin(), strip.end(), uint8_t(0));
                for (int c = 0; c * kTile < l.w; ++c) {
                    int w = 0, h = 0;
                    if (int64_t(l.x) + c * kTile >= d_.w || int64_t(l.x) + (c + 1) * kTile <= 0 || !m.Get(c, have, b, w, h)) continue;
                    for (int j = 0; j < h; ++j) for (int i = 0; i < w; ++i) if (const int64_t x = int64_t(l.x) + c * kTile + i; x >= 0 && x < d_.w) strip[(size_t(j) * size_t(d_.w) + size_t(x)) * 4 + 3] = Sample(b.data() + (size_t(j) * size_t(w) + size_t(i)) * size_t(d_.Bytes()), true);
                }
            }
            to.Row(y, &strip[size_t(ly % kTile) * size_t(d_.w) * 4]);
        }
        to.Flush();
        out = std::move(to.px);
        return true;
    }

    template <class F> static void Rows(size_t n, F&& work) {
        const size_t one = 64 << 10, parts = (n + one - 1) / one;
        Together(parts, [&](size_t k) { work(k * one, std::min(n, (k + 1) * one)); });
    }
    static void Mix(Px& on, const Px& to, float k) {
        const float a = on.a * (1 - k) + to.a * k;
        if (a > 0) for (int i = 0; i < 3; ++i) on.c[i] = (on.c[i] * on.a * (1 - k) + to.c[i] * to.a * k) / a;
        on.a = a;
    }

    static float Lum(const float* c) { return 0.22248840f * c[0] + 0.71690369f * c[1] + 0.06060791f * c[2]; }
    static void Lab(const float* c, float* o) {     // of linear colours, D50
        const float x = 0.43603516f * c[0] + 0.38511658f * c[1] + 0.14305115f * c[2], y = Lum(c), z = 0.01391602f * c[0] + 0.09706116f * c[1] + 0.71392822f * c[2];
        auto f = [](float t) { return t > 216.f / 24389 ? std::cbrt(t) : (24389.f / 27 * t + 16) / 116; };
        const float fx = f(x / 0.964202881f), fy = f(y), fz = f(z / 0.824905396f);
        o[0] = 116 * fy - 16; o[1] = 500 * (fx - fy); o[2] = 200 * (fy - fz);
    }
    static void UnLab(const float* l, float* c) {
        const float fy = (l[0] + 16) / 116, fx = fy + l[1] / 500, fz = fy - l[2] / 200;
        auto g = [](float t) { return t * t * t > 216.f / 24389 ? t * t * t : (116 * t - 16) / (24389.f / 27); };
        const float x = g(fx) * 0.964202881f, y = l[0] > 8 ? fy * fy * fy : l[0] / (24389.f / 27), z = g(fz) * 0.824905396f;
        c[0] = 3.134274799724f * x - 1.617275708956f * y - 0.490724283042f * z;
        c[1] = -0.978795575994f * x + 1.916161689117f * y + 0.033453331711f * z;
        c[2] = 0.071976988401f * x - 0.228984974402f * y + 1.405718224383f * z;
    }
    static void Hsv(const float* c, float* o) {
        const float hi = std::max({c[0], c[1], c[2]}), lo = std::min({c[0], c[1], c[2]}), d = hi - lo;
        o[2] = hi; o[1] = hi > 0 ? d / hi : 0;
        o[0] = d <= 0 ? 0 : hi == c[0] ? (c[1] - c[2]) / d : hi == c[1] ? 2 + (c[2] - c[0]) / d : 4 + (c[0] - c[1]) / d;
        if (o[0] < 0) o[0] += 6;
    }
    static void UnHsv(const float* o, float* c) {
        const int i = int(o[0]) % 6;
        const float f = o[0] - std::floor(o[0]), v = o[2], p = v * (1 - o[1]), q = v * (1 - o[1] * f), t = v * (1 - o[1] * (1 - f));
        const float r[6][3] = {{v, t, p}, {q, v, p}, {p, v, t}, {p, q, v}, {t, p, v}, {v, p, q}};
        for (int k = 0; k < 3; ++k) c[k] = r[i][k];
    }
    static void Hsl(const float* c, float* o) {
        const float hi = std::max({c[0], c[1], c[2]}), lo = std::min({c[0], c[1], c[2]}), d = hi - lo;
        float h[3];
        Hsv(c, h);
        o[0] = h[0]; o[2] = (hi + lo) / 2;
        o[1] = d <= 0 ? 0 : o[2] <= .5f ? d / (hi + lo) : d / (2 - hi - lo);
    }
    static void UnHsl(const float* o, float* c) {
        const float v = o[2] <= .5f ? o[2] * (1 + o[1]) : o[2] + o[1] - o[2] * o[1], h[3] = {o[0], v > 0 ? 2 * (v - o[2]) / v : 0, v};
        UnHsv(h, c);
    }

    // One channel of the simple modes. b: below, s: the layer.
    static float One(uint32_t mode, float b, float s) {
        switch (mode) {
        case 30: return b * s;
        case 31: return 1 - (1 - b) * (1 - s);
        case 32: return std::abs(b - s);
        case 33: return b + s;
        case 34: return b - s;
        case 35: return std::min(b, s);
        case 36: return std::max(b, s);
        case 41: return s > 1e-6f ? std::min(b / s, 1.f) : b > 1e-6f ? 1.f : 0.f;
        case 42: return s < 1 ? std::min(b / (1 - s), 1.f) : b > 0 ? 1.f : 0.f;
        case 43: return s > 0 ? std::max(1 - (1 - b) / s, 0.f) : b >= 1 ? 1.f : 0.f;
        case 44: return s > .5f ? std::min(1 - (1 - b) * (1 - (s - .5f) * 2), 1.f) : std::min(b * s * 2, 1.f);
        case 45: return (1 - b) * b * s + b * (1 - (1 - b) * (1 - s));
        case 46: return b - s + .5f;
        case 47: return b + s - .5f;
        case 23: return b < .5f ? 2 * b * s : 1 - 2 * (1 - s) * (1 - b);
        case 48: return s <= .5f ? (s > 0 ? std::max(1 - (1 - b) / (2 * s), 0.f) : b >= 1 ? 1.f : 0.f) : s < 1 ? std::min(b / (2 * (1 - s)), 1.f) : b > 0 ? 1.f : 0.f;
        case 49: return s > .5f ? std::max(b, 2 * (s - .5f)) : std::min(b, 2 * s);
        case 50: return b + 2 * s - 1;
        case 51: return b + s < 1 ? 0.f : 1.f;
        case 52: return .5f - 2 * (b - .5f) * (s - .5f);
        case 53: return b + s - 1;
        default: return s;
        }
    }
    static void Lay(const Layer& l, Px& on, const Px& s, float opacity) {
        static constexpr uint8_t now[23] = {28, 28, 29, 30, 31, 45, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 57};     // the older modes by their newer numbers
        const bool old = l.mode < 23;
        const uint32_t mode = old ? now[l.mode] : l.mode;
        float la = s.a * opacity;
        const float ba = on.a;
        const bool behind = mode == 29;
        const bool simple = mode == 28 || mode == 59 || behind || mode > 60 || mode == 61;
        const bool gammaComposite = l.space ? l.space == 2 : old;
        if (simple && la >= 1 && l.composite < 2 && !behind) { on = s; on.a = 1; return; }
        if (mode == 57 && old) la = s.a * opacity;
        if (mode == 57 || mode == 58) {      // erase
            on.a = ba * (1 - la);
            return;
        }
        if (mode == 60) { on.a = ba * (1 - la); return; }
        const uint32_t how = l.composite ? l.composite : simple ? 1u : 2u;
        if (la <= 0 && how < 3) return;
        const Curves& c = Curve();
        // The mixed colour, in linear light.
        float mix[3];
        const bool light = l.blend ? l.blend == 1 : !old && (mode == 30 || mode == 33 || mode == 34 || mode == 41 || mode == 56 || (mode >= 24 && mode <= 27) || simple);
        if (simple) for (int i = 0; i < 3; ++i) mix[i] = s.c[i];
        else if (mode >= 24 && mode <= 27) {
            float x[3], y[3];
            Lab(on.c, x); Lab(s.c, y);
            const float cx = std::hypot(x[1], x[2]), cy = std::hypot(y[1], y[2]);
            if (mode == 27) x[0] = y[0];
            else if (mode == 26) { x[1] = y[1]; x[2] = y[2]; }
            else if (mode == 24) { if (cy > 1e-3f) { x[1] = y[1] / cy * cx; x[2] = y[2] / cy * cx; } }
            else { if (cx > 1e-3f) { x[1] *= cy / cx; x[2] *= cy / cx; } }
            UnLab(x, mix);
        } else {
            float b[3], t[3];
            for (int i = 0; i < 3; ++i) { b[i] = light ? on.c[i] : c.Enc(on.c[i]); t[i] = light ? s.c[i] : c.Enc(s.c[i]); }
            if (mode == 37 || mode == 38 || mode == 40) {
                float x[3], y[3];
                Hsv(b, x); Hsv(t, y);
                if (mode == 37) { if (y[1] > 0) x[0] = y[0]; else x[1] = 0; } else if (mode == 38) x[1] = y[1]; else x[2] = y[2];
                UnHsv(x, mix);
            } else if (mode == 39) { float x[3], y[3]; Hsl(b, x); Hsl(t, y); x[0] = y[0]; x[1] = y[1]; UnHsl(x, mix); }
            else if (mode == 54 || mode == 55) { const bool below = (Lum(on.c) <= Lum(s.c)) == (mode == 54); for (int i = 0; i < 3; ++i) mix[i] = below ? b[i] : t[i]; }
            else if (mode == 56) { const float x = Lum(on.c), k = x > 1e-6f ? Lum(s.c) / x : 0; for (int i = 0; i < 3; ++i) mix[i] = b[i] * k; }
            else for (int i = 0; i < 3; ++i) mix[i] = One(mode, b[i], t[i]);
            if (!light) for (int i = 0; i < 3; ++i) mix[i] = c.Dec(mix[i]);
        }
        for (float& v : mix) v = std::clamp(v, 0.f, 1.f);
        if (old && !simple) {      // the older modes never reach over the edge of what is below
            const float k0 = std::min(ba, s.a) * opacity, a = ba + (1 - ba) * k0, k = a > 0 ? k0 / a : 0;
            for (int i = 0; i < 3; ++i) on.c[i] = c.Dec(c.Enc(mix[i]) * k + c.Enc(on.c[i]) * (1 - k));
            return;
        }
        float a, wb, ws, wm;   // the shares of below, the layer and the mixed colour
        switch (how) {
        case 2: a = ba; wb = ba * (1 - la); ws = 0; wm = ba * la; break;
        case 3: a = la; wb = 0; ws = la * (1 - ba); wm = la * ba; break;
        case 4: a = ba * la; wb = ws = 0; wm = a; break;
        default: a = ba + la - ba * la; wb = ba * (1 - la); ws = la * (1 - ba); wm = la * ba;
        }
        if (behind) { wb = ba; ws = la * (1 - ba); wm = 0; }
        if (a > 0) for (int i = 0; i < 3; ++i) {
            if (gammaComposite) on.c[i] = c.Dec((c.Enc(on.c[i]) * wb + c.Enc(s.c[i]) * ws + c.Enc(mix[i]) * wm) / a);
            else on.c[i] = (on.c[i] * wb + s.c[i] * ws + mix[i] * wm) / a;
        }
        on.a = a;
    }
};

const wchar_t* ModeName(uint32_t m) {
    static const wchar_t* const names[] = {L"Normal", L"Dissolve", L"Behind", L"Multiply", L"Screen", L"Overlay", L"Difference", L"Addition", L"Subtract", L"Darken only", L"Lighten only", L"HSV hue", L"HSV saturation", L"HSL color", L"HSV value", L"Divide",
        L"Dodge", L"Burn", L"Hard light", L"Soft light", L"Grain extract", L"Grain merge", L"Color erase", L"Overlay", L"LCh hue", L"LCh chroma", L"LCh color", L"LCh lightness", L"Normal", L"Behind", L"Multiply", L"Screen", L"Difference", L"Addition", L"Subtract",
        L"Darken only", L"Lighten only", L"HSV hue", L"HSV saturation", L"HSL color", L"HSV value", L"Divide", L"Dodge", L"Burn", L"Hard light", L"Soft light", L"Grain extract", L"Grain merge", L"Vivid light", L"Pin light", L"Linear light", L"Hard mix",
        L"Exclusion", L"Linear burn", L"Luma darken only", L"Luma lighten only", L"Luminance", L"Color erase", L"Erase", L"Merge", L"Split", L"Pass through"};
    return m < std::size(names) ? names[m] : L"Unknown";
}

} // namespace

bool ReadLayers(const std::wstring& path, PsdDoc& doc, const std::function<bool()>& stop) {
    const File f(path);
    Doc d;
    if (!f.Ok() || !Parse(f, d, stop)) return false;
    doc.package = doc.plain = true;
    doc.space = "xcf";
    doc.width = d.w; doc.height = d.h;
    doc.channels = 4; doc.depth = 8; doc.mode = 3;
    doc.about = std::wstring(L"GIMP, ") + (d.base == 2 ? L"indexed" : d.base == 1 ? L"grayscale" : L"RGB") + (d.base == 2 ? L"" : L", " + std::to_wstring(d.Bytes() * 8) + L"-bit" + (d.Float() ? L" float" : L""));
    for (size_t i = d.layers.size(); i-- > 0;) {
        const Layer& s = d.layers[i];
        PsdLayer l;
        l.name = Utf8ToWide(s.name.c_str(), std::min<size_t>(s.name.size(), 300));
        l.left = s.x; l.top = s.y; l.right = s.x + s.w; l.bottom = s.y + s.h;
        l.opacity = uint8_t(std::lround(s.opacity * 255));
        l.hidden = !s.visible;
        l.kind = s.group ? PsdLayer::Group : s.text ? PsdLayer::Text : PsdLayer::Pixel;
        l.depth = int(s.depth);
        l.blendText = ModeName(s.mode);
        l.member = std::to_wstring(i);
        l.drawable = !s.group;
        doc.layers.push_back(std::move(l));
    }
    return true;
}

HRESULT Draw(IWICImagingFactory* wic, const std::wstring& path, const PsdDoc& doc, int layer, UINT outW, UINT outH, const std::function<bool()>& stop, ComPtr<IWICBitmap>& out) {
    const File f(path);
    Doc d;
    if (!f.Ok() || !Parse(f, d, stop)) return stop() ? E_ABORT : E_FAIL;
    if (!outW || !outH || outW > UINT(d.w) || outH > UINT(d.h)) return E_INVALIDARG;
    const size_t n = size_t(outW) * outH;
    if (n > (100u << 20)) return E_OUTOFMEMORY;
    Painter p(f, d, outW, outH, stop);
    std::vector<uint8_t> px;
    if (layer >= 0) {
        const size_t i = layer < int(doc.layers.size()) ? size_t(_wtoi(doc.layers[size_t(layer)].member.c_str())) : d.layers.size();
        if (i >= d.layers.size() || d.layers[i].group) return E_NOTIMPL;
        if (!p.Pixels(d.layers[i], true, px)) return FAILED(p.hr) ? p.hr : E_FAIL;
    } else {
        std::vector<Px> on(n, Px{});
        if (!p.Paint(0, d.layers.size(), 0, on)) return FAILED(p.hr) ? p.hr : E_FAIL;
        px.resize(n * 4);
        const Curves& c = Curve();
        Together(outH, [&](size_t y) { for (size_t i = y * outW, end = i + outW; i < end; ++i) {
            const float a = std::clamp(on[i].a, 0.f, 1.f) * 255;
            for (size_t k = 0; k < 3; ++k) px[i * 4 + 2 - k] = uint8_t(c.Enc(std::clamp(on[i].c[k], 0.f, 1.f)) * a + .5f);
            px[i * 4 + 3] = uint8_t(a + .5f);
        } });
    }
    const HRESULT made = wic->CreateBitmapFromMemory(outW, outH, GUID_WICPixelFormat32bppPBGRA, outW * 4, UINT(px.size()), px.data(), &out);
    if (SUCCEEDED(made) && !d.Linear() && d.icc.find("srgbtrc") == d.icc.npos && d.icc.find("sRGB") == d.icc.npos) ToSrgb(wic, d.icc, out);
    return made;
}

} // namespace glimpse::fil::xcf
