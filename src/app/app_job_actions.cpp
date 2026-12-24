// Pluto - the background quick actions, one file at a time, on the --job worker thread. See app_job.h.
//
// Video / audio: the video editor's headless export (edit::av::QuickExport). Show key and BPM: the info panel's music analysis
// (media::AnalyzeAudioFile). 3D / Unreal pictures: what the thumbnails draw (thumbs::MakeThumb), larger. Archives: the tar.exe
// that ships with Windows. Fonts: installed for this user only (no administrator rights).
// Images and PDF: the headless functions (src/edit/edit_quick.h), all called from RunImagePdf.
#include "app/app_job.h"
#ifdef GLIMPSE_WITH_EDIT
#include "core/config.h"
#include "core/quick_actions.h"
#include "core/thumbs.h"
#include "core/util.h"
#include "core/zone_mark.h"
#include "edit/edit_av.h"
#include "edit/edit_quick.h"
#include "files/fil_extract.h"
#include "files/fil_libarchive.h"
#ifdef GLIMPSE_WITH_MEDIA
#include "media/media_analysis.h"
#endif
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>

namespace glimpse::app::job {
namespace {

namespace av = edit::av;

std::wstring ExtOfPath(const std::wstring& p) {
    size_t slash = p.find_last_of(L"\\/"), dot = p.find_last_of(L'.');
    return dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash) ? std::wstring() : ToLower(p.substr(dot + 1));
}
std::wstring DirOf(const std::wstring& p) { size_t s = p.find_last_of(L"\\/"); return s == std::wstring::npos ? std::wstring() : p.substr(0, s); }
std::wstring NameOf(const std::wstring& p) { size_t s = p.find_last_of(L"\\/"); return s == std::wstring::npos ? p : p.substr(s + 1); }
bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
uint64_t SizeOf(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    return GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a) ? (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow : 0;
}
// "dir\name", "dir\name (2)" ... that doesn't exist yet.
std::wstring UniqueName(const std::wstring& dir, const std::wstring& name) {
    std::wstring p = dir + L"\\" + name;
    if (!Exists(p)) return p;
    size_t dot = name.find_last_of(L'.');
    std::wstring stem = dot == std::wstring::npos || dot == 0 ? name : name.substr(0, dot), ext = stem == name ? L"" : name.substr(dot);
    for (int k = 2; k < 10000; ++k) {
        p = dir + L"\\" + stem + Format(L" (%d)", k) + ext;
        if (!Exists(p)) return p;
    }
    return p;
}

// ---------------------------------------------------------------- video / audio: the editor's export
struct AvSpec {
    const wchar_t* id;
    const wchar_t* what;   // "photo (what).ext"
    int preset, format;
    double loudness;
    bool mute;
    int compress;          // 1 high quality, 2 balanced, 3 smallest file
};
const AvSpec kAv[] = {
    {L"video.mp4", L"converted", -1, 25, 0, false, 0},     // streams copied when MP4 takes them, else H.264 / AAC
    {L"video.mov", L"converted", -1, 7, 0, false, 0},      // ProRes 422
    {L"video.webm", L"converted", -1, 10, 0, false, 0},
    {L"video.gif", L"converted", 4, 0, 0, false, 0},       // the GIF preset: 480 px, 15 fps, 128 colours
    {L"video.mp3", L"sound", -1, 17, 0, false, 0},
    {L"video.wav", L"sound", -1, 19, 0, false, 0},
    {L"video.high", L"compressed", -1, 1, 0, false, 1},
    {L"video.balanced", L"compressed", -1, 1, 0, false, 2},
    {L"video.small", L"compressed", -1, 1, 0, false, 3},
    {L"video.frame", L"frame", -1, 16, 0, false, 0},       // the picture at 1 s
    {L"video.mute", L"no audio", -1, 25, 0, true, 0},
    {L"video.reel", L"reel", 0, 0, 0, false, 0},           // Reels / Shorts / TikTok: 1080 x 1920, filled
    {L"video.loudness", L"normalised", -1, 0, -14, false, 0},
    {L"audio.mp3", L"converted", -1, 17, 0, false, 0},
    {L"audio.m4a", L"converted", -1, 18, 0, false, 0},
    {L"audio.wav", L"converted", -1, 19, 0, false, 0},
    {L"audio.flac", L"converted", -1, 20, 0, false, 0},
    {L"audio.opus", L"converted", -1, 21, 0, false, 0},
    {L"audio.loudness", L"normalised", -1, 0, -14, false, 0},
    {L"audio.wave", L"waveform", -1, 26, 0, false, 0},
};
const AvSpec* AvSpecOf(const std::wstring& id) {
    for (auto& s : kAv) if (id == s.id) return &s;
    return nullptr;
}

constexpr wchar_t kAlreadySmall[] = L"\tAlready small. A compressed copy would not be smaller.";

// Compress: a bit rate that makes the file clearly smaller than the original and still looks right for its size, reached in
// two passes (QuickOptions::fitMB). The picture gets smaller too for Balanced (1080) and Smallest (720).
// False: the file already has about the lowest rate this level goes down to.
bool CompressOptions(const av::Source& s, uint64_t bytes, int level, av::QuickOptions& o) {
    static const double kShare[] = {0, 0.6, 0.4, 0.2};          // of the original's bit rate
    static const double kCap1080[] = {0, 8000, 4000, 1500};     // kbps at 1920 x 1080, scaled by the picture size
    static const int kShort[] = {0, 0, 1080, 720};
    o.maxShort = kShort[level];
    int w = std::max(2, s.width), h = std::max(2, s.height), shortSide = std::min(w, h);
    double k = o.maxShort > 0 && shortSide > o.maxShort ? double(o.maxShort) / shortSide : 1.0;
    double px = w * k * h * k;
    double srcKbps = s.duration > 0 ? bytes * 8.0 / 1000.0 / s.duration : 8000;
    int audio = s.hasAudio ? (level == 3 ? 96 : 128) : 0;
    double kbps = std::min(srcKbps * kShare[level], kCap1080[level] * std::pow(px / (1920.0 * 1080.0), 0.75)) - audio;
    kbps = std::max(kbps, level == 3 ? 250.0 : 400.0);
    o.fitMB = (kbps + audio) * 1000.0 * s.duration / (8.0 * 1024 * 1024 * 0.96);
    return kbps + audio < srcKbps * 0.9;
}
// A "compressed" copy that isn't smaller helps nobody: it goes, and the result says why.
bool KeepIfSmaller(const std::wstring& file, const std::wstring& out, Result& r) {
    if (SizeOf(out) < SizeOf(file)) return true;
    DeleteFileW(out.c_str());
    r.info.push_back(NameOf(file) + kAlreadySmall);
    return false;
}

bool RunAv(const AvSpec& sp, const std::wstring& file, Handle& job, Result& r, std::wstring& err) {
    av::Source s;
    s.path = file;
    s.ext = ExtOfPath(file);
    job.Progress(0, L"Reading the file…");
    if (!av::ProbeSource(s, err, [&job] { return job.Cancelled(); })) { if (err.empty()) err = L"Pluto can't read this file"; return false; }
    av::QuickOptions o;
    o.preset = sp.preset;
    o.format = sp.format;
    o.loudness = sp.loudness;
    o.mute = sp.mute;
    if (!wcscmp(sp.id, L"video.mp4")) {   // copy only what plays everywhere in an MP4 (H.264 / HEVC with AAC-like sound), else H.264 / AAC
        auto in = [](const std::string& c, std::initializer_list<const char*> l) { for (auto* x : l) if (c == x) return true; return false; };
        bool copyOk = in(s.vcodec, {"h264", "hevc"}) && (!s.hasAudio || in(s.acodec, {"aac", "mp3", "alac", "ac3", "eac3"}));
        o.format = copyOk ? 25 : 1;
    }
    if (sp.compress && !CompressOptions(s, SizeOf(file), sp.compress, o)) { r.info.push_back(NameOf(file) + kAlreadySmall); return true; }
    if (sp.mute && !s.hasAudio) { err = L"there is no sound to remove"; return false; }
    std::wstring out = av::QuickOutputPath(file, sp.what, av::QuickExtension(s, o));
    if (!av::QuickExport(file, o, out, job, err)) {
        if (!job.Cancelled() && err.empty()) err = L"the export failed";
        return false;
    }
    if (sp.compress && !KeepIfSmaller(file, out, r)) return true;
    r.outputs.push_back(out);
    return true;
}

// ---------------------------------------------------------------- music: key and tempo
bool RunKey(const std::wstring& file, Handle& job, Result& r, std::wstring& err) {
#ifdef GLIMPSE_WITH_MEDIA
    job.Progress(-1, L"Listening…");
    media::AnalyzeOptions o;
    o.maxSeconds = media::kKeySeconds + 5;   // key and tempo only look at the first 4 minutes
    o.loudness = false;
    media::AudioReport a = media::AnalyzeAudioFile(file, o, [&job] { return job.Cancelled(); });
    if (job.Cancelled()) return false;
    if (!a.ok) { err = a.error.empty() ? std::wstring(L"Pluto can't read the sound of this file") : a.error; return false; }
    std::wstring line = media::KeyBpmLine(a.music);
    if (line.empty()) line = L"No clear key or tempo";
    if (a.music.keyRoot >= 0 && std::isfinite(a.music.a4Hz)) line += Format(L"  ·  A4 = %.1f Hz", a.music.a4Hz);
    r.info.push_back(NameOf(file) + L"\t" + line);
    return true;
#else
    (void)file; (void)job; (void)r;
    err = L"this Pluto was built without music analysis";
    return false;
#endif
}

// ---------------------------------------------------------------- pictures of 3D models / Unreal assets
bool SavePng(IWICImagingFactory* wic, const thumbs::Pixels& px, const std::wstring& path) {
    ComPtr<IWICBitmap> b = thumbs::ToBitmap(wic, px);
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> en;
    ComPtr<IWICBitmapFrameEncode> fr;
    bool ok = b && SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en)) && SUCCEEDED(en->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
              SUCCEEDED(en->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->WriteSource(b.Get(), nullptr)) &&
              SUCCEEDED(fr->Commit()) && SUCCEEDED(en->Commit());
    st.Reset();
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

bool RunPicture(const std::wstring& file, const wchar_t* what, int px, Handle& job, Result& r, std::wstring& err) {
    job.Progress(-1, L"Drawing…");
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) { err = L"Windows' picture codecs are not available"; return false; }
    thumbs::Pixels pix;
    std::wstring ext = ExtOfPath(file);
    // ownDevice: this process draws nothing else, but the 3D renderer must not share a device with another thread's.
    if (!thumbs::MakeThumb(wic.Get(), file, ext, px, true, [&job] { return job.Cancelled(); }, pix) || pix.w <= 0) {
        if (!job.Cancelled()) err = ext == L"uasset" || ext == L"umap" ? L"there is no texture or saved thumbnail in this asset" : L"Pluto can't draw this file";
        return false;
    }
    std::wstring out = av::QuickOutputPath(file, what, L"png");
    if (!SavePng(wic.Get(), pix, out)) { err = L"the picture couldn't be saved next to the file"; return false; }
    r.outputs.push_back(out);
    return true;
}

