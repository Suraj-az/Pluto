// Included by PdfEditor. Form entries become ordinary page content.
// The reusable stroke lives only for the lifetime of this editor window.
    enum class Fill { None, Check, Date, Draw, Stamp };
    Fill fill_ = Fill::None;
    Annot storedMark_;
    uint32_t writingMark_ = 0;
    bool signatureRisk_ = false;
    bool replacingText_ = false;
    bool existingText_ = false;

    bool NewCopyOnly() const override { return originalRisks_!=0; }
    bool CommitTyping() override { FinishText(); return true; }
    void EndFill() {
        fill_ = Fill::None;
        writingMark_ = 0;
    }
    void ChooseFill(Fill mode) {
        FinishText();
        PickOnly();
        SetTool(mode == Fill::Draw ? kInk : kSelect);
        workspace_ = FillPages;
        overview_ = false;
        writingMark_ = 0;
        fill_ = mode;
        RebuildPanel();
        Invalidate();
    }
    void FormPanel(Panel& p) {
        p.Buttons({{0,L"Check mark",[this] { ChooseFill(Fill::Check); }},
                   {0,L"Today's date",[this] { ChooseFill(Fill::Date); }}});
        if (fill_ == Fill::Draw) {
            p.Label(L"Write on the page. Each stroke joins one visual mark. Finish to use it again.");
            p.Buttons({{0,L"Finish mark",[this] { ChooseFill(Fill::None); }}});
        } else {
            p.Buttons({{ui::Icon::Pen,L"Draw mark",[this] { ChooseFill(Fill::Draw); }},
                       {0,L"Use mark",[this] { ChooseFill(Fill::Stamp); },false,!storedMark_.pts.empty()}});
            if (!storedMark_.pts.empty())
                p.Buttons({{0,L"Forget saved mark",[this] { storedMark_ = {}; ChooseFill(Fill::None); }}});
            if (fill_ != Fill::None) p.Label(L"Click the page to place it. Esc cancels.");
        }
        p.Label(L"Marks are visual only. They do not sign a PDF digitally. Reuse ends when you close this window.");
    }
    void TextFieldControls(Panel& p) {
        if (auto* a = Selected(); a && a->kind == Kind::Text) {
            if (textEdit_) p.Buttons({{0,L"Finish text",[this] { FinishText(); }}});
            else p.Buttons({{0,L"Edit text",[this] { EditExistingText(); }}});
        }
    }

    void EditExistingText() {
        Annot* a = Selected();
        if (!a || a->kind != Kind::Text || textEdit_) return;
        EndFill();
        PickOnly(a->id);
        textBefore_ = model_;
        textEdit_ = existingText_ = true;
        textId_ = a->id;
        replacingText_ = false;
        workspace_ = Mark;
        Note(L"Type to append, or select all to replace the field. Esc finishes.");
        RebuildPanel();
        Invalidate();
    }
    void TypeInField(Annot& a, wchar_t ch) {
        if (replacingText_) { a.text.clear(); replacingText_ = false; }
        if (a.text.size() >= 4096) { Note(L"Use a second field for more text.",true); return; }
        a.textWidth = 0;
        a.text.push_back(ch);
        Invalidate();
    }

    void PlaceField(D2D1_POINT_2F q) {
        auto& page = model_[current_];
        Annot a;
        a.color = Rgb(0x151515);
        a.width = 1.7f;
        const wchar_t* action = L"Place mark";
        if (fill_ == Fill::Check) {
            action = L"Check mark";
            a.kind = Kind::Ink;
            float size = std::clamp(fontSize_,8.f,32.f);
            a.pts = {{q.x-size*.45f,q.y},{q.x-size*.12f,q.y+size*.33f},{q.x+size*.48f,q.y-size*.43f}};
        } else if (fill_ == Fill::Date) {
            action = L"Add date";
            SYSTEMTIME dt{};
            GetLocalTime(&dt);
            a.kind = Kind::Text;
            a.pts = {q};
            a.text = Format(L"%04u-%02u-%02u",dt.wYear,dt.wMonth,dt.wDay);
            a.fontSize = fontSize_;
            MeasureField(a);
        } else {
            if (storedMark_.pts.empty()) return;
            a = storedMark_;
            auto b = Bounds(a);
            for (auto& pt : a.pts) { pt.x += q.x-b.left; pt.y += q.y-b.top; }
        }
        auto box = Bounds(a);
        if (box.right-box.left > page.DW() || box.bottom-box.top > page.DH()) {
            Note(L"The mark is larger than this page.",true); return;
        }
        float dx = std::clamp(0.f,-box.left,page.DW()-box.right);
        float dy = std::clamp(0.f,-box.top,page.DH()-box.bottom);
        for (auto& pt : a.pts) { pt.x+=dx; pt.y+=dy; }
        Model before = model_;
        PickOnly(a.id = nextId_++);
        page.annots.push_back(std::move(a));
        EndFill();
        Commit(action,std::move(before));
    }
    void AddStroke() {
        if (live_.pts.size()<2) return;
        Model before = model_;
        auto& page = model_[current_];
        Annot* ink = nullptr;
        for (auto& a : page.annots) if (a.id == writingMark_) ink = &a;
        if (!ink) {
            page.annots.push_back(live_);
            ink = &page.annots.back();
            writingMark_ = ink->id;
        } else {
            if (ink->pts.size()+live_.pts.size()>32768) { Note(L"Finish this mark first.",true); return; }
            ink->breaks.push_back(ink->pts.size());
            ink->pts.insert(ink->pts.end(),live_.pts.begin(),live_.pts.end());
        }
        storedMark_ = *ink;
        PickOnly();
        Commit(L"Draw mark",std::move(before));
    }
    bool CancelPageGesture() {
        if (!moving_ && !drawing_) return false;
        if (moving_ && dragMarks_.page) model_[current_].annots = std::move(dragMarks_.marks);
        dragMarks_ = {};
        moving_ = drawing_ = pageDrag_ = false;
        live_ = {};
        Invalidate();
        return true;
    }
    void RestoringEdit() {
        EndFill();
        textEdit_ = existingText_ = replacingText_ = false;
        textBefore_.clear();
        PickOnly();
    }
