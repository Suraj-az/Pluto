// Included inside ImageEditor. Sample the editor proxy only while an inspector
// needs it. The worker never touches the window or its drawing context.
    std::vector<unsigned> histogram_;
    std::wstring inspectionError_, checkedSize_;
    uint64_t inspectionId_ = 0, estBytes_ = 0;
    unsigned inspectionRuns_ = 0;
    bool estWanted_ = false, estRunning_ = false;

    void MarkEstimate() {
        ++inspectionId_;
        inspectionError_.clear();
        checkedSize_.clear();
        estBytes_ = 0;
        histogram_.clear();
        estWanted_ = CurrentTool() == tAdjust || CurrentTool() == tSaveOpts;
        ScheduleInspector(estWanted_ ? 350 : 0);
        Invalidate();
    }

    void OnInspectorIdle() override {
        if (!estWanted_ || !Ready() || InspectorHidden()) return;
        if (JobRunning() || adjBefore_ || padBefore_ || geoBefore_) { ScheduleInspector(350); return; }
        bool histogram = CurrentTool() == tAdjust;
        if (!histogram && CurrentTool() != tSaveOpts) return;
        if (!DC() || !proxyBmp_) { inspectionError_ = L"Sample unavailable"; RebuildPanel(); return; }
        InspectionInput sample;
        DC()->GetDevice(&sample.device);
        sample.bitmap = proxyBmp_;
        sample.scale = proxyScale_;
        auto token = inspectionId_;
        auto sj = std::make_shared<SaveJob>();
        sj->src = src_; sj->srcPath = srcPath_; sj->st = st_;
        if (!histogram) {
            sj->encoder = SaveEncoder();
            sj->quality = saveQ_;
            sj->flattenWhite = !Encoders()[sj->encoder].alpha;
        }
        auto bins = std::make_shared<std::vector<unsigned>>();
        auto bytes = std::make_shared<uint64_t>(0);
        estWanted_ = false;
        estRunning_ = true;
        ++inspectionRuns_;
        RunJob(histogram ? L"Sampling brightness" : L"Estimating size",
            [wic = WIC(), sj, histogram, sample, bins, bytes, opened = sourceRevision_](Job& j, std::wstring& err) {
                if (!histogram && !opened.Matches(ReadEditFileRevision(sj->srcPath))) {
                    err = L"Original changed. Reopen the image."; return false;
                }
                PrivacyReview result;
                if (!ReviewImage(wic, *sj, false, result, j, err, histogram ? 384 : 768, &sample)) return false;
                auto& frame = result.frame;
                if (histogram) {
                    bins->resize(64);
                    // PBGRA to luminance. Transparent margins should not look like clipped blacks.
                    for (size_t i = 0; i < frame.pixels.size(); i += 4) {
                        auto* p = frame.pixels.data() + i;
                        if (p[3] < 16) continue;
                        int luma = (54*p[2] + 183*p[1] + 19*p[0]) * 255 / (256*p[3]);
                        ++(*bins)[std::min(63, luma / 4)];
                    }
                } else {
                    bool alpha = !sj->flattenWhite && (sj->src.alpha || sj->st.g.pad.NeedsAlpha());
                    if (!EncodedSize(wic, sj->encoder, sj->quality, frame.w, frame.h, frame.pixels.data(),
                                     alpha, *bytes, err, [&] { return j.Cancelled(); })) return false;
                    auto o = OutSize(sj->src, sj->st.g);
                    *bytes = uint64_t(*bytes * (double(o.width)*o.height / (double(frame.w)*frame.h)));
                }
                return !j.Cancelled();
            }, [this, token, bins, bytes](bool ok, bool cancelled, const std::wstring& err) {
                estRunning_ = false;
                if (cancelled || token != inspectionId_) return;
                if (ok) { histogram_ = std::move(*bins); estBytes_ = *bytes; }
                else inspectionError_ = err.starts_with(L"Original changed") ? err : L"Sample unavailable";
                RebuildPanel();
                Invalidate();
            }, JobFlags::Quiet);
    }

    void AdjustOverview(Panel& p) {
        p.Section(L"Brightness histogram");
        p.Histogram(histogram_);
        if (histogram_.empty()) p.Label(inspectionError_.empty() ? L"Sampling the edited picture…" : inspectionError_);
        else {
            unsigned total = 0;
            for (auto count : histogram_) total += count;
            p.Label(total ? Format(L"Darkest %.1f%%     ·     Brightest %.1f%%",
                    100. * histogram_.front() / total, 100. * histogram_.back() / total) : L"No visible pixels");
        }
        p.Dropdown(L"Starting point", {L"Choose a preset", L"Brighten", L"Warm portrait", L"Soft contrast", L"Black & white"},
            0, [this](int choice) {
                if (!choice) return;
                State before = st_;
                auto& a = st_.a;
                a = {};
                if (choice == 1) { a.exposure = .35f; a.shadows = 35; a.highlights = -15; }
                if (choice == 2) { a.temperature = 18; a.balanceTint = 6; a.vibrance = 10; }
                if (choice == 3) { a.contrast = -12; a.highlights = -24; a.shadows = 22; }
                if (choice == 4) { a.bw = true; a.contrast = 10; }
                Commit(L"Photo preset", before);
                RebuildPanel();
            });
        p.Buttons({{0, L"Reset all", [this] { ResetAdjustments(0); }}});
    }
    void ResetAdjustments(int section) {
        auto& a = st_.a;
        if (!section && a.Identity()) return;
        if (section == 1 && !a.brightness && !a.contrast && !a.exposure && !a.highlights && !a.shadows && !a.levels) return;
        if (section == 2 && !a.temperature && !a.balanceTint && !a.hue && !a.saturation && !a.vibrance && !a.bw && !a.tintAmount) return;
        if (section == 3 && !a.sharpen && !a.blur) return;
        State b = st_;
        if (!section) a = {};
        if (section == 1) {
            a.brightness = a.contrast = a.exposure = a.highlights = a.shadows = 0;
            a.levels = false;
            for (int i = 0; i < 3; ++i) { a.lo[i] = 0; a.hi[i] = 1; }
        }
        if (section == 2) {
            a.temperature = a.balanceTint = a.hue = a.saturation = a.vibrance = a.tintAmount = 0;
            a.tint = Adjust{}.tint; a.bw = false;
        }
        if (section == 3) a.sharpen = a.blur = 0;
        Commit(L"Reset adjustments", b);
        RebuildPanel();
    }

    std::wstring EstimateText() {
        if (!checkedSize_.empty()) return checkedSize_;
        if (!inspectionError_.empty()) return inspectionError_;
        if (!estBytes_) return L"Estimating size…";
        return (Encoders()[SaveEncoder()].quality && FitBytes() ? L"Estimate before fitting · " : L"Estimated size · ") + FormatSize(estBytes_);
    }
    void CheckSize() {
        if (!Ready() || JobRunning()) { Note(L"Wait for the current operation to finish"); return; }
        SaveRequest r;
        r.format = SaveEncoder();
        std::wstring err;
        auto work = PrepareSave(r, err);
        if (!work) { Note(err, true); return; }
        auto result = lastResult_;
        ScheduleInspector(0);
        estWanted_ = false;
        RunJob(L"Checking exact size", [work](Job& j, std::wstring& e) {
            EditSaveStage stage;
            if (stage.Create(EditTempPath(L"measure", L"img"))) { e = L"Temporary folder unavailable"; return false; }
            return work(stage.File(), j, e);
        }, [this, result](bool ok, bool cancelled, const std::wstring& e) {
            if (cancelled) { MarkEstimate(); return; }
            checkedSize_ = ok ? L"Measured · " + *result : e;
            Note(checkedSize_, !ok);
            RebuildPanel();
        });
    }
