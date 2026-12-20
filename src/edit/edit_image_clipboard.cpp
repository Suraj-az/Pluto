// Pluto Quick Edit. Clipboard access, WIC decoding and full-fidelity rendering all run on a job thread.
// Never use the shell's file drag source, an input hook or a real clipboard in scripted editor tests.
#include "edit/edit_image.h"
#include "edit/edit_save.h"
#include <shellapi.h>
#include <algorithm>
#include <mutex>

namespace glimpse::edit::img {
namespace {
constexpr size_t kMaxPacked = 32u << 20;
struct Block {
    HGLOBAL data = nullptr;
    Block() = default;
    Block(const Block&) = delete;
    ~Block() { if (data) GlobalFree(data); }
    bool Publish(UINT fmt) {
        if (!SetClipboardData(fmt, data)) return false;
        data = nullptr;
        return true;
    }
};
struct Lock {
    HGLOBAL block;
    BYTE* bytes;
    explicit Lock(HGLOBAL h) : block(h), bytes(static_cast<BYTE*>(GlobalLock(h))) {}
    ~Lock() { if (bytes) GlobalUnlock(block); }
};
struct Clipboard {
    bool open;
    explicit Clipboard(HWND owner) : open(OpenClipboard(owner) != FALSE) {}
    ~Clipboard() { if (open) CloseClipboard(); }
};
bool Flag(const wchar_t* name) { return GetEnvironmentVariableW(name, nullptr, 0) > 0; }
bool Isolated() { return TestMode() || Flag(L"PLUTO_TEST_CLIPBOARD"); }
struct TestData {
    std::mutex mutex;
    std::vector<BYTE> png, dib;
};
TestData& PrivateClipboard() { static TestData data; return data; }

bool ReadClipboard(HWND owner, std::vector<BYTE>& data, bool& bitmap, std::wstring& path, std::wstring& err) {
    err = L"Copy a PNG or Windows bitmap first";
    if (Isolated()) {
        auto& clip = PrivateClipboard();
        std::lock_guard guard(clip.mutex);
        bitmap = Flag(L"PLUTO_TEST_IMAGE_DIB");
        const auto& bytes = bitmap ? clip.dib : clip.png;
        if (bytes.empty() || bytes.size() > kMaxPacked) return false;
        data = bytes;
        return true;
    }
    Clipboard clip(owner);
    if (!clip.open) { err = L"Clipboard busy. Try again."; return false; }
    UINT png = RegisterClipboardFormatW(L"PNG");
    UINT fmt = png && IsClipboardFormatAvailable(png) ? png :
               IsClipboardFormatAvailable(CF_DIBV5) ? CF_DIBV5 : CF_DIB;
    if (fmt == CF_DIB && !IsClipboardFormatAvailable(CF_DIB) && IsClipboardFormatAvailable(CF_HDROP)) {
        HDROP files = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        if (!files || DragQueryFileW(files, 0xffffffff, nullptr, 0) != 1) {
            err = L"Copy one still image at a time"; return false;
        }
        UINT n = DragQueryFileW(files, 0, nullptr, 0);
        if (!n || n > 32767) return false;
        std::wstring file(n+1, L'\0');
        if (DragQueryFileW(files, 0, file.data(), n+1) != n) return false;
        file.resize(n);
        // Only local drive paths from Explorer. Do not follow remote clipboard paths.
        if (n < 4 || !iswalpha(file[0]) || file[1] != L':' || file[2] != L'\\') return false;
        path = std::move(file);
        return true; // the clipboard owns the HDROP
    }
    HGLOBAL h = GetClipboardData(fmt);
    if (!h) return false;
    SIZE_T n = GlobalSize(h);
    if (!n || n > kMaxPacked) { err = L"Clipboard artwork must be under 32 MiB"; return false; }
    Lock locked(h);
    if (!locked.bytes) return false;
    data.assign(locked.bytes, locked.bytes + n);
    bitmap = fmt != png;
    return true;
}
bool Allocate(Artwork& art, UINT w, UINT h, size_t budget, std::wstring& err) {
    if (!w || !h || w > 4096 || h > 4096 || uint64_t(w)*h > 4194304) {
        err = L"Artwork limit is 4 MP and 4,096 pixels per side. Resize it first.";
        return false;
    }
    if (size_t(w)*h*4 > budget) { err = L"Artwork and undo history have reached the 32 MiB limit"; return false; }
    art.w = w; art.h = h;
    art.pixels.resize(size_t(w)*h*4);
    return true;
}
// Accept explicit BGRA masks and ordinary 24/32-bit BI_RGB. Legacy BI_RGB's
// padding byte is undefined. Only an explicit alpha mask opts into transparency.
bool DecodeDib(const std::vector<BYTE>& data, Artwork& art, size_t budget, Job& job, std::wstring& err) {
    err = L"Unsupported bitmap. Copy a PNG instead.";
    if (data.size() < sizeof(BITMAPINFOHEADER)) return false;
    BITMAPV5HEADER info{};
    memcpy(&info, data.data(), std::min(sizeof(info), data.size()));
    UINT header = info.bV5Size;
    if ((header != 40 && header != 108 && header != 124) || header > data.size() || info.bV5Planes != 1 ||
        info.bV5Width < 1 || !info.bV5Height || info.bV5Height == LONG_MIN || info.bV5ClrUsed != 0 ||
        (header == 124 && info.bV5ProfileSize)) return false;
    UINT bpp = info.bV5BitCount;
    bool alpha = false;
    if (info.bV5Compression == BI_BITFIELDS) {
        if (header < 108 || bpp != 32 || info.bV5BlueMask != 0xff || info.bV5GreenMask != 0xff00 ||
            info.bV5RedMask != 0xff0000 || (info.bV5AlphaMask && info.bV5AlphaMask != 0xff000000)) return false;
        alpha = info.bV5AlphaMask != 0;
    } else if (info.bV5Compression != BI_RGB || (bpp != 24 && bpp != 32)) return false;
    UINT w = info.bV5Width, h = UINT(std::abs(info.bV5Height));
    if (!Allocate(art, w, h, budget, err)) return false;
    UINT stride = ((w * bpp + 31) / 32) * 4;
    if (size_t(stride)*h > data.size() - header) return false;
    for (UINT y = 0; y < h; ++y) {
        if (job.Cancelled()) return false;
        auto p = data.data() + header + (info.bV5Height < 0 ? y : h - 1 - y) * stride;
        auto dst = art.pixels.data() + y*w*4;
        for (UINT x = 0; x < w; ++x, p += bpp/8, dst += 4) {
            dst[3] = alpha ? p[3] : 255;
            for (int i = 0; i < 3; ++i) dst[i] = BYTE((p[i] * dst[3] + 127) / 255);
        }
    }
    return true;
}
} // namespace

bool ReadArtwork(IWICImagingFactory* f, HWND owner, const std::wstring& dropped, size_t budget,
                 Artwork& art, Job& job, std::wstring& err) {
    std::wstring path = dropped;
    std::vector<BYTE> bytes;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    bool bitmap = false;
    if (path.empty()) {
        if (!ReadClipboard(owner, bytes, bitmap, path, err)) return false;
        if (bitmap) return DecodeDib(bytes, art, budget, job, err);
    }
    err = L"Use a single still PNG, JPEG, BMP, TIFF or WebP supported by Windows";
    if (!path.empty()) {
        auto rev = ReadEditFileRevision(path);
        if (!rev.Valid() || rev.size <= 0) return false;
        if (rev.size > kMaxPacked) { err = L"Artwork files must be under 32 MiB"; return false; }
        if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) return false;
    } else {
        if (FAILED(f->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(bytes.data(), DWORD(bytes.size()))) ||
            FAILED(f->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) return false;
    }
    GUID type{};
    UINT frames = 0, w = 0, h = 0;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetContainerFormat(&type)) ||
        (type != GUID_ContainerFormatPng && type != GUID_ContainerFormatJpeg && type != GUID_ContainerFormatBmp &&
         type != GUID_ContainerFormatTiff && type != GUID_ContainerFormatWebp) ||
        FAILED(decoder->GetFrameCount(&frames)) || frames != 1 || FAILED(decoder->GetFrame(0, &frame)) ||
        FAILED(frame->GetSize(&w, &h)) || job.Cancelled()) return false;
    if (!Allocate(art, w, h, budget, err)) return false;
    ComPtr<IWICBitmapSource> pixels;
    if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, frame.Get(), &pixels))) return false;
    UINT orientation = 1;
    ComPtr<IWICMetadataQueryReader> reader;
    if (SUCCEEDED(frame->GetMetadataQueryReader(&reader))) {
        PROPVARIANT v{};
        if (SUCCEEDED(reader->GetMetadataByName(L"System.Photo.Orientation", &v))) {
            if (v.vt == VT_UI2) orientation = v.uiVal;
            if (v.vt == VT_UI4) orientation = v.ulVal;
        }
        PropVariantClear(&v);
    }
    if (orientation < 1 || orientation > 8) orientation = 1;
    SourceInfo src{};
    src.rawW = w; src.rawH = h; src.orient = orientation;
    auto transform = OrientMatrix(src);
    if (orientation >= 5) std::swap(art.w, art.h);
    std::vector<BYTE> strip(w*4*32);
    for (UINT y = 0; y < h; y += 32) {
        if (job.Cancelled()) return false;
        UINT n = std::min(32u, h-y);
        WICRect r{0, int(y), int(w), int(n)};
        BYTE* dst = orientation == 1 ? art.pixels.data() + y*w*4 : strip.data();
        if (FAILED(pixels->CopyPixels(&r, w*4, w*4*n, dst))) return false;
        if (orientation != 1) for (UINT j = 0; j < n; ++j) for (UINT x = 0; x < w; ++x) {
            auto pt = Apply(transform, {x+.5f, y+j+.5f});
            memcpy(art.pixels.data() + (UINT(pt.y)*art.w + UINT(pt.x))*4, dst + (j*w + x)*4, 4);
        }
    }
    return !job.Cancelled();
}

