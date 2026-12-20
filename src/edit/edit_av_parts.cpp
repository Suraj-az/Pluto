// Pluto - Quick Edit video & audio editor: exports that make more than one file or run without the editor.
//
//   - Split into parts: the edit cut into N files (every N seconds of output, at every cut / clip, at every marker), each
//     one an ordinary export of a slice of the timeline (SliceTimeline). Loudness is measured once over the whole edit, so
//     every part gets the same gain.
//   - QuickExport: the editor's export for one file and a preset, headless - what Explorer's quick actions run in a
//     `--job` process. Same builder, same presets, no window.
#include "edit/edit_av.h"
#include <algorithm>
#include <cmath>
#include <set>

namespace glimpse::edit::av {

// ================================================================================================ split
std::vector<double> SplitPoints(const Edits& e, const SplitSpec& sp) {
    std::vector<double> v;
    const double total = CutTotal(e);
    if (total <= 0 || e.clips.empty()) return v;
    const double speed = e.speed > 0 ? e.speed : 1;
    if (sp.mode == kSplitEvery) {
        double step = std::max(1.0, sp.len) * speed;   // seconds of output -> the cut-together axis
        for (double x = step; x < total - 0.25 * speed && v.size() < 999; x += step) v.push_back(x);   // no sliver at the end
    } else if (sp.mode == kSplitCuts) {
        double s = 0;
        for (size_t i = 0; i + 1 < e.clips.size(); ++i) { s += e.multi ? e.clips[i].Len() : e.clips[i].out - e.clips[i].in; v.push_back(s); }
    } else if (sp.mode == kSplitMarkers) {
        for (double m : e.markers) {
            double x = -1;
            if (e.multi) x = m;
            else {   // markers are on the source axis: where that moment ends up after the cuts (none if it was cut)
                double s = 0;
                for (auto& c : e.clips) { if (m >= c.in && m < c.out) { x = s + (m - c.in); break; } s += c.out - c.in; }
            }
            if (x > 0.05 && x < total - 0.05) v.push_back(x);
        }
    }
    std::sort(v.begin(), v.end());
    std::vector<double> r;
    for (double x : v) if (r.empty() || x - r.back() > 0.05) r.push_back(x);
    return r;
}

std::wstring PartPath(const std::wstring& path, int i, int n, const ChapterNames& names) {
    size_t dot = path.find_last_of(L'.'), slash = path.find_last_of(L"\\/");
    bool hasExt = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash);
    std::wstring stem = hasExt ? path.substr(0, dot) : path, ext = hasExt ? path.substr(dot) : L"";
    // Keep the unique number even when names repeat or collapse after filtering.
    auto name = i >= 0 && size_t(i) < names.size() ? names[i].substr(0, 48) : std::wstring();
    if (!name.empty() && IS_HIGH_SURROGATE(name.back())) name.pop_back();
    for (auto& ch : name) if (ch < 32 || wcschr(L"\\/:*?\"<>|", ch)) ch = L'_';
    name.erase(0, name.find_first_not_of(L" ."));
    name.erase(name.find_last_not_of(L" .") + 1);
    return stem + Format(L"_%0*d", n >= 100 ? 3 : 2, i + 1) + (name.empty() ? L"" : L" - " + name) + ext;
}

bool PublishExport(EditSaveStage& stage, const std::wstring& path, const ExportApprovals& approved, Job& job, std::wstring& err) {
    EditFileRevision expected, published;
    if (auto it = approved.find(path); it != approved.end()) expected = it->second;
    else expected.error = ERROR_FILE_NOT_FOUND;
    DWORD x = stage.Publish(path, expected, job, published);
    if (!x) return true;
    err = NameOf(path) + (x == ERROR_REVISION_MISMATCH || x == ERROR_FILE_EXISTS || x == ERROR_ALREADY_EXISTS
        ? L" changed during export. Choose another name." : L" couldn't be saved. " + SysErrorText(x));
    if (!stage.Recovery().empty()) err += L" Check the files in " + stage.Recovery();
    return false;
}

