// Pluto image module - WIC still images (JPEG, PNG, HEIC, AVIF, RAW, ...) and animated
// GIF / APNG / WebP playback. Registered as "image.wic".
//
// Speed under load is the point: Open() only queues work. The worker reads the header first and
// posts the (EXIF-oriented) size so the host can size the window, then decodes *at display size*
// (JPEG DCT scaling via IWICBitmapSourceTransform, else a WIC scaler) and hands a small PBGRA
// IWICBitmap to the UI thread, which turns it into an ID2D1Bitmap lazily in Render. Zooming past
// the decoded resolution triggers a second, larger decode on a worker.
#include "image/img_ase.h"
#include "image/img_lottie.h"
#include "image/img_common.h"
#include "image/img_compare.h"
#include "image/img_psd.h"
#include "img_exr.h"
#include "img_range.h"
#include "img_raw.h"
#ifdef GLIMPSE_WITH_FILES
#include "img_eps.h"
#include "files/fil_layers.h"
#include "files/fil_picture.h"
#endif
#include "core/quick_actions.h"
#include "core/ready.h"
#include <shlwapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <cwctype>

namespace glimpse::img {
namespace {

constexpr size_t kAnimCacheBytes = 256ull << 20;   // composed frames kept in RAM
constexpr double kHiResMaxBytes = 400.0 * 1024 * 1024;
constexpr UINT kMaxSide = 16384;

const wchar_t* const kRawExts[] = {L"cr2", L"cr3", L"crw", L"nef", L"nrw", L"arw", L"srf", L"sr2", L"dng", L"orf",
                                   L"rw2", L"raf", L"pef", L"srw", L"x3f", L"3fr", L"erf", L"kdc", L"mos", L"mef", L"mrw",
                                   L"raw", L"rwl", L"iiq", L"ori", L"dcr"};
bool IsRaw(const std::wstring& e) {
    for (auto* r : kRawExts)
        if (e == r) return true;
    return false;
}

std::wstring FormatLabel(const std::wstring& ext) {
    struct { const wchar_t* ext; const wchar_t* name; } map[] = {
        {L"jpg", L"JPEG"}, {L"jpeg", L"JPEG"}, {L"jpe", L"JPEG"}, {L"jfif", L"JPEG"}, {L"jfi", L"JPEG"}, {L"jif", L"JPEG"}, {L"pjp", L"JPEG"}, {L"pjpeg", L"JPEG"}, {L"insp", L"JPEG"}, {L"png", L"PNG"},
        {L"apng", L"APNG"}, {L"bmp", L"BMP"}, {L"dib", L"BMP"}, {L"gif", L"GIF"}, {L"tif", L"TIFF"},
        {L"tiff", L"TIFF"}, {L"ico", L"ICO"}, {L"cur", L"CUR"}, {L"ani", L"Animated cursor"}, {L"aseprite", L"Aseprite"}, {L"ase", L"Aseprite"}, {L"icns", L"Mac icon"}, {L"webp", L"WebP"}, {L"heic", L"HEIC"},
        {L"heif", L"HEIF"}, {L"avif", L"AVIF"}, {L"jxr", L"JPEG XR"}, {L"wdp", L"JPEG XR"}, {L"hdp", L"JPEG XR"},
        {L"dds", L"DDS"}, {L"jxl", L"JPEG XL"}, {L"psd", L"PSD"}, {L"psb", L"PSB"}, {L"dng", L"DNG"}};
    for (auto& m : map)
        if (ext == m.ext) return m.name;
#ifdef GLIMPSE_WITH_FILES
    if (const wchar_t* n = fil::SavedName(ext); *n) return n;
#endif
    std::wstring u = ext;
    for (auto& c : u) c = (wchar_t)towupper(c);
    return IsRaw(ext) ? u + L" RAW" : u;
}

// AVIF and HEIF can hold a short film. Windows' codecs read the still picture in front of it.
bool IsPictureSequence(const std::wstring& path, const std::wstring& ext) {
    if (!ExtIn(ext, {L"avif", L"heic", L"heif", L"hif"})) return false;
    char h[12] = {};
    DWORD n = 0;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const bool ok = ReadFile(f, h, 12, &n, nullptr) && n == 12;
    CloseHandle(f);
    return ok && !memcmp(h + 4, "ftyp", 4) && (!memcmp(h + 8, "avis", 4) || !memcmp(h + 8, "msf1", 4) || !memcmp(h + 8, "hevc", 4));
}

UINT ReadOrientation(IWICBitmapFrameDecode* fr) {
    ComPtr<IWICMetadataQueryReader> q;
    if (FAILED(fr->GetMetadataQueryReader(&q))) return 1;
    UINT o = ReadMetaUInt(q.Get(), L"System.Photo.Orientation", 1);
    return (o >= 1 && o <= 8) ? o : 1;
}

WICBitmapTransformOptions OrientOptions(UINT o) {
    switch (o) {
    case 2: return WICBitmapTransformFlipHorizontal;
    case 3: return WICBitmapTransformRotate180;
    case 4: return WICBitmapTransformFlipVertical;
    // WIC flips before it rotates, so transpose (5) = flip + 270 and transverse (7) = flip + 90.
    case 5: return WICBitmapTransformOptions(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
    case 6: return WICBitmapTransformRotate90;
    case 7: return WICBitmapTransformOptions(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
    case 8: return WICBitmapTransformRotate270;
    default: return WICBitmapTransformRotate0;
    }
}

bool FormatHasAlpha(IWICImagingFactory* f, const WICPixelFormatGUID& pf) {
    ComPtr<IWICComponentInfo> ci;
    ComPtr<IWICPixelFormatInfo2> pi;
    BOOL t = FALSE;
    if (SUCCEEDED(f->CreateComponentInfo(pf, &ci)) && SUCCEEDED(ci.As(&pi))) pi->SupportsTransparency(&t);
    return t != FALSE;
}

bool IsCmyk(const WICPixelFormatGUID& pf) {
    return pf == GUID_WICPixelFormat32bppCMYK || pf == GUID_WICPixelFormat64bppCMYK ||
           pf == GUID_WICPixelFormat40bppCMYKAlpha || pf == GUID_WICPixelFormat80bppCMYKAlpha;
}

bool ContainsAscii(const std::vector<BYTE>& b, const char* s) {
    size_t n = strlen(s);
    if (b.size() < n) return false;
    for (size_t i = 0; i + n <= b.size(); ++i) {
        if (memcmp(&b[i], s, n) == 0) return true;
        // UTF-16BE ('mluc' descriptions)
        if (i + 2 * n <= b.size()) {
            bool m = true;
            for (size_t k = 0; k < n && m; ++k) m = b[i + 2 * k] == 0 && b[i + 2 * k + 1] == (BYTE)s[k];
            if (m) return true;
        }
    }
    return false;
}

// Called sRGB, and its red, green, blue and curve are those of sRGB: other profiles mention the name too.
bool IsSrgb(const std::vector<BYTE>& b) {
    if (!ContainsAscii(b, "sRGB")) return false;
    auto u32 = [&](size_t at) { return at + 4 <= b.size() ? uint32_t(b[at]) << 24 | b[at + 1] << 16 | b[at + 2] << 8 | b[at + 3] : 0u; };
    auto tag = [&](const char* name) -> size_t {
        for (size_t i = 0; i < std::min(u32(128), 100u) && 144 + i * 12 <= b.size(); ++i)
            if (!memcmp(&b[132 + i * 12], name, 4)) return u32(136 + i * 12);
        return 0;
    };
    static const struct { const char* name; double x, y, z; } want[] = {{"rXYZ", .4361, .2225, .0139}, {"gXYZ", .3851, .7169, .0971}, {"bXYZ", .1431, .0606, .7141}};
    for (auto& w : want) {
        const size_t at = tag(w.name);
        auto off = [&](size_t i, double v) { return std::abs(int32_t(u32(at + 8 + i * 4)) / 65536. - v) > .02; };
        if (at && (off(0, w.x) || off(1, w.y) || off(2, w.z))) return false;
    }
    // A curve without entries is a straight line, one entry is a power. Tables are taken as they are.
    const size_t t = tag("rTRC");
    if (t && u32(t) == 'curv' && (u32(t + 8) == 0 || (u32(t + 8) == 1 && std::abs((u32(t + 10) & 0xFFFF) / 256. - 2.2) > .3))) return false;
    return true;
}

// The frame's embedded ICC profile if it's something other than sRGB (Display P3, AdobeRGB...).
ComPtr<IWICColorContext> NonSrgbProfile(IWICImagingFactory* f, IWICBitmapFrameDecode* fr) {
    UINT n = 0;
    if (FAILED(fr->GetColorContexts(0, nullptr, &n)) || n == 0 || n > 8) return {};
    std::vector<ComPtr<IWICColorContext>> v(n);
    std::vector<IWICColorContext*> raw(n);
    for (UINT i = 0; i < n; ++i) {
        if (FAILED(f->CreateColorContext(&v[i]))) return {};
        raw[i] = v[i].Get();
    }
    if (FAILED(fr->GetColorContexts(n, raw.data(), &n))) return {};
    for (UINT i = 0; i < n; ++i) {
        WICColorContextType t;
        if (FAILED(raw[i]->GetType(&t)) || t != WICColorContextProfile) continue;
        UINT sz = 0;
        if (FAILED(raw[i]->GetProfileBytes(0, nullptr, &sz)) || sz < 132 || sz > (16u << 20)) continue;
        std::vector<BYTE> b(sz);
        if (FAILED(raw[i]->GetProfileBytes(sz, b.data(), &sz))) continue;
        if (memcmp(&b[16], "GRAY", 4) == 0) return {};      // gray: nothing to gain
        if (IsSrgb(b)) return {};
        return v[i];
    }
    return {};
}

// Decode pipeline: (native downscale) -> 8-bit -> scale to (uw, uh) -> color transform ->
// cache -> EXIF orientation -> PBGRA IWICBitmap. (uw, uh) is the target in un-oriented pixels.
HRESULT BuildBitmap(IWICImagingFactory* f, IWICBitmapSource* src0, UINT uw, UINT uh, UINT orient,
                    IWICColorContext* srcCtx, const std::function<bool()>& cancelled, IWICBitmap** out, bool* usedDct, uint64_t nativePixelLimit = UINT64_MAX) {
    ComPtr<IWICBitmapSource> src = src0;
    UINT sw = 0, sh = 0;
    HRESULT hr = src->GetSize(&sw, &sh);
    if (FAILED(hr)) return hr;
    uw = std::min(uw, sw); uh = std::min(uh, sh);

    // 1) Native downscale: the JPEG decoder skips DCT work at 1/2, 1/4, 1/8 (~8x faster).
    ComPtr<IWICBitmapSourceTransform> st;
    if ((uw < sw || uh < sh) && SUCCEEDED(src0->QueryInterface(IID_PPV_ARGS(&st)))) {
        UINT cw = uw, ch = uh;
        if (SUCCEEDED(st->GetClosestSize(&cw, &ch)) && (cw < uw || ch < uh)) {
            cw = std::min(sw, uw * 2); ch = std::min(sh, uh * 2);   // rounded down: ask one step larger
            st->GetClosestSize(&cw, &ch);
        }
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
        if (uint64_t(cw) * ch <= nativePixelLimit && cw >= uw && ch >= uh && cw < sw && ch <= sh && SUCCEEDED(st->GetClosestPixelFormat(&pf))) {
            ComPtr<IWICBitmap> mid;
            ComPtr<IWICBitmapLock> lk;
            WICRect r{0, 0, (INT)cw, (INT)ch};
            if (SUCCEEDED(f->CreateBitmap(cw, ch, pf, WICBitmapCacheOnLoad, &mid)) &&
                SUCCEEDED(mid->Lock(&r, WICBitmapLockWrite, &lk))) {
                UINT size = 0, stride = 0;
                BYTE* p = nullptr;
                lk->GetStride(&stride);
                lk->GetDataPointer(&size, &p);
                double tc = NowMs();
                HRESULT h2 = st->CopyPixels(nullptr, cw, ch, &pf, WICBitmapTransformRotate0, stride, size, p);
                lk.Reset();
                Log(L"  native scale %ux%u -> %ux%u: %.1f ms", sw, sh, cw, ch, NowMs() - tc);
                if (SUCCEEDED(h2)) {
                    src = mid; sw = cw; sh = ch;
                    if (usedDct) *usedDct = true;
                }
            }
        }
    }
    if (cancelled()) return E_ABORT;

    ComPtr<IWICColorContext> dstCtx;
    if (srcCtx && (FAILED(f->CreateColorContext(&dstCtx)) || FAILED(dstCtx->InitializeFromExifColorSpace(1)))) srcCtx = nullptr;
    auto colorTransform = [&](ComPtr<IWICBitmapSource>& s) {
        ComPtr<IWICColorTransform> ct;
        if (SUCCEEDED(f->CreateColorTransformer(&ct)) &&
            SUCCEEDED(ct->Initialize(s.Get(), srcCtx, dstCtx.Get(), GUID_WICPixelFormat32bppBGRA))) {
            s = ct;
            return true;
        }
        Log(L"color transform skipped");
        return false;
    };
    auto convert = [&](ComPtr<IWICBitmapSource>& s, const WICPixelFormatGUID& to) -> HRESULT {
        WICPixelFormatGUID pf;
        HRESULT h = s->GetPixelFormat(&pf);
        if (FAILED(h) || pf == to) return h;
        ComPtr<IWICFormatConverter> c;
        if (FAILED(h = f->CreateFormatConverter(&c))) return h;
        if (FAILED(h = c->Initialize(s.Get(), to, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeMedianCut))) return h;
        s = c;
        return S_OK;
    };

    // 2) To 8-bit BGRA (16-bit / float / indexed / CMYK). CMYK needs its profile on the native values.
    //    Opaque 8-bit sources (JPEG's 24bpp BGR) are scaled first, so fewer pixels get converted.
    WICPixelFormatGUID pf;
    src->GetPixelFormat(&pf);
    bool colorDone = false;
    if (srcCtx && IsCmyk(pf)) colorDone = colorTransform(src);
    src->GetPixelFormat(&pf);
    bool opaque8 = pf == GUID_WICPixelFormat24bppBGR || pf == GUID_WICPixelFormat24bppRGB ||
                   pf == GUID_WICPixelFormat32bppBGR || pf == GUID_WICPixelFormat8bppGray;
    if (!opaque8 && FAILED(hr = convert(src, srcCtx ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat32bppPBGRA))) return hr;

    // 3) Exact display size. Always a reduction (FitInto never enlarges): Fant (area averaging) is
    //    good at that and several times cheaper than WIC's HighQualityCubic under CPU load; the GPU
    //    does the final high-quality resample to the window.
    if (sw != uw || sh != uh) {
        ComPtr<IWICBitmapScaler> sc;
        if (FAILED(hr = f->CreateBitmapScaler(&sc))) return hr;
        if (FAILED(hr = sc->Initialize(src.Get(), uw, uh, WICBitmapInterpolationModeFant))) return hr;
        src = sc;
    }
    // 4) Color management on display-size pixels (cheap).
    if (srcCtx && !colorDone) colorTransform(src);
    if (FAILED(hr = convert(src, GUID_WICPixelFormat32bppPBGRA))) return hr;

    // 5) Materialize. The flip-rotator reads per pixel, so it must run on a cached bitmap.
    ComPtr<IWICBitmap> bmp;
    double tm = NowMs();
    if (FAILED(hr = f->CreateBitmapFromSource(src.Get(), WICBitmapCacheOnLoad, &bmp))) return hr;
    Log(L"  convert/scale/materialize: %.1f ms", NowMs() - tm);
    if (orient > 1 && !cancelled()) {
        ComPtr<IWICBitmapFlipRotator> fr;
        ComPtr<IWICBitmap> rot;
        if (SUCCEEDED(f->CreateBitmapFlipRotator(&fr)) && SUCCEEDED(fr->Initialize(bmp.Get(), OrientOptions(orient))) &&
            SUCCEEDED(f->CreateBitmapFromSource(fr.Get(), WICBitmapCacheOnLoad, &rot)))
            bmp = rot;
    }
    *out = bmp.Detach();
    return S_OK;
}

// Our decoded bitmaps are already PBGRA in memory: hand D2D the pixels directly (CreateBitmap with initial data,
// no WIC CopyPixels round trip). Note: whatever the upload path (one call, 64-row strips + Flush, 256 px
// tiles, ID2D1ImageSourceFromWic - all measured), the GPU driver keeps a pool of ~1.5x the largest uploaded bitmap
// for the process lifetime, even after the D2D device and factory are released; see the agent C report.
HRESULT UploadWic(ID2D1DeviceContext* dc, IWICBitmap* wic, ComPtr<ID2D1Bitmap>& out) {
    UINT w = 0, h = 0;
    WICPixelFormatGUID pf{};
    HRESULT hr = wic->GetSize(&w, &h);
    if (SUCCEEDED(hr)) hr = wic->GetPixelFormat(&pf);
    if (SUCCEEDED(hr) && pf == GUID_WICPixelFormat32bppPBGRA) {
        ComPtr<IWICBitmapLock> lk;
        WICRect r{0, 0, (INT)w, (INT)h};
        if (SUCCEEDED(wic->Lock(&r, WICBitmapLockRead, &lk))) {
            UINT size = 0, stride = 0;
            BYTE* px = nullptr;
            if (SUCCEEDED(lk->GetStride(&stride)) && SUCCEEDED(lk->GetDataPointer(&size, &px)) && px) {
                auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                hr = static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(w, h), px, stride, props, &out);
                if (SUCCEEDED(hr)) return hr;
            }
        }
    }
    return dc->CreateBitmapFromWicBitmap(wic, nullptr, &out);   // other formats (shell thumbnails): let D2D convert
}

// ---------------------------------------------------------------- shared animation state
struct AnimShared {
    std::mutex mx;
    UINT outW = 0, outH = 0, total = 0;
    bool streaming = false;               // over the cache budget: compose on the fly
    bool complete = false;                // cached mode: all frames composed
    std::vector<AnimFrame> frames;        // cached mode (reserved up front, never reallocates)
    std::deque<AnimFrame> queue;          // streaming mode: frames composed ahead
    std::unique_ptr<AnimSource> source;   // streaming mode: used by one worker at a time
    std::atomic<bool> busy{false};
    std::atomic<bool> seeThrough{false};  // a composed frame has transparent pixels
    void Look(const AnimFrame& f) { if (!seeThrough && AnyTransparent(f.px.data(), f.px.size())) seeThrough = true; }
};

// The picture a camera stored in a RAW file, turned upright, at most box on its long side.
ComPtr<IWICBitmap> RawBitmap(IWICImagingFactory* f, const std::wstring& path, UINT want, UINT box, const std::function<bool()>& stop) {
    RawPreview j;
    ComPtr<IWICBitmap> bmp;
#ifdef GLIMPSE_WITH_FILES
    ComPtr<IStream> st;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    const bool mef = path.size() >= 4 && !_wcsicmp(path.c_str() + path.size() - 4, L".mef");
    if (!ReadRawPreview(path, want, stop, mef, j) || stop()) return nullptr;
    if (j.rgb) {
        ComPtr<IWICBitmap> src;
        UINT w = 0, h = 0;
        FitInto(j.w, j.h, box, box, w, h);
        if (FAILED(f->CreateBitmapFromMemory(j.w, j.h, GUID_WICPixelFormat24bppRGB, j.w * 3, UINT(j.data.size()), j.data.data(), &src)) ||
            FAILED(BuildBitmap(f, src.Get(), w, h, j.orient ? j.orient : 1, nullptr, stop, &bmp, nullptr))) return nullptr;
        return bmp;
    }
    st.Attach(SHCreateMemStream(j.data.data(), UINT(j.data.size())));
    if (!st || FAILED(f->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrame(0, &fr))) return nullptr;
    const UINT orient = j.orient ? j.orient : ReadOrientation(fr.Get());
    UINT tw = 0, th = 0;
    FitInto(orient >= 5 ? j.h : j.w, orient >= 5 ? j.w : j.h, box, box, tw, th);
    auto ctx = NonSrgbProfile(f, fr.Get());
    if (FAILED(BuildBitmap(f, fr.Get(), orient >= 5 ? th : tw, orient >= 5 ? tw : th, orient, ctx.Get(), stop, &bmp, nullptr))) return nullptr;
#else
    (void)f; (void)path; (void)want; (void)box; (void)stop;
#endif
    return bmp;
}

// ---------------------------------------------------------------- pictures already read
// The one the user will probably look at next, and the last ones on screen for the way back. Only while the preview is open.
struct ReadPicture {
    std::wstring path;
    uint64_t size = 0;
    FILETIME modified{};
    UINT boxW = 0, boxH = 0, w = 0, h = 0;   // w, h: as it is seen
    bool alpha = false, seeThrough = false, raw = false;
    ComPtr<IWICBitmap> bmp;
};
class Shelf {
public:
    static Shelf& Get() { static Shelf s; return s; }
    // Waits for one that is just being read: that is always sooner than starting again.
    bool Take(const FileInfo& f, UINT boxW, UINT boxH, const std::function<bool()>& stop, ReadPicture& out) {
        std::unique_lock lock(mx_);
        while (busy_ == f.path && !stop()) cv_.wait_for(lock, std::chrono::milliseconds(20));
        for (auto& p : pics_)
            if (p.path == f.path && p.size == f.size && !CompareFileTime(&p.modified, &f.modified) && p.boxW == boxW && p.boxH == boxH) { out = p; return true; }
        return false;
    }
    bool Has(const FileInfo& f) {
        std::lock_guard lock(mx_);
        return std::any_of(pics_.begin(), pics_.end(), [&](auto& p) { return p.path == f.path && p.size == f.size && !CompareFileTime(&p.modified, &f.modified); });
    }
    unsigned Begin(const std::wstring& path) { std::lock_guard lock(mx_); busy_ = path; return epoch_; }
    void End() { std::lock_guard lock(mx_); busy_.clear(); cv_.notify_all(); }
    unsigned Now() { std::lock_guard lock(mx_); return epoch_; }
    void Put(ReadPicture&& p, unsigned epoch) {
        std::lock_guard lock(mx_);
        if (epoch != epoch_) return;   // the preview was closed meanwhile
        std::erase_if(pics_, [&](auto& o) { return o.path == p.path; });
        pics_.push_back(std::move(p));
        const auto bytes = [&] {
            uint64_t n = 0;
            for (auto& o : pics_) if (UINT w = 0, h = 0; SUCCEEDED(o.bmp->GetSize(&w, &h))) n += uint64_t(w) * h * 4;
            return n;
        };
        while (pics_.size() > 3 || (pics_.size() > 1 && bytes() > (96u << 20))) pics_.erase(pics_.begin());
    }
    void Clear() { std::lock_guard lock(mx_); ++epoch_; pics_.clear(); }
private:
    std::mutex mx_;
    std::condition_variable cv_;
    std::vector<ReadPicture> pics_;
    std::wstring busy_;
    unsigned epoch_ = 0;
};

// One picture, nothing that moves and nothing with a choice: exactly what StillPreviewer::DecodeInitial makes of it.
bool ReadOne(const FileInfo& f, IWICImagingFactory* wic, UINT boxW, UINT boxH, const std::function<bool()>& stop, ReadPicture& r) {
    if (!(IsRaw(f.ext) || ExtIn(f.ext, {L"jpg", L"jpeg", L"jpe", L"jfif", L"jfi", L"jif", L"pjp", L"pjpeg", L"insp", L"png", L"bmp", L"dib", L"tif", L"tiff", L"webp",
                                        L"heic", L"heif", L"avif", L"jxr", L"wdp", L"hdp", L"jxl"})) ||
        (f.ext == L"png" && IsAnimatedPng(f.path)) || (f.ext == L"webp" && IsAnimatedWebp(f.path)) || IsPictureSequence(f.path, f.ext)) return false;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    GUID kind{};
    UINT count = 0, w = 0, h = 0, tw = 0, th = 0;
    WICPixelFormatGUID pf{};
    if (stop() || FAILED(wic->CreateDecoderFromFilename(f.path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        (IsRaw(f.ext) && (FAILED(dec->GetContainerFormat(&kind)) || kind == GUID_ContainerFormatTiff)) || FAILED(dec->GetFrameCount(&count)) ||
        (count != 1 && !IsRaw(f.ext)) || FAILED(dec->GetFrame(0, &fr)) || FAILED(fr->GetSize(&w, &h)) || !w || !h || FAILED(fr->GetPixelFormat(&pf))) return false;
    const UINT orient = ReadOrientation(fr.Get());
    const bool swap = orient >= 5;
    r.w = swap ? h : w;
    r.h = swap ? w : h;
    FitInto(r.w, r.h, boxW, boxH, tw, th);
    const UINT uw = swap ? th : tw, uh = swap ? tw : th;
    ComPtr<IWICBitmapSource> src = fr;
    if (IsRaw(f.ext)) {
        ComPtr<IWICBitmapSource> pv;
        UINT pw = 0, ph = 0;
        if (FAILED(dec->GetPreview(&pv)) || FAILED(pv->GetSize(&pw, &ph)) || pw < uw * 9 / 10 || std::abs(double(pw) / ph - double(w) / h) >= 0.01) return false;
        src = pv;   // (developing the sensor's values takes too long for a guess)
        r.raw = true;
    }
    auto ctx = NonSrgbProfile(wic, fr.Get());
    if (FAILED(BuildBitmap(wic, src.Get(), uw, uh, orient, ctx.Get(), stop, &r.bmp, nullptr)) || stop()) return false;
    r.path = f.path;
    r.size = f.size;
    r.modified = f.modified;
    r.boxW = boxW;
    r.boxH = boxH;
    r.alpha = FormatHasAlpha(wic, pf);
    r.seeThrough = AnyTransparent(r.bmp.Get());
    return true;
}

void ReadStillAhead(const FileInfo* f, IWICImagingFactory* wic, SIZE box, const std::function<bool()>& stop) {
    auto& shelf = Shelf::Get();
    if (!f) { shelf.Clear(); return; }
    if (shelf.Has(*f)) return;
    const double t0 = NowMs();
    const unsigned epoch = shelf.Begin(f->path);
    struct Done { Shelf& s; ~Done() { s.End(); } } done{shelf};
    ReadPicture r;
    if (ReadOne(*f, wic, std::max<LONG>(box.cx, 640), std::max<LONG>(box.cy, 480), stop, r)) {
        LogDebug(L"image.wic %s: read ahead in %.1f ms", f->name.c_str(), NowMs() - t0);
        shelf.Put(std::move(r), epoch);
    }
}

// ---------------------------------------------------------------- previewer
class StillPreviewer final : public ZoomView {
public:
    using ZoomView::ZoomView;

    void Open(const FileInfo& f) override {
        file_ = f;
        label_ = FormatLabel(f.ext);
        // Decode box: the monitor the window is (or will be) on. Full monitor, not the work area,
        // so fullscreen doesn't trigger a re-decode.
        HMONITOR mon;
        if (IsWindowVisible(host.Window())) mon = MonitorFromWindow(host.Window(), MONITOR_DEFAULTTONEAREST);
        else { POINT p; GetCursorPos(&p); mon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST); }
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(mon, &mi);
        boxW_ = std::max<LONG>(mi.rcMonitor.right - mi.rcMonitor.left, 640);
        boxH_ = std::max<LONG>(mi.rcMonitor.bottom - mi.rcMonitor.top, 480);

        auto self = Self();
        auto res = std::make_shared<Result>();
        Async([self, res] { self->DecodeInitial(*res); if (!self->Cancelled()) res->seeThrough = AnyTransparent(res->bmp.Get()); }, [self, res] { self->InitialDone(*res); });
    }

    void OnTimer() override {
        if (shellDeadline_) {
            // A stale animation or zoom timer must not end the shell lookup early.
            const double remaining = shellDeadline_ - NowMs();
            if (remaining > 0) { host.StartTimer(UINT(remaining) + 1); return; }
            host.StopTimer();
            shellDeadline_ = 0;
            host.Fail(shellError_ + L"; shell thumbnail timed out");
            return;
        }
        if (anim_) { AnimTick(); return; }
        host.StopTimer();   // hi-res debounce
        RequestHiRes();
    }

    void Close() override {
        ZoomView::Close();
        host.StopTimer();
        shellDeadline_ = 0;
        anim_.reset();
        curFrame_ = AnimFrame{};
        baseWic_.Reset(); baseBmp_.Reset();
        hiWic_.Reset(); hiBmp_.Reset();
        animBmp_.Reset();
        sprite_.reset();
        order_.clear();
    }

protected:
    bool ContentHasAlpha() const override { return alpha_; }
    // A format with an alpha channel is often fully opaque (most screenshots): nothing to offer a background for.
    bool SeeThrough() const override { return alpha_ && (anim_ ? anim_->seeThrough.load() : seeThrough_); }

    // Pixel art: whole pixels, and large enough to see from the start.
    static bool IsSprite(const std::wstring& ext) { return ext == L"aseprite" || ext == L"ase"; }
    double PixelFit() const override { return IsSprite(file_.ext) && HasNaturalSize() ? std::clamp(std::floor(640.0 / std::max(NaturalW(), NaturalH())), 1.0, 32.0) : 1.0; }
    D2D1_INTERPOLATION_MODE Sharp(double k) const { return IsSprite(file_.ext) && k >= 1 ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR : PickInterpolation(k); }

    // ---- animation hooks (zoom pill play/pause + frame counter, K, menu)
    bool HasAnimation() const override { return anim_ != nullptr; }
    bool AnimationPaused() const override { return paused_; }
    void ToggleAnimation() override {
        if (!anim_) return;
        paused_ = !paused_;
        if (paused_) host.StopTimer();
        else { nextDue_ = NowMs(); host.StartTimer(1); }
        UpdateAnimStatus();
    }
    void AnimationPosition(UINT& index, UINT& total) const override {
        index = 0; total = 0;
        if (!anim_) return;
        std::lock_guard<std::mutex> lk(anim_->mx);
        total = std::max(anim_->total, 1u);
        index = (UINT)(anim_->streaming ? streamIdx_ : animIdx_) % total;
    }

    // ---- Copy image: the full image (capped at kCopyMaxSide), as rotated on screen.
    void CopyImage() override {
        if (copyPending_ || !HasNaturalSize()) return;
        ComPtr<IWICBitmap> have;
        if (anim_) {
            // The frame on screen (composed at display size).
            std::lock_guard<std::mutex> lk(anim_->mx);
            const AnimFrame* fr = anim_->streaming ? &curFrame_ : (animIdx_ < anim_->frames.size() ? &anim_->frames[animIdx_] : nullptr);
            if (!fr || fr->px.size() < (size_t)anim_->outW * anim_->outH ||
                FAILED(host.WIC()->CreateBitmapFromMemory(anim_->outW, anim_->outH, GUID_WICPixelFormat32bppPBGRA, anim_->outW * 4,
                                                          anim_->outW * anim_->outH * 4, (BYTE*)fr->px.data(), &have))) {
                Note(L"Copy failed");
                return;
            }
        } else {
            double need = std::min(1.0, (double)kCopyMaxSide / std::max(NaturalW(), NaturalH()));
            bool fullSize = thumbOnly_ || file_.ext == L"ico" || file_.ext == L"cur" || DecodedScale() >= need * 0.999;
            if (fullSize) have = hiWic_ ? hiWic_ : baseWic_;
            if (fullSize && !have) return;
        }
        copyPending_ = true;
        Note(L"Copying\u2026");
        auto self = Self();
        auto clip = std::make_shared<ClipData>();
        auto hr = std::make_shared<HRESULT>(E_FAIL);
        int rot = Rotation();
        bool alpha = alpha_;
        Async([self, clip, hr, rot, alpha, have] {
                  ComPtr<IWICBitmap> src = have;
                  if (!src) {
                      UINT tw, th;
                      FitInto((UINT)self->NaturalW(), (UINT)self->NaturalH(), kCopyMaxSide, kCopyMaxSide, tw, th);
                      self->DecodeAt(tw, th, src);
                  }
                  if (src && !self->Cancelled()) *hr = BuildClipData(self->host.WIC(), src.Get(), rot, alpha, *clip);
              },
              [self, clip, hr] {
                  self->copyPending_ = false;
                  bool ok = SUCCEEDED(*hr) && PutClipData(self->host.Window(), *clip);
                  Log(L"image.wic copy: hr 0x%08X, clipboard %s", *hr, ok ? L"ok" : L"failed");
                  self->Note(ok ? L"Copied to clipboard" : L"Copy failed");
              });
    }

    // ---- text in the image: the decoded picture when it is the full one, else a decode of its own
    std::function<ComPtr<IWICBitmap>()> TextSource() override {
        if (!HasNaturalSize() || anim_) return nullptr;
        ComPtr<IWICBitmap> have;
        double need = std::min(1.0, 6000.0 / std::max(NaturalW(), NaturalH()));
        if (thumbOnly_ || file_.ext == L"ico" || file_.ext == L"cur" || DecodedScale() >= need * 0.999) have = hiWic_ ? hiWic_ : baseWic_;
        auto self = Self();
        return [self, have, need] {
            ComPtr<IWICBitmap> b = have;
            if (!b) self->DecodeAt(std::max(1u, UINT(std::lround(self->NaturalW() * need))), std::max(1u, UINT(std::lround(self->NaturalH() * need))), b);
            return b;
        };
    }

    // ---- Set as desktop background (formats every Windows version takes as wallpaper)
    enum : UINT { kMiWallpaper = kMenuSubBase };
    bool CanSetWallpaper() const {
        return !anim_ && !thumbOnly_ && ExtIn(file_.ext, {L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"bmp", L"dib"});
    }
    void AddMenuItems(Menu& m) override {
        if (sprite_ && anim_ && !anim_->streaming && !sprite_->Tags().empty()) {
            Menu& sub = m.Sub(L"Play the tag");
            sub.Radio(kMiLayerAll, L"All frames", tag_ < 0);
            sub.Separator();
            for (size_t i = 0; i < std::min<size_t>(sprite_->Tags().size(), kMaxLayerItems); ++i) {
                std::wstring name = sprite_->Tags()[i].name.empty() ? L"(unnamed)" : sprite_->Tags()[i].name;
                for (auto& c : name) if (c == L'&') c = L'+';
                sub.Radio(kMiLayerFirst + UINT(i), name, tag_ == int(i));
            }
        }
        m.Separator();
        AddLayerMenu(m);
        m.Add(kMiWallpaper, L"Set as desktop background", nullptr, CanSetWallpaper());
    }
    void OnSubMenu(UINT id) override {
        if (sprite_ && id >= kMiLayerAll) { if (id - kMiLayerAll <= sprite_->Tags().size()) PlayTag(int(id - kMiLayerAll) - 1); return; }
        if (id == kMiLayerAll) { ShowPsdLayer(-1); return; }
        if (id >= kMiLayerFirst && psd_ && id - kMiLayerFirst < psd_->layers.size()) { ShowPsdLayer(int(id - kMiLayerFirst)); return; }
        if (id != kMiWallpaper || !CanSetWallpaper()) return;
        auto self = Self();
        auto ok = std::make_shared<bool>(false);
        std::wstring path = file_.path;
        // COM into Explorer: on the shell STA thread, never on the UI thread.
        AsyncSta([path, ok] {
                     ComPtr<IDesktopWallpaper> dw;
                     if (SUCCEEDED(CoCreateInstance(__uuidof(DesktopWallpaper), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dw))))
                         *ok = SUCCEEDED(dw->SetWallpaper(nullptr, path.c_str()));
                     if (!*ok)
                         *ok = SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, (void*)path.c_str(),
                                                     SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
                 },
                 [self, ok] {
                     Log(L"image.wic wallpaper: %s", *ok ? L"set" : L"failed");
                     self->Note(*ok ? L"Desktop background set" : L"Couldn't set the desktop background");
                 });
    }

    void DropDeviceResources() override {
        baseBmp_.Reset();
        hiBmp_.Reset();
        animBmp_.Reset();   // recreated from the frame cache, which lives in system memory
    }

    void DrawContent(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) override {
        (void)m;
        maxBitmap_ = dc->GetMaximumBitmapSize();
        D2D1_RECT_F dst = D2D1::RectF(0, 0, (float)NaturalW(), (float)NaturalH());
        if (anim_) {
            DrawAnimFrame(dc, dst);
            return;
        }
        if (hiWic_ && !hiBmp_ && FAILED(UploadWic(dc, hiWic_.Get(), hiBmp_))) {
            Log(L"hi-res bitmap creation failed; staying at display resolution");
            hiWic_.Reset();
            hiFailed_ = true;
        }
        if (baseWic_ && !baseBmp_ && !hiBmp_) UploadWic(dc, baseWic_.Get(), baseBmp_);
        ID2D1Bitmap* b = hiBmp_ ? hiBmp_.Get() : baseBmp_.Get();
        if (!b) return;
        double k = DisplayZoom() * NaturalW() / std::max(1u, b->GetPixelSize().width);
        dc->DrawBitmap(b, &dst, 1.f, Sharp(k), nullptr, nullptr);
    }

    void OnViewChanged() override {
        if (anim_ || !baseWic_ || thumbOnly_ || hiFailed_) return;
        double z = CurrentZoom(), have = DecodedScale();
        if (z > have * 1.02 && have < MaxScale() - 1e-3) {
            host.StartTimer(150);   // debounce wheel bursts
        } else if (IsFit() && hiWic_) {
            hiWic_.Reset();          // back to fit: give the big bitmap's memory back
            hiBmp_.Reset();
            host.Invalidate();
        }
    }

private:
    struct Result {
        HRESULT hr = E_FAIL;
        std::wstring err;
        ComPtr<IWICBitmap> bmp;
        bool anim = false, seeThrough = false, wrongPsdSignature = false;
        const wchar_t* saved = nullptr;   // bmp is a picture stored in the file, not the file's own content: what it is
    };

    std::shared_ptr<StillPreviewer> Self() { return std::static_pointer_cast<StillPreviewer>(shared_from_this()); }

    // Worker: post the natural size + status to the UI right away.
    void PostInfo(UINT w, UINT h, bool alpha, const std::wstring& extra) {
        std::wstring base = Format(L"%u × %u · %s · %s%s", w, h, label_.c_str(), FormatSize(file_.size).c_str(),
                                   extra.c_str());
        auto self = Self();
        host.Post([self, w, h, alpha, base] {
            if (self->Cancelled()) return;
            self->alpha_ = alpha;
            self->SetNaturalSize((int)w, (int)h);
            self->statusPlain_ = base;
            self->SetStatusBase(base);
            const double k = self->PixelFit();
            self->host.SetContentSize(int(w * k), int(h * k));
        });
    }

    // ---- worker: first decode
    void DecodeInitial(Result& r) {
        double t0 = NowMs();
        IWICImagingFactory* f = host.WIC();
        const std::wstring& ext = file_.ext;
        const unsigned epoch = Shelf::Get().Now();
        if (ReadPicture p; Shelf::Get().Take(file_, boxW_, boxH_, [this] { return Cancelled(); }, p)) {
            PostInfo(p.w, p.h, p.alpha, L"");
            rawPreview_ = p.raw;
            r.bmp = p.bmp;
            r.hr = S_OK;
            Log(L"image.wic %s: %ux%u, was read before, %.1f ms", file_.name.c_str(), p.w, p.h, NowMs() - t0);
            return;
        }
#ifdef GLIMPSE_WITH_FILES
        if ((ext == L"kra" || ext == L"ora" || ext == L"xcf") && DecodeLayered(r)) return;
        if (ext == L"eps" || ext == L"epsf" || ext == L"epsi") {
            thumbs::Pixels p;
            if (EmbeddedEps(f, file_.path, int(std::max(boxW_, boxH_)), [this] { return Cancelled(); }, p))
                r.bmp = thumbs::ToBitmap(f, p);
            r.saved = L"Embedded EPS preview";
            r.hr = r.bmp ? S_OK : Cancelled() ? E_ABORT : E_FAIL;
            if (!r.bmp) r.err = L"No supported TIFF or EPSI preview in this drawing";
            return;
        }
        if (fil::IsSaved(ext) || fil::IsSavedOffice(ext)) {
            thumbs::Pixels p;
            if (fil::SavedPicture(f, file_.path, ext, 4096, [this] { return Cancelled(); }, p)) r.bmp = thumbs::ToBitmap(f, p);
            r.saved = L"The picture its program saved in the file, not the work itself. It can be older than the last change";
            r.hr = r.bmp ? S_OK : Cancelled() ? E_ABORT : E_FAIL;
            if (!r.bmp) r.err = L"no saved preview in this file";
            return;
        }
#endif
        if (((ext == L"png" || ext == L"apng") && IsAnimatedPng(file_.path)) || (ext == L"webp" && IsAnimatedWebp(file_.path))) {
            if (StartAnimation(r, nullptr)) return;
        }
        if (IsSprite(ext)) {
            auto s = Sprite::Open(file_.path, r.err);
            r.hr = E_FAIL;
            if (!s) return;
            auto self = Self();
            host.Post([self, s, about = s->About()] { if (!self->Cancelled()) { self->sprite_ = s; self->own_ = about; self->host.InfoChanged(); } });
            if (s->Frames() > 1 && StartAnimation(r, nullptr, s)) return;
            std::vector<uint32_t> px;
            if (!s->Draw(0, px, [this] { return Cancelled(); })) { r.hr = E_ABORT; return; }
            PostInfo(s->W(), s->H(), true, L"");
            r.hr = f->CreateBitmapFromMemory(s->W(), s->H(), GUID_WICPixelFormat32bppPBGRA, s->W() * 4, UINT(px.size() * 4), reinterpret_cast<BYTE*>(px.data()), &r.bmp);
            return;
        }
        if (ext == L"ani" && StartAnimation(r, nullptr)) return;
        if (ext == L"ani" || ext == L"icns") {
            Icon icon;
            r.hr = E_FAIL;
            r.err = L"no picture Pluto can read in this icon";
            if (!(ext == L"ani" ? ReadAniIcon(f, file_.path, icon) : ReadIcns(f, file_.path, 0xFFFFFF, icon))) return;
            UINT w = 0, h = 0;
            icon.bmp->GetSize(&w, &h);
            PostInfo(w, h, true, icon.sizes.size() > 1 ? Format(L" · %zu pictures", icon.sizes.size()) : L"");
            auto self = Self();
            auto sizes = std::make_shared<InfoSection>(InfoSection{L"Pictures in the file", std::move(icon.sizes)});
            host.Post([self, sizes] { if (!self->Cancelled()) { self->own_ = {std::move(*sizes)}; self->host.InfoChanged(); } });
            r.bmp = icon.bmp;
            r.seeThrough = AnyTransparent(r.bmp.Get());
            r.hr = S_OK;
            return;
        }
        if (IsPsd(ext) && DecodePsdInitial(r)) return;
        ComPtr<IWICBitmapDecoder> dec;
        static const bool noCodec = _wgetenv(L"PLUTO_TEST_NO_RAW_CODEC") != nullptr;
        HRESULT hr = noCodec && IsRaw(ext) ? WINCODEC_ERR_COMPONENTNOTFOUND
                                           : f->CreateDecoderFromFilename(file_.path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
        if (GUID kind{}; SUCCEEDED(hr) && IsRaw(ext) && SUCCEEDED(dec->GetContainerFormat(&kind)) && kind == GUID_ContainerFormatTiff) {
            // Read as an ordinary TIFF: the first picture in it is a small one. The camera's own may be larger.
            ComPtr<IWICBitmapFrameDecode> fr;
            UINT w = 0, h = 0, bw = 0, bh = 0;
            if (FAILED(dec->GetFrame(0, &fr)) || FAILED(fr->GetSize(&w, &h))) w = h = 0;
            auto own = RawBitmap(f, file_.path, 0xFFFFFF, std::max(boxW_, boxH_), [this] { return Cancelled(); });
            WICPixelFormatGUID pf{};
            const bool sensor = fr && SUCCEEDED(fr->GetPixelFormat(&pf)) && (pf == GUID_WICPixelFormat16bppGray || pf == GUID_WICPixelFormat8bppGray);   // bare values, no colours
            if (ext == L"mef") {
                r.bmp = own;
                r.saved = L"Embedded Mamiya preview";
                r.hr = own ? S_OK : E_FAIL;
                if (!own) r.err = L"No supported Mamiya preview";
                return;
            }
            if (own && SUCCEEDED(own->GetSize(&bw, &bh)) && (sensor || std::max(bw, bh) >= std::min<UINT>(std::max(w, h), 1600))) { r.bmp = own; r.saved = L"The camera's preview (no RAW codec for this file)"; return; }
        }
        if (FAILED(hr)) {
            r.hr = hr;
            r.err = Format(L"no WIC decoder (0x%08X)", hr);
            if (IsRaw(ext) && (r.bmp = RawBitmap(f, file_.path, 0xFFFFFF, std::max(boxW_, boxH_), [this] { return Cancelled(); }))) r.saved = L"The camera's preview (no RAW codec for this file)";
            return;
        }
        UINT count = 0;
        dec->GetFrameCount(&count);
        if (ext == L"gif" && count > 1 && StartAnimation(r, dec.Get())) return;
        if (Cancelled()) return;

        UINT fi = 0;
        if ((ext == L"ico" || ext == L"cur") && count > 1) {   // the biggest icon image
            uint64_t best = 0;
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IWICBitmapFrameDecode> fr;
                UINT w = 0, h = 0;
                if (SUCCEEDED(dec->GetFrame(i, &fr)) && SUCCEEDED(fr->GetSize(&w, &h)) && (uint64_t)w * h > best) {
                    best = (uint64_t)w * h;
                    fi = i;
                }
            }
        }
        ComPtr<IWICBitmapFrameDecode> fr;
        UINT w = 0, h = 0;
        frameIdx_ = fi;
        if (FAILED(hr = dec->GetFrame(fi, &fr)) || FAILED(hr = fr->GetSize(&w, &h)) || !w || !h) {
            r.hr = FAILED(hr) ? hr : E_FAIL;
            r.err = Format(L"WIC frame failed (0x%08X)", r.hr);
            return;
        }
        UINT orient = ReadOrientation(fr.Get());
        bool swap = orient >= 5;
        UINT ow = swap ? h : w, oh = swap ? w : h;
        WICPixelFormatGUID pf{};
        fr->GetPixelFormat(&pf);
        bool alpha = FormatHasAlpha(f, pf);
        std::wstring extra;
        if ((ext == L"tif" || ext == L"tiff") && count > 1) extra = Format(L" · %u pages", count);
        if (IsPictureSequence(file_.path, ext)) extra = L" · animation, only its first picture is shown";
        PostInfo(ow, oh, alpha, extra);
        double tHeader = NowMs();

        UINT tw, th;
        FitInto(ow, oh, boxW_, boxH_, tw, th);
        ComPtr<IWICBitmapSource> src = fr;
        UINT uw = swap ? th : tw, uh = swap ? tw : th;
        if (IsRaw(ext)) {
            // Camera RAW: the embedded JPEG preview is usually full size and far faster than demosaicing.
            ComPtr<IWICBitmapSource> pv;
            UINT pw = 0, ph = 0;
            if (SUCCEEDED(dec->GetPreview(&pv)) && SUCCEEDED(pv->GetSize(&pw, &ph)) && pw >= uw * 9 / 10 &&
                std::abs((double)pw / ph - (double)w / h) < 0.01) {
                src = pv;
                rawPreview_ = true;
            }
        }
        auto ctx = NonSrgbProfile(f, fr.Get());
        bool dct = false;
        hr = BuildBitmap(f, src.Get(), uw, uh, orient, ctx.Get(), [this] { return Cancelled(); }, &r.bmp, &dct);
        r.hr = hr;
        if (FAILED(hr)) { r.err = Format(L"WIC decode failed (0x%08X)", hr); return; }
        UINT bw = 0, bh = 0;
        r.bmp->GetSize(&bw, &bh);
        Log(L"image.wic %s: %ux%u orient %u -> %ux%u%s%s%s, header %.1f ms, decode %.1f ms", file_.name.c_str(), w, h,
            orient, bw, bh, dct ? L" (dct)" : L"", ctx ? L" (icc)" : L"", rawPreview_ ? L" (raw preview)" : L"",
            tHeader - t0, NowMs() - tHeader);
        if (count == 1 && extra.empty() && !IsRaw(ext) && !PreviewIsolated() && !Cancelled())
            Shelf::Get().Put({file_.path, file_.size, file_.modified, boxW_, boxH_, ow, oh, alpha, false, false, r.bmp}, epoch);
    }

    void InitialDone(Result& r) {
        if (r.anim) return;   // the first frame already made us ready
        if (r.bmp && r.saved) { ShowSaved(r.bmp, r.saved); return; }
        if (r.bmp) {
            baseWic_ = r.bmp;
            seeThrough_ = r.seeThrough;
            RequestInfo();
            SetReady();
            return;
        }
        if (r.hr == E_ABORT) return;
        // WIC still gets a chance with a renamed image. A PSD thumbnail
        // provider can't help when even the Photoshop header is absent.
        if (IsRaw(file_.ext) || (IsPsd(file_.ext) && file_.size >= 26 && !r.wrongPsdSignature)) TryShellThumbnail(r.err);
        else host.Fail(r.err);
    }

    // RAW / PSD without a WIC codec: Adobe or codec packs often register a thumbnail provider.
    double shellDeadline_ = 0;
    std::wstring shellError_;
    void TryShellThumbnail(const std::wstring& err) {
        // Only the optional shell fallback has a time budget. A third-party
        // provider can stay in COM long after the file details are ready.
        constexpr UINT budgetMs = 1500;
        shellError_ = err;
        shellDeadline_ = NowMs() + budgetMs;
        host.StartTimer(budgetMs);
        auto self = Self();
        auto bmp = std::make_shared<ComPtr<IWICBitmap>>();
        std::wstring path = file_.path;
        AsyncSta([path, bmp] { GetShellImage(path, 2048, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &*bmp); },
                 [self, bmp] {
                     // Fail posts a message. A late thumbnail can race that
                     // message before the host cancels this previewer.
                     if (!self->shellDeadline_) return;
                     self->shellDeadline_ = 0;
                     self->host.StopTimer();
                     UINT w = 0, h = 0;
                     if (!*bmp || FAILED((*bmp)->GetSize(&w, &h)) || !w || !h) {
                         self->host.Fail(self->shellError_ + L"; no shell thumbnail either");
                         return;
                     }
                     self->ShowSaved(*bmp, L"Shell thumbnail (no WIC codec for this format)");
                 });
    }
    void ShowSaved(const ComPtr<IWICBitmap>& bmp, const wchar_t* what) {
        UINT w = 0, h = 0;
        bmp->GetSize(&w, &h);
        thumbOnly_ = true;
        savedWhat_ = what;
        baseWic_ = bmp;
        alpha_ = true;
        seeThrough_ = AnyTransparent(bmp.Get());
        SetNaturalSize((int)w, (int)h);
        SetStatusBase(Format(L"%u × %u · %s · %s · saved preview", w, h, label_.c_str(), FormatSize(file_.size).c_str()));
        host.SetContentSize((int)w, (int)h);
        SetReady();
    }

    // ---- Photoshop documents: read directly (img_psd.h), so no codec is needed, with a layer list and "Show layer".
    static bool IsPsd(const std::wstring& ext) { return ext == L"psd" || ext == L"psb"; }

    // Worker. true = handled (r.bmp set, or a real error); false = let WIC (or the shell thumbnail) try.
    bool DecodePsdInitial(Result& r) {
        double t0 = NowMs();
        auto doc = std::make_shared<PsdDoc>();
        std::wstring err;
        if (!ReadPsd(file_.path, *doc, err, &r.wrongPsdSignature)) {
            Log(L"image.psd %s: %s", file_.name.c_str(), err.c_str());
            return false;
        }
        // The layer list is worth showing even when the pixels come from elsewhere. Handed to the UI thread through its
        // queue (before PostInfo's post), so the UI never reads psd_ while this worker writes it.
        {
            auto self = Self();
            host.Post([self, doc] { if (!self->Cancelled()) { self->psd_ = doc; self->host.InfoChanged(); } });
        }
        if (!doc->Supported() || !doc->imageData) {
            Log(L"image.psd %s: %s %d-bit, merged image %s - trying WIC", file_.name.c_str(), doc->ModeName().c_str(), doc->depth,
                doc->imageData ? L"present" : L"missing");
            return false;
        }
        UINT w = UINT(doc->width), h = UINT(doc->height);
        PostInfo(w, h, true, Format(L" · %zu layer%s", PsdLayerCount(*doc), PsdLayerCount(*doc) == 1 ? L"" : L"s"));
        UINT tw, th;
        FitInto(w, h, boxW_, boxH_, tw, th);
        HRESULT hr = DecodePsd(host.WIC(), file_.path, *doc, -1, tw, th, [this] { return Cancelled(); }, r.bmp);
        Log(L"image.psd %s: %dx%d %s %d-bit, %zu layers -> %ux%u: 0x%08X in %.1f ms", file_.name.c_str(), doc->width, doc->height,
            doc->ModeName().c_str(), doc->depth, doc->layers.size(), tw, th, hr, NowMs() - t0);
        if (hr == E_ABORT) { r.hr = hr; return true; }
        if (FAILED(hr)) { r.bmp.Reset(); return false; }
        psdForWorkers_ = doc;   // read-only from here on; only later decodes (after this one finished) read it
        psdOwn_ = true;
        r.hr = S_OK;
        return true;
    }

    // The same for Krita and OpenRaster files with a merged picture in full size. false = the saved preview is all there is to see.
    bool DecodeLayered(Result& r) {
#ifdef GLIMPSE_WITH_FILES
        const double t0 = NowMs();
        const auto stop = [this] { return Cancelled(); };
        auto doc = std::make_shared<PsdDoc>();
        if (!fil::ReadLayers(file_.path, file_.ext, *doc, stop)) return false;
        auto self = Self();
        host.Post([self, doc] { if (!self->Cancelled()) { self->psd_ = doc; self->host.InfoChanged(); } });
        if (!doc->imageData && !doc->plain) return false;
        const UINT w = UINT(doc->width), h = UINT(doc->height);
        UINT tw, th;
        FitInto(w, h, boxW_, boxH_, tw, th);
        r.hr = fil::DrawLayer(host.WIC(), file_.path, *doc, -1, tw, th, stop, r.bmp);
        Log(L"image.layers %s: %ux%u, %zu layers -> %ux%u: 0x%08X in %.1f ms", file_.name.c_str(), w, h, doc->layers.size(), tw, th, r.hr, NowMs() - t0);
        if (r.hr == E_ABORT) return true;
        if (FAILED(r.hr)) { r.bmp.Reset(); return false; }
        PostInfo(w, h, true, Format(L" · %zu layer%s", PsdLayerCount(*doc), PsdLayerCount(*doc) == 1 ? L"" : L"s"));
        r.seeThrough = AnyTransparent(r.bmp.Get());
        psdForWorkers_ = doc;
        psdOwn_ = true;
        return true;
#else
        return false;
#endif
    }
    static HRESULT DrawPsd(IWICImagingFactory* f, const std::wstring& path, const PsdDoc& doc, int layer, UINT w, UINT h, const std::function<bool()>& stop, ComPtr<IWICBitmap>& out) {
#ifdef GLIMPSE_WITH_FILES
        if (doc.package) return fil::DrawLayer(f, path, doc, layer, w, h, stop, out);
#endif
        return DecodePsd(f, path, doc, layer, w, h, stop, out);
    }

    static size_t PsdLayerCount(const PsdDoc& d) {
        size_t n = 0;
        for (auto& L : d.layers) n += L.kind != PsdLayer::GroupEnd;
        return n;
    }

    static std::wstring PsdKindName(PsdLayer::Kind k) {
        switch (k) {
        case PsdLayer::Group: return L"Group";
        case PsdLayer::Text: return L"Text";
        case PsdLayer::Adjustment: return L"Adjustment";
        case PsdLayer::Fill: return L"Fill";
        case PsdLayer::Smart: return L"Smart object";
        case PsdLayer::Empty: return L"Empty";
        case PsdLayer::Vector: return L"Vector";
        case PsdLayer::Clone: return L"Clone";
        case PsdLayer::Linked: return L"Linked file";
        case PsdLayer::Mask: return L"Mask";
        default: return L"Pixels";
        }
    }

    // Info panel: the layers as Photoshop lists them (top first), folders indented.
    InfoSection PsdLayersSection() const {
        InfoSection s{L"Layers", {}};
        const auto& d = *psd_;
        if (d.package) s.rows.push_back({L"Document", d.about});
        else s.rows.push_back({L"Document", Format(L"%s, %d-bit, %d channel%s%s", d.ModeName().c_str(), d.depth, d.channels,
                                              d.channels == 1 ? L"" : L"s", d.psb ? L", large document (PSB)" : L"")});
        size_t shown = 0, total = PsdLayerCount(d);
        for (size_t i = d.layers.size(); i-- > 0;) {
            const auto& L = d.layers[i];
            if (L.kind == PsdLayer::GroupEnd) continue;
            if (++shown > 300) { s.rows.push_back({L"\u2026", Format(L"%zu more layers", total - 300)}); break; }
            std::wstring key = std::wstring(size_t(std::min(L.depth, 8)) * 3, L' ') + (L.name.empty() ? L"(unnamed)" : L.name);
            std::wstring v = PsdKindName(L.kind);
            if (L.kind != PsdLayer::Group && L.kind != PsdLayer::Adjustment && L.Width() > 0)
                v += Format(L" · %d × %d", L.Width(), L.Height());
            std::wstring blend = d.package ? L.kind == PsdLayer::Mask ? L"Normal" : L.blendText : PsdBlendName(L.blend);
            if (blend != L"Normal" && blend != L"Pass through") v += L" · " + blend;
            if (L.opacity != 255) v += Format(L" · %d%%", (L.opacity * 100 + 127) / 255);
            if (L.clipped) v += L" · clipped";
            if (L.hidden) v += L" · hidden";
            s.rows.push_back({key, v});
        }
        if (!total) s.rows.push_back({L"Layers", L"None (a flat image)"});
        return s;
    }

    // "Show layer": one layer on its own (on the transparent canvas), or every layer again.
    enum : UINT { kMiLayerAll = kMenuSubBase + 1, kMiLayerFirst = kMenuSubBase + 2, kMaxLayerItems = 400 };
    void AddLayerMenu(Menu& m) {
        if (!psdOwn_ || !psd_ || psd_->layers.empty()) return;
        Menu& sub = m.Sub(L"Show layer");
        sub.Radio(kMiLayerAll, L"All layers", psdLayer_ < 0);
        sub.Separator();
        UINT n = 0;
        for (size_t i = psd_->layers.size(); i-- > 0 && n < kMaxLayerItems;) {
            const auto& L = psd_->layers[i];
            if (L.kind == PsdLayer::GroupEnd || L.kind == PsdLayer::Group) continue;
            if (kMiLayerFirst + i >= kMenuHostBase) continue;   // ids above belong to the host
            ++n;
            std::wstring name = std::wstring(size_t(std::min(L.depth, 8)) * 2, L' ') + (L.name.empty() ? L"(unnamed)" : L.name);
            for (auto& c : name) if (c == L'&') c = L'+';   // no accelerator markers
            sub.Radio(kMiLayerFirst + UINT(i), name, psdLayer_ == int(i), PsdLayerDrawable(*psd_, int(i)));
        }
    }

    void ShowPsdLayer(int layer) {
        if (!psdOwn_ || !psd_ || layer == psdLayer_ || layerPending_) return;
        layerPending_ = true;
        Note(layer < 0 ? L"Showing all layers\u2026" : L"Showing the layer\u2026");
        auto self = Self();
        auto doc = psd_;
        auto bmp = std::make_shared<ComPtr<IWICBitmap>>();
        auto hr = std::make_shared<HRESULT>(E_FAIL);
        UINT tw, th;
        FitInto(UINT(doc->width), UINT(doc->height), boxW_, boxH_, tw, th);
        std::wstring path = file_.path;
        Async([self, doc, bmp, hr, layer, tw, th, path] {
                  *hr = DrawPsd(self->host.WIC(), path, *doc, layer, tw, th, [self] { return self->Cancelled(); }, *bmp);
              },
              [self, bmp, hr, layer] {
                  self->layerPending_ = false;
                  if (FAILED(*hr) || !*bmp) {
                      Log(L"image.psd layer %d: 0x%08X", layer, *hr);
                      self->Note(L"This layer can't be shown on its own");
                      return;
                  }
                  self->psdLayer_ = layer;
                  self->baseWic_ = *bmp;
                  self->seeThrough_ = AnyTransparent(bmp->Get());
                  self->baseBmp_.Reset();
                  self->hiWic_.Reset();
                  self->hiBmp_.Reset();
                  self->PixelsChanged();
                  std::wstring name = layer < 0 ? std::wstring() : self->psd_->layers[size_t(layer)].name;
                  Log(L"image.psd show layer %d '%s'", layer, name.c_str());
                  self->SetStatusBase(layer < 0 ? self->statusPlain_ : self->statusPlain_ + L" · layer: " + name);
                  self->Note(layer < 0 ? L"Showing all layers" : L"Showing layer: " + name);
                  self->host.Invalidate();
                  self->OnViewChanged();   // hi-res of the new pixels when zoomed in
              });
    }

    // ---- info panel: metadata is read after the image is on screen, so it never delays Space.
    void RequestInfo() {
        if (infoReq_ || thumbOnly_) return;
        infoReq_ = true;
        auto self = Self();
        auto res = std::make_shared<std::vector<InfoSection>>();
        std::wstring path = file_.path, label = label_;
        UINT fi = frameIdx_;
        Async([self, res, path, label, fi] {
                  double t0 = NowMs();
                  ReadImageInfo(self->host.WIC(), path, label, fi, *res);
                  LogDebug(L"image.wic info: %zu sections in %.1f ms", res->size(), NowMs() - t0);
                  for (auto& s : *res)
                      for (auto& r : s.rows)
                          LogDebug(L"  info [%s] %s = %s%s%s", s.title.c_str(), r.key.c_str(), r.value.c_str(),
                                   r.link.empty() ? L"" : L" -> ", r.link.c_str());
              },
              [self, res] {
                  if (res->empty()) return;
                  self->info_ = std::move(*res);
                  self->host.InfoChanged();
              });
    }

public:
    void BuildInfo(std::vector<InfoSection>& out) override {
        // 2.2 advanced, lazy: the histogram needs a (small) decode, so only once Info is open.
        if (!histReq_ && !thumbOnly_ && IsReady() && host.InfoShown()) {
            histReq_ = true;
            auto self = Self();
            auto res = std::make_shared<InfoSection>();
            std::wstring path = file_.path;
            UINT fi = frameIdx_;
            Async([self, res, path, fi] { *res = ReadImageHistogram(self->host.WIC(), path, fi); },
                  [self, res] { if (!res->rows.empty()) { self->hist_ = std::move(*res); self->host.InfoChanged(); } });
        }
        if (!info_.empty()) {
            out.insert(out.end(), info_.begin(), info_.end());
            if (psd_) out.push_back(PsdLayersSection());
            if (!hist_.rows.empty()) out.push_back(hist_);
            return;
        }
        if (!HasNaturalSize()) return;
        // Until the metadata arrives (or for shell-thumbnail previews): what we already know.
        out.push_back({L"Image", {{L"Dimensions", Format(L"%d × %d px", NaturalW(), NaturalH())}, {L"Format", label_}}});
        if (thumbOnly_) out.back().rows.push_back({L"Shown", savedWhat_});
        out.insert(out.end(), own_.begin(), own_.end());
        if (psd_) out.push_back(PsdLayersSection());
    }

private:
    // ---- hi-res on zoom
    double DecodedScale() const {
        UINT w = 0, h = 0;
        IWICBitmap* b = hiWic_ ? hiWic_.Get() : baseWic_.Get();
        if (!b || FAILED(b->GetSize(&w, &h)) || !NaturalW()) return 1.0;
        return (double)w / NaturalW();
    }

    double MaxScale() const {
        double W = NaturalW(), H = NaturalH();
        double side = std::min<double>(kMaxSide, maxBitmap_ ? maxBitmap_ : kMaxSide);
        return std::min({1.0, side / std::max(W, H), std::sqrt(kHiResMaxBytes / (4.0 * W * H))});
    }

    void RequestHiRes() {
        if (hiPending_ || anim_ || thumbOnly_ || !baseWic_ || IsFit()) return;
        double z = CurrentZoom();
        // Jump straight to full resolution once past 50%, else 2x what's needed (fewer re-decodes).
        double s = std::min(MaxScale(), z >= 0.5 ? 1.0 : z * 2.0);
        if (s <= DecodedScale() * 1.01) return;
        UINT tw = std::max(1u, (UINT)std::lround(NaturalW() * s)), th = std::max(1u, (UINT)std::lround(NaturalH() * s));
        hiPending_ = true;
        auto self = Self();
        auto res = std::make_shared<ComPtr<IWICBitmap>>();
        int layer = psdLayer_;
        Async([self, res, tw, th] { self->DecodeAt(tw, th, *res); },
              [self, res, layer] {
                  self->hiPending_ = false;
                  if (*res && !self->IsFit() && layer == self->psdLayer_) {
                      self->hiWic_ = *res;
                      self->hiBmp_.Reset();
                      self->baseBmp_.Reset();   // GPU memory: only one of them is drawn
                      self->host.Invalidate();
                  }
                  self->OnViewChanged();     // the user may have zoomed further meanwhile
              });
    }

    // Worker: decode at (tw, th) oriented pixels. A fresh decoder (cheap: CacheOnDemand) so the
    // file isn't held open while previewing.
    void DecodeAt(UINT tw, UINT th, ComPtr<IWICBitmap>& out) {
        double t0 = NowMs();
        IWICImagingFactory* f = host.WIC();
        if (psdOwn_ && psdForWorkers_) {
            int layer = psdLayer_;
            HRESULT hr = DrawPsd(f, file_.path, *psdForWorkers_, layer, tw, th, [this] { return Cancelled(); }, out);
            Log(L"image.psd hi-res %ux%u (layer %d): 0x%08X in %.1f ms", tw, th, layer, hr, NowMs() - t0);
            return;
        }
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> fr;
        if (FAILED(f->CreateDecoderFromFilename(file_.path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)))
            return;
        if (file_.ext == L"ico" || file_.ext == L"cur") return;   // already at full size
        if (FAILED(dec->GetFrame(0, &fr))) return;
        UINT orient = ReadOrientation(fr.Get());
        bool swap = orient >= 5;
        auto ctx = NonSrgbProfile(f, fr.Get());
        HRESULT hr = BuildBitmap(f, fr.Get(), swap ? th : tw, swap ? tw : th, orient, ctx.Get(), [this] { return Cancelled(); },
                                 &out, nullptr);
        Log(L"image.wic hi-res %ux%u: 0x%08X in %.1f ms", tw, th, hr, NowMs() - t0);
    }

    // ---- animation (worker part)
    bool StartAnimation(Result& r, IWICBitmapDecoder* gif, const std::shared_ptr<Sprite>& sprite = nullptr) {
        auto src = sprite ? OpenSprite(host.WIC(), sprite, boxW_, boxH_, [this] { return Cancelled(); }) : OpenAnimation(host.WIC(), file_.path, file_.ext, gif, boxW_, boxH_);
        if (!src) return false;
        auto sh = std::make_shared<AnimShared>();
        sh->outW = src->outW;
        sh->outH = src->outH;
        sh->total = src->frameCount;
        const uint64_t frameBytes = uint64_t(src->outW) * src->outH * 4;
        const size_t cacheBudget = MemoryNow().tight ? 16u << 20 : kAnimCacheBytes;
        sh->streaming = frameBytes && src->frameCount > cacheBudget / frameBytes;
        AnimFrame first;
        if (!src->Next(first)) return false;
        sh->Look(first);
        PostInfo(src->canvasW, src->canvasH, true, Format(L" · %u frames", src->frameCount));
        if (sh->streaming) sh->queue.push_back(std::move(first));
        else { sh->frames.reserve(sh->total); sh->frames.push_back(std::move(first)); }
        r.anim = true;
        auto self = Self();
        host.Post([self, sh] { if (!self->Cancelled()) self->AnimFirstFrame(sh); });
        if (!sh->streaming) {
            // Compose the rest while the first frame is already on screen.
            for (UINT i = 1; i < sh->total; ++i) {
                if (Cancelled()) return true;
                AnimFrame fr;
                if (!src->Next(fr)) break;   // broken frame: loop over what we have
                sh->Look(fr);
                std::lock_guard<std::mutex> lk(sh->mx);
                sh->frames.push_back(std::move(fr));
            }
            std::lock_guard<std::mutex> lk(sh->mx);
            sh->total = (UINT)sh->frames.size();
            sh->complete = true;
        } else {
            for (int i = 0; i < 3 && !Cancelled(); ++i) {
                AnimFrame fr;
                if (!src->Next(fr)) break;
                sh->Look(fr);
                std::lock_guard<std::mutex> lk(sh->mx);
                sh->queue.push_back(std::move(fr));
            }
            sh->source = std::move(src);
        }
        return true;
    }

    // ---- animation (UI part)
    void AnimFirstFrame(const std::shared_ptr<AnimShared>& sh) {
        anim_ = sh;
        animIdx_ = 0;
        streamIdx_ = 0;
        UINT delay = 100;
        {
            std::lock_guard<std::mutex> lk(sh->mx);
            if (sh->streaming) {
                if (!sh->queue.empty()) { curFrame_ = std::move(sh->queue.front()); sh->queue.pop_front(); }
                delay = curFrame_.delayMs;
            } else if (!sh->frames.empty()) {
                delay = sh->frames[0].delayMs;
            }
        }
        animDirty_ = true;
        SetReady();
        RequestInfo();
        nextDue_ = NowMs() + delay;
        host.StartTimer(delay);
        if (sh->streaming) PumpStream();
    }

    void AnimTick() {
        if (paused_) { host.StopTimer(); return; }
        double now = NowMs();
        if (now + 1 < nextDue_) { host.StartTimer((UINT)(nextDue_ - now)); return; }
        bool advanced = false;
        UINT delay = 100;
        if (!anim_->streaming) {
            std::lock_guard<std::mutex> lk(anim_->mx);
            UINT total = std::max(anim_->total, 1u);
            const size_t next = Following(1, total);
            if (next < anim_->frames.size()) {
                Go(next, 1);
                delay = anim_->frames[next].delayMs;
                advanced = true;
            }
        } else {
            {
                std::lock_guard<std::mutex> lk(anim_->mx);
                if (!anim_->queue.empty()) {
                    curFrame_ = std::move(anim_->queue.front());
                    anim_->queue.pop_front();
                    delay = curFrame_.delayMs;
                    streamIdx_ = (streamIdx_ + 1) % std::max(anim_->total, 1u);
                    advanced = true;
                }
            }
            PumpStream();
        }
        if (!advanced) { host.StartTimer(10); return; }   // composer is behind; check again shortly
        animDirty_ = true;
        host.Invalidate();
        RefreshPill();   // frame counter
        nextDue_ += delay;
        if (nextDue_ < now) nextDue_ = now + delay;   // fell behind (load): don't race to catch up
        host.StartTimer((UINT)std::max(1.0, nextDue_ - now));
    }

    // Streaming mode: keep a few frames composed ahead on a worker.
    void PumpStream() {
        auto sh = anim_;
        if (!sh || !sh->source || sh->busy.exchange(true)) return;
        auto self = Self();
        Async([self, sh] {
            while (!self->Cancelled()) {
                {
                    std::lock_guard<std::mutex> lk(sh->mx);
                    if (sh->queue.size() >= 4) break;
                }
                AnimFrame fr;
                if (!sh->source->Next(fr)) break;
                sh->Look(fr);
                std::lock_guard<std::mutex> lk(sh->mx);
                sh->queue.push_back(std::move(fr));
            }
            sh->busy = false;
        });
    }

    void DrawAnimFrame(ID2D1DeviceContext* dc, const D2D1_RECT_F& dst) {
        if (!animBmp_) {
            auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (FAILED(static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(anim_->outW, anim_->outH), nullptr, 0, props,
                                                                          &animBmp_)))
                return;
            animDirty_ = true;
        }
        if (animDirty_) {
            std::lock_guard<std::mutex> lk(anim_->mx);
            const AnimFrame* fr = anim_->streaming ? &curFrame_ : (animIdx_ < anim_->frames.size() ? &anim_->frames[animIdx_] : nullptr);
            if (fr && fr->px.size() >= (size_t)anim_->outW * anim_->outH) animBmp_->CopyFromMemory(nullptr, fr->px.data(), anim_->outW * 4);
            animDirty_ = false;
        }
        double k = DisplayZoom() * NaturalW() / std::max(1u, anim_->outW);
        dc->DrawBitmap(animBmp_.Get(), &dst, 1.f, Sharp(k), nullptr, nullptr);
    }

    // ---- the order of the frames: all of them, or those of a sprite's tag
    size_t Following(int dir, size_t total) const {
        if (order_.empty()) return (animIdx_ + total + size_t(ptrdiff_t(dir))) % total;
        return order_[(orderAt_ + order_.size() + size_t(ptrdiff_t(dir))) % order_.size()];
    }
    void Go(size_t frame, int dir) {
        animIdx_ = frame;
        if (!order_.empty()) orderAt_ = (orderAt_ + order_.size() + size_t(ptrdiff_t(dir))) % order_.size();
    }
    void StepAnimation(int dir) override {
        if (!anim_) return;
        if (!paused_) { paused_ = true; host.StopTimer(); }
        if (anim_->streaming) {   // frames are made as they are needed and not kept
            if (dir < 0) { Note(L"This animation is too large to step back"); return; }
            {
                std::lock_guard<std::mutex> lk(anim_->mx);
                if (anim_->queue.empty()) return;
                curFrame_ = std::move(anim_->queue.front());
                anim_->queue.pop_front();
                streamIdx_ = (streamIdx_ + 1) % std::max(anim_->total, 1u);
            }
            PumpStream();
        } else {
            std::lock_guard<std::mutex> lk(anim_->mx);
            const size_t next = Following(dir, std::max(anim_->total, 1u));
            if (next >= anim_->frames.size()) return;   // still being put together
            Go(next, dir);
        }
        animDirty_ = true;
        UpdateAnimStatus();
        host.Invalidate();
    }
    void PlayTag(int tag) {
        if (!sprite_ || !anim_ || anim_->streaming) return;
        order_.clear();
        orderAt_ = 0;
        tag_ = tag;
        if (tag >= 0) {
            const auto& t = sprite_->Tags()[size_t(tag)];
            for (size_t i = t.from; i <= t.to; ++i) order_.push_back(i);
            if (t.way == 1 || t.way == 3) std::reverse(order_.begin(), order_.end());
            if (t.way >= 2 && order_.size() > 2) for (size_t i = order_.size() - 2; i > 0; --i) order_.push_back(order_[i]);
        }
        const size_t first = order_.empty() ? 0 : order_[0];
        {
            std::lock_guard<std::mutex> lk(anim_->mx);
            if (first >= anim_->frames.size()) { order_.clear(); tag_ = -1; Note(L"Still reading the frames"); return; }
            nextDue_ = NowMs() + anim_->frames[first].delayMs;
        }
        animIdx_ = first;
        animDirty_ = true;
        paused_ = false;
        host.StartTimer(1);
        UpdateAnimStatus();
        host.Invalidate();
    }
    UINT FrameMs() {
        std::lock_guard<std::mutex> lk(anim_->mx);
        return anim_->streaming ? curFrame_.delayMs : animIdx_ < anim_->frames.size() ? anim_->frames[animIdx_].delayMs : 0;
    }

    void UpdateAnimStatus() {
        std::wstring s = statusPlain_;
        if (tag_ >= 0 && sprite_) s += L" · " + (sprite_->Tags()[size_t(tag_)].name.empty() ? L"tag" : sprite_->Tags()[size_t(tag_)].name);
        SetStatusBase(paused_ ? s + Format(L" · paused · %u ms frame", FrameMs()) : s);
        RefreshPill();
    }

    FileInfo file_;
    UINT frameIdx_ = 0;                  // frame shown (biggest icon image); written by the worker before posting
    std::vector<InfoSection> info_;      // info panel, filled by RequestInfo
    bool infoReq_ = false;
    std::vector<InfoSection> own_;       // what the file says about itself: the pictures in a Mac icon, a sprite's layers
    std::shared_ptr<Sprite> sprite_;     // UI thread: tags and times
    int tag_ = -1;                       // the part being played, -1 = all
    std::vector<size_t> order_;          // ... its frames in order
    size_t orderAt_ = 0;
    InfoSection hist_;                   // 2.2 advanced histogram (lazy)
    bool histReq_ = false;
    std::wstring label_, statusPlain_;
    UINT boxW_ = 1920, boxH_ = 1080;
    bool alpha_ = false, seeThrough_ = false;
    bool thumbOnly_ = false, rawPreview_ = false;
    std::wstring savedWhat_;
    std::shared_ptr<PsdDoc> psd_;           // PSD/PSB layer list (UI thread; workers get their own copy of the pointer)
    std::atomic<bool> psdOwn_{false};       // pixels come from img_psd (not a WIC codec); set by the first decode
    std::shared_ptr<const PsdDoc> psdForWorkers_;   // written once by the first decode, before psdOwn_
    std::atomic<int> psdLayer_{-1};         // "Show layer": -1 = all (the merged image)
    bool layerPending_ = false;

    ComPtr<IWICBitmap> baseWic_, hiWic_;
    ComPtr<ID2D1Bitmap> baseBmp_, hiBmp_;
    bool hiPending_ = false, hiFailed_ = false;
    UINT32 maxBitmap_ = 0;

    std::shared_ptr<AnimShared> anim_;
    AnimFrame curFrame_;   // streaming mode: the frame on screen
    ComPtr<ID2D1Bitmap> animBmp_;
    size_t animIdx_ = 0, streamIdx_ = 0;
    bool animDirty_ = false, paused_ = false, copyPending_ = false;
    double nextDue_ = 0;
};

} // namespace

HRESULT DecodeComparisonStill(const std::wstring& path, UINT boxW, UINT boxH,
                              const std::function<bool()>& cancelled, IWICBitmap** bitmap) {
    if (!qa::ComparisonName(path.c_str()) || !boxW || !boxH) return E_INVALIDARG;
    auto local = [](const std::wstring& p) {
        UINT type = GetDriveTypeW(p.substr(0, 3).c_str());
        return type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_RAMDISK;
    };
    if (!local(path)) return HRESULT_FROM_WIN32(ERROR_BAD_NETPATH);
    constexpr DWORD excluded = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE |
        FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
    if (attrs & excluded) return HRESULT_FROM_WIN32(ERROR_FILE_OFFLINE);
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close{file};
    wchar_t resolved[32768];
    DWORD n = GetFinalPathNameByHandleW(file, resolved, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n < 7 || n >= 32768 || !qa::ComparisonName(resolved + 4) || !local(resolved + 4))
        return HRESULT_FROM_WIN32(ERROR_BAD_NETPATH);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & excluded)) return E_ACCESSDENIED;
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || cancelled()) return FAILED(hr) ? hr : E_ABORT;
    ComPtr<IWICBitmapDecoder> dec;
    hr = wic->CreateDecoderFromFileHandle(ULONG_PTR(file), nullptr, WICDecodeMetadataCacheOnDemand, &dec);
    if (FAILED(hr)) return hr;
    GUID kind{};
    UINT frames = 0;
    if (FAILED(dec->GetContainerFormat(&kind)) ||
        (kind != GUID_ContainerFormatJpeg && kind != GUID_ContainerFormatPng &&
         kind != GUID_ContainerFormatBmp && kind != GUID_ContainerFormatTiff) ||
        FAILED(dec->GetFrameCount(&frames)) || frames != 1 ||
        (kind == GUID_ContainerFormatPng && IsAnimatedPng(path))) return WINCODEC_ERR_UNSUPPORTEDOPERATION;
    ComPtr<IWICBitmapFrameDecode> fr;
    UINT w = 0, h = 0;
    if (FAILED(dec->GetFrame(0, &fr)) || FAILED(fr->GetSize(&w, &h)) || !w || !h ||
        uint64_t(w) * h > 64000000 || cancelled()) return E_FAIL;
    UINT orientation = ReadOrientation(fr.Get()), tw = 0, th = 0;
    bool swap = orientation >= 5;
    FitInto(swap ? h : w, swap ? w : h, boxW, boxH, tw, th);
    auto profile = NonSrgbProfile(wic.Get(), fr.Get());
    return BuildBitmap(wic.Get(), fr.Get(), swap ? th : tw, swap ? tw : th, orientation,
                       profile.Get(), cancelled, bitmap, nullptr, uint64_t(boxW) * boxH * 2);
}

