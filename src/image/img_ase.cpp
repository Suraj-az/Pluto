// Pluto image module - Aseprite sprites (img_ase.h).
#include "image/img_ase.h"
#include "core/util.h"
#include "files/fil_picture.h"
#include "files/fil_zip.h"
#include "image/img_common.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::img {
namespace {

using fil::Le16;
using fil::Le32;
constexpr uint64_t kMaxCanvas = 16ull << 20;     // pixels: what the animation composer takes
constexpr uint64_t kMaxCel = 64ull << 20;        // bytes of one unpacked picture
constexpr uint32_t kGroup = 1, kTiles = 2;
constexpr uint32_t kVisible = 1, kBackground = 8, kReference = 64;

const wchar_t* const kBlend[] = {L"Normal", L"Multiply", L"Screen", L"Overlay", L"Darken", L"Lighten", L"Colour dodge", L"Colour burn", L"Hard light", L"Soft light",
                                 L"Difference", L"Exclusion", L"Hue", L"Saturation", L"Colour", L"Luminosity", L"Addition", L"Subtract", L"Divide"};

int Mul(int a, int b) { const int t = a * b + 128; return ((t >> 8) + t) >> 8; }   // of 255
int Div(int a, int b) { return (a * 255 + b / 2) / b; }
int Screen(int b, int s) { return b + s - Mul(b, s); }
int Hard(int b, int s) { return s < 128 ? Mul(b, s * 2) : Screen(b, s * 2 - 255); }
int Soft(int bi, int si) {
    const double b = bi / 255.0, s = si / 255.0, d = b <= 0.25 ? ((16 * b - 12) * b + 4) * b : std::sqrt(b);
    return int((s <= 0.5 ? b - (1 - 2 * s) * b * (1 - b) : b + (2 * s - 1) * (d - b)) * 255 + 0.5);
}

struct Tone { double r, g, b; };
double Lum(const Tone& c) { return 0.3 * c.r + 0.59 * c.g + 0.11 * c.b; }
double Sat(const Tone& c) { return std::max({c.r, c.g, c.b}) - std::min({c.r, c.g, c.b}); }
Tone SetLum(Tone c, double l) {
    const double d = l - Lum(c);
    c = {c.r + d, c.g + d, c.b + d};
    const double y = Lum(c), lo = std::min({c.r, c.g, c.b}), hi = std::max({c.r, c.g, c.b});
    if (lo < 0) for (double* v : {&c.r, &c.g, &c.b}) *v = y + (*v - y) * y / (y - lo);
    if (hi > 1) for (double* v : {&c.r, &c.g, &c.b}) *v = y + (*v - y) * (1 - y) / (hi - y);
    return c;
}
// When two channels are equal, Aseprite takes one of them twice and leaves the other as it was. Its pictures look like that, so ours do.
Tone SetSat(Tone c, double s) {
    double *r = &c.r, *g = &c.g, *b = &c.b;
    auto less = [](double* x, double* y) { return *x < *y ? x : y; };
    auto more = [](double* x, double* y) { return *x > *y ? x : y; };
    double *lo = less(r, less(g, b)), *hi = more(r, more(g, b));
    double* mid = *r > *g ? (*g > *b ? g : *r > *b ? b : r) : *g > *b ? (*b > *r ? b : r) : g;
    if (*hi > *lo) { *mid = (*mid - *lo) * s / (*hi - *lo); *hi = s; }
    else *mid = *hi = 0;
    *lo = 0;
    return c;
}

int Channel(uint32_t mode, int b, int s) {
    switch (mode) {
    case 1: return Mul(b, s);
    case 2: return Screen(b, s);
    case 3: return Hard(s, b);
    case 4: return std::min(b, s);
    case 5: return std::max(b, s);
    case 6: return !b ? 0 : b >= 255 - s ? 255 : Div(b, 255 - s);
    case 7: return b == 255 ? 255 : 255 - b >= s ? 0 : 255 - Div(255 - b, s);
    case 8: return Hard(b, s);
    case 9: return Soft(b, s);
    case 10: return std::abs(b - s);
    case 11: return b + s - 2 * Mul(b, s);
    case 16: return std::min(255, b + s);
    case 17: return std::max(0, b - s);
    case 18: return !b ? 0 : b >= s ? 255 : Div(b, s);
    default: return s;
    }
}

// Straight alpha, R in the lowest byte. Over see-through parts a mode counts less, mixed the way Aseprite does it.
uint32_t Blend(uint32_t under, uint32_t over, int opacity, uint32_t mode) {
    const int sa = Mul(int(over >> 24), opacity), ba = int(under >> 24);
    if (!sa) return under;
    if (!ba) return (over & 0xFFFFFF) | uint32_t(sa) << 24;
    int b[3], s[3], m[3];
    for (int i = 0; i < 3; ++i) { b[i] = under >> i * 8 & 255; s[i] = over >> i * 8 & 255; }
    if (mode >= 12 && mode <= 15) {
        const Tone u{b[0] / 255.0, b[1] / 255.0, b[2] / 255.0}, o{s[0] / 255.0, s[1] / 255.0, s[2] / 255.0};
        const Tone t = mode == 12 ? SetLum(SetSat(o, Sat(u)), Lum(u)) : mode == 13 ? SetLum(SetSat(u, Sat(o)), Lum(u)) : mode == 14 ? SetLum(o, Lum(u)) : SetLum(u, Lum(o));
        const double v[3] = {t.r, t.g, t.b};
        for (int i = 0; i < 3; ++i) m[i] = std::clamp(int(v[i] * 255 + 1e-9), 0, 255);
    } else for (int i = 0; i < 3; ++i) m[i] = mode ? Channel(mode, b[i], s[i]) : s[i];
    const int ra = sa + ba - Mul(ba, sa);
    uint32_t out = uint32_t(ra) << 24;
    for (int i = 0; i < 3; ++i) {
        int c = b[i] + (m[i] - b[i]) * sa / ra;
        if (mode && ba < 255) {
            const int plain = b[i] + (s[i] - b[i]) * sa / ra, part = plain + int(std::lround((c - plain) * ba / 255.0));
            c = part + int(std::lround((c - part) * Mul(ba, sa) / 255.0));
        }
        out |= uint32_t(std::clamp(c, 0, 255)) << i * 8;
    }
    return out;
}

// Bounds-checked reading of one chunk.
struct In {
    const uint8_t* p;
    size_t n, at = 0;
    bool ok = true;
    const uint8_t* Take(size_t k) {
        static const uint8_t zero[16] = {};
        if (!ok || k > n - at) { ok = false; return zero; }
        const uint8_t* r = p + at;
        at += k;
        return r;
    }
    uint32_t U8() { return *Take(1); }
    uint32_t U16() { return Le16(Take(2)); }
    int S16() { return int16_t(Le16(Take(2))); }
    uint32_t U32() { return Le32(Take(4)); }
    std::wstring Text() {
        const size_t k = U16();
        if (!ok || k > n - at) { ok = false; return {}; }
        const char* s = reinterpret_cast<const char*>(p + at);
        at += k;
        std::wstring r(size_t(MultiByteToWideChar(CP_UTF8, 0, s, int(k), nullptr, 0)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s, int(k), r.data(), int(r.size()));
        for (auto& c : r) if (c < 32) c = L' ';
        return r;
    }
};

} // namespace

std::shared_ptr<Sprite> Sprite::Open(const std::wstring& path, std::wstring& err) {
    // .ase is also a colour palette and a 3D scene as text: look before reading all of it.
    uint8_t h[6]{};
    fil::File f(path);
    if (!f.Read(0, h, 6) || Le16(h + 4) != 0xA5E0) { err = L"not an Aseprite sprite"; return nullptr; }
    auto r = std::make_shared<Sprite>();
    if (!ReadWholeFile(path, r->file_, 512u << 20)) { err = L"can't read the sprite"; return nullptr; }
    return r->Parse(err) ? r : nullptr;
}

bool Sprite::Colours(const uint8_t* p, size_t n, uint32_t type, std::vector<uint32_t>& c) const {
    In in{p, n};
    if (type == 0x2019) {
        const uint32_t size = in.U32(), first = in.U32(), last = in.U32();
        in.Take(8);
        if (!in.ok || size > 65536 || first > last || last >= 65536) return false;
        c.resize(std::max<size_t>(size, last + 1), 0xFF000000);
        for (uint32_t i = first; i <= last && in.ok; ++i) {
            const uint32_t named = in.U16(), rgba = in.U32();
            if (named & 1) in.Text();
            if (in.ok) c[i] = rgba;
        }
        return true;
    }
    size_t at = 0;
    for (uint32_t k = in.U16(); k && in.ok; --k) {
        at += in.U8();
        uint32_t m = in.U8();
        if (!m) m = 256;
        for (; m && in.ok; --m, ++at) {
            uint32_t v[3];
            for (auto& x : v) { x = in.U8(); if (type == 0x0011) x = (x & 63) << 2 | (x & 63) >> 4; }
            if (!in.ok || at >= 65536) break;
            if (c.size() <= at) c.resize(at + 1, 0xFF000000);
            c[at] = 0xFF000000 | v[2] << 16 | v[1] << 8 | v[0];
        }
    }
    return true;
}

bool Sprite::Parse(std::wstring& err) {
    const uint8_t* b = file_.data();
    const size_t n = file_.size();
    err = L"the sprite is damaged";
    if (n < 144) return false;
    const uint32_t count = Le16(b + 6);
    w_ = Le16(b + 8); h_ = Le16(b + 10); depth_ = Le16(b + 12); flags_ = Le32(b + 14); clear_ = b[28];
    const uint32_t speed = Le16(b + 18);
    if (b[34] && b[35] && b[34] <= 16 && b[35] <= 16) { pixelW_ = b[34]; pixelH_ = b[35]; }
    if (!count || !w_ || !h_) return false;
    if (depth_ != 8 && depth_ != 16 && depth_ != 32) { err = L"a colour mode Pluto doesn't know"; return false; }
    if (uint64_t(W()) * H() > kMaxCanvas || W() > 16384 || H() > 16384) { err = L"the sprite is too large"; return false; }

    std::vector<uint32_t> now, old;      // colours at this point of the file
    std::shared_ptr<const std::vector<uint32_t>> shared;
    bool modern = false, changed = true;
    size_t at = 128, colourTotal = 0;
    for (uint32_t i = 0; i < count && at + 16 <= n; ++i) {
        const size_t size = Le32(b + at), end = std::min(n, at + size);
        if (size < 16 || Le16(b + at + 4) != 0xF1FA) break;
        Frame fr;
        fr.ms = Le16(b + at + 8) ? Le16(b + at + 8) : speed ? speed : 100;
        const uint32_t few = Le16(b + at + 6), many = Le32(b + at + 12);
        size_t p = at + 16;
        for (uint32_t k = many ? many : few; k && p + 6 <= end; --k) {
            const size_t len = Le32(b + p);
            const uint32_t type = Le16(b + p + 4);
            if (len < 6 || len > end - p) break;
            In in{b + p + 6, len - 6};
            switch (type) {
            case 0x0004: case 0x0011: if (!modern && Colours(in.p, in.n, type, now)) changed = true; break;
            case 0x2019:
                if (!modern) { modern = true; now.clear(); }
                if (Colours(in.p, in.n, type, now)) changed = true;
                break;
            case 0x2004: {
                Layer l;
                l.flags = in.U16(); l.kind = in.U16(); l.level = in.U16();
                in.Take(4);
                l.blend = in.U16(); l.opacity = in.U8();
                in.Take(3);
                l.name = in.Text();
                if (l.kind == kTiles) l.tiles = in.U32();
                if (!(flags_ & 1)) l.opacity = 255;
                l.shown = l.flags & kVisible;
                for (size_t j = layers_.size(), up = l.level; j-- > 0 && up;) if (layers_[j].level < up) { l.shown &= layers_[j].shown; up = layers_[j].level; }
                if (layers_.size() < 20000) layers_.push_back(std::move(l));
                break;
            }
            case 0x2005: {
                Cel c{};
                c.layer = in.U16(); c.x = in.S16(); c.y = in.S16(); c.opacity = in.U8(); c.type = in.U16(); c.z = in.S16();
                in.Take(5);
                c.at = size_t(in.p - b) + in.at; c.end = p + len;
                if (in.ok) fr.cels.push_back(c);
                break;
            }
            case 0x2007: if (in.U16() == 2) missing_.push_back(L"Its colour profile isn't applied"); break;
            case 0x2018: {
                const uint32_t m = in.U16();
                in.Take(8);
                for (uint32_t j = 0; j < m && in.ok && tags_.size() < 1000; ++j) {
                    Tag t;
                    t.from = in.U16(); t.to = in.U16(); t.way = in.U8();
                    in.Take(12);
                    t.name = in.Text();
                    if (in.ok && t.from <= t.to && t.to < count) tags_.push_back(std::move(t));
                }
                break;
            }
            case 0x2022: ++slices_; break;
            case 0x2023: {
                TileSet t;
                t.id = in.U32(); t.flags = in.U32(); t.count = in.U32(); t.w = in.U16(); t.h = in.U16();
                in.Take(16);
                in.Text();
                if (t.flags & 1) in.Take(8);
                if (t.flags & 2) { in.U32(); t.at = size_t(in.p - b) + in.at; t.end = p + len; }
                else missing_.push_back(L"Tiles kept in another file aren't shown");
                if (in.ok && t.w && t.h) sets_.push_back(std::move(t));
                break;
            }
            }
            p += len;
        }
        if (changed && (colourTotal += now.size()) > kMaxCanvas) { err = L"the sprite is too large"; return false; }
        if (changed) { shared = std::make_shared<const std::vector<uint32_t>>(now); changed = false; }
        fr.colours = shared;
        frames_.push_back(std::move(fr));
        at += size;
    }
    if (frames_.empty()) return false;
    if (frames_.size() < count) missing_.push_back(Format(L"The file ends early: %zu of %u frames", frames_.size(), count));
    for (auto& t : tags_) t.to = std::min(t.to, Frames() - 1);
    std::erase_if(tags_, [](const Tag& t) { return t.from > t.to; });
    for (auto& l : layers_) {
        if (l.kind > kTiles) { missing_.push_back(L"A layer of an unknown kind isn't shown: " + l.name); l.shown = false; }
        if (l.blend >= std::size(kBlend)) { missing_.push_back(L"An unknown blend mode is shown as Normal: " + l.name); l.blend = 0; }
    }
    if (missing_.size() > 20) missing_.resize(20);
    err.clear();
    return true;
}

bool Sprite::Unpack(size_t at, size_t end, uint64_t bytes, std::string& out) const {
    out.clear();
    if (!bytes || bytes > kMaxCel || end > file_.size() || end - at < 3 || at > end) return false;
    zip::Inflate(file_.data() + at + 2, end - at - 2, out, size_t(bytes));   // after the two bytes of zlib
    if (out.empty()) return false;
    out.resize(size_t(bytes));   // cut short: the rest stays empty
    return true;
}

// The picture of a cel, also when an earlier frame has it.
bool Sprite::Read(uint32_t frame, const Cel& c, const Cel*& real, Picture& out) {
    real = &c;
    for (int hop = 0; real->type == 1; ++hop) {
        if (hop > 8 || real->end - real->at < 2) return false;
        const uint32_t to = Le16(&file_[real->at]);
        const uint32_t layer = c.layer;
        if (to >= frames_.size() || to == frame) return false;
        const Cel* found = nullptr;
        for (auto& o : frames_[to].cels) if (o.layer == layer) found = &o;
        if (!found) return false;
        real = found;
        frame = to;
    }
    if (real->end - real->at < 4) return false;
    out.w = int(Le16(&file_[real->at])); out.h = int(Le16(&file_[real->at + 2]));
    const uint64_t px = uint64_t(out.w) * out.h;
    if (!px) return false;
    if (real->type == 0) {
        const uint64_t bytes = px * depth_ / 8;
        if (bytes > real->end - real->at - 4) return false;
        out.px.assign(reinterpret_cast<const char*>(&file_[real->at + 4]), size_t(bytes));
        return true;
    }
    if (real->type == 2) return Unpack(real->at + 4, real->end, px * depth_ / 8, out.px);
    if (real->type == 3 && real->end - real->at > 32) {
        const uint32_t bits = Le16(&file_[real->at + 4]);
        return (bits == 8 || bits == 16 || bits == 32) && Unpack(real->at + 32, real->end, px * bits / 8, out.px);
    }
    return false;
}

uint32_t Sprite::Pixel(const uint8_t* p, const std::vector<uint32_t>& colours, bool background) const {
    if (depth_ == 32) return Le32(p);
    if (depth_ == 16) return uint32_t(p[1]) << 24 | uint32_t(p[0]) * 0x010101;
    if (*p == clear_ && !background) return 0;
    return *p < colours.size() ? colours[*p] : 0;
}

void Sprite::Paint(Rgba& to, uint32_t frame, const Cel& c, const std::function<bool()>& stop) {
    const Layer& l = layers_[c.layer];
    Picture pic;
    const Cel* real = nullptr;
    if (!Read(frame, c, real, pic)) return;
    const auto& colours = *frames_[frame].colours;
    const int opacity = Mul(int(c.opacity), int(l.opacity)), W = int(w_), H = int(h_);
    const bool back = l.flags & kBackground;
    const size_t bytes = depth_ / 8;
    auto put = [&](int x, int y, const uint8_t* p) {
        if (const uint32_t v = Pixel(p, colours, back); v >> 24) { auto& d = to[size_t(y) * w_ + x]; d = Blend(d, v, opacity, l.blend); }
    };
    if (real->type != 3) {
        const auto* px = reinterpret_cast<const uint8_t*>(pic.px.data());
        for (int y = std::max(0, -c.y); y < pic.h && c.y + y < H && !stop(); ++y)
            for (int x = std::max(0, -c.x); x < pic.w && c.x + x < W; ++x) put(c.x + x, c.y + y, px + (size_t(y) * pic.w + x) * bytes);
        return;
    }
    TileSet* set = nullptr;
    for (size_t i = 0; i < sets_.size(); ++i) if (sets_[i].id == l.tiles) set = &sets_[i];
    if (!set || !set->end) return;
    if (!set->read) {
        set->read = true;
        const uint64_t tile = uint64_t(set->w) * set->h * bytes;
        if (set->count <= kMaxCel / tile) Unpack(set->at, set->end, tile * set->count, set->px);   // compared first: the product may not fit
    }
    if (set->px.empty()) return;
    const uint8_t* h = &file_[real->at + 4];
    const uint32_t bits = Le16(h), idMask = Le32(h + 2), fx = Le32(h + 6), fy = Le32(h + 10), fd = Le32(h + 14);
    const auto* map = reinterpret_cast<const uint8_t*>(pic.px.data());
    const auto* tiles = reinterpret_cast<const uint8_t*>(set->px.data());
    const int tw = int(set->w), th = int(set->h);
    for (int ty = 0; ty < pic.h && !stop(); ++ty) {
        if (c.y + ty * th >= H) break;
        if (c.y + (ty + 1) * th <= 0) continue;
        for (int tx = 0; tx < pic.w; ++tx) {
            const int left = c.x + tx * tw, top = c.y + ty * th;
            if (left >= W) break;
            const uint8_t* m = map + (size_t(ty) * pic.w + tx) * bits / 8;
            const uint32_t v = bits == 8 ? *m : bits == 16 ? Le16(m) : Le32(m), id = v & idMask;
            if (left + tw <= 0 || id >= set->count || (!id && set->flags & 4)) continue;
            for (int y = std::max(0, -top); y < th && top + y < H; ++y)
                for (int x = std::max(0, -left); x < tw && left + x < W; ++x) {
                    int u = v & fx ? tw - 1 - x : x, w = v & fy ? th - 1 - y : y;
                    if (v & fd && tw == th) std::swap(u, w);
                    put(left + x, top + y, tiles + (size_t(id) * tw * th + size_t(w) * tw + u) * bytes);
                }
        }
    }
}

// Layers first..last that sit at this level. Groups with a mode or an opacity of their own are put together first.
void Sprite::Group(Rgba& to, uint32_t frame, size_t first, size_t last, uint32_t level, const std::function<bool()>& stop) {
    struct Item { int64_t place; int z; size_t layer, end; const Cel* cel; };
    std::vector<Item> items;
    const bool own = flags_ & 2;
    for (size_t i = first; i < last; ++i) {
        const Layer& l = layers_[i];
        if (own && l.kind == kGroup && l.level == level) {
            size_t end = i + 1;
            while (end < last && layers_[end].level > level) ++end;
            if (l.shown) items.push_back({int64_t(i), 0, i, end, nullptr});
            i = end - 1;
            continue;
        }
        if (!l.shown || l.kind == kGroup || l.flags & kReference) continue;
        for (auto& c : frames_[frame].cels) if (c.layer == i) { items.push_back({int64_t(i) + c.z, c.z, i, 0, &c}); break; }
    }
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.place != b.place ? a.place < b.place : a.z < b.z; });
    for (auto& it : items) {
        if (stop()) return;
        if (it.cel) { Paint(to, frame, *it.cel, stop); continue; }
        const Layer& l = layers_[it.layer];
        if (level > 60) continue;
        Rgba part(to.size(), 0);
        Group(part, frame, it.layer + 1, it.end, level + 1, stop);
        for (size_t p = 0; p < part.size(); ++p) if (part[p] >> 24) to[p] = Blend(to[p], part[p], int(l.opacity), l.blend);
    }
}

