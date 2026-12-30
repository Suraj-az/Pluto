// Inside ModelEditor. Relinks belong to this export session. Keep the
// original scene, its source paths and the preview renderer untouched.
    ExportTextures slots_;
    bool reviewing_ = false;
    int reviewFormat_ = kGlb;
    size_t reviewSlot_ = 0;
    std::wstring lastResult_;

    std::wstring Manifest(int fmt, const std::wstring& path) const {
        if (!orig_) return {};
        std::wstring text;
        const bool mesh = fmt == kObj || fmt == kGlb || fmt == kGlbAnim || fmt == kGltf;
        if (fmt == kObj) {
            ObjFiles files(*orig_, slots_, path);
            text = Format(L"%zu files · OBJ, %s", files.images.size() + 2, files.material.c_str());
            size_t shown = 0;
            for (auto& [index, name] : files.images) {
                if (++shown > 3) { text += Format(L" and %zu more", files.images.size() - 3); break; }
                text += L", " + name;
            }
            text += L"\nY-up. Base colour and normal maps are saved as separate pictures.";
        } else if (fmt == kStl) {
            text = L"One STL · Z-up. Shape only, with one normal per face.";
        } else if (fmt == kPly) {
            text = L"One PLY · Y-up. Shape, normals, vertex colours and UV coordinates.";
        } else if (mesh) {
            text = fmt == kGltf ? L"One glTF" : L"One GLB";
            text += L" · Y-up, metres. PNG and JPEG textures are inside the file.";
            if (!fileUnit_) text += L" File units are unknown. Each coordinate will be treated as a metre.";
        }
        if (Animated()) text += fmt == kGlbAnim ? L"\nIncludes the selected animation range." : L"\nOnly the current pose is saved.";
        if (mesh || fmt == kStl || fmt == kPly) {
            auto lost = ExportLosses(*orig_, slots_, mesh && fmt != kObj, fmt == kObj, fmt == kPly);
            if (LosesNames(fmt)) lost.push_back(L"Object names and groups. Everything becomes one object");
            if (lost.empty()) text += L"\nNothing else this model uses is lost.";
            else {
                text += L"\nLost from this model:";
                for (auto& line : lost) text += L"\n• " + line;
            }
        }
        if (mesh) {
            size_t unavailable = 0, relinked = 0;
            for (auto& slot : slots_) { unavailable += slot.ext.empty(); relinked += !!slot.replacement; }
            if (unavailable) text += Format(L"\n%zu missing or unsupported texture%s will be omitted.", unavailable, unavailable == 1 ? L"" : L"s");
            if (relinked) text += Format(L"\n%zu replacement texture%s selected for export.", relinked, relinked == 1 ? L"" : L"s");
            if (!orig_->missingFiles.empty()) text += Format(L"\n%zu missing material file%s, including ", orig_->missingFiles.size(), orig_->missingFiles.size() == 1 ? L"" : L"s") + orig_->missingFiles.front();
        }
        return text;
    }

    void ExportReviewPanel(Panel& p) {
        if (!reviewing_) return;
        p.Section(L"Export review");
        std::vector<std::wstring> formats{L"GLB", L"glTF", L"OBJ", L"STL", L"PLY"};
        if (Animated()) formats.push_back(L"GLB with animation");
        int selected = reviewFormat_ == kGlbAnim ? 5 : reviewFormat_;
        p.Dropdown(L"Compare formats", formats, selected, [this](int i) {
            reviewFormat_ = i == 5 ? kGlbAnim : i;
            RebuildPanel(); Invalidate();
        });
        p.Label(Manifest(reviewFormat_, FileName()), false);
        p.Label(L"Choose the final format in Save a copy. Companion names follow the final filename.");
        if (reviewFormat_ == kObj) p.Label(L"Use a fresh folder for the OBJ, material and any texture files.");
        if (!lastResult_.empty()) p.Label(lastResult_, false);
        if (!slots_.empty()) {
            reviewSlot_ = std::min(reviewSlot_, slots_.size() - 1);
            p.Section(Format(L"Texture %zu of %zu", reviewSlot_ + 1, slots_.size()));
            auto& slot = slots_[reviewSlot_];
            auto& t = orig_->textures[reviewSlot_];
            auto source = !t.path.empty() ? t.path : !t.ref.empty() ? t.ref : L"Embedded image";
            p.Label(source, false);
            p.Label(slot.ext.empty() ? L"Missing or unsupported for export" :
                    slot.replacement ? L"Replacement for export · " + slot.replacement->path : L"Available · " + slot.ext);
            p.Buttons({{0, L"Previous", [this] { --reviewSlot_; RebuildPanel(); }, false, reviewSlot_ > 0},
                       {0, L"Next", [this] { ++reviewSlot_; RebuildPanel(); }, false, reviewSlot_ + 1 < slots_.size()}});
            p.Buttons({{ui::Icon::Folder, L"Relink for export…", [this] { PickReplacement(); }}});
            p.Label(L"Pick a local PNG or JPEG. This affects exported materials only. The preview and original links stay unchanged.");
        }
    }
    void PickReplacement() {
        if (TestMode()) return;
        ComPtr<IFileOpenDialog> dialog;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return;
        COMDLG_FILTERSPEC type{L"PNG or JPEG", L"*.png;*.jpeg;*.jpg"};
        dialog->SetFileTypes(1, &type);
        dialog->SetOptions(FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_NOCHANGEDIR | FOS_DONTADDTORECENT);
        if (dialog->Show(Hwnd()) != S_OK) return;
        ComPtr<IShellItem> result;
        PWSTR path = nullptr;
        if (SUCCEEDED(dialog->GetResult(&result)) && SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            std::wstring local = path;
            CoTaskMemFree(path);
            Relink(local);
        }
    }
    void SetLink(size_t i, const ExportTexture& slot) {
        slots_[i] = slot;
        reviewSlot_ = i;
        RebuildPanel(); Invalidate();
    }
    void Relink(const std::wstring& path) {
        if (reviewSlot_ >= slots_.size()) return;
        size_t index = reviewSlot_;
        size_t budget = 64u << 20;
        for (size_t i = 0; i < slots_.size(); ++i) if (i != index && slots_[i].replacement)
            budget -= slots_[i].replacement->encoded.size();
        auto tex = std::make_shared<Texture>();
        auto result = std::make_shared<ExportTexture>();
        RunJob(L"Checking replacement texture", [tex, result, path, budget, wic = WIC()](Job& job, std::wstring& error) {
            if (path.size() < 4 || path[1] != L':' || path[2] != L'\\' ||
                GetDriveTypeW(path.substr(0, 3).c_str()) == DRIVE_REMOTE ||
                (GetFileAttributesW(path.c_str()) & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
                error = L"Choose a regular local file."; return false;
            }
            if (!ReadWholeFile(path, tex->encoded, std::min<size_t>(budget, 32u << 20))) {
                error = L"Cannot read this image. Use up to 32 MB per replacement and 64 MB in total."; return false;
            }
            tex->path = path;
            tex->maxSize = 512;
            result->Inspect(*tex);
            std::vector<uint8_t> px;
            int w = 0, h = 0;
            if (job.Cancelled()) return false;
            if (result->ext.empty() || !DecodeTexture(wic, *tex, px, w, h)) {
                error = L"Choose a readable PNG or JPEG."; return false;
            }
            result->replacement = tex;
            return !job.Cancelled();
        }, [this, result, index](bool ok, bool cancelled, const std::wstring& e) {
            if (!ok) { if (!cancelled) Note(e, true); return; }
            auto before = slots_[index];
            SetLink(index, *result);
            size_t retained = result->replacement->encoded.size();
            if (before.replacement) retained += before.replacement->encoded.size();
            PushUndo(L"Relink export texture", [this, index, before] { SetLink(index, before); },
                     [this, index, result] { SetLink(index, *result); }, {}, retained);
            Note(L"Replacement ready for export.");
        });
    }
    // (the animated GLB is the only one written object by object)
    bool LosesNames(int fmt) const {
        return fmt != kGlbAnim && std::any_of(orig_->parts.begin(), orig_->parts.end(), [](auto& n) { return !n.empty(); });
    }
    bool ReviewOutput(int fmt, const std::wstring& path, std::wstring& err) {
        if (fmt != kObj && fmt != kGlb && fmt != kGlbAnim && fmt != kGltf && fmt != kStl && fmt != kPly) return true;
        const bool textured = !slots_.empty() || !orig_->missingFiles.empty();
        if (fmt != kObj && !textured && !Animated() && !(LosesNames(fmt) && (fmt == kGlb || fmt == kGltf)) &&
            ExportLosses(*orig_, slots_, fmt != kStl && fmt != kPly, false, fmt == kPly).empty()) return true;
        auto body = NameOf(path) + L"\n" + Manifest(fmt, path);
        if (fmt == kObj) body += L"\nExisting companion files will block this export.";
        if (Ask(L"Review model export", body, {L"&Export"}, L"", nullptr, 0) >= 0) return true;
        err = L"Export cancelled. Your edits are still available."; return false;
    }
    void OnSaved(const SaveRequest& request) override { ShowResult(request); }
    void ShowResult(const SaveRequest& request) {
        if (request.format < 0 || size_t(request.format) >= fmts_.size()) return;
        if (fmts_[request.format] == kObj) {
            auto files = ObjFiles(*orig_, slots_, request.path);
            lastResult_ = Format(L"Saved %zu files together in ", 2 + files.images.size()) + DirOf(request.path);
            Note(lastResult_);
        } else if (fmts_[request.format] == kPngSeq) {
            lastResult_ = Format(L"Saved %d PNG frame%s in ", out_ - in_ + 1, in_ == out_ ? L"" : L"s") + DirOf(request.path);
            Note(lastResult_);
        } else lastResult_ = L"Saved " + NameOf(request.path);
        RebuildPanel();
    }
