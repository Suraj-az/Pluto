// Pluto - Quick Edit video & audio editor: the Export panel's catalogue (formats, resolutions, size estimate) and the
// one-time query of the bundled ffmpeg's encoders. Only data and arithmetic here, no UI and no process work besides
// `ffmpeg -encoders` (about 50 ms, once per process, on the editor's background thread).
#include "core/deps.h"
#include "edit/edit_av.h"
#include <algorithm>
#include <cmath>
#include <set>

namespace glimpse::edit::av {

// ================================================================================================ encoders
static std::mutex g_encMx;
static std::set<std::string> g_enc;
static bool g_encProbed = false;

void ProbeEncoders(const std::function<bool()>& cancelled) {
    { std::lock_guard<std::mutex> l(g_encMx); if (g_encProbed) return; }
    std::string list;
    ProcResult r = RunProcess(FfmpegExe(), {L"-hide_banner", L"-encoders"},
                              [&](const char* d, size_t n) { list.append(d, n); return true; }, cancelled);
    if (r.cancelled || !r.Ok()) return;
    std::set<std::string> names;
    size_t p = 0;
    while (p < list.size()) {
        size_t e = list.find('\n', p);
        if (e == std::string::npos) e = list.size();
        // " V....D libx264   description" : flags (6 chars), name
        if (e - p > 8 && list[p] == ' ' && (list[p + 1] == 'V' || list[p + 1] == 'A') && list[p + 7] == ' ') {
            size_t b = p + 8;
            while (b < e && list[b] == ' ') ++b;
            size_t x = b;
            while (x < e && list[x] != ' ') ++x;
            if (x > b) names.insert(list.substr(b, x - b));
        }
        p = e + 1;
    }
    std::lock_guard<std::mutex> l(g_encMx);
    g_enc = std::move(names);
    g_encProbed = !g_enc.empty();
}

bool EncodersProbed() { std::lock_guard<std::mutex> l(g_encMx); return g_encProbed; }

bool HasEncoder(const char* name) {
    std::lock_guard<std::mutex> l(g_encMx);
    return !g_encProbed || g_enc.count(name) > 0;
}

// ================================================================================================ formats
static bool AnyEncoder(const char* needs) {
    if (!needs || !*needs) return true;
    std::string s = needs;
    size_t p = 0;
    while (p <= s.size()) {
        size_t e = s.find('|', p);
        if (e == std::string::npos) e = s.size();
        if (HasEncoder(s.substr(p, e - p).c_str())) return true;
        p = e + 1;
    }
    return false;
}

bool FormatAvailable(const ExportFormat& f) { return AnyEncoder(f.needs); }

std::wstring GroupName(FormatGroup g) {
    switch (g) {
    case FormatGroup::Video: return L"Video";
    case FormatGroup::Animation: return L"Animation";
    case FormatGroup::Pictures: return L"Pictures";
    case FormatGroup::Audio: return L"Audio";
    }
    return {};
}

const std::vector<ExportFormat>& ExportFormats() {
    static const std::vector<ExportFormat> list = [] {
        std::vector<ExportFormat> v;
        auto T = [](const wchar_t* e, Target::V tv, Target::A ta) { Target t; t.ext = e; t.v = tv; t.a = ta; return t; };
        auto add = [&](int id, FormatGroup g, const wchar_t* label, const wchar_t* ext, Target t, const char* needs, double cost) -> ExportFormat& {
            ExportFormat f;
            f.id = id; f.group = g; f.label = label; f.ext = ext; f.target = t; f.needs = needs; f.cost = cost;
            v.push_back(f);
            return v.back();
        };
        using FG = FormatGroup;
        { auto& f = add(1, FG::Video, L"MP4 (H.264)", L"mp4", T(L"mp4", Target::VH264, Target::AAac), "libx264", 1.0); f.bitrate = f.tenBit = f.gpu = true; }
        { auto& f = add(2, FG::Video, L"MP4 (H.265)", L"mp4", T(L"mp4", Target::VH265, Target::AAac), "libx265", 0.65); f.bitrate = f.tenBit = f.gpu = true; }
        { auto& f = add(3, FG::Video, L"MP4 (AV1)", L"mp4", T(L"mp4", Target::VAV1, Target::AAac), "libsvtav1|libaom-av1", 1.1); f.bitrate = f.tenBit = true; }
        {   // the streams copied into MP4 when it takes them (H.264 / AAC otherwise)
            Target t = T(L"mp4", Target::VKeep, Target::AKeep);
            t.remux = true;
            auto& f = add(25, FG::Video, L"MP4 (no re-encode)", L"mp4", t, "libx264", 1.0);
            (void)f;
        }
        { auto& f = add(4, FG::Video, L"MKV (H.264)", L"mkv", T(L"mkv", Target::VH264, Target::AAac), "libx264", 1.0); f.bitrate = f.tenBit = f.gpu = true; }
        { auto& f = add(5, FG::Video, L"MKV (H.265)", L"mkv", T(L"mkv", Target::VH265, Target::AAac), "libx265", 0.65); f.bitrate = f.tenBit = f.gpu = true; }
        { auto& f = add(6, FG::Video, L"MKV (AV1)", L"mkv", T(L"mkv", Target::VAV1, Target::AAac), "libsvtav1|libaom-av1", 1.1); f.bitrate = f.tenBit = true; }
        { auto& f = add(7, FG::Video, L"MOV (ProRes 422)", L"mov", T(L"mov", Target::VProRes, Target::APcm), "prores_ks", 147.0); f.lossless = true; }
        { auto& f = add(8, FG::Video, L"MOV (ProRes 422 HQ)", L"mov", T(L"mov", Target::VProResHQ, Target::APcm), "prores_ks", 220.0); f.lossless = true; }
        { auto& f = add(9, FG::Video, L"MOV (ProRes 4444)", L"mov", T(L"mov", Target::VProRes4444, Target::APcm), "prores_ks", 330.0); f.lossless = true; }
        { auto& f = add(23, FG::Video, L"MOV (ProRes 422 Proxy)", L"mov", T(L"mov", Target::VProResProxy, Target::APcm), "prores_ks", 45.0); f.lossless = true; }
        { auto& f = add(24, FG::Video, L"MOV (DNxHR HQ)", L"mov", T(L"mov", Target::VDnxhrHq, Target::APcm), "dnxhd", 176.0); f.lossless = true; }
        { auto& f = add(10, FG::Video, L"WebM (VP9)", L"webm", T(L"webm", Target::VVP9, Target::AOpus), "libvpx-vp9", 0.7); f.bitrate = f.tenBit = true; }
        {   // audio files only - the sound drawn as a moving waveform
            Target t = T(L"mp4", Target::VH264, Target::AAac);
            t.wave = true;
            auto& f = add(26, FG::Video, L"MP4 (waveform video)", L"mp4", t, "libx264", 0.35);
            f.bitrate = true;
        }
        { auto& f = add(11, FG::Animation, L"GIF", L"gif", T(L"gif", Target::VGif, Target::ANone), "gif", 1.0); f.animated = true; }
        { auto& f = add(12, FG::Animation, L"Animated WebP", L"webp", T(L"webp", Target::VWebP, Target::ANone), "libwebp_anim", 1.0); f.animated = true; }
        { auto& f = add(13, FG::Animation, L"APNG", L"png", T(L"apng", Target::VApng, Target::ANone), "apng", 1.0); f.animated = true; f.lossless = true; }
        { auto& f = add(14, FG::Pictures, L"PNG sequence", L"png", T(L"png", Target::VPngSeq, Target::ANone), "png", 1.0); f.seq = true; f.lossless = true; }
        { auto& f = add(15, FG::Pictures, L"JPG sequence", L"jpg", T(L"jpg", Target::VJpgSeq, Target::ANone), "mjpeg", 1.0); f.seq = true; }
        { auto& f = add(16, FG::Pictures, L"Single frame (PNG)", L"png", T(L"png", Target::VPngFrame, Target::ANone), "png", 1.0); f.frame = true; f.lossless = true; }
        { auto& f = add(17, FG::Audio, L"MP3", L"mp3", T(L"mp3", Target::VNone, Target::AMp3), "libmp3lame", 0); f.bitrate = true; }
        { auto& f = add(18, FG::Audio, L"M4A (AAC)", L"m4a", T(L"m4a", Target::VNone, Target::AAac), "aac", 0); f.bitrate = true; }
        { auto& f = add(19, FG::Audio, L"WAV", L"wav", T(L"wav", Target::VNone, Target::APcm), "pcm_s16le", 0); f.lossless = true; }
        { auto& f = add(20, FG::Audio, L"FLAC", L"flac", T(L"flac", Target::VNone, Target::AFlac), "flac", 0); f.lossless = true; }
        { auto& f = add(21, FG::Audio, L"OGG (Opus)", L"ogg", T(L"ogg", Target::VNone, Target::AOpus), "libopus", 0); f.bitrate = true; }
        { auto& f = add(22, FG::Audio, L"OGG (Vorbis)", L"ogg", T(L"ogg", Target::VNone, Target::AVorbis), "libvorbis", 0); f.bitrate = true; }
        return v;
    }();
    return list;
}

const ExportFormat* FindFormat(int id) {
    for (auto& f : ExportFormats()) if (f.id == id) return &f;
    return nullptr;
}

const std::vector<Resolution>& Resolutions() {
    static const std::vector<Resolution> r = {
        {L"Original", 0, 0},          {L"8K", 7680, 4320},          {L"4K UHD", 3840, 2160},     {L"2K QHD", 2560, 1440},
        {L"Full HD", 1920, 1080},     {L"HD", 1280, 720},           {L"SD", 854, 480},           {L"360p", 640, 360},
        {L"Portrait Full HD", 1080, 1920}, {L"Portrait 4:5", 1080, 1350}, {L"Square", 1080, 1080}, {L"Custom…", -1, -1}};
    return r;
}

// ================================================================================================ presets
// The Export panel's "Presets" list. Keep it ONE table: also the editing presets (ProRes / DNxHR, remux, fix VFR, WAV 24-bit,
// MP3 320, loudness targets ...) here; add fields to ExportPreset when a preset needs more than these.
const std::vector<ExportPreset>& ExportPresets() {
    static const std::vector<ExportPreset> p = {
        //  label                          hint                 fmt  w     h     fps  fit  q   MB   colours icon
        {L"Reels / Shorts / TikTok",       L"1080 × 1920",      1, 1080, 1920, 30,  1,  75, 0,   0,  L''},
        {L"YouTube 1080p",                 L"1920 × 1080",      1, 1920, 1080, 0,   0,  80, 0,   0,  L''},
        {L"YouTube 4K",                    L"3840 × 2160",      1, 3840, 2160, 0,   0,  85, 0,   0,  L''},
        {L"Square post",                   L"1080 × 1080",      1, 1080, 1080, 30,  1,  75, 0,   0,  L''},
        {L"GIF",                           L"480 px · 15 fps",  11, 480, 0,    15,  0,  -1, 0,   128, L''},
        {L"Audio only (MP3)",              L"",                 17, 0,   0,    0,   0,  70, 0,   0,  L''},
        {L"Email / chat (fit in 8 MB)",    L"H.264 · 2 passes", 1, 1280, 720,  0,   0,  -1, 8,   0,  L''},
        {L"Discord (fit in 25 MB)",        L"H.264 · 2 passes", 1, 1920, 1080, 0,   0,  -1, 25,  0,  L''},
        // Converter presets. Columns after the icon: scale, audio kbps, sample rate, WAV bits, loudness.
        {L"ProRes 422 (editing)",          L"MOV · 10-bit",     7,  0,   0,    0,   0,  -1, 0,   0,  L''},
        {L"ProRes Proxy (half size)",      L"MOV · ½ size",     23, 0,   0,    0,   0,  -1, 0,   0,  L'', 0.5f},
        {L"DNxHR HQ (editing)",            L"MOV · 8-bit 4:2:2", 24, 0,  0,    0,   0,  -1, 0,   0,  L''},
        {L"Remux to MP4",                  L"no re-encode",     25, 0,   0,    0,   0,  -1, 0,   0,  L''},
        {L"Fix variable frame rate",       L"constant fps",     1,  0,   0,    -1,  0,  80, 0,   0,  L''},
        {L"PNG image sequence",            L"name_0001.png",    14, 0,   0,    0,   0,  -1, 0,   0,  L''},
        {L"WAV 48 kHz / 24-bit",           L"PCM",              19, 0,   0,    0,   0,  -1, 0,   0,  L'', 0, 0, 48000, 24},
        {L"MP3 320 kbps",                  L"",                 17, 0,   0,    0,   0,  -1, 0,   0,  L'', 0, 320},
        {L"Loudness −14 LUFS (streaming)", L"YouTube · Spotify", 0, 0,   0,    0,   0,  -1, 0,   0,  L'', 0, 0, 0, 0, -14},
        {L"Loudness −16 LUFS (podcast)",   L"Podcasts",         0,  0,   0,    0,   0,  -1, 0,   0,  L'', 0, 0, 0, 0, -16},
        {L"Loudness −23 LUFS (broadcast)", L"EBU R128",         0,  0,   0,    0,   0,  -1, 0,   0,  L'', 0, 0, 0, 0, -23},
    };
    return p;
}

int FitBitrate(double mb, double seconds, int audioKbps) {
    // 4 % for the container and the encoder overshooting; never below a watchable 100 kbps
    double bits = mb * 1024 * 1024 * 8 * 0.96;
    double kbps = bits / std::max(0.1, seconds) / 1000.0 - audioKbps;
    return (int)std::max(100.0, std::floor(kbps));
}
int FitAudioBitrate(double mb, double seconds) {
    double kbps = mb * 1024 * 1024 * 8 * 0.97 / std::max(0.1, seconds) / 1000.0;   // audio containers add very little
    return (int)std::clamp(std::floor(kbps), 32.0, 320.0);
}

double ConstantRate(double fps) {
    static const double common[] = {23.976, 24, 25, 29.97, 30, 48, 50, 59.94, 60, 120};
    if (!(fps > 0)) return 30;
    double best = 0, bd = 1e9;
    for (double c : common) { double d = std::fabs(fps / c - 1); if (d < bd) { bd = d; best = c; } }
    return bd < 0.03 ? best : std::clamp(std::round(fps), 1.0, 240.0);
}

std::wstring OutputPattern(const std::wstring& path, const wchar_t* ext) {
    size_t dot = path.find_last_of(L'.'), slash = path.find_last_of(L"\\/");
    std::wstring stem = (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) ? path : path.substr(0, dot);
    return stem + L"_%04d." + ext;
}

// ================================================================================================ estimate
// Grain and movement decide the size more than anything else, and the original's own bit rate shows how much of them there is.
double PictureEffort(const Source& s) {
    if (s.seq || s.image || !s.hasVideo || s.intraOnly || s.duration <= 0 || s.width <= 0 || s.fps <= 0) return 1;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(s.path.c_str(), GetFileExInfoStandard, &fa)) return 1;
    const double bits = double((uint64_t(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow) * 8 / s.duration - (s.hasAudio ? 160e3 : 0);
    const double codec = s.vcodec == "h264" ? 1 : s.vcodec == "hevc" || s.vcodec == "vp9" ? .6 : s.vcodec == "av1" ? .5 : s.vcodec == "mpeg4" || s.vcodec == "mpeg2video" ? 1.8 : 0;
    if (codec <= 0 || bits <= 0) return 1;
    return std::clamp(std::pow(bits / (double(s.width) * s.height * s.fps) / codec / .11, .75), .3, 6.);
}

std::wstring EstimateText(const ExportFormat& f, const Settings& st, int w, int h, double fps, double seconds, bool audio, double* bytesOut, const SizeHint& hint) {
    double q = std::clamp(st.quality, 0, 100);
    double videoBps = 0, audioBps = 0, bytes = 0;
    double px = double(std::max(w, 2)) * std::max(h, 2);
    int aq = st.audioKbps > 0 ? st.audioKbps : 0;
    if (f.group == FormatGroup::Audio || audio) {
        const double pcm = (st.sampleRate > 0 ? st.sampleRate : hint.rate) / 1000. * hint.channels * (st.pcmBits > 0 ? st.pcmBits : 16), mono = hint.channels == 1 ? .6 : 1;
        double kb;
        switch (f.target.a) {
        case Target::AAac: kb = aq ? aq : (q >= 85 ? 256 : q >= 60 ? 192 : q >= 35 ? 160 : 128); break;
        case Target::AMp3: kb = aq ? aq : std::lround(245 - q * 1.45) * mono; break;   // V0 245 .. V9 ~65 kbps
        case Target::AOpus: kb = aq ? aq : (q >= 80 ? 192 : q >= 50 ? 128 : 96); break;
        case Target::AVorbis: kb = aq ? aq : (64 + q * 1.9) * mono; break;
        case Target::AFlac: kb = hint.lossy ? pcm * 1.5 * .72 : pcm * .6; break;   // decoded sound is kept with 24 bits
        case Target::APcm: kb = pcm; break;
        default: kb = 160; break;
        }
        if (f.group == FormatGroup::Video && !f.lossless) kb = std::min(kb, 192.0);
        if (f.group == FormatGroup::Video && f.lossless) kb = pcm;
        audioBps = kb * 1000;
        if (f.group == FormatGroup::Audio) { bytes = audioBps / 8 * seconds; if (bytesOut) *bytesOut = bytes; }
    }
    if (f.group != FormatGroup::Audio) {
        if (f.seq || f.frame) {
            double perFrame = f.target.v == Target::VJpgSeq ? px * (0.05 + q / 100.0 * 0.45) : px * 1.5;   // bytes
            double frames = f.frame ? 1 : std::max(1.0, fps * seconds);
            bytes = perFrame * frames;
            if (bytesOut) *bytesOut = bytes;
            std::wstring n = f.frame ? L"" : Format(L"%d files, ", (int)std::lround(frames));
            double mb = bytes / 1048576.0;
            return n + L"about " + (mb >= 1000 ? Format(L"%.1f GB", mb / 1024) : mb >= 10 ? Format(L"%.0f MB", mb) : Format(L"%.1f MB", mb));
        }
        if (f.animated) {
            double bpp = f.target.v == Target::VGif ? 0.06 : f.target.v == Target::VWebP ? 0.012 + q / 100.0 * 0.05 : 0.5;
            videoBps = px * fps * bpp * 8;
        } else if (f.lossless) {
            videoBps = (f.cost * 1e6) * (px / (1920.0 * 1080.0)) * ((fps > 0 ? fps : 30) / 29.97);   // ProRes ~ cost Mbit/s at 1080p29.97
        } else if (st.targetKbps > 0) videoBps = st.targetKbps * 1000.0;
        else {
            double crf = 36 - q * 0.21;
            double bpp = 0.08 * f.cost * hint.effort * std::pow(2.0, (23 - crf) / 6.0);
            videoBps = px * (fps > 0 ? fps : 30) * bpp;
        }
        bytes = (videoBps + audioBps) / 8 * seconds;
        if (bytesOut) *bytesOut = bytes;
    }
    double mb = bytes / 1048576.0;
    std::wstring size = mb >= 1000 ? Format(L"%.1f GB", mb / 1024) : mb >= 10 ? Format(L"%.0f MB", mb) : mb >= 1 ? Format(L"%.1f MB", mb) : Format(L"%.0f KB", bytes / 1024);
    double bps = videoBps + audioBps;
    std::wstring rate = bps >= 1e6 ? Format(L"%.1f Mbps", bps / 1e6) : Format(L"%.0f kbps", bps / 1e3);
    return L"about " + size + L" · about " + rate;
}

} // namespace glimpse::edit::av
