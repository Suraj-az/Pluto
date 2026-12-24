// Pluto image module - WIC helpers and animation composition.
// GIF frames come from the WIC GIF decoder (+ its metadata). APNG and animated WebP are parsed
// here: each frame is re-wrapped as a standalone PNG / WebP in memory and decoded by WIC, so we
// only depend on the stock still-image codecs.
#include "image/img_ase.h"
#include "image/img_common.h"
#include <algorithm>
#include <cstring>

namespace glimpse::img {

constexpr uint64_t kAnimPixelLimit = 16ull << 20; // 64 MiB per full BGRA surface

// ================================================================ helpers
void FitInto(UINT w, UINT h, UINT boxW, UINT boxH, UINT& ow, UINT& oh) {
    double k = std::min({1.0, (double)boxW / std::max(w, 1u), (double)boxH / std::max(h, 1u)});
    ow = std::max(1u, (UINT)(w * k + 0.5));
    oh = std::max(1u, (UINT)(h * k + 0.5));
    ow = std::min(ow, w); oh = std::min(oh, h);
}

HRESULT CopyToPbgra(IWICImagingFactory* f, IWICBitmapSource* src, UINT& w, UINT& h, std::vector<uint32_t>& out, uint64_t pixelLimit) {
    HRESULT hr = src->GetSize(&w, &h);
    if (FAILED(hr)) return hr;
    if (!w || !h || (uint64_t)w * h > pixelLimit) return E_OUTOFMEMORY;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(hr = f->CreateFormatConverter(&conv))) return hr;
    hr = conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return hr;
    out.resize((size_t)w * h);
    return conv->CopyPixels(nullptr, w * 4, w * h * 4, reinterpret_cast<BYTE*>(out.data()));
}

UINT ReadMetaUInt(IWICMetadataQueryReader* q, const wchar_t* name, UINT def) {
    if (!q) return def;
    PROPVARIANT v;
    PropVariantInit(&v);
    UINT r = def;
    if (SUCCEEDED(q->GetMetadataByName(name, &v))) {
        switch (v.vt) {
        case VT_UI1: r = v.bVal; break;
        case VT_UI2: r = v.uiVal; break;
        case VT_UI4: r = v.ulVal; break;
        case VT_I2: r = (UINT)std::max<int>(v.iVal, 0); break;
        case VT_I4: r = (UINT)std::max<long>(v.lVal, 0); break;
        default: break;
        }
    }
    PropVariantClear(&v);
    return r;
}

namespace {
HANDLE OpenShared(const std::wstring& path) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
}
bool ReadExact(HANDLE h, void* p, DWORD n) {
    DWORD got = 0;
    return ReadFile(h, p, n, &got, nullptr) && got == n;
}
uint32_t BE32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint16_t BE16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t LE32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
uint32_t LE24(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16); }
void PutBE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24)); v.push_back(uint8_t(x >> 16)); v.push_back(uint8_t(x >> 8)); v.push_back(uint8_t(x));
}
void PutLE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8)); v.push_back(uint8_t(x >> 16)); v.push_back(uint8_t(x >> 24));
}
void PutLE24(std::vector<uint8_t>& v, uint32_t x) { v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8)); v.push_back(uint8_t(x >> 16)); }

uint32_t Crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = [] {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        return true;
    }();
    (void)init;
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// Append a PNG chunk (length, type, data, CRC over type+data).
void PngChunk(std::vector<uint8_t>& v, const char type[4], const uint8_t* data, size_t n) {
    PutBE32(v, (uint32_t)n);
    size_t start = v.size();
    v.insert(v.end(), type, type + 4);
    if (n) v.insert(v.end(), data, data + n);
    PutBE32(v, Crc32(v.data() + start, n + 4));
}


} // namespace

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out, uint64_t maxBytes) {
    HANDLE h = OpenShared(path);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(h, &sz) && (uint64_t)sz.QuadPart <= maxBytes;
    if (ok) {
        out.resize((size_t)sz.QuadPart);
        ok = out.empty() || ReadExact(h, out.data(), (DWORD)out.size());
    }
    CloseHandle(h);
    return ok;
}

