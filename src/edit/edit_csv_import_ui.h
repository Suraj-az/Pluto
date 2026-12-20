// Inside CsvEditor. Import describes the original bytes. It must never
// reinterpret a grid with edits, a changed source or pending redo history.
    struct Import {
        EditFileRevision revision;
        TextFile file;
        wchar_t delimiter = L',';
        bool literal = false, header = true, windows = false;
        size_t cols = 1, shortRows = 0, quoted = 0;
        int example = 0;
        std::vector<Row> sample;
        std::wstring issue;
    };
    std::shared_ptr<Import> import_;
    EditFileRevision opened_;
    bool literal_ = false, windows_ = false, rawOnly_ = false;
    std::wstring gridIssue_;
    std::vector<bool> rightAlign_;

    bool CanReviewImport() {
        return !excerpt_ && opened_.Valid() && !editing_ && (!textMode_ || rawOnly_) && !Dirty() &&
               !History().CanUndo() && !History().CanRedo();
    }
    void InspectImport() {
        if (!CanReviewImport() || JobRunning()) return;
        auto in = std::make_shared<Import>();
        in->delimiter = delim_; in->header = header_; in->literal = literal_; in->windows = windows_;
        in->revision = opened_;
        RunJob(L"Reading the original table", [in, path = Path()](Job& job, std::wstring& err) {
            if (!in->revision.Matches(ReadEditFileRevision(path))) { err = L"The source changed. Reopen it first."; return false; }
            if (!ReadTextFile(path, in->file, err, kMaxCsvBytes) || job.Cancelled()) return false;
            if (!in->revision.Matches(ReadEditFileRevision(path))) { err = L"The source changed. Reopen it first."; return false; }
            return true;
        }, [this, in](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(err, true); return; }
            if (!CanReviewImport()) return;
            import_ = in;
            RebuildPanel(); Invalidate();
            ReadImport(false);
        });
    }
    static bool WindowsText(const TextFile& file, std::wstring& out, std::wstring& err) {
        if (file.enc != Enc::Utf8) { err = L"Use the detected encoding for this file."; return false; }
        if (file.text.empty()) return true;
        const auto bytes = WideToUtf8(file.text);
        UINT cp = AnsiCodePage();
        int n = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), nullptr, 0);
        if (n > 0) {
            out.resize(n);
            std::string check;
            if (MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), out.data(), n) == n &&
                EncodeText(out, Enc::Ansi, false, check, err) && check == bytes) return true;
        }
        err = L"These bytes cannot be preserved using the Windows code page.";
        return false;
    }
    void ReadImport(bool full) {
        if (!import_ || !CanReviewImport() || JobRunning()) return;
        auto in = import_;
        struct Result {
            uint32_t next = 1;
            std::vector<Row> rows;
            size_t cols = 1, shorter = 0, quoted = 0;
        };
        auto result = std::make_shared<Result>();
        RunJob(full ? L"Reading the complete table" : L"Checking a sample",
            [in, result, full, path = Path()](Job& job, std::wstring& err) {
                std::wstring converted;
                if (in->windows && !WindowsText(in->file, converted, err)) return false;
                auto& source = in->windows ? converted : in->file.text;
                auto& rows = result->rows;
                if (!ParseCsv(source, in->delimiter, rows, result->next, &job, in->literal, full ? 0 : 16, &err)) return false;
                if (!FitsGrid(rows)) { err = L"The table exceeds the grid limit. Try a different delimiter."; return false; }
                if (rows.empty()) rows.push_back({result->next++, {L""}});
                for (const auto& r : rows) result->cols = std::max(result->cols, r.cells.size());
                for (auto& r : rows) {
                    if (job.Cancelled()) return false;
                    result->shorter += r.cells.size() < result->cols;
                    result->quoted += std::count(r.quoted.begin(), r.quoted.end(), true);
                    if (full) r.cells.resize(result->cols);
                }
                if (full && !in->revision.Matches(ReadEditFileRevision(path))) {
                    err = L"The source changed. Cancel review and reopen the file.";
                    return false;
                }
                return true;
            }, [this, in, result, full](bool ok, bool cancelled, const std::wstring& err) {
                if (in != import_) return;
                if (!ok || !CanReviewImport()) {
                    in->sample.clear();
                    in->issue = cancelled ? L"Sample cancelled. Check the options again." : err;
                } else if (!full) {
                    in->sample = std::move(result->rows);
                    in->cols = result->cols; in->shortRows = result->shorter; in->quoted = result->quoted;
                    in->example = std::min(in->example, int(in->cols) - 1);
                    in->issue.clear();
                } else {
                    rows_.swap(result->rows);
                    cols_ = result->cols; nextId_ = result->next;
                    delim_ = in->delimiter; header_ = in->header; literal_ = in->literal;
                    windows_ = in->windows; enc_ = windows_ ? Enc::Ansi : in->file.enc;
                    gridIssue_.clear();
                    text_->SetText(L""); text_->readOnly = textMode_ = rawOnly_ = false;
                    active_ = anchor_ = {}; scrollX_ = 0; scrollY_ = 0;
                    rightAlign_.clear();
                    import_.reset();
                    MeasureColumns();
                    Note(L"Table view updated. Original values preserved.");
                }
                RebuildPanel(); Invalidate();
            });
    }
    void DrawSample(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
        const Theme& th = GetTheme();
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);
        const auto& in = *import_;
        p.Text(in.sample.empty() ? L"Check the import settings" : L"Import preview",
               D2D1::RectF(16, 0, rc.right - 8, 44), ui::Tok::Body, th.text);
        if (in.sample.empty()) return;
        int n = std::max(1, std::min(int(in.cols), int((rc.right - kRowNumW) / 132)));
        float w = std::min(270.f, (rc.right - kRowNumW) / n);
        int first = std::max(0, in.example - n + 1);
        for (int r = 0; r < int(in.sample.size()); ++r) {
            float y = 44 + r * kRowH;
            if (y >= rc.bottom) break;
            bool head = !r && in.header;
            const auto& row = in.sample[r].cells;
            if (head || r % 2) p.FillRound(D2D1::RectF(0, y, kRowNumW + w * n, y + kRowH), 0, head ? th.panel : th.rowAlt);
            p.Text(head ? L"H" : std::to_wstring(r + 1), D2D1::RectF(0, y, kRowNumW - kPad, y + kRowH),
                   ui::Tok::Caption, th.textDim, 2);
            for (int j = 0; j < n; ++j) {
                int c = first + j;
                float x = kRowNumW + j * w;
                bool missing = c >= int(row.size());
                std::wstring value = missing ? L"(absent)" : row[c].substr(0, 100);
                if (!value.empty() && IS_HIGH_SURROGATE(value.back())) value.pop_back();
                std::replace(value.begin(), value.end(), L'\n', L'↵');
                if (c == in.example) p.FillRound(D2D1::RectF(x, y, x + w, y + kRowH), 0, th.selection);
                p.Text(value, D2D1::RectF(x + kPad, y, x + w - kPad, y + kRowH), ui::Tok::Body,
                       missing ? th.textDim : th.text);
            }
        }
    }
    void ImportPanel(Panel& p) {
        auto in = import_;
        p.Label(L"Preview up to 16 records. All values stay as text.");
        p.Dropdown(L"Read delimiter", {L"Comma", L"Semicolon", L"Tab", L"Pipe"}, DelimIndex(in->delimiter),
            [this, in](int i) { in->delimiter = L",;\t|"[i]; ReadImport(false); });
        p.Dropdown(L"Read quotes", {L"Double quotes", L"Literal quotes"}, in->literal ? 1 : 0,
            [this, in](int i) { in->literal = i == 1; ReadImport(false); });
        if (in->file.enc == Enc::Utf8 && AnsiCodePage() != CP_UTF8)
            p.Dropdown(L"Read encoding", {L"UTF-8", Format(L"Windows %u", AnsiCodePage())}, in->windows ? 1 : 0,
                [this, in](int i) { in->windows = i == 1; ReadImport(false); });
        else p.Label(std::wstring(L"Detected encoding · ") + EncName(in->file.enc));
        p.Toggle(L"Use first row as header", in->header, [this, in](bool on) { in->header = on; RebuildPanel(); Invalidate(); });
        if (!in->issue.empty()) p.Label(in->issue, false);
        p.Buttons({{0, L"Use this view", [this] { ReadImport(true); }, true, !in->sample.empty() && in->issue.empty()},
                   {0, L"Cancel import", [this] { import_.reset(); RebuildPanel(); Invalidate(); }}});
        if (in->sample.empty()) return;
        p.Section(Format(L"%zu rows · %zu columns", in->sample.size(), in->cols));
        p.Label(Format(L"%zu quoted fields · %zu shorter rows", in->quoted, in->shortRows));
        p.Numbers({{L"Sample column", double(in->example + 1), 1, double(in->cols), 0, L"",
            [this, in](double v) { in->example = std::clamp(int(v) - 1, 0, int(in->cols) - 1); RebuildPanel(); Invalidate(); }}});
        for (size_t i = 0; i < std::min<size_t>(5, in->sample.size()); ++i) {
            const auto& row = in->sample[i].cells;
            auto label = i == 0 && in->header ? std::wstring(L"Header") : Format(L"Row %zu", i + 1);
            std::wstring value = size_t(in->example) < row.size() ? row[in->example].substr(0, 64) : L"(absent)";
            if (!value.empty() && IS_HIGH_SURROGATE(value.back())) value.pop_back();
            std::replace(value.begin(), value.end(), L'\n', L'↵');
            p.Label(label + L" · " + (value.empty() ? L"(empty)" : value), false);
        }
    }
