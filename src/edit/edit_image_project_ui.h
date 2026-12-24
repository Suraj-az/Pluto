// Included in ImageEditor. Only the project explicitly chosen in this editor can
// receive recovery snapshots. No global list, startup scan or background service.
    ProjectBinding project_;
    bool recoveryOn_ = false, ownsBackup_ = false, recovered_ = false;
    bool separateOutput_ = false;
    bool EditsInProject() const override { return !project_.path.empty(); }
    bool NewCopyOnly() const override { return animated_ || pages_ > 1 || EditsInProject(); }
    bool NeedsRenderedCopy() const override { return EditsInProject() ? !separateOutput_ : Dirty(); }
    bool CanRename() const override { return !EditsInProject() && EditorWindow::CanRename(); }

    void ProjectPanel(Panel& p) {
        p.Label(L"Projects reference the unhidden original. They can include private labels and pasted pictures. Share a flattened image instead.");
        if (EditsInProject()) {
            p.Section(L"Current project");
            p.Label(NameOf(project_.path), false);
            p.Label(L"Original · " + NameOf(project_.sourcePath));
            p.Label(recovered_ ? L"Recovered edits · Save as a new project" : Dirty() ? L"Unsaved project edits" : L"Project saved");
            p.Buttons({{ui::Icon::Save, L"Save project", [this] { SaveDraft(); }, true},
                       {0, L"Save as…", [this] { SaveDraft(true); }}});
        } else {
            p.Buttons({{ui::Icon::Save, L"Save project…", [this] { SaveDraft(true); }, true}});
        }
        p.Buttons({{ui::Icon::Open, L"Open project…", [this] {
            std::wstring file;
            if (PickImageProject(Hwnd(), false, {}, file)) OpenImageProject(file);
        }}});
        if (!EditsInProject())
            p.Label(L"To resume, open the original image in Quick Edit and choose its .plutoimage file here. A moved or renamed original works if its contents match.");
        p.Buttons({{ui::Icon::Export, L"Export options", [this] { SetTool(tSaveOpts); }}});
        if (!EditsInProject()) return;
        p.Section(L"Recovery");
        if (project_.recoveryRevision.Valid() && !ownsBackup_) {
            p.Label(L"A recovery file is beside this project. Check the original and project before restoring the edits.");
            p.Buttons({{0, L"Recover as copy", [this] { OpenImageProject(project_.path, true); }},
                       {0, L"Discard", [this] {
                            if (Ask(L"Discard recovery?", L"This permanently deletes the recovery copy. The saved project stays unchanged.",
                                    {L"&Discard"}, L"", nullptr, -1) == 0) RemoveBackup(true);
                       }}});
        } else if (!recovered_) {
            p.Toggle(L"Recover this session", recoveryOn_, [this](bool on) { SetRecovery(on); });
            p.Label(L"Keep one file up to 48 MiB beside the project. Choose a private local folder outside sync folders. Saving the project, closing normally or switching this off removes the file. After a crash, recover or discard it here.");
            if (ownsBackup_) p.Label(L"Recovery file saved", false);
        }
    }

    void PrepareForClose() override {
        CancelDrag();
        FinishText();
        if (cropMode_) ApplyCrop();
    }
    JobWork CloseCleanup() override {
        if (!ownsBackup_) return {};
        auto binding = project_;
        ownsBackup_ = recoveryOn_ = false;
        return [binding](Job&, std::wstring& e) { return DiscardRecovery(binding, e); };
    }
    void SetRecovery(bool on) {
        if (!EditsInProject() || recovered_) return;
        if (JobRunning()) { Note(L"Wait for the current operation to finish"); RebuildPanel(); return; }
        if (on && project_.recoveryRevision.Valid() && !ownsBackup_) {
            Note(L"Resolve the existing recovery file first"); return;
        }
        recoveryOn_ = on;
        ScheduleRecovery(on && Dirty() ? 1500 : 0);
        if (!on && ownsBackup_) RemoveBackup(false);
        RebuildPanel();
    }
    void RemoveBackup(bool checkCandidate) {
        if (JobRunning() || !project_.recoveryRevision.Valid() || (!checkCandidate && !ownsBackup_)) return;
        auto b = std::make_shared<ProjectBinding>(project_);
        RunJob(L"Removing recovery", [b, checkCandidate](Job& j, std::wstring& err) {
            if (checkCandidate) {
                ImageProject found;
                if (!ReadProject(*b, found, true, j, err)) return false;
            }
            return j.BeginCommit() && DiscardRecovery(*b, err);
        }, [this](bool ok, bool, const std::wstring& err) {
            if (ok) {
                project_.recoveryRevision = {};
                ownsBackup_ = false;
                Note(L"Recovery discarded");
            } else Note(err, true);
            RebuildPanel();
        }, JobFlags::NoCancel);
    }

    void OnRecoveryTimer() override {
        if (!recoveryOn_ || !EditsInProject() || recovered_) return;
        if (JobRunning() || editId_ || drag_ != Drag::None || styleBefore_ || adjBefore_ || geoBefore_ || padBefore_) {
            ScheduleRecovery(1000);
            return;
        }
        if (!Dirty()) {
            if (ownsBackup_) RemoveBackup(false);
            return;
        }
        WriteImageProject(project_.path, true, {});
    }
    void SaveDraft(bool as = false, std::function<void(bool)> then = {}) override {
        if (!Ready() || JobRunning()) { Note(L"Finish the current operation first"); return; }
        std::wstring path = project_.path;
        if (as || path.empty() || recovered_) {
            if (!PickImageProject(Hwnd(), true, NameOf(project_.sourcePath), path)) return;
        }
        WriteImageProject(path, false, std::move(then));
    }
    void WriteImageProject(const std::wstring& file, bool recovery, std::function<void(bool)> then) {
        if (!Ready() || JobRunning() || file.empty() || !origCopy_.empty()) {
            if (!origCopy_.empty()) Note(L"Reopen the original before saving a project", true);
            return;
        }
        bool fresh = !EditsInProject() || _wcsicmp(project_.path.c_str(), file.c_str()) != 0;
        if ((recovered_ && !fresh) || (!fresh && project_.recoveryRevision.Valid() && !ownsBackup_)) {
            Note(L"Resolve the existing recovery or choose a new project name", true); return;
        }
        if (!recovery) {
            FinishText();
            if (cropMode_) ApplyCrop();
        }
        auto b = std::make_shared<ProjectBinding>(project_);
        if (fresh) { b->path = file; b->projectRevision = {}; b->recoveryRevision = {}; }
        auto doc = std::make_shared<ImageProject>();
        doc->state = st_;
        doc->source = src_;
        auto old = project_;
        bool cleanup = !recovery && ownsBackup_;
        auto cleanupError = std::make_shared<std::wstring>();
        RunJob(recovery ? L"Saving recovery" : L"Saving project",
            [b, doc, old, cleanup, cleanupError, recovery, fresh](Job& j, std::wstring& e) {
                if (!WriteProject(*b, *doc, recovery, j, e)) return false;
                if (cleanup && DiscardRecovery(old, *cleanupError) && !fresh) b->recoveryRevision = {};
                return true;
            }, [this, b, recovery, fresh, cleanupError, then = std::move(then)](bool ok, bool cancelled, const std::wstring& e) {
                if (ok) {
                    project_ = *b;
                    ownsBackup_ = recovery;
                    if (!recovery) {
                        recovered_ = false;
                        separateOutput_ = false;
                        if (fresh) recoveryOn_ = false;
                        ScheduleRecovery(0);
                        History().MarkSaved();
                        UpdateTitle();
                        Note(cleanupError->empty() ? L"Editable project saved" : *cleanupError, !cleanupError->empty());
                    }
                } else if (!cancelled) {
                    if (recovery) recoveryOn_ = false;
                    Note(e, true);
                }
                if (!recovery || CurrentTool() == tProject) RebuildPanel();
                Invalidate();
                if (then) then(ok);
            }, recovery ? JobFlags::Quiet : JobFlags::Overlay);
    }
    void OpenImageProject(const std::wstring& file, bool recovery = false) {
        if (!Ready() || JobRunning() || file.empty()) return;
        if (!origCopy_.empty()) { Note(L"Reopen the original before loading a project", true); return; }
        if (ownsBackup_) { Note(L"Save this project or turn off recovery before switching"); return; }
        if (Dirty() && Ask(L"Replace the current edit?", L"Opening the project clears the current edit and undo history.",
                           {L"&Open project"}, L"", nullptr, -1) != 0) return;
        auto b = std::make_shared<ProjectBinding>(project_);
        auto doc = std::make_shared<ImageProject>();
        b->path = file;
        const auto src = src_;
        RunJob(L"Opening project", [b, doc, recovery, src](Job& j, std::wstring& e) {
            if (!ReadProject(*b, *doc, recovery, j, e)) return false;
            if (src.rawW != doc->source.rawW || src.rawH != doc->source.rawH || src.orient != doc->source.orient) {
                e = L"Original dimensions or orientation changed"; return false;
            }
            return true;
        }, [this, b, doc, recovery](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled) return;
            if (!ok) { Note(err, true); return; }
            ScheduleRecovery(0);
            SetTool(tProject);
            ClearPrivacy();
            project_ = *b;
            recoveryOn_ = separateOutput_ = false;
            recovered_ = ownsBackup_ = recovery;
            SelectOnly(0);
            History().Clear();
            if (recovery) History().MarkDirty();
            st_ = std::move(doc->state);
            author_.clear(); copyright_.clear();
            before_ = {}; origObj_ = {}; live_ = {};
            cache_.Reset(); labelBounds_.clear();
            artwork_.clear();
            std::set<const Artwork*> seen;
            for (auto& o : st_.objs) {
                o.rev = ++g_rev;
                nextId_ = std::max(nextId_, o.id+1);
                if (o.art && seen.insert(o.art.get()).second) artwork_.push_back(o.art);
            }
            ++change_;
            pend_ = st_.g.crop;
            aspect_ = 0;
            Fit(false);
            MarkEstimate();
            UpdateTitle();
            RebuildPanel();
            Note(recovery ? L"Recovered edits. Save as a new project." : L"Editable project opened");
            Invalidate();
        });
    }
