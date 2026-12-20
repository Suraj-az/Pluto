// Members of OfficeEditor. The edit shell serializes overlay jobs with editing,
// history and save. Only the completion handler installs a new index or patch.
    enum class Scope { Current, Checked, All };
    size_t active_ = 0, checked_ = 0, locked_ = 0;
    uint64_t revision_ = 1, indexed_ = 0;
    bool searched_ = false, capped_ = false;

    void ClearResults() {
        matches_.clear();
        active_ = checked_ = locked_ = 0;
        indexed_ = 0;
        scroll_ = 0;
        searched_ = capped_ = false;
    }
    bool IndexMatches(std::vector<Match>& out, Job& job) const {
        auto needle = matchCase_ ? find_ : ToLower(find_);
        if (needle.empty()) return false;
        std::wstring text, folded;
        std::vector<size_t> offsets;
        for (size_t i = 0; i < outline_.rows.size(); ++i) {
            if (job.Cancelled()) return false;
            const auto& row = outline_.rows[i];
            const auto& nodes = parts_[row.part].nodes;
            text.clear();
            offsets.clear();
            for (size_t k = row.first; k < row.limit; ++k) {
                offsets.push_back(text.size());
                text += nodes[k].text;
            }
            if (text.size() < needle.size()) continue;
            if (!matchCase_) folded = ToLower(text);
            const auto& hay = matchCase_ ? text : folded;
            auto nodeAt = [&](size_t pos) {
                return size_t(std::upper_bound(offsets.begin(), offsets.end(), pos) - offsets.begin() - 1);
            };
            for (size_t h = hay.find(needle); h != hay.npos; h = hay.find(needle, h + needle.size())) {
                if (job.Cancelled()) return false;
                size_t end = h + needle.size();
                if (wholeWord_ && ((h && IsWord(text[h - 1])) || (end < text.size() && IsWord(text[end])))) continue;
                size_t a = nodeAt(h), b = nodeAt(end - 1);
                Match m{row.part, i, row.first + a, row.first + b, h - offsets[a], end - offsets[b]};
                m.before = text.substr(h > 36 ? h - 36 : 0, std::min<size_t>(h, 36));
                m.hit = text.substr(h, needle.size());
                m.after = text.substr(end, 54);
                for (size_t k = m.first; k <= m.last; ++k) m.locked |= nodes[k].locked;
                out.push_back(std::move(m));
                if (out.size() > 5000) return true;
            }
        }
        return true;
    }
    void Search() {
        if (JobRunning() || failed_ || !loaded_ || (searched_ && indexed_ == revision_)) return;
        ClearResults();
        if (find_.empty()) { RebuildPanel(); Invalidate(); return; }
        if (find_.size() > 512) { Note(L"Search for up to 512 characters.", true); return; }
        auto results = std::make_shared<std::vector<Match>>();
        RunJob(L"Finding passages", [this, results](Job& job, std::wstring&) {
            return IndexMatches(*results, job);
        }, [this, results, rev = revision_](bool ok, bool cancelled, const std::wstring& error) {
            if (ok && rev == revision_) {
                matches_ = std::move(*results);
                capped_ = matches_.size() > 5000;
                if (capped_) matches_.resize(5000);
                locked_ = std::count_if(matches_.begin(), matches_.end(), [](const Match& m) { return m.locked; });
                indexed_ = rev;
                searched_ = true;
            } else if (!cancelled && !error.empty()) Note(error, true);
            RebuildPanel();
        });
    }

    // Write a sparse replacement on the worker. Walking backwards preserves
    // offsets in the first and last runs even for several hits in one run.
    struct Change { size_t part, node; std::wstring other; bool wasChanged, nowChanged; };
    struct Patch { std::vector<Change> entries; size_t hits = 0, bytes = 0; };
    bool MakePatch(Scope scope, Patch& patch, Job& job, std::wstring& why,
                   const Match* direct = nullptr, const std::wstring* insertion = nullptr) const {
        why = L"The results changed. Search again before replacing.";
        std::map<std::pair<size_t, size_t>, size_t> keys;
        for (size_t i = direct ? 1 : matches_.size(); i-- > 0;) {
            if (job.Cancelled()) return false;
            const auto& m = direct ? *direct : matches_[i];
            if ((scope == Scope::Current && i != active_) || (scope == Scope::Checked && !m.checked)) continue;
            if (m.locked) { why = L"Some matches are read-only. Select only editable results."; return false; }
            if (m.part >= parts_.size() || m.last >= parts_[m.part].nodes.size() || m.first > m.last) return false;
            const auto& nodes = parts_[m.part].nodes;
            size_t pos = 0;
            for (size_t k = m.first; k <= m.last; ++k) {
                const auto& n = nodes[k];
                size_t start = k == m.first ? m.start : 0, end = k == m.last ? m.end : n.text.size();
                if (n.locked || start > end || end > n.text.size() || end - start > m.hit.size() - pos ||
                    n.text.compare(start, end - start, m.hit, pos, end - start) != 0) return false;
                pos += end - start;
                auto [it, inserted] = keys.emplace(std::make_pair(m.part, k), patch.entries.size());
                if (inserted) {
                    patch.bytes += sizeof(Change) + n.text.size() * sizeof(wchar_t);
                    if (patch.bytes > (24u << 20) || keys.size() > 100000) {
                        why = L"Too much text for one undo step. Narrow the selection.";
                        return false;
                    }
                    patch.entries.push_back({m.part, k, n.text, n.text != n.orig, false});
                }
                auto& value = patch.entries[it->second].other;
                if (end > value.size()) return false;
                if (k == m.first) value.replace(start, end - start, insertion ? *insertion : replace_);
                else value.erase(start, end - start);
            }
            if (pos != m.hit.size()) return false;
            ++patch.hits;
        }
        for (auto& change : patch.entries) {
            change.nowChanged = change.other != parts_[change.part].nodes[change.node].orig;
            patch.bytes += change.other.size() * sizeof(wchar_t);
        }
        why.clear();
        return true;
    }
    std::set<std::pair<size_t, size_t>> slideEdits_;
    size_t reviewRun_ = 0, sharedEdits_ = 0;
    void SlideChangesPanel(Panel& p) {
        if (slideEdits_.empty()) return;
        reviewRun_ = std::min(reviewRun_, slideEdits_.size() - 1);
        size_t start = reviewRun_ / 24 * 24;
        auto row = slideEdits_.begin();
        std::advance(row, start);
        std::vector<std::wstring> options;
        for (size_t k = start; k < start + 24 && row != slideEdits_.end(); ++row, ++k) {
            const auto& [part, node] = *row;
            options.push_back(Format(L"%zu · %s · Shape %u", k + 1, LabelOf(part).c_str(), parts_[part].nodes[node].shape));
        }
        p.Section(Format(L"%zu edited text runs", slideEdits_.size()));
        p.Dropdown(L"Review changes", std::move(options), int(reviewRun_ - start),
                   [this, start](int i) { reviewRun_ = start + i; RebuildPanel(); });
        if (slideEdits_.size() > 24)
            p.Numbers({{L"Change", double(reviewRun_ + 1), 1, double(slideEdits_.size()), 0, L"",
                        [this](double n) { reviewRun_ = size_t(n - 1); RebuildPanel(); }}});
        const auto& [part, node] = *std::next(slideEdits_.begin(), reviewRun_);
        const auto& n = parts_[part].nodes[node];
        auto excerpt = [](const std::wstring& s) {
            if (s.size() <= 160) return s.empty() ? std::wstring(L"(empty)") : s;
            return s.substr(0, IS_HIGH_SURROGATE(s[159]) ? 159 : 160) + L"…";
        };
        p.Label(L"Before · " + excerpt(n.orig));
        p.Label(L"After · " + excerpt(n.text), false);
    }
    void Flip(Patch& patch) {
        for (auto& change : patch.entries) {
            auto& part = parts_[change.part];
            part.nodes[change.node].text.swap(change.other);
            if (DocKind() == Kind::Slides) {
                if (change.nowChanged) slideEdits_.emplace(change.part, change.node);
                else slideEdits_.erase({change.part, change.node});
            }
            if (change.nowChanged != change.wasChanged) {
                if (DocKind() == Kind::Excel) {
                    const auto& cell = part.labels[part.nodes[change.node].para];
                    if (cell.shared != SIZE_MAX) {
                        if (change.nowChanged) ++sharedEdits_; else --sharedEdits_;
                        if (cell.uses == 1) {
                            if (change.nowChanged) ++part.sharedOnly; else --part.sharedOnly;
                        }
                    }
                }
                if (change.nowChanged) ++part.changes;
                else --part.changes;
            }
            std::swap(change.nowChanged, change.wasChanged);
        }
        ++revision_;
        ClearResults();
        Search();
        RebuildPanel();
        Invalidate();
    }
    void ApplyMatches(Scope scope) {
        if (JobRunning() || failed_ || matches_.empty()) return;
        if (capped_) { Note(L"Over 5,000 matches. Narrow your search.", true); return; }
        if (!searched_ || revision_ != indexed_) { ClearResults(); RebuildPanel(); Note(L"Results expired. Search again.", true); return; }
        size_t count = scope == Scope::All ? matches_.size() : scope == Scope::Current ? 1 : checked_;
        if (!count) return;
        if (replace_.size() > 4096 || count * replace_.size() > (4u << 20)) {
            Note(L"Shorten the replacement or select fewer matches.", true); return;
        }
        auto patch = std::make_shared<Patch>();
        RunJob(L"Checking replacements", [this, patch, scope](Job& job, std::wstring& error) {
            return MakePatch(scope, *patch, job, error);
        }, [this, patch, rev = revision_](bool ok, bool cancelled, const std::wstring& error) {
            if (!ok || rev != revision_) {
                if (!cancelled) Note(error.empty() ? L"Search again before replacing." : error, true);
                return;
            }
            if (!patch->hits) return;
            auto flip = [this, patch] { Flip(*patch); };
            flip();
            PushUndo(Format(L"Replace %zu", patch->hits), flip, flip, {}, patch->bytes);
        });
    }

    std::wstring ResultSummary() const {
        if (!searched_) return L"Enter a phrase and press Enter to find matches";
        if (capped_) return L"Over 5,000 matches. Narrow your search to replace.";
        if (matches_.empty()) return L"No matches";
        auto line = Format(L"Match %zu of %zu   ·   %zu selected", active_ + 1, matches_.size(), checked_);
        if (locked_) line += Format(L"   ·   %zu read-only", locked_);
        return line;
    }
    void PickMatch(size_t index, bool toggle) {
        if (index >= matches_.size()) return;
        auto& m = matches_[active_ = index];
        if (toggle && !m.locked && !capped_) {
            m.checked = !m.checked;
            if (m.checked) ++checked_;
            else --checked_;
        }
        float y = active_ * kRowH;
        scroll_ = std::clamp(scroll_, std::max(0.f, y + kRowH - std::max(kRowH, viewH_ - listTop_)), y);
        RebuildPanel();
        Invalidate();
    }
    void StepMatch(int direction) {
        if (matches_.empty()) { Search(); return; }
        PickMatch((active_ + matches_.size() + direction) % matches_.size(), false);
    }
    void FindPanel(Panel& p) {
        p.Toggle(L"Match case", matchCase_, [this](bool on) { matchCase_ = on; ClearResults(); Search(); });
        p.Toggle(L"Whole words", wholeWord_, [this](bool on) { wholeWord_ = on; ClearResults(); Search(); });
        if (!searched_ || matches_.empty()) {
            p.Buttons({{ui::Icon::Search, L"Find matches", [this] { Search(); }, true, !find_.empty()}});
            return;
        }
        const auto& m = matches_[active_];
        p.Buttons({{ui::Icon::Prev, L"Previous", [this] { StepMatch(-1); }},
                   {ui::Icon::Next, L"Next", [this] { StepMatch(1); }}});
        p.Buttons({{0, L"Read in context", [this] { Jump(int(matches_[active_].row)); SwitchView(View::Read); }}});
        if (capped_) { p.Label(L"More than 5,000 matches. Narrow the search before making changes."); return; }
        if (locked_) p.Label(DocKind() == Kind::Excel ?
            L"Some cells are hidden, merged or ambiguous. Choose an editable result." :
            L"Fields, tracked changes and unsupported text are read-only. Choose an editable match.");
        p.Section(replace_.empty() ? L"Remove matching text" : L"Replace text");
        p.Label(L"Click a row for one change. Check boxes to group several. New text uses the first run’s formatting.");
        p.Buttons({{0, L"Replace this", [this] { ApplyMatches(Scope::Current); }, true, !m.locked}});
        p.Buttons({{0, Format(L"Replace selected (%zu)", checked_), [this] { ApplyMatches(Scope::Checked); }, false, checked_ > 0}});
        p.Buttons({{0, Format(L"Replace all (%zu)", matches_.size()), [this] { ApplyMatches(Scope::All); }, false, !locked_}});
    }
    void DrawMatch(ui::Painter& p, D2D1_RECT_F card, const Match& m, size_t i) const {
        const auto& th = p.theme;
        p.ListRow(card, false, i == active_);
        float x = card.left + 46, y = card.top, right = card.right - 10;
        ui::Checkbox box;
        box.checked = m.checked;
        box.enabled = !m.locked && !capped_;
        box.rect = D2D1::RectF(card.left + 12, y + 28, card.left + 32, y + 48);
        p.Checkbox(box);
        p.Text(PassageLabel(outline_.rows[m.row]) + Format(L"   ·   %zu", i + 1) + (m.locked ? L"   ·   Read-only" : L""),
               D2D1::RectF(x, y + 3, right, y + 24), ui::Tok::Caption, th.textDim);
        auto line = [&](float top, const std::wstring& label, const std::wstring& value) {
            p.Text(label, D2D1::RectF(x, top, x + 54, top + 24), ui::Tok::Caption, th.textDim);
            float start = x + 54;
            float span = std::max(1.f, right - start);
            float measured = p.MeasureText(m.before, ui::Tok::Body);
            float lead = std::min(measured, span * .32f);
            if (lead) p.Text(m.before, D2D1::RectF(start, top, start + lead, top + 24), ui::Tok::Body, th.textDim, measured > lead ? 2 : 0);
            start += lead + (measured > lead && !m.before.empty() && iswspace(m.before.back()) ? 4.f : 0.f);
            float used = p.Text(value, D2D1::RectF(start, top, right, top + 24), ui::Tok::Body, th.accent, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            if (start + used < right) p.Text(m.after, D2D1::RectF(start + used, top, right, top + 24), ui::Tok::Body, th.textDim);
        };
        line(y + 25, L"Before", m.hit);
        if (!m.locked) line(y + 49, L"After", replace_.empty() ? L"[remove]" : replace_.substr(0, 512));
    }
