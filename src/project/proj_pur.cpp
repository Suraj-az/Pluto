// PureRef v2 stores a saved scene preview followed by a rotated SQLite file.
// Supply a read-only virtual file to Windows SQLite so a 2 GB board costs a few
// pages, not a copy of its database. No temporary database or linked image I/O.
#include "proj_io.h"
#include "core/registry.h"
#include "core/thumbs.h"
#include "core/menu.h"
#include "ui/ui.h"
#include <winsqlite/winsqlite3.h>
#include <algorithm>
#include <atomic>
#include <cstring>

namespace glimpse::proj {
namespace {
constexpr int perPage=12;
constexpr size_t maxBlob=16u<<20;
struct Board {
    HANDLE h=INVALID_HANDLE_VALUE;
    uint64_t size=0, db=0, prefix=0, thumb=0;
    bool legacy=false;
    ~Board() { if (h!=INVALID_HANDLE_VALUE) CloseHandle(h); }
    bool Read(uint64_t off,void* to,size_t n) const {
        return off<=size && n<=size-off && ReadFileRange(h,off,to,n);
    }
    bool Open(const std::wstring& path) {
        h=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
        LARGE_INTEGER length{};
        if (h==INVALID_HANDLE_VALUE || !GetFileSizeEx(h,&length)) return false;
        size=length.QuadPart;
        unsigned char b[512]{};
        size_t bytes=size_t(std::min<uint64_t>(size,sizeof b));
        if (bytes<108 || !Read(0,b,bytes)) return false;
        auto word=[&](size_t i) { return (unsigned(b[i])<<24)|(unsigned(b[i+1])<<16)|(unsigned(b[i+2])<<8)|b[i+3]; };
        auto first=word(0);
        if (first<6 || first>32 || b[4] || b[6] || b[7]!='.') return false;
        if (b[5]=='1') { legacy=true; return size>224; }
        if (b[5]!='2') return false;
        size_t i=first+8;
        db=(uint64_t(word(i))<<32)|word(i+4); i+=8;
        // App version and checksum are variable-length UTF-16BE strings.
        for (int k=0;k<2;++k) {
            size_t n=word(i);
            if (n>128 || i+8+n>bytes) return false;
            i+=4+n;
        }
        thumb=i+4;
        prefix=thumb+word(i);
        if (word(i)==UINT32_MAX) prefix=thumb;
        if (prefix>size || !db || db>size) return false;
        // Also handle variants with the SQLite header directly after the art.
        char signature[16]{};
        if (Read(db,signature,16) && !memcmp(signature,"SQLite format 3\0",16) && size-db==prefix) return true;
        if (Read(prefix,signature,16) && !memcmp(signature,"SQLite format 3\0",16)) {
            db=size-prefix; contiguous=true; return true;
        }
        db=0;
        return prefix>thumb;
    }
    bool contiguous=false;
};
bool Decode(IWICImagingFactory* wic,const BYTE* data,size_t n,int px,thumbs::Pixels& out) {
    if (!data || n<8 || n>maxBlob) return false;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    UINT w=0,h=0;
    return SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory(const_cast<BYTE*>(data),DWORD(n))) &&
        SUCCEEDED(wic->CreateDecoderFromStream(st.Get(),nullptr,WICDecodeMetadataCacheOnDemand,&dec)) &&
        SUCCEEDED(dec->GetFrame(0,&fr)) && SUCCEEDED(fr->GetSize(&w,&h)) && w && h && uint64_t(w)*h<=64000000 &&
        thumbs::FromBitmap(fr.Get(),px,wic,out);
}

struct Source { sqlite3_file file; Board* board; };
int ReadDb(sqlite3_file* f,void* dest,int n,sqlite3_int64 pos) {
    Board& b=*reinterpret_cast<Source*>(f)->board;
    if (n<0 || pos<0) return SQLITE_IOERR_READ;
    if (uint64_t(pos)>b.db || uint64_t(n)>b.db-pos) { memset(dest,0,n); return SQLITE_IOERR_SHORT_READ; }
    auto next=static_cast<unsigned char*>(dest);
    if (b.contiguous) return b.Read(b.prefix+pos,dest,n)?SQLITE_OK:SQLITE_IOERR_READ;
    if (uint64_t(pos)<b.prefix) {
        auto head=int(std::min<uint64_t>(b.prefix-pos,n));
        if (!b.Read(b.db+pos,next,head)) return SQLITE_IOERR_READ;
        next+=head; n-=head; pos+=head;
    }
    return !n || b.Read(pos,next,n)?SQLITE_OK:SQLITE_IOERR_READ;
}
int DbOpen(sqlite3_vfs* v,const char*,sqlite3_file* f,int flags,int* actual) {
    if (!(flags&SQLITE_OPEN_MAIN_DB) || !(flags&SQLITE_OPEN_READONLY)) return SQLITE_CANTOPEN;
    static const sqlite3_io_methods io={
        1,[](sqlite3_file*) { return SQLITE_OK; },ReadDb,
        [](sqlite3_file*,const void*,int,sqlite3_int64) { return SQLITE_READONLY; },
        [](sqlite3_file*,sqlite3_int64) { return SQLITE_READONLY; },
        [](sqlite3_file*,int) { return SQLITE_OK; },
        [](sqlite3_file* s,sqlite3_int64* len) { *len=reinterpret_cast<Source*>(s)->board->db; return SQLITE_OK; },
        [](sqlite3_file*,int) { return SQLITE_OK; },[](sqlite3_file*,int) { return SQLITE_OK; },
        [](sqlite3_file*,int* reserved) { *reserved=0; return SQLITE_OK; },
        [](sqlite3_file*,int,void*) { return SQLITE_NOTFOUND; },
        [](sqlite3_file*) { return 4096; },[](sqlite3_file*) { return SQLITE_IOCAP_IMMUTABLE; }
    };
    f->pMethods=&io;
    reinterpret_cast<Source*>(f)->board=static_cast<Board*>(v->pAppData);
    if (actual) *actual=SQLITE_OPEN_READONLY;
    return SQLITE_OK;
}
struct Result {
    int first=0,total=0;
    std::vector<thumbs::Pixels> pics;
    bool board=false,legacy=false,limited=false;
};
struct Query {
    struct Budget { const Cancelled* stop; uint64_t until; } run{};
    sqlite3_vfs v{};
    HMODULE lib=nullptr;
    sqlite3* db=nullptr;
    sqlite3_stmt* stmt=nullptr;
    std::string name;
    bool registered=false;
    decltype(&sqlite3_finalize) finish=nullptr;
    decltype(&sqlite3_close) close=nullptr;
    decltype(&sqlite3_vfs_unregister) remove=nullptr;
    ~Query() {
        if (stmt) finish(stmt);
        if (db) close(db);
        if (registered) remove(&v);
        if (lib) FreeLibrary(lib);
    }
    bool Get(Board& b,IWICImagingFactory* wic,int page,int px,const Cancelled& stop,Result& r) {
        if (!b.db) return false;
        lib=LoadLibraryExW(L"winsqlite3.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib) return false;
#define PUR_API(fn) reinterpret_cast<decltype(&sqlite3_##fn)>(GetProcAddress(lib,"sqlite3_" #fn))
        finish=PUR_API(finalize); close=PUR_API(close); remove=PUR_API(vfs_unregister);
        auto install=PUR_API(vfs_register); auto find=PUR_API(vfs_find); auto open=PUR_API(open_v2);
        auto prepare=PUR_API(prepare_v3); auto step=PUR_API(step); auto blob=PUR_API(column_blob);
        auto bytes=PUR_API(column_bytes); auto integer=PUR_API(column_int);
        auto limit=PUR_API(limit); auto progress=PUR_API(progress_handler);
#undef PUR_API
        if (!finish || !close || !remove || !install || !open || !find || !prepare || !step ||
            !blob || !bytes || !integer || !limit || !progress) return false;
        auto base=find(nullptr);
        if (!base) return false;
        v=*base; v.pNext=nullptr; v.iVersion=1;
        name="PlutoBoard"+std::to_string(uintptr_t(this));
        v.zName=name.c_str(); v.pAppData=&b; v.szOsFile=sizeof(Source); v.xOpen=DbOpen;
        v.xAccess=[](sqlite3_vfs*,const char*,int,int* result){ *result=0; return SQLITE_OK; };
        v.xDelete=[](sqlite3_vfs*,const char*,int){ return SQLITE_READONLY; };
        v.xFullPathname=[](sqlite3_vfs*,const char*,int n,char* out){
            if (n<6) return SQLITE_CANTOPEN;
            memcpy(out,"board",6); return SQLITE_OK;
        };
        if (install(&v,0)!=SQLITE_OK) return false;
        registered=true;
        if (open("board",&db,SQLITE_OPEN_READONLY|SQLITE_OPEN_PRIVATECACHE,name.c_str())!=SQLITE_OK) return false;
        limit(db,SQLITE_LIMIT_LENGTH,int(maxBlob)+65536);
        limit(db,SQLITE_LIMIT_ATTACHED,0);
        run={&stop,GetTickCount64()+1600};
        progress(db,1000,[](void* ptr) {
            auto& run=*static_cast<Budget*>(ptr);
            return int(GetTickCount64()>run.until || (*run.stop && (*run.stop)()));
        },&run);
        auto query=[&](const std::string& sql) {
            if (stmt) { finish(stmt); stmt=nullptr; }
            return prepare(db,sql.c_str(),-1,SQLITE_PREPARE_NO_VTAB,&stmt,nullptr)==SQLITE_OK;
        };
        if (!query("SELECT 1 FROM sqlite_master WHERE type='table' AND name='images'") || step(stmt)!=SQLITE_ROW ||
            !query("SELECT count(*) FROM images WHERE length(data)>0") || step(stmt)!=SQLITE_ROW) return false;
        r.total=integer(stmt,0);
        if (r.total<=0 || r.total>1000000) return false;
        r.first=page<0?-page-1:page*perPage;
        int count=page<0?1:perPage;
        if (!query("SELECT data FROM images WHERE length(data)>0 LIMIT "+std::to_string(count)+" OFFSET "+std::to_string(r.first))) return false;
        while ((!stop || !stop()) && int(r.pics.size())<count && step(stmt)==SQLITE_ROW) {
            auto ptr=static_cast<const BYTE*>(blob(stmt,0));
            Decode(wic,ptr,bytes(stmt,0),px,r.pics.emplace_back());
        }
        return !r.pics.empty();
    }
};

// Legacy scenes store PNGs inline. Follow chunk lengths through IEND instead
// of handing the decoder the whole board. Ignore all source links.
bool Legacy(Board& b,IWICImagingFactory* wic,int page,int px,const Cancelled& stop,Result& r) {
    size_t n=size_t(std::min<uint64_t>(b.size,64u<<20));
    std::string data(n,0);
    if (!b.Read(0,data.data(),n)) return false;
    r.limited=b.size>n; r.legacy=true;
    r.first=page<0?-page-1:page*perPage;
    for (size_t i=0;i+12<n && r.total<2048;) {
        if (stop && stop()) return false;
        i=data.find("\x89PNG\r\n\x1a\n",i);
        if (i==data.npos) break;
        size_t pos=i+8;
        bool complete=false;
        while (pos+12<=n && pos-i<=maxBlob) {
            auto chunk=reinterpret_cast<unsigned char*>(data.data()+pos);
            size_t len=(unsigned(chunk[0])<<24)|(chunk[1]<<16)|(chunk[2]<<8)|chunk[3];
            if (len>n-pos-12) break;
            pos+=12+len;
            if (!memcmp(chunk+4,"IEND",4)) { complete=true; break; }
        }
        if (complete) {
            if (r.total==2047 && pos<n) r.limited=true;
            if (r.total>=r.first && int(r.pics.size())<(page<0?1:perPage))
                Decode(wic,reinterpret_cast<const BYTE*>(data.data()+i),pos-i,px,r.pics.emplace_back());
            ++r.total; i=pos;
        } else ++i;
    }
    return !r.pics.empty();
}
bool GetPage(IWICImagingFactory* wic,const std::wstring& path,int page,int edge,const Cancelled& stop,Result& r) {
    Board b;
    if (!b.Open(path)) return false;
    if (page==INT_MAX && b.prefix>b.thumb && b.prefix-b.thumb<=maxBlob) {
        std::vector<BYTE> data(size_t(b.prefix-b.thumb));
        thumbs::Pixels art;
        if (b.Read(b.thumb,data.data(),data.size()) && Decode(wic,data.data(),data.size(),edge,art)) {
            r.pics.push_back(std::move(art));
            r.board=true; return true;
        }
    }
    if (page==INT_MAX) page=edge<=512?-1:0;
    if (page>=0) edge=std::min(384,edge);
    return b.legacy ? Legacy(b,wic,page,edge,stop,r):Query{}.Get(b,wic,page,edge,stop,r);
}

class BoardView final : public Previewer {
    std::wstring path_;
    int page_=INT_MAX;
    bool busy_=false,hasArt_=false;
    std::shared_ptr<Result> view_;
    std::vector<ComPtr<ID2D1Bitmap>> bitmaps_;
    std::vector<D2D1_RECT_F> tiles_;
    ui::Button switch_,prev_,next_;
    int pressedTile_=-1;
    void Load(int page) {
        if (busy_) return;
        pressedTile_=-1;
        busy_=true; host.Invalidate();
        auto r=std::make_shared<Result>();
        auto rc=host.ContentRectPx();
        int edge=std::clamp(int(std::max(rc.right,rc.bottom)),800,2048);
        Async([this,page,edge,r] {
            try { GetPage(host.WIC(),path_,page,edge,[this]{return Cancelled();},*r); }
            catch (...) { r->pics.clear(); }
        },[this,page,r] {
            busy_=false;
            if (r->pics.empty()) {
                if (!view_) host.Fail(L"No saved board or readable embedded references");
                else { host.SetStatus(L"PureRef · Embedded references unavailable"); host.Invalidate(); }
                return;
            }
            if (r->board) hasArt_=true;
            view_=r; bitmaps_.clear(); tiles_.clear();
            page_=r->board?INT_MAX:page==INT_MAX?0:page;
            host.SetStatus(r->board?L"PureRef · Saved board":page_<0?Format(L"PureRef · Image %d of %d",r->first+1,r->total):
                Format(L"PureRef · Images %d–%d of %d",r->first+1,r->first+int(r->pics.size()),r->total));
            SetReady(); host.InfoChanged(); host.Invalidate();
        });
    }
    void Switch() {
        if (page_<0) Load(view_->first/perPage);
        else if (view_->board) Load(0);
        else if (hasArt_) Load(INT_MAX);
    }
    void Step(int delta) {
        int index=page_<0?view_->first:page_*perPage;
        index+=delta*(page_<0?1:perPage);
        if (index>=0 && index<view_->total) Load(page_<0?-index-1:index/perPage);
    }
public:
    using Previewer::Previewer;
    void Open(const FileInfo& f) override {
        path_=f.path;
        host.SetContentSize(int(950*host.Scale()),int(690*host.Scale()));
        Load(INT_MAX);
    }
    void Render(ID2D1DeviceContext* dc,const D2D1_RECT_F& rc) override {
        ui::Painter p(dc,host.GetTheme(),host.DWrite());
        const auto& th=host.GetTheme();
        const auto& r=*view_;
        bool grid=page_>=0 && !r.board;
        float w=rc.right,h=rc.bottom;
        switch_.rect={14,12,r.board?168.f:std::max(96.f,std::min(w-190,168.f)),44};
        switch_.enabled=!grid || hasArt_;
        p.TextButton(switch_,r.board?L"Browse images":grid?L"Saved board":L"Back to images");
        prev_.rect={w-184,12,w-100,44}; next_.rect={w-94,12,w-12,44};
        std::wstring label=L"Saved board preview";
        if (!r.board) {
            prev_.enabled=r.first>0;
            next_.enabled=r.first+(grid?perPage:1)<r.total;
            p.TextButton(prev_,L"Previous"); p.TextButton(next_,L"Next");
            label=grid?Format(L"Embedded references · %d–%d of %d",r.first+1,r.first+int(r.pics.size()),r.total):
                Format(L"Reference %d of %d",r.first+1,r.total);
            if (r.limited) label+=L" · partial";
        }
        if (w>(r.board?235:420)) p.Text(busy_?L"Loading…":label,{182,12,w-(r.board?14:192),44},13,th.textDim);
        int cols=grid?(w>=740?4:3):1,rows=grid?perPage/cols:1;
        float cellW=(w-24)/cols,cellH=std::max(1.f,(h-64)/rows);
        bitmaps_.resize(r.pics.size()); tiles_.resize(r.pics.size());
        for (int i=0;i<int(r.pics.size());++i) {
            auto& pic=r.pics[i]; auto& bmp=bitmaps_[i];
            float x=12+i%cols*cellW,y=54+i/cols*cellH;
            auto& rect=tiles_[i]; rect={x+4,y+4,x+cellW-4,y+cellH-4};
            p.FillRound(rect,6,th.card);
            if (!pic.w) { p.Text(L"Unavailable",rect,12,th.textDim,1); continue; }
            if (!bmp) {
                auto props=D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED));
                static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(pic.w,pic.h),pic.bgra.data(),pic.w*4,props,&bmp);
            }
            float k=std::min((cellW-18)/pic.w,(cellH-18)/pic.h);
            if (k<=0 || !bmp) continue;
            float x0=x+(cellW-pic.w*k)*.5f,y0=y+(cellH-pic.h*k)*.5f;
            dc->DrawBitmap(bmp.Get(),D2D1::RectF(x0,y0,x0+pic.w*k,y0+pic.h*k),1,D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
    }
    bool OnMouse(UINT msg,D2D1_POINT_2F pt,WPARAM) override {
        if (!view_ || busy_) return false;
        bool board=view_->board;
        bool change=switch_.Track(msg,pt);
        bool left=!board && prev_.Track(msg,pt),right=!board && next_.Track(msg,pt);
        if (msg==WM_MOUSEMOVE || msg==WM_MOUSELEAVE || msg==WM_LBUTTONDOWN || msg==WM_LBUTTONUP) host.Invalidate();
        if (change) Switch();
        else if (left || right) Step(left?-1:1);
        else if (page_>=0 && !board && (msg==WM_LBUTTONDOWN || msg==WM_LBUTTONUP)) {
            int hit=-1;
            for (int i=0;i<int(tiles_.size());++i) if (ui::InRect(tiles_[i],pt)) { hit=i; break; }
            if (msg==WM_LBUTTONDOWN) pressedTile_=hit;
            else {
                if (hit>=0 && hit==pressedTile_) Load(-(view_->first+hit)-1);
                pressedTile_=-1;
            }
            return hit>=0;
        }
        return change || left || right || switch_.pressed || prev_.pressed || next_.pressed;
    }
    void BuildMenu(Menu& m) override {
        if (!view_) return;
        if (view_->board || page_<0 || hasArt_)
            m.Add(1,view_->board?L"Browse images":page_<0?L"Back to images":L"Saved board");
        if (!view_->board) {
            m.Add(2,L"Previous",nullptr,view_->first>0);
            m.Add(3,L"Next",nullptr,view_->first+(page_<0?1:perPage)<view_->total);
        }
    }
    void OnMenu(UINT id) override { if (!view_) return; if (id==1) Switch(); else if (id==2 || id==3) Step(id==2?-1:1); }
    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!view_) return;
        InfoSection s{L"PureRef"};
        s.rows.push_back({L"View",view_->board?L"Saved board":L"Embedded references only"});
        if (!view_->board) {
            s.rows.push_back({L"Images",std::to_wstring(view_->total)});
            s.rows.push_back({L"First shown",std::to_wstring(view_->first+1)});
            int loaded=0;
            for (auto& pic:view_->pics) if (pic.w) ++loaded;
            s.rows.push_back({L"Decoded on page",std::to_wstring(loaded)});
        }
        s.rows.push_back({L"Linked files",L"Not loaded"});
        out.push_back(std::move(s));
    }
    void OnDeviceLost() override { bitmaps_.clear(); }
    void Close() override { view_.reset(); bitmaps_.clear(); }
};
} // namespace

bool PurThumb(IWICImagingFactory* wic,const std::wstring& path,int px,const Cancelled& stop,thumbs::Pixels& out) {
    Result r;
    if (!GetPage(wic,path,INT_MAX,px,stop,r)) return false;
    for (auto& image:r.pics) if (image.w) { out=std::move(image); return true; }
    return false;
}
void RegisterPureRef() {
    AddPreviewer({L"project.pureref",kPrioSpecific,[](const FileInfo& f){return !f.isDir && f.ext==L"pur";},
      [](IHost& h)->std::shared_ptr<Previewer>{return std::make_shared<BoardView>(h);},L"Projects",L"pur",
      L"PureRef saved scene preview and embedded image browser. Legacy boards show embedded PNGs. Linked files stay offline."});
}
} // namespace glimpse::proj
