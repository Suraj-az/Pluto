// Pluto - Quick Edit video & audio editor: extra tracks, the UI half.
// NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor` (members only), so the editor stays one class
// while this big feature lives in its own file. Model + export graph: edit_av_tracks.cpp / edit_av_ffmpeg.cpp.
//
// Layout (top to bottom): V4 V3 V2 | main picture (filmstrip) | main audio (waveform) | A2 A3 A4. Left of every row a header
// (name, + add file, hide / mute, delete, opacity / volume slider). Items are drawn on the same time axis as the cuts.

    // ---- state
    int selId_ = 0;                                   // selected extra item (TrackItem::id), 0 = none
    struct Hdr { ui::Button add, hide, del; ui::Slider lvl; };
    std::vector<Hdr> hdr_;                            // parallel to ed_.tr.tracks
    std::vector<D2D1_RECT_F> rowR_;                   // parallel: the row on the time axis
    ui::Button addTrackB_;
    float rowH_ = 28;
    D2D1_RECT_F allTracks_{};
    OverlayFeeder feeder_;
    struct OvBmp { ComPtr<ID2D1Bitmap1> bmp; uint64_t serial = 0; bool opaque = false; std::wstring path; LayerPixels pixels{}; };
    std::map<int, OvBmp> ovBmp_;
    D2D1_POINT_2F canvasOrg_{};
    bool subclassed_ = false, testTl_ = false;
    D2D1_RECT_F outRect_{};                           // the output picture on the canvas (crop rectangle when cropped)
    int dragItem_ = 0;
    double dragGrab_ = 0;
    D2D1_POINT_2F pipGrab_{};
    D2D1_RECT_F pipStart_{};
    // preview audio stem
    std::wstring stemFile_;
    std::string stemSig_, stemWanted_, lastGraph_;
    int stemSeq_ = 0;
    bool stemActive_ = false;
    std::shared_ptr<std::atomic<bool>> stemStop_ = std::make_shared<std::atomic<bool>>(false);
    static constexpr UINT_PTR kStemTimer = 0xA7E2;
    static constexpr float kHdrW = 178.f;

    static std::map<HWND, AvEditor*>& StemTimers() { static std::map<HWND, AvEditor*> m; return m; }

    // ================================================================================== lookup helpers
    int ItemIndex(int id) const {
        for (size_t i = 0; i < ed_.tr.items.size(); ++i) if (ed_.tr.items[i].id == id) return (int)i;
        return -1;
    }
    TrackItem* SelItem() { int i = ItemIndex(selId_); return i >= 0 ? &ed_.tr.items[i] : nullptr; }
    const Track* TrackOf(const TrackItem& it) const { return it.track >= 0 && it.track < (int)ed_.tr.tracks.size() ? &ed_.tr.tracks[it.track] : nullptr; }
    int TrackByName(const std::wstring& n) const {
        for (size_t i = 0; i < ed_.tr.tracks.size(); ++i) if (_wcsicmp(ed_.tr.tracks[i].name.c_str(), n.c_str()) == 0) return (int)i;
        return -1;
    }
    static void RenumberTracks(TrackSet& ts) {
        int v = 2, a = 2, x = 1;
        for (auto& t : ts.tracks) t.name = t.text ? L"T" + std::to_wstring(x++) : t.audio ? L"A" + std::to_wstring(a++) : L"V" + std::to_wstring(v++);
    }
    bool TracksUsable() const { return probed_ && !failed_ && !closed_ && !releasing_; }

    // Keeps the extra items sane after every change (called from Normalize).
    void NormalizeTracks(Edits& e) {
        double d = Dur();
        auto& ts = e.tr;
        for (auto& t : ts.tracks) t.level = std::clamp(t.level, 0.f, t.audio ? 2.f : 1.f);
        for (size_t i = 0; i < ts.items.size();) {
            TrackItem& it = ts.items[i];
            if (it.track < 0 || it.track >= (int)ts.tracks.size()) { ts.items.erase(ts.items.begin() + i); continue; }
            double minimum = it.kind == ItemKind::Audio ? 0.001 : FrameDur();
            it.dur = std::max(minimum, it.dur);
            it.start = std::max(0.0, it.start);
            if (it.fileDur > 0) { it.in = std::clamp(it.in, 0.0, std::max(0.0, it.fileDur - minimum)); it.dur = std::min(it.dur, it.fileDur - it.in); }
            it.transform.Clamp();
            it.opacity = std::clamp(it.opacity, 0.f, 1.f);
            it.pw = std::clamp(it.pw, 0.05f, 1.f);
            it.px = std::clamp(it.px, 0.f, 1.f - it.pw);
            it.py = std::clamp(it.py, 0.f, 1.f);
            it.fadeIn = std::clamp(it.fadeIn, 0.0, 30.0);
            it.fadeOut = std::clamp(it.fadeOut, 0.0, 30.0);
            ++i;
        }
    }

    // ================================================================================== track operations
    bool AddTrack(bool audio) {
        if (!TracksUsable()) return false;
        if (ed_.tr.Count(audio) >= kMaxExtraPerKind) { Note(audio ? L"Three extra audio tracks is the maximum" : L"Three extra video tracks is the maximum", true); return false; }
        if (!audio && !HasPicture()) { Note(L"Video tracks need a picture - this file is audio only", true); return false; }
        return Change(audio ? L"Add audio track" : L"Add video track", [audio](Edits& e) {
            Track t;
            t.audio = audio;
            e.tr.tracks.push_back(t);
            RenumberTracks(e.tr);
        });
    }

    void DeleteTrack(size_t i) {
        if (i >= ed_.tr.tracks.size()) return;
        std::wstring n = ed_.tr.tracks[i].name;
        Change(L"Delete track " + n, [i](Edits& e) {
            auto& ts = e.tr;
            for (size_t k = 0; k < ts.items.size();) {
                if (ts.items[k].track == (int)i) ts.items.erase(ts.items.begin() + k);
                else { if (ts.items[k].track > (int)i) --ts.items[k].track; ++k; }
            }
            ts.tracks.erase(ts.tracks.begin() + i);
            RenumberTracks(ts);
        });
        if (ItemIndex(selId_) < 0) selId_ = 0;
    }

    void ToggleTrack(size_t i) {
        if (i >= ed_.tr.tracks.size()) return;
        bool audio = ed_.tr.tracks[i].audio;
        Change(audio ? L"Mute track" : L"Hide track", [i](Edits& e) { e.tr.tracks[i].off = !e.tr.tracks[i].off; });
    }

    void AddTrackMenu() {
        Menu m;
        m.Add(1, L"Video track", nullptr, HasPicture() && ed_.tr.Count(false) < kMaxExtraPerKind);
        m.Add(2, L"Audio track", nullptr, ed_.tr.Count(true) < kMaxExtraPerKind);
        m.Add(3, L"Text track", nullptr, HasPicture() && ed_.tr.CountText() < kMaxExtraPerKind);
        POINT pt;
        GetCursorPos(&pt);
        UINT id = m.Show(Hwnd(), pt);
        if (id == 1) AddTrack(false);
        else if (id == 2) AddTrack(true);
        else if (id == 3) AddTextTrack();
    }

    bool AddTextTrack() {
        if (!TracksUsable() || !HasPicture()) return false;
        if (ed_.tr.CountText() >= kMaxExtraPerKind) { Note(L"Three text tracks is the maximum", true); return false; }
        return Change(L"Add text track", [](Edits& e) { Track t; t.text = true; e.tr.tracks.push_back(t); RenumberTracks(e.tr); });
    }

    // ================================================================================== adding files
    bool PickFiles(bool audio, std::vector<std::wstring>& out) {
        if (TestMode()) return false;
        ComPtr<IFileOpenDialog> fd;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return false;
        FILEOPENDIALOGOPTIONS o = 0;
        fd->GetOptions(&o);
        fd->SetOptions(o | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        fd->SetTitle(audio ? L"Add audio" : L"Add video or pictures");
        COMDLG_FILTERSPEC fs[2] = {
            {audio ? L"Audio and video files" : L"Video and pictures",
             audio ? L"*.mp3;*.wav;*.flac;*.ogg;*.opus;*.m4a;*.aac;*.aiff;*.wma;*.mp4;*.mov;*.mkv;*.webm;*.avi"
                   : L"*.mp4;*.m4v;*.mov;*.mkv;*.webm;*.avi;*.wmv;*.gif;*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.tif;*.tiff"},
            {L"All files", L"*.*"}};
        fd->SetFileTypes(2, fs);
        if (FAILED(fd->Show(Hwnd()))) return false;
        ComPtr<IShellItemArray> arr;
        if (FAILED(fd->GetResults(&arr))) return false;
        DWORD n = 0;
        arr->GetCount(&n);
        for (DWORD i = 0; i < n; ++i) {
            ComPtr<IShellItem> si;
            PWSTR p = nullptr;
            if (SUCCEEDED(arr->GetItemAt(i, &si)) && SUCCEEDED(si->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out.push_back(p); CoTaskMemFree(p); }
        }
        return !out.empty();
    }

    void PickFilesFor(int track) {
        if (track < 0 || track >= (int)ed_.tr.tracks.size()) return;
        if (ed_.tr.tracks[track].text) { AddText(kTextTitle, {}, track); return; }
        std::vector<std::wstring> files;
        if (PickFiles(ed_.tr.tracks[track].audio, files)) AddFiles(track, files, CurTime());
    }

    // A row index is only meaningful within one document revision. A single probe
    // batch owns that revision until its UI callback runs, including during undo.
    uint64_t revision_ = 0;
    std::shared_ptr<std::atomic<bool>> probing_;
    bool StartImport(size_t count) {
        if (!TracksUsable() || JobRunning() || !count || probing_) {
            if (probing_) Note(L"Reading media… Press Esc to cancel");
            return false;
        }
        if (count > kMaxClips) { Note(L"Add up to 50 files at once", true); return false; }
        probing_ = std::make_shared<std::atomic<bool>>(false);
        Note(Format(L"Reading %zu file%s…", count, count == 1 ? L"" : L"s"));
        return true;
    }
    bool FinishImport(uint64_t revision) {
        bool cancelled = !probing_ || probing_->load();
        probing_.reset();
        if (closed_ || cancelled) return false;
        if (revision != revision_ || TimelineGesture() || JobRunning()) {
            Note(L"The timeline changed. Drop the files again.", true);
            return false;
        }
        return true;
    }
    void AddFiles(int track, std::vector<std::wstring> files, double at) {
        if (track >= 0 && (track >= (int)ed_.tr.tracks.size() || ed_.tr.tracks[track].locked || ed_.tr.tracks[track].text)) {
            Note(L"Choose an unlocked video or audio track", true);
            return;
        }
        if (!StartImport(files.size())) return;
        threads_.emplace_back([this, files = std::move(files), at, track, rev = revision_, stop = probing_] {
            std::vector<TrackItem> found;
            std::wstring failed;
            for (auto& f : files) {
                if (stop->load()) break;
                TrackItem it;
                std::wstring err;
                if (ProbeItem(f, it, err, [stop] { return stop->load(); })) found.push_back(std::move(it));
                else failed += (failed.empty() ? L"" : L", ") + NameOf(f);
            }
            Post([this, found = std::move(found), failed, track, at, rev] {
                if (!FinishImport(rev)) return;
                if (!failed.empty() && (found.empty() || !ConfirmPartial(failed, found.size()))) {
                    Note(L"Nothing added. Could not read " + failed, true);
                    return;
                }
                if (revision_ != rev) return;
                AddProbed(found, track, track >= 0 && ed_.tr.tracks[track].audio, at);
            });
        });
    }

    bool ConfirmPartial(const std::wstring& failed, size_t usable) {
        if (TestMode()) return false;
        Menu menu;
        menu.Add(1, Format(L"Add %zu usable file(s)", usable));
        menu.Add(2, L"Skip " + failed, nullptr, false);
        menu.Add(3, L"Cancel");
        POINT pos{}; GetCursorPos(&pos);
        return menu.Show(Hwnd(), pos) == 1;
    }

    // First start >= at where [start, start + dur) is free on the track.
    double FreeSlot(const TrackSet& ts, int track, double at, double dur, int skipId = 0) const {
        std::vector<std::pair<double, double>> occ;
        for (auto& o : ts.items) if (o.track == track && o.id != skipId) occ.push_back({o.start, o.End()});
        std::sort(occ.begin(), occ.end());
        double t = at;
        for (auto& [a, b] : occ) if (t + dur > a + 1e-6 && t < b - 1e-6) t = b;
        return t;
    }

    // Plan against a copy. Never advance the insertion point to resolve a collision.
    bool PlaceItems(TrackSet& ts, const std::vector<TrackItem>& found, int requested, double at, bool fit, int& last) {
        double time = std::max(0.0, at);
        for (TrackItem it : found) {
            if (requested >= (int)ts.tracks.size()) return false;
            if (requested >= 0 && ts.tracks[requested].audio && it.srcAudio) it.kind = ItemKind::Audio;
            if (it.Visual() && !HasPicture()) return false;
            if (it.fileDur > 0) it.dur = it.fileDur;
            if (fit && it.kind == ItemKind::Audio) it.dur = std::min(it.dur, Dur() - time);
            if (it.dur <= 0) return false;
            auto fits = [&](int row) {
                const auto& t = ts.tracks[row];
                return !t.locked && t.Accepts(it.kind) && FreeSlot(ts, row, time, it.dur) <= time + 1e-6;
            };
            int row = requested;
            if (row >= 0 && !fits(row)) return false;
            if (row < 0) {
                for (int i = 0; i < (int)ts.tracks.size(); ++i)
                    if (!ts.tracks[i].off && fits(i)) { row = i; break; }
            }
            if (row < 0) {
                bool audio = it.kind == ItemKind::Audio;
                if (ts.Count(audio) >= kMaxExtraPerKind) return false;
                Track t; t.audio = audio;
                row = (int)ts.tracks.size();
                ts.tracks.push_back(t);
                RenumberTracks(ts);
            }
            it.track = row; it.id = last = ts.nextId++;
            it.start = time;
            time = it.End();
            ts.items.push_back(std::move(it));
        }
        return true;
    }
    void AddProbed(const std::vector<TrackItem>& found, int trackReq, bool reqAudio, double at) {
        if (found.empty()) return;
        bool fit = false;
        if (!TestMode() && found.size() == 1) {
            const auto& src = found.front();
            bool extract = reqAudio && src.kind == ItemKind::Video && src.srcAudio;
            bool longer = (extract || src.kind == ItemKind::Audio) && at < Dur() && at + src.fileDur > Dur() + 0.01;
            if (extract || longer) {
                uint64_t rev = revision_;
                Menu m;
                if (longer) m.Add(1, extract ? L"Extract sound to project end" : L"Fit music to project end");
                m.Add(2, extract ? L"Extract full sound" : L"Use full track");
                m.Add(3, L"Cancel");
                POINT pt{}; GetCursorPos(&pt);
                auto id = m.Show(Hwnd(), pt);
                if ((id != 1 && id != 2) || revision_ != rev) return;
                fit = id == 1;
            }
        }
        TrackSet planned = ed_.tr;
        int last = 0;
        if (!PlaceItems(planned, found, trackReq, at, fit, last)) {
            Note(L"Nothing added. Choose a free space on a compatible track.", true);
            return;
        }
        if (Change(L"Add media", [&](Edits& e) { e.tr = std::move(planned); })) {
            selId_ = last;
            selSeg_ = -1;
            selClip_ = 0;
            SetTool(kTracks);
            Note(Format(L"Added %zu clip%s", found.size(), found.size() == 1 ? L"" : L"s"));
            RebuildPanel();
        }
    }

    // Resolve the location once for both hover and drop. File metadata is not
    // available until the asynchronous probe, so never promise an invented length.
    struct DropSite {
        int row = -1, insert = -1, inside = -1;
        double at = 0, padUntil = -1;
        bool blocked = false;
    };
    DropSite DropSiteAt(D2D1_POINT_2F pt) const {
        DropSite d;
        d.at = CurTime();
        d.blocked = !TracksUsable() || cinema_ || JobRunning() || probing_ || TimelineGesture();
        if (d.blocked) return d;
        if (OverV1(pt)) {
            d.insert = Multi() ? InsertIndexAt(pt.x) : InsertIndexSingle(pt.x);
            if (Multi()) {
                d.at = ClipStartT(d.insert);
                // A drop into the extended tail keeps the empty time before it.
                // The plus tile beyond the actual project end still means append.
                double t = XToTime(pt.x), main = ed_.MainEnd();
                if (t > main + FrameDur() * 0.5 && t <= Dur()) {
                    bool hit = false;
                    t = SnapEdge(t, -1, hit);
                    if (t >= main + FrameDur() - 1e-6) d.padUntil = d.at = t;
                }
            } else if (!ed_.clips.empty()) {
                d.at = d.insert < (int)ed_.clips.size() ? ed_.clips[d.insert].in : ed_.clips.back().out;
            }
            double time = XToTime(pt.x);
            int k = Multi() ? ed_.ClipAt(time) : SegAt(time);
            if (k >= 0 && d.padUntil < 0) {
                double start = Multi() ? ClipStartT(k) : ed_.clips[k].in;
                double edge = std::max(FrameDur(), PxToSec(12));
                if (time > start + edge && time < start + ed_.clips[k].Len() - edge) {
                    d.inside = k;
                    d.at = SnapFrame(time);
                }
            }
            return d;
        }
        d.row = RowAt(pt);
        if (d.row >= 0) {
            bool hit = false;
            d.at = std::clamp(SnapEdge(XToTime(pt.x), -1, hit), 0.0, 86400.0);
            d.blocked = d.row >= (int)ed_.tr.tracks.size() || ed_.tr.tracks[d.row].locked;
        } else if (pt.y >= allTracks_.top && pt.y <= allTracks_.bottom) {
            d.blocked = true; // a divider or header is never an implicit new track
        }
        return d;
    }

    void OnDropFiles(const std::vector<std::wstring>& files, D2D1_POINT_2F pt) override {
        DropSite site = DropSiteAt(pt);
        DropHover({}, false);
        if (files.empty()) return;
        if (site.blocked) { Note(L"Choose a free, unlocked track", true); return; }
        bool subs = files.size() == 1 && (ExtOf(files.front()) == L"srt" || ExtOf(files.front()) == L"vtt");
        if (subs) {
            if (site.row >= 0 && !ed_.tr.tracks[site.row].text) { Note(L"Drop subtitles on a text track or the viewer"); return; }
            ImportSubs(files.front());
        } else if (site.insert >= 0) {
            AddClipFiles(files, site.insert, site.at, site.padUntil, site.inside);
        } else AddFiles(site.row, files, site.at);
    }

    void InstallDrop() {
        if (subclassed_ || !Hwnd()) return;
        subclassed_ = true;
        RegisterDrop();      // our IDropTarget (insertion line while dragging); falls back to the shell's WM_DROPFILES
    }

    // ================================================================================== layout of the rows
    // Called from Layout() once the timeline rectangle is known. trackTop..bottom is the space for all rows.
    void LayoutTracks(float x0, float x1, float trackTop, float bottom, bool vid) {
        int n = (int)ed_.tr.tracks.size();
        rowH_ = preferredRow_;
        float avail = bottom - trackTop, extra = n * (rowH_ + 2), mainAvail = std::max(48.f, avail - extra);
        rowR_.assign(n, {});
        if ((int)hdr_.size() != n) hdr_.resize(n);
        maxScroll_ = std::max(0.f, extra + mainAvail - avail);
        rowScroll_ = std::clamp(rowScroll_, 0.f, maxScroll_);
        float y = trackTop - rowScroll_;
        for (int i = n - 1; i >= 0; --i) if (ed_.tr.tracks[i].text) { rowR_[i] = {x0, y, x1, y + rowH_}; y += rowH_ + 2; }   // text on top
        for (int i = n - 1; i >= 0; --i) if (!ed_.tr.tracks[i].audio && !ed_.tr.tracks[i].text) { rowR_[i] = {x0, y, x1, y + rowH_}; y += rowH_ + 2; }
        float mainTop = y;
        if (vid) {
            film_ = {x0, mainTop, x1, mainTop + mainAvail * 0.55f};
            wave_ = {x0, film_.bottom + 4, x1, mainTop + mainAvail};
        } else {
            film_ = {x0, mainTop, x1, mainTop};
            wave_ = {x0, mainTop, x1, mainTop + mainAvail};
        }
        y = wave_.bottom + 2;
        for (int i = 0; i < n; ++i) if (ed_.tr.tracks[i].audio) { rowR_[i] = {x0, y, x1, y + rowH_}; y += rowH_ + 2; }
        tracks_ = {x0, mainTop, x1, wave_.bottom};
        allTracks_ = {x0, trackTop, x1, bottom};
        for (int i = 0; i < n; ++i) {
            Hdr& h = hdr_[i];
            const D2D1_RECT_F& r = rowR_[i];
            float hx = kPad, cy = (r.top + r.bottom) / 2, b = std::min(22.f, rowH_ - 2);
            auto sq = [&](float x) { return D2D1_RECT_F{x, cy - b / 2, x + b, cy + b / 2}; };
            h.add.rect = sq(hx + 28);
            h.hide.rect = sq(hx + 28 + b + 1);
            h.del.rect = sq(hx + 28 + 2 * (b + 1));
            float sx = hx + 28 + 3 * (b + 1) + 4;
            h.lvl.rect = {sx, cy - 10, x0 - 10, cy + 10};
            const Track& t = ed_.tr.tracks[i];
            if (!h.lvl.dragging) h.lvl.value = t.audio ? t.level / 2.f : t.level;
        }
    }

    // ================================================================================== drawing: timeline rows
    static D2D1_COLOR_F ItemColor(ItemKind k) {
        return k == ItemKind::Video ? Rgb(0x4C7BD9) : k == ItemKind::Image ? Rgb(0x9A6AD6) : k == ItemKind::Text ? Rgb(0xC9822B) : Rgb(0x3FA67A);   // clip content colours
    }

    D2D1_RECT_F ItemRect(const TrackItem& it) const {
        if (it.track < 0 || it.track >= (int)rowR_.size()) return {};
        const D2D1_RECT_F& r = rowR_[it.track];
        return {TimeToX(it.start), r.top + 1, std::max(TimeToX(it.End()), TimeToX(it.start) + 3), r.bottom - 1};
    }

    void DrawTrackRows(ID2D1DeviceContext* dc, ui::Painter& p) {
        const Theme& th = p.theme;
        if (hdr_.size() != ed_.tr.tracks.size() || rowR_.size() != ed_.tr.tracks.size()) return;
        const D2D1_COLOR_F bgC = th.canvas, dimC = WithAlphaC(th.panel, 0.78f);   // a Painter has ONE brush: fetch per fill
        double d = Dur();
        // names of the main rows (without rows of their own there is no column for them)
        const bool named = !hdr_.empty();
        if (named && film_.bottom > film_.top) p.Text(L"V1", {kPad, film_.top, kPad + 26, film_.bottom}, ui::Tok::Caption, th.textDim, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (named && wave_.bottom > wave_.top && src_.hasAudio) p.Text(L"A1", {kPad, wave_.top, kPad + 26, wave_.bottom}, ui::Tok::Caption, th.textDim, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        for (size_t i = 0; i < ed_.tr.tracks.size(); ++i) {
            const Track& t = ed_.tr.tracks[i];
            const D2D1_RECT_F& r = rowR_[i];
            Hdr& h = hdr_[i];
            // header
            if (t.locked) p.Glyph((wchar_t)0xE72E, {kPad, r.top, kPad + 26, r.bottom}, 14, th.textDim);
            else p.Text(t.name, {kPad, r.top, kPad + 26, r.bottom}, ui::Tok::Caption, t.off ? th.textDisabled : th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            p.IconButton(h.add, ui::Icon::Add, 14);
            p.IconButton(h.hide, t.audio ? (t.off ? ui::Icon::Mute : ui::Icon::Volume) : (t.off ? (wchar_t)0xED1A : (wchar_t)0xE7B3), 14);
            p.IconButton(h.del, ui::Icon::Delete, 14);
            p.Slider(h.lvl, 3.f);
            // lane
            dc->FillRectangle(r, p.Brush(bgC));
            dc->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
            for (auto& it : ed_.tr.items) {
                if (it.track != (int)i) continue;
                D2D1_RECT_F ir = ItemRect(it);
                if (ir.right < r.left || ir.left > r.right) continue;
                bool sel = SelectedItem(it.id);
                D2D1_COLOR_F c = ItemColor(it.kind);
                float a = t.off ? 0.18f : 0.55f;
                p.FillRound(ir, ui::Tok::RadiusSm, WithAlphaC(c, a));
                if (it.kind == ItemKind::Audio) {   // fade triangles
                    const D2D1_COLOR_F fc = WithAlphaC(Rgb(0xFFFFFF), 0.35f);
                    float pps = float((ruler_.right - ruler_.left) / std::max(1e-6, viewDur_));
                    float fi = float(it.fadeIn) * pps, fo = float(it.fadeOut) * pps;
                    if (sel && !t.locked && ir.right - ir.left >= 32) {
                        for (float x : {ir.left + fi, ir.right - fo}) {
                            x = std::clamp(x, ir.left + 5, ir.right - 5);
                            p.FillRound({x - 4, ir.top + 2, x + 4, ir.top + 10}, 4, th.text);
                        }
                    }
                    if (fi > 2) dc->DrawLine({ir.left, ir.bottom - 2}, {ir.left + fi, ir.top + 2}, p.Brush(fc), 1.5f);
                    if (fo > 2) dc->DrawLine({ir.right - fo, ir.top + 2}, {ir.right, ir.bottom - 2}, p.Brush(fc), 1.5f);
                }
                if (ir.right - ir.left > 28) {
                    std::wstring nm = it.IsText() ? it.text.substr(0, it.text.find(L'\n')) : (IsGone(it.path) ? L"Missing · " : L"") + NameOf(it.path);
                    if (it.kind == ItemKind::Audio && it.duck) nm = L"↓ " + nm;   // ducked under speech
                    p.Text(nm, {ir.left + 6, ir.top, ir.right - 4, ir.bottom}, ui::Tok::Caption, WithAlphaC(th.dark ? Rgb(0xFFFFFF) : th.text, t.off ? 0.5f : 0.95f), 0);
                }
                p.StrokeRound(ir, ui::Tok::RadiusSm, sel ? th.accent : WithAlphaC(Rgb(0xFFFFFF), 0.25f), sel ? 2.f : 1.f);
                if (sel) for (int e = 0; e < 2; ++e) {
                    float x = e == 0 ? ir.left + 3 : ir.right - 3;
                    p.FillRound({x - 1.5f, ir.top + 5, x + 1.5f, ir.bottom - 5}, 1.5f, th.accent);
                }
            }
            if ((drag_ == Drag::ItemMove || drag_ == Drag::ItemTrimA || drag_ == Drag::ItemTrimB) && selId_) {
                auto* it = SelItem();
                if (it && it->track == (int)i) {
                    float x = TimeToX(it->start);
                    dc->DrawLine({x, r.top}, {x, r.bottom}, p.Brush(th.accent), 2.f);
                    std::wstring msg = fading_ ? L"Fade  " + TimeText(drag_ == Drag::ItemTrimA ? it->fadeIn : it->fadeOut) :
                                              TimeText(it->start) + L"  ·  " + TimeText(it->dur);
                    float w = p.MeasureText(msg, ui::Tok::Caption) + 16;
                    x = std::clamp(x + 4, r.left, std::max(r.left, r.right - w));
                    p.FillRound({x, r.top + 1, x + w, r.top + 23}, ui::Tok::RadiusSm, th.flyout);
                    p.Text(msg, {x + 6, r.top + 1, x + w - 6, r.top + 23}, ui::Tok::Caption, th.text, 0);
                }
            }
            if ((int)i == hoverRow_) {
                const float x = TimeToX(hoverAt_);
                bool blocked = t.locked;
                auto ink = blocked ? th.caution : th.accent;
                p.FillRound({r.left + 1, r.top + 1, r.right - 1, r.bottom - 1}, ui::Tok::RadiusSm, WithAlphaC(ink, 0.12f));
                dc->DrawLine({x, r.top}, {x, r.bottom}, p.Brush(ink), 2.f);
                p.Text(t.name + (blocked ? L" · Locked" : t.text ? L" · Subtitles" : L" · " + TimeText(hoverAt_)),
                       {std::max(r.left, std::min(x + 5, r.right - 145)), r.top, r.right, r.bottom}, ui::Tok::Caption, th.text, 0);
            }
            // removed material is dimmed here too (clips in a cut do not play); sequence mode has no cuts
            double prev = 0;
            if (ed_.multi) { dc->PopAxisAlignedClip(); continue; }
            for (auto& s : ed_.clips) {
                if (s.in > prev) dc->FillRectangle({TimeToX(prev), r.top, TimeToX(s.in), r.bottom}, p.Brush(dimC));
                prev = s.out;
            }
            if (prev < d) dc->FillRectangle({TimeToX(prev), r.top, TimeToX(d) + 1, r.bottom}, p.Brush(dimC));
            dc->PopAxisAlignedClip();
        }
        if (ed_.tr.tracks.empty()) return;
    }

    // ================================================================================== drawing: pictures over the preview
    static int QuantSide(float px) { return px > 360 ? 480 : px > 240 ? 360 : px > 120 ? 240 : 120; }

    std::vector<int> activeOv_;
    std::wstring layerState_;
    // Where a layer lies in the frame, and the size its frames are decoded at.
    D2D1_RECT_F LayerRect(const TrackItem& it, float rw, float rh, int& fw, int& fh) {
        auto pixels = it.Pixels();
        float iw = float(pixels.Width()), ih = float(pixels.Height());
        D2D1_RECT_F dst;
        if (it.mode == 0 || it.mode == 1) {
            float k = it.mode == 0 ? std::max(rw / iw, rh / ih) : std::min(rw / iw, rh / ih);
            float w = iw * k, h = ih * k;
            dst = {outRect_.left + (rw - w) / 2, outRect_.top + (rh - h) / 2, outRect_.left + (rw + w) / 2, outRect_.top + (rh + h) / 2};
        } else {
            float w = it.pw * rw, h = w * ih / iw;
            dst = {outRect_.left + it.px * rw, outRect_.top + it.py * rh, outRect_.left + it.px * rw + w, outRect_.top + it.py * rh + h};
        }
        float side = (float)QuantSide(std::max(dst.right - dst.left, dst.bottom - dst.top) * Scale());
        if (previewQuality_ == 1) side = std::min(1280.f, std::max(dst.right - dst.left, dst.bottom - dst.top) * Scale());
        else if (previewQuality_ > 1) side /= previewQuality_ == 2 ? 2 : 4;
        if (tightMemory_) side = std::min(side, previewQuality_ == 1 ? 560.f : 320.f);
        side = std::min(side, std::max(iw, ih));
        fw = std::max(2, int(iw >= ih ? side : side * iw / ih)); fh = std::max(2, int(iw >= ih ? side * ih / iw : side));
        return dst;
    }
    // Test-only observation, never starts a timer or requests a render.
    double testSeekAt_ = -1, testSeekTime_ = 0, testHeadMs_ = -1, testLayerMs_ = -1;
    bool DrawOverlays(ID2D1DeviceContext* dc, ui::Painter& p) {
        outRect_ = ed_.Cropped() ? CropRectDip() : video_;
        if (TestMode()) layerState_.clear();
        if (!ed_.tr.HasVisual()) {
            if (!activeOv_.empty() || !ovBmp_.empty()) { activeOv_.clear(); ovBmp_.clear(); }
            feeder_.Clear();
            return true;
        }
        double t = CurTime();
        bool playing = !player_.St().paused;
        // mpv time-pos is often rounded to milliseconds. Normalize only the small
        // rounding error around a frame boundary, preserving arbitrary subframe seeks.
        if (!playing && std::fabs(SnapFrame(t) - t) <= 0.00051) t = SnapFrame(t);
        float rw = outRect_.right - outRect_.left, rh = outRect_.bottom - outRect_.top;
        if (rw < 2 || rh < 2) return false;
        struct Layer { ID2D1Bitmap1* bmp; D2D1_RECT_F dst; float opacity; };
        Layer stack[kMaxExtraPerKind]{};
        int count = 0;
        bool pending = false, error = false, covered = false, held = false;
        activeOv_.clear();
        // Request the upper row first. Never publish a partially assembled stack.
        for (int ti = (int)ed_.tr.tracks.size() - 1; ti >= 0 && !covered; --ti) {
            const Track& tk = ed_.tr.tracks[ti];
            if (tk.off || tk.audio || tk.text || tk.level <= 0) continue;
            for (auto& it : ed_.tr.items) {
                if (it.track != (int)ti || !it.Visual() || it.IsText() || IsGone(it.path)) continue;
                if (t < it.start || t >= it.End() || it.opacity <= 0) continue;
                if (count >= kMaxExtraPerKind) { pending = error = true; break; }
                activeOv_.push_back(it.id);
                int fw, fh;
                const D2D1_RECT_F dst = LayerRect(it, rw, rh, fw, fh);
                double ft = it.kind == ItemKind::Image ? 0 : it.in + (t - it.start);
                bool failed = false;
                auto fr = feeder_.Get(it, ft, fw, fh, playing, failed);
                OvBmp& ob = ovBmp_[it.id];
                if (fr && (!ob.bmp || ob.serial != fr->serial)) {
                    ob.bmp.Reset();
                    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    if (FAILED(dc->CreateBitmap({(UINT32)fr->w, (UINT32)fr->h}, fr->px.data(), (UINT32)fr->w * 4, props, &ob.bmp))) failed = true;
                    ob.serial = fr->serial;
                    ob.opaque = fr->opaque;
                    ob.path = it.path;
                    ob.pixels = it.Pixels();
                }
                float opacity = std::clamp(it.opacity * tk.level, 0.f, 1.f);
                bool full = it.mode == 0 && opacity == 1 && ob.opaque;
                // Until the new frame is there the layer keeps its last one, like the player under it (play, pause, frame
                // steps and seeks within the layer). A layer without any frame yet never lets the rows below show through.
                bool hold = !fr && !failed && ob.bmp && ob.path == it.path && ob.pixels == it.Pixels();
                held |= hold;
                if (TestMode()) layerState_ += Format(L" #%d %.6f %s %llu %s %dx%d", it.id, ft,
                    failed ? L"error" : hold ? L"held" : fr ? L"ready" : L"pending", ob.serial, NameOf(it.path).c_str(), fw, fh);
                if (failed || (!fr && !hold) || !ob.bmp) {
                    error |= failed;
                    pending = true;
                } else {
                    stack[count++] = {ob.bmp.Get(), dst, opacity};
                    covered = full;
                }
                break;  // placement disallows overlapping items within a row
            }
        }
        if (playing) {   // layers about to start: their first frames are ready when the playhead gets there
            int soon = 0;
            for (auto& it : ed_.tr.items) {
                if (soon == 3 || t >= it.start || it.start - t > 1.5 || !it.Visual() || it.IsText() || it.opacity <= 0 || it.track < 0 || IsGone(it.path)) continue;
                const Track& tk = ed_.tr.tracks[it.track];
                if (tk.off || tk.level <= 0) continue;
                int fw, fh;
                LayerRect(it, rw, rh, fw, fh);
                bool failed = false;
                feeder_.Get(it, it.kind == ItemKind::Image ? 0 : it.in, fw, fh, true, failed, true);
                activeOv_.push_back(it.id);
                ++soon;
            }
        }
        feeder_.Retain(activeOv_);
        for (auto i = ovBmp_.begin(); i != ovBmp_.end();) {
            if (std::find(activeOv_.begin(), activeOv_.end(), i->first) == activeOv_.end()) i = ovBmp_.erase(i); else ++i;
        }
        if (pending) {
            dc->FillRectangle(outRect_, p.Brush(p.theme.canvas));
            p.Text(error ? L"Layer unavailable. Seek again to retry." : L"Loading frame…", outRect_, ui::Tok::Body, p.theme.textDim, 1);
            return false;
        }
        dc->PushAxisAlignedClip(outRect_, D2D1_ANTIALIAS_MODE_ALIASED);
        while (count) {
            const auto& layer = stack[--count];
            dc->DrawBitmap(layer.bmp, &layer.dst, layer.opacity, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        }
        dc->PopAxisAlignedClip();
        if (testSeekAt_ >= 0 && testLayerMs_ < 0 && !held && !playing && !activeOv_.empty() &&
            std::fabs(t - testSeekTime_) < 0.00051) testLayerMs_ = NowMs() - testSeekAt_;
        // picture-in-picture box of the selected clip
        TrackItem* s = SelItem();
        if (!cinema_ && s && s->Visual() && s->mode == 2 && t >= s->start && t < s->End() && TrackOf(*s) && !TrackOf(*s)->off) {
            D2D1_RECT_F b = PipBox(*s);
            if (drag_ == Drag::PipMove) {
                float cx = (outRect_.left + outRect_.right) / 2, cy = (outRect_.top + outRect_.bottom) / 2;
                if (std::fabs(b.left + b.right - cx * 2) < 1) dc->DrawLine({cx, outRect_.top}, {cx, outRect_.bottom}, p.Brush(p.theme.accent));
                if (std::fabs(b.top + b.bottom - cy * 2) < 1) dc->DrawLine({outRect_.left, cy}, {outRect_.right, cy}, p.Brush(p.theme.accent));
            }
            const D2D1_COLOR_F white = D2D1::ColorF(1, 1, 1, 0.95f), dark = D2D1::ColorF(0, 0, 0, 0.55f);   // content colours; one Painter brush
            dc->DrawRectangle(b, p.Brush(dark), 3.f);
            dc->DrawRectangle(b, p.Brush(white), 1.f);
            D2D1_RECT_F hnd{b.right - 7, b.bottom - 7, b.right + 7, b.bottom + 7};
            dc->FillRectangle(hnd, p.Brush(dark));
            dc->FillRectangle({hnd.left + 1, hnd.top + 1, hnd.right - 1, hnd.bottom - 1}, p.Brush(white));
        }
        return true;
    }
    D2D1_RECT_F PipBox(const TrackItem& it) const {
        float rw = outRect_.right - outRect_.left, rh = outRect_.bottom - outRect_.top;
        float w = it.pw * rw, h = w * float(it.Pixels().Height()) / it.Pixels().Width();
        return {outRect_.left + it.px * rw, outRect_.top + it.py * rh, outRect_.left + it.px * rw + w, outRect_.top + it.py * rh + h};
    }

    // ================================================================================== mouse
    int RowAt(D2D1_POINT_2F pt) const {
        if (pt.y < allTracks_.top || pt.y > allTracks_.bottom || rowR_.size() != ed_.tr.tracks.size()) return -1;
        for (size_t i = 0; i < rowR_.size(); ++i) if (ui::InRect(rowR_[i], pt)) return (int)i;
        return -1;
    }

    // Header widgets + "Add track". Returns true when the message was used.
    bool TracksMouse(UINT msg, D2D1_POINT_2F pt) {
        if (TracksUsable() && addTrackB_.Track(msg, pt)) { AddTrackMenu(); return true; }
        if (addTrackB_.pressed) return true;
        const auto actual = pt;
        if (pt.y < allTracks_.top || pt.y > allTracks_.bottom) {
            if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) return false;
            pt = {-10000, -10000};
        }
        for (size_t i = 0; i < hdr_.size() && i < ed_.tr.tracks.size(); ++i) {
            Hdr& h = hdr_[i];
            if (h.add.Track(msg, pt)) { PickFilesFor((int)i); return true; }
            if (h.hide.Track(msg, pt)) { ToggleTrack(i); return true; }
            if (h.del.Track(msg, pt)) { DeleteTrack(i); return true; }
            if (h.add.pressed || h.hide.pressed || h.del.pressed) return true;
            bool was = h.lvl.dragging;
            if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && ui::InRect(h.lvl.rect, pt)) dragBefore_ = ed_;
            if (h.lvl.Track(msg, was ? actual : pt) && i < ed_.tr.tracks.size()) {
                Track& t = ed_.tr.tracks[i];
                t.level = t.audio ? h.lvl.value * 2.f : h.lvl.value;
                if (std::fabs(t.level - 1.f) < 0.03f) { t.level = 1.f; h.lvl.value = t.audio ? 0.5f : 1.f; }   // magnet at unity
                Invalidate();
            }
            if (was && !h.lvl.dragging) CommitDrag(ed_.tr.tracks[i].audio ? L"Track volume" : L"Track opacity");
            if (was || h.lvl.dragging) return true;
        }
        return false;
    }

    double PxToSec(float px) const { return px * viewDur_ / std::max(1.f, ruler_.right - ruler_.left); }

    // Snaps an edge time to the playhead, cuts and other clips' edges (within 8 px).
    double SnapEdge(double t, int skipId, bool& hit) const {
        hit = false;
        if (!snapOn_ || (GetKeyState(VK_MENU) & 0x8000)) return t;
        double tol = PxToSec(8), best = tol, out = t;
        auto cand = [&](double c) { if (std::fabs(c - t) < best) { best = std::fabs(c - t); out = c; } };
        cand(0); cand(Dur()); cand(CurTime());
        if (ed_.multi) {
            double end = 0;
            for (auto& g : ed_.clips) { end += g.Len(); cand(end); }
        } else for (auto& g : ed_.clips) { cand(g.in); cand(g.out); }
        for (auto& o : ed_.tr.items) if (o.id != skipId) { cand(o.start); cand(o.End()); }
        for (double m : ed_.markers) cand(m);
        hit = best < tol;
        return hit ? out : std::round(out * Fps()) / Fps();
    }

    bool fading_ = false;
    bool ItemMouseDown(D2D1_POINT_2F pt, bool ctrl) {
        int row = RowAt(pt);
        if (row < 0) return false;
        for (auto& it : ed_.tr.items) {
            if (it.track != row) continue;
            D2D1_RECT_F r = ItemRect(it);
            if (pt.x < r.left - 3 || pt.x > r.right + 3) continue;
            selectedMain_.clear(); mainAnchor_ = 0;
            selJoint_ = -1;
            if (ed_.tr.tracks[row].locked) {
                if (!IsAudioFile()) {
                    selectedItems_.clear();
                    selId_ = it.id; selClip_ = 0; selSeg_ = -1;
                    textEdit_ = 0;
                    ShowTarget(kTracks);
                }
                Note(L"Track locked"); return true;
            }
            if (ctrl) {
                if (selId_ && SelItem()) selectedItems_.insert(selId_);
                if (!selectedItems_.erase(it.id)) { selectedItems_.insert(it.id); selId_ = it.id; }
                else selId_ = selectedItems_.empty() ? 0 : *selectedItems_.begin();
                selClip_ = 0; selSeg_ = -1;
                if (!IsAudioFile()) ShowLayerTarget(); else { RebuildPanel(); Invalidate(); }
                return true;
            }
            fading_ = it.kind == ItemKind::Audio && SelectedItem(it.id) && r.right - r.left >= 32 &&
                      pt.y >= r.top && pt.y <= r.top + 14;
            if (!selectedItems_.count(it.id)) selectedItems_.clear();
            selId_ = it.id; selClip_ = 0;
            selSeg_ = -1;
            dragBefore_ = ed_;
            dragItem_ = it.id;
            bool edgeA = std::fabs(pt.x - r.left) < 6 && r.right - r.left > 14, edgeB = std::fabs(pt.x - r.right) < 6 && r.right - r.left > 14;
            drag_ = edgeA ? Drag::ItemTrimA : edgeB ? Drag::ItemTrimB : Drag::ItemMove;
            if (fading_) {
                auto knob = [&](double t) { return std::clamp(TimeToX(t), r.left + 5, r.right - 5); };
                float a = std::fabs(pt.x - knob(it.start + it.fadeIn)), b = std::fabs(pt.x - knob(it.End() - it.fadeOut));
                fading_ = std::min(a, b) <= 7;
                if (fading_) drag_ = a <= b ? Drag::ItemTrimA : Drag::ItemTrimB;
            }
            dragGrab_ = XToTime(pt.x) - it.start;
            if (!IsAudioFile()) { ShowLayerTarget(); return true; }
            if (CurrentTool() != kTracks) SetTool(kTracks); else RebuildPanel();
            Invalidate();
            return true;
        }
        if (!IsAudioFile() && (selId_ || selClip_ || selSeg_ >= 0 || selJoint_ >= 0)) ClearVideoTarget();
        else if (selId_) { selId_ = 0; RebuildPanel(); }
        return false;   // empty lane: scrub
    }

    void ItemDrag(D2D1_POINT_2F pt) {
        int idx = ItemIndex(dragItem_);
        if (idx < 0) return;
        TrackItem& it = ed_.tr.items[idx];
        if (ed_.tr.items.size() != dragBefore_.tr.items.size() ||
            ed_.tr.tracks.size() != dragBefore_.tr.tracks.size() ||
            dragBefore_.tr.items[idx].id != dragItem_) return;
        const TrackItem& b = dragBefore_.tr.items[idx];
        double t = XToTime(pt.x);
        bool hit = false;
        if (fading_) {
            double limit = std::min(b.dur, 30.0);
            if (drag_ == Drag::ItemTrimA) it.fadeIn = std::clamp(t - b.start, 0.0, limit);
            else it.fadeOut = std::clamp(b.End() - t, 0.0, limit);
        } else if (drag_ == Drag::ItemMove) {
            double s = t - dragGrab_;
            double dl = SnapEdge(s, it.id, hit) - s;
            bool h2 = false;
            double e2 = SnapEdge(s + it.dur, it.id, h2) - (s + it.dur);
            if (h2 && (!hit || std::fabs(e2) < std::fabs(dl))) dl = e2;
            else if (!hit && snapOn_ && !(GetKeyState(VK_MENU) & 0x8000)) dl = std::round(s * Fps()) / Fps() - s;
            s = std::max(0.0, s + dl);
            if (GroupMove(s - b.start)) return;
            // another track of the same kind under the pointer? keep clear of the neighbours there
            int row = RowAt(pt), tr = it.track;
            if (row >= 0) {
                const Track& dest = ed_.tr.tracks[row];
                if (dest.locked || !dest.Accepts(it.kind)) { it = b; Invalidate(); return; }
                tr = row;
            }
            double lo = 0, hi = 1e18;
            auto limits = [&](int track) {
                lo = 0; hi = 1e18;
                double mid = s + it.dur * 0.5;
                for (auto& o : ed_.tr.items) {
                    if (o.id == it.id || o.track != track) continue;
                    if (o.start + o.dur * 0.5 <= mid) lo = std::max(lo, o.End()); else hi = std::min(hi, o.start);
                }
                return hi - lo >= it.dur - 1e-6;
            };
            if (!limits(tr)) { it = b; Invalidate(); return; }
            s = std::clamp(s, lo, std::max(lo, hi - it.dur));
            it.start = s;
            it.track = tr;
        } else if (drag_ == Drag::ItemTrimA) {
            double a = SnapEdge(t, it.id, hit);
            double minA = b.start - (it.kind == ItemKind::Image || it.IsText() ? 1e9 : b.in), maxA = b.End() - std::min(b.dur, FrameDur());
            for (auto& o : ed_.tr.items) if (o.id != it.id && o.track == it.track && o.End() <= b.start + 1e-6) minA = std::max(minA, o.End());
            minA = std::max(0.0, minA);
            if (minA > maxA) return;
            a = std::clamp(a, minA, maxA);
            it.in = it.kind == ItemKind::Image ? b.in : b.in + (a - b.start);
            it.start = a;
            it.dur = b.End() - a;
        } else if (drag_ == Drag::ItemTrimB) {
            double e = SnapEdge(t, it.id, hit);
            double maxE = it.fileDur > 0 ? b.start + (it.fileDur - b.in) : 1e9;
            for (auto& o : ed_.tr.items) if (o.id != it.id && o.track == it.track && o.start >= b.End() - 1e-6) maxE = std::min(maxE, o.start);
            if (maxE <= b.start) return;
            e = std::clamp(e, std::min(maxE, b.start + FrameDur()), maxE);
            it.dur = e - b.start;
        }
        Invalidate();
    }

    // The pip box in the picture: move with the body, resize with the corner.
    bool PipMouseDown(D2D1_POINT_2F pt) {
        TrackItem* s = SelItem();
        if (!s || !s->Visual() || s->mode != 2 || outRect_.right <= outRect_.left) return false;
        const Track* tk = TrackOf(*s);
        if (!tk || tk->off || tk->locked) return false;
        D2D1_RECT_F b = PipBox(*s);
        bool corner = std::fabs(pt.x - b.right) < 11 && std::fabs(pt.y - b.bottom) < 11;
        if (!corner && !ui::InRect(b, pt)) return false;
        dragBefore_ = ed_;
        dragItem_ = s->id;
        drag_ = corner ? Drag::PipSize : Drag::PipMove;
        pipGrab_ = pt;
        pipStart_ = {s->px, s->py, s->pw, 0};
        return true;
    }

    void PipDrag(D2D1_POINT_2F pt) {
        TrackItem* s = SelItem();
        if (!s) return;
        float rw = outRect_.right - outRect_.left, rh = outRect_.bottom - outRect_.top;
        if (drag_ == Drag::PipMove) {
            float h = s->pw * rw * float(s->Pixels().Height()) / s->Pixels().Width() / rh;
            s->px = std::clamp(pipStart_.left + (pt.x - pipGrab_.x) / rw, 0.f, 1.f - s->pw);
            s->py = std::clamp(pipStart_.top + (pt.y - pipGrab_.y) / rh, 0.f, std::max(0.f, 1.f - h));
            if (snapOn_ && !(GetKeyState(VK_MENU) & 0x8000)) {
                if (std::fabs(s->px + s->pw / 2 - 0.5f) * rw < 7) s->px = (1 - s->pw) / 2;
                if (h <= 1 && std::fabs(s->py + h / 2 - 0.5f) * rh < 7) s->py = (1 - h) / 2;
            }
        } else {
            float w = (pt.x - outRect_.left) / rw - s->px;
            s->pw = std::clamp(w, 0.05f, 1.f - s->px);
        }
        Invalidate();
    }

    void ItemMouseUp() {
        Drag d = drag_;
        drag_ = Drag::None;
        if (d == Drag::ItemMove) CommitDrag(L"Move clip");
        else if (d == Drag::ItemTrimA || d == Drag::ItemTrimB) CommitDrag(fading_ ? L"Fade audio" : L"Trim clip");
        else CommitDrag(d == Drag::PipSize ? L"Resize clip" : L"Move clip");
        dragItem_ = 0;
    }

    // ================================================================================== edit operations on a clip
    void SplitItem() {
        TrackItem* s = SelItem();
        if (!s) return;
        double t = SnapFrame(CurTime());
        if (t < s->start + FrameDur() - 1e-6 || t > s->End() - FrameDur() + 1e-6) { Note(L"Move the playhead over the clip to split it"); return; }
        int id = s->id;
        int newId = 0;
        if (Change(L"Split clip", [&](Edits& e) {
                int i = -1;
                for (size_t k = 0; k < e.tr.items.size(); ++k) if (e.tr.items[k].id == id) i = (int)k;
                if (i < 0) return;
                TrackItem a = e.tr.items[i], b = a;
                double cut = t - a.start;
                a.dur = cut;
                b.start = t; b.dur = e.tr.items[i].dur - cut;
                if (b.kind != ItemKind::Image) b.in = a.in + cut;
                a.fadeOut = 0; b.fadeIn = 0;
                b.id = e.tr.nextId++;
                newId = b.id;
                e.tr.items[i] = a;
                e.tr.items.insert(e.tr.items.begin() + i + 1, b);
            })) {
            selId_ = newId;
            Note(L"Split at " + TimeText(t));
            RebuildPanel();
        }
    }

    void DeleteItem() {
        TrackItem* s = SelItem();
        if (!s) return;
        if (TrackOf(*s) && TrackOf(*s)->locked) { Note(L"Track locked"); return; }
        int id = s->id;
        std::wstring n = s->IsText() ? L"text" : NameOf(s->path);
        Change(L"Delete clip", [id](Edits& e) {
            for (size_t k = 0; k < e.tr.items.size(); ++k) if (e.tr.items[k].id == id) { e.tr.items.erase(e.tr.items.begin() + k); break; }
        });
        feeder_.Forget(id);
        selId_ = 0;
        Note(L"Deleted " + n);
        RebuildPanel();
    }

    // Edit one field of the selected clip as one undo step (sliders merge by key).
    void EditItem(const wchar_t* label, const std::function<void(TrackItem&)>& f, const wchar_t* merge = L"") {
        int id = selId_;
        Change(label, [id, &f](Edits& e) { for (auto& it : e.tr.items) if (it.id == id) f(it); }, merge);
    }

    void AddLayerAudio() {
        auto* s = SelItem();
        if (!s || s->kind != ItemKind::Video || !s->srcAudio || !TrackOf(*s) || TrackOf(*s)->locked) return;
        const TrackItem source = *s;
        for (auto& item : ed_.tr.items) {
            if (item.kind == ItemKind::Audio && item.path == source.path && std::fabs(item.start - source.start) < 1e-6 &&
                std::fabs(item.in - source.in) < 1e-6) {
                Note(L"This clip already has sound at the same position"); return;
            }
        }
        int soundId = 0;
        if (Change(L"Add sound from video layer", [&](Edits& e) {
                int row = AudioTrackFor(e, source.start, source.End());
                if (row < 0) return;
                TrackItem a;
                a.id = soundId = e.tr.nextId++; a.track = row; a.path = source.path;
                a.kind = ItemKind::Audio; a.srcAudio = true;
                a.fileDur = source.fileDur; a.in = source.in;
                a.start = source.start; a.dur = source.dur;
                e.tr.items.push_back(a);
            })) {
            selectedItems_ = {source.id, soundId};
            selId_ = source.id;
            Note(L"Picture and sound selected. Drag either to move both.");
            RebuildPanel(); Invalidate();
        } else Note(L"Choose free space on an audio track.");
    }

    // ================================================================================== inspector
    void PanelTracks(Panel& p) {
        if (!TracksUsable()) { p.Label(L"Reading the file…"); return; }
        TrackItem* s = SelItem();
        if (!s || IsAudioFile()) {
            p.Label(L"Layer extra video, pictures and sound over the clip. Drop files on the timeline, or use + on a track.");
            p.Buttons({{ui::Icon::Add, L"Video track", [this] { AddTrack(false); }, false, HasPicture() && ed_.tr.Count(false) < kMaxExtraPerKind, L"Add a video track (up to three)"},
                       {ui::Icon::Add, L"Audio track", [this] { AddTrack(true); }, false, ed_.tr.Count(true) < kMaxExtraPerKind, L"Add an audio track (up to three)"}});
        } else {
            p.Label(SelectionCaption(), false);
            p.Buttons({{0, L"Clear selection", [this] { ClearVideoTarget(); }}});
        }
        if (!s) { if (!ed_.tr.Any()) p.Label(L"No extra clips yet."); else p.Label(L"Click a clip on the timeline to edit it."); return; }
        const TrackItem it = *s;
        const Track* tk = TrackOf(it);
        if (tk) {
            p.Toggle(L"Lock track", tk->locked, [this, row = it.track](bool) { LockRow(row); });
            if (tk->locked) { p.Label(L"Unlock to edit this track."); return; }
        }
        if (selectedItems_.size() > 1 && selectedItems_.count(it.id)) {
            p.Label(Format(L"%zu items selected", selectedItems_.size()), false);
            p.Buttons({{0, L"Select only this clip", [this] { selectedItems_.clear(); RebuildPanel(); Invalidate(); }}});
            p.Buttons({{ui::Icon::Copy, L"Duplicate", [this] { DuplicateClip(); }},
                       ActionButton(Intent::Delete)});
            return;
        }
        if (it.IsText()) {
            p.Section(L"Text");
            p.Label(L"Style it in Text & subtitles.", false);
            p.Buttons({{(wchar_t)0xE8D2, L"Edit the text", [this] { SetTool(kText); }, true, true, L""}});
            return;
        }
        p.Section(IsAudioFile() ? L"Clip" : L"Layer timing");
        if (IsAudioFile()) p.Label(NameOf(it.path) + L" · " + (tk ? tk->name : L"") + (it.kind == ItemKind::Audio ? L" · audio" : it.kind == ItemKind::Image ? L" · picture" : L" · video"), false);
        p.Numbers({{L"Start", it.start, 0, 86400, 2, L"s", [this](double v) { EditItem(L"Move clip", [v](TrackItem& i) { i.start = v; }); }, 0.1},
                   {L"Length", it.dur, FrameDur(), 86400, 3, L"s", [this](double v) { EditItem(L"Trim clip", [this, v](TrackItem& i) {
                        i.dur = i.fileDur > 0 ? std::min(v, i.fileDur - i.in) : v; }); }, 0.1}});
        if (it.Visual()) {
            if (it.srcAudio && it.kind == ItemKind::Video)
                p.Buttons({{ui::Icon::Volume, L"Add sound from video", [this] { AddLayerAudio(); }}});
            p.Segmented(L"Picture", {{0, L"Fill", L"Cover the whole picture (crops the edges)"}, {0, L"Fit", L"Show all of it, bars where it does not fill"},
                                      {0, L"Corner", L"A smaller picture you place yourself"}},
                        it.mode, [this](int i) { EditItem(L"Clip layout", [i](TrackItem& t) { t.mode = i; }); Invalidate(); });
            if (it.mode == 2) {
                p.Numbers({{L"X", it.px * 100.0, 0, 100, 0, L"%", [this](double v) { EditItem(L"Move clip", [v](TrackItem& i) { i.px = float(v / 100); }); }, 1},
                           {L"Y", it.py * 100.0, 0, 100, 0, L"%", [this](double v) { EditItem(L"Move clip", [v](TrackItem& i) { i.py = float(v / 100); }); }, 1},
                           {L"Width", it.pw * 100.0, 5, 100, 0, L"%", [this](double v) { EditItem(L"Resize clip", [v](TrackItem& i) { i.pw = float(v / 100); }); }, 1}});
                p.Label(L"Drag the box to move it or use its corner to resize.");
                p.Buttons({{0, L"Centre", [this] { EditItem(L"Centre clip", [this](TrackItem& s) {
                    float aspect = (outRect_.right - outRect_.left) / std::max(1.f, outRect_.bottom - outRect_.top);
                    s.px = (1 - s.pw) / 2; s.py = std::max(0.f, (1 - s.pw * aspect * s.Pixels().Height() / s.Pixels().Width()) / 2);
                }); }}, {0, L"Reset", [this] { EditItem(L"Reset clip", [](TrackItem& s) {
                    s.px = s.py = 0.62f; s.pw = 0.34f; s.opacity = 1;
                }); }}});

            }
            p.Section(L"Transform");
            p.Buttons({{ui::Icon::RotateLeft, L"Left", [this] { EditItem(L"Rotate layer", [](TrackItem& i) { --i.transform.turns; }); }},
                       {ui::Icon::Rotate, L"Right", [this] { EditItem(L"Rotate layer", [](TrackItem& i) { ++i.transform.turns; }); }}});
            p.Toggle(L"Flip horizontal", it.transform.mirrorX, [this](bool on) {
                EditItem(L"Flip horizontal", [on](TrackItem& i) { i.transform.mirrorX = on; });
            });
            p.Toggle(L"Flip vertical", it.transform.mirrorY, [this](bool on) {
                EditItem(L"Flip vertical", [on](TrackItem& i) { i.transform.mirrorY = on; });
            });
            p.Label(L"Crop from the original edges before rotation.");
            const auto a = it.transform;
            auto edge = [this](int LayerTransform::* field) {
                return [this, field](double value) {
                    EditItem(L"Crop layer", [=](TrackItem& i) { i.transform.*field = int(std::round(value)); });
                };
            };
            p.Numbers({{L"Left", double(a.left), 0, double(95 - a.right), 0, L"%", edge(&LayerTransform::left), 1},
                       {L"Right", double(a.right), 0, double(95 - a.left), 0, L"%", edge(&LayerTransform::right), 1}});
            p.Numbers({{L"Top", double(a.top), 0, double(95 - a.bottom), 0, L"%", edge(&LayerTransform::top), 1},
                       {L"Bottom", double(a.bottom), 0, double(95 - a.top), 0, L"%", edge(&LayerTransform::bottom), 1}});
            if (a != LayerTransform{}) p.Buttons({{0, L"Reset transform", [this] {
                EditItem(L"Reset transform", [](TrackItem& i) { i.transform = {}; });
            }}});
            p.Slider(L"Opacity", 0, 100, it.opacity * 100.f, [](float v) { return Format(L"%.0f%%", v); },
                     [this](float v, bool) { EditItem(L"Clip opacity", [v](TrackItem& i) { i.opacity = std::round(v) / 100.f; }, L"itemopacity"); }, 1.f, 100.f);
        } else {
            p.Slider(L"Volume", -30, 12, (float)it.volDb, [](float v) { return v == 0 ? std::wstring(L"0 dB") : (v > 0 ? L"+" : L"") + Fmt(v, 1) + L" dB"; },
                     [this](float v, bool) { double d = std::round(v * 2) / 2; EditItem(L"Clip volume", [d](TrackItem& i) { i.volDb = d; }, L"itemvol"); }, 0.5f, 0.f);
            p.Slider(L"Fade in", 0, 10, (float)it.fadeIn, [](float v) { return v <= 0 ? std::wstring(L"Off") : Fmt(v, 1) + L" s"; },
                     [this](float v, bool) { double d = std::round(v * 10) / 10; EditItem(L"Clip fade in", [d](TrackItem& i) { i.fadeIn = d; }, L"itemfi"); }, 0.1f, 0.f);
            p.Slider(L"Fade out", 0, 10, (float)it.fadeOut, [](float v) { return v <= 0 ? std::wstring(L"Off") : Fmt(v, 1) + L" s"; },
                     [this](float v, bool) { double d = std::round(v * 10) / 10; EditItem(L"Clip fade out", [d](TrackItem& i) { i.fadeOut = d; }, L"itemfo"); }, 0.1f, 0.f);
            p.Toggle(L"Lower under speech (ducking)", it.duck, [this](bool on) { EditItem(on ? L"Ducking on" : L"Ducking off", [on](TrackItem& i) { i.duck = on; if (on) i.voice = false; }); });
            if (it.duck)
                p.Slider(L"Lower by", -30, -3, (float)ed_.duckDb, [](float v) { return Fmt(v, 0) + L" dB"; },
                         [this](float v, bool) { double d = std::round(v); Change(L"Ducking amount", [d](Edits& e) { e.duckDb = d; }, L"duck"); }, 1.f, -12.f);
            if (it.detachedFrom) {
                p.Buttons({{0, L"Reattach audio", [this, id = it.id] { ReattachAudio(id); }}});
                p.Label(L"Move this sound back into its original clip and restore sync.");
            }
            p.Toggle(L"This is speech", it.voice, [this](bool on) { EditItem(L"Speech", [on](TrackItem& i) { i.voice = on; if (on) i.duck = false; }); });
        }
        if (IsAudioFile()) p.Buttons({ActionButton(Intent::Split), ActionButton(Intent::Delete)});
    }

    // ================================================================================== preview audio stem
    std::string StemSignature() const {
        if (!probed_ || !ed_.tr.HasAudible() || (!gone_.empty() && !Playable().tr.HasAudible())) return {};
        std::string s;
        char b[256];
        for (auto& it : ed_.tr.items) {
            if (it.kind != ItemKind::Audio || it.track < 0 || it.track >= (int)ed_.tr.tracks.size() || ed_.tr.tracks[it.track].off || IsGone(it.path)) continue;
            snprintf(b, sizeof b, "|%d:%.4f,%.4f,%.4f,%.3f,%.3f,%.3f,%.3f:", it.id, it.start, it.dur, it.in, it.volDb, it.fadeIn, it.fadeOut, ed_.tr.tracks[it.track].level);
            s += b;
            s += WideToUtf8(it.path);
        }
        snprintf(b, sizeof b, "#%.2f", Dur());
        return s + b + const_cast<AvEditor*>(this)->SpeechSig();
    }

    std::string BleepGraph() const {
        auto clean = av::detail::CleanFilter(ed_, ed_.multi ? 48000 : src_.srate, true), bleeps = av::detail::BleepFilter(ed_, nullptr, true);
        return WideToUtf8(clean + (clean.empty() || bleeps.empty() ? L"" : L",") + bleeps);
    }
    std::string StemGraph() const {
        // Sequence mode: the EDL always has sound (proxies carry silence), so the stem is the second audio track.
        bool has = ed_.multi ? true : src_.hasAudio && !IsSeq();
        bool mainA = has && !ed_.mute && (!ed_.multi || AnyAudio());
        if (!mainA) return has ? "[aid2]anull[ao]" : "[aid1]anull[ao]";
        std::string v = ed_.volumeDb != 0 ? "volume=" + WideToUtf8(Fmt(ed_.volumeDb, 2)) + "dB" : "anull";
        if (std::string clips = MainGainFilter(); !clips.empty()) v += "," + clips;
        // Only the main programme is censored, just like the export.
        if (auto bl = BleepGraph(); !bl.empty()) v = bl + "," + v;
        return "[aid1]" + v + "[m];[m][aid2]amix=inputs=2:duration=longest:normalize=0[ao]";
    }

    void ScheduleStem() {
        std::string sig = StemSignature();
        if (sig == stemWanted_) return;
        stemWanted_ = sig;
        stemStop_->store(true);
        if (!Hwnd()) return;
        StemTimers()[Hwnd()] = this;
        SetTimer(Hwnd(), kStemTimer, 350, &AvEditor::StemTimerProc);
    }

    static void CALLBACK StemTimerProc(HWND h, UINT, UINT_PTR, DWORD) {
        auto it = StemTimers().find(h);
        if (it != StemTimers().end()) it->second->RunStem();
    }

    void RunStem() {
        KillTimer(Hwnd(), kStemTimer);
        if (closed_ || !probed_) return;
        if (stemWanted_ == stemSig_) return;
        if (stemWanted_.empty()) {
            stemSig_.clear();
            if (stemActive_) { stemActive_ = false; stemFile_.clear(); lastGraph_.clear(); player_.SetLavfi(""); LoadPlayer(CurTime()); ApplyPreview(); }
            return;
        }
        stemStop_ = std::make_shared<std::atomic<bool>>(false);
        auto stop = stemStop_;
        auto bs = bgStop_;
        Edits e = Playable();
        double d = Dur();
        std::wstring file = TempDir() + Format(L"\\stem-%lu-%d.flac", GetCurrentProcessId(), ++stemSeq_);
        std::string sig = stemWanted_;
        auto speech = SpeechCurve();
        threads_.emplace_back([this, e, d, file, sig, stop, bs, speech] {
            double t0 = NowMs();
            std::wstring gain;
            if (speech) {   // the stem is on the timeline axis itself: no cuts to map
                Edits ax = e;
                ax.multi = true;
                gain = file + L".duck.wav";
                if (!WriteDuckWav(ax, *speech, d, gain)) gain.clear();
            }
            bool ok = RenderAudioStem(e, d, file, [stop, bs] { return stop->load() || bs->load(); }, gain);
            if (!gain.empty()) DeleteFileW(gain.c_str());
            if (stop->load() || bs->load()) { DeleteFileW(file.c_str()); return; }
            Log(L"edit.av: preview audio mix %s in %.0f ms", ok ? L"ready" : L"FAILED", NowMs() - t0);
            Post([this, ok, file, sig] { if (!closed_) StemReady(ok, file, sig); });
        });
    }

    void StemReady(bool ok, const std::wstring& file, const std::string& sig) {
        if (sig != stemWanted_ || !ok) { DeleteFileW(file.c_str()); if (!ok && sig == stemWanted_) Note(L"Couldn't prepare the preview sound", true); return; }
        std::wstring old = stemFile_;
        stemFile_ = file;
        stemSig_ = sig;
        stemActive_ = true;
        lastGraph_.clear();   // the graph is set once the file with the extra track has loaded (OnPlayerChange)
        LoadPlayer(CurTime());
        ApplyPreview();
        if (!old.empty()) DeleteFileW(old.c_str());
    }

    // The option that hands the stem to mpv (appended to every load while a stem is active).
    std::string StemOpt() const {
        if (!stemActive_ || stemFile_.empty()) return {};
        std::string p = WideToUtf8(stemFile_);
        return ",audio-files=%" + std::to_string(p.size()) + "%" + p;
    }

    void StopTracks() {
        if (probing_) probing_->store(true);
        stemStop_->store(true);
        feeder_.Shutdown();
        ovBmp_.clear();
        if (Hwnd()) { KillTimer(Hwnd(), kStemTimer); StemTimers().erase(Hwnd()); }
    }

    // ================================================================================== test commands
    std::wstring TracksTestCommand(const std::wstring& cmd, const std::wstring& arg, const std::function<double(size_t)>& num) {
        auto word = [&](size_t i) {
            std::vector<std::wstring> w;
            size_t p = 0;
            while (p < arg.size()) {
                while (p < arg.size() && arg[p] == L' ') ++p;
                if (p >= arg.size()) break;
                size_t e = arg.find(L' ', p);
                if (e == std::wstring::npos) e = arg.size();
                w.push_back(arg.substr(p, e - p));
                p = e;
            }
            return i < w.size() ? w[i] : std::wstring();
        };
        if (cmd == L"addtrack") { bool a = word(0) == L"audio"; return AddTrack(a) ? L"added " + ed_.tr.tracks.back().name : L"FAIL addtrack"; }
        if (cmd == L"deltrack") { int i = TrackByName(word(0)); if (i < 0) return L"FAIL no track"; DeleteTrack(i); return L"deleted track"; }
        if (cmd == L"trackoff") { int i = TrackByName(word(0)); if (i < 0) return L"FAIL no track"; if (ed_.tr.tracks[i].off != (word(1) == L"1")) ToggleTrack(i); return L"ok"; }
        if (cmd == L"tracklevel") {
            int i = TrackByName(word(0));
            if (i < 0) return L"FAIL no track";
            float v = (float)wcstod(word(1).c_str(), nullptr);
            Change(L"Track level", [i, v](Edits& e) { e.tr.tracks[i].level = v; });
            return L"ok";
        }
        if (cmd == L"additem") {   // additem <track name> <start> <path...>
            int i = TrackByName(word(0));
            if (i < 0) return L"FAIL no track " + word(0);
            double at = wcstod(word(1).c_str(), nullptr);
            size_t p0 = arg.find_first_not_of(L' ');
            p0 = arg.find(L' ', p0);                         // after the track name
            p0 = arg.find_first_not_of(L' ', p0);
            p0 = arg.find(L' ', p0);                         // after the start
            p0 = arg.find_first_not_of(L' ', p0);
            std::wstring path = p0 == std::wstring::npos ? L"" : arg.substr(p0);
            TrackItem it;
            std::wstring err;
            if (!ProbeItem(path, it, err, [] { return false; })) return L"FAIL probe " + err;
            AddProbed({it}, i, ed_.tr.tracks[i].audio, at);
            if (ed_.tr.items.empty()) return L"FAIL not added";
            TrackItem& n = ed_.tr.items.back();
            return Format(L"item %d on %s start %.3f dur %.3f kind %d", n.id, ed_.tr.tracks[n.track].name.c_str(), n.start, n.dur, (int)n.kind);
        }
        if (cmd == L"layer_audio") { AddLayerAudio(); return Format(L"items %zu", ed_.tr.items.size()); }
        if (cmd == L"selitem") { selId_ = (int)num(0); selClip_ = 0; selSeg_ = -1; if (selId_) SetTool(kTracks); RebuildPanel(); Invalidate(); return Format(L"selected %d", selId_); }
        if (cmd == L"moveitem") {   // moveitem <id> <start> [track name]
            int id = (int)num(0);
            double st = num(1);
            int tr = word(2).empty() ? -1 : TrackByName(word(2));
            if (ItemIndex(id) < 0) return L"FAIL no item";
            Change(L"Move clip", [id, st, tr](Edits& e) { for (auto& it : e.tr.items) if (it.id == id) { if (tr >= 0 && (e.tr.tracks[tr].locked || !e.tr.tracks[tr].Accepts(it.kind))) return; it.start = st; if (tr >= 0) it.track = tr; } });
            return L"moved";
        }
        if (cmd == L"trimitem") {   // trimitem <id> <start> <dur> [in]
            int id = (int)num(0);
            double st = num(1), du = num(2), in = num(3);
            if (ItemIndex(id) < 0) return L"FAIL no item";
            Change(L"Trim clip", [id, st, du, in](Edits& e) { for (auto& it : e.tr.items) if (it.id == id) { it.start = st; it.dur = du; if (in == in) it.in = in; } });
            return L"trimmed";
        }
        if (cmd == L"splititem") { selId_ = (int)num(0); SeekTo(num(1), true); pendingT_ = num(1); lastTime_ = num(1); SplitItem(); return Format(L"items %zu", ed_.tr.items.size()); }
        if (cmd == L"delitem") { selId_ = (int)num(0); DeleteItem(); return Format(L"items %zu", ed_.tr.items.size()); }
        if (cmd == L"item_transform") {
            int id = int(num(0));
            for (int i = 0; i <= 7; ++i) if (!std::isfinite(num(i))) return L"FAIL transform arguments";
            for (auto& item : ed_.tr.items) if (item.id == id && item.Visual() && !item.IsText() &&
                TrackOf(item) && !TrackOf(item)->locked) {
                selId_ = id;
                LayerTransform a{int(num(1)), int(num(2)), int(num(3)), int(num(4)), int(num(5)), num(6) != 0, num(7) != 0};
                EditItem(L"Transform layer", [a](TrackItem& i) { i.transform = a; });
                return L"transformed";
            }
            return L"FAIL no editable layer";
        }
        if (cmd == L"itemmode") {   // itemmode <id> <0|1|2> [px py pw]
            int id = (int)num(0), m = (int)num(1);
            double px = num(2), py = num(3), pw = num(4);
            Change(L"Clip layout", [=](Edits& e) { for (auto& it : e.tr.items) if (it.id == id) { it.mode = m; if (px == px) { it.px = (float)px; it.py = (float)py; it.pw = (float)pw; } } });
            return L"ok";
        }
        if (cmd == L"itemprop") {   // itemprop <id> <opacity|vol|fadein|fadeout> <v>
            int id = (int)num(0);
            std::wstring k = word(1);
            double v = wcstod(word(2).c_str(), nullptr);
            Change(L"Clip " + k, [=](Edits& e) {
                for (auto& it : e.tr.items) if (it.id == id) {
                    if (k == L"opacity") it.opacity = (float)v; else if (k == L"vol") it.volDb = v; else if (k == L"fadein") it.fadeIn = v; else if (k == L"fadeout") it.fadeOut = v;
                }
            });
            return L"ok";
        }
        if (cmd == L"begin_move") {   // leave a real item drag live for Esc / undo
            int i = ItemIndex((int)num(0));
            if (i < 0) return L"FAIL no item";
            const auto r = ItemRect(ed_.tr.items[i]);
            D2D1_POINT_2F at{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
            if (!ItemMouseDown(at, false) || drag_ != Drag::ItemMove) return L"FAIL no drag";
            at.x += TimeToX(1) - TimeToX(0);
            ItemDrag(at);
            return L"moving item";
        }
        if (cmd == L"itempos") {   // itempos <id>: u of start / end and v of the row, as fractions of the timeline
            int i = ItemIndex((int)num(0));
            if (i < 0) return L"FAIL no item";
            D2D1_RECT_F r = ItemRect(ed_.tr.items[i]);
            float W = tl_.right - tl_.left, H = tl_.bottom - tl_.top;
            return Format(L"%.4f %.4f %.4f", (r.left - tl_.left) / W, (r.right - tl_.left) / W, ((r.top + r.bottom) / 2 - tl_.top) / H);
        }
        if (cmd == L"area") { testTl_ = word(0) == L"timeline"; return testTl_ ? L"area timeline" : L"area preview"; }
        if (cmd == L"stem") return Format(L"stem active=%d wanted=%d built=%d file=%s", stemActive_, !stemWanted_.empty(), !stemSig_.empty(), stemFile_.c_str());
        return {};
    }