// acTL before the first IDAT = APNG. Walks chunk headers only (no full read).
bool IsAnimatedPng(const std::wstring& path) {
    HANDLE h = OpenShared(path);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool anim = false;
    uint8_t sig[8];
    if (ReadExact(h, sig, 8) && memcmp(sig, "\x89PNG\r\n\x1a\n", 8) == 0) {
        for (int i = 0; i < 64; ++i) {
            uint8_t hd[8];
            if (!ReadExact(h, hd, 8)) break;
            if (memcmp(hd + 4, "acTL", 4) == 0) { anim = true; break; }
            if (memcmp(hd + 4, "IDAT", 4) == 0 || memcmp(hd + 4, "IEND", 4) == 0) break;
            LARGE_INTEGER skip; skip.QuadPart = (LONGLONG)BE32(hd) + 4;
            if (!SetFilePointerEx(h, skip, nullptr, FILE_CURRENT)) break;
        }
    }
    CloseHandle(h);
    return anim;
}

// RIFF....WEBPVP8X with the animation flag.
bool IsAnimatedWebp(const std::wstring& path) {
    HANDLE h = OpenShared(path);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint8_t b[21];
    bool anim = ReadExact(h, b, sizeof b) && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBPVP8X", 8) == 0 && (b[20] & 0x02);
    CloseHandle(h);
    return anim;
}

// ================================================================ frame providers
namespace {

struct RawFrame {
    UINT x = 0, y = 0, w = 0, h = 0;
    UINT delayMs = 100;
    int dispose = 0;      // 0 keep, 1 clear rect to transparent, 2 restore previous
    bool blend = true;    // alpha-blend over the canvas (false: replace)
    std::vector<uint32_t> px;
};

class FrameProvider {
public:
    virtual ~FrameProvider() = default;
    virtual HRESULT Get(UINT i, RawFrame& fr) = 0;
    UINT canvasW = 0, canvasH = 0, count = 0;
    UINT composeW = 0, composeH = 0;
protected:
    HRESULT DecodeFrame(IWICImagingFactory* f, IWICBitmapSource* frame, RawFrame& r) {
        UINT w = 0, h = 0;
        HRESULT hr = frame->GetSize(&w, &h);
        if (FAILED(hr)) return hr;
        if (!w || !h || r.x >= canvasW || r.y >= canvasH || w > canvasW - r.x || h > canvasH - r.y)
            return WINCODEC_ERR_BADIMAGE;
        if (composeW == canvasW && composeH == canvasH)
            return CopyToPbgra(f, frame, r.w, r.h, r.px, kAnimPixelLimit);
        // Map both edges on the same grid, including offsets used by disposal on the next frame.
        auto edge = [](UINT x, UINT from, UINT to) { return UINT((uint64_t(x) * to + from / 2) / from); };
        UINT right = edge(r.x + w, canvasW, composeW), bottom = edge(r.y + h, canvasH, composeH);
        r.x = edge(r.x, canvasW, composeW);
        r.y = edge(r.y, canvasH, composeH);
        r.w = right - r.x;
        r.h = bottom - r.y;
        if (!r.w || !r.h) return S_OK;
        ComPtr<IWICBitmapScaler> scaler;
        hr = f->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr)) hr = scaler->Initialize(frame, r.w, r.h, WICBitmapInterpolationModeFant);
        if (SUCCEEDED(hr)) hr = CopyToPbgra(f, scaler.Get(), r.w, r.h, r.px, kAnimPixelLimit);
        return hr;
    }

    HRESULT DecodeMemoryImage(IWICImagingFactory* f, const std::vector<uint8_t>& bytes, RawFrame& r) {
        ComPtr<IWICStream> st;
        HRESULT hr = f->CreateStream(&st);
        if (SUCCEEDED(hr)) hr = st->InitializeFromMemory(const_cast<BYTE*>(bytes.data()), (DWORD)bytes.size());
        ComPtr<IWICBitmapDecoder> dec;
        if (SUCCEEDED(hr)) hr = f->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec);
        ComPtr<IWICBitmapFrameDecode> fr;
        if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &fr);
        if (SUCCEEDED(hr)) hr = DecodeFrame(f, fr.Get(), r);
        return hr;
    }
};

