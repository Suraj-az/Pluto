// Pluto - Quick Edit video editor: sequence mode (several clips, a timeline that grows). Model helpers, the EDL that
// mpv plays as the preview, and the export graph.
//
// Export, the two ways:
//   - lossless: every clip comes from compatible files (codec, size, rate, audio layout), nothing changes the picture or
//     the sound -> the concat demuxer copies the streams (cut points move back to keyframes, like single-file cuts).
//   - otherwise ONE ffmpeg run with filter_complex. Every clip becomes a stream of exactly ClipFrames() frames at the
//     sequence rate and size (trim + speed + fps + rotate + fit / fill / stretch + background) with sound at 48 kHz stereo
//     of exactly the same length (silence for clips without sound) - so joints never drift. Clips with a transition
//     carry L/2 extra frames on each side (real material when the source has it, else the frozen edge frame) and are
//     joined with xfade / acrossfade; the others with concat. The sequence then runs through the same tail as a single
//     file (extra tracks, global crop / rotate / resize, speed, fades, loudness, final size).
#include "edit/edit_av.h"
#include <algorithm>
#include <cmath>

namespace glimpse::edit::av {
using namespace detail;

// ================================================================================================ model
const wchar_t* TransName(int kind) {
    switch (kind) {
    case kTransDissolve: return L"Cross-dissolve";
    case kTransDipBlack: return L"Dip to black";
    case kTransDipWhite: return L"Dip to white";
    case kTransSlide: return L"Slide";
    case kTransWipe: return L"Wipe";
    default: return L"None";
    }
}

const char* TransXfade(int kind) {
    switch (kind) {
    case kTransDipBlack: return "fadeblack";
    case kTransDipWhite: return "fadewhite";
    case kTransSlide: return "slideleft";
    case kTransWipe: return "wipeleft";
    default: return "fade";
    }
}

static const Source* SrcOf(const Sources& ss, int i) { return i >= 0 && i < (int)ss.size() ? &ss[i] : nullptr; }

void SequenceFormat(const Sources& ss, const Edits& e, int& w, int& h, double& fps) {
    w = e.seq.w; h = e.seq.h; fps = e.seq.fps;
    // "The first clip" = the first video (a picture or image sequence only when there is no video at all): moving a
    // photo to the front must not turn a 1080p25 sequence into 2400x1600 at 30 fps.
    const Source* first = nullptr;
    int rot = 0;
    for (int pass = 0; pass < 2 && !first; ++pass)
        for (auto& c : e.clips) {
            const Source* s = SrcOf(ss, c.src);
            if (s && s->hasVideo && (pass == 1 || (!s->image && !s->seq))) { first = s; rot = c.rot; break; }
        }
    if (!first && !ss.empty() && ss[0].hasVideo) first = &ss[0];
    if (w <= 0 || h <= 0) {
        if (first && first->width > 0 && first->height > 0) { w = first->width; h = first->height; if (rot % 180) std::swap(w, h); }
        else { w = 1920; h = 1080; }
    }
    w = std::max(2, w / 2 * 2);
    h = std::max(2, h / 2 * 2);
    if (fps <= 0) {
        if (first && first->seq) fps = first->fps > 0 ? first->fps : first->seqFps;
        else if (first && !first->image && first->fps > 0) fps = first->fps;
        else fps = 30;
    }
    fps = std::clamp(fps, 1.0, 240.0);
}

Source GeoSource(const Sources& ss, const Edits& e) {
    if (ss.empty()) return {};
    if (!e.multi) return ss[0];
    Source g = ss[0];
    int w, h;
    double f;
    SequenceFormat(ss, e, w, h, f);
    g.width = w; g.height = h; g.fps = f; g.rotation = 0;
    g.seq = false; g.image = false;
    g.duration = e.SeqLen();
    g.hasVideo = g.hasAudio = false;
    for (auto& c : e.clips)
        if (const Source* s = SrcOf(ss, c.src)) { g.hasVideo |= s->hasVideo; g.hasAudio |= s->hasAudio; }
    return g;
}

long long ClipFrames(const Clip& c, double fps) { return std::max<long long>(1, std::llround(c.Len() * fps)); }

void PinFormat(const Sources& ss, Edits& e) {
    if (!e.multi) return;
    int w, h;
    double f;
    SequenceFormat(ss, e, w, h, f);
    e.seq.w = w; e.seq.h = h; e.seq.fps = f;
}

// The parts of the clips inside [a, b).
static std::vector<Clip> SliceClips(const std::vector<Clip>& clips, double a, double b) {
    std::vector<Clip> r;
    double s = 0;
    for (const Clip& c : clips) {
        double l = c.Len(), cs = s, ce = s + l;
        s = ce;
        double x0 = std::max(a, cs), x1 = std::min(b, ce);
        if (x1 - x0 < 1e-4) continue;
        Clip n = c;
        n.in = c.in + (x0 - cs) * c.speed;
        n.out = c.in + (x1 - cs) * c.speed;
        if (c.reverse) {
            n.in = c.out - (x1 - cs) * c.speed;
            n.out = c.out - (x0 - cs) * c.speed;
        }
        if (r.empty()) n.tin = {};
        if (x0 > cs + 1e-6) n.cutIn += x0 - cs;
        if (x1 < ce - 1e-6) n.cutOut += ce - x1;
        if (n.cutIn >= n.fadeIn) n.fadeIn = 0;       // over before this part / not begun in it
        if (n.cutOut >= n.fadeOut) n.fadeOut = 0;
        r.push_back(n);
    }
    return r;
}

Edits SliceSequence(const Edits& e, double a, double b, bool cleanJoins) {
    Edits r = e;
    r.minEnd = 0;
    Edits spans = e;
    spans.ExpandEnd();
    r.clips = SliceClips(spans.clips, a, b);
    // A transition over an edge of the part needs the clip on its other side, and as much of both as it had before.
    double from = a, to = b, at = 0;
    for (size_t i = 0; i < spans.clips.size(); at += spans.clips[i++].Len()) {
        const Clip& c = spans.clips[i];
        if (i == 0 || !c.tin.On()) continue;
        if (cleanJoins && (std::fabs(at - a) < 1e-3 || std::fabs(at - b) < 1e-3)) continue;
        const double len = std::min({c.tin.len, spans.clips[i - 1].Len(), c.Len()});
        if (at - len / 2 >= b - 1e-6 || at + len / 2 <= a + 1e-6) continue;
        from = std::min(from, at - len);
        to = std::max(to, at + len);
    }
    r.around.clear();
    r.aroundLead = 0;
    if (from < a - 1e-6 || to > b + 1e-6) { r.around = SliceClips(spans.clips, std::max(0.0, from), to); r.aroundLead = a - std::max(0.0, from); }
    for (size_t i = 0; i < r.tr.items.size();) {
        TrackItem& it = r.tr.items[i];
        it.start -= a;
        if (it.End() <= 0 || it.start >= b - a) { r.tr.items.erase(r.tr.items.begin() + i); continue; }
        if (it.start < 0) { if (it.kind != ItemKind::Image) it.in -= it.start; it.cutIn -= it.start; it.dur += it.start; it.start = 0; }
        if (it.End() > b - a) { it.cutOut += it.End() - (b - a); it.dur = b - a - it.start; }
        ++i;
    }
    // bleeps and markers are on the sequence axis too
    r.bleeps.clear();
    for (const Bleep& bl : e.bleeps) {
        double x0 = std::max(a, bl.a), x1 = std::min(b, bl.b);
        if (x1 - x0 > 1e-4) r.bleeps.push_back({x0 - a, x1 - a});
    }
    r.markers.clear();
    for (double m : e.markers) if (m > a && m < b) r.markers.push_back(m - a);
    r.fadeIn = r.fadeOut = 0;
    return r;
}

Edits TrimSequence(const Edits& e, double a, double b) {
    Edits r = SliceSequence(e, a, b);
    r.around.clear();
    r.aroundLead = 0;
    for (Clip& c : r.clips) {
        const double whole = c.cutIn + c.Len() + c.cutOut;
        if (c.kb.on && whole > 0 && (c.cutIn > 0 || c.cutOut > 0)) {
            const KenBurns k = c.kb;
            k.At(c.cutIn / whole, c.kb.x0, c.kb.y0, c.kb.z0);
            k.At(1 - c.cutOut / whole, c.kb.x1, c.kb.y1, c.kb.z1);
        }
        if (c.cutIn > 0) c.fadeIn = 0;
        if (c.cutOut > 0) c.fadeOut = 0;
        c.cutIn = c.cutOut = 0;
    }
    for (TrackItem& it : r.tr.items) {
        if (it.cutIn > 0) it.fadeIn = 0;
        if (it.cutOut > 0) it.fadeOut = 0;
        it.cutIn = it.cutOut = 0;
    }
    return r;
}

Edits SliceFrame(const Edits& e, double t) {
    Edits r;
    if (e.multi) {
        const double total = e.SeqLen(), ft = std::clamp(t, 0.0, std::max(0.0, total - 1e-3));
        r = SliceSequence(e, ft, std::min(total, ft + 0.5));
    } else {
        r = e;
        Clip c = e.clips.front();
        c.in = std::clamp(t, e.clips.front().in, e.clips.back().out);
        c.out = c.in + 0.5;
        r.clips = {c};
        r.fadeIn = r.fadeOut = 0;
    }
    r.speed = 1;
    return r;
}

double CutTotal(const Edits& e) {
    if (e.multi) return e.SeqLen();
    double d = 0;
    for (auto& c : e.clips) d += c.out - c.in;
    return d;
}

Edits SliceTimeline(const Edits& e, double a, double b, bool cleanJoins) {
    if (e.multi) {
        Edits r = SliceSequence(e, a, b, cleanJoins);
        r.fadeIn = e.fadeIn; r.fadeOut = e.fadeOut;
        return r;
    }
    // Single file: keep the parts of the segments that fall into [a, b). Everything else (items, bleeps, markers) is on
    // the source axis and follows the segments by itself.
    Edits r = e;
    r.clips.clear();
    double s = 0;
    for (const Clip& c : e.clips) {
        double l = c.out - c.in, cs = s;
        s += l;
        double x0 = std::max(a, cs), x1 = std::min(b, cs + l);
        if (x1 - x0 < 1e-4) continue;
        Clip n = c;
        n.in = c.in + (x0 - cs);
        n.out = c.in + (x1 - cs);
        r.clips.push_back(n);
    }
    return r;
}

std::vector<std::pair<double, double>> BleepSpans(const Edits& e, const std::vector<Clip>* pieces) {
    std::vector<std::pair<double, double>> out;
    if (e.bleeps.empty()) return out;
    if (e.multi && !pieces) {   // the sequence axis is the cut-together axis
        for (auto& b : e.bleeps) if (b.b > b.a) out.push_back({b.a, b.b});
        return out;
    }
    // Bleeps as ranges of source time: in single-file mode the axis is source 0's time; in sequence mode each clip
    // under a bleep contributes its own source range.
    struct SrcRange { int src; double a, b; };
    std::vector<SrcRange> sr;
    if (!e.multi) for (auto& b : e.bleeps) sr.push_back({0, b.a, b.b});
    else {
        double s = 0;
        for (const Clip& c : e.clips) {
            double l = c.Len(), cs = s;
            s += l;
            for (auto& b : e.bleeps) {
                double x0 = std::max(b.a, cs), x1 = std::min(b.b, cs + l);
                if (x1 - x0 < 1e-4) continue;
                double s0 = c.in + (x0 - cs) * c.speed, s1 = c.in + (x1 - cs) * c.speed;
                if (c.reverse) { double r0 = c.out - (s1 - c.in), r1 = c.out - (s0 - c.in); s0 = r0; s1 = r1; }
                sr.push_back({c.src, s0, s1});
            }
        }
    }
    // ... then where those source ranges land on the pieces laid end to end.
    const std::vector<Clip>& ps = pieces ? *pieces : e.clips;
    double s = 0;
    for (const Clip& p : ps) {
        double l = p.out - p.in;
        for (auto& r : sr) {
            if (r.src != p.src) continue;
            double x0 = std::max(r.a, p.in), x1 = std::min(r.b, p.out);
            if (x1 - x0 < 1e-4) continue;
            out.push_back({s + (x0 - p.in), s + (x1 - p.in)});
        }
        s += l;
    }
    std::sort(out.begin(), out.end());
    return out;
}

// ================================================================================================ preview (mpv EDL)
std::string BuildEdl(const Edits& e, const Sources& ss, const std::function<std::wstring(int)>& pathOf,
                     const std::function<std::wstring(const Clip&)>& renderOf, const std::function<bool(int, EdlJoin&)>& joinOf) {
    std::string u = "edl://";
    char num[192];
    Edits spans = e;
    spans.ExpandEnd();
    std::vector<EdlJoin> joins(spans.clips.size() + 1);
    if (joinOf)
        for (int i = 1; i < (int)e.clips.size(); ++i) { EdlJoin j; if (joinOf(i, j)) joins[i] = j; }
    for (size_t i = 0; i < spans.clips.size(); ++i) {
        const Clip& c = spans.clips[i];
        if (const EdlJoin& j = joins[i]; !j.file.empty()) {
            std::string f = WideToUtf8(j.file);
            snprintf(num, sizeof num, ",start=%.6f,length=%.6f;", j.start, j.before + j.after);
            u += "%" + std::to_string(f.size()) + "%" + f + num;
        }
        const double head = joins[i].after, tail = joins[i + 1].before;
        if (head + tail > 0 && c.Len() - head - tail < 1e-4) continue;   // the transitions cover all of it
        if (c.gap) {
            // Nested lavfi URLs are not playable in the shipped mpv EDL. Reuse
            // the same tiny local clock span, independent of the project length.
            std::string filler = WideToUtf8(pathOf(-1));
            if (filler.empty()) return {};
            for (double left = std::min(86400.0, c.Len() - head - tail); left > 1e-6; left -= 60) {
                snprintf(num, sizeof num, ",start=0,length=%.6f;", std::min(60.0, left));
                u += "%" + std::to_string(filler.size()) + "%" + filler + num;
            }
            continue;
        }
        std::wstring p = pathOf(c.src);
        double start = c.in, len = std::max(0.001, c.out - c.in);
        std::string file;
        const Source* cs = SrcOf(ss, c.src);
        if (c.NeedsRender() && cs && !cs->Endless()) {
            // Another speed / backwards: the rendered copy lasts exactly Len(); until it exists the source plays at 1x for
            // that long (the timing of everything after it stays right).
            std::wstring r = renderOf ? renderOf(c) : std::wstring();
            len = std::max(0.001, c.Len());
            if (!r.empty()) { p = r; start = 0; }
            else if (!p.empty() && cs->duration > 0) start = std::clamp(c.reverse ? c.out - len : c.in, 0.0, std::max(0.0, cs->duration - len));
        }
        if (p.empty()) {
            // Not ready yet (a picture being prepared) or no picture at all: black of the same length.
            const Source* s = SrcOf(ss, c.src);
            snprintf(num, sizeof num, "av://lavfi:color=c=black:s=320x180:r=10:d=%.3f", len + 1);
            file = num;
            if (s && s->hasAudio && !s->hasVideo) file = WideToUtf8(s->path);
            else start = 0;
        } else file = WideToUtf8(p);
        snprintf(num, sizeof num, ",start=%.6f,length=%.6f;", start + head, std::max(0.001, len - head - tail));
        u += "%" + std::to_string(file.size()) + "%" + file + num;
    }
    return u;
}

// ================================================================================================ export
static const wchar_t* WorkingFormat(const Target& t, const Settings& st, const Sources& ss, const Edits& e) {
    switch (t.v) {
    case Target::VProRes: case Target::VProResHQ: return L"yuv422p10le";
    case Target::VProRes4444: return L"yuv444p10le";
    case Target::VPngSeq: case Target::VPngFrame: case Target::VApng: case Target::VWebP: case Target::VGif: case Target::VJpgSeq:
        return L"yuv444p";
    default: break;
    }
    if (st.xo && st.tenBit) return L"yuv420p10le";
    if (t.v == Target::VH265 || (t.v == Target::VKeep && !ss.empty() && ss[0].vcodec == "hevc"))
        for (auto& c : e.clips) if (const Source* s = SrcOf(ss, c.src); s && s->bits > 8) return L"yuv420p10le";
    return L"yuv420p";
}

static std::wstring Hex(uint32_t rgb) { return Format(L"0x%06X", rgb & 0xFFFFFF); }

// Rotate, then fit the picture into W x H (+ background), square pixels, working format.
static std::wstring FitChain(const Source& s, const Clip& c, const SeqFormat& sf, int W, int H, const wchar_t* wf, const std::wstring& in,
                             const std::wstring& out, int idx) {
    std::wstring f;
    if (s.anamorphic) f += L"," + SquarePixels(s);
    switch (((c.rot % 360) + 360) % 360) {
    case 90: f += L",transpose=clock"; break;
    case 180: f += L",hflip,vflip"; break;
    case 270: f += L",transpose=cclock"; break;
    }
    // the clip's look works on its own picture (before it is fitted: bars keep their colour, the blurred copy follows it)
    std::wstring lk = LookFilterChain(c.look);
    if (!lk.empty()) f += L"," + lk;
    int sw = s.width, sh = s.height;
    if (c.rot % 180) std::swap(sw, sh);
    int fit = c.fit >= 0 ? c.fit : sf.fit;
    bool same = sw == W && sh == H;
    std::wstring rotf = f.empty() ? L"" : f.substr(1) + L",";
    if (same || fit == 2) return in + rotf + Format(L"scale=%d:%d:flags=bicubic,setsar=1,format=", W, H) + wf + out;
    std::wstring pre = in + (f.empty() ? L"null" : f.substr(1));
    if (fit == 1)
        return pre + Format(L",scale=%d:%d:force_original_aspect_ratio=increase:flags=bicubic,crop=%d:%d,setsar=1,format=", W, H, W, H) + wf + out;
    if (sf.bg == 1) {   // blurred copy of the clip behind it
        std::wstring a = Format(L"[bga%d]", idx), b = Format(L"[bgb%d]", idx), bg = Format(L"[bgc%d]", idx), fg = Format(L"[bgf%d]", idx);
        return pre + L",split" + a + b + L";" +
               a + Format(L"scale=%d:%d:force_original_aspect_ratio=increase:flags=fast_bilinear,crop=%d:%d,boxblur=luma_radius=%d:luma_power=2:chroma_radius=%d:chroma_power=2",
                          W / 4 * 2, H / 4 * 2, W / 4 * 2, H / 4 * 2, std::max(2, std::min(W, H) / 40), std::max(1, std::min(W, H) / 80)) +
               Format(L",scale=%d:%d:flags=bilinear,setsar=1", W, H) + bg + L";" +
               b + Format(L"scale=%d:%d:force_original_aspect_ratio=decrease:force_divisible_by=2:flags=bicubic,setsar=1", W, H) + fg + L";" +
               bg + fg + L"overlay=x=(W-w)/2:y=(H-h)/2,format=" + wf + out;
    }
    return pre + Format(L",scale=%d:%d:force_original_aspect_ratio=decrease:force_divisible_by=2:flags=bicubic,pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=",
                        W, H, W, H) + Hex(sf.color) + L",setsar=1,format=" + wf + out;
}

// Zoom / pan over the fitted frame. zoompan crops whole input pixels: on a 2x copy the steps are half as big (smooth
// enough for slow moves, still cheap). u runs over the clip's own frames (not the transition overlap), like the preview.
static std::wstring KenBurnsChain(const KenBurns& kb, int W, int H, double F, long long pre, long long n, const wchar_t* wf) {   // pre: frames before the clip begins (negative: cut off)
    float ax = kb.x0, ay = kb.y0, bx = kb.x1, by = kb.y1;
    KenBurns::Clamp(ax, ay, kb.z0);
    KenBurns::Clamp(bx, by, kb.z1);
    int up = double(W) * H <= 1920.0 * 1080.0 ? 2 : 1;
    std::wstring u = Format(L"clip((on-%lld)/%lld,0,1)", pre, std::max<long long>(1, n - 1));
    std::wstring z = Fmt(std::max(1.f, kb.z0), 5) + L"+(" + Fmt(kb.z1 - kb.z0, 5) + L")*" + u;
    std::wstring x = L"(" + Fmt(ax, 5) + L"+(" + Fmt(bx - ax, 5) + L")*" + u + L")*iw-iw/zoom/2";
    std::wstring y = L"(" + Fmt(ay, 5) + L"+(" + Fmt(by - ay, 5) + L")*" + u + L")*ih-ih/zoom/2";
    return Format(L"scale=%d:%d:flags=bicubic,zoompan=z='", W * up, H * up) + z + L"':x='max(0,min(iw-iw/zoom," + x + L"))':y='max(0,min(ih-ih/zoom," + y +
           Format(L"))':d=1:s=%dx%d:fps=", W, H) + RateText(F) + L",setsar=1,format=" + wf;
}

static std::wstring Atempo(double sp) {
    std::wstring r;
    while (sp < 0.5) { r += L",atempo=0.5"; sp /= 0.5; }
    while (sp > 2.0) { r += L",atempo=2.0"; sp /= 2.0; }
    if (std::fabs(sp - 1) > 1e-6) r += L",atempo=" + Fmt(sp, 5);
    return r;
}

bool BuildSequencePlan(const Sources& ss, const Edits& eIn, const Target& tIn, const Settings& st, const KeyframeSets& kf,
                       const std::wstring& outPath, const std::wstring& listPath, bool allowGpu, Plan& plan, std::wstring& err) {
    plan = Plan{};
    Edits e = eIn;
    e.ExpandEnd();
    const Target t = RemuxTarget(ss, eIn, tIn);
    int W = 0, H = 0;
    double F = 30;
    SequenceFormat(ss, e, W, H, F);
    const bool single = t.v == Target::VPngFrame;
    if (e.clips.empty()) { err = L"nothing left on the timeline"; return false; }
    for (auto& c : e.clips) if (!SrcOf(ss, c.src)) { err = L"a clip lost its file"; return false; }
    Source geo = GeoSource(ss, e);
    bool anyV = false, anyA = false;
    for (auto& c : e.clips) { const Source& s = ss[c.src]; anyV |= s.hasVideo; anyA |= s.hasAudio && !c.mute; }
    bool hasV = t.Video() && anyV;
    bool mainA = t.Audio() && anyA && !e.mute;
    bool hasA = mainA || (t.Audio() && e.tr.HasAudible());
    const bool waveV = t.wave && !hasV && hasA;
    if (!hasV && !hasA) { err = t.Video() ? L"the clips have no picture" : L"there's no audio to export"; return false; }
    std::wstring mux = Muxer(t.ext);
    if (t.v == Target::VPngSeq || t.v == Target::VPngFrame || t.v == Target::VJpgSeq) mux = L"image2";
    if (mux.empty()) { err = L"can't write ." + t.ext + L" files"; return false; }
    plan.copy = SequenceCopyStatus(ss, e, t);
    bool plain = st.outW == 0 && st.outH == 0 && st.outFps <= 0 && st.fitMB <= 0 && st.targetKbps <= 0 && st.sampleRate <= 0 && st.pcmBits <= 0;
    if (single || t.wave || (st.xo && !(t.remux && plain))) plan.copy.video = plan.copy.audio = plan.copy.lossless = false;
    auto& a = plan.args;
    AddAll(a, {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y", L"-progress", L"pipe:1", L"-nostats"});
    std::wstring fam = Family(t.ext);
    bool copyPipe = hasV ? plan.copy.video : plan.copy.audio;

    if (copyPipe) {
        // ---- lossless: concat demuxer over all pieces (touching pieces of one file merged, ins on keyframes)
        std::vector<Clip> pieces;
        for (auto& c : e.clips) {
            if (!pieces.empty() && pieces.back().src == c.src && std::fabs(pieces.back().out - c.in) < 1e-6) { pieces.back().out = c.out; continue; }
            pieces.push_back(c);
        }
        if (hasV)
            for (auto& p : pieces)
                if (p.src < (int)kf.size() && !ss[p.src].intraOnly) p.in = std::max(0.0, SnapToKeyframe(kf[p.src], p.in));
        plan.listText = "ffconcat version 1.0\n";
        for (auto& p : pieces) {
            plan.outDuration += p.out - p.in;
            plan.listText += ConcatPiece(ss[p.src], p, hasV && p.src < (int)kf.size() ? &kf[p.src] : nullptr);
        }
        AddAll(a, {L"-f", L"concat", L"-safe", L"0", L"-i", listPath});
        std::vector<std::wstring> cover;
        if (KeepsCover(ss, e, t, st)) CoverInput(ss[e.clips[0].src], 1, a, cover);
        if (hasV) AddAll(a, {L"-map", L"0:v:0", L"-c:v", L"copy"});
        if (hasA) {
            AddAll(a, {L"-map", L"0:a:0?"});
            if (plan.copy.audio) AddAll(a, {L"-c:a", L"copy"});
            else {
                AudioEncoder(geo, t, st, a);
                std::wstring af = AudioChainOf(geo, e, st, plan.outDuration, &pieces);
                if (!af.empty()) AddAll(a, {L"-af", af});
            }
        }
        if (!hasA) a.push_back(L"-an");
        if (!hasV && cover.empty()) a.push_back(L"-vn");
        a.insert(a.end(), cover.begin(), cover.end());
        AddAll(a, {L"-sn", L"-dn", L"-avoid_negative_ts", L"make_zero", L"-map_chapters", L"-1"});
        MetadataArgs(st, false, hasV, hasA, a);
    } else {
        // ---- one filter graph
        const wchar_t* wf = WorkingFormat(t, st, ss, e);
        const std::vector<Clip> part = e.clips;      // (the tail below works on the part itself)
        if (!e.around.empty()) {   // a transition over the part's edge: more is built, the rest cut off after it
            e.clips = e.around;
            for (auto& c : e.clips) if (!SrcOf(ss, c.src)) { err = L"a clip lost its file"; return false; }
        }
        const int R = 48000;
        size_t n = e.clips.size();
        // Transition lengths in frames, clamped to what both clips can carry.
        // Dips (to black / white) need no overlap: the clip before fades out over L/2, the one after fades in over L/2,
        // so the colour is reached exactly on the joint (dipOut / dipIn, frames; dipCol: 0 black 1 white).
        std::vector<long long> N(n), L(n, 0), pre(n, 0), post(n, 0), T(n), dipIn(n, 0), dipOut(n, 0);
        std::vector<int> dipInCol(n, 0), dipOutCol(n, 0);
        // Round cumulative boundaries, avoiding one rounding error per clip.
        double edge = e.around.empty() ? 0 : -e.aroundLead;
        long long frames = std::llround(edge * F);
        const long long skip = -frames;
        for (size_t i = 0; i < n; ++i) {
            edge += e.clips[i].Len();
            N[i] = std::max(1LL, std::llround(edge * F) - frames);
            frames += N[i];
        }
        for (size_t i = 1; i < n; ++i) {
            const Transition& tr = e.clips[i].tin;
            if (!tr.On()) continue;
            long long l = std::max<long long>(2, std::llround(tr.len * F));
            l = std::min({l, N[i - 1], N[i]});
            if (l < 2) continue;
            if (tr.kind == kTransDipBlack || tr.kind == kTransDipWhite) {
                dipOut[i - 1] = l / 2; dipIn[i] = l - l / 2;
                dipOutCol[i - 1] = dipInCol[i] = tr.kind == kTransDipWhite;
                continue;
            }
            L[i] = l;
            pre[i] = l / 2;
            post[i - 1] = l - l / 2;
        }
        for (size_t i = 0; i < n; ++i) T[i] = pre[i] + N[i] + post[i];
        std::wstring g;
        std::vector<std::wstring> vl(n), al(n);
        size_t input = 0;
        for (size_t i = 0; i < n; ++i) {
            const Clip& c = e.clips[i];
            const Source& s = ss[c.src];
            double sp = c.speed > 0 ? c.speed : 1;
            double want0 = c.in - pre[i] / F * sp, want1 = c.in + (N[i] + post[i]) / F * sp;
            double srcDur = s.image ? 0 : s.duration;
            double a0 = s.image ? 0 : std::max(0.0, want0);
            double a1 = srcDur > 0 ? std::min(srcDur, want1) : want1;
            double padStart = s.image ? 0 : std::max(0.0, a0 - want0) / sp;
            double total = T[i] / F;
            bool useV = !c.gap && hasV && s.hasVideo && s.vLate < a1, useA = !c.gap && mainA && s.hasAudio && !c.mute && s.aLate < a1;
            // Where the picture or the sound of the file begins later than the clip, the clip still begins there.
            const double padV = padStart + std::max(0.0, s.vLate - a0) / sp, padA = padStart + std::max(0.0, s.aLate - a0) / sp;
            double lead = 0;
            size_t k = input;
            if (useV || useA) {
                if (s.image) AddAll(a, {L"-loop", L"1", L"-framerate", RateText(F), L"-t", Fmt(total + 2.0 / F, 6), L"-i", s.path});
                else if (s.seq && s.seqPattern.empty()) {
                    std::wstring lp = listPath + Format(L"-%zu.txt", i);
                    std::string lt = "ffconcat version 1.0\n";
                    std::string dur = WideToUtf8(Fmt(1.0 / std::max(1.0, s.fps), 6));
                    for (auto& fl : s.seqFiles) lt += "file " + ConcatPath(fl) + "\nduration " + dur + "\n";
                    plan.moreLists.push_back({lp, lt});
                    if (a0 > 0.0005) AddAll(a, {L"-ss", Fmt(a0, 6)});
                    AddAll(a, {L"-t", Fmt(std::max(0.001, a1 - a0), 6), L"-f", L"concat", L"-safe", L"0", L"-i", lp});
                } else {
                    std::string dummy;
                    lead = SourceInput(s, a0, std::max(0.001, a1 - a0), a, dummy, listPath, s.fps > 0 ? s.fps : F);
                }
                ++input;
            }
            if (hasV) {
                std::wstring lbl = Format(L"[v%zu]", i);
                std::wstring src;
                if (useV) {
                    std::wstring head = Format(L"[%zu:v:0]", k) + CutLead(lead, false) + L"setpts=PTS-STARTPTS";
                    if (sp != 1) head += L",setpts=PTS/" + Fmt(sp, 5);
                    head += L",fps=" + RateText(F) + Format(L"[vr%zu];", i);
                    g += head;
                    g += FitChain(s, c, e.seq, W, H, wf, Format(L"[vr%zu]", i), Format(L"[vf%zu]", i), (int)i) + L";";
                    src = Format(L"[vf%zu]", i);
                } else {
                    g += Format(L"color=c=%s:s=%dx%d:r=%s,format=%s", Hex(e.seq.color).c_str(), W, H, RateText(F).c_str(), wf) + Format(L"[vf%zu];", i);
                    src = Format(L"[vf%zu]", i);
                }
                std::wstring ch = src;
                std::vector<std::wstring> f;
                // ONE tpad: a second tpad after a start pad loses the link's frame rate and clones with broken timestamps.
                f.push_back((padV > 0.5 / F ? L"tpad=start_mode=clone:start_duration=" + Fmt(padV, 4) + L":" : std::wstring(L"tpad=")) +
                            L"stop_mode=clone:stop_duration=" + Fmt(total + 1, 3));
                f.push_back(Format(L"trim=end_frame=%lld", T[i]));
                f.push_back(L"setpts=PTS-STARTPTS");
                if (c.kb.on && useV) f.push_back(KenBurnsChain(c.kb, W, H, F, pre[i] - std::llround(c.cutIn * F), N[i] + std::llround((c.cutIn + c.cutOut) * F), wf));
                // The fades belong to the whole clip. In a part of it the frames get the times they have in the clip for that
                // moment: ffmpeg can't start a fade before 0.
                const double whole = c.cutIn + N[i] / F + c.cutOut;
                if (c.cutIn > 0 && (c.fadeIn > 0 || c.fadeOut > 0)) f.push_back(L"setpts=PTS+" + Fmt(c.cutIn, 6) + L"/TB");
                if (c.fadeIn > 0) f.push_back(L"fade=t=in:st=" + Fmt(pre[i] / F, 4) + L":d=" + Fmt(std::min(c.fadeIn, whole), 3));
                if (c.fadeOut > 0) {
                    double d = std::min(c.fadeOut, whole);
                    f.push_back(L"fade=t=out:st=" + Fmt(pre[i] / F + whole - d, 4) + L":d=" + Fmt(d, 3));
                }
                if (c.cutIn > 0 && (c.fadeIn > 0 || c.fadeOut > 0)) f.push_back(L"setpts=PTS-" + Fmt(c.cutIn, 6) + L"/TB");
                // fade's color= option pulls the whole graph through RGB (levels shift everywhere): fade to white is a fade
                // to black between two negates instead (a LUT, exact both ways), so everything stays in the working YUV.
                auto dip = [&](bool white, const std::wstring& fd) { f.push_back(white ? L"negate," + fd + L",negate" : fd); };
                if (dipIn[i]) dip(dipInCol[i] != 0, Format(L"fade=t=in:s=0:n=%lld", dipIn[i]));
                if (dipOut[i]) dip(dipOutCol[i] != 0, Format(L"fade=t=out:s=%lld:n=%lld", T[i] - dipOut[i], dipOut[i]));
                // One time base everywhere: concat outputs AVTB, xfade refuses inputs whose time bases differ.
                f.push_back(L"settb=AVTB");
                g += ch + Join(f) + lbl + L";";
                vl[i] = lbl;
            }
            if (mainA) {
                std::wstring lbl = Format(L"[a%zu]", i);
                long long S = std::llround(T[i] * double(R) / F);
                if (useA) {
                    std::wstring ch = Format(L"[%zu:a:0]", k) + CutLead(lead, true) + Format(L"asetpts=PTS-STARTPTS,aformat=sample_fmts=fltp:sample_rates=%d:channel_layouts=stereo", R);
                    ch += Atempo(sp);
                    if (c.volDb != 0) ch += L",volume=" + Fmt(c.volDb, 2) + L"dB";
                    if (padA > 0.0005) ch += Format(L",adelay=%lld:all=1", (long long)std::llround(padA * 1000));
                    ch += Format(L",apad,atrim=end_sample=%lld,asetpts=PTS-STARTPTS", S);
                    const double whole = c.cutIn + N[i] / F + c.cutOut;
                    if (c.cutIn > 0 && (c.fadeIn > 0 || c.fadeOut > 0)) ch += L",asetpts=PTS+" + Fmt(c.cutIn, 6) + L"/TB";
                    if (c.fadeIn > 0) ch += L",afade=t=in:st=" + Fmt(pre[i] / F, 4) + L":d=" + Fmt(std::min(c.fadeIn, whole), 3);
                    if (c.fadeOut > 0) {
                        double d = std::min(c.fadeOut, whole);
                        ch += L",afade=t=out:st=" + Fmt(pre[i] / F + whole - d, 4) + L":d=" + Fmt(d, 3);
                    }
                    if (c.cutIn > 0 && (c.fadeIn > 0 || c.fadeOut > 0)) ch += L",asetpts=PTS-" + Fmt(c.cutIn, 6) + L"/TB";
                    if (dipIn[i]) ch += L",afade=t=in:st=0:d=" + Fmt(dipIn[i] / F, 4);
                    if (dipOut[i]) ch += L",afade=t=out:st=" + Fmt((T[i] - dipOut[i]) / F, 4) + L":d=" + Fmt(dipOut[i] / F, 4);
                    g += ch + lbl + L";";
                } else {
                    g += Format(L"anullsrc=r=%d:cl=stereo,atrim=end_sample=%lld,asetpts=PTS-STARTPTS", R, S) + lbl + L";";
                }
                al[i] = lbl;
            }
        }
        // ---- joints
        std::wstring curV = hasV ? vl[0] : L"", curA = mainA ? al[0] : L"";
        long long C = T[0];
        bool anyTrans = false;
        for (size_t i = 1; i < n; ++i) anyTrans |= L[i] > 0;
        if (n > 1 && !anyTrans) {
            for (size_t i = 0; i < n; ++i) g += (hasV ? vl[i] : L"") + (mainA ? al[i] : L"");
            g += Format(L"concat=n=%zu:v=%d:a=%d", n, hasV ? 1 : 0, mainA ? 1 : 0) + (hasV ? L"[vc]" : L"") + (mainA ? L"[ac]" : L"") + L";";
            curV = L"[vc]"; curA = L"[ac]";
            C = 0;
            for (auto x : T) C += x;
        } else {
            for (size_t i = 1; i < n; ++i) {
                std::wstring nv = Format(L"[xv%zu]", i), na = Format(L"[xa%zu]", i);
                if (L[i] > 0) {
                    if (hasV)
                        g += curV + vl[i] + Format(L"xfade=transition=%S:duration=%s:offset=%s", TransXfade(e.clips[i].tin.kind),
                                                   Fmt(L[i] / F, 6).c_str(), Fmt((C - L[i]) / F, 6).c_str()) + nv + L";";
                    if (mainA)
                        g += curA + al[i] + Format(L"acrossfade=ns=%lld:c1=tri:c2=tri", std::llround(L[i] * double(R) / F)) + na + L";";
                    C += T[i] - L[i];
                } else {
                    // concat wants the inputs segment by segment: [v][a] of the first, then [v][a] of the second
                    g += (hasV ? curV : L"") + (mainA ? curA : L"") + (hasV ? vl[i] : L"") + (mainA ? al[i] : L"") +
                         Format(L"concat=n=2:v=%d:a=%d", hasV ? 1 : 0, mainA ? 1 : 0) + (hasV ? nv : L"") + (mainA ? na : L"") + L";";
                    C += T[i];
                }
                curV = nv; curA = na;
            }
        }
        e.clips = part;
        if (!e.around.empty()) {
            const long long keep = std::max(1LL, std::min(C - skip, std::llround(e.SeqLen() * F)));
            if (hasV) { g += curV + Format(L"trim=start_frame=%lld:end_frame=%lld,setpts=PTS-STARTPTS[vpart];", skip, skip + keep); curV = L"[vpart]"; }
            if (mainA) {
                g += curA + Format(L"atrim=start_sample=%lld:end_sample=%lld,asetpts=PTS-STARTPTS[apart];", std::llround(skip * double(R) / F),
                                   std::llround((skip + keep) * double(R) / F));
                curA = L"[apart]";
            }
            C = keep;
        }
        double cutTotal = C / F;
        plan.outDuration = cutTotal / (e.speed > 0 ? e.speed : 1);
        Tail tl{hasV ? curV : L"", mainA ? curA : L"", cutTotal, input};
        // The tail starts a fresh chain from the labels above; drop a trailing ';' only if the tail adds nothing.
        std::vector<std::wstring> enc;
        if (!AppendTail(geo, e, t, st, allowGpu, tl, hasV, hasA, plan, g, enc, err)) return false;
        std::vector<std::wstring> cover;
        if (KeepsCover(ss, eIn, t, st)) CoverInput(ss[eIn.clips[0].src], std::count(a.begin(), a.end(), L"-i"), a, cover);
        AddAll(a, {L"-filter_complex", g});
        if (hasV || waveV) AddAll(a, {L"-map", L"[vout]"});
        if (hasA) AddAll(a, {L"-map", L"[aout]"});
        for (auto& x : enc) a.push_back(x);
        if (!hasA) a.push_back(L"-an");
        a.insert(a.end(), cover.begin(), cover.end());
        AddAll(a, {L"-sn", L"-dn", L"-map_chapters", L"-1"});
        MetadataArgs(st, false, hasV || waveV, hasA, a);
        if (single) { AddAll(a, {L"-frames:v", L"1", L"-update", L"1"}); plan.outDuration = 0.5; }
        else if (hasV && mux == L"image2") AddAll(a, {L"-start_number", L"1"});
    }
    if (fam == L"mp4" || fam == L"mov" || fam == L"m4a" || fam == L"3gp") AddAll(a, {L"-movflags", L"+faststart"});
    AddAll(a, {L"-f", mux, outPath});
    return true;
}

} // namespace glimpse::edit::av
