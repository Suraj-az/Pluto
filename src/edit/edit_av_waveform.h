// Large waveform for single-source audio. Use the existing timeline clock,
// capture, trim history and waveform buckets. No second decoder or timer.
    D2D1_RECT_F soundRect_{};
    bool soundDrag_ = false, bleepFirst_ = false;

    bool SoundSource() const { return IsAudioFile() && probed_ && !failed_ && !ed_.multi && src_.hasAudio && Dur() > 0; }
    double SoundTime(double seconds) const {
        double rate = src_.srate > 0 ? src_.srate : 48000;
        return std::clamp(std::round(seconds * rate) / rate, 0., Dur());
    }
    float SoundX(double t) const {
        return float(soundRect_.left + (t - viewStart_) / std::max(1e-9, viewDur_) * (soundRect_.right - soundRect_.left));
    }
    float TimelineX(float x) const {
        return ruler_.left + (x - soundRect_.left) / std::max(1.f, soundRect_.right - soundRect_.left) *
               (ruler_.right - ruler_.left);
    }
    void FocusSound(int i) {
        if (!SoundSource() || i < 0 || i >= int(ed_.clips.size())) return;
        const auto& c = ed_.clips[i];
        double minimum = std::min(.02, Dur());
        viewDur_ = std::clamp((c.out - c.in) * 1.15, minimum, Dur());
        viewStart_ = std::clamp((c.out + c.in - viewDur_) * .5, 0., Dur() - viewDur_);
        fitView_ = viewDur_ >= Dur();
        Invalidate();
    }
    void SoundEdge(int id, bool start, double value) {
        if (!SoundSource() || !std::isfinite(value)) return;
        int i = ed_.ClipIndex(id);
        if (i < 0) return;
        double at = SoundTime(value);
        double left = i ? ed_.clips[i - 1].out : 0;
        double right = i + 1 < int(ed_.clips.size()) ? ed_.clips[i + 1].in : Dur();
        const auto& clip = ed_.clips[i];
        if (at < left || at > right || (start ? clip.out - at : at - clip.in) < .001) {
            Note(L"Keep the range inside this segment and at least 1 ms long.", true);
            RebuildPanel();
            return;
        }
        if (Change(start ? L"Audio start" : L"Audio end", [=](Edits& e) {
                if (start) e.clips[i].in = at; else e.clips[i].out = at;
            })) SeekTo(at, true);
    }
    void SelectSound(double a, double b) {
        if (!std::isfinite(a) || !std::isfinite(b)) return;
        a = SoundTime(a); b = SoundTime(b);
        if (b - a < RangeMinimum()) Note(L"Choose at least 1 ms, with the end after the start.", true);
        else { StopListening(); rangeA_ = a; rangeB_ = b; }
        RebuildPanel(); Invalidate();
    }
    std::map<int, std::thread> sampleReaders_;
    // Asks for the samples around [a, b) of a source. One reader per source; the newest request wins.
    void WantSamples(int src, const std::shared_ptr<Shared>& sh, double a, double b) {
        const Source s = Src(src);
        if (closed_ || !s.hasAudio || s.seq || b - a > 30) return;
        const double span = b - a, from = std::max(0., a - span / 2), to = b + span / 2;
        {
            std::lock_guard<std::mutex> l(sh->mx);
            sh->askAt = from; sh->askTo = to;
            if (sh->fineBusy) return;
            sh->fineBusy = true;
        }
        ++*bgRunning_;
        auto& reader = sampleReaders_[src];
        if (reader.joinable()) reader.join();   // the last one is done: it cleared fineBusy
        reader = std::thread([this, s, sh, stop = bgStop_, running = bgRunning_] {
            for (;;) {
                double from, to;
                { std::lock_guard<std::mutex> l(sh->mx); from = sh->askAt; to = sh->askTo; }
                auto stale = [&] { if (stop->load()) return true; std::lock_guard<std::mutex> l(sh->mx); return sh->askAt != from || sh->askTo != to; };
                std::vector<std::pair<int16_t, int16_t>> got;
                const bool ok = ReadSamples(s, from, to - from, stale, got), again = stale() && !stop->load();
                if (again) continue;
                std::lock_guard<std::mutex> l(sh->mx);
                if (ok) { sh->fine = std::move(got); sh->fineRate = s.srate > 0 ? s.srate : 48000; ++sh->waveRev; }
                else sh->fine.clear();
                sh->fineAt = from; sh->fineTo = to;   // also after a failure: it isn't asked for again and again
                sh->fineBusy = false;
                break;
            }
            if (!stop->load()) Invalidate();
            --*running;
        });
    }

    // One source's sound between v0 and v1: 10 ms peaks from far, the samples themselves from near.
    void DrawWaveOf(ID2D1DeviceContext* dc, ui::Painter& p, const D2D1_RECT_F& r, int src, double v0, double v1, WaveCache& cache, float strength = .75f) {
        auto sh = SharedOf(src);
        if (!sh) return;
        const Theme& th = p.theme;
        const float w = r.right - r.left;
        const int cols = std::max(1, int(w));
        bool want = false;
        {
            std::lock_guard<std::mutex> l(sh->mx);
            const double bs = sh->bucketSec, step = (v1 - v0) / cols;
            const bool near_ = step > 0 && step < bs, ready = near_ && v0 >= sh->fineAt - 1e-9 && v1 <= sh->fineTo + 1e-9 && sh->fineTo > sh->fineAt;
            want = near_ && !ready;
            if (cache.rev != sh->waveRev || cache.v0 != v0 || cache.v1 != v1 || cache.w != w) {
                cache.rev = sh->waveRev; cache.v0 = v0; cache.v1 = v1; cache.w = w;
                cache.cols.assign(cols, {1.f, -1.f});
                cache.fine = ready && !sh->fine.empty();
                for (int x = 0; x < cols; ++x) {
                    const double t0 = v0 + step * x, t1 = v0 + step * (x + 1);
                    if (cache.fine) {   // the sample before the column too: neighbours always touch, like a drawn line
                        const long long n = (long long)sh->fine.size(), b0 = (long long)std::floor((t0 - sh->fineAt) * sh->fineRate), b1 = std::max(b0 + 2, (long long)std::ceil((t1 - sh->fineAt) * sh->fineRate));
                        int lo = 32767, hi = -32768;
                        for (long long b = std::max(0LL, b0); b < std::min(n, b1); ++b) { lo = std::min<int>(lo, sh->fine[size_t(b)].first); hi = std::max<int>(hi, sh->fine[size_t(b)].second); }
                        if (hi >= lo) cache.cols[x] = {lo / 32768.f, hi / 32768.f};
                        continue;
                    }
                    const auto& pk = sh->peaks;
                    const long long b0 = (long long)(t0 / bs), b1 = std::max(b0 + 1, (long long)std::ceil(t1 / bs));
                    if (b0 >= (long long)pk.size() || b0 < 0) continue;
                    float m = 0;
                    for (long long b = b0; b < b1 && b < (long long)pk.size(); ++b) m = std::max(m, pk[size_t(b)]);
                    cache.cols[x] = {-m, m};
                }
            }
        }
        const float mid = (r.top + r.bottom) / 2, half = (r.bottom - r.top) / 2 - 2;
        dc->FillRectangle({r.left, mid - 0.5f, r.right, mid + 0.5f}, p.Brush(WithAlphaC(th.textDim, 0.35f)));
        auto* br = p.Brush(WithAlphaC(th.accent, strength));
        // Mild log-ish curve so quiet material is still visible.
        auto height = [&](float v) { return half * (v < 0 ? -std::sqrt(-v) : std::sqrt(v)); };
        for (int x = 0; x < cols; ++x) {
            auto [lo, hi] = cache.cols[x];
            if (lo > hi) continue;
            dc->FillRectangle({r.left + x, mid - std::max(height(hi), height(lo) + 1), r.left + x + 1, mid - height(lo)}, br);
        }
        if (want) WantSamples(src, sh, v0, v1);
    }

    void SoundPanel(Panel& p) {
        if (!SoundSource() || ed_.clips.empty()) return;
        int i = std::clamp(selSeg_, 0, int(ed_.clips.size()) - 1);
        const auto& c = ed_.clips[i];
        p.Numbers({{L"Start", c.in, 0, Dur(), 4, L"s", [this, id = c.id](double v) { SoundEdge(id, true, v); }, .01},
                   {L"End", c.out, 0, Dur(), 4, L"s", [this, id = c.id](double v) { SoundEdge(id, false, v); }, .01}});
        p.Buttons({{0, L"Zoom to cut", [this, i] { FocusSound(i); }, false, true, L"Zoom to the selected segment"},
                   {0, L"Fit", [this] { FitView(); }}});
        p.Buttons({{0, L"Fade and level", [this] { bleepFirst_ = false; SetTool(kAudio); }},
                   {0, L"Bleep", [this] { bleepFirst_ = true; SetTool(kAudio); }}});
    }
    void SoundRangePanel(Panel& p) {
        if (!SoundSource() || ed_.clips.empty()) return;
        const auto& c = ed_.clips[std::clamp(selSeg_, 0, int(ed_.clips.size()) - 1)];
        ListenPanel(p);
        p.Section(L"Save a range");
        if (RangeOk()) {
            p.Numbers({{L"Range start", rangeA_, 0, Dur(), 5, L"s", [this](double v) { SelectSound(v, rangeB_); }, .01},
                       {L"Range end", rangeB_, 0, Dur(), 5, L"s", [this](double v) { SelectSound(rangeA_, v); }, .01}});
            p.Buttons({{0, L"Save range…", [this] { ExportRange(); }, true},
                       {0, L"Clear range", [this] { StopListening(); ClearRange(); RebuildPanel(); Invalidate(); }}});
        } else {
            p.Label(L"Shift-drag on the waveform to select a range, or start with the current cut.");
            p.Buttons({{0, L"Select cut", [this, a = c.in, b = c.out] { SelectSound(a, b); }}});
        }
    }
    void DrawSound(ID2D1DeviceContext* dc, ui::Painter& p, D2D1_RECT_F r) {
        soundRect_ = r;
        if (viewDur_ <= 0 || r.right <= r.left) return;
        const auto& th = p.theme;
        dc->PushAxisAlignedClip({r.left - 5, r.top - 5, r.right + 5, r.bottom + 5}, D2D1_ANTIALIAS_MODE_ALIASED);
        DrawWaveOf(dc, p, r, 0, viewStart_, viewStart_ + viewDur_, waveBig_, .85f);
        bool missing, complete;
        {
            std::lock_guard<std::mutex> lock(sh_->mx);
            missing = sh_->peaks.empty();
            complete = sh_->waveDone;
        }
        if (missing && r.bottom - r.top > 54) {
            p.Text(complete ? L"Waveform unavailable" : L"Reading waveform…",
                   {r.left + 8, r.top + 12, r.right - 8, r.top + 36}, ui::Tok::Caption, th.textDim, 1);
        }
        auto shade = [&](double a, double b, D2D1_COLOR_F color) {
            float l = std::max(r.left, SoundX(a)), h = std::min(r.right, SoundX(b));
            if (h > l) dc->FillRectangle({l, r.top, h, r.bottom}, p.Brush(color));
        };
        double last = 0;
        for (auto& c : ed_.clips) {
            shade(last, c.in, WithAlphaC(th.panel, .78f));
            last = c.out;
        }
        shade(last, Dur(), WithAlphaC(th.panel, .78f));
        for (const auto& b : ed_.bleeps) shade(b.a, b.b, WithAlphaC(th.textDim, .28f));
        if (RangeOk()) shade(rangeA_, rangeB_, WithAlphaC(th.accent, .20f));
        for (double m : ed_.markers) {
            float x = SoundX(m);
            if (x >= r.left && x <= r.right)
                dc->FillRectangle({x - 1, r.top, x + 1, r.top + 16}, p.Brush(th.accent));
        }
        if (BleepRangeOk()) shade(bRangeA_, bRangeB_, WithAlphaC(th.accent, .25f));
        for (int i = 0; i < int(ed_.clips.size()); ++i) {
            auto& c = ed_.clips[i];
            auto color = i == std::max(0, selSeg_) ? th.accent : th.textDim;
            for (float x : {SoundX(c.in), SoundX(c.out)}) {
                if (x < r.left - 1 || x > r.right + 1) continue;
                float y = (r.top + r.bottom) * .5f;
                p.FillRound({x - 1, r.top, x + 1, r.bottom}, 1, color);
                p.FillRound({x - 4, y - 12, x + 4, y + 12}, 4, color);
            }
        }
        float x = SoundX(CurTime());
        if (x >= r.left && x <= r.right) dc->FillRectangle({x - 1, r.top - 4, x + 1, r.bottom + 4}, p.Brush(th.text));
        dc->PopAxisAlignedClip();
    }
    std::wstring SoundInfo() const {
        if (!SoundSource() || ed_.clips.empty()) return L"no audio range";
        const auto& c = ed_.clips[std::clamp(selSeg_, 0, int(ed_.clips.size()) - 1)];
        return Format(L"sound rate=%d in=%.7f out=%.7f window=%.7f span=%.7f left=%.2f right=%.2f y=%.2f",
            src_.srate, c.in, c.out, viewStart_, viewDur_, soundRect_.left, soundRect_.right, (soundRect_.top + soundRect_.bottom) / 2);
    }

    bool SoundPointer(UINT msg, D2D1_POINT_2F& pt, WPARAM wp) {
        if (!SoundSource() || soundRect_.bottom <= soundRect_.top || soundRect_.right <= soundRect_.left) return false;
        bool down = msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK;
        bool inside = pt.x >= soundRect_.left - 5 && pt.x <= soundRect_.right + 5 &&
                      pt.y >= soundRect_.top && pt.y <= soundRect_.bottom;
        if (drag_ == Drag::None) soundDrag_ = false;
        if (inside && msg == WM_MOUSEWHEEL) {
            auto delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) ZoomTimeline(delta > 0 ? .8 : 1.25, TimelineX(pt.x));
            else if (viewDur_ < Dur()) {
                viewStart_ = std::clamp(viewStart_ - delta / 120. * viewDur_ * .12, 0., Dur() - viewDur_);
                fitView_ = false;
                Invalidate();
            }
            return true;
        }
        if (down) {
            if (!inside || drag_ != Drag::None) return false;
            StopListening();
            soundDrag_ = true;
            dragBefore_ = ed_;
            float x = TimelineX(pt.x);
            dragStart_ = {x, pt.y};
            if (wp & MK_SHIFT) {
                oldA_ = rangeA_; oldB_ = rangeB_;
                drag_ = Drag::Range;
                rangeAnchor_ = SoundTime(XToTime(x));
                return true;
            }
            if (CurrentTool() == kAudio && bleepFirst_ && BleepMouseDown({std::clamp(x, ruler_.left, ruler_.right),
                    (wave_.top + wave_.bottom) / 2})) return true;
            float nearest = 9;
            dragSeg_ = -1;
            for (int i = 0; i < int(ed_.clips.size()); ++i) {
                const auto& clip = ed_.clips[i];
                float a = std::fabs(SoundX(clip.in) - pt.x), b = std::fabs(SoundX(clip.out) - pt.x);
                if (a < nearest) { nearest = a; dragSeg_ = i; drag_ = Drag::TrimA; }
                if (b < nearest) { nearest = b; dragSeg_ = i; drag_ = Drag::TrimB; }
            }
            wasPlaying_ = !player_.St().paused;
            if (wasPlaying_) player_.SetPause(true);
            selId_ = 0;
            if (dragSeg_ >= 0) selSeg_ = dragSeg_;
            else {
                drag_ = Drag::Scrub;
                double t = SoundTime(XToTime(x));
                int i = SegAt(t);
                if (i >= 0) selSeg_ = i;
                SeekTo(t, true);
            }
            RebuildPanel();
            Invalidate();
            return true;
        }
        if (!soundDrag_) return false;
        if (msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP) {
            pt.x = TimelineX(pt.x);
            if (msg == WM_MOUSEMOVE && viewDur_ < Dur() &&
                (drag_ == Drag::TrimA || drag_ == Drag::TrimB || drag_ == Drag::BleepRange || drag_ == Drag::Range)) {
                EdgeScroll(pt.x);
                viewStart_ = std::clamp(viewStart_, 0., Dur() - viewDur_);
            }
            pt.x = std::clamp(pt.x, ruler_.left, ruler_.right);
            if (msg == WM_LBUTTONUP) soundDrag_ = false;
        }
        return false;
    }