// Thumbnails: the same pipeline as the preview (camera rotation, colour profile, biggest icon, RAW preview), no window.
bool PictureThumb(IWICImagingFactory* f, const std::wstring& path, const std::wstring& ext, int px,
                  const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    auto stop = [&] { return cancelled && cancelled(); };
    if (ext == L"aseprite" || ext == L"ase") {   // enlarged in whole steps, so its pixels stay sharp
        std::wstring err;
        std::vector<uint32_t> s, d;
        auto sprite = Sprite::Open(path, err);
        const wchar_t* frame = _wgetenv(L"PLUTO_TEST_FRAME");   // tests compare each frame with a known export
        if (!sprite || !sprite->Draw(frame ? UINT(_wtoi(frame)) : 0, s, stop)) return false;
        const UINT w = sprite->W(), h = sprite->H(), k = std::max(1u, UINT(px) / std::max(w, h));
        d.resize(size_t(w) * k * h * k);
        for (size_t y = 0; y < size_t(h) * k; ++y) for (size_t x = 0; x < size_t(w) * k; ++x) d[y * w * k + x] = s[y / k * w + x / k];
        ComPtr<IWICBitmap> b;
        return SUCCEEDED(f->CreateBitmapFromMemory(w * k, h * k, GUID_WICPixelFormat32bppPBGRA, w * k * 4, UINT(d.size() * 4), reinterpret_cast<BYTE*>(d.data()), &b)) &&
               thumbs::FromBitmap(b.Get(), px, f, out);
    }
    if (ext == L"icns" || ext == L"ani") {
        Icon icon;
        return (ext == L"ani" ? ReadAniIcon(f, path, icon) : ReadIcns(f, path, UINT(px), icon)) && thumbs::FromBitmap(icon.bmp.Get(), px, f, out);
    }
    if (IsRaw(ext)) {   // the camera's own JPEG: no codec needed, and only that part of the file is read
        auto jpeg = RawBitmap(f, path, UINT(std::max(px, 320)), UINT(px), stop);
        if (jpeg || stop() || ext == L"mef") return jpeg && thumbs::FromBitmap(jpeg.Get(), px, f, out);
    }
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    UINT count = 0, w = 0, h = 0;
    if (stop() || FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrameCount(&count)) || !count) return false;
    if (ext == L"ico" || ext == L"cur") {   // the smallest image that fills the thumbnail, else the biggest
        for (UINT i = 0; i < std::min(count, 64u); ++i) {
            ComPtr<IWICBitmapFrameDecode> c;
            UINT cw = 0, ch = 0;
            if (FAILED(dec->GetFrame(i, &c)) || FAILED(c->GetSize(&cw, &ch)) || !cw || !ch) continue;
            bool better = !w || (int(w) < px ? cw >= w : int(cw) >= px && cw <= w);   // later ones have more colours
            if (better) { fr = c; w = cw; h = ch; }
        }
    } else if (FAILED(dec->GetFrame(0, &fr)) || FAILED(fr->GetSize(&w, &h))) {
        return false;
    }
    if (!fr || !w || !h || stop()) return false;
    UINT orient = ReadOrientation(fr.Get()), tw = 0, th = 0;
    const bool swap = orient >= 5;
    FitInto(swap ? h : w, swap ? w : h, UINT(px), UINT(px), tw, th);
    const UINT uw = swap ? th : tw, uh = swap ? tw : th;
    auto ctx = NonSrgbProfile(f, fr.Get());
    ComPtr<IWICBitmapSource> src = fr;
    if (IsRaw(ext)) {
        ComPtr<IWICBitmapSource> pv;
        UINT pw = 0, ph = 0;
        if (SUCCEEDED(dec->GetPreview(&pv)) && SUCCEEDED(pv->GetSize(&pw, &ph)) && ph && pw >= uw &&
            std::abs(double(pw) / ph - double(w) / h) < 0.02) src = pv;
    }
    ComPtr<IWICBitmap> bmp;
    if (FAILED(BuildBitmap(f, src.Get(), uw, uh, orient, ctx.Get(), stop, &bmp, nullptr)) || stop()) return false;
    return thumbs::FromBitmap(bmp.Get(), px, f, out);
}

