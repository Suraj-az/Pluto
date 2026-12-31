// Pluto - Quick Edit video & audio editor (edit.video, edit.audio). Basic edits only - "not another Premiere":
// trim / in-out / split + delete cuts, crop with aspect presets, resize, rotate / flip, speed, mute, volume,
// fades, loudness normalize, frame as PNG, extract audio, export to the usual formats with ffmpeg.
//
// Canvas = preview (mpv frames, see edit_av_player.cpp) + timeline strip (filmstrip, waveform, segments,
// playhead). Everything heavy runs elsewhere: mpv on its own threads, ffprobe / ffmpeg as child processes on
// worker threads (edit_av_ffmpeg.cpp); results are posted back and drawn progressively.
#include "core/deps.h"
#include "media/media_shuttle.h"
#include "edit/edit_av.h"
#include "edit/edit_av_transition.h"
#include "edit/edit_doc.h"
#include "edit/edit_save.h"
#include "ui/dialog.h"
#include "core/file_drag.h"
#include "core/config.h"
#include "core/ready.h"
#include <deque>
#include "core/sequence.h"
#include "edit/edit_animation.h"
#include "core/menu.h"
#include <set>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <thread>

namespace glimpse::edit {

using namespace av;
class AvEditor;

namespace {

// Everything the preview plays (media_register.cpp) can be edited; ffmpeg reads all of it.
const wchar_t* kAudioExts[] = {L"mp3", L"wav", L"wave", L"flac", L"ogg", L"oga", L"opus", L"m4a", L"m4b", L"m4r", L"aac",
                               L"aiff", L"aif", L"aifc", L"wma", L"alac", L"ape", L"wv", L"mka", L"ac3", L"eac3", L"dts",
                               L"caf", L"au", L"snd", L"tta", L"dsf", L"dff", L"amr", L"mpc", L"spx", L"mp2", L"mpa",
                               L"weba", L"ra", L"w64", L"rf64", L"thd", L"mlp"};
const wchar_t* kVideoExts[] = {L"mp4", L"m4v", L"mov", L"qt", L"mkv", L"mk3d", L"webm", L"avi", L"wmv", L"asf", L"flv",
                               L"f4v", L"mpg", L"mpeg", L"mpe", L"m1v", L"m2v", L"m2ts", L"m2t", L"mts", L"tsv", L"vob",
                               L"3gp", L"3g2", L"mxf", L"ogv", L"ogm", L"dv", L"divx", L"xvid", L"rm", L"rmvb", L"y4m",
                               L"nut", L"ivf", L"hevc", L"h264", L"264", L"265", L"vc1", L"mod", L"tod", L"mjpeg",
                               L"mjpg", L"av1", L"obu", L"bik", L"ts", L"gseq"};
// Containers offered as "same as the original" (stream copy back into them works with ffmpeg).
const wchar_t* kOddVideo[] = {L"avi", L"ts", L"m2ts", L"m2t", L"mts", L"mpg", L"mpeg", L"mpe", L"vob", L"flv", L"f4v",
                              L"3gp", L"3g2", L"wmv", L"asf", L"mxf", L"ogv", L"dv", L"divx", L"xvid", L"nut"};

bool InList(const std::wstring& e, const wchar_t* const* list, size_t n) {
    for (size_t i = 0; i < n; ++i) if (e == list[i]) return true;
    return false;
}
template <size_t N> bool InList(const std::wstring& e, const wchar_t* const (&list)[N]) { return InList(e, list, N); }

constexpr float kTimelineH = 172.f;   // DIPs: transport + ruler + filmstrip + waveform
constexpr float kPad = 14.f;
constexpr UINT_PTR kReleaseTimer = 0xA7E1, kShuttleTimer = 0xA7E2;

// Source/edit-independent pieces of a save format: the label/exts the dialog shows and the target per option.
struct FormatDef {
    SaveFormat sf;
    std::vector<Target> targets;   // one per option (or one when there are no options)
};

std::wstring ShortCodec(const std::string& c) {
    if (c == "h264") return L"H.264";
    if (c == "hevc") return L"H.265";
    if (c == "prores") return L"ProRes";
    if (c == "vp9") return L"VP9";
    if (c == "vp8") return L"VP8";
    if (c == "av1") return L"AV1";
    if (c == "mpeg2video") return L"MPEG-2";
    if (c == "mpeg4") return L"MPEG-4";
    if (c == "aac") return L"AAC";
    if (c == "mp3") return L"MP3";
    if (c == "flac") return L"FLAC";
    if (c == "opus") return L"Opus";
    if (c == "vorbis") return L"Vorbis";
    if (c.rfind("pcm_", 0) == 0) return L"PCM";
    std::wstring w = Utf8ToWide(c.c_str());
    for (auto& ch : w) ch = (wchar_t)towupper(ch);
    return w;
}

// Native "Save as" for the extra exports (frame PNG / audio). The shell's dialog is for the main save.
bool PickPath(HWND owner, const std::wstring& title, const std::wstring& folder, const std::wstring& name,
              const std::wstring& label, const std::wstring& ext, std::wstring& out) {
    ComPtr<IFileSaveDialog> fd;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return false;
    std::wstring spec = L"*." + ext;
    COMDLG_FILTERSPEC fs{label.c_str(), spec.c_str()};
    fd->SetFileTypes(1, &fs);
    fd->SetDefaultExtension(ext.c_str());
    fd->SetFileName(name.c_str());
    fd->SetTitle(title.c_str());
    ComPtr<IShellItem> f;
    if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&f)))) fd->SetFolder(f.Get());
    FILEOPENDIALOGOPTIONS o = 0;
    fd->GetOptions(&o);
    fd->SetOptions(o | FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM);
    if (FAILED(fd->Show(owner))) return false;
    ComPtr<IShellItem> r;
    PWSTR p = nullptr;
    if (FAILED(fd->GetResult(&r)) || FAILED(r->GetDisplayName(SIGDN_FILESYSPATH, &p))) return false;
    out = p;
    CoTaskMemFree(p);
    return true;
}

// "Open" for one existing file. name = what to look for ("" = nothing suggested).
bool PickMediaFile(HWND owner, const std::wstring& title, const std::wstring& folder, const std::wstring& name,
                   const std::vector<std::pair<std::wstring, std::wstring>>& types, std::wstring& out) {
    ComPtr<IFileOpenDialog> fd;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return false;
    FILEOPENDIALOGOPTIONS o = 0;
    fd->GetOptions(&o);
    fd->SetOptions(o | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    fd->SetTitle(title.c_str());
    std::vector<COMDLG_FILTERSPEC> fs;
    for (auto& t : types) fs.push_back({t.first.c_str(), t.second.c_str()});
    if (!fs.empty()) fd->SetFileTypes((UINT)fs.size(), fs.data());
    if (!name.empty()) fd->SetFileName(name.c_str());
    ComPtr<IShellItem> at, r;
    if (!folder.empty() && SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&at)))) fd->SetFolder(at.Get());
    PWSTR p = nullptr;
    if (FAILED(fd->Show(owner)) || FAILED(fd->GetResult(&r)) || FAILED(r->GetDisplayName(SIGDN_FILESYSPATH, &p))) return false;
    out = p;
    CoTaskMemFree(p);
    return true;
}

DWORD ReadDraftFile(const std::wstring& path, std::string& text, std::wstring* when = nullptr) {
    text.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    LARGE_INTEGER sz{};
    FILETIME ft{};
    GetFileTime(h, nullptr, nullptr, &ft);
    DWORD e = GetFileSizeEx(h, &sz) && sz.QuadPart <= (16 << 20) ? ERROR_SUCCESS : ERROR_FILE_TOO_LARGE, got = 0;
    if (!e) {
        text.resize((size_t)sz.QuadPart);
        if (!text.empty() && !ReadFile(h, text.data(), (DWORD)text.size(), &got, nullptr)) e = GetLastError();
        text.resize(got);
    }
    CloseHandle(h);
    if (when) {
        SYSTEMTIME st{}, lt{};
        FileTimeToSystemTime(&ft, &st);
        SystemTimeToTzSpecificLocalTime(nullptr, &st, &lt);
        *when = Format(L"%d-%02d-%02d %02d:%02d", lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute);
    }
    return e;
}

std::wstring ReadProblem(ProjectRead r, const std::wstring& name) {
    if (r == ProjectRead::Newer) return name + L" was saved by a newer Pluto. Update Pluto to open it.";
    if (r == ProjectRead::Damaged) return name + L" is damaged or was cut off.";
    return name + L" isn't a Pluto draft.";
}

std::map<HWND, AvEditor*>& Timers() { static std::map<HWND, AvEditor*> m; return m; }

} // namespace

// ================================================================================================ editor
class AvEditor final : public EditorWindow {
public:
    AvEditor() = default;

private:
    enum ToolId { kTrim = 1, kFrame, kAudio, kExport, kTracks, kClip, kText };
    // (everything from ItemMove on belongs to the extra tracks: see CanvasMouse)
    enum class Drag { None, End, Range, Divider, Scrub, TrimA, TrimB, Pan, CropMove, CropNew, CropHandle, ClipMove, ClipTrimA, ClipTrimB, TextMove, KbMove, BleepRange,
                      ItemMove, ItemTrimA, ItemTrimB, PipMove, PipSize };

    // ---- source + model
    std::wstring srcPath_;
    Sources srcs_ = [] { Sources v; v.reserve(kMaxSources); v.emplace_back(); return v; }();   // 0 = the opened file
    Source& src_ = srcs_[0];
    bool probed_ = false, failed_ = false;
    bool moreAdded_ = false;   // EditorContext::more went onto the timeline (Merge into one video, Make a slideshow)
    Edits ed_;
    Settings set_;
    std::vector<FormatDef> formats_;
    int selSeg_ = -1;
    bool previewMute_ = false;

    // ---- background work (joined in OnClose)
    struct Shared {
        std::mutex mx;
        int n = 0, tw = 0, th = 0;
        std::vector<std::vector<uint8_t>> thumbs;
        uint64_t thumbRev = 0;
        std::vector<float> peaks;      // max |sample| per bucket (0..1)
        double bucketSec = 0.01;
        bool waveDone = false;
        uint64_t waveRev = 0;
        // the passage on screen sample by sample, when the 10 ms steps would show (edit_av_waveform.h)
        std::vector<std::pair<int16_t, int16_t>> fine;
        double fineAt = 0, fineTo = 0, fineRate = 0, askAt = 0, askTo = 0;
        bool fineBusy = false;
        av::Keyframes kf;
        bool kfDone = false;
    };
    std::shared_ptr<Shared> sh_ = std::make_shared<Shared>();
    std::vector<std::thread> threads_;
    std::shared_ptr<std::atomic<bool>> bgStop_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<int>> bgRunning_ = std::make_shared<std::atomic<int>>(0);
    std::atomic<bool> closed_{false};

    // ---- playback
    Player player_;
    std::atomic<bool> firstFrame_{false};
    std::set<std::wstring> cpuOnly_;   // files the GPU refused to decode (PlayedFile)
    bool readySignalled_ = false, errorShown_ = false;
    std::wstring seqList_;
    anim::Info animation_;
    std::shared_ptr<anim::Preview> animationPreview_;
    bool DelayedPlayer() const { return IsSeq() || (Context().more.empty() && (Ext() == L"png" || Ext() == L"apng")); }
    int firstSequenceFrame_ = 0;
    bool NewCopyOnly() const override { return animation_.animated || IsSeq(); }
    double pendingT_ = -1;            // seek target shown until mpv reports it
    double heldT_ = -1;               // sequence, paused: where the playhead was put (the frame shown there can have begun earlier)
    unsigned heldMoves_ = 0;
    bool seekInFlight_ = false, seekQueued_ = false;
    media::Shuttle shuttle_;
    bool shuttling_ = false;          // a seek of the shuttle itself
    double seekSentAt_ = 0, seekFirstAt_ = 0, sentT_ = -1;
    std::vector<double> seekTimes_;   // tests
    bool skipping_ = false;           // a jump over a cut is in flight
    double lastTime_ = 0;

    // ---- release for overwrite saves
    std::shared_ptr<void> releaseEv_;
    bool releasing_ = false, savedOver_ = false;
    double releaseStart_ = 0;

    // ---- D2D resources
    ComPtr<ID2D1Bitmap1> frame_;
    int frameW_ = 0, frameH_ = 0;
    uint64_t frameSerial_ = 0;
    std::vector<ComPtr<ID2D1Bitmap1>> thumbBmp_;
    uint64_t thumbRevUp_ = ~0ull;
    // waveform column caches
    struct WaveCache { std::vector<std::pair<float, float>> cols; bool fine = false; double v0 = -1, v1 = -1; float w = 0; uint64_t rev = ~0ull; };
    WaveCache waveTl_, waveBig_;

    // ---- layout (canvas DIPs)
    D2D1_RECT_F preview_{}, video_{}, tl_{}, ruler_{}, film_{}, wave_{}, tracks_{};
    ui::Button playB_;
    double viewStart_ = 0, viewDur_ = 0;

    // ---- interaction
    Drag drag_ = Drag::None;
    int dragSeg_ = -1;
    Edits dragBefore_;
    D2D1_POINT_2F dragStart_{};
    D2D1_RECT_F cropStart_{};
    int cropHandle_ = 0;              // bit mask: 1 left 2 top 4 right 8 bottom
    double panStart_ = 0;
    float hoverX_ = -1;
    bool wasPlaying_ = false;

    // ================================================================================== kind helpers
    bool IsAudioFile() const { return InList(Ext(), kAudioExts); }
    bool IsSeq() const { return Ext() == L"gseq"; }
    bool HasPicture() const { return !IsAudioFile() && (!probed_ || src_.hasVideo); }
    // Length of the timeline axis: the opened file (single-file mode) or the sequence (sequence mode).
    double SrcDur() const { return src_.duration > 0 ? src_.duration : player_.St().duration; }
    double Dur() const { return ed_.multi ? ed_.SeqLen() : SrcDur(); }
    const Source& Src(int i) const { return i >= 0 && i < (int)srcs_.size() ? srcs_[i] : src_; }
    bool AnyVideo() const { if (!ed_.multi) return src_.hasVideo; for (auto& c : ed_.clips) if (Src(c.src).hasVideo) return true; return false; }
    bool AnyAudio() const { if (!ed_.multi) return src_.hasAudio; for (auto& c : ed_.clips) if (Src(c.src).hasAudio) return true; return false; }
    double SeqFps(const Edits& e) const { int w, h; double f; SequenceFormat(srcs_, e, w, h, f); return f; }
    // The frame the geometry tools (crop / rotate / resize) work on: the file, or in sequence mode the sequence frame.
    mutable Source geo_;
    const Source& Geo() const {
        if (!ed_.multi) return src_;
        double f;
        SequenceFormat(srcs_, ed_, geo_.width, geo_.height, f);
        geo_.fps = f;
        return geo_;
    }
    int lastClipIdx_ = -1;
    bool hintMulti_ = false;
    std::wstring info0_;
    double Fps() const { if (ed_.multi) return SeqFps(ed_); return ed_.fps > 0 ? ed_.fps : src_.fps > 0 ? src_.fps : 25; }
    double FrameDur() const { return 1.0 / Fps(); }

    std::string Url() const {
        if (ed_.multi) return BuildEdl(gone_.empty() ? ed_ : Playable(), srcs_, [this](int i) { return PreviewPath(i); }, [this](const Clip& c) { return RenderOf(c); },
                                       [this](int i, EdlJoin& j) { return JoinPiece(i, j); });
        if (IsSeq()) return "mf://@" + WideToUtf8(seqList_);
        if (animationPreview_) return WideToUtf8(animationPreview_->path);
        if (auto light = LightOf(0); !light.empty() && !releasing_) return WideToUtf8(light);
        return WideToUtf8(srcPath_);
    }
    // Untagged clips 480, 486 or 576 lines high count as old TV colours for mpv, which then shifts red towards orange. The
    // export keeps the numbers as they are, so the preview does too. Wide-gamut clips still need mpv's conversion.
    std::string ColourOpt() const {
        for (auto& s : srcs_) if (s.wideGamut) return {};
        return ",vf=format=primaries=bt.709";
    }
    std::string LoadOpts(double start) const {
        std::string o = "pause=yes" + ColourOpt();
        if (start > 0) o += ",start=" + WideToUtf8(Fmt(start, 4));
        if (animationPreview_) o += ",hwdec=no";
        else if (IsSeq() && !ed_.multi) o += ",mf-fps=" + WideToUtf8(Fmt(Fps(), 4)) + ",audio=no,hwdec=no";
        else if (AllOnCpu()) o += ",hwdec=no";
        // Broadcast files open late (SeekLead): decode from earlier, so the frame shown is the one asked for.
        for (auto& s : srcs_) if (detail::SeekLead(s.path, 1) > 0) { o += ",hr-seek-demuxer-offset=3"; break; }
        return o + StemOpt();
    }

    // mpv sets up a decoder again for every load and whenever playback enters another clip. Where the GPU can't decode a
    // file (4:2:2, too large), each time cost several failed attempts, so the files it refused are remembered. The setting
    // counts for the whole timeline: one clip the GPU can decode keeps it on.
    std::wstring PlayedFile(int clip) const {
        if (!ed_.multi) { auto light = LightOf(0); return light.empty() ? srcPath_ : light; }
        if (clip < 0 || clip >= (int)ed_.clips.size() || ed_.clips[clip].gap) return {};
        std::wstring r = RenderOf(ed_.clips[clip]);
        return r.empty() ? PreviewPath(ed_.clips[clip].src) : r;
    }
    bool AllOnCpu() const {
        if (cpuOnly_.empty()) return false;
        for (int i = 0, n = ed_.multi ? (int)ed_.clips.size() : 1; i < n; ++i)
            if ((!ed_.multi || !ed_.clips[i].gap) && !cpuOnly_.count(PlayedFile(i))) return false;
        return true;
    }
    void OnNoGpu(double t) {
        if (!transPreview_.empty() || loadedUrl_ != Url()) return;
        int k = ed_.multi ? ed_.ClipAt(t) : 0;
        if (ed_.multi && (k != ed_.ClipAt(t + 0.5) || k != ed_.ClipAt(std::max(0.0, t - 0.1)))) return;   // the decoder runs ahead of t
        std::wstring f = PlayedFile(k);
        if (f.empty() || !cpuOnly_.insert(f).second) return;
        bool all = AllOnCpu();
        Log(L"edit.av: %s is decoded on the CPU%s", f.c_str() + f.find_last_of(L'\\') + 1, all ? L", no more GPU attempts" : L"");
        if (all) player_.NoGpu();
    }

    // ================================================================================== open
    bool OnOpen(std::wstring& err) override {
        srcPath_ = Path();
        src_.path = srcPath_;
        src_.ext = Ext();
        if (!IsAudioFile()) UseVideoWorkspace();
        set_.quality = std::clamp(CfgInt(L"edit.av.quality", 70), 0, 100);
        set_.gpu = CfgBool(L"edit.av.gpu", true);
        set_.gifWidth = CfgInt(L"edit.av.gif_width", 480);
        set_.gifFps = std::clamp(CfgInt(L"edit.av.gif_fps", 15), 1, 50);
        snapOn_ = CfgBool(L"edit.av.snap", true);
        safeOn_ = CfgBool(L"edit.av.safe_area", true);
        voCountIn_ = CfgBool(L"edit.av.vo_countin", true);
        silenceDb_ = std::clamp(CfgInt(L"edit.av.silence_db", -50), -60, -30);
        if (IsSeq()) seqList_ = TempDir() + Format(L"\\seq-%lu-%p.txt", GetCurrentProcessId(), this);
        player_.post = [this](std::function<void()> fn) { Post(std::move(fn)); };
        player_.onFrame = [this] {
            Invalidate();
            if (!firstFrame_.exchange(true)) Post([this] { if (!closed_) Ready(); });
        };
        player_.onChange = [this] { OnPlayerChange(); };
        player_.onRestart = [this] { OnSeekDone(); };
        player_.onNoGpu = [this](double t) { OnNoGpu(t); };
        player_.onEndFile = [this] { if (releasing_) CheckReleased(); };
        feeder_.onFrame = [this] { Invalidate(); };
        if (!DelayedPlayer()) {
            loadedUrl_ = Url();
            if (!player_.Start(loadedUrl_, LoadOpts(0), err)) return false;
        }
        StartProbe();
        SetTool(kTrim);
        BuildFormats();
        SetHint(HintText());
        SetStatusButtons({{ui::Icon::ZoomOut, L"Zoom the timeline out", [this] { ZoomTimeline(1.5, -1); }},
                          {ui::Icon::FitPage, L"Show the whole timeline", [this] { FitView(); }},
                          {ui::Icon::ZoomIn, L"Zoom the timeline in", [this] { ZoomTimeline(1 / 1.5, -1); }}});
        return true;
    }

    void Ready() {
        if (readySignalled_) return;
        readySignalled_ = true;
        ContentReady();
    }

    std::wstring HintText() const {
        auto k = [](const wchar_t* id) { return keys::First(id); };
        if (ed_.multi)
            return L"Space play · " + k(L"edit.split") + L" split · " + k(L"edit.delete") + L" delete clip · " + k(L"edit.duplicate") +
                   L" duplicate · " + k(L"edit.marker") + L" marker · " + k(L"edit.transition") + L" transition · Ctrl+wheel zoom";
        std::wstring h = L"Space play · " + k(L"edit.mark_in") + L" / " + k(L"edit.mark_out") + L" in & out · " + k(L"edit.split") +
                         L" split · " + k(L"edit.delete") + L" delete segment · " + k(L"edit.marker") + L" marker · Ctrl+wheel zoom";
        return h;
    }