// ---- GIF (WIC)
class GifProvider final : public FrameProvider {
public:
    GifProvider(IWICImagingFactory* f, IWICBitmapDecoder* d) : f_(f), dec_(d) {}
    bool Init() {
        if (FAILED(dec_->GetFrameCount(&count))) return false;
        ComPtr<IWICMetadataQueryReader> q;
        dec_->GetMetadataQueryReader(&q);
        canvasW = ReadMetaUInt(q.Get(), L"/logscrdesc/Width", 0);
        canvasH = ReadMetaUInt(q.Get(), L"/logscrdesc/Height", 0);
        if (!canvasW || !canvasH) {
            ComPtr<IWICBitmapFrameDecode> fr;
            if (FAILED(dec_->GetFrame(0, &fr)) || FAILED(fr->GetSize(&canvasW, &canvasH))) return false;
        }
        return count > 1;
    }
    HRESULT Get(UINT i, RawFrame& r) override {
        ComPtr<IWICBitmapFrameDecode> fr;
        HRESULT hr = dec_->GetFrame(i, &fr);
        if (FAILED(hr)) return hr;
        ComPtr<IWICMetadataQueryReader> q;
        fr->GetMetadataQueryReader(&q);
        r.x = ReadMetaUInt(q.Get(), L"/imgdesc/Left", 0);
        r.y = ReadMetaUInt(q.Get(), L"/imgdesc/Top", 0);
        UINT d = ReadMetaUInt(q.Get(), L"/grctlext/Delay", 10) * 10;
        r.delayMs = d < 20 ? 100 : d;   // like browsers: 0/10 ms means "default speed"
        UINT disp = ReadMetaUInt(q.Get(), L"/grctlext/Disposal", 0);
        r.dispose = disp == 2 ? 1 : disp == 3 ? 2 : 0;
        r.blend = true;
        // A frame can reach over the edge of the picture: browsers show the part inside it.
        UINT w = 0, h = 0;
        if (FAILED(hr = fr->GetSize(&w, &h))) return hr;
        if (r.x >= canvasW || r.y >= canvasH) { r.x = r.y = r.w = r.h = 0; return S_OK; }
        if (w <= canvasW - r.x && h <= canvasH - r.y) return DecodeFrame(f_, fr.Get(), r);
        const WICRect in{0, 0, INT(std::min(w, canvasW - r.x)), INT(std::min(h, canvasH - r.y))};
        ComPtr<IWICBitmapClipper> clip;
        if (FAILED(hr = f_->CreateBitmapClipper(&clip)) || FAILED(hr = clip->Initialize(fr.Get(), &in))) return hr;
        return DecodeFrame(f_, clip.Get(), r);
    }
private:
    IWICImagingFactory* f_;
    ComPtr<IWICBitmapDecoder> dec_;
};

