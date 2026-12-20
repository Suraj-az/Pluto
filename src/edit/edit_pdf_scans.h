// Inside PdfEditor. Work only on unedited image-only documents. All PDFium
// calls stay on the engine thread. WIC processes a single scan at a time.
    struct ScanSample {
        std::vector<BYTE> before, after;
        int w = 0, h = 0, page = 0, dpi = 144;
        uint64_t bytes = 0, estimate = 0;
        EditFileRevision revision;
    };
    std::shared_ptr<ScanSample> scanProof_;
    ComPtr<ID2D1Bitmap> scanBmp_[2];
    int scanQuality_ = 1, scanZoom_ = 1, scanKB_ = 0;
    std::wstring scanResult_;

    void ClearScan() {
        scanProof_.reset();
        for (auto& b : scanBmp_) b.Reset();
        scanResult_.clear();
    }
    static bool ScanJpeg(IWICImagingFactory* wic, std::vector<BYTE>& pixels, UINT w, UINT h,
                         float quality, std::string& jpeg, ScanSample* proof) {
        ComPtr<IWICBitmap> bitmap;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> bag;
        ComPtr<IStream> stream;
        ComPtr<IWICFormatConverter> convert;
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        if (FAILED(wic->CreateBitmapFromMemory(w,h,GUID_WICPixelFormat32bppBGR,w*4,UINT(pixels.size()),pixels.data(),&bitmap)) ||
            FAILED(CreateStreamOnHGlobal(nullptr,TRUE,&stream)) ||
            FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg,nullptr,&enc)) ||
            FAILED(enc->Initialize(stream.Get(),WICBitmapEncoderNoCache)) ||
            FAILED(enc->CreateNewFrame(&frame,&bag)) || !bag) return false;
        PROPBAG2 key{};
        key.pstrName = const_cast<wchar_t*>(L"ImageQuality");
        VARIANT value{};
        value.vt = VT_R4; value.fltVal = quality;
        if (FAILED(bag->Write(1,&key,&value)) || FAILED(frame->Initialize(bag.Get())) ||
            FAILED(frame->SetSize(w,h)) || FAILED(frame->SetPixelFormat(&fmt)) ||
            FAILED(wic->CreateFormatConverter(&convert)) ||
            FAILED(convert->Initialize(bitmap.Get(),fmt,WICBitmapDitherTypeNone,nullptr,0,WICBitmapPaletteTypeCustom)) ||
            FAILED(frame->WriteSource(convert.Get(),nullptr)) || FAILED(frame->Commit()) || FAILED(enc->Commit())) return false;
        STATSTG stat{};
        if (FAILED(stream->Stat(&stat,STATFLAG_NONAME)) || !stat.cbSize.QuadPart || stat.cbSize.QuadPart > (16u<<20) ||
            FAILED(stream->Seek({},STREAM_SEEK_SET,nullptr))) return false;
        jpeg.resize(stat.cbSize.LowPart);
        ULONG got = 0;
        if (FAILED(stream->Read(jpeg.data(),ULONG(jpeg.size()),&got)) || got != jpeg.size()) return false;
        if (!proof) return true;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> decoded;
        ComPtr<IWICFormatConverter> bgra;
        if (FAILED(stream->Seek({},STREAM_SEEK_SET,nullptr)) ||
            FAILED(wic->CreateDecoderFromStream(stream.Get(),nullptr,WICDecodeMetadataCacheOnLoad,&decoder)) ||
            FAILED(decoder->GetFrame(0,&decoded)) || FAILED(wic->CreateFormatConverter(&bgra)) ||
            FAILED(bgra->Initialize(decoded.Get(),GUID_WICPixelFormat32bppBGR,WICBitmapDitherTypeNone,nullptr,0,WICBitmapPaletteTypeCustom))) return false;
        WICRect rect{(int(w)-proof->w)/2,(int(h)-proof->h)/2,proof->w,proof->h};
        proof->after.resize(size_t(rect.Width)*rect.Height*4);
        return SUCCEEDED(bgra->CopyPixels(&rect,rect.Width*4,UINT(proof->after.size()),proof->after.data()));
    }
    static bool CheckScanPage(Source& src, int i) {
        auto& a = g_opt;
        if (src.risks || !a.Images() || !a.FPDFPageObj_Destroy || !a.FPDFPage_GetAnnotCount ||
            !a.FPDFPage_CountObjects || !a.FPDFPage_GetObject || !a.FPDFPageObj_GetType ||
            !a.FPDFText_LoadPage || !a.FPDFText_CountChars || !a.FPDFText_ClosePage) return false;
        FPDF_PAGE page = g_api.FPDF_LoadPage(src.doc,i);
        if (!page) return false;
        int n = a.FPDFPage_CountObjects(page);
        bool ok = n>0 && n<=256 && a.FPDFPage_GetAnnotCount(page)==0;
        for (int k=0; ok && k<n; ++k) {
            auto obj = a.FPDFPage_GetObject(page,k);
            ok = obj && a.FPDFPageObj_GetType(obj)==FPDF_PAGEOBJ_IMAGE;
        }
        if (ok) {
            auto text = a.FPDFText_LoadPage(page);
            ok = text && a.FPDFText_CountChars(text)==0;
            if (text) a.FPDFText_ClosePage(text);
        }
        g_api.FPDF_ClosePage(page);
        return ok;
    }
    static bool RenderScan(Source& src, int page, int w, int h, std::vector<BYTE>& px, ScanSample* proof) {
        FPDF_PAGE pg = g_api.FPDF_LoadPage(src.doc,page);
        if (!pg) return false;
        auto render = [&](std::vector<BYTE>& dst,int width,int height,int scale) {
            auto bmp = g_api.FPDFBitmap_CreateEx(width,height,FPDFBitmap_BGRx,dst.data(),width*4);
            if (!bmp) return false;
            g_api.FPDFBitmap_FillRect(bmp,0,0,width,height,0xffffffff);
            g_api.FPDF_RenderPageBitmap(bmp,pg,(width-w*scale)/2,(height-h*scale)/2,w*scale,h*scale,0,0);
            g_api.FPDFBitmap_Destroy(bmp);
            return true;
        };
        bool ok = render(px,w,h,1);
        if (ok && proof) ok = render(proof->before,proof->w*2,proof->h*2,2);
        g_api.FPDF_ClosePage(pg);
        return ok;
    }
    static bool AppendScan(FPDF_DOCUMENT doc, int index, const PageRef& page, std::string& bytes) {
        auto pg = g_opt.FPDFPage_New(doc,index,page.w,page.h);
        if (!pg) return false;
        auto obj = g_opt.FPDFPageObj_NewImageObj(doc);
        FPDF_FILEACCESS access{};
        access.m_FileLen=static_cast<unsigned long>(bytes.size());
        access.m_GetBlock=MemBlock;
        access.m_Param=&bytes;
        bool ok = obj && g_opt.FPDFImageObj_LoadJpegFileInline(&pg,1,obj,&access) &&
            g_opt.FPDFImageObj_SetMatrix(obj,page.w,0,0,page.h,0,0);
        if (ok) {
            g_api.FPDFPage_InsertObject(pg,obj);
            ok = !!g_api.FPDFPage_GenerateContent(pg);
        } else if (obj) g_opt.FPDFPageObj_Destroy(obj);
        g_api.FPDF_ClosePage(pg);
        return ok;
    }
    struct ScanDocument {
        FPDF_DOCUMENT doc = nullptr;
        ~ScanDocument() { if (doc) OnEngineAndWait([&] { g_api.FPDF_CloseDocument(doc); }); }
    };
    static bool ProcessScan(Engine& engine, const Model& pages, ScanSample& sample, int level, int targetKB,
                            const std::wstring& source, std::wstring& out, Job& job, std::wstring& err, bool diskTest) {
        const bool publish = !out.empty();
        auto revision = ReadEditFileRevision(source);
        if (!revision.Valid() || (publish && !revision.Matches(sample.revision))) {
            err = L"The source changed. Reopen it before making a copy."; return false;
        }
        int n = int(pages.size());
        bool sameFile = false;
        OnEngineAndWait([&] {
            FILE_ID_INFO id{};
            sameFile = !engine.closed && !engine.sources.empty() &&
                GetFileInformationByHandleEx(engine.sources[0]->file,FileIdInfo,&id,sizeof id) &&
                id.VolumeSerialNumber==revision.volume && std::equal(revision.id.begin(),revision.id.end(),id.FileId.Identifier);
        });
        if (!sameFile) { err=L"Cannot verify the open scan. Reopen it before making a copy."; return false; }
        for (int i=0; i<n; ++i) {
            if (job.Cancelled()) return false;
            bool safe = false;
            OnEngineAndWait([&] {
                safe = !engine.closed && !engine.sources.empty() && SameInput(*engine.sources[0]) &&
                       CheckScanPage(*engine.sources[0],i);
            });
            if (!safe) {
                err = Format(L"Page %d could not be verified as a scan. Keep the original for text, OCR, vectors, links or protected features.",i+1);
                return false;
            }
            job.Progress(.15f*(i+1)/n,L"Checking for text and other content");
        }
        ComPtr<IWICImagingFactory> wic;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&wic)))) {
            err = L"Windows Imaging is unavailable."; return false;
        }
        ScanDocument result;
        if (publish) {
            OnEngineAndWait([&] { result.doc = g_api.FPDF_CreateNewDocument(); });
            if (!result.doc) { err = L"Could not start the copy."; return false; }
        }
        uint64_t encoded = 0;
        unsigned samples = 0;
        for (int i=0; i<n; ++i) {
            if (job.Cancelled()) return false;
            const auto& p = pages[i];
            double x = p.w*sample.dpi/72., y = p.h*sample.dpi/72.;
            if (!(x>=1 && y>=1 && x<=6144 && y<=6144 && x*y<=8000000)) {
                err = L"Page too large. Choose a lower resolution."; return false;
            }
            if (!publish && i!=sample.page && i!=0 && i!=n-1) continue;
            int w = int(std::round(x)), h = int(std::round(y));
            std::vector<BYTE> pixels(size_t(w)*h*4);
            auto proof = !publish && i==sample.page ? &sample : nullptr;
            if (proof) {
                proof->w = std::min(512,w); proof->h = std::min(640,h);
                proof->before.resize(size_t(proof->w)*proof->h*16);
            }
            bool ok = false;
            OnEngineAndWait([&] {
                ok = !engine.closed && RenderScan(*engine.sources[0],i,w,h,pixels,proof);
            });
            std::string jpeg;
            if (!ok || job.Cancelled() || !ScanJpeg(wic.Get(),pixels,w,h,level==0 ? .58f : level==1 ? .76f : .89f,jpeg,proof)) {
                err = L"Could not compress this page."; return false;
            }
            encoded += jpeg.size();
            ++samples;
            if (encoded > (32u<<20)) { err=L"Copy exceeds the 32 MB working limit. Try a lower setting."; return false; }
            if (publish) {
                ok = false;
                OnEngineAndWait([&] { ok = AppendScan(result.doc,i,p,jpeg); });
                if (!ok) { err = L"Could not build the scan page."; return false; }
            }
            job.Progress(.15f+.75f*(i+1)/n,L"Compressing scans");
        }
        if (!revision.Matches(ReadEditFileRevision(source))) { err = L"Source changed during processing."; return false; }
        if (!publish) {
            sample.revision=revision;
            sample.bytes=revision.size;
            sample.estimate=1024 + n*650 + encoded*n/samples;
            return !job.Cancelled();
        }
        if (job.Cancelled()) return false;
        if (out==L"*") out=PartPath(source,L"",L"smaller",L"pdf");
        auto expected = ReadEditFileRevision(out);
        if (!expected.Missing()) { err=L"Choose a new name. No file was replaced."; return false; }
        EditSaveStage stage;
        if (DWORD code=stage.Create(out)) { err=SysErrorText(code); return false; }
        bool saved = false;
        OnEngineAndWait([&] {
            FileWriter writer;
            writer.version=1; writer.WriteBlock=&FileWriter::Write;
            writer.h=CreateFileW(stage.File().c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
            if (writer.h==INVALID_HANDLE_VALUE) return;
            if (diskTest) writer.WriteBlock = [](FPDF_FILEWRITE* self, const void*, unsigned long) -> int {
                static_cast<FileWriter*>(self)->failed=true;
                SetLastError(ERROR_DISK_FULL); return 0;
            };
            saved = g_api.FPDF_SaveAsCopy(result.doc,&writer,FPDF_NO_INCREMENTAL) && !writer.failed;
            if (!CloseHandle(writer.h)) saved=false;
        });
        if (!saved) { err=L"Could not finish writing the smaller PDF. Check disk space."; return false; }
        auto size=ReadEditFileRevision(stage.File());
        if (!size.Valid() || !size.size) { err=L"Could not verify the output."; return false; }
        if (size.size>=revision.size || (targetKB && size.size>int64_t(targetKB)*1024)) {
            err=Format(L"Copy would be %lld KB. Try a lower setting or a larger limit. No file saved.",(size.size+1023)/1024);
            return false;
        }
        if (job.Cancelled() || !revision.Matches(ReadEditFileRevision(source))) {
            err=L"Source changed. No file saved."; return false;
        }
        EditFileRevision published;
        if (DWORD code=stage.Publish(out,expected,job,published)) { err=SysErrorText(code); return false; }
        return true;
    }
    void ScanJob(std::wstring dest = {}) {
        bool save = !dest.empty();
        if (!loaded_ || JobRunning() || model_.empty() || (save && !scanProof_)) return;
        if (Dirty() || originalRisks_ || model_.size()>150 || originalPages_!=int(model_.size())) {
            scanResult_=L"Open an unchanged, unprotected scan with at most 150 pages.";
            RebuildPanel(); return;
        }
        for (int i=0; i<int(model_.size()); ++i) {
            const auto& page=model_[i];
            if (page.src || page.index!=i || page.rot || !page.annots.empty()) {
                scanResult_=L"Reopen the saved scan before compressing."; RebuildPanel(); return;
            }
        }
        auto sample=std::make_shared<ScanSample>();
        sample->page=current_;
        sample->dpi=scanQuality_==0?96:scanQuality_==1?144:200;
        if (save) sample->revision=scanProof_->revision;
        else ClearScan();
        auto out=std::make_shared<std::wstring>(std::move(dest));
        bool simulate=TestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_SCAN_DISK",nullptr,0);
        RunJob(save?L"Saving smaller copy":L"Checking scans",
            [eng=eng_,pages=model_,sample,quality=scanQuality_,kb=scanKB_,source=Path(),out,simulate](Job& job,std::wstring& err) {
                return ProcessScan(*eng,pages,*sample,quality,kb,source,*out,job,err,simulate);
            },[this,save,sample,out](bool ok,bool cancelled,const std::wstring& err) {
                if (cancelled) scanResult_=L"Stopped. No file saved.";
                else if (!ok) scanResult_=err;
                else if (save) scanResult_=L"Saved "+NameOf(*out);
                else { scanProof_=sample; scanResult_.clear(); }
                RebuildPanel(); Invalidate();
            });
    }
    void ScanPanel(Panel& p) {
        p.Section(L"Smaller scan copy");
        p.Label(L"JPEG softens detail and flattens transparency on white. Source metadata is omitted. Only image scans without text or OCR qualify.");
        p.Dropdown(L"Resolution", {L"Small · 96 dpi",L"Balanced · 144 dpi",L"Detailed · 200 dpi"}, scanQuality_,
            [this](int i) { scanQuality_=i; ClearScan(); RebuildPanel(); Invalidate(); });
        p.Numbers({{L"Limit (0 off)",double(scanKB_),0,32768,0,L"KB",[this](double n) { scanKB_=int(n); scanResult_.clear(); RebuildPanel(); }}});
        p.Buttons({{0,L"Compare scans",[this] { ScanJob(); },true}});
        if (!scanResult_.empty()) p.Label(scanResult_,false);
        if (!scanProof_) return;
        auto& s=*scanProof_;
        p.Label(Format(L"%llu KB · Estimated copy %llu KB",(s.bytes+1023)/1024,(s.estimate+1023)/1024),false);
        p.Label(L"Sampled estimate. Saves beside the source only if smaller and within the limit.");
        p.Segmented(L"Detail",{{0,L"100%",L"Actual size"},{0,L"200%",L"Double size"}},scanZoom_,
                    [this](int i) { scanZoom_=i; Invalidate(); });
        p.Buttons({{0,L"Save smaller copy",[this] { ScanJob(L"*"); },true},
                   {0,L"Back to pages",[this] { ClearScan(); RebuildPanel(); Invalidate(); }}});
    }
    void DrawScan(ID2D1DeviceContext* dc, ui::Painter& p) {
        auto& s=*scanProof_;
        float half=viewW_*.5f;
        if (half<20 || viewH_<70) return;
        for (int i=0;i<2;++i) {
            const float x=i*half;
            auto& bmp=scanBmp_[i];
            int factor=i?1:2;
            if (!bmp) {
                auto bp=D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_IGNORE));
                if (FAILED(dc->CreateBitmap(D2D1::SizeU(s.w*factor,s.h*factor),
                    i?s.after.data():s.before.data(),s.w*factor*4,bp,&bmp))) continue;
            }
            p.Text((i?L"JPEG copy":L"Original")+Format(L" · Page %d · %d%%",s.page+1,100*(scanZoom_+1)),
                D2D1::RectF(x,8,x+half,38),14,GetTheme().text,1);
            float w=float(s.w*(scanZoom_+1)),h=float(s.h*(scanZoom_+1));
            float l=x+(half-w)/2, t=42+(viewH_-50-h)/2;
            dc->PushAxisAlignedClip(D2D1::RectF(x+8,42,x+half-8,viewH_-8),D2D1_ANTIALIAS_MODE_ALIASED);
            dc->DrawBitmap(bmp.Get(),D2D1::RectF(l,t,l+w,t+h),1,D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            dc->PopAxisAlignedClip();
        }
    }