    void StartProbe() {
        auto stop = bgStop_;
        auto running = bgRunning_;
        Source s;
        s.path = srcPath_;
        s.ext = Ext();
        ++*running;
        threads_.emplace_back([this, s, stop, running, list = seqList_, single = Context().more.empty()]() mutable {
            std::wstring e;
            int index = 0;
            auto cancelled = [stop] { return stop->load(); };
            bool ok = s.ext == L"gseq" ? ProbeSequenceSource(s, e, cancelled, index) : ProbeSource(s, e, cancelled);
            anim::Info info;
            std::shared_ptr<anim::Preview> preview;
            if (ok && s.seq) {
                std::string text;
                for (const auto& path : s.seqFiles) {
                    if (cancelled()) break;
                    text += WideToUtf8(path) + "\n";
                }
                if (!cancelled() && !detail::WriteTextFile(list, text)) {
                    ok = false; e = L"Could not prepare the frame list.";
                }
            } else if (ok && single && anim::Candidate(s.ext)) {
                info = anim::Inspect(s.path, s.ext, 0, cancelled);
                if (info.duration > 0) {
                    s.duration = info.duration;
                    s.image = false;
                    s.ratesDiffer = info.variable;
                    if (!(s.fps > 0)) s.fps = info.frames / info.duration;
                    if (s.vcodec == "apng") {
                        preview = std::make_shared<anim::Preview>();
                        if (!preview->Prepare(s, cancelled)) {
                            ok = false;
                            e = L"Could not make a seekable preview within 64 MB and 15 seconds. Return to Edit still.";
                            preview.reset();
                        }
                    }
                } else if (info.animated) {
                    ok = false;
                    e = L"Could not read animation timing. Return to the still editor.";
                }
            }
            if (!cancelled()) Post([this, s = std::move(s), ok, e, index, preview, info = std::move(info)]() mutable {
                if (closed_) return;
                animation_ = std::move(info);
                animationPreview_ = preview;
                firstSequenceFrame_ = index;
                OnProbed(ok, s, e);
            });
            --*running;
        });
    }

    void OnProbed(bool ok, const Source& s, const std::wstring& e) {
        if (!ok) {
            failed_ = true;
            OpenFailed(e);
            Ready();
            RebuildPanel();
            return;
        }
        double fps = ed_.fps;
        src_ = s;
        probed_ = true;
        // "Make a slideshow": a picture opened as the first clip lasts as long as an added one (5 s).
        if (src_.image && !Context().more.empty()) src_.duration = 5;
        if (IsSeq()) {
            src_.fps = fps > 0 ? fps : src_.seqFps;
            ed_.fps = src_.fps;
            src_.duration = src_.seqFiles.size() / src_.fps;
        }
        if (DelayedPlayer()) {
            loadedUrl_ = Url();
            std::wstring why;
            if (!player_.Start(loadedUrl_, LoadOpts(IsSeq() ? firstSequenceFrame_ / src_.fps : 0), why)) {
                failed_ = true; probed_ = false; OpenFailed(why); Ready(); RebuildPanel(); return;
            }
            if (animationPreview_) player_.HoldPreview(animationPreview_);
        }
        if (ed_.clips.empty() || History().Count() == 0) { ed_.clips.clear(); ed_.AddClip(0, 0, src_.duration); }
        viewStart_ = 0;
        viewDur_ = src_.duration;
        if (!src_.hasVideo) Ready();
        if (FfmpegExe().empty()) Note(MissingDepText(Dep::Ffmpeg) + L" - exporting is disabled", true);
        BuildFormats();
        StartBackground();
        AutosaveStart();
        Layout(CanvasSize());
        RebuildPanel();
        Invalidate();
        if (!moreAdded_ && !Context().more.empty()) {   // the other files of a merge / slideshow, after the first one
            moreAdded_ = true;
            AddClipFiles(Context().more, -1);
        }
    }

    void OnHistoryChanged() override { ScheduleAutosave(); }

    void StartBackground() {
        auto stop = bgStop_;
        auto running = bgRunning_;
        auto sh = sh_;
        Source s = src_;
        auto cancelled = [stop] { return stop->load(); };
        if (s.hasVideo) {
            int n = std::clamp((int)std::ceil(s.duration * 4), 16, 60);
            if (s.seq) n = std::min<int>(n, (int)s.seqFiles.size());
            int th = 72;
            double aspect = s.height > 0 ? double(s.width) / s.height : 16.0 / 9;
            int tw = std::clamp(int(std::lround(th * aspect / 2)) * 2, 24, 256);
            {
                std::lock_guard<std::mutex> l(sh->mx);
                sh->n = n; sh->tw = tw; sh->th = th;
                sh->thumbs.assign(n, {});
                ++sh->thumbRev;
            }
            ++*running;
            threads_.emplace_back([this, s, n, tw, th, sh, cancelled, running, stop] {
                double t0 = NowMs();
                int got = 0;
                double lastPost = 0;
                ExtractThumbs(s, n, tw, th, [&](int k, std::vector<uint8_t>&& px) {
                    {
                        std::lock_guard<std::mutex> l(sh->mx);
                        if (k >= 0 && k < (int)sh->thumbs.size()) sh->thumbs[k] = std::move(px);
                        ++sh->thumbRev;
                    }
                    ++got;
                    if (NowMs() - lastPost > 60) { lastPost = NowMs(); Invalidate(); }
                }, cancelled);
                if (!stop->load()) { Invalidate(); Log(L"edit.av: %d/%d thumbnails in %.0f ms", got, n, NowMs() - t0); }
                --*running;
            });
        }
        ++*running;
        threads_.emplace_back([this, s, sh, cancelled, running, stop] {
            double t0 = NowMs();
            if (s.hasAudio) {
                int rate = s.duration <= 1200 ? 8000 : 2000;
                int per = rate / 100;   // 10 ms buckets
                float cur = 0;
                int inBucket = 0;
                std::vector<float> local;
                double lastPost = 0;
                { std::lock_guard<std::mutex> l(sh->mx); sh->bucketSec = 0.01; sh->peaks.clear(); sh->waveDone = false; }
                ExtractWave(s, rate, [&](const int16_t* p, size_t n) {
                    for (size_t i = 0; i < n; ++i) {
                        float v = std::abs(p[i]) / 32768.f;
                        if (v > cur) cur = v;
                        if (++inBucket == per) { local.push_back(cur); cur = 0; inBucket = 0; }
                    }
                    if (NowMs() - lastPost > 120) {
                        lastPost = NowMs();
                        { std::lock_guard<std::mutex> l(sh->mx); sh->peaks.insert(sh->peaks.end(), local.begin(), local.end()); ++sh->waveRev; }
                        local.clear();
                        Invalidate();
                    }
                }, cancelled);
                {
                    std::lock_guard<std::mutex> l(sh->mx);
                    sh->peaks.insert(sh->peaks.end(), local.begin(), local.end());
                    if (inBucket) sh->peaks.push_back(cur);
                    sh->waveDone = true;
                    ++sh->waveRev;
                }
                if (!stop->load()) { Invalidate(); Log(L"edit.av: waveform in %.0f ms", NowMs() - t0); Post([this] { if (!closed_) ScheduleStem(); }); }
            }
            if (!stop->load()) { ProbeEncoders(cancelled); if (!stop->load()) Post([this] { if (!closed_) RebuildPanel(); }); }
            // Keyframes (for lossless cuts) and the GPU encoder check, after the visible work.
            if (s.hasVideo && !s.intraOnly && !s.seq && !stop->load()) {
                av::Keyframes kf;
                double t1 = NowMs();
                ProbeKeyframes(s, kf, cancelled);
                if (!stop->load()) {
                    { std::lock_guard<std::mutex> l(sh->mx); sh->kf = kf; sh->kfDone = true; }
                    Log(L"edit.av: %zu keyframes in %.0f ms", kf.size(), NowMs() - t1);
                    Post([this] { if (!closed_) { RebuildPanel(); Invalidate(); } });
                }
            }
            if (s.hasVideo && !stop->load() && !Gpu().probed) {
                ProbeGpu(cancelled);
                if (!stop->load()) Post([this] { if (!closed_) RebuildPanel(); });
            }
            --*running;
        });
    }

    av::Keyframes Keyframes() const {
        std::lock_guard<std::mutex> l(sh_->mx);
        return sh_->kf;
    }
    // Keyframes of every source (for lossless cuts); index = source index.
    KeyframeSets Kfs() const {
        KeyframeSets k(srcs_.size());
        k[0] = Keyframes();
        for (size_t i = 1; i < srcs_.size(); ++i) k[i] = SourceKeyframes((int)i);
        return k;
    }

    double MarkedOutputDuration(const CopyInfo& copy, const Target& target) const {
        if (!copy.video || !target.Video() || (!ed_.multi && src_.intraOnly))
            return OutputDuration(ed_, false, {});
        return OutputDuration(ed_, true, Kfs());
    }

    // ================================================================================== formats
    void BuildFormats() {
        formats_.clear();
        bool video = !IsAudioFile() && (!probed_ || src_.hasVideo);
        bool audio = !IsSeq() && (!probed_ || src_.hasAudio || IsAudioFile());
        std::wstring ext = Ext();
        auto T = [](const wchar_t* e, Target::V v, Target::A a) { Target t; t.ext = e; t.v = v; t.a = a; return t; };
        std::vector<FormatDef> vf, af;
        if (video) {
            {
                FormatDef f;
                f.sf = {L"MP4 video", L"mp4;m4v", L"Video codec", {L"H.264 (most compatible)", L"H.265 / HEVC (smaller files)"}, 0};
                f.targets = {T(L"mp4", Target::VH264, Target::AAac), T(L"mp4", Target::VH265, Target::AAac)};
                if (src_.vcodec == "hevc") f.sf.defaultOption = 1;
                vf.push_back(f);
            }
            {
                FormatDef f;
                f.sf = {L"QuickTime movie", L"mov", L"Video codec", {L"H.264", L"H.265 / HEVC", L"ProRes 422", L"ProRes 422 HQ"}, 0};
                f.targets = {T(L"mov", Target::VH264, Target::AAac), T(L"mov", Target::VH265, Target::AAac),
                             T(L"mov", Target::VProRes, Target::APcm), T(L"mov", Target::VProResHQ, Target::APcm)};
                if (src_.vcodec == "hevc") f.sf.defaultOption = 1;
                if (src_.vcodec == "prores") {
                    std::string p = src_.vprofile;
                    if (p == "HQ") f.sf.defaultOption = 3;
                    else if (p == "Standard" || p.empty()) f.sf.defaultOption = 2;
                    else {
                        f.sf.options.push_back(L"Keep ProRes " + Utf8ToWide(p.c_str()));
                        f.targets.push_back(T(L"mov", Target::VKeep, Target::APcm));
                        f.sf.defaultOption = (int)f.targets.size() - 1;
                    }
                }
                vf.push_back(f);
            }
            {
                FormatDef f;
                f.sf = {L"Matroska video", L"mkv", L"Video codec", {L"H.264", L"H.265 / HEVC"}, 0};
                f.targets = {T(L"mkv", Target::VH264, Target::AKeep), T(L"mkv", Target::VH265, Target::AKeep)};
                if (src_.vcodec == "hevc") f.sf.defaultOption = 1;
                else if (probed_ && src_.vcodec != "h264" && !src_.seq && ext == L"mkv") {
                    f.sf.options.insert(f.sf.options.begin(), L"Keep " + ShortCodec(src_.vcodec) + L" (lossless cuts)");
                    f.targets.insert(f.targets.begin(), T(L"mkv", Target::VKeep, Target::AKeep));
                }
                vf.push_back(f);
            }
            {
                FormatDef f;
                f.sf = {L"WebM video (VP9 / Opus)", L"webm", L"", {}, 0};
                f.targets = {T(L"webm", ext == L"webm" ? Target::VKeep : Target::VVP9, ext == L"webm" ? Target::AKeep : Target::AOpus)};
                vf.push_back(f);
            }
            {
                FormatDef f;
                f.sf = {L"Animated GIF", L"gif", L"", {}, 0};
                f.targets = {T(L"gif", Target::VGif, Target::ANone)};
                vf.push_back(f);
            }
            if (InList(ext, kOddVideo)) {
                FormatDef f;
                std::wstring up = ext;
                for (auto& c : up) c = (wchar_t)towupper(c);
                f.sf = {up + L" video (same as the original)", ext, L"", {}, 0};
                f.targets = {T(ext.c_str(), Target::VKeep, Target::AKeep)};
                vf.push_back(f);
            }
        }
        if (audio) {
            af.push_back({{L"MP3 audio", L"mp3", L"", {}, 0}, {T(L"mp3", Target::VNone, Target::AMp3)}});
            af.push_back({{L"WAV audio", L"wav", L"", {}, 0}, {T(L"wav", Target::VNone, Target::APcm)}});
            af.push_back({{L"AAC audio (M4A)", L"m4a;aac", L"", {}, 0}, {T(L"m4a", Target::VNone, Target::AAac)}});
            af.push_back({{L"FLAC audio", L"flac", L"", {}, 0}, {T(L"flac", Target::VNone, Target::AFlac)}});
            af.push_back({{L"Ogg Vorbis audio", L"ogg;oga", L"", {}, 0}, {T(L"ogg", Target::VNone, Target::AVorbis)}});
            if (ext == L"opus") af.push_back({{L"Opus audio", L"opus", L"", {}, 0}, {T(L"opus", Target::VNone, Target::AOpus)}});
            if (ext == L"aiff" || ext == L"aif") af.push_back({{L"AIFF audio", L"aiff;aif", L"", {}, 0}, {T(L"aiff", Target::VNone, Target::APcmBe)}});
            if (ext == L"wma") af.push_back({{L"WMA audio", L"wma", L"", {}, 0}, {T(L"wma", Target::VNone, Target::AWma)}});
        }
        if (IsAudioFile()) { formats_ = af; formats_.insert(formats_.end(), vf.begin(), vf.end()); }
        else { formats_ = vf; formats_.insert(formats_.end(), af.begin(), af.end()); }
    }

    std::vector<SaveFormat> SaveFormats() override {
        std::vector<SaveFormat> v;
        for (auto& f : formats_) v.push_back(f.sf);
        return v;
    }

    int FormatForExt(const std::wstring& ext) override {
        if (ext == L"gseq") return -1;
        for (size_t i = 0; i < formats_.size(); ++i) {
            std::wstring list = L";" + formats_[i].sf.exts + L";";
            if (list.find(L";" + ext + L";") != std::wstring::npos) return (int)i;
        }
        return -1;
    }

    std::wstring SuggestedSaveName() override {
        std::wstring n = FileName();
        size_t d = n.find_last_of(L'.');
        std::wstring stem = d == std::wstring::npos ? n : n.substr(0, d);
        if (IsSeq()) {
            size_t b = stem.find(L'[');
            if (b != std::wstring::npos) stem = stem.substr(0, b);
            while (!stem.empty() && (stem.back() == L'_' || stem.back() == L'.' || stem.back() == L' ' || stem.back() == L'-')) stem.pop_back();
            return stem + L".mp4";
        }
        int f = FormatForExt(Ext());
        std::wstring e = f >= 0 ? Ext() : (formats_.empty() ? L"mp4" : formats_[0].targets[0].ext);
        return stem + L" (edited)." + e;
    }

    Target TargetFor(int format, int option, const std::wstring& path) const {
        if (format < 0 || format >= (int)formats_.size()) return {};
        const auto& f = formats_[format];
        Target t = f.targets[std::clamp(option < 0 ? f.sf.defaultOption : option, 0, (int)f.targets.size() - 1)];
        std::wstring e = ExtOf(path);
        std::wstring list = L";" + f.sf.exts + L";";
        if (!e.empty() && list.find(L";" + e + L";") != std::wstring::npos) t.ext = e;
        return t;
    }

    // The target a plain Save would use (for the "Lossless" hint).
    Target SaveTarget() const {
        int fi = const_cast<AvEditor*>(this)->FormatForExt(ExtOf(srcPath_));
        if (fi < 0) return formats_.empty() ? Target{} : formats_[0].targets[0];
        return TargetFor(fi, -1, srcPath_);
    }

