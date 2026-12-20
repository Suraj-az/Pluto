// Included inside CopyReview. The entire batch holds only names, source revisions
// and dimensions. The selected thumbnail and one encoder are the only live images.
    struct BatchRow {
        EditFileRevision source;
        std::wstring destination, reason;
        UINT width = 0, height = 0;
        bool saved = false;
    };
    std::vector<BatchRow> rows_;
    int quality_ = 85, customSide_ = 1600, limitKB_ = 500;
    bool strip_ = true, fit_ = false, planning_ = false, retry_ = false;
    unsigned planId_ = 0;
    int LongSide() const {
        return size_ == 0 ? 1080 : size_ == 1 ? 2048 : size_ == 3 ? customSide_ : 0;
    }
    std::wstring Dimensions(const BatchRow& row) const {
        if (!row.width) return L"";
        const double k = LongSide() ? std::min(1., double(LongSide()) / std::max(row.width, row.height)) : 1;
        return Format(L"%d × %d", std::max(1, (int)std::lround(k * row.width)), std::max(1, (int)std::lround(k * row.height)));
    }
    void PlanBatch() {
        if (pack_ || planning_ || files_.empty()) return;
        planning_ = true;
        auto rows = std::make_shared<std::vector<BatchRow>>(files_.size());
        RunJob(L"Checking names", [rows, files = files_, format = format_, wic = WIC(), expected = expected_, original = Path()]
                (Job& job, std::wstring&) {
            std::set<std::wstring> taken;
            for (size_t i = 0; i < files.size(); ++i) {
                if (job.Cancelled()) return false;
                const auto& path = files[i].path;
                auto& row = (*rows)[i];
                row.source = ReadEditFileRevision(path);
                if (!row.source.Valid()) { row.reason = L"Cannot read this file."; continue; }
                if (path == original && expected.Valid() && !expected.Matches(row.source)) {
                    row.reason = L"The saved file changed. Reopen it before sharing."; continue;
                }
                img::Loaded l;
                std::wstring err;
                if (img::ProbeImage(wic, path, l, err)) {
                    row.width = (UINT)l.src.W0(); row.height = (UINT)l.src.H0();
                    if (uint64_t(row.width) * row.height > 32000000) {
                        row.reason = L"Exceeds the 32 megapixel batch limit."; continue;
                    }
                }
                auto stem = path.substr(0, path.find_last_of(L'.'));
                auto ext = ShareExtension(path, format);
                for (int n = 1; n < 1000 && !job.Cancelled(); ++n) {
                    auto candidate = stem + (n == 1 ? L" (share)." : Format(L" (share %d).", n)) + ext;
                    auto key = ToLower(candidate);
                    if (taken.count(key)) continue;
                    if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
                    if (GetLastError() != ERROR_FILE_NOT_FOUND) break;
                    taken.insert(key);
                    row.destination = std::move(candidate);
                    break;
                }
                if (row.destination.empty()) row.reason = L"No free output name.";
            }
            return !job.Cancelled();
        }, [this, rows, id = planId_](bool ok, bool cancelled, const std::wstring&) {
            planning_ = false;
            if (cancelled) return;
            if (id != planId_) { PlanBatch(); return; }
            if (ok) rows_ = std::move(*rows);
            else summary_ = L"Could not review the inputs.";
            RebuildPanel(); Invalidate();
        }, JobFlags::Quiet);
    }

    void BatchPanel(Panel& p) {
        const bool ready = rows_.size() == files_.size();
        if (!summary_.empty()) p.Label(summary_, false);
        if (ready) {
            auto& row = rows_[selected_];
            if (!row.reason.empty()) p.Label(row.reason, false);
            else p.Label(NameOf(row.destination) + (row.width ? L" · " + Dimensions(row) : L" · Size checked on conversion"), false);
            if (results_.size() == files_.size()) p.Label(results_[selected_]);
        } else if (planning_) p.Label(L"Checking names…");
        p.Section(L"Output");
        p.Dropdown(L"Format", {L"JPEG for JPEGs, PNG otherwise", L"JPEG (opaque)", L"PNG (keeps transparency)", L"WebP"},
            format_, [this](int i) { if (format_ != i) { format_ = i; ClearResults(); } });
        p.Dropdown(L"Longest side", {L"1080 px", L"2048 px", L"Original dimensions", L"Custom"}, size_,
            [this](int i) { size_ = i; ResetBatch(); });
        if (size_ == 3) p.Numbers({{L"Maximum", double(customSide_), 16, 30000, 0, L"px",
            [this](double v) { customSide_ = int(v); ResetBatch(); }}});
        if (format_ == 1 || format_ == 3) {
            p.Numbers({{L"Quality", double(quality_), 1, 100, 0, L"%", [this](double v) { quality_ = int(v); ResetBatch(); }}});
            p.Toggle(L"Limit file size", fit_, [this](bool v) { fit_ = v; ResetBatch(); });
            if (fit_) p.Numbers({{L"Maximum per file", double(limitKB_), 1, 1048576, 0, L"KB",
                [this](double v) { limitKB_ = int(v); ResetBatch(); }}});
        }
        p.Toggle(L"Remove location and camera data", strip_, [this](bool v) { strip_ = v; ResetBatch(); });
        p.Label(L"One still copy beside each saved input. Smaller pictures stay at their original size. Settings apply to all inputs.");
        if (format_ == 1) p.Label(L"JPEG fills transparent areas with white.");
        if (!results_.empty()) p.Buttons({{0, L"Plan new copies", [this] { ClearResults(); }}});
    }
    void ResetBatch() {
        if (!results_.empty()) { ClearResults(); return; }
        RebuildPanel(); Invalidate();
    }

    void RunBatch() {
        if (rows_.size() != files_.size()) { Note(L"Review the output names first."); PlanBatch(); return; }
        if (!results_.empty() && !retry_) { ClearResults(); return; }
        writing_ = true;
        auto rows = std::make_shared<std::vector<BatchRow>>(rows_);
        auto results = std::make_shared<std::vector<std::wstring>>(files_.size(), L"Pending");
        auto report = std::make_shared<OutputReport>();
        report->total = files_.size();
        QuickImageOptions options;
        options.quality = quality_;
        options.longSide = LongSide();
        options.maxPixels = 32000000;
        options.strip = strip_;
        if ((format_ == 1 || format_ == 3) && fit_) options.fitBytes = uint64_t(limitKB_) * 1024;
        for (size_t i = 0; i < rows_.size(); ++i) {
            if (!rows_[i].saved) continue;
            ++report->saved;
            (*results)[i] = results_[i];
        }
        RunJob(CopyCommand(), [rows, results, report, files = files_, options, retry = retry_](Job& job, std::wstring&) mutable {
            for (size_t i = 0; i < files.size() && !job.Cancelled(); ++i) {
                auto& row = (*rows)[i];
                if (row.saved) continue;
                if (!retry && report->TestStop(job)) break;
                auto& result = (*results)[i];
                auto& src = files[i].path;
                auto& dest = row.destination;
                auto write = [&]() -> bool {
                    if (!row.reason.empty()) { result = row.reason; return false; }
                    if (!row.source.Matches(ReadEditFileRevision(src))) { result = L"Input changed. Review it again."; return false; }
                    if (!ReadEditFileRevision(dest).Missing()) { result = L"Output name taken. No file replaced."; return false; }
                    EditSaveStage stage;
                    if (DWORD e = stage.Create(dest)) { result = SysErrorText(e); return false; }
                    options.format = ExtOf(dest);
                    std::wstring detail;
                    result.clear();
                    if (!QuickImage(src, options, stage.File(), job, result, &detail)) return false;
                    auto made = ReadEditFileRevision(stage.File());
                    if (!made.Valid() || made.size <= 0) { result = L"Could not verify output."; return false; }
                    if (options.fitBytes && uint64_t(made.size) > options.fitBytes) {
                        result = L"Target missed · " + FormatSize(made.size); return false;
                    }
                    if (!row.source.Matches(ReadEditFileRevision(src))) { result = L"Input changed during conversion."; return false; }
                    if (job.Cancelled()) return false;
                    if (!MoveFileExW(stage.File().c_str(), dest.c_str(), MOVEFILE_WRITE_THROUGH)) {
                        result = SysErrorText(GetLastError()); return false;
                    }
                    result = L"Saved · " + FormatSize(made.size);
                    if (!detail.empty()) result += L" · " + detail;
                    return true;
                };
                if (write()) { row.saved = true; ++report->saved; }
                else if (job.Cancelled()) result = L"Pending";
                else { ++report->failed; result = L"Skipped · " + result; }
            }
            return report->saved == report->total;
        }, [this, rows, results, report](bool, bool cancelled, const std::wstring& err) {
            writing_ = false;
            report->stopped = cancelled;
            rows_ = std::move(*rows);
            results_ = std::move(*results);
            retry_ = report->saved < report->total;
            summary_ = report->Summary();
            if (!err.empty()) summary_ += L" · " + err;
            RebuildPanel(); Invalidate();
        });
    }
