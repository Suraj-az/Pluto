// Members of OfficeEditor. Keep only source indices in the outline. Create text
// layouts for the visible passages, fetching text from the current revision.
    enum class View { Read, Replace, Properties };
    View view_ = View::Read;
    Outline outline_;
    size_t current_ = 0;
    float passageScroll_ = 0, maxPassageScroll_ = 0;
    std::vector<std::pair<float, size_t>> visible_;
    ComPtr<IDWriteTextFormat> body_;

    void SwitchView(View view) {
        drag_ = -1;
        view_ = view;
        Focus(view == View::Replace ? kNumProps : -1);
        RebuildPanel();
        Invalidate();
    }
    void Jump(int index) {
        if (outline_.rows.empty()) return;
        current_ = std::clamp(index, 0, int(outline_.rows.size()) - 1);
        passageScroll_ = maxPassageScroll_ = 0;
        visible_.clear();
        RebuildPanel();
        Invalidate();
    }
    void StepPassage(int amount) {
        if ((amount > 0 && passageScroll_ < maxPassageScroll_) || (amount < 0 && passageScroll_ > 0)) {
            passageScroll_ = std::clamp(passageScroll_ + amount * 100.f, 0.f, maxPassageScroll_);
            Invalidate();
        } else Jump(int(current_) + amount);
    }
    std::wstring LabelOf(size_t index) const {
        const auto& part = parts_[index];
        if (part.name == L"xl/sharedStrings.xml") return L"Shared labels";
        return part.label.empty() ? PartLabel(part.name) : part.label;
    }
    std::wstring PassageText(size_t row, size_t limit) const {
        const auto& passage = outline_.rows[row];
        if (!passage.limit) return L"No inline text in this section";
        const auto& nodes = parts_[passage.part].nodes;
        std::wstring result;
        for (size_t i = passage.first; i < passage.limit; ++i) {
            const auto& text = nodes[i].text;
            if (text.size() > limit - result.size()) {
                result.append(text, 0, limit - result.size());
                if (!result.empty() && IS_HIGH_SURROGATE(result.back())) result.pop_back();
                return result + L"…";
            }
            result += text;
        }
        return result.empty() ? L"(Empty)" : result;
    }
    void OpenOriginal() {
        if (TestMode() || JobRunning()) return;
        RunJob(L"Opening document", [path = inputPath_](Job&, std::wstring& err) {
            SHELLEXECUTEINFOW se{sizeof(se)};
            se.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
            se.lpVerb = L"open";
            se.lpFile = path.c_str();
            se.nShow = SW_SHOWNORMAL;
            if (ShellExecuteExW(&se)) return true;
            err = L"Choose a default app for this document in Windows.";
            return false;
        }, [this](bool ok, bool, const std::wstring& err) { if (!ok) Note(err, true); }, JobFlags::NoCancel);
    }
    void BrowsePanel(Panel& p) {
        const auto& sections = outline_.sections;
        if (!sections.empty()) {
            size_t active = std::upper_bound(sections.begin(), sections.end(), current_) - sections.begin() - 1;
            size_t start = active / 32 * 32;
            std::vector<std::wstring> options;
            for (size_t i = start; i < std::min(start + 32, sections.size()); ++i) {
                auto row = sections[i];
                auto label = PassageLabel(outline_.rows[row]);
                if (outline_.rows[row].limit && DocKind() != Kind::Excel) label += L" · " + PassageText(row, 36);
                options.push_back(label);
            }
            p.Dropdown(L"Outline", std::move(options), int(active - start),
                       [this, start](int i) { Jump(int(outline_.sections[start + i])); });
            if (sections.size() > 1)
                p.Buttons({{0, L"Previous", [this, active] { if (active) Jump(int(outline_.sections[active - 1])); }, false, active > 0},
                           {0, L"Next", [this, active] { if (active + 1 < outline_.sections.size()) Jump(int(outline_.sections[active + 1])); },
                            false, active + 1 < sections.size()}});
        }
        p.Section(L"Text view");
        p.Label(L"Use the arrow keys to read passages. Open the original to see full layout, images and long passages.");
        if (DocKind() == Kind::Excel) p.Label(L"Each entry is a single text cell. Formulas, dates and numbers are omitted. Hidden and merged labels are read-only.");
        p.Buttons({{0, L"Open original in default app", [this] { OpenOriginal(); }}});
    }
    void DrawPassages(ui::Painter& p, ID2D1DeviceContext* dc) {
        const auto& th = GetTheme();
        visible_.clear();
        if (outline_.rows.empty()) {
            p.Text(L"No readable passages", D2D1::RectF(kPad, 32, viewW_ - kPad, 70), ui::Tok::Subtitle, th.text, 1);
            return;
        }
        if (!body_) DWrite()->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, ui::Tok::Body, L"", &body_);
        if (!body_) return;
        float y = correcting_ ? CorrectionRect().bottom + kPad : kPad;
        dc->PushAxisAlignedClip(D2D1::RectF(0, kPad, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t i = current_; i < outline_.rows.size() && y < viewH_; ++i) {
            const auto& row = outline_.rows[i];
            auto text = PassageText(i, 4096);
            if (text.size() >= 4096 && text.back() == L'…') text += L"  (continued in original)";
            ComPtr<IDWriteTextLayout> tl;
            if (FAILED(DWrite()->CreateTextLayout(text.data(), UINT32(text.size()), body_.Get(),
                    std::max(1.f, viewW_ - 4 * kPad), 100000.f, &tl))) break;
            if (row.limit && parts_[row.part].nodes[row.first].heading)
                tl->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, {0, UINT32(text.size())});
            DWRITE_TEXT_METRICS m{};
            tl->GetMetrics(&m);
            float height = m.height + 54;
            if (i == current_) {
                maxPassageScroll_ = std::max(0.f, height - viewH_ + 2 * kPad);
                passageScroll_ = std::min(passageScroll_, maxPassageScroll_);
                y -= passageScroll_;
            }
            visible_.push_back({y, i});
            auto card = D2D1::RectF(kPad, y, viewW_ - kPad, y + height);
            p.Card(card, ui::Tok::Radius);
            if (i == current_) p.FillRound(D2D1::RectF(kPad, y + 12, kPad + 3, y + 36), 1.5f, th.accent);
            p.Text(PassageLabel(row) + Format(L"   ·   %zu / %zu", i + 1, outline_.rows.size()),
                   D2D1::RectF(2 * kPad, y + 8, viewW_ - 2 * kPad, y + 30), ui::Tok::Caption,
                   i == current_ ? th.accent : th.textDim, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            dc->DrawTextLayout({2 * kPad, y + 36}, tl.Get(), p.Brush(th.text));
            y += height + 8;
        }
        dc->PopAxisAlignedClip();
    }
    std::wstring NavigatorInfo() const {
        if (outline_.rows.empty()) return L"passages=0";
        const auto& row = outline_.rows[current_];
        const auto& part = parts_[row.part];
        return Format(L"passages=%zu sections=%zu row=%zu id=%s#%d ", outline_.rows.size(), outline_.sections.size(),
                      current_ + 1, part.name.c_str(), row.limit ? part.nodes[row.first].para : -1)
               + ((DocKind() == Kind::Slides || DocKind() == Kind::Excel) ? LabelOf(row.part) : PassageLabel(row)) + L" | " + PassageText(current_, 80)
               + (DocKind() == Kind::Excel && row.limit ? L" · " + PassageLabel(row) : L"")
               + (DocKind() == Kind::Slides && row.limit ? Format(L" · Shape %u", part.nodes[row.first].shape) : L"");
    }
