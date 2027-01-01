// Pluto "files" module - the picture a design, CAD or office program saves inside its own file. Only that picture is read:
// no layers, no geometry, no document text. A file without one keeps its icon and shows its details.
#include "fil_layers.h"
#include "fil_picture.h"
#include "fil_zip.h"
#include "core/registry.h"
#include <objbase.h>
#include <objidl.h>
#include <propidl.h>
#include <cstring>
#pragma comment(lib, "ole32.lib")

namespace glimpse::fil {
namespace {

struct Kind {
    const wchar_t* ext;
    const wchar_t* name;
    const wchar_t* members;   // of a ZIP package, the largest picture first; empty: another container
};
const Kind kDesign[] = {
    {L"kra", L"Krita", L"mergedimage.png|preview.png"},
    {L"xcf", L"GIMP", L""},
    {L"ora", L"OpenRaster", L"mergedimage.png|Thumbnails/thumbnail.png"},
    {L"sketch", L"Sketch", L"previews/preview.png"},
    {L"xd", L"Adobe XD", L"preview.png|thumbnail.png"},
    {L"fig", L"Figma", L"thumbnail.png"},
    {L"xmind", L"XMind", L"Thumbnails/thumbnail.png|Thumbnails/thumbnail.jpg"},
    {L"procreate", L"Procreate", L"QuickLook/Thumbnail.png"},
    {L"pages", L"Apple Pages", L"preview.jpg|QuickLook/Thumbnail.jpg|preview-web.jpg|preview-micro.jpg"},
    {L"numbers", L"Apple Numbers", L"preview.jpg|QuickLook/Thumbnail.jpg|preview-web.jpg|preview-micro.jpg"},
    {L"key", L"Apple Keynote", L"preview.jpg|QuickLook/Thumbnail.jpg|preview-web.jpg|preview-micro.jpg"},
    {L"cdr", L"CorelDRAW", L"previews/thumbnail.png|metadata/thumbnails/thumbnail.png|metadata/thumbnails/thumbnail.bmp"},
    {L"fcstd", L"FreeCAD", L"thumbnails/Thumbnail.png"},
    {L"dwg", L"AutoCAD drawing", L""},
    {L"skp", L"SketchUp", L""},
    {L"max", L"3ds Max", L""},
    {L"sldprt", L"SolidWorks part", L""},
    {L"sldasm", L"SolidWorks assembly", L""},
    {L"slddrw", L"SolidWorks drawing", L""},
    {L"afdesign", L"Affinity Designer", L""},
    {L"afphoto", L"Affinity Photo", L""},
    {L"afpub", L"Affinity Publisher", L""},
    {L"af", L"Affinity", L""},
    {L"indd", L"Adobe InDesign", L""},
    {L"idml", L"Adobe InDesign (IDML)", L""},
    {L"clip", L"Clip Studio Paint", L""},
    {L"pdn", L"Paint.NET", L""},
    {L"ai", L"Adobe Illustrator", L""},   // only for files saved without PDF data; docs.pdf shows the others
};
const wchar_t kOpc[] = L"docProps/thumbnail.png|docProps/thumbnail.jpeg|docProps/thumbnail.jpg|docProps/thumbnail.emf|docProps/thumbnail.wmf";
const Kind kDocs[] = {
    {L"ods", L"OpenDocument sheet", L"Thumbnails/thumbnail.png"},
    {L"odp", L"OpenDocument slides", L"Thumbnails/thumbnail.png"},
    {L"odg", L"OpenDocument drawing", L"Thumbnails/thumbnail.png"},
    {L"vsdx", L"Visio drawing", kOpc},
    {L"vsd", L"Visio drawing (old format)", L""},
    {L"ppt", L"PowerPoint 97-2003", L""},
    {L"pps", L"PowerPoint 97-2003", L""},
    {L"pot", L"PowerPoint template", L""},
    {L"doc", L"Word 97-2003", L""},
    {L"xls", L"Excel 97-2003", L""},
};
const Kind* Find(const std::wstring& ext) {
    for (auto& k : kDesign) if (ext == k.ext) return &k;
    for (auto& k : kDocs) if (ext == k.ext) return &k;
    return nullptr;
}

struct Best {
    IWICImagingFactory* wic;
    int px;
    thumbs::Pixels& out;
    UINT side = 0;
    // Keeps the bigger picture. true = enough, stop looking.
    bool Take(thumbs::Pixels&& p, UINT w, UINT h) {
        const UINT s = std::max(w, h);
        if (s > side && s >= 16) { side = s; out = std::move(p); }
        return int(side) >= px;
    }
    bool Try(const uint8_t* d, size_t n) {
        thumbs::Pixels p;
        UINT w = 0, h = 0;
        return Decode(wic, d, n, px, p, &w, &h) && Take(std::move(p), w, h);
    }
    bool TryMeta(const uint8_t* d, size_t n, bool emf) {
        if (n < 40 || n > kMaxPicture) return false;
        if (!emf && TryWrapped(d, n)) return int(side) >= px;
        thumbs::Pixels p;
        if (!DrawMetafile(std::string(reinterpret_cast<const char*>(d), n), emf, std::min(px, 1600), p)) return false;
        const UINT w = UINT(p.w), h = UINT(p.h);
        return Take(std::move(p), w, h);
    }
    // A metafile that is only a wrapper around one bitmap (3ds Max): the bitmap as it is, not drawn to some bigger size.
    bool TryWrapped(const uint8_t* d, size_t n) {
        if (Le16(d) != 1 || Le16(d + 2) != 9) return false;
        const uint8_t* dib = nullptr;
        size_t len = 0;
        for (size_t at = 18; at + 6 <= n;) {
            const uint64_t size = uint64_t(Le32(d + at)) * 2;
            const uint32_t what = Le16(d + at + 4);
            if (size < 6 || size > n - at || !what) break;
            if (what == 0x0F43 && size > 28 + 44 && !dib) { dib = d + at + 28; len = size_t(size) - 28; }   // StretchDIBits
            else if (what & 0x0400 || what >= 0x0800 || what == 0x0F43) return false;                       // something else is drawn as well
            at += size_t(size);
        }
        const UINT before = side;
        if (dib) TryDib(dib, len);
        return side > before;
    }
    // A bitmap as Windows keeps it on the clipboard: without the 14 byte file header in front.
    bool TryDib(const uint8_t* d, size_t n) {
        if (n < 40 || n > kMaxPicture) return false;
        const uint32_t head = Le32(d), bits = Le16(d + 14), comp = Le32(d + 16), used = Le32(d + 32);
        if (head < 40 || head > 124 || used > 256) return false;
        const uint64_t table = (bits <= 8 ? (used ? used : 1ull << bits) * 4 : used * 4ull) + (head == 40 && comp == 3 ? 12 : 0);
        if (head + table >= n) return false;
        Bytes b(14 + n);
        auto put = [&](size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) b[at + size_t(i)] = uint8_t(v >> 8 * i); };
        b[0] = 'B'; b[1] = 'M';
        put(2, uint32_t(b.size()));
        put(10, uint32_t(14 + head + table));
        memcpy(&b[14], d, n);
        return Try(b.data(), b.size());
    }
};

Bytes Base64(const std::string& d, size_t at, size_t end) {      // line breaks may be written out as "&#xA;"
    Bytes b;
    uint32_t v = 0;
    int bits = 0;
    for (size_t i = at; i < end && d[i] != '='; ++i) {
        const char c = d[i];
        if (c == '&') { while (i < end && d[i] != ';') ++i; continue; }
        const int n = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (n < 0) continue;
        v = v << 6 | uint32_t(n);
        if ((bits += 6) >= 8) b.push_back(uint8_t(v >> (bits -= 8)));
    }
    return b;
}
void Encoded(const std::string& d, const std::string& before, char after, Best& best) {
    const size_t at = d.find(before), end = at == std::string::npos ? at : d.find(after, at + before.size());
    if (end == std::string::npos) return;
    const Bytes b = Base64(d, at + before.size(), end);
    if (!b.empty()) best.Try(b.data(), b.size());
}
// Adobe programs keep a small JPEG in the XMP packet, the first page first.
void Xmp(const std::string& d, Best& best) { Encoded(d, "<xmpGImg:image>", '<', best); }
void Xmp(const File& f, Best& best) {
    std::string d(size_t(std::min<uint64_t>(f.size, 2u << 20)), '\0');
    if (!d.empty() && f.Read(0, d.data(), d.size())) Xmp(d, best);
}

// InDesign: two copies of the first page, the newer one counts. It says where a row of objects begins, and the XMP packet is one of them.
void InDesign(const File& f, const std::function<bool()>& stop, Best& best) {
    static constexpr uint8_t doc[16] = {0x06, 0x06, 0xED, 0xF5, 0xD8, 0x1D, 0x46, 0xE5, 0xBD, 0x31, 0xEF, 0xE7, 0xFE, 0x74, 0xB7, 0x1D};
    static constexpr uint8_t object[16] = {0xDE, 0x39, 0x39, 0x79, 0x51, 0x88, 0x4B, 0x6C, 0x8E, 0x63, 0xEE, 0xF8, 0xAE, 0xE0, 0xDD, 0x38};
    uint8_t a[2][284];
    if (!f.Read(0, a[0], 284) || !f.Read(4096, a[1], 284) || memcmp(a[0], doc, 16)) return;
    const auto turn = [](const uint8_t* p) { return uint64_t(Le32(p + 268)) << 32 | Le32(p + 264); };
    const uint8_t* m = !memcmp(a[1], doc, 16) && turn(a[1]) > turn(a[0]) ? a[1] : a[0];
    uint64_t at = uint64_t(Le32(m + 280)) * 4096;
    for (int i = 0; i < 100000 && at >= 8192 && !stop(); ++i) {
        uint8_t h[32], x[16];
        if (!f.Read(at, h, 32) || memcmp(h, object, 16)) return;
        const uint32_t n = Le32(h + 24);
        if (n > 60 && n <= (64u << 20) && f.Read(at + 32, x, 16) && !memcmp(x + 4, "<?xpacket", 9)) {
            std::string d(n - 4, '\0');
            if (f.Read(at + 36, d.data(), d.size())) Xmp(d, best);
            return;
        }
        at += 64ull + n;
    }
}

// Affinity: the last part of the file is "Thmb", a PNG of at most 512 pixels.
void Affinity(const File& f, Best& best) {
    const uint64_t n = std::min<uint64_t>(f.size, 4u << 20);
    std::string d(size_t(n), '\0');
    if (n < 64 || !f.Read(f.size - n, d.data(), d.size())) return;
    const size_t at = d.rfind("Thmb\1"), png = at == std::string::npos ? at : d.find("\x89PNG\r\n", at);
    if (png != std::string::npos && png - at < 64) best.Try(reinterpret_cast<const uint8_t*>(d.data()) + png, d.size() - png);
}

// Paint.NET: a short XML in front of the layers.
void PaintNet(const File& f, Best& best) {
    uint8_t h[7];
    if (!f.Read(0, h, 7)) return;
    std::string d(size_t(h[4]) | size_t(h[5]) << 8 | size_t(h[6]) << 16, '\0');
    if (d.size() > 64 && f.Read(7, d.data(), d.size())) Encoded(d, "<thumb png=\"", '"', best);
}

void Idml(const std::wstring& path, Best& best) {
    zip::Archive z;
    std::string d;
    if (!z.Open(path, 20000, nullptr, 16u << 20)) return;
    if (const zip::Entry* e = z.Find(L"META-INF/metadata.xml"); e && z.Extract(*e, d, 16u << 20)) Xmp(d, best);
}

void Package(const std::wstring& path, const wchar_t* members, const std::function<bool()>& stop, Best& best) {
    zip::Archive z;
    if (!z.Open(path, 20000, nullptr, 16u << 20)) return;
    std::vector<std::wstring> names(1);
    for (const wchar_t* p = members; *p; ++p) { if (*p == L'|') names.emplace_back(); else names.back() += *p; }
    if (best.px <= 256) std::reverse(names.begin(), names.end());
    for (auto& n : names) {
        if (stop()) return;
        const zip::Entry* e = z.Find(n.c_str());
        std::string d;
        if (!e || e->usize > kMaxPicture || !z.Extract(*e, d, kMaxPicture)) continue;
        auto* p = reinterpret_cast<const uint8_t*>(d.data());
        const std::wstring ext = n.substr(n.size() - 3);
        if (ext == L"emf" || ext == L"wmf" ? best.TryMeta(p, d.size(), ext == L"emf") : best.Try(p, d.size())) return;
    }
}

// AutoCAD: the header says where a list of pictures starts (2 = bitmap, 3 = metafile, 6 = PNG).
void Dwg(const File& f, Best& best) {
    static const uint8_t mark[16] = {0x1F, 0x25, 0x6D, 0x07, 0xD4, 0x36, 0x28, 0x28, 0x9D, 0x57, 0xCA, 0x3F, 0x9D, 0x44, 0x10, 0x2B};
    uint8_t h[17], t[21];
    if (!f.Read(0, h, 17) || memcmp(h, "AC10", 4)) return;
    const uint64_t at = Le32(h + 13);
    if (!at || !f.Read(at, t, 21) || memcmp(t, mark, 16)) return;
    for (int i = 0; i < std::min<int>(t[20], 8); ++i) {
        uint8_t e[9];
        if (!f.Read(at + 21 + uint64_t(i) * 9, e, 9)) return;
        const size_t n = Le32(e + 5);
        Bytes b;
        if ((e[0] != 2 && e[0] != 3 && e[0] != 6) || n < 40 || n > kMaxPicture || !f.Read(Le32(e + 1), n, b)) continue;
        if (e[0] == 2 ? best.TryDib(b.data(), n) : e[0] == 3 ? best.TryMeta(b.data(), n, false) : best.Try(b.data(), n)) return;
    }
}

// CorelDRAW up to X3 is a RIFF file with a small bitmap in its DISP chunk, right at the start.
void Riff(const File& f, Best& best) {
    uint64_t at = 12;
    for (int i = 0; i < 4 && at + 12 < f.size; ++i) {
        uint8_t h[12];
        if (!f.Read(at, h, 12)) return;
        const uint32_t n = Le32(h + 4);
        if (!memcmp(h, "DISP", 4)) {
            Bytes b;
            if (Le32(h + 8) == CF_DIB && n > 44 && n <= kMaxPicture && f.Read(at + 12, n - 4, b)) best.TryDib(b.data(), b.size());
            return;
        }
        at += 8 + uint64_t(n) + (n & 1);
    }
}

// SketchUp keeps PNG pictures near the start of the file.
void Pngs(const File& f, const std::function<bool()>& stop, Best& best) {
    Bytes b;
    if (!f.Read(0, size_t(std::min<uint64_t>(f.size, 4u << 20)), b) || b.size() < 64) return;
    int tried = 0;
    for (size_t p = 0; p + 33 < b.size() && tried < 8 && !stop();) {
        auto* q = static_cast<const uint8_t*>(memchr(&b[p], 0x89, b.size() - 33 - p));
        if (!q) return;
        p = size_t(q - b.data());
        if (memcmp(q, "\x89PNG\r\n\x1A\n", 8)) { ++p; continue; }
        size_t e = p + 8;
        bool whole = false;
        while (e + 12 <= b.size() && !whole) {
            const size_t n = Be32(&b[e]);
            if (n > b.size() - e - 12) break;
            whole = !memcmp(&b[e + 4], "IEND", 4);
            e += 12 + n;
        }
        if (!whole) { p += 8; continue; }
        ++tried;
        if (best.Try(&b[p], e - p)) return;
        p = e;
    }
}

// SolidWorks since 2015: chunks like those of a ZIP without its signatures, their names with the halves of every byte
// swapped, stand-ins in between. The bytes of the swapped "Preview" find the pictures: a PNG and a bitmap.
void SolidWorks(const File& f, const std::function<bool()>& stop, Best& best) {
    static const uint8_t name[10] = {0x05, 0x27, 0x56, 0x67, 0x96, 0x56, 0x77, 0x05, 0xE4, 0x74};   // PreviewPNG
    constexpr size_t kStep = 4u << 20, kHead = 26, kOver = kHead + sizeof name;
    Bytes b;
    std::string data;
    for (uint64_t at = 0; at + kOver < f.size && at < (512ull << 20) && !stop(); at += kStep) {
        const size_t n = size_t(std::min<uint64_t>(f.size - at, kStep + kOver));
        if (!f.Read(at, n, b)) return;
        for (size_t p = kHead; p + sizeof name <= n;) {
            auto* q = static_cast<const uint8_t*>(memchr(&b[p], name[0], n - sizeof name + 1 - p));
            if (!q) break;
            p = size_t(q - b.data());
            const uint8_t* h = q - kHead;   // version, flags, method; time, CRC, packed, unpacked, length of the name
            const uint32_t packed = Le32(h + 14), full = Le32(h + 18), len = Le32(h + 22);
            const bool png = len == 10 && !memcmp(q, name, 10);
            if (!memcmp(h, "\x14\0\x06\0\x08\0", 6) && (png || (len == 7 && !memcmp(q, name, 7))) && packed && packed <= kMaxPicture && full <= kMaxPicture) {
                Bytes c;
                data.clear();
                if (f.Read(at + p + len, packed, c) && zip::Inflate(c.data(), c.size(), data, kMaxPicture) && data.size() == full && full > 44) {
                    auto* d = reinterpret_cast<const uint8_t*>(data.data());
                    if (png ? best.Try(d, full) : best.TryDib(d + 4, full - 4)) return;
                }
            }
            ++p;
        }
    }
}

// Compound files (3ds Max, SolidWorks, old Office and Visio): the thumbnail among the document properties, SolidWorks' own streams.
void Compound(const std::wstring& path, const std::function<bool()>& stop, Best& best, bool requireSlides) {
    ComPtr<IStorage> root;
    if (FAILED(StgOpenStorage(path.c_str(), nullptr, STGM_READ | STGM_TRANSACTED | STGM_SHARE_DENY_NONE, nullptr, 0, &root))) return;
    if (requireSlides) {
        ComPtr<IStream> slides;
        if (FAILED(root->OpenStream(L"PowerPoint Document", nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &slides))) return;
    }
    for (const wchar_t* name : {L"PreviewPNG", L"Preview"}) {   // SolidWorks: a picture, in older files only a bitmap after its size
        ComPtr<IStream> st;
        STATSTG info{};
        ULONG got = 0;
        Bytes b;
        if (FAILED(root->OpenStream(name, nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &st)) || FAILED(st->Stat(&info, STATFLAG_NONAME)) ||
            info.cbSize.QuadPart < 44 || info.cbSize.QuadPart > kMaxPicture) continue;
        b.resize(size_t(info.cbSize.QuadPart));
        if (FAILED(st->Read(b.data(), ULONG(b.size()), &got)) || got != b.size()) continue;
        if (name[7] ? best.Try(b.data(), b.size()) : best.TryDib(b.data() + 4, b.size() - 4)) return;
    }
    if (stop()) return;
    ComPtr<IPropertySetStorage> sets;
    ComPtr<IPropertyStorage> props;
    if (FAILED(root.As(&sets)) || FAILED(sets->Open(FMTID_SummaryInformation, STGM_READ | STGM_SHARE_EXCLUSIVE, &props))) return;
    PROPSPEC id{PRSPEC_PROPID, {PIDSI_THUMBNAIL}};
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(props->ReadMultiple(1, &id, &v)) && v.vt == VT_CF && v.pclipdata && v.pclipdata->cbSize > 8 && v.pclipdata->cbSize <= kMaxPicture) {
        const CLIPDATA& c = *v.pclipdata;
        const size_t n = c.cbSize - sizeof c.ulClipFmt;   // cbSize counts the format field
        const uint8_t* p = c.pClipData;
        if (c.ulClipFmt == -1 && n > 12) {   // a Windows clipboard format
            const uint32_t format = Le32(p);
            if (format == CF_METAFILEPICT && n > 12) best.TryMeta(p + 12, n - 12, false);   // METAFILEPICT with 16-bit fields first
            else if (format == CF_ENHMETAFILE) best.TryMeta(p + 4, n - 4, true);
            else if (format == CF_DIB) best.TryDib(p + 4, n - 4);
        }
        if (!best.side && n > 64) {   // others put a plain JPEG or PNG there
            for (size_t i = 0; i < 64 && i + 32 < n; ++i)
                if (!memcmp(p + i, "\xFF\xD8\xFF", 3) || !memcmp(p + i, "\x89PNG", 4)) { best.Try(p + i, n - i); break; }
        }
    }
    PropVariantClear(&v);
}

} // namespace

