// Pluto image module - Photoshop documents read directly. See img_psd.h.
#include "image/img_psd.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::img {
namespace {

// Read-only memory map of the whole file (64-bit address space; the OS pages in only what is touched).
struct Mapped {
    HANDLE file = INVALID_HANDLE_VALUE, map = nullptr;
    const uint8_t* p = nullptr;
    uint64_t size = 0;
    bool Open(const std::wstring& path) {
        file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(file, &sz) || sz.QuadPart < 26) return false;
        size = uint64_t(sz.QuadPart);
        map = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map) return false;
        p = static_cast<const uint8_t*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0));
        return p != nullptr;
    }
    ~Mapped() {
        if (p) UnmapViewOfFile(p);
        if (map) CloseHandle(map);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};

// Bounds-checked big-endian reader. Any read past the end sets bad and returns 0.
struct Reader {
    const uint8_t* p;
    uint64_t size, pos = 0;
    bool bad = false;
    bool Has(uint64_t n) const { return !bad && pos <= size && n <= size - pos; }
    uint64_t Get(int bytes) {
        if (!Has(uint64_t(bytes))) { bad = true; return 0; }
        uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) v = (v << 8) | p[pos + i];
        pos += uint64_t(bytes);
        return v;
    }
    uint32_t U8() { return uint32_t(Get(1)); }
    uint32_t U16() { return uint32_t(Get(2)); }
    uint32_t U32() { return uint32_t(Get(4)); }
    uint64_t U64() { return Get(8); }
    void Skip(uint64_t n) { if (!Has(n)) bad = true; else pos += n; }
    bool Tag(const char* t) { return Has(4) && !memcmp(p + pos, t, 4); }
};

// Keys whose length field is 8 bytes in a PSB.
bool LongKey(const char* k) {
    static const char* keys[] = {"LMsk", "Lr16", "Lr32", "Layr", "Mt16", "Mt32", "Mtrn", "Alph", "FMsk", "lnk2", "FEid", "FXid", "PxSD"};
    for (auto* x : keys) if (!memcmp(k, x, 4)) return true;
    return false;
}

bool AdjustmentKey(const char* k) {
    static const char* keys[] = {"levl", "curv", "brit", "blnc", "blwh", "hue ", "hue2", "selc", "mixr", "grdm", "phfl", "expA",
                                 "vibA", "CgEd", "nvrt", "post", "thrs", "clrL"};
    for (auto* x : keys) if (!memcmp(k, x, 4)) return true;
    return false;
}

