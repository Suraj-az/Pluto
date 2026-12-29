// Pluto "files" module - thumbnails from pictures stored inside other files: the cover in music files and the preview that
// Word, Excel, PowerPoint and LibreOffice save with a document. Both are read in this process (no ffmpeg start per song) and
// nothing but that picture is looked at: no document text, no links, no macros, no Office.
#include "fil_comic.h"
#include "fil_epub.h"
#include "fil_zip.h"
#include "core/registry.h"
#include "core/thumbs.h"
#include <shlwapi.h>
#include <algorithm>
#include <cstring>

namespace glimpse::fil {
namespace {

uint32_t Synch(const uint8_t* p) { return uint32_t(p[0] & 127) << 21 | uint32_t(p[1] & 127) << 14 | uint32_t(p[2] & 127) << 7 | (p[3] & 127); }

// "Unsynchronisation": a zero byte was put after every FF.
void Resync(Bytes& b, size_t from, size_t to) {
    size_t o = from;
    for (size_t i = from; i < to; ++i) {
        b[o++] = b[i];
        if (b[i] == 0xFF && i + 1 < to && !b[i + 1]) ++i;
    }
    std::fill(b.begin() + o, b.begin() + to, uint8_t(0));
}

// The front cover of an ID3v2 tag, else its first picture.
bool Id3(const File& f, uint64_t at, Bytes& pic) {
    uint8_t h[10];
    if (!f.Read(at, h, 10) || memcmp(h, "ID3", 3) || h[3] < 2 || h[3] > 4) return false;
    const int ver = h[3];
    Bytes t;
    if (!f.Read(at + 10, size_t(std::min<uint64_t>(Synch(h + 6), std::min<uint64_t>(f.size - at - 10, 64u << 20))), t)) return false;
    if ((h[5] & 0x80) && ver < 4) Resync(t, 0, t.size());
    size_t p = 0;
    if ((h[5] & 0x40) && ver > 2 && t.size() > 4) p = ver == 4 ? Synch(t.data()) : size_t(Be32(t.data())) + 4;
    const size_t head = ver == 2 ? 6 : 10;
    bool found = false;
    while (p < t.size() && t.size() - p > head && t[p]) {
        const uint8_t* q = t.data() + p;
        size_t n = ver == 2 ? Be24(q + 3) : ver == 4 ? Synch(q + 4) : Be32(q + 4);
        const bool isPic = ver == 2 ? !memcmp(q, "PIC", 3) : !memcmp(q, "APIC", 4);
        size_t b = p + head;
        if (n > t.size() - b) n = t.size() - b;
        const size_t end = b + n;
        if (isPic && n > 16) {
            const uint8_t flags = ver == 4 ? q[9] : 0;
            if (flags & 1) b += 4;                                       // length in front of the data
            if (flags & 2) Resync(t, b, end);
            const uint8_t enc = t[b++];
            if (ver == 2) b += 3;
            else { while (b < end && t[b]) ++b; ++b; }
            const uint8_t kind = b < end ? t[b++] : 0;
            if (enc == 1 || enc == 2) { while (b + 1 < end && (t[b] || t[b + 1])) b += 2; b += 2; }
            else { while (b < end && t[b]) ++b; ++b; }
            if (b < end && (kind == 3 || !found)) { pic.assign(t.begin() + b, t.begin() + end); found = true; }
            if (kind == 3 && found) return true;
        }
        p = end;
    }
    return found;
}

// FLAC PICTURE block (also inside Ogg comments): type, mime, description, size, data.
bool FlacPicture(const Bytes& b, Bytes& pic, bool& front) {
    size_t p = 4;
    if (b.size() < 32) return false;
    for (int i = 0; i < 2; ++i) {
        if (p + 4 > b.size()) return false;
        const size_t n = Be32(&b[p]);
        if (n > b.size() - p - 4) return false;
        p += 4 + n;
    }
    p += 16;
    if (p > b.size() || b.size() - p < 4) return false;
    size_t n = Be32(&b[p]);
    p += 4;
    n = std::min(n, b.size() - p);
    if (n < 32) return false;
    front = Be32(b.data()) == 3;
    pic.assign(b.begin() + p, b.begin() + p + n);
    return true;
}

bool Flac(const File& f, uint64_t at, Bytes& pic) {
    bool found = false;
    for (int i = 0; i < 128; ++i) {
        uint8_t h[4];
        if (!f.Read(at, h, 4)) break;
        const size_t n = Be24(h + 1);
        Bytes b, one;
        bool front = false;
        if ((h[0] & 127) == 6 && f.Read(at + 4, n, b) && FlacPicture(b, one, front) && (front || !found)) {
            pic.swap(one);
            found = true;
            if (front) break;
        }
        if (h[0] & 128) break;
        at += 4 + n;
    }
    return found;
}

bool Base64(const char* s, size_t n, Bytes& out) {
    uint32_t v = 0;
    int bits = 0;
    out.reserve(n * 3 / 4);
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        const int d = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (c == '=') break;
        if (d < 0) return false;
        v = v << 6 | uint32_t(d);
        if ((bits += 6) >= 8) out.push_back(uint8_t(v >> (bits -= 8)));
    }
    return true;
}

// The second packet of an Ogg stream holds the comments (Opus, Vorbis; FLAC in Ogg has its blocks there too, left out).
bool Ogg(const File& f, Bytes& pic, const std::function<bool()>& stop) {
    Bytes pk;
    uint64_t at = 0;
    uint32_t serial = 0;
    int packet = 0;
    for (int page = 0; page < 1000 && packet < 2; ++page) {
        uint8_t h[27], seg[255];
        if (stop() || !f.Read(at, h, 27) || memcmp(h, "OggS", 4) || !f.Read(at + 27, seg, h[26])) return false;
        if (!page) serial = Le32(h + 14);
        size_t body = 0;
        for (int i = 0; i < h[26]; ++i) body += seg[i];
        Bytes d;
        if (Le32(h + 14) == serial) {
            if (!f.Read(at + 27 + h[26], body, d)) return false;
            size_t p = 0;
            for (int i = 0; i < h[26] && packet < 2; ++i) {
                if (packet == 1) pk.insert(pk.end(), d.begin() + p, d.begin() + p + seg[i]);
                p += seg[i];
                if (seg[i] < 255) ++packet;
            }
            if (pk.size() > kMaxPicture * 4 / 3) return false;
        }
        at += 27 + h[26] + body;
    }
    size_t p = pk.size() > 8 && !memcmp(pk.data(), "OpusTags", 8) ? 8 : pk.size() > 7 && !memcmp(pk.data(), "\x03vorbis", 7) ? 7 : 0;
    if (!p || pk.size() - p < 8) return false;
    const size_t vendor = Le32(&pk[p]);
    if (vendor > pk.size() - p - 8) return false;
    p += 4 + vendor;
    uint32_t n = Le32(&pk[p]);
    p += 4;
    static const char key[] = "METADATA_BLOCK_PICTURE=";
    bool found = false;
    for (; n && pk.size() - p >= 4; --n) {
        const size_t len = Le32(&pk[p]);
        p += 4;
        if (len > pk.size() - p) break;
        const char* s = reinterpret_cast<const char*>(&pk[p]);
        Bytes b, one;
        bool front = false;
        if (len > sizeof key && !_strnicmp(s, key, sizeof key - 1) && Base64(s + sizeof key - 1, len - sizeof key + 1, b) &&
            FlacPicture(b, one, front) && (front || !found)) {
            pic.swap(one);
            found = true;
            if (front) break;
        }
        p += len;
    }
    return found;
}

// MP4: moov / udta / meta / ilst / covr / data.
bool Mp4(const File& f, uint64_t from, uint64_t to, int depth, Bytes& pic) {
    static const char* path[] = {"moov", "udta", "meta", "ilst", "covr", "data"};
    for (int i = 0; i < 4096 && to - from >= 8; ++i) {
        uint8_t h[16];
        if (!f.Read(from, h, 8)) return false;
        uint64_t n = Be32(h), head = 8;
        if (n == 1) {
            if (to - from < 16 || !f.Read(from + 8, h + 8, 8)) return false;
            n = uint64_t(Be32(h + 8)) << 32 | Be32(h + 12);
            head = 16;
        } else if (!n) {
            n = to - from;
        }
        if (n < head || n > to - from) return false;
        if (!memcmp(h + 4, path[depth], 4)) {
            const uint64_t b = from + head;
            if (depth == 5) return n - head > 40 && n - head < kMaxPicture && f.Read(b + 8, size_t(n - head - 8), pic);
            uint64_t skip = 0;
            if (depth == 2) {   // a "full box" in MP4, a plain one in some QuickTime files
                uint8_t t[8];
                if (n - head >= 8 && f.Read(b, t, 8) && memcmp(t + 4, "hdlr", 4)) skip = 4;
            }
            if (n - head > skip && Mp4(f, b + skip, from + n, depth + 1, pic)) return true;
        }
        from += n;
    }
    return false;
}

// Matroska: the attached picture called "cover". The header says where the attachments are; clusters of video are never read.
bool Matroska(const File& f, Bytes& pic) {
    struct Item { uint32_t id = 0; uint64_t at = 0, n = 0; };
    auto item = [&](uint64_t at, uint64_t end, Item& it) {
        uint8_t h[12];
        const size_t have = size_t(std::min<uint64_t>(12, at < end ? end - at : 0));
        if (have < 2 || !f.Read(at, h, have) || !h[0]) return false;
        size_t a = 1, b = 1;
        while (a < 5 && !(h[0] >> (8 - a) & 1)) ++a;
        if (a > 4 || a >= have || !h[a]) return false;
        while (!(h[a] >> (8 - b) & 1)) ++b;
        if (a + b > have) return false;
        it.id = 0;
        for (size_t i = 0; i < a; ++i) it.id = it.id << 8 | h[i];
        uint64_t n = h[a] & (0xFF >> b), all = 0xFF >> b;
        for (size_t i = 1; i < b; ++i) { n = n << 8 | h[a + i]; all = all << 8 | 0xFF; }
        it.at = at + a + b;
        it.n = n == all ? end - it.at : n;   // "unknown": to the end
        return it.at <= end && it.n <= end - it.at;
    };
    Item seg, e;
    for (uint64_t at = 0;; at = seg.at + seg.n) {
        if (!item(at, f.size, seg)) return false;
        if (seg.id == 0x18538067) break;
    }
    const uint64_t end = seg.at + seg.n;
    uint64_t files = 0;
    for (uint64_t at = seg.at, i = 0; i < 64 && !files && item(at, end, e); ++i, at = e.at + e.n) {
        if (e.id == 0x1941A469) files = at;
        if (e.id == 0x1F43B675) break;
        if (e.id != 0x114D9B74) continue;
        Item s, v;
        for (uint64_t a = e.at, k = 0; k < 64 && item(a, e.at + e.n, s); ++k, a = s.at + s.n) {
            uint32_t id = 0;
            uint64_t pos = 0;
            for (uint64_t c = s.at; item(c, s.at + s.n, v); c = v.at + v.n) {
                uint8_t d[8];
                if (v.n > 8 || !f.Read(v.at, d, size_t(v.n))) break;
                uint64_t x = 0;
                for (size_t q = 0; q < v.n; ++q) x = x << 8 | d[q];
                if (v.id == 0x53AB) id = uint32_t(x);
                if (v.id == 0x53AC) pos = x;
            }
            if (id == 0x1941A469 && pos < seg.n) files = seg.at + pos;
        }
    }
    if (!files || !item(files, end, e) || e.id != 0x1941A469) return false;
    Item one, v;
    for (uint64_t at = e.at, k = 0; k < 64 && item(at, e.at + e.n, one); ++k, at = one.at + one.n) {
        char name[6] = "";
        Item data;
        for (uint64_t c = one.at; item(c, one.at + one.n, v); c = v.at + v.n) {
            if (v.id == 0x466E && v.n >= 5) f.Read(v.at, name, 5);
            if (v.id == 0x465C) data = v;
        }
        if (!_stricmp(name, "cover") && data.n > 32 && data.n < kMaxPicture && f.Read(data.at, size_t(data.n), pic)) return true;
    }
    return false;
}

// AIFF / WAV: the ID3 tag in a chunk of its own.
bool Chunked(const File& f, bool big, Bytes& pic) {
    uint64_t at = 12;
    for (int i = 0; i < 4096; ++i) {
        uint8_t h[8];
        if (!f.Read(at, h, 8)) return false;
        const uint32_t n = big ? Be32(h + 4) : Le32(h + 4);
        if (!_strnicmp(reinterpret_cast<const char*>(h), "ID3 ", 4)) return Id3(f, at + 8, pic);
        at += 8 + uint64_t(n) + (n & 1);
    }
    return false;
}

} // namespace

