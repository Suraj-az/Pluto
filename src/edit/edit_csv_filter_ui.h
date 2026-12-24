// Inside CsvEditor. The projection stores only source slots and stable row IDs.
// Grid coordinates are visible positions. All undo records use physical slots.
    std::shared_ptr<Hits> view_;
    struct Rules {
        std::wstring any;
        std::map<int, std::wstring> columns;
        bool Empty() const { return any.empty() && columns.empty(); }
    };
    Rules pending_, applied_;
    int filterCol_ = 0;
    bool filterPanel_ = false, refreshNeeded_ = false;

    int ViewCount() const { return view_ ? int(view_->size()) : int(rows_.size()); }
    int Slot(int pos) const { return view_ ? int((*view_)[pos].slot) : pos; }
    bool NoMatches() const { return view_ && ViewCount() <= FirstData(); }
    void ResetView() {
        editing_ = dragging_ = false;
        clean_.reset(); proposal_.reset(); paste_.reset();
        if (view_) {
            for (Cell* cell : {&active_, &anchor_})
                cell->row = cell->row >= 0 && cell->row < ViewCount() ? Slot(cell->row) : 0;
            view_.reset();
        }
        applied_ = pending_ = {};
        refreshNeeded_ = false;
        filterCol_ = 0;
    }
    // Structural history predating the search can change all slot numbers. Retire
    // the projection before undoing or replaying one of those commands.
    void RecordStructure(const std::wstring& label, std::function<void()> undo, std::function<void()> redo,
                         const std::wstring& merge = {}, size_t bytes = 0) {
        PushUndo(label, [this, undo] { ResetView(); undo(); },
                        [this, redo] { ResetView(); redo(); }, merge, bytes);
    }
    void ClearFilter() {
        if (editing_) Commit();
        ResetView();
        filterPanel_ = false;
        Reveal();
    }
    static bool Contains(const std::wstring& value, const std::wstring& term) {
        return term.empty() || (term.size() <= value.size() &&
            std::search(value.begin(), value.end(), term.begin(), term.end(),
                [](wchar_t a, wchar_t b) { return Fold(a) == Fold(b); }) != value.end());
    }
    void ApplyFilter() {
        if (JobRunning()) return;
        if (editing_) Commit();
        if (pending_.Empty()) { ClearFilter(); return; }
        auto result = std::make_shared<Hits>();
        int from = FirstData();
        auto time = NowMs();
        auto rules = pending_;
        RunJob(L"Filtering rows", [table = table_, from, rules, result](Job& job, std::wstring&) {
            const auto& rows = *table;
            if (from) result->push_back({0, rows[0].id});
            for (uint32_t i = from; i < rows.size(); ++i) {
                if (!(i % 256) && job.Cancelled()) return false;
                const auto& cells = rows[i].cells;
                bool keep = true;
                for (auto& [c, term] : rules.columns) {
                    if (c < 0 || c >= int(cells.size()) || !Contains(cells[c], term)) { keep = false; break; }
                }
                if (keep && (rules.any.empty() || std::any_of(cells.begin(), cells.end(),
                    [&](const auto& value) { return Contains(value, rules.any); })))
                    result->push_back({i, rows[i].id});
            }
            return !job.Cancelled();
        }, [this, result, rules, from, time](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(err, true); return; }
            view_ = result;
            applied_ = rules;
            refreshNeeded_ = false;
            anchor_ = active_ = {NoMatches() ? 0 : from, 0};
            scrollY_ = scrollX_ = 0;
            Log(L"edit.csv: filter %d/%zu, %zu bytes, %.1f ms", ViewCount() - from, rows_.size() - from,
                view_->capacity() * sizeof(Hit), NowMs() - time);
            RebuildPanel(); Invalidate();
        });
    }
    void FindCell(bool previous) {
        if (editing_) Commit();
        if (pending_.any.empty()) { Note(L"Enter the text to find first."); return; }
        if (NoMatches() || JobRunning()) return;
        auto found = std::make_shared<Cell>(Cell{-1, -1});
        RunJob(L"Finding a cell", [table = table_, view = view_, start = active_, cols = cols_, count = ViewCount(),
                                    term = pending_.any, found, previous](Job& job, std::wstring&) {
            size_t total = count * cols, index = start.row * cols + start.col;
            for (size_t n = 0; n < total; ++n) {
                if (!(n % 256) && job.Cancelled()) return false;
                index = previous ? (index ? index - 1 : total - 1) : (index + 1) % total;
                size_t pos = index / cols;
                const auto& row = (*table)[view ? (*view)[pos].slot : pos];
                if (Contains(row.cells[index % cols], term)) {
                    *found = {int(pos), int(index % cols)}; break;
                }
            }
            return true;
        }, [this, found](bool ok, bool, const std::wstring&) {
            if (!ok) return;
            if (found->row < 0) { NoteInfo(L"No matching cells."); return; }
            active_ = anchor_ = *found;
            Reveal();
        });
    }
    void ExportRows(bool spreadsheet = false) {
        if ((!spreadsheet && !view_) || NoMatches() || JobRunning()) return;
        if (editing_) Commit();
        auto out = std::make_shared<std::wstring>();
        RunJob(spreadsheet ? L"Preparing spreadsheet copy" : L"Exporting visible rows", [spreadsheet, table = table_, view = view_, cols = cols_, d = delim_, quote = quoteAll_,
              newline = finalNewline_, literal = literal_, enc = enc_, crlf = crlf_, layout = layout_, path = Path(), out]
              (Job& job, std::wstring& err) {
            // A subset can have a different number of breaks. Use a uniform ending for copies.
            *out = QuickOutputPath(path, spreadsheet ? L"spreadsheet" : L"visible", d == L'\t' ? L"tsv" : L"csv");
            EditFileRevision expected = ReadEditFileRevision(*out), published;
            if (!expected.Missing()) { err = L"No available name for the exported table."; return false; }
            EditSaveStage stage;
            DWORD error = stage.Create(*out);
            if (!error) {
                CsvWriter writer(job, err, enc, crlf, *layout, false);
                if (!writer.Open(stage.File()) ||
                    !Serialize(*table, cols, d, quote, newline, job, literal, err,
                               [&](wchar_t ch) { return writer.Put(ch); }, view.get(), spreadsheet) ||
                    !writer.Finish()) return false;
            }
            if (!error) error = stage.Publish(*out, expected, job, published);
            if (error) { stage.DiscardUnpublished(); err = SysErrorText(error); return false; }
            return true;
        }, [this, out](bool ok, bool cancelled, const std::wstring& err) {
            if (!cancelled) Note(ok ? L"Exported " + out->substr(out->find_last_of(L"\\/") + 1) : err, !ok);
        });
    }
    void ShowFilter() {
        if (editing_) Commit();
        filterPanel_ = true;
        filterCol_ = active_.col;
        RebuildPanel(); Invalidate();
    }
    void FilterPanel(Panel& p) {
        p.TextBox(L"Find in all columns", pending_.any, [this](const std::wstring& s) { pending_.any = s; }, L"Contains text");
        p.Buttons({{ui::Icon::Up, L"Previous", [this] { FindCell(true); }},
                   {ui::Icon::Down, L"Find next", [this] { FindCell(false); }}});
        std::vector<std::wstring> names;
        for (int c = 0; c < int(cols_); ++c)
            names.push_back(ColName(c) + (pending_.columns.count(c) ? L" · filtered" : L""));
        filterCol_ = std::clamp(filterCol_, 0, int(cols_) - 1);
        p.Dropdown(L"Filter column", names, filterCol_, [this](int c) { filterCol_ = c; RebuildPanel(); });
        auto it = pending_.columns.find(filterCol_);
        p.TextBox(L"Column contains", it == pending_.columns.end() ? L"" : it->second, [this, c = filterCol_](const std::wstring& s) {
            if (s.empty()) pending_.columns.erase(c);
            else pending_.columns[c] = s;
        }, L"Clear to remove this condition");
        p.Label(L"Find searches visible cells. Filters match all conditions and ignore case.");
        p.Buttons({{0, L"Apply filters", [this] { ApplyFilter(); }, true},
                   {0, L"Clear filters", [this] { ClearFilter(); }}});
        if (view_) {
            p.Section(Format(L"%d of %zu rows", ViewCount() - FirstData(), rows_.size() - FirstData()));
            if (NoMatches()) p.Label(L"No matching rows. Change the filters or clear them.", false);
            if (refreshNeeded_) p.Label(L"Rows stay visible as you edit. Apply filters to refresh.", false);
            p.Label(L"Save keeps all rows. Export creates a separate file beside the original with uniform line endings.");
            p.Buttons({{0, L"Export visible rows", [this] { ExportRows(); }, false, !NoMatches()},
                       {0, L"Clean rows", [this] { OpenCleanup(); }, false, !NoMatches()}});
            p.Section(L"Sort visible rows");
            p.Dropdown(L"Sort column", names, active_.col, [this](int c) { active_.col = anchor_.col = c; Reveal(); });
            p.Buttons({{0, L"Sort A→Z", [this] { SortBy(active_.col, true); }, false, !NoMatches(), L"Sort ascending"},
                       {0, L"Sort Z→A", [this] { SortBy(active_.col, false); }, false, !NoMatches(), L"Sort descending"}});
        }
        if (!applied_.any.empty()) p.Label(L"All columns · " + applied_.any);
        for (auto& [c, value] : applied_.columns) p.Label(ColLetter(c) + L" · " + value);

    }
