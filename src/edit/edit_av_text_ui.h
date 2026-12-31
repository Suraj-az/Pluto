// Pluto - Quick Edit video editor (2.2 part B): text on the picture - titles, lower thirds, captions and subtitles.
// NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor` (members only).
//
// Text items live on T tracks (Track::text) on the same axis as every other item. They are edited on the picture: click
// selects, drag moves (the position becomes "where I put it"), double-click types (Enter = new line, Esc = done); the
// Text tool's panel sets the style. Drawing: DrawTextItem (edit_av_text.cpp), the same code the export renders with.

    int textEdit_ = 0;                 // item being typed into (0 = none)
    bool textFresh_ = false;           // the first key replaces the placeholder text
    D2D1_POINT_2F textGrab_{};
    float textGrabX_ = 0, textGrabY_ = 0;
    bool textMoved_ = false;

    static const std::vector<const wchar_t*>& TextFonts() {
        static const std::vector<const wchar_t*> f = {L"Segoe UI", L"Segoe UI Black", L"Arial", L"Arial Black", L"Bahnschrift", L"Georgia",
                                                     L"Times New Roman", L"Impact", L"Verdana", L"Trebuchet MS", L"Comic Sans MS", L"Consolas", L"Segoe Script"};
        return f;
    }

    // ================================================================================== model helpers
    int TextTrackFor(Edits& e, double a, double b, bool fresh = false) {
        if (!fresh)
            for (size_t i = 0; i < e.tr.tracks.size(); ++i) {
                if (!e.tr.tracks[i].text) continue;
                bool clash = false;
                for (auto& o : e.tr.items) if (o.track == (int)i && o.start < b - 1e-6 && o.End() > a + 1e-6) clash = true;
                if (!clash) return (int)i;
            }
        if (e.tr.CountText() >= kMaxExtraPerKind) return -1;
        Track t;
        t.text = true;
        e.tr.tracks.push_back(t);
        RenumberTracks(e.tr);
        return (int)e.tr.tracks.size() - 1;
    }

    bool AddText(int style, const std::wstring& text = {}, int track = -1) {
        if (!TracksUsable()) return false;
        if (!HasPicture()) { Note(L"Text needs a picture - this file is audio only", true); return false; }
        double at = std::clamp(CurTime(), 0.0, std::max(0.0, Dur() - 0.2));
        double len = std::min(style == kTextCaption ? 3.0 : 4.0, std::max(0.2, Dur() - at));
        int id = 0;
        std::wstring t = !text.empty() ? text : style == kTextLowerThird ? L"Name\nWhat they do" : style == kTextCaption ? L"Caption" : L"Title";
        bool ok = Change(L"Add " + std::wstring(TextStyleName(style)).substr(0, 1) + ToLower(std::wstring(TextStyleName(style)).substr(1)), [&](Edits& e) {
            int tr = track >= 0 && track < (int)e.tr.tracks.size() && e.tr.tracks[track].text ? track : TextTrackFor(e, at, at + len);
            if (tr < 0) return;
            TrackItem it;
            it.id = e.tr.nextId++;
            it.track = tr;
            it.kind = ItemKind::Text;
            it.text = t;
            it.style = style;
            it.tl = TextPreset(style);
            it.start = FreeSlot(e.tr, tr, at, len);
            it.dur = len;
            it.fadeIn = it.fadeOut = style == kTextCaption ? 0.0 : 0.3;
            id = it.id;
            e.tr.items.push_back(it);
        });
        if (!ok || !id) { Note(L"Three text tracks is the maximum", true); return false; }
        selectedMain_.clear(); selectedItems_.clear();
        selId_ = id; selClip_ = 0;
        selSeg_ = selJoint_ = -1;
        textEdit_ = id;
        textFresh_ = text.empty();
        if (CurrentTool() != kText) SetTool(kText); else RebuildPanel();
        Note(L"Type the text now (Esc when done) - drag it on the picture to move it");
        return true;
    }

    TrackItem* TextItem(int id) { int i = ItemIndex(id); return i >= 0 && ed_.tr.items[i].IsText() ? &ed_.tr.items[i] : nullptr; }

    float TextAlpha(const TrackItem& it, double t) const {
        float a = 1;   // fades; the opacity is on top
        if (it.fadeIn > 0 && t - it.start < it.fadeIn) a = std::min(a, float((t - it.start) / it.fadeIn));
        if (it.fadeOut > 0 && it.End() - t < it.fadeOut) a = std::min(a, float((it.End() - t) / it.fadeOut));
        return std::clamp(a, 0.f, 1.f) * TextOpacity(it, ed_.tr);
    }

    // ================================================================================== drawing on the picture
    D2D1_RECT_F TextFrame() const { return outRect_.right > outRect_.left ? outRect_ : video_; }

    void DrawTexts(ID2D1DeviceContext* dc, ui::Painter& p) {
        if (!ed_.tr.HasText() && !TextItem(selId_)) return;
        D2D1_RECT_F fr = TextFrame();
        if (fr.right - fr.left < 8) return;
        double t = CurTime();
        dc->PushAxisAlignedClip(fr, D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t k = 0; k < ed_.tr.tracks.size(); ++k) {
            const Track& tk = ed_.tr.tracks[k];
            if (!tk.text || tk.off) continue;
            for (auto& it : ed_.tr.items) {
                if (it.track != (int)k || !it.IsText()) continue;
                bool editing = it.id == textEdit_;
                if (!editing && (t < it.start - 1e-6 || t >= it.End())) continue;
                DrawTextItem(dc, DWrite(), it, fr, editing ? 1.f : TextAlpha(it, t));
            }
        }
        dc->PopAxisAlignedClip();
        if (TrackItem* s = TextItem(selId_)) {
            if (s->id == textEdit_ || (t >= s->start - 1e-6 && t < s->End())) {
                D2D1_RECT_F b = MeasureTextItem(DWrite(), *s, fr);
                b = {b.left - 3, b.top - 3, b.right + 3, b.bottom + 3};
                dc->DrawRectangle(b, p.Brush(D2D1::ColorF(0, 0, 0, 0.5f)), 3.f);   // content colours over the picture
                dc->DrawRectangle(b, p.Brush(D2D1::ColorF(1, 1, 1, 0.95f)), 1.f);
                if (s->id == textEdit_ && ((GetTickCount64() / 530) & 1) == 0) {
                    float x = b.right - 4;
                    dc->FillRectangle({x - 1, b.top + 6, x + 1, b.bottom - 6}, p.Brush(D2D1::ColorF(1, 1, 1, 1)));
                }
                if (s->id == textEdit_) RequestAnimationFrame();
            }
        }
    }

    int TextHit(D2D1_POINT_2F pt) const {
        D2D1_RECT_F fr = TextFrame();
        double t = CurTime();
        for (auto i = ed_.tr.items.rbegin(); i != ed_.tr.items.rend(); ++i) {
            const TrackItem& it = *i;
            if (!it.IsText() || it.track < 0 || it.track >= (int)ed_.tr.tracks.size() || ed_.tr.tracks[it.track].off) continue;
            if (it.id != textEdit_ && (t < it.start - 1e-6 || t >= it.End())) continue;
            D2D1_RECT_F b = MeasureTextItem(DWrite(), it, fr);
            if (pt.x >= b.left - 4 && pt.x <= b.right + 4 && pt.y >= b.top - 4 && pt.y <= b.bottom + 4) return it.id;
        }
        return 0;
    }

    bool TextMouseDown(D2D1_POINT_2F pt, UINT msg) {
        int id = TextHit(pt);
        if (!id) {
            if (textEdit_) { textEdit_ = 0; RebuildPanel(); Invalidate(); }
            return false;
        }
        auto* hit = TextItem(id);
        if (!hit || !TrackOf(*hit) || TrackOf(*hit)->locked) { Note(L"Track locked"); return true; }
        if (selId_ != id || CurrentTool() != kText || !selectedItems_.empty()) {
            selectedMain_.clear(); selectedItems_.clear();
            selId_ = id; selClip_ = 0; selSeg_ = selJoint_ = -1;
            ShowLayerTarget();
        }
        if (msg == WM_LBUTTONDBLCLK) { textEdit_ = id; textFresh_ = false; Invalidate(); return true; }
        TrackItem* it = TextItem(id);
        D2D1_RECT_F fr = TextFrame(), b = MeasureTextItem(DWrite(), *it, fr);
        float W = std::max(1.f, fr.right - fr.left), H = std::max(1.f, fr.bottom - fr.top);
        dragBefore_ = ed_;
        drag_ = Drag::TextMove;
        textMoved_ = false;
        textGrab_ = pt;
        textGrabX_ = ((b.left + b.right) / 2 - fr.left) / W;
        textGrabY_ = ((b.top + b.bottom) / 2 - fr.top) / H;
        Invalidate();
        return true;
    }

    void TextDrag(D2D1_POINT_2F pt) {
        TrackItem* it = TextItem(selId_);
        if (!it) return;
        if (!textMoved_ && std::fabs(pt.x - textGrab_.x) < 3 && std::fabs(pt.y - textGrab_.y) < 3) return;
        textMoved_ = true;
        D2D1_RECT_F fr = TextFrame();
        float W = std::max(1.f, fr.right - fr.left), H = std::max(1.f, fr.bottom - fr.top);
        float x = textGrabX_ + (pt.x - textGrab_.x) / W, y = textGrabY_ + (pt.y - textGrab_.y) / H;
        // a light pull to the centre lines
        if (std::fabs(x - 0.5f) < 8 / W) x = 0.5f;
        if (std::fabs(y - 0.5f) < 8 / H) y = 0.5f;
        it->tl.pos = kPosCustom;
        it->tl.tx = std::clamp(x, 0.f, 1.f);
        it->tl.ty = std::clamp(y, 0.f, 1.f);
        if (it->tl.align == 0 && (it->style == kTextLowerThird)) it->tl.align = 0;
        Invalidate();
    }

    void TextMouseUp() {
        drag_ = Drag::None;
        if (textMoved_) CommitDrag(L"Move text");
        else { ed_ = dragBefore_; Invalidate(); }
    }

    // ================================================================================== typing
    void TypeText(const std::function<void(std::wstring&)>& f) {
        int id = textEdit_;
        TrackItem* it = TextItem(id);
        if (!it || it->id != selId_ || !TrackOf(*it) || TrackOf(*it)->locked) { textEdit_ = 0; return; }
        bool fresh = textFresh_;
        textFresh_ = false;
        Change(L"Type text", [&](Edits& e) {
            for (auto& x : e.tr.items) if (x.id == id) { if (fresh) x.text.clear(); f(x.text); }
        }, L"text" + std::to_wstring(id));
        Invalidate();
    }
    bool OnChar(wchar_t ch) override {
        if (!textEdit_) return false;
        if (ch == L'\t') return true;
        TypeText([ch](std::wstring& s) { s += ch == L'\r' ? L'\n' : ch; });
        return true;
    }
    // While typing: Backspace, Esc (done); everything without Ctrl belongs to the text (it arrives as WM_CHAR).
    bool TextKey(UINT vk, bool ctrl) {
        if (!textEdit_) return false;
        if (vk == VK_ESCAPE) { textEdit_ = 0; RebuildPanel(); Invalidate(); return true; }
        if (vk == VK_BACK) {
            TypeText([](std::wstring& s) {
                if (s.empty()) return;
                s.pop_back();
                if (!s.empty() && IS_HIGH_SURROGATE(s.back())) s.pop_back();
            });
            return true;
        }
        if (ctrl && GetKeyState(VK_MENU) >= 0 && (vk == 'C' || vk == 'X' || vk == 'V')) {   // the text's own, not the clip's
            const TrackItem* it = TextItem(textEdit_);
            if (vk == 'V') {
                std::wstring add = doc::ClipboardText(Hwnd()).substr(0, 2000);
                if (!add.empty()) TypeText([&add](std::wstring& s) { s += add; });
            } else if (it && !it->text.empty() && doc::CopyToClipboard(Hwnd(), it->text) && vk == 'X') TypeText([](std::wstring& s) { s.clear(); });
            return true;
        }
        if (ctrl) return false;   // Ctrl+Z and friends still work
        return true;
    }

    // ================================================================================== subtitles
    bool PickOpen(const wchar_t* title, const wchar_t* label, const wchar_t* spec, std::wstring& out) {
        if (TestMode()) return false;
        ComPtr<IFileOpenDialog> fd;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return false;
        COMDLG_FILTERSPEC fs[2] = {{label, spec}, {L"All files", L"*.*"}};
        fd->SetFileTypes(2, fs);
        fd->SetTitle(title);
        ComPtr<IShellItem> f;
        if (SUCCEEDED(SHCreateItemFromParsingName(DirOf(srcPath_).c_str(), nullptr, IID_PPV_ARGS(&f)))) fd->SetFolder(f.Get());
        if (FAILED(fd->Show(Hwnd()))) return false;
        ComPtr<IShellItem> r;
        PWSTR p = nullptr;
        if (FAILED(fd->GetResult(&r)) || FAILED(r->GetDisplayName(SIGDN_FILESYSPATH, &p))) return false;
        out = p;
        CoTaskMemFree(p);
        return true;
    }

    void AskImportSubs() {
        if (TestMode()) { Note(L"(test) use x:import_subs <path>"); return; }
        std::wstring f;
        if (PickOpen(L"Import subtitles", L"Subtitles (.srt, .vtt)", L"*.srt;*.vtt", f)) ImportSubs(f);
    }

    void ImportSubs(const std::wstring& path) {
        if (!TracksUsable() || !HasPicture()) return;
        auto lines = std::make_shared<std::vector<SubLine>>();
        RunJob(L"Reading subtitles", [path, lines](Job&, std::wstring& err) {
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) { err = L"can't open " + NameOf(path); return false; }
            LARGE_INTEGER sz{};
            GetFileSizeEx(h, &sz);
            std::string text((size_t)std::min<LONGLONG>(sz.QuadPart, 32ll << 20), '\0');
            DWORD got = 0;
            ReadFile(h, text.data(), (DWORD)text.size(), &got, nullptr);
            CloseHandle(h);
            text.resize(got);
            if (!ParseSubtitles(text, *lines)) { err = NameOf(path) + L" has no subtitle lines"; return false; }
            return true;
        }, [this, lines, path](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(L"Couldn't import: " + err, true); return; }
            double d = Dur();
            int n = 0, firstId = 0;
            bool done = Change(L"Import subtitles", [&](Edits& e) {
                int tr = TextTrackFor(e, 0, 0, true);
                if (tr < 0) return;
                double prevEnd = 0;
                for (auto& l : *lines) {
                    if (l.start >= d) break;
                    TrackItem it;
                    it.id = e.tr.nextId++;
                    it.track = tr;
                    it.kind = ItemKind::Text;
                    it.style = kTextCaption;
                    it.tl = TextPreset(kTextCaption);
                    it.text = l.text;
                    it.start = std::max(l.start, prevEnd);
                    it.dur = std::min(l.end, d) - it.start;
                    if (it.dur < 0.05) continue;
                    prevEnd = it.End();
                    if (!firstId) firstId = it.id;
                    e.tr.items.push_back(it);
                    ++n;
                }
            });
            if (!done || !n) { Note(L"No room for another text track, or no lines inside the timeline", true); return; }
            selId_ = firstId; selClip_ = 0;
            if (CurrentTool() != kText) SetTool(kText); else RebuildPanel();
            Note(Format(L"Imported %d subtitle line%s from ", n, n == 1 ? L"" : L"s") + NameOf(path));
        });
    }

    // The text lines on the export's clock (cuts and the speed applied).
    std::vector<SubLine> SubLines() const {
        std::vector<SubLine> v;
        double sp = ed_.speed > 0 ? ed_.speed : 1;
        for (size_t i = 0; i < ed_.tr.items.size(); ++i) {
            const TrackItem& it = ed_.tr.items[i];
            if (!it.IsText() || it.text.empty() || it.track < 0 || it.track >= (int)ed_.tr.tracks.size() || ed_.tr.tracks[it.track].off) continue;
            for (const Piece& p : ItemPieces(ed_, it, (int)i)) v.push_back({p.out / sp, (p.out + p.dur) / sp, it.text});
        }
        std::stable_sort(v.begin(), v.end(), [](const SubLine& a, const SubLine& b) { return a.start < b.start; });
        return v;
    }

    void AskExportSrt() {
        if (TestMode()) { Note(L"(test) use x:export_srt <path>"); return; }
        std::wstring out;
        if (PickPath(Hwnd(), L"Save subtitles", DirOf(srcPath_), Stem() + L".srt", L"SubRip subtitles", L"srt", out)) ExportSrt(out);
    }
    void AskExportVtt() {
        if (TestMode()) { Note(L"(test) use x:export_srt <path.vtt>"); return; }
        std::wstring out;
        if (PickPath(Hwnd(), L"Save subtitles", DirOf(srcPath_), Stem() + L".vtt", L"WebVTT subtitles", L"vtt", out)) ExportSrt(out);
    }

    // WebVTT: the .srt text with its header, points in the times and the characters that start a tag escaped.
    static std::string ToVtt(std::vector<SubLine> lines) {
        for (auto& l : lines) {
            std::wstring t;
            for (wchar_t c : l.text) { if (c == L'&') t += L"&amp;"; else if (c == L'<') t += L"&lt;"; else if (c == L'>') t += L"&gt;"; else t += c; }
            l.text = t;
        }
        std::string s = WriteSrt(lines), r = "WEBVTT\n\n";
        for (size_t i = 0; i < s.size();) {
            size_t e = s.find("\r\n", i);
            if (e == std::string::npos) e = s.size();
            std::string l = s.substr(i, e - i);
            if (l.find(" --> ") != std::string::npos) std::replace(l.begin(), l.end(), ',', '.');   // only timing rows hold a bare >
            r += l + "\n";
            i = e + 2;
        }
        return r;
    }

    // Saves .vtt when the name ends in it, else .srt.
    void ExportSrt(const std::wstring& path) {
        std::vector<SubLine> v = SubLines();
        if (v.empty()) { Note(L"There's no text on the timeline to save", true); return; }
        std::string text = ExtOf(path) == L"vtt" ? ToVtt(v) : WriteSrt(v);
        size_t n = v.size();
        RunJob(L"Saving subtitles", [path, text](Job&, std::wstring& err) {
            if (!detail::WriteTextFile(path, text)) { err = L"couldn't write " + NameOf(path); return false; }
            return true;
        }, [this, path, n](bool ok, bool cancelled, const std::wstring& err) {
            if (ok) Note(Format(L"Saved %zu line%s as ", n, n == 1 ? L"" : L"s") + NameOf(path));
            else if (!cancelled) Note(L"Couldn't save: " + err, true);
        }, JobFlags::Quiet);
    }

    // Every text on the row of item `id`, earlier or later by the same time (subtitles that run early or late).
    void ShiftTextRow(int id, double by) {
        TrackItem* s = TextItem(id);
        if (!s) return;
        int row = s->track;
        double first = 1e18;
        for (auto& i : ed_.tr.items) if (i.track == row) first = std::min(first, i.start);
        by = std::max(by, -first);
        if (std::fabs(by) < 0.0005) { if (first < 0.0005) Note(L"The first line is already at the start"); return; }
        if (Change(L"Shift lines", [row, by](Edits& e) { for (auto& i : e.tr.items) if (i.track == row) i.start += by; }))
            Note(L"Moved every line on the row by " + Fmt(by, 2) + L" s");
    }
    // The look and the place of item `id` for every text on its row.
    void StyleTextRow(int id) {
        TrackItem* s = TextItem(id);
        if (!s) return;
        const TrackItem from = *s;
        if (Change(L"Same style on the row", [&from](Edits& e) {
                for (auto& i : e.tr.items) if (i.track == from.track && i.IsText()) { i.style = from.style; i.tl = from.tl; i.opacity = from.opacity; i.fadeIn = from.fadeIn; i.fadeOut = from.fadeOut; }
            })) Note(L"Every line on the row has this style now");
    }

    // ================================================================================== panel
    void PanelText(Panel& p) {
        if (!TracksUsable()) { p.Label(L"Reading the file…"); return; }
        if (!HasPicture()) { p.Label(L"Text needs a picture - this file is audio only."); return; }
        auto addTextTools = [&] {
            p.Section(L"Add text");
            p.Buttons({{(wchar_t)0xE8D2, L"Title", [this] { AddText(kTextTitle); }, false, true, L"A big title at the playhead (" + keys::First(L"edit.add_title") + L")"},
                       {0, L"Lower third", [this] { AddText(kTextLowerThird); }, false, true, L"A name and a role, bottom left"},
                       {0, L"Caption", [this] { AddText(kTextCaption); }, false, true, L"A line at the bottom"}});
            p.Buttons({{0, L"Import subtitles…", [this] { AskImportSubs(); }, false, true, L"Put the lines of an .srt or .vtt file on a text track"}});
            p.Buttons({{0, L"Save as .srt…", [this] { AskExportSrt(); }, false, ed_.tr.HasText(), L"The text lines as a subtitle file (cuts and speed applied)"},
                       {0, L"Save as .vtt…", [this] { AskExportVtt(); }, false, ed_.tr.HasText(), L"The same lines as WebVTT, for web players"}});
        };
        TrackItem* sp = TextItem(selId_);
        if (!sp || selectedItems_.size() > 1) {
            addTextTools();
            p.Label(L"Select one title or caption on the picture or timeline to style it.");
            return;
        }
        const auto* row = TrackOf(*sp);
        if (!row || row->locked) {
            p.Label(L"Unlock the text track to edit this title.");
            p.Buttons({{0, L"Track settings", [this] { ShowTarget(kTracks); }}});
            return;
        }
        const TrackItem it = *sp;
        p.Section(row->name + L"  ·  " + TimeText(it.start) + L" – " + TimeText(it.End()));
        std::wstring first = it.text.substr(0, it.text.find(L'\n'));
        p.Label(L"“" + (first.size() > 40 ? first.substr(0, 40) + L"…" : first) + L"”", false);
        p.Label(textEdit_ == it.id ? L"Typing - Enter starts a new line, Esc when done." : L"Double-click it on the picture to type. Drag it to move it.");
        p.Segmented(L"Style", {{0, L"Title", L""}, {0, L"Lower third", L""}, {0, L"Caption", L""}}, it.style,
                    [this](int i) { EditItem(L"Text style", [i](TrackItem& t) { t.style = i; t.tl = TextPreset(i); }); });
        p.Buttons({{0, L"Reset style", [this] {
            EditItem(L"Reset text style", [](TrackItem& t) { t.tl = TextPreset(t.style); });
        }, false, true, L"Restore this preset's appearance and placement. Keep the words and timing."}});
        std::vector<std::wstring> fonts;
        int fsel = 0;
        for (size_t i = 0; i < TextFonts().size(); ++i) { fonts.push_back(TextFonts()[i]); if (it.tl.font == TextFonts()[i]) fsel = (int)i; }
        p.Dropdown(L"Font", fonts, fsel, [this](int i) { std::wstring f = TextFonts()[i]; EditItem(L"Font", [f](TrackItem& t) { t.tl.font = f; }); });
        p.Slider(L"Text size", 2, 25, it.tl.size * 100, [](float v) { return Format(L"%.1f%%", v); },
                 [this](float v, bool) { EditItem(L"Text size", [v](TrackItem& t) { t.tl.size = std::round(v * 2) / 200.f; }, L"tsize"); }, 0.5f, 8.f);
        p.Buttons({{0, L"Bold", [this] { EditItem(L"Bold", [](TrackItem& t) { t.tl.bold = !t.tl.bold; }); }, it.tl.bold, true, L"Bold"},
                   {0, L"Italic", [this] { EditItem(L"Italic", [](TrackItem& t) { t.tl.italic = !t.tl.italic; }); }, it.tl.italic, true, L"Italic"}});
        p.Swatches(L"Text colour", {Rgb(0xFFFFFF), Rgb(0x000000), Rgb(0xFFD400), Rgb(0x2D7DFF), Rgb(0xFF3B30)}, Rgb(it.tl.color),
                   [this](D2D1_COLOR_F c, bool fin) { if (fin) { uint32_t v = ToRgb(c); EditItem(L"Text colour", [v](TrackItem& t) { t.tl.color = v; }); } });
        p.Segmented(L"Align", {{(wchar_t)0xE8E4, L"", L"Left"}, {(wchar_t)0xE8E3, L"", L"Centre"}, {(wchar_t)0xE8E2, L"", L"Right"}}, it.tl.align,
                    [this](int i) { EditItem(L"Align text", [i](TrackItem& t) { t.tl.align = i; }); });
        std::vector<std::wstring> pos;
        for (int i = 0; i < kPosCount; ++i) pos.push_back(TextPosName(i));
        if (Vertical()) p.Toggle(L"Safe-area guides", safeOn_, [this](bool on) { if (on != safeOn_) ToggleSafe(); });
        p.Dropdown(L"Position", pos, it.tl.pos, [this](int i) { EditItem(L"Text position", [i](TrackItem& t) { t.tl.pos = i; }); });
        p.Toggle(L"Background box", it.tl.box, [this](bool on) { EditItem(L"Text background", [on](TrackItem& t) { t.tl.box = on; }); });
        if (it.tl.box) {
            p.Swatches(L"Box colour", {Rgb(0x000000), Rgb(0xFFFFFF), Rgb(0x1B5FDB), Rgb(0xFFD400), Rgb(0xE81123)}, Rgb(it.tl.boxColor),
                       [this](D2D1_COLOR_F c, bool fin) { if (fin) { uint32_t v = ToRgb(c); EditItem(L"Box colour", [v](TrackItem& t) { t.tl.boxColor = v; }); } });
            p.Slider(L"Box opacity", 0, 100, it.tl.boxAlpha * 100, [](float v) { return Format(L"%.0f%%", v); },
                     [this](float v, bool) { EditItem(L"Box opacity", [v](TrackItem& t) { t.tl.boxAlpha = std::round(v) / 100.f; }, L"tbox"); }, 1, 60);
        }
        p.Slider(L"Outline", 0, 15, it.tl.outline * 100, [](float v) { return v <= 0 ? std::wstring(L"Off") : Format(L"%.0f%%", v); },
                 [this](float v, bool) { EditItem(L"Outline", [v](TrackItem& t) { t.tl.outline = std::round(v) / 100.f; }, L"tol"); }, 1, 0);
        p.Slider(L"Shadow", 0, 100, it.tl.shadow * 100, [](float v) { return v <= 0 ? std::wstring(L"Off") : Format(L"%.0f%%", v); },
                 [this](float v, bool) { EditItem(L"Text shadow", [v](TrackItem& t) { t.tl.shadow = std::round(v) / 100.f; }, L"tsh"); }, 5, 0);
        p.Slider(L"Text opacity", 5, 100, it.opacity * 100, [](float v) { return Format(L"%.0f%%", v); },
                 [this](float v, bool) { EditItem(L"Text opacity", [v](TrackItem& t) { t.opacity = std::round(v) / 100.f; }, L"top"); }, 5, 100);
        p.Section(L"Timing");
        p.Numbers({{L"Text start", it.start, 0, 86400, 2, L"s", [this](double v) { EditItem(L"Move text", [v](TrackItem& i) { i.start = v; }); }, 0.1},
                   {L"Text length", it.dur, 0.1, 86400, 2, L"s", [this](double v) { EditItem(L"Text length", [v](TrackItem& i) { i.dur = v; }); }, 0.1}});
        p.Slider(L"Text fade in", 0, 2, (float)it.fadeIn, [](float v) { return v <= 0 ? std::wstring(L"Off") : Fmt(v, 1) + L" s"; },
                 [this](float v, bool) { EditItem(L"Text fade in", [v](TrackItem& i) { i.fadeIn = std::round(v * 10) / 10; }, L"tfi"); }, 0.1f, 0.f);
        p.Slider(L"Text fade out", 0, 2, (float)it.fadeOut, [](float v) { return v <= 0 ? std::wstring(L"Off") : Fmt(v, 1) + L" s"; },
                 [this](float v, bool) { EditItem(L"Text fade out", [v](TrackItem& i) { i.fadeOut = std::round(v * 10) / 10; }, L"tfo"); }, 0.1f, 0.f);
        int onRow = 0;
        for (auto& o : ed_.tr.items) if (o.track == it.track && o.IsText()) ++onRow;
        if (onRow > 1) {
            int id = it.id;
            p.Numbers({{L"Shift all lines", 0, -86400, 86400, 2, L"s", [this, id](double v) { ShiftTextRow(id, v); RebuildPanel(); }, 0.1}});
            p.Buttons({{0, L"Use style on all lines", [this, id] { StyleTextRow(id); }, false, true, Format(L"Give the %d texts on this row this look and place", onRow)}});
        }
        p.Buttons({{ui::Icon::Left, L"Previous", [this] { StepTextLine(-1); }, false, true, L"The text before this one on its track"},
                   {ui::Icon::Right, L"Next", [this] { StepTextLine(1); }, false, true, L"The text after this one on its track"},
                   {ui::Icon::Delete, L"Delete", [this] { textEdit_ = 0; DeleteItem(); }, false, true, L"Delete the text (" + keys::First(L"edit.delete") + L")"}});
        addTextTools();
    }

    void StepTextLine(int dir) {
        TrackItem* s = TextItem(selId_);
        if (!s) return;
        const TrackItem* best = nullptr;
        for (auto& o : ed_.tr.items) {
            if (o.track != s->track || o.id == s->id || !o.IsText()) continue;
            if (dir > 0 && o.start > s->start && (!best || o.start < best->start)) best = &o;
            if (dir < 0 && o.start < s->start && (!best || o.start > best->start)) best = &o;
        }
        if (!best) { Note(dir > 0 ? L"That's the last line" : L"That's the first line"); return; }
        selId_ = best->id; selClip_ = 0;
        textEdit_ = 0;
        SeekTo(best->start + std::min(0.05, best->dur / 2), true);
        RebuildPanel();
    }

    // ================================================================================== tests
    std::wstring TextTestCommand(const std::wstring& cmd, const std::wstring& arg, const std::function<double(size_t)>& num) {
        auto rest = [&](size_t skip) {
            size_t p = 0;
            for (size_t i = 0; i < skip; ++i) { p = arg.find_first_not_of(L' ', p); if (p == std::wstring::npos) return std::wstring(); p = arg.find(L' ', p); if (p == std::wstring::npos) return std::wstring(); }
            p = arg.find_first_not_of(L' ', p);
            return p == std::wstring::npos ? std::wstring() : arg.substr(p);
        };
        if (cmd == L"add_text") {   // add_text <title|lower|caption> [text, \n = new line]
            std::wstring k = rest(0).substr(0, rest(0).find(L' '));
            int st = k == L"lower" ? kTextLowerThird : k == L"caption" ? kTextCaption : kTextTitle;
            std::wstring t = rest(1);
            for (size_t p; (p = t.find(L"\\n")) != std::wstring::npos;) t.replace(p, 2, L"\n");
            if (!AddText(st, t)) return L"FAIL add_text";
            textEdit_ = 0;
            return Format(L"text item %d", selId_);
        }
        if (cmd == L"text_set") {   // text_set <id> <field> <value...>
            int id = (int)num(0);
            std::wstring f = rest(1); f = f.substr(0, f.find(L' '));
            std::wstring v = rest(2);
            if (!TextItem(id)) return L"FAIL no text";
            double d = wcstod(v.c_str(), nullptr);
            Change(L"Text " + f, [&](Edits& e) {
                for (auto& it : e.tr.items) {
                    if (it.id != id) continue;
                    TextLook& l = it.tl;
                    if (f == L"font") l.font = v; else if (f == L"size") l.size = (float)d; else if (f == L"color") l.color = wcstoul(v.c_str(), nullptr, 16);
                    else if (f == L"box") l.box = d != 0; else if (f == L"boxcolor") l.boxColor = wcstoul(v.c_str(), nullptr, 16); else if (f == L"boxalpha") l.boxAlpha = (float)d;
                    else if (f == L"outline") l.outline = (float)d; else if (f == L"shadow") l.shadow = (float)d; else if (f == L"opacity") it.opacity = (float)d; else if (f == L"pos") l.pos = (int)d; else if (f == L"align") l.align = (int)d;
                    else if (f == L"xy") { l.pos = kPosCustom; l.tx = (float)d; l.ty = (float)wcstod(v.c_str() + v.find(L' ') + 1, nullptr); }
                    else if (f == L"start") it.start = d; else if (f == L"dur") it.dur = d; else if (f == L"fadein") it.fadeIn = d; else if (f == L"fadeout") it.fadeOut = d;
                    else if (f == L"style") { it.style = (int)d; l = TextPreset((int)d); } else if (f == L"text") { it.text = v; for (size_t p; (p = it.text.find(L"\\n")) != std::wstring::npos;) it.text.replace(p, 2, L"\n"); }
                }
            });
            return L"ok";
        }
        if (cmd == L"text_edit") { int id = (int)num(0); if (!TextItem(id)) return L"FAIL no text"; selId_ = id; textEdit_ = id; textFresh_ = num(1) == 1; SetTool(kText); return L"typing"; }
        if (cmd == L"text_done") { textEdit_ = 0; RebuildPanel(); return L"done"; }
        if (cmd == L"text_get") { TrackItem* t = TextItem((int)num(0)); return t ? L"text=" + t->text : L"FAIL no text"; }
        if (cmd == L"textpos") {   // u, v of the text block's centre in the preview (TestArea = preview)
            TrackItem* t = TextItem((int)num(0));
            if (!t) return L"FAIL no text";
            D2D1_RECT_F b = MeasureTextItem(DWrite(), *t, TextFrame());
            float W = preview_.right - preview_.left, H = preview_.bottom - preview_.top;
            return Format(L"%.4f %.4f", ((b.left + b.right) / 2 - preview_.left) / W, ((b.top + b.bottom) / 2 - preview_.top) / H);
        }
        if (cmd == L"import_subs") { ImportSubs(rest(0)); return L"importing"; }
        if (cmd == L"text_shift") { if (!TextItem((int)num(0))) return L"FAIL no text"; ShiftTextRow((int)num(0), num(1)); return L"ok"; }
        if (cmd == L"text_style_row") { if (!TextItem((int)num(0))) return L"FAIL no text"; StyleTextRow((int)num(0)); return L"ok"; }
        if (cmd == L"export_srt") { ExportSrt(rest(0)); return L"saving"; }
        if (cmd == L"expect:texts") {
            int n = 0;
            for (auto& it : ed_.tr.items) if (it.IsText()) ++n;
            return n == (int)num(0) ? L"PASS texts " + std::to_wstring(n) : L"FAIL texts " + std::to_wstring(n);
        }
        return {};
    }
