// Pluto - Quick Edit video & audio editor: the Audio tool's other parts - loudness target, channels, silence at the
// ends, bleeps. NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor`.
//   - Bleeps (Edits::bleeps, timeline axis like markers): a range is marked by dragging on the audio track while the Audio
//     tool is open, or with I / O there; B (edit.bleep) turns it into a bleep, B on a bleep removes it. Drawn on the audio
//     track; every change is an undo step. Playback and export share BleepFilter.
//   - Silence at the ends: the waveform analysis (10 ms peaks) finds the first / last sound above the threshold and the
//     in / out points move there (an undo step, visible on the timeline).

    double bRangeA_ = -1, bRangeB_ = -1;     // the range being marked (timeline axis), -1 = none
    double bDragFrom_ = 0, bPrevA_ = -1, bPrevB_ = -1;
    int silenceDb_ = -50;

    bool BleepRangeOk() const { return bRangeA_ >= 0 && bRangeB_ - bRangeA_ >= 0.02; }

    void NormalizeBleeps(Edits& e) {
        double d = e.multi ? e.SeqLen() : SrcDur();
        std::vector<Bleep> v;
        for (auto b : e.bleeps) {
            b.a = std::max(0.0, b.a);
            if (d > 0) b.b = std::min(b.b, d);
            if (b.b - b.a >= 0.01) v.push_back(b);
        }
        std::sort(v.begin(), v.end(), [](const Bleep& x, const Bleep& y) { return x.a < y.a; });
        std::vector<Bleep> m;   // overlapping ones become one
        for (auto& b : v) { if (!m.empty() && b.a <= m.back().b + 1e-6) m.back().b = std::max(m.back().b, b.b); else m.push_back(b); }
        e.bleeps = m;
        e.channels = std::clamp(e.channels, 0, (int)kChSwap);
        e.loudI = std::clamp(e.loudI, -40.0, -5.0);
    }

    int BleepAt(double t) const {
        for (size_t i = 0; i < ed_.bleeps.size(); ++i) if (t >= ed_.bleeps[i].a - 1e-6 && t < ed_.bleeps[i].b) return (int)i;
        return -1;
    }

    // B: the marked range becomes a bleep; on a bleep (no range) B removes it.
    void DoBleep() {
        if (!probed_ || !AnyAudio()) { Note(L"There's no sound to bleep", true); return; }
        if (BleepRangeOk()) {
            double a = bRangeA_, b = bRangeB_;
            if (Change(L"Bleep", [a, b](Edits& e) { e.bleeps.push_back({a, b}); })) {
                Note(L"Bleep " + TimeText(a) + L" – " + TimeText(b) + (ed_.bleepSound == kBleepTone ? L" (1 kHz tone)" : L" (silence)"));
                bRangeA_ = bRangeB_ = -1;
            }
            return;
        }
        int k = BleepAt(CurTime());
        if (k >= 0) {
            av::Bleep removed = ed_.bleeps[k];
            if (Change(L"Remove bleep", [k](Edits& e) { if (k < (int)e.bleeps.size()) e.bleeps.erase(e.bleeps.begin() + k); }))
                Note(L"Removed the bleep at " + TimeText(removed.a));
            return;
        }
        Note(L"Mark a range first: drag on the audio track in the Audio tool, or " + keys::First(L"edit.mark_in") + L" / " +
             keys::First(L"edit.mark_out") + L" there");
    }

    void RangeIn() {
        double t = SnapFrame(CurTime());
        bRangeA_ = t;
        if (bRangeB_ <= t) bRangeB_ = std::min(Dur(), t + 0.5);
        Note(L"Bleep range " + TimeText(bRangeA_) + L" – " + TimeText(bRangeB_) + L" · " + keys::First(L"edit.bleep") + L" bleeps it");
        RebuildPanel(); Invalidate();
    }
    void RangeOut() {
        double t = SnapFrame(CurTime());
        bRangeB_ = t;
        if (bRangeA_ < 0 || bRangeA_ >= t) bRangeA_ = std::max(0.0, t - 0.5);
        Note(L"Bleep range " + TimeText(bRangeA_) + L" – " + TimeText(bRangeB_) + L" · " + keys::First(L"edit.bleep") + L" bleeps it");
        RebuildPanel(); Invalidate();
    }

    // Mouse: a drag on the audio track while the Audio tool is open marks the range.
    bool BleepMouseDown(D2D1_POINT_2F pt) {
        if (CurrentTool() != kAudio || !probed_ || !AnyAudio() || wave_.bottom <= wave_.top) return false;
        if (pt.y < wave_.top || pt.y > wave_.bottom || pt.x < ruler_.left || pt.x > ruler_.right) return false;
        bPrevA_ = bRangeA_; bPrevB_ = bRangeB_;
        drag_ = Drag::BleepRange;
        bDragFrom_ = std::clamp(XToTime(pt.x), 0.0, Dur());
        bRangeA_ = bRangeB_ = bDragFrom_;
        Invalidate();
        return true;
    }
    void BleepDrag(D2D1_POINT_2F pt) {
        double t = std::clamp(XToTime(pt.x), 0.0, Dur());
        bRangeA_ = std::min(bDragFrom_, t);
        bRangeB_ = std::max(bDragFrom_, t);
        Invalidate();
    }
    void BleepMouseUp() {
        drag_ = Drag::None;
        if (!BleepRangeOk()) { bRangeA_ = bRangeB_ = -1; SeekTo(bDragFrom_, true); }
        else Note(L"Bleep range " + TimeText(bRangeA_) + L" – " + TimeText(bRangeB_) + L" · " + keys::First(L"edit.bleep") + L" bleeps it");
        RebuildPanel();
        Invalidate();
    }

    void DrawBleeps(ID2D1DeviceContext* dc, ui::Painter& p) {
        if (wave_.bottom <= wave_.top) return;
        const Theme& th = p.theme;
        auto band = [&](double a, double b, D2D1_COLOR_F c, float fill) {
            float x0 = std::max(TimeToX(a), ruler_.left), x1 = std::min(TimeToX(b), ruler_.right);
            if (x1 - x0 < 1) x1 = x0 + 1;
            if (x1 < ruler_.left || x0 > ruler_.right) return;
            dc->FillRectangle({x0, wave_.top, x1, wave_.bottom}, p.Brush(WithAlphaC(c, fill)));
            dc->FillRectangle({x0, wave_.top, x1, wave_.top + 3}, p.Brush(c));
        };
        // bleeps: the "removed" colour (the sound there is replaced); the range being marked: the selection
        for (auto& b : ed_.bleeps) band(b.a, b.b, th.critical, 0.30f);
        if (bRangeA_ >= 0 && bRangeB_ > bRangeA_) band(bRangeA_, bRangeB_, th.accent, 0.22f);
    }

    // ---- silence at the ends
    // First / last 10 ms bucket above the threshold inside [a, b) of a source's peaks (-1 = all quiet / no analysis).
    static double FirstSound(const std::shared_ptr<Shared>& sh, double a, double b, float lin, bool fromEnd) {
        if (!sh) return -1;
        std::lock_guard<std::mutex> l(sh->mx);
        if (!sh->waveDone || sh->peaks.empty()) return -1;
        double bs = sh->bucketSec;
        long long i0 = std::max(0LL, (long long)std::floor(a / bs)), i1 = std::min((long long)sh->peaks.size(), (long long)std::ceil(b / bs));
        if (!fromEnd) { for (long long i = i0; i < i1; ++i) if (sh->peaks[(size_t)i] > lin) return std::max(a, i * bs); }
        else { for (long long i = i1 - 1; i >= i0; --i) if (sh->peaks[(size_t)i] > lin) return std::min(b, (i + 1) * bs); }
        return -1;
    }

    void TrimSilence(int db) {
        if (!probed_ || !AnyAudio() || ed_.clips.empty()) { Note(L"There's no sound to look at", true); return; }
        float lin = (float)std::pow(10.0, db / 20.0);
        const double pad = 0.02;   // keep the first / last 20 ms of the sound's attack / tail
        if (!ed_.multi) {
            double a = -1, b = -1;
            for (const auto& clip : ed_.clips) {
                a = FirstSound(sh_, clip.in, clip.out, lin, false);
                if (a >= 0) { a = std::max(clip.in, a - pad); break; }
            }
            for (auto it = ed_.clips.rbegin(); it != ed_.clips.rend(); ++it) {
                b = FirstSound(sh_, it->in, it->out, lin, true);
                if (b >= 0) { b = std::min(it->out, b + pad); break; }
            }
            if (a < 0 || b < 0) {
                bool ready;
                { std::lock_guard<std::mutex> lock(sh_->mx); ready = sh_->waveDone; }
                Note(ready ? L"It's all quieter than that - nothing trimmed" : L"Still reading the sound - try again in a moment", true);
                return;
            }
            double cut = 0;
            for (const auto& clip : ed_.clips)
                cut += clip.out - clip.in - std::max(0.0, std::min(b, clip.out) - std::max(a, clip.in));
            if (Change(L"Remove silence at the ends", [a, b](Edits& e) {
                    std::vector<Clip> v;
                    for (auto c : e.clips) { if (c.out <= a || c.in >= b) continue; c.in = std::max(c.in, a); c.out = std::min(c.out, b); v.push_back(c); }
                    e.clips = v;
                })) Note(L"Kept " + TimeText(a) + L" – " + TimeText(b) + L" · trimmed " + Fmt(std::max(0.0, cut), 2) + L" s at the ends");
            else Note(L"No silence at the ends");
            return;
        }
        // Sequence: the first clip's start and the last clip's end (clips played backwards keep theirs).
        const Clip& f = ed_.clips.front();
        const Clip& l = ed_.clips.back();
        double a = f.reverse ? -1 : FirstSound(SharedOf(f.src), f.in, f.out, lin, false);
        double b = l.reverse ? -1 : FirstSound(SharedOf(l.src), l.in, l.out, lin, true);
        int fid = f.id, lid = l.id;
        if (a < 0 && b < 0) { Note(L"Nothing to trim at the ends", true); return; }
        if (Change(L"Remove silence at the ends", [=](Edits& e) {
                int i = e.ClipIndex(fid), j = e.ClipIndex(lid);
                if (i >= 0 && a >= 0) e.clips[i].in = std::max(e.clips[i].in, a - pad);
                if (j >= 0 && b >= 0) e.clips[j].out = std::min(e.clips[j].out, b + pad);
            })) Note(L"Removed the silence at the ends");
        else Note(L"No silence at the ends");
    }

    // ---- panel (the Audio tool)
    static int LoudIndex(const Edits& e) {
        if (!e.normalize) return 0;
        return std::fabs(e.loudI + 14) < 0.5 ? 1 : std::fabs(e.loudI + 16) < 0.5 ? 2 : std::fabs(e.loudI + 23) < 0.5 ? 3 : 2;
    }
    void LoudnessDropdown(Panel& p) {
        p.Dropdown(L"Loudness", {DropdownOption(0, L"As it is"), DropdownOption(0, L"−14 LUFS", L"streaming"), DropdownOption(0, L"−16 LUFS", L"podcast"),
                                 DropdownOption(0, L"−23 LUFS", L"broadcast")},
                   LoudIndex(ed_), [this](int i) { SetLoudness(i == 0 ? 0 : i == 1 ? -14 : i == 2 ? -16 : -23); });
    }
    void SetLoudness(double lufs) {   // 0 = off
        Change(lufs < 0 ? L"Loudness " + Fmt(lufs, 0) + L" LUFS" : L"Loudness off", [lufs](Edits& e) { e.normalize = lufs < 0; if (lufs < 0) e.loudI = lufs; });
    }

    std::shared_ptr<Job> listening_;
    bool originalAudio_ = false, repeatSample_ = false, restartSample_ = false;

    bool MixedSample() const {
        if (ed_.tr.HasAudible() || ed_.clips.size() != 1) return true;
        const auto& c = ed_.clips.front();
        return c.gap || c.mute || c.speed != 1 || c.volDb || c.fadeIn || c.fadeOut ||
               (ed_.multi && (ed_.SeqLen() > c.Len() + .0001 || !IsAudioFile()));
    }
    const wchar_t* MixRestriction() const {
        if (!ed_.multi && ed_.clips.size() != 1) return L"Use a single cut or a sequence to listen to this mix.";
        if (ed_.normalize) return L"Mix playback needs Loudness set to As it is. Export to hear full normalization.";
        if (ed_.tr.AnyDuck() && Dur() > 600) return L"Export to check ducking in projects over 10 minutes.";
        for (const auto& c : ed_.clips) if (c.reverse) return L"Export to hear a mix with reversed clips.";
        return nullptr;
    }
    bool CanAudition() const {
        if (!probed_ || failed_ || voPhase_ || ed_.clips.empty() || !(ed_.speed > 0)) return false;
        if (MixedSample() && MixRestriction()) return false;
        if (ed_.tr.HasAudible()) return true;
        if (ed_.mute) return false;
        for (const auto& c : ed_.clips) if (!c.gap && !c.mute && Src(c.src).hasAudio) return true;
        return false;
    }
    bool DuckReady() const {
        auto ready = [&](int id) {
            auto sh = SharedOf(id);
            if (!sh) return false;
            std::lock_guard<std::mutex> lock(sh->mx);
            return sh->waveDone && !sh->peaks.empty();
        };
        if (!ed_.mute) for (const auto& c : ed_.clips)
            if (!c.gap && !c.mute && Src(c.src).hasAudio && !ready(c.src)) return false;
        for (const auto& it : ed_.tr.items) {
            if (it.kind != ItemKind::Audio || !it.voice || it.duck || it.track < 0 ||
                it.track >= (int)ed_.tr.tracks.size() || ed_.tr.tracks[it.track].off) continue;
            int id = SourceIndexOf(it.path);
            if (id >= 0 && !ready(id)) return false;
        }
        return true;
    }
    Audition ListenWindow(bool fromStart) const {
        const auto& c = ed_.clips.front();
        const double first = ed_.multi ? 0 : c.in, last = ed_.multi ? ed_.SeqLen() : c.out;
        const bool original = !MixedSample() && originalAudio_;
        const double speed = original ? 1. : ed_.speed;
        const double span = std::min(last - first, 5 * speed);
        double at = fromStart ? first : std::clamp(CurTime(), first, last);
        double start = std::clamp(at - .5 * speed, first, std::max(first, last - span)), end = start + span;
        // A marked passage takes precedence. Include a quarter-second of
        // context at both ends, within the five-second monitor budget.
        bool bleep = CurrentTool() == kAudio && BleepPage() && BleepRangeOk();
        if (!fromStart && (bleep || RangeOk())) {
            double a = std::max(first, bleep ? bRangeA_ : rangeA_);
            double b = std::min(last, bleep ? bRangeB_ : rangeB_);
            if (a < b) {
                start = std::max(first, a - .25 * speed);
                end = std::min({last, start + span, b + .25 * speed});
            }
        }
        return {start, end, original, repeatSample_, TestMode()};
    }
    bool Listening() const { return listening_ && !listening_->Cancelled(); }
    void StopListening() {
        restartSample_ = false;
        if (listening_) listening_->Cancel();
    }
    void StartAudition(const std::wstring& testCapture = {}, bool fromStart = false) {
        if (!CanAudition() || JobRunning() || closed_ || (!testCapture.empty() && !TestMode())) return;
        if (listening_) {
            listening_->Cancel();
            restartSample_ = true;
            return;
        }
        const bool mixed = MixedSample();
        if (mixed && ed_.tr.AnyDuck() && !DuckReady()) {
            Note(L"Wait for the speech waveform before checking ducking.", true); return;
        }
        if (shuttle_.rate) ShuttleStop();
        player_.SetPause(true);
        Settings st;
        if (mixed) st.speech = SpeechCurve();
        auto render = [sources = srcs_, edits = ed_, st, mixed, window = ListenWindow(fromStart), testCapture]
                      (Job& job, std::wstring& err) {
            return AuditionAudio(sources, st, mixed, edits, window, testCapture, job, err);
        };
        if (!testCapture.empty()) {
            RunJob(L"Audio audition", std::move(render), [this](bool ok, bool cancelled, const std::wstring& err) {
                if (!cancelled) Note(ok ? L"Audition finished" : err, !ok);
            });
            return;
        }
        // A separate cancellable worker keeps the controls usable while a loop
        // plays. Restart only after the old device has closed. Rapid toggles
        // replace the single pending request instead of launching more decoders.
        auto ticket = std::make_shared<Job>();
        listening_ = ticket;
        try {
            threads_.emplace_back([this, render = std::move(render), ticket] {
                bool ok = false;
                std::wstring error;
                try { ok = render(*ticket, error); }
                catch (...) { error = L"Could not prepare the audio sample."; }
                Post([this, ticket, ok, error] {
                    if (closed_ || listening_ != ticket) return;
                    listening_.reset();
                    if (restartSample_) { restartSample_ = false; StartAudition(); }
                    else if (!ticket->Cancelled() && !ok) Note(error, true);
                    RebuildPanel(); Invalidate();
                });
            });
        } catch (...) {
            listening_.reset();
            Note(L"Could not start the audio monitor.", true);
        }
        RebuildPanel(); Invalidate();
    }
    void ListenPanel(Panel& p) {
        const bool mixed = MixedSample();
        if (!CanAudition()) {
            if (mixed && probed_ && !ed_.clips.empty()) if (auto why = MixRestriction()) p.Label(why);
            return;
        }
        p.Section(mixed ? L"Preview mix" : L"Preview changes");
        if (!mixed && !IsAudioFile()) {
            p.Buttons({{ui::Icon::Play, L"Audition first 5 seconds", [this] { StartAudition({}, true); }, false, !JobRunning() && !Listening()}});
        } else {
            p.Buttons({{ui::Icon::Play, Listening() ? L"Stop listening" : mixed ? L"Listen to mix" : L"Listen here", [this] {
                if (Listening()) { StopListening(); RebuildPanel(); Invalidate(); }
                else StartAudition();
            }, true}});
            if (!mixed) p.Segmented(L"Listen to", {{0, L"Original", L"Unprocessed recording"}, {0, L"Edited", L"With changes"}},
                originalAudio_ ? 0 : 1, [this](int i) {
                    originalAudio_ = i == 0;
                    if (Listening() || restartSample_) StartAudition();
                    RebuildPanel();
                });
            p.Toggle(L"Loop sample", repeatSample_, [this](bool on) {
                repeatSample_ = on;
                if (Listening() || restartSample_) StartAudition();
                RebuildPanel();
            });
            p.Label(L"Hear up to 5 seconds at the playhead or in the marked range.");
        }
        if (!mixed && ed_.normalize && !originalAudio_) p.Label(L"Sample loudness is approximate. Export measures the full edit.");
    }

    // A small window-local history restores the previous reading on Undo.
    // Source identity for actual reuse is checked by the worker on each run.
    struct LevelCheck {
        Edits edits;
        std::vector<std::wstring> paths;
        AudioLevels values;
        std::wstring error;
    };
    std::deque<LevelCheck> levelHistory_;
    bool SameLevelEdit(const LevelCheck& check) const {
        if (check.paths.size() != srcs_.size() || !(check.edits == ed_)) return false;
        for (size_t i=0; i<srcs_.size(); ++i) if (check.paths[i] != srcs_[i].path) return false;
        return true;
    }
    const LevelCheck* LastLevels() const {
        for (const auto& check : levelHistory_) if (SameLevelEdit(check)) return &check;
        return nullptr;
    }
    void CheckLevels() {
        if (JobRunning() || !probed_ || failed_ || voPhase_ || ed_.clips.empty() || (ed_.mute && !ed_.tr.HasAudible())) return;
        StopListening();
        if (shuttle_.rate) ShuttleStop();
        player_.SetPause(true);
        auto check = std::make_shared<LevelCheck>();
        check->edits = ed_;
        for (const auto& s : srcs_) check->paths.push_back(s.path);
        auto st = Filled(set_);
        RunJob(L"Measuring audio",[check,sources=srcs_,st,kf=Kfs()](Job& job,std::wstring& err) {
            return MeasureAudioEdit(sources,check->edits,st,kf,job,check->values,err);
        },[this,check](bool ok,bool cancelled,const std::wstring& err) {
            if (cancelled || closed_ || !SameLevelEdit(*check)) return;
            if (!ok) check->error = err.empty() ? L"Could not measure this edit." : err;
            std::erase_if(levelHistory_,[this](const auto& old) { return SameLevelEdit(old); });
            if (levelHistory_.size() >= 4) levelHistory_.pop_back();
            levelHistory_.push_front(std::move(*check));
            RebuildPanel();
            Invalidate();
        });
    }
    void ResetLevels() {
        Change(L"Reset levels",[](Edits& e) {
            e.volumeDb = 0;
            e.mute = false;
            e.channels = kChKeep;
            e.normalize = false;
            e.loudI = -16;
        });
    }
    static bool NearClip(const AudioLevels& m) {
        return (m.hasSample && m.sample >= -.001) || (m.hasPeak && m.peak >= 0);
    }
    void LevelPanel(Panel& p) {
        p.Buttons({{0,L"Check levels",[this] { CheckLevels(); },true,probed_ && (!ed_.mute || ed_.tr.HasAudible()) && !voPhase_},
                   {0,L"Reset levels",[this] { ResetLevels(); },false,true,
                    L"Reset mute, volume, channels and loudness. Keep fades, cuts and bleeps."}});
        if (ed_.mute && !ed_.tr.HasAudible()) return;
        const auto* check = LastLevels();
        if (!check) {
            p.Label(levelHistory_.empty() ? L"Check the full edit for loudness and clipping risk." :
                                           L"The edit has changed. Check levels again.");
            return;
        }
        if (!check->error.empty()) { p.Label(check->error,false); return; }
        const auto& m = check->values;
        if (m.silence) {
            p.Label(L"Silence detected. Loudness and peak levels are unavailable.",false);
            return;
        }
        if (NearClip(m)) p.Label(L"Clipping risk. Lower the volume or choose a loudness target.",false);
        else if (m.hasPeak && m.peak > -1) p.Label(L"Less than 1 dB of headroom. Encoding can raise peaks.",false);
        auto value = [](bool known,double v,const wchar_t* unit) {
            return known ? Fmt(v,2)+unit : std::wstring(L"unavailable");
        };
        p.Label(L"Integrated · "+value(m.hasIntegrated,m.integrated,L" LUFS")+
                L"\nTrue peak · "+value(m.hasPeak,m.peak,L" dBTP")+
                L"\nSample peak · "+value(m.hasSample,m.sample,L" dBFS")+
                L"\nLoudness range · "+value(m.hasRange,m.range,L" LU"),false);
        if (!m.hasIntegrated) p.Label(L"The sound may be too short or quiet to measure integrated loudness.");
        p.Label(L"Last full edit check before encoding. A short preview, export preset or codec can sound different.");
    }
    std::wstring LevelInfo() const {
        auto check = LastLevels();
        if (!check || (ed_.mute && !ed_.tr.HasAudible())) return L"levels=none";
        if (!check->error.empty()) return L"levels=error " + check->error;
        auto& m = check->values;
        auto number = [](bool ok, double x) { return ok ? Fmt(x,4) : std::wstring(L"na"); };
        return Format(L"levels=ready reused=%d silent=%d risk=%d ",int(m.reused),int(m.silence),int(NearClip(m)))+
            L"I="+number(m.hasIntegrated,m.integrated)+L" TP="+number(m.hasPeak,m.peak)+
            L" S="+number(m.hasSample,m.sample)+L" LRA="+number(m.hasRange,m.range);
    }

    void PanelAudioW1(Panel& p) {
        if (IsAudioFile()) {
            PanelFades(p);
            p.Label(L"Fades, loudness and channels apply to the output mix.");
        }
        p.Section(IsAudioFile() ? L"Output mix" : L"Loudness and channels");
        LoudnessDropdown(p);
        if (ed_.normalize) p.Label(L"Export ceiling · " + Fmt(LoudTP(ed_.loudI), 1) + L" dBTP. Fades can lower loudness.");
        p.Segmented(L"Channels", {{0, L"Keep", L"As they are"}, {0, L"Mono", L"Both channels mixed into one"}, {0, L"Stereo", L"Two channels (mono is doubled)"},
                                  {0, L"Swap", L"Swap left and right"}},
                    ed_.channels, [this](int i) { Change(i == 0 ? L"Channels as they are" : i == 1 ? L"Mono" : i == 2 ? L"Stereo" : L"Swap channels", [i](Edits& e) { e.channels = i; }); });
        LevelPanel(p);
        if (IsAudioFile()) { ListenPanel(p); return; }
        PanelFades(p);
        CleanPanel(p);
        ListenPanel(p);
        SilencePanel(p);
        BleepControls(p);
    }
    void SilencePanel(Panel& p) {
        p.Section(L"Silence at the ends");
        static const int ths[] = {-60, -50, -40, -30};
        int ts = 1;
        for (int i = 0; i < 4; ++i) if (ths[i] == silenceDb_) ts = i;
        p.Dropdown(L"Quieter than", {L"−60 dB", L"−50 dB", L"−40 dB", L"−30 dB"}, ts, [this](int i) { silenceDb_ = ths[i]; CfgSetInt(L"edit.av.silence_db", silenceDb_); RebuildPanel(); });
        p.Buttons({{ui::Icon::Cut, L"Remove silence", [this] { TrimSilence(silenceDb_); }, false, probed_ && AnyAudio(), L"Move the in / out points to the first and last sound"}});
    }
    void BleepControls(Panel& p) {
        p.Section(L"Bleep");
        std::wstring rng = BleepRangeOk() ? TimeText(bRangeA_) + L" – " + TimeText(bRangeB_) : std::wstring(L"none");
        p.Label(L"Range: " + rng, false);
        p.Buttons({{0, L"Range start", [this] { RangeIn(); }, false, true, L"Start the range at the playhead (" + keys::First(L"edit.mark_in") + L" in this tool)"},
                   {0, L"Range end", [this] { RangeOut(); }, false, true, L"End the range at the playhead (" + keys::First(L"edit.mark_out") + L" in this tool)"}});
        p.Buttons({{(wchar_t)0xE7BA, SoundSource() ? L"Apply bleep" : L"Bleep", [this] { DoBleep(); }, true, BleepRangeOk(), L"Bleep the range (" + keys::First(L"edit.bleep") + L")"}});
        p.Segmented(L"Sound", {{0, L"1 kHz tone", L"The classic bleep"}, {0, L"Silence", L"Just mute it"}}, ed_.bleepSound,
                    [this](int i) { Change(i == 0 ? L"Bleep tone" : L"Bleep silence", [i](Edits& e) { e.bleepSound = i; }); });
        if (!ed_.bleeps.empty()) {
            p.Label(Format(L"%zu bleep%s", ed_.bleeps.size(), ed_.bleeps.size() == 1 ? L"" : L"s"), false);
            p.Buttons({{ui::Icon::Delete, L"Remove all", [this] { Change(L"Remove bleeps", [](Edits& e) { e.bleeps.clear(); }); }, false, true, L"Remove every bleep"}});
        }
        p.Label(L"Drag on the audio track to mark a range, then " + keys::First(L"edit.bleep") + L". " + keys::First(L"edit.bleep") +
                L" on a bleep removes it. Applies to the main sound in playback and export.");
    }

    // x:bleep a b | x:bleep (= key B) | x:range a b | x:bleep_sound tone|silence | x:channels keep|mono|stereo|swap
    // x:loudness -14|off | x:trim_silence -50 | expect:bleeps=N
    std::wstring AudioTestCommand(const std::wstring& cmd, const std::wstring& arg, const std::function<double(size_t)>& num) {
        if (cmd == L"levels") return LevelInfo();
        if (cmd == L"clean") { if (!arg.empty()) SetNoise(int(num(0))); return CleanInfo(); }
        if (cmd == L"rumble") { const bool on = num(0) != 0; Change(L"Rumble", [on](Edits& e) { e.clean.rumble = on; }); return CleanInfo(); }
        if (cmd == L"wave_state") return Format(L"wave fine=%d span=%.5f cols=%zu", int(waveTl_.fine), viewDur_, waveTl_.cols.size());
        if (cmd == L"mix_state") return Format(L"mixed=%d available=%d", int(MixedSample()), int(CanAudition()));
        if (cmd == L"audition" || cmd == L"listen") {
            if (!CanAudition() || JobRunning() || arg.empty()) return L"FAIL audition unavailable";
            StartAudition(arg, cmd == L"audition");
            return L"audition started";
        }
        if (cmd == L"listen_state") return Format(L"listening=%d queued=%d original=%d loop=%d time=%.5f", int(Listening()),
            int(restartSample_), int(originalAudio_), int(repeatSample_), CurTime());
        if (cmd == L"live_audio") return L"audio graph " + Utf8ToWide(lastGraph_.c_str());
        if (cmd == L"bleep") {
            if (!std::isnan(num(1))) { bRangeA_ = num(0); bRangeB_ = num(1); }
            DoBleep();
            return Format(L"bleeps %zu", ed_.bleeps.size());
        }
        if (cmd == L"range") { bRangeA_ = num(0); bRangeB_ = num(1); RebuildPanel(); Invalidate(); return L"range set"; }
        if (cmd == L"bleep_sound") { int k = arg == L"silence" ? 1 : 0; Change(L"Bleep sound", [k](Edits& e) { e.bleepSound = k; }); return L"bleep sound " + arg; }
        if (cmd == L"channels") {
            int k = arg == L"mono" ? 1 : arg == L"stereo" ? 2 : arg == L"swap" ? 3 : 0;
            Change(L"Channels", [k](Edits& e) { e.channels = k; });
            return L"channels " + arg;
        }
        if (cmd == L"loudness") { SetLoudness(arg == L"off" ? 0 : num(0)); return L"loudness " + arg; }
        if (cmd == L"trim_silence") { TrimSilence(std::isnan(num(0)) ? -50 : (int)num(0)); return L"trim silence " + Info(); }
        if (cmd == L"quick") {   // x:quick <preset> <out> [loud]: the headless QuickExport on the opened file
            size_t sp = arg.find(L' ');
            if (sp == std::wstring::npos) return L"FAIL usage: quick <preset> <out> [lufs]";
            QuickOptions o;
            o.preset = _wtoi(arg.c_str());
            std::wstring rest = arg.substr(sp + 1), out = rest;
            size_t sp2 = rest.find(L' ');
            if (sp2 != std::wstring::npos) { out = rest.substr(0, sp2); o.loudness = _wtof(rest.c_str() + sp2 + 1); }
            std::wstring in = srcPath_;
            RunJob(L"Quick export", [in, o, out](Job& job, std::wstring& err) { return QuickExport(in, o, out, job, err); },
                   [this, out](bool ok, bool, const std::wstring& err) { Note(ok ? L"Quick export " + NameOf(out) : L"Quick export failed: " + err, !ok); });
            return L"quick export to " + out;
        }
        if (cmd == L"expect:bleeps")
            return (int)ed_.bleeps.size() == (int)num(0) ? L"PASS bleeps " + std::to_wstring(ed_.bleeps.size()) : L"FAIL bleeps " + std::to_wstring(ed_.bleeps.size());
        return {};
    }