static bool ExportOne(const Sources& ss, const Edits& e, const Target& t, const Settings& st, const KeyframeSets& kf,
                      const std::wstring& out, Job& job, std::wstring& err, OutputReport* report,
                      const ExportApprovals& approved, bool part) {
    EditSaveStage stage;
    if (DWORD x = stage.Create(out)) { err = SysErrorText(x); return false; }
    if (!RunExport(ss, e, t, st, kf, stage.File(), job, err) || job.Cancelled()) return false;
    // A commit seals the Job. Each numbered part has its own short commit,
    // leaving cancellation available while encoding the remaining parts.
    Job commit;
    if (!PublishExport(stage, out, approved, part ? commit : job, err)) return false;
    if (report) ++report->saved;
    return true;
}

std::wstring FramePath(const std::wstring& path, int n, const std::wstring& ext) {
    const std::wstring e = ExtOf(path);
    return (e.empty() ? path : path.substr(0, path.size() - e.size() - 1)) + Format(L"_%04d.", n) + ext;
}

// Encode to a private folder first. Count the real frames, including any
// beyond the estimate, before allowing a single replacement.
bool ExportFrames(const Sources& s, const Edits& e, const Target& t, const Settings& st, const std::wstring& path,
                  Job& job, std::wstring& err, OutputReport& report, const ExportApprovals& approved) {
    std::wstring dir = DirOf(path) + Format(L"\\.pluto-frames-%lu-%llu", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    if (!CreateDirectoryW(dir.c_str(), nullptr)) { err = L"can't write in " + DirOf(path); return false; }
    SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_HIDDEN);
    std::wstring pattern;
    for (wchar_t c : dir) { pattern += c; if (c == L'%') pattern += c; }
    pattern += L"\\%06d." + t.ext;
    auto frame = [&](int i) { return dir + Format(L"\\%06d.", i) + t.ext; };
    bool ok = RunExport(s, e, t, st, {}, pattern, job, err);
    int count = 0;
    while (GetFileAttributesW(frame(count + 1).c_str()) != INVALID_FILE_ATTRIBUTES) {
        ++count;
        if (!ok || job.Cancelled() || size_t(count) <= report.saved) continue;
        const auto to = FramePath(path, count, t.ext);
        auto old = approved.find(to);
        if (old == approved.end() ? GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES
                                  : !old->second.Matches(ReadEditFileRevision(to))) {
            err = NameOf(to) + L" changed during export. Choose another name.";
            ok = false;
        }
    }
    if (ok && !count) { ok = false; err = L"No pictures were produced."; }
    // Re-render a sequence privately on retry, but never touch the committed prefix.
    if (ok && !job.Cancelled()) {
        if (report.total && report.total != size_t(count)) { ok = false; err = L"The frame count changed. Start a new export."; }
        else report.total = count;
    }
    const size_t first = report.saved;
    for (int i = 1; i <= count; ++i) {
        const auto from = frame(i);
        if (size_t(i) <= first) { DeleteFileW(from.c_str()); continue; }
        if (ok && !first && report.TestStop(job)) { ok = false; err = L"Interrupted picture export"; }
        if (job.Cancelled()) ok = false;
        if (ok) {
            const auto to = FramePath(path, i, t.ext);
            if (!approved.count(to)) {
                if (MoveFileW(from.c_str(), to.c_str())) { ++report.saved; continue; }
                err = L"couldn't write " + NameOf(to);
            } else {
                EditSaveStage stage;
                Job commit;
                if (DWORD x = stage.Create(to)) err = SysErrorText(x);
                else if (!MoveFileW(from.c_str(), stage.File().c_str())) err = SysErrorText(GetLastError());
                else if (PublishExport(stage, to, approved, commit, err)) { ++report.saved; continue; }
            }
            ok = false;
        }
        DeleteFileW(from.c_str());
    }
    RemoveDirectoryW(dir.c_str());
    return ok;
}