bool CopyFinishedImage(IWICImagingFactory* f, HWND owner, DWORD sequence, SaveJob& job, Job& progress, std::wstring& err) {
    auto size = OutSize(job.src, job.st.g);
    UINT w = size.width, h = size.height;
    if (!w || !h || w > 8192 || h > 8192 || uint64_t(w)*h > 12582912 ||
        uint64_t(job.src.rawW)*job.src.rawH > 33554432) {
        err = L"Copy supports 12 MP output, 8,192 px per side and 32 MP sources. Save a copy instead.";
        return false;
    }
    auto rev = ReadEditFileRevision(job.srcPath);
    ComPtr<IStream> memory;
    err = L"Couldn't prepare the clipboard image";
    if (!rev.Valid() || FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &memory))) return false;
    job.pngStream = memory.Get();
    job.keepMetadata = false;
    bool ok = SaveFullResolution(f, job, progress, err);
    job.pngStream = nullptr;
    if (!ok || progress.Cancelled()) return false;
    if (!rev.Matches(ReadEditFileRevision(job.srcPath))) {
        err = L"The original changed during copying. Reopen it first."; return false;
    }
    // Decode the rendered PNG for DIBV5, so WIC unpremultiplies only once and both formats agree exactly.
    STATSTG stat{};
    HGLOBAL rendered{};
    if (FAILED(memory->Stat(&stat, STATFLAG_NONAME)) || !stat.cbSize.QuadPart || stat.cbSize.QuadPart > (64u << 20) ||
        FAILED(GetHGlobalFromStream(memory.Get(), &rendered))) return false;
    size_t n = size_t(stat.cbSize.QuadPart);
    Block dib, png;
    UINT length = w*h*4;
    size_t dibSize = sizeof(BITMAPV5HEADER) + length;
    dib.data = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, dibSize);
    if (!dib.data) return false;
    {
        Lock dst(dib.data);
        if (!dst.bytes) return false;
        auto& head = *reinterpret_cast<BITMAPV5HEADER*>(dst.bytes);
        head.bV5Size = sizeof(head);
        head.bV5Width = w;
        head.bV5Height = -LONG(h);
        head.bV5Planes = 1;
        head.bV5BitCount = 32;
        head.bV5Compression = BI_BITFIELDS;
        head.bV5SizeImage = length;
        head.bV5RedMask = 0xff0000;
        head.bV5GreenMask = 0xff00;
        head.bV5BlueMask = 0xff;
        head.bV5AlphaMask = 0xff000000;
        head.bV5CSType = LCS_sRGB;
        head.bV5Intent = LCS_GM_IMAGES;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICBitmapSource> pixels;
        if (FAILED(memory->Seek({}, STREAM_SEEK_SET, nullptr)) ||
            FAILED(f->CreateDecoderFromStream(memory.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
            FAILED(decoder->GetFrame(0, &frame)) ||
            FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &pixels)) ||
            FAILED(pixels->CopyPixels(nullptr, w*4, length, dst.bytes + sizeof(head)))) return false;
    }
    if (progress.Cancelled()) return false;
    png.data = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, n);
    if (!png.data) return false;
    {
        Lock from(rendered), to(png.data);
        if (!from.bytes || !to.bytes || GlobalSize(rendered) < n) return false;
        memcpy(to.bytes, from.bytes, n);
    }
    memory.Reset();
    if (!progress.BeginCommit()) return false;
    err = L"Clipboard busy. Try again.";
    if (Isolated()) {
        if (Flag(L"PLUTO_TEST_CLIPBOARD_FAIL")) return false;
        Lock a(png.data), b(dib.data);
        if (!a.bytes || !b.bytes) return false;
        std::vector<BYTE> encoded(a.bytes, a.bytes+n), raw(b.bytes, b.bytes+dibSize);
        if (TestMode() && Flag(L"PLUTO_TEST_IMAGE_DUMP")) {
            // Only create fresh evidence files under the isolated test working directory.
            auto dump = [](const wchar_t* file, const std::vector<BYTE>& bytes) {
                HANDLE h = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) return;
                DWORD wrote = 0;
                WriteFile(h, bytes.data(), DWORD(bytes.size()), &wrote, nullptr);
                CloseHandle(h);
            };
            dump(L"clipboard.png", encoded);
            dump(L"clipboard.dib", raw);
        }
        auto& clip = PrivateClipboard();
        std::lock_guard guard(clip.mutex);
        clip.png.swap(encoded);
        clip.dib.swap(raw);
        return true;
    }
    UINT format = RegisterClipboardFormatW(L"PNG");
    if (!format) return false;
    Clipboard clip(owner);
    if (!clip.open) return false;
    if (sequence && sequence != GetClipboardSequenceNumber()) {
        err = L"The clipboard changed while copying. Your newer copy was kept."; return false;
    }
    if (!EmptyClipboard()) return false;
    // Windows takes ownership of each block only on successful publication.
    bool published = png.Publish(format);
    bool fallback = dib.Publish(CF_DIBV5);
    if (!published || !fallback) {
        err = published || fallback ? L"Only one clipboard format was available. Try copying again."
                                    : L"Windows couldn't accept the image. Try copying again.";
        return false;
    }
    return true;
}

} // namespace glimpse::edit::img
