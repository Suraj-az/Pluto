// Inside OfficeEditor. Filtering replaces only the navigation index. Edits
// and undo actions always address the same package part and text nodes.
    Section section_ = Section::All;
    size_t sheet_ = SIZE_MAX;
    bool correcting_ = false;
    TextField correction_;

    std::wstring PassageLabel(const Passage& row) const {
        if (DocKind() == Kind::Excel && row.limit) {
            const auto& p = parts_[row.part];
            const auto& n = p.nodes[row.first];
            const auto& cell = p.labels[n.para];
            return LabelOf(row.part) + L" · " + cell.address + (n.locked ? L" · Read-only" : L"");
        }
        if (DocKind() == Kind::Slides && row.limit)
            return LabelOf(row.part) + Format(L" · Shape %u", parts_[row.part].nodes[row.first].shape);
        if (DocKind() == Kind::Odt && row.limit) {
            switch (parts_[row.part].nodes[row.first].section) {
            case Section::Header: return L"Header";
            case Section::Footer: return L"Footer";
            case Section::Notes: return L"Note";
            }
        }
        return LabelOf(row.part);
    }
    void SetSection(Section wanted, size_t sheet = SIZE_MAX) {
        if (JobRunning() || (wanted == section_ && sheet == sheet_) || correcting_) return;
        auto rows = std::make_shared<Outline>();
        RunJob(L"Finding passages", [this, wanted, rows, sheet](Job& job, std::wstring&) {
            return IndexPassages(parts_, *rows, job, wanted, sheet);
        }, [this, wanted, rows, sheet](bool ok, bool, const std::wstring&) {
            if (!ok) return;
            sheet_ = sheet;
            section_ = wanted;
            outline_ = std::move(*rows);
            current_ = 0;
            passageScroll_ = maxPassageScroll_ = 0;
            visible_.clear();
            ClearResults();
            RebuildPanel();
            Invalidate();
            if (view_ == View::Replace && !find_.empty()) Search();
        });
    }
    const wchar_t* CorrectionBlock() const {
        if (policy_.protectedContent || current_ >= outline_.rows.size()) return L"Read only.";
        const auto& row = outline_.rows[current_];
        if (row.limit == row.first || row.limit - row.first > 256) return L"Use Find and replace for this passage.";
        size_t n = 0;
        for (size_t i = row.first; i < row.limit; ++i) {
            const auto& node = parts_[row.part].nodes[i];
            if (node.locked) return DocKind() == Kind::Excel ? L"This cell is hidden, merged or cannot be edited safely." :
                L"Read-only field, tracked change or unsupported text.";
            n += node.text.size();
            if (n > 4096 || node.text.find_first_of(L"\r\n\t") != node.text.npos)
                return L"Use Find and replace for long or multiline passages.";
        }
        return nullptr;
    }
    void SectionsPanel(Panel& p) {
        if (DocKind() == Kind::Excel) {
            std::vector<size_t> ids{SIZE_MAX};
            std::vector<std::wstring> sheets{L"All worksheets"};
            int current = 0;
            for (size_t i = 0; i < parts_.size(); ++i) if (parts_[i].name.starts_with(L"xl/worksheets/")) {
                if (sheet_ == i) current = int(ids.size());
                ids.push_back(i);
                sheets.push_back(LabelOf(i));
            }
            p.Dropdown(L"Worksheet", sheets, current, [this, ids](int i) { SetSection(Section::All, ids.at(i)); });
            if (view_ == View::Read && current_ < outline_.rows.size()) {
                const auto& row = outline_.rows[current_];
                if (row.limit) p.Label(PassageLabel(row), false);
            }
        } else if (DocKind() == Kind::Slides) {
            int current = section_ == Section::Notes ? 2 : section_ == Section::Body ? 1 : 0;
            p.Dropdown(L"Section", {L"Slides and notes", L"Slides only", L"Speaker notes only"}, current,
                       [this](int i) { SetSection(i == 2 ? Section::Notes : i == 1 ? Section::Body : Section::All); });
            p.Label(L"Text shapes only. Grouped objects, charts, masters and automatic fields are omitted.");
        } else p.Dropdown(L"Section", {L"All sections", L"Body", L"Headers", L"Footers", L"Notes"}, int(section_),
                   [this](int n) { SetSection(Section(n)); });
        if (view_ != View::Read || outline_.rows.empty()) return;
        p.Numbers({{L"Passage", double(current_ + 1), 1, double(outline_.rows.size()), 0, L"",
                    [this](double n) { Jump(int(n) - 1); }}});
        if (auto message = CorrectionBlock()) p.Label(message);
        else p.Buttons({{ui::Icon::Edit, DocKind() == Kind::Excel ? L"Correct cell" : L"Correct passage", [this] {
            if (CorrectionBlock()) return;
            const auto& row = outline_.rows[current_];
            std::wstring text;
            for (size_t i = row.first; i < row.limit; ++i) text += parts_[row.part].nodes[i].text;
            correction_.maxLen = 4096;
            correction_.Set(text);
            correction_.focused = correcting_ = true;
            passageScroll_ = 0;
            RebuildPanel(); Invalidate();
        }}});
    }
    D2D1_RECT_F CorrectionRect() const { return D2D1::RectF(kPad, kPad, viewW_ - kPad, kPad + kFieldH); }
    void CorrectionPanel(Panel& p) {
        const auto& row = outline_.rows[current_];
        p.Section(PassageLabel(row) + Format(L" · Passage %zu", current_ + 1));
        p.Label(L"Edit the text above the original passage. Enter applies one undoable correction. Escape cancels.");
        p.Label(L"New text takes the formatting of the first affected run.");
        p.Buttons({{0, L"Apply correction", [this] { ApplyCorrection(); }, true},
                   {0, L"Cancel", [this] { EndCorrection(); }}});
    }
    void EndCorrection() {
        correcting_ = correction_.focused = false;
        correction_.Set(L"");
        RebuildPanel(); Invalidate();
    }
    void OnHistoryChanged() override { if (correcting_) EndCorrection(); }
    void PrepareForClose() override { if (correcting_) ApplyCorrection(); }

    void ApplyCorrection() {
        if (!correcting_ || JobRunning() || CorrectionBlock()) return;
        const auto& row = outline_.rows[current_];
        const auto& nodes = parts_[row.part].nodes;
        const auto& replacement = correction_.text;
        std::wstring old;
        for (size_t i = row.first; i < row.limit; ++i) old += nodes[i].text;
        if (old == replacement) { EndCorrection(); return; }
        if (replacement.size() > 4096 || replacement.find_first_of(L"\r\n\t") != replacement.npos ||
            (!replacement.empty() && ToUtf8(replacement).empty())) {
            Note(L"Use a single line of valid text up to 4,096 characters.", true); return;
        }
        // Preserve the untouched runs on both sides of a local correction.
        size_t start = 0, end = old.size(), next = replacement.size();
        while (start < end && start < next && old[start] == replacement[start]) ++start;
        if (start && IS_HIGH_SURROGATE(old[start - 1])) --start;
        while (end > start && next > start && old[end - 1] == replacement[next - 1]) { --end; --next; }
        if (end < old.size() && IS_LOW_SURROGATE(old[end])) { ++end; ++next; }
        auto locate = [&](size_t pos) {
            size_t i = row.first;
            while (i + 1 < row.limit && pos >= nodes[i].text.size()) { pos -= nodes[i].text.size(); ++i; }
            return std::make_pair(i, pos);
        };
        auto a = locate(start);
        auto b = end == start ? a : locate(end - 1);
        Match hit{row.part, current_, a.first, b.first, a.second, b.second + (end != start)};
        hit.hit = old.substr(start, end - start);
        auto delta = replacement.substr(start, next - start);
        auto patch = std::make_shared<Patch>();
        Job check;
        std::wstring error;
        // This path is bounded to one short passage and has no I/O.
        if (!MakePatch(Scope::All, *patch, check, error, &hit, &delta)) { Note(error, true); return; }
        EndCorrection();
        auto flip = [this, patch] { Flip(*patch); };
        flip();
        PushUndo(DocKind() == Kind::Excel ? L"Correct cell" : L"Correct passage", flip, flip, {}, patch->bytes);
    }