    // ================================================================================== save
    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (!probed_) { err = failed_ ? L"this file can't be read" : L"still reading the file - try again in a moment"; return {}; }
        if (FfmpegExe().empty()) { err = MissingDepText(Dep::Ffmpeg); return {}; }
        if (voPhase_) { err = L"Finish the voice-over before saving."; return {}; }
        Target t = TargetFor(r.format, r.option, r.path);
        if (!t.Video() && !t.Audio()) { err = L"unknown format"; return {}; }
        if (t.Audio() && !t.Video() && (!AnyAudio() || ed_.mute)) { err = ed_.mute ? L"the audio is muted - nothing to save" : L"this file has no audio"; return {}; }
        Sources s = srcs_;
        Edits e = ed_;
        Settings st = Filled(set_);
        KeyframeSets kf = Kfs();
        bool release = _wcsicmp(r.path.c_str(), srcPath_.c_str()) == 0;
        savedOver_ = false;
        Log(L"edit.av: save %s (%s)", r.path.c_str(), CopyStatus(s, e, t).lossless ? L"stream copy" : L"re-encode");
        return [this, s, e, t, st, kf, release](const std::wstring& tmp, Job& job, std::wstring& er) {
            double speed = 0;
            bool ok = RunExport(s, e, t, st, kf, tmp, job, er, &speed);
            if (ok) Log(L"edit.av: output %.2fx realtime", speed);
            if (ok && release && !ReleaseSourceBlocking()) {
                er = L"The file is still in use. Try saving a copy.";
                return false;
            }
            return ok;
        };
    }

    // Worker thread: the source is about to be replaced - mpv and the extraction processes must let go of it.
    bool ReleaseSourceBlocking() {
        // Both threads retain the event, including when a slow UI outlives the timeout.
        std::shared_ptr<void> ev(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
        if (!ev) return false;
        Post([this, ev] { if (!closed_) BeginRelease(ev); });
        return WaitForSingleObject(ev.get(), 5000) == WAIT_OBJECT_0;
    }

    void BeginRelease(const std::shared_ptr<void>& ev) {
        releasing_ = true;
        releaseStart_ = NowMs();
        releaseEv_ = ev;
        savedOver_ = false;
        if (probing_) probing_->store(true);
        bgStop_->store(true);
        mediaWork_.clear();
        player_.Stop();
        Timers()[Hwnd()] = this;
        SetTimer(Hwnd(), kReleaseTimer, 20, &AvEditor::TimerProc);
    }

    static void CALLBACK TimerProc(HWND h, UINT, UINT_PTR id, DWORD) {
        auto it = Timers().find(h);
        if (it == Timers().end()) return;
        if (id == kShuttleTimer) it->second->ReverseTick();
        else it->second->CheckReleased();
    }

    void CheckReleased() {
        if (!releasing_) return;
        bool mpvDone = !player_.St().loaded || player_.St().idle;
        if (releaseEv_) {
            if (ReapWorkers() && (mpvDone || NowMs() - releaseStart_ > 4000)) {
                SetEvent(releaseEv_.get());
                releaseEv_.reset();
            }
            return;
        }
        // Save finished (OnSaved reloads) or failed: reopen the original once the job is gone.
        if (!JobRunning()) {
            KillTimer(Hwnd(), kReleaseTimer);
            Timers().erase(Hwnd());
            releasing_ = false;
            if (!savedOver_) Reopen(false);
        }
    }

    // A rendered copy cannot carry the editable timeline or its undo history.
    bool RetainSourceAfterCopy(const SaveRequest& r) const override {
        return !IsAudioFile() || (AnyVideo() && !TargetFor(r.format, r.option, r.path).Video());
    }

    void OnSaved(const SaveRequest& r) override {
        if (_wcsicmp(r.path.c_str(), srcPath_.c_str()) == 0) { savedOver_ = true; Reopen(true); }
        ScheduleAutosave();   // saved: the sidecar goes (nothing to recover)
    }

    // After an overwrite the edits are baked into the file: start over on the new content.
    void Reopen(bool fresh) {
        levelHistory_.clear();
        releasing_ = false;
        KillTimer(Hwnd(), kReleaseTimer);
        Timers().erase(Hwnd());
        mediaBusy_ = 0;
        mediaWork_.clear();
        bgStop_ = std::make_shared<std::atomic<bool>>(false);
        bgRunning_ = std::make_shared<std::atomic<int>>(0);
        sh_ = std::make_shared<Shared>();
        thumbBmp_.clear();
        thumbRevUp_ = ~0ull;
        waveTl_ = {}; waveBig_ = {};
        double t = CurTime();
        if (fresh) {
            Edits clean;
            clean.fps = ed_.fps;
            ed_ = clean;
            selectedItems_.clear(); copiedItems_.clear(); copiedRows_.clear(); copiedClips_.clear();
            selSeg_ = -1;
            History().Clear();
            probed_ = false;
            t = 0;
        }
        LoadPlayer(t);
        ApplyPreview();
        StartProbe();
        RebuildPanel();
        Invalidate();
    }

    // ================================================================================== extra exports
    void ExtractFrame(const std::wstring& outPath) {
        if (!probed_ || !AnyVideo()) return;
        Source s = src_;
        Sources ss = srcs_;
        Edits e = ed_;
        double t = CurTime();
        if (!ed_.multi && !animation_.starts.empty()) {
            t = animation_.starts[AnimationIndex(t)];
        }
        Settings fst = Filled(Settings{});
        RunJob(L"Saving the frame", [s, ss, e, t, outPath, fst, sources = SourceFiles()](Job& job, std::wstring& err) {
            auto check = CheckExport(outPath, 1, {}, sources, job);
            if (!check.error.empty() || job.Cancelled()) { err = check.error; return false; }
            EditSaveStage stage;
            if (DWORD x = stage.Create(outPath)) { err = SysErrorText(x); return false; }
            const auto& tmp = stage.File();
            if (e.multi || e.tr.HasVisual()) {   // Use the composite even with just one main clip and a layer.
                Target tg; tg.ext = L"png"; tg.v = Target::VPngFrame;
                Settings st = fst;
                st.frameTime = t;
                if (!RunExport(ss, e, tg, st, {}, tmp, job, err)) return false;
            } else {
                ProcResult r = RunProcess(FfmpegExe(), FrameArgs(s, e, t, tmp), nullptr, [&job] { return job.Cancelled(); }, true);
                if (!r.Ok()) { if (!r.cancelled) err = FfmpegProblem(r); return false; }
            }
            return PublishExport(stage, outPath, check.approved, job, err);
        }, [this, outPath, t](bool ok, bool cancelled, const std::wstring& err) {
            if (ok) { Note(L"Saved frame " + TimeText(t) + L" as " + NameOf(outPath)); Log(L"edit.av: frame saved %s", outPath.c_str()); }
            else if (!cancelled) Note(L"Couldn't save the frame: " + err, true);
        });
    }

    Target AudioTargetForSource() const {
        Target t;
        const std::string& c = src_.acodec;
        if (c == "aac") { t.ext = L"m4a"; t.a = Target::AAac; }
        else if (c == "mp3") { t.ext = L"mp3"; t.a = Target::AMp3; }
        else if (c == "opus") { t.ext = L"opus"; t.a = Target::AOpus; }
        else if (c == "vorbis") { t.ext = L"ogg"; t.a = Target::AVorbis; }
        else if (c == "flac") { t.ext = L"flac"; t.a = Target::AFlac; }
        else if (c.rfind("pcm_", 0) == 0) { t.ext = L"wav"; t.a = Target::APcm; }
        else { t.ext = L"m4a"; t.a = Target::AAac; }
        return t;
    }

    void ExtractAudio(const std::wstring& outPath) {
        if (!probed_ || !src_.hasAudio) { Note(L"This file has no audio", true); return; }
        Sources s = srcs_;
        Edits e = ed_;
        e.mute = false;
        Target t = AudioTargetForSource();
        std::wstring ext = ExtOf(outPath);
        if (!ext.empty() && ext != t.ext) {   // the user typed another extension: convert to it
            if (ext == L"mp3") t.a = Target::AMp3; else if (ext == L"wav") t.a = Target::APcm; else if (ext == L"flac") t.a = Target::AFlac;
            else if (ext == L"ogg") t.a = Target::AVorbis; else if (ext == L"opus") t.a = Target::AOpus; else { t.a = Target::AAac; }
            t.ext = ext;
        }
        Settings st = Filled(set_);
        KeyframeSets kf = Kfs();
        RunJob(L"Extracting audio", [s, e, t, st, kf, outPath, sources = SourceFiles()](Job& job, std::wstring& err) {
            auto check = CheckExport(outPath, 1, {}, sources, job);
            if (!check.error.empty() || job.Cancelled()) { err = check.error; return false; }
            EditSaveStage stage;
            if (DWORD x = stage.Create(outPath)) { err = SysErrorText(x); return false; }
            if (!RunExport(s, e, t, st, kf, stage.File(), job, err)) return false;
            return PublishExport(stage, outPath, check.approved, job, err);
        }, [this, outPath](bool ok, bool cancelled, const std::wstring& err) {
            if (ok) { Note(L"Saved audio as " + NameOf(outPath)); Log(L"edit.av: audio saved %s", outPath.c_str()); }
            else if (!cancelled) Note(L"Couldn't extract the audio: " + err, true);
        });
    }

    std::wstring Stem() const {
        std::wstring n = NameOf(srcPath_);
        size_t d = n.find_last_of(L'.');
        return d == std::wstring::npos ? n : n.substr(0, d);
    }

    void AskExtractFrame() {
        std::wstring name = Stem() + L" - " + TimeText(CurTime()) + L".png";
        for (auto& c : name) if (c == L':') c = L'.';
        std::wstring out;
        if (TestMode()) { Note(L"(test) use x:extract_frame <path>"); return; }
        if (PickPath(Hwnd(), L"Save the current frame", DirOf(srcPath_), name, L"PNG image", L"png", out)) ExtractFrame(out);
    }

    void AskExtractAudio() {
        Target t = AudioTargetForSource();
        std::wstring out;
        if (TestMode()) { Note(L"(test) use x:extract_audio <path>"); return; }
        if (PickPath(Hwnd(), L"Extract the audio", DirOf(srcPath_), Stem() + L" (audio)." + t.ext, ShortCodec(src_.acodec) + L" audio", t.ext, out))
            ExtractAudio(out);
    }

    // ================================================================================== edits
    void Normalize(Edits& e) {
        std::vector<Clip> v;
        if (e.multi) {
            // Sequence mode: every clip stays inside its own source and lasts at least a frame; the order is the user's.
            double minLen = 1.0 / SeqFps(e);
            for (auto c : e.clips) {
                if (c.gap) {
                    Clip gap; gap.id = c.id; gap.src = c.src; gap.gap = true;
                    gap.out = std::max(minLen, c.Len());
                    v.push_back(gap);
                    continue;
                }
                const Source& s = Src(c.src);
                double sd = s.Endless() ? 1e9 : std::max(minLen, s.duration);
                c.speed = std::clamp(c.speed, 0.1, 10.0);
                c.in = std::clamp(c.in, 0.0, std::max(0.0, sd - minLen));
                c.out = std::clamp(c.out, std::min(sd, c.in + minLen * c.speed), sd);
                if (c.out - c.in < minLen * c.speed * 0.5) continue;
                c.tin.len = std::clamp(c.tin.len, 0.2, 2.0);
                v.push_back(c);
            }
            if (!v.empty()) v[0].tin = {};
            e.clips = v;
        } else {
            double d = SrcDur();
            for (auto s : e.clips) {
                s.in = std::clamp(s.in, 0.0, d);
                s.out = std::clamp(s.out, 0.0, d);
                if (s.out - s.in >= 1e-3) v.push_back(s);
            }
            std::sort(v.begin(), v.end(), [](const Clip& x, const Clip& y) { return x.in < y.in; });
            e.clips = v;
        }
        e.crop.left = std::clamp(e.crop.left, 0.f, 1.f);
        e.crop.top = std::clamp(e.crop.top, 0.f, 1.f);
        e.crop.right = std::clamp(e.crop.right, e.crop.left, 1.f);
        e.crop.bottom = std::clamp(e.crop.bottom, e.crop.top, 1.f);
        for (auto& c : e.clips) {
            auto fin = [](double v, double lo, double hi) { return std::isfinite(v) ? std::clamp(v, lo, hi) : lo; };
            c.fadeIn = fin(c.fadeIn, 0, 30);
            c.fadeOut = fin(c.fadeOut, 0, 30);
            c.volDb = fin(c.volDb, -60, 24);
            c.rot = ((c.rot / 90) * 90 % 360 + 360) % 360;
            c.look.tint = std::clamp(c.look.tint, -1.f, 1.f);
            c.look.shadows = std::clamp(c.look.shadows, -1.f, 1.f);
            c.look.highlights = std::clamp(c.look.highlights, -1.f, 1.f);
            c.look.sharpen = std::clamp(c.look.sharpen, 0.f, 1.f);
            c.look.blur = std::clamp(c.look.blur, 0.f, 1.f);
            c.look.amount = std::clamp(c.look.amount, 0.f, 1.f);
            c.look.filter = std::clamp(c.look.filter, 0, kFilterCount - 1);
            c.kb.z0 = std::clamp(c.kb.z0, 1.f, 4.f);
            c.kb.z1 = std::clamp(c.kb.z1, 1.f, 4.f);
            if (Src(c.src).Endless()) { c.reverse = false; }
        }
        e.duckDb = std::clamp(e.duckDb, -40.0, 0.0);
        NormalizeTracks(e);
        if (!e.multi && !e.clips.empty() && SrcDur() > 0 && HasPicture()) {
            if (std::any_of(e.tr.items.begin(), e.tr.items.end(), [this](const TrackItem& it) { return it.End() > SrcDur() + 1e-6; })) EnterSequence(e);
        }
        Markers(e);
        NormalizeBleeps(e);
    }

    bool Change(const std::wstring& label, const std::function<void(Edits&)>& f, const std::wstring& merge = {}) {
        Edits before = ed_;
        auto cursor = CaptureCursorState();
        f(ed_);
        Normalize(ed_);
        if (ed_ == before) return false;
        if (!AcceptRowEdit(before) || ed_.clips.size() > kMaxClips) {
            ed_ = before;
            Note(L"Check locked tracks and the clip limit.", true);
            RebuildPanel(); Invalidate(); return false;
        }
        if (ed_.clips.empty()) { ed_ = before; Note(L"That would remove everything", true); return false; }
        Edits after = ed_;
        if (MainGroup() || before.clips.size() != after.clips.size() || before.tr.items.size() != after.tr.items.size() ||
            before.multi != after.multi || before.tr.tracks.size() != after.tr.tracks.size() ||
            before.minEnd != after.minEnd || (merge.empty() && before.MainEnd() != after.MainEnd())) {
            auto next = std::make_shared<TimelineCursor>();
            PushUndo(label, [this, before, cursor, next] {
                *next = CaptureCursorState();
                ed_ = before; pendingT_ = cursor.time; Applied(); RestoreCursorState(cursor);
            }, [this, after, next] { ed_ = after; pendingT_ = next->time; Applied(); RestoreCursorState(*next); });
        } else {
            PushUndo(label, [this, before] { ed_ = before; Applied(); }, [this, after] { ed_ = after; Applied(); }, merge);
        }
        Applied();
        return true;
    }

    // Commit a change made live during a drag (ed_ already holds the new state).
    void CommitDrag(const std::wstring& label) {
        Normalize(ed_);
        if (ed_ == dragBefore_) return;
        if (ed_.clips.empty() || ed_.clips.size() != dragBefore_.clips.size()) {
            ed_ = dragBefore_;
            Note(L"Keep at least one frame in each clip");
            RebuildPanel(); Invalidate(); return;
        }
        if (!AcceptRowEdit(dragBefore_)) {
            ed_ = dragBefore_; Note(L"Unlock the track first"); RebuildPanel(); Invalidate(); return;
        }
        Edits before = dragBefore_, after = ed_;
        PushUndo(label, [this, before] { ed_ = before; Applied(); }, [this, after] { ed_ = after; Applied(); });
        Applied();
    }

    void Applied() {
        StopListening();
        ++revision_;
        compareLook_ = false;
        selectedItems_.clear();
        selectedMain_.clear(); mainAnchor_ = selClip_;
        if (!RangeOk()) ClearRange();
        if (selSeg_ >= (int)ed_.clips.size() || ed_.multi) selSeg_ = -1;
        if (selId_ && ItemIndex(selId_) < 0) selId_ = 0;
        if (selClip_ && ed_.ClipIndex(selClip_) < 0) selClip_ = 0;
        if (selJoint_ >= (int)ed_.clips.size() || !ed_.multi) selJoint_ = -1;
        if (!ed_.multi) dropInsert_ = -1;
        UpdateProxies();
        UpdateRenders();
        UpdateJoins();
        SyncPlayer();
        if (ed_.multi != hintMulti_) { hintMulti_ = ed_.multi; SetHint(HintText()); }
        ScheduleStem();
        ApplyPreview();
        Layout(CanvasSize());
        if (fitView_ || viewDur_ > ViewMax() || viewStart_ + viewDur_ > ViewMax() + 1e-6) { viewStart_ = fitView_ ? 0 : std::max(0.0, ViewMax() - std::min(viewDur_, ViewMax())); if (fitView_ || viewDur_ > ViewMax()) viewDur_ = ViewMax(); }
        RebuildPanel();
        Invalidate();
    }

    void ApplyPreview() {
        player_.SetSpeed(ed_.speed * std::max(1, shuttle_.rate));
        if (player_.St().loaded && transPreview_.empty()) {
            std::string g;
            if (stemActive_) g = StemGraph();
            else if ((!ed_.bleeps.empty() || ed_.clean.On()) && AnyAudio()) {
                if (auto bl = BleepGraph(); !bl.empty()) g = "[aid1]" + bl + "[ao]";
            }
            if (g != lastGraph_) { lastGraph_ = g; player_.SetLavfi(g); }
        }
        if (stemActive_) {   // the graph carries the main volume; the extra audio is already in the stem
            player_.SetVolume(100);
            player_.SetMute(previewMute_ || voPhase_ == 2);
            return;
        }
        // sequence mode: the clip under the playhead adds its own volume, mute and fades (the EDL has one sound for all)
        double db = ed_.volumeDb;
        bool clipMute = false;
        if (ed_.multi && transPreview_.empty()) {
            lastGain_ = MainGain();
            clipMute = lastGain_ <= 0;
            if (!clipMute) db += 20 * std::log10(lastGain_);
        }
        player_.SetVolume(100.0 * std::pow(10.0, db / 60.0));   // mpv's volume is cubic
        player_.SetMute(ed_.mute || previewMute_ || clipMute || voPhase_ == 2);
    }

    int SegAt(double t) const {
        for (size_t i = 0; i < ed_.clips.size(); ++i)
            if (t >= ed_.clips[i].in - 1e-6 && t < ed_.clips[i].out) return (int)i;
        return -1;
    }

    size_t AnimationIndex(double t) const {
        const auto& times = animation_.starts;
        auto next = std::upper_bound(times.begin(), times.end(), t + 1e-6);
        return next == times.begin() ? 0 : size_t(next - times.begin() - 1);
    }
    double SnapFrame(double t) const {
        if (!ed_.multi && !animation_.starts.empty())
            return t >= animation_.duration ? animation_.duration : animation_.starts[AnimationIndex(t)];
        double f = Fps();
        // The picture of a broadcast file begins a little after its sound, so its frames don't change on whole multiples.
        const double first = !ed_.multi && src_.vLate > 0 && t > 0 && detail::SeekLead(srcPath_, 1) > 0 ? std::fmod(src_.vLate, 1 / f) : 0;
        if (first <= 0) return std::max(0.0, std::round(t * f) / f);
        return std::ceil((t - first - 0.005) * f) / f + first;   // the frame a seek there shows (see PlayerTime)
    }

    // Sequence mode: I / O trim the clip under the playhead to it (start / end), the rest ripples.
    void TrimToPlayhead(bool start) {
        double t = CurTime();
        int k = ed_.ClipAt(t);
        if (k < 0) return;
        double local = t - ClipStartT(k), fd = FrameDur();
        const Clip& c = ed_.clips[k];
        if (local < fd * 0.5 || c.Len() - local < fd * 0.5) { Note(L"The playhead is on the clip's edge"); return; }
        int id = c.id;
        if (Change(start ? L"Trim start" : L"Trim end", [=](Edits& e) {
                int i = e.ClipIndex(id);
                if (i < 0) return;
                Clip& x = e.clips[i];
                if (x.reverse) {
                    if (start) x.out -= local * x.speed;
                    else x.in = x.out - local * x.speed;
                } else if (start) x.in += local * x.speed;
                else x.out = x.in + local * x.speed;
            })) {
            selClip_ = id;
            if (start) SeekTo(ClipStartT(k), true);
            if (!IsAudioFile()) ShowTarget(kTrim);
            Note(start ? L"Trimmed the clip's start to the playhead" : L"Trimmed the clip's end to the playhead");
        }
    }

    // A keyboard cut on a waveform must agree with a dragged edge. Keep
    // frame snapping for pictures and clips on a sequence timebase.
    double EditPoint() { return SoundSource() ? SoundTime(CurTime()) : SnapFrame(CurTime()); }
    void MarkIn() {
        if (auto why = TrimUnavailable()) { Note(why); return; }
        if (ed_.multi) { TrimToPlayhead(true); return; }
        double t = EditPoint();
        if (!ed_.clips.empty() && t >= ed_.clips.back().out - (SoundSource() ? RangeMinimum() : FrameDur())) { Note(L"The in point must be before the out point", true); return; }
        if (Change(L"Set in point", [t](Edits& e) {
                std::vector<Clip> v;
                for (auto s : e.clips) { if (s.out <= t) continue; s.in = std::max(s.in, t); v.push_back(s); }
                e.clips = v;
            }))
            Note(L"In point " + TimeText(t));
    }

    void MarkOut() {
        if (auto why = TrimUnavailable()) { Note(why); return; }
        if (ed_.multi) { TrimToPlayhead(false); return; }
        double t = EditPoint();
        if (!ed_.clips.empty() && t <= ed_.clips.front().in + (SoundSource() ? RangeMinimum() : FrameDur())) { Note(L"The out point must be after the in point", true); return; }
        if (Change(L"Set out point", [t](Edits& e) {
                std::vector<Clip> v;
                for (auto s : e.clips) { if (s.in >= t) continue; s.out = std::min(s.out, t); v.push_back(s); }
                e.clips = v;
            }))
            Note(L"Out point " + TimeText(t));
    }

    void Split() {
        if (auto why = Unavailable(Intent::Split)) { Note(why); return; }
        if (selId_ && SelItem()) { SplitItem(); return; }
        if (ed_.multi) { SplitClip(); return; }
        double t = EditPoint();
        int i = SegAt(t);
        if (i < 0 || t - ed_.clips[i].in < RangeMinimum() || ed_.clips[i].out - t < RangeMinimum()) {
            Note(i < 0 ? L"The playhead is in a cut - move it over a segment to split" : L"Too close to the segment's edge");
            return;
        }
        if (Change(L"Split", [i, t](Edits& e) {
                Clip s = e.clips[i];
                e.clips[i].out = t;
                s.in = t;
                s.id = e.nextClip++;
                e.clips.insert(e.clips.begin() + i + 1, s);
            })) {
            selSeg_ = i + 1;
            if (!IsAudioFile()) ShowTarget(kTrim);
            Note(L"Split at " + TimeText(t) + L" - " + keys::First(L"edit.delete") + L" deletes the selected part");
            Invalidate();
        }
    }

    void DeleteSelected() {
        if (auto why = Unavailable(Intent::Delete)) { Note(why); return; }
        if (selId_ && SelItem()) {
            if (selectedItems_.size() > 1 && selectedItems_.count(selId_)) {
                Change(L"Delete selected items", [this](Edits& e) {
                    std::erase_if(e.tr.items, [this](const auto& it) { return SelectedItem(it.id); });
                });
            } else DeleteItem();
            return;
        }
        if (ed_.multi) { DeleteClip(); return; }
        if (selSeg_ < 0 || selSeg_ >= (int)ed_.clips.size()) { Note(L"Click a segment on the timeline to select it first"); return; }
        if (ed_.clips.size() == 1) { Note(L"That's the only segment left - move the in / out points instead", true); return; }
        int i = selSeg_;
        Clip gone = ed_.clips[i];
        if (Change(L"Delete segment", [i](Edits& e) { e.clips.erase(e.clips.begin() + i); })) {
            selSeg_ = -1;
            double t = CurTime();
            if (t >= gone.in && t < gone.out) {
                int nx = -1;
                for (size_t k = 0; k < ed_.clips.size(); ++k) if (ed_.clips[k].in >= gone.out - 1e-6) { nx = (int)k; break; }
                SeekTo(nx >= 0 ? ed_.clips[nx].in : ed_.clips.back().in, true);
            }
            Note(L"Deleted " + TimeText(gone.in) + L" – " + TimeText(gone.out));
        }
    }

    void SetAspect(int idx) {
        const auto& as = Aspects();
        if (idx < 0 || idx >= (int)as.size()) return;
        Change(L"Crop aspect", [&, idx](Edits& e) {
            e.aspect = idx;
            int W, H;
            RotatedSize(Geo(), e, W, H);
            if (as[idx].w == 0) e.crop = {0, 0, 1, 1};
            else if (as[idx].w > 0) e.crop = FitAspect(e.crop, double(as[idx].w) / as[idx].h, W, H, true);
            else if (!e.Cropped()) e.crop = {0.1f, 0.1f, 0.9f, 0.9f};
        });
        if (idx != 0 && CurrentTool() != kFrame) SetTool(kFrame);
    }

    // Largest rect of pixel aspect r (centred on the old rect's centre when it fits) inside the frame.
    static D2D1_RECT_F FitAspect(D2D1_RECT_F old, double r, int W, int H, bool maximal) {
        double rn = r * H / W;   // normalized w / h
        double w, h;
        if (maximal) { if (rn >= 1) { w = 1; h = 1 / rn; } else { h = 1; w = rn; } }
        else {
            w = old.right - old.left; h = old.bottom - old.top;
            if (w / h > rn) w = h * rn; else h = w / rn;
        }
        if (w > 1) { w = 1; h = w / rn; }
        if (h > 1) { h = 1; w = h * rn; }
        double cx = maximal ? 0.5 : (old.left + old.right) / 2, cy = maximal ? 0.5 : (old.top + old.bottom) / 2;
        cx = std::clamp(cx, w / 2, 1 - w / 2);
        cy = std::clamp(cy, h / 2, 1 - h / 2);
        return {float(cx - w / 2), float(cy - h / 2), float(cx + w / 2), float(cy + h / 2)};
    }

    void Rotate(int delta) {
        Change(delta == 180 ? L"Rotate 180°" : delta > 0 ? L"Rotate right" : L"Rotate left", [&, delta](Edits& e) {
            int old = e.rot;
            e.rot = ((e.rot + delta) % 360 + 360) % 360;
            // Keep the crop on the same picture area: rotate the normalized rect with the frame.
            D2D1_RECT_F c = e.crop;
            int turns = (((e.rot - old) / 90) % 4 + 4) % 4;
            for (int k = 0; k < turns; ++k) c = {1 - c.bottom, c.left, 1 - c.top, c.right};   // 90° clockwise
            e.crop = c;
            const auto& as = Aspects();
            if (as[e.aspect].w > 0) {
                int W, H;
                RotatedSize(Geo(), e, W, H);
                e.crop = FitAspect(e.crop, double(as[e.aspect].w) / as[e.aspect].h, W, H, false);
            }
        });
    }

    // ================================================================================== playback
    double CurTime() const {
        if (pendingT_ >= 0) return pendingT_;
        if (Held()) return heldT_;
        double t = player_.St().time;
        return t >= 0 ? t : lastTime_;
    }
    bool Held() const { return heldT_ >= 0 && ed_.multi && player_.St().paused && player_.Moves() == heldMoves_; }
    void ReleasePending() {
        heldT_ = ed_.multi && transPreview_.empty() && player_.St().paused ? pendingT_ : -1;
        heldMoves_ = player_.Moves();
        pendingT_ = -1;
    }
    // Sequence: t on the frames the export makes, which are counted from the start of each clip.
    double SnapSequence(double t) const {
        const int k = ed_.ClipAt(t);
        const double from = k >= 0 ? ClipStartT(k) : 0, f = Fps();
        return from + std::round((t - from) * f) / f;
    }
    // Where to send the player so that it shows what the export has at sequence time t. It goes to the first frame at or after
    // its target; the export takes the last one that begins before the middle of the output frame. Both only agree by
    // themselves when the clip has the sequence's frame rate.
    double PlayerTime(double t) const {
        if (!ed_.multi || !transPreview_.empty() || InJoin(t)) return t;
        const int k = ed_.ClipAt(t);
        if (k < 0) return t;
        const Clip& c = ed_.clips[k];
        const Source& s = Src(c.src);
        if (c.gap || GoneClip(c)) return t;
        double rate = s.image ? 10 : SrcFps(s), in = c.in;       // a picture's preview video has 10 frames a second
        if (c.NeedsRender() && !s.Endless()) {
            if (RenderOf(c).empty()) return t;
            rate = RenderFps(); in = 0;
        }
        if (rate <= 0) return t;
        const double start = ClipStartT(k), first = std::ceil(in * rate - 0.01) / rate;   // the export counts from the first frame it gets
        const double before = std::min(first + (t - start) + 0.5 / Fps(), in + c.Len());
        constexpr double early = 0.005;      // mpv also takes a frame this much before its target
        return std::clamp(start + (before - in) - 1 / rate + early - 0.0003, start + early - 0.0005, std::max(start + early, start + c.Len()));
    }

    void SeekTo(double t, bool exact) {
        if (Listening() || restartSample_) { StopListening(); RebuildPanel(); }
        if (!shuttling_ && shuttle_.Reverse()) ShuttleStop();
        double d = Dur();
        if (!ed_.multi && !animation_.starts.empty()) t = animation_.starts[AnimationIndex(t)];
        else if (SoundSource()) t = SoundTime(t);
        else t = std::clamp(t, 0.0, d > 0 ? std::max(0.0, d - FrameDur() * 0.5) : t);
        // The very end stays the end (that's where a paste goes); the picture there is the last frame.
        if (ed_.multi && d > 0) t = t > d - FrameDur() * 0.75 ? d : std::min(SnapSequence(t), d);
        pendingT_ = t;
        lastTime_ = t;
        double now = NowMs();
        if (!seekInFlight_ || now - seekSentAt_ > 250) {
            player_.Seek(PlayerTime(t), exact);
            if (!seekInFlight_) seekFirstAt_ = now;
            seekInFlight_ = true;
            seekSentAt_ = now;
            sentT_ = t;
            seekQueued_ = false;
        } else seekQueued_ = true;
        Invalidate();
    }

    void OnSeekDone() {
        const double took = seekInFlight_ ? NowMs() - seekFirstAt_ : -1;
        if (took >= 0 && TestMode()) seekTimes_.push_back(took);
        seekInFlight_ = false;
        skipping_ = false;
        if (seekQueued_ && pendingT_ >= 0 && std::fabs(pendingT_ - sentT_) > 1e-4) {
            seekQueued_ = false;
            player_.Seek(PlayerTime(pendingT_), true);
            seekInFlight_ = true;
            seekSentAt_ = seekFirstAt_ = NowMs();
            sentT_ = pendingT_;
        } else if (drag_ != Drag::Scrub) ReleasePending();
        if (took >= 0) SeekTook(took);
        if (lightWaiting_ && !seekInFlight_) TakeLight();
        Invalidate();
    }

    void TogglePlay() {
        if (Listening() || restartSample_) { StopListening(); RebuildPanel(); }
        if (!player_.Ready() || ed_.clips.empty()) return;
        if (shuttle_.rate) { ShuttleStop(); return; }
        if (!player_.St().paused) { player_.SetPause(true); TakeWaitingJoins(); if (lightWaiting_) TakeLight(); Invalidate(); return; }
        TakeWaitingJoins();
        double t = CurTime(), fd = FrameDur();
        if (!transPreview_.empty()) { if (player_.St().eof) player_.Seek(0, true); player_.SetPause(false); Invalidate(); return; }
        if (loopRange_ && RangeOk()) {
            if (t < rangeA_ || t >= rangeB_ - (SoundSource() ? 0 : fd * 0.5)) SeekTo(rangeA_, true);
            player_.SetPause(false); Invalidate(); return;
        }
        if (ed_.multi) {   // no gaps: play on, from the start when at the end
            if (t >= Dur() - fd * 1.5) SeekTo(0, true);
            player_.SetPause(false);
            Invalidate();
            return;
        }
        int i = SegAt(t);
        if (i < 0 || t >= ed_.clips[i].out - fd) {
            int nx = -1;
            for (size_t k = 0; k < ed_.clips.size(); ++k) if (ed_.clips[k].in > t + 1e-4) { nx = (int)k; break; }
            SeekTo(nx >= 0 ? ed_.clips[nx].in : ed_.clips.front().in, true);
        }
        player_.SetPause(false);
        Invalidate();
    }

    // J / K / L like an editing program. Forwards the player runs faster; backwards exact seeks follow the clock.
    void ShuttleKey(int dir) {
        if (!player_.Ready() || ed_.clips.empty()) return;
        if (keys::Held(L"media.stop")) { ShuttleStop(); StepFrames(dir); return; }
        if (keys::IsRepeat()) return;
        if (shuttle_.rate > 0 && player_.St().paused) shuttle_.Stop();   // it reached the end
        int rate = shuttle_.Press(dir, !player_.St().paused);
        if (rate > 0) {
            KillTimer(Hwnd(), kShuttleTimer);
            player_.SetSpeed(ed_.speed * rate);
            if (player_.St().paused) {
                shuttle_.Stop();   // TogglePlay would take it for a running shuttle
                TogglePlay();
                shuttle_.rate = rate;
            }
        } else {
            player_.SetPause(true);
            player_.SetSpeed(ed_.speed);
            shuttle_.Start(CurTime(), NowMs());
            Timers()[Hwnd()] = this;
            SetTimer(Hwnd(), kShuttleTimer, 15, &AvEditor::TimerProc);
        }
        Invalidate();
    }
    void ShuttleStop() {
        if (shuttle_.rate) player_.SetSpeed(ed_.speed);
        shuttle_.Stop();
        KillTimer(Hwnd(), kShuttleTimer);
        if (!player_.St().paused) player_.SetPause(true);
        Invalidate();
    }
    void ReverseTick() {
        if (!shuttle_.Reverse()) { KillTimer(Hwnd(), kShuttleTimer); return; }
        if (seekInFlight_ && NowMs() - seekSentAt_ < 1500) return;
        double t = shuttle_.At(NowMs(), ed_.speed), fd = FrameDur();
        if (ed_.multi) {
            if (t <= 0) { SeekTo(0, true); ShuttleStop(); return; }
        } else if (SegAt(t) < 0) {   // a cut: on to the end of the part before it
            const Clip* prev = nullptr;
            for (auto& s : ed_.clips) if (s.out <= t + fd) prev = &s;
            if (t < ed_.clips.front().in || !prev) { SeekTo(ed_.clips.front().in, true); ShuttleStop(); return; }
            t = prev->out - fd;
            shuttle_.Start(t, NowMs());
        }
        shuttling_ = true;
        SeekTo(t, true);
        shuttling_ = false;
    }

    void StepFrames(int n) {
        if (!player_.St().paused) player_.SetPause(true);
        if (!ed_.multi && !animation_.starts.empty()) {
            int i = std::clamp(int(AnimationIndex(CurTime())) + n, 0, int(animation_.starts.size()) - 1);
            SeekTo(animation_.starts[i], true);
        } else SeekTo(SnapFrame(CurTime()) + (n - (n < 0 && ed_.multi && CurTime() > Dur() - FrameDur() * .5)) * FrameDur(), true);   // back from the end: past the last frame, which is on screen
    }

    void OnPlayerChange() {
        const auto& s = player_.St();
        if (!s.error.empty() && !errorShown_) {
            errorShown_ = true;
            Log(L"edit.av: playback error: %s", s.error.c_str());
            if (!releasing_) Note(L"Preview: " + s.error, true);
            Ready();
        }
        if (s.loaded && transPreview_.empty() && lastGraph_.empty() && (stemActive_ || ((!ed_.bleeps.empty() || ed_.clean.On()) && AnyAudio()))) ApplyPreview();
        if (s.time >= 0 && pendingT_ < 0) lastTime_ = CurTime();
        if (loopRange_ && RangeOk() && transPreview_.empty() && !s.paused && pendingT_ < 0 &&
            drag_ == Drag::None && s.time >= rangeB_ - (SoundSource() ? 0 : FrameDur() * 0.5)) SeekTo(rangeA_, true);
        if (!probed_ && ed_.clips.empty() && s.duration > 0) { ed_.AddClip(0, 0, s.duration); viewDur_ = s.duration; }
        if (s.dw > 0 && s.dh > 0) Layout(CanvasSize());
        if (ed_.multi && !s.paused && s.time >= 0 && transPreview_.empty()) {
            if (viewDur_ > 0 && viewDur_ < Dur() && (s.time > viewStart_ + viewDur_ * 0.95 || s.time < viewStart_))
                viewStart_ = std::clamp(s.time - viewDur_ * 0.1, 0.0, std::max(0.0, ViewMax() - viewDur_));
            // the render size follows the clip under the playhead (pictures of different shapes)
            int k = ed_.ClipAt(s.time);
            if (k != lastClipIdx_) { lastClipIdx_ = k; Layout(CanvasSize()); ApplyPreview(); }
            FollowGain();
        }
        // voice-over: the take ends with the timeline
        if (voPhase_ == 2 && s.paused && s.eof) StopVoiceOver(true);
        // Playback jumps over the cuts and stops at the out point.
        if (!ed_.multi && transPreview_.empty() && !s.paused && s.time >= 0 && drag_ != Drag::Scrub && !skipping_ && !ed_.clips.empty() && pendingT_ < 0) {
            double t = s.time, fd = FrameDur();
            int i = SegAt(t + fd * 0.25);
            bool atEnd = i >= 0 && t >= ed_.clips[i].out - fd * 0.75;
            if (i < 0 || atEnd) {
                int nx = -1;
                for (size_t k = 0; k < ed_.clips.size(); ++k) if (ed_.clips[k].in > t - fd * 0.5 && (int)k != i) { nx = (int)k; break; }
                if (i >= 0 && nx == i + 1 && ed_.clips[nx].in - ed_.clips[i].out < fd * 0.5) {
                    // touching segments (a split): keep playing
                } else if (nx >= 0) {
                    skipping_ = true;
                    player_.Seek(ed_.clips[nx].in, true);
                } else {
                    player_.SetPause(true);
                    pendingT_ = -1;
                    SeekTo(ed_.clips.back().out - fd, true);
                }
            }
            // Keep the playhead visible when zoomed in.
            if (viewDur_ > 0 && viewDur_ < Dur() && (t > viewStart_ + viewDur_ * 0.95 || t < viewStart_)) {
                viewStart_ = std::clamp(t - viewDur_ * 0.1, 0.0, std::max(0.0, Dur() - viewDur_));
            }
        }
        Invalidate();
    }

    // ================================================================================== layout
    void OnCanvasResize(D2D1_SIZE_F size) override { Layout(size); }

    void Layout(D2D1_SIZE_F size) {
        float w = size.width, h = size.height;
        int nTr = (int)ed_.tr.tracks.size();
        float tlh = nTr ? std::min(kTimelineH + nTr * 30.f + 6, std::max(150.f, h * 0.62f)) : std::min(kTimelineH, std::max(120.f, h * 0.45f));
        if (nTr) tlh = std::min(172.f + nTr * (preferredRow_ + 2), std::max(156.f, h * 0.59f));
        // Only the transport grows. The ruler and tracks retain their time coordinates.
        transportText_ = std::min(ControlScale(), std::max(1.f, w / 245.f));
        float extra = std::ceil(32 * (transportText_ - 1));
        const float summary = IsAudioFile() ? 38.f + extra : std::ceil(23 * transportText_);
        tlh = std::min(tlh + extra + summary, std::max(120.f, h - 40));
        if (panelHeight_ > 0) tlh = std::clamp(panelHeight_, 146.f + extra + summary, std::max(146.f + extra + summary, h - 112));
        if (cinema_) tlh = 0;
        // Keep the same coordinate origin when a tool opens or the divider moves.
        if (!cinema_ && !IsAudioFile()) {
            // Reserve room for a full track even in a short window at 200% text.
            const float minimum = std::clamp(h - (132.f + extra + summary), 56.f * ControlScale(), 96.f * ControlScale());
            tlh = std::min(tlh, std::max(120.f, h - minimum));
        }
        preview_ = DockAboveTimeline(std::max(40.f, h - tlh));
        // Audio edits happen on the waveform itself. Keep the ruler, samples
        // and trim handles in one coordinate system, including after a split.
        const bool audio = IsAudioFile() && !cinema_;
        tl_ = {0, audio ? 0.f : preview_.bottom, w, h};
        float x0 = kPad + (nTr ? kHdrW : 0.f), x1 = w - kPad;
        playB_.rect = {kPad - 4, tl_.top + 8, kPad + 28, tl_.top + 40 + extra};
        ruler_ = {x0, tl_.top + 46 + extra + summary, x1, tl_.top + 64 + extra + summary};
        bool vid = HasPicture();
        bool seqView = ed_.multi && transPreview_.empty();
        float trackTop = ruler_.bottom + 4;
        LayoutTracks(x0, x1, trackTop, tl_.bottom - 12, vid);
        if (audio) preview_ = wave_;
        soundRect_ = audio && SoundSource() ? wave_ : D2D1_RECT_F{};
        LayoutActions(w);
        // Video rect: fit the rotated frame into the preview.
        video_ = {};
        int fw = 0, fh = 0;
        const auto& st = player_.St();
        if (seqView) { double f; SequenceFormat(srcs_, ed_, fw, fh, f); }
        else if (st.dw > 0 && st.dh > 0) { fw = st.dw; fh = st.dh; }
        else if (probed_ && src_.width > 0) { fw = src_.width; fh = src_.height; }
        if (vid && fw > 0 && fh > 0) {
            if (ed_.rot % 180) std::swap(fw, fh);
            float pad = cinema_ ? 0 : 2 * kPad;
            float pw = preview_.right - preview_.left - pad, ph = preview_.bottom - preview_.top - pad;
            float k = std::min(pw / fw, ph / fh);
            float s = Scale();
            float vw = std::floor(fw * k * s) / s, vh = std::floor(fh * k * s) / s;
            float vx = std::round(((preview_.left + preview_.right) / 2 - vw / 2) * s) / s;
            float vy = std::round(((preview_.top + preview_.bottom) / 2 - vh / 2) * s) / s;
            video_ = {vx, vy, vx + vw, vy + vh};
            // Render at the on-screen pixel size (mpv's frame is unrotated), capped for the software path.
            int rw = int(std::lround(vw * s)), rh = int(std::lround(vh * s));
            if (ed_.rot % 180) std::swap(rw, rh);
            double area = double(rw) * rh, cap = 1920.0 * 1080.0;
            if (area > cap) { double f = std::sqrt(cap / area); rw = int(rw * f); rh = int(rh * f); }
            if (seqView) SequenceTargetSize(ed_.rot % 180 ? vh : vw, ed_.rot % 180 ? vw : vh);
            else SetDisplayTarget(rw, rh);
        } else player_.SetTargetSize(0, 0);
        if (drag_ == Drag::None && (fitView_ || viewDur_ <= 0 || viewDur_ > ViewMax())) { viewStart_ = 0; viewDur_ = ViewMax(); }
    }

    float TimeToX(double t) const {
        if (viewDur_ <= 0) return ruler_.left;
        return float(ruler_.left + (t - viewStart_) / viewDur_ * (ruler_.right - ruler_.left));
    }
    double XToTime(float x) const {
        if (viewDur_ <= 0) return 0;
        return viewStart_ + (x - ruler_.left) / (ruler_.right - ruler_.left) * viewDur_;
    }

    void FitView() { fitView_ = true; viewStart_ = 0; viewDur_ = ViewMax(); Invalidate(); }

    void ZoomTimeline(double factor, float anchorX) {
        double d = ViewMax();
        if (d <= 0) return;
        if (anchorX < 0) anchorX = TimeToX(CurTime());
        double at = XToTime(anchorX);
        double nd = std::clamp(viewDur_ * factor, std::min(d, SoundSource() ? .02 : std::max(0.25, FrameDur() * 12)), d);
        double frac = (anchorX - ruler_.left) / std::max(1.f, ruler_.right - ruler_.left);
        viewStart_ = std::clamp(at - frac * nd, 0.0, std::max(0.0, d - nd));
        viewDur_ = nd;
        fitView_ = nd >= d - 1e-9;
        Invalidate();
    }

    // ================================================================================== painting
    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (closed_) return;
        const Theme& th = GetTheme();
        { D2D1_MATRIX_3X2_F m; dc->GetTransform(&m); canvasOrg_ = {m.dx, m.dy}; }
        InstallDrop();
        UpdateResources();
        ui::Painter p(dc, th, DWrite());
        UploadFrame(dc);
        UploadThumbs(dc);
        if (!IsAudioFile() || cinema_) DrawPreview(dc, p);
        if (cinema_) return;
        DrawTimeline(dc, p);
        DrawVoiceOver(dc, p);
        (void)rc;
    }

    void UploadFrame(ID2D1DeviceContext* dc) {
        player_.TakeFrame(frameSerial_, [&](const uint8_t* px, int w, int h, size_t stride) {
            if (!frame_ || frameW_ != w || frameH_ != h) {
                frame_.Reset();
                auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                                     D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                if (FAILED(dc->CreateBitmap({(UINT32)w, (UINT32)h}, px, (UINT32)stride, props, &frame_))) return;
                frameW_ = w; frameH_ = h;
            } else frame_->CopyFromMemory(nullptr, px, (UINT32)stride);
        });
    }

    void UploadThumbs(ID2D1DeviceContext* dc) {
        std::lock_guard<std::mutex> l(sh_->mx);
        if (sh_->thumbRev == thumbRevUp_) return;
        thumbRevUp_ = sh_->thumbRev;
        if (thumbBmp_.size() != sh_->thumbs.size()) thumbBmp_.assign(sh_->thumbs.size(), nullptr);
        auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        for (size_t k = 0; k < sh_->thumbs.size(); ++k) {
            if (thumbBmp_[k] || sh_->thumbs[k].empty()) continue;
            dc->CreateBitmap({(UINT32)sh_->tw, (UINT32)sh_->th}, sh_->thumbs[k].data(), (UINT32)sh_->tw * 4, props, &thumbBmp_[k]);
        }
    }

    void DrawFrame(ID2D1DeviceContext* dc, const D2D1_RECT_F& v) {
        if (!frame_) return;
        D2D1_MATRIX_3X2_F old;
        dc->GetTransform(&old);
        float cx = (v.left + v.right) / 2, cy = (v.top + v.bottom) / 2;
        float vw = v.right - v.left, vh = v.bottom - v.top;
        float bw = ed_.rot % 180 ? vh : vw, bh = ed_.rot % 180 ? vw : vh;
        D2D1_MATRIX_3X2_F m = D2D1::Matrix3x2F::Rotation((float)ed_.rot) *
                              D2D1::Matrix3x2F::Scale(ed_.flipH ? -1.f : 1.f, ed_.flipV ? -1.f : 1.f) *
                              D2D1::Matrix3x2F::Translation(cx, cy) * old;
        dc->SetTransform(m);
        D2D1_RECT_F dst{-bw / 2, -bh / 2, bw / 2, bh / 2};
        dc->DrawBitmap(frame_.Get(), &dst, 1.f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        dc->SetTransform(old);
    }

    D2D1_RECT_F CropRectDip() const {
        const auto& c = ed_.crop;
        float w = video_.right - video_.left, h = video_.bottom - video_.top;
        return {video_.left + c.left * w, video_.top + c.top * h, video_.left + c.right * w, video_.top + c.bottom * h};
    }

    void DrawPreview(ID2D1DeviceContext* dc, ui::Painter& p) {
        const Theme& th = p.theme;
        if (!HasPicture()) { DrawAudioCard(dc, p); return; }
        if (video_.right <= video_.left) {
            p.Text(failed_ ? L"Can't preview this file" : L"Loading…", preview_, ui::Tok::Body, th.textDim, 1);
            return;
        }
        if (ed_.multi && transPreview_.empty()) DrawSequenceFrame(dc, video_);
        else {
            if (!frame_) dc->FillRectangle(video_, p.Brush(Rgb(0x000000)));
            DrawFrame(dc, video_);
        }
        if (transPreview_.empty() && DrawOverlays(dc, p)) { DrawTexts(dc, p); DrawSafeArea(dc, p); DrawKbViews(dc, p); DrawFilmFade(dc, p); }
        bool cropTool = CurrentTool() == kFrame;
        if (ed_.Cropped() || (cropTool && ed_.aspect != 0)) {
            D2D1_RECT_F c = CropRectDip();
            auto* dim = p.Brush(D2D1::ColorF(0, 0, 0, cropTool ? 0.55f : 0.78f));
            dc->FillRectangle({video_.left, video_.top, video_.right, c.top}, dim);
            dc->FillRectangle({video_.left, c.bottom, video_.right, video_.bottom}, dim);
            dc->FillRectangle({video_.left, c.top, c.left, c.bottom}, dim);
            dc->FillRectangle({c.right, c.top, video_.right, c.bottom}, dim);
            if (cropTool) {
                auto* white = p.Brush(D2D1::ColorF(1, 1, 1, 0.95f));
                auto* faint = p.Brush(D2D1::ColorF(1, 1, 1, 0.35f));
                float w3 = (c.right - c.left) / 3, h3 = (c.bottom - c.top) / 3;
                for (int k = 1; k <= 2; ++k) {
                    dc->DrawLine({c.left + w3 * k, c.top}, {c.left + w3 * k, c.bottom}, faint, 1.f);
                    dc->DrawLine({c.left, c.top + h3 * k}, {c.right, c.top + h3 * k}, faint, 1.f);
                }
                dc->DrawRectangle(c, white, 1.f);
                float L = std::min(16.f, std::min(c.right - c.left, c.bottom - c.top) / 3), T = 3.f;
                D2D1_POINT_2F corners[4] = {{c.left, c.top}, {c.right, c.top}, {c.left, c.bottom}, {c.right, c.bottom}};
                for (int k = 0; k < 4; ++k) {
                    float sx = (k & 1) ? -1.f : 1.f, sy = (k & 2) ? -1.f : 1.f;
                    D2D1_POINT_2F q = corners[k];
                    dc->FillRectangle({std::min(q.x, q.x + sx * L), std::min(q.y, q.y + sy * T), std::max(q.x, q.x + sx * L), std::max(q.y, q.y + sy * T)}, white);
                    dc->FillRectangle({std::min(q.x, q.x + sx * T), std::min(q.y, q.y + sy * L), std::max(q.x, q.x + sx * T), std::max(q.y, q.y + sy * L)}, white);
                }
                PixRect px = CropPixels(Geo(), ed_);
                std::wstring lbl = Format(L"%d × %d", px.w, px.h);
                float tw = p.MeasureText(lbl, ui::Tok::Caption) + 16;
                D2D1_RECT_F pill{c.left + 6, c.top + 6, c.left + 6 + tw, c.top + 26};
                if (pill.right < c.right && pill.bottom < c.bottom) {
                    p.FillRound(pill, (pill.bottom - pill.top) / 2, D2D1::ColorF(0, 0, 0, 0.6f));
                    p.Text(lbl, pill, ui::Tok::Caption, D2D1::ColorF(1, 1, 1, 1), 1);
                }
            }
        }
    }

#include "edit_av_waveform.h"

    void DrawAudioCard(ID2D1DeviceContext* dc, ui::Painter& p) {
        const Theme& th = p.theme;
        soundRect_ = {};
        if (preview_.bottom < 64 || preview_.right < 130) return;
        D2D1_RECT_F r{preview_.left + 16, preview_.top + 12, preview_.right - 16, preview_.bottom - 12};
        p.Card(r, 8);
        D2D1_RECT_F head{r.left + 20, r.top + 14, r.right - 20, r.top + 40};
        p.Glyph(ui::Icon::Music, {head.left, head.top, head.left + 26, head.bottom}, 18, th.accent);
        if (ed_.multi) info0_ = Format(L"%zu clips · ", ed_.clips.size()) + TimeText(Dur());
        std::wstring info = ed_.multi ? info0_ : probed_ ? (ShortCodec(src_.acodec) + Format(L" · %d Hz · %s · ", src_.srate, src_.channels == 1 ? L"mono" : src_.channels == 2 ? L"stereo" : Format(L"%d ch", src_.channels).c_str()) + TimeText(src_.duration))
                                    : std::wstring(L"Reading…");
        float labelWidth = head.right - head.left > 350.f ? std::min(p.MeasureText(info, ui::Tok::Caption) + 12,
                                                                   (head.right - head.left) * .58f) : 0;
        p.Text(NameOf(srcPath_), {head.left + 32, head.top, head.right - labelWidth, head.bottom}, 14, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (labelWidth) p.Text(info, {head.right - labelWidth, head.top, head.right, head.bottom}, ui::Tok::Caption, th.textDim, 2);
        D2D1_RECT_F wr{r.left + 20, head.bottom + 12, r.right - 20, r.bottom - 18};
        if (wr.bottom - wr.top < 20) return;
        // Whole-file waveform with the kept parts highlighted (sequence mode: the clips one after another).
        double d = Dur();
        if (d <= 0) return;
        if (ed_.multi) {
            double s = 0;
            for (auto& c : ed_.clips) {
                float x0 = float(wr.left + s / d * (wr.right - wr.left)), x1 = float(wr.left + (s + c.Len()) / d * (wr.right - wr.left));
                if (x1 - x0 >= 1) DrawWaveOf(dc, p, {x0, wr.top, x1, wr.bottom}, c.src, c.in, c.out, clipWave_[-c.id]);
                if (s > 0) dc->FillRectangle({x0 - 0.5f, wr.top, x0 + 0.5f, wr.bottom}, p.Brush(th.divider));
                s += c.Len();
            }
            float px = float(wr.left + CurTime() / d * (wr.right - wr.left));
            dc->FillRectangle({px - 1, wr.top - 4, px + 1, wr.bottom + 4}, p.Brush(th.accent));
            return;
        }
        DrawWaveOf(dc, p, wr, 0, 0, d, waveBig_, .85f);
        auto* dim = p.Brush(WithAlphaC(CanvasCardColor(th), 0.7f));
        double prev = 0;
        auto toX = [&](double t) { return float(wr.left + t / d * (wr.right - wr.left)); };
        for (auto& s : ed_.clips) { if (s.in > prev) dc->FillRectangle({toX(prev), wr.top, toX(s.in), wr.bottom}, dim); prev = s.out; }
        if (prev < d) dc->FillRectangle({toX(prev), wr.top, wr.right, wr.bottom}, dim);
        float px = toX(CurTime());
        dc->FillRectangle({px - 1, wr.top - 4, px + 1, wr.bottom + 4}, p.Brush(th.accent));
    }

    static D2D1_COLOR_F WithAlphaC(D2D1_COLOR_F c, float a) { c.a = a; return c; }
    static D2D1_COLOR_F CanvasCardColor(const Theme& th) { return th.panel; }

    void DrawTimeline(ID2D1DeviceContext* dc, ui::Painter& p) {
        const Theme& th = p.theme;
        dc->FillRectangle(tl_, p.Brush(th.bg));
        dc->FillRectangle({tl_.left, tl_.top, tl_.right, tl_.top + 1}, p.Brush(th.border));
        float center = (tl_.left + tl_.right) / 2;
        if (!IsAudioFile()) p.FillRound({center - 19, tl_.top - 1, center + 19, tl_.top + 2}, 1.5f, th.textDisabled);
        p.buttonTextSize = ui::Tok::Body * transportText_;
        DrawActions(p);
        double d = Dur();
        bool paused = player_.St().paused && !shuttle_.Reverse();
        p.IconButton(playB_, paused ? ui::Icon::Play : ui::Icon::Pause, 16);
        if (probed_ && addTrackB_.enabled) p.TextButton(addTrackB_, L"Add track", ui::BtnKind::Subtle);
        if (probed_ && aspectB_.enabled) {
            std::wstring sh = SeqShapes()[ShapeIndex()].first;
            if (ShapeIndex() == 0) sh = L"Original";
            else sh = sh.substr(0, sh.find(L' '));
            p.TextButton(aspectB_, sh, ui::BtnKind::Subtle, (wchar_t)0xE799);
            if (aspectB_.hover) p.Tooltip(L"Project shape: 16:9, 9:16, 1:1 … (" + keys::First(L"edit.aspect") + L")", {(aspectB_.rect.left + aspectB_.rect.right) / 2, aspectB_.rect.top - 2});
        }
        double t = CurTime();
        std::wstring tt = TimeText(std::max(0.0, transPreview_.empty() ? t : transOffset_ + t));
        if (!shortClock_) tt += L" / " + TimeText(d);
        if (clockRect_.right > clockRect_.left) p.Text(tt, clockRect_, p.buttonTextSize, th.text);
        p.buttonTextSize = ui::Tok::Body;
        dc->FillRectangle({clockRect_.right + 4, playB_.rect.top + 6, clockRect_.right + 5, playB_.rect.bottom - 6}, p.Brush(th.border));
        if (d <= 0) {
            if (IsAudioFile()) p.Text(failed_ ? L"Audio unavailable" : L"Opening audio…", wave_, ui::Tok::Body, th.textDim, 1);
            return;
        }
        DrawRuler(dc, p);
        // Track rows scroll independently of the transport and ruler.
        dc->PushAxisAlignedClip({0, ruler_.bottom + 2, tl_.right, tl_.bottom - 8}, D2D1_ANTIALIAS_MODE_ALIASED);
        // Track backgrounds
        auto* trackBg = p.Brush(th.canvas);
        if (film_.bottom > film_.top) dc->FillRectangle(film_, trackBg);
        dc->FillRectangle(wave_, trackBg);
        if (ed_.multi) {
            DrawClipRows(dc, p);
            DrawTrackRows(dc, p);
            dc->PopAxisAlignedClip();
            DrawPlayhead(dc, p, t);
            return;
        }
        dc->PushAxisAlignedClip(tracks_, D2D1_ANTIALIAS_MODE_ALIASED);
        if (film_.bottom > film_.top) DrawFilmstrip(dc, p);
        if (src_.hasAudio || !probed_) DrawWaveOf(dc, p, wave_, 0, viewStart_, viewStart_ + viewDur_, waveTl_);
        else p.Text(probed_ ? L"No audio" : L"", wave_, ui::Tok::Caption, th.textDim, 1);
        if (SoundSource()) DrawSoundState(dc, p);
        // Removed material: dimmed.
        auto* dim = p.Brush(WithAlphaC(th.panel, 0.78f));
        double prev = 0;
        for (auto& s : ed_.clips) {
            if (s.in > prev) dc->FillRectangle({TimeToX(prev), tracks_.top, TimeToX(s.in), tracks_.bottom}, dim);
            prev = s.out;
        }
        if (prev < d) dc->FillRectangle({TimeToX(prev), tracks_.top, TimeToX(d) + 1, tracks_.bottom}, dim);
        // Segment frames + edge handles.
        for (size_t i = 0; i < ed_.clips.size(); ++i) {
            const Clip& s = ed_.clips[i];
            bool sel = (int)i == selSeg_;
            D2D1_RECT_F r{TimeToX(s.in) + 1, tracks_.top + 1, TimeToX(s.out) - 1, tracks_.bottom - 1};
            if (r.right <= r.left) continue;
            if (sel) dc->FillRectangle(r, p.Brush(WithAlphaC(th.accent, 0.16f)));
            p.StrokeRound(r, 4, sel ? th.accent : WithAlphaC(th.text, 0.55f), sel ? 2.f : 1.f);
            for (int e = 0; e < 2; ++e) {
                float x = e == 0 ? r.left + 3 : r.right - 3;
                D2D1_RECT_F hnd{x - 2, (r.top + r.bottom) / 2 - 10, x + 2, (r.top + r.bottom) / 2 + 10};
                bool hot = hoverX_ >= 0 && std::fabs(hoverX_ - (e == 0 ? r.left : r.right)) < 7;
                p.FillRound(hnd, 2, hot || sel ? th.accent : WithAlphaC(th.text, 0.6f));
            }
        }
        // a drop from Explorer: where the clips land
        if (dropInsertSingle_ >= 0) {
            float x = TimeToX(hoverAt_);
            dc->FillRectangle({x - 1.5f, tracks_.top, x + 1.5f, tracks_.bottom}, p.Brush(th.accent));
        }
        dc->PopAxisAlignedClip();
        DrawTrackRows(dc, p);
        dc->PopAxisAlignedClip();
        // In / out brackets on the ruler.
        if (!ed_.clips.empty()) {
            auto* acc = p.Brush(th.accent);
            float xi = TimeToX(ed_.clips.front().in), xo = TimeToX(ed_.clips.back().out);
            if (xi >= ruler_.left - 1 && xi <= ruler_.right + 1) {
                dc->FillRectangle({xi, ruler_.top, xi + 2, ruler_.bottom}, acc);
                dc->FillRectangle({xi, ruler_.top, xi + 7, ruler_.top + 2}, acc);
                dc->FillRectangle({xi, ruler_.bottom - 2, xi + 7, ruler_.bottom}, acc);
            }
            if (xo >= ruler_.left - 1 && xo <= ruler_.right + 1) {
                dc->FillRectangle({xo - 2, ruler_.top, xo, ruler_.bottom}, acc);
                dc->FillRectangle({xo - 7, ruler_.top, xo, ruler_.top + 2}, acc);
                dc->FillRectangle({xo - 7, ruler_.bottom - 2, xo, ruler_.bottom}, acc);
            }
        }
        DrawPlayhead(dc, p, t);
    }

    void DrawPlayhead(ID2D1DeviceContext* dc, ui::Painter& p, double t) {
        if (testSeekAt_ >= 0 && testHeadMs_ < 0 && std::fabs(t - testSeekTime_) < 0.00051)
            testHeadMs_ = NowMs() - testSeekAt_;
        const Theme& th = p.theme;
        if (!transPreview_.empty()) t = transOffset_ + std::max(0.0, CurTime());   // the preview plays a slice of the timeline
        if (transPreview_.empty()) DrawBleeps(dc, p);
        DrawMarkers(dc, p);
        DrawProjectEnd(dc, p);
        // Hover line + playhead.
        if (hoverX_ >= ruler_.left && hoverX_ <= ruler_.right && drag_ == Drag::None)
            dc->FillRectangle({hoverX_ - 0.5f, ruler_.top, hoverX_ + 0.5f, allTracks_.bottom}, p.Brush(WithAlphaC(th.text, 0.3f)));
        float px = TimeToX(t);
        if (px >= ruler_.left - 1 && px <= ruler_.right + 1) {
            auto* acc = p.Brush(th.accent);
            dc->FillRectangle({px - 1, ruler_.top, px + 1, allTracks_.bottom}, acc);
            D2D1_RECT_F knob{px - 6, ruler_.top - 2, px + 6, ruler_.top + 8};
            p.FillRound(knob, ui::Tok::RadiusSm, th.accent);
        }
    }

    void DrawRuler(ID2D1DeviceContext* dc, ui::Painter& p) {
        const Theme& th = p.theme;
        float W = ruler_.right - ruler_.left;
        double pxPerSec = W / std::max(1e-6, viewDur_);
        static const double steps[] = {0.04, 0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200};
        double step = steps[0];
        for (double s : steps) { step = s; if (s * pxPerSec >= 76) break; }
        double minor = step / (step >= 1 && std::fmod(step, 5) == 0 ? 5 : 2);
        auto* tick = p.Brush(WithAlphaC(th.textDim, 0.6f));
        double t0 = std::floor(viewStart_ / minor) * minor;
        for (double t = t0; t <= viewStart_ + viewDur_ + 1e-9; t += minor) {
            float x = TimeToX(t);
            if (x < ruler_.left - 0.5f || x > ruler_.right + 0.5f) continue;
            bool major = std::fabs(std::remainder(t, step)) < minor * 0.01;
            dc->FillRectangle({x, ruler_.bottom - (major ? 7.f : 4.f), x + 1, ruler_.bottom}, tick);
            if (major) {
                std::wstring lbl = step < 1 ? TimeText(t) : TimeText(t, false);
                if (x + 3 + p.MeasureText(lbl, ui::Tok::Caption) > ruler_.right) continue;   // never cut off at the end
                p.Text(lbl, {x + 3, ruler_.top - 2, x + 90, ruler_.bottom - 4}, ui::Tok::Caption, th.textDim);
            }
        }
        // Keyframes (lossless cut points) when they are far enough apart to be useful.
        std::vector<double> kf = ed_.multi ? std::vector<double>() : Keyframes();
        if (!kf.empty() && kf.size() < 4000) {
            auto* k = p.Brush(WithAlphaC(Rgb(0xE3B341), 0.9f));
            float lastX = -100;
            for (double t : kf) {
                float x = TimeToX(t);
                if (x < ruler_.left || x > ruler_.right || x - lastX < 5) continue;
                lastX = x;
                dc->FillRectangle({x - 1, ruler_.bottom - 3, x + 1, ruler_.bottom}, k);
            }
        }
    }

    void DrawFilmstrip(ID2D1DeviceContext* dc, ui::Painter& p) {
        (void)p;
        float h = film_.bottom - film_.top;
        int n, tw, th;
        { std::lock_guard<std::mutex> l(sh_->mx); n = sh_->n; tw = sh_->tw; th = sh_->th; }
        if (n <= 0 || th <= 0 || thumbBmp_.empty()) return;
        double d = Dur();
        float sw = h * tw / th;
        double pxPerSec = (ruler_.right - ruler_.left) / std::max(1e-6, viewDur_);
        double slotDur = sw / pxPerSec;
        long long i0 = (long long)std::floor(viewStart_ / slotDur), i1 = (long long)std::ceil((viewStart_ + viewDur_) / slotDur);
        for (long long i = i0; i <= i1; ++i) {
            double ts = i * slotDur, tc = ts + slotDur / 2;
            if (ts >= d) break;
            int k = std::clamp(int(tc / d * n), 0, n - 1);
            int best = -1;
            for (int r = 0; r < n && best < 0; ++r) {
                if (k - r >= 0 && thumbBmp_[k - r]) best = k - r;
                else if (k + r < n && thumbBmp_[k + r]) best = k + r;
            }
            if (best < 0) continue;
            float x = TimeToX(ts);
            D2D1_RECT_F dst{x, film_.top, x + sw, film_.bottom};
            dc->DrawBitmap(thumbBmp_[best].Get(), &dst, 1.f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        }
    }

    // ================================================================================== mouse
    int CropHit(D2D1_POINT_2F pt) const {
        D2D1_RECT_F c = CropRectDip();
        const float tol = 9;
        bool inX = pt.x > c.left - tol && pt.x < c.right + tol, inY = pt.y > c.top - tol && pt.y < c.bottom + tol;
        if (!inX || !inY) return -1;
        int m = 0;
        if (std::fabs(pt.x - c.left) < tol) m |= 1;
        if (std::fabs(pt.x - c.right) < tol) m |= 4;
        if (std::fabs(pt.y - c.top) < tol) m |= 2;
        if (std::fabs(pt.y - c.bottom) < tol) m |= 8;
        if ((m & 5) == 5) m &= pt.x - c.left < c.right - pt.x ? ~4 : ~1;
        if ((m & 10) == 10) m &= pt.y - c.top < c.bottom - pt.y ? ~8 : ~2;
        if (m) return m;
        return ui::InRect(c, pt) ? 0 : -1;
    }

    D2D1_POINT_2F ToNorm(D2D1_POINT_2F pt) const {
        float w = std::max(1.f, video_.right - video_.left), h = std::max(1.f, video_.bottom - video_.top);
        return {std::clamp((pt.x - video_.left) / w, 0.f, 1.f), std::clamp((pt.y - video_.top) / h, 0.f, 1.f)};
    }

    void CropDrag(D2D1_POINT_2F pt) {
        D2D1_POINT_2F n = ToNorm(pt), s = ToNorm(dragStart_);
        D2D1_RECT_F c = cropStart_;
        const auto& as = Aspects();
        int W, H;
        RotatedSize(Geo(), ed_, W, H);
        double rn = as[ed_.aspect].w > 0 ? double(as[ed_.aspect].w) / as[ed_.aspect].h * H / W : 0;
        const float minS = 0.04f;
        if (drag_ == Drag::CropMove) {
            float dx = n.x - s.x, dy = n.y - s.y;
            float w = c.right - c.left, h = c.bottom - c.top;
            float l = std::clamp(c.left + dx, 0.f, 1 - w), t = std::clamp(c.top + dy, 0.f, 1 - h);
            ed_.crop = {l, t, l + w, t + h};
        } else if (drag_ == Drag::CropNew || drag_ == Drag::CropHandle) {
            int m = drag_ == Drag::CropNew ? 0 : cropHandle_;
            float ax, ay;   // fixed corner / edges
            float l = c.left, t = c.top, r = c.right, b = c.bottom;
            if (drag_ == Drag::CropNew) {
                ax = s.x; ay = s.y;
                l = std::min(ax, n.x); r = std::max(ax, n.x); t = std::min(ay, n.y); b = std::max(ay, n.y);
                if (rn > 0) {
                    float w = r - l, h = b - t;
                    if (w / std::max(h, 1e-4f) > rn) w = float(h * rn); else h = float(w / rn);
                    l = n.x < ax ? ax - w : ax; r = l + w;
                    t = n.y < ay ? ay - h : ay; b = t + h;
                }
            } else {
                if (m & 1) l = std::min(n.x, r - minS);
                if (m & 4) r = std::max(n.x, l + minS);
                if (m & 2) t = std::min(n.y, b - minS);
                if (m & 8) b = std::max(n.y, t + minS);
                if (rn > 0) {
                    float w = r - l, h = b - t;
                    bool horiz = (m & 5) && !(m & 10), vert = (m & 10) && !(m & 5);
                    if (horiz) h = float(w / rn);
                    else if (vert) w = float(h * rn);
                    else if (w / h > rn) w = float(h * rn); else h = float(w / rn);
                    // anchor at the opposite side (or centre for single edges)
                    if (horiz) { float cy = (c.top + c.bottom) / 2; t = cy - h / 2; b = cy + h / 2; if (m & 1) l = r - w; else r = l + w; }
                    else if (vert) { float cx = (c.left + c.right) / 2; l = cx - w / 2; r = cx + w / 2; if (m & 2) t = b - h; else b = t + h; }
                    else { if (m & 1) l = r - w; else r = l + w; if (m & 2) t = b - h; else b = t + h; }
                }
            }
            // Keep inside the frame (shrink, keeping the aspect).
            if (l < 0 || t < 0 || r > 1 || b > 1) {
                float w = r - l, h = b - t;
                float k = 1;
                if (l < 0) k = std::min(k, (r - 0) / w);
                if (r > 1) k = std::min(k, (1 - l) / w);
                if (t < 0) k = std::min(k, (b - 0) / h);
                if (b > 1) k = std::min(k, (1 - t) / h);
                if (rn <= 0) { l = std::max(l, 0.f); t = std::max(t, 0.f); r = std::min(r, 1.f); b = std::min(b, 1.f); }
                else {
                    k = std::clamp(k, 0.f, 1.f);
                    float nw = w * k, nh = h * k;
                    if (l < 0 || (m & 1) || (drag_ == Drag::CropNew && n.x < s.x)) { l = std::max(0.f, r - nw); r = l + nw; } else { r = std::min(1.f, l + nw); l = r - nw; }
                    if (t < 0 || (m & 2) || (drag_ == Drag::CropNew && n.y < s.y)) { t = std::max(0.f, b - nh); b = t + nh; } else { b = std::min(1.f, t + nh); t = b - nh; }
                }
            }
            if (r - l >= 0.005f && b - t >= 0.005f) ed_.crop = {l, t, r, b};
        }
        Invalidate();
    }

    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (cinema_) {
            if (msg == WM_LBUTTONDOWN) TogglePlay();
            if (msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONUP) ToggleCinema();
            return true;
        }
        if (TimelineGesture() && (msg == WM_RBUTTONUP || msg == WM_LBUTTONDOWN ||
                                  msg == WM_LBUTTONDBLCLK || msg == WM_MOUSEWHEEL)) return true;
        if (SoundPointer(msg, pt, wp)) return true;
        if (WorkspaceMouse(msg, pt, wp)) return true;
        if (ActionMouse(msg, pt)) return true;
        bool ctrl = (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0 || (GetKeyState(VK_CONTROL) & 0x8000);
        if (msg == WM_MOUSEWHEEL) {
            short delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (pt.y >= tl_.top) {
                if (ctrl) ZoomTimeline(delta > 0 ? 1 / 1.25 : 1.25, pt.x);
                else if (maxScroll_ > 0 && pt.y > ruler_.bottom && !(GET_KEYSTATE_WPARAM(wp) & MK_SHIFT)) {
                    rowScroll_ = std::clamp(rowScroll_ - delta / 120.f * rowH_, 0.f, maxScroll_);
                    Layout(CanvasSize()); Invalidate();
                } else if (viewDur_ < ViewMax()) {
                    viewStart_ = std::clamp(viewStart_ - delta / 120.0 * viewDur_ * 0.12, 0.0, std::max(0.0, ViewMax() - viewDur_));
                    fitView_ = false;
                    Invalidate();
                }
                return true;
            }
            if (KbWheel(pt, delta)) return true;
            if (HasPicture()) { StepFrames(delta > 0 ? -1 : 1); return true; }
            return false;
        }
        if (msg == WM_MOUSELEAVE) { hoverX_ = -1; playB_.hover = false; aspectB_.hover = false; Invalidate(); return true; }
        if (playB_.Track(msg, pt)) { TogglePlay(); return true; }
        if (playB_.pressed) { Invalidate(); return true; }
        if (probed_ && aspectB_.enabled) {
            bool was = aspectB_.hover;
            if (aspectB_.Track(msg, pt)) { AspectMenu(); return true; }
            if (was != aspectB_.hover) Invalidate();
            if (aspectB_.pressed) return true;
        }
        if (Multi() && plusB_.enabled && (pt.y > ruler_.bottom || plusB_.pressed)) {
            bool was = plusB_.hover;
            if (plusB_.Track(msg, pt)) { AskAddClips(false); return true; }
            if (was != plusB_.hover) Invalidate();
            if (plusB_.pressed) return true;
        }
        if (msg == WM_RBUTTONUP && drag_ == Drag::None && RowAt(pt) >= 0) { RowMenu(pt, RowAt(pt)); return true; }
        if (msg == WM_RBUTTONUP && pt.y >= ruler_.bottom && OverV1(pt) && probed_) { ClipContextMenu(pt); return true; }
        if (msg == WM_RBUTTONUP && pt.y < ruler_.top && probed_ && drag_ == Drag::None) { CanvasContextMenu(); return true; }   // the picture
        if (TracksMouse(msg, pt)) return true;
        switch (msg) {
        case WM_MOUSEMOVE: {
            float hx = (pt.y >= ruler_.top - 4 && pt.y <= allTracks_.bottom) ? pt.x : -1;
            if (hx != hoverX_) { hoverX_ = hx; Invalidate(); }
            if (drag_ == Drag::None) return false;
            if (drag_ == Drag::TextMove) { TextDrag(pt); return true; }
            if (drag_ == Drag::BleepRange) { BleepDrag(pt); return true; }
            if (drag_ == Drag::KbMove) { KbDrag(pt); return true; }
            if (drag_ == Drag::ItemMove || drag_ == Drag::ItemTrimA || drag_ == Drag::ItemTrimB) { ItemDrag(pt); return true; }
            if (drag_ == Drag::PipMove || drag_ == Drag::PipSize) { PipDrag(pt); return true; }
            if (drag_ == Drag::ClipMove || drag_ == Drag::ClipTrimA || drag_ == Drag::ClipTrimB) { ClipDrag(pt); return true; }
            double t = XToTime(pt.x);
            if (drag_ == Drag::Scrub) { SeekTo(t, true); return true; }
            if (drag_ == Drag::Pan) {
                double dt = (dragStart_.x - pt.x) / std::max(1.f, ruler_.right - ruler_.left) * viewDur_;
                viewStart_ = std::clamp(panStart_ + dt, 0.0, std::max(0.0, ViewMax() - viewDur_));
                fitView_ = false;
                Invalidate();
                return true;
            }
            if (drag_ == Drag::TrimA || drag_ == Drag::TrimB) {
                int i = dragSeg_;
                if (i < 0 || i >= (int)ed_.clips.size() || ed_.clips.size() != dragBefore_.clips.size() ||
                    ed_.clips[i].id != dragBefore_.clips[i].id) return true;
                double fd = SoundSource() ? .001 : FrameDur(), lo, hi;
                t = SoundSource() ? SoundTime(t) : SnapFrame(t);
                if (drag_ == Drag::TrimA) {
                    lo = i > 0 ? dragBefore_.clips[i - 1].out : 0;
                    hi = std::max(lo, ed_.clips[i].out - fd);
                    ed_.clips[i].in = std::clamp(t, lo, hi);
                    SeekTo(ed_.clips[i].in, true);
                } else {
                    hi = i + 1 < (int)ed_.clips.size() ? dragBefore_.clips[i + 1].in : Dur();
                    lo = std::min(hi, ed_.clips[i].in + fd);
                    ed_.clips[i].out = std::clamp(t, lo, hi);
                    SeekTo(std::max(ed_.clips[i].in, ed_.clips[i].out - fd), true);
                }
                Invalidate();
                return true;
            }
            if (drag_ == Drag::CropMove || drag_ == Drag::CropNew || drag_ == Drag::CropHandle) { CropDrag(pt); return true; }
            return true;
        }
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
            dragStart_ = pt;
            dragBefore_ = ed_;
            if (pt.y >= tl_.top) {
                if (textEdit_) { textEdit_ = 0; RebuildPanel(); }
                if (pt.y < ruler_.top - 6) return false;
                double d = Dur();
                if (d <= 0) return true;
                if (!transPreview_.empty()) { EndTransitionPreview(); return true; }
                if (BleepMouseDown(pt)) return true;
                if (pt.y > ruler_.bottom && ItemMouseDown(pt, ctrl)) return true;
                if (ClipMouseDown(pt, msg, ctrl, (wp & MK_SHIFT) || (GetKeyState(VK_SHIFT) & 0x8000))) return true;
                // Segment edges first (trim), then the body (select + scrub).
                if (!ed_.multi && pt.y >= tracks_.top && pt.y <= tracks_.bottom) {
                    int best = -1; bool isA = false; float bestDx = 8;
                    for (size_t i = 0; i < ed_.clips.size(); ++i) {
                        float xa = TimeToX(ed_.clips[i].in), xb = TimeToX(ed_.clips[i].out);
                        if (std::fabs(pt.x - xa) < bestDx && pt.x >= xa - 8) { bestDx = std::fabs(pt.x - xa); best = (int)i; isA = true; }
                        if (std::fabs(pt.x - xb) <= bestDx && pt.x <= xb + 8) { bestDx = std::fabs(pt.x - xb); best = (int)i; isA = false; }
                    }
                    if (best >= 0) {
                        drag_ = isA ? Drag::TrimA : Drag::TrimB;
                        dragSeg_ = best;
                        selSeg_ = best;
                        if (!IsAudioFile()) { selId_ = 0; selectedItems_.clear(); ShowTarget(kTrim); }
                        wasPlaying_ = !player_.St().paused;
                        if (wasPlaying_) player_.SetPause(true);
                        Invalidate();
                        return true;
                    }
                    selSeg_ = SegAt(XToTime(pt.x));
                    selId_ = 0;
                    if (!IsAudioFile()) { selectedItems_.clear(); ShowTarget(kTrim); }
                    else RebuildPanel();
                }
                if (GetKeyState(VK_SPACE) & 0x8000) { drag_ = Drag::Pan; panStart_ = viewStart_; return true; }
                drag_ = Drag::Scrub;
                wasPlaying_ = !player_.St().paused;
                if (wasPlaying_) player_.SetPause(true);
                SeekTo(XToTime(pt.x), true);
                return true;
            }
            // Preview area
            if (transPreview_.empty() && TextMouseDown(pt, msg)) return true;
            if (KbMouseDown(pt)) return true;
            if (PipMouseDown(pt)) return true;
            if (CurrentTool() == kFrame && HasPicture() && video_.right > video_.left) {
                int h = ed_.aspect != 0 ? CropHit(pt) : -1;
                if (h > 0) { drag_ = Drag::CropHandle; cropHandle_ = h; }
                else if (h == 0 && ed_.Cropped()) drag_ = Drag::CropMove;
                else if (ui::InRect(video_, pt)) {
                    drag_ = Drag::CropNew;
                    if (ed_.aspect == 0) ed_.aspect = 1;   // dragging a new rectangle = free crop
                } else return false;
                cropStart_ = ed_.crop;
                return true;
            }
            if (ui::InRect(preview_, pt) && msg == WM_LBUTTONDOWN) { TogglePlay(); return true; }
            return false;
        }
        case WM_LBUTTONUP: {
            Drag d = drag_;
            if (d == Drag::TextMove) { TextMouseUp(); return true; }
            if (d == Drag::BleepRange) { BleepMouseUp(); return true; }
            if (d == Drag::KbMove) { drag_ = Drag::None; CommitDrag(L"Zoom / pan"); return true; }
            if (d >= Drag::ItemMove) { ItemMouseUp(); return true; }
            if (d == Drag::ClipMove || d == Drag::ClipTrimA || d == Drag::ClipTrimB) { ClipMouseUp(pt); return true; }
            drag_ = Drag::None;
            if (d == Drag::Scrub) {
                if (!seekInFlight_) ReleasePending();
                if (wasPlaying_) TogglePlay();
                Invalidate();
                return true;
            }
            if (d == Drag::TrimA || d == Drag::TrimB) {
                CommitDrag(L"Trim");
                if (wasPlaying_) TogglePlay();
                return true;
            }
            if (d == Drag::CropMove || d == Drag::CropNew || d == Drag::CropHandle) {
                if (d == Drag::CropNew && (std::fabs(pt.x - dragStart_.x) < 4 && std::fabs(pt.y - dragStart_.y) < 4)) {
                    ed_ = dragBefore_;   // a click, not a drag
                    Invalidate();
                    return true;
                }
                CommitDrag(L"Crop");
                return true;
            }
            return d != Drag::None;
        }
        }
        return false;
    }

    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
        if (SoundSource() && pt.y >= std::max(soundRect_.top, allTracks_.top) && pt.y <= std::min(soundRect_.bottom, allTracks_.bottom)) {
            if (CurrentTool() == kAudio && BleepPage()) return LoadCursor(nullptr, IDC_CROSS);
            for (const auto& c : ed_.clips) if (std::fabs(SoundX(c.in) - pt.x) < 9 || std::fabs(SoundX(c.out) - pt.x) < 9)
                return LoadCursor(nullptr, IDC_SIZEWE);
        }
        if (drag_ == Drag::Divider || (!IsAudioFile() && std::fabs(pt.y - tl_.top) <= 5)) return LoadCursor(nullptr, IDC_SIZENS);
        if (drag_ == Drag::End || (HasPicture() && pt.y >= ruler_.top && pt.y < ruler_.bottom && std::fabs(TimeToX(Dur()) - pt.x) < 7))
            return LoadCursor(nullptr, IDC_SIZEWE);
        if (Multi()) { if (HCURSOR c = ClipCursor(pt)) return c; }
        if (drag_ == Drag::TrimA || drag_ == Drag::TrimB) return LoadCursor(nullptr, IDC_SIZEWE);
        if (pt.y >= tracks_.top && pt.y <= tracks_.bottom) {
            for (auto& s : ed_.clips)
                if (std::fabs(pt.x - TimeToX(s.in)) < 7 || std::fabs(pt.x - TimeToX(s.out)) < 7) return LoadCursor(nullptr, IDC_SIZEWE);
            return nullptr;
        }
        if (CurrentTool() == kFrame && pt.y < preview_.bottom && ed_.aspect != 0) {
            int h = CropHit(pt);
            if (h == 0) return LoadCursor(nullptr, IDC_SIZEALL);
            if (h == 5 || h == 10 || h == 1 || h == 4) return LoadCursor(nullptr, IDC_SIZEWE);
            if (h == 2 || h == 8) return LoadCursor(nullptr, IDC_SIZENS);
            if (h == 3 || h == 12) return LoadCursor(nullptr, IDC_SIZENWSE);
            if (h == 6 || h == 9) return LoadCursor(nullptr, IDC_SIZENESW);
            if (ui::InRect(video_, pt)) return LoadCursor(nullptr, IDC_CROSS);
        }
        return nullptr;
    }

    // ================================================================================== keys
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        // Undo and other shortcuts must not change vector sizes underneath
        // a live trim. Undo cancels that gesture before it reaches history.
        if (TimelineGesture()) {
            if (vk == VK_ESCAPE || keys::Is(L"edit.undo", vk, ctrl, shift)) CancelWorkspaceDrag();
            return true;
        }
        if (vk == VK_ESCAPE && probing_) { probing_->store(true); Note(L"Import cancelled"); return true; }
        if (TextKey(vk, ctrl)) return true;
        if (DraftKey(vk, ctrl, shift)) return true;
        if (HasPicture() && (keys::Is(L"fullscreen", vk, ctrl, shift) || (cinema_ && vk == VK_ESCAPE))) { ToggleCinema(); return true; }
        if (cinema_ && !keys::Is(L"media.play_pause", vk, ctrl, shift) && !keys::Is(L"media.frame_prev", vk, ctrl, shift) &&
            !keys::Is(L"media.frame_next", vk, ctrl, shift)) return true;   // typing into a text on the picture
        if (voPhase_ && (vk == VK_ESCAPE || vk == VK_SPACE || keys::Is(L"edit.voiceover", vk, ctrl, shift))) { StopVoiceOver(true); return true; }
        if (vk == VK_ESCAPE && !transPreview_.empty()) { EndTransitionPreview(); return true; }
        if (vk == VK_ESCAPE && bRangeA_ >= 0) { bRangeA_ = bRangeB_ = -1; RebuildPanel(); Invalidate(); return true; }
        if (TracksUsable() && keys::Is(L"menu", vk, ctrl, shift)) { WorkspaceMenu(); return true; }
        if (keys::Is(L"edit.bleep", vk, ctrl, shift)) { DoBleep(); return true; }
        // In the Audio tool I / O mark the bleep range (elsewhere they set the in / out points)
        if (CurrentTool() == kAudio && (!IsAudioFile() || BleepPage()) && keys::Is(L"edit.mark_in", vk, ctrl, shift)) { RangeIn(); return true; }
        if (CurrentTool() == kAudio && (!IsAudioFile() || BleepPage()) && keys::Is(L"edit.mark_out", vk, ctrl, shift)) { RangeOut(); return true; }
        // Esc while playing stops the playback - it closes the editor only when nothing plays
        if (vk == VK_ESCAPE && (!player_.St().paused || shuttle_.rate)) { if (shuttle_.rate) ShuttleStop(); else player_.SetPause(true); Invalidate(); return true; }
        if (vk == VK_ESCAPE && !IsAudioFile() && (selId_ || selClip_ || selSeg_ >= 0 || selJoint_ >= 0)) {
            ClearVideoTarget();
            return true;
        }
        if (keys::Is(L"edit.marker", vk, ctrl, shift)) { ToggleMarker(); return true; }
        if (keys::Is(L"edit.marker_next", vk, ctrl, shift)) { JumpMarker(1); return true; }
        if (keys::Is(L"edit.marker_prev", vk, ctrl, shift)) { JumpMarker(-1); return true; }
        if (keys::Is(L"edit.split_markers", vk, ctrl, shift)) { SplitAtMarkers(); return true; }
        if (keys::Is(L"edit.freeze", vk, ctrl, shift)) { FreezeFrame(2); return true; }
        if (keys::Is(L"edit.reverse", vk, ctrl, shift)) {
            int k = ClipToolIndex();
            if (k >= 0) { bool on = !(ed_.multi && ed_.clips[k].reverse); SetClipAt(k, on ? L"Reverse clip" : L"Play forwards", [on](Clip& x) { x.reverse = on; }); Note(on ? L"The clip plays backwards" : L"The clip plays forwards"); }
            return true;
        }
        if (keys::Is(L"edit.clip_faster", vk, ctrl, shift)) { SpeedStep(1); return true; }
        if (keys::Is(L"edit.clip_slower", vk, ctrl, shift)) { SpeedStep(-1); return true; }
        if (keys::Is(L"edit.add_title", vk, ctrl, shift)) { AddText(kTextTitle); return true; }
        if (keys::Is(L"edit.detach_audio", vk, ctrl, shift)) { DetachAudio(ClipToolIndex()); return true; }
        if (keys::Is(L"edit.ducking", vk, ctrl, shift)) { ToggleDucking(); return true; }
        if (keys::Is(L"edit.voiceover", vk, ctrl, shift)) { ToggleVoiceOver(); return true; }
        if (keys::Is(L"edit.safe_area", vk, ctrl, shift)) { ToggleSafe(); return true; }
        if (keys::Is(L"edit.aspect", vk, ctrl, shift)) { if (HasPicture() && probed_) SetProjectShape((ShapeIndex() + 1) % (int)SeqShapes().size()); return true; }
        if (keys::Is(L"edit.import_subs", vk, ctrl, shift)) { AskImportSubs(); return true; }
        if (!textEdit_ && keys::Is(L"edit.row_up", vk, ctrl, shift)) { SelectAdjacentRow(-1); return true; }
        if (!textEdit_ && keys::Is(L"edit.row_down", vk, ctrl, shift)) { SelectAdjacentRow(1); return true; }
        if (!textEdit_ && keys::Is(L"edit.clip_copy", vk, ctrl, shift)) { CopySelection(false); return true; }
        if (!textEdit_ && keys::Is(L"edit.clip_cut", vk, ctrl, shift)) { CopySelection(true); return true; }
        if (!textEdit_ && keys::Is(L"edit.clip_paste", vk, ctrl, shift)) { PasteMedia(); return true; }
        if (keys::Is(L"edit.duplicate", vk, ctrl, shift)) { DuplicateClip(); return true; }
        if (keys::Is(L"edit.snap", vk, ctrl, shift)) {
            snapOn_ = !snapOn_;
            CfgSetInt(L"edit.av.snap", snapOn_ ? 1 : 0);
            Note(snapOn_ ? L"Snapping on" : L"Snapping off");
            RebuildPanel();
            return true;
        }
        if (keys::Is(CommandFor(Intent::Add).action, vk, ctrl, shift)) { AskAddClips(false); return true; }
        if (keys::Is(L"edit.insert_clip", vk, ctrl, shift)) { AskAddClips(true); return true; }
        if (keys::Is(L"edit.transition", vk, ctrl, shift)) { ToggleTransitionAtPlayhead(); return true; }
        if ((vk == VK_SPACE && !ctrl && !shift) || keys::Is(L"media.play_pause", vk, ctrl, shift)) { TogglePlay(); return true; }
        if (keys::Is(L"edit.mark_in", vk, ctrl, shift)) { MarkIn(); return true; }
        if (keys::Is(L"edit.mark_out", vk, ctrl, shift)) { MarkOut(); return true; }
        if (keys::Is(CommandFor(Intent::Split).action, vk, ctrl, shift)) { Split(); return true; }
        if (keys::Is(CommandFor(Intent::Delete).action, vk, ctrl, shift)) { DeleteSelected(); return true; }
        if (keys::Is(L"media.frame_prev", vk, ctrl, shift) || keys::Is(L"prev", vk, ctrl, shift)) { StepFrames(-1); return true; }
        if (keys::Is(L"media.frame_next", vk, ctrl, shift) || keys::Is(L"next", vk, ctrl, shift)) { StepFrames(1); return true; }
        if (keys::Is(L"media.shuttle_fwd", vk, ctrl, shift)) { ShuttleKey(1); return true; }
        if (keys::Is(L"media.shuttle_back", vk, ctrl, shift)) { ShuttleKey(-1); return true; }
        if (keys::Is(L"media.stop", vk, ctrl, shift)) { if (!keys::IsRepeat()) ShuttleStop(); return true; }
        if (keys::Is(L"media.seek_back", vk, ctrl, shift)) { SeekTo(CurTime() - 10, true); return true; }
        if (keys::Is(L"media.seek_fwd", vk, ctrl, shift)) { SeekTo(CurTime() + 10, true); return true; }
        if (keys::Is(L"media.step_back", vk, ctrl, shift)) { SeekTo(CurTime() - 5, true); return true; }
        if (keys::Is(L"media.step_fwd", vk, ctrl, shift)) { SeekTo(CurTime() + 5, true); return true; }
        if (keys::Is(L"media.start", vk, ctrl, shift)) { if (!ed_.clips.empty()) SeekTo(ed_.multi ? 0 : ed_.clips.front().in, true); return true; }
        if (keys::Is(L"media.end", vk, ctrl, shift)) { if (!ed_.clips.empty()) SeekTo((ed_.multi ? Dur() : ed_.clips.back().out) - FrameDur(), true); return true; }
        if (keys::Is(L"media.mute", vk, ctrl, shift)) {
            previewMute_ = !previewMute_;
            ApplyPreview();
            Note(previewMute_ ? L"Preview muted (the export keeps its audio)" : L"Preview sound on");
            return true;
        }
        if (keys::Is(L"zoom_in", vk, ctrl, shift)) { ZoomTimeline(1 / 1.5, -1); return true; }
        if (keys::Is(L"zoom_out", vk, ctrl, shift)) { ZoomTimeline(1.5, -1); return true; }
        if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { FitView(); return true; }
        return false;
    }

    // ================================================================================== tools + panel
    int ExportTool() const override { return kExport; }
    std::vector<Tool> Tools() override {
        std::vector<Tool> t;
        t.push_back({kTrim, ui::Icon::Cut, L"Trim & cut", nullptr});
        t.push_back({kClip, IsAudioFile() ? ui::Icon::Speed : (wchar_t)0xE790, IsAudioFile() ? L"Clip settings" : L"Clip: speed, look, motion", L"edit.tool_clip"});
        if (!IsAudioFile()) t.push_back({kFrame, ui::Icon::Crop, L"Crop & resize", L"edit.tool_crop"});
        if (!IsAudioFile()) t.push_back({kText, (wchar_t)0xE8D2, L"Text & subtitles", L"edit.tool_text"});
        if (!IsSeq()) t.push_back({kAudio, ui::Icon::Audio, L"Audio", nullptr});
        t.push_back({kTracks, (wchar_t)0xE81E, L"Tracks", nullptr});
        t.push_back({kExport, ui::Icon::Export, L"Export", nullptr, true});
        return t;
    }

    std::wstring PanelTitle() override {
        switch (CurrentTool()) {
        case kTrim: return HasPicture() ? L"Timeline" : L"Trim & cut";
        case kFrame: return L"Crop & resize";
        case kAudio: return L"Audio";
        case kExport: return L"Export";
        case kTracks: return SelItem() ? L"Layer properties" : L"Tracks";
        case kClip: return L"Clip";
        case kText: return L"Text & subtitles";
        }
        return {};
    }

    void OnToolChanged(int, int next) override {
        if (next != kText) textEdit_ = 0;
        if (next != kTrim) durationFirst_ = false;
        StopListening(); compareLook_ = false; Invalidate();
    }

    void BuildPanel(Panel& p) override {
        if (failed_) { p.Label(L"This file can't be read by FFmpeg."); return; }
        // CopyStatus and keyframe lookup depend on edits, not on each frame of playback.
        if (TracksUsable() && CurrentTool() != kExport && CurrentTool() != kTrim) {
            const auto target = SaveTarget();
            const auto copy = CopyStatus(srcs_, ed_, target);
            OutputSummary(MarkedOutputDuration(copy, target), copy.lossless, copy.video, copy.why);
        }
        PanelMissing(p);
        switch (CurrentTool()) {
        case kTrim: PanelTrim(p); break;
        case kFrame: PanelFrame(p); break;
        case kAudio: PanelAudio(p); break;
        case kExport: PanelExport(p); break;
        case kTracks: PanelTracks(p); break;
        case kClip: PanelClip(p); break;
        case kText: PanelText(p); break;
        }
    }

    bool trimDetails_ = false, durationFirst_ = false, projectDetails_ = false;
    void PanelTrim(Panel& p) {
        Target st = SaveTarget();
        CopyInfo ci = probed_ ? CopyStatus(srcs_, ed_, st) : CopyInfo{};
        KeyframeSets kfs = Kfs();
        const std::vector<double>& kf = kfs[0];
        bool snap = ci.video && AnyVideo() && st.Video() && (ed_.multi || !src_.intraOnly);
        if (probed_) OutputSummary(OutputDuration(ed_, snap, kfs), ci.lossless, ci.video, ci.why);
        PanelRecovery(p);
        const bool inspecting = !IsAudioFile() && (SelClip() || selSeg_ >= 0 || selJoint_ >= 0);
        if (durationFirst_) ProjectPanel(p);
        if (animation_.animated || src_.seq) {
            p.Section(src_.seq ? L"Image sequence" : L"Animation");
            p.Label(src_.seq ? Format(L"%zu frames · ", src_.seqFiles.size()) + Fmt(Fps(), 3) +
                    Format(L" fps · Opened at frame %d", firstSequenceFrame_ + 1) : animation_.Summary(), false);
            if (!src_.firstGap.empty()) p.Label(L"Missing " + src_.firstGap + L". Gaps play back to back.");
            if (animation_.variable) p.Label(L"Unequal delays. A fixed export rate can change the timing.");
            p.Label(L"Set a range to loop. Choose Loop in animation export. MP4 loses transparency.");
            p.Buttons({{ui::Icon::Picture, L"Save this frame…", [this] { AskExtractFrame(); }},
                       {ui::Icon::Export, L"Export…", [this] { SetTool(kExport); }}});
        }
        if (ed_.multi) {
            if (IsAudioFile()) {
                p.Section(L"Playback and export range");
                if (RangeOk()) {
                    p.Label(TimeText(rangeA_) + L" – " + TimeText(rangeB_), false);
                    p.Buttons({{0, L"Save range…", [this] { ExportRange(); }},
                               {0, L"Clear range", [this] { StopListening(); ClearRange(); RebuildPanel(); Invalidate(); }}});
                } else p.Label(L"Shift-drag on the ruler to mark part of the mix.");
                ListenPanel(p);
            }
            PanelClips(p);
        }
        else {
        const int total = int(ed_.clips.size());
        const int index = total ? std::clamp(selSeg_, 0, total - 1) : 0;
        if (total > 1) p.Section(Format(L"Segment %d of %d", index + 1, total));
        else if (SoundSource()) p.Section(L"Trim points");
        else p.Section(inspecting ? L"Selected segment" : L"Source clip");
        SoundPanel(p);
        if (probed_ && total && !SoundSource()) {
            const auto& clip = ed_.clips[index];
            p.Readouts({{L"In", TimeText(clip.in)}, {L"Out", TimeText(clip.out)}, {L"Length", TimeText(clip.out - clip.in)}});
        }
        if (!IsAudioFile() && total && probed_) {
            if (inspecting) p.Buttons({{0, L"Clip settings", [this] { ShowTarget(kClip); }},
                                       {0, L"Clear selection", [this] { ClearVideoTarget(); }}});
            InsertControls(p, total < kMaxClips && TracksUsable());
        }
        if (ed_.clips.size() != 1 || (Dur() > 0 && (ed_.clips[0].in > 0 || ed_.clips[0].out < Dur() - 1e-3)))
            p.Buttons({{0, L"Reset cuts", [this] { Change(L"Reset cuts", [this](Edits& e) { e.clips.clear(); e.AddClip(0, 0, Dur()); }); }, false, true, L""}});
        SoundRangePanel(p);
        if (total <= 1 && IsAudioFile()) p.Label(L"Drag an edge to trim. Split first to remove a middle section.");
        else if (total > 1 && selSeg_ < 0) p.Label(L"Select a segment to delete it.");
        if (src_.hasVideo)
            p.Buttons({{0, L"−1 frame", [this] { StepFrames(-1); }, false, true, L"Previous frame"},
                       {0, L"+1 frame", [this] { StepFrames(1); }, false, true, L"Next frame"}});
        p.Buttons({{trimDetails_ ? ui::Icon::Up : ui::Icon::ChevronDown, trimDetails_ ? L"Hide timing details" : L"Timing details",
                    [this] { trimDetails_ = !trimDetails_; RebuildPanel(); }}});
        if (trimDetails_) {
            p.Readouts({{L"Source", TimeText(Dur())}, {L"Output", TimeText(OutputDuration(ed_, snap, kfs))}});
            if (src_.hasVideo) p.Label(L"One frame lasts " + Fmt(FrameDur() * 1000, 2) + L" ms.");
            p.Label(L"Hold Ctrl and scroll to zoom the timeline.");
        }
        if (IsAudioFile() && probed_ && !failed_) {
            p.Section(L"Clips");
            bool room = TracksUsable();
            p.Buttons({ActionButton(Intent::Add),
                       {0, L"Insert at playhead", [this] { AskAddClips(true); }, false, room, L"Split here and put new clips in between (" + keys::First(L"edit.insert_clip") + L")"}});
            p.Label(L"Drop files on the timeline to add clips.");
        }
        }
        if (!durationFirst_) ProjectPanel(p);
        if (!IsAudioFile()) {
            p.Buttons({{projectDetails_ ? ui::Icon::Up : ui::Icon::ChevronDown,
                        projectDetails_ ? L"Hide project controls" : L"Markers, speed and fades",
                        [this] { projectDetails_ = !projectDetails_; RebuildPanel(); }}});
            if (!projectDetails_) return;
        }
        p.Section(ed_.markers.empty() ? L"Markers" : Format(L"Markers · %zu", ed_.markers.size()));
        p.Buttons({{(wchar_t)0xE7C1, L"Marker", [this] { ToggleMarker(); }, false, true, L"Add / remove a marker at the playhead (" + keys::First(L"edit.marker") + L")"},
                   {ui::Icon::Left, L"", [this] { JumpMarker(-1); }, false, !ed_.markers.empty(), L"Previous marker (" + keys::First(L"edit.marker_prev") + L")"},
                   {ui::Icon::Right, L"", [this] { JumpMarker(1); }, false, !ed_.markers.empty(), L"Next marker (" + keys::First(L"edit.marker_next") + L")"}});
        if (!ed_.markers.empty()) {
            if (SoundSource()) p.Buttons({{0, L"Chapters…", [this] { SoundExport(true); }, false, true, L"Save one file per marker interval"}});
            p.Buttons({{ui::Icon::Cut, L"Split at markers", [this] { SplitAtMarkers(); }, false, true, L"Split at every marker (" + keys::First(L"edit.split_markers") + L")"},
                       {ui::Icon::Delete, L"Remove all", [this] { Change(L"Remove markers", [](Edits& e) { e.markers.clear(); }); }, false, true, L"Remove every marker"}});
        }
        p.Section(IsAudioFile() ? L"Speed" : L"Project speed");
        p.Slider(L"Playback rate", 0.25f, 4.f, (float)ed_.speed, [](float v) { return Fmt(v, 2) + L"×"; },
                 [this](float v, bool) { double s = std::round(v * 20) / 20; Change(L"Speed", [s](Edits& e) { e.speed = s; }, L"speed"); },
                 0.05f, 1.f);
        PanelFades(p);
        p.Section(IsAudioFile() ? L"Export" : L"Original format");
        if (!probed_) p.Label(L"Reading the file…");
        else if (ci.lossless) {
            std::wstring l = snap ? L"Original quality · Cuts start at keyframes." : L"Original quality · No re-encoding.";
            p.Label(l, false);
            if (snap) {
                double worst = 0;
                for (auto& s : ed_.clips) if (s.src < (int)kfs.size()) worst = std::max(worst, s.in - SnapToKeyframe(kfs[s.src], s.in));
                if (!kf.empty() && worst > 0.05)
                    p.Label(L"A cut moves " + Fmt(worst, 1) + L" s back to the nearest keyframe. Use exact cuts to avoid the extra footage.");
                else if (kf.empty() && (ed_.clips.size() > 1 || ed_.clips[0].in > 0)) p.Label(L"Finding keyframes…");
            }
        } else if (ci.video) p.Label(snap ? L"Copies video from keyframes and processes audio." : L"Copies video and processes audio.", false);
        else p.Label(L"Re-encodes" + (ci.why.empty() ? std::wstring() : L" (" + ci.why + L")"), false);
        if (IsAudioFile())
            p.Toggle(L"Precise (re-encode)", ed_.precise, [this](bool on) { Change(L"Precise cuts", [on](Edits& e) { e.precise = on; }); });
        else if (keyframePadding_ <= .005 && !ed_.precise) ExactCutControl(p);
    }

    void PanelFrame(Panel& p) {
        int W = 0, H = 0;
        RotatedSize(Geo(), ed_, W, H);
        if (auto* it = SelItem(); it && it->Visual() && !it->IsText())
            p.Buttons({{0, L"Edit layer transform", [this] { ShowTarget(kTracks); }}});
        p.Section(L"Project crop");
        std::vector<std::wstring> opts;
        for (auto& a : Aspects()) opts.push_back(a.label);
        p.Dropdown(L"Aspect", opts, ed_.aspect, [this](int i) { SetAspect(i); });
        if (ed_.aspect != 0) {
            PixRect c = CropPixels(Geo(), ed_);
            p.Label(Format(L"%d × %d px at %d, %d — drag on the picture to adjust", c.w, c.h, c.x, c.y));
            p.Buttons({{0, L"Reset crop", [this] { SetAspect(0); }, false, true, L"Remove the crop"}});
        } else p.Label(L"Pick an aspect or drag on the picture.");
        p.Section(L"Resize");
        std::vector<std::wstring> ro;
        for (auto& r : ResizePresets()) ro.push_back(r.label);
        p.Dropdown(L"Size", ro, ed_.resize, [this](int i) {
            Change(L"Resize", [this, i](Edits& e) {
                e.resize = i;
                if (ResizePresets()[i].shortSide < 0 && e.customW <= 0) { int w, h; OutputSize(Geo(), e, w, h); e.customW = w; e.customH = h; }
            });
        });
        if (ResizePresets()[ed_.resize].shortSide < 0) {
            int ow, oh;
            OutputSize(Geo(), ed_, ow, oh);
            p.Numbers({{L"Width", (double)ow, 16, 8192, 0, L"px", [this](double v) { Change(L"Width", [v](Edits& e) { e.customW = (int)v; }); }, 2},
                       {L"Height", (double)oh, 16, 8192, 0, L"px", [this](double v) {
                            Change(L"Height", [this, v](Edits& e) {
                                if (e.keepAspect) { PixRect c = CropPixels(Geo(), e); e.customW = std::max(16, int(v * c.w / c.h)); }
                                e.customH = (int)v;
                            });
                        }, 2}});
            p.Toggle(L"Keep aspect", ed_.keepAspect, [this](bool on) { Change(L"Keep aspect", [on](Edits& e) { e.keepAspect = on; }); });
        }
        int ow, oh;
        OutputSize(Geo(), ed_, ow, oh);
        p.Label(Format(L"Output %d × %d", ow, oh), false);
        p.Section(L"Rotate & flip");
        p.Buttons({{ui::Icon::RotateLeft, L"", [this] { Rotate(-90); }, false, true, L"Rotate left"},
                   {ui::Icon::Rotate, L"", [this] { Rotate(90); }, false, true, L"Rotate right"},
                   {0, L"180°", [this] { Rotate(180); }, false, true, L"Rotate 180°"}});
        p.Buttons({{0, L"↔  Flip", [this] { Change(L"Flip horizontal", [](Edits& e) { e.flipH = !e.flipH; }); }, ed_.flipH, true, L"Flip horizontal"},
                   {0, L"↕  Flip", [this] { Change(L"Flip vertical", [](Edits& e) { e.flipV = !e.flipV; }); }, ed_.flipV, true, L"Flip vertical"}});
        if (src_.seq) {
            p.Section(L"Sequence");
            static const double rates[] = {23.976, 24, 25, 29.97, 30, 50, 60};
            std::vector<std::wstring> ro2;
            int sel = 1;
            for (int i = 0; i < 7; ++i) { ro2.push_back(Fmt(rates[i], rates[i] == std::floor(rates[i]) ? 0 : 3) + L" fps"); if (std::fabs(rates[i] - Fps()) < 0.01) sel = i; }
            p.Dropdown(L"Frame rate", ro2, sel, [this](int i) { SetSeqFps(rates[i]); });
        }
    }

    void SetSeqFps(double fps) {
        double old = Fps();
        if (std::fabs(fps - old) < 1e-6) return;
        double t = CurTime() * old / fps;
        Change(L"Frame rate", [this, fps, old](Edits& e) {
            for (auto& s : e.clips) { s.in = s.in * old / fps; s.out = s.out * old / fps; }
            e.fps = fps;
        });
        src_.fps = fps;
        src_.duration = src_.seqFiles.size() / fps;
        viewStart_ = 0; viewDur_ = src_.duration;
        LoadPlayer(t);
        Applied();
    }

    void PanelFades(Panel& p) {
        p.Section(L"Fades");
        p.Slider(L"Fade in", 0, 5, (float)ed_.fadeIn, [](float v) { return v <= 0 ? std::wstring(L"Off") : Fmt(v, 1) + L" s"; },
                 [this](float v, bool) { double f = std::round(v * 10) / 10; Change(L"Fade in", [f](Edits& e) { e.fadeIn = f; }, L"fadein"); },
                 0.1f, 0.f);
        p.Slider(L"Fade out", 0, 5, (float)ed_.fadeOut, [](float v) { return v <= 0 ? std::wstring(L"Off") : Fmt(v, 1) + L" s"; },
                 [this](float v, bool) { double f = std::round(v * 10) / 10; Change(L"Fade out", [f](Edits& e) { e.fadeOut = f; }, L"fadeout"); },
                 0.1f, 0.f);
    }

    void PanelAudio(Panel& p) {
        if (probed_ && !AnyAudio() && !ed_.tr.HasAudible()) { p.Label(L"This file has no audio of its own."); PanelVoice(p); return; }
        if (IsAudioFile()) {
            if (voPhase_) { PanelVoice(p); return; }
            p.Segmented(L"Waveform", {{0, L"Mix", L"Main track and output levels"},
                                       {0, L"Effects", L"Noise and silence on the main track"},
                                       {0, L"Bleep", L"Cover part of the main track"},
                                       {0, L"Record", L"Voice-over and music ducking"}},
                        int(audioPage_), [this](int v) {
                            StopListening();
                            audioPage_ = SoundPage(v);
                            RebuildPanel(); Invalidate();
                        });
            if (audioPage_ == SoundPage::Record) { PanelVoice(p); return; }
            if (BleepPage()) { BleepControls(p); ListenPanel(p); return; }
            if (audioPage_ == SoundPage::Effects) {
                p.Label(L"Applies to the main track. Added audio layers keep their own sound.");
                CleanPanel(p);
                SilencePanel(p);
                ListenPanel(p);
                return;
            }
            if (SelItem()) p.Buttons({{0, L"Selected layer settings", [this] { ShowLayerTarget(); }}});
            else if (SelClip()) p.Buttons({{0, L"Selected clip settings", [this] { SetTool(kClip); }}});
        }
        p.Section(L"Main track levels");
        p.Toggle(L"Mute", ed_.mute, [this](bool on) { Change(on ? L"Mute" : L"Unmute", [on](Edits& e) { e.mute = on; }); });
        if (ed_.mute) p.Label(ed_.tr.HasAudible() ? L"Main audio muted. Other tracks still play." : L"The audio track is removed from the export.");
        p.Slider(L"Volume", -30, 20, (float)ed_.volumeDb, [](float v) { return v == 0 ? std::wstring(L"0 dB") : (v > 0 ? L"+" : L"") + Fmt(v, 1) + L" dB"; },
                 [this](float v, bool) { double d = std::round(v * 2) / 2; Change(L"Volume", [d](Edits& e) { e.volumeDb = d; }, L"volume"); },
                 0.5f, 0.f);
        PanelAudioW1(p);
        if (!IsAudioFile()) {
            PanelVoice(p);
            p.Section(L"Extract");
            p.Buttons({{ui::Icon::Music, L"Extract audio…", [this] { AskExtractAudio(); }, false, probed_ && src_.hasAudio,
                        L"Save the audio as its own file (lossless when possible)"}});
        }
    }

    void PanelVoice(Panel& p) {
        if (!probed_ || failed_) return;
        p.Section(voPhase_ == 2 ? L"Recording voice-over" : voPhase_ ? L"Counting in" : L"Voice-over");
        p.Label(L"Input · " + (voPhase_ && !voInput_.empty() ? voInput_ : std::wstring(L"Windows default microphone")), false);
        if (!voError_.empty()) p.Label(L"Recording problem · " + voError_ + L". Check your input in Windows Sound settings and try again.");
        p.Buttons({{voPhase_ ? (wchar_t)0xE71A : (wchar_t)0xE720, voPhase_ ? RecordAction() : L"Record at the playhead", [this] { ToggleVoiceOver(); }, true, true,
                    L"Record from the microphone while the timeline plays (" + keys::First(L"edit.voiceover") + L")"}});
        if (voPhase_) {
            if (voPhase_ == 2) p.Buttons({{0, L"Discard take", [this] { StopVoiceOver(false); }}});
            p.Label(voPhase_ == 2 ? L"Preview muted. Watch the input meter. Stop to add the take to an audio track." :
                                     L"Check the input meter. Recording starts after the countdown.");
            return;
        }
        p.Toggle(L"Count-in 3-2-1", voCountIn_, [this](bool on) { voCountIn_ = on; CfgSetInt(L"edit.av.vo_countin", on ? 1 : 0); });
        p.Label(L"Pluto mutes playback during recording and saves the take in the edits folder.");
        bool music = false, ducked = false;
        for (auto& it : ed_.tr.items) if (it.kind == ItemKind::Audio && !it.voice) { music = true; ducked |= it.duck; }
        p.Section(L"Auto ducking");
        p.Toggle(L"Lower music under speech", ducked, [this](bool) { ToggleDucking(); });
        if (ducked)
            p.Slider(L"Lower by", -30, -3, (float)ed_.duckDb, [](float v) { return Fmt(v, 0) + L" dB"; },
                     [this](float v, bool) { double d = std::round(v); Change(L"Ducking amount", [d](Edits& e) { e.duckDb = d; }, L"duck"); }, 1.f, -12.f);
        p.Label(music ? L"Music on the audio tracks goes down while the clips' sound, a voice-over or detached sound speaks (" + keys::First(L"edit.ducking") + L")."
                      : L"Add music on an audio track (Tracks) - ducking lowers it while someone speaks.");
    }

    // ================================================================================== status
    std::wstring StatusText() override {
        if (!probed_) return {};
        std::wstring s;
        if (ed_.multi && AnyVideo()) {
            s = Format(L"%zu clips · ", ed_.clips.size()) + SeqFormatText();
            int ow, oh;
            OutputSize(Geo(), ed_, ow, oh);
            if (ow != Geo().width || oh != Geo().height) s += Format(L" → %d × %d", ow, oh);
        } else if (src_.hasVideo) {
            s = (src_.seq ? std::to_wstring(src_.seqFiles.size()) + L" frames · " : ShortCodec(src_.vcodec) + L" · ") +
                Format(L"%d × %d · ", src_.width, src_.height) + Fmt(Fps(), std::fabs(Fps() - std::round(Fps())) < 0.01 ? 0 : 3) + L" fps";
            int ow, oh;
            OutputSize(Geo(), ed_, ow, oh);
            int rw, rh;
            RotatedSize(Geo(), ed_, rw, rh);
            if (ow != src_.width || oh != src_.height) s += Format(L" → %d × %d", ow, oh);
        } else if (src_.hasAudio) s = ShortCodec(src_.acodec) + Format(L" · %d Hz", src_.srate);
        if (ed_.multi && selClip_) {
            const int index = ed_.ClipIndex(selClip_);
            if (index >= 0) s = Format(L"Clip %d of %zu · ", index + 1, ed_.clips.size()) + s;
        }
        if (IsAudioFile() && (RangeOk() || SoundSource())) {
            if (RangeOk()) s = (loopRange_ ? L"Loop " : L"Range ") + TimeText(rangeA_) + L" – " + TimeText(rangeB_);
            else s += src_.channels == 1 ? L" · Mono" : src_.channels == 2 ? L" · Stereo" : Format(L" · %d channels", src_.channels);
        }
        if (ed_.speed != 1) s += L" · " + Fmt(ed_.speed, 2) + L"×";
        return s;
    }

    // ================================================================================== misc
    void OnDeviceLost() override {
        for (auto& effect : lookFx_) effect.Reset();
        softenFx_.Reset(); sharpenFx_.Reset(); blur_.Reset();
        for (auto& m : media_) { m.bmp.clear(); m.revUp = ~0ull; }
        ovBmp_.clear(); frame_.Reset(); frameSerial_ = 0;
        thumbBmp_.clear(); thumbRevUp_ = ~0ull;
        player_.Redraw();
    }

    void OnClose() override {
        ReadyToDestroy();
        for (auto& t : threads_) if (t.joinable()) t.join();
        // Destroyed without the wait of a normal close: give the cancelled transition a moment to remove its files.
        for (int i = 0; i < 100 && !joins_.Idle(); ++i) Sleep(20);
        threads_.clear();
        for (auto& [src, t] : sampleReaders_) if (t.joinable()) t.join();
        sampleReaders_.clear();
        StopClipB();
        StopTracks();
        player_.Shutdown();
        StopClips();
        if (Hwnd()) { KillTimer(Hwnd(), kReleaseTimer); Timers().erase(Hwnd()); }
        releaseEv_.reset();
        mediaWork_.clear();
        frame_.Reset();
        thumbBmp_.clear();
        sh_ = std::make_shared<Shared>();
        waveTl_ = {}; waveBig_ = {};
        if (!seqList_.empty()) DeleteFileW(seqList_.c_str());
        DeleteStems();
        StopClips();   // again: proxies a worker finished after the first call
        srcs_.resize(1);
    }

    D2D1_RECT_F TestArea() override { return testTl_ ? tl_ : preview_; }

    std::wstring TestCommand(const std::wstring& cmdLine) override {
        std::wstring cmd = cmdLine, arg;
        size_t sp = cmd.find_first_of(L" =");
        if (sp != std::wstring::npos) { arg = cmd.substr(sp + 1); cmd = cmd.substr(0, sp); }
        auto num = [&](size_t i) {
            std::vector<double> v;
            const wchar_t* q = arg.c_str();
            while (*q) { wchar_t* e = nullptr; double d = wcstod(q, &e); if (e == q) { ++q; continue; } v.push_back(d); q = e; }
            return i < v.size() ? v[i] : NAN;
        };
        if (std::wstring r; DraftTestCommand(cmd, arg, num, r)) return r;
        if (cmd == L"compare_look") { compareLook_ = num(0) != 0; Invalidate(); return L"compare"; }
        if (cmd == L"leave_gap") { LeaveGap(); return L"gap"; }
        if (cmd == L"selection") return Format(L"selected item %d main %d segment %d", selId_, selClip_, selSeg_);
        if (cmd == L"select_row") { SelectAdjacentRow(num(0) < 0 ? -1 : 1); return Format(L"selected row item %d main %d", selId_, selClip_); }
        if (cmd == L"clip_copy" || cmd == L"clip_cut") return CopySelection(cmd == L"clip_cut") ? L"copied" : L"FAIL copy";
        if (cmd == L"clip_paste" || cmd == L"clip_replace") { PasteMedia(false, cmd == L"clip_replace"); return L"pasted"; }
        if (cmd == L"layer_dup") { DuplicateClip(); return L"duplicated"; }
        if (cmd == L"lock_row") { LockRow(TrackByName(arg)); return L"lock toggled"; }
        if (cmd == L"select_together") { selectedItems_ = {(int)num(0), (int)num(1)}; selId_ = (int)num(0); return L"group selected"; }
        if (cmd == L"shorten") { ShortenProject(num(0), (int)num(1)); return Format(L"end %.6f range %.6f %.6f", Dur(), rangeA_, rangeB_); }
        if (cmd == L"duration") {
            double seconds = num(0);
            if (seconds < 0 || seconds > 86400 || !std::isfinite(seconds)) return L"FAIL invalid duration";
            SetEnd(seconds);
            return Format(L"duration %.6f", Dur());
        }
        if (cmd == L"motion") return Format(L"animated=%d seq=%d count=%zu first=%d duration=%.3f fresh=%d gap=",
            int(animation_.animated), int(src_.seq), src_.seq ? src_.seqFiles.size() : size_t(animation_.frames),
            firstSequenceFrame_, src_.duration, int(NewCopyOnly())) + src_.firstGap;
        if (cmd == L"mark_range") {
            rangeA_ = num(0); rangeB_ = num(1); loopRange_ = num(2) == 1;
            if (!RangeOk()) { ClearRange(); return L"FAIL invalid range"; }
            RebuildPanel(); Invalidate();
            return Format(L"range %.3f %.3f", rangeA_, rangeB_);
        }
        if (cmd == L"export_range") { ExportRange(arg); return L"export range"; }
        if (cmd == L"retry_export") { RetryExport(); return L"retry export"; }
        if (cmd == L"output_report") return history_.lastExport_.Summary() + L" " + history_.lastExport_.error;
        if (cmd == L"export_info") return ExportInfo();
        if (cmd == L"precise") { Change(L"Precise cuts", [&](Edits& e) { e.precise = arg == L"1"; }); return L"precise " + arg; }
        if (cmd == L"export_quick") { XQuick(_wtoi(arg.c_str())); return ExportInfo(); }
        if (cmd == L"hold_end") { FreezeFrame(5, true); return L"hold end"; }
        if (cmd == L"row_height") { preferredRow_ = std::clamp(float(num(0)), 24.f, 88.f); Layout(CanvasSize()); Invalidate(); return L"row height"; }
        if (cmd == L"cinema") { ToggleCinema(); return cinema_ ? L"fullscreen" : L"window"; }
        if (cmd == L"slow_seeks") { for (int i = 0; i < 6; ++i) SeekTook(400); return LightState(); }
        if (cmd == L"light") { if (!arg.empty()) SetLightMode((int)num(0)); return LightState(); }
        if (cmd == L"seek_times") {   // how long the seeks since the last question took
            auto v = std::exchange(seekTimes_, {});
            std::sort(v.begin(), v.end());
            if (v.empty()) return L"seeks 0";
            return Format(L"seeks %zu median %.0f p95 %.0f longest %.0f", v.size(), v[v.size() / 2], v[v.size() * 95 / 100], v.back());
        }
        if (cmd == L"cache") return ResourceSummary();
        if (cmd == L"pressure") {
            testPressure_ = std::clamp((int)num(0), 0, 2);
            checkMemoryAt_ = 0; UpdateResources(); Invalidate();
            return ResourceSummary();
        }
        if (cmd == L"quality") { SetPreviewQuality((int)num(0)); return Format(L"quality %d", previewQuality_); }
        if (cmd == L"window_px" && TestMode()) {
            SetWindowPos(Hwnd(), nullptr, 0, 0, std::clamp((int)num(0), 720, 3840), std::clamp((int)num(1), 480, 2160),
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            return Format(L"scale %.2f", Scale());
        }
        if (cmd == L"sound") return SoundInfo();
        if (cmd == L"sound_drag" || cmd == L"sound_cancel" || cmd == L"sound_select") {
            if (!SoundSource() || !std::isfinite(num(0)) || !std::isfinite(num(1))) return L"FAIL waveform unavailable";
            float y = (soundRect_.top + soundRect_.bottom) / 2;
            CanvasMouse(WM_LBUTTONDOWN, {SoundX(num(0)), y}, MK_LBUTTON | (cmd == L"sound_select" ? MK_SHIFT : 0));
            CanvasMouse(WM_MOUSEMOVE, {SoundX(num(1)), y}, MK_LBUTTON);
            if (cmd == L"sound_cancel") CancelCanvasGesture();
            else CanvasMouse(WM_LBUTTONUP, {SoundX(num(1)), y}, 0);
            return SoundInfo();
        }
        if (cmd == L"target") return L"target [" + SelectionCaption() + L"]";
        if (cmd == L"workspace") return Format(L"view %.3f %.3f row %.0f height %.0f endX %.4f rulerY %.4f", viewStart_, viewDur_, rowH_, tl_.bottom - tl_.top, TimeToX(Dur()) / tl_.right, (ruler_.bottom - 9 - tl_.top) / (tl_.bottom - tl_.top));
        if (cmd == L"ends") return Format(L"main %.6f content %.6f minimum %.6f end %.6f output %.6f",
            ed_.MainEnd(), ed_.ContentEnd(), ed_.minEnd, Dur(), OutputDuration(ed_, false, {}));
        if (cmd == L"layer_delay") { feeder_.TestDelay((int)num(0)); feeder_.Clear(); ovBmp_.clear(); return L"delay set"; }
        if (cmd == L"layers") return Format(L"timeline %.6f", CurTime()) + layerState_;
        if (cmd == L"seek" || cmd == L"reload_seek") {
            // Force both operations into one UI turn to exercise the load/seek race.
            if (cmd == L"reload_seek") LoadPlayer(0);
            testSeekTime_ = num(0); testHeadMs_ = testLayerMs_ = -1;
            testSeekAt_ = NowMs();
            SeekTo(testSeekTime_, true);
            return Format(L"seek %.3f", testSeekTime_);
        }
        if (cmd == L"timing") return Format(L"timing %.6f head=%.2f layers=%.2f", testSeekTime_, testHeadMs_, testLayerMs_);
        if (cmd == L"select") { selSeg_ = (int)num(0); RebuildPanel(); Invalidate(); return Format(L"selected %d", selSeg_); }
        if (cmd == L"trim") {
            int i = (int)num(0);
            double a = num(1), b = num(2);
            if (i < 0 || i >= (int)ed_.clips.size()) return L"FAIL no segment";
            Change(L"Trim", [i, a, b](Edits& e) { e.clips[i].in = a; e.clips[i].out = b; });
            return L"trimmed";
        }
        if (cmd == L"crop") {
            D2D1_RECT_F c{(float)num(0), (float)num(1), (float)num(2), (float)num(3)};
            Change(L"Crop", [c](Edits& e) { if (e.aspect == 0) e.aspect = 1; e.crop = c; });
            return L"cropped";
        }
        if (cmd == L"play") { if (player_.St().paused) TogglePlay(); return L"playing"; }
        if (cmd == L"pause") { player_.SetPause(true); return L"paused"; }
        if (cmd == L"extract_frame") { ExtractFrame(arg); return L"extracting frame to " + arg; }
        if (cmd == L"extract_audio") { ExtractAudio(arg); return L"extracting audio to " + arg; }
        if (cmd == L"actions") {
            std::wstring s;
            for (auto op : {Intent::Add, Intent::Split, Intent::Delete}) {
                auto c = CommandFor(op);
                const auto& b = op == Intent::Add ? mediaB_ : op == Intent::Split ? splitB_ : removeB_;
                s += std::wstring(c.label) + (Unavailable(op) ? L" off " : L" on ") + keys::First(c.action)
                   + (b.rect.right ? L" visible | " : L" overflow | ");
            }
            return s;
        }
        if (cmd == L"toolbar") {
            if (!IsAudioFile()) {
                const auto size = CanvasSize();
                if (std::abs(tl_.right - size.width) > 0.1f || tl_.left != 0 ||
                    preview_.bottom != tl_.top || ruler_.right != size.width - kPad ||
                    ruler_.left != kPad + (ed_.tr.tracks.empty() ? 0.f : kHdrW) ||
                    allTracks_.bottom - allTracks_.top < 47.9f)
                    return L"FAIL docked timeline bounds";
                for (float x : {ruler_.left, (ruler_.left + ruler_.right) * .5f, ruler_.right})
                    if (std::abs(TimeToX(XToTime(x)) - x) > .5f) return L"FAIL timeline hit test";
            }
            float last = clockRect_.right;
            std::vector<const ui::Button*> order = {&mediaB_, &recordB_, &addTrackB_, &snapB_, &moreB_, &outputB_};
            if (IsAudioFile()) {
                if (tl_.top != 0 || wave_.bottom <= wave_.top || (SoundSource() &&
                    (soundRect_.left != ruler_.left || soundRect_.right != ruler_.right || soundRect_.top != wave_.top)))
                    return L"FAIL waveform bounds";
                float edge = 0;
                for (auto b : {&inB_, &outB_, &splitB_, &removeB_, &markB_, &loopB_, &focusB_, &fitB_}) {
                    if (!b->rect.right) continue;
                    if (b->rect.left < edge || b->rect.right > tl_.right || b->rect.top < playB_.rect.bottom ||
                        b->rect.bottom > ruler_.top) return L"FAIL audio command bounds";
                    edge = b->rect.right;
                }
                if (!splitB_.rect.right || !recordB_.rect.right) return L"FAIL missing audio controls";
            }
            if (!IsAudioFile()) {
                order = {&inB_, &outB_, &splitB_, &mediaB_, &removeB_, &addTrackB_, &endB_, &snapB_, &moreB_};
                for (auto b : {&inB_, &outB_, &splitB_, &mediaB_, &endB_, &snapB_, &moreB_})
                    if (b->rect.right <= b->rect.left) return L"FAIL missing timeline tool";
            }
            for (auto b : order) {
                if (!b->rect.right) continue;
                if (b->rect.left < last || b->rect.right > tl_.right) return L"FAIL toolbar bounds";
                last = b->rect.right;
            }
            return std::wstring(moreB_.enabled ? L"PASS toolbar " : L"FAIL missing overflow ") + outputLength_ + L" " + outputMode_
                 + Format(L" snap=%d more=%.1f", int(snapOn_), moreB_.rect.left);
        }
        if (cmd == L"info" || cmd == L"expect:info") return Info();
        if (cmd == L"export") return ExportTestCommand(arg);
        if (cmd == L"format") { X().fmt = _wtoi(arg.c_str()); if (const ExportFormat* ff = FindFormat(X().fmt)) X().group = (int)ff->group; RebuildPanel(); Invalidate(); return L"format " + arg; }
        if (cmd == L"adv") { X().more = arg == L"1"; RebuildPanel(); return L"adv"; }
        { std::wstring r = TracksTestCommand(cmd, arg, num); if (!r.empty()) return r; }
        { std::wstring r = ClipsTestCommand(cmd, arg, num); if (!r.empty()) return r; }
        { std::wstring r = ClipBTestCommand(cmd, arg, num); if (!r.empty()) return r; }
        { std::wstring r = TextTestCommand(cmd, arg, num); if (!r.empty()) return r; }
        { std::wstring r = JoinTestCommand(cmd, num); if (!r.empty()) return r; }
        { std::wstring r = AudioTestCommand(cmd, arg, num); if (!r.empty()) return r; }
        if (cmd.rfind(L"expect:", 0) == 0 || cmd == L"segments" || cmd == L"out") {
            // expect:segments=2 / expect:out=3.0 / expect:lossless=1
            std::wstring k = cmd.rfind(L"expect:", 0) == 0 ? cmd.substr(7) : cmd;
            if (k == L"segments") return (int)ed_.clips.size() == (int)num(0) ? L"PASS segments " + std::to_wstring(ed_.clips.size()) : L"FAIL segments " + std::to_wstring(ed_.clips.size());
            if (k == L"out") {
                Target st = SaveTarget();
                CopyInfo ci = CopyStatus(srcs_, ed_, st);
                double o = MarkedOutputDuration(ci, st);
                return std::fabs(o - num(0)) < 0.06 ? L"PASS out " + Fmt(o, 3) : L"FAIL out " + Fmt(o, 3);
            }
            if (k == L"lossless") {
                bool l = CopyStatus(srcs_, ed_, SaveTarget()).lossless;
                return l == (num(0) != 0) ? L"PASS lossless " + std::to_wstring(l) : L"FAIL lossless " + std::to_wstring(l);
            }
            if (k == L"items") return (int)ed_.tr.items.size() == (int)num(0) ? L"PASS items " + std::to_wstring(ed_.tr.items.size()) : L"FAIL items " + std::to_wstring(ed_.tr.items.size());
            if (k == L"tracks") return (int)ed_.tr.tracks.size() == (int)num(0) ? L"PASS tracks " + std::to_wstring(ed_.tr.tracks.size()) : L"FAIL tracks " + std::to_wstring(ed_.tr.tracks.size());
            if (k == L"ready") return probed_ && firstFrame_.load() ? L"PASS ready" : Format(L"FAIL ready probed=%d frame=%d", probed_, firstFrame_.load());
        }
        return L"unknown command " + cmdLine;
    }

    std::wstring Info() {
        std::wstring s = Format(L"probed=%d dur=%.3f fps=%.3f v=%S %dx%d a=%S segs=", probed_, Dur(), Fps(), src_.vcodec.c_str(),
                                src_.width, src_.height, src_.acodec.c_str());
        for (auto& g : ed_.clips) s += Format(L"[%.3f-%.3f]", g.in, g.out);
        int ow, oh;
        OutputSize(Geo(), ed_, ow, oh);
        std::lock_guard<std::mutex> l(sh_->mx);
        int thumbs = 0;
        for (auto& t : sh_->thumbs) if (!t.empty()) ++thumbs;
        s += Format(L" out=%dx%d speed=%.2f mute=%d thumbs=%d/%d peaks=%zu kf=%zu gpu=%S render=%.1fms t=%.3f", ow, oh, ed_.speed, ed_.mute,
                    thumbs, sh_->n, sh_->peaks.size(), sh_->kf.size(), Gpu().vendor.c_str(), player_.LastRenderMs(), CurTime());
        s += Format(L" tracks=%zu items=%zu stem=%d markers=%zu sel=%d", ed_.tr.tracks.size(), ed_.tr.items.size(), stemActive_, ed_.markers.size(), selId_);
        for (auto& it : ed_.tr.items) s += Format(L" [#%d %s k%d %.2f+%.2f in %.2f m%d]", it.id, ed_.tr.tracks[it.track].name.c_str(), (int)it.kind, it.start, it.dur, it.in, it.mode);
        if (ed_.multi) s += L" | " + ClipsText();
        return s;
    }

#include "edit/edit_av_resources_ui.h"
#include "edit/edit_av_light_ui.h"
#include "edit/edit_av_workspace_ui.h"
#include "edit/edit_av_selection_ui.h"
#include "edit/edit_av_tracks_ui.h"
#include "edit/edit_av_clips_ui.h"
#include "edit/edit_av_clip_ui.h"
#include "edit/edit_av_draft_ui.h"
#include "edit/edit_av_text_ui.h"
#include "edit/edit_av_transition_ui.h"
#include "edit/edit_av_export_ui.h"
#include "edit/edit_av_clean_ui.h"
#include "edit/edit_av_audio_ui.h"
};

