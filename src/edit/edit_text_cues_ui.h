// Inside TextEditor. The list is a disposable projection. Only Apply edits the
// source, in the same history as raw typing. Never regenerate a subtitle file
// from the list for a same-format save.
    struct CueView {
        cues::Index index;
        std::unique_ptr<TimingReview> shift;
        TextArea list;
        size_t row = 0;
        bool pending = false, positionAfterLayout = true;
        std::wstring start, end, caption;
        const cues::Cue& Current() const { return index.cues[row]; }
    };
    std::shared_ptr<CueView> cueView_;

    static std::wstring CueExcerpt(const std::vector<std::wstring>& lines, const cues::Cue& c) {
        std::wstring result;
        for (size_t i = c.parsed ? c.timing + 1 : c.first; i < c.after; ++i) {
            if (!result.empty()) result += L" / ";
            result += lines[i].substr(0, 160);
            if (result.size() >= 160) {
                result.resize(160);
                if (IS_HIGH_SURROGATE(result.back())) result.pop_back();
                result += L"…";
                break;
            }
        }
        return result;
    }
    void ReadCueFields() {
        auto& v = *cueView_;
        auto& c = v.Current();
        v.pending = false;
        v.start = cues::Seconds(c.a.ms);
        v.end = cues::Seconds(c.b.ms);
        v.caption.clear();
        if (c.parsed && c.after == c.timing + 2 && area_.Lines()[c.timing + 1].size() <= 256)
            v.caption = area_.Lines()[c.timing + 1];
    }
    void CueSelection() {
        if (!cueView_) return;
        auto& v = *cueView_;
        auto selected = size_t(v.list.Caret().line);
        if (selected == v.row || selected >= v.index.cues.size()) return;
        if (v.pending) {
            v.list.GoToLine(int(v.row + 1));
            NoteInfo(L"Apply or discard the cue changes first.");
            return;
        }
        v.row = selected;
        ReadCueFields();
        if (cuePlayer_) PlayCue();
        RebuildPanel();
        Invalidate();
    }
    void OpenCues(bool shiftAll = false) {
        if (!loaded_ || !Subtitles() || ForegroundJob() || cueView_) return;
        if (area_.LineCount() > 250000 || area_.CharCount() > (8u << 20)) {
            Note(L"Cue list supports up to 250,000 lines and 8 million characters. Use raw text here.", true);
            return;
        }
        area_.CloseBar();
        area_.CloseGroup();
        auto v = std::make_shared<CueView>();
        RunJob(L"Reading subtitles", [v, lines = area_.Lines(), web = Ext() == L"vtt"](Job& job, std::wstring& err) {
            if (!cues::Scan(lines, web, v->index, &job)) return false;
            if (v->index.cues.empty()) { err = L"No caption blocks found. Check the raw text."; return false; }
            std::wstring text;
            for (auto& c : v->index.cues) {
                if (job.Cancelled()) return false;
                if (!text.empty()) text += L"\n";
                text += *c.Problem() ? L"! " : L"  ";
                if (c.parsed) text += cues::Clock(c.a.ms) + L" → " + cues::Clock(c.b.ms) + L"   " +
                                      cues::Seconds(c.b.ms - c.a.ms) + L" s   ";
                if (*c.Problem()) text += std::wstring(c.Problem()) + L" · ";
                text += CueExcerpt(lines, c);
            }
            v->list.SetText(text);
            return true;
        }, [this, v, shiftAll, revision = revision_](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled || revision != revision_ || !Subtitles()) return;
            if (!ok) { Note(err, true); return; }
            cueView_ = v;
            auto& list = v->list;
            list.win = this;
            list.readOnly = true;
            list.fontSize = area_.fontSize;
            list.onViewChanged = [this] { CueSelection(); };
            while (v->row + 1 < v->index.cues.size() && v->Current().after <= size_t(area_.Caret().line)) ++v->row;
            ReadCueFields();
            list.GoToLine(int(v->row + 1));
            if (shiftAll) BeginShift(true);
            RebuildPanel(); Invalidate();
        });
    }
    void RawCue() {
        if (!cueView_ || cueView_->pending) return;
        StopCue(true);
        int line = int(cueView_->Current().timing + 1);
        cueView_.reset();
        area_.GoToLine(line);
        RebuildPanel(); Invalidate();
    }
    void ApplyCue() {
        auto v = cueView_;
        if (!v || !v->pending || area_.readOnly || ForegroundJob()) return;
        auto& c = v->Current();
        int64_t a, b;
        if (!c.parsed || !cues::ReadSeconds(v->start, a) || !cues::ReadSeconds(v->end, b) || a < 0 || b <= a) {
            Note(L"Use seconds with up to 3 decimal places. Start at zero or later and end after the start.", true);
            return;
        }
        bool single = c.after == c.timing + 2 && area_.Lines()[c.timing + 1].size() <= 256;
        cues::Cue possible;
        if (single && (cues::Trim(v->caption).empty() || v->caption.find_first_of(L"\r\n") != v->caption.npos ||
                       cues::ParseTiming(v->caption, possible))) {
            Note(L"Enter one line of caption text. Use Raw text for other changes.", true);
            return;
        }
        cueView_.reset();
        size_t line = 0;
        area_.MapLines([&](const std::wstring& old, std::wstring& out) {
            size_t i = line++;
            if (i == c.timing) out = cues::Rewrite(old, c, a, b);
            else if (single && i == c.timing + 1) out = v->caption;
            else return false;
            return true;
        }, L"Edit cue");
        area_.GoToLine(int(c.timing + 1));
        RebuildPanel();
        OpenCues();
    }
    void GoCue(size_t i) {
        if (cueView_ && i < cueView_->index.cues.size()) cueView_->list.GoToLine(int(i + 1));
    }
    void NextIssue() {
        if (!cueView_) return;
        auto& v = *cueView_;
        for (size_t i = 1; i <= v.index.cues.size(); ++i) {
            size_t row = (v.row + i) % v.index.cues.size();
            if (*v.index.cues[row].Problem()) { GoCue(row); break; }
        }
    }
    void CuePanel(Panel& p) {
        auto& v = *cueView_;
        auto& c = v.Current();
        if (v.shift) { ShiftPanel(p); return; }
        size_t count = v.index.cues.size();
        p.Buttons({{0, L"Raw text", [this] { RawCue(); }, false, !v.pending},
                   {0, L"Next issue", [this] { NextIssue(); }, false, !v.pending && v.index.problems != 0}});
        p.Label(Format(L"%zu cues · %zu with issues", count, v.index.problems), !v.index.problems);
        p.Numbers({{L"Cue", double(v.row + 1), 1, double(count), 0, L"", [this](double n) { GoCue(size_t(n - 1)); }}});
        p.Buttons({{0, L"Previous cue", [this] { GoCue(cueView_->row - 1); }, false, !v.pending && v.row > 0},
                   {0, L"Next cue", [this] { GoCue(cueView_->row + 1); }, false, !v.pending && v.row + 1 < count}});
        p.Buttons({{0, L"Shift range…", [this] { BeginShift(false); }, false, !v.pending}});
        CueAudioPanel(p);
        p.Section(Format(L"Edit cue %zu · line %zu", v.row + 1, c.timing + 1));
        if (c.parsed) p.Label(cues::Clock(c.a.ms) + L" → " + cues::Clock(c.b.ms));
        if (c.timing > c.first) p.Label(L"ID · " + area_.Lines()[c.first].substr(0, 100));
        if (*c.Problem()) p.Label(std::wstring(L"!  ") + c.Problem(), false);
        if (!c.parsed) { p.Label(L"Check the timestamp, caption and blank lines in Raw text."); return; }
        if (area_.readOnly) return;
        auto field = [this, &p](const wchar_t* label, std::wstring CueView::*value) {
            p.TextBox(label, (*cueView_).*value, [this, value](const std::wstring& s) {
                if (!cueView_ || (*cueView_).*value == s) return;
                (*cueView_).*value = s;
                if (!cueView_->pending) { StopCue(); cueView_->pending = true; RebuildPanel(); }
            });
        };
        field(L"Start (s)", &CueView::start);
        field(L"End (s)", &CueView::end);
        if (c.after == c.timing + 2 && area_.Lines()[c.timing + 1].size() <= 256)
            field(L"Caption", &CueView::caption);
        else p.Label(L"Edit long or multiline captions in Raw text.");
        p.Buttons({{0, L"Apply cue", [this] { ApplyCue(); }, true, v.pending},
                   {0, L"Discard", [this] { ReadCueFields(); RebuildPanel(); }, false, v.pending}});
    }
    std::wstring CueState() const {
        if (!cueView_) return L"raw subtitles";
        auto& v = *cueView_;
        auto& c = v.Current();
        return Format(L"cue %zu/%zu line=%zu issues=%zu invalid=%zu %s..%s pending=%d notes=%zu styles=%zu regions=%zu %s",
                      v.row + 1, v.index.cues.size(), c.timing + 1, v.index.problems, v.index.invalid,
                      cues::Seconds(c.a.ms).c_str(), cues::Seconds(c.b.ms).c_str(), int(v.pending),
                      v.index.notes, v.index.styles, v.index.regions, c.Problem());
    }