bool Decode(IWICImagingFactory* wic, const uint8_t* data, size_t n, int px, thumbs::Pixels& out, UINT* w0, UINT* h0, size_t cap) {
    if (n < 32 || n > cap) return false;
    ComPtr<IStream> st;
    st.Attach(SHCreateMemStream(data, UINT(n)));
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    UINT w = 0, h = 0;
    if (!st || FAILED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrame(0, &fr)) ||
        FAILED(fr->GetSize(&w, &h)) || uint64_t(w) * h > 200000000 || !thumbs::FromBitmap(fr.Get(), px, wic, out)) return false;
    if (w0) *w0 = w;
    if (h0) *h0 = h;
    return true;
}

bool DrawMetafile(const std::string& data, bool emf, int px, thumbs::Pixels& out) {
    const BYTE* p = reinterpret_cast<const BYTE*>(data.data());
    size_t n = data.size();
    if (!emf && n > 22 && Le32(p) == 0x9AC6CDD7) { p += 22; n -= 22; }   // "placeable" header
    // An old metafile says its shape only in its "window" record. Without it Windows takes the shape of the screen.
    METAFILEPICT mp{MM_ANISOTROPIC, 0, 0, nullptr};
    for (size_t at = 18, i = 0; !emf && i < 200 && at + 10 <= n; ++i) {
        const size_t words = Le32(p + at), kind = Le16(p + at + 4);
        if (words < 3 || words > (n - at) / 2) break;
        if (kind == 0x020C) {
            const int h = std::abs(int(int16_t(Le16(p + at + 6)))), w = std::abs(int(int16_t(Le16(p + at + 8))));
            if (w && h) { const double k = 20000.0 / std::max(w, h); mp.xExt = std::max(1L, LONG(w * k)); mp.yExt = std::max(1L, LONG(h * k)); }
            break;
        }
        at += words * 2;
    }
    HENHMETAFILE m = emf ? SetEnhMetaFileBits(UINT(n), p) : SetWinMetaFileBits(UINT(n), p, nullptr, mp.xExt ? &mp : nullptr);
    if (!m) return false;
    ENHMETAHEADER h{};
    bool ok = false;
    if (GetEnhMetaFileHeader(m, sizeof h, &h)) {
        const double w = double(h.rclFrame.right) - h.rclFrame.left, t = double(h.rclFrame.bottom) - h.rclFrame.top;
        if (w > 0 && t > 0 && w / t < 20 && t / w < 20) {
            const double k = px / std::max(w, t);
            const int cw = std::max(1, int(w * k + .5)), ch = std::max(1, int(t * k + .5));
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof bi.bmiHeader, cw, -ch, 1, 32, BI_RGB};
            void* bits = nullptr;
            HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            HDC dc = CreateCompatibleDC(nullptr);
            if (bmp && dc) {
                HGDIOBJ old = SelectObject(dc, bmp);
                RECT rc{0, 0, cw, ch};
                FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
                PlayEnhMetaFile(dc, m, &rc);
                GdiFlush();
                out.w = cw;
                out.h = ch;
                out.alpha = false;
                out.bgra.assign(static_cast<uint8_t*>(bits), static_cast<uint8_t*>(bits) + size_t(cw) * ch * 4);
                bool drawn = false;
                for (size_t i = 0; i < out.bgra.size(); i += 4) {
                    drawn |= out.bgra[i] != 255 || out.bgra[i + 1] != 255 || out.bgra[i + 2] != 255;
                    out.bgra[i + 3] = 255;
                }
                ok = drawn;   // an empty page says nothing: keep the icon
                SelectObject(dc, old);
            }
            if (dc) DeleteDC(dc);
            if (bmp) DeleteObject(bmp);
        }
    }
    DeleteEnhMetaFile(m);
    return ok;
}

