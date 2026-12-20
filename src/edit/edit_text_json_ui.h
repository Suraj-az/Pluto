// Inside TextEditor. Keep previews inert and separate from the document and Undo.
    std::shared_ptr<JsonReview> json_;
    std::unique_ptr<TextArea> jsonPreview_;

    TextArea& ViewArea() { return draftView_ ? *draftView_ : cueView_ ? cueView_->list : jsonPreview_ ? *jsonPreview_ : area_; }
    void ClearJson() { jsonPreview_.reset(); json_.reset(); }
    void CheckJson(JsonReview::Mode mode) {
        if (Ext() != L"json" || !loaded_ || ForegroundJob()) return;
        if (area_.LineCount() > 250000 || area_.CharCount() > (4u << 20)) {
            Note(L"JSON review supports up to 250,000 lines and 4 million characters.", true);
            return;
        }
        ClearJson();
        area_.CloseBar();
        area_.CloseGroup();
        auto result = std::make_shared<JsonReview>(mode);
        RunJob(L"Checking JSON", [result, text = area_.GetText()](Job& job, std::wstring&) {
            JsonReader reader(text, *result, job);
            if (!reader.Run()) std::wstring().swap(result->output);
            return !job.Cancelled();
        }, [this, result, revision = revision_](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled || revision_ != revision) return;
            if (!ok) { Note(err, true); return; }
            json_ = result;
            if (result->changed) {
                jsonPreview_ = std::make_unique<TextArea>();
                auto& v = *jsonPreview_;
                v.win = this;
                v.readOnly = true;
                v.fontSize = area_.fontSize;
                v.wrap = area_.wrap;
                v.lineNumbers = area_.lineNumbers;
                v.SetText(result->output);
            }
            RebuildPanel(); Invalidate();
        });
    }
    void LocateJsonError() {
        if (!json_ || json_->error.empty()) return;
        auto a = json_->where, b = a;
        const auto& s = area_.Lines()[a.line];
        if (a.col < int(s.size())) b.col += IS_HIGH_SURROGATE(s[a.col]) && a.col + 1 < int(s.size()) ? 2 : 1;
        area_.SetSelection(a, b);
        Invalidate();
    }
    void ApplyJson() {
        if (!jsonPreview_ || !json_ || area_.readOnly || ForegroundJob()) return;
        auto r = json_;
        ClearJson();
        area_.ReplaceDocument(r->output, r->mode == JsonReview::Compact ? L"Compact JSON" : L"Format JSON");
        RebuildPanel(); Invalidate();
    }
    void JsonPanel(Panel& p) {
        if (jsonPreview_) {
            p.Section(json_->mode == JsonReview::Compact ? L"Compact JSON" : L"Format JSON");
            auto count = [](size_t n) { return std::to_wstring(n) + (n == 1 ? L" line" : L" lines"); };
            p.Label(count(area_.LineCount()) + L" → " + count(json_->lines), false);
            p.Label(L"Only whitespace outside strings changes. Names, order and numbers stay as written.");
            if (keepEndings_ && !layout_->mixed.empty() && json_->lines != layout_->mixed.size() + 1)
                p.Label(L"This file mixes line endings. After applying, choose Windows or Unix line endings to save.");
            p.Buttons({{0, L"Apply JSON", [this] { ApplyJson(); }, true},
                       {0, L"Cancel preview", [this] { ClearJson(); RebuildPanel(); Invalidate(); }}});
            return;
        }
        p.Section(L"JSON");
        p.Buttons({{0, L"Validate", [this] { CheckJson(JsonReview::Validate); }},
                   {0, L"Format…", [this] { CheckJson(JsonReview::FormatLines); }, false, !area_.readOnly},
                   {0, L"Compact…", [this] { CheckJson(JsonReview::Compact); }, false, !area_.readOnly}});
        if (!json_) return;
        if (!json_->error.empty()) {
            auto a = json_->where;
            p.Label(Format(L"Line %d · Column %d", a.line + 1, a.col + 1), false);
            p.Label(json_->error, false);
            p.Buttons({{0, L"Go to error", [this] { LocateJsonError(); }}});
        } else if (json_->mode == JsonReview::Validate)
            p.Label(Format(L"Valid JSON · %zu tokens", json_->tokens), false);
        else p.Label(L"Valid JSON · Already in this format.");
    }
    std::wstring JsonState() const {
        if (!json_) return L"json idle";
        if (!json_->error.empty()) return Format(L"json error %d:%d ", json_->where.line + 1, json_->where.col + 1) + json_->error;
        return Format(L"json valid tokens=%zu preview=%d", json_->tokens, jsonPreview_ != nullptr);
    }
