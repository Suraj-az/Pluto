// Pluto - Quick Edit video editor: per-clip look (adjust + filters), zoom / pan, rendered copies of clips (speed /
// reverse) and the ducking gain curve.
//
// Why the look is three clamped steps: the preview draws it with Direct2D colour matrices and the export with ffmpeg
// (lutrgb, colorchannelmixer, lutrgb). Both clamp after every step, so splitting the look into "per channel gain + offset",
// "3x3 mix", "per channel again" makes the two give the same picture (an offset folded into one matrix would be clipped
// at a different moment by ffmpeg than by Direct2D).
//
// Why clips are rendered: mpv's EDL plays every part forwards at 1x. A clip at another speed or backwards is rendered once
// (small, on a worker) and the EDL plays that file - so the preview has the export's timing. Reversing needs all frames
// of a range in memory, so it runs in chunks of a few seconds (each reversed on its own, then joined in reverse order).
#include "core/deps.h"
#include "edit/edit_av.h"
#include <algorithm>
#include <cmath>

namespace glimpse::edit::av {
using namespace detail;

// ================================================================================================ look
const wchar_t* FilterName(int f) {
    switch (f) {
    case kFilterBW: return L"Black & white";
    case kFilterWarm: return L"Warm";
    case kFilterCool: return L"Cool";
    case kFilterVivid: return L"Vivid";
    case kFilterFade: return L"Fade";
    case kFilterVintage: return L"Vintage";
    case kFilterGreen: return L"Green tint";
    case kFilterMagenta: return L"Magenta tint";
    case kFilterShadows: return L"Lift shadows";
    case kFilterHighlights: return L"Soften highlights";
    case kFilterSharpen: return L"Sharpen";
    case kFilterBlur: return L"Blur";
    default: return L"None";
    }
}

bool LookStage::Identity() const {
    for (int i = 0; i < 3; ++i) if (std::fabs(gain[i] - 1) > 1e-5f || std::fabs(off[i]) > 1e-5f) return false;
    return true;
}

bool LookStages::MixIdentity() const {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) if (std::fabs(m[r][c] - (r == c ? 1.f : 0.f)) > 1e-5f) return false;
    return true;
}

static void MatMul(const float a[3][3], const float b[3][3], float out[3][3]) {
    float t[3][3];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) t[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c];
    memcpy(out, t, sizeof t);
}

