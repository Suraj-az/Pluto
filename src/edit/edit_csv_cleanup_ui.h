// Inside CsvEditor. A proposal owns only the replacement side of each changed
// field, or slots for rows to move out. Undo swaps these values back in place.
    struct CleanOptions {
        int mode = 0, first = 0, last = 0;
        bool all = false, exact = true, keepBlank = true, visible = false;   // visible: only the rows a filter shows
        std::wstring find, replace;
    };
    struct CleanPlan {
        struct Patch { uint32_t row, col; std::wstring other; };
        struct Removed { uint32_t row, keep; Row saved; };
        std::vector<Patch> patches;
        std::vector<Removed> removed;
        size_t bytes = 0, skipped = 0, groups = 0;
        bool applied = false;
        size_t Count() const { return patches.size() + removed.size(); }
    };
    std::shared_ptr<CleanOptions> clean_;
    std::shared_ptr<CleanPlan> proposal_;
    size_t example_ = 0;

    static size_t CellBytes(const std::wstring& value) {
        return value.capacity() > 7 ? (value.capacity() + 1) * sizeof(wchar_t) : 0;
    }
    static size_t RowBytes(const Row& row) {
        size_t bytes = row.cells.capacity() * sizeof(std::wstring) + row.quoted.capacity() / 8;
        for (auto& cell : row.cells) bytes += CellBytes(cell);
        return bytes;
    }
    static bool PlanCleanup(const std::vector<Row>& rows, int from, const CleanOptions& o,
                            CleanPlan& plan, Job& job, std::wstring& err, const Hits* view = nullptr) {
        constexpr size_t budget = 16u << 20;
        size_t payload = 0;
        int a = o.all ? 0 : o.first, b = o.all ? int(rows.front().cells.size()) - 1 : o.last;
        if (o.mode == 1 && o.find.empty()) { err = L"Enter the text to replace."; return false; }
        auto key = [&](wchar_t ch) { return o.exact ? ch : Fold(ch); };
        auto equal = [&](wchar_t x, wchar_t y) { return key(x) == key(y); };
        auto hash = [&](uint32_t r) {
            size_t h = 14695981039346656037ull;
            for (int c = a; c <= b; ++c) {
                const auto& s = rows[r].cells[c];
                h = (h ^ s.size()) * 1099511628211ull;
                for (wchar_t ch : s) h = (h ^ key(ch)) * 1099511628211ull;
            }
            return h;
        };
        auto same = [&](uint32_t i, uint32_t j) {
            for (int c = a; c <= b; ++c) {
                const auto& x = rows[i].cells[c], &y = rows[j].cells[c];
                if (x.size() != y.size() || !std::equal(x.begin(), x.end(), y.begin(), equal)) return false;
            }
            return true;
        };
        // Compare original keys even on hash collisions. No joined-string keys
        // and no number parsing, so "01" stays distinct from "1".
        std::unordered_map<uint32_t, bool, decltype(hash), decltype(same)> seen(0, hash, same);
        auto tooMuch = [&] { err = L"This cleanup exceeds the review limit. Try fewer columns or a smaller table."; return false; };
        const size_t count = view ? view->size() : rows.size();
        for (size_t at = from; at < count; ++at) {
            if (!(at % 128) && job.Cancelled()) return false;
            const uint32_t r = view ? (*view)[at].slot : uint32_t(at);
            if (r >= rows.size() || (view && rows[r].id != (*view)[at].id)) { err = L"The table changed. Apply the filter again."; return false; }
            auto& fields = rows[r].cells;
            if (o.mode == 2) {
                if (o.keepBlank && std::any_of(fields.begin()+a, fields.begin()+b+1, [](const auto& s) { return s.empty(); })) {
                    ++plan.skipped; continue;
                }
                if (seen.size() >= 250000) return tooMuch();
                auto [it, first] = seen.emplace(r, false);
                if (first) continue;
                if (!it->second) { ++plan.groups; it->second = true; }
                plan.removed.push_back({r, it->first});
                payload += RowBytes(rows[r]);
                if (payload + plan.removed.capacity() * sizeof(CleanPlan::Removed) > budget) return tooMuch();
                continue;
            }
            for (int c = a; c <= b; ++c) {
                const auto& s = fields[c];
                if (s.empty()) continue;
                std::wstring value;
                if (o.mode == 0) {
                    size_t lo = 0, hi = s.size();
                    while (lo < hi && iswspace(s[lo])) ++lo;
                    while (hi > lo && iswspace(s[hi-1])) --hi;
                    if (!lo && hi == s.size()) continue;
                    if (s.size() > budget / sizeof(wchar_t)) return tooMuch();
                    value = s.substr(lo, hi-lo);
                } else {
                    if (s.size() > budget / sizeof(wchar_t)) return tooMuch();
                    auto pos = s.begin();
                    for (;;) {
                        auto match = std::search(pos, s.end(), o.find.begin(), o.find.end(), equal);
                        if (match == s.end()) break;
                        if (job.Cancelled()) return false;
                        if (value.size() + size_t(match - pos) + o.replace.size() > budget / sizeof(wchar_t)) return tooMuch();
                        value.append(pos, match);
                        value += o.replace;
                        pos = match + o.find.size();
                    }
                    if (pos == s.begin()) continue;
                    value.append(pos, s.end());
                    if (s == value) continue;
                }
                payload += std::max(CellBytes(s), CellBytes(value));
                plan.patches.push_back({r, uint32_t(c), std::move(value)});
                if (payload + plan.patches.capacity() * sizeof(CleanPlan::Patch) > budget) return tooMuch();
            }
        }
        plan.bytes = payload + plan.removed.capacity() * sizeof(CleanPlan::Removed) +
                     plan.patches.capacity() * sizeof(CleanPlan::Patch);
        return !job.Cancelled();
    }
    void PreviewCleanup() {
        if (!clean_ || JobRunning()) return;
        auto plan = std::make_shared<CleanPlan>();
        RunJob(L"Checking changes", [plan, options = *clean_, table = table_, view = clean_->visible ? view_ : nullptr, from = FirstData()](Job& job, std::wstring& err) {
            return PlanCleanup(*table, from, options, *plan, job, err, view.get());
        }, [this, plan](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(err, true); return; }
            proposal_ = plan;
            example_ = 0;
            RebuildPanel(); Invalidate();
        });
    }
    void SwapCleanup(CleanPlan& plan) {
        for (auto& p : plan.patches) rows_[p.row].cells[p.col].swap(p.other);
        auto& removed = plan.removed;
        if (!removed.empty() && !plan.applied) {
            size_t write = removed.front().row, i = 0;
            for (size_t r = write; r < rows_.size(); ++r) {
                if (i < removed.size() && r == removed[i].row) removed[i++].saved = std::move(rows_[r]);
                else rows_[write++] = std::move(rows_[r]);
            }
            rows_.resize(write);
        } else if (!removed.empty()) {
            size_t read = rows_.size(), i = removed.size();
            rows_.resize(read + i);
            for (size_t r = rows_.size(); i && r; ) {
                --r;
                if (r == removed[i - 1].row) rows_[r] = std::move(removed[--i].saved);
                else rows_[r] = std::move(rows_[--read]);
            }
        }
        plan.applied = !plan.applied;
        active_.row = std::min(active_.row, std::max(0, ViewCount() - 1));
        anchor_ = active_;
        MeasureColumns(); Reveal();
    }
    void ApplyCleanup() {
        if (!clean_ || !proposal_ || !proposal_->Count()) return;
        auto plan = std::move(proposal_);
        clean_.reset();
        if (!plan->removed.empty() && view_) { ResetView(); filterPanel_ = false; }   // the rows move: the filter's places are gone
        auto swap = [this, plan] { SwapCleanup(*plan); };
        swap();
        RecordStructure(plan->removed.empty() ? L"Clean cells" : L"Remove duplicates", swap, swap, {}, plan->bytes);
        Note(Format(L"Applied %zu changes", plan->Count()));
    }
    void OpenCleanup() {
        if (editing_) Commit();
        clean_ = std::make_shared<CleanOptions>();
        clean_->first = Sel0().col;
        clean_->last = Sel1().col;
        clean_->visible = view_ != nullptr;
        RebuildPanel();
    }
    void ShowSlot(uint32_t slot) {
        int row = int(slot);
        if (view_) {
            auto it = std::lower_bound(view_->begin(), view_->end(), slot, [](const Hit& h, uint32_t s) { return h.slot < s; });
            if (it == view_->end() || it->slot != slot) { Note(L"The filter hides this row."); return; }
            row = int(it - view_->begin());
        }
        active_ = anchor_ = {row, active_.col};
        Reveal();
    }
    static std::wstring PreviewValue(const std::wstring& s) {
        if (s.empty()) return L"(empty)";
        auto v = s.substr(0, 80);
        if (IS_HIGH_SURROGATE(v.back())) v.pop_back();
        std::replace(v.begin(), v.end(), L'\n', L'↵');
        return L"“" + v + (s.size() > v.size() ? L"…”" : L"”");
    }
    void CleanupPanel(Panel& p) {
        auto o = clean_;
        auto back = [this] { proposal_.reset(); clean_.reset(); RebuildPanel(); Invalidate(); };
        const size_t rowCount = rows_.size() - FirstData(), shown = view_ ? ViewCount() - FirstData() : rowCount;
        if (o->visible) p.Label(Format(L"Only the %zu rows the filter shows. The other %zu stay as they are.", shown, rowCount - shown), false);
        else if (view_) p.Label(Format(L"All %zu rows, also the %zu the filter hides.", rowCount, rowCount - shown), false);
        else p.Label(header_ ? L"All data rows · first row stays pinned" : L"All rows, including the first");
        auto selected = o->first == o->last ? ColName(o->first) : ColLetter(o->first) + L" – " + ColLetter(o->last);
        if (auto plan = proposal_) {
            p.Section(o->mode == 2 ? L"Remove duplicates" : o->mode == 1 ? L"Replace text" : L"Trim spaces");
            p.Label(o->all ? L"All columns" : L"Selected columns · " + selected);
            if (o->mode) p.Label(o->exact ? L"Match case" : L"Ignore case");
            if (o->mode == 2) p.Label(o->keepBlank ? L"Keep blank keys separate" : L"Group matching blank keys");
            if (o->mode == 2) {
                p.Label(Format(L"%zu groups · %zu rows removed · %zu left", plan->groups, plan->Count(), rows_.size() - FirstData() - plan->Count()), false);
                p.Label(Format(L"Keep the first occurrence. %zu rows with blank keys skipped.", plan->skipped));
            } else p.Label(Format(L"%zu cells will change", plan->Count()), false);
            p.Buttons({{0, L"Apply changes", [this] { ApplyCleanup(); }, true, !!plan->Count()},
                       {0, L"Edit choices", [this] { proposal_.reset(); RebuildPanel(); }}});
            p.Buttons({{0, L"Cancel cleanup", back}});
            if (!plan->Count()) return;
            p.Numbers({{L"Change", double(example_ + 1), 1, double(plan->Count()), 0, L"",
                [this, plan](double n) { example_ = std::clamp(size_t(n), size_t(1), plan->Count()) - 1; RebuildPanel(); }}});
            if (!plan->removed.empty()) {
                auto& item = plan->removed[example_];
                p.Label(Format(L"Keep row %u · remove row %u", item.keep + 1 - FirstData(), item.row + 1 - FirstData()), false);
                int start = o->all ? 0 : o->first, end = o->all ? int(cols_) - 1 : o->last;
                for (int c = start; c <= std::min(end, start+3); ++c)
                    p.Label(ColLetter(c) + L" · " + PreviewValue(rows_[item.row].cells[c]));
                if (end > start+3) p.Label(Format(L"Plus %d other key columns", end - start - 3));
                p.Buttons({{0, L"Show kept", [this, r = item.keep] { ShowSlot(r); }},
                           {0, L"Show removed", [this, r = item.row] { ShowSlot(r); }}});
            } else {
                auto& patch = plan->patches[example_];
                p.Label(ColLetter(patch.col) + std::to_wstring(patch.row + 1 - FirstData()), false);
                p.Label(L"Before · " + PreviewValue(rows_[patch.row].cells[patch.col]));
                p.Label(L"After · " + PreviewValue(patch.other), false);
            }
            return;
        }
        if (view_) p.Dropdown(L"Rows to clean", {Format(L"Rows shown (%zu)", shown), Format(L"All rows (%zu)", rowCount)}, o->visible ? 0 : 1,
            [this, o](int v) { o->visible = v == 0; RebuildPanel(); });
        p.Dropdown(L"Cleanup", {L"Trim spaces", L"Replace text", L"Remove duplicates"}, o->mode,
            [this, o](int v) { o->mode = v; RebuildPanel(); });
        p.Label(L"Selected columns · " + selected);
        p.Toggle(L"Use all columns", o->all, [o](bool on) { o->all = on; });
        if (!o->mode) p.Label(L"Remove whitespace from the start and end of each value.");
        if (o->mode == 1) {
            p.TextBox(L"Find text", o->find, [o](const auto& v) { o->find = v; });
            p.TextBox(L"Replace with", o->replace, [o](const auto& v) { o->replace = v; }, L"Leave empty to delete");
        }
        if (o->mode) p.Toggle(L"Match case", o->exact, [o](bool on) { o->exact = on; });
        if (o->mode == 2) {
            p.Toggle(L"Skip blank keys", o->keepBlank, [o](bool on) { o->keepBlank = on; });
            p.Label(L"Keep the first matching row. A blank key is any empty field in the chosen columns. Spaces, accents and leading zeroes count.");
        }
        p.Buttons({{0, L"Review changes", [this] { PreviewCleanup(); }, true}, {0, L"Cancel cleanup", back}});
    }
