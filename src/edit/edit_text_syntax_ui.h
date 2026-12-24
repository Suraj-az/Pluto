// Inside TextEditor. A single short timer coalesces scrolling and typing.
// The worker gets a bounded snapshot and never touches the live line array.
    bool syntaxBusy_ = false;
    bool ForegroundJob() const { return JobRunning() && !syntaxBusy_; }
#ifdef GLIMPSE_WITH_DOCS
    struct SyntaxRows {
        int first = 0, end = 0, skipped = 0;
        uint64_t revision = 0;
        double elapsed = 0;
        std::vector<std::vector<docs::Token>> tokens;
        std::vector<size_t> sizes;   // of these lines, and of all lines, when the colours were last moved along
        size_t lines = 0;
    };
    static constexpr wchar_t kSyntaxOwner[] = L"PlutoTextSyntaxOwner";
    static constexpr UINT_PTR kSyntaxTimer = 0x7096;
    const docs::LangInfo* language_ = nullptr;
    std::shared_ptr<SyntaxRows> syntax_;
    ComPtr<ID2D1SolidColorBrush> inks_[docs::TK_Count];
    bool colors_ = true, syntaxTimer_ = false;
    int queuedStart_ = 0, queuedEnd_ = 0;
    uint64_t queuedRevision_ = 0;

    bool DecorateLine(int line, IDWriteTextLayout* layout, ID2D1DeviceContext* dc) {
        // After an edit the old colours stay, moved along by MoveSyntax, until the new ones are there.
        if (!syntax_ || line < syntax_->first || line >= syntax_->end) return false;
        for (const auto& token : syntax_->tokens[line - syntax_->first]) {
            if (token.kind == docs::TK_Text || token.kind >= docs::TK_Count) continue;
            auto& ink = inks_[token.kind];
            if (!ink) dc->CreateSolidColorBrush(docs::TokenColor(token.kind, GetTheme().dark), &ink);
            if (ink) layout->SetDrawingEffect(ink.Get(), {token.start, token.len});
        }
        return true;
    }

    void MoveSyntax() {
        if (!syntax_) return;
        SyntaxRows& s = *syntax_;
        const auto& lines = area_.Lines();
        const TPos at = area_.EditEnd();
        const int added = int(lines.size()) - int(s.lines), row = at.line - s.first;
        s.lines = lines.size();
        if (added > 0 && row - added >= 0 && row - added < int(s.tokens.size())) {
            s.tokens.insert(s.tokens.begin() + (row - added + 1), added, {});
            s.sizes.insert(s.sizes.begin() + (row - added + 1), added, 0);
        } else if (added < 0 && row >= 0 && row < int(s.tokens.size())) {
            const int n = std::min(-added, int(s.tokens.size()) - row - 1);
            s.tokens.erase(s.tokens.begin() + row + 1, s.tokens.begin() + row + 1 + n);
            s.sizes.erase(s.sizes.begin() + row + 1, s.sizes.begin() + row + 1 + n);
        } else if (added && row < 0) s.first = std::max(0, s.first + added);
        s.tokens.resize(size_t(std::clamp(int(lines.size()) - s.first, 0, int(s.tokens.size()))));
        s.sizes.resize(s.tokens.size());
        s.end = s.first + int(s.tokens.size());
        for (int i = 0; i < int(s.tokens.size()); ++i) {
            const size_t size = lines[s.first + i].size();
            const int64_t grown = int64_t(size) - int64_t(s.sizes[i]);
            if (grown && !added && i == row) for (auto& t : s.tokens[i]) {
                const int64_t from = int64_t(at.col) - std::max<int64_t>(grown, 0), end = int64_t(t.start) + t.len;
                int64_t a = t.start, b = end;
                if (a >= from) a = std::max<int64_t>(a + grown, from);
                if (end > from) b = std::max<int64_t>(end + grown, from);
                t.start = uint32_t(a); t.len = uint32_t(std::max<int64_t>(b - a, 0));
            }
            s.sizes[i] = size;
        }
    }

    void InitSyntax() {
        if (markdown_ || !docs::LangHighlights(language_ = docs::LangForFile(Ext(), ToLower(FileName())))) {
            language_ = nullptr;
            return;
        }
        if (!SetPropW(Hwnd(), kSyntaxOwner, this)) { language_ = nullptr; return; }
        area_.decorateLine = [this](int line, IDWriteTextLayout* layout, ID2D1DeviceContext* dc) {
            return DecorateLine(line, layout, dc);
        };
    }
    void DropInks() { for (auto& ink : inks_) ink.Reset(); }
    void StopSyntax() {
        if (syntaxTimer_) KillTimer(Hwnd(), kSyntaxTimer);
        syntaxTimer_ = false;
        if (language_) RemovePropW(Hwnd(), kSyntaxOwner);
        language_ = nullptr;
        area_.decorateLine = {};
        syntax_.reset();
        DropInks();
    }
    void SyntaxControl(Panel& p) {
        if (!language_) return;
        p.Toggle(L"Syntax colours", colors_, [this](bool on) {
            colors_ = on;
            syntax_.reset(); DropInks(); area_.ResetStyles();
            Invalidate();
        });
    }
    void QueueSyntax() {
        if (!language_ || !colors_ || jsonPreview_ || JobRunning()) return;
        int first = area_.firstVisible, end = area_.afterVisible;
        if (first >= end || (syntax_ && syntax_->revision == revision_ && first >= syntax_->first && end <= syntax_->end)) return;
        if (syntaxTimer_ && first == queuedStart_ && end == queuedEnd_ && revision_ == queuedRevision_) return;
        queuedStart_ = first; queuedEnd_ = end; queuedRevision_ = revision_;
        syntaxTimer_ = SetTimer(Hwnd(), kSyntaxTimer, 100, [](HWND h, UINT, UINT_PTR id, DWORD) {
            KillTimer(h, id);
            auto* owner = static_cast<TextEditor*>(GetPropW(h, kSyntaxOwner));
            if (!owner || !owner->syntaxTimer_) return;
            owner->syntaxTimer_ = false;
            try { owner->ReadSyntax(); } catch (...) { owner->colors_ = false; }
        }) != 0;
    }
    void ReadSyntax() {
        if (!language_ || !colors_ || jsonPreview_ || JobRunning() || queuedRevision_ != revision_) return;
        auto rows = std::make_shared<SyntaxRows>();
        rows->revision = revision_;
        rows->first = std::max(0, queuedStart_ - 8);
        rows->end = std::min(int(area_.LineCount()), queuedEnd_ + 12);
        int start = std::max(0, rows->first - (docs::LangStateful(language_) ? 96 : 0));
        // Preserve the lines nearest the viewport if long lines exhaust the budget.
        std::vector<std::wstring> lines(rows->end - start);
        size_t budget = 256u << 10;
        auto take = [&](int n) {
            const auto& s = area_.Lines()[n];
            if (s.size() <= 8192 && s.size() <= budget) {
                lines[n - start] = s;
                budget -= s.size();
            } else { ++rows->skipped; lines[n - start] = std::wstring(1, 0); }
        };
        for (int n = queuedStart_; n < rows->end; ++n) take(n);
        for (int n = queuedStart_; n > start;) take(--n);
        syntaxBusy_ = true;
        RunJob(L"Colouring visible lines", [rows, lines = std::move(lines), start, lang = language_](Job& job, std::wstring&) {
            const double t0 = NowMs();
            rows->tokens.resize(rows->end - rows->first);
            uint32_t state = 0;
            size_t remaining = 16000;
            for (int i = start; i < rows->end; ++i) {
                if (job.Cancelled()) return false;
                const auto& line = lines[i - start];
                if (!line.empty() && !line.front()) { state = 0; continue; }
                auto* target = i < rows->first ? nullptr : &rows->tokens[i - rows->first];
                docs::Tokenize(lang, line.c_str(), line.size(), state, target);
                if (target) {
                    if (target->size() > 1024 || target->size() > remaining) {
                        target->clear();
                        ++rows->skipped;
                    } else remaining -= target->size();
                }
            }
            rows->elapsed = NowMs() - t0;
            return true;
        }, [this, rows](bool ok, bool cancelled, const std::wstring&) {
            syntaxBusy_ = false;
            if (!ok && !cancelled) colors_ = false;
            if (!ok || cancelled || !colors_ || !language_ || rows->revision != revision_) return;
            syntax_ = rows;
            rows->lines = area_.LineCount();
            for (int i = rows->first; i < rows->end; ++i) rows->sizes.push_back(area_.Lines()[i].size());
            area_.ResetStyles(); Invalidate();
        }, JobFlags::Quiet);
    }
    std::wstring SyntaxInfo(int line) const {
        if (!language_ || !colors_) return L"syntax off";
        if (!syntax_ || syntax_->revision != revision_) return L"syntax pending";
        std::wstring result = Format(L"syntax %d..%d skipped=%d time=%.3f", syntax_->first + 1, syntax_->end,
                                     syntax_->skipped, syntax_->elapsed);
        if (line > syntax_->first && line <= syntax_->end) {
            for (const auto& t : syntax_->tokens[line - syntax_->first - 1]) {
                if (result.size() >= 500) break;
                result += Format(L" %u+%u=%d", t.start, t.len, int(t.kind));
            }
        }
        return result;
    }
#else
    void InitSyntax() {}
    void MoveSyntax() {}
    void QueueSyntax() {}
    void StopSyntax() {}
    void DropInks() {}
    void SyntaxControl(Panel&) {}
    std::wstring SyntaxInfo(int) const { return L"syntax off"; }
#endif
