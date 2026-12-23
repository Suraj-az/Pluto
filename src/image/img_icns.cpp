// Pluto image module - Mac icons (.icns): one file with the same icon in many sizes. Newer ones are PNG, older ones packed colours with a
// separate mask. JPEG 2000 entries (Mac OS X 10.5 to 10.6) are listed, not shown: Windows has no reader for them.
#include "image/img_common.h"
#include "files/fil_picture.h"
#include <shlwapi.h>
#include <algorithm>
#include <cstring>

namespace glimpse::img {
namespace {

using fil::Be32;

struct Kind { const char* id; UINT side; const char* mask; };   // mask: colours only, the mask is an entry of its own
constexpr Kind kKinds[] = {
    {"is32", 16, "s8mk"}, {"il32", 32, "l8mk"}, {"ih32", 48, "h8mk"}, {"it32", 128, "t8mk"}, {"icp4", 16, "s8mk"}, {"icp5", 32, "l8mk"},
    {"icp6", 64, nullptr}, {"ic04", 16, nullptr}, {"ic05", 32, nullptr}, {"icsb", 18, nullptr}, {"icsB", 36, nullptr}, {"sb24", 24, nullptr}, {"SB24", 48, nullptr},
    {"ic07", 128, nullptr}, {"ic08", 256, nullptr}, {"ic09", 512, nullptr}, {"ic10", 1024, nullptr},
    {"ic11", 32, nullptr}, {"ic12", 64, nullptr}, {"ic13", 256, nullptr}, {"ic14", 512, nullptr},
};
enum class How { Png, Jp2, Argb, Rgb };
struct Entry { const Kind* kind; const uint8_t* data; size_t size; How how; UINT side; };

// Each colour on its own: a count, then that many bytes, or one byte to repeat.
bool Unpack(const uint8_t* p, size_t n, size_t planes, size_t each, std::vector<uint8_t>& out) {
    out.assign(planes * each, 0);
    size_t at = 0, to = 0;
    while (at < n && to < out.size()) {
        const uint8_t c = p[at++];
        if (c < 128) {
            const size_t k = std::min<size_t>(size_t(c) + 1, out.size() - to);
            if (k > n - at) return false;
            memcpy(&out[to], p + at, k);
            at += k; to += k;
        } else {
            if (at >= n) return false;
            const size_t k = std::min<size_t>(size_t(c) - 125, out.size() - to);
            memset(&out[to], p[at++], k);
            to += k;
        }
    }
    return to == out.size();
}

ComPtr<IWICBitmap> Pixels(IWICImagingFactory* f, UINT side, const uint8_t* a, const uint8_t* rgb) {
    const size_t n = size_t(side) * side;
    std::vector<uint32_t> px(n);
    for (size_t i = 0; i < n; ++i) {
        const uint32_t al = a ? a[i] : 255;
        auto c = [&](size_t plane) { return (rgb[plane * n + i] * al + 127) / 255; };
        px[i] = al << 24 | c(0) << 16 | c(1) << 8 | c(2);
    }
    ComPtr<IWICBitmap> b;
    f->CreateBitmapFromMemory(side, side, GUID_WICPixelFormat32bppPBGRA, side * 4, UINT(n * 4), reinterpret_cast<BYTE*>(px.data()), &b);
    return b;
}

} // namespace

bool ReadIcns(IWICImagingFactory* f, const std::wstring& path, UINT want, Icon& out) {
    std::vector<uint8_t> file;
    if (!ReadWholeFile(path, file, 256u << 20) || file.size() < 16 || memcmp(file.data(), "icns", 4)) return false;
    const size_t end = std::min<size_t>(file.size(), Be32(&file[4]));
    std::vector<Entry> all;
    std::vector<std::pair<const char*, std::pair<const uint8_t*, size_t>>> masks;
    for (size_t at = 8, i = 0; at + 8 <= end && i < 256; ++i) {
        const uint8_t* e = &file[at];
        const size_t n = Be32(e + 4);
        if (n < 8 || n > end - at) break;
        const uint8_t* d = e + 8;
        const size_t len = n - 8;
        for (auto& k : kKinds) {
            if (k.mask && !memcmp(e, k.mask, 4) && len >= size_t(k.side) * k.side) masks.push_back({k.mask, {d, len}});
            if (memcmp(e, k.id, 4) || len < 8) continue;
            Entry x{&k, d, len, How::Rgb, k.side};
            if (!memcmp(d, "\x89PNG", 4)) x.how = How::Png;
            else if (!memcmp(d, "\0\0\0\x0cjP  ", 8) || !memcmp(d, "\xff\x4f\xff\x51", 4)) x.how = How::Jp2;
            else if (!memcmp(d, "ARGB", 4)) x.how = How::Argb;
            else if (!k.mask) continue;
            if (x.how == How::Png && len > 24) x.side = std::clamp(Be32(d + 16), 1u, 4096u);   // some tools store other sizes than the name says
            all.push_back(x);
        }
        at += n;
    }
    auto open = [&](const Entry& x) -> ComPtr<IWICBitmap> {
        ComPtr<IWICBitmap> b;
        const size_t n = size_t(x.side) * x.side;
        std::vector<uint8_t> v;
        if (x.how == How::Png) {
            ComPtr<IStream> st;
            st.Attach(SHCreateMemStream(x.data, UINT(x.size)));
            ComPtr<IWICBitmapDecoder> dec;
            ComPtr<IWICBitmapFrameDecode> fr;
            UINT w = 0, h = 0;
            std::vector<uint32_t> px;
            if (st && SUCCEEDED(f->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr)) &&
                SUCCEEDED(CopyToPbgra(f, fr.Get(), w, h, px, 4096 * 4096)))
                f->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, w * 4, UINT(px.size() * 4), reinterpret_cast<BYTE*>(px.data()), &b);
        } else if (x.how == How::Argb) {
            if (Unpack(x.data + 4, x.size - 4, 4, n, v)) b = Pixels(f, x.side, v.data(), v.data() + n);
        } else if (x.how == How::Rgb) {
            const uint8_t* a = nullptr;
            for (auto& m : masks) if (!strcmp(m.first, x.kind->mask)) a = m.second.first;
            const size_t skip = !memcmp(x.kind->id, "it32", 4) ? 4 : 0;   // four empty bytes first
            if (x.size == n * 4 || x.size == n * 4 + skip) {   // not packed: 0RGB
                v.resize(n * 3);
                for (size_t i = 0; i < n; ++i) for (size_t c = 0; c < 3; ++c) v[c * n + i] = x.data[x.size - n * 4 + i * 4 + 1 + c];
                b = Pixels(f, x.side, a, v.data());
            } else if (Unpack(x.data + skip, x.size - skip, 3, n, v)) b = Pixels(f, x.side, a, v.data());
        }
        return b;
    };
    std::stable_sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return a.side > b.side; });
    static const wchar_t* names[] = {L"PNG", L"JPEG 2000, not shown", L"packed colours", L"packed colours"};
    for (auto& x : all) out.sizes.push_back({Format(L"%u × %u", x.side, x.side), Format(L"%s, %s", names[int(x.how)], FormatSize(x.size).c_str())});
    std::erase_if(all, [](const Entry& x) { return x.how == How::Jp2; });
    const auto less = std::find_if(all.begin(), all.end(), [&](const Entry& x) { return x.side < want; });
    std::reverse(all.begin(), less);   // the smallest that fills it, larger ones, then what is left
    for (auto& x : all) if ((out.bmp = open(x))) break;
    return out.bmp != nullptr;
}

} // namespace glimpse::img
