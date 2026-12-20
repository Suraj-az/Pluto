// Included in PdfEditor. A review is a generated, read-only PDF, not a set
// of estimates. Save can copy its exact bytes until the user changes the edit.
    struct Review {
        std::shared_ptr<Engine> engine = std::make_shared<Engine>();
        Model pages;
        PdfMeta info;
        unsigned risks = 0, bytes = 0;
        uint64_t digest = 0;
        std::wstring summary;
        ~Review() {
            // Last use may be a thumbnail on the engine thread. Close there
            // after pending requests, never delete a staging directory on UI.
            docs::PdfEngineRun([e=engine] {
                for (auto& src : e->sources) {
                    g_api.FPDF_CloseDocument(src->doc);
                    CloseHandle(src->file);
                }
                e->sources.clear();
            },false);
        }
    };
    std::shared_ptr<Review> review_;
    int originalPages_ = 0, reviewKey_ = 0;
    unsigned originalRisks_ = 0;

    const PageRef& DisplayPage(int i) const {
        if (workspace_==ExportPages && review_ && i>=0 && i<int(review_->pages.size()))
            return review_->pages[i];
        return model_[i];
    }

    void ReviewPanel(Panel& p) {
        p.Section(L"Review the full copy");
        if (review_) {
            p.Label(review_->summary);
            if (review_->risks & ~originalRisks_)
                p.Label(L"Also check "+RiskLabels(review_->risks & ~originalRisks_)+L". These can change or disappear.");
            if (review_->risks) p.Label(L"Use the original viewer to preserve these features.");
            auto& info = review_->info;
            if (meta_.remove) p.Label(L"Cleared document properties and standard XMP streams. Content can still identify you.");
            else {
                for (auto& field : {std::pair{L"Title",&info.title}, {L"Author",&info.author},
                                    {L"Subject",&info.subject},{L"Keywords",&info.keywords}}) {
                    if (!field.second->empty()) p.Label(std::wstring(field.first)+L" · "+field.second->substr(0,120));
                }
                p.Label(L"Other metadata, including XMP, can change.");
            }
            p.Label(L"Reviewing generated pages. Save a copy keeps these bytes. Editing, leaving Export or extracting pages ends this review.");
            p.Buttons({{0,L"End review",[this] { review_.reset(); RebuildPanel(); Invalidate(); }}});
        } else {
            p.Buttons({{0,L"Review copy",[this] { StartReview(); },false,!(originalRisks_ & Encrypted)}});
            p.Label(L"Build a temporary PDF to check pages and properties. Saving checks the chosen destination again.");
        }
    }
    static unsigned Inspect(Engine& engine, int source, Job& job) {
        unsigned flags=Unchecked;
        int count=0;
        OnEngineAndWait([&] {
            auto& src=engine.sources[source];
            flags=src->risks;
            count=g_api.FPDF_GetPageCount(src->doc);
        });
        if (count<=0 || count>10000 || !g_opt.FPDFPage_GetAnnotCount) return flags|Unchecked;
        // Allow unrelated PDF windows to render between groups.
        for (int first=0; first<count && !(flags & Annotations); first+=16) {
            if (job.Cancelled()) return flags|Unchecked;
            OnEngineAndWait([&] {
                auto doc=engine.sources[source]->doc;
                for (int i=first; i<std::min(first+16,count) && !job.Cancelled(); ++i) {
                    FPDF_PAGE page=g_api.FPDF_LoadPage(doc,i);
                    if (!page) { flags|=Unchecked; continue; }
                    int n=g_opt.FPDFPage_GetAnnotCount(page);
                    g_api.FPDF_ClosePage(page);
                    if (n<0) flags|=Unchecked;
                    if (n>0) { flags|=Annotations; break; }
                }
            });
        }
        return flags;
    }
    static bool SafeReplacement(Engine& engine,Job& job,std::wstring& err) {
        unsigned flags=Inspect(engine,0,job);
        if (!flags && !job.Cancelled()) return true;
        err=L"Choose Save a copy to keep the original "+RiskLabels(flags)+L".";
        return false;
    }

    static bool ReadProof(Review& proof,HANDLE out,Job& job,std::wstring& err) {
        auto& src=*proof.engine->sources.front();
        std::vector<unsigned char> chunk(256*1024);
        uint64_t digest=14695981039346656037ull;
        for (unsigned pos=0; pos<proof.bytes;) {
            if (job.Cancelled()) return false;
            unsigned n=std::min<unsigned>(proof.bytes-pos,unsigned(chunk.size()));
            bool read=false;
            auto readChunk=[&] { read=GetBlock(src.file,pos,chunk.data(),n)!=0; };
            if (out==INVALID_HANDLE_VALUE) readChunk(); // test hook already on the engine
            else OnEngineAndWait(readChunk);
            if (!read) { err=L"Couldn't read the reviewed copy."; return false; }
            if (out==INVALID_HANDLE_VALUE) {
                // Test evidence only. Normal reviews don't scan the bytes twice.
                for (unsigned i=0;i<n;++i) { digest^=chunk[i]; digest*=1099511628211ull; }
            } else {
                DWORD wrote=0;
                if (!WriteFile(out,chunk.data(),n,&wrote,nullptr) || wrote!=n) {
                    err=L"Couldn't write the reviewed copy. Check the destination."; return false;
                }
                job.Progress(float(pos+n)/proof.bytes,L"Saving the reviewed copy…");
            }
            pos+=n;
        }
        if (out==INVALID_HANDLE_VALUE) proof.digest=digest;
        return true;
    }

    static bool WriteReviewed(Review& proof,const std::wstring& path,Job& job,std::wstring& err) {
        HANDLE file=CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (file==INVALID_HANDLE_VALUE) { err=SysErrorText(GetLastError()); return false; }
        bool ok=false;
        // Serialize only source reads. Slow destination writes must not hold
        // up other windows on the PDF engine.
        try { ok=ReadProof(proof,file,job,err); }
        catch (...) { err=L"Couldn't copy the reviewed PDF."; }
        if (!CloseHandle(file)) { ok=false; err=L"Couldn't finalize the reviewed file."; }
        return ok;
    }

    static std::wstring Summary(const Model& pages,int original,unsigned bytes) {
        size_t marks=0;
        std::wstring ranges;
        int first=-1;
        for (int i=0;i<=int(pages.size());++i) {
            bool changed=false;
            if (i<int(pages.size())) {
                auto& p=pages[i];
                marks+=p.annots.size();
                changed=p.src!=0 || p.index!=i || p.rot!=0 || !p.annots.empty();
            }
            if (changed && first<0) first=i;
            if (!changed && first>=0) {
                if (ranges.size()<90) {
                    if (!ranges.empty()) ranges+=L", ";
                    ranges+=std::to_wstring(first+1);
                    if (i>first+1) ranges+=L"–"+std::to_wstring(i);
                    if (ranges.size()>=90) ranges+=L"…";
                }
                first=-1;
            }
        }
        return Format(L"%d → %zu pages · %u bytes · %zu addition%s flattened. ",original,pages.size(),bytes,marks,marks==1 ? L"" : L"s")+
            (ranges.empty() ? std::wstring(L"No changed output pages.") : L"Changed output pages "+ranges+L".");
    }
    void StartReview() {
        if (JobRunning() || !loaded_ || (originalRisks_ & Encrypted)) return;
        FinishText();
        extract_=false;
        auto proof=std::make_shared<Review>();
        int key=--reviewKey_;
        RunJob(L"Reviewing the PDF",[engine=eng_,source=model_,meta=meta_,proof,key,original=originalPages_,test=TestMode()]
                (Job& job,std::wstring& err) {
            if (source.size()>10000) { err=L"Review supports up to 10,000 pages."; return false; }
            std::set<int> inputs{0};
            for (auto& p : source) inputs.insert(p.src);
            for (int idx : inputs) {
                proof->risks|=Inspect(*engine,idx,job);
                if (job.Cancelled()) return false;
            }
            wchar_t dir[MAX_PATH+1]{};
            DWORD n=GetTempPathW(MAX_PATH+1,dir);
            if (!n || n>MAX_PATH) { err=L"Can't open the temporary folder."; return false; }
            auto temp=std::make_unique<EditSaveStage>();
            if (DWORD e=temp->Create(std::wstring(dir)+L"review.pdf")) { err=SysErrorText(e); return false; }
            bool ok=false;
            OnEngineAndWait([&] {
                if (!BuildAndSave(*engine,source,temp->File(),err,job,&meta) || job.Cancelled()) return;
                int idx=-1;
                std::vector<D2D1_SIZE_F> sizes;
                if (!OpenSource(*proof->engine,temp->File(),&idx,sizes,err,&job,true)) return;
                auto& src=*proof->engine->sources[idx];
                src.picture=std::move(temp);
                if (source.size()!=sizes.size()) { err=L"Page count changed during review."; return; }
                proof->bytes=src.access.m_FileLen;
                proof->info=ReadMeta(src.doc);
                for (size_t i=0;i<source.size();++i) {
                    auto& s=source[i];
                    if (std::abs(sizes[i].width-s.DW())>.5 || std::abs(sizes[i].height-s.DH())>.5) {
                        err=Format(L"Page %zu changed dimensions during review.",i+1);
                        return;
                    }
                    proof->pages.push_back({s.id,key,int(i),0,sizes[i].width,sizes[i].height,{}});
                }
                if (test && !ReadProof(*proof,INVALID_HANDLE_VALUE,job,err)) return;
                ok=true;
            });
            if (ok) proof->summary=Summary(source,original,proof->bytes);
            return ok;
        },[this,proof](bool ok,bool cancelled,const std::wstring& err) {
            if (!ok) { if (!cancelled) Note(L"Couldn't review the PDF. "+err,true); return; }
            review_=proof;
            RebuildPanel();
            Invalidate();
        });
    }