// ---------------------------------------------------------------- fonts (this user only)
// Like Explorer's "Install": the file goes to %LOCALAPPDATA%\Microsoft\Windows\Fonts and is listed in HKCU's Fonts key.
// PLUTO_JOB_SANDBOX=<dir> (tests): <dir>\Fonts instead, and nothing is registered.
bool RunFont(const std::wstring& file, Handle& job, Result& r, std::wstring& err) {
    job.Progress(-1, L"Installing…");
    wchar_t sb[MAX_PATH] = {};
    bool sandbox = GetEnvironmentVariableW(L"PLUTO_JOB_SANDBOX", sb, MAX_PATH) > 0;
    std::wstring dir;
    if (sandbox) dir = std::wstring(sb) + L"\\Fonts";
    else {
        PWSTR p = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &p))) { err = L"the fonts folder can't be found"; return false; }
        dir = std::wstring(p) + L"\\Microsoft\\Windows\\Fonts";
        CoTaskMemFree(p);
    }
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    std::wstring dest = dir + L"\\" + NameOf(file);
    if (Exists(dest)) {
        if (SizeOf(dest) == SizeOf(file)) { r.info.push_back(NameOf(file) + L"\tAlready installed"); return true; }
        dest = UniqueName(dir, NameOf(file));
    }
    if (!CopyFileW(file.c_str(), dest.c_str(), TRUE)) { err = L"the font couldn't be copied to your fonts folder"; return false; }
    std::wstring name = NameOf(file);
    size_t dot = name.find_last_of(L'.');
    std::wstring value = (dot == std::wstring::npos ? name : name.substr(0, dot)) + (ExtOfPath(file) == L"otf" ? L" (OpenType)" : L" (TrueType)");
    if (sandbox) {
        Log(L"job: font sandbox: would register \"%s\" = %s", value.c_str(), dest.c_str());
    } else {
        if (RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", value.c_str(), REG_SZ, dest.c_str(),
                            DWORD((dest.size() + 1) * sizeof(wchar_t))) != ERROR_SUCCESS) {
            DeleteFileW(dest.c_str());
            err = L"Windows didn't accept the font";
            return false;
        }
        if (!AddFontResourceW(dest.c_str())) Log(L"job: AddFontResource failed for %s", dest.c_str());
        SendMessageTimeoutW(HWND_BROADCAST, WM_FONTCHANGE, 0, 0, SMTO_ABORTIFHUNG, 1000, nullptr);
    }
    r.info.push_back(NameOf(file) + L"\tInstalled for you");
    return true;
}