bool Sprite::Draw(uint32_t i, std::vector<uint32_t>& bgra, const std::function<bool()>& stop) {
    if (i >= frames_.size()) return false;
    Rgba px(size_t(w_) * h_, 0);
    Group(px, i, 0, layers_.size(), 0, stop);
    if (stop()) return false;
    const size_t W = this->W(), H = this->H();
    bgra.resize(W * H);
    for (size_t y = 0; y < H; ++y) {
        if (y % pixelH_) { memcpy(&bgra[y * W], &bgra[(y - 1) * W], W * 4); continue; }
        for (size_t x = 0; x < W; ++x) {
            const uint32_t v = px[y / pixelH_ * w_ + x / pixelW_], a = v >> 24;
            bgra[y * W + x] = a << 24 | uint32_t(Mul(v & 255, int(a))) << 16 | uint32_t(Mul(v >> 8 & 255, int(a))) << 8 | uint32_t(Mul(v >> 16 & 255, int(a)));
        }
    }
    return true;
}

std::vector<InfoSection> Sprite::About() const {
    std::vector<InfoSection> out;
    InfoSection s{L"Sprite", {}};
    uint64_t total = 0;
    uint32_t lo = UINT32_MAX, hi = 0;
    for (auto& f : frames_) { total += f.ms; lo = std::min(lo, f.ms); hi = std::max(hi, f.ms); }
    if (Frames() > 1) {
        s.rows.push_back({L"Frames", Format(L"%u", Frames())});
        s.rows.push_back({L"Length", Format(L"%.2f s", total / 1000.0)});
        s.rows.push_back({L"Time per frame", lo == hi ? Format(L"%u ms", lo) : Format(L"%u to %u ms", lo, hi)});
    }
    const size_t colours = frames_[0].colours ? frames_[0].colours->size() : 0;
    s.rows.push_back({L"Colours", depth_ == 8 ? Format(L"Indexed, %zu in the palette", colours) : depth_ == 16 ? L"Greyscale" : L"RGB"});
    if (pixelW_ != pixelH_ || pixelW_ > 1) s.rows.push_back({L"Pixel shape", Format(L"%u : %u, stored as %u × %u", pixelW_, pixelH_, w_, h_)});
    if (slices_) s.rows.push_back({L"Slices", Format(L"%u, not drawn", slices_)});
    for (auto& m : missing_) s.rows.push_back({L"Note", m});
    out.push_back(std::move(s));
    if (!tags_.empty()) {
        InfoSection t{L"Tags", {}};
        static const wchar_t* way[] = {L"", L", backwards", L", there and back", L", back and there"};
        for (auto& g : tags_) {
            uint64_t ms = 0;
            for (uint32_t i = g.from; i <= g.to; ++i) ms += frames_[i].ms;
            t.rows.push_back({g.name.empty() ? L"(unnamed)" : g.name, (g.from == g.to ? Format(L"Frame %u", g.from + 1) : Format(L"Frames %u to %u", g.from + 1, g.to + 1)) + way[std::min(g.way, 3u)] + Format(L", %.2f s", ms / 1000.0)});
        }
        out.push_back(std::move(t));
    }
    InfoSection l{L"Layers", {}};
    for (size_t i = layers_.size(); i-- > 0;) {   // top first, as in Aseprite
        const Layer& y = layers_[i];
        if (l.rows.size() >= 300) { l.rows.push_back({L"\u2026", Format(L"%zu more layers", i + 1)}); break; }
        std::wstring v = y.kind == kGroup ? L"Group" : y.kind == kTiles ? L"Tiles" : y.flags & kReference ? L"Reference, not drawn" : y.flags & kBackground ? L"Background" : L"Pixels";
        const bool counts = y.kind != kGroup || flags_ & 2;
        if (counts && y.blend) v += std::wstring(L" · ") + kBlend[y.blend];
        if (counts && y.opacity != 255) v += Format(L" · %u%%", (y.opacity * 100 + 127) / 255);
        if (!(y.flags & kVisible)) v += L" · hidden";
        l.rows.push_back({std::wstring(size_t(std::min(y.level, 8u)) * 3, L' ') + (y.name.empty() ? L"(unnamed)" : y.name), v});
    }
    if (!l.rows.empty()) out.push_back(std::move(l));
    return out;
}

} // namespace glimpse::img
