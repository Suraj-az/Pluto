// Inside ArchiveEditor. Resolve the current rows on a worker after the press
// crosses the drag threshold, or once for an explicit Copy command.
    void MemberMenu(bool keyboard = false) {
        Menu menu;
        menu.Add(1, L"Copy", keys::First(L"doc.copy"));
        menu.Add(2, L"Extract selected…");
        menu.Separator();
        menu.Add(3, L"Rename", L"F2", sel_.size() == 1);
        menu.Add(4, L"Delete", L"Delete");
        POINT pt{};
        if (keyboard) {
            RECT rc{};
            GetWindowRect(Hwnd(), &rc);
            pt = {(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
        } else GetCursorPos(&pt);
        switch (menu.Show(Hwnd(), pt)) {
        case 1: TransferSelection(); break;
        case 2: if (auto dir = PickFolder(L"Extract to"); !dir.empty()) Extract(false, dir); break;
        case 3: StartRename(); break;
        case 4: DeleteSelected(); break;
        }
    }

    struct Transfer {
        std::vector<filedrag::DragEntry> entries;
        std::vector<std::wstring> paths;
        HANDLE lease = INVALID_HANDLE_VALUE;
        std::wstring workspace;
        bool published = false;

        ~Transfer() { Release(); }
        void Release() {
            if (!workspace.empty()) {
                filedrag::ReleaseWorkspace(workspace, lease);
                if (!published) extract::RemoveStage(workspace);
                workspace.clear(); lease = INVALID_HANDLE_VALUE;
            }
        }

        bool Collect(const std::vector<Node>& rows, const std::vector<std::wstring>& selection,
                     const std::wstring& root, const std::shared_ptr<ZipIndex>& index, Job& job, std::wstring& error) {
            std::map<std::wstring, const Node*> selected;
            for (const auto& rel : selection) selected.emplace(rel, nullptr);
            for (const auto& row : rows) {
                if (job.Cancelled()) return false;
                auto it = selected.find(row.rel);
                if (it != selected.end()) it->second = &row;
            }
            std::set<std::wstring> names, tops, expanded;
            std::map<std::wstring, unsigned> next;
            std::vector<std::wstring> parts;
            uint64_t remaining = extract::kTotalBytes;
            size_t files = 0;
            uint64_t bytes = 0;
            TreeScan scan{root, index, expanded, files, bytes, &job};
            for (const auto& [rel, row] : selected) {
                if (!row || job.Cancelled()) return false;
                // Follow the preview's case-insensitive "name (2).ext" rule.
                auto name = row->name;
                auto dot = row->dir ? name.npos : name.rfind(L'.');
                if (dot == name.npos || !dot) dot = name.size();
                auto& suffix = next[ToLower(name)];
                while (!tops.insert(ToLower(name)).second)
                    name = row->name.substr(0, dot) + Format(L" (%u)", ++suffix + 1) + row->name.substr(dot);

                std::vector<Node> group{*row};
                if (row->dir) scan.Scan(rel, 1, group);
                if (!scan.complete) { error = L"Cannot read all items in " + rel; return false; }
                for (const auto& item : group) {
                    if (job.Cancelled()) return false;
                    auto target = name + item.rel.substr(rel.size());
                    if (entries.size() >= extract::kEntryLimit || item.size > remaining ||
                        !extract::SplitName(target, item.dir, parts) || !names.insert(ToLower(target)).second) {
                        error = L"Cannot safely transfer " + item.rel;
                        return false;
                    }
                    remaining -= item.size;
                    auto slot = item.sourceIndex;
                    if (index && index->prepared.count(ToLower(item.rel))) slot = SIZE_MAX;
                    entries.push_back({std::move(target), root + L"\\" + item.rel, item.dir, item.size, slot});
                }
            }
            return !entries.empty();
        }

        static DWORD CALLBACK Progress(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER,
                                       DWORD, DWORD, HANDLE, HANDLE, LPVOID user) {
            return static_cast<Job*>(user)->Cancelled() ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
        }

        static bool Write(const filedrag::DragEntry& item, const std::wstring& path, zipw::ZipReader* zr,
                          Job& job, std::wstring& error) {
            if (job.Cancelled()) return false;
            // An untouched ZIP file goes straight to the outgoing set. No
            // intermediate edit copy, even when the user picked a folder.
            if (item.sourceIndex != SIZE_MAX) {
                if (!zr || item.sourceIndex >= zr->Entries().size()) return false;
                auto tmp = extract::StageName(DirOf(path));
                if (tmp.empty()) return false;
                if (zr->ExtractTo(zr->Entries()[item.sourceIndex], tmp, error) && !job.Cancelled() &&
                    MoveFileW(tmp.c_str(), path.c_str())) return true;
                DeleteFileW(tmp.c_str());
                return false;
            }
            extract::DirectoryChain parent;
            if (!parent.Open(DirOf(item.raw))) return false;
            auto attrs = GetFileAttributesW(item.raw.c_str());
            auto before = ReadEditFileRevision(item.raw);
            if ((attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) || !before.Valid() ||
                uint64_t(before.size) != item.size) { error = L"The selected file changed. Select it again."; return false; }
            if (!CopyFileExW(item.raw.c_str(), path.c_str(), Progress, &job, nullptr, COPY_FILE_FAIL_IF_EXISTS)) {
                error = SysErrorText(GetLastError()); return false;
            }
            if (!before.Matches(ReadEditFileRevision(item.raw))) { error = L"The selected file changed."; return false; }
            return !job.Cancelled();
        }

        bool Snapshot(const filedrag::DragExtract& write, Job& job, std::wstring& error) {
            workspace = filedrag::NewWorkspace(lease);
            if (workspace.empty()) return false;
            const auto root = workspace + L"\\h";
            if (!CreateDirectoryW(root.c_str(), nullptr)) return false;
            for (const auto& entry : entries) {
                if (job.Cancelled()) return false;
                auto dest = root + L"\\" + entry.rel;
                extract::DirectoryChain parents;
                if (!parents.Open(DirOf(dest))) return false;
                if (entry.dir) {
                    if (!CreateDirectoryW(dest.c_str(), nullptr)) return false;
                } else if (!write(entry, dest, error)) return false;
                if (entry.rel.find(L'\\') == entry.rel.npos) paths.push_back(std::move(dest));
            }
            return !paths.empty() && !job.Cancelled();
        }
    };

    void TransferSelection(StartFileDrag start = {}) {
        auto selected = SelectedTop();
        bool drag = bool(start);
        if (selected.empty()) {
            if (drag) filedrag::Cancel(Hwnd());
            Note(L"Select files or folders first."); return;
        }
        const bool simulate = TestMode() || GetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD", nullptr, 0);
        const DWORD sequence = (drag || simulate) ? 0 : GetClipboardSequenceNumber();
        auto result = std::make_shared<Transfer>();
        auto count = selected.size();
        RunJob(drag ? L"Preparing files for dragging" : L"Copying selected items",
            [result, selection = std::move(selected), rows = catalog_, root = content_, index = index_, zr = zr_,
             hwnd = Hwnd(), drag, sequence, simulate, mark = mark_](Job& job, std::wstring& error) {
                if (!result->Collect(*rows, selection, root, index, job, error)) return false;
                size_t done = 0, total = 0;
                for (auto& entry : result->entries) if (!entry.dir) ++total;
                auto write = [&](const filedrag::DragEntry& entry, const std::wstring& dest, std::wstring& err) {
                    job.Progress(float(done++) / std::max<size_t>(1, total), entry.rel);
                    if (!Transfer::Write(entry, dest, zr.get(), job, err)) return false;
                    WriteZoneMark(dest, mark);
                    return true;
                };
                if (drag || simulate) {
                    if (!result->Snapshot(write, job, error)) { result->Release(); return false; }
                    if (!drag && GetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD_FAIL", nullptr, 0)) {
                        result->Release();
                        error = L"Clipboard unavailable."; return false;
                    }
                    return true;
                }
                return filedrag::CopyVirtual(hwnd, std::move(result->entries), write, sequence,
                                             [&job] { return job.Cancelled(); }, error);
            },
            [this, result, start = std::move(start), count](bool ok, bool cancelled, const std::wstring& error) {
                if (!ok) {
                    if (start) filedrag::Cancel(Hwnd());
                    if (!cancelled) Note(error.empty() ? L"Could not prepare the selection." : error, true);
                    return;
                }
                if (start) {
                    // Keep the lease through the whole OLE loop, including nested close.
                    Post([result, start] {
                        result->published = true;
                        start(std::move(result->paths));
                    });
                } else {
                    result->published = true;
                    Note(Format(L"Copied %zu item%s", count, count == 1 ? L"" : L"s"));
                }
            });
    }
