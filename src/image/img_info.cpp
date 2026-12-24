// Pluto image module - info panel data: image properties, camera EXIF, GPS and the embedded color
// profile, read through WIC's metadata query readers on a worker (ReadImageInfo is called from Async).
//
// EXIF tags are read by raw path first (/app1/ifd/... for JPEG, /ifd/... for TIFF / camera RAW / HEIF, /eXIf/ifd/...
// for PNG) because the raw tags keep their native types (rationals for exposure, f-number, GPS); the WIC "System.*"
// photo policies are the fallback - they also cover XMP and PNG text chunks.
#include "image/img_common.h"
#include <algorithm>
#include <cmath>
#include <cstring>


namespace glimpse::img {
namespace {

struct Pv {
    PROPVARIANT v;
    Pv() { PropVariantInit(&v); }
    ~Pv() { PropVariantClear(&v); }
    Pv(const Pv&) = delete;
    Pv& operator=(const Pv&) = delete;
};

// One metadata lookup across the containers' path prefixes, then the policy names.
class Meta {
public:
    explicit Meta(IWICMetadataQueryReader* q) : q_(q) {}

    // ifd: 0 = IFD0, 1 = EXIF sub-IFD, 2 = GPS sub-IFD
    bool Tag(int ifd, unsigned tag, Pv& out) const {
        if (!q_) return false;
        static const wchar_t* roots[] = {L"/app1/ifd", L"/ifd", L"/eXIf/ifd"};
        const wchar_t* sub = ifd == 1 ? L"/exif" : ifd == 2 ? L"/gps" : L"";
        for (auto* r : roots) {
            std::wstring path = Format(L"%s%s/{ushort=%u}", r, sub, tag);
            PropVariantClear(&out.v);
            if (SUCCEEDED(q_->GetMetadataByName(path.c_str(), &out.v)) && out.v.vt != VT_EMPTY) return true;
        }
        return false;
    }
    bool Policy(const wchar_t* name, Pv& out) const {
        if (!q_) return false;
        PropVariantClear(&out.v);
        return SUCCEEDED(q_->GetMetadataByName(name, &out.v)) && out.v.vt != VT_EMPTY;
    }

private:
    IWICMetadataQueryReader* q_;
};

std::wstring Trim(std::wstring s) {
    while (!s.empty() && (iswspace(s.back()) || s.back() == 0)) s.pop_back();
    size_t a = 0;
    while (a < s.size() && iswspace(s[a])) ++a;
    return s.substr(a);
}

std::wstring AsString(const PROPVARIANT& v) {
    switch (v.vt) {
    case VT_LPWSTR: return v.pwszVal ? Trim(v.pwszVal) : L"";
    case VT_BSTR: return v.bstrVal ? Trim(v.bstrVal) : L"";
    case VT_LPSTR: return v.pszVal ? Trim(Utf8ToWide(v.pszVal)) : L"";
    case VT_VECTOR | VT_LPWSTR: {
        std::wstring s;
        for (ULONG i = 0; i < v.calpwstr.cElems; ++i) {
            if (!v.calpwstr.pElems[i]) continue;
            if (!s.empty()) s += L"; ";
            s += v.calpwstr.pElems[i];
        }
        return Trim(s);
    }
    case VT_VECTOR | VT_LPSTR: {
        std::wstring s;
        for (ULONG i = 0; i < v.calpstr.cElems; ++i) {
            if (!v.calpstr.pElems[i]) continue;
            if (!s.empty()) s += L"; ";
            s += Utf8ToWide(v.calpstr.pElems[i]);
        }
        return Trim(s);
    }
    case VT_BLOB: case VT_VECTOR | VT_UI1: {   // EXIF "undefined" ASCII-ish strings
        const BYTE* p = v.vt == VT_BLOB ? v.blob.pBlobData : v.caub.pElems;
        ULONG n = v.vt == VT_BLOB ? v.blob.cbSize : v.caub.cElems;
        std::string s;
        for (ULONG i = 0; i < n && i < 512; ++i) if (p[i] >= 0x20 && p[i] < 0x7F) s += (char)p[i];
        return Trim(Utf8ToWide(s.c_str()));
    }
    default: return L"";
    }
}

// Unsigned rationals are VT_UI8 (low = numerator, high = denominator), signed ones VT_I8.
bool AsDouble(const PROPVARIANT& v, double& d, size_t index = 0) {
    auto rat = [&](ULONGLONG u, bool sign) {
        if (sign) {
            int32_t n = (int32_t)(uint32_t)(u & 0xFFFFFFFF), q = (int32_t)(uint32_t)(u >> 32);
            if (!q) return false;
            d = (double)n / q;
        } else {
            uint32_t n = (uint32_t)(u & 0xFFFFFFFF), q = (uint32_t)(u >> 32);
            if (!q) return false;
            d = (double)n / q;
        }
        return true;
    };
    switch (v.vt) {
    case VT_R8: d = v.dblVal; return index == 0;
    case VT_R4: d = v.fltVal; return index == 0;
    case VT_UI1: d = v.bVal; return index == 0;
    case VT_UI2: d = v.uiVal; return index == 0;
    case VT_UI4: d = v.ulVal; return index == 0;
    case VT_I2: d = v.iVal; return index == 0;
    case VT_I4: d = v.lVal; return index == 0;
    case VT_UI8: return index == 0 && rat(v.uhVal.QuadPart, false);
    case VT_I8: return index == 0 && rat((ULONGLONG)v.hVal.QuadPart, true);
    case VT_VECTOR | VT_UI8: return index < v.cauh.cElems && rat(v.cauh.pElems[index].QuadPart, false);
    case VT_VECTOR | VT_I8: return index < v.cah.cElems && rat((ULONGLONG)v.cah.pElems[index].QuadPart, true);
    case VT_VECTOR | VT_UI2: if (index < v.caui.cElems) { d = v.caui.pElems[index]; return true; } return false;
    case VT_VECTOR | VT_UI4: if (index < v.caul.cElems) { d = v.caul.pElems[index]; return true; } return false;
    case VT_VECTOR | VT_R8: if (index < v.cadbl.cElems) { d = v.cadbl.pElems[index]; return true; } return false;
    default: return false;
    }
}

std::wstring Num(double d, int maxDecimals = 1) {
    std::wstring s = Format(L"%.*f", maxDecimals, d);
    if (s.find(L'.') != std::wstring::npos) {
        while (s.back() == L'0') s.pop_back();
        if (s.back() == L'.') s.pop_back();
    }
    return s;
}

std::wstring ExifDate(const PROPVARIANT& v) {
    if (v.vt == VT_FILETIME) return FormatFileTime(v.filetime);
    std::wstring s = AsString(v);   // "2024:05:01 12:34:56"
    if (s.size() >= 10 && s[4] == L':' && s[7] == L':') { s[4] = L'-'; s[7] = L'-'; }
    return s;
}

// ---- ICC profile header + 'desc' tag
uint32_t Be32(const BYTE* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

std::wstring IccDescription(const std::vector<BYTE>& b) {
    if (b.size() < 132) return L"";
    uint32_t n = Be32(&b[128]);
    for (uint32_t i = 0; i < n && i < 200 && 132 + (size_t)i * 12 + 12 <= b.size(); ++i) {
        const BYTE* e = &b[132 + (size_t)i * 12];
        if (memcmp(e, "desc", 4) != 0) continue;
        size_t off = Be32(e + 4), len = Be32(e + 8);
        if (off + len > b.size() || len < 12) return L"";
        const BYTE* t = &b[off];
        if (memcmp(t, "desc", 4) == 0) {   // ICC v2: ASCII
            size_t cnt = Be32(t + 8);
            if (12 + cnt > len) cnt = len - 12;
            std::string s((const char*)t + 12, strnlen((const char*)t + 12, cnt));
            return Trim(Utf8ToWide(s.c_str()));
        }
        if (memcmp(t, "mluc", 4) == 0 && len >= 16) {   // ICC v4: UTF-16BE records; prefer English
            uint32_t recs = Be32(t + 8), rsz = Be32(t + 12);
            size_t pick = 0;
            for (uint32_t r = 0; r < recs && 16 + (size_t)r * rsz + 12 <= len; ++r)
                if (t[16 + r * rsz] == 'e' && t[16 + r * rsz + 1] == 'n') { pick = r; break; }
            if (16 + pick * rsz + 12 > len) return L"";
            const BYTE* rec = t + 16 + pick * rsz;
            size_t sl = Be32(rec + 4), so = Be32(rec + 8);
            if (so + sl > len) return L"";
            std::wstring s;
            for (size_t k = 0; k + 1 < sl; k += 2) s += wchar_t((t[so + k] << 8) | t[so + k + 1]);
            return Trim(s);
        }
        return L"";
    }
    return L"";
}

std::wstring IccSpace(const std::vector<BYTE>& b) {
    if (b.size() < 20) return L"";
    std::string s((const char*)&b[16], 4);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    if (s == "RGB") return L"RGB";
    if (s == "CMYK") return L"CMYK";
    if (s == "GRAY") return L"Grayscale";
    if (s == "Lab") return L"Lab";
    return Utf8ToWide(s.c_str());
}

std::wstring Dms(double deg, wchar_t pos, wchar_t neg) {
    wchar_t hemi = deg < 0 ? neg : pos;
    deg = std::fabs(deg);
    int d = (int)deg;
    double m = (deg - d) * 60;
    int mi = (int)m;
    double s = (m - mi) * 60;
    return Format(L"%d° %d′ %.2f″ %c", d, mi, s, hemi);
}

// ---- 2.2 advanced: every metadata item, with readable names for the common EXIF tags
const wchar_t* ExifTagName(unsigned id) {
    switch (id) {
    case 256: return L"ImageWidth"; case 257: return L"ImageHeight"; case 259: return L"Compression"; case 270: return L"ImageDescription";
    case 271: return L"Make"; case 272: return L"Model"; case 274: return L"Orientation"; case 282: return L"XResolution";
    case 283: return L"YResolution"; case 296: return L"ResolutionUnit"; case 305: return L"Software"; case 306: return L"DateTime";
    case 315: return L"Artist"; case 513: return L"ThumbnailOffset"; case 514: return L"ThumbnailLength"; case 531: return L"YCbCrPositioning";
    case 33432: return L"Copyright"; case 33434: return L"ExposureTime"; case 33437: return L"FNumber"; case 34665: return L"ExifIFD";
    case 34850: return L"ExposureProgram"; case 34853: return L"GPSIFD"; case 34855: return L"ISO"; case 34864: return L"SensitivityType";
    case 36864: return L"ExifVersion"; case 36867: return L"DateTimeOriginal"; case 36868: return L"DateTimeDigitized";
    case 36880: return L"OffsetTime"; case 36881: return L"OffsetTimeOriginal"; case 37121: return L"ComponentsConfiguration";
    case 37377: return L"ShutterSpeedValue"; case 37378: return L"ApertureValue"; case 37379: return L"BrightnessValue";
    case 37380: return L"ExposureBias"; case 37381: return L"MaxApertureValue"; case 37383: return L"MeteringMode"; case 37384: return L"LightSource";
    case 37385: return L"Flash"; case 37386: return L"FocalLength"; case 37500: return L"MakerNote"; case 37510: return L"UserComment";
    case 37520: return L"SubSecTime"; case 37521: return L"SubSecTimeOriginal"; case 40960: return L"FlashpixVersion"; case 40961: return L"ColorSpace";
    case 40962: return L"PixelXDimension"; case 40963: return L"PixelYDimension"; case 40965: return L"InteropIFD"; case 41495: return L"SensingMethod";
    case 41728: return L"FileSource"; case 41729: return L"SceneType"; case 41985: return L"CustomRendered"; case 41986: return L"ExposureMode";
    case 41987: return L"WhiteBalance"; case 41988: return L"DigitalZoomRatio"; case 41989: return L"FocalLengthIn35mm";
    case 41990: return L"SceneCaptureType"; case 41992: return L"Contrast"; case 41993: return L"Saturation"; case 41994: return L"Sharpness";
    case 42016: return L"ImageUniqueID"; case 42033: return L"BodySerialNumber"; case 42034: return L"LensSpecification";
    case 42035: return L"LensMake"; case 42036: return L"LensModel";
    }
    return nullptr;
}

std::wstring MetaValue(const PROPVARIANT& v) {
    std::wstring s = AsString(v);
    if (!s.empty()) return s.size() > 200 ? s.substr(0, 200) + L"…" : s;
    if (v.vt == VT_BLOB || v.vt == (VT_VECTOR | VT_UI1)) {
        ULONG n = v.vt == VT_BLOB ? v.blob.cbSize : v.caub.cElems;
        return n ? Format(L"(%lu bytes)", n) : L"";
    }
    std::wstring out;
    for (size_t i = 0; i < 4; ++i) {
        double d;
        if (!AsDouble(v, d, i)) break;
        out += (out.empty() ? L"" : L", ") + Num(d, 4);
    }
    return out;
}

void DumpMeta(IWICMetadataQueryReader* q, const std::wstring& prefix, int depth, InfoSection& out) {
    if (!q || depth > 4 || out.rows.size() >= 80) return;
    ComPtr<IEnumString> en;
    if (FAILED(q->GetEnumerator(&en))) return;
    LPOLESTR name = nullptr;
    for (int guard = 0; guard < 1000 && out.rows.size() < 80 && en->Next(1, &name, nullptr) == S_OK; ++guard) {
        // Some codecs (Windows' AV1 / AVIF one) report S_OK with no name: skip those entries.
        if (!name) continue;
        std::wstring n = name;
        CoTaskMemFree(name);
        name = nullptr;
        Pv v;
        if (FAILED(q->GetMetadataByName(n.c_str(), &v.v))) continue;
        std::wstring path = prefix + n;
        if (v.v.vt == VT_UNKNOWN && v.v.punkVal) {
            ComPtr<IWICMetadataQueryReader> sub;
            if (SUCCEEDED(v.v.punkVal->QueryInterface(IID_PPV_ARGS(&sub)))) DumpMeta(sub.Get(), path, depth + 1, out);
            continue;
        }
        std::wstring val = MetaValue(v.v);
        if (val.empty()) continue;
        // A readable key: the kind of block + the tag ("EXIF Make", "XMP dc:creator", "GPS {ushort=2}").
        std::wstring lp = ToLower(path), kind = L"";
        // JFIF header fields and JPEG quantisation tables say nothing to a person: left out.
        if (lp.rfind(L"/app0", 0) == 0 || lp.find(L"/luminance") != std::wstring::npos || lp.find(L"/chrominance") != std::wstring::npos) continue;
        if (lp.find(L"/gps") != std::wstring::npos) kind = L"GPS";
        else if (lp.find(L"/xmp") != std::wstring::npos) kind = L"XMP";
        else if (lp.find(L"iptc") != std::wstring::npos) kind = L"IPTC";
        else if (lp.find(L"/ifd") != std::wstring::npos || lp.find(L"/exif") != std::wstring::npos) kind = L"EXIF";
        else if (lp.rfind(L"/com", 0) == 0) { kind = L"Comment"; n.clear(); }
        else if (lp.rfind(L"/text", 0) == 0 || lp.rfind(L"/itxt", 0) == 0 || lp.rfind(L"/ztxt", 0) == 0) kind = L"PNG text";
        std::wstring tag = n;
        unsigned id = 0;
        if (swscanf_s(n.c_str(), L"{ushort=%u}", &id) == 1 && kind == L"EXIF")
            if (const wchar_t* nm = ExifTagName(id)) tag = nm;
        out.rows.push_back({kind.empty() ? path : tag.empty() ? kind : kind + L" " + tag, val});
    }
}

} // namespace

InfoSection ReadImageHistogram(IWICImagingFactory* f, const std::wstring& path, UINT frameIndex) {
    InfoSection s{L"Histogram", {}, true};
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) return s;
    UINT count = 0;
    dec->GetFrameCount(&count);
    if (FAILED(dec->GetFrame(std::min(frameIndex, count ? count - 1 : 0), &fr))) return s;
    UINT w = 0, h = 0;
    fr->GetSize(&w, &h);
    if (!w || !h) return s;
    // At most 512 px on the long side (the scaler uses the codec's own fast downscale, e.g. JPEG's 1/8 DCT).
    double k = std::min(1.0, 512.0 / std::max(w, h));
    UINT sw = std::max(1u, UINT(w * k)), sh = std::max(1u, UINT(h * k));
    ComPtr<IWICBitmapScaler> sc;
    ComPtr<IWICFormatConverter> cv;
    if (FAILED(f->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(fr.Get(), sw, sh, WICBitmapInterpolationModeFant)) ||
        FAILED(f->CreateFormatConverter(&cv)) ||
        FAILED(cv->Initialize(sc.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return s;
    std::vector<BYTE> px(size_t(sw) * sh * 4);
    if (FAILED(cv->CopyPixels(nullptr, sw * 4, (UINT)px.size(), px.data()))) return s;
    int mn[4] = {255, 255, 255, 255}, mx[4] = {0, 0, 0, 0};
    double sum[4] = {}, lum = 0;
    size_t clipLo = 0, clipHi = 0, n = size_t(sw) * sh;
    for (size_t i = 0; i < n; ++i) {
        const BYTE* p = &px[i * 4];
        for (int c = 0; c < 4; ++c) { mn[c] = std::min<int>(mn[c], p[c]); mx[c] = std::max<int>(mx[c], p[c]); sum[c] += p[c]; }
        double y = 0.2126 * p[2] + 0.7152 * p[1] + 0.0722 * p[0];
        lum += y;
        if (y < 1) ++clipLo;
        if (y > 254) ++clipHi;
    }
    auto ch = [&](int c) { return Format(L"%d – %d, mean %.0f", mn[c], mx[c], sum[c] / n); };
    s.rows.push_back({L"Red", ch(2)});
    s.rows.push_back({L"Green", ch(1)});
    s.rows.push_back({L"Blue", ch(0)});
    if (mn[3] < 255) s.rows.push_back({L"Alpha", ch(3)});
    s.rows.push_back({L"Brightness", Format(L"mean %.0f of 255 (%.0f %%)", lum / n, lum / n / 2.55)});
    s.rows.push_back({L"Clipped", Format(L"%.1f %% black, %.1f %% white", 100.0 * clipLo / n, 100.0 * clipHi / n)});
    s.rows.push_back({L"Measured", Format(L"8-bit sRGB, %u × %u px sample", sw, sh)});
    return s;
}

void ReadImageInfo(IWICImagingFactory* f, const std::wstring& path, const std::wstring& label, UINT frameIndex,
                   std::vector<InfoSection>& out) {
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) return;
    UINT count = 0;
    dec->GetFrameCount(&count);
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame(std::min(frameIndex, count ? count - 1 : 0), &fr))) return;
    ComPtr<IWICMetadataQueryReader> q;
    fr->GetMetadataQueryReader(&q);
    Meta m(q.Get());
    Pv v;

