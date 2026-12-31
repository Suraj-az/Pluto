// Pluto - Quick Edit video & audio editor (module "edit"): internal declarations.
//
//   edit_av.cpp         the editor window (timeline, crop overlay, panel, keys, save, tests) + registration
//   edit_av_player.cpp  libmpv playback rendered through mpv's software render API into a buffer that the
//                       canvas draws with Direct2D (so the crop rectangle / chrome draw on top and PNG snapshots
//                       include the frame). Own mpv core per editor, destroyed on close.
//   edit_av_ffmpeg.cpp  ffmpeg / ffprobe child processes (Job object, BELOW_NORMAL, CREATE_NO_WINDOW), probing,
//                       filmstrip + waveform extraction, GPU encoder probe and the export command builder.
//
//   edit_av_clips_ui.h  the multi-clip timeline (V1 clip blocks, add / insert / reorder / trim / transitions, EDL preview)
//   edit_av_seq.cpp     the multi-clip model helpers, the EDL for mpv and the multi-clip export graph
//
// Time model. The edit is a list of CLIPS (Edits::clips): each one is a range [in, out) of a SOURCE (an index into
// the editor's source list; source 0 = the opened file). Two ways to look at them:
//   - single-file mode (Edits::multi == false, the editor as it always was): every clip is from source 0, the list is
//     sorted by `in` and non-overlapping. The timeline axis is SOURCE seconds of the opened file; cuts are the gaps
//     between clips, the in point is the first clip's in and the out point the last one's out. mpv plays the file.
//   - sequence mode (Edits::multi == true, switched on by adding / duplicating / reordering a clip): the clips play one
//     after another without gaps. The axis is SEQUENCE seconds (output time before the global speed); a clip starts at
//     the sum of the lengths before it. mpv plays an EDL (edl://) of the clips. Extra track items are on the same axis.
// Speed (global) divides the output duration; fades are on the output timeline.
#pragma once
#include "edit/edit_shell.h"
#include "edit/edit_save.h"
#include "edit/edit_outputs.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace glimpse::edit::av {

// ------------------------------------------------------------------------------------------------ source
struct Source {
    std::wstring path;                 // the file (for an image sequence: the .gseq)
    std::wstring ext;                  // lower case, no dot
    bool seq = false;                  // .gseq image sequence
    std::vector<std::wstring> seqFiles;
    double seqFps = 24;
    std::wstring seqPattern;           // "C:\shots\shot_%04d.png" when the numbers are contiguous
    long long seqFirst = 0;
    std::wstring firstGap;             // first missing numbered frame/range in a sequence list
    int audioStreams = 0, videoStreams = 0;
    bool wideGamut = false;            // BT.2020 / P3 colours: the player converts them for the screen
    bool hdrTransfer = false, ratesDiffer = false, alphaFormat = false, timecode = false;
    double duration = 0;
    bool hasVideo = false, hasAudio = false, hasSubs = false;
    std::string vcodec, vprofile, pixfmt, acodec, format;
    int width = 0, height = 0;         // display size (container rotation applied)
    int rotation = 0;                  // container display rotation, degrees
    int bits = 8, abits = 16;
    double fps = 0;
    double start = 0;                  // the file's own first time stamp: ffmpeg's -ss counts from it, packets and concat lists don't
    double vLate = 0, aLate = 0;       // the picture / the sound begins this much after the file does
    bool anamorphic = false;           // stored with other than square pixels: width x height is the size it is shown at
    bool cover = false;                // a cover picture (music)
    int chapters = 0;
    int srate = 0, channels = 0;
    bool intraOnly = false;            // every frame is a keyframe (ProRes, DNxHD, MJPEG, PNG ...)
    bool image = false;                // a still picture: endless, a clip of it lasts as long as you make it
    bool Endless() const { return image; }
};
using Sources = std::vector<Source>;
struct Keyframes : std::vector<double> {   // seconds from the start of the file, ascending
    std::vector<double> dts;           // when each one is decoded (same axis, same length; empty = not known)
};
using KeyframeSets = std::vector<Keyframes>;             // per source (index = source index)

std::wstring FfmpegExe();               // next to Pluto.exe ("" if missing)
std::wstring FfprobeExe();
bool ProbeSource(Source& s, std::wstring& err, const std::function<bool()>& cancelled);   // blocking (worker)
bool ProbeSequenceSource(Source& s, std::wstring& err, const std::function<bool()>& cancelled, int& start);
bool ProbeKeyframes(const Source& s, Keyframes& out, const std::function<bool()>& cancelled);

// ------------------------------------------------------------------------------------------------ processes
struct ProcResult {
    bool started = false, cancelled = false;
    DWORD exitCode = ~0u;
    std::string errTail;               // last ~16 KB of stderr
    bool Ok() const { return started && !cancelled && exitCode == 0; }
};
// Runs exe with args (each one quoted for CreateProcess), no window, BELOW_NORMAL priority (urgent: normal, for what
// the user waits for right now - low priority gets no CPU at all while another app renders), in a kill-on-close
// Job object (cancel = TerminateJobObject: nothing is left behind). onOut gets stdout chunks on a reader
// thread; return false from it to stop the process. cancelled() is polled every ~30 ms.
ProcResult RunProcess(const std::wstring& exe, const std::vector<std::wstring>& args,
                      const std::function<bool(const char*, size_t)>& onOut, const std::function<bool()>& cancelled, bool urgent = false);
std::wstring ReadableError(const std::string& errTail);   // last meaningful ffmpeg error line(s): for the log
std::wstring FfmpegProblem(const ProcResult& r);          // the same for the person: a plain sentence

// ------------------------------------------------------------------------------------------------ edits
// Transition INTO a clip from the one before it. The sequence keeps its length: a transition of length L is centred on the
// joint and uses L/2 of extra material on each side (the source beyond the clip's out / before its in, or the frozen
// edge frame when the source has none) - so the preview (hard cut) and the export have the same timing.
enum TransKind { kTransNone = 0, kTransDissolve, kTransDipBlack, kTransDipWhite, kTransSlide, kTransWipe, kTransCount };
struct Transition {
    int kind = kTransNone;
    double len = 0.5;                  // seconds, 0.2 .. 2
    bool On() const { return kind != kTransNone && len > 0; }
    bool operator==(const Transition& o) const { return kind == o.kind && len == o.len; }
};
const wchar_t* TransName(int kind);    // "Cross-dissolve"
const char* TransXfade(int kind);      // ffmpeg xfade name

// Per-clip colour (2.2 part B). One definition drives the preview (Direct2D colour matrices) and the export (ffmpeg lutrgb +
// colorchannelmixer), so both show the same picture: see LookStages.
enum LookFilter { kFilterNone = 0, kFilterBW, kFilterWarm, kFilterCool, kFilterVivid, kFilterFade, kFilterVintage,
                  kFilterGreen, kFilterMagenta, kFilterShadows, kFilterHighlights, kFilterSharpen, kFilterBlur, kFilterCount };
