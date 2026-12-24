// Included inside PdfEditor. The PDF engine owns every PDFium handle.
// Search jobs retain page identifiers and geometry only, never the edit history.
    struct FindPage {
        uint32_t id;
        int source, index, rotation;
        float width, height;
    };
    struct FindHit {
        uint32_t page;
        std::wstring text;
        std::vector<D2D1_RECT_F> boxes;
    };
    struct Matches {
        std::vector<FindHit> hits;
        std::wstring recognized, note;
        bool partial = false;
    };
    static constexpr size_t kMaxHits = 500;
    std::wstring query_, findNote_;
    std::shared_ptr<Matches> matches_;
    std::shared_ptr<std::atomic<bool>> findStop_;
    int activeHit_ = 0;
    uint32_t scanId_ = 0;

    static std::wstring FoldText(std::wstring s) {
        // Embedded fonts sometimes use the same glyph for both forms.
        for (auto& c : s) {
            if (c==0x00A0) c=L' ';
            if (c==0x00AD) c=L'-';
        }
        return ToLower(std::move(s));
    }
    void ResetFind() {
        if (findStop_) findStop_->store(true);
        findStop_.reset();
        scanId_ = 0;
        activeHit_ = 0;
        matches_.reset();
        findNote_.clear();
    }
    void VisitHit(int step) {
        if (!matches_ || matches_->hits.empty()) return;
        const int n = int(matches_->hits.size());
        activeHit_ = (activeHit_+step+n)%n;
        uint32_t id = matches_->hits[activeHit_].page;
        for (int i=0; i<int(model_.size()); ++i) if (model_[i].id==id) {
            overview_ = false;
            Show(i,true);
            return;
        }
        ResetFind();
        RebuildPanel();
    }

    void FindPanel(Panel& p) {
        p.Section(L"Find in PDF");
        p.TextBox(L"Search text",query_,[this](const std::wstring& s) {
            if (s!=query_) { query_=s; ResetFind(); RebuildPanel(); Invalidate(); }
        },L"Name or phrase");
        if (findStop_) {
            p.Buttons({{0,L"Cancel search",[this] { ResetFind(); RebuildPanel(); Invalidate(); }}});
        } else {
            p.Buttons({{0,L"Find text",[this] { StartFind(false); }},
                       {0,L"Read scan",[this] { StartFind(true); }}});
        }
        if (!findNote_.empty()) p.Label(findNote_);
        if (matches_ && !matches_->hits.empty()) {
            const auto& hit = matches_->hits[activeHit_];
            p.Label(Format(L"%d of %zu · ",activeHit_+1,matches_->hits.size())+hit.text.substr(0,128));
            p.Buttons({{0,L"Earlier",[this] { VisitHit(-1); }},{0,L"Later",[this] { VisitHit(1); }}});
            p.Buttons({{0,L"Copy match",[this] { CopyFound(false); }}});
        }
        if (matches_ && !matches_->recognized.empty()) {
            p.Label(matches_->recognized.substr(0,300));
            p.Buttons({{0,L"Copy scan text",[this] { CopyFound(true); }}});
        }
        p.Label(L"Read scan uses Windows language settings for this page only. Check the result before copying. Visual covers leave the underlying text readable.");
    }
    void CopyFound(bool scan) {
        if (!matches_ || (!scan && matches_->hits.empty())) return;
        const auto& s = scan ? matches_->recognized : matches_->hits[activeHit_].text;
        if (!s.empty() && doc::CopyToClipboard(Hwnd(),s)) Note(L"Copied text.");
        else Note(L"Couldn't copy the text.",true);
    }
    void HighlightHit(ID2D1DeviceContext* dc,ui::Painter& p,const PageRef& pg) {
        if (workspace_!=FindPages || !matches_ || matches_->hits.empty()) return;
        auto& hit=matches_->hits[activeHit_];
        if (hit.page!=pg.id) return;
        auto brush=p.Brush(ui::WithAlpha(GetTheme().accent,.36f));
        for (auto r : hit.boxes) dc->FillRectangle(r,brush);
    }

    // Called on the engine thread for one page at a time so navigation and
    // pending preview jobs get a turn even on long documents.
    static void SearchPage(FPDF_PAGE page,const FindPage& ref,const std::wstring& needle,
                           Matches& result,const std::atomic<bool>& stopped,Job& job) {
        auto& api=g_opt;
        if (!api.FPDFText_LoadPage || !api.FPDFText_ClosePage || !api.FPDFText_GetUnicode ||
            !api.FPDFText_CountChars || !api.FPDFText_GetCharBox || !api.FPDF_PageToDevice) {
            result.note=L"This PDF engine cannot search text.";
            return;
        }
        FPDF_TEXTPAGE text=api.FPDFText_LoadPage(page);
        if (!text) { result.partial=true; return; }
        struct Close { FPDF_TEXTPAGE t; ~Close() { g_opt.FPDFText_ClosePage(t); } } close{text};
        int count=api.FPDFText_CountChars(text);
        constexpr int limit=200000;
        if (count>limit || count<0) result.partial=true;
        count=std::clamp(count,0,limit);
        std::wstring content;
        std::vector<int> indices;
        for (int i=0; i<count; ++i) {
            if (!(i%256) && (stopped || job.Cancelled())) return;
            unsigned c=api.FPDFText_GetUnicode(text,i);
            if (c==L'\r' || c==L'\n' || c==L'\t') c=L' ';
            if (!c || c>0x10ffff) continue;
            if (c>0xffff) {
                c-=0x10000;
                content.push_back(wchar_t(0xd800+(c>>10)));
                indices.push_back(i);
                c=0xdc00+(c&1023);
            }
            content.push_back(wchar_t(c));
            indices.push_back(i);
        }
        auto folded=FoldText(content);
        constexpr int scale=32768;
        for (size_t at=0; (at=folded.find(needle,at))!=std::wstring::npos; at+=needle.size()) {
            if (stopped || job.Cancelled()) return;
            FindHit hit{ref.id,content.substr(at,needle.size())};
            for (size_t k=at;k<at+needle.size();++k) {
                double l,r,b,t;
                if (!api.FPDFText_GetCharBox(text,indices[k],&l,&r,&b,&t)) continue;
                int x,y,u,v;
                if (!api.FPDF_PageToDevice(page,0,0,scale,scale,ref.rotation,l,t,&x,&y) ||
                    !api.FPDF_PageToDevice(page,0,0,scale,scale,ref.rotation,r,b,&u,&v)) continue;
                hit.boxes.push_back({std::min(x,u)*ref.width/scale,std::min(y,v)*ref.height/scale,
                                     std::max(x,u)*ref.width/scale,std::max(y,v)*ref.height/scale});
            }
            result.hits.push_back(std::move(hit));
            if (result.hits.size()>=kMaxHits) { result.partial=true; return; }
        }
    }