    // ---- Image
    InfoSection img{L"Image", {}};
    UINT w = 0, h = 0;
    fr->GetSize(&w, &h);
    UINT orient = 1;
    if ((m.Tag(0, 274, v) || m.Policy(L"System.Photo.Orientation", v))) {
        double d;
        if (AsDouble(v.v, d) && d >= 1 && d <= 8) orient = (UINT)d;
    }
    UINT ow = orient >= 5 ? h : w, oh = orient >= 5 ? w : h;
    img.rows.push_back({L"Dimensions", Format(L"%u × %u px", ow, oh)});
    double mp = (double)w * h / 1e6;
    if (mp >= 0.1) img.rows.push_back({L"Megapixels", Num(mp, 1) + L" MP"});
    img.rows.push_back({L"Format", label});
    WICPixelFormatGUID pf{};
    fr->GetPixelFormat(&pf);
    ComPtr<IWICComponentInfo> ci;
    ComPtr<IWICPixelFormatInfo2> pi;
    if (SUCCEEDED(f->CreateComponentInfo(pf, &ci)) && SUCCEEDED(ci.As(&pi))) {
        UINT bpp = 0, ch = 0;
        BOOL alpha = FALSE;
        pi->GetBitsPerPixel(&bpp);
        pi->GetChannelCount(&ch);
        pi->SupportsTransparency(&alpha);
        bool indexed = pf == GUID_WICPixelFormat1bppIndexed || pf == GUID_WICPixelFormat2bppIndexed ||
                       pf == GUID_WICPixelFormat4bppIndexed || pf == GUID_WICPixelFormat8bppIndexed;
        if (indexed) img.rows.push_back({L"Bit depth", Format(L"%u-bit indexed (palette)", bpp)});
        else if (ch) {
            bool fl = pf == GUID_WICPixelFormat128bppRGBAFloat || pf == GUID_WICPixelFormat64bppRGBAHalf ||
                      pf == GUID_WICPixelFormat96bppRGBFloat || pf == GUID_WICPixelFormat128bppRGBFloat ||
                      pf == GUID_WICPixelFormat32bppGrayFloat || pf == GUID_WICPixelFormat16bppGrayHalf ||
                      pf == GUID_WICPixelFormat48bppRGBHalf || pf == GUID_WICPixelFormat64bppRGBHalf;
            img.rows.push_back({L"Bit depth", Format(L"%u bits per channel%s · %u channels (%u bpp)", bpp / ch, fl ? L" float" : L"", ch, bpp)});
        }
        img.rows.push_back({L"Alpha channel", alpha ? L"Yes" : L"No"});
    }
    double dx = 0, dy = 0;
    if (SUCCEEDED(fr->GetResolution(&dx, &dy)) && dx > 1 && dy > 1)
        img.rows.push_back({L"Resolution", std::fabs(dx - dy) < 0.01 ? Num(dx, 1) + L" dpi" : Num(dx, 1) + L" × " + Num(dy, 1) + L" dpi"});
    if (count > 1) img.rows.push_back({label == L"GIF" || label == L"WebP" || label == L"APNG" || label == L"PNG" ? L"Frames" : L"Pages", Format(L"%u", count)});
    if (orient > 1) {
        static const wchar_t* names[] = {L"", L"", L"Mirrored", L"Rotated 180°", L"Flipped vertically", L"Mirrored, rotated 270°",
                                         L"Rotated 90° clockwise", L"Mirrored, rotated 90°", L"Rotated 90° counter-clockwise"};
        img.rows.push_back({L"Orientation", Format(L"%s (EXIF %u)", names[orient], orient)});
    }
    out.push_back(std::move(img));

