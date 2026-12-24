// Inside ArchiveEditor. Use the same checked member list and decoder as
// Copy and drag. Only reserve names during review. Never merge directories.
    struct Extraction {
        struct Root {
            std::wstring source, name, numbered;
            size_t first = 0, count = 0, files = 0;
            uint64_t bytes = 0;
            bool conflict = false, dir = false;
        };
        struct Totals {
            size_t roots = 0, files = 0, entries = 0;
            uint64_t bytes = 0;
            void Add(const Root& row) {
                ++roots; files += row.files; entries += row.count; bytes += row.bytes;
            }
        };
        Transfer list;
        std::wstring destination;
        std::vector<Root> roots;
        Totals keep, skip;
        uint64_t free = 0, id = 0;
        DWORD volume = 0;
        size_t renamed = 0;

        bool CheckFolder(extract::DirectoryChain& chain, uint64_t& space, std::wstring& error, bool review) {
            if (!chain.Open(destination)) {
                error = L"Choose an accessible destination without linked folders."; return false;
            }
            HANDLE h = CreateFileW(destination.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            BY_HANDLE_FILE_INFORMATION info{};
            bool ok = h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &info);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            auto fileId = (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
            if (!ok || !fileId || (!review && (fileId != id || volume != info.dwVolumeSerialNumber))) {
                error = L"The destination changed or cannot be verified. Choose it again."; return false;
            }
            ULARGE_INTEGER available{};
            if (!GetDiskFreeSpaceExW(extract::Join(destination, L"").c_str(), &available, nullptr, nullptr)) {
                error = L"Unable to check free space in the selected folder."; return false;
            }
            if (review) { id = fileId; volume = info.dwVolumeSerialNumber; }
            space = available.QuadPart;
            return true;
        }
        bool Plan(const std::wstring& content, Job& job, std::wstring& error) {
            extract::DirectoryChain chain;
            if (!CheckFolder(chain, free, error, true)) return false;
            std::set<std::wstring> reserved, originals;
            std::map<std::wstring, unsigned> suffix;
            auto& items = list.entries;
            for (size_t i = 0; i < items.size(); ++i) {
                if (job.Cancelled()) return false;
                const auto& item = items[i];
                if (item.rel.find(L'\\') == item.rel.npos) {
                    Root r;
                    r.first = i;
                    r.dir = item.dir;
                    r.source = item.raw.substr(content.size() + 1);
                    r.name = NameOf(item.raw);
                    auto lower = ToLower(r.name);
                    auto dot = r.dir ? r.name.npos : r.name.rfind(L'.');
                    if (dot == r.name.npos || !dot) dot = r.name.size();
                    bool duplicate = !originals.insert(lower).second;
                    r.numbered = r.name;
                    for (;;) {
                        if (job.Cancelled()) return false;
                        auto path = extract::Join(destination, r.numbered);
                        bool exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
                        if (!exists && GetLastError() != ERROR_FILE_NOT_FOUND) {
                            error = L"Could not check " + r.numbered + L" in this folder."; return false;
                        }
                        if (r.numbered == r.name) r.conflict = duplicate || exists;
                        if (!exists && reserved.insert(ToLower(r.numbered)).second) break;
                        auto n = ++suffix[lower] + 1;
                        if (n > 10000) { error = L"Too many conflicting names."; return false; }
                        r.numbered = r.name.substr(0, dot) + Format(L" (%u)", n) + r.name.substr(dot);
                        if (!extract::SafeComponent(r.numbered)) {
                            error = L"No usable numbered name for " + r.name; return false;
                        }
                    }
                    if (r.name != r.numbered) ++renamed;
                    roots.push_back(std::move(r));
                }
                if (roots.empty()) return false;
                auto& row = roots.back();
                ++row.count;
                if (!item.dir) { ++row.files; row.bytes += item.size; }
            }
            for (const auto& row : roots) {
                keep.Add(row);
                if (!row.conflict) skip.Add(row);
            }
            return !roots.empty();
        }
        struct Result {
            size_t files = 0, skipped = 0;
            std::vector<std::wstring> published;
            bool cleanupFailed = false;
        };
        bool Write(bool skipNames, zipw::ZipReader* zr, const std::string& mark, Job& job, Result& out, std::wstring& e) {
            extract::DirectoryChain destinationPins;
            uint64_t available = 0;
            if (!CheckFolder(destinationPins, available, e, false)) return false;
            const auto& totals = skipNames ? skip : keep;
            if (!totals.roots || totals.bytes > available) { e = L"Check space and conflicts before extracting."; return false; }
            out.skipped = roots.size() - totals.roots;
            auto target = [&](const Root& r) { return extract::Join(destination, skipNames ? r.name : r.numbered); };
            auto availableNames = [&] {
                for (const auto& r : roots) {
                    if (job.Cancelled()) return false;
                    if (skipNames && r.conflict) continue;
                    if (GetFileAttributesW(target(r).c_str()) != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_FILE_NOT_FOUND) {
                        e = L"The destination changed. Check names again."; return false;
                    }
                }
                return true;
            };
            if (!availableNames()) return false;
            struct Stage {
                std::wstring path;
                Result& result;
                ~Stage() { if (!path.empty() && !extract::RemoveStage(path)) result.cleanupFailed = true; }
            } stage{{}, out};
            auto temp = extract::StageName(destination);
            if (temp.empty() || !CreateDirectoryW(temp.c_str(), nullptr)) {
                e = L"Cannot create a temporary folder here. Choose a writable location."; return false;
            }
            stage.path = std::move(temp);
            extract::DirectoryChain pin;
            if (!pin.Pin(stage.path)) { e = L"Temporary folder unavailable."; return false; }
            size_t current = 0;
            for (const auto& r : roots) {
                if (skipNames && r.conflict) continue;
                for (size_t i = r.first; i < r.first + r.count; ++i) {
                    if (job.Cancelled()) return false;
                    const auto& item = list.entries[i];
                    auto path = extract::Join(stage.path, item.rel);
                    if (current % 16 == 0) job.Progress(.9f * current / totals.entries, item.rel);
                    ++current;
                    extract::DirectoryChain parents;
                    if (!parents.Open(DirOf(path))) { e = L"Cannot verify " + item.rel; return false; }
                    if (item.dir) {
                        if (!CreateDirectoryW(path.c_str(), nullptr)) { e = L"Cannot create " + item.rel; return false; }
                    } else if (!Transfer::Write(item, path, zr, job, e)) {
                        if (e.empty()) e = L"Could not extract " + item.rel;
                        return false;
                    }
                }
            }
            job.Progress(.92f, L"Checking extracted files");
            uint64_t remaining = totals.bytes;
            size_t entries = 0;
            if (!extract::InspectStage(stage.path, remaining, entries, 0) || entries != totals.entries || remaining) {
                e = L"The temporary contents could not be verified."; return false;
            }
            // Only now: the check above refuses files with extra streams.
            if (!mark.empty()) for (const auto& r : roots) {
                if (skipNames && r.conflict) continue;
                for (size_t i = r.first; i < r.first + r.count; ++i)
                    if (!list.entries[i].dir) WriteZoneMark(extract::Join(stage.path, list.entries[i].rel), mark);
            }
            if (!availableNames() || !job.BeginCommit()) return false;
            // One exclusive move per top-level item. Never overwrite or
            // silently change a reviewed path. Report any committed prefix.
            for (const auto& r : roots) {
                if (skipNames && r.conflict) continue;
                auto path = target(r);
                if (!MoveFileExW(extract::Join(stage.path, list.entries[r.first].rel).c_str(), path.c_str(), 0)) {
                    DWORD code = GetLastError();
                    e = L"Stopped at " + NameOf(path) + L". " + SysErrorText(code); return false;
                }
                out.published.push_back(std::move(path));
                out.files += r.files;
            }
            return true;
        }
    };
    std::shared_ptr<Extraction> extraction_;
    std::shared_ptr<Extraction::Result> extracted_;
    size_t outputRow_ = 0;
    bool skipNames_ = false;

    void Extract(bool all, const std::wstring& destDir) {
        if (JobRunning() || failed_ || destDir.empty()) return;
        std::vector<std::wstring> rels;
        if (all) { for (const auto& n : nodes_) if (!n.depth) rels.push_back(n.rel); }
        else rels = SelectedTop();
        if (rels.empty()) { Note(L"Select something to extract."); return; }
        auto plan = std::make_shared<Extraction>();
        plan->destination = destDir;
        RunJob(L"Checking destination", [plan, rels = std::move(rels), rows = catalog_, root = content_, index = index_]
               (Job& job, std::wstring& e) {
            if (ToLower(extract::Join(plan->destination, L"")).starts_with(ToLower(DirOf(root)) + L"\\")) {
                e = L"Choose a folder outside the archive workspace."; return false;
            }
            return plan->list.Collect(*rows, rels, root, index, job, e) && plan->Plan(root, job, e);
        }, [this, plan](bool ok, bool cancelled, const std::wstring& e) {
            if (ok) {
                extraction_ = plan;
                extracted_.reset();
                outputRow_ = 0;
                skipNames_ = false;
                RebuildPanel(); Invalidate();
            } else if (!cancelled) Note(e.empty() ? L"Cannot review these items." : e, true);
        });
    }
    void CloseExtraction() { extraction_.reset(); outputRow_ = 0; RebuildPanel(); Invalidate(); }
    void ConfirmExtraction() {
        auto plan = extraction_;
        if (!plan || JobRunning()) return;
        auto result = std::make_shared<Extraction::Result>();
        RunJob(L"Extracting files", [plan, result, zr = zr_, skip = skipNames_, mark = mark_](Job& job, std::wstring& e) {
            return plan->Write(skip, zr.get(), mark, job, *result, e);
        }, [this, result](bool ok, bool cancelled, const std::wstring& e) {
            auto message = Format(L"%zu file%s in %zu item%s extracted · %zu skipped", result->files, S(result->files),
                                  result->published.size(), S(result->published.size()), result->skipped);
            if (!ok) message += cancelled ? L" · Cancelled" : L" · " + e;
            if (result->cleanupFailed) message += L" · Temporary folder needs cleanup.";
            extracted_ = result;
            CloseExtraction();
            Note(message, !ok || result->cleanupFailed);
        });
    }
    void ExtractPanel(Panel& p) {
        auto& a = *extraction_;
        auto& totals = skipNames_ ? a.skip : a.keep;
        p.Section(L"Review extraction");
        p.Label(L"Output · Unpacked files and folders");
        p.Label(L"To · " + a.destination, false);
        p.Label(Format(L"%zu file%s · %s needed · %s available", totals.files, S(totals.files), FormatSize(totals.bytes).c_str(),
                       FormatSize(a.free).c_str()));
        p.Dropdown(L"Name conflicts", {L"Keep both (number copies)", L"Skip existing items"}, int(skipNames_),
                   [this](int i) { skipNames_ = i == 1; RebuildPanel(); });
        p.Label(Format(L"%zu top-level item%s · %zu %s", totals.roots, S(totals.roots),
                       skipNames_ ? a.roots.size() - totals.roots : a.renamed, skipNames_ ? L"skipped" : L"renamed"));
        p.Buttons({{ui::Icon::Export, L"Extract now", [this] { ConfirmExtraction(); }, true,
                    totals.roots > 0 && totals.bytes <= a.free},
                   {0, L"Cancel", [this] { CloseExtraction(); }}});
        p.Label(L"Existing folders are never merged. A conflict applies to the entire selected folder.");
        p.Numbers({{L"Output item", double(outputRow_ + 1), 1, double(a.roots.size()), 0, L"",
                    [this](double n) { outputRow_ = size_t(n - 1); RebuildPanel(); }}});
        outputRow_ = std::min(outputRow_, a.roots.size() - 1);
        auto& item = a.roots[outputRow_];
        p.Label(L"From · " + item.source);
        p.Label(skipNames_ && item.conflict ? L"Skipped" : L"Save as · " + (skipNames_ ? item.name : item.numbered), false);
        if (totals.bytes > a.free) p.Label(L"Insufficient free space.", false);
        if (!totals.roots) p.Label(L"All selected items would be skipped.", false);
    }
    void ExtractResult(Panel& p) {
        if (!extracted_ || extracted_->published.empty()) return;
        const auto& output = extracted_->published;
        p.Section(Format(L"Extracted %zu file%s", extracted_->files, S(extracted_->files)));
        if (output.size() > 1)
            p.Numbers({{L"Saved item", double(outputRow_ + 1), 1, double(output.size()), 0, L"",
                        [this](double n) { outputRow_ = size_t(n - 1); RebuildPanel(); }}});
        p.Label(output[std::min(outputRow_, output.size() - 1)]);
    }