// ---- APNG
class ApngProvider final : public FrameProvider {
public:
    explicit ApngProvider(IWICImagingFactory* f) : f_(f) {}
    bool Init(const std::wstring& path) {
        if (!ReadWholeFile(path, file_, 64ull << 20) || file_.size() < 8 + 25) return false;
        const uint8_t* b = file_.data();
        size_t n = file_.size(), pos = 8;
        bool seenIdat = false;
        Frame* cur = nullptr;
        while (pos + 12 <= n) {
            uint32_t len = BE32(b + pos);
            if (len > n - pos - 12) break;
            const uint8_t* type = b + pos + 4;
            const uint8_t* data = b + pos + 8;
            if (!memcmp(type, "IHDR", 4) && len == 13) {
                memcpy(ihdr_, data, 13);
                canvasW = BE32(data); canvasH = BE32(data + 4);
            } else if (!memcmp(type, "fcTL", 4) && len >= 26) {
                if (frames_.size() >= 65536) return false;
                frames_.emplace_back();
                cur = &frames_.back();
                cur->w = BE32(data + 4); cur->h = BE32(data + 8);
                cur->x = BE32(data + 12); cur->y = BE32(data + 16);
                uint16_t num = BE16(data + 20), den = BE16(data + 22);
                UINT ms = (UINT)((uint64_t)num * 1000 / (den ? den : 100));
                cur->delayMs = ms <= 10 ? 100 : ms;
                cur->dispose = data[24] == 1 ? 1 : data[24] == 2 ? 2 : 0;
                cur->blend = data[25] == 1;
            } else if (!memcmp(type, "IDAT", 4)) {
                seenIdat = true;
                if (cur) cur->parts.push_back({pos + 8, len});   // default image is frame 0 only after an fcTL
            } else if (!memcmp(type, "fdAT", 4) && len >= 4) {
                if (cur) cur->parts.push_back({pos + 12, len - 4});
            } else if (!memcmp(type, "IEND", 4)) {
                break;
            } else if (!seenIdat && memcmp(type, "acTL", 4) != 0) {
                // PLTE, tRNS, gAMA, iCCP, sRGB... shared by every frame
                shared_.insert(shared_.end(), b + pos, b + pos + 12 + len);
            }
            pos += 12 + (size_t)len;
        }
        // Drop frames without data or outside sane bounds.
        frames_.erase(std::remove_if(frames_.begin(), frames_.end(),
                                     [](const Frame& f) { return f.parts.empty() || !f.w || !f.h || f.w > 65535 || f.h > 65535; }),
                      frames_.end());
        count = (UINT)frames_.size();
        return count > 1 && canvasW && canvasH;
    }
    HRESULT Get(UINT i, RawFrame& r) override {
        const Frame& fr = frames_[i];
        std::vector<uint8_t> png;
        size_t dataLen = 0;
        for (auto& p : fr.parts) dataLen += p.second;
        png.reserve(8 + 25 + shared_.size() + dataLen + 12 + 12);
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        png.insert(png.end(), sig, sig + 8);
        uint8_t ihdr[13];
        memcpy(ihdr, ihdr_, 13);
        ihdr[0] = uint8_t(fr.w >> 24); ihdr[1] = uint8_t(fr.w >> 16); ihdr[2] = uint8_t(fr.w >> 8); ihdr[3] = uint8_t(fr.w);
        ihdr[4] = uint8_t(fr.h >> 24); ihdr[5] = uint8_t(fr.h >> 16); ihdr[6] = uint8_t(fr.h >> 8); ihdr[7] = uint8_t(fr.h);
        PngChunk(png, "IHDR", ihdr, 13);
        png.insert(png.end(), shared_.begin(), shared_.end());
        // One IDAT with the concatenated zlib stream.
        PutBE32(png, (uint32_t)dataLen);
        size_t start = png.size();
        png.insert(png.end(), {'I', 'D', 'A', 'T'});
        for (auto& p : fr.parts) png.insert(png.end(), file_.begin() + p.first, file_.begin() + p.first + p.second);
        PutBE32(png, Crc32(png.data() + start, dataLen + 4));
        PngChunk(png, "IEND", nullptr, 0);

        r.x = fr.x; r.y = fr.y; r.delayMs = fr.delayMs; r.dispose = fr.dispose; r.blend = fr.blend;
        return DecodeMemoryImage(f_, png, r);
    }
private:
    struct Frame {
        UINT x = 0, y = 0, w = 0, h = 0, delayMs = 100;
        int dispose = 0;
        bool blend = false;
        std::vector<std::pair<size_t, size_t>> parts;   // zlib data slices in file_
    };
    IWICImagingFactory* f_;
    std::vector<uint8_t> file_, shared_;
    uint8_t ihdr_[13]{};
    std::vector<Frame> frames_;
};