LookStages ComputeLook(const Look& lk) {
    LookStages s;
    float a = std::clamp(lk.amount, 0.f, 1.f);
    int f = lk.filter;
    // ---- step A: exposure, temperature, contrast, brightness:  x' = k * (g * x - 0.5) + 0.5 + b
    float e = std::pow(2.f, std::clamp(lk.expo, -2.f, 2.f));
    float t = std::clamp(lk.temp, -1.f, 1.f);
    float g[3] = {e * (1 + 0.10f * t), e * (1 + 0.015f * t), e * (1 - 0.12f * t)};
    // Positive tint moves toward magenta, negative toward green.
    float tint = std::clamp((f == kFilterGreen ? a : f == kFilterMagenta ? -a : 0.f) - lk.tint, -1.f, 1.f);
    if (tint != 0) {
        g[0] *= 1 - 0.08f * tint; g[1] *= 1 + 0.12f * tint; g[2] *= 1 - 0.08f * tint;
    }
    if (f == kFilterWarm) { g[0] *= 1 + 0.08f * a; g[1] *= 1 + 0.02f * a; g[2] *= 1 - 0.12f * a; }
    if (f == kFilterCool) { g[0] *= 1 - 0.08f * a; g[2] *= 1 + 0.10f * a; }
    float k = 1 + 0.8f * std::clamp(lk.contrast, -1.f, 1.f);
    if (f == kFilterVivid) k *= 1 + 0.12f * a;
    if (f == kFilterVintage) k *= 1 - 0.08f * a;
    float b = 0.25f * std::clamp(lk.bright, -1.f, 1.f);
    for (int i = 0; i < 3; ++i) { s.a.gain[i] = k * g[i]; s.a.off[i] = 0.5f * (1 - k) + b; }
    // ---- step B: saturation (towards Rec. 709 luma), black & white, sepia
    float sat = 1 + std::clamp(lk.sat, -1.f, 1.f);
    if (f == kFilterVivid) sat *= 1 + 0.35f * a;
    if (f == kFilterFade) sat *= 1 - 0.3f * a;
    if (f == kFilterVintage) sat *= 1 - 0.2f * a;
    if (f == kFilterBW) sat *= 1 - a;
    const float L[3] = {0.2126f, 0.7152f, 0.0722f};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) s.m[r][c] = (r == c ? sat : 0.f) + (1 - sat) * L[c];
    if (f == kFilterVintage) {
        const float sep[3][3] = {{0.393f, 0.769f, 0.189f}, {0.349f, 0.686f, 0.168f}, {0.272f, 0.534f, 0.131f}};
        float v = 0.6f * a, mix[3][3];
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) mix[r][c] = (r == c ? 1 - v : 0.f) + v * sep[r][c];
        MatMul(mix, s.m, s.m);
    }
    // ---- step C: lifted blacks / lowered whites (fade, vintage)
    if (f == kFilterShadows || f == kFilterHighlights) for (int i = 0; i < 3; ++i) {
        s.c.gain[i] = 1 - 0.24f * a;
        if (f == kFilterShadows) s.c.off[i] = 0.24f * a;
    }
    if (f == kFilterFade) for (int i = 0; i < 3; ++i) { s.c.gain[i] = 1 - 0.18f * a; s.c.off[i] = 0.11f * a; }
    if (f == kFilterVintage) {
        float lift[3] = {0.08f, 0.06f, 0.03f};
        for (int i = 0; i < 3; ++i) { s.c.gain[i] = 1 - 0.14f * a; s.c.off[i] = lift[i] * a; }
    }
    // Map black and white independently after the preset. Compose into
    // stage C so playback, transition renders and export share one transform.
    const float low = 0.24f * lk.shadows, high = 0.24f * lk.highlights;
    for (int i = 0; i < 3; ++i) {
        s.c.gain[i] *= 1 + high - low;
        s.c.off[i] = s.c.off[i] * (1 + high - low) + low;
    }
    return s;
}

static std::wstring LutOf(const LookStage& st) {
    std::wstring r = L"lutrgb=";
    const wchar_t* ch[3] = {L"r", L"g", L"b"};
    for (int i = 0; i < 3; ++i) {
        if (i) r += L":";
        // lutrgb clips the result to the format's range by itself
        r += std::wstring(ch[i]) + L"=val*" + Fmt(st.gain[i], 6) + (st.off[i] >= 0 ? L"+" : L"-") + Fmt(std::fabs(st.off[i]), 6) + L"*maxval";
    }
    return r;
}

std::wstring LookFilterChain(const Look& l) {
    if (!l.On()) return {};
    LookStages s = ComputeLook(l);
    std::vector<std::wstring> f;
    if (!s.a.Identity()) f.push_back(LutOf(s.a));
    if (!s.MixIdentity()) {
        const wchar_t* n[3][3] = {{L"rr", L"rg", L"rb"}, {L"gr", L"gg", L"gb"}, {L"br", L"bg", L"bb"}};
        std::wstring m = L"colorchannelmixer=";
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) m += (r || c ? L":" : L"") + std::wstring(n[r][c]) + L"=" + Fmt(s.m[r][c], 6);
        f.push_back(m);
    }
    if (!s.c.Identity()) f.push_back(LutOf(s.c));
    // gblur uses the same radius for half-size colour planes, which would smear colours twice as far: full-size planes first.
    // Three steps come close to the Gaussian the preview draws.
    if (l.Blur() > 0)
        f.push_back(L"format=yuv444p|yuv444p10le|yuv444p12le|gbrp|gbrp10le|gbrp12le|yuva444p|yuva444p10le|rgba,gblur=steps=3:sigma=" + Fmt(10 * l.Blur(), 3));
    if (l.Sharpen() > 0)
        f.push_back(L"unsharp=3:3:" + Fmt(1.5 * l.Sharpen(), 3) + L":3:3:0");
    return Join(f);
}

