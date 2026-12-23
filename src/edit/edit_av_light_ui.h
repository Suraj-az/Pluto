// Pluto - Quick Edit video editor: light copies of heavy clips. Members of AvEditor (edit_av.cpp includes this INSIDE the class).
//
// Going back and forth in 4K footage means decoding up to a whole group of large pictures for every step. When that turns out to be
// slow, the clip is copied once in the background to a small video with a full picture every few frames, and the player shows that
// one. The copy has the times of the original's frames, so nothing else changes: cuts, frames and exports are the original's.
    struct Light { std::wstring from, file; bool busy = false, failed = false; };
    std::map<int, Light> light_;            // by source
    int lightMode_ = 0;                     // 0 when scrubbing is slow, 1 for every heavy clip, 2 never
    bool lightWaiting_ = false;             // one is ready, but the video is playing or being scrubbed
    std::deque<double> lately_;             // how long the last seeks took, ms
    static constexpr double kSlowSeek = 180;

    static bool Heavy(const Source& s) {
        return s.hasVideo && !s.image && !s.seq && !s.alphaFormat && int64_t(s.width) * s.height >= 3'600'000 && s.duration >= 1 && s.duration <= 2700;
    }
    // The light copy the player should use for a source, "" = the file itself.
    std::wstring LightOf(int src) const {
        if (lightMode_ == 2 || src < 0 || src >= (int)srcs_.size()) return {};
        auto it = light_.find(src);
        return it != light_.end() && !it->second.busy && it->second.from == srcs_[src].path ? it->second.file : std::wstring();
    }
    int SourceNow() const {
        if (!ed_.multi) return srcs_.empty() ? -1 : 0;
        const int k = ed_.ClipAt(CurTime());
        return k >= 0 && !ed_.clips[k].gap && !GoneClip(ed_.clips[k]) ? ed_.clips[k].src : -1;
    }
    void SeekTook(double ms) {
        lately_.push_back(ms);
        while (lately_.size() > 6) lately_.pop_front();
        if (lightMode_ || lately_.size() < 4) return;
        std::vector<double> v(lately_.begin(), lately_.end());
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        if (v[v.size() / 2] >= kSlowSeek) MakeLight(SourceNow());
    }
    void SetLightMode(int mode) {
        lightMode_ = mode;
        if (mode == 1) for (int i = 0; i < (int)srcs_.size(); ++i) MakeLight(i);
        TakeLight();
        Invalidate();
    }
    void TakeLight() {
        if (!player_.St().paused || drag_ != Drag::None || !transPreview_.empty() || releasing_) { lightWaiting_ = true; return; }
        lightWaiting_ = false;
        SyncPlayer();
    }
    void MakeLight(int src) {
        if (closed_ || !probed_ || src < 0 || src >= (int)srcs_.size() || !Heavy(srcs_[src]) || animationPreview_ || FfmpegExe().empty()) return;
        const Source s = srcs_[src];
        Light& l = light_[src];
        if (l.busy || (l.from == s.path && (l.failed || !l.file.empty()))) return;
        // At most 1.5 MB a second. It is only a convenience, so it never takes a noticeable part of the disk.
        const double bytes = s.duration * 1'500'000;
        ULARGE_INTEGER room{};
        if (!GetDiskFreeSpaceExW(TempDir().c_str(), &room, nullptr, nullptr) || bytes * 8 > double(room.QuadPart)) return;
        if (!l.file.empty()) DeleteFileW(l.file.c_str());
        l = {s.path, {}, true, false};
        std::wstring out = TempDir() + Format(L"\\light-%lu-%d.mp4", GetCurrentProcessId(), ++proxySeq_);
        auto stop = bgStop_;
        auto running = bgRunning_;
        ++*running;
        if (!lightMode_) Note(L"Making a light copy of " + NameOf(s.path) + L" to make moving through it smooth");
        QueueMediaWork([this, s, src, out, stop, running] {
            const double t0 = NowMs(), k = std::min(1.0, 1280.0 / std::max(s.width, s.height));
            const int w = std::max(2, int(std::lround(s.width * k / 2)) * 2), h = std::max(2, int(std::lround(s.height * k / 2)) * 2);
            ProcResult r;
            for (bool gpu : {true, false}) {
                std::vector<std::wstring> a = {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y"};
                if (gpu) { a.push_back(L"-hwaccel"); a.push_back(L"auto"); }
                for (auto* x : {L"-i", s.path.c_str(), L"-map", L"0:v:0", L"-map", L"0:a:0?", L"-sn", L"-dn", L"-vf"}) a.push_back(x);
                a.push_back(Format(L"scale=%d:%d:flags=bilinear,format=%s", w, h, s.bits > 8 || s.wideGamut ? L"yuv420p10le" : L"yuv420p"));
                for (auto* x : {L"-fps_mode", L"passthrough", L"-c:v", L"libx264", L"-preset", L"ultrafast", L"-crf", L"22", L"-maxrate", L"10M", L"-bufsize", L"20M", L"-g", L"10", L"-bf", L"0",
                                L"-threads", L"6", L"-video_track_timescale", L"90000", L"-c:a", L"aac", L"-b:a", L"160k", L"-f", L"mp4"}) a.push_back(x);
                a.push_back(out);
                r = RunProcess(FfmpegExe(), a, nullptr, [stop] { return stop->load(); });
                if (r.Ok() || r.cancelled) break;
            }
            const bool ok = r.Ok();
            if (!ok || stop->load()) DeleteFileW(out.c_str());
            if (!ok && !r.cancelled) Log(L"edit.av: no light copy: %s", ReadableError(r.errTail).c_str());
            if (ok) Log(L"edit.av: light copy of source %d (%.0f s) in %.0f ms", src, s.duration, NowMs() - t0);
            if (!stop->load()) Post([this, src, ok, out, from = s.path] {
                if (closed_) { DeleteFileW(out.c_str()); return; }
                Light& l = light_[src];
                l.busy = false;
                l.failed = !ok;
                if (!ok) return;
                l.file = out;
                if (src < (int)srcs_.size() && srcs_[src].path != from) return;
                lately_.clear();
                TakeLight();
            });
            --*running;
        });
    }
    void DropLight() {
        for (auto& [i, l] : light_) if (!l.file.empty()) DeleteFileW(l.file.c_str());
        light_.clear();
    }
    std::wstring LightState() const {
        std::wstring s = Format(L"light mode=%d waiting=%d", lightMode_, int(lightWaiting_));
        for (auto& [i, l] : light_) s += Format(L" #%d=%s", i, l.busy ? L"busy" : l.failed ? L"failed" : l.file.empty() ? L"none" : L"ready");
        return s + (loadedUrl_.find("light-") != std::string::npos ? L" playing" : L"");
    }
