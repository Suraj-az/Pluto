// Pluto image module - camera RAW previews (img_raw.h). TIFF-based files (CR2, NEF, ARW, DNG, PEF, RW2, SRW ...), Fujifilm RAF, Canon CR3 and Sigma X3F.
// Every offset is checked against the file, directories and candidates are counted, and only the chosen preview is read whole.
#include "img_raw.h"
#include "files/fil_picture.h"
#include <cstring>

namespace glimpse::img {
namespace {

using fil::Be32;
using fil::File;
using fil::Le32;
constexpr uint64_t kMaxJpeg = 64u << 20;

struct Spot { uint64_t at, size; UINT w, h; bool rgb = false; };

class Finder {
public:
    Finder(const File& f, const std::function<bool()>& stop) : f_(f), stop_(stop) {}
    std::vector<Spot> spots;
    UINT orient = 0;
    bool mef = false;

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

    // Sigma: the directory is at the end, its pictures are plain JPEGs, one of them in full size.
    void Sigma() {
        uint8_t h[40], e[12];
        if (f_.size < 64 || !f_.Read(0, h, 40) || !f_.Read(f_.size - 4, e, 4)) return;
        if (Le32(h + 4) >> 16 < 4) orient = Le32(h + 36) == 90 ? 6 : Le32(h + 36) == 180 ? 3 : Le32(h + 36) == 270 ? 8 : 0;
        const uint64_t dir = Le32(e);
        if (!f_.Read(dir, h, 12) || memcmp(h, "SECd", 4)) return;
        for (uint32_t i = 0; i < std::min(Le32(h + 8), 64u) && !stop_(); ++i) {
            uint8_t s[28];
            if (!f_.Read(dir + 12 + i * 12ull, e, 12)) return;
            const uint64_t at = Le32(e), size = Le32(e + 4);
            if (memcmp(e + 8, "IMA", 3) || size < 28 || !f_.Read(at, s, 28) || memcmp(s, "SECi", 4) || Le32(s + 12) != 18) continue;
            Add(at + 28, size - 28);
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
        uint32_t width = 0, height = 0, photo = 0, channels = 0, planar = 1, rows = UINT32_MAX;
        bool rgb8 = false, single = true;
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t* e = &t[size_t(i) * 12];
            const uint32_t tag = U16(e, le), type = U16(e + 2, le), count = U32(e + 4, le);
            const uint32_t v = type == 3 && count == 1 ? U16(e + 8, le) : U32(e + 8, le);
            if (mef && !base) {
                const bool scalar = count == 1 && (type == 3 || type == 4);
                switch (tag) {
                case 256: width = scalar ? v : 0; break;
                case 257: height = scalar ? v : 0; break;
                case 258: {
                    uint8_t bits[6];
                    rgb8 = type == 3 && count == 3 && f_.Read(v, bits, 6) &&
                           U16(bits, le) == 8 && U16(bits + 2, le) == 8 && U16(bits + 4, le) == 8;
                    break;
                }
                case 259: case 273: case 279: single &= scalar; break;
                case 262: photo = scalar ? v : 0; break;
                case 277: channels = scalar ? v : 0; break;
                case 278: rows = scalar ? v : 0; break;
                case 284: planar = scalar ? v : 0; break;
                }
            }
            switch (tag) {
            case 0x0103: comp = v; break;
            case 0x0111: strip = v; strips = count; break;
            case 0x0117: stripSize = v; break;
            case 0x0112: if (!orient && v >= 1 && v <= 8) orient = v; break;
            case 0x0201: jpeg = v; break;
            case 0x0202: jpegSize = v; break;
            case 0x002E: Add(base + v, count); break;             // Panasonic
            case 0x8769: Dir(base, v, le, depth + 1); break;      // EXIF
            case 0x927C: Note(base + v, count, depth); break;
            case 0x8606: Leaf(base + v, count); break;
            case 0x014A:                                           // more directories
                if (count == 1) Dir(base, v, le, depth + 1);
                else for (uint32_t k = 0; k < std::min(count, 8u); ++k) {
                    uint8_t o[4];
                    if (f_.Read(base + v + k * 4ull, o, 4)) Dir(base, U32(o, le), le, depth + 1);
                }
                break;
            }
        }
        // Mamiya ZD stores reduced RGB pictures next to the much larger sensor array.
        // Only accept a complete chunky strip. Never interpret CFA samples as pixels.
        if (mef && !base && comp == 1 && photo == 2 && channels == 3 && planar == 1 && rgb8 &&
            width >= 32 && height >= 32 && width <= 8192 && height <= 8192 && rows >= height &&
            single && strips == 1 && strip >= 8 && stripSize == uint64_t(width) * height * 3 &&
            stripSize <= (24u << 20) && strip + stripSize <= f_.size && spots.size() < 32)
            spots.push_back({strip, stripSize, width, height, true});
        if (jpeg) Add(base + jpeg, jpegSize);
        if (strip && strips == 1 && (comp == 6 || comp == 7)) Add(base + strip, stripSize);
        return U32(&t[size_t(n) * 12], le);
    }