const wchar_t* FilterName(int f);
struct Look {
    float bright = 0, contrast = 0, sat = 0, temp = 0;   // -1 .. 1
    float expo = 0;                                       // stops, -2 .. 2
    int filter = kFilterNone;
    float amount = 1;                                     // strength of the filter 0 .. 1
    // Independent controls layer over the optional legacy preset.
    float tint = 0, shadows = 0, highlights = 0, sharpen = 0, blur = 0;
    float Blur() const { return std::clamp(blur + (filter == kFilterBlur ? amount : 0.f), 0.f, 1.f); }
    float Sharpen() const { return std::clamp(sharpen + (filter == kFilterSharpen ? amount : 0.f), 0.f, 1.f); }
    bool On() const { return tint || shadows || highlights || sharpen || blur || bright != 0 || contrast != 0 || sat != 0 || temp != 0 || expo != 0 || (filter != kFilterNone && amount > 0); }
    bool operator==(const Look&) const = default;
};
// The look as three steps with a clamp after each: A per channel (gain, offset), B a 3x3 mix, C per channel again.
struct LookStage { float gain[3]{1, 1, 1}, off[3]{0, 0, 0}; bool Identity() const; };
struct LookStages { LookStage a, c; float m[3][3]{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; bool MixIdentity() const; };
LookStages ComputeLook(const Look& l);
std::wstring LookFilterChain(const Look& l);           // ffmpeg filters ("" = none), comma separated

// Zoom / pan over the clip (Ken Burns): the view at the start and at the end, as centre (fraction of the frame) and zoom
// (1 = the whole frame); linear in between, over the clip's own length.
struct KenBurns {
    bool on = false;
    float x0 = 0.5f, y0 = 0.5f, z0 = 1.f;
    float x1 = 0.5f, y1 = 0.5f, z1 = 1.25f;
    bool operator==(const KenBurns& o) const { return on == o.on && (!on || (x0 == o.x0 && y0 == o.y0 && z0 == o.z0 && x1 == o.x1 && y1 == o.y1 && z1 == o.z1)); }
    void At(double u, float& cx, float& cy, float& z) const;   // u = 0..1 over the clip
    static void Clamp(float& cx, float& cy, float z);          // keeps the view inside the frame
};

struct Clip {
    int id = 0;
    int src = 0;                       // index into the editor's sources (0 = the opened file)
    double in = 0, out = 0;            // source seconds (a picture: 0 .. its length)
    // Per-clip settings (the Clip tool).
    double speed = 1;                  // 0.25 .. 4 (sound keeps its pitch)
    double volDb = 0;
    bool mute = false;
    int fit = -1;                      // -1 = the sequence's default, 0 fit (bars), 1 fill (crop), 2 stretch
    int rot = 0;                       // 0 / 90 / 180 / 270 clockwise, before fitting into the frame
    double fadeIn = 0, fadeOut = 0;
    // Only while a part of the project is exported: seconds of this clip before / after the part. Its fades and zoom go on from there.
    double cutIn = 0, cutOut = 0;
    Transition tin;                    // from the previous clip into this one (ignored on the first clip)
    bool gap = false;                  // timed background and silence, no media reads
    bool reverse = false;              // plays backwards (picture and sound)
    Look look;
    KenBurns kb;
    double Len() const { return (out - in) / (speed > 0 ? speed : 1); }
    bool Effects() const { return gap || speed != 1 || volDb != 0 || mute || rot != 0 || fadeIn > 0 || fadeOut > 0 || reverse || look.On() || kb.on; }
    // The preview needs a rendered copy of this clip (the EDL can only play the file forwards at 1x).
    bool NeedsRender() const { return !gap && (speed != 1 || reverse); }
    bool operator==(const Clip& o) const;
};

// Picture size / rate of the sequence. 0 = from the first clip.
struct SeqFormat {
    int w = 0, h = 0;
    double fps = 0;
    int fit = 0;                       // default for clips that don't match: 0 fit, 1 fill, 2 stretch
    int bg = 0;                        // what fills the bars: 0 colour, 1 blurred copy of the clip
    uint32_t color = 0x000000;
    bool operator==(const SeqFormat& o) const { return w == o.w && h == o.h && fps == o.fps && fit == o.fit && bg == o.bg && color == o.color; }
};
constexpr int kMaxClips = 50;
constexpr size_t kMaxSources = kMaxClips + 14;   // reserved up front: references to sources stay valid

struct Aspect { const wchar_t* label; int w, h; };   // w = 0: original (no crop), w = -1: free
const std::vector<Aspect>& Aspects();
struct ResizePreset { const wchar_t* label; int shortSide; };   // 0 = original, -1 = custom
const std::vector<ResizePreset>& ResizePresets();

// ------------------------------------------------------------------------------------------------ extra tracks
// A very small multi-track layer on top of the main clip. Positions are on the same axis as the cuts (SOURCE seconds of
// the main clip); the export maps them through the kept segments (a cut removes whatever lies in it) and the speed.
enum class ItemKind { Video, Image, Audio, Text };
constexpr int kMaxExtraPerKind = 3;

// Text on a T track (titles, lower thirds, captions, subtitle lines). Drawn by DrawTextItem - the preview draws it over the
// picture, the export renders the same drawing to PNG frames and overlays them (identical in both).
enum TextStyle { kTextTitle = 0, kTextLowerThird, kTextCaption, kTextStyleCount };
enum TextPos { kPosCustom = 0, kPosTop, kPosMiddle, kPosBottom, kPosLowerLeft, kPosTopLeft, kPosCount };
struct TextLook {
    std::wstring font = L"Segoe UI";
    float size = 0.08f;                // of the frame height
    bool bold = true, italic = false;
    uint32_t color = 0xFFFFFF;
    bool box = false;                  // background box
    uint32_t boxColor = 0x000000;
    float boxAlpha = 0.6f;
    float outline = 0;                 // width, fraction of the font size (0 = none)
    uint32_t outlineColor = 0x000000;
    float shadow = 0;                  // strength of the soft shadow under the text (0 = none .. 1)
    int align = 1;                     // 0 left, 1 centre, 2 right
    int pos = kPosMiddle;              // preset; kPosCustom = tx / ty
    float tx = 0.5f, ty = 0.5f;        // anchor (centre of the block) as fractions of the frame
    bool operator==(const TextLook& o) const {
        return font == o.font && size == o.size && bold == o.bold && italic == o.italic && color == o.color && box == o.box &&
               boxColor == o.boxColor && boxAlpha == o.boxAlpha && outline == o.outline && outlineColor == o.outlineColor &&
               shadow == o.shadow && align == o.align && pos == o.pos && tx == o.tx && ty == o.ty;
    }
};
TextLook TextPreset(int style);          // the look of a style (title, lower third, caption)
const wchar_t* TextStyleName(int s);
const wchar_t* TextPosName(int p);
void TextAnchor(const TextLook& l, float& ax, float& ay);   // where the block sits (preset or custom)

// Insets as percentages of the unrotated source, then quarter turns, then
// flips in display space. Resolve once to an identical pixel grid for both renderers.
struct LayerTransform {
    int left = 0, top = 0, right = 0, bottom = 0, turns = 0;
    bool mirrorX = false, mirrorY = false;
    bool operator==(const LayerTransform&) const = default;
    void Clamp() {
        left = std::clamp(left, 0, 95); right = std::clamp(right, 0, 95 - left);
        top = std::clamp(top, 0, 95); bottom = std::clamp(bottom, 0, 95 - top);
        turns = (turns % 4 + 4) % 4;
    }
};
struct LayerPixels {
    int x, y, w, h;
    LayerTransform transform;
    int Width() const { return transform.turns % 2 ? h : w; }
    int Height() const { return transform.turns % 2 ? w : h; }
    bool operator==(const LayerPixels&) const = default;
    std::wstring Filters() const;
};

struct TrackItem {
    int id = 0;
    int track = 0;                     // index into TrackSet::tracks
    ItemKind kind = ItemKind::Video;
    std::wstring path;
    double start = 0, dur = 5;         // placement on the timeline
    double in = 0;                     // offset into the file (video / audio)
    double fileDur = 0;                // length of the file, 0 = endless (still image)
    int w = 0, h = 0;                  // picture size (video / image)
    bool srcAudio = false;             // the file has an audio stream (not part of the edit state)
    int mode = 1;                      // 0 fill, 1 fit, 2 picture in picture
    float px = 0.62f, py = 0.62f, pw = 0.34f;   // picture in picture: top-left and width, as fractions of the frame
    float opacity = 1.f;
    double volDb = 0, fadeIn = 0, fadeOut = 0;   // audio and text
    double cutIn = 0, cutOut = 0;      // only while a part of the project is exported: see Clip::cutIn
    // audio: ducking. duck = this item (music) goes down while somebody speaks; voice = it is speech itself (a voice-over,
    // a clip's detached sound) and counts like the main clips' sound.
    bool duck = false, voice = false;
    int detachedFrom = 0;              // stable V1 clip ID, never infer ownership from just a file name
    // text
    std::wstring text;
    int style = kTextTitle;
    TextLook tl;
    LayerTransform transform;
    LayerPixels Pixels() const {
        const int iw = std::clamp(w, 2, 65536), ih = std::clamp(h, 2, 65536);
        auto a = transform;
        a.Clamp();
        int x = std::min(iw - 2, iw * a.left / 100), y = std::min(ih - 2, ih * a.top / 100);
        return {x, y, std::max(2, iw - x - iw * a.right / 100), std::max(2, ih - y - ih * a.bottom / 100), a};
    }
    double End() const { return start + dur; }
    bool Visual() const { return kind != ItemKind::Audio; }
    bool IsText() const { return kind == ItemKind::Text; }
    bool operator==(const TrackItem& o) const;
};

struct Track {
    bool audio = false;
    bool text = false;                 // a T track (titles / subtitles); audio is false
    std::wstring name;                 // "V2", "A3", "T1"
    bool off = false;                  // hidden / muted (a text track: not burned into the export)
    float level = 1.f;                 // opacity (video) or volume (audio, 1 = unchanged)
    bool locked = false;
    bool Accepts(ItemKind k) const {
        if (text) return k == ItemKind::Text;
        return audio ? k == ItemKind::Audio : k == ItemKind::Video || k == ItemKind::Image;
    }
    bool operator==(const Track& o) const { return locked == o.locked && audio == o.audio && text == o.text && name == o.name && off == o.off && level == o.level; }
};

struct TrackSet {
    std::vector<Track> tracks;
    std::vector<TrackItem> items;
    int nextId = 1;
    bool Any() const { return !items.empty(); }
    bool HasVisual() const;            // something visible is drawn over the main picture (text included)
    bool HasAudible() const;           // something audible is mixed in
    bool HasText() const;              // text burned into the picture
    bool AnyDuck() const;              // an audible item lowers under speech
    int Count(bool audio) const;       // video or audio tracks (text tracks are not counted)
    int CountText() const;
    bool operator==(const TrackSet& o) const { return tracks == o.tracks && items == o.items; }
};

// A bleep: the main sound in [a, b) is replaced by a 1 kHz tone or silence. On the timeline axis (like markers).
struct Bleep {
    double a = 0, b = 0;
    bool operator==(const Bleep& o) const { return a == o.a && b == o.b; }
};
// Steady background noise: how much is taken away and what it sounds like (dB per Hz in 15 bands, see edit_av_clean.cpp).
constexpr int kNoiseBands = 15;
struct NoiseCut {
    int level = 0;                     // 0 off, 1 light, 2 medium, 3 strong
    bool rumble = false;               // cut below 80 Hz
    bool measured = false;
    double from = 0, span = 0, rms = 0;   // where it was measured (source clock) and how loud it was (dBFS)
    std::array<double, kNoiseBands> bands{};
    bool On() const { return rumble || (level > 0 && measured); }
    bool operator==(const NoiseCut&) const = default;
};
double NoiseCutDb(int level);
enum BleepSound { kBleepTone = 0, kBleepSilence = 1 };
enum ChannelOp { kChKeep = 0, kChMono, kChStereo, kChSwap };
// Loudness targets the panel offers (LUFS); the true-peak ceiling follows from the target (LoudTP).
double LoudTP(double lufs);

struct Edits {
    std::vector<Clip> clips;           // see "Time model" at the top
    // Only while a part of the project is exported (SliceSequence): the same clips with a little more at the ends, because
    // a transition reaches over the part's edge. around[0] starts aroundLead seconds before the part. Empty = not needed.
    std::vector<Clip> around;
    double aroundLead = 0;
    int nextClip = 1;
    bool multi = false;                // sequence mode
    double minEnd = 0;                 // 0 follows content. A longer user end never crops an item.
    SeqFormat seq;
    int aspect = 0;                    // index into Aspects()
    D2D1_RECT_F crop{0, 0, 1, 1};      // normalized, in the rotated / flipped frame
    int rot = 0;                       // 0, 90, 180, 270 clockwise
    bool flipH = false, flipV = false;
    int resize = 0;                    // index into ResizePresets()
    int customW = 0, customH = 0;
    bool keepAspect = true;
    double speed = 1;
    bool mute = false;                 // removes the audio track
    double volumeDb = 0;
    double fadeIn = 0, fadeOut = 0;
    bool normalize = false;
    bool precise = false;              // never stream-copy
    double fps = 0;                    // image sequences: playback / export frame rate
    TrackSet tr;                       // extra tracks (empty = exactly the single-clip editor)
    std::vector<double> markers;       // on the timeline axis, sorted
    double duckDb = -12;               // how far ducked items go down under speech
    // ---- audio
    double loudI = -16;                // loudness target when normalize is on (LUFS: -14 streaming, -16 podcast, -23 broadcast)
    int channels = kChKeep;            // ChannelOp: mono / stereo / swap left and right
    std::vector<Bleep> bleeps;         // sorted, non-overlapping, on the timeline axis
    int bleepSound = kBleepTone;
    NoiseCut clean;                    // of the main sound, before everything else
    Clip& AddClip(int src, double a, double b) { Clip c; c.id = nextClip++; c.src = src; c.in = a; c.out = b; clips.push_back(c); return clips.back(); }
    double MainEnd() const { return ClipStart(clips.size()); }
    double ContentEnd() const {
        double end = MainEnd();
        if (multi) for (const auto& item : tr.items) end = std::max(end, item.End());
        return end;
    }
    double SeqLen() const { return std::max(ContentEnd(), minEnd); }
    // Snapshot for renderers only. Never persist the automatic extension as a main-row clip.
    void ExpandEnd() {
        double len = SeqLen() - MainEnd();
        if (len > 1e-6 && !clips.empty()) {
            int source = clips.back().src;
            auto& span = AddClip(source, 0, len);
            span.gap = true;
        }
    }
    double ClipStart(size_t i) const { double d = 0; for (size_t k = 0; k < i && k < clips.size(); ++k) d += clips[k].Len(); return d; }
    int ClipAt(double t) const;        // sequence mode: V1 clip at t, -1 outside V1 (including an upper-layer tail)
    int ClipIndex(int id) const { for (size_t i = 0; i < clips.size(); ++i) if (clips[i].id == id) return (int)i; return -1; }
    bool AnyTransition() const { for (size_t i = 1; i < clips.size(); ++i) if (clips[i].tin.On()) return true; return false; }
    bool operator==(const Edits& o) const;
    bool operator!=(const Edits& o) const { return !(*this == o); }
    bool Cropped() const { return aspect != 0 && !(crop.left <= 0.0005f && crop.top <= 0.0005f && crop.right >= 0.9995f && crop.bottom >= 0.9995f); }
    bool VideoEdits() const { return Cropped() || resize != 0 || rot != 0 || flipH || flipV || speed != 1 || fadeIn > 0 || fadeOut > 0 || tr.HasVisual(); }
    bool AudioEdits() const { return speed != 1 || volumeDb != 0 || fadeIn > 0 || fadeOut > 0 || normalize || tr.HasAudible() || channels != kChKeep || !bleeps.empty() || clean.On(); }
};

struct PixRect { int x = 0, y = 0, w = 0, h = 0; };
void RotatedSize(const Source& s, const Edits& e, int& w, int& h);   // after rot (before crop)
PixRect CropPixels(const Source& s, const Edits& e);                 // in the rotated frame, even sizes
void OutputSize(const Source& s, const Edits& e, int& w, int& h);     // after crop + resize

// Keyframe snapping for stream copy: a segment starts at the keyframe at or before its start.
double SnapToKeyframe(const std::vector<double>& kf, double t);
double OutputDuration(const Edits& e, bool copyMode, const KeyframeSets& kf);

// ---- sequence mode (edit_av_seq.cpp)
// Picture size and rate of the sequence: SeqFormat when set, else the first clip with a picture (even size).
void SequenceFormat(const Sources& ss, const Edits& e, int& w, int& h, double& fps);
// The source the frame geometry (crop / rotate / resize) works on: in sequence mode a copy of source 0 with the
// sequence's size and rate, else source 0 itself.
Source GeoSource(const Sources& ss, const Edits& e);
// Frames of the sequence rate a clip lasts (the export makes every clip exactly this long).
long long ClipFrames(const Clip& c, double fps);
// Same edit with only [a, b) of the sequence (clips cut to it, items moved); used for single frames and transition previews.
// Zooms, fades and transitions that began before `a` or end after `b` go on as they were. cleanJoins: a transition that sits
// exactly on a or b is left out (parts split at the cuts start and end on a whole picture).
Edits SliceSequence(const Edits& e, double a, double b, bool cleanJoins = false);
// Writes the sequence's real size and rate into e.seq ("like the first clip" must not become the first clip of a part).
void PinFormat(const Sources& ss, Edits& e);
// The same part as an edit to go on working with ("Trim project"): the zoom keeps its views, cut fades and transitions are gone.
Edits TrimSequence(const Edits& e, double a, double b);
// The edit that gives the one frame at t (sequence seconds; a single file: source seconds).
Edits SliceFrame(const Edits& e, double t);
// Same edit with only [a, b) of the CUT-TOGETHER axis (output time before the global speed), in either mode: the parts of
// a split export. Bleeps / markers / items follow; the global fades stay (the caller drops them on inner parts).
Edits SliceTimeline(const Edits& e, double a, double b, bool cleanJoins = false);
// The bleeps as ranges on the cut-together axis of `pieces` (null = e.clips). Pieces differ from the clips only in the
// stream-copy path (ins moved back to keyframes); sequence mode without pieces is the identity.
std::vector<std::pair<double, double>> BleepSpans(const Edits& e, const std::vector<Clip>* pieces = nullptr);
// Length of the cut-together timeline (sum of the kept segments / clips, before the global speed).
double CutTotal(const Edits& e);
// mpv's edl:// URL for the clips. pathOf(src) gives the file mpv should open for a source ("" = a black placeholder).
// renderOf(clip): the rendered copy of a clip at another speed / backwards ("" = not there yet: the source plays at 1x for
// the clip's length, so the timing is right while it is being made).
// joinOf(clip): the rendered transition into that clip (JointCache); it takes the place of the two clip ends it covers.
struct EdlJoin { std::wstring file; double start = 0, before = 0, after = 0; };   // seconds before / after the join
std::string BuildEdl(const Edits& e, const Sources& ss, const std::function<std::wstring(int)>& pathOf,
                     const std::function<std::wstring(const Clip&)>& renderOf = nullptr,
                     const std::function<bool(int, EdlJoin&)>& joinOf = nullptr);
// Inputs that can be stream-copied together (same codecs, size, rate, audio layout).
bool SourcesConcatCompatible(const Source& a, const Source& b);

// ------------------------------------------------------------------------------------------------ export
struct Target {
    enum V { VNone, VKeep, VH264, VH265, VProRes, VProResHQ, VVP9, VGif,
             VAV1, VProRes4444, VWebP, VApng, VPngSeq, VJpgSeq, VPngFrame,   // these seven come from the Export panel
             VProResProxy, VDnxhrHq };                                        // editing formats
    enum A { ANone, AKeep, AAac, AMp3, APcm, APcmBe, AFlac, AVorbis, AOpus, AWma };
    std::wstring ext;                  // output extension (decides the muxer)
    V v = VNone;
    A a = ANone;
    bool remux = false;                // copy the streams when the container takes them (VKeep / AKeep), else H.264 / AAC
    bool wave = false;                 // the audio drawn as a moving waveform is the picture (audio files only)
    bool Video() const { return v != VNone; }
    bool Audio() const { return a != ANone; }
};

struct GpuInfo { bool probed = false; std::string vendor; std::wstring label; };   // vendor: nvenc / qsv / amf
GpuInfo Gpu();                          // cached result (probed = false until ProbeGpu ran)
void ProbeGpu(const std::function<bool()>& cancelled);   // blocking; once per process

struct Settings {
    int quality = 70;                  // 0..100
    bool gpu = false;
    int gifWidth = 480;                // 0 = output width
    int gifFps = 15;
    // ---- Export panel (xo = true switches the new rules on; the header Save / Save as keep the old ones)
    bool xo = false;
    int outW = 0, outH = 0;            // final picture size, 0 = as edited
    int fit = 0;                       // when the aspect differs: 0 fit (bars), 1 fill (crop), 2 stretch
    double outFps = 0;                 // 0 = original
    int targetKbps = 0;                // 0 = by quality
    int codecSpeed = 1;                // 0 faster, 1 balanced, 2 smaller file
    bool tenBit = false;
    int audioKbps = 0;                 // 0 = by quality
    bool loop = true;                  // GIF / WebP / APNG
    int gifColors = 256;
    int gifDither = 1;                 // 0 none, 1 bayer, 2 error diffusion
    double frameTime = 0;              // single frame export: source seconds of the playhead
    double fitMB = 0;                  // > 0: aim at this file size (two-pass bit rate; audio formats: the audio bit rate)
    int sampleRate = 0;                // audio sample rate, 0 = as it is
    int pcmBits = 0;                   // WAV: 16 / 24, 0 = from the source
    bool metaStrip = false;            // remove every tag (location, camera, encoder ...) and the chapters
    std::vector<std::pair<std::wstring, std::wstring>> meta;   // tags to set ("title", "Holiday"); empty values are skipped
    int waveW = 1920, waveH = 1080;    // waveform video size
    uint32_t waveColor = 0x6FA8FF;     // its colour (0xRRGGBB)
    struct Loud { bool ok = false; double I = 0, TP = 0, LRA = 0, thresh = 0, offset = 0; };
    Loud loud;                         // measured input loudness (two-pass loudnorm); RunExport measures when it's missing
    bool loudMeasure = false;          // (internal) build the measuring pass: loudnorm only prints its statistics
    bool meterOutput = false;          // null sink only, after all audio edits including final fades
    float progBase = 0, progSpan = 1;  // (internal) where RunExport's progress goes in the job's bar (split exports)
    std::wstring progPrefix;           // (internal) "Part 2 of 5 · "
    // Ducking: how much speech there is (0..1) at 100 per second on the timeline axis (source seconds in single-file mode,
    // sequence seconds in sequence mode). Computed by the editor from the waveform analysis; null = no ducking.
    std::shared_ptr<const std::vector<float>> speech;
    std::wstring duckWav;              // (RunExport) the gain curve it wrote, on the cut-together axis
    std::wstring textDir;              // (RunExport) where the text frames were rendered, "" = none
    ComPtr<IDWriteFactory> dwrite;     // text rendering (the shared factory, thread-safe)
};

struct CopyInfo {
    bool video = false, audio = false; // these streams are copied
    bool lossless = false;             // the whole export is a stream copy (instant)
    std::wstring why;                  // why it re-encodes ("crop / resize / speed")
};
CopyInfo CopyStatus(const Sources& ss, const Edits& e, const Target& t);

bool PlainRemuxSettings(const Settings& st);

struct Audition {
    double start = 0, end = 0;     // source clock or sequence clock, before master speed
    bool original = false, loop = false, silentTest = false;
};
bool AuditionAudio(const Sources& sources, const Settings& settings, bool mixed, const Edits& edits, const Audition& sample, const std::wstring& testCapture,
                   Job& job, std::wstring& err);

namespace detail {
bool DecodeSample(const std::vector<std::wstring>& args, Job& job, std::vector<char>& pcm, std::wstring& err);
bool MixSample(const Sources& sources, const Edits& edits, const Settings& settings, const Audition& sample,
               Job& job, std::vector<char>& pcm, std::wstring& err);
}

struct Plan {
    std::vector<std::wstring> args;
    std::string listText;              // concat list (UTF-8) to write to listPath first, "" = none
    std::vector<std::pair<std::wstring, std::string>> moreLists;   // more temporary lists (path, text), deleted afterwards
    double outDuration = 0;
    bool usesGpu = false;
    CopyInfo copy;
};
bool BuildPlan(const Sources& ss, const Edits& e, const Target& t, const Settings& st, const KeyframeSets& kf,
               const std::wstring& outPath, const std::wstring& listPath, bool allowGpu, Plan& plan, std::wstring& err);
// Sequence mode half of BuildPlan (edit_av_seq.cpp): one filter_complex over all clips, or a concat-demuxer stream copy.
bool BuildSequencePlan(const Sources& ss, const Edits& e, const Target& t, const Settings& st, const KeyframeSets& kf,
                       const std::wstring& outPath, const std::wstring& listPath, bool allowGpu, Plan& plan, std::wstring& err);
CopyInfo SequenceCopyStatus(const Sources& ss, const Edits& e, const Target& t);
// The current frame as PNG with the frame edits (rotate / flip / crop / resize) applied.
std::vector<std::wstring> FrameArgs(const Source& s, const Edits& e, double t, const std::wstring& outPath);
std::wstring Muxer(const std::wstring& ext);

// Runs a plan with -progress parsing (fraction, ETA). Retries in software when a GPU encoder fails.
bool RunExport(const Sources& ss, const Edits& e, const Target& t, const Settings& st, KeyframeSets kf,
               const std::wstring& outPath, Job& job, std::wstring& err, double* encodeSpeed = nullptr);
// Two-pass loudness, first pass: measures the export's sound right before loudnorm (an audio-only run into the null muxer).
// A measurement of the same sound made earlier in this process is reused. Blocking (worker); false = no numbers (the
// export then normalises in one pass).
bool MeasureLoudness(const Sources& ss, const Edits& e, const Settings& st, const KeyframeSets& kf, Job& job, Settings::Loud& out,
                     std::wstring& err);

// A full-edit check is independent of the first pass of normalization. The
// latter measures before fades and cannot describe the final peak.
struct AudioLevels {
    double integrated = 0, peak = 0, sample = 0, range = 0;
    bool hasIntegrated = false, hasPeak = false, hasSample = false, hasRange = false;
    bool silence = false, reused = false;
};
bool MeasureAudioEdit(const Sources& sources, const Edits& edits, const Settings& settings,
                      const KeyframeSets& kf, Job& job, AudioLevels& levels, std::wstring& err);

// The background noise in a passage where nothing else is heard (0.1 .. 5 s).
bool MeasureNoise(const Source& s, double start, double seconds, Job& job, NoiseCut& out, std::wstring& err);
// The lowest and highest sample at every instant of a passage, over all channels, at the source's own rate.
bool ReadSamples(const Source& s, double start, double seconds, const std::function<bool()>& cancelled, std::vector<std::pair<int16_t, int16_t>>& out);

// ---- split into parts (edit_av_parts.cpp)
enum SplitMode { kSplitOff = 0, kSplitEvery, kSplitCuts, kSplitMarkers };
struct SplitSpec { int mode = kSplitOff; double len = 60; };   // len: seconds of output per part (kSplitEvery)
std::vector<double> SplitPoints(const Edits& e, const SplitSpec& sp);   // inner boundaries, cut-together axis, sorted
using ChapterNames = std::vector<std::wstring>;
std::wstring PartPath(const std::wstring& path, int i, int n, const ChapterNames& names = {});
// Only destinations checked before encoding and approved for replacement
// have entries. A name absent from this snapshot must still be free.
using ExportApprovals = std::map<std::wstring, EditFileRevision>;
bool PublishExport(EditSaveStage& stage, const std::wstring& path, const ExportApprovals& approved, Job& job, std::wstring& err);
std::wstring FramePath(const std::wstring& path, int n, const std::wstring& ext);
bool ExportFrames(const Sources& s, const Edits& e, const Target& t, const Settings& st, const std::wstring& path,
                  Job& job, std::wstring& err, OutputReport& report, const ExportApprovals& approved);
// Exports one file per part (numbered names next to `path`); loudness is measured once over the whole edit so the parts
// match. No boundaries = one plain file at `path`. report.saved is the committed prefix for a retry.
bool RunSplitExport(const Sources& ss, const Edits& e, const Target& t, const Settings& st, const KeyframeSets& kf, const SplitSpec& sp,
                    const std::wstring& path, Job& job, std::wstring& err, OutputReport* report = nullptr,
                    const ExportApprovals& approved = {}, const ChapterNames& names = {});

// Shared pieces of the export builder (edit_av_ffmpeg.cpp) the sequence builder reuses.
namespace detail {
void AddAll(std::vector<std::wstring>& a, std::initializer_list<std::wstring> l);
std::wstring Join(const std::vector<std::wstring>& f);
std::wstring RateText(double fps);
std::string ConcatPath(const std::wstring& p);
std::wstring Family(const std::wstring& ext);
bool VideoEncoder(const Source& s, const Target& t, const Settings& st, bool allowGpu, std::vector<std::wstring>& a,
                  std::wstring& pix, bool& usesGpu, std::wstring& err);
void AudioEncoder(const Source& s, const Target& t, const Settings& st, std::vector<std::wstring>& a);
// How much earlier than `at` a file has to be opened to get the picture at `at`: broadcast files (.ts .m2ts .mpg) open at any
// packet and show nothing before the next key frame. The caller cuts the lead off again (CutLead). 0 for other files.
// For a layer's file: the picture at the size it is shown at (a film's own size is in Source: SquarePixels).
inline constexpr wchar_t kSquareLayer[] = L"scale='if(eq(sar,1),iw,round(iw*sar/2)*2)':ih:flags=bicubic,setsar=1";
std::string ConcatPiece(const Source& s, const Clip& c, const Keyframes* kf);   // kf: the piece begins on one of these
std::wstring SquarePixels(const Source& s);
double SeekLead(const std::wstring& path, double at);
std::wstring CutLead(double lead, bool audio, double end = 0);   // "trim=...,setpts=...," ("" without a lead or an end)
// Returns the lead.
double SourceInput(const Source& s, double a, double d, std::vector<std::wstring>& args, std::string& listText,
                 const std::wstring& listPath, double fps);
// The whole global audio chain. pieces: the stream-copy path's (keyframe-snapped) pieces, for the bleep times.
std::wstring AudioChainOf(const Source& s, const Edits& e, const Settings& st, double outDur, const std::vector<Clip>* pieces = nullptr);
std::wstring CleanFilter(const Edits& e, int rate, bool playback = false);   // "" = nothing to clean
std::wstring BleepFilter(const Edits& e, const std::vector<Clip>* pieces = nullptr, bool playback = false);   // "" = no bleeps
// -map_metadata / -metadata / bitexact for Settings::metaStrip + meta (before the output file). copyKeep: map input 0's tags.
// Music keeps its cover picture: the file opened once more as input `input` (call it after the last other input) and mapped.
bool KeepsCover(const Sources& ss, const Edits& e, const Target& t, const Settings& st);
void CoverInput(const Source& s, size_t input, std::vector<std::wstring>& a, std::vector<std::wstring>& maps);
void MetadataArgs(const Settings& st, bool copyKeep, bool hasV, bool hasA, std::vector<std::wstring>& a);
// The remux target resolved for these clips: VKeep / AKeep where the container takes the codec, else H.264 / AAC.
Target RemuxTarget(const Sources& ss, const Edits& e, const Target& t);
// The waveform video's graph: [aout] split, one copy drawn (showwaves over a dark frame) as [vout].
std::wstring WaveGraph(const Settings& st, const std::wstring& aIn, double fps);
bool WriteTextFile(const std::wstring& path, const std::string& text);
// The part after the main picture / sound exist as [vIn] / [aIn] (aIn "" = no main sound): extra tracks, the global
// geometry, speed, fades, final size, loudness. Appends to graph g, sets the encoder args; returns false + err on failure.
struct Tail {
    std::wstring vIn, aIn;             // labels, "[vc]"
    double cutTotal = 0;               // main timeline length before the global speed
    size_t firstExtraInput = 0;        // index of the next ffmpeg input
};
bool AppendTail(const Source& geo, const Edits& e, const Target& t, const Settings& st, bool allowGpu, const Tail& tl,
                bool hasV, bool hasA, Plan& plan, std::wstring& g, std::vector<std::wstring>& enc, std::wstring& err);
}

// ------------------------------------------------------------------------------------------------ encoders + export formats
// (edit_av_export.cpp) What the bundled ffmpeg can really encode is asked once and cached; the Export panel only lists
// formats that work.
void ProbeEncoders(const std::function<bool()>& cancelled);   // blocking, once per process
bool HasEncoder(const char* name);       // true while not probed (optimistic), else exact

enum class FormatGroup { Video, Animation, Pictures, Audio };
struct ExportFormat {
    int id = 0;
    FormatGroup group = FormatGroup::Video;
    std::wstring label;                // "MP4 (H.264)"
    std::wstring ext;                  // output extension (png / jpg sequences: the extension of each frame)
    Target target;
    bool seq = false;                  // numbered files name_0001.png
    bool frame = false;                // one picture at the playhead
    bool lossless = false;             // no quality slider (ProRes, PNG, FLAC, WAV)
    bool bitrate = false;              // a target bitrate makes sense
    bool tenBit = false;               // 10-bit option
    bool gpu = false;                  // H.264 / H.265: GPU encoder toggle
    bool animated = false;             // GIF / WebP / APNG: width + fps + loop
    const char* needs = nullptr;       // encoder name (any of, '|' separated) the bundled ffmpeg must have
    double cost = 1;                   // relative bits per pixel at the default quality (H.264 = 1)
    bool Audio() const { return group == FormatGroup::Audio; }
    bool Picture() const { return group == FormatGroup::Pictures || group == FormatGroup::Animation || group == FormatGroup::Video; }
};
// What stands in the way of writing the export, looked up on a worker before any encoding.
struct ExportCheck {
    ChapterNames names;
    std::wstring error;
    ExportApprovals approved;
    uint64_t space = 0;
    std::vector<std::pair<std::wstring, EditFileRevision>> inputs;
};
ExportCheck CheckExport(const std::wstring& path, size_t count, const std::wstring& frames,
                        const std::vector<std::wstring>& sources, Job& job, ChapterNames names = {});

struct ExportPlan {
    ExportFormat format;
    Sources sources;
    Edits edits;
    Settings settings;
    SplitSpec split;
    std::wstring path;
    std::shared_ptr<const ExportCheck> check;
};
struct ExportHistory {
    // Only an incomplete export retains the edit snapshot. Completed ranges
    // are sequential, so even a long sequence needs no list of frame paths.
    std::shared_ptr<const ExportPlan> retryExport_;
    OutputReport lastExport_;
    std::wstring lastPath_, frameExt_;
    ChapterNames lastNames_;
    size_t outputPage_ = 0;
    bool showOutputs_ = false;