// ================================================================================================ registration
bool MatchVideo(const FileInfo& f) { return f.content != FileInfo::Content::Text && !f.isDir && (InList(f.ext, kVideoExts) || f.ext == L"plutoedit"); }
bool MatchAudio(const FileInfo& f) { return !f.isDir && InList(f.ext, kAudioExts); }

// A draft opens on the video it was made from; if that moved away, the user points to it once.
bool OpenVideo(const EditorContext& c) {
    if (ExtOf(c.path) != L"plutoedit") return Launch(std::make_unique<AvEditor>(), c);
    EditorContext x = c;
    x.draft = c.path;
    std::string text;
    ProjectFile pf;
    ui::DialogOptions d;
    d.owner = c.owner;
    d.icon = ui::DialogIcon::Warning;
    d.title = L"Can't open this draft";
    d.buttons = {L"OK"};
    d.cancel = 0;
    if (DWORD e = ReadDraftFile(c.path, text)) d.body = NameOf(c.path) + L": " + SysErrorText(e);
    else if (auto r = ReadProject(text, pf); r != ProjectRead::Ok) d.body = ReadProblem(r, NameOf(c.path));
    else {
        x.path = FindMedia(DirOf(c.path), pf.src[0].s.path, pf.src[0].rel);
        if (x.path.empty()) {
            const std::wstring& was = pf.src[0].s.path;
            Log(L"edit.av: the draft's video is missing: %s", was.c_str());
            if (TestMode()) return false;
            d.title = L"Where is " + NameOf(was) + L"?";
            d.body = L"The draft was made from this video, which is no longer in " + DirOf(was) + L". Choose it in its new place.";
            d.buttons = {L"&Find file…", L"Cancel"};
            d.cancel = 1;
            std::wstring same = L"*." + ExtOf(was);
            if (ui::ShowDialog(d) != 0 || !PickMediaFile(c.owner, L"Find " + NameOf(was), DirOf(c.path), NameOf(was), {{same, same}, {L"All files", L"*.*"}}, x.path)) return false;
        }
        return Launch(std::make_unique<AvEditor>(), x);
    }
    Log(L"edit.av: draft not opened: %s", d.body.c_str());
    if (!TestMode()) ui::ShowDialog(d);
    return false;
}

} // namespace glimpse::edit