bool PsdThumb(IWICImagingFactory* f, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    PsdDoc doc;
    std::wstring err;
    if (!ReadPsd(path, doc, err) || !doc.Supported() || !doc.imageData || doc.width <= 0 || doc.height <= 0) return false;
    auto stop = [&] { return cancelled && cancelled(); };
    UINT tw = 0, th = 0;
    FitInto(UINT(doc.width), UINT(doc.height), UINT(px), UINT(px), tw, th);
    ComPtr<IWICBitmap> bmp;
    return SUCCEEDED(DecodePsd(f, path, doc, -1, tw, th, stop, bmp)) && bmp && thumbs::FromBitmap(bmp.Get(), px, f, out);
}

bool MatchStill(const FileInfo& f) {
    if (f.isDir) return false;
    return ExtIn(f.ext, {L"jpg", L"jpeg", L"jpe", L"jfif", L"jfi", L"jif", L"pjp", L"pjpeg", L"insp", L"png", L"apng", L"bmp", L"dib", L"gif", L"tif", L"tiff", L"ico",
                         L"cur", L"ani", L"icns", L"webp", L"heic", L"heif", L"avif", L"jxr", L"wdp", L"hdp", L"dds", L"jxl", L"psd", L"psb"}) ||
           IsRaw(f.ext);
}

