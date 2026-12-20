// Inside TextEditor. Markdown is opt-in. Write mode has no renderer, timer
// or further parsing work. The source editor always owns history and saves.
    int mdMode_ = 0; // Write / Preview / Split
#ifdef GLIMPSE_WITH_DOCS
    static constexpr wchar_t kMdOwner[] = L"PlutoMarkdownOwner";
    static constexpr UINT_PTR kMdTimer = 0x7098;
    std::shared_ptr<MarkdownView> md_, mdWorking_;
    std::wstring mdError_;
    bool mdTimer_ = false, mdScrollSource_ = false, mdIgnoreSource_ = false, mdSelecting_ = false;
    int mdSeenLine_ = -1, mdParses_ = 0;
    float mdDivider_ = 0, mdRight_ = 0;
    bool mdScrollDrag_ = false;
    bool CanFormat() const {
        return markdown_ && (Ext() == L"md" || Ext() == L"markdown" || Ext() == L"mkd" || Ext() == L"mdown");
    }
    bool CurrentMarkdown() const { return md_ && md_->revision == revision_ && !mdWorking_ && !mdTimer_; }
    void StopMdTimer() {
        if (mdTimer_) KillTimer(Hwnd(), kMdTimer);
        mdTimer_ = false;
        RemovePropW(Hwnd(), kMdOwner);
    }
    void StopMarkdown() {
        StopMdTimer();
        if (mdWorking_) mdWorking_->obsolete = true;
        md_.reset(); mdError_.clear(); mdMode_ = 0;
        mdScrollDrag_ = mdSelecting_ = mdIgnoreSource_ = mdScrollSource_ = false;
    }
    void ScheduleMarkdown() {
        if (!mdMode_) return;
        if (mdWorking_) mdWorking_->obsolete = true;
        mdError_.clear();
        if (!SetPropW(Hwnd(), kMdOwner, this)) { StopMarkdown(); return; }
        mdTimer_ = SetTimer(Hwnd(), kMdTimer, 180, [](HWND h, UINT, UINT_PTR timer, DWORD) {
            KillTimer(h, timer);
            auto self = static_cast<TextEditor*>(GetPropW(h, kMdOwner));
            if (!self || !self->mdTimer_) return;
            self->StopMdTimer();
            try { self->ReadMarkdown(); } catch (...) { self->StopMarkdown(); self->RebuildPanel(); }
        }) != 0;
        if (!mdTimer_) { StopMdTimer(); ReadMarkdown(); }
    }
    void ReadMarkdown() {
        if (!mdMode_ || mdWorking_ || !CanFormat()) return;
        if (JobRunning()) { ScheduleMarkdown(); return; }
        if (area_.LineCount() > 100000 || area_.CharCount() > (2u << 20)) {
            mdError_ = L"Use Write for documents over 100,000 lines or 2 million characters.";
            md_.reset();
            RebuildPanel(); Invalidate(); return;
        }
        auto view = std::make_shared<MarkdownView>();
        view->revision = revision_;
        mdWorking_ = view;
        ++mdParses_;
        RunJob(L"Formatting Markdown", [view, text = area_.GetText()](Job& job, std::wstring& err) mutable {
            return view->Read(text, job, err);
        }, [this, view](bool ok, bool cancelled, const std::wstring& err) {
            mdWorking_.reset();
            if (!mdMode_ || cancelled || !CanFormat()) return;
            if (view->obsolete || view->revision != revision_) {
                if (!mdTimer_) ReadMarkdown();
                return;
            }
            if (ok) {
                view->Anchor(mdMode_ == 1 && md_ ? md_->Line() : size_t(area_.firstVisible));
                md_ = view;
                mdError_.clear();
                mdSeenLine_ = area_.firstVisible;
            } else {
                md_.reset();
                mdError_ = err.empty() ? L"Cannot preview this document. Use Write." : err;
            }
            RebuildPanel(); Invalidate();
        }, JobFlags::Quiet);
    }
    void SetMdMode(int mode) {
        if (mode == mdMode_ || (mode && !CanFormat())) return;
        area_.CloseBar();
        if (mdMode_ == 1 && md_ && mode != 1) area_.ScrollToLine(int(md_->Line()));
        if (!mode) StopMarkdown();
        else {
            mdMode_ = mode;
            mdSeenLine_ = -1;
            mdIgnoreSource_ = true;
            mdSelecting_ = false;
            if (!md_ && !mdTimer_) ReadMarkdown();
        }
        RebuildPanel(); Invalidate();
    }
    void JumpHeading(int direction, size_t which = 0) {
        if (!CurrentMarkdown() || md_->headings.empty()) return;
        auto& headings = md_->headings;
        if (direction) {
            auto it = std::lower_bound(headings.begin(), headings.end(), md_->Line(),
                [&](auto& heading, size_t line) { return md_->SourceOf(heading.row) < line; });
            if (direction < 0) which = it == headings.begin() ? headings.size() - 1 : size_t(it - headings.begin() - 1);
            else {
                if (it != headings.end() && md_->SourceOf(it->row) == md_->Line()) ++it;
                which = it == headings.end() ? 0 : size_t(it - headings.begin());
            }
        }
        if (which >= headings.size()) return;
        md_->SetRow(headings[which].row);
        mdScrollSource_ = true;
        Invalidate(); RebuildPanel();
    }
    void MarkdownPanel(Panel& p) {
        if (!markdown_) return;
        if (!CanFormat()) {
            if (Ext() == L"mdx") p.Label(L"MDX is editable as source. Scripts and components stay inactive.");
            return;
        }
        p.Segmented(L"View", {{0, L"Write"}, {0, L"Preview"}, {0, L"Split"}}, mdMode_,
                    [this](int mode) { SetMdMode(mode); });
        if (!mdMode_) return;
        if (!mdError_.empty()) { p.Label(mdError_, false); return; }
        p.Label(L"Links and external images stay inactive.");
        if (!md_) { p.Label(L"Formatting…"); return; }
        auto& headings = md_->headings;
        if (!headings.empty()) {
            p.Section(Format(L"Headings · %zu", headings.size()));
            if (headings.size() <= 300) {
                std::vector<std::wstring> items;
                int current = 0;
                for (auto& h : headings) {
                    auto line = md_->SourceOf(h.row);
                    if (line <= md_->Line()) current = int(items.size());
                    items.push_back(std::to_wstring(line + 1) + L" · " + h.name);
                }
                p.Dropdown(L"Jump to", items, current, [this](int i) { JumpHeading(0, size_t(i)); });
            }
            p.Buttons({{0, L"Previous heading", [this] { JumpHeading(-1); }},
                       {0, L"Next heading", [this] { JumpHeading(1); }}});
        }
        p.Buttons({{0, L"Edit this section", [this] {
            if (!CurrentMarkdown()) return;
            int line = int(md_->Line() + 1);
            SetMdMode(0);
            area_.GoToLine(line);
            RebuildPanel();
        }}});
    }
    void RenderMarkdown(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
        auto& th = GetTheme();
        mdRight_ = rc.right;
        mdDivider_ = mdMode_ == 2 ? std::floor(rc.right * 0.5f) : 0.f;
        if (mdMode_ == 2) {
            auto source = D2D1::RectF(0, 0, mdDivider_, rc.bottom);
            dc->PushAxisAlignedClip(source, D2D1_ANTIALIAS_MODE_ALIASED);
            area_.Render(dc, source);
            dc->PopAxisAlignedClip();
            if (md_ && !mdIgnoreSource_ && !mdScrollSource_ && area_.firstVisible != mdSeenLine_)
                md_->Anchor(size_t(area_.firstVisible));
            mdSeenLine_ = area_.firstVisible;
            mdIgnoreSource_ = false;
        }
        auto pane = D2D1::RectF(mdDivider_, rc.top, rc.right, rc.bottom);
        ui::Painter p(dc, th, DWrite());
        if (md_) md_->Draw(dc, DWrite(), th, pane, std::clamp(area_.fontSize + 2.f, 11.f, 36.f));
        else {
            p.FillRound(pane, 0, th.bg);
            p.Text(mdError_.empty() ? L"Formatting…" : L"Preview unavailable", pane, ui::Tok::Body, th.textDim, 1);
        }
        if (mdMode_ == 2) {
            p.FillRound({mdDivider_, 0, mdDivider_ + 1, rc.bottom}, 0, th.border);
            if (md_ && mdScrollSource_ && int(md_->Line()) != mdSeenLine_) {
                area_.ScrollToLine(int(md_->Line()));
                mdIgnoreSource_ = true;
            }
        }
        mdScrollSource_ = false;
    }
    bool MarkdownMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        if (msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED || (msg == WM_MOUSEMOVE && !(wp & MK_LBUTTON)))
            mdScrollDrag_ = false;
        if (md_ && msg == WM_LBUTTONDOWN && md_->HasScroll() && pt.x >= mdRight_ - 13.f) mdScrollDrag_ = true;
        if (md_ && mdScrollDrag_ && (msg == WM_LBUTTONDOWN || msg == WM_MOUSEMOVE)) {
            md_->ScrollFraction(pt.y);
            mdScrollSource_ = true; Invalidate(); return true;
        }
        bool source = mdMode_ == 2 && (mdSelecting_ || pt.x < mdDivider_);
        if (msg == WM_LBUTTONDOWN) mdSelecting_ = source;
        if (msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED) mdSelecting_ = false;
        if (source) return area_.Mouse(msg, pt, wp);
        if (msg == WM_MOUSEWHEEL && md_) {
            float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
            if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) SetFont(area_.fontSize + (d > 0 ? 1.f : -1.f));
            else { md_->Scroll(-d * 72.f); mdScrollSource_ = true; Invalidate(); }
        }
        return true;
    }
    bool PreviewKey(UINT vk, bool ctrl, bool shift) {
        if (keys::Is(L"doc.find", vk, ctrl, shift)) { SetMdMode(0); return area_.Key(vk, ctrl, shift); }
        if (!md_ || ctrl || shift) return false;
        switch (vk) {
        case VK_HOME: md_->SetRow(0); break;
        case VK_END: md_->SetRow(md_->RowCount()); break;
        case VK_UP: md_->Scroll(-32); break;
        case VK_DOWN: md_->Scroll(32); break;
        case VK_PRIOR: md_->Page(-1); break;
        case VK_NEXT: md_->Page(1); break;
        default: return false;
        }
        Invalidate(); return true;
    }
    std::wstring MarkdownState() {
        return Format(L"md mode=%d parses=%d current=%d line=%zu headings=%zu lists=%zu tables=%zu code=%zu links=%zu rows=%zu cache=%zu %s",
            mdMode_, mdParses_, int(CurrentMarkdown()), md_ ? md_->Line() + 1 : size_t(0),
            md_ ? md_->headings.size() : 0, md_ ? md_->lists : 0, md_ ? md_->tables : 0, md_ ? md_->code : 0,
            md_ ? md_->links : 0, md_ ? md_->RowCount() : 0, md_ ? md_->Cached() : 0, mdError_.c_str());
    }
    void DropMarkdown() { if (md_) md_->ClearLayouts(); }
    void MarkdownChanged() { if (mdMode_) ScheduleMarkdown(); }
    std::wstring MarkdownStatus() {
        if (!mdError_.empty()) return L"Preview unavailable · Write remains available";
        if (!CurrentMarkdown()) return L"Updating preview…";
        return Format(L"%s · Source line %zu", mdMode_ == 1 ? L"Read-only preview" : L"Split", md_->Line() + 1);
    }
#else
    void MarkdownPanel(Panel&) {}
    void DropMarkdown() {}
    void StopMarkdown() {}
    void MarkdownChanged() {}
#endif