// ================================================================================================ zoom / pan
void KenBurns::Clamp(float& cx, float& cy, float z) {
    z = std::max(1.f, z);
    float h = 0.5f / z;
    cx = std::clamp(cx, h, 1 - h);
    cy = std::clamp(cy, h, 1 - h);
}

void KenBurns::At(double u, float& cx, float& cy, float& z) const {
    float k = (float)std::clamp(u, 0.0, 1.0);
    // Both ends are valid views and the zoom moves linearly: every view in between stays inside the frame (the edge limit
    // 1 / (2 z) is convex in the time, the centre's path is a straight line above it).
    float ax = x0, ay = y0, bx = x1, by = y1;
    Clamp(ax, ay, z0);
    Clamp(bx, by, z1);
    z = std::max(1.f, z0 + (z1 - z0) * k);
    cx = ax + (bx - ax) * k;
    cy = ay + (by - ay) * k;
}

// ================================================================================================ rendered clips
static std::wstring Atempo(double sp) {
    std::wstring r;
    while (sp < 0.5) { r += L",atempo=0.5"; sp /= 0.5; }
    while (sp > 2.0) { r += L",atempo=2.0"; sp /= 2.0; }
    if (std::fabs(sp - 1) > 1e-6) r += L",atempo=" + Fmt(sp, 5);
    return r;
}

