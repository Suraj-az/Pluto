// Pluto - Quick Edit video editor (2.2 part B): the Clip tool (speed, reverse, freeze frame, look, zoom / pan, sound,
// detach audio), markers, the project shape in the timeline header + safe-area guides, auto ducking, voice-over and
// autosave. NOT a standalone header: edit_av.cpp includes it INSIDE `class AvEditor` (members only).
//
//   - Every per-clip change goes through ChangeSeq: the first one turns the single-file timeline into a row of clips
//     (EnterSequence), so the export's sequence graph applies it and the preview shows it.
//   - Preview of the per-clip settings: speed / reverse = a rendered copy of the clip in the EDL (renders_, one ffmpeg at a
//     time on a worker); look = three Direct2D colour matrices (the export's exact steps, ComputeLook); rotation, fades
//     and zoom / pan = transforms / a black veil in DrawSequenceFrame; volume / mute = the player's volume per clip.
//   - Ducking: SpeechCurve() turns the waveform analysis (main clips + items marked as voice) into "speech here" (0..1,
//     100 per second); the export and the preview's audio stem multiply ducked items with the same gain curve.
//   - Autosave: a sidecar (edit_av_project.cpp) written on a worker 1.5 s after each change while the edit is unsaved;
//     a .lock file (deleted by Windows when the process ends) tells a crash from another open window.

    // ================================================================================== state
    struct ClipRender { std::wstring path; bool busy = false, failed = false; };
    std::map<std::string, ClipRender> renders_;            // by RenderKey
    bool renderRunning_ = false;
    ComPtr<ID2D1Effect> lookFx_[3], softenFx_, sharpenFx_;
    bool compareLook_ = false;
    bool safeOn_ = true;
    ui::Button aspectB_;
    // voice-over
    std::shared_ptr<VoiceRecorder> vo_ = std::make_shared<VoiceRecorder>();
    std::wstring voInput_, voError_;
    int voPhase_ = 0;                                        // 0 idle, 1 count-in, 2 recording
    double voStartMs_ = 0, voAt_ = 0;
    std::wstring voPath_;
    bool voCountIn_ = true;
    static constexpr UINT_PTR kVoTimer = 0xA7E4, kSaveTimer = 0xA7E5;
    // on-picture drags of the Clip tool
    int kbEdit_ = 0;                                         // 0 start view, 1 end view (zoom / pan)
    D2D1_POINT_2F kbGrab_{};
    float kbGrabX_ = 0, kbGrabY_ = 0;

    static std::map<HWND, AvEditor*>& BTimers() { static std::map<HWND, AvEditor*> m; return m; }
    static void CALLBACK BTimerProc(HWND h, UINT, UINT_PTR id, DWORD) {
        auto it = BTimers().find(h);
        if (it == BTimers().end()) return;
        if (id == kVoTimer) it->second->VoTick();
        else if (id == kSaveTimer) { KillTimer(h, kSaveTimer); it->second->AutosaveNow(); }
    }

    // ================================================================================== helpers
    // A change that may turn the single-file timeline into clips (the playhead keeps its frame).
    bool ChangeSeq(const std::wstring& label, const std::function<void(Edits&)>& f, const std::wstring& merge = {}) {
        bool was = ed_.multi;
        Edits before = ed_;
        double t = CurTime();
        bool ok = Change(label, [&](Edits& e) { EnterSequence(e); f(e); }, merge);
        if (ok && !was && ed_.multi) SeekTo(SourceToSeq(before, t), true);
        return ok;
    }
    // The clip the Clip tool works on: the selected one, else the one under the playhead (single-file: the segment there).
    int ClipToolIndex() const {
        // Layer and group shortcuts must never change an unrelated base clip.
        if (!IsAudioFile() && (selId_ || MainGroup() || selJoint_ >= 0)) return -1;
        if (ed_.multi) {
            int k = ed_.ClipIndex(selClip_);
            return k >= 0 ? k : ed_.ClipAt(CurTime());
        }
        int k = selSeg_ >= 0 && selSeg_ < (int)ed_.clips.size() ? selSeg_ : SegAt(CurTime());
        return k >= 0 ? k : (ed_.clips.empty() ? -1 : 0);
    }
    void SetClipAt(int k, const wchar_t* label, const std::function<void(Clip&)>& f, const wchar_t* merge = L"") {
        if (k < 0 || k >= (int)ed_.clips.size()) { Note(L"Click a clip on the timeline first"); return; }
        int id = ed_.clips[k].id;
        if (ChangeSeq(label, [id, &f](Edits& e) { int i = e.ClipIndex(id); if (i >= 0) f(e.clips[i]); }, merge)) { selClip_ = id; selSeg_ = -1; }
    }
    // Source time shown at timeline time t inside clip k (speed, reverse).
    double SourceTimeIn(int k, double t) const {
        const Clip& c = ed_.clips[k];
        double local = std::clamp(t - (ed_.multi ? ClipStartT(k) : c.in), 0.0, std::max(0.0, ed_.multi ? c.Len() : c.out - c.in));
        double sp = ed_.multi ? c.speed : 1;
        return c.reverse ? c.out - local * sp : c.in + local * sp;
    }

    // The same, but where the frame that is shown there begins (a little before, so that a seek finds it).
    double ShownSourceTime(int k, double t) const {
        const Clip& c = ed_.clips[k];
        const double f = SrcFps(Src(c.src)), at = SourceTimeIn(k, t);
        if (!ed_.multi || f <= 0) return at;
        const double first = std::ceil(c.in * f - 0.01) / f - c.in, half = 0.5 / Fps() * (c.speed > 0 ? c.speed : 1);
        const double before = c.reverse ? at : std::min(at + first + half, c.out);
        return std::max(c.reverse ? 0.0 : c.in - 0.001, (std::ceil(before * f - 0.001) - 1) / f - 0.001);
    }

    // ================================================================================== rendered clips (speed / reverse)
    std::string RenderKey(const Clip& c) const {
        char b[160];
        snprintf(b, sizeof b, "%d|%.5f|%.5f|%.4f|%d|%.3f", c.src, c.in, c.out, c.speed, c.reverse ? 1 : 0, RenderFps());
        return b;
    }
    double RenderFps() const { return std::min(60.0, SeqFps(ed_)); }
    std::wstring RenderOf(const Clip& c) const {
        auto it = renders_.find(RenderKey(c));
        return it != renders_.end() && !it->second.busy ? it->second.path : std::wstring();
    }
    void UpdateRenders() {
        if (!ed_.multi || renderRunning_ || closed_) return;
        for (auto& c : ed_.clips) {
            if (!c.NeedsRender() || Src(c.src).Endless() || GoneClip(c)) continue;
            std::string k = RenderKey(c);
            auto it = renders_.find(k);
            if (it != renders_.end()) continue;
            StartRender(c, k);
            return;   // one at a time: the next starts when this one is done
        }
    }
    void StartRender(const Clip& c, const std::string& key) {
        renders_[key].busy = true;
        renderRunning_ = true;
        Source s = Src(c.src);
        std::wstring out = TempDir() + Format(L"\\clip-%lu-%d.mp4", GetCurrentProcessId(), ++proxySeq_);
        auto stop = bgStop_;
        auto running = bgRunning_;
        ++*running;
        threads_.emplace_back([this, s, c, key, out, stop, running, fps = RenderFps()] {
            double t0 = NowMs();
            std::wstring err;
            ClipRenderSpec spec;
            spec.fps = fps;
            bool ok = RenderClip(s, c, spec, out, [stop] { return stop->load(); }, err);
            if (ok) Log(L"edit.av: clip render %S in %.0f ms", key.c_str(), NowMs() - t0);
            else if (!stop->load()) Log(L"edit.av: clip render failed: %s", err.c_str());
            if (!stop->load()) Post([this, key, out, ok] {
                if (closed_) { DeleteFileW(out.c_str()); return; }
                renderRunning_ = false;
                ClipRender& r = renders_[key];
                r.busy = false;
                r.failed = !ok;
                if (ok) r.path = out;
                SyncPlayer();
                UpdateRenders();
                Invalidate();
            });
            else DeleteFileW(out.c_str());
            --*running;
        });
    }
    int RendersPending() const {
        int n = 0;
        for (auto& c : ed_.clips) if (c.NeedsRender() && !Src(c.src).Endless() && RenderOf(c).empty()) ++n;
        return n;
    }

    // ================================================================================== preview: the clip's look
    // frame_ through the look's three steps (null look = frame_ itself). Effects are created once and reused.
    ComPtr<ID2D1Image> LookImage(ID2D1DeviceContext* dc, const Look& lk, int clipW) {
        ComPtr<ID2D1Image> img = frame_;
        if (!lk.On() || !frame_ || compareLook_) return img;
        LookStages s = ComputeLook(lk);
        auto stage = [&](int i, const D2D1_MATRIX_5X4_F& m) {
            if (!lookFx_[i] && FAILED(dc->CreateEffect(CLSID_D2D1ColorMatrix, &lookFx_[i]))) return;
            lookFx_[i]->SetInput(0, img.Get());
            // mpv's frames are "bgr0": the 4th byte is not alpha. Straight mode (no un-premultiplying) + alpha forced to 1.
            D2D1_MATRIX_5X4_F mm = m;
            mm._14 = mm._24 = mm._34 = mm._44 = 0;
            mm._54 = 1;
            lookFx_[i]->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, mm);
            lookFx_[i]->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, D2D1_COLORMATRIX_ALPHA_MODE_STRAIGHT);
            lookFx_[i]->SetValue(D2D1_COLORMATRIX_PROP_CLAMP_OUTPUT, TRUE);
            ComPtr<ID2D1Image> o;
            lookFx_[i]->GetOutput(&o);
            img = o;
        };
        auto perChannel = [](const LookStage& st) {
            D2D1_MATRIX_5X4_F m{};
            m._11 = st.gain[0]; m._22 = st.gain[1]; m._33 = st.gain[2]; m._44 = 1;
            m._51 = st.off[0]; m._52 = st.off[1]; m._53 = st.off[2];
            return m;
        };
        // Sharpen works on premultiplied colours: the player's unused 4th byte (0) would make the whole picture black.
        if (!s.a.Identity() || ((lk.Sharpen() > 0 || lk.Blur() > 0) && s.MixIdentity() && s.c.Identity())) stage(0, perChannel(s.a));
        if (!s.MixIdentity()) {
            D2D1_MATRIX_5X4_F m{};
            float* f = &m._11;   // row = input channel, column = output channel
            for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) f[c * 4 + r] = s.m[r][c];
            m._44 = 1;
            stage(1, m);
        }
        if (!s.c.Identity()) stage(2, perChannel(s.c));
        for (bool soften : {true, false}) {
            float strength = soften ? lk.Blur() : lk.Sharpen();
            if (strength <= 0) continue;
            auto& fx = soften ? softenFx_ : sharpenFx_;
            if (!fx && FAILED(dc->CreateEffect(soften ? CLSID_D2D1GaussianBlur : CLSID_D2D1ConvolveMatrix, &fx))) return img;
            fx->SetInput(0, img.Get());
            if (soften) {
                // In the clip's own pixels like the export; D2D wants the size in DIPs.
                float dpi = 96, dpiY = 96;
                dc->GetDpi(&dpi, &dpiY);
                float scale = clipW > 0 ? float(frameW_) / clipW * 96.f / std::max(1.f, dpi) : 1.f;
                fx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, std::max(0.01f, 10.f * strength * scale));
                fx->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
            } else {
                float k = 1.5f * strength / 16.f;
                float matrix[] = {-k,-2*k,-k, -2*k,1+12*k,-2*k, -k,-2*k,-k};
                fx->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_SIZE_X, UINT32(3));
                fx->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_SIZE_Y, UINT32(3));
                fx->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_MATRIX, D2D1_PROPERTY_TYPE_BLOB,
                             reinterpret_cast<const BYTE*>(matrix), sizeof(matrix));
                fx->SetValue(D2D1_CONVOLVEMATRIX_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
                fx->SetValue(D2D1_CONVOLVEMATRIX_PROP_PRESERVE_ALPHA, TRUE);
            }
            fx->GetOutput(img.ReleaseAndGetAddressOf());
        }
        return img;
    }

    // Draws img so its local bounds fill dst under `base`.
    void DrawImageInto(ID2D1DeviceContext* dc, ID2D1Image* img, const D2D1_RECT_F& dst, const D2D1_MATRIX_3X2_F& base) {
        D2D1_RECT_F ib{0, 0, 1, 1};
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->GetImageLocalBounds(img, &ib);
        float iw = std::max(1.f, ib.right - ib.left), ih = std::max(1.f, ib.bottom - ib.top);
        float sx = (dst.right - dst.left) / iw, sy = (dst.bottom - dst.top) / ih;
        dc->SetTransform(D2D1::Matrix3x2F::Translation(-ib.left, -ib.top) * D2D1::Matrix3x2F::Scale(sx, sy) *
                         D2D1::Matrix3x2F::Translation(dst.left, dst.top) * base);
        dc->DrawImage(img, D2D1_INTERPOLATION_MODE_LINEAR);
        dc->SetTransform(base);
    }

    // Zoom / pan transform of clip k at time t inside a box of bw x bh centred on 0.
    D2D1_MATRIX_3X2_F KbMatrix(const Clip& c, double u, float bw, float bh) const {
        if (!c.kb.on) return D2D1::Matrix3x2F::Identity();
        float cx, cy, z;
        c.kb.At(u, cx, cy, z);
        return D2D1::Matrix3x2F::Translation(-(cx - 0.5f) * bw, -(cy - 0.5f) * bh) * D2D1::Matrix3x2F::Scale(z, z);
    }

    // ================================================================================== Clip tool panel
    void PanelClip(Panel& p) {
        if (SelItem()) {
            p.Label(L"Clip settings apply to the main track.");
            p.Buttons({{0, L"Selected layer settings", [this] { ShowLayerTarget(); }}});
            return;
        }
        if (!IsAudioFile() && (MainGroup() || selJoint_ >= 0)) {
            p.Label(L"Select one clip on the main track to change speed or effects.");
            return;
        }
        int k = ClipToolIndex();
        if (k < 0 || !probed_) { p.Label(probed_ ? L"Click a clip on the timeline." : L"Reading the file…"); return; }
        const Clip c = ed_.clips[k];
        if (!IsAudioFile()) {
            if (c.gap) {
                p.Label(L"This gap has no picture or sound.");
                p.Buttons({{0, L"Gap length", [this] { ShowTarget(kTrim); }}});
                return;
            }
            p.Section(Format(selClip_ || selSeg_ >= 0 ? L"Selected clip %d" : L"Main track · Clip %d", k + 1));
            if (ed_.speed != 1) p.Label(L"Project speed " + Fmt(ed_.speed, 2) + L"× applies to every clip.");
        }
        const Source& s = Src(c.src);
        p.Label(NameOf(s.path) + L" · " + TimeText(ed_.multi ? c.Len() : c.out - c.in), false);
        if (!ed_.multi) p.Label(L"Changing a setting here turns the timeline into separate clips.");
        bool pic = s.hasVideo, still = s.Endless();
        if (!still) {
            p.Section(L"Speed");
            p.Buttons({{0, L"0.25×", [this, k] { SetSpeed(k, 0.25); }, c.speed == 0.25, true, L"Slow motion"},
                       {0, L"0.5×", [this, k] { SetSpeed(k, 0.5); }, c.speed == 0.5, true, L"Half speed"},
                       {0, L"1×", [this, k] { SetSpeed(k, 1); }, c.speed == 1, true, L"Normal speed"},
                       {0, L"2×", [this, k] { SetSpeed(k, 2); }, c.speed == 2, true, L"Twice as fast"}});
            p.Slider(L"Clip speed", 0.25f, 4.f, (float)c.speed, [](float v) { return Fmt(v, 2) + L"×"; },
                     [this, k](float v, bool) { SetSpeed(k, std::round(v * 20) / 20); }, 0.05f, 1.f);
            p.Toggle(L"Reverse", c.reverse, [this, k](bool on) { SetClipAt(k, on ? L"Reverse clip" : L"Play forwards", [on](Clip& x) { x.reverse = on; }); });
            int pend = RendersPending();
            p.Label(c.NeedsRender() ? (pend ? L"Preparing the preview of this clip…" : L"The sound keeps its pitch.") : L"The sound keeps its pitch at any speed.");
        }
        if (pic && !still) {
            p.Section(L"Freeze frame");
            p.Buttons({{(wchar_t)0xE769, L"Freeze 2 s", [this] { FreezeFrame(2); }, false, true, L"Insert a still of the frame at the playhead (" + keys::First(L"edit.freeze") + L")"},
                       {0, L"5 s", [this] { FreezeFrame(5); }, false, true, L"A 5 second still"}});
        }
        if (pic) {
            p.Section(L"Look");
            std::vector<std::wstring> fo;
            for (int i = 0; i < kFilterCount; ++i) fo.push_back(FilterName(i));
            p.Dropdown(L"Filter", fo, c.look.filter, [this, k](int i) { SetClipAt(k, L"Filter", [i](Clip& x) { x.look.filter = i; if (x.look.amount <= 0) x.look.amount = 1; }); });
            if (c.look.filter != kFilterNone)
                p.Slider(L"Strength", 0, 100, c.look.amount * 100, [](float v) { return Format(L"%.0f%%", v); },
                         [this, k](float v, bool) { SetClipAt(k, L"Filter strength", [v](Clip& x) { x.look.amount = std::round(v) / 100.f; }, L"lookamt"); }, 1, 100);
            auto adj = [&](const wchar_t* name, float Clip::*, float v, float lo, float hi, std::function<void(Clip&, float)> set, const wchar_t* key) {
                bool ev = hi == 2.f;   // exposure, in stops
                p.Slider(name, lo, hi, v, [ev](float x) { return x == 0 ? std::wstring(L"0") : (x > 0 ? L"+" : L"") + Fmt(x, ev ? 1 : 0) + (ev ? L" EV" : L""); },
                         [this, k, set, name, key](float x, bool) { SetClipAt(k, name, [&](Clip& cl) { set(cl, x); }, key); }, ev ? 0.1f : 1.f, 0.f);
            };
            adj(L"Brightness", nullptr, c.look.bright * 100, -100, 100, [](Clip& x, float v) { x.look.bright = std::round(v) / 100.f; }, L"lb");
            adj(L"Contrast", nullptr, c.look.contrast * 100, -100, 100, [](Clip& x, float v) { x.look.contrast = std::round(v) / 100.f; }, L"lc");
            adj(L"Saturation", nullptr, c.look.sat * 100, -100, 100, [](Clip& x, float v) { x.look.sat = std::round(v) / 100.f; }, L"ls");
            adj(L"Temperature", nullptr, c.look.temp * 100, -100, 100, [](Clip& x, float v) { x.look.temp = std::round(v) / 100.f; }, L"lt");
            adj(L"Exposure", nullptr, c.look.expo, -2, 2, [](Clip& x, float v) { x.look.expo = std::round(v * 10) / 10.f; }, L"le");
            adj(L"Tint", nullptr, c.look.tint * 100, -100, 100, [](Clip& x, float v) { x.look.tint = std::round(v) / 100.f; }, L"lti");
            adj(L"Shadows", nullptr, c.look.shadows * 100, -100, 100, [](Clip& x, float v) { x.look.shadows = std::round(v) / 100.f; }, L"lsh");
            adj(L"Highlights", nullptr, c.look.highlights * 100, -100, 100, [](Clip& x, float v) { x.look.highlights = std::round(v) / 100.f; }, L"lhi");
            adj(L"Sharpen", nullptr, c.look.sharpen * 100, 0, 100, [](Clip& x, float v) { x.look.sharpen = std::round(v) / 100.f; }, L"ldetail");
            adj(L"Blur", nullptr, c.look.blur * 100, 0, 100, [](Clip& x, float v) { x.look.blur = std::round(v) / 100.f; }, L"lsoft");
            if (c.look.On()) p.Toggle(L"Show original colours", compareLook_, [this](bool on) { compareLook_ = on; Invalidate(); });
            if (c.look.On()) p.Buttons({{0, L"Reset look", [this, k] { compareLook_ = false; SetClipAt(k, L"Reset look", [](Clip& x) { x.look = {}; }); }, false, true, L"Back to the original colours"},
                                        {0, L"Look to all clips", [this, k] { Look l = ed_.clips[k].look; ChangeSeq(L"Look on all clips", [l](Edits& e) { for (auto& x : e.clips) x.look = l; }); }, false, true, L"The same look on every clip"}});
            p.Section(L"Zoom & pan");
            p.Toggle(L"Zoom / pan (Ken Burns)", c.kb.on, [this, k](bool on) { SetClipAt(k, on ? L"Zoom / pan on" : L"Zoom / pan off", [on](Clip& x) { x.kb.on = on; }); });
            if (c.kb.on) {
                p.Buttons({{0, L"Zoom in", [this, k] { KbPreset(k, 0); }, false, true, L"Slowly closer"}, {0, L"Zoom out", [this, k] { KbPreset(k, 1); }, false, true, L"Slowly further"},
                           {0, L"Pan →", [this, k] { KbPreset(k, 2); }, false, true, L"Left to right"}, {0, L"Pan ←", [this, k] { KbPreset(k, 3); }, false, true, L"Right to left"}});
                p.Segmented(L"Edit on the picture", {{0, L"Start", L"Drag the start view on the picture (wheel: zoom)"}, {0, L"End", L"Drag the end view on the picture (wheel: zoom)"}},
                            kbEdit_, [this](int i) { kbEdit_ = i; Invalidate(); });
                p.Numbers({{L"Start zoom", c.kb.z0 * 100.0, 100, 400, 0, L"%", [this, k](double v) { SetClipAt(k, L"Start zoom", [v](Clip& x) { x.kb.z0 = float(v / 100); }); }, 5},
                           {L"End zoom", c.kb.z1 * 100.0, 100, 400, 0, L"%", [this, k](double v) { SetClipAt(k, L"End zoom", [v](Clip& x) { x.kb.z1 = float(v / 100); }); }, 5}});
            }
        }
        if (s.hasAudio && !s.seq) {
            p.Section(L"Sound");
            p.Toggle(L"Mute this clip", c.mute, [this, k](bool on) { SetClipAt(k, on ? L"Mute clip" : L"Unmute clip", [on](Clip& x) { x.mute = on; }); });
            p.Slider(L"Clip volume", -30, 12, (float)c.volDb, [](float v) { return v == 0 ? std::wstring(L"0 dB") : (v > 0 ? L"+" : L"") + Fmt(v, 1) + L" dB"; },
                     [this, k](float v, bool) { SetClipAt(k, L"Clip volume", [v](Clip& x) { x.volDb = std::round(v * 2) / 2; }, L"cvol"); }, 0.5f, 0.f);
            p.Buttons({{(wchar_t)0xE8D6, L"Detach audio", [this, k] { DetachAudio(k); }, false, !c.mute, L"Move the sound to its own audio track (" + keys::First(L"edit.detach_audio") + L")"}});
        }
        p.Section(L"Fades");
        p.Slider(L"Clip fade in", 0, 3, (float)c.fadeIn, [](float v) { return v <= 0 ? std::wstring(L"Off") : Fmt(v, 1) + L" s"; },
                 [this, k](float v, bool) { SetClipAt(k, L"Clip fade in", [v](Clip& x) { x.fadeIn = std::round(v * 10) / 10; }, L"cfi"); }, 0.1f, 0.f);
        p.Slider(L"Clip fade out", 0, 3, (float)c.fadeOut, [](float v) { return v <= 0 ? std::wstring(L"Off") : Fmt(v, 1) + L" s"; },
                 [this, k](float v, bool) { SetClipAt(k, L"Clip fade out", [v](Clip& x) { x.fadeOut = std::round(v * 10) / 10; }, L"cfo"); }, 0.1f, 0.f);
        if (pic) {
            p.Section(L"In the frame");
            p.Buttons({{ui::Icon::RotateLeft, L"", [this, k] { SetClipAt(k, L"Rotate clip", [](Clip& x) { x.rot = (x.rot + 270) % 360; }); }, false, true, L"Rotate the clip left"},
                       {ui::Icon::Rotate, L"", [this, k] { SetClipAt(k, L"Rotate clip", [](Clip& x) { x.rot = (x.rot + 90) % 360; }); }, false, true, L"Rotate the clip right"}});
            int fit = c.fit >= 0 ? c.fit : ed_.seq.fit;
            p.Segmented(L"Clip fit", {{0, L"Fit", L"Show all of it"}, {0, L"Fill", L"Cover the frame"}, {0, L"Stretch", L"Distort to the frame"}},
                        fit, [this, k](int i) { SetClipAt(k, L"Clip fit", [i](Clip& x) { x.fit = i; }); });
        }
    }

    void SetSpeed(int k, double sp) {
        sp = std::clamp(sp, 0.25, 4.0);
        if (k < 0 || k >= (int)ed_.clips.size() || Src(ed_.clips[k].src).Endless()) return;
        SetClipAt(k, L"Clip speed", [sp](Clip& x) { x.speed = sp; }, L"cspeed");
        Note(L"Clip speed " + Fmt(sp, 2) + L"× · " + TimeText(Dur()) + L" in all");
    }
    void SpeedStep(int dir) {
        static const double steps[] = {0.25, 0.5, 0.75, 1, 1.25, 1.5, 2, 3, 4};
        int k = ClipToolIndex();
        if (k < 0) return;
        double cur = ed_.multi ? ed_.clips[k].speed : 1;
        int i = 0;
        for (int j = 0; j < 9; ++j) if (std::fabs(steps[j] - cur) < std::fabs(steps[i] - cur)) i = j;
        i = std::clamp(i + dir, 0, 8);
        SetSpeed(k, steps[i]);
    }

    void KbPreset(int k, int kind) {
        SetClipAt(k, L"Zoom / pan", [kind](Clip& x) {
            KenBurns& b = x.kb;
            b.on = true;
            if (kind == 0) { b.z0 = 1; b.z1 = 1.3f; b.x0 = b.x1 = b.y0 = b.y1 = 0.5f; }
            else if (kind == 1) { b.z0 = 1.3f; b.z1 = 1; b.x0 = b.x1 = b.y0 = b.y1 = 0.5f; }
            else { b.z0 = b.z1 = 1.25f; b.y0 = b.y1 = 0.5f; b.x0 = kind == 2 ? 0.f : 1.f; b.x1 = kind == 2 ? 1.f : 0.f; }
            KenBurns::Clamp(b.x0, b.y0, b.z0);
            KenBurns::Clamp(b.x1, b.y1, b.z1);
        });
    }

    // ---- zoom / pan views on the picture (Clip tool, the selected clip under the playhead)
    bool KbVisible(int& k) const {
        if (CurrentTool() != kClip || !ed_.multi) return false;
        k = ed_.ClipIndex(selClip_);
        if (k < 0 || !ed_.clips[k].kb.on) return false;
        return ed_.ClipAt(CurTime()) == k;
    }
    D2D1_RECT_F KbRect(const Clip& c, int which) const {
        float cx = which ? c.kb.x1 : c.kb.x0, cy = which ? c.kb.y1 : c.kb.y0, z = std::max(1.f, which ? c.kb.z1 : c.kb.z0);
        KenBurns::Clamp(cx, cy, z);
        float w = video_.right - video_.left, h = video_.bottom - video_.top;
        return {video_.left + (cx - 0.5f / z) * w, video_.top + (cy - 0.5f / z) * h, video_.left + (cx + 0.5f / z) * w, video_.top + (cy + 0.5f / z) * h};
    }
    void DrawKbViews(ID2D1DeviceContext* dc, ui::Painter& p) {
        int k;
        if (!KbVisible(k) || ed_.rot % 180) return;
        const Clip& c = ed_.clips[k];
        for (int w = 0; w < 2; ++w) {
            D2D1_RECT_F r = KbRect(c, w);
            bool cur = w == kbEdit_;
            dc->DrawRectangle(r, p.Brush(D2D1::ColorF(0, 0, 0, 0.5f)), 3.f);   // content colours over the picture
            dc->DrawRectangle(r, p.Brush(cur ? D2D1::ColorF(1, 1, 1, 0.95f) : D2D1::ColorF(1, 1, 1, 0.45f)), 1.f);
            std::wstring l = w ? L"End" : L"Start";
            float tw = p.MeasureText(l, ui::Tok::Caption) + 12;
            D2D1_RECT_F pill{r.left + 4, r.top + 4, r.left + 4 + tw, r.top + 22};
            p.FillRound(pill, ui::Tok::RadiusSm, D2D1::ColorF(0, 0, 0, cur ? 0.7f : 0.4f));
            p.Text(l, pill, ui::Tok::Caption, D2D1::ColorF(1, 1, 1, cur ? 1.f : 0.7f), 1);
        }
    }
    bool KbMouseDown(D2D1_POINT_2F pt) {
        int k;
        if (!KbVisible(k) || ed_.rot % 180) return false;
        D2D1_RECT_F r = KbRect(ed_.clips[k], kbEdit_);
        if (!ui::InRect(r, pt)) return false;
        dragBefore_ = ed_;
        drag_ = Drag::KbMove;
        kbGrab_ = pt;
        kbGrabX_ = kbEdit_ ? ed_.clips[k].kb.x1 : ed_.clips[k].kb.x0;
        kbGrabY_ = kbEdit_ ? ed_.clips[k].kb.y1 : ed_.clips[k].kb.y0;
        return true;
    }
    void KbDrag(D2D1_POINT_2F pt) {
        int k = ed_.ClipIndex(selClip_);
        if (k < 0) return;
        KenBurns& b = ed_.clips[k].kb;
        float w = std::max(1.f, video_.right - video_.left), h = std::max(1.f, video_.bottom - video_.top);
        float x = kbGrabX_ + (pt.x - kbGrab_.x) / w, y = kbGrabY_ + (pt.y - kbGrab_.y) / h;
        if (kbEdit_) { KenBurns::Clamp(x, y, b.z1); b.x1 = x; b.y1 = y; } else { KenBurns::Clamp(x, y, b.z0); b.x0 = x; b.y0 = y; }
        Invalidate();
    }
    bool KbWheel(D2D1_POINT_2F pt, short delta) {
        int k;
        if (!KbVisible(k) || !ui::InRect(video_, pt)) return false;
        float f = delta > 0 ? 1.08f : 1 / 1.08f;
        int which = kbEdit_;
        SetClipAt(k, L"Zoom", [f, which](Clip& x) {
            float& z = which ? x.kb.z1 : x.kb.z0;
            z = std::clamp(z * f, 1.f, 4.f);
            KenBurns::Clamp(which ? x.kb.x1 : x.kb.x0, which ? x.kb.y1 : x.kb.y0, z);
        }, L"kbzoom");
        return true;
    }

    // ================================================================================== freeze frame
    void FreezeFrame(double secs, bool holdEnd = false) {
        if (!probed_ || !AnyVideo() || FfmpegExe().empty()) return;
        int k = holdEnd ? (int)ed_.clips.size() - 1 : ed_.multi ? ed_.ClipAt(CurTime()) : SegAt(CurTime());
        if (k < 0) { Note(L"Move the playhead over a clip"); return; }
        const Clip c = ed_.clips[k];
        const Source s = Src(c.src);
        if (c.gap) { Note(L"Choose a picture to freeze"); return; }
        if (s.Endless()) { Note(L"This clip is already a still picture"); return; }
        if (!s.hasVideo) { Note(L"This clip has no picture", true); return; }
        if ((int)ed_.clips.size() + 2 > kMaxClips) { Note(Format(L"A timeline holds up to %d clips", kMaxClips), true); return; }
        double st = std::clamp(holdEnd ? (c.reverse ? c.in : std::max(c.in, c.out - 1.0 / std::max(1.0, SrcFps(s)))) : ShownSourceTime(k, CurTime()), 0.0, std::max(0.0, s.duration - 0.02));
        std::wstring dir = EditsDir() + L"\\frames";
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring png = dir + Format(L"\\freeze-%lu-%llu.png", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
        double at = CurTime();
        auto res = std::make_shared<Probed>();
        RunJob(L"Freezing the frame", [s, st, png, res](Job& job, std::wstring& err) {
            std::vector<std::wstring> a = {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y"};
            std::string list;
            std::wstring lp = png + L".txt";
            const double lead = detail::SourceInput(s, st, 0, a, list, lp, s.fps > 0 ? s.fps : 25);
            if (!list.empty()) detail::WriteTextFile(lp, list);
            std::wstring vf = detail::CutLead(lead, false) + (s.anamorphic ? detail::SquarePixels(s) : L"null");
            for (auto* x : {L"-map", L"0:v:0", L"-vf", vf.c_str(), L"-frames:v", L"1", L"-update", L"1", L"-f", L"image2"}) a.push_back(x);
            a.push_back(png);
            ProcResult r = RunProcess(FfmpegExe(), a, nullptr, [&job] { return job.Cancelled(); });
            DeleteFileW(lp.c_str());
            if (!r.Ok()) { if (!r.cancelled) err = FfmpegProblem(r); return false; }
            res->path = png;
            res->ok = ProbeClipFile(png, res->s, res->err, [&job] { return job.Cancelled(); });
            if (!res->ok) err = res->err;
            return res->ok;
        }, [this, res, c, secs, at, holdEnd](bool ok, bool cancelled, const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(L"Couldn't freeze the frame: " + err, true); return; }
            int si = AddSource(res->s);
            if (si < 0) { Note(L"Too many different files on the timeline", true); return; }
            int newId = 0;
            bool wasMulti = ed_.multi;
            Edits pre = ed_;
            if (ChangeSeq(L"Freeze frame", [&](Edits& e) {
                    int pos = holdEnd ? (int)e.clips.size() : SplitForInsert(e, wasMulti ? at : SourceToSeq(pre, at));
                    Clip f;
                    f.id = e.nextClip++;
                    f.src = si; f.in = 0; f.out = std::clamp(secs, 0.2, 60.0);
                    f.fit = c.fit; f.rot = c.rot; f.look = c.look;
                    newId = f.id;
                    e.clips.insert(e.clips.begin() + std::clamp(pos, 0, (int)e.clips.size()), f);
                })) {
                selClip_ = newId;
                SeekTo(ClipStartT(ed_.ClipIndex(newId)), true);
                Note(L"Inserted a " + Fmt(secs, 1) + L" s freeze frame");
            }
        });
    }

    // ================================================================================== detach audio
    // A free audio track at [a, b) (an existing one, else a new one). -1 = no room.
    int AudioTrackFor(Edits& e, double a, double b) {
        for (size_t i = 0; i < e.tr.tracks.size(); ++i) {
            const Track& t = e.tr.tracks[i];
            if (!t.audio || t.off || t.locked) continue;
            bool clash = false;
            for (auto& o : e.tr.items) if (o.track == (int)i && o.start < b - 1e-6 && o.End() > a + 1e-6) clash = true;
            if (!clash) return (int)i;
        }
        if (e.tr.Count(true) >= kMaxExtraPerKind) return -1;
        Track t;
        t.audio = true;
        e.tr.tracks.push_back(t);
        RenumberTracks(e.tr);
        return (int)e.tr.tracks.size() - 1;
    }

    bool ReattachAudio(int item) {
        int j = ItemIndex(item);
        if (j < 0 || !ed_.multi) return false;
        const auto sound = ed_.tr.items[j];
        auto* row = TrackOf(sound);
        int k = ed_.ClipIndex(sound.detachedFrom);
        if (!sound.detachedFrom || k < 0 || sound.kind != ItemKind::Audio || !row || row->locked) {
            Note(L"Select an unlocked take with its original clip still on the timeline.", true);
            return false;
        }
        const auto& clip = ed_.clips[k];
        if (clip.gap || !clip.mute || clip.reverse || clip.speed != 1 || IsGone(sound.path) ||
            Src(clip.src).path != sound.path || !Src(clip.src).hasAudio ||
            std::fabs(sound.in - clip.in) > 0.001 || std::fabs(sound.dur - clip.Len()) > 0.001) {
            Note(L"Keep the original clip muted and match its source, speed and trim before reattaching.", true);
            return false;
        }
        if (row->off || std::fabs(row->level - 1.f) > 0.001 || sound.duck) {
            Note(L"Unmute the track, restore its level and turn off ducking before reattaching.", true);
            return false;
        }
        // Re-sync a moved take. Never discard a trim or overwrite track-only effects.
        if (!Change(L"Reattach audio", [&](Edits& e) {
            auto& c = e.clips[k];
            c.mute = false; c.volDb = sound.volDb; c.fadeIn = sound.fadeIn; c.fadeOut = sound.fadeOut;
            e.tr.items.erase(e.tr.items.begin() + j);
        })) return false;
        selId_ = 0; selClip_ = sound.detachedFrom;
        SetTool(kClip); RebuildPanel(); Invalidate();
        Note(L"Sound synchronized with the original clip");
        return true;
    }
    void DetachAudio(int k) {
        if (k < 0 || k >= (int)ed_.clips.size()) { Note(L"Click a clip first"); return; }
        const Clip c = ed_.clips[k];
        const Source& s = Src(c.src);
        if (!s.hasAudio || s.seq) { Note(L"This clip has no sound", true); return; }
        if (c.mute) { Note(L"The clip's sound is muted or already detached"); return; }
        if (ed_.multi && (c.speed != 1 || c.reverse)) { Note(L"Set the clip back to 1× forwards to detach its sound", true); return; }
        int id = c.id;
        bool ok = false;
        int itemId = 0;
        ChangeSeq(L"Detach audio", [&](Edits& e) {
            int i = e.ClipIndex(id);
            if (i < 0) return;
            Clip& x = e.clips[i];
            double a = e.ClipStart(i), len = x.Len();
            int tr = AudioTrackFor(e, a, a + len);
            if (tr < 0) return;
            TrackItem it;
            it.id = e.tr.nextId++;
            it.track = tr;
            it.kind = ItemKind::Audio;
            it.path = Src(x.src).path;
            it.start = a; it.dur = len; it.in = x.in; it.fileDur = Src(x.src).duration;
            it.srcAudio = true;
            it.volDb = x.volDb; it.fadeIn = x.fadeIn; it.fadeOut = x.fadeOut;
            it.voice = true; it.detachedFrom = x.id;
            itemId = it.id;
            e.tr.items.push_back(it);
            x.mute = true;
            ok = true;
        });
        if (ok) { selId_ = itemId; selClip_ = 0; Note(L"The sound is on its own track now - move or trim it there"); RebuildPanel(); }
        else Note(L"No room for another audio track (three is the maximum)", true);
    }

    // ================================================================================== markers
    void Markers(Edits& e) {   // Normalize: sorted, inside the timeline, no doubles
        double d = e.multi ? e.SeqLen() : SrcDur();
        std::vector<double> m;
        for (double t : e.markers) if (t >= 0 && (d <= 0 || t <= d + 1e-6)) m.push_back(t);
        std::sort(m.begin(), m.end());
        std::vector<double> u;
        for (double t : m) if (u.empty() || t - u.back() > 1e-3) u.push_back(t);
        e.markers = u;
    }
    void ToggleMarker() {
        double t = SoundSource() ? SoundTime(CurTime()) : SnapFrame(CurTime());
        double tol = SoundSource() ? .05 : std::max(FrameDur() * 0.6, PxToSec(4));
        for (double m : ed_.markers)
            if (std::fabs(m - t) <= tol) {
                Change(L"Remove marker", [m](Edits& e) { e.markers.erase(std::remove(e.markers.begin(), e.markers.end(), m), e.markers.end()); });
                Note(L"Removed the marker at " + TimeText(m));
                return;
            }
        if (Change(L"Add marker", [t](Edits& e) { e.markers.push_back(t); }))
            Note(L"Marker at " + TimeText(t) + L" · " + keys::First(L"edit.marker_next") + L" jumps to the next");
    }
    void JumpMarker(int dir) {
        double t = CurTime(), best = -1;
        for (double m : ed_.markers) {
            if (dir > 0 && m > t + 1e-3 && (best < 0 || m < best)) best = m;
            if (dir < 0 && m < t - 1e-3 && (best < 0 || m > best)) best = m;
        }
        if (best < 0) { Note(ed_.markers.empty() ? L"No markers yet - " + keys::First(L"edit.marker") + L" adds one" : L"No more markers this way"); return; }
        SeekTo(best, true);
    }
    void SplitAtMarkers() {
        if (ed_.markers.empty()) { Note(L"No markers to split at"); return; }
        int n0 = (int)ed_.clips.size();
        std::vector<double> ms = ed_.markers;
        bool multi = ed_.multi;
        double fd = FrameDur();
        Change(L"Split at markers", [&](Edits& e) {
            for (auto it = ms.rbegin(); it != ms.rend(); ++it) {
                double t = *it;
                if (multi) SplitForInsert(e, t);
                else
                    for (size_t i = 0; i < e.clips.size(); ++i) {
                        Clip& c = e.clips[i];
                        if (t - c.in < fd * 0.99 || c.out - t < fd * 0.99) continue;
                        Clip b = c; c.out = t; b.in = t; b.id = e.nextClip++;
                        e.clips.insert(e.clips.begin() + i + 1, b);
                        break;
                    }
            }
        });
        Note(Format(L"Split into %zu %s", ed_.clips.size(), ed_.multi ? L"clips" : L"segments") + (ed_.clips.size() == (size_t)n0 ? L" (the markers are on edges)" : L""));
    }
    void DrawMarkers(ID2D1DeviceContext* dc, ui::Painter& p) {
        const Theme& th = p.theme;
        for (double m : ed_.markers) {
            float x = TimeToX(m);
            if (x < ruler_.left - 4 || x > ruler_.right + 4) continue;
            // a small pin on the ruler + a faint line down the tracks
            dc->FillRectangle({x - 0.5f, ruler_.bottom, x + 0.5f, allTracks_.bottom}, p.Brush(WithAlphaC(th.accent, 0.35f)));
            p.FillRound({x - 4, ruler_.top + 1, x + 4, ruler_.bottom - 2}, 2, th.accent);
        }
    }

    // ================================================================================== project shape (timeline header) + safe area
    int ShapeIndex() const {
        if (!ed_.multi || ed_.seq.w <= 0) return 0;
        int W, H; double F;
        SequenceFormat(srcs_, ed_, W, H, F);
        const auto& shapes = SeqShapes();
        for (size_t i = 1; i < shapes.size(); ++i)
            if (std::abs(W * shapes[i].second.second - H * shapes[i].second.first) <= std::max(W, H) / 50) return (int)i;
        return 0;
    }
    void SetProjectShape(int i) {
        const auto& shapes = SeqShapes();
        if (i < 0 || i >= (int)shapes.size()) return;
        Edits probe = ed_;
        probe.seq.w = probe.seq.h = 0;
        int W0, H0; double F0;
        SequenceFormat(srcs_, probe, W0, H0, F0);
        int side = std::min(W0, H0), nw = 0, nh = 0, a = shapes[i].second.first, b = shapes[i].second.second;
        if (a > 0 && b > 0) {
            if (a >= b) { nh = side; nw = int(std::lround(double(side) * a / b / 2)) * 2; }
            else { nw = side; nh = int(std::lround(double(side) * b / a / 2)) * 2; }
        }
        if (ChangeSeq(L"Project shape", [nw, nh](Edits& e) { e.seq.w = nw; e.seq.h = nh; }))
            Note(L"Project " + std::wstring(shapes[i].first) + (nw ? Format(L" · %d × %d", nw, nh) : L""));
    }
    void AspectMenu() {
        Menu m;
        const auto& shapes = SeqShapes();
        int cur = ShapeIndex();
        for (size_t i = 0; i < shapes.size(); ++i) m.Add((UINT)i + 1, shapes[i].first, nullptr, true, (int)i == cur);
        m.Separator();
        m.Add(50, L"Safe-area guides (9:16)", keys::First(L"edit.safe_area"), true, safeOn_);
        const auto& anchor = aspectB_.enabled ? aspectB_.rect : moreB_.rect;
        POINT pt{LONG((anchor.left + canvasOrg_.x) * Scale()), LONG((anchor.bottom + canvasOrg_.y) * Scale())};
        ClientToScreen(Hwnd(), &pt);
        UINT id = m.Show(Hwnd(), pt);
        if (id == 50) ToggleSafe();
        else if (id >= 1 && id <= shapes.size()) SetProjectShape((int)id - 1);
    }
    void ToggleSafe() { safeOn_ = !safeOn_; CfgSetInt(L"edit.av.safe_area", safeOn_ ? 1 : 0); Note(safeOn_ ? L"Safe-area guides on" : L"Safe-area guides off"); if (CurrentTool() == kText) RebuildPanel(); Invalidate(); }
    bool Vertical() const {
        int W, H; double F;
        if (ed_.multi) SequenceFormat(srcs_, ed_, W, H, F); else { OutputSize(Geo(), ed_, W, H); }
        return H > W * 1.4;
    }
    // Reels / Shorts / TikTok cover the edges with their buttons and captions: keep text and faces inside.
    void DrawSafeArea(ID2D1DeviceContext* dc, ui::Painter& p) {
        if (!safeOn_ || !Vertical() || !transPreview_.empty()) return;
        D2D1_RECT_F o = outRect_.right > outRect_.left ? outRect_ : video_;
        float w = o.right - o.left, h = o.bottom - o.top;
        if (w < 20) return;
        D2D1_RECT_F s{o.left + w * 0.06f, o.top + h * 0.12f, o.right - w * 0.16f, o.bottom - h * 0.22f};
        auto* veil = p.Brush(D2D1::ColorF(0, 0, 0, 0.18f));   // content overlay colours
        dc->FillRectangle({o.left, o.top, o.right, s.top}, veil);
        dc->FillRectangle({o.left, s.bottom, o.right, o.bottom}, veil);
        dc->FillRectangle({o.left, s.top, s.left, s.bottom}, veil);
        dc->FillRectangle({s.right, s.top, o.right, s.bottom}, veil);
        ComPtr<ID2D1Factory> f;
        dc->GetFactory(&f);
        ComPtr<ID2D1StrokeStyle> dash;
        float dashes[] = {4, 3};
        f->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10, D2D1_DASH_STYLE_CUSTOM),
                             dashes, 2, &dash);
        dc->DrawRectangle(s, p.Brush(D2D1::ColorF(1, 1, 1, 0.7f)), 1.f, dash.Get());
        if (s.right - s.left > 70) p.Text(L"Safe area", {s.left + 4, s.top + 2, s.right, s.top + 20}, ui::Tok::Caption, D2D1::ColorF(1, 1, 1, 0.8f));
    }

    // ================================================================================== ducking
    // "Speech here" from the waveforms: main clips' sound (not muted) + items marked as voice. 100 per second on the
    // timeline axis; above -26 dBFS counts, held 0.3 s, rises in 80 ms and falls in 400 ms.
    std::shared_ptr<const std::vector<float>> SpeechCurve() {
        if (!ed_.tr.AnyDuck()) return nullptr;
        double d = Dur();
        if (d <= 0) return nullptr;
        size_t n = (size_t)std::ceil(d * 100) + 1;
        std::vector<float> lvl(n, 0.f);
        auto addPeaks = [&](const std::shared_ptr<Shared>& sh, double axisFrom, double axisTo, double srcAt, double rate, bool rev, double srcEnd, float gain) {
            if (!sh) return;
            std::lock_guard<std::mutex> l(sh->mx);
            const auto& pk = sh->peaks;
            double bs = sh->bucketSec > 0 ? sh->bucketSec : 0.01;
            for (size_t i = (size_t)std::max(0.0, std::floor(axisFrom * 100)); i < n && i / 100.0 < axisTo; ++i) {
                double tt = i / 100.0 - axisFrom;
                double st = rev ? srcEnd - tt * rate : srcAt + tt * rate;
                long long b = (long long)(st / bs);
                if (b >= 0 && b < (long long)pk.size()) lvl[i] = std::max(lvl[i], pk[(size_t)b] * gain);
            }
        };
        if (ed_.multi) {
            double s = 0;
            for (auto& c : ed_.clips) {
                const Source& src = Src(c.src);
                if (src.hasAudio && !c.mute && !ed_.mute) addPeaks(SharedOf(c.src), s, s + c.Len(), c.in, c.speed, c.reverse, c.out, (float)std::pow(10.0, (c.volDb + ed_.volumeDb) / 20));
                s += c.Len();
            }
        } else if (src_.hasAudio && !ed_.mute)
            for (auto& c : ed_.clips) addPeaks(sh_, c.in, c.out, c.in, 1, false, c.out, (float)std::pow(10.0, ed_.volumeDb / 20));
        for (auto& it : ed_.tr.items) {
            if (it.kind != ItemKind::Audio || !it.voice || it.duck || it.track < 0 || it.track >= (int)ed_.tr.tracks.size() || ed_.tr.tracks[it.track].off) continue;
            int si = SourceIndexOf(it.path);
            if (si < 0) continue;
            addPeaks(SharedOf(si), it.start, it.End(), it.in, 1, false, 0, (float)std::pow(10.0, it.volDb / 20));
        }
        // threshold + hold
        std::vector<float> on(n, 0.f);
        int hold = 0;
        for (size_t i = 0; i < n; ++i) {
            if (lvl[i] > 0.05f) hold = 30;
            on[i] = hold > 0 ? 1.f : 0.f;
            if (hold > 0) --hold;
        }
        // look-ahead so the music is already down when the first word starts: rise 80 ms before
        auto out = std::make_shared<std::vector<float>>(n, 0.f);
        float v = 0;
        for (size_t i = 0; i < n; ++i) {
            bool soon = false;
            for (size_t j = i; j < std::min(n, i + 8); ++j) if (on[j] > 0) { soon = true; break; }
            float target = soon ? 1.f : 0.f;
            v = target > v ? std::min(target, v + 1.f / 8) : std::max(target, v - 1.f / 40);
            (*out)[i] = v;
        }
        return out;
    }
    std::string SpeechSig() {
        auto c = SpeechCurve();
        if (!c) return {};
        uint64_t h = 1469598103934665603ull;
        for (float x : *c) { uint32_t q = (uint32_t)std::lround(x * 1000); h ^= q; h *= 1099511628211ull; }
        char b[64];
        snprintf(b, sizeof b, "|duck%.1f:%016llx", ed_.duckDb, (unsigned long long)h);
        return b;
    }
    void ToggleDucking() {
        bool any = false, on = false;
        for (auto& it : ed_.tr.items) if (it.kind == ItemKind::Audio && !it.voice) { any = true; on |= it.duck; }
        if (!any) { Note(L"Add music on an audio track first - ducking lowers it while someone speaks"); return; }
        bool to = !on;
        Change(to ? L"Auto ducking on" : L"Auto ducking off", [to](Edits& e) { for (auto& it : e.tr.items) if (it.kind == ItemKind::Audio && !it.voice) it.duck = to; });
        Note(to ? L"Music goes down while someone speaks" : L"Auto ducking off");
    }
    Settings Filled(Settings st) {
        st.speech = SpeechCurve();
        st.dwrite = DWrite();
        return st;
    }

    // ================================================================================== voice-over
    void ToggleVoiceOver() { if (voPhase_) StopVoiceOver(true); else StartVoiceOver(); }
    void StartVoiceOver() {
        if (!probed_ || failed_ || JobRunning() || voPhase_ || TimelineGesture()) return;
        std::wstring dir = EditsDir() + L"\\voice";
        SYSTEMTIME t; GetLocalTime(&t);
        static std::atomic<unsigned> take{0};
        voPath_ = dir + Format(L"\\Voice-over %04d-%02d-%02d %02d.%02d.%02d.%03d-%lu-%u.wav", t.wYear, t.wMonth, t.wDay,
                               t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId(), ++take);
        std::wstring err;
        voError_.clear();
        voInput_.clear();
        if (!vo_->Start(voPath_, err)) { voError_ = err; Note(L"Can't record: " + err, true); RebuildPanel(); return; }
        StopListening();
        if (IsAudioFile()) {
            audioPage_ = SoundPage::Record;
            if (CurrentTool() != kAudio) SetTool(kAudio);
        }
        if (!player_.St().paused) player_.SetPause(true);
        voPhase_ = 1;
        voStartMs_ = NowMs();
        voAt_ = CurTime();
        BTimers()[Hwnd()] = this;
        SetTimer(Hwnd(), kVoTimer, 50, &AvEditor::BTimerProc);
        if (!voCountIn_) VoBegin();
        else Note(L"Counting in. Press Esc to cancel.");
        RebuildPanel(); Invalidate();
    }
    void VoBegin() {
        vo_->Arm();
        voPhase_ = 2;
        Note(L"Recording voice-over. Press Space to stop.");
        voStartMs_ = NowMs();
        voAt_ = CurTime();
        player_.SetMute(true);   // the speakers must not end up in the microphone
        if (Dur() - voAt_ > FrameDur() * 2) player_.SetPause(false);
    }
    void VoTick() {
        if (!voPhase_) { KillTimer(Hwnd(), kVoTimer); return; }
        std::wstring e = vo_->Error();
        if (!e.empty()) { StopVoiceOver(true); return; }
        const auto input = vo_->InputName();
        const bool begin = voPhase_ == 1 && NowMs() - voStartMs_ >= 3000;
        if (begin) VoBegin();
        if (begin || input != voInput_) {
            voInput_ = input;
            if (CurrentTool() == kAudio) RebuildPanel();
        }
        Invalidate();
    }
    void PrepareForClose() override {
        CancelWorkspaceDrag();
        if (voPhase_) StopVoiceOver(true);
    }
    void StopVoiceOver(bool keep) {
        if (!voPhase_) return;
        KillTimer(Hwnd(), kVoTimer);
        const bool rec = keep && voPhase_ == 2;
        voPhase_ = 0;
        player_.SetPause(true);
        ApplyPreview();
        auto recorder = std::exchange(vo_, std::make_shared<VoiceRecorder>());
        recorder->RequestStop();
        auto res = std::make_shared<Probed>();
        res->path = voPath_;
        auto length = std::make_shared<double>(0);
        // A slow or unplugged microphone may still be inside a driver call.
        // Drain it before asking whether to save a project on window close.
        RunJob(L"Finishing the recording", [recorder, rec, res, length](Job& job, std::wstring& err) {
            if (!rec) recorder->Cancel();
            else res->ok = recorder->Stop(*length);
            err = recorder->Error();
            if (!res->ok) return false;
            res->ok = ProbeClipFile(res->path, res->s, res->err, [&job] { return job.Cancelled(); });
            if (!res->ok && err.empty()) err = res->err;
            return res->ok;
        }, [this, res, at = voAt_, rec, length](bool ok, bool, const std::wstring& err) {
            if (ok) AddVoiceItem(*res, at, *length);
            else if (err.empty()) Note(rec ? L"Nothing was recorded" : L"Recording cancelled", rec);
            if (!err.empty()) { voError_ = err; Note(err, true); }
            RebuildPanel(); Invalidate();
        }, JobFlags::NoCancel);
        RebuildPanel(); Invalidate();
    }
    void AddVoiceItem(const Probed& p, double at, double secs) {
        if (!p.ok) { Note(L"The recording can't be read: " + p.err, true); return; }
        AddSource(p.s);   // for its waveform (ducking counts it as speech)
        double len = std::min(secs, p.s.duration > 0 ? p.s.duration : secs);
        int itemId = 0;
        bool ok = Change(L"Voice-over", [&](Edits& e) {
            int tr = AudioTrackFor(e, at, at + len);
            if (tr < 0) return;
            TrackItem it;
            it.id = e.tr.nextId++;
            it.track = tr; it.kind = ItemKind::Audio; it.path = p.path; it.start = at; it.dur = len; it.fileDur = p.s.duration;
            it.srcAudio = true; it.voice = true;
            itemId = it.id;
            e.tr.items.push_back(it);
        });
        if (ok) { selId_ = itemId; selClip_ = 0; Note(L"Voice-over added · " + TimeText(len) + L" at " + TimeText(at)); RebuildPanel(); }
        else Note(L"No room for another audio track - the recording is in " + NameOf(p.path), true);
    }
    void DrawVoiceOver(ID2D1DeviceContext* dc, ui::Painter& p) {
        if (!voPhase_) return;
        (void)dc;
        const Theme& th = p.theme;
        if (voPhase_ == 1 && preview_.bottom - preview_.top >= 190 && preview_.top >= 0) {
            int n = 3 - (int)((NowMs() - voStartMs_) / 1000);
            D2D1_RECT_F r{(preview_.left + preview_.right) / 2 - 48, (preview_.top + preview_.bottom) / 2 - 48, (preview_.left + preview_.right) / 2 + 48,
                          (preview_.top + preview_.bottom) / 2 + 48};
            p.Panel(r, ui::Tok::Radius);
            p.Text(std::to_wstring(std::max(1, n)), r, ui::Tok::Title, th.text, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        }
        // recording pill: red dot, time, level meter
        const auto& area = IsAudioFile() ? allTracks_ : preview_;
        D2D1_RECT_F pill{area.left + 8, area.top + 8, std::min(area.left + 268.f, area.right - 4), area.top + 40};
        p.Panel(pill, ui::Tok::Radius);
        D2D1_COLOR_F red = th.critical;
        if (voPhase_ == 2) p.FillRound({pill.left + 12, pill.top + 11, pill.left + 22, pill.top + 21}, 5, red);
        std::wstring t = voPhase_ == 2 ? L"Recording " + TimeText(vo_->Seconds(), false) :
            Format(L"Starting in %d…", std::max(1, 3 - int((NowMs() - voStartMs_) / 1000)));
        p.Text(t, {pill.left + 30, pill.top, pill.right - 84, pill.bottom}, ui::Tok::Caption, th.text);
        D2D1_RECT_F m{pill.right - 76, pill.top + 13, pill.right - 12, pill.top + 19};
        p.FillRound(m, 3, th.controlStrong);
        float lv = std::clamp(std::sqrt(vo_->Level()), 0.f, 1.f);
        if (lv > 0.01f) p.FillRound({m.left, m.top, m.left + (m.right - m.left) * lv, m.bottom}, 3, lv > 0.9f ? red : th.accent);
    }

    // ================================================================================== close
    void StopClipB() {
        if (voPhase_) { voPhase_ = 0; vo_->Cancel(); }
        AutosaveClose();
        for (auto& [k, r] : renders_) if (!r.path.empty()) DeleteFileW(r.path.c_str());
        renders_.clear();
        for (auto& f : lookFx_) f.Reset();
    }

    // ================================================================================== tests
    std::wstring ClipBTestCommand(const std::wstring& cmd, const std::wstring& arg, const std::function<double(size_t)>& num) {
        auto word = [&](size_t i) {
            std::vector<std::wstring> w;
            size_t p = 0;
            while (p < arg.size()) { while (p < arg.size() && arg[p] == L' ') ++p; if (p >= arg.size()) break; size_t e = arg.find(L' ', p); if (e == std::wstring::npos) e = arg.size(); w.push_back(arg.substr(p, e - p)); p = e; }
            return i < w.size() ? w[i] : std::wstring();
        };
        int k = (int)num(0);
        bool okK = k >= 0 && k < (int)ed_.clips.size();
        if (cmd == L"clip_speed") { if (!okK) return L"FAIL no clip"; SetSpeed(k, num(1)); return Format(L"speed %.2f total %.3f", ed_.clips[std::min<size_t>(k, ed_.clips.size() - 1)].speed, Dur()); }
        if (cmd == L"clip_reverse") { if (!okK) return L"FAIL no clip"; bool on = num(1) != 0; SetClipAt(k, L"Reverse clip", [on](Clip& x) { x.reverse = on; }); return L"reverse " + std::to_wstring(on); }
        if (cmd == L"clip_look") {   // clip_look <i> <bright|contrast|sat|temp|expo|filter|amount> <v>
            if (!okK) return L"FAIL no clip";
            std::wstring f = word(1);
            double v = wcstod(word(2).c_str(), nullptr);
            SetClipAt(k, L"Look", [&](Clip& x) {
                if (f == L"bright") x.look.bright = (float)v; else if (f == L"contrast") x.look.contrast = (float)v; else if (f == L"sat") x.look.sat = (float)v;
                else if (f == L"temp") x.look.temp = (float)v; else if (f == L"expo") x.look.expo = (float)v; else if (f == L"amount") x.look.amount = (float)v;
                else if (f == L"tint") x.look.tint = (float)v;
                else if (f == L"shadows") x.look.shadows = (float)v;
                else if (f == L"highlights") x.look.highlights = (float)v;
                else if (f == L"sharpen") x.look.sharpen = (float)v;
                else if (f == L"blur") x.look.blur = (float)v;
                else if (f == L"filter") {
                    static const wchar_t* n[] = {L"none", L"bw", L"warm", L"cool", L"vivid", L"fade", L"vintage", L"green", L"magenta", L"shadows", L"highlights", L"sharpen", L"blur"};
                    static_assert(std::size(n) == kFilterCount);
                    for (int i = 0; i < kFilterCount; ++i) if (word(2) == n[i]) x.look.filter = i;
                }
            });
            return L"look " + LookFilterChain(ed_.clips[std::min<size_t>(k, ed_.clips.size() - 1)].look);
        }
        if (cmd == L"clip_kb") {   // clip_kb <i> <x0 y0 z0 x1 y1 z1> | clip_kb <i> off
            if (!okK) return L"FAIL no clip";
            if (word(1) == L"off") { SetClipAt(k, L"Zoom / pan off", [](Clip& x) { x.kb.on = false; }); return L"kb off"; }
            float v[6];
            for (int i = 0; i < 6; ++i) v[i] = (float)num(1 + i);
            SetClipAt(k, L"Zoom / pan", [&](Clip& x) { x.kb.on = true; x.kb.x0 = v[0]; x.kb.y0 = v[1]; x.kb.z0 = v[2]; x.kb.x1 = v[3]; x.kb.y1 = v[4]; x.kb.z1 = v[5]; });
            return L"kb on";
        }
        if (cmd == L"freeze") { FreezeFrame(arg.empty() ? 2.0 : num(0)); return L"freezing"; }
        if (cmd == L"reattach") {
            bool ok = ReattachAudio(k);
            return Format(L"reattach=%d items=%zu", ok, ed_.tr.items.size());
        }
        if (cmd == L"detach") { if (!okK) return L"FAIL no clip"; DetachAudio(k); return Format(L"items %zu muted %d", ed_.tr.items.size(), ed_.clips[std::min<size_t>(k, ed_.clips.size() - 1)].mute); }
        if (cmd == L"marker") { if (!arg.empty()) { SeekTo(num(0), true); pendingT_ = num(0); lastTime_ = num(0); } ToggleMarker(); return Format(L"markers %zu", ed_.markers.size()); }
        if (cmd == L"marker_next") { JumpMarker(1); return Format(L"at %.3f", CurTime()); }
        if (cmd == L"marker_prev") { JumpMarker(-1); return Format(L"at %.3f", CurTime()); }
        if (cmd == L"split_markers") { SplitAtMarkers(); return Format(L"clips %zu", ed_.clips.size()); }
        if (cmd == L"shape") { SetProjectShape(k); return L"sequence " + SeqFormatText(); }
        if (cmd == L"safe") { safeOn_ = num(0) != 0; Invalidate(); return safeOn_ ? L"safe on" : L"safe off"; }
        if (cmd == L"duck") {   // duck <item id> <0|1> [dB]
            int id = k;
            bool on = num(1) != 0;
            double db = num(2);
            Change(L"Ducking", [&](Edits& e) { for (auto& it : e.tr.items) if (it.id == id) it.duck = on; if (db == db) e.duckDb = db; });
            auto c = SpeechCurve();
            double sum = 0;
            if (c) for (float x : *c) sum += x;
            return Format(L"duck %d speech %.2f s of %zu", on, sum / 100.0, c ? c->size() : 0);
        }
        if (cmd == L"voice") { int id = k; Change(L"Voice", [&](Edits& e) { for (auto& it : e.tr.items) if (it.id == id) it.voice = num(1) != 0; }); return L"ok"; }
        if (cmd == L"vo_countin") { voCountIn_ = num(0) != 0; return L"count-in " + std::to_wstring(voCountIn_); }
        if (cmd == L"vo_start") { StartVoiceOver(); return voPhase_ ? L"recording" : L"FAIL vo"; }
        if (cmd == L"vo_stop") { StopVoiceOver(true); return L"stopped"; }
        if (cmd == L"vo_level") return Format(L"level %.3f secs %.2f phase %d", vo_->Level(), vo_->Seconds(), voPhase_);
        if (cmd == L"autosave_now") { AutosaveNow(); return Format(L"autosave %d writes on=%d file=%s", autosaveWrites_, autosaveOn_, autosaveFile_.c_str()); }
        if (cmd == L"crash") { if (TestMode()) { Log(L"edit.av: test crash"); TerminateProcess(GetCurrentProcess(), 3); } return L"FAIL crash"; }
        if (cmd == L"restoring") return JobRunning() ? L"checking clips" : L"idle";
        if (cmd == L"recover") { if (recovery_.empty()) return L"FAIL no recovery"; RestoreRecovery(); return L"restoring"; }
        if (cmd == L"discard_recovery") { DiscardRecovery(); return L"discarded"; }
        if (cmd == L"expect:recovery") return (!recovery_.empty()) == (num(0) != 0) ? L"PASS recovery" : L"FAIL recovery " + std::to_wstring(!recovery_.empty());
        if (cmd == L"expect:markers") return (int)ed_.markers.size() == k ? L"PASS markers " + std::to_wstring(ed_.markers.size()) : L"FAIL markers " + std::to_wstring(ed_.markers.size());
        if (cmd == L"expect:renders") { int n = RendersPending(); return n == 0 ? L"PASS renders ready" : Format(L"FAIL renders pending %d", n); }
        if (cmd == L"edl_check") return Utf8ToWide(Url().c_str());
        return {};
    }