bool RunSplitExport(const Sources& ss, const Edits& e, const Target& t, const Settings& stIn, const KeyframeSets& kfIn, const SplitSpec& sp,
                    const std::wstring& path, Job& job, std::wstring& err, OutputReport* report, const ExportApprovals& approved, const ChapterNames& names) {
    std::vector<double> pts = sp.mode == kSplitOff ? std::vector<double>() : SplitPoints(e, sp);
    Settings st = stIn;
    if (report) report->total = pts.size() + 1;
    if (pts.empty()) return ExportOne(ss, e, t, st, kfIn, path, job, err, report, approved, false);
    KeyframeSets kf = kfIn;
    kf.resize(ss.size());
    // Stream-copied parts start on keyframes: find them once instead of once per part.
    if ((!st.xo || t.remux) && CopyStatus(ss, e, detail::RemuxTarget(ss, e, t)).video)
        for (size_t i = 0; i < ss.size(); ++i)
            if (ss[i].hasVideo && !ss[i].intraOnly && !ss[i].seq && kf[i].empty()) {
                job.Progress(0, L"Finding keyframes…");
                ProbeKeyframes(ss[i], kf[i], [&job] { return job.Cancelled(); });
                if (job.Cancelled()) return false;
                if (kf[i].empty()) kf[i].push_back(0);
            }
    // One loudness measurement for all the parts: they come out equally loud (and it's only done once).
    if (e.normalize && t.Audio() && !st.loud.ok) {
        std::wstring merr;
        if (!MeasureLoudness(ss, e, st, kf, job, st.loud, merr)) {
            if (job.Cancelled()) return false;
            Log(L"edit.av: split: loudness not measured (%s)", merr.c_str());
        }
    }
    std::vector<double> b{0};
    b.insert(b.end(), pts.begin(), pts.end());
    b.push_back(CutTotal(e));
    const int n = (int)b.size() - 1;
    Edits all = e;
    PinFormat(ss, all);
    Log(L"edit.av: split into %d parts", n);
    const int first = report ? (int)report->saved : 0;
    for (int i = first; i < n; ++i) {
        if (job.Cancelled()) return false;
        if (report && !first && report->TestStop(job)) { err = L"Interrupted part export"; return false; }
        Edits ep = SliceTimeline(all, b[i], b[i + 1], true);
        if (ep.clips.empty()) { err = Format(L"Part %d contains no media.", i + 1); return false; }
        if (i > 0) ep.fadeIn = 0;           // the global fades belong to the very start and end
        if (i < n - 1) ep.fadeOut = 0;
        Settings s2 = st;
        s2.progBase = float(i) / n;
        s2.progSpan = 1.f / n;
        s2.progPrefix = Format(L"Part %d of %d · ", i + 1, n);
        if (e.multi && st.speech && !st.speech->empty()) {   // the speech curve is on the sequence axis (100 per second)
            size_t from = std::min(st.speech->size(), (size_t)std::llround(b[i] * 100));
            s2.speech = std::make_shared<const std::vector<float>>(st.speech->begin() + from, st.speech->end());
        }
        if (!ExportOne(ss, ep, t, s2, kf, PartPath(path, i, n, names), job, err, report, approved, true)) {
            if (!job.Cancelled() && !err.empty()) err = Format(L"part %d: ", i + 1) + err;
            return false;
        }
    }
    return true;
}

