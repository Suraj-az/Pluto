// Pluto "files" module - see fil_layers.h. Both formats are ZIP packages with the merged picture, a list of layers in XML and each
// layer's own pixels: OpenRaster keeps PNG pictures, Krita tiles of 64 x 64 pixels. Blend modes, masks, filters and layer styles
// are named but not drawn; the merged picture has them.
#include "fil_layers.h"
#include "fil_opc.h"
#include "fil_picture.h"
#include "fil_zip.h"
#include <cmath>
#include <cstring>

namespace glimpse::fil {
namespace {

using img::PsdDoc;
using img::PsdLayer;
constexpr size_t kLayers = 3000, kLayerData = 512u << 20, kMerged = 256u << 20;
constexpr int kTile = 64;

std::wstring Blend(std::string s) {
    if (const size_t c = s.find(':'); c != s.npos) s.erase(0, c + 1);
    if (s.empty() || s == "normal" || s == "src-over") return L"Normal";
    for (char& c : s) if (c == '_' || c == '-') c = ' ';
    s[0] = char(toupper(uint8_t(s[0])));
    return Utf8ToWide(s.c_str(), std::min<size_t>(s.size(), 40));
}

bool Read(zip::Archive& z, const zip::Entry* e, size_t cap, const std::function<bool()>& stop, std::string& out) {
    if (!e || e->usize > cap) return false;
    out.clear();
    out.reserve(size_t(e->usize));
    return z.Stream(*e, [&](const char* p, size_t n) { if (n > cap - out.size()) return false; out.append(p, n); return true; }, stop);
}

// Rows of the document, premultiplied BGRA, averaged down to the size asked for.
class Shrink {
public:
    Shrink(int w, int h, UINT ow, UINT oh) : w_(w), h_(h), ow_(ow), oh_(oh), col_(size_t(w)), n_(ow), acc_(size_t(ow) * 4), px(size_t(ow) * oh * 4) {
        for (int x = 0; x < w; ++x) ++n_[col_[size_t(x)] = std::min(ow - 1, UINT(uint64_t(x) * ow / uint64_t(w)))];
    }
    void Row(int y, const uint8_t* p) {
        const UINT o = std::min(oh_ - 1, UINT(uint64_t(y) * oh_ / uint64_t(h_)));
        if (o != at_) Flush(o);
        ++rows_;
        if (!p) return;
        for (int x = 0; x < w_; ++x, p += 4) { uint32_t* a = &acc_[size_t(col_[size_t(x)]) * 4]; a[0] += p[0]; a[1] += p[1]; a[2] += p[2]; a[3] += p[3]; }
    }
    void Flush(UINT next = 0) {
        for (UINT x = 0; rows_ && x < ow_; ++x) if (const uint32_t n = n_[x] * rows_) for (int k = 0; k < 4; ++k) px[(size_t(at_) * ow_ + x) * 4 + size_t(k)] = uint8_t((acc_[size_t(x) * 4 + size_t(k)] + n / 2) / n);
        std::fill(acc_.begin(), acc_.end(), 0);
        rows_ = 0;
        at_ = next;
    }

private:
    int w_, h_;
    UINT ow_, oh_, at_ = 0, rows_ = 0;
    std::vector<UINT> col_, n_;
    std::vector<uint32_t> acc_;

public:
    std::vector<uint8_t> px;
};

// LibLZF, as Krita packs its tiles.
bool Lzf(const uint8_t* s, size_t n, uint8_t* d, size_t m) {
    size_t i = 0, o = 0;
    while (i < n) {
        const unsigned c = s[i++];
        if (c < 32) {
            if (c + 1 > n - i || c + 1 > m - o) return false;
            memcpy(d + o, s + i, c + 1);
            i += c + 1; o += c + 1;
            continue;
        }
        size_t len = c >> 5;
        if (len == 7) { if (i >= n) return false; len += s[i++]; }
        if (i >= n) return false;
        const size_t back = (size_t(c & 31) << 8 | s[i++]) + 1;
        len += 2;
        if (back > o || len > m - o) return false;
        for (; len; --len, ++o) d[o] = d[o - back];
    }
    return o == m;
}

struct Space { int channels, bytes; };       // of one pixel; blue, green, red, alpha or grey, alpha
bool SpaceOf(const std::string& name, Space& s) {
    static const std::pair<const char*, Space> known[] = {{"RGBA", {4, 1}}, {"RGBA16", {4, 2}}, {"GRAYA", {2, 1}}, {"GRAYA16", {2, 2}}};
    for (auto& [n, v] : known) if (name == n) { s = v; return true; }
    return false;
}

struct Tile { int x, y; size_t at, size; };

bool Tiles(const std::string& d, int pixel, std::vector<Tile>& out) {
    size_t p = 0;
    int left = -1;
    auto line = [&](std::string& l) { const size_t e = d.find('\n', p); if (e == d.npos || e - p > 100) return false; l.assign(d, p, e - p); p = e + 1; return true; };
    std::string l;
    for (int i = 0; i < 8 && left < 0; ++i) {
        if (!line(l)) return false;
        const size_t sp = l.find(' ');
        if (sp == l.npos) return false;
        const std::string k = l.substr(0, sp);
        const int v = atoi(l.c_str() + sp);
        if ((k == "VERSION" && v != 2) || ((k == "TILEWIDTH" || k == "TILEHEIGHT") && v != kTile) || (k == "PIXELSIZE" && v != pixel)) return false;
        if (k == "DATA") left = v;
    }
    if (left < 0 || left > 4000000) return false;
    for (; left > 0; --left) {
        int x = 0, y = 0, n = 0;
        char how[8]{};
        if (!line(l) || sscanf_s(l.c_str(), "%d,%d,%7[A-Z],%d", &x, &y, how, unsigned(sizeof how), &n) != 4 || strcmp(how, "LZF") || n < 2 || size_t(n) > d.size() - p) return false;
        out.push_back({x, y, p, size_t(n)});
        p += size_t(n);
    }
    std::sort(out.begin(), out.end(), [](const Tile& a, const Tile& b) { return a.y < b.y; });
    return true;
}

HRESULT Krita(zip::Archive& z, const PsdDoc& doc, const PsdLayer& l, const std::function<bool()>& stop, Shrink& to) {
    Space sp{};
    std::string data, rest;
    std::vector<Tile> tiles;
    if (!SpaceOf(l.space, sp) || !Read(z, z.Find(l.member.c_str()), kLayerData, stop, data)) return stop() ? E_ABORT : E_FAIL;
    const size_t pixel = size_t(sp.channels) * sp.bytes, one = size_t(kTile) * kTile;
    if (!Tiles(data, int(pixel), tiles)) return E_FAIL;
    // Into premultiplied 8 bit.
    auto put = [&](const uint8_t* plane, size_t step, size_t gap, uint8_t* o) {      // step: from one byte of the pixel to the next, gap: bytes of it kept apart
        auto ch = [&](int c) { return plane[(size_t(c) * sp.bytes + size_t(sp.bytes - 1)) * gap + step]; };       // the high byte is enough
        const uint32_t a = ch(sp.channels - 1);
        for (int k = 0; k < 3; ++k) o[k] = uint8_t((ch(sp.channels == 4 ? k : 0) * a + 127) / 255);
        o[3] = uint8_t(a);
    };
    uint8_t def[4]{};
    if (Read(z, z.Find((l.member + L".defaultpixel").c_str()), 64, stop, rest) && rest.size() >= pixel) put(reinterpret_cast<const uint8_t*>(rest.data()), 0, 1, def);
    const size_t row = size_t(doc.width) * 4;
    Bytes strip(row * kTile), raw(one * pixel);
    size_t next = 0;
    int have = INT_MIN;
    bool any = false;
    for (int y = 0; y < doc.height; ++y) {
        const int ly = y - l.top, ty = ly >= 0 ? ly / kTile * kTile : -((kTile - 1 - ly) / kTile) * kTile;
        if (ty != have) {
            if (stop()) return E_ABORT;
            have = ty;
            any = def[3] != 0;
            if (any) for (size_t i = 0; i < strip.size(); i += 4) memcpy(&strip[i], def, 4); else std::fill(strip.begin(), strip.end(), uint8_t(0));
            while (next < tiles.size() && tiles[next].y < ty) ++next;
            for (; next < tiles.size() && tiles[next].y == ty; ++next) {
                const Tile& t = tiles[next];
                const int64_t x0 = int64_t(t.x) + l.left;
                if (x0 <= -kTile || x0 >= doc.width) continue;
                const auto* s = reinterpret_cast<const uint8_t*>(data.data()) + t.at;
                const bool packed = s[0] == 1;
                if (packed ? !Lzf(s + 1, t.size - 1, raw.data(), raw.size()) : t.size - 1 != raw.size()) return E_FAIL;
                if (!packed) memcpy(raw.data(), s + 1, raw.size());
                any = true;
                for (int j = 0; j < kTile; ++j) for (int i = std::max(0, int(-x0)); i < kTile && x0 + i < doc.width; ++i) {
                    const size_t n = size_t(j) * kTile + size_t(i);
                    // Packed tiles keep the first byte of all pixels together, then the second...
                    put(packed ? raw.data() : raw.data() + n * pixel, packed ? n : 0, packed ? one : 1, &strip[size_t(j) * row + size_t(x0 + i) * 4]);
                }
            }
        }
        to.Row(y, any ? &strip[size_t(ly - ty) * row] : nullptr);
    }
    return S_OK;
}

HRESULT Raster(IWICImagingFactory* f, zip::Archive& z, const PsdDoc& doc, const PsdLayer& l, const std::function<bool()>& stop, Shrink& to) {
    std::string data;
    thumbs::Pixels p;
    UINT w = 0, h = 0;
    if (l.Width() <= 0 || uint64_t(l.Width()) * uint64_t(l.Height()) > (128ull << 20)) return E_FAIL;
    if (!Read(z, z.Find(l.member.c_str()), kLayerData, stop, data)) return stop() ? E_ABORT : E_FAIL;
    if (!Decode(f, reinterpret_cast<const uint8_t*>(data.data()), data.size(), 1 << 20, p, &w, &h, kLayerData) || p.w != l.Width() || p.h != l.Height()) return E_FAIL;
    Bytes row(size_t(doc.width) * 4);
    const int64_t x0 = std::max(0, l.left), x1 = std::min<int64_t>(doc.width, int64_t(l.left) + p.w);
    for (int y = 0; y < doc.height; ++y) {
        if (!(y & 255) && stop()) return E_ABORT;
        const int64_t ly = int64_t(y) - l.top;
        const bool in = ly >= 0 && ly < p.h && x1 > x0;
        if (in) memcpy(&row[size_t(x0) * 4], &p.bgra[(size_t(ly) * size_t(p.w) + size_t(x0 - l.left)) * 4], size_t(x1 - x0) * 4);
        to.Row(y, in ? row.data() : nullptr);
    }
    return S_OK;
}

// Krita keeps the pixels in the layer's own colour space.
void ToSrgb(IWICImagingFactory* f, const std::string& icc, ComPtr<IWICBitmap>& b) {
    ComPtr<IWICColorContext> from, to;
    ComPtr<IWICColorTransform> t;
    ComPtr<IWICFormatConverter> straight, back;
    ComPtr<IWICBitmap> out;
    if (icc.size() < 128 || FAILED(f->CreateColorContext(&from)) || FAILED(from->InitializeFromMemory(reinterpret_cast<const BYTE*>(icc.data()), UINT(icc.size()))) || FAILED(f->CreateColorContext(&to)) ||
        FAILED(to->InitializeFromExifColorSpace(1)) || FAILED(f->CreateFormatConverter(&straight)) || FAILED(straight->Initialize(b.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
        FAILED(f->CreateColorTransformer(&t)) || FAILED(t->Initialize(straight.Get(), from.Get(), to.Get(), GUID_WICPixelFormat32bppBGRA)) || FAILED(f->CreateFormatConverter(&back)) ||
        FAILED(back->Initialize(t.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) || FAILED(f->CreateBitmapFromSource(back.Get(), WICBitmapCacheOnLoad, &out))) return;
    b = out;
}

} // namespace

bool ReadLayers(const std::wstring& path, const std::wstring& ext, PsdDoc& doc, const std::function<bool()>& stop) {
    using namespace opc;
    zip::Archive z;
    std::string xml;
    const bool kra = ext == L"kra";
    if (!z.Open(path, 50000, nullptr, 32u << 20) || !Read(z, z.Find(kra ? L"maindoc.xml" : L"stack.xml"), 16u << 20, stop, xml)) return false;
    doc.package = true;
    doc.channels = 4; doc.depth = 8; doc.mode = 3;
    std::wstring folder;
    Xml x(xml);
    Tag t;
    std::string_view text;
    int depth = -1;
    bool image = false;
    for (int k; (k = x.Next(t, text)) != 0 && doc.layers.size() < kLayers;) {
        if (k != 1) continue;
        const auto q = Local(t.qname);
        const bool folderTag = kra ? q == "layers" || q == "masks" : q == "stack";
        if (t.close) { if (folderTag) --depth; continue; }
        auto num = [&](const char* n) { return int(std::clamp(strtod(Attr(t.attrs, n).c_str(), nullptr), -1e8, 1e8)); };
        if (kra ? q == "IMAGE" : q == "image") {
            if (image) break;            // Krita's animation or a second picture
            image = true;
            doc.width = num(kra ? "width" : "w"); doc.height = num(kra ? "height" : "h");
            folder = Wide(Attr(t.attrs, "name"));
            doc.about = kra ? L"Krita" : L"OpenRaster";
            doc.space = kra ? Attr(t.attrs, "colorspacename") : "RGBA";
            if (!doc.space.empty() && doc.space != "RGBA") doc.about += L", " + Wide(doc.space);
            continue;
        }
        if (q == "DOC" && kra) continue;
        if (!image) continue;
        if (folderTag && (kra || depth < 0)) { if (!t.self) ++depth; continue; }
        const bool mask = kra && q == "mask";
        if (q != "layer" && !mask && !folderTag) continue;
        PsdLayer l;
        l.name = Wide(Attr(t.attrs, "name")).substr(0, 300);
        l.depth = std::clamp(depth, 0, 64);
        l.left = num("x"); l.top = num("y");
        l.right = l.left; l.bottom = l.top;
        l.blendText = Blend(Attr(t.attrs, kra ? "compositeop" : "composite-op"));
        const std::string op = Attr(t.attrs, "opacity");
        if (!op.empty()) l.opacity = uint8_t(std::clamp(strtod(op.c_str(), nullptr) * (kra ? 1 : 255), 0.0, 255.0) + .5);
        if (kra) {
            const std::string kind = Attr(t.attrs, "nodetype");
            l.hidden = Attr(t.attrs, "visible") == "0";
            l.kind = mask ? PsdLayer::Mask : kind == "paintlayer" ? PsdLayer::Pixel : kind == "grouplayer" ? PsdLayer::Group : kind == "shapelayer" ? PsdLayer::Vector : kind == "adjustmentlayer" ? PsdLayer::Adjustment
                   : kind == "generatorlayer" ? PsdLayer::Fill : kind == "clonelayer" ? PsdLayer::Clone : kind == "filelayer" ? PsdLayer::Linked : PsdLayer::Empty;
            if (l.kind == PsdLayer::Pixel) {
                l.space = Attr(t.attrs, "colorspacename");
                if (l.space.empty()) l.space = doc.space;
                l.member = folder + L"/layers/" + Wide(Attr(t.attrs, "filename"));
                Space s;
                l.drawable = SpaceOf(l.space, s) && z.Find(l.member.c_str());
            }
        } else {
            l.hidden = Attr(t.attrs, "visibility") == "hidden";
            l.kind = folderTag ? PsdLayer::Group : PsdLayer::Pixel;
            l.member = Wide(Attr(t.attrs, "src"));
            const zip::Entry* e = folderTag ? nullptr : z.Find(l.member.c_str());
            std::string head;
            if (e && !stop()) z.Stream(*e, [&](const char* p, size_t n) { head.append(p, std::min<size_t>(n, 32)); return head.size() < 32; }, stop);
            if (head.size() >= 24 && !head.compare(0, 8, "\x89PNG\r\n\x1A\n")) {
                const uint32_t w = Be32(reinterpret_cast<const uint8_t*>(head.data()) + 16), h = Be32(reinterpret_cast<const uint8_t*>(head.data()) + 20);
                if (w && h && w < 100000 && h < 100000) { l.right = l.left + int(w); l.bottom = l.top + int(h); l.drawable = true; }
            }
            if (folderTag && !t.self) ++depth;
        }
        doc.layers.push_back(std::move(l));
    }
    if (stop() || doc.width <= 0 || doc.height <= 0 || doc.width > 100000 || doc.height > 100000) return false;
    std::reverse(doc.layers.begin(), doc.layers.end());       // both list the top one first
    // The merged picture has to be the whole one; a small preview isn't.
    if (const zip::Entry* e = z.Find(L"mergedimage.png")) {
        std::string head;
        z.Stream(*e, [&](const char* p, size_t n) { head.append(p, std::min<size_t>(n, 32)); return head.size() < 32; }, stop);
        doc.imageData = head.size() >= 24 && Be32(reinterpret_cast<const uint8_t*>(head.data()) + 16) == uint32_t(doc.width) && Be32(reinterpret_cast<const uint8_t*>(head.data()) + 20) == uint32_t(doc.height) && e->usize <= kMerged;
    }
    if (!kra && !doc.imageData && !doc.layers.empty()) {
        uint64_t all = 0;
        doc.plain = true;
        for (auto& l : doc.layers) { all += uint64_t(l.Width()) * uint64_t(l.Height()); if (l.kind != PsdLayer::Pixel || (!l.hidden && (!l.drawable || l.blendText != L"Normal"))) doc.plain = false; }
        doc.plain = doc.plain && all < 400000000;
    }
    return true;
}

HRESULT DrawLayer(IWICImagingFactory* f, const std::wstring& path, const PsdDoc& doc, int layer, UINT outW, UINT outH, const std::function<bool()>& cancelled, ComPtr<IWICBitmap>& out) {
    auto stop = [&] { return cancelled && cancelled(); };
    zip::Archive z;
    if (!outW || !outH || outW > UINT(doc.width) || outH > UINT(doc.height)) return E_INVALIDARG;
    if (!z.Open(path, 50000, nullptr, 32u << 20)) return E_FAIL;
    std::string data;
    if (layer < 0 && !doc.imageData && doc.plain) {
        std::vector<uint8_t> sum(size_t(outW) * outH * 4);
        for (const PsdLayer& l : doc.layers) {
            if (l.hidden || !l.opacity) continue;
            Shrink one(doc.width, doc.height, outW, outH);
            if (const HRESULT hr = Raster(f, z, doc, l, stop, one); FAILED(hr)) return hr;
            one.Flush();
            for (size_t i = 0; i < sum.size(); i += 4) {
                const uint32_t a = one.px[i + 3] * l.opacity;
                if (a) for (size_t k = 0; k < 4; ++k) sum[i + k] = uint8_t(std::min(255u, (one.px[i + k] * l.opacity * 255u + sum[i + k] * (65025u - a) + 32512u) / 65025u));
            }
        }
        return f->CreateBitmapFromMemory(outW, outH, GUID_WICPixelFormat32bppPBGRA, outW * 4, UINT(sum.size()), sum.data(), &out);
    }
    if (layer < 0) {
        thumbs::Pixels p;
        if (!doc.imageData || !Read(z, z.Find(L"mergedimage.png"), kMerged, stop, data)) return stop() ? E_ABORT : E_FAIL;
        if (!Decode(f, reinterpret_cast<const uint8_t*>(data.data()), data.size(), int(std::max(outW, outH)), p, nullptr, nullptr, kMerged)) return E_FAIL;
        out = thumbs::ToBitmap(f, p);
        return out ? S_OK : E_FAIL;
    }
    if (!img::PsdLayerDrawable(doc, layer)) return E_NOTIMPL;
    const PsdLayer& l = doc.layers[size_t(layer)];
    Shrink to(doc.width, doc.height, outW, outH);
    const HRESULT hr = l.space.empty() ? Raster(f, z, doc, l, stop, to) : Krita(z, doc, l, stop, to);
    if (FAILED(hr)) return hr;
    to.Flush();
    const HRESULT made = f->CreateBitmapFromMemory(outW, outH, GUID_WICPixelFormat32bppPBGRA, outW * 4, UINT(to.px.size()), to.px.data(), &out);
    if (SUCCEEDED(made) && !l.space.empty() && Read(z, z.Find((l.member + L".icc").c_str()), 8u << 20, stop, data) && data.find("srgbtrc") == data.npos && data.find("sRGB IEC") == data.npos && data.find("sRGB built-in") == data.npos) ToSrgb(f, data, out);
    return made;
}

} // namespace glimpse::fil
