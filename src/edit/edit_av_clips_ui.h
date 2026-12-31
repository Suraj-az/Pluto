// Pluto - Quick Edit video & audio editor: several clips on one timeline (sequence mode), the UI half.
// NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor` (members only), like edit_av_tracks_ui.h.
// Model + export: edit_av.h ("Time model"), edit_av_seq.cpp.
//
// How it works
//   - Sources: srcs_[0] is the opened file; added files are appended (deduplicated by path, never removed while the window
//     is open, so undo / redo can always point back at them). Per source: probe, filmstrip, waveform, keyframes - on
//     worker threads (media_). Added sources share the thumbnail budget. The least recently drawn
//     source gives its thumbnails back first (they are extracted again when it scrolls into view).
//   - The first add / insert / duplicate / reorder switches the edit to sequence mode (EnterSequence): the kept segments
//     become clips one after another and extra track items move from the source axis to the sequence axis.
//   - Preview: mpv plays an edl:// of the clips (BuildEdl). Pictures and image sequences get a small proxy video (with
//     silent sound, so the EDL's audio never has holes) rendered once on a worker; until it exists the clip is black.
//     Transitions are hard cuts in the live preview; "Preview transition" renders the joint to a temp file and plays it.
//   - Drag and drop from Explorer: our own IDropTarget shows the insertion line on V1 while dragging.

    // ================================================================================== state
    struct SrcMedia {
        std::shared_ptr<Shared> sh = std::make_shared<Shared>();
        std::vector<ComPtr<ID2D1Bitmap1>> bmp;
        uint64_t revUp = ~0ull;
        double lastUse = 0;
        bool started = false, evicted = false, missing = false;
        std::wstring proxy;                 // pictures / image sequences: the preview video
        double proxyLen = 0;
        bool proxyBusy = false;
    };
    std::vector<SrcMedia> media_;           // parallel to srcs_ (entry 0 unused: source 0 keeps sh_ / thumbBmp_)
    int selClip_ = 0;                       // selected clip (Clip::id), sequence mode
    int selJoint_ = -1;                     // selected joint = index of the clip after it
    bool snapOn_ = true;
    std::string loadedUrl_;                 // what the player has loaded
    std::wstring transPreview_;             // a rendered transition preview being played ("" = the timeline)
    double transReturn_ = 0;
    bool fitView_ = true;                   // the view shows everything: keep it that way when the sequence grows
    std::map<int, WaveCache> clipWave_;     // by clip id
    ComPtr<ID2D1Effect> blur_;
    // drag
    int dragClip_ = 0;                      // Clip::id being moved / trimmed
    int insertAt_ = -1;                     // reorder: index the dragged clip lands at
    bool dragMoved_ = false, rollTrim_ = false;
    float dragGrabX_ = 0;
    int dropInsert_ = -1;                   // drop from Explorer: index on V1, -1 = not over V1
    struct DropTgt;
    DropTgt* dropTgt_ = nullptr;
    bool dropRegistered_ = false;
    ui::Button plusB_;
    int proxySeq_ = 0;
    bool testAlt_ = false;
    double dragPlayhead_ = 0;
    // Trim points land on the source's frames (pictures: on the sequence's frames).
    double SnapSrcFrame(const Source& s, double t) const { double f = s.Endless() ? SeqFps(ed_) : SrcFps(s); return f > 0 ? std::round(t * f) / f : t; }
    size_t ThumbBudget() const { return (tightMemory_ ? 4ull : 16ull) << 20; }

    // ================================================================================== helpers
    bool Multi() const { return ed_.multi; }
    double ClipStartT(size_t i) const { return ed_.ClipStart(i); }
    const Clip* SelClip() const { int i = ed_.ClipIndex(selClip_); return i >= 0 ? &ed_.clips[i] : nullptr; }
    std::shared_ptr<Shared> SharedOf(int src) const {
        if (src <= 0) return sh_;
        return src < (int)media_.size() ? media_[src].sh : nullptr;
    }
    av::Keyframes SourceKeyframes(int i) const {
        auto sh = SharedOf(i);
        if (!sh) return {};
        std::lock_guard<std::mutex> l(sh->mx);
        return sh->kf;
    }
    std::wstring SeqFormatText() const {
        int w, h; double f;
        SequenceFormat(srcs_, ed_, w, h, f);
        return Format(L"%d × %d · ", w, h) + Fmt(f, std::fabs(f - std::round(f)) < 0.01 ? 0 : 3) + L" fps";
    }
    // Width of the "+" tile (and the room the fitted view keeps for it), in DIPs.
    static constexpr float kPlusW = 40.f;
    double ViewMax() const {
        double d = Dur();
        if (!Multi()) return d;
        float W = std::max(80.f, ruler_.right - ruler_.left);
        return d * W / std::max(40.f, W - kPlusW - 10);
    }
    int SourceIndexOf(const std::wstring& path) const {
        for (size_t i = 0; i < srcs_.size(); ++i) if (_wcsicmp(srcs_[i].path.c_str(), path.c_str()) == 0) return (int)i;
        return -1;
    }
    double SrcFps(const Source& s) const { return s.seq ? (s.fps > 0 ? s.fps : s.seqFps) : s.fps > 0 ? s.fps : SeqFps(ed_); }

    // Source time (single-file mode) -> sequence time, for keeping the playhead when the mode changes.
    double SourceToSeq(const Edits& e, double t) const {
        double s = 0;
        for (auto& c : e.clips) {
            if (t < c.in) return s;
            if (t < c.out) return s + (t - c.in);
            s += c.out - c.in;
        }
        return s;
    }

    // Single-file -> sequence mode. Items on the source axis become items on the sequence axis (split where a cut ran
    // through them, like the export always did).
    void EnterSequence(Edits& e) {
        if (e.multi) return;
        std::vector<TrackItem> items;
        // Preserve material beyond the actual source EOF. The trimmed-out part
        // of the source still follows the original single-file cut semantics.
        Edits axis;
        axis.clips = e.clips;
        double eof = SrcDur(), beyond = eof;
        for (const auto& item : e.tr.items) beyond = std::max(beyond, item.End());
        if (beyond > eof && eof > 0) axis.AddClip(0, eof, beyond);
        for (size_t i = 0; i < e.tr.items.size(); ++i) {
            const TrackItem& it = e.tr.items[i];
            bool first = true;
            for (const Piece& p : ItemPieces(axis, it, (int)i)) {
                // a split without a cut (touching segments): the item goes on in one piece
                if (!first && std::fabs(items.back().End() - p.out) < 1e-6 &&
                    (it.kind == ItemKind::Image || it.IsText() || std::fabs(items.back().in + items.back().dur - p.in) < 1e-6)) {
                    items.back().dur += p.dur;
                    if (p.cutOut < 1e-6) items.back().fadeOut = it.fadeOut;
                    continue;
                }
                TrackItem n = it;
                if (!first) n.id = e.tr.nextId++;
                n.start = p.out; n.dur = p.dur; n.in = it.kind == ItemKind::Image ? it.in : p.in;
                if (p.cutIn > 1e-6) n.fadeIn = 0;
                if (p.cutOut > 1e-6) n.fadeOut = 0;
                items.push_back(n);
                first = false;
            }
        }
        e.tr.items = items;
        for (auto& m : e.markers) m = SourceToSeq(e, m);   // markers move with the material (one in a cut lands on the joint)
        for (auto& bl : e.bleeps) { bl.a = SourceToSeq(e, bl.a); bl.b = SourceToSeq(e, bl.b); }
        e.multi = true;
    }

    // ================================================================================== source media (workers)
    void EnsureMedia() { if (media_.size() < srcs_.size()) media_.resize(srcs_.size()); }

    // Filmstrip + waveform + keyframes of an added source, on worker threads.
    void StartSourceMedia(int i) {
        EnsureMedia();
        if (i <= 0 || i >= (int)srcs_.size()) return;
        SrcMedia& m = media_[i];
        if ((m.started && !m.evicted) || m.missing) return;
        bool refill = m.evicted;
        m.started = true; m.evicted = false;
        Source s = srcs_[i];
        auto sh = m.sh;
        auto stop = bgStop_;
        auto running = bgRunning_;
        auto cancelled = [stop] { return stop->load(); };
        if (s.hasVideo) {
            int n = s.image ? 1 : std::clamp((int)std::ceil(s.duration * 2), 6, 30);
            if (s.seq) n = std::min<int>(n, (int)s.seqFiles.size());
            int th = tightMemory_ ? 32 : 48;
            double aspect = s.height > 0 ? double(s.width) / s.height : 16.0 / 9;
            int tw = std::clamp(int(std::lround(th * aspect / 2)) * 2, 16, 192);
            // Limit even an all-visible contact sheet. Include D2D uploads in the estimate.
            n = std::min(n, std::max(1, int(ThumbBudget() / kMaxSources / (size_t(tw) * th * 8))));
            { std::lock_guard<std::mutex> l(sh->mx); sh->n = n; sh->tw = tw; sh->th = th; sh->thumbs.assign(n, {}); ++sh->thumbRev; }
            ++*running;
            QueueMediaWork([this, s, n, tw, th, sh, cancelled, running] {
                auto got = [&](int k, std::vector<uint8_t>&& px) {
                    { std::lock_guard<std::mutex> l(sh->mx); if (k >= 0 && k < (int)sh->thumbs.size()) sh->thumbs[k] = std::move(px); ++sh->thumbRev; }
                    Invalidate();
                };
                if (s.image) {
                    std::vector<uint8_t> f;
                    size_t bytes = size_t(tw) * th * 4;
                    RunProcess(FfmpegExe(), {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-i", s.path, L"-frames:v", L"1",
                                             L"-vf", Format(L"scale=%d:%d:flags=bilinear", tw, th), L"-f", L"rawvideo", L"-pix_fmt", L"bgra", L"pipe:1"},
                               [&](const char* d, size_t len) { f.insert(f.end(), d, d + len); return f.size() < bytes; }, cancelled);
                    if (f.size() >= bytes) { f.resize(bytes); got(0, std::move(f)); }
                } else ExtractThumbs(s, n, tw, th, got, cancelled);
                --*running;
            });
        }
        if (refill) return;
        ++*running;
        QueueMediaWork([this, s, sh, cancelled, running, stop] {
            if (s.hasAudio && !s.seq) {
                int rate = s.duration <= 1200 ? 8000 : 2000, per = rate / 100, inBucket = 0;
                float cur = 0;
                std::vector<float> local;
                ExtractWave(s, rate, [&](const int16_t* p, size_t n) {
                    for (size_t k = 0; k < n; ++k) {
                        float v = std::abs(p[k]) / 32768.f;
                        if (v > cur) cur = v;
                        if (++inBucket == per) { local.push_back(cur); cur = 0; inBucket = 0; }
                    }
                }, cancelled);
                { std::lock_guard<std::mutex> l(sh->mx); sh->peaks = std::move(local); sh->bucketSec = 0.01; sh->waveDone = true; ++sh->waveRev; }
                Invalidate();
                if (!stop->load()) Post([this] { if (!closed_) ScheduleStem(); });   // ducking follows the new waveform
            }
            if (s.hasVideo && !s.intraOnly && !s.seq && !s.image && !stop->load()) {
                av::Keyframes kf;
                ProbeKeyframes(s, kf, cancelled);
                if (!stop->load()) { std::lock_guard<std::mutex> l(sh->mx); sh->kf = kf; sh->kfDone = true; }
                if (!stop->load()) Post([this] { if (!closed_) RebuildPanel(); });
            }
            --*running;
        });
    }

    // Upload the thumbnails of a source as D2D bitmaps; LRU eviction above the budget.
    std::vector<ComPtr<ID2D1Bitmap1>>* ThumbsOf(ID2D1DeviceContext* dc, int src, int& tw, int& th, int& n) {
        if (src <= 0) {
            std::lock_guard<std::mutex> l(sh_->mx);
            tw = sh_->tw; th = sh_->th; n = sh_->n;
            return &thumbBmp_;
        }
        EnsureMedia();
        if (src >= (int)media_.size()) return nullptr;
        SrcMedia& m = media_[src];
        m.lastUse = NowMs();
        if (m.evicted) StartSourceMedia(src);
        auto sh = m.sh;
        std::lock_guard<std::mutex> l(sh->mx);
        tw = sh->tw; th = sh->th; n = sh->n;
        if (sh->thumbRev != m.revUp) {
            m.revUp = sh->thumbRev;
            if (m.bmp.size() != sh->thumbs.size()) m.bmp.assign(sh->thumbs.size(), nullptr);
            auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            for (size_t k = 0; k < sh->thumbs.size(); ++k)
                if (!m.bmp[k] && !sh->thumbs[k].empty())
                    dc->CreateBitmap({(UINT32)sh->tw, (UINT32)sh->th}, sh->thumbs[k].data(), (UINT32)sh->tw * 4, props, &m.bmp[k]);
        }
        return &m.bmp;
    }

    void TrimThumbMemory() {
        size_t total = 0;
        for (size_t i = 1; i < media_.size(); ++i) {
            std::lock_guard<std::mutex> l(media_[i].sh->mx);
            for (auto& t : media_[i].sh->thumbs) total += t.size();
        }
        double now = NowMs();
        while (total * 2 > ThumbBudget()) {
            int oldest = -1;
            for (size_t i = 1; i < media_.size(); ++i)
                if (!media_[i].evicted && media_[i].started && now - media_[i].lastUse > 500 && (oldest < 0 || media_[i].lastUse < media_[oldest].lastUse)) oldest = (int)i;
            if (oldest < 0) break;
            SrcMedia& m = media_[oldest];
            std::lock_guard<std::mutex> l(m.sh->mx);
            for (auto& t : m.sh->thumbs) { total -= t.size(); t.clear(); t.shrink_to_fit(); }
            ++m.sh->thumbRev;
            m.bmp.clear();
            m.revUp = ~0ull;
            m.evicted = true;
            Log(L"edit.av: thumbnails of source %d released (budget)", oldest);
        }
    }

    // ---- preview proxies for pictures and image sequences
    double ProxyNeed(int src) const {
        double need = 0;
        for (auto& c : ed_.clips) if (c.src == src) need = std::max(need, c.out);
        return need;
    }
    bool NeedsProxy(const Source& s) const { return s.image || s.seq; }

    std::wstring clockPath_;
    bool clockReady_ = false, clockBusy_ = false;
    bool NeedsClock() const {
        return ed_.multi && (ed_.SeqLen() > ed_.MainEnd() + 1e-6 || AnyGoneClip() ||
            std::any_of(ed_.clips.begin(), ed_.clips.end(), [](const Clip& c) { return c.gap; }));
    }
    void StartClock() {
        if (clockReady_ || clockBusy_) return;
        clockBusy_ = true;
        clockPath_ = TempDir() + Format(L"\\clock-%lu-%llu.mp4", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
        threads_.emplace_back([this, stop = bgStop_, file = clockPath_] {
            // A 32x18 clock made some H.264 drivers fail hardware setup at every gap.
            // Stay above their minimum dimensions while keeping this 16:9 clip small.
            std::vector<std::wstring> args{L"-nostdin", L"-v", L"error", L"-f", L"lavfi", L"-i", L"color=black:s=128x72:r=30",
                L"-f", L"lavfi", L"-i", L"anullsrc=r=48000:cl=stereo", L"-t", L"61", L"-threads", L"1",
                L"-c:v", L"libx264", L"-preset", L"ultrafast", L"-g", L"30", L"-c:a", L"aac", L"-b:a", L"32k", file};
            auto r = RunProcess(FfmpegExe(), args, nullptr, [stop] { return stop->load(); }, true);
            if (stop->load()) { DeleteFileW(file.c_str()); return; }
            Post([this, ok = r.Ok()] {
                clockBusy_ = false;
                if (closed_) return;
                clockReady_ = ok;
                if (!ok) { Note(L"Cannot preview empty time. Check FFmpeg.", true); return; }
                if (NeedsClock()) SyncPlayer();
            });
        });
    }

    void UpdateProxies() {
        if (!Multi()) return;
        if (NeedsClock()) StartClock();
        EnsureMedia();
        for (size_t i = 0; i < srcs_.size(); ++i) {
            const Source& s = srcs_[i];
            if (!NeedsProxy(s) || media_[i].proxyBusy || media_[i].missing) continue;
            bool used = false;
            for (auto& c : ed_.clips) if (c.src == (int)i) used = true;
            if (!used) continue;
            double need = ProxyNeed((int)i);
            if (!media_[i].proxy.empty() && media_[i].proxyLen >= need - 1e-3) continue;
            StartProxy((int)i, s.image ? std::max(30.0, std::ceil((need + 1) / 30) * 30) : s.duration);
        }
    }

    void StartProxy(int i, double len) {
        SrcMedia& m = media_[i];
        m.proxyBusy = true;
        Source s = srcs_[i];
        if (i == 0 && s.seq) s.fps = Fps();
        std::wstring out = TempDir() + Format(L"\\proxy-%lu-%d.mp4", GetCurrentProcessId(), ++proxySeq_);
        std::wstring lp = out + L".txt";
        auto stop = bgStop_;
        auto running = bgRunning_;
        ++*running;
        QueueMediaWork([this, s, i, len, out, lp, stop, running] {
            double t0 = NowMs();
            int w = std::max(2, s.width), h = std::max(2, s.height);
            double k = std::min(1.0, 640.0 / std::max(w, h));
            int pw = std::max(2, int(w * k) / 2 * 2), ph = std::max(2, int(h * k) / 2 * 2);
            std::vector<std::wstring> a = {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y"};
            double fps = 10;
            if (s.image) { for (auto* x : {L"-loop", L"1", L"-framerate", L"10", L"-t"}) a.push_back(x); a.push_back(Fmt(len, 3)); a.push_back(L"-i"); a.push_back(s.path); }
            else {
                fps = s.fps > 0 ? s.fps : s.seqFps;
                std::string list;
                detail::SourceInput(s, 0, 0, a, list, lp, fps);
                if (!list.empty()) detail::WriteTextFile(lp, list);
            }
            for (auto* x : {L"-f", L"lavfi", L"-i", L"anullsrc=r=48000:cl=stereo"}) a.push_back(x);
            a.push_back(L"-vf"); a.push_back(Format(L"scale=%d:%d:flags=bilinear,format=yuv420p", pw, ph));
            for (auto* x : {L"-map", L"0:v:0", L"-map", L"1:a:0", L"-c:v", L"libx264", L"-preset", L"ultrafast", L"-tune", L"stillimage", L"-g"}) a.push_back(x);
            a.push_back(std::to_wstring((int)std::max(1.0, fps)));
            for (auto* x : {L"-c:a", L"aac", L"-b:a", L"32k", L"-shortest", L"-t"}) a.push_back(x);
            a.push_back(Fmt(s.image ? len : s.duration, 3));
            a.push_back(L"-f"); a.push_back(L"mp4"); a.push_back(out);
            ProcResult r = RunProcess(FfmpegExe(), a, nullptr, [stop] { return stop->load(); });
            DeleteFileW(lp.c_str());
            bool ok = r.Ok();
            if (!ok) { DeleteFileW(out.c_str()); if (!r.cancelled) Log(L"edit.av: proxy failed: %s", ReadableError(r.errTail).c_str()); }
            else Log(L"edit.av: proxy for source %d (%.0f s) in %.0f ms", i, len, NowMs() - t0);
            if (!stop->load()) Post([this, i, ok, out, len] {
                if (closed_) { DeleteFileW(out.c_str()); return; }
                EnsureMedia();
                SrcMedia& m = media_[i];
                m.proxyBusy = false;
                if (!ok) return;
                if (!m.proxy.empty()) DeleteFileW(m.proxy.c_str());
                m.proxy = out;
                m.proxyLen = len;
                SyncPlayer();
                UpdateProxies();
            });
            else DeleteFileW(out.c_str());
            --*running;
        }, true);
    }

    std::wstring PreviewPath(int src) const {
        if (src < 0) return clockReady_ ? clockPath_ : std::wstring();
        const Source& s = Src(src);
        if (src >= 0 && src < (int)media_.size() && NeedsProxy(s)) return media_[src].proxy;
        if (NeedsProxy(s)) return {};
        if (auto light = LightOf(src); !light.empty()) return light;
        return s.path;
    }

    // ================================================================================== player
    // (Re)load what the player should show when it changed (sequence edits, mode switch).
    void SyncPlayer() {
        if (!transPreview_.empty() || (NeedsClock() && !clockReady_)) return;
        // A picture / image sequence whose preview video is still being made: keep what plays until it is there
        // (StartProxy's completion calls back here).
        if (ed_.multi)
            for (auto& c : ed_.clips)
                if (!c.gap && !GoneClip(c) && NeedsProxy(Src(c.src)) && (c.src >= (int)media_.size() || media_[c.src].proxy.empty() || media_[c.src].proxyLen < c.out - 1e-3)) return;
        std::string url = Url();
        if (url == loadedUrl_) return;
        double t = std::clamp(CurTime(), 0.0, std::max(0.0, Dur() - FrameDur()));
        LoadPlayer(t);
    }

    void LoadPlayer(double t) {
        if (NeedsClock() && !clockReady_) return;
        std::string url = Url();
        if (url.empty()) return;
        seekQueued_ = seekInFlight_ = false;
        loadedUrl_ = url;
        if (!lastGraph_.empty()) { player_.SetLavfi(""); lastGraph_.clear(); }
        player_.Load(url, LoadOpts(PlayerTime(t)));
        pendingT_ = t;
        ReleasePending();
        lastTime_ = t;
    }

    // ================================================================================== adding clips
    bool PickClipFiles(std::vector<std::wstring>& out) {
        if (TestMode()) return false;
        ComPtr<IFileOpenDialog> fd;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return false;
        FILEOPENDIALOGOPTIONS o = 0;
        fd->GetOptions(&o);
        fd->SetOptions(o | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        fd->SetTitle(IsAudioFile() ? L"Add sound clips" : L"Add media");
        COMDLG_FILTERSPEC fs[2] = {
            {IsAudioFile() ? L"Audio" : L"Videos, pictures and sound",
             IsAudioFile() ? L"*.mp3;*.wav;*.flac;*.ogg;*.opus;*.m4a;*.aac;*.aiff;*.aif;*.wma"
                           : L"*.mp4;*.m4v;*.mov;*.mkv;*.webm;*.avi;*.wmv;*.mts;*.m2ts;*.ts;*.mpg;*.gif;*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.tif;*.tiff;"
                             L"*.gseq;*.mp3;*.wav;*.flac;*.m4a;*.aac;*.ogg;*.opus"},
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
        std::sort(out.begin(), out.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
        return !out.empty();
    }

    void AskAddClips(bool atPlayhead) {
        if (auto why = Unavailable(Intent::Add)) { Note(why); return; }
        if (!TracksUsable()) return;
        std::vector<std::wstring> files;
        if (TestMode()) { Note(L"(test) use x:add_clip <path> / x:insert_clip <path>"); return; }
        if (PickClipFiles(files)) AddClipFiles(files, atPlayhead ? -2 : -1);
    }

    struct Probed { std::wstring path; Source s; bool ok = false; std::wstring err; };

    static bool ProbeClipFile(const std::wstring& path, Source& s, std::wstring& err, const std::function<bool()>& cancelled) {
        s = Source{};
        s.path = path;
        s.ext = ExtOf(path);
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) { err = L"not found"; return false; }
        return ProbeSource(s, err, cancelled);
    }

    // where: index on V1 (-1 = after the last clip, -2 = at the playhead, splitting the clip there). Probes on a worker.
    int testInsertMode_ = 0;
    void AddClipFiles(std::vector<std::wstring> files, int where, double at = -1, double padUntil = -1, int inside = -1) {
        if (!StartImport(files.size())) return;
        auto stop = probing_;
        threads_.emplace_back([this, files, where, stop, rev = revision_, time = at >= 0 ? at : CurTime(), padUntil, inside] {
            std::vector<Probed> found;
            for (auto& f : files) {
                if (stop->load()) break;
                Probed p;
                p.path = f;
                int existing = -1;
                // A file that is already a source needs no second probe (UI-owned data: copy under Post below).
                p.ok = ProbeClipFile(f, p.s, p.err, [stop] { return stop->load(); });
                (void)existing;
                found.push_back(std::move(p));
            }
            Post([this, found = std::move(found), where, rev, time, padUntil, inside] {
                if (!FinishImport(rev)) return;
                std::wstring failed;
                size_t good = 0;
                for (auto& p : found) {
                    if (p.ok) ++good;
                    else failed += (failed.empty() ? L"" : L", ") + NameOf(p.path);
                }
                if (!failed.empty() && (!good || !ConfirmPartial(failed, good))) {
                    Note(L"Nothing added. Could not read " + failed, true); return;
                }
                if (revision_ != rev) return;
                int dest = where, replace = -1;
                if (inside >= 0 && inside < (int)ed_.clips.size()) {
                    double len = 0;
                    for (auto& p : found) if (p.ok && (IsAudioFile() || p.s.hasVideo)) len += p.s.image ? 5.0 : p.s.duration;
                    if (len > 0) {
                        int choice = testInsertMode_;
                        if (!TestMode()) {
                            Menu m;
                            const auto& clip = ed_.clips[inside];
                            m.Add(1, L"Insert at " + TimeText(time) + L" · shift later clips by " + TimeText(len));
                            m.Add(2, L"Insert at the nearest cut");
                            m.Add(3, L"Replace " + (clip.gap ? std::wstring(L"gap") : NameOf(Src(clip.src).path)) +
                                     L" · " + TimeText(clip.Len()) + L" → " + TimeText(len));
                            m.Add(4, L"Cancel");
                            POINT pos{}; GetCursorPos(&pos);
                            choice = m.Show(Hwnd(), pos);
                            if (choice < 1 || choice > 3 || revision_ != rev || JobRunning() || drag_ != Drag::None) return;
                        }
                        if (choice == 1) dest = -2;
                        if (choice == 3) replace = inside;
                    }
                }
                InsertProbed(found, dest, time, padUntil, replace);
            });
        });
    }

    int AddSource(const Source& s) {
        int i = SourceIndexOf(s.path);
        if (i >= 0) return i;
        if (srcs_.size() >= kMaxSources) return -1;
        srcs_.push_back(s);
        EnsureMedia();
        StartSourceMedia((int)srcs_.size() - 1);
        return (int)srcs_.size() - 1;
    }

    // UI thread: put probed files on the timeline (one undo step). Sound-only files on a video timeline become A-track items.
    bool InsertProbed(const std::vector<Probed>& found, int where, double time = -1, double padUntil = -1, int replace = -1) {
        if (time < 0) time = CurTime();
        std::vector<int> srcIdx;
        std::vector<TrackItem> sounds;
        for (auto& p : found) {
            if (!p.ok) { Note(L"Can't use " + NameOf(p.path) + (p.err.empty() ? L"" : L": " + p.err), true); continue; }
            if (IsAudioFile()) {
                if (!p.s.hasAudio) { Note(NameOf(p.path) + L" has no sound", true); continue; }
                if (p.s.hasVideo && !p.s.image) { Note(L"Only sound can be added to an audio file - " + NameOf(p.path) + L" is a video", true); continue; }
            } else if (!p.s.hasVideo) {
                TrackItem it;
                std::wstring e;
                it.path = p.path; it.kind = ItemKind::Audio; it.fileDur = p.s.duration; it.dur = std::max(0.1, p.s.duration); it.srcAudio = true;
                sounds.push_back(it);
                continue;
            }
            if ((int)(ed_.clips.size() + srcIdx.size()) - (replace >= 0) >= kMaxClips) { Note(Format(L"A timeline holds up to %d clips", kMaxClips), true); continue; }
            int i = AddSource(p.s);
            if (i < 0) { Note(L"Too many different files on the timeline", true); break; }
            srcIdx.push_back(i);
        }
        if (srcIdx.size() + sounds.size() != (size_t)std::count_if(found.begin(), found.end(), [](const Probed& p) { return p.ok; })) return false;
        TrackSet planned;
        int last = 0;
        if (!sounds.empty()) {
            planned = ed_.tr;
            if (!PlaceItems(planned, sounds, -1, time, false, last)) { Note(L"No free audio track", true); return false; }
        }
        bool any = false;
        if (!srcIdx.empty()) {
            double t = time;
            int firstNew = 0;
            size_t count = srcIdx.size();
            any = Change(replace >= 0 ? L"Replace clip" : count == 1 ? L"Add clip" : L"Add clips", [&](Edits& e) {
                if (last) e.tr = planned;
                bool was = e.multi;
                if (!was) t = SourceToSeq(e, t);
                EnterSequence(e);
                int at = where;
                if (replace >= 0 && replace < (int)e.clips.size()) {
                    e.clips.erase(e.clips.begin() + replace);
                    at = replace;
                }
                if (padUntil > e.MainEnd() + 1e-6) {
                    Clip gap;
                    gap.gap = true; gap.id = e.nextClip++; gap.out = padUntil - e.MainEnd();
                    e.clips.push_back(gap);
                    at = (int)e.clips.size();
                }
                if (where == -2) at = SplitForInsert(e, t);
                if (at < 0 || at > (int)e.clips.size()) at = (int)e.clips.size();
                std::vector<Clip> add;
                for (int si : srcIdx) {
                    const Source& s = Src(si);
                    Clip c;
                    c.id = e.nextClip++;
                    c.src = si;
                    c.in = 0;
                    c.out = s.image ? 5.0 : std::max(0.04, s.duration);
                    add.push_back(c);
                }
                firstNew = add.front().id;
                e.clips.insert(e.clips.begin() + at, add.begin(), add.end());
            });
            if (any) {
                selClip_ = firstNew;
                selSeg_ = -1; selId_ = 0; selJoint_ = -1;
                Note(Format(L"Added %zu clip%s · ", count, count == 1 ? L"" : L"s") + TimeText(Dur()) + L" in all");
                if (CurrentTool() != kTrim) SetTool(kTrim);
                RebuildPanel();
            }
        }
        if (srcIdx.empty() && !sounds.empty()) AddProbed(sounds, -1, true, time);
        return any || !sounds.empty();
    }

    // Splits the clip at sequence time t (if t is inside it) and returns the index to insert at.
    int SplitForInsert(Edits& e, double t) {
        int k = e.ClipAt(t);
        if (k < 0) return (int)e.clips.size();
        double cs = e.ClipStart(k), fd = 1.0 / SeqFps(e);
        Clip& c = e.clips[k];
        double local = t - cs;
        if (local < fd * 0.5) return k;
        if (c.Len() - local < fd * 0.5) return k + 1;
        Clip b = c;
        if (c.reverse) { c.in = c.out - local * c.speed; b.out = c.in; }
        else { c.out = c.in + local * c.speed; b.in = c.out; }
        b.id = e.nextClip++;
        b.tin = {};
        c.fadeOut = 0; b.fadeIn = 0;
        e.clips.insert(e.clips.begin() + k + 1, b);
        return k + 1;
    }

    // ================================================================================== clip operations
    void SplitClip() {
        double t = CurTime();
        int k = ed_.ClipAt(t);
        if (k < 0) return;
        double local = t - ClipStartT(k);
        double fd = 1.0 / SeqFps(ed_);
        if (local < fd * 0.99 || ed_.clips[k].Len() - local < fd * 0.99) { Note(L"Too close to the clip's edge"); return; }
        int newId = 0;
        if (Change(L"Split", [&](Edits& e) { int at = SplitForInsert(e, t); newId = at < (int)e.clips.size() ? e.clips[at].id : 0; })) {
            selClip_ = newId;
            selJoint_ = -1;
            Note(L"Split at " + TimeText(t) + L" - " + keys::First(L"edit.delete") + L" deletes the selected clip");
            RebuildPanel();
        }
    }

    void DeleteClip() {
        int k = ed_.ClipIndex(selClip_);
        if (k < 0) { Note(L"Click a clip on the timeline to select it first"); return; }
        if (ed_.clips.size() == 1) { Note(L"That's the only clip left", true); return; }
        if (MainGroup()) {
            auto ids = selectedMain_;
            if (ids.size() >= ed_.clips.size()) { Note(L"Keep at least one clip", true); return; }
            if (Change(L"Delete selected clips", [&](Edits& e) {
                    std::erase_if(e.clips, [&](const Clip& c) { return ids.contains(c.id); });
                })) {
                selClip_ = ed_.clips[std::min(k, int(ed_.clips.size()) - 1)].id;
                RebuildPanel();
            }
            return;
        }
        std::wstring n = NameOf(Src(ed_.clips[k].src).path);
        int id = selClip_;
        if (Change(L"Delete clip", [id](Edits& e) { int i = e.ClipIndex(id); if (i >= 0) e.clips.erase(e.clips.begin() + i); })) {
            int nk = std::min(k, (int)ed_.clips.size() - 1);
            selClip_ = nk >= 0 ? ed_.clips[nk].id : 0;
            Note(L"Deleted " + n);
            RebuildPanel();
        }
    }

    void DuplicateClip() {
        if (SelItem() || MainGroup()) {
            auto saved = std::move(copiedItems_);
            auto names = std::move(copiedRows_);
            auto clips = std::move(copiedClips_);
            if (CopySelection(false)) PasteMedia(true);
            copiedItems_ = std::move(saved); copiedRows_ = std::move(names); copiedClips_ = std::move(clips);
            return;
        }
        if (!TracksUsable()) return;
        if (Multi() && !SelClip()) { Note(L"Click a clip on the timeline to select it first"); return; }
        if ((int)ed_.clips.size() >= kMaxClips) { Note(Format(L"A timeline holds up to %d clips", kMaxClips), true); return; }
        int id = selClip_;
        if (!Multi()) {   // the clip under the playhead (or the selected segment)
            int k = selSeg_ >= 0 && selSeg_ < (int)ed_.clips.size() ? selSeg_ : SegAt(CurTime());
            if (k < 0) k = 0;
            id = ed_.clips[k].id;
        }
        int newId = 0;
        if (Change(L"Duplicate clip", [&](Edits& e) {
                EnterSequence(e);
                int i = e.ClipIndex(id);
                if (i < 0) return;
                Clip c = e.clips[i];
                c.id = e.nextClip++;
                c.tin = {};
                newId = c.id;
                e.clips.insert(e.clips.begin() + i + 1, c);
            })) {
            selClip_ = newId;
            selSeg_ = -1;
            Note(L"Duplicated · " + TimeText(Dur()) + L" in all");
            RebuildPanel();
        }
    }

    bool MoveClip(int from, int to) {
        if (from < 0 || from >= (int)ed_.clips.size()) return false;
        to = std::clamp(to, 0, (int)ed_.clips.size() - 1);
        if (from == to) return false;
        int id = ed_.clips[from].id;
        bool ok = Change(L"Move clip", [&](Edits& e) {
            EnterSequence(e);
            Clip c = e.clips[from];
            e.clips.erase(e.clips.begin() + from);
            e.clips.insert(e.clips.begin() + to, c);
        });
        if (ok) { selClip_ = id; RebuildPanel(); }
        return ok;
    }

    void SetTransition(int joint, int kind, double len, bool all = false) {
        if (!Multi() || joint < 1 || joint >= (int)ed_.clips.size()) { if (!all) return; }
        len = std::clamp(len, 0.2, 2.0);
        Change(all ? L"Transitions on all joints" : kind == kTransNone ? L"Remove transition" : L"Transition", [&](Edits& e) {
            for (size_t i = 1; i < e.clips.size(); ++i)
                if (all || (int)i == joint) { e.clips[i].tin.kind = kind; e.clips[i].tin.len = len; }
        }, all ? L"" : L"trans");
    }

    // Ctrl+T: the default transition at the joint nearest the playhead (again: remove it).
    void ToggleTransitionAtPlayhead() {
        if (!Multi() || ed_.clips.size() < 2) { Note(L"Transitions go between clips - add a clip first"); return; }
        double t = CurTime();
        int best = 1; double bd = 1e18;
        for (size_t i = 1; i < ed_.clips.size(); ++i) { double d = std::fabs(ClipStartT(i) - t); if (d < bd) { bd = d; best = (int)i; } }
        const Transition& tr = ed_.clips[best].tin;
        SetTransition(best, tr.On() ? kTransNone : kTransDissolve, tr.On() ? tr.len : 0.5);
        selJoint_ = best;
        RebuildPanel();
    }

    void SetClipField(const wchar_t* label, const std::function<void(Clip&)>& f, const wchar_t* merge = L"") {
        int id = selClip_;
        Change(label, [id, &f](Edits& e) { int i = e.ClipIndex(id); if (i >= 0) f(e.clips[i]); }, merge);
    }

    // ---- preview of a transition: the joint +- 2 s rendered small, played in place of the timeline
    void PreviewTransition(int joint) {
        if (!Multi() || joint < 1 || joint >= (int)ed_.clips.size() || !ed_.clips[joint].tin.On()) { Note(L"Pick a joint with a transition first"); return; }
        if (FfmpegExe().empty()) { Note(MissingDepText(Dep::Ffmpeg), true); return; }
        double j = ClipStartT(joint);
        double a = std::max(0.0, j - 2), b = std::min(Dur(), j + 2);
        Edits e = SliceSequence(ed_, a, b);
        e.aspect = 0; e.crop = {0, 0, 1, 1}; e.resize = 0; e.speed = 1; e.normalize = false; e.tr = {};
        Sources ss = srcs_;
        int w, h; double f;
        SequenceFormat(ss, ed_, w, h, f);
        e.seq.w = w; e.seq.h = h; e.seq.fps = f;
        double k = std::min(1.0, 960.0 / std::max(w, h));
        Settings st = set_;
        st.xo = true; st.outW = std::max(2, int(w * k) / 2 * 2); st.outH = std::max(2, int(h * k) / 2 * 2);
        st.quality = 40; st.codecSpeed = 0; st.gpu = false;
        Target t; t.ext = L"mp4"; t.v = Target::VH264; t.a = AnyAudio() ? Target::AAac : Target::ANone;
        std::wstring out = TempDir() + Format(L"\\transition-%lu-%d.mp4", GetCurrentProcessId(), ++proxySeq_);
        double ret = j;
        RunJob(L"Preparing the transition preview", [ss, e, t, st, out](Job& job, std::wstring& err) {
            return RunExport(ss, e, t, st, {}, out, job, err);
        }, [this, out, ret, a](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { DeleteFileW(out.c_str()); if (!cancelled) Note(L"Couldn't preview the transition: " + err, true); return; }
            if (!transPreview_.empty()) DeleteFileW(transPreview_.c_str());
            transPreview_ = out;
            transReturn_ = ret;
            transOffset_ = a;
            loadedUrl_ = WideToUtf8(out);
            if (!lastGraph_.empty()) { player_.SetLavfi(""); lastGraph_.clear(); }
            player_.Load(loadedUrl_, "pause=no" + ColourOpt());
            Note(L"Previewing the transition - click the timeline or press Esc to go back");
            Invalidate();
        });
    }
    double transOffset_ = 0;

    void EndTransitionPreview() {
        if (transPreview_.empty()) return;
        std::wstring f = transPreview_;
        transPreview_.clear();
        player_.SetPause(true);
        LoadPlayer(transReturn_);
        DeleteFileW(f.c_str());
        Invalidate();
    }

    // ---- relink a file that went missing
    void AskRelink(int i) { if (i >= 0 && i < (int)srcs_.size()) AskRelinkFile(srcs_[i].path); }

    // ================================================================================== drawing (sequence mode)
    float ClipX0(size_t i) const { return TimeToX(ClipStartT(i)); }

    // Layout for drawing: [start, end) per clip, with the reorder gap while a clip is dragged.
    std::vector<std::pair<double, double>> ClipSpans() const {
        std::vector<std::pair<double, double>> v;
        int drag = drag_ == Drag::ClipMove && dragMoved_ ? ed_.ClipIndex(dragClip_) : -1;
        double s = 0, dl = drag >= 0 ? MovingLength(drag) : 0;
        int slot = 0;
        for (size_t i = 0; i < ed_.clips.size(); ++i) {
            if (drag >= 0 && MainSelected(ed_.clips[i].id)) { v.push_back({0, 0}); continue; }
            if (drag >= 0 && slot == insertAt_) s += dl;
            double l = ed_.clips[i].Len();
            v.push_back({s, s + l});
            s += l;
            ++slot;
        }
        return v;
    }

    void DrawThumbRange(ID2D1DeviceContext* dc, const Clip& c, const D2D1_RECT_F& r, double clipStart) {
        int tw = 0, th = 0, n = 0;
        auto* bm = ThumbsOf(dc, c.src, tw, th, n);
        if (!bm || n <= 0 || th <= 0 || bm->empty()) return;
        const Source& s = Src(c.src);
        float h = r.bottom - r.top;
        float sw = h * tw / th;
        double pxPerSec = (ruler_.right - ruler_.left) / std::max(1e-6, viewDur_);
        double slotDur = sw / pxPerSec;
        double sd = s.image ? 1 : std::max(1e-3, s.duration);
        double l = c.Len();
        long long j0 = std::max(0ll, (long long)std::floor((viewStart_ - clipStart) / slotDur));
        for (long long j = j0;; ++j) {
            double ts = clipStart + j * slotDur;
            if (ts >= clipStart + l || ts > viewStart_ + viewDur_) break;
            double srcT = c.reverse ? c.out - (j * slotDur + slotDur / 2) * c.speed : c.in + (j * slotDur + slotDur / 2) * c.speed;
            int k = s.image ? 0 : std::clamp(int(srcT / sd * n), 0, n - 1);
            int best = -1;
            for (int q = 0; q < n && best < 0; ++q) {
                if (k - q >= 0 && (*bm)[k - q]) best = k - q;
                else if (k + q < n && (*bm)[k + q]) best = k + q;
            }
            if (best < 0) break;
            float x = TimeToX(ts);
            D2D1_RECT_F dst{x, r.top, x + sw, r.bottom};
            dc->DrawBitmap((*bm)[best].Get(), &dst, 1.f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        }
    }

    // V1 (clip blocks) + A1 (their sound) + transition diamonds + the "+" tile.
    void DrawClipRows(ID2D1DeviceContext* dc, ui::Painter& p) {
        const Theme& th = p.theme;
        auto spans = ClipSpans();
        bool vid = film_.bottom > film_.top;
        dc->PushAxisAlignedClip(tracks_, D2D1_ANTIALIAS_MODE_ALIASED);
        CheckMissingThrottled();
        for (size_t i = 0; i < ed_.clips.size(); ++i) {
            const Clip& c = ed_.clips[i];
            if (spans[i].second <= spans[i].first) continue;
            float x0 = TimeToX(spans[i].first) + 1, x1 = TimeToX(spans[i].second) - 1;
            if (x1 < tracks_.left || x0 > tracks_.right) continue;
            bool sel = MainSelected(c.id);
            const Source& s = Src(c.src);
            bool missing = c.src < (int)media_.size() && media_[c.src].missing;
            if (vid) {
                D2D1_RECT_F r{x0, film_.top, std::max(x0 + 2, x1), film_.bottom};
                dc->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
                dc->FillRectangle(r, p.Brush(th.rowAlt));
                if (!c.gap && s.hasVideo) DrawThumbRange(dc, c, r, spans[i].first);
                if (missing) dc->FillRectangle(r, p.Brush(WithAlphaC(th.critical, 0.35f)));
                // name + length on a small dark pill (content label, like the extra-track items)
                if (r.right - r.left > 34) {
                    std::wstring lbl = c.gap ? L"Gap" : (missing ? L"Missing · " : L"") + NameOf(s.path);
                    std::wstring len = TimeText(c.Len());
                    float lw = std::min(p.MeasureText(lbl + L"  " + len, ui::Tok::Caption) + 12, r.right - r.left - 6);
                    D2D1_RECT_F pill{r.left + 3, r.top + 3, r.left + 3 + lw, r.top + 21};
                    p.FillRound(pill, ui::Tok::RadiusSm, D2D1::ColorF(0, 0, 0, 0.55f));
                    p.Text(lbl + L"  " + len, {pill.left + 6, pill.top, pill.right - 4, pill.bottom}, ui::Tok::Caption, D2D1::ColorF(1, 1, 1, 0.95f));
                }
                dc->PopAxisAlignedClip();
            }
            if (wave_.bottom > wave_.top) {
                D2D1_RECT_F r{x0, wave_.top, std::max(x0 + 2, x1), wave_.bottom};
                dc->FillRectangle(r, p.Brush(th.canvas));
                dc->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
                if (!c.gap && s.hasAudio && !s.seq && !c.mute) {
                    // the visible part of the clip on the source axis
                    double vs = std::max(spans[i].first, viewStart_), ve = std::min(spans[i].second, viewStart_ + viewDur_);
                    if (ve > vs) {
                        D2D1_RECT_F vr{TimeToX(vs), r.top, TimeToX(ve), r.bottom};
                        DrawWaveOf(dc, p, vr, c.src, c.in + (vs - spans[i].first) * c.speed, c.in + (ve - spans[i].first) * c.speed, clipWave_[c.id]);
                    }
                } else if (r.right - r.left > 90) p.Text(L"No sound", {std::max(r.left + 6, kPad + 28), r.top, r.right, r.bottom}, ui::Tok::Caption, th.textDim, 0);
                dc->PopAxisAlignedClip();
            }
            D2D1_RECT_F all{x0, vid ? film_.top : wave_.top, std::max(x0 + 2, x1), wave_.bottom};
            p.StrokeRound(all, ui::Tok::RadiusSm, sel ? th.accent : WithAlphaC(th.text, 0.4f), sel ? 2.f : 1.f);
            if (sel)
                for (int e = 0; e < 2; ++e) {
                    float x = e == 0 ? all.left + 4 : all.right - 4;
                    float cy = (all.top + all.bottom) / 2;
                    p.FillRound({x - 2, cy - 12, x + 2, cy + 12}, 2, th.accent);
                }
        }
        dc->PopAxisAlignedClip();
        // transitions: the overlap band + a diamond on every joint
        if (!(drag_ == Drag::ClipMove && dragMoved_)) {
            for (size_t i = 1; i < ed_.clips.size(); ++i) {
                const Transition& tr = ed_.clips[i].tin;
                double j = ClipStartT(i);
                float x = TimeToX(j);
                if (x < ruler_.left - 8 || x > ruler_.right + 8) continue;
                float top = vid ? film_.top : wave_.top;
                if (tr.On()) {
                    float hw = float(tr.len / 2 / std::max(1e-6, viewDur_) * (ruler_.right - ruler_.left));
                    dc->FillRectangle({x - hw, top, x + hw, wave_.bottom}, p.Brush(WithAlphaC(th.accent, 0.18f)));
                }
                D2D1_RECT_F d = JointDiamond(i);
                bool selJ = (int)i == selJoint_;
                bool hot = hoverX_ >= 0 && std::fabs(hoverX_ - x) < 10;
                if (tr.On() || selJ || hot) DrawDiamond(dc, p, d, tr.On() ? th.accent : th.flyout, selJ ? th.accent : WithAlphaC(th.text, 0.6f), selJ);
                else DrawDiamond(dc, p, {d.left + 3, d.top + 3, d.right - 3, d.bottom - 3}, th.flyout, WithAlphaC(th.text, 0.35f), false);
            }
        }
        // reorder / drop insertion line
        int line = drag_ == Drag::ClipMove && dragMoved_ ? insertAt_ : dropInsert_;
        if (line >= 0) {
            double t = 0;
            if (drag_ == Drag::ClipMove && dragMoved_) {
                int slot = 0;
                for (size_t i = 0; i < ed_.clips.size(); ++i) { if (MainSelected(ed_.clips[i].id)) continue; if (slot == line) break; t = spans[i].second; ++slot; }
            } else t = hoverAt_;
            float x = TimeToX(t);
            dc->FillRectangle({x - 1.5f, (vid ? film_.top : wave_.top) - 4, x + 1.5f, wave_.bottom + 4}, p.Brush(th.accent));
        }
        // the dragged clip follows the mouse
        if (drag_ == Drag::ClipMove && dragMoved_) {
            int k = ed_.ClipIndex(dragClip_);
            if (k >= 0) {
                float w = float(MovingLength(k) / std::max(1e-6, viewDur_) * (ruler_.right - ruler_.left));
                float x = hoverX_ - dragGrabX_;
                D2D1_RECT_F g{x, (vid ? film_.top : wave_.top) + 4, x + std::max(6.f, w), wave_.bottom - 4};
                p.FillRound(g, ui::Tok::RadiusSm, WithAlphaC(th.accent, 0.25f));
                p.StrokeRound(g, ui::Tok::RadiusSm, th.accent, 2.f);
                if (g.right - g.left > 40) p.Text(MainGroup() ? Format(L"%zu clips", selectedMain_.size()) : NameOf(Src(ed_.clips[k].src).path), {g.left + 6, g.top + 2, g.right - 4, g.top + 20}, ui::Tok::Caption, th.text);
            }
        }
        // "+" tile right after the last clip
        float px = TimeToX(ed_.MainEnd()) + 4;
        float top = vid ? film_.top : wave_.top;
        plusB_.rect = {px, top, px + kPlusW - 8, wave_.bottom};
        plusB_.enabled = TracksUsable() && (int)ed_.clips.size() < kMaxClips;
        if (plusB_.rect.left < ruler_.right) {
            p.FillRound(plusB_.rect, ui::Tok::RadiusSm, plusB_.pressed ? th.controlPressed : plusB_.hover ? th.controlHover : th.control);
            p.StrokeRound(plusB_.rect, ui::Tok::RadiusSm, th.controlStroke);
            p.Glyph(ui::Icon::Add, plusB_.rect, 16, plusB_.enabled ? th.text : th.textDisabled);
            if (plusB_.hover) p.Tooltip(ActionButton(Intent::Add).Help(), {(plusB_.rect.left + plusB_.rect.right) / 2, plusB_.rect.top - 2});
        }
    }
    double missingCheckedAt_ = 0;
    void CheckMissingThrottled() { WatchFiles(); }

    D2D1_RECT_F JointDiamond(size_t i) const {
        float x = TimeToX(ClipStartT(i));
        float top = film_.bottom > film_.top ? film_.top : wave_.top;
        float cy = top + 12;
        return {x - 7, cy - 7, x + 7, cy + 7};
    }

    void DrawDiamond(ID2D1DeviceContext* dc, ui::Painter& p, const D2D1_RECT_F& r, const D2D1_COLOR_F& fill, const D2D1_COLOR_F& stroke, bool thick) {
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1Factory> f;
        dc->GetFactory(&f);
        if (FAILED(f->CreatePathGeometry(&g))) return;
        ComPtr<ID2D1GeometrySink> s;
        g->Open(&s);
        float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        s->BeginFigure({cx, r.top}, D2D1_FIGURE_BEGIN_FILLED);
        D2D1_POINT_2F pts[3] = {{r.right, cy}, {cx, r.bottom}, {r.left, cy}};
        s->AddLines(pts, 3);
        s->EndFigure(D2D1_FIGURE_END_CLOSED);
        s->Close();
        dc->FillGeometry(g.Get(), p.Brush(fill));
        dc->DrawGeometry(g.Get(), p.Brush(stroke), thick ? 2.f : 1.f);
    }

    // ================================================================================== preview picture (sequence mode)
    // The sequence frame: background (colour / blurred copy) + the clip's picture fitted, filled or stretched into it.
    void DrawSequenceFrame(ID2D1DeviceContext* dc, const D2D1_RECT_F& v) {
        int W, H; double F;
        SequenceFormat(srcs_, ed_, W, H, F);
        D2D1_MATRIX_3X2_F old;
        dc->GetTransform(&old);
        float cx = (v.left + v.right) / 2, cy = (v.top + v.bottom) / 2;
        float vw = v.right - v.left, vh = v.bottom - v.top;
        float bw = ed_.rot % 180 ? vh : vw, bh = ed_.rot % 180 ? vw : vh;
        D2D1_MATRIX_3X2_F m = D2D1::Matrix3x2F::Rotation((float)ed_.rot) *
                              D2D1::Matrix3x2F::Scale(ed_.flipH ? -1.f : 1.f, ed_.flipV ? -1.f : 1.f) * D2D1::Matrix3x2F::Translation(cx, cy) * old;
        dc->SetTransform(m);
        D2D1_RECT_F box{-bw / 2, -bh / 2, bw / 2, bh / 2};
        ui::Painter p(dc, GetTheme(), DWrite());
        uint32_t col = ed_.seq.color;
        double now = CurTime();
        if (frame_ && InJoin(now)) {   // a rendered join is the finished sequence frame: no fit, look, zoom or fade on top
            dc->FillRectangle(box, p.Brush(Rgb(0x000000)));   // the player's picture is not solid by itself
            DrawImageInto(dc, frame_.Get(), box, m);
            dc->SetTransform(old);
            return;
        }
        int k = ed_.ClipAt(now);
        const Clip* c = k >= 0 && !ed_.clips[k].gap ? &ed_.clips[k] : nullptr;
        // zoom / pan works on the whole fitted frame (like the export's zoompan after the fit)
        dc->PushAxisAlignedClip(box, D2D1_ANTIALIAS_MODE_ALIASED);
        if (c && c->kb.on) { m = KbMatrix(*c, (now - ClipStartT(k)) / std::max(1e-6, c->Len()), bw, bh) * m; dc->SetTransform(m); }
        dc->FillRectangle(box, p.Brush(Rgb(col)));
        if (frame_ && c) {
            const auto& st = player_.St();
            const Source& s = Src(c->src);
            float fw = float(st.dw > 0 ? st.dw : s.width), fh = float(st.dh > 0 ? st.dh : s.height);
            if (fw < 1 || fh < 1) { fw = float(W); fh = float(H); }
            int crot = ((c->rot % 360) + 360) % 360;
            float rfw = crot % 180 ? fh : fw, rfh = crot % 180 ? fw : fh;   // the clip's picture after its own rotation
            int fit = c->fit >= 0 ? c->fit : ed_.seq.fit;
            float kf = fit == 1 ? std::max(bw / rfw, bh / rfh) : std::min(bw / rfw, bh / rfh);
            float dw = fit == 2 ? bw : rfw * kf, dh = fit == 2 ? bh : rfh * kf;
            ComPtr<ID2D1Image> img = LookImage(dc, c->look, s.width);
            bool bars = fit == 0 && (dw < bw - 1 || dh < bh - 1);
            if (bars && ed_.seq.bg == 1 && crot == 0) {
                if (!blur_) dc->CreateEffect(CLSID_D2D1GaussianBlur, &blur_);
                if (blur_) {
                    float kb = std::max(bw / fw, bh / fh);
                    blur_->SetInput(0, img.Get());
                    // The effect's own size as D2D draws it (DIPs; not the bitmap's size when its DPI differs).
                    ComPtr<ID2D1Image> outImg;
                    blur_->GetOutput(&outImg);
                    D2D1_RECT_F ib{0, 0, 1, 1};
                    dc->SetTransform(D2D1::Matrix3x2F::Identity());
                    blur_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
                    dc->GetImageLocalBounds(outImg.Get(), &ib);
                    dc->SetTransform(m);
                    float sx = fw * kb / std::max(1.f, ib.right - ib.left), sy = fh * kb / std::max(1.f, ib.bottom - ib.top);
                    blur_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 12.f / std::max(0.05f, std::min(sx, sy)));
                    blur_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
                    dc->PushAxisAlignedClip(box, D2D1_ANTIALIAS_MODE_ALIASED);
                    D2D1_MATRIX_3X2_F m2 = D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(-fw * kb / 2, -fh * kb / 2) * m;
                    dc->SetTransform(m2);
                    dc->DrawImage(blur_.Get());
                    dc->SetTransform(m);
                    dc->FillRectangle(box, p.Brush(D2D1::ColorF(0, 0, 0, 0.15f)));
                    dc->PopAxisAlignedClip();
                }
            }
            float uw = crot % 180 ? dh : dw, uh = crot % 180 ? dw : dh;   // drawn before the clip's rotation
            D2D1_MATRIX_3X2_F rm = D2D1::Matrix3x2F::Rotation((float)crot) * m;
            DrawImageInto(dc, img.Get(), {-uw / 2, -uh / 2, uw / 2, uh / 2}, rm);
            dc->SetTransform(m);
        }
        if (c) {   // the clip's fades: to black, like the export (after the fit)
            double local = now - ClipStartT(k), a = 1;
            if (c->fadeIn > 0 && local < c->fadeIn) a = std::min(a, local / c->fadeIn);
            if (c->fadeOut > 0 && c->Len() - local < c->fadeOut) a = std::min(a, (c->Len() - local) / c->fadeOut);
            if (a < 0.999) dc->FillRectangle(box, p.Brush(D2D1::ColorF(0, 0, 0, float(1 - std::clamp(a, 0.0, 1.0)))));
        }
        DrawDip(dc, p, box, now);
        dc->PopAxisAlignedClip();
        dc->SetTransform(old);
    }

    // Render size for mpv in sequence mode: the fitted picture of the clip at the playhead, in pixels (capped).
    void SequenceTargetSize(float bw, float bh) {
        int k = ed_.ClipAt(CurTime());
        if (k < 0) { player_.SetTargetSize(0, 0); return; }
        const Clip& c = ed_.clips[k];
        const Source& s = Src(c.src);
        const auto& st = player_.St();
        float fw = float(st.dw > 0 ? st.dw : s.width), fh = float(st.dh > 0 ? st.dh : s.height);
        if (fw < 1 || fh < 1) { player_.SetTargetSize(0, 0); return; }
        int fit = c.fit >= 0 ? c.fit : ed_.seq.fit;
        float kf = fit == 1 ? std::max(bw / fw, bh / fh) : std::min(bw / fw, bh / fh);
        float sc = Scale();
        int rw = int(fw * kf * sc), rh = int(fh * kf * sc);
        if (fit == 2) { rw = int(bw * sc); rh = int(bh * sc); }
        double area = double(rw) * rh, cap = 1920.0 * 1080.0;
        if (area > cap) { double f = std::sqrt(cap / area); rw = int(rw * f); rh = int(rh * f); }
        SetDisplayTarget(rw, rh);
    }

    // ================================================================================== mouse (sequence mode)
    int ClipIndexAtX(float x) const {
        double t = XToTime(x);
        if (t < 0 || t >= Dur()) return -1;
        return ed_.ClipAt(t);
    }
    // Insert index for a point on V1: before the clip whose middle is right of it.
    int InsertIndexAt(float x) const {
        double t = XToTime(x), s = 0;
        for (size_t i = 0; i < ed_.clips.size(); ++i) { double l = ed_.clips[i].Len(); if (t < s + l / 2) return (int)i; s += l; }
        return (int)ed_.clips.size();
    }
    int InsertIndexSingle(float x) const {   // single-file mode: by the kept segments
        double t = XToTime(x);
        for (size_t i = 0; i < ed_.clips.size(); ++i) if (t < (ed_.clips[i].in + ed_.clips[i].out) / 2) return (int)i;
        return (int)ed_.clips.size();
    }
    bool OverV1(D2D1_POINT_2F pt) const {
        float top = film_.bottom > film_.top ? film_.top : wave_.top;
        return pt.y >= std::max(top, allTracks_.top) && pt.y <= std::min(allTracks_.bottom, wave_.bottom) && pt.x >= ruler_.left - 4 && pt.x <= ruler_.right + 4;
    }

    double SnapSeq(double t, int skipJoint, bool& hit) const {
        hit = false;
        if (!snapOn_ || (GetKeyState(VK_MENU) & 0x8000)) return t;
        double tol = PxToSec(8), best = tol, out = t;
        auto cand = [&](double c) { if (std::fabs(c - t) < best) { best = std::fabs(c - t); out = c; } };
        cand(0); cand(dragPlayhead_);   // where the playhead was when the drag began (trims move it to show the frame)
        double s = 0;
        for (size_t i = 0; i < dragBefore_.clips.size(); ++i) { if ((int)i != skipJoint) cand(s); s += dragBefore_.clips[i].Len(); }
        cand(s);
        for (auto& o : ed_.tr.items) { cand(o.start); cand(o.End()); }
        for (double m : ed_.markers) cand(m);
        hit = best < tol;
        return out;
    }

    bool ClipMouseDown(D2D1_POINT_2F pt, UINT msg, bool ctrl, bool shift) {
        if (!Multi()) return false;
        float top = film_.bottom > film_.top ? film_.top : wave_.top;
        // a joint's diamond
        if (pt.y >= top && pt.y <= top + 24)
            for (size_t i = 1; i < ed_.clips.size(); ++i) {
                D2D1_RECT_F d = JointDiamond(i);
                if (pt.x >= d.left - 3 && pt.x <= d.right + 3) {
                    selJoint_ = (int)i; selClip_ = 0; selId_ = 0;
                    if (!IsAudioFile()) ShowTarget(kTrim);
                    else if (CurrentTool() != kTrim) SetTool(kTrim); else RebuildPanel();
                    Invalidate();
                    return true;
                }
            }
        if (!OverV1(pt)) return false;
        int k = ClipIndexAtX(pt.x);
        if (k >= 0 && (ctrl || shift)) {
            PickMain(k, ctrl, shift);
            if (!IsAudioFile()) ShowTarget(kTrim);
            else if (CurrentTool() != kTrim) SetTool(kTrim); else RebuildPanel();
            Invalidate();
            return true;
        }
        // edges first (trim): the edge nearest the pointer within 7 px
        // On a joint both edges are at the same x: the side of the pointer decides (right of it = the next clip's start).
        int edgeClip = -1; bool left = false; float bestDx = 7;
        for (size_t i = 0; i < ed_.clips.size(); ++i) {
            float xa = ClipX0(i), xb = TimeToX(ClipStartT(i) + ed_.clips[i].Len());
            float da = std::fabs(pt.x - xa) + (pt.x < xa && i > 0 ? 0.5f : 0.f);
            float db = std::fabs(pt.x - xb) + (pt.x > xb && i + 1 < ed_.clips.size() ? 0.5f : 0.f);
            if (da < bestDx) { bestDx = da; edgeClip = (int)i; left = true; }
            if (db < bestDx) { bestDx = db; edgeClip = (int)i; left = false; }
        }
        // An empty V1 tail falls through to scrub. Let that handler own pause/resume.
        if (k < 0 && !(edgeClip >= 0 && msg == WM_LBUTTONDOWN)) return false;
        wasPlaying_ = !player_.St().paused;
        if (wasPlaying_) player_.SetPause(true);
        dragBefore_ = ed_;
        dragStart_ = pt;
        dragPlayhead_ = CurTime();
        selJoint_ = -1;
        if (edgeClip >= 0 && msg == WM_LBUTTONDOWN) {
            dragClip_ = ed_.clips[edgeClip].id;
            PickMain(edgeClip, false, false);
            selectedMain_.clear();
            drag_ = left ? Drag::ClipTrimA : Drag::ClipTrimB;
            rollTrim_ = (GetKeyState(VK_MENU) & 0x8000) != 0 || testAlt_;
            if (!IsAudioFile()) ShowTarget(kTrim); else RebuildPanel();
            Invalidate();
            return true;
        }
        if (k < 0) {
            if (!IsAudioFile()) ClearVideoTarget();
            return false;
        }
        PickMain(k, false, false);
        dragClip_ = selClip_;
        dragMoved_ = false;
        dragGrabX_ = pt.x - ClipX0(k);
        insertAt_ = k;
        drag_ = Drag::ClipMove;
        if (!IsAudioFile()) ShowTarget(kTrim);
        else if (CurrentTool() != kTrim) SetTool(kTrim); else RebuildPanel();
        Invalidate();
        return true;
    }

    void ClipDrag(D2D1_POINT_2F pt) {
        int k = ed_.ClipIndex(dragClip_);
        int kb = dragBefore_.ClipIndex(dragClip_);
        if (k < 0 || kb != k || ed_.clips.size() != dragBefore_.clips.size()) return;
        if (drag_ == Drag::ClipMove) {
            if (!dragMoved_ && std::fabs(pt.x - dragStart_.x) < 5) return;
            dragMoved_ = true;
            hoverX_ = pt.x;
            // index among the other clips where the dragged one's centre falls
            float w = float(MovingLength(k) / std::max(1e-6, viewDur_) * (ruler_.right - ruler_.left));
            double centre = XToTime(pt.x - dragGrabX_ + w / 2);
            double s = 0; int slot = 0, at = 0;
            for (size_t i = 0; i < ed_.clips.size(); ++i) {
                if (MainSelected(ed_.clips[i].id)) continue;
                double l = ed_.clips[i].Len();
                if (centre > s + l / 2) at = slot + 1;
                s += l; ++slot;
            }
            insertAt_ = at;
            Invalidate();
            return;
        }
        // trims: delta on the sequence axis -> source seconds
        const Clip& b = dragBefore_.clips[kb];
        double fd = 1.0 / SeqFps(ed_);
        double dt = PxToSec(pt.x - dragStart_.x);
        Clip& c = ed_.clips[k];
        // A reversed clip's timeline end is its source in-point. A gap or
        // still has no source bounds. Roll limits must satisfy both neighbors.
        auto still = [&](const Clip& x) { return x.gap || Src(x.src).Endless(); };
        auto room = [&](const Clip& x, bool left) {
            if (still(x)) return std::max(0.0, 86400.0 - x.Len());
            bool atIn = left != x.reverse;
            return std::max(0.0, (atIn ? x.in : Src(x.src).duration - x.out) / x.speed);
        };
        auto extend = [&](int index, bool left, double seconds) {
            auto& x = ed_.clips[index];
            const auto& orig = dragBefore_.clips[index];
            if (!still(orig) && left != orig.reverse) x.in = orig.in - seconds * orig.speed;
            else x.out = orig.out + seconds * orig.speed;
        };
        bool left = drag_ == Drag::ClipTrimA;
        int joint = left ? kb : kb + 1;
        bool hit = false;
        if (rollTrim_ && joint > 0 && joint < (int)dragBefore_.clips.size()) {
            const auto& prev = dragBefore_.clips[joint - 1];
            const auto& next = dragBefore_.clips[joint];
            double origin = dragBefore_.ClipStart(joint);
            double change = SnapSeq(origin + dt, joint, hit) - origin;
            double lo = std::min(std::max(0.0, prev.Len() - fd), room(next, true));
            double hi = std::min(std::max(0.0, next.Len() - fd), room(prev, false));
            change = std::clamp(change, -lo, hi);
            extend(joint - 1, false, change);
            extend(joint, true, -change);
        } else {
            double oldEnd = dragBefore_.ClipStart(kb) + b.Len();
            double change = SnapSeq(oldEnd + (left ? -dt : dt), kb + 1, hit) - oldEnd;
            extend(k, left, std::clamp(change, std::min(0.0, fd - b.Len()), room(b, left)));
        }
        SeekTo(left ? ClipStartT(k) : std::max(0.0, ClipStartT(k) + c.Len() - fd), true);
        Invalidate();
    }

    void ClipMouseUp(D2D1_POINT_2F pt) {
        if (drag_ == Drag::ClipTrimA || drag_ == Drag::ClipTrimB)
            for (size_t i = 0; i < ed_.clips.size() && i < dragBefore_.clips.size(); ++i) {   // only the edges that moved
                Clip& c = ed_.clips[i];
                const Clip& b = dragBefore_.clips[i];
                const Source& s = Src(c.src);
                if (c.gap) {
                    if (c.out != b.out || c.in != b.in) { c.out = std::max(FrameDur(), SnapFrame(c.Len())); c.in = 0; }
                    continue;
                }
                if (c.in != b.in) c.in = std::max(0.0, SnapSrcFrame(s, c.in));
                if (c.out != b.out) c.out = s.Endless() || s.duration <= 0 ? SnapSrcFrame(s, c.out) : std::min(s.duration, SnapSrcFrame(s, c.out));
            }
        Drag d = drag_;
        drag_ = Drag::None;
        if (d == Drag::ClipMove) {
            int from = ed_.ClipIndex(dragClip_);
            if (dragMoved_) {
                dragMoved_ = false;
                int to = insertAt_;
                insertAt_ = -1;
                if (from >= 0 && MainGroup()) MoveGroupTo(to);
                else if (from >= 0 && to != from) MoveClip(from, to);
                Invalidate();
            } else {
                if (MainGroup()) { selectedMain_.clear(); RebuildPanel(); Invalidate(); }
                SeekTo(XToTime(pt.x), true);   // a click: select + move the playhead there
                if (wasPlaying_) TogglePlay();
            }
            return;
        }
        if (d == Drag::ClipTrimA || d == Drag::ClipTrimB) {
            CommitDrag(rollTrim_ ? L"Roll edit" : L"Trim clip");
            rollTrim_ = false;
            if (wasPlaying_) TogglePlay();
        }
    }

    HCURSOR ClipCursor(D2D1_POINT_2F pt) {
        if (drag_ == Drag::ClipTrimA || drag_ == Drag::ClipTrimB) return LoadCursor(nullptr, IDC_SIZEWE);
        if (drag_ == Drag::ClipMove && dragMoved_) return LoadCursor(nullptr, IDC_SIZEALL);
        if (!OverV1(pt)) return nullptr;
        for (size_t i = 0; i < ed_.clips.size(); ++i) {
            float xa = ClipX0(i), xb = TimeToX(ClipStartT(i) + ed_.clips[i].Len());
            if (std::fabs(pt.x - xa) < 7 || std::fabs(pt.x - xb) < 7) return LoadCursor(nullptr, IDC_SIZEWE);
        }
        return LoadCursor(nullptr, IDC_HAND);
    }

    // Right-click on a clip (everything the Clip tool and the keys do to a clip, in one place).
    void ClipContextMenu(D2D1_POINT_2F pt) {
        selId_ = 0;
        selectedItems_.clear();
        if (!Multi()) selSeg_ = SegAt(XToTime(pt.x));
        int k = Multi() ? ClipIndexAtX(pt.x) : -1;
        if (k >= (int)ed_.clips.size()) return;
        if (k < 0) selClip_ = 0;
        if (k >= 0) { PickMain(k, false, false); RebuildPanel(); Invalidate(); }
        int ck = Multi() ? k : ClipToolIndex();   // the clip speed / reverse / sound work on
        const Clip* c = ck >= 0 && ck < (int)ed_.clips.size() ? &ed_.clips[ck] : nullptr;
        bool still = c && Src(c->src).Endless();
        static const double speeds[] = {0.25, 0.5, 0.75, 1, 1.5, 2, 4};
        Menu m;
        ActionEntry(m, 1, Intent::Split);
        m.Add(2, L"Duplicate", keys::First(L"edit.duplicate"), Multi() ? k >= 0 : true);
        ActionEntry(m, 3, Intent::Delete);
        m.Add(60, L"Copy clip", keys::First(L"edit.clip_copy"), c != nullptr);
        m.Add(61, L"Cut clip", keys::First(L"edit.clip_cut"), c && ed_.clips.size() > 1);
        m.Add(62, L"Paste at playhead", keys::First(L"edit.clip_paste"), !copiedClips_.empty());
        m.Add(63, L"Replace with copied clip", nullptr, c && !MainGroup() && copiedClips_.size() == 1);
        m.Add(64, !MainGroup() && c && c->gap ? L"Close gap" : L"Delete and leave gap", nullptr, c && (!c->gap || ed_.clips.size() > 1));
        if (c && !c->gap) {
            m.Separator();
            Menu& sp = m.Sub(L"Speed", !still);
            double cur = Multi() ? c->speed : 1;
            for (size_t i = 0; i < std::size(speeds); ++i) {
                std::wstring t = Fmt(speeds[i], 2);   // "0.50" -> "0.5", "2.00" -> "2" (like the player's Speed menu)
                while (t.find(L'.') != std::wstring::npos && (t.back() == L'0' || t.back() == L'.')) t.pop_back();
                sp.Radio(UINT(20 + i), speeds[i] == 1 ? std::wstring(L"Normal") : t + L"×", std::fabs(cur - speeds[i]) < 0.001);
            }
            sp.Separator();
            sp.Add(30, L"Faster", keys::First(L"edit.clip_faster"));
            sp.Add(31, L"Slower", keys::First(L"edit.clip_slower"));
            m.Add(8, L"Reverse", keys::First(L"edit.reverse"), !still, Multi() && c->reverse);
            m.Add(9, L"Freeze frame", keys::First(L"edit.freeze"), HasPicture());
            m.Add(10, L"Detach audio", keys::First(L"edit.detach_audio"), Src(c->src).hasAudio && !c->mute && !Src(c->src).seq);
            if (Multi() && k > 0) {
                Menu& tr = m.Sub(L"Transition");
                for (int t = 0; t < kTransCount; ++t)
                    tr.Radio(UINT(40 + t), t == kTransNone ? std::wstring(L"None") : std::wstring(TransName(t)), ed_.clips[k].tin.kind == t);
            }
            m.Add(11, L"Clip settings…", keys::First(L"edit.tool_clip"));
        }
        m.Separator();
        ActionEntry(m, 4, Intent::Add);
        m.Add(5, L"Insert at playhead…", keys::First(L"edit.insert_clip"), (int)ed_.clips.size() < kMaxClips);
        if (Multi() && k >= 0 && (size_t)ed_.clips[k].src < media_.size() && media_[ed_.clips[k].src].missing) m.Add(7, L"Relink…", L"", true);
        POINT sp;
        GetCursorPos(&sp);
        // The menu pumps messages. An import can rebuild the clip vector
        // while it is open, even if the number of clips stays the same.
        const auto rev = revision_;
        const int clipId = c ? c->id : 0;
        UINT id = m.Show(Hwnd(), sp);
        if (!id || revision_ != rev || k >= (int)ed_.clips.size()) return;
        c = ck >= 0 && ck < (int)ed_.clips.size() ? &ed_.clips[ck] : nullptr;
        if ((c ? c->id : 0) != clipId) return;
        if (id >= 20 && id < 20 + std::size(speeds)) { SetSpeed(ck, speeds[id - 20]); return; }
        if (id >= 40 && id < 40 + (UINT)kTransCount && k > 0) { SetTransition(k, int(id - 40), ed_.clips[k].tin.On() ? ed_.clips[k].tin.len : 0.5); return; }
        switch (id) {
        case 1: Split(); break;
        case 2: DuplicateClip(); break;
        case 60: CopySelection(false); break;
        case 61: CopySelection(true); break;
        case 62: PasteMedia(); break;
        case 63: PasteMedia(false, true); break;
        case 64: if (!MainGroup() && c && c->gap) DeleteSelected(); else LeaveGap(); break;
        case 3: DeleteSelected(); break;
        case 4: AskAddClips(false); break;
        case 5: AskAddClips(true); break;
        case 7: AskRelink(ed_.clips[k].src); break;
        case 8: if (c) { bool on = !(Multi() && c->reverse); SetClipAt(ck, on ? L"Reverse clip" : L"Play forwards", [on](Clip& x) { x.reverse = on; }); } break;
        case 9: FreezeFrame(2); break;
        case 10: DetachAudio(ck); break;
        case 11: SetTool(kClip); break;
        case 30: SpeedStep(1); break;
        case 31: SpeedStep(-1); break;
        }
    }

    // Right-click on the picture: playback, what can be added at the playhead, the project's shape, export.
    void CanvasContextMenu() {
        Menu m;
        m.Add(1, player_.St().paused ? L"Play" : L"Pause", keys::First(L"media.play_pause"));
        m.Separator();
        ActionEntry(m, 2, Intent::Split);
        m.Add(3, L"Add a marker", keys::First(L"edit.marker"));
        if (HasPicture()) {
            m.Add(4, L"Add a title", keys::First(L"edit.add_title"), TracksUsable());
            m.Add(5, L"Freeze frame", keys::First(L"edit.freeze"));
        }
        ActionEntry(m, 6, Intent::Add);
        if (HasPicture()) {
            m.Separator();
            m.Add(7, L"Project shape…", keys::First(L"edit.aspect"), probed_);
            m.Add(8, L"Safe-area guides (9:16)", keys::First(L"edit.safe_area"), true, safeOn_);
        }
        m.Separator();
        m.Add(9, L"Export…", keys::First(L"edit.export"), probed_ && !failed_);
        POINT sp;
        GetCursorPos(&sp);
        switch (m.Show(Hwnd(), sp)) {
        case 1: TogglePlay(); break;
        case 2: Split(); break;
        case 3: ToggleMarker(); break;
        case 4: AddText(kTextTitle); break;
        case 5: FreezeFrame(2); break;
        case 6: AskAddClips(false); break;
        case 7: AspectMenu(); break;
        case 8: ToggleSafe(); break;
        case 9: SetTool(kExport); break;
        }
    }

    // ================================================================================== drag and drop from Explorer
    struct DropTgt final : IDropTarget {
        AvEditor* ed;
        LONG refs = 1;
        bool files = false;
        explicit DropTgt(AvEditor* e) : ed(e) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** p) override {
            if (id == IID_IUnknown || id == IID_IDropTarget) { *p = static_cast<IDropTarget*>(this); AddRef(); return S_OK; }
            *p = nullptr; return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
        ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&refs); if (!r) delete this; return r; }
        HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* d, DWORD, POINTL pt, DWORD* eff) override {
            FORMATETC f{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            files = d && d->QueryGetData(&f) == S_OK;
            return DragOver(0, pt, eff);
        }
        HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL pt, DWORD* eff) override {
            *eff = files && ed ? (*eff & DROPEFFECT_COPY) : DROPEFFECT_NONE;
            if (ed && !ed->DropHover(ed->ScreenToCanvas(pt), *eff != DROPEFFECT_NONE)) *eff = DROPEFFECT_NONE;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE DragLeave() override { if (ed) ed->DropHover({}, false); return S_OK; }
        HRESULT STDMETHODCALLTYPE Drop(IDataObject* d, DWORD, POINTL pt, DWORD* eff) override {
            bool copy = (*eff & DROPEFFECT_COPY) != 0;
            *eff = DROPEFFECT_NONE;
            if (!ed || !d) return S_OK;
            ed->DropHover({}, false);
            if (!copy || !files || ed->DropSiteAt(ed->ScreenToCanvas(pt)).blocked) return S_OK;
            FORMATETC f{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            STGMEDIUM m{};
            if (d->GetData(&f, &m) != S_OK) return S_OK;
            auto list = filedrag::ReadPaths(static_cast<HDROP>(m.hGlobal));
            ReleaseStgMedium(&m);
            if (!list.empty()) { *eff = DROPEFFECT_COPY; ed->OnDropFiles(list, ed->ScreenToCanvas(pt)); }
            return S_OK;
        }
    };

    D2D1_POINT_2F ScreenToCanvas(POINTL sp) const {
        POINT p{sp.x, sp.y};
        ScreenToClient(Hwnd(), &p);
        return {p.x / Scale() - canvasOrg_.x, p.y / Scale() - canvasOrg_.y};
    }

    bool DropHover(D2D1_POINT_2F pt, bool over) {
        if (over && pt.y >= ruler_.top && pt.x >= ruler_.left && pt.x <= ruler_.right) EdgeScroll(pt.x);
        DropSite d = over ? DropSiteAt(pt) : DropSite{};
        bool redraw = !dropHint_.empty() || hoverRow_ >= 0 || dropInsert_ >= 0 || dropInsertSingle_ >= 0 || over;
        dropHint_.clear();
        if (over && !IsAudioFile()) {
            const auto* row = d.row >= 0 && d.row < (int)ed_.tr.tracks.size() ? &ed_.tr.tracks[d.row] : nullptr;
            if (d.blocked) dropHint_ = row && row->locked ? row->name + L" is locked" : L"Choose an available track";
            else if (row) dropHint_ = row->name + L"  ·  Drop at " + TimeText(d.at);
            else if (d.insert < 0) dropHint_ = L"New layer at " + TimeText(d.at);
            else if (d.inside >= 0) dropHint_ = L"Insert or replace on main track at " + TimeText(d.at);
            else if (d.padUntil >= 0) dropHint_ = L"Leave a gap and insert at " + TimeText(d.at);
            else if (d.insert == int(ed_.clips.size())) dropHint_ = L"Append to main track";
            else dropHint_ = L"Insert on main track at " + TimeText(d.at);
        }
        hoverRow_ = d.row;
        hoverAt_ = d.at;
        dropInsert_ = Multi() ? d.insert : -1;
        dropInsertSingle_ = Multi() ? -1 : d.insert;
        if (redraw) Invalidate();
        return over && !d.blocked;
    }
    int hoverRow_ = -1;
    double hoverAt_ = 0;
    int dropInsertSingle_ = -1;

    void RegisterDrop() {
        if (dropRegistered_ || !Hwnd()) return;
        dropRegistered_ = true;
        dropTgt_ = new DropTgt(this);
        if (FAILED(RegisterDragDrop(Hwnd(), dropTgt_))) { dropTgt_->ed = nullptr; dropTgt_->Release(); dropTgt_ = nullptr; AcceptFileDrops(); }
    }

    // ================================================================================== panel (sequence mode)
    void InsertControls(Panel& p, bool room) {
        p.Buttons({{0, L"Append…", [this] { AskAddClips(false); }, false, room, L"Add media at the end of the main track"},
                   {0, L"Insert at playhead…", [this] { AskAddClips(true); }, false, room, L"Split here and insert media on the main track"}});
    }
    void PanelClips(Panel& p) {
        int n = (int)ed_.clips.size();
        const Clip* c = SelClip();
        const bool room = n < kMaxClips && TracksUsable();
        if (IsAudioFile()) {
            p.Section(L"Clips");
            p.Readouts({{L"Clips", std::to_wstring(n)}, {L"Duration", TimeText(Dur())}});
            if (!SelClip()) p.Label(L"Select a clip to duplicate or delete it.");
            p.Buttons({ActionButton(Intent::Add),
                       {0, L"Insert at playhead", [this] { AskAddClips(true); }, false, room, L"Split the clip under the playhead and put new clips there (" + keys::First(L"edit.insert_clip") + L")"}});
            p.Buttons({ActionButton(Intent::Split),
                       {ui::Icon::Copy, L"Duplicate", [this] { DuplicateClip(); }, false, c != nullptr && room, L"Duplicate the selected clip (" + keys::First(L"edit.duplicate") + L")"},
                       ActionButton(Intent::Delete)});
            p.Toggle(L"Snapping", snapOn_, [this](bool on) { snapOn_ = on; CfgSetInt(L"edit.av.snap", on ? 1 : 0); });
        } else {
            if (selJoint_ >= 1 && selJoint_ < n) { PanelTransition(p); return; }
            p.Section(c ? SelectionCaption() : L"Main track");
            if (c && !MainGroup()) {
                p.Buttons({{0, L"Clip settings", [this] { ShowTarget(kClip); }, false, !c->gap},
                           {ui::Icon::Copy, L"Duplicate", [this] { DuplicateClip(); }, false, room}});
            }
            InsertControls(p, room);
        }
        if (MainGroup()) {
            p.Label(Format(L"%zu clips selected", selectedMain_.size()), false);
            p.Buttons({{ui::Icon::Left, L"Move left", [this] { StepMainGroup(-1); }},
                       {ui::Icon::Right, L"Move right", [this] { StepMainGroup(1); }}});
            p.Buttons({{0, L"Leave gaps", [this] { LeaveGap(); }},
                       {0, L"Select only this clip", [this] { selectedMain_.clear(); RebuildPanel(); Invalidate(); }}});
            return;
        }
        if ((!c && selJoint_ < 0) || IsAudioFile()) p.Label(L"Ctrl-click for separate clips or Shift-click for a range. Alt-drag a join to roll it.");
        if (c && c->gap) {
            p.Section(L"Selected gap");
            p.Numbers({{L"Length", c->Len(), FrameDur(), 86400, 3, L"s", [this](double v) {
                SetClipField(L"Gap length", [this, v](Clip& x) { x.out = SnapFrame(v); });
            }, FrameDur()}});
            p.Buttons({{ui::Icon::Delete, L"Close gap", [this] { DeleteSelected(); }, false, n > 1}});
        } else if (c) {
            const Source& s = Src(c->src);
            int k = ed_.ClipIndex(c->id);
            p.Section(L"Selected clip");
            std::wstring kind = s.image ? L"picture" : s.seq ? L"image sequence" : s.hasVideo ? L"video" : L"sound";
            p.Label(NameOf(s.path) + L" · " + kind + L" · " + TimeText(c->Len()), false);
            if (c->src >= 0 && c->src < (int)media_.size() && media_[c->src].missing) {
                p.Label(L"The file is missing.", false);
                int src = c->src;
                p.Buttons({{0, L"Relink…", [this, src] { AskRelink(src); }, true, true, L"Point the clip at the file in its new place"}});
            }
            if (s.image) {
                p.Numbers({{L"Length", c->Len(), 0.1, 3600, 1, L"s", [this](double v) { SetClipField(L"Picture length", [v](Clip& x) { x.out = x.in + v * x.speed; }); }, 0.5}});
            } else {
                double fd = 1.0 / std::max(1.0, SrcFps(s));
                p.Numbers({{L"Start", c->in, 0, std::max(0.0, s.duration), 2, L"s", [this, fd](double v) { SetClipField(L"Trim clip", [v, fd](Clip& x) { x.in = std::min(v, x.out - fd); }); }, 0.1},
                           {L"End", c->out, 0, std::max(0.0, s.duration), 2, L"s", [this, fd](double v) { SetClipField(L"Trim clip", [v, fd](Clip& x) { x.out = std::max(v, x.in + fd); }); }, 0.1}});
            }
            if (s.hasVideo) {
                int fit = c->fit >= 0 ? c->fit : ed_.seq.fit;
                p.Segmented(!IsAudioFile() && c->fit < 0 ? L"Frame fit (from project)" : L"In the frame", {{0, L"Fit", L"Show all of it (bars where it does not fill)"}, {0, L"Fill", L"Cover the frame (crops the edges)"},
                                              {0, L"Stretch", L"Distort to the frame"}},
                            fit, [this](int i) { SetClipField(L"Clip fit", [i](Clip& x) { x.fit = i; }); });
                if (c->fit >= 0 && !IsAudioFile())
                    p.Buttons({{0, L"Use project fit", [this] { SetClipField(L"Use project fit", [](Clip& x) { x.fit = -1; }); }}});
            }
            p.Buttons({{ui::Icon::Left, L"Move left", [this, k] { MoveClip(k, k - 1); }, false, k > 0, L"Swap with the clip before"},
                       {ui::Icon::Right, L"Move right", [this, k] { MoveClip(k, k + 1); }, false, k + 1 < n, L"Swap with the clip after"}});
        }
        if (selJoint_ >= 1 && selJoint_ < n) PanelTransition(p);
        else if (n > 1) p.Label(L"Click the diamond between two clips to add a transition (" + keys::First(L"edit.transition") + L" at the playhead).");
        PanelSequence(p);
    }

    void PanelTransition(Panel& p) {
        int j = selJoint_;
        const Transition tr = ed_.clips[j].tin;
        p.Section(L"Transition");
        std::vector<std::wstring> kinds;
        for (int k = 0; k < kTransCount; ++k) kinds.push_back(TransName(k));
        p.Dropdown(L"Transition", kinds, tr.kind, [this, j](int k) { SetTransition(j, k, ed_.clips[j].tin.len); RebuildPanel(); });
        if (tr.On()) {
            p.Slider(L"Length", 0.2f, 2.f, (float)tr.len, [](float v) { return Fmt(v, 1) + L" s"; },
                     [this, j](float v, bool) { SetTransition(j, ed_.clips[j].tin.kind, std::round(v * 10) / 10); }, 0.1f, 0.5f);
            p.Buttons({{0, L"Apply to all joints", [this, j] { SetTransition(j, ed_.clips[j].tin.kind, ed_.clips[j].tin.len, true); RebuildPanel(); }, false, true,
                        L"The same transition between every two clips"},
                       {ui::Icon::Play, L"Preview transition", [this, j] { PreviewTransition(j); }, false, true, L"Play the two seconds before and after it"}});
            p.Label(L"The timeline keeps its length: the transition overlaps both clips by half its length each.");
        }
    }

    static const std::vector<std::pair<const wchar_t*, std::pair<int, int>>>& SeqShapes() {
        static const std::vector<std::pair<const wchar_t*, std::pair<int, int>>> s = {
            {L"Like the first clip", {0, 0}}, {L"16:9 landscape", {16, 9}}, {L"9:16 vertical", {9, 16}}, {L"1:1 square", {1, 1}},
            {L"4:5 portrait", {4, 5}}, {L"4:3", {4, 3}}, {L"21:9 wide", {21, 9}}};
        return s;
    }

    void PanelSequence(Panel& p) {
        if (!AnyVideo()) return;
        p.Section(L"Sequence");
        int W, H; double F;
        SequenceFormat(srcs_, ed_, W, H, F);
        const auto& shapes = SeqShapes();
        int shape = 0;
        if (ed_.seq.w > 0)
            for (size_t i = 1; i < shapes.size(); ++i)
                if (std::abs(W * shapes[i].second.second - H * shapes[i].second.first) <= std::max(W, H) / 50) { shape = (int)i; break; }
        std::vector<std::wstring> so;
        for (auto& s : shapes) so.push_back(s.first);
        p.Dropdown(L"Shape", so, shape, [this](int i) { SetSeqShape(i, -1); });
        auto size = [this, W, H](bool width, double value) {
            int side = std::clamp((int)std::round(value), 16, 8192) & ~1;
            int w = width ? side : W, h = width ? H : side;
            if (int64_t(w) * h > 4096LL * 4096) { Note(L"Choose a smaller canvas", true); return; }
            Change(L"Canvas dimensions", [w, h](Edits& e) { e.seq.w = w; e.seq.h = h; });
        };
        p.Numbers({{L"Width", double(W), 16, 8192, 0, L"px", [size](double n) { size(true, n); }, 2},
                   {L"Height", double(H), 16, 8192, 0, L"px", [size](double n) { size(false, n); }, 2}});
        static const int sides[] = {0, 2160, 1440, 1080, 720, 480};
        int side = 0, cur = std::min(W, H);
        if (ed_.seq.w > 0) for (int i = 1; i < 6; ++i) if (sides[i] == cur) side = i;
        p.Dropdown(L"Size", {L"Like the first clip", L"2160p (4K)", L"1440p", L"1080p", L"720p", L"480p"}, side, [this](int i) { SetSeqShape(-1, i); });
        static const double rates[] = {0, 23.976, 24, 25, 29.97, 30, 50, 60};
        int rsel = 0;
        if (ed_.seq.fps > 0) for (int i = 1; i < 8; ++i) if (std::fabs(rates[i] - ed_.seq.fps) < 0.01) rsel = i;
        p.Dropdown(L"Frame rate", {L"Like the first clip", L"23.976 fps", L"24 fps", L"25 fps", L"29.97 fps", L"30 fps", L"50 fps", L"60 fps"}, rsel,
                   [this](int i) { double f = rates[i]; Change(L"Sequence frame rate", [f](Edits& e) { e.seq.fps = f; }); });
        p.Label(Format(L"%d × %d · ", W, H) + Fmt(F, std::fabs(F - std::round(F)) < 0.01 ? 0 : 3) + L" fps", false);
        p.Segmented(L"Clips that don't fit", {{0, L"Fit", L"Bars where the shape differs"}, {0, L"Fill", L"Crop to fill the frame"}, {0, L"Stretch", L"Distort"}},
                    ed_.seq.fit, [this](int i) { Change(L"Sequence fit", [i](Edits& e) { e.seq.fit = i; }); });
        p.Segmented(L"Bars", {{0, L"Colour", L"A solid colour"}, {0, L"Blurred", L"A blurred copy of the clip (good for vertical video)"}},
                    ed_.seq.bg, [this](int i) { Change(L"Background", [i](Edits& e) { e.seq.bg = i; }); });
        if (ed_.seq.bg == 0)
            p.Swatches(L"Colour", {Rgb(0x000000), Rgb(0xFFFFFF), Rgb(0x202020), Rgb(0x1B5FDB)}, Rgb(ed_.seq.color),
                       [this](D2D1_COLOR_F c, bool fin) { if (fin) { uint32_t v = ToRgb(c); Change(L"Background colour", [v](Edits& e) { e.seq.color = v; }); } });
    }

    // shape: index into SeqShapes (-1 keep), side: index of the size list (-1 keep).
    void SetSeqShape(int shape, int sideIdx) {
        static const int sides[] = {0, 2160, 1440, 1080, 720, 480};
        int W, H; double F;
        SequenceFormat(srcs_, ed_, W, H, F);
        Edits probe = ed_;
        probe.seq.w = probe.seq.h = 0;
        int W0, H0; double F0;
        SequenceFormat(srcs_, probe, W0, H0, F0);   // the first clip's own size
        const auto& shapes = SeqShapes();
        int a = 0, b = 0;
        if (shape > 0) { a = shapes[shape].second.first; b = shapes[shape].second.second; }
        else if (shape < 0 && ed_.seq.w > 0) { a = W; b = H; }
        else if (shape == 0) { a = 0; b = 0; }
        int side = sideIdx > 0 ? sides[sideIdx] : sideIdx == 0 ? std::min(W0, H0) : std::min(W, H);
        int nw = 0, nh = 0;
        if (a > 0 && b > 0) {
            if (a >= b) { nh = side; nw = int(std::lround(double(side) * a / b / 2)) * 2; }
            else { nw = side; nh = int(std::lround(double(side) * b / a / 2)) * 2; }
        } else if (sideIdx > 0) {   // the first clip's shape at another size
            if (W0 >= H0) { nh = side; nw = int(std::lround(double(side) * W0 / H0 / 2)) * 2; }
            else { nw = side; nh = int(std::lround(double(side) * H0 / W0 / 2)) * 2; }
        }
        Change(L"Sequence size", [nw, nh](Edits& e) { e.seq.w = nw; e.seq.h = nh; });
    }

    // ================================================================================== tests
    std::wstring ClipsTestCommand(const std::wstring& cmd, const std::wstring& arg, const std::function<double(size_t)>& num) {
        auto rest = [&](size_t skip) {   // the argument text after `skip` words (paths may contain spaces)
            size_t p = 0;
            for (size_t i = 0; i < skip; ++i) { p = arg.find_first_not_of(L' ', p); if (p == std::wstring::npos) return std::wstring(); p = arg.find(L' ', p); if (p == std::wstring::npos) return std::wstring(); }
            p = arg.find_first_not_of(L' ', p);
            return p == std::wstring::npos ? std::wstring() : arg.substr(p);
        };
        auto probeAdd = [&](const std::wstring& path, int where) {
            Probed p;
            p.path = path;
            p.ok = ProbeClipFile(path, p.s, p.err, [] { return false; });
            size_t before = ed_.clips.size(), items = ed_.tr.items.size();
            if (!InsertProbed({p}, where)) return std::wstring(L"FAIL add ") + (p.ok ? L"" : p.err);
            return Format(L"clips %zu -> %zu, items %zu, total %.3f", before, ed_.clips.size(), ed_.tr.items.size() - items + items, Dur());
        };
        if (cmd == L"add_clip") {   // add_clip <path>  (at the end)
            std::wstring path = rest(0);
            return probeAdd(path, -1);
        }
        if (cmd == L"add_clip_at") return probeAdd(rest(1), (int)num(0));   // add_clip_at <index> <path>
        if (cmd == L"insert_clip") return probeAdd(rest(0), -2);              // at the playhead
        if (cmd == L"move_clip") { bool ok = MoveClip((int)num(0), (int)num(1)); return ok ? L"moved" : L"FAIL move"; }
        if (cmd == L"pick_main") {
            int k = int(num(0));
            if (!Multi() || k < 0 || k >= int(ed_.clips.size())) return L"FAIL invalid clip";
            PickMain(k, num(1) == 1, num(1) == 2);
            RebuildPanel(); Invalidate();
            return Format(L"main selected %zu", MainGroup() ? selectedMain_.size() : size_t(selClip_ != 0));
        }
        if (cmd == L"move_main_group") return MainGroup() && MoveGroupTo(int(num(0))) ? L"moved" : L"FAIL no group";
        if (cmd == L"main_order") {
            std::wstring list;
            for (auto& c : ed_.clips) list += Format(L" %d%s", c.id, MainSelected(c.id) ? L"*" : L"");
            return L"order" + list;
        }
        if (cmd == L"select_clip") { int i = (int)num(0); if (i < 0 || i >= (int)ed_.clips.size()) return L"FAIL no clip"; selectedMain_.clear(); PickMain(i, false, false); SetTool(kTrim); RebuildPanel(); Invalidate(); return Format(L"selected clip %d", i); }
        if (cmd == L"select_joint") { selJoint_ = (int)num(0); selClip_ = 0; SetTool(kTrim); RebuildPanel(); Invalidate(); return Format(L"joint %d", selJoint_); }
        if (cmd == L"dup_clip") { int i = (int)num(0); if (i >= 0 && i < (int)ed_.clips.size()) selClip_ = ed_.clips[i].id; DuplicateClip(); return Format(L"clips %zu", ed_.clips.size()); }
        if (cmd == L"delete_clip") { int i = (int)num(0); if (i < 0 || i >= (int)ed_.clips.size()) return L"FAIL no clip"; selClip_ = ed_.clips[i].id; DeleteClip(); return Format(L"clips %zu", ed_.clips.size()); }
        if (cmd == L"transition") {   // transition <joint> <none|dissolve|black|white|slide|wipe> <len>
            std::vector<std::wstring> names = {L"none", L"dissolve", L"black", L"white", L"slide", L"wipe"};
            std::wstring k = rest(1);
            k = k.substr(0, k.find(L' '));
            int kind = -1;
            for (size_t i = 0; i < names.size(); ++i) if (k == names[i]) kind = (int)i;
            if (kind < 0) return L"FAIL kind " + k;
            std::wstring lw = rest(2);
            double len = lw.empty() ? 0.5 : wcstod(lw.c_str(), nullptr);
            if (!(len > 0)) len = 0.5;
            if ((int)num(0) < 0) { SetTransition(1, kind, len, true); return L"transitions on all joints"; }
            SetTransition((int)num(0), kind, len);
            return Format(L"transition %d %s %.2f", (int)num(0), TransName(kind), len);
        }
        if (cmd == L"preview_transition") { PreviewTransition((int)num(0)); return L"preview started"; }
        if (cmd == L"end_preview") { EndTransitionPreview(); return L"preview ended"; }
        if (cmd == L"clip_fit") { int i = (int)num(0), f = (int)num(1); Change(L"Clip fit", [i, f](Edits& e) { if (i >= 0 && i < (int)e.clips.size()) e.clips[i].fit = f; }); return L"ok"; }
        if (cmd == L"clip_len") { int i = (int)num(0); double l = num(1); Change(L"Picture length", [i, l](Edits& e) { if (i >= 0 && i < (int)e.clips.size()) e.clips[i].out = e.clips[i].in + l; }); return Format(L"total %.3f", Dur()); }
        if (cmd == L"clip_prop") {   // clip_prop <i> <vol|mute|speed|fadein|fadeout|rot> <v>   (model fields part B will expose)
            int i = (int)num(0);
            std::wstring k = rest(1); k = k.substr(0, k.find(L' '));
            double v = wcstod(rest(2).c_str(), nullptr);   // (num() counts numbers only: the key is a word)
            Change(L"Clip " + k, [=](Edits& e) {
                if (i < 0 || i >= (int)e.clips.size()) return;
                Clip& c = e.clips[i];
                if (k == L"vol") c.volDb = v; else if (k == L"mute") c.mute = v != 0; else if (k == L"speed") c.speed = v;
                else if (k == L"fadein") c.fadeIn = v; else if (k == L"fadeout") c.fadeOut = v; else if (k == L"rot") c.rot = (int)v;
            });
            return L"ok";
        }
        if (cmd == L"seq") {   // seq <w> <h> <fps> [fit] [bg] [#color]
            int w = (int)num(0), h = (int)num(1);
            double f = num(2), fit = num(3), bg = num(4);
            size_t hp = arg.find(L'#');
            uint32_t col = hp != std::wstring::npos ? wcstoul(arg.c_str() + hp + 1, nullptr, 16) : ed_.seq.color;
            Change(L"Sequence", [=](Edits& e) {
                e.seq.w = w > 0 ? w : 0; e.seq.h = h > 0 ? h : 0; e.seq.fps = f > 0 ? f : 0;
                if (fit == fit) e.seq.fit = (int)fit;
                if (bg == bg) e.seq.bg = (int)bg;
                e.seq.color = col;
            });
            return L"sequence " + SeqFormatText();
        }
        if (cmd == L"alt") { testAlt_ = num(0) != 0; return testAlt_ ? L"alt held" : L"alt released"; }   // Alt for the next trim drags
        if (cmd == L"snapping") { snapOn_ = num(0) != 0; return snapOn_ ? L"snapping on" : L"snapping off"; }
        if (cmd == L"simulate_missing") {   // the file of source i "moved away" (tests the relink path without touching files)
            int i = (int)num(0);
            if (i < 0 || i >= (int)srcs_.size()) return L"FAIL no source";
            srcs_[i].path += L".moved-away";
            missingCheckedAt_ = 0;
            CheckMissing();
            RebuildPanel(); Invalidate();
            return L"source " + std::to_wstring(i) + L" missing=" + std::to_wstring(i < (int)media_.size() && media_[i].missing);
        }
        if (cmd == L"relink") {
            int i = (int)num(0);
            if (i < 0 || i >= (int)srcs_.size()) return L"FAIL no source";
            RelinkFile(srcs_[i].path, rest(1));
            return L"relinking";
        }
        if (cmd == L"drop_choice") { testInsertMode_ = (int)num(0); return L"drop mode"; }
        if (cmd == L"drop" || cmd == L"drop_hint") {   // drop <u> <v> <path>: files dropped at a point of the timeline area
            D2D1_RECT_F a = tl_;
            D2D1_POINT_2F pt{a.left + float(num(0)) * (a.right - a.left), a.top + float(num(1)) * (a.bottom - a.top)};
            const bool accepted = DropHover(pt, true);
            if (cmd == L"drop_hint") {
                auto hint = dropHint_;
                DropHover({}, false);
                if (!dropHint_.empty()) return L"FAIL stale drop feedback";
                return (accepted ? L"accept " : L"reject ") + hint;
            }
            int line = Multi() ? dropInsert_ : dropInsertSingle_;
            std::vector<std::wstring> files;
            std::wstring paths = rest(2);
            for (size_t b = 0; b < paths.size();) {
                size_t end = paths.find(L'|', b);
                files.push_back(paths.substr(b, end - b));
                if (end == std::wstring::npos) break;
                b = end + 1;
            }
            OnDropFiles(files, pt);
            return Format(L"dropped at %d", line);
        }
        if (cmd == L"clippos") {   // clippos <i>: u of the clip's start / end and v of V1, as fractions of the timeline
            int i = (int)num(0);
            if (i < 0 || i > (int)ed_.clips.size()) return L"FAIL no clip";
            float W = tl_.right - tl_.left, H = tl_.bottom - tl_.top;
            float x0 = TimeToX(ClipStartT(i)), x1 = i < (int)ed_.clips.size() ? TimeToX(ClipStartT(i) + ed_.clips[i].Len()) : x0;
            float top = film_.bottom > film_.top ? film_.top : wave_.top;
            return Format(L"%.4f %.4f %.4f %.4f", (x0 - tl_.left) / W, (x1 - tl_.left) / W, ((top + wave_.bottom) / 2 - tl_.top) / H, (top + 12 - tl_.top) / H);
        }
        if (cmd == L"clips") return ClipsText();
        if (cmd == L"edl") return Utf8ToWide(Url().c_str());
        if (cmd == L"memtrim") { TrimThumbMemory(); return L"trimmed"; }
        if (cmd == L"thumbmem") {
            size_t total = 0;
            for (size_t i = 1; i < media_.size(); ++i) { std::lock_guard<std::mutex> l(media_[i].sh->mx); for (auto& t : media_[i].sh->thumbs) total += t.size(); }
            return Format(L"thumb bytes %zu over %zu sources", total, media_.size());
        }
        if (cmd == L"expect:clips" || cmd == L"clipcount")
            return (int)ed_.clips.size() == (int)num(0) ? L"PASS clips " + std::to_wstring(ed_.clips.size()) : L"FAIL clips " + std::to_wstring(ed_.clips.size());
        if (cmd == L"expect:seqlen") return std::fabs(Dur() - num(0)) < 0.02 ? L"PASS seqlen " + Fmt(Dur(), 3) : L"FAIL seqlen " + Fmt(Dur(), 3);
        if (cmd == L"expect:multi") return (ed_.multi ? 1 : 0) == (int)num(0) ? L"PASS multi" : L"FAIL multi " + std::to_wstring(ed_.multi);
        if (cmd == L"expect:proxies") {
            int want = 0, have = 0;
            for (size_t i = 0; i < srcs_.size(); ++i) {
                bool used = false;
                for (auto& c : ed_.clips) if (c.src == (int)i) used = true;
                if (!used || !NeedsProxy(srcs_[i])) continue;
                ++want;
                if (i < media_.size() && !media_[i].proxy.empty()) ++have;
            }
            return want == have ? Format(L"PASS proxies %d", have) : Format(L"FAIL proxies %d/%d", have, want);
        }
        return {};
    }

    std::wstring ClipsText() const {
        std::wstring s = Format(L"multi=%d total=%.3f seq=", ed_.multi, Dur()) + SeqFormatText();
        double t = 0;
        for (auto& c : ed_.clips) {
            s += Format(L" [#%d src%d %s %.3f-%.3f @%.3f len %.3f", c.id, c.src, NameOf(Src(c.src).path).c_str(), c.in, c.out, t, c.Len());
            if (c.tin.On()) s += Format(L" tin %s %.2f", TransName(c.tin.kind), c.tin.len);
            if (c.fit >= 0) s += Format(L" fit%d", c.fit);
            if (c.speed != 1) s += L" " + Fmt(c.speed, 2) + L"x";
            if (c.reverse) s += L" rev";
            if (c.look.On()) s += L" look";
            if (c.kb.on) s += L" kb";
            if (c.mute) s += L" mute";
            if (c.rot) s += Format(L" rot%d", c.rot);
            s += L"]";
            t += c.Len();
        }
        return s;
    }

    // ================================================================================== close
    void StopClips() {
        if (!clockPath_.empty()) DeleteFileW(clockPath_.c_str());
        if (dropTgt_) {
            if (Hwnd()) RevokeDragDrop(Hwnd());
            dropTgt_->ed = nullptr;
            dropTgt_->Release();
            dropTgt_ = nullptr;
        }
        for (auto& m : media_) if (!m.proxy.empty()) DeleteFileW(m.proxy.c_str());
        DropLight();
        if (!transPreview_.empty()) DeleteFileW(transPreview_.c_str());
        transPreview_.clear();
        media_.clear();
        media_.shrink_to_fit();
        clipWave_.clear();
        blur_.Reset();
    }
