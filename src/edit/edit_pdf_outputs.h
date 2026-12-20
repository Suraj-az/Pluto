// Included inside PdfEditor. File review is tied to the current edit, not to
// a second import of the last saved PDF. A row can commit only once.
    enum OutputMode { SinglePages, EveryN, SeparateRanges, OrderedCopy, SelectedCopy };
    struct OutputRow {
        std::vector<int> pages; // zero-based indices into this edit, in output order
        std::wstring stem, path, error;
        bool numbered = false, written = false;
    };
    struct OutputList {
        std::vector<OutputRow> files;
        std::vector<uint32_t> ids;
        std::map<int,std::wstring> sources;
        std::wstring folder;
        unsigned risks = 0;
        size_t completed = 0;
        bool attempted = false;
    };
    std::shared_ptr<OutputList> outputs_;
    bool outputPanel_ = false, reverse_ = false;
    int outputMode_ = SinglePages, splitEvery_ = 2;
    size_t fileIndex_ = 0, outputPage_ = 0;
    std::wstring splitRanges_, outputBase_, outputFolder_, outputError_;
    size_t testStopAfter_ = 0;

    void ResetOutputs() {
        outputs_.reset();
        outputError_.clear();
        fileIndex_ = outputPage_ = 0;
    }
    void OutputSetup(int mode) {
        if (SaveBlockedReason() || !loaded_ || JobRunning()) return;
        FinishText();
        EndFill();
        SetTool(kSelect);
        PickOnly();
        ResetFind();
        overview_ = false;
        review_.reset();
        workspace_ = ExportPages;
        outputPanel_ = true;
        ResetOutputs();
        outputMode_ = mode;
        reverse_ = false;
        auto name = FileName();
        outputBase_ = name.substr(0,name.find_last_of(L'.'));
        outputFolder_ = DirOf(Path());
        if (outputFolder_.size()==2 && outputFolder_[1]==L':') outputFolder_ += L"\\";
        RebuildPanel();
        Invalidate();
    }
    void OutputFolder() {
        if (TestMode()) return;
        ComPtr<IFileOpenDialog> pick;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&pick)))) return;
        FILEOPENDIALOGOPTIONS opts{};
        pick->GetOptions(&opts);
        pick->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_DONTADDTORECENT);
        pick->SetTitle(L"Choose output folder");
        if (pick->Show(Hwnd()) != S_OK) return;
        ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (SUCCEEDED(pick->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH,&path))) {
            outputFolder_ = path;
            CoTaskMemFree(path);
            ResetOutputs();
            RebuildPanel();
        }
    }
    bool MakeRows(OutputList& plan, std::wstring& err) const {
        if (!extract::SafeComponent(outputBase_) || outputBase_.size()>215) {
            err = L"Choose a valid base name of up to 215 characters without a path."; return false;
        }
        if (model_.empty() || model_.size()>10000) { err = L"Choose a document of up to 10,000 pages."; return false; }
        plan.folder = outputFolder_;
        for (const auto& pg : model_) plan.ids.push_back(pg.id);
        if (outputMode_ == SelectedCopy) {
            if (sel_.empty()) { err = L"Select pages to extract."; return false; }
            plan.files.push_back({sel_,outputBase_ + L" (selected)"});
        } else {
            std::vector<std::pair<int,int>> ranges;
            if (outputMode_ == SeparateRanges || outputMode_ == OrderedCopy) {
                if (splitRanges_.size() > 32768) { err = L"Use fewer ranges."; return false; }
                bool token = false, wasDigit = false, space = false;
                for (auto ch : splitRanges_) {
                    if (ch==L',' || ch==L';') {
                        if (!token) { err=L"Enter a page or range between commas."; return false; }
                        token = wasDigit = space = false;
                    } else if (iswspace(ch)) space = true;
                    else {
                        if (space && wasDigit && iswdigit(ch)) { err=L"Separate page numbers with commas."; return false; }
                        token = true;
                        wasDigit = iswdigit(ch) != 0;
                        space = false;
                    }
                }
                if (!token) { err=L"Enter a page or range after each comma."; return false; }
                if (!ParsePageRanges(splitRanges_,int(model_.size()),ranges,err)) return false;
            } else {
                PdfSplitSpec spec;
                spec.every = outputMode_ == SinglePages ? 1 : splitEvery_;
                if (!SplitParts(int(model_.size()),spec,ranges,err)) return false;
            }
            size_t count = 0;
            if (outputMode_ == OrderedCopy) plan.files.push_back({{},outputBase_ + L" (ordered)"});
            for (auto [a,b] : ranges) {
                count += b-a+1;
                if (count > 10000) { err = L"Choose at most 10,000 output pages including repeats."; return false; }
                if (outputMode_ != OrderedCopy)
                    plan.files.push_back({{},outputBase_ + L" (" + PagesWhat(a,b) + L")"});
                auto& row = plan.files.back();
                for (int n=a; n<=b; ++n) row.pages.push_back(n-1);
            }
        }
        if (reverse_) for (auto& row : plan.files) std::reverse(row.pages.begin(),row.pages.end());
        return !plan.files.empty();
    }
    // Reserve duplicate proposals as well as names currently on disk. A
    // retry after a partial write never assigns another name to a saved row.
    static bool CheckNames(OutputList& plan, Job& job, std::wstring& err) {
        DWORD attr = GetFileAttributesW(plan.folder.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            err = L"Choose an available output folder."; return false;
        }
        std::set<std::wstring> reserved;
        std::map<std::wstring,int> next;
        for (auto& row : plan.files) if (row.written) reserved.insert(ToLower(row.path));
        for (auto& row : plan.files) if (!row.written) {
            if (job.Cancelled()) return false;
            row.error.clear();
            auto& n = next[row.stem];
            for (;;) {
                if (job.Cancelled()) return false;
                if (++n > 20000) { err = L"Choose a different base name."; return false; }
                auto name = row.stem + (n == 1 ? L"" : Format(L" (%d)",n)) + L".pdf";
                auto path = plan.folder + (plan.folder.ends_with(L'\\') ? L"" : L"\\") + name;
                if (reserved.contains(ToLower(path))) continue;
                if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
                DWORD error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND) { err = name + L" · " + SysErrorText(error); return false; }
                row.path = path;
                row.numbered = n > 1;
                reserved.insert(ToLower(path));
                break;
            }
        }
        return true;
    }
    static bool SameInput(const Source& source) {
        FILE_BASIC_INFO info{};
        LARGE_INTEGER size{};
        return GetFileInformationByHandleEx(source.file,FileBasicInfo,&info,sizeof info) &&
               info.LastWriteTime.QuadPart == source.written &&
               GetFileSizeEx(source.file,&size) && size.QuadPart == source.access.m_FileLen;
    }
    static bool InspectOutputs(Engine& engine, const Model& pages, OutputList& plan, Job& job, std::wstring& err) {
        for (const auto& row : plan.files) {
            size_t bytes = 0;
            for (int i : row.pages) {
                if (i<0 || i>=int(pages.size()) || pages[i].id != plan.ids[i]) {
                    err=L"Page order changed. Review the files again."; return false;
                }
                auto& page = pages[i];
                plan.sources.try_emplace(page.src);
                for (auto& a : page.annots) {
                    bytes += sizeof(a) + a.text.size()*sizeof(wchar_t) + a.pts.size()*sizeof(D2D1_POINT_2F)
                           + a.breaks.size()*sizeof(size_t);
                    if (bytes > (64u<<20)) { err=L"Too much repeated markup. Choose fewer pages."; return false; }
                }
            }
        }
        for (auto& [idx,name] : plan.sources) {
            if (job.Cancelled()) return false;
            bool valid = false;
            OnEngineAndWait([&] {
                if (idx < 0 || idx >= int(engine.sources.size())) return;
                auto& src = *engine.sources[idx];
                name = NameOf(src.path);
                valid = SameInput(src);
            });
            if (!valid) { err=L"An input changed. Reopen it before creating copies."; return false; }
            plan.risks |= Inspect(engine,idx,job);
        }
        if (plan.risks & Encrypted) { err=L"Use the original viewer to keep PDF encryption."; return false; }
        return CheckNames(plan,job,err);
    }
    // A successful encode is not sufficient. Reopen the private output before
    // exposing the name and compare all display dimensions and page counts.
    static bool WriteRow(Engine& engine, const Model& pages, const PdfMeta& meta, OutputRow& row,
                         Job& job, std::wstring& err, float start, float span) {
        if (!ReadEditFileRevision(row.path).Missing()) {
            err = L"Name unavailable. Check names again."; return false;
        }
        EditSaveStage stage;
        if (DWORD e = stage.Create(row.path)) { err = SysErrorText(e); return false; }
        Model sub;
        sub.reserve(row.pages.size());
        std::set<int> inputs;
        for (int k : row.pages) {
            if (job.Cancelled()) return false;
            sub.push_back(pages[k]);
            inputs.insert(pages[k].src);
        }
        bool ok = false;
        OnEngineAndWait([&] {
            auto unchanged = [&] {
                for (int i : inputs) if (!SameInput(*engine.sources[i])) {
                    err=L"An input changed. Reopen the document."; return false;
                }
                return true;
            };
            if (!unchanged() || job.Cancelled() || !BuildAndSave(engine,sub,stage.File(),err,job,&meta,start,span) ||
                job.Cancelled() || !unchanged()) return;
            Engine check;
            std::vector<D2D1_SIZE_F> sizes;
            int idx = -1;
            if (!OpenSource(check,stage.File(),&idx,sizes,err,&job)) return;
            auto& src = *check.sources[idx];
            g_api.FPDF_CloseDocument(src.doc);
            CloseHandle(src.file);
            if (sizes.size() != sub.size()) { err=L"Page count changed during export."; return; }
            for (size_t i = 0; i < sub.size(); ++i)
                if (std::abs(sizes[i].width-sub[i].DW())>.5f || std::abs(sizes[i].height-sub[i].DH())>.5f) {
                    err=L"Page dimensions changed during export."; return;
                }
            ok = true;
        });
        if (!ok || job.Cancelled()) return false;
        // Each file commits independently. Cancellation between commits is
        // still available through the outer job. Never replace a new arrival.
        Job commit;
        EditFileRevision published;
        if (DWORD e = stage.Publish(row.path,{ERROR_FILE_NOT_FOUND},commit,published)) {
            stage.DiscardUnpublished();
            err = SysErrorText(e); return false;
        }
        row.written = true;
        return true;
    }
    static bool WriteOutputs(Engine& engine, const Model& pages, const PdfMeta& meta,
                             OutputList& plan, Job& job, std::wstring& err, size_t stopAfter) {
        plan.attempted = true;
        for (auto& row : plan.files) {
            if (row.written) continue;
            if (job.Cancelled()) return false;
            row.error.clear();
            job.Progress(float(plan.completed)/plan.files.size(),Format(L"Writing %zu of %zu",plan.completed+1,plan.files.size()));
            if (!WriteRow(engine,pages,meta,row,job,err,float(plan.completed)/plan.files.size(),1.f/plan.files.size())) {
                if (!job.Cancelled()) row.error = err.empty() ? L"Check this file." : err;
                return false;
            }
            ++plan.completed;
            if (stopAfter && plan.completed == stopAfter) job.Cancel(); // isolated editor harness only
        }
        return true;
    }

    void ReviewOutputs(bool refresh = false, bool automate = false) {
        if (JobRunning() || !loaded_ || SaveBlockedReason()) return;
        FinishText();
        review_.reset();
        outputError_.clear();
        const bool recheck = refresh && outputs_;
        auto plan = recheck ? std::make_shared<OutputList>(*outputs_) : std::make_shared<OutputList>();
        if (!recheck && !MakeRows(*plan,outputError_)) {
            Note(outputError_,true);
            RebuildPanel();
            return;
        }
        auto pages = std::make_shared<Model>(model_);
        RunJob(L"Checking pages and names",[engine=eng_,pages,plan,automate,meta=meta_](Job& job,std::wstring& err) {
            if (!InspectOutputs(*engine,*pages,*plan,job,err)) return false;
            return !automate || WriteOutputs(*engine,*pages,meta,*plan,job,err,0);
        },[this,plan,automate](bool ok,bool cancelled,const std::wstring& err) {
            if (ok || (automate && plan->attempted)) {
                outputs_ = plan;
                fileIndex_ = std::min(plan->completed,plan->files.size()-1);
                outputPage_ = 0;
                if (!automate) FocusOutput(fileIndex_,0);
            }
            if (!ok && !cancelled) { outputError_=err; Note(err,true); }
            if (ok && automate) Note(Format(L"Saved %zu files.",plan->completed));
            RebuildPanel();
            Invalidate();
        });
    }
    void PublishOutputs() {
        if (!outputs_ || JobRunning() || SaveBlockedReason()) return;
        auto plan = std::make_shared<OutputList>(*outputs_);
        if (plan->completed == plan->files.size()) return;
        bool same = model_.size() == plan->ids.size();
        for (size_t i=0; same && i<model_.size(); ++i) same = model_[i].id == plan->ids[i];
        if (!same) { ResetOutputs(); Note(L"Pages changed. Review the file list again.",true); RebuildPanel(); return; }
        auto test = TestMode() ? testStopAfter_ : 0;
        testStopAfter_ = 0;
        outputError_.clear();
        RunJob(L"Creating PDF files",[engine=eng_,pages=model_,meta=meta_,plan,test](Job& job,std::wstring& err) {
            return WriteOutputs(*engine,pages,meta,*plan,job,err,test);
        },[this,plan](bool ok,bool cancelled,const std::wstring& err) {
            outputs_ = plan;
            fileIndex_ = plan->completed < plan->files.size() ? plan->completed : 0;
            FocusOutput(fileIndex_,0);
            auto summary = Format(L"Saved %zu of %zu files.",plan->completed,plan->files.size());
            if (!ok && cancelled) summary += L" Stopped. Completed files are kept.";
            else if (!ok) summary += L" " + err;
            Note(summary,!ok && !cancelled);
            RebuildPanel();
            Invalidate();
        });
    }
    void FocusOutput(size_t file, size_t page) {
        if (!outputs_ || file>=outputs_->files.size()) return;
        const auto& row = outputs_->files[file];
        if (page>=row.pages.size()) return;
        fileIndex_ = file;
        outputPage_ = page;
        overview_ = false;
        Show(row.pages[page],false);
    }
    void OutputControls(Panel& p) {
        p.Section(L"Create PDF files");
        if (!outputError_.empty()) p.Label(outputError_,false);
        if (!outputs_) {
            p.Dropdown(L"Output", {L"Single pages",L"Every few pages",L"One file per range",L"Combine ranges",L"Selected pages"},
                outputMode_,[this](int i) { outputMode_ = i; ResetOutputs(); RebuildPanel(); });
            if (outputMode_ == EveryN)
                p.Numbers({{L"Pages per file",double(splitEvery_),1,10000,0,L"",[this](double n) {
                    splitEvery_ = std::clamp(int(n),1,10000); ResetOutputs(); RebuildPanel();
                }}});
            if (outputMode_ == SeparateRanges || outputMode_ == OrderedCopy) {
                p.TextBox(L"Ranges",splitRanges_,[this](const std::wstring& s) { splitRanges_=s; ResetOutputs(); RebuildPanel(); },L"3, 1-2, 3");
                p.Label(outputMode_ == OrderedCopy ? L"One PDF in the order entered. Page numbers refer to the current edit. Repeats are allowed."
                                                  : L"One PDF per entry. Use commas to separate ranges of edited pages.");
            }
            if (outputMode_ == SelectedCopy) p.Label(Format(L"%zu pages selected in the current edit.",sel_.size()));
            if (outputMode_ != SinglePages)
                p.Toggle(L"Reverse pages in each file",reverse_,[this](bool v) { reverse_=v; ResetOutputs(); RebuildPanel(); });
            p.TextBox(L"Base name",outputBase_,[this](const std::wstring& s) { outputBase_=s; ResetOutputs(); RebuildPanel(); });
            p.Label(outputFolder_);
            p.Buttons({{0,L"Choose folder…",[this] { OutputFolder(); }},
                       {0,L"Review files",[this] { ReviewOutputs(); },true}});
            p.Label(L"Pluto numbers names already in use. Review the list before creating files.");
        } else {
            auto& plan = *outputs_;
            auto& row = plan.files[fileIndex_];
            size_t n = plan.files.size(), conflicts = 0;
            for (auto& f : plan.files) conflicts += f.numbered;
            auto count = Format(L"%zu of %zu saved",plan.completed,n);
            if (conflicts) count += Format(L" · %zu numbered to avoid conflicts",conflicts);
            p.Label(count,false);
            if (plan.risks) p.Label(L"Keep the originals. Rebuilding may affect "+RiskLabels(plan.risks)+L".",false);
            if (n>1) {
                // Bound popup construction even when splitting a large scan.
                constexpr size_t group = 16;
                size_t start = fileIndex_ / group * group;
                std::vector<std::wstring> choices;
                for (size_t i=start; i<std::min(start+group,n); ++i) {
                    auto& f = plan.files[i];
                    auto status = f.written ? L"Saved" : !f.error.empty() ? L"Stopped" : f.numbered ? L"Numbered" : L"New";
                    choices.push_back(Format(L"%zu · %s · %s",i+1,status,NameOf(f.path).c_str()));
                }
                p.Dropdown(L"File list",std::move(choices),int(fileIndex_-start),[this,start](int i) {
                    if (i>=0) FocusOutput(start+i,0);
                });
                if (n>group) p.Numbers({{L"Go to file",double(fileIndex_+1),1,double(n),0,L"",[this](double v) {
                    FocusOutput(size_t(v-1),0);
                }}});
                p.Buttons({{0,L"Previous file",[this] { if (fileIndex_) FocusOutput(fileIndex_-1,0); },false,fileIndex_>0},
                           {0,L"Next file",[this] { FocusOutput(fileIndex_+1,0); },false,fileIndex_+1<n}});
            }
            p.Label(row.path,false);
            if (!row.error.empty()) p.Label(row.error,false);
            if (row.error.empty())
                p.Label(row.written ? L"Saved. Retry skips this file." : row.numbered ? L"Numbered to keep both files." : L"New file");
            if (row.pages.size()>1) {
                std::wstring sequence;
                for (int k : row.pages) {
                    if (sequence.size()>76) { sequence+=L" …"; break; }
                    if (!sequence.empty()) sequence+=L", ";
                    sequence+=std::to_wstring(k+1);
                }
                p.Label(L"Edited pages · "+sequence);
                p.Numbers({{L"Page in file",double(outputPage_+1),1,double(row.pages.size()),0,L"",[this](double v) {
                    FocusOutput(fileIndex_,size_t(v-1));
                }}});
            }
            int i = row.pages[outputPage_];
            if (i < 0 || i >= int(model_.size()) || plan.ids[i] != model_[i].id || !plan.sources.contains(model_[i].src)) {
                p.Label(L"Pages changed. Review the list again.",false);
                p.Buttons({{0,L"Edit file list",[this] { ResetOutputs(); RebuildPanel(); }}});
                return;
            }
            auto& page = model_[i];
            p.Label(Format(L"Page %zu of %zu · edited page %d\n%s · source page %d · %zu mark%s",
                outputPage_+1,row.pages.size(),i+1,plan.sources.at(page.src).c_str(),page.index+1,page.annots.size(),
                page.annots.size()==1 ? L"" : L"s"));
            p.Buttons({{0,L"Show on canvas",[this] { FocusOutput(fileIndex_,outputPage_); }}});
            if (plan.completed < n) {
                p.Buttons({{0,plan.attempted ? L"Retry unfinished" : L"Create files",[this] { PublishOutputs(); },true}});
                if (plan.attempted) p.Buttons({{0,L"Check names again",[this] { ReviewOutputs(true); }}});
                p.Label(L"Create files uses this list. If stopped, completed files stay in the folder. Save a copy still saves the full document.");
            }
            p.Buttons({{0,L"Edit file list",[this] { ResetOutputs(); RebuildPanel(); }}});
        }
        p.Buttons({{0,L"Back to export",[this] { outputPanel_=false; RebuildPanel(); }}});
    }
    std::wstring OutputInfo() const {
        if (!outputs_) return L"files=0 "+outputError_;
        auto& plan = *outputs_;
        std::wstring s = Format(L"files=%zu committed=%zu",plan.files.size(),plan.completed);
        for (auto& row : plan.files) {
            if (s.size() > 2048) break;
            s += Format(L" [%d %d %s",int(row.written),int(row.numbered),NameOf(row.path).c_str());
            for (auto i : row.pages) {
                if (s.size()>2048) break;
                s += Format(L" %d#%u",i+1,plan.ids[i]);
            }
            s += L"]";
        }
        return s;
    }