// known: the container was read here, so there is no point in asking ffmpeg as well.
bool CoverThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out, bool& known) {
    auto stop = [&] { return cancelled && cancelled(); };
    known = false;
    File f(path);
    uint8_t h[12];
    if (!f.Read(0, h, 12)) return false;
    known = true;
    Bytes pic;
    bool ok = false;
    if (!memcmp(h, "ID3", 3)) {
        ok = Id3(f, 0, pic);
        uint8_t m[4];   // FLAC with an ID3 tag in front
        const uint64_t next = 10 + uint64_t(Synch(h + 6));
        if (!ok && f.Read(next, m, 4) && !memcmp(m, "fLaC", 4)) ok = Flac(f, next + 4, pic);
    } else if (!memcmp(h, "fLaC", 4)) ok = Flac(f, 4, pic);
    else if (!memcmp(h, "OggS", 4)) ok = Ogg(f, pic, stop);
    else if (!memcmp(h + 4, "ftyp", 4)) ok = Mp4(f, 0, f.size, 0, pic);
    else if (!memcmp(h, "FORM", 4)) ok = Chunked(f, true, pic);
    else if (!memcmp(h, "RIFF", 4)) ok = Chunked(f, false, pic);
    else if (!memcmp(h, "\x1A\x45\xDF\xA3", 4)) ok = Matroska(f, pic);
    else if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) known = false;   // else: plain MPEG frames, no tag
    return ok && !stop() && Decode(wic, pic.data(), pic.size(), px, out);
}