    // ---- Camera
    InfoSection cam{L"Camera", {}};
    auto str = [&](int ifd, unsigned tag, const wchar_t* policy) -> std::wstring {
        if (m.Tag(ifd, tag, v)) { std::wstring s = AsString(v.v); if (!s.empty()) return s; }
        if (policy && m.Policy(policy, v)) return AsString(v.v);
        return L"";
    };
    auto num = [&](int ifd, unsigned tag, const wchar_t* policy, double& d) -> bool {
        if (m.Tag(ifd, tag, v) && AsDouble(v.v, d)) return true;
        return policy && m.Policy(policy, v) && AsDouble(v.v, d);
    };
    std::wstring make = str(0, 271, L"System.Photo.CameraManufacturer"), model = str(0, 272, L"System.Photo.CameraModel");
    if (!make.empty()) cam.rows.push_back({L"Make", make});
    if (!model.empty()) cam.rows.push_back({L"Model", model});
    std::wstring lens = str(1, 42036, L"System.Photo.LensModel"), lensMake = str(1, 42035, L"System.Photo.LensManufacturer");
    if (!lens.empty()) cam.rows.push_back({L"Lens", lensMake.empty() || lens.find(lensMake) == 0 ? lens : lensMake + L" " + lens});
    double d = 0;
    if (num(1, 33434, L"System.Photo.ExposureTime", d) && d > 0)
        cam.rows.push_back({L"Exposure time", d < 0.5 ? Format(L"1/%.0f s", 1.0 / d) : Num(d, 1) + L" s"});
    if (num(1, 33437, L"System.Photo.FNumber", d) && d > 0) cam.rows.push_back({L"Aperture", L"f/" + Num(d, 1)});
    if (num(1, 34855, L"System.Photo.ISOSpeed", d) && d > 0) cam.rows.push_back({L"ISO", Format(L"%.0f", d)});
    if (num(1, 37386, L"System.Photo.FocalLength", d) && d > 0) {
        std::wstring fl = Num(d, 1) + L" mm";
        double e = 0;
        if (num(1, 41989, L"System.Photo.FocalLengthInFilm", e) && e > 0 && std::fabs(e - d) > 0.5) fl += Format(L" (%.0f mm in 35 mm)", e);
        cam.rows.push_back({L"Focal length", fl});
    }
    if (num(1, 37385, L"System.Photo.Flash", d)) {
        int fv = (int)d;
        std::wstring s = (fv & 1) ? L"Fired" : L"Did not fire";
        int mode = (fv >> 3) & 3;
        if (mode == 3) s += L", auto";
        else if (mode == 1) s += L", forced";
        else if (mode == 2) s += L", off";
        if (fv & 0x40) s += L", red-eye reduction";
        if (fv & 0x20) s = L"No flash";
        cam.rows.push_back({L"Flash", s});
    }
    if (num(1, 34850, L"System.Photo.ExposureProgram", d)) {
        static const wchar_t* prog[] = {L"Not defined", L"Manual", L"Program", L"Aperture priority", L"Shutter priority",
                                        L"Creative", L"Action", L"Portrait", L"Landscape"};
        int p = (int)d;
        if (p > 0 && p <= 8) cam.rows.push_back({L"Exposure program", prog[p]});
    }
    if (num(1, 37380, L"System.Photo.ExposureBias", d)) cam.rows.push_back({L"Exposure bias", std::fabs(d) < 0.005 ? L"0 EV" : Format(L"%+.1f EV", d)});
    if (num(1, 37383, L"System.Photo.MeteringMode", d)) {
        static const wchar_t* mm[] = {L"Unknown", L"Average", L"Center-weighted", L"Spot", L"Multi-spot", L"Pattern", L"Partial"};
        int k = (int)d;
        if (k >= 1 && k <= 6) cam.rows.push_back({L"Metering", mm[k]});
    }
    if (num(1, 41987, L"System.Photo.WhiteBalance", d)) cam.rows.push_back({L"White balance", (int)d == 1 ? L"Manual" : L"Auto"});
    if (m.Tag(1, 36867, v) || m.Tag(0, 306, v) || m.Policy(L"System.Photo.DateTaken", v)) {
        std::wstring s = ExifDate(v.v);
        if (!s.empty()) cam.rows.push_back({L"Date taken", s});
    }
    std::wstring sw = str(0, 305, L"System.ApplicationName");
    if (!sw.empty()) cam.rows.push_back({L"Software", sw});
    std::wstring author = str(0, 315, L"System.Author");
    if (!author.empty()) cam.rows.push_back({L"Author", author});
    std::wstring copy = str(0, 33432, L"System.Copyright");
    if (!copy.empty()) cam.rows.push_back({L"Copyright", copy});
    if (!cam.rows.empty()) out.push_back(std::move(cam));

