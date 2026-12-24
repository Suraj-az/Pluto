// Inside CsvEditor. A block preview records the original destinations even if
// row numbers on screen skip hidden records. Missing trailing cells stay untouched.
    struct PastePlan {
        Cell start{};
        size_t baseRows = 0, baseCols = 0, height = 0, width = 0, columns = 0;
        size_t touched = 0, overwritten = 0, blanks = 0, missing = 0, formulas = 0, bytes = 0;
        bool applied = false;
        struct Width { uint32_t slot, before, after; };
        std::vector<Width> widths;
        std::vector<CleanPlan::Patch> patches;
        std::vector<Row> extra;
    };
    std::shared_ptr<PastePlan> paste_;
    void PasteCells() {
        auto text = ClipboardText(Hwnd());
        if (text.empty()) { Note(L"Clipboard unavailable or empty. Copy the cells and try again.", true); return; }
        PasteCells(std::move(text));
    }
    void PasteCells(std::wstring text) {
        if (text.empty() || NoMatches() || JobRunning() || paste_ || clean_ || import_ || textMode_) return;
        if (text.size() > (8u << 20)) { Note(L"Paste a smaller block of text.", true); return; }
        if (text.size() <= 100000 && text.find_first_of(L"\t\r\n") == std::wstring::npos &&
            text.front() != L'"' && !FormulaLike(text)) {
            auto old = CellText(active_.row, active_.col);
            if (text != old) ApplyChanges(L"Paste", {{active_.row, active_.col, std::move(old), std::move(text)}});
            anchor_ = active_;
            return;
        }
        auto plan = std::make_shared<PastePlan>();
        plan->start = active_; plan->baseRows = rows_.size(); plan->baseCols = cols_;
        RunJob(L"Checking pasted cells", [plan, table = table_, view = view_, next = nextId_,
                text = std::move(text)](Job& job, std::wstring& err) {
            std::vector<Row> grid;
            uint32_t id = 1;
            if (!ParseCsv(text, L'\t', grid, id, &job, false, 0, &err, true) || grid.empty()) {
                if (err.empty()) err = L"Check the quotes in the pasted table.";
                return false;
            }
            auto& p = *plan;
            p.height = grid.size();
            for (const Row& row : grid) p.width = std::max(p.width, row.cells.size());
            p.columns = std::max(p.baseCols, p.width + p.start.col);
            const size_t end = p.start.row + p.height;
            const size_t total = std::max(end, p.baseRows);
            if (view && (end > view->size() || p.columns > p.baseCols)) {
                err = L"Clear the filters to add rows or columns."; return false;
            }
            if (p.columns > 4096 || total > 2000000 / p.columns ||
                (p.columns > p.baseCols && total * p.columns > 100000)) {
                err = L"This paste would make the table too large. Add columns first or paste a smaller block."; return false;
            }
            constexpr size_t budget = 16u << 20;
            if (total - p.baseRows > budget / (sizeof(Row) + p.columns * sizeof(std::wstring))) {
                err = L"Too many new rows. Paste a smaller block."; return false;
            }
            p.extra.reserve(total - p.baseRows);
            size_t bytes = 0;
            for (size_t i = 0; i < grid.size(); ++i) {
                if (job.Cancelled()) return false;
                auto& source = grid[i].cells;
                p.missing += p.width - source.size();
                uint32_t pos = uint32_t(p.start.row + i), slot = view ? (*view)[pos].slot : pos;
                bool added = slot >= p.baseRows;
                uint32_t width = uint32_t(p.start.col + source.size());
                if (added) {
                    p.extra.push_back({next + uint32_t(p.extra.size()), std::vector<std::wstring>(p.columns), std::vector<bool>(width)});
                    bytes += sizeof(Row) + RowBytes(p.extra.back());
                } else {
                    const auto& row = (*table)[slot];
                    if (width > row.quoted.size() && !row.quoted.empty())
                        p.widths.push_back({slot, uint32_t(row.quoted.size()), width});
                }
                for (size_t j = 0; j < source.size(); ++j) {
                    uint32_t col = uint32_t(p.start.col + j);
                    const std::wstring empty;
                    const auto& old = added || col >= p.baseCols ? empty : (*table)[slot].cells[col];
                    ++p.touched;
                    p.blanks += source[j].empty();
                    p.formulas += FormulaLike(source[j]);
                    if (source[j] == old && !FormulaLike(source[j])) continue;
                    p.overwritten += !old.empty();
                    bytes += std::max(CellBytes(old), CellBytes(source[j]));
                    p.patches.push_back({slot, col, std::move(source[j])});
                }
                p.bytes = bytes + p.patches.capacity() * sizeof(CleanPlan::Patch) + p.widths.capacity() * sizeof(PastePlan::Width);
                if (p.bytes > budget) { err = L"The undo data is too large. Paste a smaller block."; return false; }
            }
            return !job.Cancelled();
        }, [this, plan](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(err, true); return; }
            if (plan->patches.empty() && plan->extra.empty() && plan->widths.empty() && plan->columns == cols_) {
                Note(L"These cells already match."); return;
            }
            paste_ = plan;
            RebuildPanel(); Invalidate();
        });
    }
    void SwapPaste(PastePlan& p) {
        if (!p.applied) {
            if (p.columns != p.baseCols) for (auto& row : rows_) row.cells.resize(p.columns);
            rows_.reserve(p.baseRows + p.extra.size());
            for (auto& row : p.extra) rows_.push_back(std::move(row));
        }
        for (auto& width : p.widths) rows_[width.slot].quoted.resize(p.applied ? width.before : width.after);
        for (auto& patch : p.patches) rows_[patch.row].cells[patch.col].swap(patch.other);
        if (p.applied) {
            for (size_t i = 0; i < p.extra.size(); ++i) p.extra[i] = std::move(rows_[p.baseRows + i]);
            rows_.resize(p.baseRows);
            if (p.columns != p.baseCols) for (auto& row : rows_) row.cells.resize(p.baseCols);
        }
        p.applied = !p.applied;
        cols_ = p.applied ? p.columns : p.baseCols;
        active_.col = std::min(active_.col, int(cols_) - 1);
        active_.row = std::min(active_.row, ViewCount() - 1);
        anchor_ = active_;
        MeasureColumns(); Reveal();
    }
    void AcceptPaste(bool prefix) {
        auto plan = std::move(paste_);
        if (!plan) return;
        if (prefix) {
            for (auto& patch : plan->patches)
                if (FormulaLike(patch.other)) patch.other.insert(patch.other.begin(), L'\'');
        }
        auto swap = [this, plan] { SwapPaste(*plan); };
        nextId_ += uint32_t(plan->extra.size());
        swap();
        anchor_ = plan->start;
        active_ = {anchor_.row + int(plan->height) - 1, anchor_.col + int(plan->width) - 1};
        RecordStructure(L"Paste cells", swap, swap, {}, plan->bytes);
        Reveal();
    }
    void PastePanel(Panel& panel) {
        const auto& p = *paste_;
        panel.Section(Format(L"%zu rows × %zu columns", p.height, p.width));
        panel.Label(L"Start at " + ColLetter(p.start.col) + std::to_wstring(Slot(p.start.row) + 1 - FirstData()) +
                    (view_ ? L" · visible rows only" : L""));
        panel.Label(Format(L"%zu fields · %zu nonempty values replaced · %zu explicit blanks", p.touched, p.overwritten, p.blanks), false);
        panel.Label(Format(L"%zu new rows · %zu new columns · %zu missing fields left alone", p.extra.size(),
                           p.columns - p.baseCols, p.missing));
        if (p.formulas) {
            panel.Label(Format(L"%zu values could be read as formulas in spreadsheet apps. Prefixing them adds an apostrophe to the pasted text.", p.formulas), false);
            panel.Buttons({{0, L"Prefix and paste", [this] { AcceptPaste(true); }, true}});
        }
        panel.Buttons({{0, p.formulas ? L"Paste as is" : L"Paste block", [this] { AcceptPaste(false); }, !p.formulas},
                       {0, L"Cancel paste", [this] { paste_.reset(); RebuildPanel(); Invalidate(); }}});
        for (size_t i = 0; i < std::min<size_t>(p.patches.size(), 4); ++i) {
            auto& patch = p.patches[i];
            auto label = ColLetter(patch.col) + std::to_wstring(patch.row + 1 - FirstData());
            auto old = patch.row < rows_.size() && patch.col < cols_ ? PreviewValue(rows_[patch.row].cells[patch.col]) : L"(new)";
            panel.Label(label + L" · " + old + L" → " + PreviewValue(patch.other));
        }
    }
