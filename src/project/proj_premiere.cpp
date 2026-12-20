// Premiere Pro .prproj: gzip-compressed XML, streamed (inflate -> push tokenizer) so a project that is hundreds of MB
// uncompressed is never held in memory. Only the top-level objects we need are recorded (a few fields + their
// ObjectRef / ObjectURef links); the hundreds of thousands of effect-parameter objects are tokenized and dropped.
//
// Object graph (children of <PremiereData>, linked by ObjectID/ObjectRef and ObjectUID/ObjectURef):
//   Project -> RootProjectItem -> Items -> BinProjectItem (Items...) | ClipProjectItem -> MasterClip -> Clips ->
//   VideoClip/AudioClip -> Source -> VideoMediaSource -> Media (FilePath, ActualMediaFilePath, RelativePath, Title)
//                                  | VideoSequenceSource -> Sequence
//   Sequence -> TrackGroups/TrackGroup/Second -> VideoTrackGroup (FrameRate in ticks/frame, FrameRect) | AudioTrackGroup
//   TrackGroup -> Tracks/Track -> VideoClipTrack -> ClipItems/TrackItems/TrackItem -> VideoClipTrackItem (Start, End)
// Time is in ticks: 254 016 000 000 per second.
#include "proj_doc.h"
#include "core/util.h"
#include <shlwapi.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace glimpse::proj {
namespace {

constexpr double kTicksPerSecond = 254016000000.0;
// Feature-length edits exceed 100k objects and 256 MB of XML. The reader streams; these caps bound what is kept.
constexpr uint64_t kMaxXml = 2ull << 30;
constexpr size_t kMaxObjects = 1000000;
constexpr size_t kMaxTreeRows = 3000;

enum ObjType : int {
    TNone = -1, TProject, TRootItem, TBinItem, TClipItem, TMasterClip, TVideoClip, TAudioClip, TVideoMediaSource,
    TAudioMediaSource, TVideoSeqSource, TAudioSeqSource, TMedia, TSequence, TVideoTrackGroup, TAudioTrackGroup,
    TVideoClipTrack, TAudioClipTrack, TVideoTrackItem, TAudioTrackItem, TVideoStream, TAudioStream,
};
// Element names we care about inside objects: fields (text captured), link elements and link contexts.
enum Name : int {
    NNone = -1, NName, NFilePath, NActualPath, NRelativePath, NTitle, NStart, NEnd, NFrameRate, NFrameRect,
    NBuildCreated, NBuildModified, NWorkspace, NRenderer, NIsStill, NPreviewW, NPreviewH, NVideoTc,
    NFieldCount,
    // links
    NItem = 100, NMasterClip, NClip, NSource, NMedia, NSequence, NSecond, NTrack, NTrackItem, NVideoStream, NAudioStream,
    // contexts
    NItems = 200, NClipItems, NTransitionItems, NTrackGroup, NTracks,
};

const std::unordered_map<std::string_view, int>& TypeTable() {
    static const std::unordered_map<std::string_view, int> t = {
        {"Project", TProject}, {"RootProjectItem", TRootItem}, {"BinProjectItem", TBinItem},
        {"ClipProjectItem", TClipItem}, {"MasterClip", TMasterClip}, {"VideoClip", TVideoClip}, {"AudioClip", TAudioClip},
        {"VideoMediaSource", TVideoMediaSource}, {"AudioMediaSource", TAudioMediaSource},
        {"VideoSequenceSource", TVideoSeqSource}, {"AudioSequenceSource", TAudioSeqSource}, {"Media", TMedia},
        {"Sequence", TSequence}, {"VideoTrackGroup", TVideoTrackGroup}, {"AudioTrackGroup", TAudioTrackGroup},
        {"VideoClipTrack", TVideoClipTrack}, {"AudioClipTrack", TAudioClipTrack},
        {"VideoClipTrackItem", TVideoTrackItem}, {"AudioClipTrackItem", TAudioTrackItem},
        {"VideoStream", TVideoStream}, {"AudioStream", TAudioStream},
    };
    return t;
}
const std::unordered_map<std::string_view, int>& NameTable() {
    static const std::unordered_map<std::string_view, int> t = {
        {"Name", NName}, {"FilePath", NFilePath}, {"ActualMediaFilePath", NActualPath}, {"RelativePath", NRelativePath},
        {"Title", NTitle}, {"Start", NStart}, {"End", NEnd}, {"FrameRate", NFrameRate}, {"FrameRect", NFrameRect},
        {"MZ.BuildVersion.Created", NBuildCreated}, {"MZ.BuildVersion.Modified", NBuildModified},
        {"MZ.Project.WorkspaceName", NWorkspace}, {"BE.Prefs.AcceleratedRenderer.LastUsedDisplayName", NRenderer},
        {"IsStill", NIsStill}, {"MZ.Sequence.PreviewFrameSizeWidth", NPreviewW},
        {"MZ.Sequence.PreviewFrameSizeHeight", NPreviewH}, {"MZ.Sequence.VideoTimeDisplayFormat", NVideoTc},
        {"Item", NItem}, {"MasterClip", NMasterClip}, {"Clip", NClip}, {"Source", NSource}, {"Media", NMedia},
        {"Sequence", NSequence}, {"Second", NSecond}, {"Track", NTrack}, {"TrackItem", NTrackItem},
        {"VideoStream", NVideoStream}, {"AudioStream", NAudioStream},
        {"Items", NItems}, {"ClipItems", NClipItems}, {"TransitionItems", NTransitionItems},
        {"TrackGroup", NTrackGroup}, {"Tracks", NTracks},
    };
    return t;
}
int Lookup(const std::unordered_map<std::string_view, int>& t, std::string_view s) {
    auto it = t.find(s);
    return it == t.end() ? -1 : it->second;
}

// Everything kept from the XML lives in a few big flat arrays (one string pool, one array per record kind)
// instead of ~100 000 small heap blocks: after a big project the memory goes back to the system in large pieces
// instead of staying behind as heap fragmentation.
struct FieldRec { int name; size_t off, len; };
struct RefRec { int16_t elem, ctx; size_t off, len; };
struct Store;
struct PObj {
    const Store* st = nullptr;
    int type = TNone;
    size_t idOff = 0, idLen = 0, verOff = 0, verLen = 0;
    size_t f0 = 0, nf = 0, r0 = 0, nr = 0;
    std::string_view Id() const;
    std::string F(int f) const;
    std::string version() const;
};
struct Store {
    std::string pool;
    std::vector<PObj> objs;
    std::vector<FieldRec> fields;
    std::vector<RefRec> refs;
    std::string_view View(size_t off, size_t len) const { return std::string_view(pool).substr(off, len); }
    size_t Add(std::string_view s) { size_t o = pool.size(); pool.append(s); return o; }
};
std::string_view PObj::Id() const { return st->View(idOff, idLen); }
std::string PObj::version() const { return std::string(st->View(verOff, verLen)); }
std::string PObj::F(int f) const {
    for (size_t i = f0; i < f0 + nf; ++i)
        if (st->fields[i].name == f) return std::string(st->View(st->fields[i].off, st->fields[i].len));
    return {};
}

class Builder final : public XmlHandler {
public:
    Store st;
    bool full = false, clippedField = false;