    // ---- Location
    auto coord = [&](unsigned refTag, unsigned tag, const wchar_t* refPolicy, const wchar_t* policy, double& res) -> bool {
        Pv c;
        bool got = m.Tag(2, tag, c) || m.Policy(policy, c);
        if (!got) return false;
        double a = 0, b = 0, s = 0;
        if (!AsDouble(c.v, a, 0)) return false;
        AsDouble(c.v, b, 1);
        AsDouble(c.v, s, 2);
        res = a + b / 60 + s / 3600;
        std::wstring ref = (m.Tag(2, refTag, v) || m.Policy(refPolicy, v)) ? AsString(v.v) : L"";
        if (!ref.empty() && (ref[0] == L'S' || ref[0] == L'W')) res = -res;
        return true;
    };
    double lat = 0, lon = 0;
    if (coord(1, 2, L"System.GPS.LatitudeRef", L"System.GPS.Latitude", lat) && coord(3, 4, L"System.GPS.LongitudeRef", L"System.GPS.Longitude", lon) &&
        std::fabs(lat) <= 90 && std::fabs(lon) <= 180 && !(lat == 0 && lon == 0)) {
        InfoSection loc{L"Location", {}};
        loc.rows.push_back({L"Latitude", Dms(lat, L'N', L'S')});
        loc.rows.push_back({L"Longitude", Dms(lon, L'E', L'W')});
        if (m.Tag(2, 6, v) || m.Policy(L"System.GPS.Altitude", v)) {
            double alt = 0;
            if (AsDouble(v.v, alt)) {
                Pv r;
                double below = 0;
                if ((m.Tag(2, 5, r) || m.Policy(L"System.GPS.AltitudeRef", r)) && AsDouble(r.v, below) && below == 1) alt = -alt;
                loc.rows.push_back({L"Altitude", Num(alt, 1) + L" m"});
            }
        }
        std::wstring ll = Format(L"%.6f, %.6f", lat, lon);
        std::wstring url = Format(L"https://www.openstreetmap.org/?mlat=%.6f&mlon=%.6f#map=16/%.6f/%.6f", lat, lon, lat, lon);
        loc.rows.push_back({L"Coordinates", ll, true, url});
        loc.rows.push_back({L"Map", L"Open in OpenStreetMap", false, url});
        out.push_back(std::move(loc));
    }

