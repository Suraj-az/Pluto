// Pluto "files" module - thumbnails from pictures stored inside other files: the cover in music files and the preview that
// Word, Excel, PowerPoint and LibreOffice save with a document. Both are read in this process (no ffmpeg start per song) and
// nothing but that picture is looked at: no document text, no links, no macros, no Office.
#include "fil_zip.h"
#include "core/thumbs.h"
#include <shlwapi.h>
#include <algorithm>
#include <cstring>

namespace glimpse::fil {
namespace {

using Bytes = std::vector<uint8_t>;
constexpr size_t kMaxPicture = 32u << 20;

class File {
public:
    explicit File(const std::wstring& path) {
        h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER n{};
        if (h_ != INVALID_HANDLE_VALUE && GetFileSizeEx(h_, &n)) size = uint64_t(n.QuadPart);
    }
    ~File() { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    bool Read(uint64_t at, void* to, size_t n) const {
        if (at > size || n > size - at) return false;
        for (size_t done = 0; done < n;) {
            OVERLAPPED o{};
            o.Offset = DWORD(at + done);
            o.OffsetHigh = DWORD((at + done) >> 32);
            DWORD got = 0;
            if (!ReadFile(h_, static_cast<uint8_t*>(to) + done, DWORD(std::min<size_t>(n - done, 1u << 20)), &got, &o) || !got) return false;
            done += got;
        }
        return true;
    }
    bool Read(uint64_t at, size_t n, Bytes& out) const {
        if (at > size || n > size - at) return false;
        out.resize(n);
        return Read(at, out.data(), n);
    }
    uint64_t size = 0;

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint32_t Be24(const uint8_t* p) { return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2]; }
uint32_t Le32(const uint8_t* p) { return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0]; }
uint32_t Synch(const uint8_t* p) { return uint32_t(p[0] & 127) << 21 | uint32_t(p[1] & 127) << 14 | uint32_t(p[2] & 127) << 7 | (p[3] & 127); }

bool Decode(IWICImagingFactory* wic, const uint8_t* data, size_t n, int px, thumbs::Pixels& out) {
    if (n < 32 || n > kMaxPicture) return false;
    ComPtr<IStream> st;
    st.Attach(SHCreateMemStream(data, UINT(n)));
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    return st && SUCCEEDED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
           SUCCEEDED(dec->GetFrame(0, &fr)) && thumbs::FromBitmap(fr.Get(), px, wic, out);
}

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

bool DrawMetafile(const std::string& data, bool emf, int px, thumbs::Pixels& out) {
    const BYTE* p = reinterpret_cast<const BYTE*>(data.data());
    size_t n = data.size();
    if (!emf && n > 22 && Le32(p) == 0x9AC6CDD7) { p += 22; n -= 22; }   // "placeable" header
    HENHMETAFILE m = emf ? SetEnhMetaFileBits(UINT(n), p) : SetWinMetaFileBits(UINT(n), p, nullptr, nullptr);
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

} // namespace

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
    else if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) known = false;   // else: plain MPEG frames, no tag
    return ok && !stop() && Decode(wic, pic.data(), pic.size(), px, out);
}

bool OfficeThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    zip::Archive z;   // a password-protected document isn't a ZIP: no picture
    if (!z.Open(path, 20000, nullptr, 16u << 20)) return false;
    for (const wchar_t* name : {L"docProps/thumbnail.jpeg", L"docProps/thumbnail.jpg", L"docProps/thumbnail.png", L"docProps/thumbnail.emf",
                                L"docProps/thumbnail.wmf", L"Thumbnails/thumbnail.png"}) {
        if (cancelled && cancelled()) return false;
        const zip::Entry* e = z.Find(name);
        std::string data;
        if (!e || e->usize > kMaxPicture || !z.Extract(*e, data, kMaxPicture) || data.size() < 32) continue;
        const std::wstring ext = std::wstring(name).substr(wcslen(name) - 3);
        if (ext == L"emf" || ext == L"wmf" ? DrawMetafile(data, ext == L"emf", px, out)
                                           : Decode(wic, reinterpret_cast<const uint8_t*>(data.data()), data.size(), px, out)) return true;
    }
    return false;
}

} // namespace glimpse::fil
