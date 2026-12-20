// Pluto - Quick Edit video editor: drafts, autosave, crash recovery and missing files.
// NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor` (members only). File format: edit_av_project.cpp.
//
// A draft (.plutoedit) holds the edit and where its files are, never the footage. It is written to a hidden folder beside
// the old draft and swapped in, so a full disk, a locked file or a cancel leaves the previous draft as it was.
// Voice-overs and freeze frames live in Pluto's own folder: a draft takes copies of them along ("<name> media").
// A file that can't be found keeps its clips: they play as black, are labelled, and wait until it is found again.

    std::wstring draftPath_;               // the draft this window writes ("" = none yet)
    EditFileRevision draftRev_;            // that file as this window last read or wrote it
    std::wstring draftFound_, draftFoundWhen_;   // a draft beside the opened video
    std::set<std::wstring> gone_;          // files of this edit that aren't there
    bool goneBusy_ = false;
    int testDraftFail_ = 0;                // tests: 1 = the disk is full halfway, 2 = cancelled
    std::string recovery_;                 // the text of a crashed session's edit ("" = none, or dealt with)
    std::wstring recoveryWhen_;
    bool autosaveChecked_ = false, autosaveOn_ = false, recoveryRead_ = false;
    int autosaveWrites_ = 0;
    std::wstring autosaveFile_;
    HANDLE lockH_ = INVALID_HANDLE_VALUE;
    struct SaveLane { std::mutex mx; std::atomic<uint64_t> latest{0}; };   // autosave writes in order, the last one counts
    std::shared_ptr<SaveLane> lane_ = std::make_shared<SaveLane>();

    static std::wstring FileWhen(const FILETIME& ft) {
        SYSTEMTIME st{}, lt{};
        FileTimeToSystemTime(&ft, &st);
        SystemTimeToTzSpecificLocalTime(nullptr, &st, &lt);
        return Format(L"%d-%02d-%02d %02d:%02d", lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute);
    }
    static DWORD WriteWhole(const std::wstring& path, const std::string& text, bool failHalfway = false) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return GetLastError();
        DWORD n = 0, e = ERROR_SUCCESS, want = DWORD(failHalfway ? text.size() / 2 : text.size());
        if (!WriteFile(h, text.data(), want, &n, nullptr)) e = GetLastError();
        else if (n != want) e = ERROR_DISK_FULL;
        else if (!FlushFileBuffers(h)) e = GetLastError();
        CloseHandle(h);
        return failHalfway && !e ? ERROR_DISK_FULL : e;
    }
    static std::wstring SaveProblem(DWORD e) {
        switch (e) {
        case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return L"there isn't enough space on the disk";
        case ERROR_ACCESS_DENIED: case ERROR_WRITE_PROTECT: return L"Pluto can't write to that folder or file. Choose another folder";
        case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: return L"another program is using the draft";
        case ERROR_REVISION_MISMATCH: return L"the draft changed while it was being saved. Try again";
        default: return SysErrorText(e);
        }
    }

    // ================================================================================== save
    // then(saved): UI thread, after the draft is safely on the disk or the save was given up.
    void SaveDraft(bool as = false, std::function<void(bool)> then = {}) override {
        auto done = [then](bool ok) { if (then) then(ok); };
        if (!probed_ || failed_) { Note(L"Still reading the file"); done(false); return; }
        if (JobRunning()) { Note(L"Wait for the current job to finish"); done(false); return; }
        if (voPhase_) { Note(L"Finish the voice-over before saving.", true); done(false); return; }
        std::wstring out = draftPath_;
        if (out.empty() || as) {
            if (TestMode()) { Note(L"(test) use x:save_draft <path>"); done(false); return; }
            std::wstring dir = DirOf(out.empty() ? srcPath_ : out), name = out.empty() ? Stem() + L".plutoedit" : NameOf(out);
            if (!PickPath(Hwnd(), L"Save draft", dir, name, L"Pluto draft", L"plutoedit", out)) { done(false); return; }
            WriteDraft(out, ReadEditFileRevision(out), done);   // replacing an existing one was confirmed in the dialog
            return;
        }
        auto now = ReadEditFileRevision(out);
        if (now.Valid() && draftRev_.Valid() && (!now.SameFile(draftRev_) || now.written != draftRev_.written || now.size != draftRev_.size)) {
            int a = Ask(L"Replace the newer draft?", NameOf(out) + L" was changed outside this window.", {L"&Replace", L"Save &as…"}, L"", nullptr, -1);
            if (a < 0) { done(false); return; }
            if (a == 1) { SaveDraft(true, then); return; }
        }
        WriteDraft(out, now, done);
    }

    void WriteDraft(const std::wstring& out, const EditFileRevision& expected, std::function<void(bool)> done) {
        if (!expected.Valid() && !expected.Missing()) { Note(L"Couldn't save the draft: " + SaveProblem(expected.error), true); done(false); return; }
        Sources ss = srcs_;
        Edits e = ed_;
        std::wstring file = srcPath_;
        auto rev = std::make_shared<EditFileRevision>();
        int fail = std::exchange(testDraftFail_, 0);
        RunJob(L"Saving the draft", [ss, e, file, out, expected, rev, fail](Job& job, std::wstring& err) {
            std::map<std::wstring, std::wstring> moved;
            if (DWORD x = TakeOwnMedia(ss, e, out, moved)) { err = SaveProblem(x); return false; }
            std::string text = SaveProject(file, ss, e, out, moved);
            std::wstring left;
            DWORD x;
            {
                EditSaveStage stage;
                x = stage.Create(out);
                if (!x) x = WriteWhole(stage.File(), text, fail == 1);
                if (fail == 2) job.Cancel();
                if (!x && job.Cancelled()) return false;
                if (!x) x = stage.Publish(out, expected, job, *rev);
                left = stage.Recovery();
            }
            if (!left.empty() && GetFileAttributesW((left + L"\\previous").c_str()) == INVALID_FILE_ATTRIBUTES) {
                DeleteFileW((left + L"\\edited.plutoedit").c_str());   // the edit is still open here: nothing to recover
                RemoveDirectoryW(left.c_str());
            }
            if (x == ERROR_RETRY) { err = L"the draft changed while it was being saved. The other version is in " + left; return false; }
            if (x) { err = SaveProblem(x); return false; }
            return true;
        }, [this, e, out, rev, done](bool ok, bool cancelled, const std::wstring& err) {
            // A quiet save may finish after the next edit. Its snapshot can
            // only satisfy a close request while it is still the current one.
            const bool current = ok && ed_ == e && !TimelineGesture();
            if (ok) {
                draftPath_ = out;
                draftRev_ = rev->Valid() ? *rev : ReadEditFileRevision(out);
                draftFound_.clear();
                if (current) History().MarkSaved();
                else History().MarkDirty();
                ScheduleAutosave();
                Note(current ? L"Draft saved · " + NameOf(out) : L"Draft saved. Newer edits are still unsaved.");
                Log(L"edit.av: draft saved %s", out.c_str());
                RebuildPanel(); Invalidate();
            } else if (cancelled) Note(L"The draft wasn't saved");
            else Note(L"Couldn't save the draft: " + err, true);
            done(current);
        }, JobFlags::Quiet);
    }

    // Recordings and freeze frames from Pluto's own folder go into "<draft> media" beside the draft.
    static DWORD TakeOwnMedia(const Sources& ss, const Edits& e, const std::wstring& out, std::map<std::wstring, std::wstring>& moved) {
        std::wstring own = ToLower(EditsDir()) + L"\\", dir = out.substr(0, out.find_last_of(L'.')) + L" media";
        std::vector<std::wstring> want;
        for (size_t i = 1; i < ss.size(); ++i)
            for (auto& c : e.clips) if (!c.gap && c.src == (int)i) { want.push_back(ss[i].path); break; }
        for (auto& it : e.tr.items) if (!it.IsText()) want.push_back(it.path);
        for (auto& p : want) {
            WIN32_FILE_ATTRIBUTE_DATA a{}, b{};
            if (ToLower(p).rfind(own, 0) != 0 || moved.count(p) || !GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) continue;
            if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return GetLastError();
            std::wstring name = NameOf(p), to = dir + L"\\" + name;
            bool there = false;
            for (int k = 2; GetFileAttributesExW(to.c_str(), GetFileExInfoStandard, &b); ++k) {
                there = a.nFileSizeLow == b.nFileSizeLow && a.nFileSizeHigh == b.nFileSizeHigh && !CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime);
                if (there) break;
                size_t dot = name.find_last_of(L'.');
                to = dir + L"\\" + name.substr(0, dot) + Format(L" (%d)", k) + (dot == std::wstring::npos ? L"" : name.substr(dot));
            }
            if (!there && !CopyFileW(p.c_str(), to.c_str(), TRUE)) {
                DWORD x = GetLastError();
                if (x != ERROR_FILE_EXISTS) DeleteFileW(to.c_str());
                return x;
            }
            moved[p] = to;
        }
        return ERROR_SUCCESS;
    }

    // ================================================================================== open
    void AskOpenDraft() {
        if (TestMode()) { Note(L"(test) use x:open_draft <path>"); return; }
        std::wstring path;
        if (PickMediaFile(Hwnd(), L"Open draft", DirOf(srcPath_), {}, {{L"Pluto drafts", L"*.plutoedit"}}, path)) OpenDraft(path);
    }
    // A draft of this video opens here (one undo step); a draft of another video gets its own window.
    void OpenDraft(const std::wstring& path) {
        if (!probed_ || failed_) { Note(L"Still reading the file"); return; }
        if (JobRunning()) { Note(L"Wait for the current job to finish"); return; }
        LoadDraft(path, true);
    }
    void OpenDraftWindow(const std::wstring& path, const ProjectFile& pf) {
        if (TestMode()) { Note(L"The draft belongs to " + NameOf(pf.file) + L" (another window)"); return; }
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --edit \"" + path + L"\"";
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
            Note(L"Can't open the draft: " + SysErrorText(GetLastError()), true);
            return;
        }
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Note(L"Opening " + NameOf(path) + L" in a new window");
    }

    struct Loaded { ProjectFile pf; std::vector<Probed> found; std::map<std::wstring, std::wstring> items; std::wstring problem; int changed = 0; bool anotherWindow = false; };
    // Worker: finds and reads the files of an edit. main = the opened video (source 0, already read).
    static Loaded FindProjectMedia(const std::string& text, const std::wstring& dir, const std::wstring& main, const std::wstring& name,
                                   const std::function<bool()>& cancelled, bool route = false) {
        Loaded l;
        if (auto r = ReadProject(text, l.pf); r != ProjectRead::Ok) { l.problem = ReadProblem(r, name); return l; }
        if (route && _wcsicmp(FindMedia(dir, l.pf.src[0].s.path, l.pf.src[0].rel).c_str(), main.c_str()) != 0) {
            l.anotherWindow = true;
            return l;
        }
        l.found.resize(l.pf.src.size());
        for (size_t i = 0; i < l.pf.src.size() && !cancelled(); ++i) {
            auto& want = l.pf.src[i];
            Probed& f = l.found[i];
            f.path = i == 0 ? main : FindMedia(dir, want.s.path, want.rel);
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (want.bytes >= 0 && !f.path.empty() && GetFileAttributesExW(f.path.c_str(), GetFileExInfoStandard, &a) &&
                (long long)((uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow) != want.bytes) ++l.changed;
            if (i == 0) f.ok = true;
            else if (!f.path.empty()) f.ok = ProbeClipFile(f.path, f.s, f.err, cancelled);
        }
        for (auto& [path, rel] : l.pf.itemRel) {
            if (cancelled()) break;
            l.items[path] = FindMedia(dir, path, rel);
        }
        return l;
    }

    void LoadDraft(const std::wstring& path, bool route = false) {
        if (voPhase_) { Note(L"Finish the voice-over before opening another draft.", true); return; }
        auto l = std::make_shared<Loaded>();
        auto rev = std::make_shared<EditFileRevision>();
        RunJob(L"Opening the draft", [l, rev, path, route, main = srcPath_](Job& job, std::wstring& e) {
            std::string text;
            *rev = ReadEditFileRevision(path);
            if (DWORD x = ReadDraftFile(path, text)) { e = L"Can't open " + NameOf(path) + L": " + SysErrorText(x); return false; }
            if (!rev->Valid() || !rev->Matches(ReadEditFileRevision(path))) {
                e = L"Couldn't verify the draft while reading it. Try opening it again.";
                return false;
            }
            *l = FindProjectMedia(text, DirOf(path), main, NameOf(path), [&job] { return job.Cancelled(); }, route);
            e = l->problem;
            return l->problem.empty() && !job.Cancelled();
        }, [this, l, path, rev, before = revision_](bool ok, bool cancelled, const std::wstring& e) {
            if (!ok || cancelled) { if (!cancelled) Note(e, true); return; }
            if (l->anotherWindow) { OpenDraftWindow(path, l->pf); return; }
            if (before != revision_ || TimelineGesture()) { Note(L"The timeline changed. Open the draft again.", true); return; }
            if (!ApplyProject(*l, L"Open draft")) return;
            draftFound_.clear();
            draftPath_ = path;
            draftRev_ = *rev;
            History().MarkSaved();
            if (l->pf.legacy) AskOldTail(*l);
            RebuildPanel(); Invalidate();
        });
    }

    // UI thread: the edit of a draft or a crashed session replaces the current one (one undo step). Nothing in it is
    // dropped: what can't be found stays as a missing file.
    bool ApplyProject(const Loaded& l, const std::wstring& label) {
        Edits e = l.pf.e;
        // Repair legacy 2.6.4 misrouted video without discarding the title row.
        for (auto& item : e.tr.items) {
            if (item.track >= 0 && item.track < (int)e.tr.tracks.size() && e.tr.tracks[item.track].Accepts(item.kind)) continue;
            if (item.IsText() || e.tr.Count(!item.Visual()) >= kMaxExtraPerKind) {
                Note(L"Check the track layout before opening this edit.", true);
                return false;
            }
            Track row;
            row.audio = !item.Visual();
            item.track = (int)e.tr.tracks.size();
            e.tr.tracks.push_back(row);
            RenumberTracks(e.tr);
        }
        // Reserve-backed source indices are shared with Undo and active workers.
        // Stage new slots without starting any work or mutating missing-file
        // state until the entire project can be accepted.
        const size_t first = srcs_.size();
        std::vector<int> map(l.pf.src.size(), 0);
        std::set<std::wstring> missing;
        for (size_t i = 1; i < map.size(); ++i) {
            const Probed& f = l.found[i];
            Source s = f.ok ? f.s : l.pf.src[i].s;
            if (!f.ok && !f.path.empty()) s.path = f.path;
            map[i] = SourceIndexOf(s.path);
            if (map[i] >= 0) continue;
            if (srcs_.size() >= kMaxSources) {
                srcs_.resize(first);
                Note(L"This edit uses more files than one timeline can hold.", true);
                return false;
            }
            if (!f.ok) missing.insert(s.path);
            map[i] = (int)srcs_.size();
            srcs_.push_back(std::move(s));
        }
        for (auto& c : e.clips) c.src = map[c.src];
        for (auto& it : e.tr.items) {
            auto at = l.items.find(it.path);
            if (it.IsText() || at == l.items.end()) continue;
            if (at->second.empty()) missing.insert(it.path); else it.path = at->second;
        }
        Edits before = ed_;
        ed_ = std::move(e);
        Normalize(ed_);
        if (ed_.clips.empty() || ed_.clips.size() > (size_t)kMaxClips) {
            srcs_.resize(first);
            ed_ = std::move(before);
            Note(L"This edit can't be opened: it has no usable clips.", true);
            return false;
        }
        gone_.insert(missing.begin(), missing.end());
        EnsureMedia();
        for (size_t i = first; i < srcs_.size(); ++i) {
            if (IsGone(srcs_[i].path)) media_[i].missing = true;
            else StartSourceMedia((int)i);
        }
        Edits after = ed_;
        PushUndo(label, [this, before] { ed_ = before; Applied(); }, [this, after] { ed_ = after; Applied(); });
        selClip_ = 0; selSeg_ = -1; selId_ = 0;
        MarkGoneSources();
        Applied();
        std::wstring note = ed_.multi ? Format(L"%zu clip%s", ed_.clips.size(), ed_.clips.size() == 1 ? L"" : L"s") : TimeText(CutTotal(ed_));
        if (!gone_.empty()) note += Format(L" · %zu file%s missing", gone_.size(), gone_.size() == 1 ? L"" : L"s");
        if (l.changed) note += Format(L" · %d file%s changed since the draft", l.changed, l.changed == 1 ? L"" : L"s");
        Note(label + L" · " + note, !gone_.empty());
        return true;
    }
    // Before 2.7 the video stopped with the main clips, whatever lay beyond them. Say so before anything is exported.
    void AskOldTail(const Loaded& l) {
        const double oldEnd = ed_.MainEnd();
        if (!l.pf.legacy || !ed_.multi || ed_.ContentEnd() < oldEnd + 1.0 / SeqFps(ed_)) return;
        int a = Ask(L"Keep the part after the main clips?",
                    L"This edit comes from an older Pluto, which ended the video at " + TimeText(oldEnd) + L" with the main clips. Titles, sound or layers go on until " +
                    TimeText(ed_.ContentEnd()) + L". The export now includes them.",
                    {L"&Keep it", L"&End with the clips"}, L"", nullptr, 0);
        if (a != 1) return;
        Change(L"End with the main clips", [oldEnd](Edits& e) {
            std::erase_if(e.tr.items, [&](const TrackItem& it) { return it.start >= oldEnd - 1e-3; });
            for (auto& it : e.tr.items) if (it.End() > oldEnd) it.dur = oldEnd - it.start;
        });
    }

    // ================================================================================== missing files
    bool IsGone(const std::wstring& path) const { return !gone_.empty() && gone_.count(path) > 0; }
    bool GoneClip(const Clip& c) const { return !gone_.empty() && !c.gap && IsGone(Src(c.src).path); }
    bool AnyGoneClip() const { return !gone_.empty() && std::any_of(ed_.clips.begin(), ed_.clips.end(), [this](const Clip& c) { return GoneClip(c); }); }
    // What the player and the sound mix can use: a missing clip is empty time, a missing layer isn't there.
    Edits Playable() const {
        Edits e = ed_;
        if (gone_.empty()) return e;
        if (e.multi)
            for (auto& c : e.clips) {
                if (!GoneClip(c)) continue;
                Clip g;
                g.id = c.id; g.src = c.src; g.gap = true; g.out = c.Len();
                c = g;
            }
        std::erase_if(e.tr.items, [this](const TrackItem& it) { return !it.IsText() && IsGone(it.path); });
        return e;
    }
    std::vector<std::wstring> EditFiles() const {
        std::vector<std::wstring> v;
        for (size_t i = 0; i < srcs_.size(); ++i)
            if (i == 0 || std::any_of(ed_.clips.begin(), ed_.clips.end(), [i](const Clip& c) { return !c.gap && c.src == (int)i; })) v.push_back(srcs_[i].path);
        for (auto& it : ed_.tr.items) if (!it.IsText()) v.push_back(it.path);
        return v;
    }
    // An image sequence is there when its first picture is.
    std::map<std::wstring, std::wstring> FirstFrames() const {
        std::map<std::wstring, std::wstring> m;
        for (auto& s : srcs_) if (s.seq && !s.seqFiles.empty()) m[s.path] = s.seqFiles.front();
        return m;
    }
    std::map<std::wstring, uint64_t> fileBytes_;   // sizes, for the export's estimate
    static std::set<std::wstring> FindGone(const std::vector<std::wstring>& files, const std::map<std::wstring, std::wstring>& at,
                                           std::map<std::wstring, uint64_t>* bytes = nullptr) {
        std::set<std::wstring> g;
        for (auto& f : files) {
            auto i = at.find(f);
            const std::wstring& p = i == at.end() ? f : i->second;
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (!p.empty() && !GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) g.insert(f);
            else if (bytes && i == at.end() && !p.empty()) (*bytes)[f] = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
        }
        return g;
    }
    void CheckMissing() { TakeGone(FindGone(EditFiles(), FirstFrames())); }
    // The same on a worker: a disconnected network drive can take seconds to answer.
    void WatchFiles() {
        if (goneBusy_ || closed_ || !probed_ || NowMs() - missingCheckedAt_ < 2000) return;
        missingCheckedAt_ = NowMs();
        goneBusy_ = true;
        threads_.emplace_back([this, files = EditFiles(), at = FirstFrames(), stop = bgStop_] {
            std::map<std::wstring, uint64_t> bytes;
            auto g = FindGone(files, at, &bytes);
            if (stop->load()) return;
            Post([this, g, bytes, files, stop] {
                goneBusy_ = false;
                if (closed_ || stop != bgStop_ || releasing_ || files != EditFiles()) return;
                if (bytes != fileBytes_) { fileBytes_ = bytes; if (CurrentTool() == kExport) RebuildPanel(); }
                TakeGone(g);
            });
        });
    }
    void MarkGoneSources() {
        EnsureMedia();
        for (size_t i = 0; i < srcs_.size(); ++i) media_[i].missing = IsGone(srcs_[i].path);
    }
    void TakeGone(const std::set<std::wstring>& now) {
        if (now == gone_) return;
        std::vector<std::wstring> back;
        for (auto& p : gone_) if (!now.count(p)) back.push_back(p);
        for (auto& p : back)
            if (int i = SourceIndexOf(p); i > 0 && srcs_[i].format.empty()) {   // came back, but was never read: do that first
                if (!JobRunning()) RelinkFile(p, p);
                return;
            }
        gone_ = now;
        MarkGoneSources();
        FilesChanged();
    }
    void FilesChanged() {
        std::erase_if(renders_, [](auto& r) { return r.second.failed; });
        feeder_.Clear();
        ovBmp_.clear();
        Applied();
    }

    // Points every use of a file at its new place; other missing files that lie beside it are found too.
    struct Relinked { std::wstring from; Probed p; };
    void RelinkFile(const std::wstring& from, const std::wstring& to) {
        if (JobRunning()) { Note(L"Wait for the current job to finish"); return; }
        auto list = std::make_shared<std::vector<Relinked>>();
        auto add = [&](const std::wstring& f, const std::wstring& t) { Relinked r; r.from = f; r.p.path = t; list->push_back(r); };
        add(from, to);
        for (auto& g : gone_) if (g != from) add(g, DirOf(to) + L"\\" + NameOf(g));
        RunJob(L"Reading the file", [list](Job& job, std::wstring& err) {
            for (size_t i = 0; i < list->size() && !job.Cancelled(); ++i) {
                Probed& p = (*list)[i].p;
                p.ok = ProbeClipFile(p.path, p.s, p.err, [&job] { return job.Cancelled(); });
                if (i == 0 && !p.ok) { err = L"Can't use " + NameOf(p.path) + L": " + p.err; return false; }
            }
            return !job.Cancelled();
        }, [this, list](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(err, true); return; }
            TakeRelinked(*list);
        });
    }
    void TakeRelinked(const std::vector<Relinked>& list) {
        int linked = 0;
        bool shorter = false;
        std::wstring refused;
        std::map<std::wstring, Source> found;
        for (auto& r : list) {
            if (!r.p.ok) continue;
            const Source& s = r.p.s;
            const int i = SourceIndexOf(r.from);
            bool fits = i < 0 || ((s.hasVideo || !srcs_[i].hasVideo) && (s.hasAudio || srcs_[i].hasVideo) && s.image == srcs_[i].image);
            for (auto& it : ed_.tr.items)
                if (!it.IsText() && it.path == r.from)
                    fits = fits && (it.kind == ItemKind::Audio ? s.hasAudio : s.hasVideo && s.image == (it.kind == ItemKind::Image));
            if (!fits) { if (refused.empty()) refused = NameOf(s.path); continue; }
            found[r.from] = s;
            gone_.erase(r.from);
            ++linked;
            if (i < 0) continue;
            if (!s.Endless() && s.duration < srcs_[i].duration - 0.05) shorter = true;
            srcs_[i] = s;
            EnsureMedia();
            if (i == 0) srcPath_ = s.path;
            else { media_[i] = SrcMedia{}; StartSourceMedia(i); }
        }
        if (!linked) { Note(refused + L" is a different kind of file", true); return; }
        MarkGoneSources();
        clipWave_.clear();
        Change(L"Relink", [&](Edits& e) {   // a shorter file also ends its clips earlier: undo brings them back
            for (auto& it : e.tr.items) {
                auto f = it.IsText() ? found.end() : found.find(it.path);
                if (f == found.end()) continue;
                const Source& s = f->second;
                it.path = s.path;
                it.w = s.width; it.h = s.height; it.srcAudio = s.hasAudio;
                it.fileDur = it.kind == ItemKind::Image ? 0 : s.duration;
                if (it.fileDur > 0) { it.in = std::min(it.in, std::max(0.0, it.fileDur - 0.1)); it.dur = std::min(it.dur, it.fileDur - it.in); }
            }
        });
        FilesChanged();
        Note((linked == 1 ? L"Found " + NameOf(found.begin()->second.path) : Format(L"Found %d files", linked)) +
             (gone_.empty() ? L"" : Format(L" · %zu still missing", gone_.size())) + (shorter ? L" · it is shorter than before" : L""), shorter);
    }
    void AskRelinkFile(const std::wstring& from) {
        if (TestMode()) { Note(L"(test) use x:relink_file <path>"); return; }
        std::wstring to, same = L"*." + ExtOf(from);
        if (PickMediaFile(Hwnd(), L"Find " + NameOf(from), {}, NameOf(from), {{same, same}, {L"All files", L"*.*"}}, to)) RelinkFile(from, to);
    }
    void PanelMissing(Panel& p) {
        if (gone_.empty()) return;
        p.Section(gone_.size() == 1 ? std::wstring(L"1 file is missing") : Format(L"%zu files are missing", gone_.size()));
        size_t n = 0;
        for (auto& g : gone_) {
            if (++n > 4) { p.Label(Format(L"… and %zu more", gone_.size() - 4)); break; }
            p.Label(NameOf(g) + L" · was in " + DirOf(g), false);
        }
        std::wstring first = *gone_.begin();
        p.Buttons({{0, L"Find file…", [this, first] { AskRelinkFile(first); }, true, true,
                    L"Choose " + NameOf(first) + L" in its new place. Other missing files in that folder are found too."}});
        p.Label(L"The clips stay in place. Until their files are found they play as black and can't be exported.");
    }
    void DrawGoneLabel(ui::Painter& p, const D2D1_RECT_F& box, double t) {
        if (gone_.empty()) return;
        std::wstring name;
        if (int k = ed_.multi ? ed_.ClipAt(t) : -1; k >= 0 && GoneClip(ed_.clips[k])) name = NameOf(Src(ed_.clips[k].src).path);
        for (auto& it : ed_.tr.items)
            if (!it.IsText() && it.Visual() && t >= it.start && t < it.End() && IsGone(it.path)) name = NameOf(it.path);
        if (name.empty()) return;
        name += L" is missing";
        float w = std::min(p.MeasureText(name, ui::Tok::Body) + 24, box.right - box.left), cx = (box.left + box.right) / 2, cy = (box.top + box.bottom) / 2;
        D2D1_RECT_F r{cx - w / 2, cy - 16, cx + w / 2, cy + 16};
        p.FillRound(r, ui::Tok::Radius, D2D1::ColorF(0, 0, 0, 0.7f));
        p.Text(name, {r.left + 12, r.top, r.right - 8, r.bottom}, ui::Tok::Body, D2D1::ColorF(1, 1, 1, 0.95f));
    }

    // ================================================================================== the Save menu in the header
    bool HasDrafts() const override { return true; }
    void ShowSaveMenu(POINT at) override {
        Menu m;
        const bool ready = probed_ && !failed_, has = !draftPath_.empty();
        const std::wstring key = keys::First(L"edit.save");
        m.Add(1, has ? L"Save " + NameOf(draftPath_) : std::wstring(L"Save draft…"), has ? key : keys::First(L"edit.save_draft"), ready);
        if (has) m.Add(2, L"Save draft as…", nullptr, ready);
        m.Add(3, L"Open draft…", keys::First(L"edit.open_draft"), ready);
        m.Separator();
        m.Add(4, SaveReplaces() ? L"Replace original…" : L"Choose output…", has ? std::wstring() : key, ready);
        switch (m.Show(Hwnd(), at)) {
        case 1: SaveDraft(); break;
        case 2: SaveDraft(true); break;
        case 3: AskOpenDraft(); break;
        case 4: Save(); break;
        }
    }
    bool DraftKey(UINT vk, bool ctrl, bool shift) {
        if (keys::Is(L"edit.save_draft", vk, ctrl, shift) || (!draftPath_.empty() && keys::Is(L"edit.save", vk, ctrl, shift))) { SaveDraft(); return true; }
        if (keys::Is(L"edit.open_draft", vk, ctrl, shift)) { AskOpenDraft(); return true; }
        return false;
    }

    // ================================================================================== autosave + recovery
    void AutosaveStart() {
        if (autosaveChecked_) return;
        autosaveChecked_ = true;
        const std::wstring draft = Context().draft;
        autosaveFile_ = ProjectPathFor(draft.empty() ? srcPath_ : draft);
        lockH_ = CreateFileW((autosaveFile_ + L".lock").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        autosaveOn_ = lockH_ != INVALID_HANDLE_VALUE;   // else: this file is open in another editor window (that one autosaves)
        if (!draft.empty()) LoadDraft(draft);
        std::wstring beside = draft.empty() ? DirOf(srcPath_) + L"\\" + Stem() + L".plutoedit" : std::wstring();
        threads_.emplace_back([this, proj = autosaveFile_, stop = bgStop_, mine = autosaveOn_, main = srcPath_, beside] {
            std::string text, d;
            std::wstring when, foundWhen, found;
            ProjectFile pf;
            if (mine) ReadDraftFile(proj, text, &when);
            if (!text.empty() && (ReadProject(text, pf) != ProjectRead::Ok || _wcsicmp(pf.file.c_str(), main.c_str()) != 0)) text.clear();
            if (!beside.empty() && !ReadDraftFile(beside, d, &foundWhen) && ReadProject(d, pf) == ProjectRead::Ok &&
                _wcsicmp(FindMedia(DirOf(beside), pf.src[0].s.path, pf.src[0].rel).c_str(), main.c_str()) == 0) found = beside;
            if (stop->load()) return;
            Post([this, text, when, found, foundWhen] {
                recoveryRead_ = true;
                if (closed_ || (text.empty() && found.empty())) return;
                recovery_ = text;
                recoveryWhen_ = when;
                if (draftPath_.empty()) { draftFound_ = found; draftFoundWhen_ = foundWhen; }
                if (!text.empty()) Log(L"edit.av: an autosaved edit from %s was found", when.c_str());
                if (CurrentTool() != kTrim) SetTool(kTrim);
                RebuildPanel();
            });
            SweepTempDir();
        });
    }
    void ScheduleAutosave() {
        if (!autosaveOn_ || !Hwnd()) return;
        BTimers()[Hwnd()] = this;
        SetTimer(Hwnd(), kSaveTimer, 1500, &AvEditor::BTimerProc);
    }
    void AutosaveNow() {
        if (!autosaveOn_ || closed_) return;
        if (!recoveryRead_ || TimelineGesture()) { ScheduleAutosave(); return; }   // an unread crash edit must not be overwritten or removed
        if (!recovery_.empty()) return;   // never overwrite the crashed session's edit before Restore / Discard
        if (!Dirty() || History().Count() == 0) { DropAutosave(); return; }   // nothing unsaved
        std::string text = SaveProject(srcPath_, srcs_, ed_);
        ++autosaveWrites_;
        threads_.emplace_back([proj = autosaveFile_, text, lane = lane_, id = ++lane_->latest] {
            std::lock_guard<std::mutex> l(lane->mx);
            if (lane->latest != id) return;
            std::wstring tmp = proj + L".tmp";
            if (DWORD x = WriteWhole(tmp, text)) { DeleteFileW(tmp.c_str()); Log(L"edit.av: autosave failed (%lu)", x); }   // the previous one stays
            else MoveFileExW(tmp.c_str(), proj.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        });
    }
    void DropAutosave() {
        threads_.emplace_back([proj = autosaveFile_, lane = lane_, id = ++lane_->latest] {
            std::lock_guard<std::mutex> l(lane->mx);
            if (lane->latest == id) DeleteFileW(proj.c_str());
        });
    }
    void PanelRecovery(Panel& p) {
        if (!recovery_.empty()) {
            p.Section(L"Unsaved edit found");
            p.Label(L"Pluto closed before your edit of this file was saved (" + recoveryWhen_ + L"). Restore it?", false);
            p.Buttons({{0, L"Restore", [this] { RestoreRecovery(); }, true, true, L"Bring the clips, cuts and settings back"},
                       {0, L"Discard", [this] { DiscardRecovery(); }, false, true, L"Forget it and start fresh"}});
        }
        if (!draftFound_.empty()) {
            p.Section(L"Draft of this video");
            p.Label(NameOf(draftFound_) + L" · saved " + draftFoundWhen_, false);
            p.Buttons({{0, L"Open draft", [this] { LoadDraft(draftFound_, true); }, recovery_.empty(), true, L"Continue where you left off"},
                       {0, L"Not now", [this] { draftFound_.clear(); RebuildPanel(); }, false, true, L"Start a new edit. The draft stays where it is."}});
        }
    }
    void DiscardRecovery() {
        recovery_.clear();
        DropAutosave();
        RebuildPanel();
        Note(L"Discarded the autosaved edit");
    }
    void RestoreRecovery() {
        if (recovery_.empty() || JobRunning()) return;
        auto l = std::make_shared<Loaded>();
        RunJob(L"Restoring the edit", [l, text = recovery_, main = srcPath_](Job& job, std::wstring& e) {
            *l = FindProjectMedia(text, DirOf(main), main, L"The autosaved edit", [&job] { return job.Cancelled(); });
            e = l->problem;
            return l->problem.empty() && !job.Cancelled();
        }, [this, l](bool ok, bool cancelled, const std::wstring& e) {
            if (!ok) { if (!cancelled) Note(e, true); return; }   // it stays offered
            if (!ApplyProject(*l, L"Restored the edit")) return;
            recovery_.clear();
            ScheduleAutosave();
            AskOldTail(*l);
            RebuildPanel();
        });
    }
    void AutosaveClose() {
        if (lockH_ != INVALID_HANDLE_VALUE) {
            // a clean close: nothing to recover (the user answered "Save changes?")
            ++lane_->latest;
            std::lock_guard<std::mutex> l(lane_->mx);
            if (recovery_.empty() && recoveryRead_) DeleteFileW(autosaveFile_.c_str());
            CloseHandle(lockH_);
            lockH_ = INVALID_HANDLE_VALUE;
        }
        if (Hwnd()) { KillTimer(Hwnd(), kSaveTimer); KillTimer(Hwnd(), kVoTimer); BTimers().erase(Hwnd()); }
    }

    // ================================================================================== tests
    bool DraftTestCommand(const std::wstring& cmd, const std::wstring& arg, const std::function<double(size_t)>& num, std::wstring& out) {
        if (cmd == L"save_draft") {
            WriteDraft(arg.empty() ? draftPath_ : arg, ReadEditFileRevision(arg.empty() ? draftPath_ : arg), [](bool) {});
            out = L"saving draft";
        } else if (cmd == L"save_draft_again") { SaveDraft(); out = L"saving draft"; }
        else if (cmd == L"open_draft") { OpenDraft(arg); out = L"opening draft"; }
        else if (cmd == L"draft_fail") { testDraftFail_ = (int)num(0); out = L"next draft save fails"; }
        else if (cmd == L"relink_file") {
            if (gone_.empty()) out = L"FAIL nothing is missing";
            else { RelinkFile(*gone_.begin(), arg); out = L"relinking"; }
        } else if (cmd == L"draft") {
            out = L"draft=" + NameOf(draftPath_) + Format(L" missing=%zu clips=%zu items=%zu end=%.3f dirty=%d recovery=%d", gone_.size(), ed_.clips.size(),
                         ed_.tr.items.size(), ed_.SeqLen(), Dirty() ? 1 : 0, recovery_.empty() ? 0 : 1) + L" found=" + NameOf(draftFound_);
            for (auto& g : gone_) out += L" [" + NameOf(g) + L"]";
        } else return false;
        return true;
    }
