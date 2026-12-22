// Pluto - still pictures of files (thumbs.h): what draws which type (the server behind Explorer's thumbnails: thumb_server.cpp).
#include "thumbs.h"
#if defined(GLIMPSE_WITH_IMAGE) && defined(GLIMPSE_WITH_PROJECT)
#include "image/img_exr.h"
#endif
#include "config.h"
#include "deps.h"
#include "registry.h"
#include "thumb_reg.h"
#include "menu_reg.h"
#include <shlwapi.h>
#include <mutex>
#include <algorithm>
#ifdef GLIMPSE_WITH_MEDIA
#include "media/media_proc.h"
#endif

namespace glimpse::thumbs {

namespace {

// One frame through ffmpeg (ProRes, MXF, EXR, DPX, TGA ...).
bool FfmpegThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, const std::function<bool()>& stop, Pixels& out) {
#ifdef GLIMPSE_WITH_MEDIA
    std::wstring ff = FindTool(L"ffmpeg.exe");
    if (ff.empty()) return false;
    const Draw how = DrawOf(ext);
    const bool video = how == Draw::Video;
    std::wstring vf = ExtIn(ext, {L"exr", L"hdr", L"pfm", L"phm"}) ? L"zscale=transferin=linear:transfer=iec61966-2-1," : L"";
    // Anamorphic video (pixels that aren't square) as it plays. A small picture is never enlarged.
    vf += Format(L"scale=w='min(iw*max(sar\\,1)\\,%d)':h='min(ih*max(1/sar\\,1)\\,%d)':force_original_aspect_ratio=decrease:reset_sar=1:flags=area,format=rgba", px, px);
    for (int attempt = video ? 0 : 1; attempt < 2; ++attempt) {   // 1 s in (no black first frame), else the first frame
        if (stop && stop()) return false;
        std::vector<std::wstring> a = {L"-hide_banner", L"-nostdin", L"-v", L"error", L"-threads", L"2"};
        if (attempt == 0) { a.push_back(L"-ss"); a.push_back(L"1"); }
        // Targa under its other names: the format is told by the name, so ffmpeg wouldn't know it.
        if (ExtIn(ext, {L"tga", L"icb", L"vda", L"vst"})) a.insert(a.end(), {L"-f", L"image2", L"-c:v", L"targa"});
        a.insert(a.end(), {L"-i", path, L"-map", video ? L"0:V:0" : L"0:v:0", L"-frames:v", L"1", L"-vf", vf, L"-c:v", L"png", L"-f", L"image2pipe", L"-"});
        media::ChildProc p;
        if (!p.Start(ff, a, false, false, true)) return false;   // normal priority: somebody looks at this folder, also during a render
        // The cancellable pipe reader already stops the child. No separate
        // watchdog thread per file when scrolling through a folder of videos.
        auto deadline=GetTickCount64()+8000;
        auto png=p.ReadAllOut([&] { return (stop && stop()) || GetTickCount64()>=deadline; });
        if (stop && stop()) return false;
        if (png.size() < 64) continue;
        ComPtr<IStream> st;
        st.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(png.data()), UINT(png.size())));
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> fr;
        if (st && SUCCEEDED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &fr)) && FromBitmap(fr.Get(), px, wic, out))
            return true;
    }
#else
    (void)wic; (void)path; (void)ext; (void)px; (void)stop; (void)out;
#endif
    return false;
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
    auto ffmpeg = [&] { return !gone() && FfmpegThumb(wic, path, ext, px, cancelled, out); };
    try {
        switch (DrawOf(ext)) {
#ifdef GLIMPSE_WITH_MODEL
        case Draw::Model: return model::MakeThumb(wic, path, ext, px, ownDevice, cancelled, out);
#endif
#ifdef GLIMPSE_WITH_DOCS
        case Draw::Pdf: return docs::PdfThumb(path, px, out);
#endif
#ifdef GLIMPSE_WITH_IMAGE
        // Formats this PC has no codec for (HEIC, AVIF, JPEG XL ...) go to ffmpeg.
        case Draw::Image: return img::PictureThumb(wic, path, ext, px, cancelled, out) || ffmpeg();
        case Draw::Raw: return img::PictureThumb(wic, path, ext, px, cancelled, out);
        case Draw::Psd: return img::PsdThumb(wic, path, px, cancelled, out) || ffmpeg();
        case Draw::Svg: return img::SvgThumb(wic, path, px, out);
#ifdef GLIMPSE_WITH_PROJECT
        case Draw::Exr: return img::ExrThumb(path, px, cancelled, out) || ffmpeg();
#endif
#endif
#ifdef GLIMPSE_WITH_FILES
        case Draw::Cover: {
            bool known = false;
            return fil::CoverThumb(wic, path, px, cancelled, out, known) || (!known && ffmpeg());
        }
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
        case Draw::Video: case Draw::Still: return ffmpeg();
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
