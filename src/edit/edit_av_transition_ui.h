// Pluto - Quick Edit video editor: transitions, clip fades and clip volumes in the live preview.
// NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor` (members only). Rules: edit_av_transition.h.
//
// Overlaps (dissolve, slide, wipe) play as small rendered files inside the EDL; dips and fades are drawn over the picture
// and follow the sound through the player's volume, or through the mix graph when extra sounds play.

    JointCache joins_;
    bool joinsWaiting_ = false;            // a join finished while playing: the player takes it at the next stop
    struct JointMemo { uint64_t revision = ~0ull; size_t sources = 0; std::vector<JointJob> jobs; };
    mutable JointMemo joinMemo_;

    const std::vector<JointJob>& JoinJobs() const {
        size_t sig = srcs_.size();
        for (auto& s : srcs_) sig = sig * 1000003 + std::hash<double>()(s.duration) + std::hash<double>()(s.fps) + size_t(s.width) * 31 + s.height + s.hasAudio;
        if (joinMemo_.revision == revision_ && joinMemo_.sources == sig) return joinMemo_.jobs;
        joinMemo_ = {revision_, sig, {}};
        if (ed_.multi) {
            double f = SeqFps(ed_);
            for (const Joint& j : JointsOf(ed_, f))
                if (!GoneClip(ed_.clips[j.clip - 1]) && !GoneClip(ed_.clips[j.clip])) joinMemo_.jobs.push_back(JointJobOf(ed_, srcs_, j, f));
        }
        return joinMemo_.jobs;
    }

    void UpdateJoins() {
        if (closed_ || !transPreview_.empty()) return;
        if (!joins_.onReady)
            joins_.onReady = [this] { Post([this] {
                if (closed_) return;
                // Loading a new EDL interrupts the sound: never in the middle of playing.
                if (player_.St().paused) SyncPlayer(); else joinsWaiting_ = true;
                Invalidate();
            }); };
        joins_.Update(JoinJobs(), CurTime());
    }
    void TakeWaitingJoins() {
        if (!joinsWaiting_) return;
        joinsWaiting_ = false;
        SyncPlayer();
    }

    bool JoinPiece(int clip, EdlJoin& out) const {
        for (auto& j : JoinJobs()) {
            if (j.j.clip != clip || !j.j.Overlap()) continue;
            std::wstring file;
            if (joins_.Get(j.key, &file) != JointCache::State::Ready) return false;
            out = {file, j.lead, (j.j.at - j.j.first) / j.fps, (j.j.first + j.j.count - j.j.at) / j.fps};
            return true;
        }
        return false;
    }
    // The transition at sequence time t (clip starts as exact seconds, like the EDL).
    const JointJob* JoinAt(double t) const {
        for (auto& j : JoinJobs()) {
            double at = ClipStartT(j.j.clip);
            if (t >= at - (j.j.at - j.j.first) / j.fps - 1e-4 && t < at + (j.j.first + j.j.count - j.j.at) / j.fps - 1e-4) return &j;
        }
        return nullptr;
    }
    // The player shows the rendered join at t: the finished sequence frame, with the clips' looks and volumes in it.
    bool InJoin(double t) const {
        const JointJob* j = JoinAt(t);
        std::wstring file;
        return j && j->j.Overlap() && joins_.Get(j->key, &file) == JointCache::State::Ready &&
               loadedUrl_.find(WideToUtf8(file)) != std::string::npos;
    }

    // Over the sequence frame (box in its own space): the colour of a dip.
    void DrawDip(ID2D1DeviceContext* dc, ui::Painter& p, const D2D1_RECT_F& box, double t) {
        const JointJob* j = JoinAt(t);
        if (!j || j->j.Overlap()) return;
        TransitionFrame f = TransitionAt(ed_, srcs_, j->fps, j->j.at + (long long)std::floor((t - ClipStartT(j->j.clip)) * j->fps + 0.01));
        float c = f.white ? 1.f : 0.f;
        if (f.on && f.cover > 0) dc->FillRectangle(box, p.Brush(D2D1::ColorF(c, c, c, f.cover)));
    }

    // Over everything: the fades of the whole film, and a note while a transition is still being made.
    void DrawFilmFade(ID2D1DeviceContext* dc, ui::Painter& p) {
        if (!transPreview_.empty()) return;
        double t = CurTime(), pos = t, total = Dur(), sp = ed_.speed > 0 ? ed_.speed : 1;
        if (!ed_.multi) {
            pos = total = 0;
            for (auto& c : ed_.clips) { pos += std::clamp(t - c.in, 0.0, c.out - c.in); total += c.out - c.in; }
        }
        double a = 1, fi = ed_.fadeIn * sp, fo = ed_.fadeOut * sp;
        if (fi > 0 && pos < fi) a = std::min(a, pos / fi);
        if (fo > 0 && total - pos < fo) a = std::min(a, (total - pos) / fo);
        if (a < 0.999) dc->FillRectangle(video_, p.Brush(D2D1::ColorF(0, 0, 0, float(1 - std::clamp(a, 0.0, 1.0)))));
        DrawGoneLabel(p, video_, t);
        const JointJob* j = JoinAt(t);
        if (!j || !j->j.Overlap() || InJoin(t)) return;
        auto state = joins_.Get(j->key);
        std::wstring text = state == JointCache::State::Failed || FfmpegExe().empty() ? L"This transition shows in the saved video only"
                                                                                     : L"Preparing the transition…";
        float w = p.MeasureText(text, ui::Tok::Caption);
        float cx = (video_.left + video_.right) / 2, y = video_.bottom - 12;
        D2D1_RECT_F r{cx - w / 2 - 12, y - 28, cx + w / 2 + 12, y};
        p.Panel(r, 4, 0.9f);
        p.Text(text, r, ui::Tok::Caption, p.theme.text, 1);
    }

    // ---- sound of the main clips (volume, mute, fades, dips)
    double lastGain_ = -1;
    double MainGain() const {
        if (!ed_.multi || !transPreview_.empty()) return 1;
        double t = CurTime();
        return InJoin(t) ? 1 : ClipGainAt(ed_, SeqFps(ed_), t);
    }
    void FollowGain() {                    // every player tick while playing
        if (stemActive_ || !ed_.multi || !transPreview_.empty()) return;
        double g = MainGain();
        if (std::fabs(g - lastGain_) > 0.01) ApplyPreview();
    }
    std::string MainGainFilter() const {   // for the mix graph; its clock is the sequence
        if (!ed_.multi) return {};
        std::string x = ClipGainExpression(ed_, SeqFps(ed_), [this](int clip) {
            for (auto& j : JoinJobs()) {
                std::wstring f;
                if (j.j.clip == clip) return joins_.Get(j.key, &f) == JointCache::State::Ready && loadedUrl_.find(WideToUtf8(f)) != std::string::npos;
            }
            return false;
        });
        return x.empty() ? x : "volume='" + x + "':eval=frame";
    }

    // x:joins: state of every transition; expect:joins=N: N rendered ones are in the player.
    std::wstring JoinTestCommand(const std::wstring& cmd, const std::function<double(size_t)>& num) {
        if (cmd == L"joins") {
            std::wstring s = Format(L"joins bytes=%llu gain=%.3f", joins_.Bytes(), MainGain());
            for (auto& j : JoinJobs()) s += Format(L" [%d kind=%d first=%lld count=%lld state=%d]", j.j.clip, j.j.kind, j.j.first, j.j.count, (int)joins_.Get(j.key));
            return s;
        }
        if (cmd == L"join_filter") return L"filter " + Utf8ToWide(MainGainFilter().c_str());
        if (cmd == L"expect:joins") {
            int n = 0;
            for (auto& j : JoinJobs()) if (InJoin(ClipStartT(j.j.clip))) ++n;
            return Format(n == (int)num(0) ? L"PASS joins %d" : L"FAIL joins %d", n);
        }
        return {};
    }
