// Pluto - Quick Edit video editor: what a transition does, frame by frame, and its preview.
//
// The export (edit_av_seq.cpp) and the preview must agree on three things: which frames a transition covers, which source
// frame each side shows there, and how the two are mixed. JointsOf / TransitionAt answer that in one place, in whole
// frames of the sequence rate, with the export's own clamping (xfade for overlaps, two fades for the dips).
//
// Preview. mpv plays one picture at a time, so an overlap can't be mixed live. JointCache renders just the frames around a
// join, small and with the same graph the export uses, and BuildEdl plays that file in place of the two clip ends. Until it
// is there the join cuts hard and the picture says so. Dips need no second picture: the preview covers the frame by
// TransitionFrame::cover. The editor's side is in edit_av_transition_ui.h.
#pragma once
#include "edit/edit_av.h"

namespace glimpse::edit::av {

struct Joint {
    int clip = 0;                      // the clip the transition leads into (the join is at its start)
    int kind = kTransNone;
    long long at = 0;                  // first frame of that clip on the sequence
    long long first = 0, count = 0;    // frames the transition covers: [first, first + count), around `at`
    long long before = 0, after = 0;   // frames of the two clips
    bool Overlap() const { return kind == kTransDissolve || kind == kTransSlide || kind == kTransWipe; }
    bool Covers(long long frame) const { return frame >= first && frame < first + count; }
};
// Every join with a transition, in order. Lengths are clamped like the export's (two frames at least, never longer than
// either clip).
std::vector<Joint> JointsOf(const Edits& e, double fps);

// One frame of a transition.
struct TransitionFrame {
    bool on = false;
    int kind = kTransNone;
    int from = -1, to = -1;            // clips
    double fromTime = 0, toTime = 0;   // source seconds each side shows (held at the file's first / last frame)
    float mix = 0;                     // overlaps: 0 = only `from`, 1 = only `to`
    float cover = 0;                   // dips: how much of the colour covers the picture (only one clip is visible)
    bool white = false;
};
TransitionFrame TransitionAt(const Edits& e, const Sources& ss, double fps, long long frame);

// The work of one rendered join: the two clips cut to the length of the transition on each side, without rows, crop, speed or
// fades of the whole film. key = everything that changes its pixels or sound (the project format writes it, so a new
// setting of a clip is in it by itself).
struct JointJob {
    Joint j;
    std::string key;
    Edits e;
    Sources ss;                        // the two clips' files
    double fps = 30, lead = 0, len = 0;   // s: the transition starts at `lead` in the file and lasts `len`
};
JointJob JointJobOf(const Edits& e, const Sources& ss, const Joint& j, double fps);

// How loud the main clips are at sequence time t (volume, mute, fades, dips; linear). Same curves as the export.
double ClipGainAt(const Edits& e, double fps, double t);
// The same as an ffmpeg volume expression of t, for the preview's mixed sound ("" = 1 everywhere). rendered(clip) = the
// transition into that clip plays from a file that has the volumes in it.
std::string ClipGainExpression(const Edits& e, double fps, const std::function<bool(int)>& rendered);

// Rendered joins of one editor. UI thread, except that onReady comes from a worker.
class JointCache {
public:
    enum class State { None, Pending, Ready, Failed };
    std::function<void()> onReady;     // a join finished (reload the player) - post it to the UI thread
    JointCache();
    ~JointCache();
    // Renders what is missing, the join nearest to `playhead` first, one at a time. Joins that are not in the list any more
    // are cancelled; their files stay until the limits are reached (undo brings them back).
    void Update(const std::vector<JointJob>& jobs, double playhead);
    State Get(const std::string& key, std::wstring* file = nullptr) const;
    uint64_t Bytes() const;            // on disk
    void Shutdown();                   // cancels and returns at once; the worker removes the files
    bool Idle() const;                 // after Shutdown: the worker is gone
    struct Impl;
private:
    std::shared_ptr<Impl> m_;
};

} // namespace glimpse::edit::av
