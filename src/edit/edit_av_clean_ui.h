// Pluto - Quick Edit video & audio editor: background noise and rumble (the Audio tool).
// NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor`.
//   The noise is measured once, from the marked range or else from the quietest half second that is kept, and stored with
//   the edit. Nothing is downloaded and nothing guesses at speech: with no quiet moment to measure, Pluto says so.

    // The quietest `len` seconds of [a, b) in a source. -1 = no waveform yet, -2 = nothing there but silence.
    static double QuietestAt(const std::shared_ptr<Shared>& sh, double a, double b, double len, double& peak, double& usual) {
        peak = usual = 0;
        if (!sh) return -1;
        std::lock_guard<std::mutex> lock(sh->mx);
        if (!sh->waveDone || sh->peaks.empty()) return -1;
        const double bs = sh->bucketSec;
        const long long i0 = std::max(0LL, (long long)std::ceil(a / bs - 1e-6)), i1 = std::min((long long)sh->peaks.size(), (long long)std::floor(b / bs + 1e-6));
        const long long n = std::max(1LL, (long long)std::llround(len / bs));
        if (i1 - i0 < n) return -2;
        std::vector<float> all(sh->peaks.begin() + i0, sh->peaks.begin() + i1);
        std::erase_if(all, [](float v) { return v < 1e-4f; });
        if (all.empty()) return -2;
        std::nth_element(all.begin(), all.begin() + all.size() * 3 / 4, all.end());
        usual = all[all.size() * 3 / 4];
        // The stretch whose loudest instant is the quietest: half a word in it would be taken for noise. Stretches with
        // digital silence don't count as background noise.
        std::deque<long long> top;   // indices of falling peaks inside the window
        double best = 1e9;
        long long silent = 0, at = -1;
        for (long long i = i0; i < i1; ++i) {
            const float v = sh->peaks[size_t(i)];
            silent += v < 1e-4f;
            while (!top.empty() && sh->peaks[size_t(top.back())] <= v) top.pop_back();
            top.push_back(i);
            if (top.front() <= i - n) top.pop_front();
            if (i - i0 >= n) silent -= sh->peaks[size_t(i - n)] < 1e-4f;
            if (i - i0 >= n - 1 && !silent && sh->peaks[size_t(top.front())] < best) { best = sh->peaks[size_t(top.front())]; at = i - n + 1; }
        }
        if (at < 0) return -2;
        peak = best;
        return at * bs;
    }

    void MeasureNoiseThen(int level) {
        if (JobRunning() || !probed_ || failed_ || !AnyAudio() || ed_.clips.empty()) return;
        // A marked range is the user's own answer. It must lie inside one clip.
        double from = -1, len = .5;
        int src = 0;
        const bool range = BleepRangeOk() || RangeOk();
        if (range) {
            double a = BleepRangeOk() ? bRangeA_ : rangeA_, b = BleepRangeOk() ? bRangeB_ : rangeB_;
            int i = ed_.multi ? ed_.ClipAt(a) : 0;
            if (i < 0 || b - a < .1 || ed_.clips[i].gap || (ed_.multi && b > ClipStartT(i) + ed_.clips[i].Len() + 1e-6)) {
                Note(L"Mark at least 0.1 s inside one clip, where only the noise is heard.", true); return;
            }
            const auto& c = ed_.clips[i];
            src = c.src;
            const double at = a - (ed_.multi ? ClipStartT(i) : 0), l = (b - a) * (ed_.multi ? c.speed : 1);
            from = !ed_.multi ? a : c.reverse ? c.out - at * c.speed - l : c.in + at * c.speed;
            len = std::min(l, 5.);
        } else {
            double best = 1e9, usual = 0;
            bool waiting = false;
            for (const auto& c : ed_.clips) {
                if (c.gap || c.mute || !Src(c.src).hasAudio) continue;
                double peak, normal, at = QuietestAt(SharedOf(c.src), c.in, c.out, std::min(.5, std::max(.1, c.out - c.in)), peak, normal);
                if (at == -1) waiting = true;
                usual = std::max(usual, normal);
                if (at >= 0 && peak < best) { best = peak; from = at; src = c.src; len = std::min(.5, c.out - c.in); }
            }
            if (waiting) { Note(L"Still reading the sound. Try again in a moment.", true); RebuildPanel(); return; }
            if (from < 0) { Note(L"No background noise found.", true); RebuildPanel(); return; }
            if (best > usual * .5) {   // hardly quieter than the rest: this would be speech or music
                Note(L"No quiet moment found. Mark a range where only the noise is heard, then choose again.", true); RebuildPanel(); return;
            }
        }
        auto found = std::make_shared<NoiseCut>();
        auto before = std::make_shared<Edits>(ed_);
        RunJob(L"Measuring noise", [found, s = Src(src), from, len](Job& job, std::wstring& err) { return MeasureNoise(s, from, len, job, *found, err); },
               [this, found, before, level, range](bool ok, bool cancelled, const std::wstring& err) {
            if (closed_) return;
            if (cancelled || !(*before == ed_)) { RebuildPanel(); return; }
            if (!ok) Note(err, true);
            else if (found->rms < -90) Note(L"There is no noise to remove there.", true);
            else {
                Change(level == 1 ? L"Light noise reduction" : level == 2 ? L"Noise reduction" : L"Strong noise reduction", [&](Edits& e) {
                    const bool rumble = e.clean.rumble;
                    e.clean = *found; e.clean.level = level; e.clean.rumble = rumble;
                });
                Note(L"Noise measured " + std::wstring(range ? L"in the marked range" : L"in the quietest moment") + L": " + Fmt(found->rms, 0) + L" dB");
            }
            RebuildPanel(); Invalidate();
        });
    }
    void SetNoise(int level) {
        level = std::clamp(level, 0, 3);
        if (level && !ed_.clean.measured) { MeasureNoiseThen(level); return; }
        Change(!level ? L"Noise reduction off" : level == 1 ? L"Light noise reduction" : level == 2 ? L"Noise reduction" : L"Strong noise reduction",
               [level](Edits& e) { if (level) e.clean.level = level; else { bool rumble = e.clean.rumble; e.clean = {}; e.clean.rumble = rumble; } });
    }

    void CleanPanel(Panel& p) {
        if (!AnyAudio() || ed_.mute) return;
        p.Section(L"Background noise");
        p.Segmented(L"Reduce noise", {{0, L"Off", L"Keep the sound as it is"}, {0, L"Light", L"About 6 dB quieter"}, {0, L"Medium", L"About 12 dB quieter"},
                                      {0, L"Strong", L"About 20 dB quieter. Listen for a watery sound"}},
                    ed_.clean.level, [this](int i) { SetNoise(i); });
        if (ed_.clean.level) {
            p.Label(L"Steady noise measured at " + Fmt(ed_.clean.rms, 0) + L" dB. Changing sounds such as voices in the background stay.");
            p.Buttons({{0, L"Measure again", [this] { MeasureNoiseThen(ed_.clean.level); }, false, !JobRunning(),
                        L"Uses the marked range, or else the quietest moment"}});
        } else p.Label(L"For hiss, fans and hum. Mark a range with only the noise in it, or let Pluto use the quietest moment.");
        p.Toggle(L"Cut low rumble", ed_.clean.rumble, [this](bool on) { Change(on ? L"Cut low rumble" : L"Keep low sounds", [on](Edits& e) { e.clean.rumble = on; }); });
        if (ed_.clean.On()) p.Label(L"The sound is encoded again when you save. The original file keeps its own sound.");
    }

    std::wstring CleanInfo() const {
        std::wstring s = Format(L"clean level=%d rumble=%d measured=%d rms=", ed_.clean.level, int(ed_.clean.rumble), int(ed_.clean.measured)) + Fmt(ed_.clean.rms, 2) +
                         L" from=" + Fmt(ed_.clean.from, 3) + L" span=" + Fmt(ed_.clean.span, 3) + L" bands=";
        for (double b : ed_.clean.bands) s += Fmt(b, 1) + L",";
        return s;
    }