    // ---- Color
    InfoSection col{L"Colour", {}};
    UINT n = 0;
    if (SUCCEEDED(fr->GetColorContexts(0, nullptr, &n)) && n > 0 && n <= 8) {
        std::vector<ComPtr<IWICColorContext>> cc(n);
        std::vector<IWICColorContext*> raw(n);
        bool ok = true;
        for (UINT i = 0; i < n && ok; ++i) { ok = SUCCEEDED(f->CreateColorContext(&cc[i])); raw[i] = cc[i].Get(); }
        if (ok && SUCCEEDED(fr->GetColorContexts(n, raw.data(), &n))) {
            for (UINT i = 0; i < n; ++i) {
                WICColorContextType t;
                if (FAILED(raw[i]->GetType(&t))) continue;
                if (t == WICColorContextExifColorSpace) {
                    UINT cs = 0;
                    raw[i]->GetExifColorSpace(&cs);
                    col.rows.push_back({L"Colour space", cs == 1 ? L"sRGB" : cs == 2 ? L"Adobe RGB" : L"Uncalibrated"});
                    continue;
                }
                UINT sz = 0;
                if (FAILED(raw[i]->GetProfileBytes(0, nullptr, &sz)) || sz < 132 || sz > (16u << 20)) continue;
                std::vector<BYTE> b(sz);
                if (FAILED(raw[i]->GetProfileBytes(sz, b.data(), &sz))) continue;
                std::wstring desc = IccDescription(b);
                col.rows.push_back({L"ICC profile", desc.empty() ? L"(unnamed)" : desc});
                col.rows.push_back({L"Profile colour space", IccSpace(b)});
                col.rows.push_back({L"Profile version", Format(L"%u.%u", b[8], b[9] >> 4)});
                col.rows.push_back({L"Profile size", FormatSize(sz)});
            }
        }
    }
    if (col.rows.empty() && (m.Tag(1, 40961, v) || m.Policy(L"System.Image.ColorSpace", v))) {
        double cs = 0;
        if (AsDouble(v.v, cs)) col.rows.push_back({L"Colour space", cs == 1 ? L"sRGB (EXIF)" : L"Uncalibrated (EXIF)"});
    }
    if (col.rows.empty()) col.rows.push_back({L"Colour profile", L"None embedded (shown as sRGB)"});
    out.push_back(std::move(col));

