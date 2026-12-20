// Inside ArchiveEditor. Each row is one reversible item, including in a
// multiple-file drop. A replacement owns both the old and the new payload.
    struct Move {
        std::wstring from, to, backup, source;
    };
    using Moves = std::vector<Move>;
    using PrepareMoves = std::function<bool(Moves&, Job&, std::wstring&)>;
    Moves changes_;
    size_t review_ = 0;
    bool correctingHistory_ = false;

    std::wstring Relative(const std::wstring& path) const {
        return path.starts_with(content_ + L"\\") ? path.substr(content_.size() + 1) : L"";
    }
    std::wstring Description(const Move& m) const {
        auto old = Relative(m.from), dest = Relative(m.to);
        if (!m.backup.empty()) return L"Replace · " + dest + L" ← " + m.source;
        if (old.empty()) return L"Add · " + dest;
        if (dest.empty()) return L"Delete · " + old;
        return L"Rename · " + old + L" → " + dest;
    }
    // Moving a directory affects all descendants. An earlier row can be
    // restored independently only if no later change uses either endpoint.
    size_t Dependent(size_t row) const {
        auto overlaps = [](const std::wstring& a, const std::wstring& b) {
            size_t n = std::min(a.size(), b.size());
            return !_wcsnicmp(a.c_str(), b.c_str(), n) &&
                   (a.size() == b.size() || (a.size() > n ? a[n] : b[n]) == L'\\');
        };
        const auto& a = changes_[row];
        for (size_t i = changes_.size(); i-- > row + 1;) {
            const auto& b = changes_[i];
            if (overlaps(a.from, b.from) || overlaps(a.from, b.to) ||
                overlaps(a.to, b.from) || overlaps(a.to, b.to)) return i;
        }
        return SIZE_MAX;
    }
    void SelectChange(size_t i) {
        if (i >= changes_.size()) return;
        review_ = i;
        RebuildPanel();
    }
    void ChangesPanel(Panel& p) {
        if (changes_.empty()) {
            if (Dirty()) p.Label(L"Opening contents restored. Save to keep this version.");
            return;
        }
        review_ = std::min(review_, changes_.size() - 1);
        p.Section(Format(L"Review changes (%zu)", changes_.size()));
        p.Label(Dirty() ? L"Changes since opening · Unsaved edits" : L"Changes since opening · Saved");
        const size_t first = review_ / 24 * 24;
        std::vector<std::wstring> entries;
        for (size_t i = first; i < std::min(first + 24, changes_.size()); ++i)
            entries.push_back(Format(L"%zu · ", i + 1) + Description(changes_[i]));
        p.Dropdown(L"Changed items", entries, int(review_ - first),
                   [this, first](int i) { SelectChange(first + i); });
        if (changes_.size() > 24) p.Numbers({{L"Change", double(review_ + 1), 1, double(changes_.size()), 0, L"",
                    [this](double n) { SelectChange(size_t(n - 1)); }}});
        p.Label(Description(changes_[review_]), false);
        p.Buttons({{0, L"Previous", [this] { SelectChange(review_ - 1); }, false, review_ != 0},
                   {0, L"Next", [this] { SelectChange(review_ + 1); }, false, review_ + 1 < changes_.size()}});
        auto later = Dependent(review_);
        if (later != SIZE_MAX) p.Buttons({{0, Format(L"Review change %zu first", later + 1), [this, later] { SelectChange(later); }}});
        else p.Buttons({{ui::Icon::Undo, L"Revert this change", [this] {
            if (review_ >= changes_.size() || Dependent(review_) != SIZE_MAX) return;
            auto moves = std::make_shared<Moves>(1, changes_[review_]);
            ApplyMoves(L"Revert change", moves, review_, true);
        }}});
    }
    struct Refresh {
        std::vector<Node> rows;
        size_t files = 0;
        uint64_t bytes = 0;
        bool broken = false;
        bool Read(const std::wstring& root, const std::shared_ptr<ZipIndex>& index,
                  const std::set<std::wstring>& collapsed, Job& job) {
            TreeScan scan{root, index, collapsed, files, bytes, &job};
            scan.Scan(L"", 0, rows);
            return scan.complete && !job.Cancelled();
        }
    };
    void Adopt(Refresh& result) {
        ResetNavigation();
        collapsed_.clear();
        folded_.clear();
        nodes_.swap(result.rows);
        totalFiles_ = result.files;
        totalBytes_ = result.bytes;
        pendingClick_.clear();
        sel_.clear();
        ClampScroll();
        Invalidate();
    }
    // No workspace moves or directory enumeration on the window thread.
    // Record history only after the complete tree can be enumerated.
    void ApplyMoves(std::wstring label, std::shared_ptr<Moves> moves, size_t at, bool reverse,
                    PrepareMoves prepare = {}, int replay = 0, bool startRename = false) {
        if (correctingHistory_ || failed_) return;
        extraction_.reset(); outputRow_ = 0;
        auto result = std::make_shared<Refresh>();
        RunJob(label, [=, root = content_, index = index_](Job& job, std::wstring& error) {
            if (prepare && !prepare(*moves, job, error)) return false;
            if (moves->empty()) return false;
            struct Step { const std::wstring* from; const std::wstring* to; };
            std::vector<Step> steps;
            for (auto& m : *moves) {
                if (!m.backup.empty()) steps.push_back({&m.to, &m.backup});
                steps.push_back({&m.from, &m.to});
            }
            if (reverse) {
                std::reverse(steps.begin(), steps.end());
                for (auto& step : steps) std::swap(step.from, step.to);
            }
            size_t completed = 0;
            for (const auto& step : steps) {
                if (job.Cancelled()) break;
                if (!MoveFileExW(step.from->c_str(), step.to->c_str(), 0)) {
                    DWORD code = GetLastError();
                    error = code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS ?
                        L"That name is already in use. Choose another name." : SysErrorText(code);
                    break;
                }
                ++completed;
            }
            if (completed == steps.size()) {
                if (result->Read(root, index, {}, job) && job.BeginCommit()) return true;
                error = L"Could not verify the edited contents.";
            }
            while (completed) {
                const auto& step = steps[--completed];
                if (!MoveFileExW(step.to->c_str(), step.from->c_str(), 0)) result->broken = true;
            }
            return false;
        }, [this, moves, result, at, reverse, replay, label, startRename](bool ok, bool cancelled, const std::wstring& error) {
            if (!ok) {
                // Restore the history cursor without attempting a second
                // movement when an Undo or Redo could not be completed.
                correctingHistory_ = true;
                if (replay < 0) History().Redo();
                if (replay > 0) History().Undo();
                correctingHistory_ = false;
                if (result->broken) {
                    failed_ = true;
                    Note(L"Workspace recovery failed. Reopen the archive before saving.", true);
                } else if (!cancelled) Note(error.empty() ? L"Could not change these items." : error, true);
                RebuildPanel(); Invalidate();
                return;
            }
            if (reverse) changes_.erase(changes_.begin() + at, changes_.begin() + at + moves->size());
            else changes_.insert(changes_.begin() + at, moves->begin(), moves->end());
            review_ = at;
            if (!replay) PushUndo(label, [this, label, moves, at, reverse] {
                ApplyMoves(label, moves, at, !reverse, {}, -1);
            }, [this, label, moves, at, reverse] {
                ApplyMoves(label, moves, at, reverse, {}, 1);
            });
            Adopt(*result);
            for (const auto& m : *moves) {
                auto rel = Relative(reverse ? m.from : m.to);
                if (!rel.empty()) sel_.insert(rel);
            }
            if (startRename) StartRename(true);
            RebuildPanel();
        }, replay ? JobFlags::NoCancel : JobFlags::Overlay);
    }
    void StageChanges(std::wstring label, PrepareMoves prepare, bool startRename = false) {
        ApplyMoves(label, std::make_shared<Moves>(), changes_.size(), false, std::move(prepare), 0, startRename);
    }
    std::wstring NextSlot() { return Format(L"%s\\%u", trash_.c_str(), ++trashN_); }
    bool SingleFile() const {
        if (sel_.size() != 1) return false;
        for (const auto& item : Shown()) if (Selected(item)) return !item.dir;
        return false;
    }
    void Replace(const std::wstring& path, bool prepared = false) {
        if (failed_ || !SingleFile() || path.empty()) return;
        if (index_ && !prepared) { PrepareEdit(SelectedTop(), [this, path] { Replace(path, true); }); return; }
        auto target = Abs(*sel_.begin());
        StageChanges(L"Replace file", [path, target, slot = NextSlot(), work = work_](Moves& moves, Job& j, std::wstring& e) {
            auto incoming = slot + L"\\incoming";
            auto before = ReadEditFileRevision(path);
            if (!before.Valid() || IsDir(path) || ToLower(path).starts_with(ToLower(work) + L"\\") ||
                !CreateDirectoryW(slot.c_str(), nullptr)) {
                e = L"Choose one readable file outside the archive workspace."; return false;
            }
            if (!CopyTree(path, incoming, &j, e) || !before.Matches(ReadEditFileRevision(path))) {
                if (e.empty()) e = L"The replacement changed during copying.";
                DeleteTree(slot);
                return false;
            }
            moves.push_back({incoming, target, slot + L"\\original", NameOf(path)});
            return true;
        });
    }