    void Start(std::string_view name, const std::vector<XmlAttr>& attrs, bool) override {
        int d = ++depth_;
        if (full || st.pool.size() >= (64u << 20) || st.fields.size() + st.refs.size() >= 1000000) {
            full = true; capturing_ = false; cur_ = -1; return;
        }
        if (d == 2) {
            cur_ = -1;
            int t = Lookup(TypeTable(), name);
            if (t < 0) return;
            std::string_view id = XmlAttrValue(attrs, "ObjectID");
            if (id.empty()) id = XmlAttrValue(attrs, "ObjectUID");
            if (id.empty()) return;   // a reference (<Project ObjectRef="1"/>), not the object
            if (st.objs.size() >= kMaxObjects) { full = true; return; }
            PObj o;
            o.st = &st;
            o.type = t;
            o.idOff = st.Add(id);
            o.idLen = id.size();
            if (t == TProject) { std::string_view v = XmlAttrValue(attrs, "Version"); o.verOff = st.Add(v); o.verLen = v.size(); }
            o.f0 = st.fields.size();
            o.r0 = st.refs.size();
            st.objs.push_back(o);
            cur_ = int(st.objs.size() - 1);
            return;
        }
        if (cur_ < 0 || d < 2) return;
        PObj& o = st.objs[size_t(cur_)];
        int rel = d - 1;   // object = 1, its children = 2, ...
        capturing_ = false;   // an element inside a captured one: that one wasn't a leaf
        int n = Lookup(NameTable(), name);
        if (rel <= 3) ctx_[rel] = n;
        if (n >= NItem && n < NItems) {
            std::string_view ref = XmlAttrValue(attrs, "ObjectRef");
            if (ref.empty()) ref = XmlAttrValue(attrs, "ObjectURef");
            if (!ref.empty()) {
                int ctx = rel >= 4 ? ctx_[3] : n;
                st.refs.push_back({int16_t(n), int16_t(ctx), st.Add(ref), ref.size()});
                o.nr++;
            }
            return;
        }
        if (n >= 0 && n < NFieldCount && rel <= 5 && !(n == NName && rel > 3)) {
            for (size_t i = o.f0; i < o.f0 + o.nf; ++i) if (st.fields[i].name == n) return;   // first one wins
            capturing_ = true;
            capName_ = n;
            capDepth_ = d;
            buf_.clear();
        }
    }
    void End(std::string_view) override {
        if (capturing_ && depth_ == capDepth_ && cur_ >= 0) {
            std::string v = XmlDecode(buf_);
            st.fields.push_back({capName_, st.Add(v), v.size()});
            st.objs[size_t(cur_)].nf++;
            capturing_ = false;
        }
        if (depth_ == 2) cur_ = -1;
        --depth_;
    }
    void Text(const char* p, size_t n) override {
        if (capturing_ && n > 16384 - buf_.size()) clippedField = true;
        if (capturing_ && buf_.size() < 16384) buf_.append(p, std::min<size_t>(n, 16384 - buf_.size()));
    }

private:
    int depth_ = 0, cur_ = -1;
    int ctx_[4] = {-1, -1, -1, -1};
    bool capturing_ = false;
    int capName_ = -1, capDepth_ = 0;
    std::string buf_;
};

// "26.2.2x3 - 01-06-2026 06:46:04 PM" -> version "26.2.2", build "3", date "01-06-2026 06:46:04 PM"
struct BuildVer { int major = 0; std::wstring version, build, date; };
BuildVer ParseBuild(const std::string& s) {
    BuildVer b;
    if (s.empty()) return b;
    std::string head = s, date;
    size_t dash = s.find(" - ");
    if (dash != std::string::npos) { head = s.substr(0, dash); date = s.substr(dash + 3); }
    size_t x = head.find('x');
    b.version = W(head.substr(0, x));
    if (x != std::string::npos) b.build = W(head.substr(x + 1));
    b.date = W(date);
    b.major = atoi(head.c_str());
    return b;
}

std::wstring Wh(const std::string& rect, int* w = nullptr, int* h = nullptr) {
    int a = 0, b = 0, c = 0, d = 0;
    if (sscanf_s(rect.c_str(), "%d,%d,%d,%d", &a, &b, &c, &d) != 4 || c <= a || d <= b) return {};
    if (w) *w = c - a;
    if (h) *h = d - b;
    return Format(L"%d × %d", c - a, d - b);
}

double FpsFromTicks(const std::string& t) {
    double ticks = atof(t.c_str());
    return ticks > 0 ? kTicksPerSecond / ticks : 0;
}

} // namespace