ExportCheck CheckExport(const std::wstring& path, size_t count, const std::wstring& frames,
                               const std::vector<std::wstring>& sources, Job& job, ChapterNames names) {
    ExportCheck r;
    r.names = std::move(names);
    const auto folder = DirOf(path);
    std::set<std::wstring> own;
    for (const auto& s : sources) own.insert(ToLower(s));
    std::set<std::pair<ULONGLONG, std::array<BYTE, 16>>> ids;
    bool lookedUp = false;
    for (size_t n = 0; n < count; ++n) {
        if (job.Cancelled()) return r;
        const auto o = !frames.empty() ? FramePath(path, (int)n + 1, frames)
                     : count == 1 ? path : PartPath(path, (int)n, (int)count, r.names);
        if (own.count(ToLower(o))) { r.error = NameOf(o) + L" is used in this edit. Choose another name"; return r; }
        DWORD a = GetFileAttributesW(o.c_str());
        if (a == INVALID_FILE_ATTRIBUTES) {
            DWORD x = GetLastError();
            if (x == ERROR_FILE_NOT_FOUND || x == ERROR_PATH_NOT_FOUND) continue;
            r.error = L"Can't check " + NameOf(o) + L". " + SysErrorText(x);
            return r;
        }
        if (a & FILE_ATTRIBUTE_DIRECTORY) { r.error = NameOf(o) + L" is a folder"; return r; }
        if (!lookedUp) {
            for (const auto& s : sources) {
                if (job.Cancelled()) return r;
                auto source = ReadEditFileRevision(s);
                if (source.Valid()) ids.emplace(source.volume, source.id);
            }
            lookedUp = true;
        }
        auto rev = ReadEditFileRevision(o);
        if (!rev.Valid()) {
            r.error = rev.error == ERROR_SHARING_VIOLATION ? NameOf(o) + L" is open in another program. Close it there or choose another name"
                                                          : L"Can't check " + NameOf(o) + L". " + SysErrorText(rev.error);
            return r;
        }
        if (ids.count({rev.volume, rev.id})) { r.error = NameOf(o) + L" is used in this edit. Choose another name"; return r; }
        r.approved.emplace(o, rev);
        if (a & FILE_ATTRIBUTE_READONLY) { r.error = NameOf(o) + L" is read-only. Choose another name"; return r; }
        HANDLE h = CreateFileW(o.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            r.error = GetLastError() == ERROR_SHARING_VIOLATION ? NameOf(o) + L" is open in another program. Close it there or choose another name"
                                                                : L"Windows doesn't allow replacing " + NameOf(o) + L". Choose another name";
            return r;
        }
        CloseHandle(h);
    }
    std::wstring probe = folder + Format(L"\\.pluto-check-%lu-%llu", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        r.error = e == ERROR_PATH_NOT_FOUND ? L"The folder isn't there any more: " + folder : L"Pluto can't write in " + folder + L". Choose another folder";
        return r;
    }
    CloseHandle(h);
    ULARGE_INTEGER space{};
    if (GetDiskFreeSpaceExW(folder.c_str(), &space, nullptr, nullptr)) r.space = space.QuadPart;
    wchar_t t[32];
    if (GetEnvironmentVariableW(L"PLUTO_TEST_FREE", t, 32)) r.space = _wcstoui64(t, nullptr, 10);
    return r;
}

static std::wstring OutputName(const std::wstring& path, const std::wstring& ext, size_t i, size_t count, const ChapterNames& names) {
    return ext.empty() ? PartPath(path, (int)i, (int)count, names) : FramePath(path, int(i + 1), ext);
}
void ExportHistory::Show(Panel& p, std::function<void()> refresh, std::function<void()> retry) {
    if (lastPath_.empty()) return;
    p.Section(L"Last export");
    p.Label(lastExport_.Summary(), false);
    p.Label(DirOf(lastPath_));
    if (!lastExport_.error.empty()) p.Label(lastExport_.error, false);
    if (retryExport_) {
        p.Label(L"Retry uses the previous edit and only writes missing names.");
        p.Buttons({{0, L"Retry unfinished", retry}});
    }
    p.Buttons({{0, showOutputs_ ? L"Hide files" : L"Show files", [this, refresh] { showOutputs_ = !showOutputs_; refresh(); }, false, lastExport_.total > 0},
               {0, L"Dismiss", [this, refresh] { retryExport_.reset(); lastPath_.clear(); lastNames_.clear(); refresh(); }}});
    if (!showOutputs_) return;
    const auto end = std::min(outputPage_ + 6, lastExport_.total);
    for (size_t i = outputPage_; i < end; ++i) {
        auto name = OutputName(lastPath_, frameExt_, i, lastExport_.total, lastNames_);
        p.Label(NameOf(name) + (i < lastExport_.saved ? L" · Saved" : L" · Unfinished"));
    }
    if (lastExport_.total > 6) p.Buttons({
        {0, L"Previous", [this, refresh] { if (outputPage_) outputPage_ -= 6; refresh(); }, false, outputPage_ > 0},
        {0, L"Next", [this, refresh] { outputPage_ += 6; refresh(); }, false, end < lastExport_.total}});
}