// ---------------------------------------------------------------- archives (Windows' tar.exe: zip, 7z, rar, tar.*, cab, iso)
std::wstring TarExe() {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring p = std::wstring(sys) + L"\\tar.exe";
    return Exists(p) ? p : std::wstring();
}
std::wstring ArchiveStem(const std::wstring& file) {
    std::wstring n = NameOf(file), low = ToLower(n);
    for (const wchar_t* e : {L".tar.gz", L".tar.bz2", L".tar.xz", L".tar.zst", L".tar.lz4"})
        if (low.size() > wcslen(e) && low.compare(low.size() - wcslen(e), wcslen(e), e) == 0) return n.substr(0, n.size() - wcslen(e));
    size_t dot = n.find_last_of(L'.');
    return dot == std::wstring::npos || dot == 0 ? n : n.substr(0, dot);
}
bool Untar(const std::wstring& file, const std::wstring& dest, Handle& job, std::wstring& err) {
    std::wstring tar = TarExe();
    if (tar.empty()) { err = L"Windows' tar.exe is missing (Windows 10 1803 or later has it)"; return false; }
    constexpr uint64_t reserve = 128ull << 20;
    ULARGE_INTEGER start{};
    if (!GetDiskFreeSpaceExW(dest.c_str(), &start, nullptr, nullptr) || start.QuadPart < reserve) {
        err = L"Free up at least 128 MB on the destination drive before extracting";
        return false;
    }
    ULONGLONG nextCheck = 0;
    bool spaceLimit = false;
    // The system tar rejects traversal through links by default. Keep existing stage entries and don't restore security metadata.
    const auto stop = [&] {
        if (job.Cancelled()) return true;
        const auto now = GetTickCount64();
        if (now < nextCheck) return false;
        nextCheck = now + 250;
        ULARGE_INTEGER free{};
        spaceLimit = !GetDiskFreeSpaceExW(dest.c_str(), &free, nullptr, nullptr) ||
                     free.QuadPart < reserve ||
                     (free.QuadPart < start.QuadPart && start.QuadPart - free.QuadPart > extract::kTotalBytes);
        return spaceLimit;
    };
    av::ProcResult pr = av::RunProcess(tar, {L"-x", L"-k", L"--no-same-owner", L"--no-same-permissions",
                                          L"--no-acls", L"--no-xattrs", L"--no-fflags", L"-f", file, L"-C", dest}, nullptr, stop);
    const wchar_t* full = L"Extraction stopped at the free-space or 128 GB limit";
    if (spaceLimit) { err = full; return false; }
    if (pr.cancelled || job.Cancelled()) return false;
    if (!pr.Ok()) {
        // tar.exe skips names that this PC's code page doesn't have: once more with Windows' library.
        std::wstring lib;
        if (extract::RemoveStage(dest) && CreateDirectoryW(dest.c_str(), nullptr)) {
            SetFileAttributesW(dest.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
            if (libarc::Extract(file, dest, nullptr, stop, lib)) return true;
            if (spaceLimit) { err = full; return false; }
            if (job.Cancelled()) return false;
        }
        std::wstring why = av::ReadableError(pr.errTail);
        err = why.empty() ? std::wstring(L"tar.exe couldn't open this archive") : why;
        return false;
    }
    return true;
}

// What comes out of an archive from the internet is from the internet too. Explorer marks it the same way.
void MarkUnpacked(const std::wstring& dir, const std::string& mark, int depth = 0) {
    if (mark.empty() || depth > 64) return;
    WIN32_FIND_DATAW fd{};
    HANDLE search = FindFirstFileW(extract::Join(dir, L"*").c_str(), &fd);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        const auto path = extract::Join(dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { MarkUnpacked(path, mark, depth + 1); continue; }
        const bool locked = fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY;
        if (locked) SetFileAttributesW(path.c_str(), fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
        WriteZoneMark(path, mark);
        if (locked) SetFileAttributesW(path.c_str(), fd.dwFileAttributes);
    } while (FindNextFileW(search, &fd));
    FindClose(search);
}

bool RunExtract(const std::wstring& file, bool here, Handle& job, Result& r, std::wstring& err) {
    job.Progress(-1, L"Extracting…");
    std::wstring dir = DirOf(file);
    if (dir.size() == 2 && dir[1] == L':') dir += L"\\";
    extract::DirectoryChain root;
    if (!root.Open(dir)) { err = L"Choose a destination without folder links"; return false; }
    const auto stage = extract::StageName(dir);
    if (stage.empty() || !CreateDirectoryW(stage.c_str(), nullptr)) {
        err = L"The folder of the archive can't be written to";
        return false;
    }
    // Hidden so File Explorer and sync clients don't show a half-extracted folder; items moved out keep their own attributes.
    SetFileAttributesW(stage.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
    auto discard = [&] {
        if (extract::RemoveStage(stage)) return;
        r.info.push_back(L"Incomplete extraction left at " + stage);
        if (!err.empty()) err += L" ";
        err += L"Incomplete extraction left at " + stage;
    };
    if (!Untar(file, stage, job, err)) { discard(); return false; }
    uint64_t remaining = extract::kTotalBytes;
    size_t entries = 0;
    std::vector<std::wstring> top;
    if (!extract::InspectStage(stage, remaining, entries, 0, &top)) {
        err = L"The archive contains links, unsupported paths or exceeds the extraction limits";
        discard();
        return false;
    }
    if (top.empty()) {
        err = L"The archive is empty";
        discard();
        return false;
    }

    MarkUnpacked(stage, ReadZoneMark(file));
    job.Progress(-1, L"Moving extracted files…");
    const auto keep = [&] {
        err = L"Moved " + std::to_wstring(r.outputs.size()) + L" of " + std::to_wstring(top.size()) +
              L" items. Remaining files are in " + stage;
        r.info.push_back(err);
    };
    if (!here) {
        if (!job.Cancelled() && extract::SafeComponent(ArchiveStem(file))) {
            const auto output = extract::Publish(stage, extract::Join(dir, ArchiveStem(file)));
            if (!output.empty()) { r.outputs.push_back(output); return true; }
        }
        keep();
        return false;
    }
    {
        extract::DirectoryChain stagePin;
        if (!stagePin.Pin(stage)) { keep(); return false; }
        for (const auto& item : top) {
            if (job.Cancelled()) break;
            const auto output = extract::Publish(extract::Join(stage, item), extract::Join(dir, item));
            if (output.empty()) r.info.push_back(L"Could not move " + item);
            else r.outputs.push_back(output);
        }
    }
    if (r.outputs.size() != top.size()) { keep(); return false; }
    if (!RemoveDirectoryW(stage.c_str())) r.info.push_back(L"Could not remove the empty staging folder " + stage);
    return true;
}

// ---------------------------------------------------------------- images and PDF
// The ONE place the headless functions plug in (src/edit/edit_quick.h, the same Job handle): the action -> the call, what
// was written -> r.outputs. They never overwrite (edit::QuickOutputPath, "<out>.part" until complete).
struct ImgSpec { const wchar_t* id; const wchar_t* what; const wchar_t* format; float scale; int longSide; int rotate; bool strip; int quality; };
const ImgSpec kImg[] = {
    {L"image.jpg", L"converted", L"jpg", 0, 0, 0, false, 0},
    {L"image.png", L"converted", L"png", 0, 0, 0, false, 0},
    {L"image.webp", L"converted", L"webp", 0, 0, 0, false, 0},
    {L"image.avif", L"converted", L"avif", 0, 0, 0, false, 0},
    {L"image.half", L"resized", L"", 0.5f, 0, 0, false, 0},
    {L"image.1080", L"resized", L"", 0, 1080, 0, false, 0},
    {L"image.2048", L"resized", L"", 0, 2048, 0, false, 0},
    {L"image.compress", L"compressed", L"", 0, 0, 0, false, 75},   // a lossless picture becomes a JPEG (PNG if it has transparency)
    {L"image.strip", L"clean", L"", 0, 0, 0, true, 0},
    {L"image.left", L"rotated", L"", 0, 0, 3, false, 0},
    {L"image.right", L"rotated", L"", 0, 0, 1, false, 0},
};

// The picture's pixel format has an alpha channel (header only, through WIC; unknown formats count as opaque).
bool MayBeTransparent(const std::wstring& f) {
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    ComPtr<IWICComponentInfo> ci;
    ComPtr<IWICPixelFormatInfo2> pi;
    WICPixelFormatGUID pf{};
    BOOL alpha = FALSE;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
           SUCCEEDED(wic->CreateDecoderFromFilename(f.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
           SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetPixelFormat(&pf)) && SUCCEEDED(wic->CreateComponentInfo(pf, &ci)) &&
           SUCCEEDED(ci.As(&pi)) && SUCCEEDED(pi->SupportsTransparency(&alpha)) && alpha;
}

bool RunImagePdf(const std::wstring& action, const std::vector<std::wstring>& files, Handle& job, Result& r, std::wstring& err) {
    if (files.empty()) { err = L"no files"; return false; }
    const std::wstring& f = files[0];
    for (auto& s : kImg) {
        if (action != s.id) continue;
        edit::QuickImageOptions o;
        o.format = s.format;
        o.scale = s.scale;
        o.longSide = s.longSide;
        o.rotate = s.rotate;
        o.strip = s.strip;
        o.quality = s.quality;
        if (s.quality && o.format.empty()) {   // Compress: lossy formats stay; lossless ones become JPEG unless they can be transparent
            std::wstring e = ExtOfPath(f);
            bool lossy = e == L"jpg" || e == L"jpeg" || e == L"jpe" || e == L"jfif" || e == L"webp" || e == L"avif" || e == L"heic" || e == L"heif";
            if (!lossy && !MayBeTransparent(f)) o.format = L"jpg";   // with an alpha channel QuickImage keeps PNG
        }
        std::wstring out = edit::QuickOutputPath(f, s.what, edit::QuickImageExtension(f, o));
        if (!edit::QuickImage(f, o, out, job, err)) return false;
        if (s.quality && !KeepIfSmaller(f, out, r)) return true;
        if (const unsigned n = edit::QuickImageFrames(f); n > 1)
            r.info.push_back(NameOf(f) + Format(L"\tIt has %u pictures. Only the first one was used.", n));
        r.outputs.push_back(out);
        return true;
    }
    std::vector<std::wstring> outs;
    bool ok = false;
    if (action == L"image.pdf" || action == L"image.combine") {
        std::wstring out = edit::QuickOutputPath(f, action == L"image.pdf" ? L"converted" : L"combined", L"pdf");
        ok = edit::ImagesToPdf(action == L"image.pdf" ? std::vector<std::wstring>{f} : files, out, {}, job, err);
        if (ok) outs.push_back(out);
    } else if (action == L"pdf.merge") {
        std::wstring out = edit::QuickOutputPath(f, L"merged", L"pdf");
        ok = edit::PdfMerge(files, out, job, err);
        if (ok) outs.push_back(out);
    } else if (action == L"pdf.split") {
        ok = edit::PdfSplit(f, edit::PdfSplitSpec{}, L"", outs, job, err);
    } else if (action == L"pdf.left" || action == L"pdf.right") {
        std::wstring out = edit::QuickOutputPath(f, L"rotated", L"pdf");
        ok = edit::PdfRotate(f, action == L"pdf.left" ? 3 : 1, out, job, err);
        if (ok) outs.push_back(out);
    } else if (action == L"pdf.strip") {
        std::wstring out = edit::QuickOutputPath(f, L"no metadata", L"pdf");
        ok = edit::PdfRemoveMetadata(f, out, job, err);
        if (ok) outs.push_back(out);
    } else if (action == L"pdf.png") {
        ok = edit::PdfToPng(f, 150, L"", outs, job, err);
    } else {
        err = L"Pluto doesn't know this action";
        return false;
    }
    r.outputs.insert(r.outputs.end(), outs.begin(), outs.end());
    return ok;
}

} // namespace

bool TakesAll(const std::wstring& action) { return action == L"image.combine" || action == L"pdf.merge"; }

bool RunAll(const std::wstring& action, const std::vector<std::wstring>& files, Handle& job, Result& r, std::wstring& err) {
    return RunImagePdf(action, files, job, r, err);
}

bool RunOne(const std::wstring& action, const std::wstring& file, Handle& job, Result& r, std::wstring& err) {
    if (const AvSpec* sp = AvSpecOf(action)) return RunAv(*sp, file, job, r, err);
    if (action == L"audio.key") return RunKey(file, job, r, err);
    if (action == L"model.snapshot") return RunPicture(file, L"snapshot", 2048, job, r, err);
    if (action == L"unreal.extract") return RunPicture(file, L"texture", 4096, job, r, err);
    if (action == L"font.install") return RunFont(file, job, r, err);
    if (action == L"archive.here" || action == L"archive.folder") return RunExtract(file, action == L"archive.here", job, r, err);
    const qa::Action* a = qa::Find(action.c_str());
    if (a && a->w2) return RunImagePdf(action, {file}, job, r, err);
    err = L"Pluto doesn't know this action";
    return false;
}

} // namespace glimpse::app::job
#endif