bool PosterThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    File f(path);
    uint8_t h[12];
    Bytes pic;
    if (!f.Read(0, h, 12)) return false;
    const bool ok = !memcmp(h + 4, "ftyp", 4) ? Mp4(f, 0, f.size, 0, pic) : !memcmp(h, "\x1A\x45\xDF\xA3", 4) && Matroska(f, pic);
    return ok && !(cancelled && cancelled()) && Decode(wic, pic.data(), pic.size(), px, out);
}

bool PagesThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    if (ext == L"epub") return epub::Cover(wic, path, px, cancelled, out);
    if (ext == L"fb2" || ext == L"fbz" || ext == L"mobi" || ext == L"azw" || ext == L"azw3" || ext == L"prc") return epub::OtherCover(wic, path, px, cancelled, out);
    if (comic::IsComic(ext)) return comic::Cover(wic, path, px, cancelled, out);
    constexpr size_t kMost = 5000;
    zip::Archive z;
    if (!z.Open(path, kMost, nullptr, 16u << 20) || z.TotalEntries() >= kMost) return false;
    std::vector<const zip::Entry*> pics;
    for (auto& e : z.Entries()) {
        const size_t slash = e.name.find_last_of(L'/'), dot = e.name.find_last_of(L'.');
        const std::wstring name = ToLower(e.name.substr(slash == std::wstring::npos ? 0 : slash + 1));
        if (e.isDir || name.empty() || name[0] == L'.' || e.name.rfind(L"__MACOSX/", 0) == 0 || name == L"thumbs.db" || name == L"desktop.ini") continue;
        if (dot != std::wstring::npos && ExtIn(ToLower(e.name.substr(dot + 1)), {L"jpg", L"jpeg", L"png", L"webp", L"gif", L"bmp", L"tif", L"tiff", L"avif", L"heic"})) {
            if (!(e.flags & 1) && !e.isLink) pics.push_back(&e);
        } else {
            return false;   // something other than pictures: the icon stays, and nothing inside is shown
        }
    }
    if (pics.size() < 2) return false;
    const size_t want = pics.size() < 4 ? 1 : 4;
    std::partial_sort(pics.begin(), pics.begin() + std::min(want + 2, pics.size()), pics.end(),
                      [](auto* a, auto* b) { return StrCmpLogicalW(a->name.c_str(), b->name.c_str()) < 0; });
    std::vector<thumbs::Pixels> got;
    for (size_t i = 0; i < std::min(want + 2, pics.size()) && got.size() < want; ++i) {   // two more, for damaged ones
        if (cancelled && cancelled()) return false;
        std::string data;
        thumbs::Pixels one;
        if (pics[i]->usize <= kMaxPicture && z.Extract(*pics[i], data, kMaxPicture) &&
            Decode(wic, reinterpret_cast<const uint8_t*>(data.data()), data.size(), want == 1 ? px : px / 2, one)) got.push_back(std::move(one));
    }
    if (got.empty()) return false;
    if (got.size() < 4) { out = std::move(got[0]); return true; }
    // Four in a square, each cut to its cell.
    const int gap = std::max(2, px / 48), cell = (px - gap) / 2;
    out.w = out.h = cell * 2 + gap;
    out.alpha = true;
    out.bgra.assign(size_t(out.w) * out.h * 4, 0);
    for (int i = 0; i < 4; ++i) {
        ComPtr<IWICBitmap> src = thumbs::ToBitmap(wic, got[i]);
        ComPtr<IWICBitmapScaler> sc;
        const double k = double(cell) / std::min(got[i].w, got[i].h);
        const int w = std::max(cell, int(got[i].w * k + .5)), h = std::max(cell, int(got[i].h * k + .5));
        const WICRect mid{(w - cell) / 2, (h - cell) / 2, cell, cell};
        if (w > cell * 64 || h > cell * 64 || !src || FAILED(wic->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(src.Get(), UINT(w), UINT(h), WICBitmapInterpolationModeFant))) continue;
        const size_t at = (size_t((i / 2) * (cell + gap)) * out.w + (i % 2) * (cell + gap)) * 4;
        sc->CopyPixels(&mid, UINT(out.w * 4), UINT(out.bgra.size() - at), out.bgra.data() + at);
    }
    return true;
}

bool OfficeThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    out.noCover = false;
    bool found = false;
    zip::Archive z;   // a password-protected document isn't a ZIP: no picture
    if (!z.Open(path, 20000, nullptr, 16u << 20)) return false;
    for (const wchar_t* name : {L"docProps/thumbnail.jpeg", L"docProps/thumbnail.jpg", L"docProps/thumbnail.png", L"docProps/thumbnail.emf",
                                L"docProps/thumbnail.wmf", L"Thumbnails/thumbnail.png"}) {
        if (cancelled && cancelled()) return false;
        const zip::Entry* e = z.Find(name);
        std::string data;
        if (!e) continue;
        found = true;
        if (e->usize > kMaxPicture || !z.Extract(*e, data, kMaxPicture) || data.size() < 32) continue;
        const std::wstring ext = std::wstring(name).substr(wcslen(name) - 3);
        if (ext == L"emf" || ext == L"wmf" ? DrawMetafile(data, ext == L"emf", px, out)
                                           : Decode(wic, reinterpret_cast<const uint8_t*>(data.data()), data.size(), px, out)) return true;
    }
    out.noCover = !found && !(cancelled && cancelled());
    return false;
}

} // namespace glimpse::fil