    void Show(Panel& p, std::function<void()> refresh, std::function<void()> retry);
};
bool WriteOutputs(const ExportPlan& plan, OutputReport& out, bool retry, Job& job, std::wstring& err);

const std::vector<ExportFormat>& ExportFormats();     // every format, in menu order
bool FormatAvailable(const ExportFormat& f);          // the encoder exists
const ExportFormat* FindFormat(int id);
std::wstring GroupName(FormatGroup g);

struct Resolution { const wchar_t* name; int w, h; };  // w = 0: as edited, w = -1: custom
const std::vector<Resolution>& Resolutions();
// "about 24 MB" + bitrate; bytes is filled when not null
struct SizeHint { double effort = 1; int channels = 2, rate = 48000; bool lossy = false; };   // effort: how hard the picture is to compress (1 = usual)
double PictureEffort(const Source& s);   // from the size of the file the picture comes from
std::wstring EstimateText(const ExportFormat& f, const Settings& st, int w, int h, double fps, double seconds, bool audio, double* bytes = nullptr, const SizeHint& hint = {});
// The Export panel's own encoder choice for a format (used by the builder).

// ------------------------------------------------------------------------------------------------ extra tracks
// (edit_av_tracks.cpp)
// out: position in the cut-together (pre-speed) timeline. cutIn / cutOut: seconds of the item before / after this piece, so that
// its fades go on over a cut.
struct Piece { int item; double out, dur, in, cutIn, cutOut; };
std::vector<Piece> ItemPieces(const Edits& e, const TrackItem& it, int itemIndex);
bool ProbeItem(const std::wstring& path, TrackItem& it, std::wstring& err, const std::function<bool()>& cancelled);   // fills kind / size / fileDur / dur
bool ItemFileKindIsImage(const std::wstring& ext);
// Renders every audible audio item (volume, fades, placement) into one WAV on the SOURCE axis; the preview mixes it
// with the main audio (mpv lavfi-complex). Returns false when there is nothing to mix or on error.
// gainWav: the ducking curve on the same axis ("" = none); ducked items are multiplied with it.
bool RenderAudioStem(const Edits& e, double sourceDur, const std::wstring& outWav, const std::function<bool()>& cancelled,
                     const std::wstring& gainWav = {});
void DeleteStems();                      // this process's stem files

// Overlay pictures for the preview: small BGRA frames decoded by ffmpeg on one worker thread (10 or 20 per second while
// playing, one on demand while paused / scrubbing). UI thread API, frames are shared read-only.
class OverlayFeeder {
public:
    struct Frame { int w = 0, h = 0; uint64_t serial = 0; bool opaque = true; std::vector<uint8_t> px; };
    std::function<void()> onFrame;     // any thread: something new arrived (repaint)
    OverlayFeeder();
    ~OverlayFeeder();
    void Shutdown();
    // Paused requests use the source presentation time. Streaming samples cannot satisfy them.
    std::shared_ptr<const Frame> Get(const TrackItem& it, double fileTime, int w, int h, bool playing, bool& failed, bool preload = false);
    void Retain(const std::vector<int>& active);
    void SetTight(bool tight);
    size_t Bytes() const;
    void TestDelay(int ms);
    void Forget(int itemId);
    void Clear();
    struct Impl;
private:
    std::shared_ptr<Impl> m_;
};

// ------------------------------------------------------------------------------------------------ extraction
// Filmstrip: n thumbnails (tw x th BGRA) evenly over the duration, delivered progressively in any order.
void ExtractThumbs(const Source& s, int n, int tw, int th, const std::function<void(int, std::vector<uint8_t>&&)>& got,
                   const std::function<bool()>& cancelled);
// Waveform: mono s16 PCM at `rate` Hz, delivered in chunks.
void ExtractWave(const Source& s, int rate, const std::function<void(const int16_t*, size_t)>& got,
                 const std::function<bool()>& cancelled);

// ------------------------------------------------------------------------------------------------ export presets
// ONE table (edit_av_export.cpp) the Export panel's "Presets" drop-down lists. A preset only fills the panel's choices;
// the user can still change them. It also holds the editing presets (ProRes, remux, loudness ...).
struct ExportPreset {
    const wchar_t* label;              // "Reels / Shorts / TikTok"
    const wchar_t* hint;               // right column: "1080 × 1920"
    int format;                        // ExportFormat::id; 0 = keep the format chosen (loudness presets)
    int w = 0, h = 0;                  // 0 = as edited
    double fps = 0;                    // 0 = original, < 0 = constant at the source's own rate (fixes variable frame rate)
    int fit = 1;                       // when the shape differs: 0 fit, 1 fill, 2 stretch
    int quality = -1;                  // -1 = keep the current quality
    double fitMB = 0;                  // > 0: aim at a file size
    int gifColors = 0;                 // animations: 0 = keep
    wchar_t icon = 0;
    float scale = 0;                   // > 0: this fraction of the edited size (proxies: 0.5)
    int audioKbps = 0;                 // > 0: audio bit rate
    int sampleRate = 0;                // > 0: audio sample rate
    int pcmBits = 0;                   // WAV bit depth
    double loudness = 0;               // < 0: normalise to this many LUFS
};
const std::vector<ExportPreset>& ExportPresets();
// Video bit rate (kbps) that makes `seconds` of video + audio land at `mb` megabytes.
int FitBitrate(double mb, double seconds, int audioKbps);
// Audio-only formats: the audio bit rate (kbps, 32..320) that lands `seconds` at `mb` megabytes.
int FitAudioBitrate(double mb, double seconds);
// A variable / odd frame rate as the constant rate to export at (the nearest common rate within 3 %, else rounded).
double ConstantRate(double fps);

// ---- headless export (Explorer quick actions): the editor's export without a window.
struct QuickOptions {
    int preset = -1;                   // a row of ExportPresets() (-1 = none)
    int format = 0;                    // ExportFormat::id; 0 = the preset's, else the source's own kind (MP4 / its audio format)
    int quality = -1;                  // -1 = the preset's / 70
    double fitMB = 0;                  // > 0: aim at a file size
    double loudness = 0;               // < 0: normalise to this many LUFS (two passes)
    bool mute = false;                 // remove the sound
    int channels = kChKeep;
    bool metaStrip = false;
    int waveShape = 0;                 // waveform video: 0 16:9, 1 9:16, 2 square
    uint32_t waveColor = 0x6FA8FF;
    SplitSpec split;
    int maxShort = 0;                  // > 0: scale down so the short side is at most this (Compress: 1080 / 720)
};
// Probes `inPath`, exports the whole file with the options to `outPath` (through a temp file next to it). Blocking (worker
// thread); progress and cancel through `job`. The format's extension is not added: outPath is used as it is.
bool QuickExport(const std::wstring& inPath, const QuickOptions& o, const std::wstring& outPath, Job& job, std::wstring& err);
// "<dir>\<stem> (<what>).<ext>" that doesn't exist yet ("photo (converted).mp4", "(converted 2)" ...).
std::wstring QuickOutputPath(const std::wstring& inPath, const std::wstring& what, const std::wstring& ext);
// The extension a QuickExport with these options writes for this input (after ProbeSource).
std::wstring QuickExtension(const Source& s, const QuickOptions& o);

// ------------------------------------------------------------------------------------------------ text (edit_av_text.cpp)
// Draws a text item into `frame` (the output picture: DIPs on the canvas, or pixels of an export frame). alpha = fade.
// The layout only depends on the frame's size, so the preview and the export match. Returns the block's rectangle.
inline float TextOpacity(const TrackItem& it, const TrackSet& tr) {   // its own and its row's
    return std::clamp(it.opacity * (it.track >= 0 && it.track < (int)tr.tracks.size() ? (float)tr.tracks[it.track].level : 1.f), 0.f, 1.f);
}
D2D1_RECT_F DrawTextItem(ID2D1DeviceContext* dc, IDWriteFactory* dw, const TrackItem& it, const D2D1_RECT_F& frame, float alpha);
D2D1_RECT_F MeasureTextItem(IDWriteFactory* dw, const TrackItem& it, const D2D1_RECT_F& frame);
// Export: every text track as one input - a concat list of full-frame PNGs (transparent between the items) rendered on
// the calling worker. Positions are on the cut-together axis (ItemPieces). Returns false + err on failure.
struct TextFade { double st, d; bool in; double from, to; };            // alpha fades of the items, on the cut-together axis
struct TextTrackInput { std::wstring list; std::vector<TextFade> fades; };
bool RenderTextTracks(const Edits& e, int w, int h, double total, IDWriteFactory* dw, const std::wstring& dir,
                      std::vector<TextTrackInput>& out, std::wstring& err, const std::function<bool()>& cancelled);
// Subtitles: .srt / .vtt <-> text items (start, length, text).
struct SubLine { double start = 0, end = 0; std::wstring text; };
bool ParseSubtitles(const std::string& utf8, std::vector<SubLine>& out);
std::string WriteSrt(const std::vector<SubLine>& lines);

// ------------------------------------------------------------------------------------------------ clip renders (edit_av_look.cpp)
// A clip played backwards and / or at another speed as a file of its own: the preview (small, quick) and the export
// (reverse only: full size, lossless) use it. Reversing buffers frames, so it works in chunks of a few seconds.
struct ClipRenderSpec {
    bool preview = true;               // small H.264 + AAC (preview) or full-size FFV1 + PCM (export)
    int maxSide = 640;
    double fps = 0;                    // preview: the timeline's rate, so its frames are the ones the export takes. 0 = the source's
    bool applySpeed = true;            // the preview bakes the speed in; the export graph applies it itself
};
bool RenderClip(const Source& s, const Clip& c, const ClipRenderSpec& spec, const std::wstring& outFile,
                const std::function<bool()>& cancelled, std::wstring& err, const std::function<void(float)>& progress = nullptr);
// RunExport: clips that play backwards get a reversed copy of their range; the edit then points at those files.
bool MaterializeReverse(Sources& ss, Edits& e, Job& job, std::vector<std::wstring>& temps, std::wstring& err);
// Ducking: the gain curve (1 kHz, stereo float WAV) on the cut-together axis of `e` from the speech curve.
bool WriteDuckWav(const Edits& e, const std::vector<float>& speech, double total, const std::wstring& path);

// ------------------------------------------------------------------------------------------------ voice-over (edit_av_voice.cpp)
// Microphone capture on its own thread (WASAPI shared mode, the device's mix format) into a 16-bit WAV. While not armed
// it only measures the level (count-in). PLUTO_VO_INJECT=tone:<hz> or =<path.wav> replaces the microphone (tests).
class VoiceRecorder {
public:
    VoiceRecorder();
    ~VoiceRecorder();
    bool Start(const std::wstring& wavPath, std::wstring& err);
    void Arm();                        // from now on the samples go into the file
    void RequestStop();                // signal on the UI thread, drain on a worker
    bool Stop(double& seconds);        // closes the file; false = nothing recorded
    void Cancel();                     // stops and deletes the file
    float Level() const;               // peak of the last ~100 ms, 0..1
    double Seconds() const;            // recorded (armed) seconds
    bool Running() const;
    std::wstring Error() const;
    std::wstring InputName() const;
    struct Impl;
private:
    std::shared_ptr<Impl> m_;
};

// ------------------------------------------------------------------------------------------------ autosave (edit_av_project.cpp)
// The edit state as text (a sidecar in %LOCALAPPDATA%\Pluto\edits, PLUTO_EDITS_DIR in tests), recovered after a crash.
std::wstring EditsDir();                // created
constexpr int kProjectVersion = 1;      // grows only when an older Pluto could no longer read the file correctly
struct ProjectSource {
    Source s;                          // what the file said about it (enough to keep a missing file's clips in place)
    std::wstring rel;                  // the path seen from the draft's folder ("" = another drive)
    bool known = false;                // length, size and streams were in the file (2.7 on)
    long long bytes = -1;              // size when the draft was saved
};
struct ProjectFile {
    int version = 0;
    std::wstring file, rel;            // the video it was made from
    std::vector<ProjectSource> src;
    std::map<std::wstring, std::wstring> itemRel;   // layer path -> relative path
    Edits e;
    bool legacy = false;               // written before 2.7: that Pluto stopped the video where the main clips ended
};
enum class ProjectRead { Ok, NotADraft, Newer, Damaged };
// draft: where the text will be saved ("" = autosave); adds paths relative to it. moved: files stored under another path.
std::string SaveProject(const std::wstring& file, const Sources& ss, const Edits& e, const std::wstring& draft = {},
                        const std::map<std::wstring, std::wstring>& moved = {});
ProjectRead ReadProject(const std::string& text, ProjectFile& out);
// Where a file of a draft is now: its old place, the same place seen from the draft, or beside the draft ("" = missing).
std::wstring FindMedia(const std::wstring& draftDir, const std::wstring& path, const std::wstring& rel);
std::wstring ProjectPathFor(const std::wstring& file);   // <EditsDir>\<hash>.plutoedit

std::wstring TempDir();                 // %TEMP%\Pluto\edit-av (created)
void SweepTempDir();                    // any worker: removes what crashed sessions left there (names: <kind>-<process id>-...)
std::wstring Fmt(double v, int decimals);   // locale-independent number for ffmpeg arguments
std::wstring TimeText(double secs, bool cs = true);   // "1:02.34", "1:02:03.4"

// ------------------------------------------------------------------------------------------------ player
// libmpv through the software render API. UI thread only, except where noted.
class Player {
public:
    struct State {
        double time = -1, duration = 0;
        bool paused = true, eof = false, seeking = false, loaded = false, idle = false;
        int dw = 0, dh = 0;            // display size of the video (0 = no video yet)
        std::wstring error;
    };
    // post: any thread -> UI thread (the editor's Post); onFrame: any thread (a new frame is ready);
    // onChange: UI thread, after properties / events changed; onRestart: UI thread (seek / load finished).
    std::function<void(std::function<void()>)> post;
    std::function<void()> onFrame, onChange, onRestart, onEndFile;
    std::function<void(double t)> onNoGpu;   // UI thread: what is shown at t is decoded on the CPU (no GPU method took it)

