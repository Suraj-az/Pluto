// Inside AvEditor. Project duration, the selected range and the viewport are independent.
    double rangeA_ = -1, rangeB_ = -1, rangeAnchor_ = 0, endDrag_ = -1;
    double oldA_ = -1, oldB_ = -1;
    bool loopRange_ = false;
    float panelHeight_ = 0, startHeight_ = 0, preferredRow_ = 60, rowScroll_ = 0, maxScroll_ = 0;
    int previewQuality_ = 0;
    ui::Button endB_, splitB_, mediaB_, moreB_, removeB_, audioB_, titleB_, snapB_;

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

    void ProjectPanel(Panel& p) {
        if (!TracksUsable() || !HasPicture()) return;
        p.Section(L"Project duration");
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
        POINT pos{}; GetCursorPos(&pos);
        auto id = m.Show(Hwnd(), pos);
        if (id >= 1 && id <= 3) SetEnd(ProjectEnd() + (id == 1 ? 5 : id == 2 ? 10 : 30));
        if (id == 4) SetEnd(0);
        if (id == 5) SetTool(kTrim);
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
        if (!HasPicture() || !TracksUsable()) return;
        if (RangeOk()) {
            float l = std::max(ruler_.left, TimeToX(rangeA_)), r = std::min(ruler_.right, TimeToX(rangeB_));
            if (r > l) {
                dc->FillRectangle({l, ruler_.top, r, ruler_.bottom}, p.Brush(p.theme.selection));
                dc->FillRectangle({l, ruler_.bottom - 2, r, ruler_.bottom}, p.Brush(p.theme.accent));
            }
        }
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
        if (msg == WM_LBUTTONDOWN && std::fabs(pt.y - tl_.top) <= 5) {
            drag_ = Drag::Divider; dragStart_ = pt; startHeight_ = tl_.bottom - tl_.top; return true;
        }
        if (HasPicture() && msg == WM_LBUTTONDOWN && ui::InRect({ruler_.left, ruler_.top, ruler_.right + 7, ruler_.bottom}, pt)) {
            if (wp & MK_SHIFT) {
                oldA_ = rangeA_; oldB_ = rangeB_;
                drag_ = Drag::Range;
                rangeAnchor_ = std::clamp(SnapFrame(XToTime(pt.x)), 0.0, Dur());
                return true;
            }
            if (std::fabs(TimeToX(Dur()) - pt.x) < 7) {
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
    std::wstring outputMode_, outputLength_, outputHint_;
    bool shortClock_ = false, shortMore_ = false;

    // Use the export panel's actual decision (including a marked range) when open.
    // The ordinary timeline reports what saving in the source format would do.
    void OutputSummary(double seconds, bool copy, bool videoOnly, const std::wstring& why) {
        outputLength_ = L"Output " + TimeText(seconds);
        outputMode_ = copy ? L"Original quality" : videoOnly ? L"Process audio" : L"Re-encode";
        if (copy) outputHint_ = HasPicture() ? L"Copies the original streams. Cuts can start at keyframes." :
                                               L"Copies the original sound without encoding.";
        else if (videoOnly) outputHint_ = L"Copies the video and encodes the edited sound.";
        else outputHint_ = why.empty() ? L"The selected export settings require encoding." : L"Encoding required for " + why;
    }

    void LayoutActions(float width) {
        using namespace ui::Tok;
        ui::Painter p(nullptr, GetTheme(), DWrite());
        const float top = playB_.rect.top, limit = width - kPad;
        float x = playB_.rect.right + S1;
        auto text = [&](const wchar_t* label, wchar_t icon = 0) { return p.TextButtonWidth(label, icon); };
        float more = text(L"More tools", ui::Icon::ChevronDown);
        // Reserve a whole time format, independent of playback position.
        float clock = std::ceil(p.MeasureText(Dur() >= 3599.99 ? L"88:88:88.8 / 88:88:88.8" : L"88:88.88 / 88:88.88", Body)) + S2;
        float result = std::ceil(p.MeasureText(L"Output 88:88:88.8", Caption, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + S2;
        shortClock_ = x + clock + more + result + S5 > limit;
        if (shortClock_) clock = std::ceil(p.MeasureText(L"88:88:88.8", Body)) + S2;
        shortMore_ = x + clock + more + result + S5 > limit;
        if (shortMore_) more = text(L"More");
        clockRect_ = {x, top, x + clock, top + Ctl};
        x += clock + S3;
        auto set = [&](ui::Button& b, float left, float w, bool show) {
            if (!show || !TracksUsable() || cinema_) { b = {}; b.enabled = false; return; }
            b.enabled = true;
            b.rect = {left, top, left + w, top + Ctl};
        };
        bool showOutput = x + more + S3 + result <= limit;
        set(outputB_, limit - result, result, showOutput);
        if (outputB_.enabled) { outputB_.rect.top -= S1; outputB_.rect.bottom += S1; }
        const float end = showOutput ? limit - result - S3 : limit;
        float snap = std::max(text(L"Snap on"), text(L"Snap off"));
        bool pinSnap = x + text(L"Add media", ui::Icon::Add) + snap + more + 3 * S1 <= end;
        const float room = end - more - (pinSnap ? snap + S1 : 0);
        bool overflow = false;
        auto next = [&](ui::Button& b, float w, bool wanted = true) {
            if (wanted && x + w + S1 > room) overflow = true;
            set(b, x, w, wanted && !overflow);
            if (wanted && !overflow) x += w + S1;
        };
        next(mediaB_, text(L"Add media", ui::Icon::Add));
        next(splitB_, text(L"Split", ui::Icon::Cut));
        next(addTrackB_, text(L"Add track"));
        next(removeB_, text(L"Delete", ui::Icon::Delete));
        next(audioB_, text(L"Audio", ui::Icon::Volume), !IsSeq());
        next(endB_, text(L"Duration", ui::Icon::ChevronDown), HasPicture());
        next(aspectB_, text(L"Original", 0xE799), HasPicture());
        next(titleB_, text(L"Text", ui::Icon::Edit), HasPicture());
        set(snapB_, x, snap, pinSnap);
        if (pinSnap) x += snap + S1;
        set(moreB_, x, more, true);
    }

    void DrawActions(ui::Painter& p) {
        const auto& th = p.theme;
        if (mediaB_.enabled) p.TextButton(mediaB_, L"Add media", ui::BtnKind::Subtle, ui::Icon::Add);
        if (splitB_.enabled) p.TextButton(splitB_, L"Split", ui::BtnKind::Subtle, ui::Icon::Cut);
        if (endB_.enabled) p.TextButton(endB_, L"Duration", ui::BtnKind::Subtle, ui::Icon::ChevronDown);
        if (removeB_.enabled) p.TextButton(removeB_, L"Delete", ui::BtnKind::Subtle, ui::Icon::Delete);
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
        if (endB_.hover) p.Tooltip(L"Change duration or export a range", {endB_.rect.left, endB_.rect.top});
        if (outputB_.enabled) {
            auto r = outputB_.rect;
            if (outputB_.hover) p.FillRound(r, ui::Tok::RadiusSm, th.subtleHover);
            const float mid = (r.top + r.bottom) / 2;
            p.Text(outputLength_, {r.left, r.top, r.right, mid}, ui::Tok::Caption, th.text, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            p.Text(outputMode_, {r.left, mid, r.right, r.bottom}, ui::Tok::Caption, th.textDim, 1);
            if (outputB_.hover) {
                float w = std::min(p.MeasureText(outputHint_, ui::Tok::Caption) + 24, tl_.right - 8);
                p.Tooltip(outputHint_, {tl_.right - w / 2 - 4, r.top});
            }
        }
        if (maxScroll_ > 0) {
            float span = allTracks_.bottom - allTracks_.top;
            float ratio = span / (span + maxScroll_);
            float top = allTracks_.top + rowScroll_ * ratio;
            p.FillRound({tl_.right - 7, top, tl_.right - 4, top + span * ratio}, 1.5f, p.theme.textDisabled);
        }
    }
    void WorkspaceMenu() {
        Menu m;
        m.Add(1, L"Add media…", keys::First(L"edit.add_clips"));
        m.Add(2, L"Add track…");
        m.Add(3, L"Split", keys::First(L"edit.split"));
        m.Add(15, L"Delete selection", keys::First(L"edit.delete"));
        if (HasPicture()) {
            m.Add(4, L"Project duration and range…");
            m.Add(5, L"Canvas shape…", keys::First(L"edit.aspect"));
            m.Add(14, L"Full screen", keys::First(L"fullscreen"));
            m.Add(6, L"Add title", keys::First(L"edit.add_title"));
        }
        if (!IsSeq()) m.Add(7, L"Audio settings");
        m.Add(8, snapOn_ ? L"Turn snapping off" : L"Turn snapping on", keys::First(L"edit.snap"));
        m.Add(9, L"Fit timeline");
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
        if (id == 2) AddTrackMenu();
        if (id == 3) Split();
        if (id == 4) ProjectMenu();
        if (id == 5) AspectMenu();
        if (id == 6) AddText(kTextTitle);
        if (id == 7) SetTool(kAudio);
        if (id == 8) { snapOn_ = !snapOn_; CfgSetInt(L"edit.av.snap", snapOn_); }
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
        for (auto* b : {&mediaB_, &splitB_, &endB_, &moreB_, &removeB_, &titleB_, &audioB_, &snapB_, &outputB_}) {
            if (!b->enabled) continue;
            bool hover = b->hover;
            if (b->Track(msg, pt)) {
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