    // ---- 2.2 advanced: decoder, pixel format, orientation, embedded thumbnail; then every metadata item
    InfoSection det{L"Image details", {}, true};
    auto friendly = [&](IWICComponentInfo* c) -> std::wstring {
        UINT n = 0;
        if (!c || FAILED(c->GetFriendlyName(0, nullptr, &n)) || !n) return L"";
        std::wstring s(n, L'\0');
        c->GetFriendlyName(n, s.data(), &n);
        while (!s.empty() && s.back() == 0) s.pop_back();
        return s;
    };
    ComPtr<IWICBitmapDecoderInfo> di;
    if (SUCCEEDED(dec->GetDecoderInfo(&di))) {
        std::wstring dn = friendly(di.Get());
        if (!dn.empty()) det.rows.push_back({L"Decoder", dn});
    }
    if (ci) {
        std::wstring pn = friendly(ci.Get());
        if (!pn.empty()) det.rows.push_back({L"Pixel format", pn});
    }
    static const wchar_t* onames[] = {L"", L"Normal", L"Mirrored", L"Rotated 180°", L"Flipped vertically", L"Mirrored, rotated 270°",
                                      L"Rotated 90° clockwise", L"Mirrored, rotated 90°", L"Rotated 90° counter-clockwise"};
    det.rows.push_back({L"Orientation", Format(L"%s (EXIF %u)", onames[orient], orient)});
    if (dx > 1 && dy > 1) det.rows.push_back({L"Stored resolution", Num(dx, 2) + L" × " + Num(dy, 2) + L" dpi"});
    else det.rows.push_back({L"Stored resolution", L"Not set (shown at 96 dpi)"});
    ComPtr<IWICBitmapSource> th;
    UINT tw = 0, tht = 0;
    if (SUCCEEDED(fr->GetThumbnail(&th)) && th && SUCCEEDED(th->GetSize(&tw, &tht)))
        det.rows.push_back({L"Embedded thumbnail", Format(L"%u × %u px", tw, tht)});
    else det.rows.push_back({L"Embedded thumbnail", L"None"});
    if (count > 1) det.rows.push_back({L"Frames in the file", Format(L"%u", count)});
    out.push_back(std::move(det));
    InfoSection md{L"Metadata", {}, true};
    DumpMeta(q.Get(), L"", 0, md);
    if (md.rows.size() >= 80) md.rows.push_back({L"…", L"(the first 80 items)"});
    if (!md.rows.empty()) out.push_back(std::move(md));
}

} // namespace glimpse::img