    Player();
    ~Player();
    bool Start(const std::string& url, const std::string& fileOpts, std::wstring& err);
    bool StartCue(const std::string& url, bool silent, std::wstring& err);
    void LoopCue(double start, double end);
    void HoldPreview(std::shared_ptr<void> lifetime);
    void Load(const std::string& url, const std::string& fileOpts);   // replace the file (keeps the core)
    void Stop();                       // unload the file (releases it), keeps the core
    void Shutdown();                   // destroys the core on a background thread; safe to call twice
    const State& St() const { return st_; }
    bool Ready() const;

    void SetPause(bool p);
    void Seek(double t, bool exact);
    unsigned Moves() const { return moves_; }   // counts everything that can move the picture on: seeks, loads, playing
    void FrameStep(bool back);
    void SetSpeed(double s);
    void SetVolume(double mpvVolume);  // 0..300 (100 = unity)
    void SetMute(bool m);
    void NoGpu();                      // decode the loaded file on the CPU from now on
    void SetLavfi(const std::string& graph);   // mpv lavfi-complex ("" = none): used to mix the audio stem of extra tracks
    void SetTargetSize(int w, int h);  // render size in pixels (0 = don't render)
    void Redraw();

    // Copies the newest frame (under the lock) if it changed since `serial`. UI thread.
    bool TakeFrame(uint64_t& serial, const std::function<void(const uint8_t*, int w, int h, size_t stride)>& f);
    double LastRenderMs() const;

    struct Core;
private:
    bool StartImpl(const std::string& url, const std::string& opts, std::wstring& err, bool audioOnly, bool silent);
    void Drain();
    void Cmd(std::initializer_list<const char*> args);
    void SetProp(const char* name, const char* v);
    void SeekNow(double t, bool exact);
    std::shared_ptr<Core> core_;
    unsigned moves_ = 0;
    bool onCpu_ = false;               // the answers to Drain's decoder question, in the order they arrive
    double onCpuAt_ = -1;
    State st_;
};

} // namespace glimpse::edit::av
