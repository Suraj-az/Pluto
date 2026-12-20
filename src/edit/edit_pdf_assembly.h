// Included inside PdfEditor. Use the same image page builder as PDF packs.
// Prepare all sources on workers before publishing one undoable insertion.
    bool actualSize_ = false;
    int targetPage_ = 1;
    bool beforeSelection_ = false;

    void AssemblyPanel(Panel& p) {
        p.Buttons({{0, L"Duplicate selected", [this] { DuplicatePages(); }}});
        p.Numbers({{L"Move to page", double(std::min(targetPage_,int(model_.size()))), 1,
                    double(model_.size()), 0, L"", [this](double n) { targetPage_ = int(n); }}});
        p.Buttons({{0,L"Move before",[this] { MoveTo(targetPage_ - 1); }},
                   {0,L"Move after",[this] { MoveTo(targetPage_); }}});
        p.Section(L"Insert pages");
        p.Dropdown(L"Position", {L"After selection",L"Before selection",L"End of document"},
            insertAtEnd_ ? 2 : beforeSelection_ ? 1 : 0, [this](int i) {
                beforeSelection_ = i == 1;
                insertAtEnd_ = i == 2;
            });
        p.Dropdown(L"Picture size", {L"Fit A4 with 10 mm margins", L"Actual size (96 dpi minimum)"},
            actualSize_ ? 1 : 0, [this](int i) { actualSize_ = i == 1; });
        p.Buttons({{ui::Icon::Add, L"Insert files…", [this] { PickAndInsert(); }},
                   {ui::Icon::Export, L"Extract…", [this] { Extract(); }, false, true, L"Extract selected pages to a new PDF"}});
        p.Label(L"Drop PDFs, JPEGs or PNGs here. Review the new pages before saving. Undo removes the whole insertion.");
    }

    void AddPages(Model& pages, int at, bool duplicate) {
        if (pages.empty()) return;
        Model before = model_;
        at = std::clamp(at, 0, int(model_.size()));
        sel_.clear();
        for (auto& pg : pages) {
            pg.id = nextId_++;
            for (auto& a : pg.annots) a.id = nextId_++;
            sel_.push_back(at + int(sel_.size()));
        }
        model_.insert(model_.begin()+at, std::make_move_iterator(pages.begin()), std::make_move_iterator(pages.end()));
        current_ = at;
        PickOnly();
        Commit(duplicate ? L"Duplicate pages" : L"Insert pages", std::move(before));
        Show(at, false);
    }
    void DuplicatePages() {
        if (sel_.empty()) return;
        FinishText();
        if (model_.size()+sel_.size() > 10000) { Note(L"Choose fewer pages. The limit is 10,000 pages.",true); return; }
        Model copies;
        for (int i : sel_) copies.push_back(model_[i]);
        AddPages(copies,sel_.back()+1,true);
    }

    void PickAndInsert() {
        if (TestMode() || JobRunning()) return;
        ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
        COMDLG_FILTERSPEC spec[] = {{L"PDFs and pictures", L"*.pdf;*.jpg;*.jpeg;*.png"},
                                    {L"PDF documents", L"*.pdf"}, {L"Pictures", L"*.jpg;*.jpeg;*.png"}};
        DWORD flags = 0;
        dlg->GetOptions(&flags);
        dlg->SetOptions(flags | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        dlg->SetFileTypes(3, spec);
        dlg->SetTitle(L"Insert PDFs or pictures");
        if (FAILED(dlg->Show(Hwnd()))) return;
        ComPtr<IShellItemArray> items;
        DWORD n = 0;
        if (FAILED(dlg->GetResults(&items)) || FAILED(items->GetCount(&n))) return;
        if (n > 64) { Note(L"Choose up to 64 files at once.",true); return; }
        std::vector<std::wstring> paths;
        for (DWORD i = 0; i < n; ++i) {
            ComPtr<IShellItem> item;
            PWSTR p = nullptr;
            if (FAILED(items->GetItemAt(i,&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&p))) {
                Note(L"Cannot read a selected file name.",true); return;
            }
            paths.emplace_back(p);
            CoTaskMemFree(p);
        }
        InsertFiles(std::move(paths));
    }
    void OnDropFiles(const std::vector<std::wstring>& paths, D2D1_POINT_2F) override {
        if (loaded_ && !JobRunning()) InsertFiles(paths);
    }

    static bool StagePages(Engine& eng, const std::vector<std::wstring>& paths, bool actual, size_t room,
                           Model& pages, Job& job, std::wstring& err) {
        // Roll back only the sources opened here. A blocking job in this editor
        // prevents competing changes to the document. Rendering can continue.
        size_t start = 0;
        OnEngineAndWait([&] { start = eng.sources.size(); });
        struct Rollback {
            Engine& eng;
            size_t start;
            bool committed = false;
            ~Rollback() {
                if (!committed) OnEngineAndWait([&] {
                    while (eng.sources.size() > start) {
                        auto& src = eng.sources.back();
                        g_api.FPDF_CloseDocument(src->doc);
                        CloseHandle(src->file);
                        eng.sources.pop_back();
                    }
                });
            }
        } cleanup{eng,start};
        uint64_t pictureBytes = 0;
        for (const auto& path : paths) {
            if (job.Cancelled() || eng.closed) return false;
            auto ext = ExtOf(path);
            auto rev = ReadEditFileRevision(path);
            if (!rev.Valid()) { err = NameOf(path) + L": " + SysErrorText(rev.error); return false; }
            std::unique_ptr<EditSaveStage> stage;
            if (ext != L"pdf") {
                if (ext != L"jpg" && ext != L"jpeg" && ext != L"png") {
                    err = L"Choose PDFs, JPEGs or PNGs."; return false;
                }
                pictureBytes += rev.size;
                if (pictureBytes > (512ull<<20)) { err = L"Choose up to 512 MiB of pictures per import."; return false; }
                wchar_t dir[MAX_PATH+1]{};
                DWORD n = GetTempPathW(MAX_PATH+1,dir);
                if (!n || n > MAX_PATH) { err = L"Can't open the temporary folder."; return false; }
                stage = std::make_unique<EditSaveStage>();
                if (DWORD e = stage->Create(std::wstring(dir)+L"picture.pdf")) { err = SysErrorText(e); return false; }
                if (!ImagesToPdf({path},stage->File(),{!actual,10,32000000},job,err)) return false;
            }
            int idx = -1;
            std::vector<D2D1_SIZE_F> sizes;
            bool opened = false;
            OnEngineAndWait([&] {
                if (eng.closed || job.Cancelled()) return;
                if (!OpenSource(eng,stage ? stage->File() : path,&idx,sizes,err,&job,stage != nullptr)) return;
                if (eng.sources[idx]->risks & Encrypted) { err = L"Use the original viewer to keep encryption."; return; }
                eng.sources[idx]->path = path;
                eng.sources[idx]->picture = std::move(stage);
                opened = true;
            });
            if (!opened) { err = NameOf(path)+L": "+err; return false; }
            if (!rev.Matches(ReadEditFileRevision(path))) { err = NameOf(path)+L" changed. Insert again."; return false; }
            if (pages.size()+sizes.size() > room) { err = L"This insertion would exceed 10,000 pages."; return false; }
            for (size_t i = 0; i < sizes.size(); ++i)
                pages.push_back({0,idx,int(i),0,sizes[i].width,sizes[i].height,{}});
        }
        cleanup.committed = !pages.empty() && !eng.closed && job.BeginCommit();
        return cleanup.committed;
    }

    void InsertFiles(std::vector<std::wstring> paths) {
        if (!loaded_ || paths.empty() || JobRunning() || SaveBlockedReason()) return;
        if (paths.size() > 64) { Note(L"Choose up to 64 files at once.",true); return; }
        if (model_.size() >= 10000) { Note(L"The document already has 10,000 pages.",true); return; }
        FinishText();
        int at = insertAtEnd_ || sel_.empty() ? int(model_.size()) : beforeSelection_ ? sel_.front() : sel_.back()+1;
        auto pages = std::make_shared<Model>();
        RunJob(L"Inserting pages", [eng=eng_, paths=std::move(paths), pages, actual=actualSize_, room=10000-model_.size()]
               (Job& job,std::wstring& err) {
                   return StagePages(*eng,paths,actual,room,*pages,job,err);
               }, [this,pages,at](bool ok,bool cancelled,const std::wstring& err) {
                   if (!ok) { if (!cancelled) Note(L"Couldn't insert pages. "+err,true); return; }
                   AddPages(*pages,at,false);
                   Note(Format(L"Inserted %zu page%s. Review before saving.",pages->size(),pages->size()==1 ? L"" : L"s"));
               });
    }