    // Leaf: named packets in a row, one of them a small JPEG in colour. The picture the TIFF part describes is the bare sensor.
    void Leaf(uint64_t at, uint64_t size) {
        const uint64_t end = std::min(f_.size, at + size);
        for (int i = 0; i < 64 && at + 52 < end; ++i) {
            char h[53] = {};
            if (!f_.Read(at, h, 52) || memcmp(h, "PKTS", 4)) return;
            const uint32_t n = Be32(reinterpret_cast<uint8_t*>(h) + 48);
            h[48] = 0;
            at += 52;
            if (!strcmp(h + 8, "JPEG_preview_data") && n <= end - at) Add(at, n);
            at += n;
        }
    }

    // Olympus and OM System keep their full-size JPEG in the maker's own directory: camera settings, start and length.
    void Note(uint64_t at, uint64_t size, int depth) {
        uint8_t h[16];
        if (size < 32 || !f_.Read(at, h, 16)) return;
        const int head = !memcmp(h, "OLYMPUS\0", 8) ? 12 : !memcmp(h, "OM SYSTEM\0", 10) ? 16 : 0;
        if (!head || depth > 3) return;
        const bool le = h[head - 4] == 'I';
        const uint64_t set = Tag(at, uint64_t(head), le, 0x2020);
        const uint64_t start = set ? Tag(at, set, le, 0x0101) : 0;
        if (start) Add(at + start, Tag(at, set, le, 0x0102));
    }
    uint32_t Tag(uint64_t base, uint64_t at, bool le, uint32_t want) {
        uint8_t c[2];
        fil::Bytes t;
        const uint32_t n = f_.Read(base + at, c, 2) ? U16(c, le) : 0;
        if (!n || n > 2000 || !f_.Read(base + at + 2, size_t(n) * 12, t)) return 0;
        for (uint32_t i = 0; i < n; ++i) if (U16(&t[size_t(i) * 12], le) == want) return U32(&t[size_t(i) * 12 + 8], le);
        return 0;
    }

    const File& f_;
    const std::function<bool()>& stop_;
    int dirs_ = 0;
};

} // namespace

bool ReadRawPreview(const std::wstring& path, UINT want, const std::function<bool()>& cancelled, bool mef, RawPreview& out) {
    const std::function<bool()> stop = [&] { return cancelled && cancelled(); };
    File f(path);
    uint8_t h[92];
    if (!f.Read(0, h, sizeof h)) return false;
    Finder x(f, stop);
    if (mef && memcmp(h, "II\x2A\0", 4) && memcmp(h, "MM\0\x2A", 4)) return false;
    x.mef = mef;
    if (!memcmp(h, "FUJIFILMCCD-RAW", 15)) x.Add(Be32(h + 84), Be32(h + 88));
    else if (!memcmp(h + 4, "ftypcrx", 7)) x.Boxes(0, f.size, 0);
    else if (!memcmp(h, "FOVb", 4)) x.Sigma();
    else x.Tiff(0, f.size);
    const Spot* best = nullptr;
    for (auto& s : x.spots) {
        const UINT side = std::max(s.w, s.h), have = best ? std::max(best->w, best->h) : 0;
        if (!best || (have < want ? side > have : side >= want && side < have)) best = &s;
    }
    if (!best || stop() || !f.Read(best->at, size_t(best->size), out.data)) return false;
    out.rgb = best->rgb;
    out.w = best->w;
    out.h = best->h;
    out.orient = x.orient;
    return true;
}

} // namespace glimpse::img
