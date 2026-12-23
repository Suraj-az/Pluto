// Pluto - still pictures of files (thumbs.h): what draws which type (the server behind Explorer's thumbnails: thumb_server.cpp).
#include "thumbs.h"
#if defined(GLIMPSE_WITH_IMAGE) && defined(GLIMPSE_WITH_PROJECT)
#include "image/img_exr.h"
#include "image/img_range.h"
#endif
#include "config.h"
#include "deps.h"
#include "registry.h"
#include "thumb_reg.h"
#include "thumb_why.h"
#include "menu_reg.h"
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#ifdef GLIMPSE_WITH_MEDIA
#include "media/media_proc.h"
#endif

namespace glimpse::thumbs {

namespace {

#ifdef GLIMPSE_WITH_MEDIA
// Runs ffmpeg and returns what it wrote. Normal priority: somebody looks at this folder, also during a render. The pipe reader ends
// the child itself, so there is no watchdog thread per file when scrolling through a folder of videos.
std::string Ffmpeg(std::vector<std::wstring> a, DWORD ms, const std::function<bool()>& stop) {
    static const std::wstring ff = FindTool(L"ffmpeg.exe");
    if (ff.empty()) return {};
    a.insert(a.begin(), {L"-hide_banner", L"-nostdin", L"-v", L"error"});
    media::ChildProc p;
    if (!p.Start(ff, a, false, false, true)) return {};
    const auto end = GetTickCount64() + ms;
    return p.ReadAllOut([&] { return (stop && stop()) || GetTickCount64() >= end; });
}

// PAM: a text header with the size, then RGBA. Quicker than packing a PNG only to unpack it here.
bool FromPam(const std::string& s, int px, Pixels& out) {
    const size_t end = s.compare(0, 3, "P7\n") ? std::string::npos : s.substr(0, 256).find("ENDHDR\n");
    int w = 0, h = 0, depth = 0, top = 0;
    if (end == std::string::npos || sscanf_s(s.c_str(), "P7\nWIDTH %d\nHEIGHT %d\nDEPTH %d\nMAXVAL %d", &w, &h, &depth, &top) != 4) return false;
    if (w < 1 || h < 1 || w > px || h > px || depth != 4 || top != 255 || s.size() - end - 7 != size_t(w) * h * 4) return false;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data()) + end + 7;
    out.bgra.resize(size_t(w) * h * 4);
    out.w = w;
    out.h = h;
    out.alpha = false;
    for (size_t i = 0; i < out.bgra.size(); i += 4) {
        const unsigned a = p[i + 3];
        out.alpha |= a != 255;
        for (int c = 0; c < 3; ++c) out.bgra[i + c] = uint8_t((p[i + 2 - c] * a + 127) / 255);
        out.bgra[i + 3] = uint8_t(a);
    }
    return true;
}

// How much there is to see: the brightness range that holds 96% of the picture. Black, white and plain leaders have next to none.
int Spread(const Pixels& p) {
    size_t hist[256] = {}, n = 0;
    for (size_t i = 0; i + 3 < p.bgra.size(); i += 4, ++n) ++hist[(p.bgra[i] * 29 + p.bgra[i + 1] * 150 + p.bgra[i + 2] * 77) >> 8];
    size_t sum = 0;
    int lo = 0, hi = 255;
    while (lo < 255 && (sum += hist[lo]) <= n / 50) ++lo;
    sum = 0;
    while (hi > 0 && (sum += hist[hi]) <= n / 50) --hi;
    return hi - lo;
}
#endif

// One frame through ffmpeg (ProRes, MXF, EXR, DPX, TGA ...).
bool FfmpegThumb(const std::wstring& path, const std::wstring& ext, int px, const std::function<bool()>& stop, Pixels& out) {
#ifdef GLIMPSE_WITH_MEDIA
    const bool video = DrawOf(ext) == Draw::Video;
    std::wstring vf = ExtIn(ext, {L"exr", L"hdr", L"pfm", L"phm"}) ? L"zscale=transferin=linear:transfer=iec61966-2-1," : L"";
    // Anamorphic video (pixels that aren't square) as it plays. A small picture is never enlarged.
    vf += Format(L"scale=w='min(iw*max(sar\\,1)\\,%d)':h='min(ih*max(1/sar\\,1)\\,%d)':force_original_aspect_ratio=decrease:reset_sar=1:flags=area,format=rgba", px, px);
    // at >= 0: the key frame before this second (the last one of a shorter video), which needs no other frame. -1: the first frame.
    auto frame = [&](int at, Pixels& to) {
        std::vector<std::wstring> a = {L"-threads", L"2"};
        if (at >= 0) a.insert(a.end(), {L"-thread_type", L"slice", L"-flags", L"low_delay", L"-skip_frame", L"nokey", L"-noaccurate_seek", L"-ss", std::to_wstring(at), L"-t", L"15"});
        // Targa under its other names: the format is told by the name, so ffmpeg wouldn't know it.
        if (ExtIn(ext, {L"tga", L"icb", L"vda", L"vst"})) a.insert(a.end(), {L"-f", L"image2", L"-c:v", L"targa"});
        a.insert(a.end(), {L"-i", path, L"-map", video ? L"0:V:0" : L"0:v:0", L"-frames:v", L"1", L"-fps_mode", L"passthrough", L"-vf", vf, L"-c:v", L"pam", L"-f", L"image2pipe", L"-"});
        return FromPam(Ffmpeg(std::move(a), 8000, stop), px, to) && !(stop && stop());
    };
    if (!video) return frame(-1, out);
    if (!frame(3, out)) return !(stop && stop()) && frame(-1, out);
    // A black or blank opening: one more look, further in. Not while the PC is busy.
    const int seen = Spread(out);
    if (seen < 20 && !CpuBusy()) {
        Pixels later;
        if (frame(25, later) && Spread(later) > seen + 4) out = std::move(later);
    }
    return !(stop && stop());
#else
    (void)path; (void)ext; (void)px; (void)stop; (void)out;
    return false;
#endif
}

// Sound without a cover: its shape. At most the first five minutes are read.
bool WaveThumb(const std::wstring& path, int px, const std::function<bool()>& stop, Pixels& out) {
#ifdef GLIMPSE_WITH_MEDIA
    const std::string pcm = Ffmpeg({L"-threads", L"1", L"-t", L"300", L"-i", path, L"-map", L"0:a:0", L"-ac", L"1", L"-ar", L"8000", L"-c:a", L"pcm_s16le", L"-f", L"s16le", L"-"}, 6000, stop);
    const int16_t* s = reinterpret_cast<const int16_t*>(pcm.data());
    const size_t n = pcm.size() / 2;
    if (n < 80 || (stop && stop())) return false;
    const int w = std::clamp(px, 32, 1024), h = w * 5 / 8, bars = w >= 200 ? 25 : w >= 90 ? 17 : 9;
    std::vector<double> v(bars);
    double top = 0;
    for (int b = 0; b < bars; ++b) {   // loudness rather than peaks: a loud master would be a solid block
        const size_t from = n * b / bars, to = std::max(from + 1, n * (b + 1) / bars);
        double sum = 0;
        for (size_t i = from; i < to; ++i) sum += double(s[i]) * s[i];
        top = std::max(top, v[b] = std::sqrt(sum / double(to - from)));
    }
    if (top < 12) return false;   // silence: the icon says as much
    out.w = w;
    out.h = h;
    out.alpha = true;
    out.bgra.assign(size_t(w) * h * 4, 0);
    // Rounded boxes with smooth edges, over what is there.
    auto box = [&](double x0, double y0, double x1, double y1, double r, int R, int G, int B) {
        for (int y = std::max(0, int(y0)); y < std::min(h, int(y1) + 1); ++y)
            for (int x = std::max(0, int(x0)); x < std::min(w, int(x1) + 1); ++x) {
                const double cx = x + .5, cy = y + .5, dx = std::max({x0 + r - cx, cx - (x1 - r), 0.0}), dy = std::max({y0 + r - cy, cy - (y1 - r), 0.0});
                const double a = std::clamp(r + .5 - std::sqrt(dx * dx + dy * dy), 0.0, 1.0);
                uint8_t* p = &out.bgra[(size_t(y) * w + x) * 4];
                const int c[4] = {B, G, R, 255};
                for (int i = 0; i < 4; ++i) p[i] = uint8_t(c[i] * a + p[i] * (1 - a) + .5);
            }
    };
    box(0, 0, w, h, w * .05, 40, 48, 70);
    const double left = w * .08, step = (w - 2 * left) / bars, thick = step * .62;
    for (int b = 0; b < bars; ++b) {
        const double x = left + step * b + (step - thick) / 2, half = std::max(thick / 2, h * .38 * std::pow(v[b] / top, .8));
        box(x, h / 2.0 - half, x + thick, h / 2.0 + half, thick / 2, 122, 170, 255);
    }
    return true;
#else
    (void)path; (void)px; (void)stop; (void)out;
    return false;
#endif
}

} // namespace