bool WriteOutputs(const ExportPlan& plan, OutputReport& out, bool retry, Job& job, std::wstring& err) {
    const auto& f = plan.format;
    ExportApprovals none;
    if (retry) {
        for (const auto& [file, before] : plan.check->inputs) {
            if (job.Cancelled()) return false;
            if (!before.Valid() || !before.Matches(ReadEditFileRevision(file))) {
                err = NameOf(file) + L" changed or is unavailable. Start a new export."; return false;
            }
        }
        for (size_t i = out.saved; i < out.total; ++i) {
            if (job.Cancelled()) return false;
            auto name = OutputName(plan.path, f.seq ? f.target.ext : L"", i, out.total, plan.check->names);
            if (!ReadEditFileRevision(name).Missing()) {
                err = NameOf(name) + L" is occupied. Move it or start a new export."; return false;
            }
        }
    }
    const auto& approvals = retry ? none : plan.check->approved;
    if (f.seq) return ExportFrames(plan.sources, plan.edits, f.target, plan.settings, plan.path, job, err, out, approvals);
    return RunSplitExport(plan.sources, plan.edits, f.target, plan.settings, {}, plan.split, plan.path, job, err, &out, approvals, plan.check->names);
}

// ================================================================================================ headless
static const ExportFormat* QuickFormat(const Source& s, const QuickOptions& o) {
    int id = o.format;
    const auto& ps = ExportPresets();
    if (!id && o.preset >= 0 && o.preset < (int)ps.size()) id = ps[o.preset].format;
    if (!id) {
        if (s.hasVideo && !s.image) id = 25;   // video: MP4, streams copied where they can be
        else {
            std::wstring e = ToLower(s.ext);
            id = e == L"m4a" || e == L"aac" || e == L"m4b" ? 18 : e == L"wav" || e == L"wave" ? 19 : e == L"flac" ? 20
               : e == L"opus" ? 21 : e == L"ogg" || e == L"oga" ? (s.acodec == "opus" ? 21 : 22) : 17;
        }
    }
    return FindFormat(id);
}

std::wstring QuickExtension(const Source& s, const QuickOptions& o) {
    const ExportFormat* f = QuickFormat(s, o);
    return f ? f->ext : L"mp4";
}

std::wstring QuickOutputPath(const std::wstring& inPath, const std::wstring& what, const std::wstring& ext) {
    size_t slash = inPath.find_last_of(L"\\/");
    std::wstring dir = slash == std::wstring::npos ? L"" : inPath.substr(0, slash + 1);
    std::wstring name = slash == std::wstring::npos ? inPath : inPath.substr(slash + 1);
    size_t dot = name.find_last_of(L'.');
    std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot);
    for (int k = 1; k < 1000; ++k) {
        std::wstring p = dir + stem + L" (" + what + (k > 1 ? Format(L" %d", k) : L"") + L")." + ext;
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return p;
    }
    return dir + stem + L" (" + what + L")." + ext;
}

static int EvenUp(double v) { return std::max(2, (int)std::lround(v / 2) * 2); }

