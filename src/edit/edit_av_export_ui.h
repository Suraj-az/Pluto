// Pluto - Quick Edit video & audio editor: the Export panel.
// NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor`. One column of labelled controls; the choices are
// remembered for the session (a static, so a second editor window in the same process starts with them).
// Catalogue, estimates and encoder query: edit_av_export.cpp. The command line is built by BuildPlan (Settings::xo).

    struct XSel { int res = 0, cw = 1920, ch = 1080; bool lock = true; int fit = 0, fpsIdx = 0; double cfps = 30; };
    struct XState {
        int group = 0, fmt = 0;            // fmt 0 = Original quality (Original() below)
        XSel v, a;                       // video / pictures, animations
        bool animInit = false;
        bool more = false;               // "All settings" is open
        std::wstring dir;                // the folder of the last export ("" = beside the opened file)
        int codecSpeed = 0, vkbps = 0, akbps = 0, colors = 256, dither = 1;
        bool ten = false, loop = true;
        int preset = -1;                 // the last preset picked (-1 = none / changed by hand)
        double fitMB = 0;                // "Fit in" a file size (0 = off)
        bool fitCustom = false;          // "Custom…" picked: a number field for the size
        int sampleRate = 0, pcmBits = 0;
        int splitMode = kSplitOff;
        double splitLen = 60;
        bool metaOpen = false, metaStrip = false;
        std::wstring mTitle, mArtist, mAlbum, mComment, mDate;
        int waveShape = 0;               // 0 16:9, 1 9:16, 2 square
        uint32_t waveColor = 0;          // 0 = the accent colour
    };
    static XState& X() { static XState x; return x; }
    static constexpr int kCustomRes = 11, kCustomFps = 11;

    static const double* FpsList() { static const double f[] = {0, 23.976, 24, 25, 29.97, 30, 48, 50, 59.94, 60, 120, 0}; return f; }

    bool XGroupAvailable(FormatGroup g) const {
        bool pic = HasPicture();
        if (g == FormatGroup::Audio) return IsAudioFile() || !probed_ || src_.hasAudio || ed_.tr.HasAudible();
        if (g == FormatGroup::Video && !pic) return IsAudioFile() || (probed_ && src_.hasAudio);   // the waveform video
        return pic;
    }
    // The format can be offered for this file: its encoder exists, and a waveform video only for sound without a picture.
    bool XUsable(const ExportFormat& c) const {
        if (!FormatAvailable(c) || !XGroupAvailable(c.group)) return false;
        if (c.target.wave) return !HasPicture();
        return c.group == FormatGroup::Audio || HasPicture();
    }

    // "Original quality" (format 0): the opened file's own format with its streams copied. Only offered while the edits
    // leave the picture (or, for a sound file, the sound) as it is; nullptr otherwise, with the reason in origWhy_.
    ExportFormat orig_;
    std::wstring origWhy_;
    const ExportFormat* Original() {
        origWhy_.clear();
        if (!probed_ || failed_ || IsSeq() || src_.image || srcs_.empty()) return nullptr;
        Edits e = ed_;
        e.precise = false;               // "Cut exactly" is a choice inside Original quality
        Target t = SaveTarget();
        CopyInfo c = CopyStatus(srcs_, e, t);
        origWhy_ = c.why;
        if (HasPicture() ? !c.video : !c.lossless) return nullptr;
        std::wstring up = t.ext;
        for (auto& ch : up) ch = (wchar_t)towupper(ch);
        orig_ = {};
        orig_.group = HasPicture() ? FormatGroup::Video : FormatGroup::Audio;
        orig_.label = up + L" (original quality)";
        orig_.ext = t.ext;
        orig_.target = t;
        orig_.lossless = true;
        return &orig_;
    }

    // The chosen format. Original quality falls back to the usual one while an edit needs encoding, and comes back by itself.
    const ExportFormat* XFormat() {
        XState& x = X();
        if (x.fmt == 0) if (auto* o = Original()) return o;
        const ExportFormat* f = FindFormat(x.fmt);
        if (f && XUsable(*f)) return f;
        for (auto& c : ExportFormats())
            if (XUsable(c) && (HasPicture() || c.Audio())) { if (x.fmt) { x.fmt = c.id; x.group = (int)c.group; } return &c; }
        return nullptr;
    }

    static void WaveSize(int shape, int& w, int& h) { w = shape == 1 ? 1080 : shape == 2 ? 1080 : 1920; h = shape == 1 ? 1920 : 1080; }
    SplitSpec XSplit(const ExportFormat& f) const {
        SplitSpec sp;
        if (f.seq || f.frame) return sp;
        sp.mode = X().splitMode;
        sp.len = X().splitLen;
        return sp;
    }

    XSel& XSelFor(const ExportFormat& f) { return f.animated ? X().a : X().v; }

    // The picture size the export ends up with.
    void XSize(const ExportFormat& f, int& w, int& h) {
        if (f.target.wave) { WaveSize(X().waveShape, w, h); return; }
        OutputSize(Geo(), ed_, w, h);
        XSel& s = XSelFor(f);
        const auto& rs = Resolutions();
        if (s.res == kCustomRes) { w = std::max(16, s.cw) & ~1; h = std::max(16, s.ch) & ~1; }
        else if (s.res > 0 && s.res < (int)rs.size()) { w = rs[s.res].w; h = rs[s.res].h; }
    }

    double XFps(const ExportFormat& f) {
        XSel& s = XSelFor(f);
        if (s.fpsIdx == kCustomFps) return std::clamp(s.cfps, 1.0, 240.0);
        return FpsList()[std::clamp(s.fpsIdx, 0, 11)];   // 0 = original
    }

    static std::vector<std::pair<std::wstring, std::wstring>> XTags() {
        XState& x = X();
        return {{L"title", x.mTitle}, {L"artist", x.mArtist}, {L"album", x.mAlbum}, {L"comment", x.mComment}, {L"date", x.mDate}};
    }

    Settings XSettings(const ExportFormat& f) {
        XState& x = X();
        Settings st = set_;
        if (!f.id) {   // the rules of Save a copy: same codecs, no resizing
            st.xo = false;
            st.metaStrip = x.metaStrip;
            st.meta = XTags();
            return st;
        }
        st.xo = true;
        XSel& s = XSelFor(f);
        int ow, oh;
        OutputSize(Geo(), ed_, ow, oh);
        int w, h;
        XSize(f, w, h);
        st.outW = (w == ow && h == oh) ? 0 : w;
        st.outH = st.outW ? h : 0;
        st.fit = s.fit;
        st.outFps = XFps(f);
        st.targetKbps = f.bitrate && !f.Audio() ? x.vkbps : 0;
        st.audioKbps = x.akbps;
        st.codecSpeed = x.codecSpeed;
        st.tenBit = x.ten && f.tenBit;
        st.loop = x.loop;
        st.gifColors = x.colors;
        st.gifDither = x.dither;
        st.frameTime = CurTime();
        st.fitMB = f.bitrate ? x.fitMB : 0;
        st.sampleRate = x.sampleRate;
        st.pcmBits = f.target.a == Target::APcm ? x.pcmBits : 0;
        st.metaStrip = x.metaStrip;
        st.meta = XTags();
        if (f.target.wave) {
            st.outW = st.outH = 0;
            st.outFps = 0;
            WaveSize(x.waveShape, st.waveW, st.waveH);
            st.waveColor = x.waveColor ? x.waveColor : ToRgb(GetTheme().accent);
        }
        return st;
    }

    // A preset fills the panel's choices (format, size, rate, fit, quality, file size); everything stays editable.
    void ApplyPreset(int i) {
        const auto& ps = ExportPresets();
        if (i < 0 || i >= (int)ps.size()) return;
        const ExportPreset& pr = ps[i];
        XState& x = X();
        if (pr.loudness < 0) SetLoudness(pr.loudness);   // an edit (undo step): the Audio tool shows the same choice
        const ExportFormat* f = pr.format ? FindFormat(pr.format) : XFormat();   // 0 = keep the format chosen
        if (!f || (f->id && !FormatAvailable(*f))) { Note(L"This FFmpeg can't make that format", true); return; }
        if (!pr.format) { x.preset = i; RebuildPanel(); return; }
        x.fmt = f->id;
        x.group = (int)f->group;
        if (f->animated) XApplyAnimDefaults();
        XSel& s = XSelFor(*f);
        int ow, oh;
        OutputSize(Geo(), ed_, ow, oh);
        if (pr.w > 0) {
            s.res = kCustomRes;
            s.cw = pr.w;
            s.ch = pr.h > 0 ? pr.h : std::max(2, int(std::lround(double(pr.w) * oh / std::max(1, ow))) & ~1);
            s.lock = pr.h <= 0;
            const auto& rs = Resolutions();
            for (size_t k = 1; k + 1 < rs.size(); ++k) if (rs[k].w == s.cw && rs[k].h == s.ch) s.res = (int)k;
        } else if (pr.scale > 0) {   // a fraction of the edited size (proxies)
            s.res = kCustomRes;
            s.cw = std::max(16, int(std::lround(ow * pr.scale / 2)) * 2);
            s.ch = std::max(16, int(std::lround(oh * pr.scale / 2)) * 2);
            s.lock = true;
        } else s.res = 0;
        s.fit = pr.fit;
        double fps = pr.fps < 0 ? ConstantRate(Fps()) : pr.fps;   // < 0: constant at the source's own rate (fixes VFR)
        if (fps > 0) { s.fpsIdx = kCustomFps; s.cfps = fps; for (int k = 1; k < kCustomFps; ++k) if (std::fabs(FpsList()[k] - fps) < 0.01) s.fpsIdx = k; }
        else s.fpsIdx = 0;
        if (pr.quality >= 0) set_.quality = pr.quality;
        x.fitMB = pr.fitMB;
        x.fitCustom = false;
        if (pr.gifColors > 0) x.colors = pr.gifColors;
        x.akbps = pr.audioKbps;
        x.sampleRate = pr.sampleRate;
        x.pcmBits = pr.pcmBits;
        x.preset = i;
        RebuildPanel();
    }

    void XApplyAnimDefaults() {
        XState& x = X();
        if (x.animInit) return;
        x.animInit = true;
        int ow, oh;
        OutputSize(Geo(), ed_, ow, oh);
        x.a.res = kCustomRes;
        x.a.cw = 480;
        x.a.ch = std::max(2, int(std::lround(480.0 * oh / std::max(1, ow))) & ~1);
        x.a.lock = true;
        x.a.fpsIdx = kCustomFps;
        x.a.cfps = 15;
    }

    static std::wstring XQualityWord(float v) {
        return v < 20 ? L"Low" : v < 45 ? L"Medium" : v < 70 ? L"Good" : v < 88 ? L"High" : L"Highest";
    }

    // ---- what is exported: the whole timeline or the range marked on the ruler
    bool exportRange_ = false;
    bool XRange(const ExportFormat& f) const { return exportRange_ && !f.frame && RangeOk(); }
    static bool XCopies(const ExportFormat& f) { return !f.id || f.target.remux; }

    // The edits (and the settings that live on the timeline) an export in this format gets. False: the range holds nothing.
    bool XEdits(const ExportFormat& f, Edits& e, Settings* st = nullptr) {
        e = ed_;
        if (XRange(f)) {
            double a = rangeA_, b = rangeB_;
            if (!ed_.multi) {
                a = SourceToSeq(ed_, a); b = SourceToSeq(ed_, b);
                if (!ed_.tr.items.empty()) EnterSequence(e);   // layers may go on past the file's end; without any it can still be copied
            }
            if (b - a < RangeMinimum()) return false;
            const double total = e.multi ? e.SeqLen() : CutTotal(e), in = ed_.fadeIn, out = ed_.fadeOut;
            if (e.multi && st && st->speech && !st->speech->empty()) {
                auto& v = *st->speech;
                size_t from = std::min(v.size(), size_t(a * 100)), to = std::min(v.size(), size_t(std::ceil(b * 100)));
                st->speech = std::make_shared<const std::vector<float>>(v.begin() + from, v.begin() + std::max(from, to));
            }
            PinFormat(srcs_, e);
            e = SliceTimeline(e, a, b);
            e.fadeIn = a < 1e-4 ? in : 0;            // the project's own fades belong to its very start and end
            e.fadeOut = b > total - 1e-4 ? out : 0;
        }
        if (!XCopies(f)) e.precise = true;           // a copy starts at keyframes unless "Cut exactly" is on
        return !e.clips.empty();
    }

    struct XOutcome {
        bool ok = false, copies = false, all = false;
        double secs = 0, exact = 0, early = 0, bytes = 0;
        std::wstring why, mix;
        int channels = 0;
    };
    // Summarize the sliced edits used by the encoder. Tracks outside the
    // marked range must disappear from both the summary and the size hint.
    void DescribeMix(const Edits& e, XOutcome& out) const {
        int input = 0;
        for (const auto& c : e.clips) {
            if (c.gap || c.mute || e.mute || c.src < 0 || c.src >= int(srcs_.size())) continue;
            const auto& s = srcs_[c.src];
            if (!s.hasAudio) continue;
            out.mix = L"Main track";
            input = s.channels;
            break;
        }
        const bool layered = e.tr.HasAudible();
        if (layered) {
            std::vector<bool> used(e.tr.tracks.size());
            for (const auto& it : e.tr.items)
                if (!it.Visual() && it.track >= 0 && it.track < int(used.size())) used[it.track] = true;
            for (size_t i = 0; i < used.size(); ++i) {
                const auto& tr = e.tr.tracks[i];
                if (!used[i] || tr.off) continue;
                if (!out.mix.empty()) out.mix += L" + ";
                out.mix += tr.name;
                if (tr.level == 0) out.mix += L" (silent)";
            }
        }
        if (out.mix.empty()) {
            out.ok = false;
            out.why = L"No audio in this selection. Unmute a track or change the range.";
            return;
        }
        out.channels = out.all ? input : e.channels == kChMono ? 1 :
            e.channels != kChKeep || layered || e.multi ? 2 : input;
    }
    // What comes out: how long, about how big, and how far copied video starts before its cuts.
    XOutcome XResult(const ExportFormat& f, const Settings& st) {
        XOutcome o;
        Edits e;
        if (!XEdits(f, e)) return o;
        o.ok = true;
        const Target t = detail::RemuxTarget(srcs_, e, f.target);
        CopyInfo c;
        if (XCopies(f) && (!f.id || PlainRemuxSettings(st))) c = CopyStatus(srcs_, e, t);
        o.copies = t.Video() && HasPicture() ? c.video : c.lossless;
        o.all = c.lossless;
        o.why = c.why;
        const bool keyed = o.copies && t.Video() && HasPicture() && (e.multi || !src_.intraOnly);
        KeyframeSets kf;
        if (keyed) {
            kf = Kfs();
            for (auto& cl : e.clips)
                if (!cl.gap && cl.src < (int)kf.size() && !kf[cl.src].empty()) o.early = std::max(o.early, cl.in - SnapToKeyframe(kf[cl.src], cl.in));
        }
        o.secs = std::max(0.0, OutputDuration(e, keyed, kf));
        o.exact = keyed ? OutputDuration(e, false, {}) : o.secs;
        if (o.copies)
            for (auto& cl : e.clips) {
                const Source& s = Src(cl.src);
                auto at = fileBytes_.find(s.path);
                if (at == fileBytes_.end() || s.duration <= 0) { o.bytes = 0; break; }
                o.bytes += double(at->second) * std::min(1.0, (cl.out - cl.in) / s.duration);
            }
        if (IsAudioFile()) DescribeMix(e, o);
        return o;
    }

    // ---- the four choices most exports need
    int XQuickNow(const ExportFormat& f) {
        const XState& x = X();
        if (!f.id) return 0;
        if (f.id == 17 || (!HasPicture() && f.id == 19)) return f.id == 17 ? 3 : 4;
        if (f.id != 1 || x.v.fpsIdx || x.fitMB > 0 || x.vkbps > 0) return -1;
        int ow, oh, w, h;
        OutputSize(Geo(), ed_, ow, oh);
        XSize(f, w, h);
        if (set_.quality == 40 && std::max(w, h) <= 1280) return 2;
        return w == ow && h == oh && set_.quality >= 60 ? 1 : -1;
    }
    void XQuick(int i) {
        XState& x = X();
        x.preset = -1;
        x.fitMB = 0;
        x.fitCustom = false;
        x.vkbps = x.akbps = 0;
        x.fmt = i == 0 ? 0 : i == 3 ? 17 : i == 4 ? 19 : 1;
        if (i == 1 || i == 2) {
            x.v.res = x.v.fpsIdx = 0;
            set_.quality = i == 1 ? 70 : 40;
            int ow, oh;
            OutputSize(Geo(), ed_, ow, oh);
            if (i == 2 && std::max(ow, oh) > 1280) {
                double k = 1280.0 / std::max(ow, oh);
                x.v.res = kCustomRes;
                x.v.lock = true;
                x.v.cw = std::max(16, int(std::lround(ow * k / 2)) * 2);
                x.v.ch = std::max(16, int(std::lround(oh * k / 2)) * 2);
            }
        }
        if (auto* f = XFormat()) x.group = (int)f->group;
        RebuildPanel();
    }

    std::wstring XDir() const { return X().dir.empty() ? DirOf(srcPath_) : X().dir; }
    std::wstring XName(const ExportFormat& f) const {
        return Stem() + (f.seq ? L" frames." : XRange(f) ? L" (range)." : L" (export).") + f.ext;
    }