// ---- animated WebP
class WebpProvider final : public FrameProvider {
public:
    explicit WebpProvider(IWICImagingFactory* f) : f_(f) {}
    bool Init(const std::wstring& path) {
        if (!ReadWholeFile(path, file_, 64ull << 20) || file_.size() < 30) return false;
        const uint8_t* b = file_.data();
        size_t n = file_.size();
        if (memcmp(b, "RIFF", 4) || memcmp(b + 8, "WEBP", 4)) return false;
        n = std::min(n, (size_t)LE32(b + 4) + 8);
        size_t pos = 12;
        while (pos + 8 <= n) {
            uint32_t len = LE32(b + pos + 4);
            if (len > n - pos - 8) break;
            const uint8_t* d = b + pos + 8;
            if (!memcmp(b + pos, "VP8X", 4) && len >= 10) {
                canvasW = LE24(d + 4) + 1;
                canvasH = LE24(d + 7) + 1;
            } else if (!memcmp(b + pos, "ANMF", 4) && len >= 16 + 8) {
                Frame fr;
                fr.x = LE24(d) * 2; fr.y = LE24(d + 3) * 2;
                fr.w = LE24(d + 6) + 1; fr.h = LE24(d + 9) + 1;
                UINT dur = LE24(d + 12);
                fr.delayMs = dur < 10 ? 100 : dur;
                fr.dispose = (d[15] & 0x01) ? 1 : 0;
                fr.blend = (d[15] & 0x02) == 0;
                // Sub-chunks: optional ALPH, then VP8 / VP8L.
                size_t sp = pos + 8 + 16, end = pos + 8 + len;
                while (sp + 8 <= end) {
                    uint32_t sl = LE32(b + sp + 4);
                    if (sl > end - sp - 8) break;
                    if (!memcmp(b + sp, "ALPH", 4)) fr.alph = {sp, sl};
                    else if (!memcmp(b + sp, "VP8 ", 4) || !memcmp(b + sp, "VP8L", 4)) { fr.bits = {sp, sl}; fr.lossless = b[sp + 3] == 'L'; }
                    sp += 8 + sl + (sl & 1);
                }
                if (frames_.size() >= 65536) return false;
                if (fr.bits.second) frames_.push_back(fr);
            }
            pos += 8 + (size_t)len + (len & 1);
        }
        count = (UINT)frames_.size();
        return count > 1 && canvasW && canvasH;
    }
    HRESULT Get(UINT i, RawFrame& r) override {
        const Frame& fr = frames_[i];
        auto chunk = [&](std::vector<uint8_t>& v, std::pair<size_t, size_t> c) {
            size_t total = 8 + c.second + (c.second & 1);
            v.insert(v.end(), file_.begin() + c.first, file_.begin() + c.first + std::min(total, file_.size() - c.first));
            if (v.size() & 1) v.push_back(0);
        };
        std::vector<uint8_t> w;
        w.reserve(64 + fr.bits.second + fr.alph.second);
        w.insert(w.end(), {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'});
        if (!fr.lossless && fr.alph.second) {
            // Lossy + separate alpha needs the extended header.
            w.insert(w.end(), {'V', 'P', '8', 'X'});
            PutLE32(w, 10);
            w.insert(w.end(), {0x10, 0, 0, 0});
            PutLE24(w, fr.w - 1);
            PutLE24(w, fr.h - 1);
            chunk(w, fr.alph);
        }
        chunk(w, fr.bits);
        uint32_t riff = (uint32_t)w.size() - 8;
        memcpy(w.data() + 4, &riff, 4);
        r.x = fr.x; r.y = fr.y; r.delayMs = fr.delayMs; r.dispose = fr.dispose; r.blend = fr.blend;
        return DecodeMemoryImage(f_, w, r);
    }
private:
    struct Frame {
        UINT x = 0, y = 0, w = 0, h = 0, delayMs = 100;
        int dispose = 0;
        bool blend = true, lossless = false;
        std::pair<size_t, size_t> alph{0, 0}, bits{0, 0};   // chunk offset (header) and payload size
    };
    IWICImagingFactory* f_;
    std::vector<uint8_t> file_;
    std::vector<Frame> frames_;
};

// ---- animated cursors: a RIFF file with an icon per picture, the order and a time for each step
class AniProvider final : public FrameProvider {
public:
    explicit AniProvider(IWICImagingFactory* f) : f_(f) {}
    bool Init(const std::wstring& path) {
        if (!ReadWholeFile(path, file_, 64u << 20) || file_.size() < 12 || memcmp(file_.data(), "RIFF", 4) || memcmp(file_.data() + 8, "ACON", 4)) return false;
        const uint8_t* b = file_.data();
        uint32_t steps = 0, rate = 6, flags = 0;
        std::vector<uint32_t> rates, order;
        for (size_t pos = 12, i = 0; pos + 8 <= file_.size() && i < 4096; ++i) {
            const uint32_t len = LE32(b + pos + 4);
            const uint8_t* d = b + pos + 8;
            if (len > file_.size() - pos - 8) break;
            if (!memcmp(b + pos, "anih", 4) && len >= 36) { steps = LE32(d + 8); rate = LE32(d + 28); flags = LE32(d + 32); }
            else if (!memcmp(b + pos, "rate", 4)) for (uint32_t k = 0; k + 4 <= len && k < 40000; k += 4) rates.push_back(LE32(d + k));
            else if (!memcmp(b + pos, "seq ", 4)) for (uint32_t k = 0; k + 4 <= len && k < 40000; k += 4) order.push_back(LE32(d + k));
            else if (!memcmp(b + pos, "LIST", 4) && len >= 4 && !memcmp(d, "fram", 4)) {
                for (size_t p = 4; p + 8 <= len && icons_.size() < 4096;) {
                    const uint32_t n = LE32(d + p + 4);
                    if (n > len - p - 8) break;
                    if (!memcmp(d + p, "icon", 4)) icons_.push_back({pos + 8 + p + 8, n});
                    p += 8 + size_t(n) + (n & 1);
                }
            }
            pos += 8 + size_t(len) + (len & 1);
        }
        if (icons_.empty() || !(flags & 1)) return false;   // bare pixels without an icon header: nobody writes those
        if (order.empty() || !(flags & 2)) { order.clear(); for (uint32_t i = 0; i < icons_.size(); ++i) order.push_back(i); }
        if (steps && steps < order.size()) order.resize(steps);
        for (size_t i = 0; i < order.size(); ++i) {
            if (order[i] >= icons_.size()) return false;
            const uint32_t t = i < rates.size() ? rates[i] : rate;   // in sixtieths of a second
            steps_.push_back({order[i], UINT(std::clamp<uint64_t>(uint64_t(t) * 1000 / 60, 16, 60000))});
        }
        for (size_t i = 0; i < icons_.size(); ++i) {
            UINT w = 0, h = 0;
            auto fr = Biggest(i, w, h);
            if (!fr) return false;
            canvasW = std::max(canvasW, w);
            canvasH = std::max(canvasH, h);
        }
        count = UINT(steps_.size());
        return canvasW && canvasH && canvasW <= 1024 && canvasH <= 1024;
    }
    HRESULT Get(UINT i, RawFrame& r) override {
        UINT w = 0, h = 0;
        auto fr = Biggest(steps_[i].first, w, h);
        std::vector<uint32_t> px;
        HRESULT hr = fr ? CopyToPbgra(f_, fr.Get(), w, h, px, 1024 * 1024) : E_FAIL;
        if (FAILED(hr)) return hr;
        r.w = canvasW; r.h = canvasH;
        r.px.assign(size_t(canvasW) * canvasH, 0);   // every step replaces the whole picture
        for (UINT y = 0; y < h; ++y) memcpy(&r.px[size_t(y) * canvasW], &px[size_t(y) * w], size_t(w) * 4);
        r.delayMs = steps_[i].second;
        r.blend = false;
        return S_OK;
    }
    bool First(Icon& out) {
        UINT w = 0, h = 0;
        auto fr = icons_.empty() ? nullptr : Biggest(0, w, h);
        std::vector<uint32_t> px;
        return fr && SUCCEEDED(CopyToPbgra(f_, fr.Get(), w, h, px, 1024 * 1024)) &&
               SUCCEEDED(f_->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, w * 4, w * h * 4, reinterpret_cast<BYTE*>(px.data()), &out.bmp));
    }
private:
    ComPtr<IWICBitmapFrameDecode> Biggest(size_t icon, UINT& w, UINT& h) {
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> best;
        UINT n = 0;
        if (FAILED(f_->CreateStream(&st)) || FAILED(st->InitializeFromMemory(file_.data() + icons_[icon].first, DWORD(icons_[icon].second))) ||
            FAILED(f_->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrameCount(&n))) return nullptr;
        for (UINT i = 0; i < std::min(n, 64u); ++i) {
            ComPtr<IWICBitmapFrameDecode> fr;
            UINT fw = 0, fh = 0;
            if (SUCCEEDED(dec->GetFrame(i, &fr)) && SUCCEEDED(fr->GetSize(&fw, &fh)) && uint64_t(fw) * fh >= uint64_t(w) * h && fw && fh) { best = fr; w = fw; h = fh; }
        }
        return best;
    }
    IWICImagingFactory* f_;
    std::vector<uint8_t> file_;
    std::vector<std::pair<size_t, uint32_t>> icons_;   // where, length
    std::vector<std::pair<uint32_t, UINT>> steps_;     // icon, ms
};

// ---- Aseprite sprites: every frame comes finished
class SpriteProvider final : public FrameProvider {
public:
    SpriteProvider(std::shared_ptr<Sprite> s, std::function<bool()> stop) : s_(std::move(s)), stop_(std::move(stop)) { canvasW = s_->W(); canvasH = s_->H(); count = s_->Frames(); }
    HRESULT Get(UINT i, RawFrame& r) override {
        r.w = canvasW; r.h = canvasH; r.delayMs = std::max(1u, s_->Delay(i)); r.blend = false;
        return s_->Draw(i, r.px, stop_) ? S_OK : E_ABORT;
    }
private:
    std::shared_ptr<Sprite> s_;
    std::function<bool()> stop_;
};

// ================================================================ composer
class Composer final : public AnimSource {
public:
    Composer(IWICImagingFactory* f, std::unique_ptr<FrameProvider> p, UINT boxW, UINT boxH) : f_(f), prov_(std::move(p)) {
        canvasW = prov_->canvasW;
        canvasH = prov_->canvasH;
        frameCount = prov_->count;
        FitInto(canvasW, canvasH, boxW, boxH, outW, outH);
        const bool oversized = uint64_t(canvasW) * canvasH > kAnimPixelLimit;
        composeW_ = prov_->composeW = oversized ? outW : canvasW;
        composeH_ = prov_->composeH = oversized ? outH : canvasH;
        canvas_.assign((size_t)composeW_ * composeH_, 0);
    }