namespace glimpse {
// Declared in edit_register.cpp.
void RegisterAvEditors() {
    using namespace edit;
    RegisterEditor({L"edit.video", L"Video", L"mp4 m4v mov qt mkv mk3d webm avi wmv asf flv f4v mpg mpeg mpe m1v m2v m2ts m2t mts tsv vob 3gp 3g2 mxf ogv ogm dv "
                    L"divx xvid rm rmvb y4m nut ivf hevc h264 264 265 vc1 mod tod mjpeg mjpg av1 obu bik ts gseq plutoedit",
                    L"Trim, in / out points, split and delete cuts (lossless stream copy when possible), crop with aspect presets, "
                    L"resize (4K-480p / custom), rotate, flip, speed 0.25-4×, mute, volume, fades, frame as PNG, extract audio; "
                    L"save as MP4 (H.264 / H.265), MOV (ProRes), MKV, WebM, GIF, MP3, WAV, AAC, FLAC, OGG with GPU encoders; "
                    L"image sequences export as video; several clips with transitions, per-clip speed / reverse / freeze frame / look / "
                    L"zoom and pan, titles and subtitles, voice-over, auto ducking, markers, project shapes and export presets; "
                    L"ProRes / DNxHR / remux / constant frame rate presets, loudness targets (two-pass), bleeps, mono / stereo / swap, "
                    L"split into parts, metadata removal or new tags",
                    MatchVideo, OpenVideo});
    RegisterEditor({L"edit.audio", L"Audio", L"mp3 wav wave flac ogg oga opus m4a m4b m4r aac aiff aif aifc wma alac ape wv mka ac3 eac3 dts caf au snd tta "
                    L"dsf dff amr mpc spx mp2 mpa weba ra w64 rf64 thd mlp",
                    L"Trim, in / out points, split and delete cuts (lossless when possible), speed (pitch-corrected), volume, fades, "
                    L"loudness targets (-14 / -16 / -23 LUFS, two-pass), bleeps, mono / stereo / swap, silence at the ends, split into parts, "
                    L"tags; save as MP3, WAV (24-bit), AAC / M4A, FLAC, OGG or a waveform video",
                    MatchAudio, [](const EditorContext& c) { return Launch(std::make_unique<AvEditor>(), c); }});
}
} // namespace glimpse
