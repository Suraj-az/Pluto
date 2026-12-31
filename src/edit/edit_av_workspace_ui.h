// Inside AvEditor. Project duration, the selected range and the viewport are independent.
    double rangeA_ = -1, rangeB_ = -1, rangeAnchor_ = 0, endDrag_ = -1;
    double oldA_ = -1, oldB_ = -1;
    bool loopRange_ = false;
    float panelHeight_ = 0, startHeight_ = 0, preferredRow_ = 60, rowScroll_ = 0, maxScroll_ = 0;
    int previewQuality_ = 0;
    ui::Button endB_, splitB_, mediaB_, moreB_, removeB_, audioB_, titleB_, snapB_;

    ui::Button inB_, outB_;
    bool compactTrim_ = false, briefTrim_ = false;
    std::wstring dropHint_;

    // A selected layer must never cause I/O to trim the footage underneath it.
    const wchar_t* TrimUnavailable() {
        if (!TracksUsable()) return L"Wait for the timeline to load";
        if (SelItem()) return L"Drag the layer edges, or select the main track to trim";
        if (ed_.multi && ed_.ClipAt(CurTime()) < 0) return L"Move the playhead onto a clip";
        return nullptr;
    }

    double RangeMinimum() const { return SoundSource() ? .001 - 1e-9 : FrameDur() * .99; }
    bool RangeOk() const { return rangeA_ >= 0 && rangeB_ - rangeA_ >= RangeMinimum() && rangeB_ <= Dur() + 1e-6; }
    void ClearRange() { rangeA_ = rangeB_ = -1; loopRange_ = false; }
    double ProjectEnd() const { return ed_.multi ? ed_.SeqLen() : ed_.MainEnd(); }

    void ShortenProject(double seconds, int testChoice = 0) {
        if (ed_.clips.empty() || seconds < FrameDur() * 0.5) { Note(L"Choose a length of at least one frame"); return; }
        Edits source = ed_;
        EnterSequence(source);
        seconds = std::min(source.ContentEnd(), SnapFrame(seconds));
        if (seconds <= 0) return;
        int affected = 0;
        bool locked = false;
        double end = 0;
        for (auto& c : source.clips) { end += c.Len(); if (end > seconds + 1e-6) ++affected; }
        for (auto& i : source.tr.items) if (i.End() > seconds + 1e-6) {
            ++affected;
            locked |= source.tr.tracks[i.track].locked;
        }
        int choice = testChoice;
        if (!TestMode()) {
            uint64_t rev = revision_;
            Menu m;
            m.Add(0, Format(L"%d item%s would be shortened or removed", affected, affected == 1 ? L"" : L"s"), nullptr, false);
            m.Add(1, L"Select the first " + TimeText(seconds) + L" for export");
            m.Add(2, locked ? L"Unlock affected tracks to trim" : L"Trim project to " + TimeText(seconds), nullptr, !locked);
            m.Add(3, L"Keep current length");
            POINT pos{}; GetCursorPos(&pos);
            choice = m.Show(Hwnd(), pos);
            if (rev != revision_ || JobRunning()) return;
        }
        if (choice == 1) {
            rangeA_ = 0;
            rangeB_ = seconds;
            if (!ed_.multi) {
                rangeA_ = ed_.clips.front().in;
                double left = seconds;
                for (auto& c : ed_.clips) {
                    rangeB_ = std::min(c.out, c.in + left);
                    left -= c.out - c.in;
                    if (left <= 1e-6) break;
                }
            }
            loopRange_ = false;
            Note(L"Range selected. Export a copy from the duration menu.");
        } else if (choice == 2 && !locked) {
            Edits part = TrimSequence(source, 0, seconds);
            if (part.clips.size() > source.clips.size()) part.clips.pop_back();  // generated tail
            part.fadeIn = source.fadeIn; part.fadeOut = source.fadeOut;
            if (part.ContentEnd() + 1e-6 < seconds) part.minEnd = seconds;
            if (Change(L"Trim project", [&](Edits& e) { e = std::move(part); })) {
                ClearRange(); FitView();
                if (CurTime() >= Dur()) SeekTo(std::max(0.0, Dur() - FrameDur()), true);
            }
        } else if (TestMode()) Note(L"Kept footage past the requested end.");
        RebuildPanel(); Invalidate();
    }

    void SetEnd(double seconds) {
        if (!TracksUsable() || !HasPicture() || !std::isfinite(seconds) || seconds < 0 || seconds > 86400) return;
        if (seconds > 0 && seconds < ed_.ContentEnd() - 1e-6) {
            ShortenProject(seconds);
            return;
        }
        if (seconds == 0 && !ed_.multi) return;
        if (Change(L"Project duration", [&](Edits& e) {
                EnterSequence(e);
                e.minEnd = seconds > 0 ? std::max(e.ContentEnd(), SnapFrame(seconds)) : 0;
            })) {
            FitView();
            Note(L"Project end  " + TimeText(Dur()));
        }
    }

    void ExactCutControl(Panel& p) {
        if (keyframePadding_ > .005)
            p.Label(L"Copying from earlier keyframes adds " + Fmt(keyframePadding_, 2) + L" s to the output.");
        p.Toggle(L"Cut exactly (encodes the video)", ed_.precise,
                 [this](bool on) { Change(L"Precise cuts", [on](Edits& e) { e.precise = on; }); });
    }

    void ProjectPanel(Panel& p) {
        if (!TracksUsable() || !HasPicture()) return;
        p.Section(L"Project duration");
        if (!IsAudioFile() && (keyframePadding_ > .005 || ed_.precise)) ExactCutControl(p);
        p.Numbers({{ed_.minEnd ? L"Minimum length" : L"Length · Auto", ProjectEnd(), 0, 86400, 3, L"s",
                    [this](double v) { SetEnd(v); }, 1}});
        if (ed_.speed != 1) p.Label(L"At " + Fmt(ed_.speed, 2) + L"× speed  ·  " + TimeText(ProjectEnd() / ed_.speed) + L" output");
        p.Buttons({{0, L"+5 s", [this] { SetEnd(ProjectEnd() + 5); }},
                   {0, L"+10 s", [this] { SetEnd(ProjectEnd() + 10); }},
                   {0, L"+30 s", [this] { SetEnd(ProjectEnd() + 30); }}});
        p.Buttons({{0, L"Fit to content", [this] { SetEnd(0); }, false, ed_.minEnd != 0},
                   {0, L"Hold last frame", [this] { FreezeFrame(5, true); }, false, !ed_.clips.empty()}});
        p.Section(L"Playback range");
        p.Label(L"Shift-drag on the ruler to select a range.");
        if (RangeOk()) {
            double len = ed_.multi ? rangeB_ - rangeA_ : SourceToSeq(ed_, rangeB_) - SourceToSeq(ed_, rangeA_);
            p.Label(TimeText(rangeA_) + L" – " + TimeText(rangeB_) + L"  ·  " + TimeText(len / ed_.speed) + L" output", false);
            p.Toggle(L"Loop range", loopRange_, [this](bool on) { loopRange_ = on; if (on) SeekTo(rangeA_, true); });
            p.Buttons({{0, L"Export range…", [this] { ExportRange(); }}, {0, L"Clear", [this] { ClearRange(); RebuildPanel(); Invalidate(); }}});
        }
    }
    void ProjectMenu() {
        Menu m;
        m.Add(1, L"Add 5 seconds"); m.Add(2, L"Add 10 seconds"); m.Add(3, L"Add 30 seconds");
        m.Add(4, L"Fit to content", nullptr, ed_.minEnd > 0);
        m.Add(5, L"Edit duration…");
        m.Separator();
        m.Add(6, L"Set range start here");
        m.Add(7, L"Set range end here");
        m.Add(8, loopRange_ ? L"Stop looping" : L"Loop range", nullptr, RangeOk());
        m.Add(9, L"Export range…", nullptr, RangeOk());
        m.Add(10, L"Clear range", nullptr, RangeOk());
        auto r = endB_.enabled ? endB_.rect : moreB_.rect;
        POINT pos{LONG((canvasOrg_.x + r.left) * Scale()), LONG((canvasOrg_.y + r.bottom) * Scale())};
        ClientToScreen(Hwnd(), &pos);
        auto id = m.Show(Hwnd(), pos);
        if (id >= 1 && id <= 3) SetEnd(ProjectEnd() + (id == 1 ? 5 : id == 2 ? 10 : 30));
        if (id == 4) SetEnd(0);
        if (id == 5) { ShowTarget(kTrim); durationFirst_ = true; }
        if (id == 6) { rangeA_ = SnapFrame(CurTime()); if (rangeB_ <= rangeA_) rangeB_ = Dur(); }
        if (id == 7) { rangeB_ = std::min(Dur(), SnapFrame(CurTime())); if (rangeA_ < 0 || rangeA_ >= rangeB_) rangeA_ = 0; }
        if (id == 8) { loopRange_ = !loopRange_; if (loopRange_) SeekTo(rangeA_, true); }
        if (id == 9) ExportRange();
        if (id == 10) ClearRange();
        RebuildPanel(); Invalidate();
    }
    void EdgeScroll(float x) {
        double step = viewDur_ * 0.024;
        if (x > ruler_.right - 12) viewStart_ = std::min(86400.0, viewStart_ + step);
        else if (x < ruler_.left + 12) viewStart_ = std::max(0.0, viewStart_ - step);
        else return;
        fitView_ = false;
    }
    void DrawProjectEnd(ID2D1DeviceContext* dc, ui::Painter& p) {
        if (!TracksUsable()) return;
        if (RangeOk()) {
            float l = std::max(ruler_.left, TimeToX(rangeA_)), r = std::min(ruler_.right, TimeToX(rangeB_));
            if (r > l) {
                dc->FillRectangle({l, ruler_.top, r, ruler_.bottom}, p.Brush(p.theme.selection));
                dc->FillRectangle({l, ruler_.bottom - 2, r, ruler_.bottom}, p.Brush(p.theme.accent));
            }
        }
        if (!HasPicture()) return;
        float end = TimeToX(endDrag_ >= 0 ? endDrag_ : Dur());
        if (end < ruler_.left || end > ruler_.right + 1) return;
        dc->DrawLine({end, ruler_.bottom}, {end, tl_.bottom - 10}, p.Brush(p.theme.textDim), 1);
        p.FillRound({end - 5, ruler_.top + 1, end + 5, ruler_.bottom}, ui::Tok::RadiusSm, p.theme.textDim);
        dc->DrawLine({end, ruler_.top + 5}, {end, ruler_.bottom - 4}, p.Brush(p.theme.canvas), 2);
        if (endDrag_ >= 0) p.Tooltip(TimeText(endDrag_), {end, ruler_.top});
    }
    bool TimelineGesture() const {
        if (drag_ != Drag::None) return true;
        for (const auto& h : hdr_) if (h.lvl.dragging) return true;
        return false;
    }
    bool CancelCanvasGesture() override { return CancelWorkspaceDrag(); }
    bool CancelWorkspaceDrag() {
        if (!TimelineGesture()) return false;
        const Drag d = drag_;
        drag_ = Drag::None;
        const bool resume = wasPlaying_ && (d == Drag::Scrub || d == Drag::TrimA || d == Drag::TrimB ||
                            d == Drag::ClipMove || d == Drag::ClipTrimA || d == Drag::ClipTrimB);
        for (auto& h : hdr_) h.lvl.dragging = false;
        if (d == Drag::Range) { rangeA_ = oldA_; rangeB_ = oldB_; }
        else if (d == Drag::BleepRange) { bRangeA_ = bPrevA_; bRangeB_ = bPrevB_; }
        else if (d == Drag::Divider) panelHeight_ = startHeight_;
        else if (d == Drag::End) endDrag_ = -1;
        else if (d == Drag::Pan) viewStart_ = panStart_;
        else if (d == Drag::Scrub) { if (!seekInFlight_) ReleasePending(); }
        else {
            // Live edits, including crop, title, motion and the header level
            // slider, all snapshot before mutating. Cancellation adds no undo.
            ed_ = dragBefore_;
            insertAt_ = -1;
            dragMoved_ = textMoved_ = fading_ = false;
            dragItem_ = 0;
            dragSeg_ = -1;
        }
        wasPlaying_ = false;
        Layout(CanvasSize());
        if (resume) player_.SetPause(false);
        RebuildPanel(); Invalidate();
        return true;
    }
    bool WorkspaceMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        if (msg == WM_CANCELMODE) return CancelWorkspaceDrag();
        if (!TracksUsable()) return false;
        if (!IsAudioFile() && msg == WM_LBUTTONDOWN && std::fabs(pt.y - tl_.top) <= 5) {
            drag_ = Drag::Divider; dragStart_ = pt; startHeight_ = tl_.bottom - tl_.top; return true;
        }
        if ((HasPicture() || IsAudioFile()) && msg == WM_LBUTTONDOWN && ui::InRect({ruler_.left, ruler_.top, ruler_.right + 7, ruler_.bottom}, pt)) {
            if (wp & MK_SHIFT) {
                if (IsAudioFile()) StopListening();
                oldA_ = rangeA_; oldB_ = rangeB_;
                drag_ = Drag::Range;
                rangeAnchor_ = SoundSource() ? SoundTime(XToTime(pt.x)) : std::clamp(SnapFrame(XToTime(pt.x)), 0.0, Dur());
                return true;
            }
            if (HasPicture() && std::fabs(TimeToX(Dur()) - pt.x) < 7) {
                drag_ = Drag::End; endDrag_ = Dur(); return true;
            }
        }
        if (msg == WM_MOUSEMOVE && (drag_ == Drag::ItemMove || drag_ == Drag::ItemTrimB || drag_ == Drag::End ||
            drag_ == Drag::ClipMove || drag_ == Drag::ItemTrimA || drag_ == Drag::ClipTrimB)) EdgeScroll(pt.x);
        if (drag_ != Drag::Divider && drag_ != Drag::Range && drag_ != Drag::End) return false;
        if (msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP) {
            if (drag_ == Drag::Divider) {
                panelHeight_ = std::max(152.f, startHeight_ + dragStart_.y - pt.y);
                Layout(CanvasSize());
            } else if (drag_ == Drag::End) endDrag_ = std::clamp(SnapFrame(XToTime(pt.x)), FrameDur(), std::max(86400.0, ed_.ContentEnd()));
            else {
                double t = SoundSource() ? SoundTime(XToTime(pt.x)) : std::clamp(SnapFrame(XToTime(pt.x)), 0.0, Dur());
                rangeA_ = std::min(rangeAnchor_, t); rangeB_ = std::max(rangeAnchor_, t);
            }
            if (msg == WM_LBUTTONUP) {
                auto d = drag_; drag_ = Drag::None;
                if (d == Drag::End) { double end = endDrag_; endDrag_ = -1; if (std::fabs(end - Dur()) > 1e-6) SetEnd(end); }
                if (d == Drag::Range && !RangeOk()) ClearRange();
                RebuildPanel();
            }
            Invalidate();
        }
        return true;
    }

    D2D1_RECT_F clockRect_{};
    ui::Button outputB_;
    double keyframePadding_ = 0;
    std::wstring outputMode_, outputLength_, outputHint_;
    bool shortClock_ = false, shortMore_ = false, shortEnd_ = false;

    // Use the export panel's actual decision (including a marked range) when open.
    // The ordinary timeline reports what saving in the source format would do.
    void OutputSummary(double seconds, bool copy, bool videoOnly, const std::wstring& why, double exact = -1) {
        outputLength_ = L"Output " + TimeText(seconds);
        // Compare the actual copy plan with the same edits encoded exactly.
        // Summing individual offsets would double-count adjacent split segments.
        keyframePadding_ = 0;
        if (!IsAudioFile() && videoOnly && HasPicture()) {
            keyframePadding_ = seconds - (exact >= 0 ? exact : OutputDuration(ed_, false, {}));
            if (keyframePadding_ > .005) outputLength_ += L"  ·  Keyframe cut";
        }
        outputMode_ = copy ? L"Original quality" : videoOnly ? L"Process audio" : L"Re-encode";
        if (copy) outputHint_ = HasPicture() ? L"Copies the original streams. Cuts can start at keyframes." :
                                               L"Copies the original sound without encoding.";
        else if (videoOnly) outputHint_ = L"Copies the video and encodes the edited sound.";
        else outputHint_ = why.empty() ? L"The selected export settings require encoding." : L"Encoding required for " + why;
    }

    // Priority order is shared by the timeline and the compact command list.
    enum class Intent { Add, Split, Delete };
    struct Command {
        const wchar_t* action;
        const wchar_t* label;
        wchar_t icon;
        const wchar_t* target;
    };
    static constexpr Command CommandFor(Intent op) {
        switch (op) {
        case Intent::Add: return {L"edit.add_clips", L"Add media", ui::Icon::Add, L"Append video, images or audio to the timeline"};
        case Intent::Split: return {L"edit.split", L"Split", ui::Icon::Cut, L"Split at the playhead"};
        default: return {L"edit.delete", L"Delete", ui::Icon::Delete, L"Delete the selection"};
        }
    }
    const wchar_t* Unavailable(Intent op) {
        if (!TracksUsable()) return L"Wait for the timeline to load";
        const bool full = ed_.clips.size() >= kMaxClips;
        if (op == Intent::Add) return full ? L"The timeline has reached its clip limit" : nullptr;
        if (auto* item = SelItem()) {
            const auto* row = TrackOf(*item);
            if (!row || row->locked) return L"Unlock the track first";
            if (op == Intent::Split) {
                const double t = SnapFrame(CurTime());
                if (t < item->start + FrameDur() - 1e-6 || t > item->End() - FrameDur() + 1e-6)
                    return L"Move the playhead inside the selected item";
            } else if (selectedItems_.size() > 1) {
                for (auto& other : ed_.tr.items) if (SelectedItem(other.id) && (!TrackOf(other) || TrackOf(other)->locked))
                    return L"Unlock the selected tracks first";
            }
            return nullptr;
        }
        if (op == Intent::Delete) {
            if (ed_.multi ? ed_.ClipIndex(selClip_) < 0 : selSeg_ < 0 || selSeg_ >= int(ed_.clips.size()))
                return L"Select a clip or segment to delete";
            if (ed_.clips.size() == 1 || (MainGroup() && selectedMain_.size() >= ed_.clips.size()))
                return L"Keep at least one clip. Trim its edges instead.";
            return nullptr;
        }
        if (full) return L"The timeline has reached its clip limit";
        double t = ed_.multi ? CurTime() : EditPoint();
        int i = ed_.multi ? ed_.ClipAt(t) : SegAt(t);
        if (i < 0) return L"Move the playhead over a clip";
        double from = ed_.multi ? ClipStartT(i) : ed_.clips[i].in;
        double to = ed_.multi ? from + ed_.clips[i].Len() : ed_.clips[i].out;
        double minimum = RangeMinimum();
        return t - from < minimum || to - t < minimum ? L"Move the playhead away from the edge" : nullptr;
    }
    Panel::Btn ActionButton(Intent op) {
        auto c = CommandFor(op);
        return {c.icon, c.label, [this, op] {
            if (op == Intent::Add) AskAddClips(false);
            else if (op == Intent::Split) Split();
            else DeleteSelected();
        }, false, true, c.target, [this, op] { return Unavailable(op); }, c.action};
    }
    void ActionEntry(Menu& m, int id, Intent op, bool target = true) {
        auto c = CommandFor(op);
        m.Add(id, c.label, keys::First(c.action), target && !Unavailable(op));
    }

    float transportText_ = 1;
    void DescribeCanvas(std::vector<ui::Node>& out) override {
        if (!TracksUsable() || cinema_) return;
        auto button = [&](int id, const ui::Button& b, const wchar_t* name, const wchar_t* action = nullptr) {
            if (b.rect.right <= b.rect.left) return;
            auto& n = CanvasNode(out, id, ui::NodeRole::Button, name, b.rect);
            n.enabled = b.enabled;
            if (action) n.keys = keys::First(action);
        };
        button(20, playB_, player_.St().paused ? L"Play" : L"Pause", L"media.play_pause");
        auto command = [&](int id, const ui::Button& b, Intent op) {
            if (b.rect.right <= b.rect.left) return;
            auto c = CommandFor(op);
            auto& n = CanvasNode(out, id, ui::NodeRole::Button, c.label, b.rect);
            n.keys = keys::First(c.action);
            const auto why = Unavailable(op);
            n.enabled = !why;
            n.help = why ? why : c.target;
        };
        auto trim = [&](int id, const ui::Button& b, bool start) {
            if (b.rect.right <= b.rect.left) return;
            auto& n = CanvasNode(out, id, ui::NodeRole::Button, start ? L"Set in" : L"Set out", b.rect);
            const auto why = TrimUnavailable();
            n.enabled = !why;
            n.help = why ? why : start ? L"Trim start to the playhead" : L"Trim end to the playhead";
            if (CurrentTool() != kAudio || (IsAudioFile() && !BleepPage())) n.keys = keys::First(start ? L"edit.mark_in" : L"edit.mark_out");
        };
        trim(33, inB_, true);
        trim(34, outB_, false);
        command(22, splitB_, Intent::Split);
        command(21, mediaB_, Intent::Add);
        command(23, removeB_, Intent::Delete);
        button(24, addTrackB_, L"Add track");
        button(25, audioB_, L"Audio");
        button(26, endB_, L"Project duration");
        button(27, aspectB_, L"Canvas shape", L"edit.aspect");
        button(28, titleB_, L"Text");
        if (snapB_.enabled) {
            auto& n = CanvasNode(out, 30, ui::NodeRole::Toggle, L"Snap to nearby edges", snapB_.rect);
            n.on = snapOn_;
            n.keys = keys::First(L"edit.snap");
        }
        if (IsAudioFile()) {
            button(35, recordB_, RecordAction());
            button(36, markB_, L"Add or remove marker", L"edit.marker");
            button(37, loopB_, loopRange_ ? L"Stop looping" : L"Loop range");
            button(38, focusB_, L"Zoom to selection");
            button(39, fitB_, L"Fit timeline");
        }
        button(29, moreB_, L"More timeline tools");
        if (outputB_.enabled) {
            auto& n = CanvasNode(out, 31, ui::NodeRole::Button, L"Output settings", outputB_.rect);
            n.help = outputHint_; n.value = outputLength_ + L", " + outputMode_;
        }
        if (Dur() <= 0 || ruler_.right <= ruler_.left) return;
        auto& n = CanvasNode(out, 32, ui::NodeRole::Slider, L"Timeline playhead", ruler_);
        n.high = Dur(); n.now = std::clamp(CurTime(), 0., n.high);
        n.step = std::max(1e-6, FrameDur()); n.value = TimeText(n.now);
        n.help = L"Use arrows to step. Hold Shift for ten steps.";
    }
    void CanvasValue(int id, double value, const std::wstring&) override {
        if (id == 32 && TracksUsable() && drag_ == Drag::None) {
            SeekTo(value, true);
            Invalidate();
        }
    }

    // Reserve both time fields and the direct editing path first. Measure with
    // the active text size, not the current time (digits must not move buttons).
    void LayoutVideoActions(float width) {
        using namespace ui::Tok;
        ui::Painter p(nullptr, GetTheme(), DWrite());
        p.buttonTextSize = Body * transportText_;
        auto measure = [&](const wchar_t* name, wchar_t icon = 0) { return p.TextButtonWidth(name, icon); };
        const float time = std::ceil(p.MeasureText(Dur() >= 35999.99 ? L"88:88:88.8 / 88:88:88.8" :
            Dur() >= 3599.99 ? L"8:88:88.8 / 8:88:88.8" : L"88:88.88 / 88:88.88", p.buttonTextSize)) + S2;
        float x = playB_.rect.right + S1;
        float right = width - kPad;
        const float top = playB_.rect.top, bottom = playB_.rect.bottom;
        shortClock_ = false;
        clockRect_ = {x, top, x + time, bottom};
        x += time + S4;
        const float snap = std::max(measure(L"Snap on"), measure(L"Snap off"));
        const float more = measure(L"More tools", ui::Icon::ChevronDown);
        const float length = measure(L"Project duration", ui::Icon::ChevronDown);
        const float add = measure(L"Add media", ui::Icon::Add);
        const float split = measure(L"Split", ui::Icon::Cut);
        const float del = measure(L"Delete", ui::Icon::Delete);
        const float track = measure(L"Add track");
        const float trim = measure(L"Set in") + measure(L"Set out");
        const float room = right - x;
        compactTrim_ = room < trim + split + add + length + snap + more + 7*S1;
        shortMore_ = compactTrim_;
        const float moreW = shortMore_ ? measure(L"More") : more;
        const float lengthW = compactTrim_ ? measure(L"Duration") : length;
        // Reserve a named duration action even on long projects with enlarged text.
        const float minTools = measure(L"In") + measure(L"Out") + Ctl*2 + snap + moreW + 7*S1;
        briefTrim_ = room < trim + split + Ctl + lengthW + snap + moreW + 7*S1;
        auto place = [&](ui::Button& b, float left, float w) {
            if (w <= 0 || !TracksUsable() || cinema_) { b = {}; b.enabled = false; return; }
            b.enabled = true;
            b.rect = {left, top, left + w, bottom};
        };
        auto pin = [&](ui::Button& b, float w) { right -= w; place(b, right, w); right -= S1; };
        auto put = [&](ui::Button& b, float w) { place(b, x, w); x += w + S1; };
        pin(moreB_, moreW);
        pin(snapB_, snap);
        shortEnd_ = room < minTools + lengthW;
        pin(endB_, shortEnd_ ? measure(L"End") : lengthW);
        put(inB_, measure(briefTrim_ ? L"In" : L"Set in"));
        put(outB_, measure(briefTrim_ ? L"Out" : L"Set out"));
        put(splitB_, x + split + Ctl + S1 <= right ? split : Ctl);
        x += S1;
        put(mediaB_, x + add <= right ? add : Ctl);
        if (x + del <= right) put(removeB_, del);
        else place(removeB_, 0, 0);
        if (x + track <= right) put(addTrackB_, track);
        else place(addTrackB_, 0, 0);
        for (auto* b : {&audioB_, &aspectB_, &titleB_, &outputB_}) place(*b, 0, 0);
    }

    void ShowTarget(int tool) {
        durationFirst_ = false;
        if (CurrentTool() != tool) SetTool(tool);
        else RebuildPanel();
        ShowPanelStart();
        Invalidate();
    }

    void ClearVideoTarget() {
        selSeg_ = selJoint_ = -1;
        selClip_ = selId_ = mainAnchor_ = textEdit_ = 0;
        selectedMain_.clear();
        selectedItems_.clear();
        ShowTarget(kTrim);
    }

    void ShowLayerTarget() {
        auto* item = SelItem();
        const bool title = item && item->IsText() && selectedItems_.size() <= 1;
        if (!title || textEdit_ != item->id) textEdit_ = 0;
        ShowTarget(!item ? kTrim : title ? kText : kTracks);
    }

    std::wstring SelectionCaption() {
        if (auto* it = SelItem()) {
            const auto* row = TrackOf(*it);
            std::wstring title = row ? row->name : L"Layer";
            if (row && row->locked) title += L" (locked)";
            if (selectedItems_.size() > 1 && selectedItems_.contains(it->id))
                return title + Format(L"  ·  %zu selected", selectedItems_.size());
            return title + L"  ·  " + (it->IsText() ? L"Text" : NameOf(it->path)) + L"  ·  " + TimeText(it->dur);
        }
        if (selJoint_ >= 0) return Format(L"Transition after clip %d", selJoint_);
        if (MainGroup()) return Format(L"Main track  ·  %zu selected", selectedMain_.size());
        const int k = ed_.multi ? ed_.ClipIndex(selClip_) : selSeg_;
        if (k < 0 || k >= int(ed_.clips.size())) return {};
        const auto& c = ed_.clips[k];
        return Format(c.gap ? L"Gap %d" : ed_.multi ? L"Clip %d" : L"Segment %d", k + 1) +
               L"  ·  " + TimeText(ed_.multi ? c.Len() : c.out - c.in);
    }

    void DrawVideoContext(ui::Painter& p) {
        const auto& th = p.theme;
        const float font = ui::Tok::Caption * transportText_;
        auto row = D2D1::RectF(kPad, playB_.rect.bottom + 2, tl_.right - kPad, ruler_.top - 2);
        std::wstring selection = SelectionCaption();
        if (RangeOk()) {
            double d = ed_.multi ? rangeB_ - rangeA_ : SourceToSeq(ed_, rangeB_) - SourceToSeq(ed_, rangeA_);
            selection = L"Range  " + TimeText(d) + (selection.empty() ? L"" : L"   ·   " + selection);
        }
        const auto why = splitB_.hover ? Unavailable(Intent::Split) : removeB_.hover ? Unavailable(Intent::Delete) :
                         (inB_.hover || outB_.hover) ? TrimUnavailable() : nullptr;
        const bool dragging = !dropHint_.empty();
        if (dragging) selection = dropHint_;
        else if (why) selection = why;
        else if (selection.empty()) selection = L"Drag a clip edge to trim. Drop media on a track to insert.";
        const float reserve = std::min(tl_.right * .45f, std::ceil(p.MeasureText(outputLength_, font)) + 8);
        p.Text(selection, {row.left, row.top, row.right - reserve - 12, row.bottom}, font, dragging ? th.accent : th.textDim);
        p.Text(outputLength_, {row.right - reserve, row.top, row.right, row.bottom}, font, th.text, 2);
    }

    ui::Button recordB_, markB_, loopB_, focusB_, fitB_;
    enum class SoundPage { Mix, Effects, Bleep, Record };
    SoundPage audioPage_ = SoundPage::Mix;
    bool BleepPage() const { return audioPage_ == SoundPage::Bleep; }
    const wchar_t* RecordAction() const {
        return voPhase_ == 2 ? L"Stop recording" : voPhase_ == 1 ? L"Cancel count-in" : L"Voice-over";
    }
    void OpenRecording() {
        if (voPhase_) { StopVoiceOver(true); return; }
        StopListening();
        audioPage_ = SoundPage::Record;
        SetTool(kAudio);
        RebuildPanel(); Invalidate();
    }
    void FocusSelection() {
        if (!IsAudioFile()) return;
        if (!RangeOk()) { FocusSound(std::max(0, selSeg_)); return; }
        viewDur_ = std::clamp(1.15 * (rangeB_ - rangeA_), std::min(.02, Dur()), Dur());
        viewStart_ = std::clamp((rangeB_ + rangeA_ - viewDur_) / 2, 0., Dur() - viewDur_);
        fitView_ = viewDur_ >= Dur();
        Invalidate();
    }
    void LoopSelection() {
        if (!RangeOk()) return;
        StopListening();
        loopRange_ = !loopRange_;
        if (loopRange_) SeekTo(rangeA_, true);
        RebuildPanel(); Invalidate();
    }

    // Keep the clock and recording stop button stable. Put edits directly
    // above the ruler, dropping labels before moving tools into More.
    void LayoutActions(float width) {
        if (!IsAudioFile()) { LayoutVideoActions(width); return; }
        using namespace ui::Tok;
        ui::Painter p(nullptr, GetTheme(), DWrite());
        p.buttonTextSize = Body * transportText_;
        auto text = [&](const wchar_t* label, wchar_t icon = 0) { return p.TextButtonWidth(label, icon); };
        const float limit = width - kPad, height = playB_.rect.bottom - playB_.rect.top;
        float x = playB_.rect.right + S1, top = playB_.rect.top;
        auto put = [&](ui::Button& b, float w) {
            if (w <= 0 || !TracksUsable() || cinema_ || x + w > limit + .01f) {
                b = {}; b.enabled = false; return;
            }
            b.enabled = true;
            b.rect = {x, top, x + w, top + height};
            x += w + S1;
        };
        auto cmd = [&](Intent op) { auto c = CommandFor(op); return text(c.label, c.icon); };
        float clock = std::ceil(p.MeasureText(Dur() >= 3599.99 ? L"88:88:88.8 / 88:88:88.8" : L"88:88.88 / 88:88.88", p.buttonTextSize)) + S2;
        const float result = std::ceil(std::max(p.MeasureText(L"Output 88:88:88.8", Caption * transportText_, DWRITE_FONT_WEIGHT_SEMI_BOLD),
                                                p.MeasureText(L"Original quality", Caption * transportText_))) + S2;
        const float record = std::max({text(L"Voice-over", 0xE720), text(L"Cancel", 0xE71A), text(L"Stop", 0xE71A)});
        float more = text(L"More tools", ui::Icon::ChevronDown);
        const float minButtons = 2 * (Ctl + S1);
        shortMore_ = x + clock + S3 + cmd(Intent::Add) + record + 2 * S1 + more > limit;
        if (shortMore_) more = text(L"More");
        shortClock_ = x + clock + S3 + minButtons + more > limit;
        if (shortClock_) clock = std::ceil(p.MeasureText(L"88:88:88.8", p.buttonTextSize)) + S2;
        clock = std::min(clock, std::max(0.f, limit - x - S3 - minButtons - more));
        clockRect_ = {x, top, x + clock, top + height};
        x += clock + S3;
        bool labels = x + cmd(Intent::Add) + record + 2 * S1 + more <= limit;
        put(mediaB_, labels ? cmd(Intent::Add) : Ctl);
        put(recordB_, labels ? record : Ctl);
        const bool showOutput = x + more + S3 + result <= limit;
        const float room = limit - more - (showOutput ? S3 + result : 0);
        float add = text(L"Add track"), snap = std::max(text(L"Snap on"), text(L"Snap off"));
        put(addTrackB_, x + add + S1 <= room ? add : 0);
        put(snapB_, ed_.multi && x + snap + S1 <= room ? snap : 0);
        put(moreB_, more);
        x = limit - result;
        put(outputB_, showOutput ? result : 0);
        if (outputB_.enabled) { outputB_.rect.top -= S1; outputB_.rect.bottom += S1; }
        for (auto b : {&endB_, &aspectB_, &titleB_, &audioB_}) put(*b, 0);

        x = kPad - 4;
        top += height + 4;
        const float count = 6.f;
        briefTrim_ = x + text(L"Set in") + text(L"Set out") + S1 + count * (Ctl + S1) > limit;
        put(inB_, text(briefTrim_ ? L"In" : L"Set in"));
        put(outB_, text(briefTrim_ ? L"Out" : L"Set out"));
        float mark = text(L"Marker", 0xE7C1), loop = text(L"Loop", ui::Icon::Repeat);
        float focus = text(L"Zoom", ui::Icon::ZoomIn), fit = text(L"Fit", ui::Icon::FitPage);
        const float edits = cmd(Intent::Split) + cmd(Intent::Delete) + mark + loop + focus + fit;
        const bool full = x + edits + count * S1 <= limit;
        put(splitB_, full ? cmd(Intent::Split) : Ctl);
        put(removeB_, full ? cmd(Intent::Delete) : Ctl);
        put(markB_, full ? mark : Ctl);
        put(loopB_, full ? loop : Ctl);
        put(focusB_, full ? focus : Ctl);
        put(fitB_, full ? fit : Ctl);
    }

    void DrawSoundActions(ui::Painter& p) {
        auto draw = [&](ui::Button& b, const wchar_t* label, wchar_t icon, const wchar_t* hint, bool on = false) {
            if (b.rect.right <= b.rect.left) return;
            if (on) p.FillRound(b.rect, ui::Tok::RadiusSm, p.theme.selection);
            if (b.rect.right - b.rect.left <= ui::Tok::Ctl) p.IconButton(b, icon);
            else p.TextButton(b, label, ui::BtnKind::Subtle, icon);
            if (b.hover) p.Tooltip(hint, {(b.rect.left + b.rect.right) * .5f, b.rect.top});
        };
        draw(recordB_, voPhase_ == 2 ? L"Stop" : voPhase_ ? L"Cancel" : L"Voice-over", voPhase_ ? 0xE71A : 0xE720, RecordAction(), voPhase_ != 0);
        draw(markB_, L"Marker", 0xE7C1, L"Add or remove a marker at the playhead");
        loopB_.enabled = loopB_.rect.right > 0 && RangeOk();
        draw(loopB_, L"Loop", ui::Icon::Repeat, !RangeOk() ? L"Shift-drag a range to loop" : loopRange_ ? L"Stop looping" : L"Loop selected range", loopRange_);
        focusB_.enabled = focusB_.rect.right > 0 && (RangeOk() || SoundSource());
        draw(focusB_, L"Zoom", ui::Icon::ZoomIn, RangeOk() ? L"Zoom to range" : ed_.multi ? L"Shift-drag on the ruler to select a range" : L"Zoom to cut");
        draw(fitB_, L"Fit", ui::Icon::FitPage, L"Fit timeline");
    }

    void DrawActions(ui::Painter& p) {
        const auto& th = p.theme;
        auto draw = [&](ui::Button& b, Intent op) {
            if (b.rect.right <= b.rect.left) return;
            auto c = CommandFor(op);
            b.enabled = !Unavailable(op);
            if (b.rect.right - b.rect.left <= ui::Tok::Ctl) p.IconButton(b, c.icon);
            else p.TextButton(b, c.label, ui::BtnKind::Subtle, c.icon);
            if (b.hover) p.Tooltip(ActionButton(op).Help(), {(b.rect.left + b.rect.right) / 2, b.rect.top});
        };
        if (TracksUsable()) {
            auto trim = [&](ui::Button& b, bool start) {
                const auto why = TrimUnavailable();
                b.enabled = !why;
                p.TextButton(b, start ? (briefTrim_ ? L"In" : L"Set in") : (briefTrim_ ? L"Out" : L"Set out"), ui::BtnKind::Subtle);
                if (b.hover && !why) {
                    std::wstring label = start ? L"Trim start to playhead" : L"Trim end to playhead";
                    if (CurrentTool() != kAudio || (IsAudioFile() && !BleepPage())) label += L"  " + keys::First(start ? L"edit.mark_in" : L"edit.mark_out");
                    p.Tooltip(label, {b.rect.left, b.rect.top});
                }
            };
            trim(inB_, true);
            trim(outB_, false);
            if (IsAudioFile()) DrawSoundActions(p);
            else DrawVideoContext(p);
        }
        draw(mediaB_, Intent::Add);
        draw(splitB_, Intent::Split);
        draw(removeB_, Intent::Delete);
        if (endB_.enabled) p.TextButton(endB_, shortEnd_ ? L"End" : compactTrim_ ? L"Duration" : L"Project duration",
                                        ui::BtnKind::Subtle, compactTrim_ ? 0 : ui::Icon::ChevronDown);
        if (titleB_.enabled) p.TextButton(titleB_, L"Text", ui::BtnKind::Subtle, ui::Icon::Edit);
        if (audioB_.enabled) p.TextButton(audioB_, L"Audio", ui::BtnKind::Subtle, ui::Icon::Volume);
        if (snapB_.enabled) {
            if (snapOn_) p.FillRound(snapB_.rect, ui::Tok::RadiusSm, th.selection);
            p.TextButton(snapB_, snapOn_ ? L"Snap on" : L"Snap off", ui::BtnKind::Subtle);
            if (snapOn_) p.StrokeRound(snapB_.rect, ui::Tok::RadiusSm, th.accent);
        }
        if (moreB_.enabled) p.TextButton(moreB_, shortMore_ ? L"More" : L"More tools", ui::BtnKind::Subtle,
                                        shortMore_ ? 0 : ui::Icon::ChevronDown);
        if (moreB_.hover) p.Tooltip(L"More tools " + keys::First(L"menu"), {moreB_.rect.left, moreB_.rect.top});
        if (snapB_.hover) p.Tooltip(L"Align clips to nearby edges " + keys::First(L"edit.snap"), {snapB_.rect.left, snapB_.rect.top});
        if (endB_.hover) p.Tooltip(L"Project duration and export range", {endB_.rect.left, endB_.rect.top});
        if (outputB_.enabled) {
            auto r = outputB_.rect;
            if (outputB_.hover) p.FillRound(r, ui::Tok::RadiusSm, th.subtleHover);
            const float mid = (r.top + r.bottom) / 2;
            p.Text(outputLength_, {r.left, r.top, r.right, mid}, ui::Tok::Caption * transportText_, th.text, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            p.Text(outputMode_, {r.left, mid, r.right, r.bottom}, ui::Tok::Caption * transportText_, th.textDim, 1);
            if (outputB_.hover) {
                float w = std::min(p.MeasureText(outputHint_, ui::Tok::Caption) + 24, tl_.right - 8);
                p.Tooltip(outputHint_, {tl_.right - w / 2 - 4, r.top});
            }
        }
        if (maxScroll_ > 0) {
            float span = allTracks_.bottom - allTracks_.top;
            float ratio = span / (span + maxScroll_);
            float top = allTracks_.top + rowScroll_ * ratio;
            p.ScrollThumb({tl_.right - 12, top, tl_.right, top + span * ratio}, false);
        }
    }
    void WorkspaceMenu() {
        Menu m;
        if (IsAudioFile()) {
            ActionEntry(m, 1, Intent::Add);
            m.Add(19, L"Add or remove marker", keys::First(L"edit.marker"));
            if (SoundSource() || ed_.multi) {
                m.Add(25, loopRange_ ? L"Stop looping" : L"Loop range", nullptr, RangeOk());
                m.Add(26, RangeOk() ? L"Zoom to range" : L"Zoom to cut", nullptr, SoundSource() || RangeOk());
            }
        }
        else {
            m.Add(1, L"Append media…", keys::First(L"edit.add_clips"), !Unavailable(Intent::Add));
            m.Add(17, L"Insert at playhead…", keys::First(L"edit.insert_clip"), !Unavailable(Intent::Add));
        }
        ActionEntry(m, 3, Intent::Split);
        ActionEntry(m, 15, Intent::Delete);
        m.Add(2, L"Add track…");
        if (HasPicture()) {
            m.Add(4, L"Project duration and range…");
            m.Add(5, L"Canvas shape…", keys::First(L"edit.aspect"));
            m.Add(14, L"Full screen", keys::First(L"fullscreen"));
            m.Add(6, L"Add title", keys::First(L"edit.add_title"));
        }
        if (!IsSeq()) m.Add(7, L"Audio settings");
        m.Add(8, snapOn_ ? L"Turn snapping off" : L"Turn snapping on", keys::First(L"edit.snap"));
        m.Add(9, L"Fit timeline");
        if (!IsAudioFile() && !SelectionCaption().empty()) m.Add(18, L"Clear selection");
        m.Add(16, L"Export settings…");
        m.Separator();
        auto tools = Tools();
        auto& panels = m.Sub(L"Inspector");
        for (const auto& tool : tools)
            panels.Add(30 + tool.id, MenuLiteral(tool.label), tool.action ? keys::First(tool.action) : std::wstring{}, true, CurrentTool() == tool.id);
        Menu& rows = m.Sub(L"Track height");
        rows.Radio(10, L"Compact", preferredRow_ == 32); rows.Radio(11, L"Standard", preferredRow_ == 60); rows.Radio(12, L"Large", preferredRow_ == 84);
        if (HasPicture()) {
            Menu& quality = m.Sub(L"Preview quality");
            quality.Radio(20, L"Auto", !previewQuality_); quality.Radio(21, L"Full", previewQuality_ == 1);
            quality.Radio(22, L"Half", previewQuality_ == 2); quality.Radio(23, L"Quarter", previewQuality_ == 3);
            if (std::any_of(srcs_.begin(), srcs_.end(), Heavy)) {
                Menu& light = m.Sub(L"Light copies for scrubbing");
                light.Radio(24, L"When scrubbing is slow", !lightMode_); light.Radio(25, L"For all large clips", lightMode_ == 1); light.Radio(26, L"Never", lightMode_ == 2);
            }
        }
        Menu& used = m.Sub(L"Add from this project");
        for (int i = 0; i < (int)srcs_.size(); ++i) used.Add(100 + i, MenuLiteral(NameOf(srcs_[i].path)));
        if (CurrentTool() >= 0) m.Add(13, L"Hide properties");
        else m.Add(13, L"Show properties");
        POINT pos{LONG((canvasOrg_.x + moreB_.rect.left) * Scale()), LONG((canvasOrg_.y + moreB_.rect.bottom) * Scale())};
        ClientToScreen(Hwnd(), &pos);
        UINT id = m.Show(Hwnd(), pos);
        if (id == 1) AskAddClips(false);
        if (id == 17) AskAddClips(true);
        if (id == 18) ClearVideoTarget();
        if (id == 2) AddTrackMenu();
        if (id == 3) Split();
        if (id == 4) ProjectMenu();
        if (id == 5) AspectMenu();
        if (id == 6) AddText(kTextTitle);
        if (id == 7) SetTool(kAudio);
        if (id == 8) { snapOn_ = !snapOn_; CfgSetInt(L"edit.av.snap", snapOn_); }
        if (id == 19) ToggleMarker();
        if (id == 25) LoopSelection();
        if (id == 26) FocusSelection();
        if (id == 9) FitView();
        if (id >= 10 && id <= 12) { preferredRow_ = id == 10 ? 32.f : id == 11 ? 60.f : 84.f; panelHeight_ = 0; }
        if (id == 14) ToggleCinema();
        if (id == 16) SetTool(kExport);
        if (id >= 30 && id < 100) SetTool(int(id) - 30);
        if (id == 15) DeleteSelected();
        if (id == 13) SetTool(CurrentTool() < 0 ? kTrim : -1);
        if (id >= 24 && id <= 26) SetLightMode(int(id) - 24);
        if (id >= 20 && id <= 23) SetPreviewQuality(int(id) - 20);
        if (id >= 100 && id - 100 < srcs_.size()) AddClipFiles({srcs_[id - 100].path}, -1);
        Layout(CanvasSize()); RebuildPanel(); Invalidate();
    }

    bool ActionMouse(UINT msg, D2D1_POINT_2F pt) {
        if (drag_ != Drag::None || !TracksUsable()) return false;
        for (auto* b : {&inB_, &outB_, &mediaB_, &splitB_, &endB_, &moreB_, &removeB_, &titleB_, &audioB_, &snapB_, &outputB_, &recordB_, &markB_, &loopB_, &focusB_, &fitB_}) {
            if (b->rect.right <= b->rect.left) continue;
            if (!b->enabled) {
                if (b->rect.right > b->rect.left) {
                    bool over = msg != WM_MOUSELEAVE && ui::InRect(b->rect, pt);
                    if (over != b->hover || b->pressed) { b->hover = over; b->pressed = false; Invalidate(); }
                    if (over && msg != WM_MOUSEMOVE) return true;
                }
                continue;
            }
            bool hover = b->hover;
            if (b->Track(msg, pt)) {
                if (b == &recordB_) OpenRecording();
                if (b == &markB_) ToggleMarker();
                if (b == &loopB_) LoopSelection();
                if (b == &focusB_) FocusSelection();
                if (b == &fitB_) FitView();
                if (b == &inB_) MarkIn();
                if (b == &outB_) MarkOut();
                if (b == &mediaB_) AskAddClips(false);
                if (b == &splitB_) Split();
                if (b == &endB_) ProjectMenu();
                if (b == &moreB_) WorkspaceMenu();
                if (b == &outputB_) SetTool(kExport);
                if (b == &removeB_) DeleteSelected();
                if (b == &titleB_) AddText(kTextTitle);
                if (b == &audioB_) SetTool(kAudio);
                if (b == &snapB_) { snapOn_ = !snapOn_; CfgSetInt(L"edit.av.snap", snapOn_); RebuildPanel(); Invalidate(); }
                return true;
            }
            if (hover != b->hover || b->pressed) Invalidate();
            if (b->pressed) return true;
        }
        return false;
    }

    void SetPreviewQuality(int level) {
        previewQuality_ = std::clamp(level, 0, 3);
        Layout(CanvasSize());
        Invalidate();
    }
    void SetDisplayTarget(int w, int h) {
        int div = previewQuality_ <= 1 ? 1 : previewQuality_ == 2 ? 2 : 4;
        if (!previewQuality_ && tightMemory_) div = std::max(1, (std::max(w, h) + 959) / 960);
        player_.SetTargetSize(std::max(2, w / div) & ~1, std::max(2, h / div) & ~1);
    }

    bool cinema_ = false;
    WINDOWPLACEMENT originalPlacement_{sizeof(WINDOWPLACEMENT)};
    LONG_PTR originalStyle_ = 0;
    void ToggleCinema() {
        if (!HasPicture() || !TracksUsable() || JobRunning() || drag_ != Drag::None) return;
        HWND window = Hwnd();
        if (!TestMode()) {
            if (!cinema_) {
                MONITORINFO mon{sizeof(MONITORINFO)};
                if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &mon) ||
                    !GetWindowPlacement(window, &originalPlacement_)) return;
                originalStyle_ = GetWindowLongPtrW(window, GWL_STYLE);
                if (IsZoomed(window)) ShowWindow(window, SW_RESTORE);
                SetWindowLongPtrW(window, GWL_STYLE, (originalStyle_ & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE)) | WS_POPUP);
                RECT r = mon.rcMonitor;
                SetWindowPos(window, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                             SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER);
            } else {
                SetWindowLongPtrW(window, GWL_STYLE, originalStyle_);
                SetWindowPlacement(window, &originalPlacement_);
                SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER);
            }
        }
        cinema_ = !cinema_;
        SetCanvasOnly(cinema_);
        Layout(CanvasSize());
        if (cinema_) Note(L"Esc to leave full screen");
    }
