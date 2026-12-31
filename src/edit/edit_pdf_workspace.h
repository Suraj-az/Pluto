// Included inside PdfEditor. The overview and the single-page view share
// page IDs, selection, PDFium requests and the existing bitmap budget.
    enum Workspace { Organize, Mark, FindPages, ExportPages, FillPages };
    Workspace workspace_ = Organize;
    bool overview_ = false;
    float gridScroll_ = 0;
    int gridColumns_ = 1;
    static constexpr float kGridRow = 178;
    size_t peakPending_ = 0, peakBitmaps_ = 0;
    std::wstring findLabel_;

    int Columns() const { return std::max(1, int(viewW_ / 144.f)); }
    float GridEnd() const {
        return std::max(0.f, (int(model_.size())+Columns()-1)/Columns()*kGridRow-viewH_);
    }
    void RevealTile() {
        float top = current_/Columns()*kGridRow;
        gridScroll_ = std::clamp(gridScroll_, std::min(top, std::max(0.f,top+kGridRow-viewH_)), top);
        gridScroll_ = std::clamp(gridScroll_,0.f,GridEnd());
    }
    void Overview(bool on) {
        if (scanId_) ResetFind();
        EndFill();
        FinishText();
        if (on) {
            if (CurrentTool()!=kSelect) SetTool(kSelect);
            if (workspace_==Mark || workspace_==FillPages) workspace_=Organize;
            PickOnly();
        }
        overview_=on;
        Show(current_,false);
    }
    void WorkspaceChanged(int which) {
        if (which!=FindPages) ResetFind();
        if (which!=ExportPages) review_.reset();
        EndFill();
        FinishText();
        if ((which != Mark || workspace_ == FillPages) && CurrentTool()!=kSelect) SetTool(kSelect);
        workspace_ = Workspace(which);
        outputPanel_ = false;
        if (workspace_==Mark || workspace_==FillPages) overview_=false;
        if (workspace_!=Mark) PickOnly();
        RebuildPanel(); Invalidate();
    }
    void FindMarkup(int dir) {
        const int n = int(model_.size());
        auto needle = ToLower(findLabel_);
        for (int k=1; k<=n; ++k) {
            int i = (current_+n+k*dir)%n;
            for (auto& a : model_[i].annots) {
                if (needle.empty() || (a.kind==Kind::Text && ToLower(a.text).find(needle)!=std::wstring::npos)) {
                    Show(i,true);
                    return;
                }
            }
        }
        NoteInfo(L"No matching markup in this edit.");
    }
    void WorkspacePanel(Panel& p) {
        if (!SaveBlockedReason()) p.Dropdown(L"Task", {L"Pages",L"Mark up",L"Find pages",L"Export",L"Fill"}, int(workspace_),
            [this](int i) { WorkspaceChanged(i); });
        if (workspace_ == Mark || workspace_ == FillPages)
            p.Label(Format(L"Editing page %d only", current_ + 1), false);
        p.Numbers({{L"Go to page",double(current_+1),1,double(model_.size()),0,L"",
            [this](double v) { Show(std::clamp(int(v)-1,0,int(model_.size())-1),true); }}});
        p.Buttons({{0, overview_ ? L"Open page" : L"Page overview", [this] { Overview(!overview_); }}});
        if (overview_ && !SaveBlockedReason()) p.Label(L"Drag pages to reorder. Double-click to open. Shift selects a range. Ctrl toggles a page.");
        if (workspace_==FindPages) {
            FindPanel(p);
            p.Section(L"Find added markup");
            p.TextBox(L"Text in added labels",findLabel_,[this](const std::wstring& s) { findLabel_=s; },L"Any markup");
            p.Buttons({{0,L"Previous",[this] { FindMarkup(-1); }},{0,L"Next",[this] { FindMarkup(1); }}});
            p.Label(L"Searches markup added during this edit.");
            p.Buttons({{0,L"First page",[this] { Show(0,true); }},
                       {0,L"Last page",[this] { Show(int(model_.size())-1,true); }}});
        }
    }
    void PrioritizeThumb(int i, float width) {
        if (i<0 || i>=int(model_.size())) return;
        int w = int(std::clamp(width*Scale()+.5f,1.f,4096.f));
        auto it = bitmaps_.find(Key(DisplayPage(i),w));
        if (it!=bitmaps_.end()) it->second.used=frame_;
        else Request(DisplayPage(i),w,true);
    }
    void RetireInvisible() {
        for (auto& [key, req] : requested_)
            if (req.frame != frame_) req.cancel->store(true);
        std::erase_if(failedRenders_, [this](const auto& pair) { return pair.second != frame_; });
    }
    void DrawOverview(ID2D1DeviceContext* dc, ui::Painter& p) {
        const auto& th = GetTheme();
        if (gridColumns_!=Columns()) { gridColumns_=Columns(); RevealTile(); }
        gridScroll_=std::clamp(gridScroll_,0.f,GridEnd());
        const float cell=viewW_/gridColumns_;
        const int start=int(gridScroll_/kGridRow)*gridColumns_;
        const int end=std::min(int(model_.size()),int(std::ceil((gridScroll_+viewH_)/kGridRow))*gridColumns_);
        auto scale = [&](const PageRef& pg) { return std::min(std::max(1.f,cell-36)/pg.DW(),(kGridRow-56)/pg.DH()); };
        for (int i : {current_,current_-1,current_+1})
            if (i>=start && i<end) PrioritizeThumb(i,scale(model_[i])*model_[i].DW());
        for (int i=start; i<end; ++i) {
            auto& pg=model_[i];
            float x=(i%gridColumns_+.5f)*cell, top=(i/gridColumns_)*kGridRow-gridScroll_;
            float k=scale(pg), w=k*pg.DW(), h=k*pg.DH(), y=top+(kGridRow-24-h)*.5f;
            bool sel=std::binary_search(sel_.begin(),sel_.end(),i);
            auto box=D2D1::RectF(x-cell*.5f+6,top+5,x+cell*.5f-6,top+kGridRow-5);
            p.FillRound(box,ui::Tok::RadiusSm,sel ? th.selection : th.rowAlt);
            if (i==current_) dc->DrawRoundedRectangle(D2D1::RoundedRect(box,ui::Tok::RadiusSm,ui::Tok::RadiusSm),p.Brush(th.accent),2);
            DrawPage(dc,p,i,{x-w*.5f,y,x+w*.5f,y+h},true);
            if (dragging_ && dropAt_ >= 0 && (dropAt_ == i || dropAt_ == i+1)) {
                float line = dropAt_ == i ? box.left-4 : box.right+4;
                p.FillRound({line-1.5f,box.top,line+1.5f,box.bottom},1,th.accent);
            }
            auto title=Format(L"%d",i+1);
            if (!pg.annots.empty()) title+=Format(L"  ·  %zu marks",pg.annots.size());
            p.Text(title,{box.left,box.bottom-25,box.right,box.bottom-3},ui::Tok::Caption,sel ? th.text : th.textDim,1);
        }
    }
    bool OverviewMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        if (msg==WM_MOUSEWHEEL) {
            gridScroll_=std::clamp(gridScroll_-GET_WHEEL_DELTA_WPARAM(wp)/120.f*kGridRow,0.f,GridEnd());
            Invalidate(); return true;
        }
        if (msg == WM_MOUSEMOVE && dragFrom_ >= 0 && (wp & MK_LBUTTON)) {
            if (std::hypot(pt.x-dragStart_.x,pt.y-dragStart_.y) > 6) dragging_ = true;
            if (!dragging_) return true;
            dropAt_ = -1;
            if (pt.x>=0 && pt.x<viewW_ && pt.y>=0 && pt.y<viewH_) {
                if (pt.y < 20) gridScroll_ = std::max(0.f,gridScroll_-12);
                if (pt.y > viewH_-20) gridScroll_ = std::min(GridEnd(),gridScroll_+12);
                int row = int((pt.y+gridScroll_)/kGridRow);
                dropAt_ = std::min(int(model_.size()),row*Columns()+int(pt.x*Columns()/viewW_+.5f));
            }
            Invalidate();
            return true;
        }
        if (msg == WM_LBUTTONUP && dragFrom_ >= 0) {
            int at = dropAt_, from = dragFrom_;
            bool moved = dragging_;
            CancelCanvasGesture();
            if (!moved) Show(from,true);
            else if (at >= 0 && pt.x>=0 && pt.x<viewW_ && pt.y>=0 && pt.y<viewH_) MoveTo(at);
            return true;
        }
        if (msg!=WM_LBUTTONDOWN && msg!=WM_LBUTTONDBLCLK && msg!=WM_RBUTTONUP) return true;
        if (pt.x<0 || pt.x>=viewW_ || pt.y<0 || pt.y>=viewH_) return true;
        int i=int((pt.y+gridScroll_)/kGridRow)*Columns()+int(pt.x*Columns()/viewW_);
        if (i>=int(model_.size())) return true;
        if (SaveBlockedReason()) {
            if (msg==WM_LBUTTONDBLCLK) overview_=false;
            if (msg!=WM_RBUTTONUP) Show(i,true);
            return true;
        }
        if (msg==WM_RBUTTONUP) {
            if (!std::binary_search(sel_.begin(),sel_.end(),i)) Show(i,true);
            ContextMenu(false,pt,true);
        } else if (msg==WM_LBUTTONDBLCLK) { overview_=false; Show(i,true); }
        else if (wp&MK_CONTROL) {
            auto it=std::lower_bound(sel_.begin(),sel_.end(),i);
            if (it!=sel_.end() && *it==i) {
                if (sel_.size()>1) sel_.erase(it);
                Show(sel_.front(),false);
            } else { sel_.insert(it,i); Show(i,false); }
        } else if (wp & MK_SHIFT) Navigate(i,true);
        else {
            dragFrom_ = i;
            dragStart_ = pt;
            if (!std::binary_search(sel_.begin(),sel_.end(),i)) sel_ = {i};
            current_ = i;
            // Keep the grid still while the mouse is down, even on a partly visible tile.
            RebuildPanel();
            Invalidate();
        }
        return true;
    }
    bool CancelCanvasGesture() override {
        if (dragFrom_ < 0) return CancelPageGesture();
        dragFrom_ = dropAt_ = -1;
        dragging_ = false;
        Invalidate();
        return true;
    }
    // Reorder, undo and redo can move the page the user is reading.
    void RestoreModel(const Model& m) {
        ResetOutputs();
        RestoringEdit();
        ResetFind();
        uint32_t page=model_[current_].id;
        std::set<uint32_t> chosen;
        for (int k : sel_) if (k>=0 && k<int(model_.size())) chosen.insert(model_[k].id);
        model_=m;
        sel_.clear();
        for (int k=0; k<int(model_.size()); ++k) {
            if (model_[k].id==page) current_=k;
            if (chosen.count(model_[k].id)) sel_.push_back(k);
        }
        FixSelection();
        Show(current_,false);
    }