bool ParseLayerInfo(Reader& r, uint64_t end, PsdDoc& doc) {
    if (!r.Has(2)) return false;
    int count = int16_t(r.U16());
    doc.mergedAlpha = count < 0;
    count = std::min(std::abs(count), 10000);
    std::vector<PsdLayer> layers;
    layers.reserve(size_t(count));
    for (int i = 0; i < count && !r.bad; ++i) {
        PsdLayer L;
        L.top = int32_t(r.U32()); L.left = int32_t(r.U32()); L.bottom = int32_t(r.U32()); L.right = int32_t(r.U32());
        // Larger than any document can be, or inside out: damaged, so there is nothing of it to show.
        const int64_t w = int64_t(L.right) - L.left, h = int64_t(L.bottom) - L.top;
        if (w < 0 || h < 0 || w > 300000 || h > 300000) L.top = L.left = L.bottom = L.right = 0;
        int nch = int(r.U16());
        if (nch > 56) return false;
        for (int c = 0; c < nch; ++c) {
            PsdLayer::Chan ch;
            ch.id = int16_t(r.U16());
            ch.length = doc.psb ? r.U64() : r.U32();
            L.chans.push_back(ch);
        }
        if (!r.Tag("8BIM") && !r.Tag("8B64")) return false;
        r.Skip(4);
        for (int k = 0; k < 4; ++k) L.blend[k] = char(r.U8());
        L.opacity = uint8_t(r.U8());
        L.clipped = r.U8() != 0;
        uint32_t flags = r.U8();
        L.hidden = (flags & 2) != 0;
        r.Skip(1);
        uint64_t extra = r.U32(), extraEnd = r.pos + extra;
        if (r.bad || extraEnd > end) return false;
        r.Skip(r.U32());   // layer mask data
        r.Skip(r.U32());   // blending ranges
        uint32_t nlen = r.U8();
        if (r.Has(nlen)) {
            std::string ansi(reinterpret_cast<const char*>(r.p + r.pos), nlen);
            int n = MultiByteToWideChar(AnsiCodePage(), 0, ansi.data(), int(ansi.size()), nullptr, 0);
            L.name.resize(size_t(std::max(n, 0)));
            if (n > 0) MultiByteToWideChar(AnsiCodePage(), 0, ansi.data(), int(ansi.size()), L.name.data(), n);
        }
        r.Skip(((nlen + 1 + 3) & ~3u) - 1);   // the Pascal string is padded to 4 bytes with its length byte
        bool sawKind = false;
        while (!r.bad && r.pos + 12 <= extraEnd) {
            if (!r.Tag("8BIM") && !r.Tag("8B64")) break;
            r.Skip(4);
            char key[5] = {};
            for (int k = 0; k < 4; ++k) key[k] = char(r.U8());
            uint64_t len = doc.psb && LongKey(key) ? r.U64() : r.U32();
            uint64_t dataStart = r.pos;
            if (r.bad || dataStart > extraEnd || len > extraEnd - dataStart) break;
            Reader d{r.p, dataStart + len, dataStart};
            if (!memcmp(key, "luni", 4)) {
                uint32_t n = d.U32();
                std::wstring w;
                for (uint32_t c = 0; c < n && c < 2048 && !d.bad; ++c) w += wchar_t(d.U16());
                while (!w.empty() && w.back() == 0) w.pop_back();
                if (!d.bad && !w.empty()) L.name = w;
            } else if (!memcmp(key, "lsct", 4) || !memcmp(key, "lsdk", 4)) {
                uint32_t t = d.U32();
                if (t == 1 || t == 2) { L.kind = PsdLayer::Group; sawKind = true; }
                else if (t == 3) { L.kind = PsdLayer::GroupEnd; sawKind = true; }
            } else if (!sawKind && (!memcmp(key, "TySh", 4) || !memcmp(key, "tySh", 4))) {
                L.kind = PsdLayer::Text; sawKind = true;
            } else if (!sawKind && (!memcmp(key, "SoLd", 4) || !memcmp(key, "PlLd", 4) || !memcmp(key, "SoLE", 4))) {
                L.kind = PsdLayer::Smart; sawKind = true;
            } else if (!sawKind && (!memcmp(key, "SoCo", 4) || !memcmp(key, "GdFl", 4) || !memcmp(key, "PtFl", 4))) {
                L.kind = PsdLayer::Fill; sawKind = true;
            } else if (!sawKind && AdjustmentKey(key)) {
                L.kind = PsdLayer::Adjustment; sawKind = true;
            }
            r.pos = dataStart + len;
        }
        r.pos = extraEnd;
        if (L.kind == PsdLayer::Pixel && (L.Width() <= 0 || L.Height() <= 0)) L.kind = PsdLayer::Empty;
        layers.push_back(std::move(L));
    }
    if (r.bad) return false;
    // Channel image data follows the records, layer by layer, channel by channel.
    uint64_t q = r.pos;
    for (auto& L : layers)
        for (auto& c : L.chans) {
            c.offset = q;
            if (c.length > end - std::min(end, q)) { c.length = 0; c.offset = 0; }
            q += c.length;
        }
    // Folder nesting: from the top of the panel down, a group opens a level and its end marker closes it.
    int depth = 0;
    for (size_t i = layers.size(); i-- > 0;) {
        auto& L = layers[i];
        if (L.kind == PsdLayer::GroupEnd) { depth = std::max(0, depth - 1); continue; }
        L.depth = depth;
        if (L.kind == PsdLayer::Group) ++depth;
    }
    doc.layers = std::move(layers);
    return true;
}