    bool Next(AnimFrame& out) override {
        if (idx_ == 0) {
            std::fill(canvas_.begin(), canvas_.end(), 0u);
            havePrev_ = false;
        }
        if (havePrev_) {
            if (prev_.dispose == 1) ClearRect(prev_);
            else if (prev_.dispose == 2) TransferPrevious(prev_, false);
        }
        RawFrame fr;
        HRESULT hr = prov_->Get(idx_, fr);
        if (FAILED(hr)) {
            Log(L"animation frame %u failed: 0x%08X", idx_, hr);
            return false;
        }
        if (!fr.w || !fr.h) { fr.x = fr.y = fr.w = fr.h = 0; fr.dispose = 0; }
        if (fr.x >= composeW_ || fr.y >= composeH_ || fr.w > composeW_ - fr.x || fr.h > composeH_ - fr.y) return false;
        if (fr.dispose == 2) {
            if (idx_ == 0) fr.dispose = 1;   // nothing to restore to
            else TransferPrevious(fr, true);
        }
        Blit(fr);
        prev_ = RawFrame{fr.x, fr.y, fr.w, fr.h, fr.delayMs, fr.dispose, fr.blend, {}};
        havePrev_ = true;
        out.delayMs = fr.delayMs;
        idx_ = (idx_ + 1) % frameCount;
        return Output(out.px);
    }

private:
    void TransferPrevious(const RawFrame& r, bool save) {
        if (save) saved_.resize(size_t(r.w) * r.h);
        for (UINT y = 0; y < r.h; ++y) {
            auto row = canvas_.data() + size_t(r.y + y) * composeW_ + r.x;
            auto saved = saved_.data() + size_t(y) * r.w;
            if (save) std::copy_n(row, r.w, saved);
            else std::copy_n(saved, r.w, row);
        }
    }

