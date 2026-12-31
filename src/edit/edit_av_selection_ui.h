// Inside AvEditor. Copying clips stays local to this editor, so it cannot replace
// a user's files or text on the Windows clipboard.
    // Structural edits (including a multi-file drop) restore the matching timeline
    // selection and cursor. A slider adjustment must never seek the player.
    struct TimelineCursor {
        int item = 0, clip = 0, segment = -1, joint = -1;
        double time = 0, a = -1, b = -1;
        bool loop = false;
        std::set<int> group, main;
        int anchor = 0;
    };
    TimelineCursor CaptureCursorState() const {
        return {selId_, selClip_, selSeg_, selJoint_, CurTime(), rangeA_, rangeB_, loopRange_, selectedItems_, selectedMain_, mainAnchor_};
    }
    void RestoreCursorState(const TimelineCursor& s) {
        selId_ = ItemIndex(s.item) >= 0 ? s.item : 0;
        selClip_ = ed_.ClipIndex(s.clip) >= 0 ? s.clip : 0;
        selSeg_ = !ed_.multi && s.segment < (int)ed_.clips.size() ? s.segment : -1;
        selJoint_ = ed_.multi && s.joint < (int)ed_.clips.size() ? s.joint : -1;
        selectedItems_.clear();
        selectedMain_.clear();
        for (int id : s.main) if (ed_.ClipIndex(id) >= 0) selectedMain_.insert(id);
        mainAnchor_ = ed_.ClipIndex(s.anchor) >= 0 ? s.anchor : selClip_;
        for (int id : s.group) if (ItemIndex(id) >= 0) selectedItems_.insert(id);
        rangeA_ = s.a; rangeB_ = s.b; loopRange_ = s.loop;
        if (!RangeOk()) ClearRange();
        // If SyncPlayer replaced the EDL, its load options already carry the
        // cursor. An immediate second seek can race the previous file's events.
        if (pendingT_ >= 0) SeekTo(s.time, true);
        RebuildPanel(); Invalidate();
    }

    std::set<int> selectedItems_;
    std::vector<TrackItem> copiedItems_;
    std::vector<std::wstring> copiedRows_;
    std::vector<Clip> copiedClips_;
    std::set<int> selectedMain_;
    int mainAnchor_ = 0;
    bool MainGroup() const { return ed_.multi && selectedMain_.size() > 1 && selectedMain_.contains(selClip_); }
    bool MainSelected(int id) const { return id == selClip_ || (MainGroup() && selectedMain_.contains(id)); }
    void PickMain(int index, bool toggle, bool extend) {
        if (index < 0 || index >= (int)ed_.clips.size()) return;
        const int id = ed_.clips[index].id;
        const int anchor = ed_.ClipIndex(selectedMain_.contains(mainAnchor_) ? mainAnchor_ : selClip_);
        if (!selClip_) selectedMain_.clear();
        if (extend && selClip_ && anchor >= 0) {
            mainAnchor_ = ed_.clips[anchor].id;
            if (!toggle) selectedMain_.clear();
            for (int i = std::min(index, anchor); i <= std::max(index, anchor); ++i)
                selectedMain_.insert(ed_.clips[i].id);
            selClip_ = id;
        } else if (toggle) {
            if (SelClip()) selectedMain_.insert(selClip_);
            if (selectedMain_.erase(id)) selClip_ = selectedMain_.empty() ? 0 : *selectedMain_.begin();
            else { selectedMain_.insert(id); selClip_ = id; }
            mainAnchor_ = selClip_;
        } else {
            if (!MainSelected(id)) selectedMain_.clear();
            mainAnchor_ = selClip_ = id;
        }
        selectedItems_.clear();
        selId_ = 0; selSeg_ = selJoint_ = -1;
    }

    double MovingLength(int k) const {
        if (!MainGroup()) return ed_.clips[k].Len();
        double len = 0;
        for (auto& c : ed_.clips) if (MainSelected(c.id)) len += c.Len();
        return len;
    }
    bool MoveGroupTo(int slot) {
        auto ids = selectedMain_;
        int active = selClip_;
        bool changed = Change(L"Move clips", [&](Edits& e) {
            std::vector<Clip> picked;
            for (auto& c : e.clips) if (ids.contains(c.id)) picked.push_back(c);
            std::erase_if(e.clips, [&](const Clip& c) { return ids.contains(c.id); });
            slot = std::clamp(slot, 0, int(e.clips.size()));
            e.clips.insert(e.clips.begin() + slot, picked.begin(), picked.end());
        });
        if (changed) {
            selectedMain_ = std::move(ids);
            mainAnchor_ = selClip_ = active;
            RebuildPanel(); Invalidate();
        }
        return changed;
    }
    void StepMainGroup(int direction) {
        if (!MainGroup()) return;
        auto ids = selectedMain_;
        if (Change(L"Move selected clips", [&](Edits& e) {
            auto& a = e.clips;
            // Walk in movement order so each contiguous run moves by one slot.
            for (int j = 1; j < (int)a.size(); ++j) {
                int i = direction < 0 ? j : int(a.size()) - 1 - j;
                if (ids.contains(a[i].id) && !ids.contains(a[i + direction].id)) std::swap(a[i], a[i + direction]);
            }
        })) { selectedMain_ = std::move(ids); RebuildPanel(); Invalidate(); }
    }
    bool SelectedItem(int id) const {
        return selId_ == id || (selectedItems_.count(selId_) && selectedItems_.count(id));
    }
    bool AcceptRowEdit(const Edits& before) {
        for (int i = 0; i < (int)before.tr.tracks.size(); ++i) {
            const auto& row = before.tr.tracks[i];
            if (!row.locked) continue;
            if (i >= (int)ed_.tr.tracks.size() || ed_.tr.tracks[i].name != row.name) return false;
            auto a = before.tr.items.begin();
            auto b = ed_.tr.items.begin();
            auto belongs = [i](const TrackItem& item) { return item.track == i; };
            for (;;) {
                a = std::find_if(a, before.tr.items.end(), belongs);
                b = std::find_if(b, ed_.tr.items.end(), belongs);
                if (a == before.tr.items.end() || b == ed_.tr.items.end()) {
                    if (a != before.tr.items.end() || b != ed_.tr.items.end()) return false;
                    break;
                }
                if (!(*a == *b)) return false;
                ++a; ++b;
            }
        }
        return true;
    }
    void LockRow(int row) {
        if (row < 0 || row >= (int)ed_.tr.tracks.size()) return;
        bool lock = !ed_.tr.tracks[row].locked;
        Change(lock ? L"Lock track" : L"Unlock track", [=](Edits& e) { e.tr.tracks[row].locked = lock; });
    }

    bool GroupMove(double delta) {
        if (selectedItems_.size() < 2 || !selectedItems_.count(dragItem_)) return false;
        const auto& before = dragBefore_.tr.items;
        auto& items = ed_.tr.items;
        if (items.size() != before.size()) return true;
        double lo = -86400, hi = 86400;
        for (auto& item : before) {
            if (!selectedItems_.count(item.id)) continue;
            if (item.track < 0 || item.track >= (int)ed_.tr.tracks.size()) return true;
            if (ed_.tr.tracks[item.track].locked) return true;
            lo = std::max(lo, -item.start);
            for (auto& o : before) {
                if (o.track != item.track || selectedItems_.count(o.id)) continue;
                if (o.End() <= item.start + 1e-6) lo = std::max(lo, o.End() - item.start);
                else hi = std::min(hi, o.start - item.End());
            }
        }
        if (lo > hi) return true;
        for (size_t i = 0; i < items.size(); ++i)
            if (selectedItems_.count(items[i].id)) items[i].start = before[i].start + std::clamp(delta, lo, hi);
        Invalidate();
        return true;
    }
    // Use the actual screen ordering. Text, picture and sound have separate row lists.
    void SelectAdjacentRow(int direction) {
        if (!TracksUsable() || drag_ != Drag::None) return;
        const auto* current = SelItem();
        int from = current ? current->track : -1;
        if (rowR_.size() != ed_.tr.tracks.size() || from >= (int)rowR_.size()) return;
        auto rect = [&](int i) { return i < 0 ? tracks_ : rowR_[i]; };
        float y = rect(from).top, best = 1e9f;
        int dest = from, hit = 0;
        const double t = CurTime();
        for (int row = -1; row < (int)rowR_.size(); ++row) {
            float distance = (rect(row).top - y) * direction;
            if (distance <= 0 || distance >= best) continue;
            if (row < 0) {
                if ((ed_.multi ? ed_.ClipAt(t) : SegAt(t)) < 0) continue;
                hit = 0;
            } else {
                int id = 0;
                for (const auto& i : ed_.tr.items)
                    if (i.track == row && t >= i.start && t < i.End()) { id = i.id; break; }
                if (!id) continue;
                hit = id;
            }
            best = distance; dest = row;
        }
        if (dest == from) { Note(L"No more clips at the playhead in that direction"); return; }
        selectedItems_.clear(); selId_ = hit; selJoint_ = -1;
        selectedMain_.clear();
        selClip_ = dest < 0 && ed_.multi ? ed_.clips[ed_.ClipAt(t)].id : 0;
        selSeg_ = dest < 0 && !ed_.multi ? SegAt(t) : -1;
        auto r = rect(dest);
        if (r.top < allTracks_.top) rowScroll_ += r.top - allTracks_.top;
        else if (r.bottom > allTracks_.bottom) rowScroll_ += r.bottom - allTracks_.bottom;
        if (!IsAudioFile()) {
            if (dest < 0) ShowTarget(kTrim); else ShowLayerTarget();
        } else SetTool(dest < 0 ? kTrim : kTracks);
        Layout(CanvasSize()); RebuildPanel(); Invalidate();
    }

    int SelectedMain() const {
        if (ed_.multi) return ed_.ClipIndex(selClip_);
        if (selSeg_ >= 0 && selSeg_ < (int)ed_.clips.size()) return selSeg_;
        return SegAt(CurTime());
    }
    bool CopySelection(bool cut) {
        if (!TracksUsable() || drag_ != Drag::None) return false;
        std::vector<TrackItem> items;
        std::vector<std::wstring> rows;
        std::vector<Clip> clips;
        if (SelItem()) {
            for (auto& item : ed_.tr.items) if (SelectedItem(item.id)) {
                if (cut && ed_.tr.tracks[item.track].locked) { Note(L"Unlock the selected tracks first"); return false; }
                items.push_back(item);
                rows.push_back(ed_.tr.tracks[item.track].name);
            }
        } else {
            int i = SelectedMain();
            if (i < 0 || (cut && ed_.clips.size() == 1)) { Note(L"Select a removable clip first"); return false; }
            if (MainGroup()) {
                if (cut && selectedMain_.size() >= ed_.clips.size()) { Note(L"Keep at least one clip"); return false; }
                for (auto& c : ed_.clips) if (MainSelected(c.id)) clips.push_back(c);
            } else clips.push_back(ed_.clips[i]);
            if (!ed_.multi) selSeg_ = i;
        }
        copiedItems_ = std::move(items);
        copiedRows_ = std::move(rows);
        copiedClips_ = std::move(clips);
        if (cut) DeleteSelected();
        else Note(L"Copied within this project");
        return true;
    }
    void PasteMedia(bool duplicate = false, bool replace = false) {
        if (!TracksUsable() || drag_ != Drag::None) return;
        if (!copiedItems_.empty()) {
            auto items = copiedItems_;
            double first = items.front().start, end = 0;
            for (const auto& it : items) { first = std::min(first, it.start); end = std::max(end, it.End()); }
            auto planned = ed_.tr;
            std::set<int> ids;
            for (size_t i = 0; i < items.size(); ++i) {
                auto& it = items[i];
                it.track = TrackByName(copiedRows_[i]);
                it.start += (duplicate ? end : SnapFrame(CurTime())) - first;
                if (it.track < 0 || !planned.tracks[it.track].Accepts(it.kind) || planned.tracks[it.track].locked ||
                    FreeSlot(planned, it.track, it.start, it.dur) > it.start + 1e-6) {
                    Note(L"Choose free space on the original tracks"); return;
                }
                if (duplicate) it.detachedFrom = 0;
                it.id = planned.nextId++;
                ids.insert(it.id);
                planned.items.push_back(it);
            }
            if (Change(duplicate ? L"Duplicate layers" : L"Paste layers", [&](Edits& e) { e.tr = std::move(planned); })) {
                selectedItems_ = std::move(ids);
                selId_ = items.back().id; selClip_ = 0; selSeg_ = -1;
                SetTool(kTracks); RebuildPanel(); Invalidate();
            }
        } else if (!copiedClips_.empty()) {
            int i = SelectedMain();
            if (replace && (i < 0 || MainGroup() || copiedClips_.size() != 1)) {
                Note(L"Copy and select one clip to replace"); return;
            }
            if (!replace && ed_.clips.size() + copiedClips_.size() > kMaxClips) { Note(L"Timeline full"); return; }
            double at = ed_.multi ? CurTime() : SourceToSeq(ed_, CurTime());
            std::set<int> ids;
            int id = 0;
            if (Change(replace ? L"Replace clip" : duplicate ? L"Duplicate clips" : L"Paste clips", [&](Edits& e) {
                    EnterSequence(e);
                    int index = i;
                    if (duplicate) {
                        index = 0;
                        for (int j = 0; j < (int)e.clips.size(); ++j)
                            if (MainSelected(e.clips[j].id)) index = j + 1;
                    } else if (!replace) index = SplitForInsert(e, at);
                    auto copies = copiedClips_;
                    for (auto& c : copies) { c.id = e.nextClip++; ids.insert(c.id); }
                    copies.front().tin = {};
                    id = copies.front().id;
                    if (replace) e.clips[index] = copies.front();
                    else e.clips.insert(e.clips.begin() + index, copies.begin(), copies.end());
                })) {
                selId_ = 0; mainAnchor_ = selClip_ = id; selectedMain_ = std::move(ids);
                RebuildPanel(); Invalidate();
            }
        } else Note(L"Copy a clip within this project first");
    }

    void LeaveGap() {
        int k = SelectedMain();
        if (MainGroup()) {
            auto ids = selectedMain_;
            Change(L"Leave selected gaps", [&](Edits& e) {
                for (size_t i = 0; i < e.clips.size(); ++i) {
                    auto& c = e.clips[i];
                    if (!ids.contains(c.id) || c.gap) continue;
                    Clip gap;
                    gap.gap = true; gap.id = c.id; gap.src = c.src; gap.out = c.Len();
                    c = gap;
                    if (i + 1 < e.clips.size()) e.clips[i + 1].tin = {};
                }
            });
            return;
        }
        if (k < 0 || ed_.clips[k].gap) return;
        Change(L"Delete and leave gap", [&](Edits& e) {
            EnterSequence(e);
            auto& c = e.clips[k];
            Clip gap;
            gap.gap = true; gap.id = c.id; gap.src = c.src; gap.out = c.Len();
            c = gap;
            if (k + 1 < (int)e.clips.size()) e.clips[k + 1].tin = {};
        });
    }
    void RowMenu(D2D1_POINT_2F pt, int row) {
        if (row < 0 || row >= (int)ed_.tr.tracks.size()) return;
        const Track& track = ed_.tr.tracks[row];
        int item = 0;
        for (auto& it : ed_.tr.items) if (it.track == row && ui::InRect(ItemRect(it), pt)) { item = it.id; break; }
        if (!SelectedItem(item)) selectedItems_.clear();
        selId_ = item; selClip_ = 0; selSeg_ = -1;
        RebuildPanel(); Invalidate();
        Menu m;
        m.Add(1, track.locked ? L"Unlock track" : L"Lock track");
        m.Add(2, track.audio ? (track.off ? L"Unmute track" : L"Mute track") : (track.off ? L"Show track" : L"Hide track"));
        m.Separator();
        m.Add(3, L"Copy", keys::First(L"edit.clip_copy"), item != 0);
        m.Add(4, L"Cut", keys::First(L"edit.clip_cut"), item && !track.locked);
        m.Add(5, L"Paste at playhead", keys::First(L"edit.clip_paste"), !copiedItems_.empty() && !track.locked);
        m.Add(6, L"Duplicate", keys::First(L"edit.duplicate"), item && !track.locked);
        ActionEntry(m, 7, Intent::Delete, item != 0);
        ActionEntry(m, 8, Intent::Split, item != 0);
        POINT sp{}; GetCursorPos(&sp);
        const auto rev = revision_;
        const auto command = m.Show(Hwnd(), sp);
        if (revision_ != rev) return;
        switch (command) {
        case 1: LockRow(row); break;
        case 2: ToggleTrack(row); break;
        case 3: CopySelection(false); break;
        case 4: CopySelection(true); break;
        case 5: PasteMedia(); break;
        case 6: DuplicateClip(); break;
        case 7: DeleteSelected(); break;
        case 8: Split(); break;
        }
    }
