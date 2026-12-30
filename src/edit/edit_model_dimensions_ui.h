// Inside ModelEditor. A uniform resize and the auto-fitted camera cancel
// visually. Keep one factor outside the pose/mesh, and bake it on export.
// Axis, mirror and center/ground edits continue in the same local coordinates.
    struct Unit { const wchar_t* name; const wchar_t* symbol; double metres; };
    static constexpr Unit units[] = {
        {L"", L"Choose units…", 1}, {L"millimetres", L"mm", .001}, {L"centimetres", L"cm", .01},
        {L"metres", L"m", 1}, {L"inches", L"in", .0254}, {L"feet", L"ft", .3048},
        {L"micrometres", L"µm", .000001}
    };
    int fileUnit_ = 0, displayUnit_ = 0;
    bool declaredUnit_ = false, measuredPose_ = false;
    double sizeScale_ = 1;

    void ReadUnits(const Scene& scene) {
        for (int i = 1; i < int(std::size(units)); ++i) if (scene.units == units[i].name) {
            fileUnit_ = displayUnit_ = i;
            declaredUnit_ = true;
            break;
        }
    }
    double ExportScale(bool metres) const {
        return sizeScale_ * (metres ? units[fileUnit_].metres : 1.);
    }
    double Extent(int k) const { return double(cur_->bmax[k]) - cur_->bmin[k]; }
    double Measurement(int k) const {
        return Extent(k) * ExportScale(true) / units[displayUnit_].metres;
    }
    bool FitsSize(double scale) const {
        if (!std::isfinite(scale) || scale <= 0) return false;
        for (int k = 0; k < 3; ++k) {
            double lo = cur_->bmin[k] * scale, hi = cur_->bmax[k] * scale;
            if (!std::isfinite(lo) || !std::isfinite(hi) || lo > hi || std::max(std::abs(lo), std::abs(hi)) > 1e30)
                return false;
            if (Extent(k) == 0) continue;
            double span = Extent(k) * scale;
            double stored = double(float(hi)) - float(lo);
            if (span < 1.175494351e-38 || std::abs(stored - span) > span * 2e-5) return false;
        }
        return true;
    }
    void ApplySize(double scale) {
        sizeScale_ = scale;
        RebuildPanel(); Invalidate();
    }
    void Resize(double next) {
        if (!cur_ || !FitsSize(next) || !FitsSize(next * units[fileUnit_].metres)) {
            Note(L"This size would lose precision. Try a different size or centre the model first.", true);
            return;
        }
        if (std::abs(next - sizeScale_) <= sizeScale_ * 1e-12) return;
        double before = sizeScale_;
        ApplySize(next);
        Note(Format(L"Resized proportionally · × %.8g", next));
        PushUndo(L"Resize model", [this, before] { ApplySize(before); }, [this, next] { ApplySize(next); });
    }
    void ResetTransforms() {
        if (xf_.Identity()) { Resize(1); return; }
        Xf before = xf_;
        double scale = sizeScale_;
        sizeScale_ = 1;
        ApplyXf(Xf{});
        PushUndo(L"Reset transforms", [this, before, scale] { sizeScale_ = scale; ApplyXf(before); },
                 [this] { sizeScale_ = 1; ApplyXf(Xf{}); });
    }
    void SetMeasurement(int axis, const std::wstring& input) {
        if (!fileUnit_ || !cur_ || (orig_->anim && !measuredPose_)) return;
        if (Extent(axis) <= 0) { Note(L"This axis is flat. Resize using a non-zero dimension.", true); return; }
        if (input == Format(L"%.8g", Measurement(axis))) return;
        auto first = input.find_first_not_of(L" \t");
        std::string digits;
        if (first != input.npos) {
            auto last = input.find_last_not_of(L" \t");
            for (size_t i = first; i <= last; ++i) {
                if (input[i] > 127) { digits.clear(); break; }
                digits.push_back(input[i] == L',' ? '.' : char(input[i]));
            }
        }
        double value = 0;
        auto end = digits.data() + digits.size();
        auto result = std::from_chars(digits.data(), end, value);
        if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value) || value <= 0) {
            Note(L"Enter a positive number without a unit or thousands separator.", true);
            return;
        }
        Resize(value * units[displayUnit_].metres / units[fileUnit_].metres / Extent(axis));
    }
    void MeasurePose() {
        if (playing_ || !cur_ || !orig_->anim) return;
        struct Bounds { float lo[3]{}, hi[3]{}; };
        auto box = std::make_shared<Bounds>();
        RunJob(L"Measuring this pose", [scene = cur_, box](Job& job, std::wstring& err) {
            if (!scene->VertexCount()) return false;
            for (size_t i = 0; i < scene->pos.size(); ++i) {
                if (!(i & 65535) && job.Cancelled()) return false;
                float v = scene->pos[i];
                if (!std::isfinite(v)) { err = L"Cannot measure this pose."; return false; }
                auto k = i % 3;
                if (i < 3 || v < box->lo[k]) box->lo[k] = v;
                if (i < 3 || v > box->hi[k]) box->hi[k] = v;
            }
            return true;
        }, [this, box](bool ok, bool cancelled, const std::wstring& e) {
            if (!ok) { if (!cancelled) Note(e, true); return; }
            std::copy_n(box->lo, 3, cur_->bmin);
            std::copy_n(box->hi, 3, cur_->bmax);
            measuredPose_ = true;
            RebuildPanel(); Invalidate();
        });
    }
    int factor_ = 0;
    void ScalePanel(Panel& p) {
        // Selecting a preset should never resize a model while browsing with the keyboard.
        static constexpr double factors[] = {.5, 2., .1, 10., .001, 1000., 25.4};
        p.Dropdown(L"Scale relative to current size", {
            L"Half size\t× 0.5", L"Double size\t× 2", L"One tenth\t× 0.1", L"Ten times\t× 10",
            L"One thousandth\t× 0.001", L"One thousand times\t× 1,000", L"25.4 times\t× 25.4"
        }, factor_, [this](int i) { factor_ = i; RebuildPanel(); Invalidate(); });
        p.Buttons({{0, L"Apply scale", [this] { Resize(sizeScale_ * factors[factor_]); }}});
        if (sizeScale_ != 1) p.Label(Format(L"Current scale · %.8g× the original", sizeScale_), false);
    }
    void SizePanel(Panel& p) {
        p.Section(L"Dimensions");
        std::vector<std::wstring> options;
        for (auto& u : units) options.emplace_back(u.symbol);
        if (!declaredUnit_) {
            p.Dropdown(L"File units", options, fileUnit_, [this](int i) {
                fileUnit_ = displayUnit_ = i;
                RebuildPanel(); Invalidate();
            });
        }
        if (!fileUnit_) {
            p.Label(L"This file has no declared units. Choose what one coordinate represents before entering a size.");
            return;
        }
        if (orig_->anim && !measuredPose_) {
            if (playing_) p.Label(L"Pause to measure the current pose.");
            else p.Buttons({{0, L"Measure this pose", [this] { MeasurePose(); }}});
            return;
        }
        options.erase(options.begin());
        p.Dropdown(L"Measure in", options, displayUnit_ - 1, [this](int i) {
            displayUnit_ = i + 1;
            RebuildPanel(); Invalidate();
        });
        const wchar_t* labels[] = {L"Width", L"Height", L"Depth"};
        std::vector<Panel::Num> fields;
        for (int k = 0; k < 3; ++k) {
            Panel::Num field;
            field.label = labels[k]; field.isText = true;
            field.text = Format(L"%.8g", Measurement(k));
            field.onText = [this, k](const std::wstring& text) { SetMeasurement(k, text); };
            fields.push_back(std::move(field));
        }
        if (std::any_of(fields.begin(), fields.end(), [](const auto& f) { return f.text.size() > 7; })) {
            for (auto& f : fields) p.Numbers({std::move(f)});
        } else p.Numbers(std::move(fields));
        p.Label(L"Edit one dimension to scale all three axes proportionally.");
        p.Label(Format(L"OBJ, STL and PLY use %s coordinates. GLB and glTF use metres.", units[fileUnit_].symbol));
    }
    std::wstring DimensionInfo() const {
        if (!cur_ || !fileUnit_ || (orig_->anim && !measuredPose_)) return L"dimensions unavailable";
        return Format(L"dimensions %.10g %.10g %.10g %s scale %.10g", Measurement(0), Measurement(1),
                      Measurement(2), units[displayUnit_].symbol, sizeScale_);
    }
