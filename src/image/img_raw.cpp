// Pluto image module - camera RAW previews (img_raw.h). TIFF-based files (CR2, NEF, ARW, DNG, PEF, RW2, SRW ...), Fujifilm RAF and Canon CR3.
// Every offset is checked against the file, directories and candidates are counted, and only the chosen JPEG is read whole.
#include "img_raw.h"
#include "files/fil_picture.h"
#include <cstring>

namespace glimpse::img {
namespace {

using fil::Be32;
using fil::File;
using fil::Le32;
constexpr uint64_t kMaxJpeg = 64u << 20;

struct Spot { uint64_t at, size; UINT w, h; };

class Finder {
public:
    Finder(const File& f, const std::function<bool()>& stop) : f_(f), stop_(stop) {}
    std::vector<Spot> spots;
    UINT orient = 0;

    // A baseline or progressive JPEG (not the lossless kind RAW data is packed with), and its size.
    void Add(uint64_t at, uint64_t size) {
        uint8_t m[4];
        if (size < 256 || size > kMaxJpeg || at > f_.size || size > f_.size - at || spots.size() >= 32 || !f_.Read(at, m, 2) || m[0] != 0xFF || m[1] != 0xD8) return;
        for (auto& s : spots) if (s.at == at) return;
        uint64_t p = at + 2;
        for (int i = 0; i < 200 && p + 9 < at + size; ++i) {
            uint8_t h[9];
            if (!f_.Read(p, h, 9) || h[0] != 0xFF) return;
            if (h[1] == 0xFF) { ++p; continue; }
            if (h[1] >= 0xC0 && h[1] <= 0xCF && h[1] != 0xC4 && h[1] != 0xC8 && h[1] != 0xCC) {
                const UINT hh = UINT(h[5]) << 8 | h[6], w = UINT(h[7]) << 8 | h[8];
                if (h[1] <= 0xC2 && w >= 32 && hh >= 32) spots.push_back({at, size, w, hh});
                return;
            }
            p += 2 + (uint64_t(h[2]) << 8 | h[3]);
        }
    }

    void Tiff(uint64_t base, uint64_t size) {
        uint8_t h[8];
        if (size < 8 || !f_.Read(base, h, 8)) return;
        const bool le = h[0] == 'I' && h[1] == 'I';
        if (!le && !(h[0] == 'M' && h[1] == 'M')) return;
        uint64_t next = U32(h + 4, le);
        for (int i = 0; next && i < 8; ++i) next = Dir(base, next, le, 0);
    }

    void Boxes(uint64_t from, uint64_t to, int depth) {
        static const uint8_t canon[16] = {0x85, 0xC0, 0xB6, 0x87, 0x82, 0x0F, 0x11, 0xE0, 0x81, 0x11, 0xF4, 0xCE, 0x46, 0x2B, 0x6A, 0x48};
        static const uint8_t preview[16] = {0xEA, 0xF4, 0x2B, 0x5E, 0x1C, 0x98, 0x4B, 0x88, 0xB9, 0xFB, 0xB7, 0xDC, 0x40, 0x6E, 0x4D, 0x16};
        for (int i = 0; i < 256 && to - from >= 8 && !stop_(); ++i) {
            uint8_t h[32];
            if (!f_.Read(from, h, 8)) return;
            uint64_t n = Be32(h), head = 8;
            if (n == 1) { if (to - from < 16 || !f_.Read(from + 8, h + 8, 8)) return; n = uint64_t(Be32(h + 8)) << 32 | Be32(h + 12); head = 16; }
            else if (!n) n = to - from;
            if (n < head || n > to - from) return;
            const uint64_t b = from + head, left = n - head;
            if (!memcmp(h + 4, "moov", 4) && depth < 4) Boxes(b, from + n, depth + 1);
            else if (!memcmp(h + 4, "uuid", 4) && left > 16 && depth < 4 && f_.Read(b, h + 16, 16)) {
                if (!memcmp(h + 16, canon, 16)) Boxes(b + 16, from + n, depth + 1);
                else if (!memcmp(h + 16, preview, 16) && left > 24) Boxes(b + 24, from + n, depth + 1);
            }
            else if (!memcmp(h + 4, "CMT1", 4)) Tiff(b, left);
            else if (!memcmp(h + 4, "PRVW", 4) || !memcmp(h + 4, "THMB", 4)) {   // a few fields, then the JPEG
                uint8_t d[64];
                const size_t k = size_t(std::min<uint64_t>(left, sizeof d));
                if (f_.Read(b, d, k)) for (size_t j = 0; j + 2 < k; ++j) if (d[j] == 0xFF && d[j + 1] == 0xD8 && d[j + 2] == 0xFF) { Add(b + j, left - j); break; }
            }
            from += n;
        }
    }

private:
    static uint32_t U32(const uint8_t* p, bool le) { return le ? Le32(p) : Be32(p); }
    static uint32_t U16(const uint8_t* p, bool le) { return le ? uint32_t(p[1]) << 8 | p[0] : uint32_t(p[0]) << 8 | p[1]; }