bool FromBitmap(IWICBitmapSource* src, int px, IWICImagingFactory* wic, Pixels& out) {
    UINT w = 0, h = 0;
    if (!src || FAILED(src->GetSize(&w, &h)) || !w || !h) return false;
    double k = std::min(1.0, double(px) / std::max(w, h));
    UINT tw = std::max(1u, UINT(w * k + .5)), th = std::max(1u, UINT(h * k + .5));
    ComPtr<IWICBitmapSource> s = src;
    ComPtr<IWICBitmapScaler> sc;
    if (tw != w || th != h) {
        if (FAILED(wic->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(src, tw, th, WICBitmapInterpolationModeFant))) return false;
        s = sc;
    }
    ComPtr<IWICFormatConverter> cv;
    if (FAILED(wic->CreateFormatConverter(&cv)) ||
        FAILED(cv->Initialize(s.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    out.bgra.resize(size_t(tw) * th * 4);
    if (FAILED(cv->CopyPixels(nullptr, tw * 4, UINT(out.bgra.size()), out.bgra.data()))) return false;
    out.w = int(tw);
    out.h = int(th);
    out.alpha = false;
    for (size_t i = 3; i < out.bgra.size() && !out.alpha; i += 4) out.alpha = out.bgra[i] != 255;
    return true;
}

ComPtr<IWICBitmap> ToBitmap(IWICImagingFactory* wic, const Pixels& p) {
    ComPtr<IWICBitmap> b;
    if (p.w > 0 && p.h > 0 && p.bgra.size() >= size_t(p.w) * size_t(p.h) * 4)
        wic->CreateBitmapFromMemory(UINT(p.w), UINT(p.h), GUID_WICPixelFormat32bppPBGRA, UINT(p.w) * 4, UINT(p.bgra.size()),
                                    const_cast<BYTE*>(p.bgra.data()), &b);
    return b;
}

bool Supported(const std::wstring& e) { return DrawOf(e) != Draw::None; }

namespace {
bool Make(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, bool ownDevice,
               const std::function<bool()>& cancelled, Pixels& out) {
    if (!wic) return false;
    (void)ownDevice;
    auto gone = [&] { return cancelled && cancelled(); };
    auto ffmpeg = [&] { return !gone() && FfmpegThumb(path, ext, px, cancelled, out); };
    try {
        switch (DrawOf(ext)) {
#ifdef GLIMPSE_WITH_MODEL
        case Draw::Model: return model::MakeThumb(wic, path, ext, px, ownDevice, cancelled, out);
#endif
#ifdef GLIMPSE_WITH_DOCS
        case Draw::Pdf: return docs::PdfThumb(path, px, cancelled, out) || (ext == L"ai" && fil::SavedPicture(wic, path, ext, px, cancelled, out));
#endif
#ifdef GLIMPSE_WITH_IMAGE
        // Formats this PC has no codec for (HEIC, AVIF, JPEG XL ...) go to ffmpeg.
        case Draw::Image: return img::PictureThumb(wic, path, ext, px, cancelled, out) || ffmpeg();
        case Draw::Raw: return img::PictureThumb(wic, path, ext, px, cancelled, out);
        case Draw::Psd: return img::PsdThumb(wic, path, px, cancelled, out) || ffmpeg();
        case Draw::Svg: return img::SvgThumb(wic, path, px, out);
        case Draw::Cad: return img::CadThumb(wic, path, px, cancelled, out);
        case Draw::Lottie: return img::LottieThumb(wic, path, ext, px, out);
#ifdef GLIMPSE_WITH_PROJECT
        case Draw::Exr: return img::ExrThumb(path, px, cancelled, out) || ffmpeg();
        case Draw::Range: return img::RangeThumb(path, px, cancelled, out) || ffmpeg();
#endif
#endif
#ifdef GLIMPSE_WITH_FILES
        case Draw::Cover: {
            bool known = false;
            return fil::CoverThumb(wic, path, px, cancelled, out, known) || (!known && ffmpeg()) || (!gone() && WaveThumb(path, px, cancelled, out));
        }
        case Draw::Pages: return fil::PagesThumb(wic, path, ext, px, cancelled, out);
        case Draw::Office: return fil::OfficeThumb(wic, path, px, cancelled, out);
        case Draw::Font: return fil::FontThumb(wic, path, px, out);
        case Draw::Saved: return fil::SavedPicture(wic, path, ext, px, cancelled, out);
#endif
#ifdef GLIMPSE_WITH_PROJECT
        case Draw::Hip: return proj::HipThumb(wic, path, px, cancelled, out);
        case Draw::Pur: return proj::PurThumb(wic, path, px, cancelled, out);
        case Draw::Mogrt: return proj::MogrtThumb(wic, path, px, out);
#endif
#ifdef GLIMPSE_WITH_UNREAL
        case Draw::Unreal: return unr::MakeThumb(wic, path, px, cancelled, out);
#endif
        case Draw::Video:
#ifdef GLIMPSE_WITH_FILES
            if (fil::PosterThumb(wic, path, px, cancelled, out)) return true;   // a film's own poster, as Windows shows it
#endif
            return ffmpeg();
        case Draw::Still: return ffmpeg();
        default: return false;
        }
    } catch (...) {
        Log(L"thumbnail of %s: exception", path.c_str());
    }
    return false;
}
} // namespace

bool MakeThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, bool ownDevice,
               const std::function<bool()>& cancelled, Pixels& out) {
    if (!Make(wic, path, ext, px, ownDevice, cancelled, out) || out.w <= 0 || out.h <= 0 || (cancelled && cancelled())) return false;
    if (out.w <= px && out.h <= px) return true;
    ComPtr<IWICBitmap> big = ToBitmap(wic, out);   // a picture saved in the file (Blender) at its own size
    Pixels fit;
    if (!big || !FromBitmap(big.Get(), px, wic, fit)) return false;
    out = std::move(fit);
    return true;
}

// ---------------------------------------------------------------- registration
Mode GroupMode(const wchar_t* group) {
    if (!CfgBool(L"thumbs", true) || !CfgBool(group, true)) return Mode::Off;
    return CfgBool((std::wstring(group) + L".always").c_str(), false) ? Mode::Always : Mode::Fill;
}

WhyReport WhyNoPicture(const std::wstring& path) {
    FileInfo fi;
    WhyFacts f;
    if (!MakeFileInfo(path, fi)) {
        f.missing = true;
        const size_t dot = path.find_last_of(L".\\/");
        if (dot != std::wstring::npos && path[dot] == L'.') f.ext = ToLower(path.substr(dot + 1));
    } else {
        f.ext = fi.ext;
        f.folder = fi.isDir;
        f.online = OnlineOnly(fi);
    }
    if (HANDLE job = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, LifetimeName(ExeDir()).c_str())) { f.running = true; CloseHandle(job); }
    if (!f.missing && !f.folder && !f.online && Supported(f.ext)) {
        // The exit code says whether there is a picture. A damaged file can only hurt that process.
        const std::wstring exe = ExeDir() + L"\\Pluto.exe";
        std::wstring cmd = L"\"" + exe + L"\" --thumb-try \"" + path + L"\"";
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
        lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        lim.ProcessMemoryLimit = size_t(2) << 30;
        if (job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim) &&
            CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
            DWORD code = 0;
            if (AssignProcessToJobObject(job, pi.hProcess)) {
                ResumeThread(pi.hThread);
                f.drawn = WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &code) && code == 0;
            } else TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (job) CloseHandle(job);
    }
    return Explain(f, GroupMode);
}

void SyncRegistration(const wchar_t* chosen) {
    // One at a time: Settings starts a thread per click, and the resident follows when the settings change.
    struct One {
        HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\PlutoThumbRegistration");
        One() { if (h) WaitForSingleObject(h, 10000); }
        ~One() { if (h) { ReleaseMutex(h); CloseHandle(h); } }
    } one;
    std::wstring dir = ExeDir(), low = ToLower(dir), dll = dir + L"\\" + kDll;
    if (low.find(L"\\build\\") != std::wstring::npos) { Log(L"thumbnails / right-click menu: registration skipped (dev build)"); return; }
    if (menureg::Retire(L"Software\\Classes",dir)) TellExplorer();
    const bool there = GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (chosen) Forgive(L"Software\\Classes", *chosen ? chosen : nullptr);
    auto plan = Plan([there](const wchar_t* key) { return there ? GroupMode(key) : Mode::Off; });
    if (!Apply(L"Software\\Classes", dll, plan)) return;
    int n = 0, r = 0;
    for (auto& e : plan) { n += e.on; r += e.why == Why::Replaced; }
    Log(L"thumbnails: registered for %d file types, %d of them instead of another provider", n, r);
    TellExplorer();
}

} // namespace glimpse::thumbs