// One piece [a, a + d) of the source: optionally reversed, optionally at speed sp (picture + sound), into outFile.
static bool RenderPiece(const Source& s, double a, double d, bool reverse, double sp, const ClipRenderSpec& spec, int pw, int ph,
                        double fps, const std::wstring& outFile, const std::function<bool()>& cancelled, std::wstring& err) {
    std::vector<std::wstring> args = {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y"};
    std::string list;
    std::wstring lp = outFile + L".txt";
    const double lead = SourceInput(s, a, d, args, list, lp, s.fps > 0 ? s.fps : 25);
    if (!list.empty() && !WriteTextFile(lp, list)) { err = L"couldn't write a temporary file"; return false; }
    bool aud = s.hasAudio && !s.seq;
    if (!aud) AddAll(args, {L"-f", L"lavfi", L"-i", L"anullsrc=r=48000:cl=stereo"});
    double outLen = d / sp;
    std::wstring g;
    if (s.hasVideo) {
        g = L"[0:v:0]" + CutLead(lead, false) + L"setpts=PTS-STARTPTS";
        if (reverse) g += L",reverse";
        if (sp != 1) g += L",setpts=PTS/" + Fmt(sp, 5);
        if (spec.preview) g += L",fps=" + RateText(fps) + Format(L",scale=%d:%d:flags=bilinear,format=yuv420p", pw, ph);
        g += L"[v];";
    }
    g += std::wstring(aud ? L"[0:a:0]" + CutLead(lead, true) + L"aresample=async=1:first_pts=0," : L"[1:a:0]") + L"aformat=sample_fmts=fltp:sample_rates=48000:channel_layouts=stereo";
    if (aud && reverse) g += L",areverse";
    if (aud) g += Atempo(sp);
    g += L",apad[a]";
    AddAll(args, {L"-filter_complex", g});
    if (s.hasVideo) AddAll(args, {L"-map", L"[v]"});
    AddAll(args, {L"-map", L"[a]", L"-t", Fmt(outLen, 6)});
    if (spec.preview) {
        if (s.hasVideo) AddAll(args, {L"-c:v", L"libx264", L"-preset", L"ultrafast", L"-g", std::to_wstring((int)std::max(1.0, fps))});
        AddAll(args, {L"-c:a", L"aac", L"-b:a", L"96k", L"-f", L"mp4", outFile});
    } else {
        // lossless in-between copy: FFV1 keeps every bit depth / chroma layout as it is
        if (s.hasVideo) AddAll(args, {L"-c:v", L"ffv1", L"-level", L"3", L"-g", L"1", L"-slices", L"4"});
        AddAll(args, {L"-c:a", L"pcm_s16le", L"-f", L"matroska", outFile});
    }
    ProcResult r = RunProcess(FfmpegExe(), args, nullptr, cancelled);
    DeleteFileW(lp.c_str());
    if (!r.Ok()) { DeleteFileW(outFile.c_str()); if (!r.cancelled) err = FfmpegProblem(r); return false; }
    return true;
}

bool RenderClip(const Source& s, const Clip& c, const ClipRenderSpec& spec, const std::wstring& outFile,
                const std::function<bool()>& cancelled, std::wstring& err, const std::function<void(float)>& progress) {
    if (FfmpegExe().empty()) { err = MissingDepText(Dep::Ffmpeg); return false; }
    double sp = spec.applySpeed && c.speed > 0 ? c.speed : 1;
    double a = std::max(0.0, c.in), b = s.Endless() ? c.out : std::min(c.out, s.duration > 0 ? s.duration : c.out);
    if (b - a < 1e-3) { err = L"the clip is empty"; return false; }
    int w = std::max(2, s.width), h = std::max(2, s.height);
    double k = spec.preview ? std::min(1.0, double(spec.maxSide) / std::max(w, h)) : 1.0;
    int pw = std::max(2, int(w * k) / 2 * 2), ph = std::max(2, int(h * k) / 2 * 2);
    double fps = std::min(60.0, spec.fps > 0 ? spec.fps : s.fps > 0 ? s.fps : 25);
    if (!c.reverse) return RenderPiece(s, a, b - a, false, sp, spec, pw, ph, fps, outFile, cancelled, err);
    // ---- backwards: chunks from the end, each reversed, joined in order (chunk 0 = the clip's last seconds)
    const double kChunk = spec.preview ? 6.0 : 3.0;
    std::vector<std::wstring> parts;
    int n = std::max(1, (int)std::ceil((b - a) / kChunk - 1e-9));
    bool ok = true;
    for (int i = 0; i < n && ok; ++i) {
        double ce = b - i * kChunk, cs = std::max(a, ce - kChunk);
        std::wstring pf = outFile + Format(L".part%03d.%s", i, spec.preview ? L"mp4" : L"mkv");
        ok = RenderPiece(s, cs, ce - cs, true, sp, spec, pw, ph, fps, pf, cancelled, err);
        if (ok) parts.push_back(pf);
        if (progress) progress(float(i + 1) / (n + 1));
    }
    if (ok && parts.size() == 1) {
        DeleteFileW(outFile.c_str());
        ok = MoveFileExW(parts[0].c_str(), outFile.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        if (ok) parts.clear();
    } else if (ok) {
        std::string list = "ffconcat version 1.0\n";
        for (auto& p : parts) list += "file " + ConcatPath(p) + "\n";
        std::wstring lp = outFile + L".list.txt";
        ok = WriteTextFile(lp, list);
        if (ok) {
            std::vector<std::wstring> args = {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y", L"-f", L"concat", L"-safe", L"0",
                                              L"-i", lp, L"-map", L"0", L"-c", L"copy", L"-f", spec.preview ? L"mp4" : L"matroska", outFile};
            ProcResult r = RunProcess(FfmpegExe(), args, nullptr, cancelled);
            ok = r.Ok();
            if (!ok && !r.cancelled) err = FfmpegProblem(r);
        }
        DeleteFileW(lp.c_str());
    }
    for (auto& p : parts) DeleteFileW(p.c_str());
    if (!ok) DeleteFileW(outFile.c_str());
    if (progress) progress(1);
    return ok;
}

bool MaterializeReverse(Sources& ss, Edits& e, Job& job, std::vector<std::wstring>& temps, std::wstring& err) {
    int total = 0, done = 0;
    auto& clips = e.around.empty() ? e.clips : e.around;   // what the picture is built from
    for (auto& c : clips) if (c.reverse) ++total;
    if (!total) return true;
    static std::atomic<unsigned> seq{0};
    for (auto& c : clips) {
        if (!c.reverse) continue;
        if (c.src < 0 || c.src >= (int)ss.size()) { err = L"a clip lost its file"; return false; }
        if (ss.size() >= ss.capacity()) ss.reserve(ss.size() * 2 + 4);
        Source s = ss[c.src];
        if (s.Endless()) { c.reverse = false; continue; }   // a still picture looks the same backwards
        std::wstring out = TempDir() + Format(L"\\reverse-%lu-%u.mkv", GetCurrentProcessId(), seq.fetch_add(1));
        ClipRenderSpec spec;
        spec.preview = false;
        spec.applySpeed = false;
        job.Progress(0, Format(L"Reversing clip %d of %d…", done + 1, total));
        bool ok = RenderClip(s, c, spec, out, [&job] { return job.Cancelled(); }, err,
                             [&](float f) { job.Progress(0, Format(L"Reversing clip %d of %d · %.0f%%", done + 1, total, f * 100)); });
        if (!ok) { if (err.empty() && !job.Cancelled()) err = L"couldn't reverse a clip"; return false; }
        temps.push_back(out);
        Source r = s;
        r.path = out;
        r.ext = L"mkv";
        r.seq = false;
        r.seqFiles.clear();
        r.seqPattern.clear();
        r.duration = std::min(c.out, s.duration > 0 ? s.duration : c.out) - std::max(0.0, c.in);
        r.vcodec = "ffv1";
        r.acodec = "pcm_s16le";
        r.intraOnly = true;
        r.hasAudio = true;
        r.rotation = 0;
        r.start = r.vLate = r.aLate = 0;
        r.format = "matroska";
        if (s.seq) r.fps = s.fps > 0 ? s.fps : s.seqFps;
        double len = r.duration;
        ss.push_back(r);
        c.src = (int)ss.size() - 1;
        c.in = 0;
        c.out = len;
        c.reverse = false;
        ++done;
    }
    return true;
}

// ================================================================================================ ducking
// The speech curve (0..1, 100 per second on the timeline axis) becomes a gain curve on the cut-together axis: a 1 kHz
// stereo float WAV the export multiplies the ducked items with (amultiply). Single-file mode maps the cuts away.
bool WriteDuckWav(const Edits& e, const std::vector<float>& speech, double total, const std::wstring& path) {
    const int R = 1000;
    size_t n = (size_t)std::ceil((total + 1.0) * R);
    std::vector<float> g(n * 2, 1.f);
    auto speechAt = [&](double axisT) {
        double x = axisT * 100.0;
        if (x < 0 || speech.empty()) return 0.f;
        size_t i = (size_t)x;
        if (i + 1 >= speech.size()) return i < speech.size() ? speech[i] : 0.f;
        float f = float(x - i);
        return speech[i] * (1 - f) + speech[i + 1] * f;
    };
    double db = std::clamp(e.duckDb, -40.0, 0.0);
    for (size_t k = 0; k < n; ++k) {
        double t = double(k) / R, axis = t;
        if (!e.multi) {   // cut axis -> source axis
            double c = 0;
            axis = -1;
            for (auto& cl : e.clips) {
                double l = cl.out - cl.in;
                if (t < c + l) { axis = cl.in + (t - c); break; }
                c += l;
            }
        }
        float p = axis >= 0 ? speechAt(axis) : 0.f;
        float v = (float)std::pow(10.0, db * p / 20.0);
        g[k * 2] = g[k * 2 + 1] = v;
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint32_t dataBytes = uint32_t(g.size() * 4);
    struct { char riff[4]; uint32_t size; char wave[4]; char fmt[4]; uint32_t fmtSize; uint16_t tag, ch; uint32_t rate, bps; uint16_t align, bits;
             char data[4]; uint32_t dsize; } hd{{'R', 'I', 'F', 'F'}, 36 + dataBytes, {'W', 'A', 'V', 'E'}, {'f', 'm', 't', ' '}, 16, 3, 2, (uint32_t)R,
                                                (uint32_t)R * 8, 8, 32, {'d', 'a', 't', 'a'}, dataBytes};
    DWORD w = 0;
    bool ok = WriteFile(h, &hd, sizeof hd, &w, nullptr) && WriteFile(h, g.data(), dataBytes, &w, nullptr) && w == dataBytes;
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

} // namespace glimpse::edit::av
