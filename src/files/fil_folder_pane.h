// Inside FolderPreviewer. Nothing is decoded until a selection settles.
// Only one request per folder can be active, even during keyboard repeats.
    struct Side {
        thumbs::Pixels image;
        std::wstring text, kind;
    };
    std::shared_ptr<Side> side_;
    ComPtr<ID2D1Bitmap> sideBitmap_;
    std::atomic<unsigned> sideRequest_{};
    bool sideBusy_=false,sideQueued_=false,countReported_=false;
    int sideRow_=-1;
    double sideDue_=0;
    D2D1_RECT_F pane_{};
    ui::Button open_;
    static std::wstring Snippet(const std::wstring& path) {
        auto h=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
            nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (h==INVALID_HANDLE_VALUE) return {};
        char raw[4096]{};
        DWORD n=0;
        bool ok=ReadFile(h,raw,sizeof raw,&n,nullptr)!=FALSE;
        CloseHandle(h);
        if (!ok || !n) return {};
        std::wstring s;
        if (n>=2 && (!memcmp(raw,"\xff\xfe",2) || !memcmp(raw,"\xfe\xff",2))) {
            bool le=raw[0]==char(0xff);
            for (DWORD i=2;i+1<n;i+=2)
                s+=wchar_t(BYTE(raw[i+!le])|(BYTE(raw[i+le])<<8));
        } else {
            if (memchr(raw,0,n)) return {};
            size_t skip=n>=3 && !memcmp(raw,"\xef\xbb\xbf",3)?3:0;
            s=Utf8ToWide(raw+skip,n-skip);
        }
        if (s.size()>1800) {
            s.resize(1800);
            if (IS_HIGH_SURROGATE(s.back())) s.pop_back();
            s+=L"…";
        }
        return s;
    }
    static void SideContents(const std::wstring& path,bool dir,IWICImagingFactory* wic,int px,
                             const std::function<bool()>& stop,Side& out) {
        auto attrs=GetFileAttributesW(path.c_str());
        if (attrs==INVALID_FILE_ATTRIBUTES) { out.kind=L"Item unavailable"; return; }
        if (attrs & (FILE_ATTRIBUTE_OFFLINE|FILE_ATTRIBUTE_RECALL_ON_OPEN|FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS|
                     FILE_ATTRIBUTE_REPARSE_POINT)) {
            out.kind=L"Link or cloud item"; out.text=L"Open the full preview to load this item."; return;
        }
        if (dir) {
            out.kind=L"Folder";
            WIN32_FIND_DATAW fd{};
            auto h=FindFirstFileExW(Join(path,L"*").c_str(),FindExInfoBasic,&fd,FindExSearchNameMatch,nullptr,0);
            if (h==INVALID_HANDLE_VALUE) { out.text=L"No items to show"; return; }
            int count=0;
            do {
                if (IsDots(fd.cFileName) || (fd.dwFileAttributes&FILE_ATTRIBUTE_HIDDEN)) continue;
                if (++count>16) { out.text+=L"…"; break; }
                out.text+=fd.cFileName;
                out.text+=(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)?L"\\\n":L"\n";
            } while (!stop() && FindNextFileW(h,&fd));
            FindClose(h);
            if (!count) out.text=L"No visible items";
            return;
        }
        auto dot=path.rfind('.');
        auto e=dot==path.npos?L"":ToLower(path.substr(dot+1));
        if (ExtIn(e,{L"txt",L"md",L"mkdn",L"vcard",L"ifb",L"log",L"rst",L"json",L"yml",L"yaml",L"css",L"html",L"xml",L"csv",L"tsv",
                     L"ini",L"toml",L"srt",L"vtt",L"py",L"cpp",L"c",L"h",L"js",L"ts",L"rs",L"ps1",L"sql"})) {
            out.kind=L"Text excerpt";
            out.text=Snippet(path);
            if (out.text.empty()) out.text=L"No readable text";
            return;
        }
        if (ExtIn(e,{L"zip",L"egg",L"war",L"ear",L"pyz",L"snupkg"})) {
            zip::Archive zip;
            if (zip.Open(path,16,nullptr,8u<<20)) {
                out.kind=zip.TotalEntries()==1?L"ZIP · 1 entry":Format(L"ZIP · %llu entries",zip.TotalEntries());
                for (auto& item:zip.Entries()) out.text+=item.name.substr(0,160)+L"\n";
                if (zip.TotalEntries()>16) out.text+=L"…";
                return;
            }
        }
        if (stop()) return;
        if (thumbs::Supported(e) && thumbs::MakeThumb(wic,path,e,px,true,stop,out.image)) {
            out.kind=e==L"pdf"?L"First page":L"Preview"; return;
        }
        out.image={}; out.kind=L"File details";
        out.text=L"Use the full preview to inspect this item.";
    }
    void SelectPane() {
        ++sideRequest_;
        sideBitmap_.Reset(); side_.reset();
        sideRow_=multi_.size()==1?*multi_.begin():-1;
        sideQueued_=sideRow_>=0;
        sideDue_=NowMs()+85;
        if (sideQueued_) host.StartTimer(90);
        host.InfoChanged();
        host.Invalidate();
    }
    void BeginPane() {
        if (!sideQueued_ || sideBusy_ || NowMs()<sideDue_ || sideRow_<0) return;
        sideQueued_=false; sideBusy_=true;
        auto result=std::make_shared<Side>();
        auto path=ChildPath(sideRow_);
        auto dir=rows_[sideRow_].dir;
        auto ticket=sideRequest_.load();
        int px=std::clamp(int(host.ContentRectPx().right*.48),256,960);
        Async([this,path,dir,ticket,result,px] {
            auto stop=[&] { return Cancelled() || sideRequest_.load()!=ticket; };
            try {
                if (!stop()) SideContents(path,dir,host.WIC(),px,stop,*result);
            } catch (...) { *result={}; result->kind=L"Preview unavailable"; }
        },[this,ticket,result] {
            sideBusy_=false;
            if (ticket==sideRequest_) {
                side_=result;
                host.InfoChanged(); host.Invalidate();
            } else BeginPane();
        });
    }
    void DrawPane(ID2D1DeviceContext* dc) {
        auto& th=host.GetTheme();
        ui::Painter p(dc,th,host.DWrite());
        p.FillRound(pane_,8,th.card); p.StrokeRound(pane_,8,th.cardStroke);
        float l=pane_.left+14,r=pane_.right-14,t=pane_.top+10,b=pane_.bottom-12;
        open_.enabled=sideRow_>=0;
        if (r<=l) return;
        if (sideRow_<0) {
            p.Text(Format(L"%zu items selected",multi_.size()),{l,t,r,t+28},14,th.text);
            float y=t+38;
            for (int index:multi_) {
                if (y+24>b) break;
                fil::DrawStr(dc,rows_[index].name,ui_.cell.Get(),{l,y,r,y+24},ui_.br.Get(),th.textDim);
                y+=24;
            }
            return;
        }
        auto& row=rows_[sideRow_];
        fil::DrawStr(dc,row.name,ui_.h2.Get(),{l,t,r,t+25},ui_.br.Get(),th.text);
        auto meta=side_?side_->kind:L"Loading…";
        if (!row.size.empty()) meta+=L"  ·  "+row.size;
        fil::DrawStr(dc,meta,ui_.cell.Get(),{l,t+27,r,t+49},ui_.br.Get(),th.textDim);
        open_.rect={l,b-34,r,b};
        p.TextButton(open_,L"Full preview");
        t+=60; b-=48;
        if (!side_ || b<=t || r<=l) return;
        auto& pic=side_->image;
        if (pic.w>0 && pic.h>0) {
            if (!sideBitmap_) {
                auto props=D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (pic.bgra.size()>=size_t(pic.w)*pic.h*4)
                    static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(pic.w,pic.h),pic.bgra.data(),pic.w*4,props,&sideBitmap_);
            }
            float scale=std::min((r-l)/pic.w,(b-t)/pic.h);
            float x=(r+l-scale*pic.w)*.5f,y=(b+t-scale*pic.h)*.5f;
            if (sideBitmap_) dc->DrawBitmap(sideBitmap_.Get(),D2D1::RectF(x,y,x+scale*pic.w,y+scale*pic.h),1,
                                           D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            dc->PushAxisAlignedClip({l,t,r,b},D2D1_ANTIALIAS_MODE_ALIASED);
            fil::DrawStr(dc,side_->text,ui_.body.Get(),{l,t,r,b},ui_.br.Get(),th.text);
            dc->PopAxisAlignedClip();
        }
    }