bool IsSaved(const std::wstring& ext) {
    for (auto& k : kDesign) if (ext == k.ext) return true;
    return false;
}
bool IsSavedOffice(const std::wstring& ext) {
    for (auto& k : kDocs) if (ext == k.ext) return true;
    return false;
}
const wchar_t* SavedName(const std::wstring& ext) {
    const Kind* k = Find(ext);
    return k ? k->name : L"";
}

bool SavedPicture(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    const Kind* k = Find(ext);
    if (!k || !wic) return false;
    auto stop = [&] { return cancelled && cancelled(); };
    if (ext == L"xcf") {      // nothing saved in it: drawn from its layers
        img::PsdDoc doc;
        ComPtr<IWICBitmap> b;
        if (!ReadLayers(path, ext, doc, stop)) return false;
        const double k = std::min(1.0, double(px) / std::max(doc.width, doc.height));
        const UINT w = std::max(1u, UINT(doc.width * k + .5)), h = std::max(1u, UINT(doc.height * k + .5));
        if (FAILED(DrawLayer(wic, path, doc, -1, w, h, stop, b))) return false;
        out.w = int(w); out.h = int(h);
        out.bgra.resize(size_t(w) * h * 4);
        return SUCCEEDED(b->CopyPixels(nullptr, w * 4, UINT(out.bgra.size()), out.bgra.data()));
    }
    Best best{wic, px, out};
    uint8_t h[8]{};
    {
        File f(path);
        if (!f.Read(0, h, 8)) return false;
        if (ext == L"dwg") Dwg(f, best);
        else if (ext == L"skp") Pngs(f, stop, best);
        else if (ext == L"ai") Xmp(f, best);
        else if (ext == L"indd") InDesign(f, stop, best);
        else if (ext == L"pdn" && !memcmp(h, "PDN3", 4)) PaintNet(f, best);
        else if (ext == L"idml" && h[0] == 'P' && h[1] == 'K') Idml(path, best);
        else if (ExtIn(ext, {L"afdesign", L"afphoto", L"afpub", L"af"}) && !memcmp(h, "\0\xFFKA", 4)) Affinity(f, best);
        else if (Bytes b; ext == L"clip" && ClipPicture(f, stop, b)) best.Try(b.data(), b.size());
        else if (ext == L"cdr" && !memcmp(h, "RIFF", 4)) Riff(f, best);
        else if (ExtIn(ext, {L"sldprt", L"sldasm", L"slddrw"}) && memcmp(h, "\xD0\xCF\x11\xE0", 4)) SolidWorks(f, stop, best);
    }
    if (*k->members) { if (h[0] == 'P' && h[1] == 'K') Package(path, k->members, stop, best); }
    else if (!best.side && !memcmp(h, "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8)) Compound(path, stop, best, ext == L"pot");
    return best.side > 0 && !stop();
}

} // namespace glimpse::fil