    void ClearRect(const RawFrame& r) {
        for (UINT y = r.y; y < std::min(r.y + r.h, composeH_); ++y)
            for (UINT x = r.x; x < std::min(r.x + r.w, composeW_); ++x) canvas_[(size_t)y * composeW_ + x] = 0;
    }

    void Blit(const RawFrame& fr) {
        if (fr.px.size() < (size_t)fr.w * fr.h) return;
        for (UINT row = 0; row < fr.h; ++row) {
            UINT y = fr.y + row;
            if (y >= composeH_) break;
            uint32_t* d = &canvas_[(size_t)y * composeW_];
            const uint32_t* s = &fr.px[(size_t)row * fr.w];
            UINT cols = fr.x >= composeW_ ? 0 : std::min(fr.w, composeW_ - fr.x);
            if (!fr.blend) { memcpy(d + fr.x, s, cols * 4); continue; }
            for (UINT c = 0; c < cols; ++c) {
                uint32_t sp = s[c], a = sp >> 24;
                if (a == 255) { d[fr.x + c] = sp; continue; }
                if (a == 0) continue;
                // premultiplied "over": dst = src + dst * (1 - srcAlpha)
                uint32_t dp = d[fr.x + c], ia = 255 - a, res = 0;
                for (int sh = 0; sh < 32; sh += 8) {
                    uint32_t v = ((sp >> sh) & 255) + (((dp >> sh) & 255) * ia + 127) / 255;
                    res |= std::min(v, 255u) << sh;
                }
                d[fr.x + c] = res;
            }
        }
    }