#ifdef GLIMPSE_WITH_FILES
bool MatchSaved(const FileInfo& f) { return !f.isDir && fil::IsSaved(f.ext); }
bool MatchSavedOffice(const FileInfo& f) { return !f.isDir && fil::IsSavedOffice(f.ext); }
#endif

std::shared_ptr<Previewer> CreateStillPreviewer(IHost& h) { return std::make_shared<StillPreviewer>(h); }

} // namespace glimpse::img

namespace glimpse {
void RegisterImagePreviewers() {
#ifdef GLIMPSE_WITH_PROJECT
    img::RegisterExr();
    img::RegisterRange();
#endif
    // exts must list exactly what MatchStill / MatchSvg accept (the RAW part is kRawExts).
    AddPreviewer({L"image.wic", kPrioSpecific, &img::MatchStill, &img::CreateStillPreviewer, L"Images",
                  L"jpg jpeg jpe jfif jfi jif pjp pjpeg insp png apng bmp dib gif tif tiff ico cur ani icns webp heic heif avif jxr wdp hdp dds jxl psd psb "
                  L"cr2 cr3 crw nef nrw arw srf sr2 dng orf rw2 raf pef srw x3f 3fr erf kdc mos mef mrw raw rwl iiq ori dcr",
                  L"Still images through Windows Imaging Component, decoded at display size (JPEG uses DCT scaling) and "
                  L"again at full resolution when you zoom in. EXIF orientation and embedded ICC profiles (Display P3, "
                  L"Adobe RGB, CMYK) are honoured; HEIC/HEIF, AVIF, WebP and JPEG XL use the Microsoft Store extensions when "
                  L"they are installed, and FFmpeg otherwise. Camera RAW shows the embedded full-size preview when there is one, PSD / PSB "
                  L"the composite, read directly, with the layer list in Info and Show layer in the menu. Animated GIF, APNG, animated WebP and Windows' animated cursors play with pause and a frame counter. Mac icons show their largest picture. "
                  L"Wheel zooms, drag pans, double-click toggles fit / 100%; right-click to copy the image, rotate it or "
                  L"set it as the desktop background.", &img::ReadStillAhead});
#ifdef GLIMPSE_WITH_FILES
    AddPreviewer({L"image.eps", kPrioSpecific,
                  [](const FileInfo& f) { return !f.isDir && (f.ext == L"eps" || f.ext == L"epsf" || f.ext == L"epsi"); },
                  &img::CreateStillPreviewer, L"Design files", L"eps epsf epsi",
                  L"The embedded TIFF or grayscale EPSI preview when present. Pluto never runs the PostScript program."});
    AddPreviewer({L"image.saved", kPrioMediaAlt, &img::MatchSaved, &img::CreateStillPreviewer, L"Design files",
                  L"kra ora xcf sketch xd fig xmind procreate pages numbers key cdr fcstd dwg skp max sldprt sldasm slddrw afdesign afphoto afpub af indd idml clip pdn",
                  L"The preview picture that Krita, OpenRaster, Sketch, Adobe XD, Figma, XMind, Procreate, Apple iWork, CorelDRAW, FreeCAD, AutoCAD, "
                  L"SketchUp, 3ds Max, SolidWorks, Affinity, InDesign, Clip Studio Paint and Paint.NET save inside their files. It is as large as the program made it, marked “saved preview”, "
                  L"and shows how the file looked when it was last saved. Krita and OpenRaster files also list their layers, and the menu shows one of them alone, without its masks and effects. GIMP files keep no preview: Pluto puts their layers together, with folders, masks and blend modes. Artboards and geometry aren't read. A file saved without a preview shows its details."});
    AddPreviewer({L"image.saved_office", kPrioMediaAlt, &img::MatchSavedOffice, &img::CreateStillPreviewer, L"Office",
                  L"ods odp odg vsdx vsd ppt pps pot doc xls",
                  L"The first page as LibreOffice, Visio, PowerPoint, Word or Excel saved it inside the document. Old Office files have one only when it was asked for while saving."});
#endif
    AddPreviewer({L"image.sprite", kPrioSpecific, [](const FileInfo& f) { return !f.isDir && (f.ext == L"aseprite" || f.ext == L"ase"); }, &img::CreateStillPreviewer, L"Images", L"aseprite ase",
                  L"Aseprite sprites with their layers, groups, blend modes, tile maps and linked frames, played with the time of every frame. Small ones start enlarged and their pixels stay sharp. "
                  L"Pause and step through the frames, or play one tag from the menu. Reference layers and slices aren't drawn. An .ase file that is a colour palette opens as one."});
    AddPreviewer({L"image.svg", kPrioSpecific, &img::MatchSvg, &img::CreateSvgPreviewer, L"Images", L"svg svgz",
                  L"SVG drawings, sharp at every zoom level. Simple ones are drawn by Direct2D, those with text, style sheets, filters, masks or "
                  L"patterns by resvg, with this PC's fonts. Nothing is loaded from the internet or from other files, scripts and animations don't "
                  L"run, and labels written as HTML inside a drawing (foreignObject) are left out, which the title bar says. Right-click to copy the "
                  L"drawing as an image or copy its SVG source."});
    AddPreviewer({L"image.lottie", kPrioSpecific, &img::MatchLottie, &img::CreateLottiePreviewer, L"Images", L"lottie tgs",
                  L"Vector animations made with After Effects and similar programs: Lottie (.lottie, and .json files that hold one) and Telegram's animated stickers. "
                  L"They play sharp at every zoom level; pause and step through the frames. Expressions, effects, layer styles, blend modes and 3D aren't followed and the info panel names what a file uses of them. "
                  L"Nothing outside the file is loaded and no script runs."});
    AddPreviewer({L"image.metafile", kPrioSpecific, &img::MatchMetafile, &img::CreateSvgPreviewer, L"Images", L"emf wmf",
                  L"Windows metafiles (EMF, EMF+ and WMF), the drawings Office, Visio and old clip art use. Windows plays them back, on white paper and sharp at every zoom level, with this PC's fonts."});
    AddPreviewer({L"image.cad", kPrioSpecific, &img::MatchCad, &img::CreateCadPreviewer, L"Images", L"dxf",
                  L"CAD drawings saved as DXF, text or binary, from AutoCAD and most other programs: lines, curves, hatches, dimensions, texts, blocks, line types and colours, sharp at every zoom level. "
                  L"The button at the top left switches layers on and off, opens the layouts and turns a drawing with height. The numbers beside it are the place under the pointer. "
                  L"Solids and surfaces aren't drawn and the info panel counts them. Letters in AutoCAD's own fonts are shown in Arial. Linked pictures and drawings are never opened."});
}
} // namespace glimpse