#ifdef GLIMPSE_WITH_IMAGE
    static bool ScanPage(const FindPage& ref,std::vector<BYTE>& pixels,int w,int h,const std::wstring& needle,
                         Matches& result,const std::atomic<bool>& stopped,Job& job,std::wstring& err) {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> bmp;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&wic))) ||
            FAILED(wic->CreateBitmapFromMemory(w,h,GUID_WICPixelFormat32bppBGR,w*4,UINT(pixels.size()),pixels.data(),&bmp))) {
            err=L"Could not read page pixels."; return false;
        }
        std::vector<glimpse::img::OcrWord> words;
        auto cancel=[&] { return stopped.load() || job.Cancelled(); };
        if (!glimpse::img::ReadText(wic.Get(),bmp.Get(),0,ref.width,ref.height,cancel,words,err,2048)) return false;
        if (cancel()) return false;
        if (words.empty()) { result.note=L"No words recognised. Try rotating the page."; return true; }
        std::vector<size_t> positions;
        int line=words.front().line;
        for (auto& word : words) {
            if (result.recognized.size()+word.text.size()+1>65536) { result.partial=true; break; }
            if (!positions.empty()) result.recognized+=word.line==line ? L' ' : L'\n';
            line=word.line;
            positions.push_back(result.recognized.size());
            result.recognized+=word.text;
        }
        auto folded=FoldText(result.recognized);
        size_t first=0;
        for (size_t at=0; at<folded.size() && first<positions.size();) {
            if (needle.empty()) at=positions[first];
            else at=folded.find(needle,at);
            if (at==std::wstring::npos) break;
            while (first<positions.size() && positions[first]+words[first].text.size()<=at) ++first;
            if (first>=positions.size()) break;
            size_t len=needle.empty() ? words[first].text.size() : needle.size();
            FindHit hit{ref.id,result.recognized.substr(at,len)};
            for (size_t k=first;k<positions.size() && positions[k]<at+len;++k) hit.boxes.push_back(words[k].box);
            result.hits.push_back(std::move(hit));
            if (result.hits.size()>=kMaxHits) { result.partial=true; break; }
            if (needle.empty()) ++first;
            at+=len;
        }
        return true;
    }