bool ParsePremiere(const std::wstring& path, Doc& doc, const Cancelled& cancelled, std::wstring& err) {
    Builder b;
    XmlPush xml(b);
    bool xmlBad = false;
    uint64_t produced = 0;
    bool capped = false;
    double t0 = NowMs();
    Sink sink = [&](const char* p, size_t n) {
        if (!xml.Feed(p, n)) { xmlBad = true; return false; }
        return !b.full;
    };
    bool ok = StreamGzipFile(path, sink, kMaxXml, cancelled, err, &produced, &capped);
    if (cancelled && cancelled()) { err = L"cancelled"; return false; }
    if (!ok && b.st.objs.empty()) return false;
    if (b.st.objs.empty()) { err = xmlBad ? L"not a Premiere project (bad XML)" : L"not a Premiere project"; return false; }
    Log(L"prproj: %llu bytes of XML, %zu objects kept, %.0f ms", produced, b.st.objs.size(), NowMs() - t0);
    if (!b.full && (!ok || xmlBad)) doc.warning = L"The project file is damaged or truncated - this is what could be read.";
    else if (capped || b.full || b.clippedField) doc.warning = L"Very large project: only the first part was read.";

    // ---- index: sorted (id, object) pairs - one allocation, binary search
    const std::vector<PObj>& objs = b.st.objs;
    std::vector<std::pair<std::string_view, int>> byId;
    byId.reserve(objs.size());
    const PObj* project = nullptr;
    const PObj* root = nullptr;
    for (size_t i = 0; i < objs.size(); ++i) {
        byId.push_back({objs[i].Id(), int(i)});
        if (objs[i].type == TProject && !project) project = &objs[i];
        if (objs[i].type == TRootItem && !root) root = &objs[i];
    }
    std::sort(byId.begin(), byId.end());
    auto get = [&](std::string_view id) -> const PObj* {
        auto it = std::lower_bound(byId.begin(), byId.end(), std::make_pair(id, INT_MIN));
        return it != byId.end() && it->first == id ? &objs[size_t(it->second)] : nullptr;
    };
    auto refs = [&](const PObj* o, int elem, int ctx, const std::function<void(const PObj*)>& fn) {
        if (!o) return;
        for (size_t i = o->r0; i < o->r0 + o->nr; ++i) {
            const RefRec& r = b.st.refs[i];
            if (r.elem == elem && (ctx < 0 || r.ctx == ctx))
                if (const PObj* t = get(b.st.View(r.off, r.len))) fn(t);
        }
    };
    auto first = [&](const PObj* o, int elem) -> const PObj* {
        const PObj* f = nullptr;
        refs(o, elem, -1, [&](const PObj* t) { if (!f) f = t; });
        return f;
    };

    // ---- media (deduplicated by path)
    std::wstring projDir = DirOf(path);
    std::unordered_map<std::wstring, int> mediaByPath;
    std::unordered_map<const PObj*, int> mediaOf;   // Media object -> doc.media index
    struct MInfo { std::wstring name, format; };
    std::vector<MInfo> minfo;
    for (auto& o : objs) {
        if (o.type != TMedia) continue;
        std::string p = o.F(NActualPath);
        if (p.empty()) p = o.F(NFilePath);
        // Generated media (bars, mattes, graphics, transcripts) has no path or a placeholder like "1398035014":
        // only real absolute paths (Windows drive, UNC, or a macOS path from a project made on a Mac) are media.
        bool real = (p.size() > 2 && p[1] == ':' && (p[2] == '\\' || p[2] == '/')) || p.rfind("\\\\", 0) == 0 || p[0] == '/';
        if (p.empty() || !real) continue;
        std::wstring wp = W(p);
        std::wstring key = ToLower(wp);
        auto it = mediaByPath.find(key);
        if (it != mediaByPath.end()) { mediaOf[&o] = it->second; continue; }
        MediaRef m;
        m.path = wp;
        std::wstring rel = W(o.F(NRelativePath));
        if (!rel.empty() && !(rel.size() > 1 && (rel[1] == L':' || rel[0] == L'\\' || rel[0] == L'/'))) {
            for (auto& c : rel) if (c == L'/') c = L'\\';
            wchar_t buf[MAX_PATH * 2] = {};
            std::wstring joined = projDir + L"\\" + rel;
            m.alt = PathCanonicalizeW(buf, joined.c_str()) ? buf : joined;
            if (_wcsicmp(m.alt.c_str(), m.path.c_str()) == 0) m.alt.clear();
        }
        MInfo mi;
        mi.name = W(o.F(NTitle));
        if (mi.name.empty()) mi.name = BaseNameOf(wp);
        if (const PObj* vs = first(&o, NVideoStream)) {
            int w = 0, h = 0;
            std::wstring wh = Wh(vs->F(NFrameRect), &w, &h);
            bool still = vs->F(NIsStill) == "true";
            mi.format = still ? L"Image" : L"Video";
            if (!wh.empty()) mi.format += L"  ·  " + wh;
            if (!still) { std::wstring f = FpsText(FpsFromTicks(vs->F(NFrameRate))); if (!f.empty()) mi.format += L"  ·  " + f; }
        } else if (first(&o, NAudioStream)) {
            mi.format = L"Audio";
        }
        int idx = int(doc.media.size());
        doc.media.push_back(std::move(m));
        minfo.push_back(std::move(mi));
        mediaByPath.emplace(key, idx);
        mediaOf[&o] = idx;
    }

    // ---- sequences
    struct SeqInfo { std::wstring name, size, fps, dur; int vtracks = 0, atracks = 0; uint64_t clips = 0; double fpsVal = 0, sec = 0; };
    std::vector<SeqInfo> seqs;
    for (auto& o : objs) {
        if (o.type != TSequence) continue;
        if (cancelled && cancelled()) return false;
        SeqInfo s;
        s.name = W(o.F(NName));
        int64_t maxEnd = 0;
        refs(&o, NSecond, NTrackGroup, [&](const PObj* g) {
            bool video = g->type == TVideoTrackGroup;
            if (!video && g->type != TAudioTrackGroup) return;
            if (video) {
                s.size = Wh(g->F(NFrameRect));
                s.fpsVal = FpsFromTicks(g->F(NFrameRate));
            }
            refs(g, NTrack, NTracks, [&](const PObj* t) {
                (video ? s.vtracks : s.atracks)++;
                refs(t, NTrackItem, NClipItems, [&](const PObj* it) {
                    ++s.clips;
                    maxEnd = std::max<int64_t>(maxEnd, _atoi64(it->F(NEnd).c_str()));
                });
            });
        });
        if (s.size.empty()) {
            int w = atoi(o.F(NPreviewW).c_str()), h = atoi(o.F(NPreviewH).c_str());
            if (w > 0 && h > 0) s.size = Format(L"%d × %d", w, h);
        }
        s.fps = FpsText(s.fpsVal);
        s.sec = double(maxEnd) / kTicksPerSecond;
        s.dur = s.clips ? DurationText(s.sec, s.fpsVal, o.F(NVideoTc) == "102" || o.F(NVideoTc) == "106") : L"empty";   // 29.97 / 59.94 drop-frame
        seqs.push_back(std::move(s));
    }
    std::sort(seqs.begin(), seqs.end(), [](const SeqInfo& a, const SeqInfo& c) { return StrCmpLogicalW(a.name.c_str(), c.name.c_str()) < 0; });

    // ---- bins tree
    Section bins;
    bins.title = L"Project panel";
    bins.cols = {{L"Name", 0}, {L"Kind", 260, false, true}};
    uint64_t clipItems = 0, binCount = 0;
    std::unordered_set<const PObj*> seen;
    std::function<void(const PObj*, int)> walk = [&](const PObj* container, int depth) {
        if (depth > 48) return;
        std::vector<const PObj*> kids;
        refs(container, NItem, NItems, [&](const PObj* k) { if (seen.insert(k).second) kids.push_back(k); });
        // Bins first, then items, each by name (like the Project panel's list view).
        std::sort(kids.begin(), kids.end(), [&](const PObj* a, const PObj* c) {
            bool ba = a->type == TBinItem, bc = c->type == TBinItem;
            if (ba != bc) return ba;
            return StrCmpLogicalW(W(a->F(NName)).c_str(), W(c->F(NName)).c_str()) < 0;
        });
        for (const PObj* k : kids) {
            if (k->type == TBinItem) {
                ++binCount;
                size_t n = 0;
                refs(k, NItem, NItems, [&](const PObj*) { ++n; });
                Row r;
                r.indent = depth;
                r.icon = 0xE8B7;
                r.iconColor = 0xE8B84A;
                r.cells = {{W(k->F(NName))}, {n ? Plural(n, L"item", L"items") : L"empty bin", kDim}};
                if (bins.rows.size() < kMaxTreeRows) bins.rows.push_back(std::move(r)); else ++bins.hiddenRows;
                walk(k, depth + 1);
                continue;
            }
            if (k->type != TClipItem) continue;
            ++clipItems;
            Row r;
            r.indent = depth;
            std::wstring kind;
            const PObj* mc = first(k, NMasterClip);
            refs(mc, NClip, NClip, [&](const PObj* clip) {
                const PObj* src = first(clip, NSource);
                if (!src || !kind.empty()) return;
                if (src->type == TVideoSeqSource || src->type == TAudioSeqSource) { kind = L"Sequence"; return; }
                if (const PObj* media = first(src, NMedia)) {
                    auto it = mediaOf.find(media);
                    if (it != mediaOf.end()) {
                        r.media = it->second;
                        r.path = doc.media[size_t(it->second)].path;
                        kind = minfo[size_t(it->second)].format;
                        if (kind.empty()) kind = L"Media";
                    }
                }
            });
            if (kind == L"Sequence") { r.icon = 0xE8B2; }   // film strip
            else if (r.media >= 0) {
                r.icon = kind.rfind(L"Audio", 0) == 0 ? 0xE8D6 : kind.rfind(L"Image", 0) == 0 ? 0xE8B9 : 0xE714;
            } else { r.icon = 0xE8A5; if (kind.empty()) kind = L"Synthetic / graphic"; }
            r.cells = {{W(k->F(NName))}, {kind, kDim}};
            if (bins.rows.size() < kMaxTreeRows) bins.rows.push_back(std::move(r)); else ++bins.hiddenRows;
        }
    };
    if (root) { seen.insert(root); walk(root, 0); }
    bins.badge = Plural(clipItems, L"item", L"items") + (binCount ? L" in " + Plural(binCount, L"bin", L"bins") : L"");

    // ---- header
    BuildVer created = ParseBuild(project ? project->F(NBuildCreated) : std::string());
    BuildVer saved = ParseBuild(project ? project->F(NBuildModified) : std::string());
    if (saved.version.empty()) saved = created;
    std::wstring year = AdobeYear(saved.major, false);
    doc.badge = L"Pr";
    doc.title = BaseNameOf(path);
    if (size_t dot = doc.title.find_last_of(L'.'); dot != std::wstring::npos) doc.title.resize(dot);
    doc.app = L"Premiere Pro" + (year.empty() ? std::wstring() : L" " + year);
    doc.subtitle = L"Premiere Pro project";
    if (!saved.version.empty()) doc.subtitle += L"  ·  saved with " + doc.app + L" (" + saved.version + L")";

    auto verText = [](const BuildVer& v) {
        if (v.version.empty()) return std::wstring();
        std::wstring y = AdobeYear(v.major, false);
        std::wstring t = L"Premiere Pro " + (y.empty() ? L"" : y + L" ") + L"(" + v.version + (v.build.empty() ? L"" : L" build " + v.build) + L")";
        if (!v.date.empty()) t += L"  ·  " + v.date;
        return t;
    };

    // ---- sections
    Section sq;
    sq.title = L"Sequences";
    sq.badge = Group(seqs.size());
    sq.cols = {{L"Name", 0}, {L"Frame size", 116}, {L"Frame rate", 92, true}, {L"Duration", 100, true},
               {L"Tracks", 76, true, true}, {L"Clips", 60, true, true}};
    uint64_t timelineClips = 0;
    for (auto& s : seqs) {
        timelineClips += s.clips;
        Row r;
        r.icon = 0xE8B2;
        r.cells = {{s.name}, {s.size, kDim}, {s.fps, kDim}, {s.dur, uint8_t(kMono | (s.clips ? 0 : kDim))},
                   {Format(L"%dV %dA", s.vtracks, s.atracks), kDim}, {Group(s.clips), kDim}};
        sq.rows.push_back(std::move(r));
    }
    if (!seqs.empty()) doc.sections.push_back(std::move(sq));

    Section md;
    md.title = L"Media";
    md.badge = Group(doc.media.size());
    md.cols = {{L"Name", 230}, {L"Format", 190, false, true}, {L"Path", 0}};
    for (size_t i = 0; i < doc.media.size(); ++i) {
        Row r;
        r.media = int(i);
        r.path = doc.media[i].path;
        const std::wstring& f = minfo[i].format;
        r.icon = f.rfind(L"Audio", 0) == 0 ? 0xE8D6 : f.rfind(L"Image", 0) == 0 ? 0xE8B9 : 0xE714;
        Cell pc{doc.media[i].path, kDim};
        pc.link = true;
        r.cells = {{minfo[i].name}, {f, kDim}, pc};
        md.rows.push_back(std::move(r));
    }
    std::sort(md.rows.begin(), md.rows.end(), [](const Row& a, const Row& c) {
        return StrCmpLogicalW(a.cells[0].text.c_str(), c.cells[0].text.c_str()) < 0;
    });
    if (!doc.media.empty()) doc.sections.push_back(std::move(md));
    if (!bins.rows.empty()) doc.sections.push_back(std::move(bins));

    Section pj;
    pj.title = L"Project";
    if (!saved.version.empty()) pj.kv.push_back({L"Last saved with", verText(saved)});
    if (!created.version.empty()) pj.kv.push_back({L"Created with", verText(created)});
    if (project && !project->version().empty()) pj.kv.push_back({L"Project format", L"version " + W(project->version())});
    if (project) {
        std::string r = project->F(NRenderer);
        if (!r.empty()) pj.kv.push_back({L"Renderer", W(r)});
        std::string ws = project->F(NWorkspace);
        if (!ws.empty()) pj.kv.push_back({L"Workspace", W(ws)});
    }
    pj.kv.push_back({L"Project XML", FormatSize(produced) + L" uncompressed"});
    doc.sections.push_back(std::move(pj));

    doc.chips.push_back({Plural(seqs.size(), L"sequence", L"sequences")});
    doc.chips.push_back({Plural(doc.media.size(), L"media file", L"media files")});
    if (timelineClips) doc.chips.push_back({Plural(timelineClips, L"clip on timelines", L"clips on timelines")});
    if (binCount) doc.chips.push_back({Plural(binCount, L"bin", L"bins")});
    doc.countsStatus = Plural(seqs.size(), L"sequence", L"sequences") + L"  ·  " + Plural(doc.media.size(), L"media file", L"media files");

    // ---- info panel
    InfoSection is;
    is.title = L"Project";
    is.rows.push_back({L"Application", doc.app});
    if (!saved.version.empty()) is.rows.push_back({L"Saved with", verText(saved)});
    if (!created.version.empty()) is.rows.push_back({L"Created with", verText(created)});
    is.rows.push_back({L"Sequences", Group(seqs.size())});
    is.rows.push_back({L"Media files", Group(doc.media.size())});
    is.rows.push_back({L"Project items", Group(clipItems) + L" in " + Plural(binCount, L"bin", L"bins")});
    is.rows.push_back({L"Clips on timelines", Group(timelineClips)});
    doc.info.push_back(std::move(is));
    if (!seqs.empty()) {
        InfoSection si;
        si.title = L"Sequences";
        for (size_t i = 0; i < seqs.size() && i < 40; ++i) {
            const SeqInfo& s = seqs[i];
            std::wstring v = s.size;
            if (!s.fps.empty()) v += (v.empty() ? L"" : L"  ·  ") + s.fps;
            if (!s.dur.empty()) v += (v.empty() ? L"" : L"  ·  ") + s.dur;
            si.rows.push_back({s.name, v});
        }
        doc.info.push_back(std::move(si));
    }
    return true;
}

} // namespace glimpse::proj