bool QuickExport(const std::wstring& inPath, const QuickOptions& o, const std::wstring& outPath, Job& job, std::wstring& err) {
    auto cancelled = [&job] { return job.Cancelled(); };
    if (FfmpegExe().empty()) { err = L"FFmpeg is missing - open Settings > Dependencies to install it"; return false; }
    job.Progress(0, L"Reading the file…");
    Sources ss(1);
    Source& s = ss[0];
    s.path = inPath;
    size_t dot = inPath.find_last_of(L'.');
    s.ext = dot == std::wstring::npos ? L"" : ToLower(inPath.substr(dot + 1));
    if (!ProbeSource(s, err, cancelled)) return false;
    if (s.image) { err = L"this is a picture, not a video"; return false; }
    if (s.duration <= 0) { err = L"the file has no length"; return false; }
    const ExportFormat* f = QuickFormat(s, o);
    if (!f || !FormatAvailable(*f)) { err = L"this FFmpeg can't make that format"; return false; }
    if (f->target.wave && s.hasVideo) { err = L"a waveform video is made from sound only files"; return false; }
    if (f->Picture() && !f->target.wave && !s.hasVideo) { err = L"the file has no picture"; return false; }
    if (f->Audio() && !s.hasAudio) { err = L"the file has no sound"; return false; }
    Edits e;
    e.AddClip(0, 0, s.duration);
    if (s.seq) e.fps = s.seqFps;
    e.mute = o.mute;
    e.channels = o.channels;
    e.precise = !f->target.remux;   // a remux copies the streams where it can
    Settings st;
    st.xo = true;
    st.quality = 70;
    st.gpu = false;
    st.metaStrip = o.metaStrip;
    const auto& ps = ExportPresets();
    const ExportPreset* pr = o.preset >= 0 && o.preset < (int)ps.size() ? &ps[o.preset] : nullptr;
    int ow, oh;
    OutputSize(s, e, ow, oh);
    if (pr) {
        if (pr->w > 0) {
            st.outW = pr->w;
            st.outH = pr->h > 0 ? pr->h : EvenUp(double(pr->w) * oh / std::max(1, ow));
            st.fit = pr->fit;
        } else if (pr->scale > 0) { st.outW = EvenUp(ow * pr->scale); st.outH = EvenUp(oh * pr->scale); }
        if (pr->fps > 0) st.outFps = pr->fps;
        else if (pr->fps < 0) st.outFps = ConstantRate(s.fps);
        if (pr->quality >= 0) st.quality = pr->quality;
        st.fitMB = pr->fitMB;
        if (pr->gifColors > 0) st.gifColors = pr->gifColors;
        st.audioKbps = pr->audioKbps;
        st.sampleRate = pr->sampleRate;
        st.pcmBits = pr->pcmBits;
        if (pr->loudness < 0) { e.normalize = true; e.loudI = pr->loudness; }
    }
    if (o.maxShort > 0 && st.outW == 0 && std::min(ow, oh) > o.maxShort) {   // Compress: smaller picture, same shape
        double k = double(o.maxShort) / std::min(ow, oh);
        st.outW = EvenUp(ow * k);
        st.outH = EvenUp(oh * k);
    }
    if (f->animated && st.outW == 0) { st.outW = std::min(480, ow); st.outH = EvenUp(double(st.outW) * oh / std::max(1, ow)); st.outFps = 15; }
    if (st.outW == ow && st.outH == oh) st.outW = st.outH = 0;
    if (o.quality >= 0) st.quality = std::clamp(o.quality, 0, 100);
    if (o.fitMB > 0) st.fitMB = o.fitMB;
    if (o.loudness < 0) { e.normalize = true; e.loudI = o.loudness; }
    static const int waveSize[3][2] = {{1920, 1080}, {1080, 1920}, {1080, 1080}};
    int ws = std::clamp(o.waveShape, 0, 2);
    st.waveW = waveSize[ws][0];
    st.waveH = waveSize[ws][1];
    st.waveColor = o.waveColor;
    if (f->frame) st.frameTime = std::min(1.0, s.duration / 2);
    Log(L"edit.av: quick export %s -> %s (%s)", inPath.c_str(), outPath.c_str(), f->label.c_str());
    if (f->seq) {
        OutputReport made;
        return ExportFrames(ss, e, f->target, st, outPath, job, err, made, {});
    }
    return RunSplitExport(ss, e, f->target, st, {}, o.split, outPath, job, err);
}

} // namespace glimpse::edit::av
