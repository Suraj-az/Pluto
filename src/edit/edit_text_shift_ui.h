// Inside TextEditor. Keep the proposed offset separate from the chosen
// correction so the user can toggle back before committing one history item.
    struct TimingReview {
        size_t first = 0, last = 0;
        std::wstring offset;
        int64_t requested = 0;
        bool valid = false, fit = false;
        cues::Bounds bounds;
        int64_t Delta() const {
            return fit && bounds.Min() <= bounds.Max() ? std::clamp(requested, bounds.Min(), bounds.Max()) : requested;
        }
        bool Allowed() const { return valid && Delta() && !bounds.Outside(Delta()); }
    };
    void CheckTiming() {
        auto& v = *cueView_;
        auto& t = *v.shift;
        t.fit = false;
        t.bounds = cues::CheckRange(v.index, t.first, t.last);
        t.valid = t.first <= t.last && t.last < v.index.cues.size() && !t.bounds.invalid &&
                  cues::ReadSeconds(t.offset, t.requested);
        RebuildPanel(); Invalidate();
    }
    void BeginShift(bool all) {
        if (!cueView_ || area_.readOnly || cueView_->pending) return;
        auto& v = *cueView_;
        StopCue();
        v.shift = std::make_unique<TimingReview>();
        v.shift->first = all ? 0 : v.row;
        v.shift->last = all ? v.index.cues.size() - 1 : v.row;
        v.shift->offset = cues::Seconds(int64_t(std::llround(shiftBy_ * 1000)));
        CheckTiming();
    }
    int CommitShift(const cues::Index& index, size_t first, size_t last, int64_t ms) {
        if (first > last || last >= index.cues.size()) return 0;
        size_t row = first, line = 0;
        return area_.MapLines([&](const std::wstring& old, std::wstring& out) {
            if (row > last || line++ != index.cues[row].timing) return false;
            auto& c = index.cues[row++];
            out = cues::Rewrite(old, c, c.a.ms + ms, c.b.ms + ms);
            return true;
        }, L"Shift subtitles");
    }
    void ApplyShift() {
        auto v = cueView_;
        if (!v || !v->shift || !v->shift->Allowed() || ForegroundJob() || area_.readOnly) return;
        auto& t = *v->shift;
        if ((t.bounds.Crossing(t.Delta()) || t.bounds.unknownNeighbours) &&
            Ask(L"Shift past another cue?", L"The new range could overlap or cross a neighbouring caption. "
                L"Only the selected timestamps will change.", {L"&Shift anyway"}, L"", nullptr, -1) != 0) return;
        cueView_.reset();
        size_t n = CommitShift(v->index, t.first, t.last, t.Delta());
        area_.GoToLine(int(v->index.cues[t.first].timing + 1));
        Note(Format(L"Shifted %zu by %s s", n, cues::Seconds(t.Delta()).c_str()));
        RebuildPanel();
        OpenCues();
    }
    void ShiftPanel(Panel& p) {
        auto& v = *cueView_;
        auto& t = *v.shift;
        auto& b = t.bounds;
        double n = double(v.index.cues.size());
        if (t.first <= t.last && t.last < v.index.cues.size()) {
            if (t.first == 0 && t.last + 1 == v.index.cues.size())
                p.Section(Format(L"Entire file · %zu cues", v.index.cues.size()));
            else if (t.first == t.last) p.Section(Format(L"Only cue %zu", t.first + 1));
            else p.Section(Format(L"Cues %zu to %zu", t.first + 1, t.last + 1));
        } else p.Section(L"Check the range");
        p.Numbers({{L"First cue", double(t.first + 1), 1, n, 0, L"", [this](double i) {
                        cueView_->shift->first = size_t(i - 1); CheckTiming(); }},
                   {L"Last cue", double(t.last + 1), 1, n, 0, L"", [this](double i) {
                        cueView_->shift->last = size_t(i - 1); CheckTiming(); }}});
        p.TextBox(L"Offset (s)", t.offset, [this](const std::wstring& s) { cueView_->shift->offset = s; CheckTiming(); });
        p.Label(L"Negative moves earlier. Positive moves later. Use up to three decimal places.");
        if (t.first > t.last) p.Label(L"First cue must come before or equal the last.", false);
        else if (b.invalid) p.Label(L"Repair invalid captions in this range before shifting.", false);
        else if (!t.valid) p.Label(L"Enter a number of seconds, such as -0.125.", false);
        else {
            auto span = [&](int64_t ms) { return cues::Clock(b.start + ms) + L" → " + cues::Clock(b.end + ms); };
            p.Section(Format(L"Preview · %zu selected", t.last - t.first + 1));
            p.Label(L"From  " + span(0));
            p.Label(L"To  " + span(t.Delta()), false);
            const auto& first = v.index.cues[t.first];
            if (t.first != t.last && !b.Outside(t.Delta()))
                p.Label(Format(L"Cue %zu starts at ", t.first + 1) + cues::Clock(first.a.ms) + L" → " +
                        cues::Clock(first.a.ms + t.Delta()));
            p.Label(L"Offset  " + cues::Seconds(t.Delta()) + L" s · Durations stay the same.");
            if (b.unknownNeighbours) p.Label(L"Some surrounding cues have invalid times.", false);
            if (b.Outside(t.Delta()))
                p.Label(b.start + t.Delta() < 0 ? L"Starts below zero." : L"Ends beyond 999 hours.", false);
            else if (b.Crossing(t.Delta()))
                p.Label(t.Delta() < b.Min() ? L"Crosses a previous cue." : L"Crosses a later cue.", false);
            if (b.Crossing(t.requested)) {
                if (b.Min() <= b.Max())
                    p.Buttons({{0, t.fit ? L"Restore offset" : L"Fit between cues", [this] {
                        auto& s = *cueView_->shift; s.fit = !s.fit; RebuildPanel(); }}});
                else p.Label(L"Too little space between surrounding cues.");
            }
            if (!t.Delta()) p.Label(L"Zero shift leaves the selection unchanged.");
        }
        p.Buttons({{0, L"Apply shift", [this] { ApplyShift(); }, true, t.Allowed()},
                   {0, L"Cancel shift", [this] { cueView_->shift.reset(); RebuildPanel(); }}});
    }
    std::wstring ShiftState() const {
        if (!cueView_ || !cueView_->shift) return L"shift closed";
        auto& t = *cueView_->shift;
        return Format(L"shift %zu-%zu offset=%lld valid=%d outside=%d crossing=%d fit=%d allowed=%d",
                      t.first + 1, t.last + 1, t.Delta(), int(t.valid), int(t.bounds.Outside(t.Delta())),
                      int(t.bounds.Crossing(t.Delta())), int(t.fit), int(t.Allowed()));
    }

    std::shared_ptr<cues::Conversion> inspected_;
    uint64_t inspectedRevision_ = 0;
    bool retainSource_ = false;
    std::wstring subtitleReview_;
    JobWork InspectNewCopy(const SaveRequest& r) override {
        inspected_.reset();
        if (!Subtitles() || r.format != 1) return {};
        if (area_.LineCount() > 250000 || area_.CharCount() > (8u << 20))
            return [](Job&, std::wstring& e) { e = L"Conversion supports 250,000 lines and 8 million characters."; return false; };
        inspectedRevision_ = revision_;
        inspected_ = std::make_shared<cues::Conversion>();
        return [lines = area_.Lines(), toVtt = ExtOf(r.path) == L"vtt", result = inspected_](Job& job, std::wstring& e) {
            job.Progress(0, L"Reviewing subtitle conversion");
            return cues::Convert(lines, toVtt, *result, &job, e);
        };
    }
    bool RetainSourceAfterCopy(const SaveRequest& r) const override {
        return r.format == 1 && retainSource_;
    }
    SaveWork ConvertCopy(const SaveRequest& r, std::wstring& err) {
        auto v = std::move(inspected_);
        if (!v || !v->count || inspectedRevision_ != revision_ || r.overwrite) {
            err = L"Review the current subtitles and choose a new name."; return {};
        }
        bool web = ExtOf(r.path) == L"vtt";
        subtitleReview_ = Format(L"%zu cues · UTF-8 · %s", v->count, web ? L"WebVTT (LF)" : L"SubRip (CRLF)");
        if (v->Loss()) {
            subtitleReview_ += L"\n\nThe copy omits or replaces";
            auto add = [this](const wchar_t* name, size_t n) {
                if (n) subtitleReview_ += Format(L"\n%zu × %s", n, name);
            };
            add(L"header metadata", v->headers);
            add(L"NOTE blocks", v->notes);
            add(L"STYLE blocks", v->styles);
            add(L"REGION blocks", v->regions);
            add(L"cue identifiers", v->identifiers);
            add(L"cue settings", v->settings);
            add(L"lines with unsupported markup", v->markup);
            subtitleReview_ += L"\n\nThe original stays open with its undo history.";
        } else subtitleReview_ += L"\n\nContinue editing the converted copy. Your original file stays unchanged.";
        if (Ask(L"Create subtitle copy?", subtitleReview_, {L"&Create copy"}, L"", nullptr, v->Loss() ? -1 : 0) != 0) {
            err = L"Subtitle conversion cancelled."; return {};
        }
        retainSource_ = v->Loss();
        auto text = std::make_shared<std::wstring>(std::move(v->output));
        if (!retainSource_) converted_ = text;
        area_.CloseGroup();
        return [text, web](const std::wstring& tmp, Job& job, std::wstring& e) {
            std::string bytes;
            return EncodeText(*text, Enc::Utf8, !web, bytes, e) && !job.Cancelled() && WriteFileBytes(tmp, bytes, e);
        };
    }