// ---- pixels
struct Plane {
    const uint8_t* data = nullptr;   // raw: first row; RLE: unused (rows below)
    int comp = 0, rows = 0, rowBytes = 0;
    std::vector<uint64_t> rowOff;    // RLE: absolute offset of each row's PackBits data
    std::vector<uint32_t> rowLen;
};

// Unpacks one PackBits row (Apple RLE) into out (rowBytes). Truncated input leaves the rest zero.
void UnpackBits(const uint8_t* s, size_t n, uint8_t* out, size_t outLen) {
    size_t i = 0, o = 0;
    while (i < n && o < outLen) {
        int8_t h = int8_t(s[i++]);
        if (h >= 0) {
            size_t c = std::min<size_t>(size_t(h) + 1, std::min(n - i, outLen - o));
            memcpy(out + o, s + i, c);
            i += c; o += c;
        } else if (h != -128) {
            if (i >= n) break;
            size_t c = std::min<size_t>(size_t(1 - h), outLen - o);
            memset(out + o, s[i++], c);
            o += c;
        }
    }
    if (o < outLen) memset(out + o, 0, outLen - o);
}

uint8_t To8(const uint8_t* s, int depth, int x) {
    if (depth == 8) return s[x];
    if (depth == 16) return s[x * 2];
    uint32_t u = (uint32_t(s[x * 4]) << 24) | (uint32_t(s[x * 4 + 1]) << 16) | (uint32_t(s[x * 4 + 2]) << 8) | s[x * 4 + 3];
    float f;
    memcpy(&f, &u, 4);
    if (!(f > 0)) return 0;
    if (f >= 1) return 255;
    return uint8_t(std::lround(std::pow(f, 1.0f / 2.2f) * 255.f));   // 32-bit documents are linear
}

// Transparency is never gamma-encoded.
uint8_t Alpha8(const uint8_t* s, int depth, int x) {
    if (depth == 8) return s[x];
    if (depth == 16) return s[x * 2];
    uint32_t u = (uint32_t(s[x * 4]) << 24) | (uint32_t(s[x * 4 + 1]) << 16) | (uint32_t(s[x * 4 + 2]) << 8) | s[x * 4 + 3];
    float f;
    memcpy(&f, &u, 4);
    return !(f > 0) ? 0 : f >= 1 ? 255 : uint8_t(std::lround(f * 255.f));
}

} // namespace

std::wstring PsdDoc::ModeName() const {
    switch (mode) {
    case 0: return L"Bitmap";
    case 1: return L"Grayscale";
    case 2: return L"Indexed";
    case 3: return L"RGB";
    case 4: return L"CMYK";
    case 7: return L"Multichannel";
    case 8: return L"Duotone";
    case 9: return L"Lab";
    }
    return Format(L"mode %d", mode);
}

std::wstring PsdBlendName(const char* k) {
    static const struct { const char* key; const wchar_t* name; } names[] = {
        {"pass", L"Pass through"}, {"norm", L"Normal"}, {"diss", L"Dissolve"}, {"dark", L"Darken"}, {"mul ", L"Multiply"},
        {"idiv", L"Color burn"}, {"lbrn", L"Linear burn"}, {"dkCl", L"Darker color"}, {"lite", L"Lighten"}, {"scrn", L"Screen"},
        {"div ", L"Color dodge"}, {"lddg", L"Linear dodge (add)"}, {"lgCl", L"Lighter color"}, {"over", L"Overlay"},
        {"sLit", L"Soft light"}, {"hLit", L"Hard light"}, {"vLit", L"Vivid light"}, {"lLit", L"Linear light"}, {"pLit", L"Pin light"},
        {"hMix", L"Hard mix"}, {"diff", L"Difference"}, {"smud", L"Exclusion"}, {"fsub", L"Subtract"}, {"fdiv", L"Divide"},
        {"hue ", L"Hue"}, {"sat ", L"Saturation"}, {"colr", L"Color"}, {"lum ", L"Luminosity"}};
    for (auto& n : names) if (!memcmp(k, n.key, 4)) return n.name;
    std::wstring w;
    for (int i = 0; i < 4 && k[i]; ++i) w += wchar_t(uint8_t(k[i]));
    return w;
}

