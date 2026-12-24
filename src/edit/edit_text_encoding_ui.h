// Inside TextEditor. A conversion is a proposed save setting, never a
// re-interpretation of the bytes on disk or a mutation of the text buffer.
    struct Conversion {
        Enc enc;
        bool crlf, keep;
        size_t bytes = 0;
        std::wstring error;
        TPos bad{-1, 0};
        int units = 0;
    };
    std::shared_ptr<Conversion> conversion_;
    std::wstring originalBreaks_;
    std::wstring Opened() const { return originalBreaks_ == L"No line breaks" ? L"Opened without line breaks" : L"Opened with " + originalBreaks_; }

    static std::wstring BreakSummary(const TextLayout& layout, size_t count) {
        if (layout.mixed.empty()) return count ? Format(L"%zu %s", count, layout.Name()) : L"No line breaks";
        size_t w = 0, u = 0;
        for (auto ch : layout.mixed) { w += ch == 'W'; u += ch == 'U'; }
        return Format(L"%zu CRLF · %zu LF · %zu CR", w, u, layout.mixed.size() - w - u);
    }
    std::wstring EncodingSummary(Enc enc) const {
        if (enc == Enc::Ansi) return Format(L"ANSI · CP %u", AnsiCodePage());
        if (enc == Enc::Utf8Bom) return L"UTF-8 · BOM";
        if (enc == Enc::Utf8) return L"UTF-8 · No BOM";
        return std::wstring(EncName(enc)) + (layout_->bomless16 ? L" · No BOM" : L" · BOM");
    }
    static void LocateLoss(const std::wstring& text, Conversion& c, Job& job) {
        // Only needed after an unsuccessful conversion. Check short runs, then
        // locate the first scalar the Windows code page cannot represent.
        auto fits = [&](size_t i, int n) {
            BOOL lost = FALSE;
            int bytes = WideCharToMultiByte(AnsiCodePage(), WC_NO_BEST_FIT_CHARS, text.data() + i, n,
                                            nullptr, 0, nullptr, &lost);
            return bytes > 0 && !lost;
        };
        for (size_t i = 0; i < text.size();) {
            if (job.Cancelled()) return;
            size_t end = std::min(i + 1024, text.size());
            if (end < text.size() && IS_HIGH_SURROGATE(text[end - 1])) --end;
            if (fits(i, int(end - i))) { i = end; continue; }
            while (i < end) {
                int units = IS_HIGH_SURROGATE(text[i]) && i + 1 < end && IS_LOW_SURROGATE(text[i + 1]) ? 2 : 1;
                if (!fits(i, units)) {
                    size_t previous = text.rfind(L'\n', i);
                    c.bad = {int(std::count(text.begin(), text.begin() + i, L'\n')), int(i - (previous + 1))};
                    c.units = units;
                    return;
                }
                i += units;
            }
        }
    }
    void PreviewConversion(Enc enc, bool crlf, bool keep) {
        if (ForegroundJob() || area_.readOnly || !loaded_) { RebuildPanel(); return; }
        area_.CloseGroup();
        conversion_.reset();
        RebuildPanel();
        if (enc == enc_ && crlf == crlf_ && keep == keepEndings_) return;
        auto c = std::make_shared<Conversion>();
        c->enc = enc; c->keep = keep; c->crlf = crlf;
        RunJob(L"Checking conversion", [c, layout = layout_, text = area_.GetText()](Job& job, std::wstring&) {
            if (job.Cancelled()) return false;
            std::string bytes;
            if (EncodeOriginal(text, c->enc, c->crlf, *layout, c->keep, bytes, c->error)) c->bytes = bytes.size();
            else if (c->enc == Enc::Ansi && AnsiCodePage() != CP_UTF8) LocateLoss(text, *c, job);
            return !job.Cancelled();
        }, [this, revision = revision_, c](bool ok, bool cancelled, const std::wstring& error) {
            if (cancelled || revision != revision_) return;
            if (!ok) { Note(error, true); return; }
            conversion_ = c;
            RebuildPanel(); Invalidate();
        });
    }
    void ShowConversion(Panel& p) {
        auto c = conversion_;
        p.Section(L"Current save settings");
        p.Label(EncodingSummary(enc_) + L" · " + (keepEndings_ ? layout_->Name() : crlf_ ? L"CRLF" : L"LF"), false);
        p.Label(Opened());
        p.Section(L"Proposed settings");
        p.Label(EncodingSummary(c->enc) + L" · " + (c->keep ? layout_->Name() : c->crlf ? L"CRLF" : L"LF"), false);
        if (c->error.empty()) {
            p.Label(Count(c->bytes) + L" bytes on save", false);
            if (!c->keep) p.Label(c->crlf ? L"All line breaks will become CRLF." : L"All line breaks will become LF.");
            p.Label(L"Applying changes the save settings. The original stays untouched until you save.");
            p.Buttons({{0, L"Apply conversion", [this, c] {
                if (c != conversion_) return;
                conversion_.reset();
                SetEncoding(c->enc, c->crlf, c->keep);
            }, true}});
        } else {
            p.Label(c->error, false);
            if (c->bad.line >= 0) {
                p.Label(Format(L"Line %d · Column %d", c->bad.line + 1, c->bad.col + 1), false);
                p.Buttons({{0, L"Show character", [this, c] {
                    if (c != conversion_) return;
                    auto b = c->bad; b.col += c->units;
                    area_.SetSelection(c->bad, b); Invalidate();
                }}});
            }
            if (c->enc == Enc::Ansi) p.Buttons({{0, L"Use UTF-8", [this, c] {
                PreviewConversion(Enc::Utf8, c->crlf, c->keep);
                if (enc_ == Enc::Utf8 && c->crlf == crlf_ && c->keep == keepEndings_) Note(L"Keeping UTF-8.");
            }}});
        }
        p.Buttons({{0, L"Cancel conversion", [this] { conversion_.reset(); RebuildPanel(); Invalidate(); }}});
    }
    std::wstring ConversionInfo() const {
        if (!conversion_) return L"conversion idle";
        auto& c = *conversion_;
        return Format(L"conversion bytes=%zu error=%d bad=%d:%d", c.bytes, !c.error.empty(), c.bad.line + 1, c.bad.col + 1);
    }
