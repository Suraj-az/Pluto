// Pluto - fuzzer for the hand-written readers that thumbnails, grids and saved previews run on files: covers and posters (ID3, FLAC,
// Ogg, MP4, Matroska, WAV, AIFF), saved pictures (ZIP packages, DWG, SKP, compound files), camera RAW previews, picture archives,
// rich text, Outlook messages and contact cards. Built by tools\readers\fuzz.ps1 with AddressSanitizer: every out-of-bounds access is a
// crash. Windows' own codecs and structured storage run as they do in Pluto. A file that takes longer than 10 s is a hang.
//   reader_fuzz.exe <seconds> <seed> <work file without extension> <file> [<file> ...]
#include "core/registry.h"
#include "files/fil_doc.h"
#include "files/fil_picture.h"
#include "image/img_raw.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>
#include <thread>

using namespace glimpse;

// core/thumbs.cpp has these too, together with everything that draws.
namespace glimpse::thumbs {
bool FromBitmap(IWICBitmapSource* src, int px, IWICImagingFactory* wic, Pixels& out) {
    UINT w = 0, h = 0;
    if (!src || FAILED(src->GetSize(&w, &h)) || !w || !h) return false;
    const double k = std::min(1.0, double(px) / std::max(w, h));
    const UINT tw = std::max(1u, UINT(w * k + .5)), th = std::max(1u, UINT(h * k + .5));
    ComPtr<IWICBitmapScaler> sc;
    ComPtr<IWICFormatConverter> cv;
    if (FAILED(wic->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(src, tw, th, WICBitmapInterpolationModeFant)) || FAILED(wic->CreateFormatConverter(&cv)) ||
        FAILED(cv->Initialize(sc.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    out.bgra.resize(size_t(tw) * th * 4);
    out.w = int(tw);
    out.h = int(th);
    return SUCCEEDED(cv->CopyPixels(nullptr, tw * 4, UINT(out.bgra.size()), out.bgra.data()));
}
ComPtr<IWICBitmap> ToBitmap(IWICImagingFactory* wic, const Pixels& p) {
    ComPtr<IWICBitmap> b;
    if (p.w > 0 && p.h > 0 && p.bgra.size() >= size_t(p.w) * size_t(p.h) * 4)
        wic->CreateBitmapFromMemory(UINT(p.w), UINT(p.h), GUID_WICPixelFormat32bppPBGRA, UINT(p.w) * 4, UINT(p.bgra.size()), const_cast<BYTE*>(p.bgra.data()), &b);
    return b;
}
}

// core/registry.cpp and files/fil_common.cpp pull in every previewer.
namespace glimpse {
bool ExtIn(const std::wstring& ext, std::initializer_list<const wchar_t*> list) {
    for (auto* e : list) if (ext == e) return true;
    return false;
}
namespace fil { std::wstring ShortDate(const FILETIME& t) { SYSTEMTIME s{}; return FileTimeToSystemTime(&t, &s) ? std::to_wstring(s.wYear) : L""; } }
}

static std::atomic<int64_t> g_started{0};
static std::atomic<bool> g_done{false};
static char g_current[600];
static double Now() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static bool Read(IWICImagingFactory* wic, const std::wstring& p, const std::wstring& ext, int px) {
    auto go = [] { return false; };
    bool any = false, known = false;
    {
        thumbs::Pixels a, b, c, d, e;
        any |= fil::CoverThumb(wic, p, px, go, a, known);
        any |= fil::PosterThumb(wic, p, px, go, b);
        if (ext == L"zip" || ext == L"cbz") any |= fil::PagesThumb(wic, p, ext, px, go, c);
        if (ExtIn(ext, {L"docx", L"odt", L"xlsx"})) any |= fil::OfficeThumb(wic, p, px, go, d);
        if (fil::IsSaved(ext) || fil::IsSavedOffice(ext)) any |= fil::SavedPicture(wic, p, ext, px, go, e);
    }
    if (ExtIn(ext, {L"cr2", L"cr3", L"nef", L"arw", L"dng", L"raf", L"rw2", L"orf", L"pef", L"srw", L"crw", L"mrw", L"x3f"})) {
        img::RawJpeg j;
        any |= img::ReadRawJpeg(p, 256, go, j);
    }
    fil::doc::Doc d;
    std::wstring err;
    if (ext == L"rtf") any |= fil::doc::ReadRtf(p, d, err, go);
    if (ext == L"msg") any |= fil::doc::ReadMsg(p, d, err, go);
    if (ext == L"vcf" || ext == L"contact") any |= fil::doc::ReadContacts(p, ext, d, err, go);
    return any;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 5) { printf("usage: reader_fuzz <seconds> <seed> <work> <files...>\n"); return 2; }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return 2;
    const double end = Now() + _wtoi(argv[1]) * 1000.0;
    std::mt19937_64 rng(wcstoull(argv[2], nullptr, 10));
    std::thread([] {
        while (!g_done) {
            Sleep(250);
            const int64_t s = g_started.load();
            if (s && Now() - double(s) > 10000) { printf("HANG: %s\n", g_current); fflush(stdout); TerminateProcess(GetCurrentProcess(), 3); }
        }
    }).detach();
    struct Input { std::wstring name, ext; std::vector<uint8_t> data; int runs = 0, drawn = 0; double max = 0; bool good = false; };
    std::vector<Input> in;
    for (int i = 4; i < argc; ++i) {
        std::ifstream f(argv[i], std::ios::binary);
        Input x;
        x.name = argv[i];
        x.ext = ToLower(x.name.substr(x.name.find_last_of(L'.') + 1));
        x.data.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (x.data.empty() || x.data.size() > (4u << 20)) continue;
        x.good = Read(wic.Get(), x.name, x.ext, 256);
        in.push_back(std::move(x));
    }
    const uint32_t odd[] = {0, 1, 0xFFFFFFFF, 2, 0x7FFFFFFF, 0x80000000, 0x10000, 0xFFFF, 1 << 20, 64, 0xFFFFFFF8, 0x01000000, 0xFFFFFF7F};
    int64_t total = 0;
    while (!in.empty() && Now() < end)
        for (auto& x : in) {
            if (Now() >= end) break;
            auto d = x.data;
            auto pos = [&] { return size_t(rng() % d.size()); };
            auto edge = [&] {   // structure sits at the start and the end
                const size_t lim = std::min<size_t>(d.size(), 2048), at = size_t(rng() % lim);
                const int where = int(rng() % 4);
                return where < 2 ? at : where == 2 ? d.size() - 1 - at : pos();
            };
            const int kind = int(rng() % 7);
            if (kind == 0) d.resize(1 + pos());
            else if (kind == 1) for (int k = 0, n = 1 + int(rng() % 16); k < n; ++k) d[edge()] = uint8_t(rng());
            else if (kind == 2) for (int k = 0, n = 1 + int(rng() % 4); k < n; ++k) {
                const uint32_t v = odd[rng() % (sizeof odd / 4)];
                const size_t at = edge(), w = (rng() & 1) ? 4 : 2;
                if (at + w <= d.size()) memcpy(&d[at], &v, w);
            }
            else if (kind == 3) { const size_t a = pos(), n = std::min<size_t>(d.size() - a, rng() % 512); if (n < d.size()) d.erase(d.begin() + a, d.begin() + a + n); }
            else if (kind == 4) { const size_t a = pos(), n = std::min<size_t>(d.size() - a, rng() % 256); std::vector<uint8_t> c(d.begin() + a, d.begin() + a + n); d.insert(d.begin() + edge(), c.begin(), c.end()); }
            else if (kind == 5) for (size_t k = std::min<size_t>(d.size(), 32); k < d.size(); ++k) d[k] = uint8_t(rng());
            else for (auto& b : d) if (!(rng() & 511)) b = uint8_t(rng());
            const std::wstring p = std::wstring(argv[3]) + L"." + x.ext;
            { std::ofstream o(p, std::ios::binary); o.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size())); }
            snprintf(g_current, sizeof g_current, "%ls run %d kind %d", x.name.c_str(), x.runs, kind);
            const double t0 = Now();
            g_started = int64_t(t0);
            x.drawn += Read(wic.Get(), p, x.ext, (rng() & 3) ? 96 : 1024);
            g_started = 0;
            x.max = std::max(x.max, Now() - t0);
            ++x.runs;
            ++total;
        }
    g_done = true;
    int bad = 0;
    for (auto& x : in) {
        bad += !x.good;
        printf("%-10ls %6d runs, %6d still readable, slowest %5.0f ms, original %s\n", x.ext.c_str(), x.runs, x.drawn, x.max, x.good ? "read" : "has nothing to show");
    }
    printf("%lld damaged files, no crash, no hang, %d originals with nothing to show\n", (long long)total, bad);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), bad * 4 > int(in.size()) ? 1 : 0);
}