#include "edit_av_chapters.h"

    void PanelExport(Panel& p) {
        outputLength_ = L"Output";
        keyframePadding_ = 0;
        outputMode_ = L"Unavailable";
        outputHint_ = L"Choose another format.";
        XState& x = X();
        const ExportFormat* fp = probed_ ? XFormat() : nullptr;
        history_.Show(p, [this] { RebuildPanel(); }, [this] { RetryExport(); });
        if (!fp) { p.Label(probed_ ? L"Nothing to export." : L"Reading the file…"); return; }
        const ExportFormat f = *fp;
        if (f.animated) XApplyAnimDefaults();
        const bool orig = !f.id, wave = f.target.wave, picture = f.Picture();
        const bool hasOrig = orig || Original() != nullptr;
        WatchFiles();   // file sizes for the estimate
        XSel& sel = XSelFor(f);
        int ow, oh;
        OutputSize(Geo(), ed_, ow, oh);

        // ---- what comes out
        Settings st = XSettings(f);
        const XOutcome out = XResult(f, st);
        if (f.frame) {
            outputLength_ = L"Single frame";
            outputMode_ = f.label;
            outputHint_ = L"Exports the frame at the playhead.";
        } else if (out.ok) OutputSummary(out.secs, out.all, out.copies, out.why, out.exact);
        else outputHint_ = !out.why.empty() ? out.why :
            IsAudioFile() ? L"The marked range contains no audio." : L"The marked range holds no footage.";
        const double secs = std::max(0.01, out.secs);
        int w, h;
        XSize(f, w, h);
        double fps = orig ? Fps() : XFps(f);
        if (fps <= 0) fps = wave ? 30 : Fps();
        const bool withAudio = f.Audio() ? true : f.target.Audio() && (AnyAudio() || ed_.tr.HasAudible());
        std::wstring est = XEstimate(f, st, out, w, h, fps, withAudio);
        if (IsAudioFile()) {
            p.Section(L"Export copy");
            if (RangeOk())
                p.Segmented(L"Length", {{0, L"Whole timeline", L"All retained audio"}, {0, L"Marked range", TimeText(rangeA_) + L" – " + TimeText(rangeB_)}},
                            exportRange_ ? 1 : 0, [this](int i) { exportRange_ = i == 1; RebuildPanel(); });
            if (!out.ok) p.Label(outputHint_, false);
            else {
                std::wstring span = XRange(f) ? L"Range " + TimeText(rangeA_) + L" – " + TimeText(rangeB_) : L"Whole timeline";
                p.Label(span + L"  ·  " + TimeText(out.secs), false);
                std::wstring channels = out.channels == 1 ? L"Mono" : out.channels == 2 ?
                    (ed_.channels == kChSwap ? L"Stereo (swapped)" : L"Stereo") :
                    out.channels > 0 ? Format(L"%d channels", out.channels) : L"Source channels";
                p.Label(out.mix + L"  ·  " + channels, false);
                p.Label(f.label + L"  ·  " + (est.empty() ? L"Size unknown" : est), false);
                if (out.all) p.Label(L"Copies the original audio without re-encoding.");
                else if (orig && ed_.precise) p.Label(L"Re-encodes for exact cuts.");
                else if (x.fmt == 0 && !origWhy_.empty()) p.Label(L"Re-encoding · " + origWhy_);
                else p.Label(f.lossless ? L"Encodes in a lossless format." : L"Re-encodes using the selected quality.");
                if (ed_.normalize) p.Label(L"Loudness target · " + Fmt(ed_.loudI, 1) + L" LUFS");
                p.Label(XName(f) + L"  ·  " + XDir());
                p.Label(L"Use Export copy above to choose the name and folder. Project saves an editable draft.");
            }
            if (orig) p.Toggle(L"Precise (re-encode)", ed_.precise, [this](bool on) {
                Change(L"Precise cuts", [on](Edits& e) { e.precise = on; });
            });
        }
        if (!IsAudioFile()) {
            p.Section(L"Export copy");
            if (!out.ok) p.Label(outputHint_, false);
            else {
                const std::wstring span = f.frame ? L"Frame at " + TimeText(CurTime()) :
                    XRange(f) ? L"Range " + TimeText(rangeA_) + L" – " + TimeText(rangeB_) :
                    L"Whole project";
                p.Label(span + (f.frame ? L"" : L"  ·  " + TimeText(secs)) + L"  ·  " + f.label, false);
                if (out.all) p.Label(L"Original quality. No re-encoding.");
                else if (out.copies) p.Label(L"Original video quality. Audio is processed.");
                else if (!f.frame) p.Label(!out.why.empty() ? L"Re-encoding · " + out.why :
                    !origWhy_.empty() ? L"Re-encoding · " + origWhy_ : L"Re-encoding for the selected format and settings.");
                if (XCopies(f) && (keyframePadding_ > .005 || out.early > .05 || (ed_.precise && picture)))
                    ExactCutControl(p);
                p.Label(XName(f) + L"  ·  " + XDir());
                p.Label(L"Use Export copy above to choose the final name and folder. Save editable drafts in Project.");
            }
        }
        p.Section(L"Quick choices");
        // ---- quick choices
        {
            std::vector<Panel::Seg> segs;
            std::vector<int> ids;
            if (hasOrig) { segs.push_back({0, L"Original", L"Keeps the original's format and quality. Cuts are copied, not encoded."}); ids.push_back(0); }
            if (HasPicture()) {
                segs.push_back({0, L"MP4", L"H.264 at the edited size. Plays everywhere."}); ids.push_back(1);
                segs.push_back({0, L"Smaller", L"MP4 up to 1280 pixels, lower quality"}); ids.push_back(2);
            }
            if (XGroupAvailable(FormatGroup::Audio)) { segs.push_back({0, HasPicture() ? L"Audio" : L"MP3", L"Only the sound, as MP3"}); ids.push_back(3); }
            if (!HasPicture()) { segs.push_back({0, L"WAV", L"Uncompressed sound"}); ids.push_back(4); }
            int now = XQuickNow(f), at = -1;
            for (size_t i = 0; i < ids.size(); ++i) if (ids[i] == now) at = (int)i;
            if (segs.size() > 1) p.Segmented(L"", segs, at, [this, ids](int i) { XQuick(ids[i]); });
        }

        // ---- format
        std::vector<std::wstring> names;
        std::vector<int> ids;
        int fsel = 0;
        auto addFormat = [&](const ExportFormat& c) {
            if (c.id == f.id) fsel = (int)names.size();
            // "MP4 (H.264)": name left, codec right; icon by kind
            size_t par = c.label.find(L" (");
            std::wstring nm = par == std::wstring::npos ? c.label : c.label.substr(0, par);
            std::wstring codec = par == std::wstring::npos || c.label.back() != L')' ? std::wstring() : c.label.substr(par + 2, c.label.size() - par - 3);
            names.push_back(DropdownOption(c.group == FormatGroup::Audio ? ui::Icon::Music : c.group == FormatGroup::Video ? ui::Icon::Video : ui::Icon::Picture, nm, codec));
            ids.push_back(c.id);
        };
        std::vector<FormatGroup> gs;
        std::vector<Panel::Seg> segs;
        for (FormatGroup g : {FormatGroup::Video, FormatGroup::Animation, FormatGroup::Pictures, FormatGroup::Audio})
            if (XGroupAvailable(g)) { gs.push_back(g); segs.push_back({0, GroupName(g), L""}); }
        int gsel = 0;
        for (size_t i = 0; i < gs.size(); ++i) if (gs[i] == f.group) gsel = (int)i;
        p.Segmented(L"Type", segs, gsel, [this, gs](int i) {
            for (auto& c : ExportFormats()) if (c.group == gs[i] && XUsable(c)) { X().fmt = c.id; X().group = (int)c.group; break; }
            RebuildPanel();
        });
        if (hasOrig && orig_.group == f.group) addFormat(orig_);
        for (auto& c : ExportFormats()) if (c.group == f.group && XUsable(c)) addFormat(c);
        p.Dropdown(L"Format", names, fsel, [this, ids](int i) { X().fmt = ids[i]; X().preset = -1; RebuildPanel(); });
        if (!IsAudioFile() && x.fmt == 0 && !orig && !origWhy_.empty()) p.Label(L"The original can't be copied (" + origWhy_ + L"), so it is encoded.");

        if (!wave && !orig && (picture || f.frame)) {
            std::vector<std::wstring> ro;
            const auto& rs = Resolutions();
            for (size_t i = 0; i < rs.size(); ++i) {
                auto shape = [](int w, int h) { return w == h ? L'' : w > h ? L'' : L''; };   // square / screen / phone
                if (i == 0) ro.push_back(DropdownOption(shape(ow, oh), L"Original", Format(L"%d × %d", ow, oh)));
                else if (rs[i].w < 0) ro.push_back(DropdownOption(ui::Icon::Edit, rs[i].name));
                else ro.push_back(DropdownOption(shape(rs[i].w, rs[i].h), rs[i].name, Format(L"%d × %d", rs[i].w, rs[i].h)));
            }
            p.Dropdown(L"Resolution", ro, sel.res, [this, f](int i) { XSelFor(f).res = i; RebuildPanel(); });
            if (sel.res == kCustomRes) {
                p.Numbers({{L"Width", (double)sel.cw, 16, 16384, 0, L"px", [this, f, ow, oh](double v) {
                                XSel& s = XSelFor(f);
                                s.cw = (int)v;
                                if (s.lock) s.ch = std::max(16, int(std::lround(v * oh / std::max(1, ow))) & ~1);
                                RebuildPanel();
                            }, 2},
                           {L"Height", (double)sel.ch, 16, 16384, 0, L"px", [this, f, ow, oh](double v) {
                                XSel& s = XSelFor(f);
                                s.ch = (int)v;
                                if (s.lock) s.cw = std::max(16, int(std::lround(v * ow / std::max(1, oh))) & ~1);
                                RebuildPanel();
                            }, 2}});
                p.Toggle(L"Lock aspect", sel.lock, [this, f](bool on) { XSelFor(f).lock = on; });
            }
            int w, h;
            XSize(f, w, h);
            if (std::fabs(double(w) / h / (double(ow) / oh) - 1) > 0.01)
                p.Segmented(L"When the shape differs", {{0, L"Fit", L"Keep the whole picture, black bars"}, {0, L"Fill", L"Fill the frame, crop the edges"},
                                                         {0, L"Stretch", L"Distort to the new shape"}},
                            sel.fit, [this, f](int i) { XSelFor(f).fit = i; RebuildPanel(); });
        }
        if (!IsAudioFile() && !f.frame) {
            if (RangeOk())
                p.Segmented(L"Length", {{0, L"Whole timeline", L""}, {0, L"Marked range", TimeText(rangeA_) + L" – " + TimeText(rangeB_)}},
                            exportRange_ ? 1 : 0, [this](int i) { exportRange_ = i == 1; RebuildPanel(); });
            else if (HasPicture()) p.Label(L"To export only a part, Shift-drag on the timeline's ruler.");
        }

        if (!IsAudioFile() && out.ok) {
            p.Section(L"Output details");
            std::wstring what = f.label;
            if (picture && !f.frame) what += Format(L" · %d × %d · ", orig ? ow : w, orig ? oh : h) + Fmt(fps, std::fabs(fps - std::round(fps)) < 0.01 ? 0 : 2) + L" fps";
            else if (f.frame) what += Format(L" · %d × %d", w, h);
            p.Label(what, false);
            std::wstring len = f.frame ? L"The frame at " + TimeText(CurTime()) : XRange(f) ? TimeText(rangeA_) + L" – " + TimeText(rangeB_) + L" · " + TimeText(secs) : TimeText(secs);
            p.Label(len + (est.empty() ? L"" : L" · " + est), false);
        }
        if (!IsAudioFile() && XCopies(f) && out.ok) {
            if (out.all) p.Label(L"Copied without encoding: fast, and nothing is lost.");
            else if (out.copies) p.Label(L"The video is copied without encoding, the sound is processed.");
            else if (ed_.precise) p.Label(L"Encoded in the same format, so every cut is exact.");
            else if (f.target.remux) p.Label(L"Encoded for MP4" + (out.why.empty() ? std::wstring() : L" (" + out.why + L")") + L".");
            if (out.copies && out.early > 0.05) p.Label(L"Copied video can only start at a keyframe: a cut begins up to " + Fmt(out.early, 1) + L" s early.");
        }
        XWarnings(p, f, out);
        if (SoundSource() && f.Audio() && (ed_.fadeIn || ed_.fadeOut || x.splitMode == kSplitMarkers)) {
            Edits e;
            if (XEdits(f, e)) {
                p.Label(Format(L"Fades · %.2f s in · %.2f s out", e.fadeIn, e.fadeOut));
                if (x.splitMode == kSplitMarkers)
                    p.Label(L"Fades apply at the outer ends. Names last for this session.");
            }
        }
        if (x.splitMode != kSplitOff && !f.seq && !f.frame) {
            Edits e;
            auto points = XEdits(f, e) ? SplitPoints(e, XSplit(f)) : std::vector<double>();
            if (points.empty()) p.Label(x.splitMode == kSplitMarkers ? L"No markers to split at: one file." : L"Nothing to split at: one file.");
            else if (x.splitMode == kSplitMarkers && SoundSource() && !e.multi && f.Audio())
                ShowChapter(p, f, e, points);
            else p.Label(Format(L"Split into %zu files.", points.size() + 1));
        }
        if (HasPicture() && !f.frame) p.Buttons({{ui::Icon::Picture, L"Save frame as PNG…", [this] { AskExtractFrame(); }, false, probed_, L"The frame under the playhead, with crop / rotate / resize"}});

        // ---- everything else
        p.Buttons({{x.more ? ui::Icon::Up : ui::Icon::Down, L"All settings", [this] { X().more = !X().more; RebuildPanel(); }, false, true,
                    L"Presets, quality, file size, frame rate, sound, splitting, metadata and codec options"}});
        if (x.more) XMore(p, f, out);
        else if (IsAudioFile()) p.Label(L"Adjust loudness, sample rate, splitting, metadata and encoding in All settings.");
    }

    std::map<std::wstring, double> effort_;
    double SourceEffort(int i) {
        const Source& s = Src(i);
        auto [it, fresh] = effort_.try_emplace(s.path, 1.);
        if (fresh) it->second = PictureEffort(s);
        return it->second;
    }

    std::wstring XEstimate(const ExportFormat& f, const Settings& st, const XOutcome& out, int w, int h, double fps, bool withAudio, double* bytes = nullptr) {
        if (bytes) *bytes = 0;
        if (!out.ok) return {};
        const double secs = std::max(0.01, out.secs);
        if (out.copies) {
            if (bytes) *bytes = out.bytes;
            return out.bytes > 0 ? L"about " + FormatSize((uint64_t)out.bytes) : std::wstring();
        }
        if (st.fitMB > 0 && f.bitrate) {
            if (bytes) *bytes = st.fitMB * 1048576;
            if (!f.Audio()) {
                int ak = withAudio ? (X().akbps > 0 ? X().akbps : 160) : 0;
                return Format(L"about %.0f MB · %d kbps video (two passes)", st.fitMB * 0.97, FitBitrate(st.fitMB, secs, ak));
            }
            int ak = FitAudioBitrate(st.fitMB, secs);
            return Format(L"about %.1f MB · %d kbps", std::min(st.fitMB, ak * secs / 8 / 1024.0), ak);
        }
        if (!f.id) return {};   // encoded in the original's codec: its size depends on that codec
        SizeHint hint;
        const bool single = !ed_.multi && !ed_.tr.HasAudible();
        if (single && src_.srate > 0) hint.rate = src_.srate;
        hint.lossy = single && !src_.acodec.starts_with("pcm") && src_.acodec != "flac" && src_.acodec != "alac";
        hint.channels = ed_.channels == kChMono ? 1 : ed_.channels != kChKeep || !single ? 2 : std::max(1, src_.channels);
        if (out.channels) hint.channels = out.channels;
        if (f.group == FormatGroup::Video && !f.lossless) {   // of a sequence: by the time each clip fills
            double sum = 0, time = 0;
            for (const auto& c : ed_.clips) if (!c.gap) { sum += SourceEffort(c.src) * c.Len(); time += c.Len(); }
            if (time > 0) hint.effort = sum / time;
        }
        std::wstring e = EstimateText(f, st, w, h, fps, secs, withAudio, bytes, hint);
        return e.substr(0, e.find(L" ·"));
    }

    // What this export leaves out or can't promise.
    void XWarnings(Panel& p, const ExportFormat& f, const XOutcome& out) {
        if (ed_.multi) return;
        const bool video = f.target.Video(), videoCopy = out.copies && video;
        if (src_.videoStreams > 1 || src_.audioStreams > 1)
            p.Label(Format(L"The file has %d video and %d audio streams. The export keeps one of each.", src_.videoStreams, src_.audioStreams));
        if (src_.hasSubs && video && !videoCopy) p.Label(L"The file's subtitle streams are left out.");
        const bool cut = ed_.clips.size() != 1 || ed_.speed != 1 || (!out.copies && ed_.clips[0].out < src_.duration - 0.05);
        if (src_.chapters && cut && !X().metaStrip) p.Label(L"The file's chapters are left out. They only fit the whole file.");
        if (src_.timecode && video) p.Label(L"The file has a timecode. Check where it starts in the exported file.");
        if (src_.alphaFormat && video && !videoCopy) {
            const bool drops = f.target.v == Target::VH264 || f.target.v == Target::VH265 || f.target.v == Target::VDnxhrHq || f.target.v == Target::VProRes ||
                               f.target.v == Target::VProResHQ || f.target.v == Target::VProResProxy;
            p.Label(drops ? L"This format can't keep the transparency." : L"The file has transparency. Check it in the exported file.");
        }
        if (src_.hdrTransfer && video && !videoCopy) p.Label(L"HDR video. Check the colours in the exported file.");
        if (src_.ratesDiffer && video && !videoCopy) p.Label(L"The file's frame rate varies. The export uses a constant one.");
        if (src_.seq && src_.seqPattern.empty() && !src_.firstGap.empty()) p.Label(L"Pictures are missing from the sequence: " + src_.firstGap + L". The others play one after another.");
    }

    void XMore(Panel& p, const ExportFormat& f, const XOutcome& out) {
        XState& x = X();
        XSel& sel = XSelFor(f);
        const bool orig = !f.id, wave = f.target.wave, picture = f.Picture();
        // presets (one table: ExportPresets)
        {
            std::vector<std::wstring> po{DropdownOption(0, L"Choose a preset…")};
            std::vector<int> pi{-1};
            const auto& ps = ExportPresets();
            for (size_t i = 0; i < ps.size(); ++i) {
                const ExportFormat* pf = ps[i].format ? FindFormat(ps[i].format) : &f;
                if (!pf || (pf->id && !XUsable(*pf))) continue;
                if (ps[i].loudness < 0 && !AnyAudio()) continue;
                po.push_back(DropdownOption(ps[i].icon, ps[i].label, ps[i].hint));
                pi.push_back((int)i);
            }
            int psel = 0;
            for (size_t i = 0; i < pi.size(); ++i) if (pi[i] == x.preset) psel = (int)i;
            p.Dropdown(L"Presets", po, psel, [this, pi](int i) { if (pi[i] >= 0) ApplyPreset(pi[i]); else { X().preset = -1; RebuildPanel(); } });
        }
        if (wave) {
            p.Segmented(L"Shape", {{0, L"16:9", L"1920 × 1080"}, {0, L"9:16", L"1080 × 1920"}, {0, L"Square", L"1080 × 1080"}}, x.waveShape,
                        [this](int i) { X().waveShape = i; RebuildPanel(); });
            D2D1_COLOR_F acc = GetTheme().accent;
            p.Swatches(L"Colour", {acc, Rgb(0xFFFFFF), Rgb(0xFFD400), Rgb(0x2DD4BF), Rgb(0xFF5C8A)}, x.waveColor ? Rgb(x.waveColor) : acc,
                       [this, acc](D2D1_COLOR_F c, bool fin) { if (fin) { uint32_t v = ToRgb(c); X().waveColor = v == ToRgb(acc) ? 0 : v; RebuildPanel(); } });
            p.Label(L"The sound drawn as a moving waveform over a dark background, 30 fps.");
        }
        if (picture && !f.frame && !wave && !orig) {
            std::vector<std::wstring> fo;
            const double* fl = FpsList();
            for (int i = 0; i < 12; ++i) {
                if (i == 0) fo.push_back(DropdownOption(0, L"Original", Format(L"%.5g fps", Fps())));
                else if (i == kCustomFps) fo.push_back(L"Custom…");
                else fo.push_back(Format(L"%.5g fps", fl[i]));
            }
            p.Dropdown(L"Frame rate", fo, sel.fpsIdx, [this, f](int i) { XSelFor(f).fpsIdx = i; RebuildPanel(); });
            if (sel.fpsIdx == kCustomFps)
                p.Numbers({{L"Frames per second", sel.cfps, 1, 240, 2, L"fps", [this, f](double v) { XSelFor(f).cfps = v; RebuildPanel(); }, 1}});
        }
        if (f.animated) {
            p.Toggle(L"Loop", x.loop, [this](bool on) { X().loop = on; });
            if (f.target.v == Target::VGif) {
                static const int cols[] = {256, 128, 64, 32, 16};
                int cs = 0;
                for (int i = 0; i < 5; ++i) if (cols[i] == x.colors) cs = i;
                p.Dropdown(L"Colours", {L"256", L"128", L"64", L"32", L"16"}, cs, [this](int i) { X().colors = cols[i]; RebuildPanel(); });
                p.Dropdown(L"Dither", {L"None (flat, smallest)", L"Ordered (clean)", L"Diffusion (smooth)"}, x.dither, [this](int i) { X().dither = i; RebuildPanel(); });
            }
        }

        // ---- quality and size
        if (!out.copies) {
            if (f.target.v == Target::VGif) p.Label(L"GIF has no quality setting: colours and dither decide how it looks.");
            else if (!f.lossless || orig) {
                p.Slider(L"Quality", 0, 100, (float)set_.quality, [](float v) { return XQualityWord(v) + Format(L" · %.0f%%", v); },
                         [this](float v, bool fin) { set_.quality = (int)std::lround(v); if (fin) { CfgSetInt(L"edit.av.quality", set_.quality); RebuildPanel(); } }, 1.f, 70.f);
            } else p.Label(f.group == FormatGroup::Video ? L"This format has a fixed, very high quality." : L"Lossless: the quality is always the best.");
        }
        if (f.bitrate) {
            static const double sizes[] = {0, 8, 10, 25, 50, 100, 500};
            int ss = x.fitCustom ? 7 : 0;
            if (!x.fitCustom) for (int i = 0; i < 7; ++i) if (std::fabs(sizes[i] - x.fitMB) < 0.01) ss = i;
            p.Dropdown(L"Fit in", {L"Any size (by quality)", L"8 MB", L"10 MB", L"25 MB", L"50 MB", L"100 MB", L"500 MB", L"Custom…"}, ss,
                       [this](int i) {
                           XState& xs = X();
                           xs.fitCustom = i == 7;
                           xs.fitMB = i == 7 ? (xs.fitMB > 0 ? xs.fitMB : 20) : sizes[i];
                           xs.preset = -1;
                           RebuildPanel();
                       });
            if (x.fitCustom)
                p.Numbers({{L"File size", x.fitMB, 0.5, 100000, 1, L"MB", [this](double v) { X().fitMB = v; X().preset = -1; RebuildPanel(); }, 1}});
        }

        // ---- audio
        if ((f.Audio() || f.target.Audio()) && ((AnyAudio() && !ed_.mute) || (IsAudioFile() && ed_.tr.HasAudible()))) {
            p.Section(L"Sound");
            LoudnessDropdown(p);
            if (!orig) {
                static const int rates[] = {0, 44100, 48000, 96000};
                int rs = 0;
                for (int i = 0; i < 4; ++i) if (rates[i] == x.sampleRate) rs = i;
                p.Dropdown(L"Sample rate", {DropdownOption(0, L"Original", src_.srate > 0 ? Format(L"%d Hz", src_.srate) : std::wstring()), L"44.1 kHz", L"48 kHz", L"96 kHz"}, rs,
                           [this](int i) { X().sampleRate = rates[i]; X().preset = -1; RebuildPanel(); });
            }
            if (!orig && f.target.a == Target::APcm)
                p.Dropdown(L"Bit depth", {DropdownOption(0, L"As the source", src_.abits > 16 ? L"24-bit" : L"16-bit"), L"16-bit", L"24-bit"},
                           x.pcmBits == 16 ? 1 : x.pcmBits == 24 ? 2 : 0, [this](int i) { X().pcmBits = i == 1 ? 16 : i == 2 ? 24 : 0; X().preset = -1; RebuildPanel(); });
        }

        // ---- split into parts
        if (!f.seq && !f.frame) {
            p.Section(L"Split into parts");
            p.Dropdown(L"Split", {L"Off (one file)", L"Every …", L"At every cut", L"At every marker"}, x.splitMode,
                       [this](int i) { X().splitMode = i; RebuildPanel(); });
            if (x.splitMode == kSplitEvery)
                p.Numbers({{L"Part length", x.splitLen, 1, 36000, 0, L"s", [this](double v) { X().splitLen = v; RebuildPanel(); }, 10}});
        }

        // ---- metadata
        if (!f.seq && !f.frame) {
            p.Section(L"Metadata");
            p.Toggle(L"Remove all metadata", x.metaStrip, [this](bool on) { X().metaStrip = on; RebuildPanel(); });
            p.Label(x.metaStrip ? L"Location, camera, dates, encoder and chapters are left out. Tags below are still written."
                                : L"The original's tags are kept. Tags filled in below replace them.");
            p.Buttons({{x.metaOpen ? ui::Icon::Up : ui::Icon::Down, L"Tags", [this] { X().metaOpen = !X().metaOpen; RebuildPanel(); }, false, true,
                        L"Set title, artist, album, comment and date"}});
            if (x.metaOpen) {
                p.TextBox(L"Title", x.mTitle, [this](const std::wstring& v) { X().mTitle = v; });
                p.TextBox(L"Artist", x.mArtist, [this](const std::wstring& v) { X().mArtist = v; });
                p.TextBox(L"Album", x.mAlbum, [this](const std::wstring& v) { X().mAlbum = v; });
                p.TextBox(L"Comment", x.mComment, [this](const std::wstring& v) { X().mComment = v; });
                p.TextBox(L"Date", x.mDate, [this](const std::wstring& v) { X().mDate = v; }, L"2026-11-29");
            }
        }

        // ---- codec
        const bool speed = !orig && !f.Audio() && !f.seq && !f.frame && !f.animated && !f.lossless, gpu = f.gpu && !Gpu().vendor.empty();
        const bool abr = !orig && ((f.Audio() && f.bitrate) || (f.group == FormatGroup::Video && !f.lossless));
        if (!speed && !gpu && !f.tenBit && !abr) return;
        p.Section(L"Codec");
        if (speed) p.Dropdown(L"Codec speed", {L"Fast", L"Balanced", L"Smaller file (slow)"}, x.codecSpeed, [this](int i) { X().codecSpeed = i; });
        if (gpu) p.Toggle(L"Use GPU encoder", set_.gpu, [this](bool on) { set_.gpu = on; CfgSetInt(L"edit.av.gpu", on ? 1 : 0); });
        if (f.tenBit) p.Dropdown(L"Pixel format", {L"8-bit", L"10-bit"}, x.ten ? 1 : 0, [this](int i) { X().ten = i == 1; });
        if (f.bitrate && !f.Audio())
            p.Numbers({{L"Video bit rate (0 = by quality)", (double)x.vkbps, 0, 200000, 0, L"kbps", [this](double v) { X().vkbps = (int)v; RebuildPanel(); }, 500}});
        if (abr) p.Numbers({{L"Audio bit rate (0 = by quality)", (double)x.akbps, 0, 512, 0, L"kbps", [this](double v) { X().akbps = (int)v; RebuildPanel(); }, 32}});
    }

    // The header's Export copy: the first click shows the choices, the next one exports with them.
    void ExportNow() override { DoExport(); }

    void DoExport() {
        const ExportFormat* fp = probed_ ? XFormat() : nullptr;
        if (!fp || JobRunning()) return;
        if (FfmpegExe().empty()) { Note(MissingDepText(Dep::Ffmpeg), true); return; }
        const auto result = XResult(*fp, XSettings(*fp));
        if (!result.ok) { Note(result.why.empty() ? L"The marked range is empty." : result.why, true); return; }
        if (TestMode()) { Note(L"(test) use x:export <path>"); return; }
        const ExportFormat f = *fp;
        std::wstring out;
        if (!PickPath(Hwnd(), L"Export copy", XDir(), XName(f), f.label, f.ext, out)) return;
        X().dir = DirOf(out);
        RunPanelExport(f, out);
    }

    // The range alone (Timeline panel, project menu): opens the Export panel set to it. With a path (tests) it exports at once.
    void ExportRange(std::wstring out = {}) {
        if (!RangeOk() || (!HasPicture() && !IsAudioFile())) return;
        if (SoundSource() && out.empty()) { SoundExport(false); return; }
        if (IsAudioFile()) X().splitMode = kSplitOff;
        exportRange_ = true;
        if (out.empty()) { if (CurrentTool() == kExport) RebuildPanel(); else SetTool(kExport); return; }
        const ExportFormat* f = FindFormat(IsAudioFile() ? 19 : 1);
        if (f && FormatAvailable(*f)) RunPanelExport(*f, out);
    }

    std::vector<std::wstring> SourceFiles() const {
        std::vector<std::wstring> v = EditFiles();
        for (auto& s : srcs_) if (s.seq) v.insert(v.end(), s.seqFiles.begin(), s.seqFiles.end());
        return v;
    }

    void RunPanelExport(const ExportFormat& f, const std::wstring& path) {
        if (!probed_ || JobRunning()) return;
        if (voPhase_) { Note(L"Finish the voice-over before exporting.", true); return; }
        Sources s = srcs_;
        Edits e;
        Settings st = Filled(XSettings(f));
        if (!XEdits(f, e, &st)) { Note(L"The marked range holds no footage.", true); return; }
        const SplitSpec sp = XSplit(f);
        int w, h;
        XSize(f, w, h);
        double fps = !f.id || XFps(f) <= 0 ? Fps() : XFps(f), bytes = 0;
        const XOutcome outcome = XResult(f, st);
        XEstimate(f, st, outcome, w, h, fps, f.target.Audio(), &bytes);
        // Build numbered paths lazily on the worker. The length is an
        // estimate only, never permission to overwrite an additional frame.
        auto points = sp.mode == kSplitOff ? std::vector<double>() : SplitPoints(e, sp);
        auto names = sp.mode == kSplitMarkers && f.Audio() ? ChapterList(e, points) : ChapterNames{};
        const size_t count = f.seq ? (size_t)std::clamp(std::ceil(outcome.secs * fps) + 1.0, 1.0, 200000.0)
                                   : points.size() + 1;
        const bool many = f.seq || count > 1;
        auto check = std::make_shared<ExportCheck>();
        RunJob(L"Exporting " + f.label, [check, path, count, names = std::move(names), ext = f.seq ? f.target.ext : std::wstring(), sources = SourceFiles()](Job& job, std::wstring&) mutable {
            job.Progress(0.f, L"Checking the destination");
            *check = CheckExport(path, count, ext, sources, job, std::move(names));
            if (check->error.empty() && (count > 1 || !ext.empty())) {
                for (const auto& file : sources) {
                    if (job.Cancelled()) return false;
                    check->inputs.emplace_back(file, ReadEditFileRevision(file));
                }
            }
            return true;
        }, [this, check, f, s, e, st, sp, path, bytes, many](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(L"Couldn't check the destination. " + err, true); return; }
            if (!check->error.empty()) { Note(check->error + L".", true); return; }
            // The file dialog has asked about the one name it showed; numbered files are asked about here.
            const int old = (int)check->approved.size();
            if (many && old && Ask(L"Replace existing files?", Format(L"%d file%s of this export already exist%s in ", old, old == 1 ? L"" : L"s", old == 1 ? L"s" : L"") + DirOf(path) + L".",
                                   {L"&Replace"}, L"", nullptr, -1) < 0) return;
            if (check->space && bytes > double(check->space) &&
                Ask(L"There may not be enough space", L"This export needs about " + FormatSize((uint64_t)bytes) + L". " + DirOf(path) + L" has " + FormatSize(check->space) + L" free.",
                    {L"&Export anyway"}, L"", nullptr, -1) < 0) { Note(L"Not exported: not enough space.", true); return; }
            StartExport(f, s, e, st, sp, path, check);
        });
    }

    ExportHistory history_;
    void RetryExport() {
        if (!history_.retryExport_ || JobRunning() || voPhase_) return;
        ExecuteExport(history_.retryExport_, true);
    }
    void StartExport(const ExportFormat& f, const Sources& s, const Edits& e, const Settings& st, const SplitSpec& sp, const std::wstring& path,
                     std::shared_ptr<const ExportCheck> check) {
        auto plan = std::make_shared<ExportPlan>(ExportPlan{f, s, e, st, sp, path, check});
        history_.retryExport_.reset();
        history_.lastExport_ = {};
        history_.lastPath_.clear();
        history_.lastNames_.clear();
        ExecuteExport(plan, false);
    }
    void ExecuteExport(std::shared_ptr<const ExportPlan> plan, bool retry) {
        auto out = std::make_shared<OutputReport>(history_.lastExport_);
        RunJob(L"Exporting " + plan->format.label, [plan, out, retry](Job& job, std::wstring& err) {
            return WriteOutputs(*plan, *out, retry, job, err);
        }, [this, plan, out](bool ok, bool cancelled, const std::wstring& err) {
            bool multi = plan->format.seq || out->total > 1;
            if (multi) {
                history_.lastExport_ = *out;
                history_.lastExport_.stopped = cancelled;
                history_.lastExport_.failed = !ok && !cancelled && out->total > out->saved ? 1 : 0;
                history_.lastExport_.error = ok || cancelled ? L"" : err;
                history_.lastPath_ = plan->path;
                history_.lastNames_ = plan->check->names;
                history_.frameExt_ = plan->format.seq ? plan->format.target.ext : L"";
                history_.outputPage_ = 0;
                history_.showOutputs_ = false;
                history_.retryExport_ = ok || (out->total && out->saved == out->total) ? nullptr : plan;
                RebuildPanel();
            }
            if (ok) {
                if (plan->format.seq) Note(Format(L"Exported %zu pictures to ", out->saved) + NameOf(DirOf(plan->path)));
                else if (out->saved > 1) Note(Format(L"Exported %zu files: ", out->saved) + NameOf(PartPath(plan->path, 0, (int)out->total, plan->check->names)) + L" …");
                else Note(L"Exported " + NameOf(plan->path));
            } else if (multi) Note(history_.lastExport_.Summary() + L" · " + DirOf(history_.lastPath_) + L" · See Export", true);
            else if (!cancelled) Note(L"Couldn't export: " + err, true);
        });
    }

    // x:export_info (tests): what the panel promises. x:export_quick <0 original, 1 mp4, 2 smaller, 3 audio, 4 wav>
    std::wstring ExportInfo() {
        const ExportFormat* fp = XFormat();
        if (!fp) return L"FAIL nothing to export";
        const ExportFormat f = *fp;
        Settings st = XSettings(f);
        XOutcome o = XResult(f, st);
        int w, h;
        XSize(f, w, h);
        double b = 0, fps = !f.id || XFps(f) <= 0 ? Fps() : XFps(f);
        XEstimate(f, st, o, w, h, fps, f.target.Audio() && AnyAudio(), &b);
        return Format(L"format=%d size=%dx%d secs=%.3f bytes=%.0f copied=%d lossless=%d early=%.3f quick=%d original=%d range=%d name=%s", f.id, w, h, o.secs, b,
                      o.copies, o.all, o.early, XQuickNow(f), Original() != nullptr, XRange(f), XName(f).c_str());
    }

    // x:export <format id> <path> [key=value ...]  (tests)  keys: res=WxH fit=0|1|2 fps=N q=N kbps=N
    std::wstring ExportTestCommand(const std::wstring& arg) {
        std::vector<std::wstring> w;
        size_t p = 0;
        while (p < arg.size()) {
            while (p < arg.size() && arg[p] == L' ') ++p;
            if (p >= arg.size()) break;
            // Test scripts may export into a worktree with spaces in its path.
            if (w.size() == 1 && arg[p] == L'"') {
                const size_t end = arg.find(L'"', p + 1);
                if (end == std::wstring::npos || end == p + 1 ||
                    (end + 1 < arg.size() && arg[end + 1] != L' ')) return L"FAIL invalid quoted export path";
                w.push_back(arg.substr(p + 1, end - p - 1));
                p = end + 1;
                continue;
            }
            size_t e = arg.find(L' ', p);
            if (e == std::wstring::npos) e = arg.size();
            w.push_back(arg.substr(p, e - p));
            p = e;
        }
        if (w.size() < 2) return L"FAIL usage: export <id> <path> [res=WxH fit= fps= q= kbps= abr= anim]";
        XState& x = X();
        x.fitMB = 0;
        x.fitCustom = false;
        x.splitMode = kSplitOff;
        x.metaStrip = false;
        x.mTitle.clear(); x.mArtist.clear(); x.mAlbum.clear(); x.mComment.clear(); x.mDate.clear();
        x.sampleRate = x.pcmBits = 0;
        x.akbps = 0;
        if (w[0].rfind(L"preset", 0) == 0) {   // export preset<i> <path> [overrides]: a row of ExportPresets()
            ApplyPreset(_wtoi(w[0].c_str() + 6));
            w[0] = std::to_wstring(x.fmt);
        }
        exportRange_ = false;
        const ExportFormat* f = w[0] == L"0" ? Original() : FindFormat(_wtoi(w[0].c_str()));
        if (!f || (f->id && !FormatAvailable(*f))) return L"FAIL format not available";
        x.fmt = f->id;
        x.group = (int)f->group;
        if (f->animated) XApplyAnimDefaults();
        XSel& s = XSelFor(*f);
        for (size_t i = 2; i < w.size(); ++i) {
            size_t eq = w[i].find(L'=');
            std::wstring k = w[i].substr(0, eq), v = eq == std::wstring::npos ? L"" : w[i].substr(eq + 1);
            if (k == L"range") { exportRange_ = v == L"1"; if (exportRange_ && !RangeOk()) return L"FAIL no range"; }
            else if (k == L"res") {
                if (v == L"orig") s.res = 0;
                else { int a = 0, b = 0; if (swscanf_s(v.c_str(), L"%dx%d", &a, &b) == 2) { s.res = kCustomRes; s.cw = a; s.ch = b; s.lock = false; } }
                const auto& rs = Resolutions();
                for (size_t k2 = 1; k2 + 1 < rs.size(); ++k2) if (s.res == kCustomRes && rs[k2].w == s.cw && rs[k2].h == s.ch) s.res = (int)k2;
            }
            else if (k == L"fit") s.fit = _wtoi(v.c_str());
            else if (k == L"fps") { double d = wcstod(v.c_str(), nullptr); if (d <= 0) s.fpsIdx = 0; else { s.fpsIdx = kCustomFps; s.cfps = d; } }
            else if (k == L"q") set_.quality = _wtoi(v.c_str());
            else if (k == L"kbps") x.vkbps = _wtoi(v.c_str());
            else if (k == L"abr") x.akbps = _wtoi(v.c_str());
            else if (k == L"ten") x.ten = v == L"1";
            else if (k == L"loop") x.loop = v == L"1";
            else if (k == L"gpu") set_.gpu = v == L"1";
            else if (k == L"mb") x.fitMB = wcstod(v.c_str(), nullptr);
            // split=every:N|cuts|markers  strip=1  title=/artist=/album=/comment=/date= (_ = space)  sr=N  bits=N
            //     wave=0|1|2 (shape)  wcolor=RRGGBB
            else if (k == L"split") {
                if (v.rfind(L"every:", 0) == 0) { x.splitMode = kSplitEvery; x.splitLen = wcstod(v.c_str() + 6, nullptr); }
                else x.splitMode = v == L"cuts" ? kSplitCuts : v == L"markers" ? kSplitMarkers : kSplitOff;
            }
            else if (k == L"strip") x.metaStrip = v == L"1";
            else if (k == L"title" || k == L"artist" || k == L"album" || k == L"comment" || k == L"date") {
                std::wstring t = v;
                for (auto& c : t) if (c == L'_') c = L' ';
                (k == L"title" ? x.mTitle : k == L"artist" ? x.mArtist : k == L"album" ? x.mAlbum : k == L"comment" ? x.mComment : x.mDate) = t;
            }
            else if (k == L"sr") x.sampleRate = _wtoi(v.c_str());
            else if (k == L"bits") x.pcmBits = _wtoi(v.c_str());
            else if (k == L"wave") x.waveShape = std::clamp(_wtoi(v.c_str()), 0, 2);
            else if (k == L"wcolor") x.waveColor = wcstoul(v.c_str(), nullptr, 16);
        }
        RunPanelExport(*f, w[1]);
        int ww, hh;
        XSize(*f, ww, hh);
        return Format(L"exporting %s %d x %d", f->label.c_str(), ww, hh);
    }
