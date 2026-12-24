// Inside TextEditor. Selection, navigation and review never push history.
    std::shared_ptr<LineReview> review_;
    uint64_t revision_ = 0;
    void TextChanged() {
        ++revision_;
        MoveSyntax();
        if (lease_) ScheduleRecovery(1200);
        MarkdownChanged();
        if (cueView_) { StopCue(); cueView_.reset(); Post([this] { RebuildPanel(); }); }
        if (json_) { ClearJson(); Post([this] { RebuildPanel(); }); }
        if (review_) {
            review_.reset();
            Post([this] { RebuildPanel(); });
        }
    }

    void StartReview(bool trim, std::wstring query = {}, std::wstring replacement = {}, bool exact = false, bool word = false) {
        if (!loaded_ || area_.readOnly || ForegroundJob()) return;
        if (area_.LineCount() > 250000 || area_.CharCount() > (8u << 20)) {
            Note(L"Review supports up to 250,000 lines and 8 million characters. Use single replacements here.", true);
            return;
        }
        auto r = std::make_shared<LineReview>();
        r->trim = trim;
        r->replacement = std::move(replacement);
        review_.reset();
        conversion_.reset();
        area_.CloseBar();
        RebuildPanel();
        RunJob(L"Finding changes", [r, query = std::move(query), text = area_.GetText(), exact, word](Job& job, std::wstring& err) {
            return r->Scan(text, query, exact, word, job, err);
        }, [this, r, revision = revision_](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled || revision != revision_) return;
            if (!ok) { Note(err, true); return; }
            if (r->hits.empty()) { Note(r->trim ? L"No trailing spaces or tabs." : L"No changes found."); return; }
            review_ = r;
            GoChange(0);
        });
    }
    void GoChange(size_t i) {
        if (!review_ || i >= review_->hits.size()) return;
        review_->current = i;
        auto h = review_->hits[i];
        area_.SetSelection({h.line, h.column}, {h.line, h.column + h.length});
        RebuildPanel(); Invalidate();
    }
    void ApplyReviewed() {
        if (!review_ || !review_->selected || ForegroundJob() || area_.readOnly) return;
        auto r = review_;
        auto changes = std::make_shared<LineReview::Changes>();
        RunJob(L"Preparing changes", [r, changes, text = area_.GetText()](Job& job, std::wstring& err) {
            return r->Prepare(text, *changes, job, err);
        }, [this, r, changes, revision = revision_](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled || revision != revision_ || review_ != r) return;
            if (!ok) { Note(err, true); return; }
            review_.reset();
            size_t index = 0;
            int line = 0;
            int changed = area_.MapLines([&](const std::wstring&, std::wstring& out) {
                if (index == changes->size() || line++ != (*changes)[index].first) return false;
                out = std::move((*changes)[index++].second);
                return true;
            }, r->trim ? L"Trim trailing whitespace" : L"Replace selected matches");
            Note(Format(L"Applied %zu change%s on %d line%s. Undo restores the previous text.", r->selected,
                        r->selected == 1 ? L"" : L"s", changed, changed == 1 ? L"" : L"s"));
            RebuildPanel(); Invalidate();
        });
    }
    static std::wstring VisibleText(std::wstring_view s) {
        if (s.empty()) return L"(delete)";
        auto n = std::min<size_t>(s.size(), 90);
        if (IS_HIGH_SURROGATE(s[n - 1])) --n;
        std::wstring v(s.substr(0, n));
        for (auto& c : v) if (c == L'\t') c = L'→'; else if (c == L' ') c = L'·';
        return n < s.size() ? v + L"…" : v;
    }
    void ShowReview(Panel& p) {
        const auto& r = *review_;
        auto i = r.current, total = r.hits.size();
        const auto& h = r.hits[i];
        p.Section(r.trim ? L"Trim spaces and tabs" : L"Replace matches");
        p.Label(Format(L"%zu matches on %d line%s · %zu selected", total, r.lines, r.lines == 1 ? L"" : L"s", r.selected), false);
        p.Buttons({{0, L"Apply selected", [this] { ApplyReviewed(); }, true, r.selected > 0},
                   {0, L"Cancel review", [this] { review_.reset(); RebuildPanel(); Invalidate(); }}});
        p.Label(Format(L"Change %zu of %zu · Line %d · Col %d", i + 1, total, h.line + 1, h.column + 1), false);
        p.Label(L"Before  " + VisibleText(std::wstring_view(area_.Lines()[h.line]).substr(h.column, h.length)));
        p.Label(L"After  " + VisibleText(r.replacement));
        p.Buttons({{0, L"Previous change", [this, i] { GoChange(i - 1); }, false, i > 0},
                   {0, L"Next change", [this, i] { GoChange(i + 1); }, false, i + 1 < total}});
        p.Toggle(L"Include this change", h.include, [this, i](bool on) {
            if (!review_ || i >= review_->hits.size()) return;
            auto& chosen = review_->hits[i].include;
            if (chosen != on) { chosen = on; if (on) ++review_->selected; else --review_->selected; }
            RebuildPanel();
        });
        p.Buttons({{0, L"Select all", [this] { SelectChanges(true); }},
                   {0, L"Select none", [this] { SelectChanges(false); }}});
        p.Section(L"Changes");
        for (size_t j = i / 5 * 5; j < std::min(total, i / 5 * 5 + 5); ++j) {
            const auto& row = r.hits[j];
            auto label = Format(L"Line %d · Col %d · %s", row.line + 1, row.column + 1, row.include ? L"Selected" : L"Skipped");
            p.Buttons({{0, label, [this, j] { GoChange(j); }, false, true, L"Show this change"}});
        }
        p.Label(L"· marks a space and → marks a tab. Undo restores all applied changes in one step.");
        if (!keepEndings_) p.Label(crlf_ ? L"Saving will convert line breaks to CRLF." : L"Saving will convert line breaks to LF.");
    }
    void SelectChanges(bool on) {
        if (!review_) return;
        for (auto& h : review_->hits) h.include = on;
        review_->selected = on ? review_->hits.size() : 0;
        RebuildPanel();
    }