    bool Output(std::vector<uint32_t>& px) {
        if (outW == composeW_ && outH == composeH_) { px = canvas_; return true; }
        ComPtr<IWICBitmap> bmp;
        HRESULT hr = f_->CreateBitmapFromMemory(composeW_, composeH_, GUID_WICPixelFormat32bppPBGRA, composeW_ * 4,
                                                composeW_ * composeH_ * 4, reinterpret_cast<BYTE*>(canvas_.data()), &bmp);
        ComPtr<IWICBitmapScaler> sc;
        if (SUCCEEDED(hr)) hr = f_->CreateBitmapScaler(&sc);
        if (SUCCEEDED(hr)) {
            auto mode = (composeW_ >= outW * 2) ? WICBitmapInterpolationModeFant : WICBitmapInterpolationModeHighQualityCubic;
            hr = sc->Initialize(bmp.Get(), outW, outH, mode);
        }
        if (SUCCEEDED(hr)) {
            px.resize((size_t)outW * outH);
            hr = sc->CopyPixels(nullptr, outW * 4, outW * outH * 4, reinterpret_cast<BYTE*>(px.data()));
        }
        return SUCCEEDED(hr);
    }

    UINT composeW_ = 0, composeH_ = 0;
    IWICImagingFactory* f_;
    std::unique_ptr<FrameProvider> prov_;
    std::vector<uint32_t> canvas_, saved_;
    RawFrame prev_;
    bool havePrev_ = false;
    UINT idx_ = 0;
};

} // namespace

bool ReadAniIcon(IWICImagingFactory* f, const std::wstring& path, Icon& out) {
    AniProvider p(f);
    p.Init(path);
    return p.First(out);
}

std::unique_ptr<AnimSource> OpenAnimation(IWICImagingFactory* f, const std::wstring& path, const std::wstring& ext,
                                          IWICBitmapDecoder* gifDecoder, UINT boxW, UINT boxH) {
    std::unique_ptr<FrameProvider> p;
    if (gifDecoder) {
        auto g = std::make_unique<GifProvider>(f, gifDecoder);
        if (g->Init()) p = std::move(g);
    } else if (ext == L"webp") {
        auto w = std::make_unique<WebpProvider>(f);
        if (w->Init(path)) p = std::move(w);
    } else if (ext == L"ani") {
        auto a = std::make_unique<AniProvider>(f);
        if (a->Init(path) && a->count > 1) p = std::move(a);
    } else {
        auto a = std::make_unique<ApngProvider>(f);
        if (a->Init(path)) p = std::move(a);
    }
    if (!p || p->canvasW > 16384 || p->canvasH > 16384) return nullptr;
    if (!boxW || !boxH || uint64_t(boxW) * boxH > kAnimPixelLimit) {
        // Even an unusually large render target stays within the per-surface budget.
        UINT w, h;
        FitInto(std::max(boxW, 1u), std::max(boxH, 1u), 4096, 4096, w, h);
        boxW = w; boxH = h;
    }
    return std::make_unique<Composer>(f, std::move(p), boxW, boxH);
}

std::unique_ptr<AnimSource> OpenSprite(IWICImagingFactory* f, std::shared_ptr<Sprite> s, UINT boxW, UINT boxH, std::function<bool()> stop) {
    return std::make_unique<Composer>(f, std::make_unique<SpriteProvider>(std::move(s), std::move(stop)), std::clamp(boxW, 1u, 4096u), std::clamp(boxH, 1u, 4096u));
}

} // namespace glimpse::img
