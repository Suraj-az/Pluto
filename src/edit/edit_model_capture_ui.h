// Inside ModelEditor. The selected output mode determines which GLB and
// PNG writers the Save dialog offers. Duplicate extension choices are ambiguous.
    bool poseOnly_ = false;
    int background_ = 0, snapshotSize_ = 1, movieSize_ = 1;

    ExportSize SnapshotSize() const {
        auto v = ViewRect();
        double w = std::max(1., double(v.right) * Scale()), h = std::max(1., double(v.bottom) * Scale());
        double edge = std::max(w, h);
        const double choices[] = {edge, 2 * edge, 1280, 1920, 3840};
        double scale = std::min(4096., choices[snapshotSize_]) / edge;
        if (!snapshotSize_) return {std::max(1, int(w * scale)), std::max(1, int(h * scale))};
        return {std::max(1, int(std::round(w * scale))), std::max(1, int(std::round(h * scale)))};
    }
    ExportSize RangeSize(int fmt, int option) const {
        auto size = (fmt == kGif ? kGifSizes : kVideoSizes)[option >= 0 && option < 4 ? option : movieSize_];
        if (!size.w) {
            auto v = ViewRect();
            double edge = std::max(1.f, std::max(v.right, v.bottom) * Scale());
            double factor = Scale() * std::min(1., 4096. / edge);
            size = {int(v.right * factor), int(v.bottom * factor)};
        }
        if (fmt == kMp4) return {std::max(16, size.w) & ~1, std::max(16, size.h) & ~1};
        return {std::max(1, size.w), std::max(1, size.h)};
    }
    bool DarkOutput() const { return background_ == 2 || ((background_ == 0 || background_ == 3) && GetTheme().dark); }
    std::wstring CaptureText(int fmt, int option) const {
        bool single = fmt == kPng;
        auto size = single ? SnapshotSize() : RangeSize(fmt, option);
        bool alpha = background_ == 3 && (single || fmt == kPngSeq);
        auto text = Format(L"Current camera · %d × %d px · %s", size.w, size.h,
                           alpha ? L"transparent PNG" : DarkOutput() ? L"dark studio" : L"light studio");
        if (Animated()) {
            if (single) text += Format(L"\nCurrent pose · frame %d", FrameAt(time_) + 1);
            else text += Format(L"\nClip %d · frames %d–%d · %d frames at %.5g fps", clip_ + 1, in_ + 1, out_ + 1,
                                out_ - in_ + 1, A().fps);
        }
        if (alpha) text += L"\nGrid off. Transparency renders each frame twice.";
        else text += opts_.grid ? L"\nGrid on." : L"\nGrid off.";
        if (std::max(size.w, size.h) >= 3000) text += L" Large frames require extra GPU memory.";
        return text;
    }
    void CapturePanel(Panel& p) {
        if (Animated()) {
            p.Dropdown(L"GLB and PNG output", {L"Selected animation range", L"Current pose only"}, poseOnly_ ? 1 : 0,
                       [this](int i) { poseOnly_ = i == 1; RebuildPanel(); Invalidate(); });
        }
        p.Buttons({{ui::Icon::Export, reviewing_ ? L"Hide export review" : L"Review export", [this] {
            reviewing_ = !reviewing_; RebuildPanel(); Invalidate();
        }}});
        if (!reviewing_) return;
        p.Section(L"Camera and output");
        p.Dropdown(L"Background", {L"Match app", L"Light studio", L"Dark studio", L"Transparent PNG"}, background_,
                   [this](int i) { background_ = i; RebuildPanel(); Invalidate(); });
        if (Animated() && !poseOnly_) {
            p.Dropdown(L"Frame size", {L"1280 × 720", L"1920 × 1080", L"3840 × 2160", L"Same as the view"}, movieSize_,
                       [this](int i) { movieSize_ = i; RebuildPanel(); Invalidate(); });
            p.Label(CaptureText(kPngSeq, movieSize_), false);
            p.Label(L"PNG writes one file per frame. Video and GIF are opaque. Confirm the final size in Save a copy.");
        } else {
            p.Dropdown(L"Snapshot size", {L"Same as the view", L"Twice the view", L"1280 px long edge", L"1920 px long edge",
                       L"3840 px long edge"}, snapshotSize_, [this](int i) { snapshotSize_ = i; RebuildPanel(); Invalidate(); });
            p.Label(CaptureText(kPng, 0), false);
        }
        p.Toggle(L"Show grid", opts_.grid, [this](bool on) {
            opts_.grid = on; frameDirty_ = true; RebuildPanel(); Invalidate();
        });
    }
    static bool CaptureFrame(Renderer& renderer, FrameCB frame, RenderOpts opts, int w, int h, bool transparent,
                             std::vector<uint8_t>& pixels, Job& job, std::wstring& error) {
        if (job.Cancelled()) return false;
        auto render = [&](std::vector<uint8_t>& target) {
            if (renderer.Snapshot(frame, opts, w, h, target, true)) return true;
            error = L"Cannot render this size. Try a smaller output."; return false;
        };
        if (!transparent) return render(pixels);
        // Snapshot returns opaque BGRA. Render identical geometry and lighting
        // over black and white to recover coverage, including antialiased edges.
        opts.grid = false;
        std::fill_n(frame.bgTop, 4, 0.f);
        std::fill_n(frame.bgBottom, 4, 0.f);
        if (!render(pixels) || job.Cancelled()) return false;
        std::fill_n(frame.bgTop, 3, 1.f);
        std::fill_n(frame.bgBottom, 3, 1.f);
        std::vector<uint8_t> white;
        if (!render(white)) return false;
        for (size_t i = 0; i < pixels.size(); i += 4) {
            if (!(i & 65535) && job.Cancelled()) return false;
            int diff = 0;
            for (int k = 0; k < 3; ++k) diff += white[i+k] - pixels[i+k];
            int a = 255 - std::clamp((diff + 1) / 3, 0, 255);
            if (a <= 1) a = 0;
            pixels[i+3] = uint8_t(a);
            for (int k = 0; k < 3; ++k)
                pixels[i+k] = a ? uint8_t(std::min(255, (pixels[i+k] * 255 + a/2) / a)) : 0;
        }
        return true;
    }
    static bool UploadOutput(Renderer& renderer, const Scene& scene, IWICImagingFactory* wic, Job& job, std::wstring& e) {
        if (job.Cancelled() || !renderer.CreateDevice(e, true) || !renderer.Upload(scene, e)) return false;
        for (size_t i = 0; i < scene.textures.size(); ++i) {
            if (job.Cancelled()) return false;
            std::vector<uint8_t> px;
            int w = 0, h = 0;
            if (DecodeTexture(wic, scene.textures[i], px, w, h) && !renderer.UploadTexture(i, px.data(), w, h)) {
                e = L"Cannot load a texture into the output renderer."; return false;
            }
        }
        return !job.Cancelled();
    }
    SaveWork CaptureStill() {
        const auto size = SnapshotSize();
        auto frame = StudioFrame(cam_, frameMin_, frameMax_, DarkOutput(), size.w, size.h);
        return [frame, size, scene = cur_, opts = opts_, alpha = background_ == 3,
                wic = WIC()](const std::wstring& tmp, Job& job, std::wstring& e) {
            job.Progress(.1f, L"Preparing the camera");
            Renderer renderer;
            if (!UploadOutput(renderer, *scene, wic, job, e)) return false;
            std::vector<uint8_t> px;
            job.Progress(.5f, L"Rendering the snapshot");
            if (!CaptureFrame(renderer, frame, opts, size.w, size.h, alpha, px, job, e)) return false;
            renderer.Release();
            job.Progress(.9f, L"Writing PNG");
            return !job.Cancelled() && WritePng(wic, px, size.w, size.h, tmp, e);
        };
    }