#endif

    void StartFind(bool scan) {
        if (JobRunning()) { Note(L"Wait for the previous job to finish."); return; }
        auto needle=FoldText(query_);
        if (!scan && needle.empty()) { Note(L"Enter a name or phrase first."); return; }
        if (needle.size()>128) { Note(L"Search for up to 128 characters.",true); return; }
        ResetFind();
        auto token=findStop_=std::make_shared<std::atomic<bool>>(false);
        auto result=std::make_shared<Matches>();
        std::vector<FindPage> pages;
        if (scan) scanId_=model_[current_].id;
        for (auto& p : model_) {
            if (!scan || p.id==scanId_) pages.push_back({p.id,p.src,p.index,p.rot,p.DW(),p.DH()});
        }
        findNote_=scan ? L"Recognising this page…" : L"Searching the document…";
        RebuildPanel();
        Invalidate();
        RunJob(L"Finding text", [eng=eng_,token,result,pages=std::move(pages),needle,scan](Job& job,std::wstring& err) {
            for (auto& ref : pages) {
                if (*token || job.Cancelled() || eng->closed) return false;
                std::vector<BYTE> pixels;
                int w=0,h=0;
                bool done=false;
                OnEngineAndWait([&] {
                    if (*token || job.Cancelled() || eng->closed || ref.source<0 || ref.source>=int(eng->sources.size())) return;
                    auto doc=eng->sources[ref.source]->doc;
                    if (!g_opt.FPDF_GetDocPermissions || !(g_opt.FPDF_GetDocPermissions(doc)&(1u<<4))) {
                        result->partial=true;
                        if (scan) result->note=L"Text copying is unavailable for this page.";
                        done=true;
                        return;
                    }
                    FPDF_PAGE page=g_api.FPDF_LoadPage(doc,ref.index);
                    if (!page) { result->partial=true; done=true; return; }
                    struct Close { FPDF_PAGE p; ~Close() { g_api.FPDF_ClosePage(p); } } close{page};
                    if (!scan) SearchPage(page,ref,needle,*result,*token,job);
                    else {
                        double k=std::min(2.5,2048.0/std::max(ref.width,ref.height));
                        w=std::clamp(int(std::lround(k*ref.width)),1,2048);
                        h=std::clamp(int(std::lround(k*ref.height)),1,2048);
                        pixels.resize(size_t(w)*h*4);
                        auto bmp=g_api.FPDFBitmap_CreateEx(w,h,FPDFBitmap_BGRx,pixels.data(),w*4);
                        if (!bmp) return;
                        g_api.FPDFBitmap_FillRect(bmp,0,0,w,h,0xffffffff);
                        g_api.FPDF_RenderPageBitmap(bmp,page,0,0,w,h,ref.rotation,FPDF_ANNOT);
                        g_api.FPDFBitmap_Destroy(bmp);
                    }
                    done=true;
                });
                if (*token || job.Cancelled()) return false;
                if (!done) { err=L"Couldn't read this page."; return false; }
                if (scan && !pixels.empty()) {
#ifdef GLIMPSE_WITH_IMAGE
                    return ScanPage(ref,pixels,w,h,needle,*result,*token,job,err);
#else
                    err=L"Windows OCR is unavailable in this build.";
                    return false;
#endif
                }
                if (!result->note.empty() || result->hits.size()>=kMaxHits) break;
            }
            return true;
        }, [this,token,result,scan](bool ok,bool cancelled,const std::wstring& err) {
            if (token!=findStop_) return;
            findStop_.reset();
            if (!ok) findNote_=cancelled ? L"Search cancelled." : err;
            else {
                matches_=result;
                findNote_=result->note;
                if (findNote_.empty() && result->partial) findNote_=L"Partial results. A limit was reached or a page couldn't be read.";
                if (findNote_.empty() && result->hits.empty()) findNote_=scan ? L"No matching words on this scan." : L"No text matched. Try Read scan on an image page.";
                if (!result->hits.empty()) VisitHit(0);
            }
            RebuildPanel();
            Invalidate();
        },JobFlags::Quiet);
    }