bool ReadPsd(const std::wstring& path, PsdDoc& doc, std::wstring& err, bool* wrongSignature) {
    if (wrongSignature) *wrongSignature = false;
    Mapped m;
    if (!m.Open(path)) { err = L"cannot read the file"; return false; }
    Reader r{m.p, m.size};
    if (!r.Tag("8BPS")) {
        if (wrongSignature) *wrongSignature = true;
        err = L"not a Photoshop document";
        return false;
    }
    r.Skip(4);
    uint32_t ver = r.U16();
    if (ver != 1 && ver != 2) { err = L"unknown Photoshop version"; return false; }
    doc.psb = ver == 2;
    r.Skip(6);
    doc.channels = int(r.U16());
    doc.height = int(r.U32());
    doc.width = int(r.U32());
    doc.depth = int(r.U16());
    doc.mode = int(r.U16());
    if (r.bad || doc.width <= 0 || doc.height <= 0 || doc.channels <= 0 || doc.width > 300000 || doc.height > 300000) {
        err = L"damaged Photoshop header"; return false;
    }
    r.Skip(r.U32());   // colour mode data
    r.Skip(r.U32());   // image resources
    uint64_t lmLen = doc.psb ? r.U64() : r.U32();
    uint64_t lmStart = r.pos;
    if (r.bad || lmLen > m.size - lmStart) { err = L"damaged Photoshop file"; return false; }
    uint64_t lmEnd = lmStart + lmLen;
    if (lmLen) {
        uint64_t liLen = doc.psb ? r.U64() : r.U32();
        uint64_t liStart = r.pos;
        if (!r.bad && liLen && liStart <= lmEnd && liLen <= lmEnd - liStart) {
            Reader li{m.p, liStart + liLen, liStart};
            ParseLayerInfo(li, liStart + liLen, doc);
        }
        r.pos = liStart + liLen;
        // Global layer mask info, then tagged blocks. 16 / 32-bit documents keep their layers in Lr16 / Lr32 here.
        r.Skip(r.U32());
        while (!r.bad && r.pos + 12 <= lmEnd && doc.layers.empty()) {
            if (!r.Tag("8BIM") && !r.Tag("8B64")) break;
            r.Skip(4);
            char key[5] = {};
            for (int k = 0; k < 4; ++k) key[k] = char(r.U8());
            uint64_t len = doc.psb && LongKey(key) ? r.U64() : r.U32();
            uint64_t ds = r.pos;
            if (r.bad || ds > lmEnd || len > lmEnd - ds) break;
            if (!memcmp(key, "Lr16", 4) || !memcmp(key, "Lr32", 4) || !memcmp(key, "Layr", 4)) {
                Reader li{m.p, ds + len, ds};
                ParseLayerInfo(li, ds + len, doc);
            }
            r.pos = ds + ((len + 3) & ~uint64_t(3));
        }
    }
    if (lmEnd + 2 <= m.size) doc.imageData = lmEnd;
    return true;
}

bool PsdLayerDrawable(const PsdDoc& doc, int layer) {
    if (doc.package) return layer >= 0 && layer < int(doc.layers.size()) && doc.layers[size_t(layer)].drawable;
    if (layer < 0 || layer >= int(doc.layers.size()) || !doc.Supported()) return false;
    const auto& L = doc.layers[size_t(layer)];
    if (L.Width() <= 0 || L.Height() <= 0 || L.kind == PsdLayer::Group || L.kind == PsdLayer::GroupEnd) return false;
    int need = doc.mode == 3 ? 3 : doc.mode == 4 ? 4 : 1, have = 0;
    for (auto& c : L.chans) if (c.id >= 0 && c.id < need && c.offset) ++have;
    return have == need;
}

