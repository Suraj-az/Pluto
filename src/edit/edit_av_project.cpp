// Pluto - Quick Edit video editor: the edit state as a small text file (drafts, autosave, crash recovery).
//
// Format: UTF-8 lines "<record>\t<key>=<value>\t...", values escaped (\\ \t \n \r). Records: file, src (in source order;
// src 0 = the opened file), ed, seq, clip, track, item, marker, bleep, end. Unknown records / keys are ignored, missing keys
// keep their defaults - so newer and older versions read each other's files. The number after "pluto-edit" only grows when
// an older Pluto could no longer read the file correctly: such a file is refused instead of being opened half.
//   - src / item carry "rel" (the path seen from the draft's folder), so a folder moved with its draft still opens.
//   - src carries the length, size and streams, so a missing file keeps its clips in place until it is found again.
//   - file carries end=1 when an "end" record closes the file: without it the file was cut off.
#include "edit/edit_av.h"
#include <algorithm>
#include <cmath>
#include <ctime>
#include <map>
#include <set>

namespace glimpse::edit::av {

std::wstring EditsDir() {
    wchar_t b[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(L"PLUTO_EDITS_DIR", b, MAX_PATH * 2);
    std::wstring d = n > 0 && n < MAX_PATH * 2 ? std::wstring(b, n) : DataDir() + L"\\edits";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

std::wstring ProjectPathFor(const std::wstring& file) {
    std::wstring l = ToLower(file);
    uint64_t h = 1469598103934665603ull;
    for (wchar_t c : l) { h ^= (uint64_t)c; h *= 1099511628211ull; }
    return EditsDir() + Format(L"\\%016llx.plutoedit", (unsigned long long)h);
}

namespace {

std::string Esc(const std::wstring& w) {
    std::string s = WideToUtf8(w), r;
    for (char c : s) {
        if (c == '\\') r += "\\\\";
        else if (c == '\t') r += "\\t";
        else if (c == '\n') r += "\\n";
        else if (c == '\r') r += "\\r";
        else r += c;
    }
    return r;
}

std::wstring Unesc(const std::string& s) {
    std::string r;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            r += n == 't' ? '\t' : n == 'n' ? '\n' : n == 'r' ? '\r' : n;
        } else r += s[i];
    }
    return Utf8ToWide(r.c_str());
}

struct W {
    std::string out;
    std::string line;
    void Begin(const char* rec) { line = rec; }
    void D(const char* k, double v) { char b[64]; snprintf(b, sizeof b, "\t%s=%.17g", k, v); line += b; }
    void I(const char* k, long long v) { char b[64]; snprintf(b, sizeof b, "\t%s=%lld", k, v); line += b; }
    void S(const char* k, const std::wstring& v) { line += std::string("\t") + k + "=" + Esc(v); }
    void End() { out += line + "\n"; }
};

using Rec = std::map<std::string, std::string>;
double Dv(const Rec& r, const char* k, double d) {
    auto i = r.find(k);
    if (i == r.end()) return d;
    double v = atof(i->second.c_str());
    return std::isfinite(v) ? std::clamp(v, -1e9, 1e9) : d;
}
int Ev(const Rec& r, const char* k, int d, int lo, int hi);
long long Iv(const Rec& r, const char* k, long long d) { auto i = r.find(k); return i == r.end() ? d : _atoi64(i->second.c_str()); }
int Ev(const Rec& r, const char* k, int d, int lo, int hi) { long long v = Iv(r, k, d); return v < lo || v > hi ? d : (int)v; }   // an index
std::wstring Sv(const Rec& r, const char* k) { auto i = r.find(k); return i == r.end() ? std::wstring() : Unesc(i->second); }

std::vector<std::wstring> Parts(const std::wstring& path) {
    std::vector<std::wstring> v;
    size_t p = 0;
    while (p <= path.size()) {
        size_t e = path.find(L'\\', p);
        if (e == std::wstring::npos) e = path.size();
        v.push_back(path.substr(p, e - p));
        p = e + 1;
    }
    return v;
}

// The path seen from folder dir ("..\\clips\\a.mp4"), "" on another drive or share.
std::wstring RelativeTo(const std::wstring& dir, const std::wstring& path) {
    if (dir.empty() || path.empty()) return {};
    auto a = Parts(dir), b = Parts(path);
    while (!a.empty() && a.back().empty()) a.pop_back();
    size_t root = path.rfind(L"\\\\", 0) == 0 ? 4 : 1, n = 0;   // \\\\server\\share or C:
    while (n < a.size() && n + 1 < b.size() && !_wcsicmp(a[n].c_str(), b[n].c_str())) ++n;
    if (n < root) return {};
    std::wstring r;
    for (size_t i = n; i < a.size(); ++i) r += L"..\\";
    for (size_t i = n; i < b.size(); ++i) r += (i > n ? L"\\" : L"") + b[i];
    return r;
}

// A draft can come from anywhere: only whole paths are used as they are, anything else is a name beside the draft.
bool WholePath(const std::wstring& p) {
    return (p.size() > 3 && iswalpha(p[0]) && p[1] == L':' && p[2] == L'\\') || (p.size() > 4 && p[0] == L'\\' && p[1] == L'\\');
}

bool IsFile(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

} // namespace

std::wstring FindMedia(const std::wstring& draftDir, const std::wstring& path, const std::wstring& rel) {
    if (WholePath(path) && IsFile(path)) return path;
    if (draftDir.empty()) return {};
    for (const std::wstring& r : {rel, NameOf(path)}) {
        if (r.empty() || r.find(L':') != std::wstring::npos || r[0] == L'\\') continue;
        wchar_t full[4096];
        DWORD n = GetFullPathNameW((draftDir + L"\\" + r).c_str(), 4096, full, nullptr);
        if (n && n < 4096 && IsFile(full)) return full;
    }
    return {};
}

// The live source table also holds deleted media for Undo. Persist only
// dependencies of this edit, keeping the opened file at slot zero. Older
// drafts include the undo-only entries, so use the same map on read.
template<class PathAt>
static std::vector<int> ProjectSources(const Edits& e, size_t size, PathAt pathAt) {
    std::set<std::wstring> layers;
    for (const auto& it : e.tr.items) if (!it.IsText()) layers.insert(ToLower(it.path));
    std::vector<int> map(size, -1);
    if (size) map[0] = 0;
    for (const auto& c : e.clips) if (!c.gap && (size_t)c.src < size) map[c.src] = 0;
    int slot = 0;
    for (size_t i = 0; i < size; ++i)
        if (map[i] >= 0 || (!layers.empty() && layers.count(ToLower(pathAt(i))))) map[i] = slot++;
    return map;
}

std::string SaveProject(const std::wstring& file, const Sources& ss, const Edits& e, const std::wstring& draft,
                        const std::map<std::wstring, std::wstring>& moved) {
    W w;
    const std::wstring dir = draft.empty() ? std::wstring() : DirOf(draft);
    auto at = [&](const std::wstring& p) { auto i = moved.find(p); return i == moved.end() ? p : i->second; };
    auto rel = [&](const std::wstring& p) { if (std::wstring r = RelativeTo(dir, p); !r.empty()) w.S("rel", r); };
    w.out = "pluto-edit\t" + std::to_string(kProjectVersion) + "\n";
    w.Begin("file"); w.S("path", file); rel(file); w.I("time", (long long)time(nullptr)); w.I("end", 1); w.End();
    auto map = ProjectSources(e, ss.size(), [&](size_t i) { return ss[i].path; });
    for (size_t i = 0; i < ss.size(); ++i) {
        if (map[i] < 0) continue;
        const auto& s = ss[i];
        std::wstring p = at(s.path);
        w.Begin("src"); w.S("path", p); rel(p);
        w.D("dur", s.duration); w.I("w", s.width); w.I("h", s.height); w.D("fps", s.fps); w.I("v", s.hasVideo); w.I("a", s.hasAudio);
        w.I("img", s.image);
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (!draft.empty() && GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa))
            w.I("bytes", (long long)((uint64_t(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow));
        w.End();
    }
    w.Begin("ed");
    w.D("minEnd", e.minEnd); w.I("multi", e.multi); w.I("nextClip", e.nextClip); w.I("aspect", e.aspect);
    w.D("cl", e.crop.left); w.D("ct", e.crop.top); w.D("cr", e.crop.right); w.D("cb", e.crop.bottom);
    w.I("rot", e.rot); w.I("flipH", e.flipH); w.I("flipV", e.flipV); w.I("resize", e.resize); w.I("customW", e.customW); w.I("customH", e.customH);
    w.I("keepAspect", e.keepAspect); w.D("speed", e.speed); w.I("mute", e.mute); w.D("volumeDb", e.volumeDb); w.D("fadeIn", e.fadeIn);
    w.D("fadeOut", e.fadeOut); w.I("normalize", e.normalize); w.I("precise", e.precise); w.D("fps", e.fps); w.D("duckDb", e.duckDb);
    w.I("nextItem", e.tr.nextId);
    w.D("loudI", e.loudI); w.I("channels", e.channels); w.I("bleepSound", e.bleepSound);
    if (e.clean.level || e.clean.rumble || e.clean.measured) {
        w.I("nrLevel", e.clean.level); w.I("nrRumble", e.clean.rumble); w.I("nrMeasured", e.clean.measured);
        w.D("nrFrom", e.clean.from); w.D("nrSpan", e.clean.span); w.D("nrRms", e.clean.rms);
        for (int i = 0; i < kNoiseBands; ++i) w.D(("nr" + std::to_string(i)).c_str(), e.clean.bands[i]);
    }
    w.End();
    w.Begin("seq"); w.I("w", e.seq.w); w.I("h", e.seq.h); w.D("fps", e.seq.fps); w.I("fit", e.seq.fit); w.I("bg", e.seq.bg); w.I("color", e.seq.color); w.End();
    for (auto& c : e.clips) {
        w.Begin("clip");
        w.I("gap", c.gap); w.I("id", c.id); w.I("src", c.gap ? 0 : (size_t)c.src < map.size() ? map[c.src] : -1); w.D("in", c.in); w.D("out", c.out); w.D("speed", c.speed); w.D("volDb", c.volDb); w.I("mute", c.mute);
        w.I("fit", c.fit); w.I("rot", c.rot); w.D("fadeIn", c.fadeIn); w.D("fadeOut", c.fadeOut); w.I("tk", c.tin.kind); w.D("tl", c.tin.len);
        w.I("rev", c.reverse);
        w.D("lb", c.look.bright); w.D("lc", c.look.contrast); w.D("ls", c.look.sat); w.D("lt", c.look.temp); w.D("le", c.look.expo);
        w.D("lti", c.look.tint);
        w.D("lsh", c.look.shadows);
        w.D("lhi", c.look.highlights);
        w.D("ldetail", c.look.sharpen);
        w.D("lsoft", c.look.blur);
        w.I("lf", c.look.filter); w.D("la", c.look.amount);
        w.I("kb", c.kb.on); w.D("kx0", c.kb.x0); w.D("ky0", c.kb.y0); w.D("kz0", c.kb.z0); w.D("kx1", c.kb.x1); w.D("ky1", c.kb.y1); w.D("kz1", c.kb.z1);
        w.End();
    }
    for (auto& t : e.tr.tracks) { w.Begin("track"); w.I("locked", t.locked); w.I("audio", t.audio); w.I("text", t.text); w.I("off", t.off); w.D("level", t.level); w.S("name", t.name); w.End(); }
    for (auto& it : e.tr.items) {
        w.Begin("item");
        w.I("id", it.id); w.I("track", it.track); w.I("kind", (int)it.kind); w.S("path", at(it.path)); rel(at(it.path)); w.D("start", it.start); w.D("dur", it.dur);
        w.D("in", it.in); w.D("fileDur", it.fileDur); w.I("w", it.w); w.I("h", it.h); w.I("srcAudio", it.srcAudio); w.I("mode", it.mode);
        const auto& a = it.transform;
        w.I("left", a.left); w.I("top", a.top); w.I("right", a.right); w.I("bottom", a.bottom);
        w.I("turns", a.turns); w.I("mx", a.mirrorX); w.I("my", a.mirrorY);
        w.D("px", it.px); w.D("py", it.py); w.D("pw", it.pw); w.D("opacity", it.opacity); w.D("volDb", it.volDb); w.D("fadeIn", it.fadeIn);
        w.D("fadeOut", it.fadeOut); w.I("duck", it.duck); w.I("voice", it.voice); w.I("detached", it.detachedFrom);
        if (it.IsText()) {
            const TextLook& l = it.tl;
            w.S("text", it.text); w.I("style", it.style); w.S("font", l.font); w.D("size", l.size); w.I("bold", l.bold); w.I("italic", l.italic);
            w.I("color", l.color); w.I("box", l.box); w.I("boxColor", l.boxColor); w.D("boxAlpha", l.boxAlpha); w.D("outline", l.outline);
            w.I("outlineColor", l.outlineColor); w.D("shadow", l.shadow); w.I("align", l.align); w.I("pos", l.pos); w.D("tx", l.tx); w.D("ty", l.ty);
        }
        w.End();
    }
    for (double m : e.markers) { w.Begin("marker"); w.D("t", m); w.End(); }
    for (auto& b : e.bleeps) { w.Begin("bleep"); w.D("a", b.a); w.D("b", b.b); w.End(); }
    w.Begin("end"); w.End();
    return w.out;
}

ProjectRead ReadProject(const std::string& text, ProjectFile& out) {
    out = ProjectFile{};
    if (text.rfind("pluto-edit\t", 0) != 0) return ProjectRead::NotADraft;
    out.version = atoi(text.c_str() + 11);
    if (out.version < 1) return ProjectRead::NotADraft;
    if (out.version > kProjectVersion) return ProjectRead::Newer;
    Edits& e = out.e;
    size_t p = text.find('\n');
    if (p == std::string::npos) return ProjectRead::Damaged;
    ++p;
    bool any = false, closes = false, closed = false;
    while (p < text.size()) {
        size_t nl = text.find('\n', p);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(p, nl - p);
        p = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t tab = line.find('\t');
        std::string rec = line.substr(0, tab);
        Rec r;
        while (tab != std::string::npos) {
            size_t nx = line.find('\t', tab + 1);
            std::string kv = line.substr(tab + 1, nx == std::string::npos ? std::string::npos : nx - tab - 1);
            size_t eq = kv.find('=');
            if (eq != std::string::npos) r[kv.substr(0, eq)] = kv.substr(eq + 1);
            tab = nx;
        }
        if (rec == "file") { out.file = Sv(r, "path"); out.rel = Sv(r, "rel"); closes = Iv(r, "end", 0) != 0; }
        else if (rec == "end") closed = true;
        else if (rec == "src") {
            if (out.src.size() >= kMaxSources) return ProjectRead::Damaged;
            ProjectSource s;
            s.rel = Sv(r, "rel");
            s.known = r.count("dur") > 0;
            s.s.path = Sv(r, "path"); s.s.ext = ExtOf(s.s.path); s.s.duration = std::max(0.0, Dv(r, "dur", 0));
            s.s.width = (int)std::clamp(Iv(r, "w", 0), 0LL, 65536LL); s.s.height = (int)std::clamp(Iv(r, "h", 0), 0LL, 65536LL);
            s.s.fps = std::clamp(Dv(r, "fps", 0), 0.0, 1000.0); s.s.hasVideo = Iv(r, "v", 1) != 0; s.s.hasAudio = Iv(r, "a", 0) != 0;
            s.s.image = Iv(r, "img", 0) != 0;
            s.bytes = Iv(r, "bytes", -1);
            out.src.push_back(s);
        } else if (rec == "ed") {
            out.legacy = !r.count("minEnd");
            e.minEnd = std::clamp(Dv(r, "minEnd", 0), 0.0, 86400.0);
            e.multi = Iv(r, "multi", 0) != 0; e.nextClip = (int)std::clamp(Iv(r, "nextClip", 1), 1LL, 1LL << 30); e.aspect = Ev(r, "aspect", 0, 0, (int)Aspects().size() - 1);
            e.crop = {(float)Dv(r, "cl", 0), (float)Dv(r, "ct", 0), (float)Dv(r, "cr", 1), (float)Dv(r, "cb", 1)};
            e.rot = Ev(r, "rot", 0, 0, 270) / 90 * 90; e.flipH = Iv(r, "flipH", 0) != 0; e.flipV = Iv(r, "flipV", 0) != 0; e.resize = Ev(r, "resize", 0, 0, (int)ResizePresets().size() - 1);
            e.customW = Ev(r, "customW", 0, 0, 32768); e.customH = Ev(r, "customH", 0, 0, 32768); e.keepAspect = Iv(r, "keepAspect", 1) != 0;
            e.speed = std::clamp(Dv(r, "speed", 1), 0.1, 10.0); e.mute = Iv(r, "mute", 0) != 0; e.volumeDb = Dv(r, "volumeDb", 0); e.fadeIn = Dv(r, "fadeIn", 0);
            e.fadeOut = Dv(r, "fadeOut", 0); e.normalize = Iv(r, "normalize", 0) != 0; e.precise = Iv(r, "precise", 0) != 0; e.fps = Dv(r, "fps", 0);
            e.duckDb = Dv(r, "duckDb", -12); e.tr.nextId = (int)std::clamp(Iv(r, "nextItem", 1), 1LL, 1LL << 30);
            e.loudI = Dv(r, "loudI", -16); e.channels = (int)std::clamp<long long>(Iv(r, "channels", 0), 0, kChSwap);
            e.bleepSound = (int)std::clamp<long long>(Iv(r, "bleepSound", 0), 0, 1);
            auto dB = [&](const char* k) { double v = Dv(r, k, -160); return std::isfinite(v) ? std::clamp(v, -200., 40.) : -160.; };
            e.clean.rumble = Iv(r, "nrRumble", 0) != 0; e.clean.measured = Iv(r, "nrMeasured", 0) != 0;
            if (e.clean.measured) {
                e.clean.level = Ev(r, "nrLevel", 0, 0, 3); e.clean.from = Dv(r, "nrFrom", 0); e.clean.span = Dv(r, "nrSpan", 0); e.clean.rms = dB("nrRms");
                for (int i = 0; i < kNoiseBands; ++i) e.clean.bands[i] = dB(("nr" + std::to_string(i)).c_str());
            }
        } else if (rec == "seq") {
            e.seq.w = Ev(r, "w", 0, 0, 32768); e.seq.h = Ev(r, "h", 0, 0, 32768); e.seq.fps = std::clamp(Dv(r, "fps", 0), 0.0, 1000.0); e.seq.fit = Ev(r, "fit", 0, 0, 2);
            e.seq.bg = Ev(r, "bg", 0, 0, 1); e.seq.color = (uint32_t)Iv(r, "color", 0);
        } else if (rec == "clip") {
            if (e.clips.size() >= kMaxClips) return ProjectRead::Damaged;
            Clip c;
            c.gap = Iv(r, "gap", 0) != 0;
            c.id = Ev(r, "id", 0, 0, 1 << 30);
            const long long src = Iv(r, "src", 0);
            if (!c.gap && (src < 0 || src >= (long long)kMaxSources)) return ProjectRead::Damaged;
            c.src = c.gap ? 0 : (int)src; c.in = Dv(r, "in", 0); c.out = Dv(r, "out", 0); c.speed = std::clamp(Dv(r, "speed", 1), 0.1, 10.0);
            c.volDb = Dv(r, "volDb", 0); c.mute = Iv(r, "mute", 0) != 0; c.fit = Ev(r, "fit", -1, -1, 2); c.rot = Ev(r, "rot", 0, 0, 270) / 90 * 90;
            c.fadeIn = Dv(r, "fadeIn", 0); c.fadeOut = Dv(r, "fadeOut", 0); c.tin.kind = Ev(r, "tk", 0, 0, kTransCount - 1); c.tin.len = Dv(r, "tl", 0.5);
            c.reverse = Iv(r, "rev", 0) != 0;
            c.look.bright = (float)Dv(r, "lb", 0); c.look.contrast = (float)Dv(r, "lc", 0); c.look.sat = (float)Dv(r, "ls", 0);
            c.look.tint = std::clamp((float)Dv(r, "lti", 0), -1.f, 1.f);
            c.look.shadows = std::clamp((float)Dv(r, "lsh", 0), -1.f, 1.f);
            c.look.highlights = std::clamp((float)Dv(r, "lhi", 0), -1.f, 1.f);
            c.look.sharpen = std::clamp((float)Dv(r, "ldetail", 0), 0.f, 1.f);
            c.look.blur = std::clamp((float)Dv(r, "lsoft", 0), 0.f, 1.f);
            c.look.temp = (float)Dv(r, "lt", 0); c.look.expo = (float)Dv(r, "le", 0); c.look.filter = Ev(r, "lf", 0, 0, kFilterCount - 1); c.look.amount = (float)Dv(r, "la", 1);
            c.kb.on = Iv(r, "kb", 0) != 0; c.kb.x0 = (float)Dv(r, "kx0", 0.5); c.kb.y0 = (float)Dv(r, "ky0", 0.5); c.kb.z0 = (float)Dv(r, "kz0", 1);
            c.kb.x1 = (float)Dv(r, "kx1", 0.5); c.kb.y1 = (float)Dv(r, "ky1", 0.5); c.kb.z1 = (float)Dv(r, "kz1", 1.25);
            e.clips.push_back(c);
            any = true;
        } else if (rec == "track") {
            Track t;
            t.locked = Iv(r, "locked", 0) != 0;
            t.audio = Iv(r, "audio", 0) != 0; t.text = Iv(r, "text", 0) != 0; t.off = Iv(r, "off", 0) != 0; t.level = (float)Dv(r, "level", 1);
            t.name = Sv(r, "name");
            if ((t.text && t.audio) || (t.text ? e.tr.CountText() : e.tr.Count(t.audio)) >= kMaxExtraPerKind) return ProjectRead::Damaged;
            e.tr.tracks.push_back(t);
        } else if (rec == "item") {
            TrackItem it;
            it.id = Ev(r, "id", 0, 0, 1 << 30);
            auto row = Iv(r, "track", 0);
            if (row < 0 || row >= 3 * kMaxExtraPerKind) return ProjectRead::Damaged;
            it.track = (int)row; it.kind = (ItemKind)std::clamp<long long>(Iv(r, "kind", 0), 0, 3);
            it.path = Sv(r, "path"); it.start = std::max(0.0, Dv(r, "start", 0)); it.dur = std::clamp(Dv(r, "dur", 5), 0.0, 86400.0);
            it.in = std::max(0.0, Dv(r, "in", 0)); it.fileDur = std::max(0.0, Dv(r, "fileDur", 0));
            it.w = Ev(r, "w", 0, 0, 65536); it.h = Ev(r, "h", 0, 0, 65536); it.srcAudio = Iv(r, "srcAudio", 0) != 0; it.mode = Ev(r, "mode", 1, 0, 2);
            it.transform = {Ev(r, "left", 0, 0, 95), Ev(r, "top", 0, 0, 95),
                            Ev(r, "right", 0, 0, 95), Ev(r, "bottom", 0, 0, 95),
                            Ev(r, "turns", 0, 0, 3), Iv(r, "mx", 0) != 0, Iv(r, "my", 0) != 0};
            it.transform.Clamp();
            it.px = (float)Dv(r, "px", 0.62); it.py = (float)Dv(r, "py", 0.62); it.pw = (float)Dv(r, "pw", 0.34); it.opacity = (float)Dv(r, "opacity", 1);
            it.volDb = Dv(r, "volDb", 0); it.fadeIn = Dv(r, "fadeIn", 0); it.fadeOut = Dv(r, "fadeOut", 0);
            it.duck = Iv(r, "duck", 0) != 0; it.voice = Iv(r, "voice", 0) != 0;
            if (it.kind == ItemKind::Audio) it.detachedFrom = Ev(r, "detached", 0, 0, 1 << 30);
            if (it.IsText()) {
                TextLook& l = it.tl;
                it.text = Sv(r, "text"); it.style = Ev(r, "style", 0, 0, kTextStyleCount - 1); l.font = Sv(r, "font"); l.size = (float)Dv(r, "size", 0.08);
                l.bold = Iv(r, "bold", 1) != 0; l.italic = Iv(r, "italic", 0) != 0; l.color = (uint32_t)Iv(r, "color", 0xFFFFFF);
                l.box = Iv(r, "box", 0) != 0; l.boxColor = (uint32_t)Iv(r, "boxColor", 0); l.boxAlpha = (float)Dv(r, "boxAlpha", 0.6);
                l.outline = (float)Dv(r, "outline", 0); l.outlineColor = (uint32_t)Iv(r, "outlineColor", 0);
                l.shadow = (float)Dv(r, "shadow", 0); l.align = Ev(r, "align", 1, 0, 2);
                l.pos = Ev(r, "pos", kPosMiddle, 0, kPosCount - 1); l.tx = (float)Dv(r, "tx", 0.5); l.ty = (float)Dv(r, "ty", 0.5);
            }
            if (!it.IsText()) out.itemRel[it.path] = Sv(r, "rel");
            e.tr.items.push_back(it);
        } else if (rec == "marker") e.markers.push_back(Dv(r, "t", 0));
        else if (rec == "bleep") { Bleep b{Dv(r, "a", 0), Dv(r, "b", 0)}; if (b.b > b.a) e.bleeps.push_back(b); }
    }
    std::sort(e.markers.begin(), e.markers.end());
    std::sort(e.bleeps.begin(), e.bleeps.end(), [](const Bleep& x, const Bleep& y) { return x.a < y.a; });
    if (out.src.empty() || !any || (closes && !closed)) return ProjectRead::Damaged;
    for (const auto& c : e.clips) if ((size_t)c.src >= out.src.size()) return ProjectRead::Damaged;
    for (const auto& it : e.tr.items) if ((size_t)it.track >= e.tr.tracks.size()) return ProjectRead::Damaged;
    // Old files can omit IDs and counters. Selection, roll and render caches
    // require a unique positive ID, including after the next split or paste.
    auto fixIds = [](auto& entries, int& next) {
        std::set<int> used;
        for (auto& entry : entries) {
            if (!entry.id || !used.insert(entry.id).second) entry.id = 0;
            else next = std::max(next, entry.id + 1);
        }
        for (auto& entry : entries) if (!entry.id) entry.id = next++;
    };
    fixIds(e.clips, e.nextClip);
    fixIds(e.tr.items, e.tr.nextId);
    auto map = ProjectSources(e, out.src.size(), [&](size_t i) { return out.src[i].s.path; });
    size_t count = 0;
    for (size_t i = 0; i < map.size(); ++i) if (map[i] >= 0) {
        if (count != i) out.src[count] = std::move(out.src[i]);
        ++count;
    }
    out.src.resize(count);
    for (auto& c : e.clips) c.src = map[c.src];
    // A file that is missing keeps its clips: what isn't known about it follows from how it is used.
    for (size_t i = 0; i < out.src.size(); ++i) {
        Source& s = out.src[i].s;
        for (auto& c : e.clips) if (c.src == (int)i && !c.gap) s.duration = std::max(s.duration, c.out);
        if (s.hasVideo && (s.width < 2 || s.height < 2)) { s.width = 1280; s.height = 720; }
        if (s.image) s.duration = std::max(s.duration, 5.0);
    }
    return ProjectRead::Ok;
}

} // namespace glimpse::edit::av
