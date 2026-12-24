// Included by PdfEditor. IDs belong to this edit. Existing PDF objects are
// deliberately absent from this list, including marks in a reopened copy.
    std::set<uint32_t> extraMarks_;
    struct MarkStyle {
        Kind kind;
        D2D1_COLOR_F color;
        float width, size;
    };
    std::optional<MarkStyle> copiedStyle_;

    void PickOnly(uint32_t id = 0) {
        selAnnot_ = id;
        extraMarks_.clear();
    }
    bool Picked(uint32_t id) const {
        return id && (id == selAnnot_ || extraMarks_.contains(id));
    }
    void PickMark(uint32_t id, bool toggle) {
        if (!toggle) {
            if (!Picked(id)) PickOnly(id);
        } else if (id && id == selAnnot_) {
            selAnnot_ = extraMarks_.empty() ? 0 : *extraMarks_.begin();
            extraMarks_.erase(selAnnot_);
        } else if (id && !extraMarks_.erase(id)) {
            if (selAnnot_) extraMarks_.insert(selAnnot_);
            selAnnot_ = id;
        }
        if (selAnnot_) {
            ResetFind();
            review_.reset();
            workspace_ = Mark;
        }
        RebuildPanel();
        Invalidate();
    }
    void ChooseMark(bool all) {
        auto& list = model_[current_].annots;
        if (list.empty()) return;
        EndFill();
        SetTool(kSelect);
        uint32_t id = list.back().id;
        if (!all) for (size_t i = 1; i < list.size(); ++i)
            if (list[i].id == selAnnot_) id = list[i-1].id;
        PickOnly(id);
        if (all) for (const auto& a : list) if (a.id != id) extraMarks_.insert(a.id);
        PickMark(id, false);
    }

    // The history entry swaps just this page's markup. A drag or nudge on a
    // long document need not copy the other pages, their strokes or bitmaps.
    struct MarkSelection {
        uint32_t primary;
        std::set<uint32_t> extra;
    };
    struct MarkEdit {
        uint32_t page;
        std::vector<Annot> marks;
        MarkSelection picked;
    };
    MarkEdit BeforeMarks() const {
        auto& page = model_[current_];
        return {page.id, page.annots, {selAnnot_, extraMarks_}};
    }
    MarkEdit dragMarks_{};
    void FinishMarks(const wchar_t* title, MarkEdit before) {
        ResetFind();
        auto state = std::make_shared<MarkEdit>(std::move(before));
        auto restore = [this, state](const MarkSelection& pick) {
            auto page = std::find_if(model_.begin(), model_.end(), [&](auto& p) { return p.id == state->page; });
            if (page == model_.end()) return;
            RestoringEdit();
            ResetFind();
            page->annots.swap(state->marks);
            if (current_ == int(page - model_.begin()) && workspace_ == Mark && !overview_) {
                selAnnot_ = pick.primary;
                extraMarks_ = pick.extra;
            }
            RebuildPanel();
            Invalidate();
        };
        auto bytes = [](const auto& list) {
            size_t n = list.capacity() * sizeof(Annot);
            for (const auto& a : list) n += a.pts.capacity() * sizeof(D2D1_POINT_2F)
                + a.text.capacity() * sizeof(wchar_t) + a.breaks.capacity() * sizeof(size_t);
            return n;
        };
        PushUndo(title, [restore, state] { restore(state->picked); },
                 [restore, after = MarkSelection{selAnnot_,extraMarks_}] { restore(after); },
                 L"", std::max(bytes(state->marks), bytes(model_[current_].annots)));
        RebuildPanel();
        Invalidate();
    }

    // Measure once when a field is committed or resized. Thin and wide
    // letters have very different extents, especially on rotated pages.
    void MeasureField(Annot& a) {
        a.textWidth = 0;
        if (a.kind != Kind::Text || a.text.empty()) return;
        ComPtr<IDWriteTextFormat> fmt;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(DWrite()->CreateTextFormat(L"Arial", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,DWRITE_FONT_STRETCH_NORMAL,a.fontSize,L"",&fmt))) return;
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (FAILED(DWrite()->CreateTextLayout(a.text.c_str(),UINT32(a.text.size()),fmt.Get(),4000,4000,&layout))) return;
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics))) a.textWidth = metrics.widthIncludingTrailingWhitespace;
    }
    static bool StrokeKind(Kind k) {
        return k == Kind::Line || k == Kind::Arrow || k == Kind::Rect || k == Kind::Ink;
    }
    static D2D1_RECT_F MarkBox(const Annot& a) {
        auto b = Bounds(a);
        float pad = 2.f + (StrokeKind(a.kind) ? 0.f : a.width * .5f);
        b.left += pad; b.top += pad; b.right -= pad; b.bottom -= pad;
        if (a.kind == Kind::Arrow && a.pts.size() > 1) {
            auto p = a.pts.front(), q = a.pts.back();
            float x = q.x-p.x, y = q.y-p.y;
            float scale = std::max(8.f, a.width * 4) / std::max(.001f, std::hypot(x,y));
            for (float sign : {-.55f,.55f}) {
                float u = q.x - (x + sign*y)*scale, v = q.y - (y - sign*x)*scale;
                b.left = std::min(b.left,u); b.right = std::max(b.right,u);
                b.top = std::min(b.top,v); b.bottom = std::max(b.bottom,v);
            }
        }
        return b;
    }
    static bool MarkHit(const Annot& a, D2D1_POINT_2F q, float slop) {
        if (a.pts.empty()) return false;
        auto b = MarkBox(a);
        if (q.x < b.left-slop || q.x > b.right+slop || q.y < b.top-slop || q.y > b.bottom+slop) return false;
        if (!StrokeKind(a.kind)) return true;
        float radius = slop + a.width * .5f;
        if (a.kind == Kind::Rect) {
            return std::min({q.x-b.left,b.right-q.x,q.y-b.top,b.bottom-q.y}) <= radius + a.width * .5f;
        }
        if (a.kind == Kind::Arrow) {
            auto p = a.pts.front(), tip = a.pts.back();
            float x = p.x-tip.x, y = p.y-tip.y;
            float len = std::max(.001f,std::hypot(x,y));
            float u = q.x-tip.x, v = q.y-tip.y, d = (u*x+v*y)/len;
            if (d >= 0 && d <= std::max(8.f,a.width*4) && std::abs(u*y-v*x)/len <= d*.55f+slop) return true;
        }
        for (size_t i = 0; i < a.pts.size(); ++i) {
            auto p = a.pts[i], r = i && !std::binary_search(a.breaks.begin(), a.breaks.end(), i) ? a.pts[i-1] : p;
            float x = r.x-p.x, y = r.y-p.y, u = q.x-p.x, v = q.y-p.y;
            float t = std::clamp((x*u+y*v)/std::max(.00001f,x*x+y*y),0.f,1.f);
            u -= t*x; v -= t*y;
            if (u*u + v*v <= radius*radius) return true;
        }
        return false;
    }
    int HitAnnot(D2D1_POINT_2F q) {
        const auto& list = model_[current_].annots;
        float slop = std::clamp(3.f / std::max(.001f, PageScale()), .5f, 12.f);
        for (int i = int(list.size()) - 1; i >= 0; --i) if (MarkHit(list[i], q, slop)) return i;
        return -1;
    }

    D2D1_RECT_F GroupBox() const {
        D2D1_RECT_F b{};
        bool first = true;
        for (const auto& a : model_[current_].annots) if (Picked(a.id)) {
            auto r = MarkBox(a);
            if (first) { b = r; first = false; }
            else {
                b.left = std::min(b.left,r.left); b.right = std::max(b.right,r.right);
                b.top = std::min(b.top,r.top); b.bottom = std::max(b.bottom,r.bottom);
            }
        }
        return b;
    }
    static void TranslateMark(Annot& a, float dx, float dy) {
        for (auto& pt : a.pts) { pt.x += dx; pt.y += dy; }
    }
    // Move by one shared delta. A stroke already touching an edge may be
    // pulled back onto the page without pushing its neighbours out of place.
    D2D1_POINT_2F ShiftMarks(float dx, float dy) {
        auto& pg = model_[current_];
        auto r = GroupBox();
        dx = std::clamp(dx,std::min(0.f,-r.left),std::max(0.f,pg.DW()-r.right));
        dy = std::clamp(dy,std::min(0.f,-r.top),std::max(0.f,pg.DH()-r.bottom));
        if (dx || dy) for (auto& a : pg.annots) if (Picked(a.id)) TranslateMark(a,dx,dy);
        return {dx,dy};
    }
    void NudgeMarks(UINT vk, bool large) {
        float step = large ? 10.f : 1.f;
        auto before = BeforeMarks();
        auto d = ShiftMarks(vk == VK_LEFT ? -step : vk == VK_RIGHT ? step : 0,
                            vk == VK_UP ? -step : vk == VK_DOWN ? step : 0);
        if (d.x || d.y) FinishMarks(L"Nudge markup", std::move(before));
    }
    void DuplicateMarks() {
        if (!Selected()) return;
        auto& list = model_[current_].annots;
        size_t points = 0;
        for (auto& a : list) points += a.pts.size() * (Picked(a.id) ? 2 : 1);
        if (list.size()+extraMarks_.size()+1 > 2000 || points > 500000) {
            Note(L"Too many marks to duplicate on this page.",true); return;
        }
        auto before = BeforeMarks();
        auto box = GroupBox();
        std::set<uint32_t> extra;
        uint32_t primary = 0;
        for (const auto& a : before.marks) if (Picked(a.id)) {
            list.push_back(a);
            list.back().id = nextId_++;
            if (a.id == selAnnot_) primary = list.back().id;
            else extra.insert(list.back().id);
        }
        selAnnot_ = primary;
        extraMarks_ = std::move(extra);
        auto& pg = model_[current_];
        ShiftMarks(box.right+10 > pg.DW() && box.left >= 10 ? -10.f : 10.f,
                   box.bottom+10 > pg.DH() && box.top >= 10 ? -10.f : 10.f);
        FinishMarks(L"Duplicate markup",std::move(before));
    }
    void AlignMarks(int axis) {
        if (extraMarks_.empty()) return;
        auto before = BeforeMarks();
        auto b = GroupBox();
        bool changed = false;
        for (auto& a : model_[current_].annots) if (Picked(a.id)) {
            auto r = MarkBox(a);
            float x = 0, y = 0;
            switch (axis) {
            case 0: x = b.left-r.left; break;
            case 1: x = (b.left-r.left + b.right-r.right)*.5f; break;
            case 2: x = b.right-r.right; break;
            case 3: y = b.top-r.top; break;
            case 4: y = (b.top-r.top + b.bottom-r.bottom)*.5f; break;
            case 5: y = b.bottom-r.bottom; break;
            }
            changed |= x != 0 || y != 0;
            TranslateMark(a,x,y);
        }
        if (changed) FinishMarks(L"Align markup",std::move(before));
    }
    void StackMarks(bool front) {
        auto& list = model_[current_].annots;
        auto before = BeforeMarks();
        std::stable_partition(list.begin(),list.end(),[&](const Annot& a) { return Picked(a.id) != front; });
        if (!std::equal(list.begin(),list.end(),before.marks.begin(),[](auto& a, auto& b) { return a.id == b.id; }))
            FinishMarks(front ? L"Bring to front" : L"Send to back",std::move(before));
    }
    void ApplyMarkStyle() {
        if (!copiedStyle_) return;
        auto& s = *copiedStyle_;
        auto before = BeforeMarks();
        bool applied = false;
        for (auto& a : model_[current_].annots) if (Picked(a.id) && a.kind != Kind::Cover &&
            (a.kind == s.kind || (StrokeKind(a.kind) && StrokeKind(s.kind)))) {
            a.color = s.color;
            if (a.kind == Kind::Text) { a.fontSize = s.size; MeasureField(a); }
            if (StrokeKind(a.kind)) a.width = s.width;
            applied = true;
        }
        if (applied) FinishMarks(L"Apply style",std::move(before));
        else Note(L"Select compatible text, highlights or strokes.");
    }

    static bool HasCover(const Model& pages) {
        for (const auto& pg : pages) for (const auto& a : pg.annots) if (a.kind == Kind::Cover) return true;
        return false;
    }
    void MarkPanel(Panel& p) {
        if (textEdit_ || model_.empty()) return;
        auto& list = model_[current_].annots;
        auto a = Selected();
        if (!extraMarks_.empty()) p.Section(Format(L"%zu marks selected",extraMarks_.size()+1));
        else p.Section(a ? KindName(a->kind) : L"Select markup");
        if (list.empty()) {
            p.Label(L"Only marks added in this edit can be selected. Original page content stays fixed.");
            return;
        }
        p.Buttons({{0,a ? L"Select below" : L"Select top",[this] { ChooseMark(false); }},
                   {0,L"All marks",[this] { ChooseMark(true); }}});
        if (!a) {
            p.Label(L"Use Select / move and Ctrl-click to group marks added in this edit. Original page content stays fixed.");
            return;
        }
        p.Buttons({{0,L"Duplicate",[this] { DuplicateMarks(); }},
                   {ui::Icon::Delete,L"Delete markup",[this] { DeleteMarkup(); }}});
        if (!extraMarks_.empty()) {
            p.Section(L"Align selection");
            p.Buttons({{0,L"Left",[this] { AlignMarks(0); }},{0,L"Centre",[this] { AlignMarks(1); }},{0,L"Right",[this] { AlignMarks(2); }}});
            p.Buttons({{0,L"Top",[this] { AlignMarks(3); }},{0,L"Middle",[this] { AlignMarks(4); }},{0,L"Bottom",[this] { AlignMarks(5); }}});
        }
        if (list.size() > extraMarks_.size()+1)
            p.Buttons({{0,L"Bring to front",[this] { StackMarks(true); }},{0,L"Send to back",[this] { StackMarks(false); }}});
        if (!extraMarks_.empty() && a->kind != Kind::Cover)
            p.Label(L"Style affects compatible marks. Copy style uses the last selected mark.");
        if (a->kind != Kind::Cover) p.Buttons({{0,L"Copy style",[this] {
            if (auto s = Selected()) {
                copiedStyle_ = MarkStyle{s->kind,s->color,s->width,s->fontSize};
                RebuildPanel();
                Note(L"Style copied for this window.");
            }
        }},{0,L"Apply style",[this] { ApplyMarkStyle(); },false,bool(copiedStyle_)}});
        p.Label(L"Ctrl-click to group marks. Arrows move 1 pt, or 10 pt with Shift. Original page content stays fixed.");
    }
    std::wstring MarkInfo() const {
        auto& page = model_[current_];
        std::wstring out = Format(L"marks=%zu selected=%zu primary=%u cover=%d",page.annots.size(),
            selAnnot_ ? extraMarks_.size()+1 : 0,selAnnot_,int(HasCover(model_)));
        for (const auto& a : page.annots) {
            auto b = MarkBox(a);
            out += Format(L" [%u %d %.2f %.2f %.2f %.2f %.1f %d]",a.id,int(a.kind),b.left,b.top,b.right,b.bottom,
                          a.width,int(Picked(a.id)));
        }
        return out;
    }