HRESULT DecodePsd(IWICImagingFactory* f, const std::wstring& path, const PsdDoc& doc, int layer, UINT outW, UINT outH,
                  const std::function<bool()>& cancelled, ComPtr<IWICBitmap>& out) {
    if (!doc.Supported() || !outW || !outH) return E_NOTIMPL;
    Mapped m;
    if (!m.Open(path)) return HRESULT_FROM_WIN32(GetLastError());
    const int depth = doc.depth, bps = depth / 8;
    const int ncolor = doc.mode == 3 ? 3 : doc.mode == 4 ? 4 : 1;
    // The region the planes cover (document for the merged image, the layer's rectangle otherwise).
    int rx = 0, ry = 0, rw = doc.width, rh = doc.height;
    Plane color[4], alpha;
    bool hasAlpha = false;
    auto setupPlane = [&](Plane& pl, uint64_t at, int rows, int rowBytes, int comp, uint64_t& rleCursor, const uint8_t* counts,
                          int countBytes) -> bool {
        pl.comp = comp; pl.rows = rows; pl.rowBytes = rowBytes;
        if (comp == 0) {
            if (at > m.size || uint64_t(rows) * uint64_t(rowBytes) > m.size - at) return false;
            pl.data = m.p + at;
            return true;
        }
        if (comp != 1) return false;   // ZIP: not supported here
        pl.rowOff.resize(size_t(rows));
        pl.rowLen.resize(size_t(rows));
        for (int y = 0; y < rows; ++y) {
            uint32_t n = 0;
            for (int b = 0; b < countBytes; ++b) n = (n << 8) | counts[size_t(y) * countBytes + b];
            pl.rowOff[size_t(y)] = rleCursor;
            pl.rowLen[size_t(y)] = n;
            if (rleCursor > m.size || n > m.size - rleCursor) return false;
            rleCursor += n;
        }
        return true;
    };
    const int countBytes = doc.psb ? 4 : 2;
    if (layer < 0) {
        if (!doc.imageData || doc.imageData + 2 > m.size) return E_FAIL;
        int comp = (m.p[doc.imageData] << 8) | m.p[doc.imageData + 1];
        uint64_t at = doc.imageData + 2;
        int nplanes = std::min(doc.channels, ncolor + (doc.mergedAlpha ? 1 : 0));
        hasAlpha = doc.mergedAlpha && doc.channels > ncolor;
        uint64_t rowBytes = uint64_t(doc.width) * bps, planeRows = uint64_t(doc.height);
        if (comp == 0) {
            for (int c = 0; c < nplanes; ++c)
                if (!setupPlane(c < ncolor ? color[c] : alpha, at + uint64_t(c) * planeRows * rowBytes, doc.height, int(rowBytes), 0, at, nullptr, 0))
                    return E_FAIL;
        } else if (comp == 1) {
            uint64_t table = uint64_t(doc.channels) * planeRows * countBytes;
            if (table > m.size - at) return E_FAIL;
            uint64_t cursor = at + table;
            for (int c = 0; c < nplanes; ++c)
                if (!setupPlane(c < ncolor ? color[c] : alpha, 0, doc.height, int(rowBytes), 1, cursor,
                                m.p + at + uint64_t(c) * planeRows * countBytes, countBytes))
                    return E_FAIL;
        } else {
            return E_NOTIMPL;
        }
    } else {
        if (!PsdLayerDrawable(doc, layer)) return E_NOTIMPL;
        const auto& L = doc.layers[size_t(layer)];
        rx = L.left; ry = L.top; rw = L.Width(); rh = L.Height();
        uint64_t rowBytes = uint64_t(rw) * bps;
        for (auto& c : L.chans) {
            if (!c.offset || c.length < 2 || (c.id >= ncolor) || c.id < -1) continue;
            Plane& pl = c.id == -1 ? alpha : color[c.id];
            int comp = (m.p[c.offset] << 8) | m.p[c.offset + 1];
            uint64_t at = c.offset + 2;
            if (comp == 1) {
                uint64_t table = uint64_t(rh) * countBytes;
                if (table > c.length - 2) return E_FAIL;
                uint64_t cursor = at + table;
                if (!setupPlane(pl, 0, rh, int(rowBytes), 1, cursor, m.p + at, countBytes)) return E_FAIL;
            } else if (comp == 0) {
                if (!setupPlane(pl, at, rh, int(rowBytes), 0, at, nullptr, 0)) return E_FAIL;
            } else {
                return E_NOTIMPL;
            }
            if (c.id == -1) hasAlpha = true;
        }
    }

    // Box filter from document pixels to the output: each output pixel averages the source pixels that fall in it.
    const double sx = double(outW) / doc.width, sy = double(outH) / doc.height;
    std::vector<uint32_t> colOut(size_t(doc.width));
    std::vector<uint32_t> colCount(outW, 0);
    for (int x = 0; x < doc.width; ++x) {
        uint32_t o = std::min<uint32_t>(outW - 1, uint32_t(x * sx));
        colOut[size_t(x)] = o;
        ++colCount[o];
    }
    std::vector<uint32_t> rowCount(outH, 0);
    for (int y = 0; y < doc.height; ++y) ++rowCount[std::min<uint32_t>(outH - 1, uint32_t(y * sy))];
    std::vector<uint8_t> px(size_t(outW) * outH * 4, 0);
    std::vector<uint64_t> acc(size_t(outW) * 4);
    std::vector<uint8_t> rowBuf[5];
    for (auto& b : rowBuf) b.resize(size_t(rw) * bps);
    auto readRow = [&](Plane& pl, int y, std::vector<uint8_t>& buf) -> const uint8_t* {
        if (pl.comp == 0) return pl.data + size_t(y) * pl.rowBytes;
        UnpackBits(m.p + pl.rowOff[size_t(y)], pl.rowLen[size_t(y)], buf.data(), buf.size());
        return buf.data();
    };
    uint32_t curOut = UINT32_MAX;
    auto flush = [&](uint32_t oy) {
        for (uint32_t ox = 0; ox < outW; ++ox) {
            uint64_t n = uint64_t(colCount[ox]) * rowCount[oy];
            uint8_t* d = &px[(size_t(oy) * outW + ox) * 4];
            if (!n) continue;
            for (int k = 0; k < 4; ++k) d[k] = uint8_t(std::min<uint64_t>(255, (acc[size_t(ox) * 4 + k] + n / 2) / n));
        }
        std::fill(acc.begin(), acc.end(), 0);
    };
    // CMYK is stored inverted (255 = no ink); a plain conversion is close enough for a preview.
    for (int y = 0; y < doc.height; ++y) {
        if ((y & 63) == 0 && cancelled && cancelled()) return E_ABORT;
        uint32_t oy = std::min<uint32_t>(outH - 1, uint32_t(y * sy));
        if (oy != curOut) { if (curOut != UINT32_MAX) flush(curOut); curOut = oy; }
        int ly = y - ry;
        if (ly < 0 || ly >= rh) continue;   // outside the layer: transparent (adds nothing)
        const uint8_t* c[4] = {};
        for (int k = 0; k < ncolor; ++k) c[k] = readRow(color[k], ly, rowBuf[k]);
        const uint8_t* a = hasAlpha ? readRow(alpha, ly, rowBuf[4]) : nullptr;
        int x0 = std::max(0, rx), x1 = std::min(doc.width, rx + rw);
        for (int x = x0; x < x1; ++x) {
            int lx = x - rx;
            uint32_t r, g, b;
            if (ncolor == 3) { r = To8(c[0], depth, lx); g = To8(c[1], depth, lx); b = To8(c[2], depth, lx); }
            else if (ncolor == 4) {
                uint32_t k = To8(c[3], depth, lx);
                r = To8(c[0], depth, lx) * k / 255; g = To8(c[1], depth, lx) * k / 255; b = To8(c[2], depth, lx) * k / 255;
            } else { r = g = b = To8(c[0], depth, lx); }
            uint32_t al = a ? Alpha8(a, depth, lx) : 255;
            uint64_t* s = &acc[size_t(colOut[size_t(x)]) * 4];
            s[0] += b * al / 255; s[1] += g * al / 255; s[2] += r * al / 255; s[3] += al;   // premultiplied BGRA
        }
    }
    if (curOut != UINT32_MAX) flush(curOut);
    return f->CreateBitmapFromMemory(outW, outH, GUID_WICPixelFormat32bppPBGRA, outW * 4, UINT(px.size()), px.data(), &out);
}

} // namespace glimpse::img