    // One directory of tags. Returns where the next one is.
    uint64_t Dir(uint64_t base, uint64_t at, bool le, int depth) {
        uint8_t c[4];
        if (++dirs_ > 40 || depth > 3 || stop_() || !f_.Read(base + at, c, 2)) return 0;
        const uint32_t n = U16(c, le);
        fil::Bytes t;
        if (!n || n > 2000 || !f_.Read(base + at + 2, size_t(n) * 12 + 4, t)) return 0;
        uint64_t jpeg = 0, jpegSize = 0, strip = 0, stripSize = 0;
        uint32_t comp = 0, strips = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t* e = &t[size_t(i) * 12];
            const uint32_t tag = U16(e, le), type = U16(e + 2, le), count = U32(e + 4, le);
            const uint32_t v = type == 3 && count == 1 ? U16(e + 8, le) : U32(e + 8, le);
            switch (tag) {
            case 0x0103: comp = v; break;
            case 0x0111: strip = v; strips = count; break;
            case 0x0117: stripSize = v; break;
            case 0x0112: if (!orient && v >= 1 && v <= 8) orient = v; break;
            case 0x0201: jpeg = v; break;
            case 0x0202: jpegSize = v; break;
            case 0x002E: Add(base + v, count); break;             // Panasonic
            case 0x014A:                                           // more directories
                if (count == 1) Dir(base, v, le, depth + 1);
                else for (uint32_t k = 0; k < std::min(count, 8u); ++k) {
                    uint8_t o[4];
                    if (f_.Read(base + v + k * 4ull, o, 4)) Dir(base, U32(o, le), le, depth + 1);
                }
                break;
            }
        }
        if (jpeg) Add(base + jpeg, jpegSize);
        if (strip && strips == 1 && (comp == 6 || comp == 7)) Add(base + strip, stripSize);
        return U32(&t[size_t(n) * 12], le);
    }

    const File& f_;
    const std::function<bool()>& stop_;
    int dirs_ = 0;
};

} // namespace

bool ReadRawJpeg(const std::wstring& path, UINT want, const std::function<bool()>& cancelled, RawJpeg& out) {
    const std::function<bool()> stop = [&] { return cancelled && cancelled(); };
    File f(path);
    uint8_t h[92];
    if (!f.Read(0, h, sizeof h)) return false;
    Finder x(f, stop);
    if (!memcmp(h, "FUJIFILMCCD-RAW", 15)) x.Add(Be32(h + 84), Be32(h + 88));
    else if (!memcmp(h + 4, "ftypcrx", 7)) x.Boxes(0, f.size, 0);
    else x.Tiff(0, f.size);
    const Spot* best = nullptr;
    for (auto& s : x.spots) {
        const UINT side = std::max(s.w, s.h), have = best ? std::max(best->w, best->h) : 0;
        if (!best || (have < want ? side > have : side >= want && side < have)) best = &s;
    }
    if (!best || stop() || !f.Read(best->at, size_t(best->size), out.data)) return false;
    out.w = best->w;
    out.h = best->h;
    out.orient = x.orient;
    return true;
}

} // namespace glimpse::img
