#include "img_common.h"
#include "img_exr.h"
#ifdef GLIMPSE_WITH_PROJECT
#include <algorithm>
#include <cmath>

namespace glimpse::img {
namespace {
class ExrView final : public ZoomView {
    std::shared_ptr<exr::Doc> doc_;
    exr::Choice shown_{};
    std::shared_ptr<exr::Frame> frame_;
    ComPtr<ID2D1Bitmap> bitmap_;
    D2D1_MATRIX_3X2_F matrix_{};
    std::atomic<unsigned> generation_{};
    bool busy_=false, seeThrough_=false;
    int attemptedEdge_=0;
    ui::Button choose_, back_;
    std::wstring caption_;
    const exr::Layer& Current() const { return doc_->layers[shown_.layer]; }
    int Edge() {
        // Open runs before the host sizes the window for the new image. A
        // proxy sized for the previous preview can pick the wrong ID at edges.
        POINT cursor{};
        GetCursorPos(&cursor);
        HMONITOR mon=IsWindowVisible(host.Window())?MonitorFromWindow(host.Window(),MONITOR_DEFAULTTONEAREST):
            MonitorFromPoint(cursor,MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof mi};
        if (!GetMonitorInfoW(mon,&mi)) return 1536;
        auto r=mi.rcMonitor;
        return std::clamp(int(std::max(r.right-r.left,r.bottom-r.top)),512,2048);
    }
    void Show(std::shared_ptr<exr::Frame> frame,exr::Choice q) {
        bool first=!frame_;
        frame_=std::move(frame);
        shown_=q; busy_=false; attemptedEdge_=0;
        bitmap_.Reset();
        auto& px=frame_->pixels;
        seeThrough_=px.alpha && AnyTransparent(reinterpret_cast<const uint32_t*>(px.bgra.data()),size_t(px.w)*px.h);
        const auto& l=Current();
        auto& p=doc_->parts[l.part];
        if (first || NaturalW()!=p.w || NaturalH()!=p.h) {
            SetNaturalSize(p.w,p.h);
            host.SetContentSize(p.w,p.h);
        }
        caption_=q.channel<0?l.label:Utf8ToWide(p.channels[q.channel].name.c_str());
        if (q.pick) {
            auto it=l.names.find(q.pick);
            caption_=it==l.names.end()?Format(L"ID %08X",q.pick):it->second;
        } else if (frame_->ev) caption_+=Format(L"  %+d EV",frame_->ev);
        else if (q.channel>=0 && frame_->how!=range::Stretch::Stored) caption_+=Format(L"  \u00B7  %.4g to %.4g",frame_->curve.lo,frame_->curve.hi);
        SetStatusBase(Format(L"%d × %d · EXR · ",p.w,p.h)+caption_);
        if (first) SetReady();
        else PixelsChanged();
        host.InfoChanged(); host.Invalidate();
    }
    void Load(exr::Choice q,int px=0) {
        if (px<1) px=std::max(Edge(),frame_->pixels.w>frame_->pixels.h?frame_->pixels.w:frame_->pixels.h);
        unsigned ticket=++generation_;
        busy_=true;
        host.Invalidate();
        auto frame=std::make_shared<exr::Frame>();
        Async([this,doc=doc_,q,frame,px,ticket] {
            auto stop=[&] { return Cancelled() || ticket!=generation_; };
            try { if (exr::Render(*doc,q,px,stop,*frame)) return; } catch (...) {}
            frame->pixels={};
        },[this,frame,q,ticket] {
            if (ticket!=generation_) return;
            busy_=false;
            if (!frame->pixels.w) { Note(L"Could not read this pass. Reopen if the file changed."); host.Invalidate(); return; }
            Show(frame,q);
        });
    }
    void Layers(Menu& m) {
        for (unsigned i=0;i<doc_->layers.size();++i) {
            auto& l=doc_->layers[i];
            m.Radio(100+i,l.label,i==shown_.layer && shown_.channel<0 && !shown_.pick);
        }
        const auto& l=Current();
        if (l.ranks.empty()) {
            auto& p=doc_->parts[l.part];
            auto& sub=m.Sub(L"Channels");
            for (int i:l.channels) sub.Radio(1000+i,Utf8ToWide(p.channels[i].name.c_str()),shown_.channel==i);
            if (shown_.channel>=0) {
                auto& how=m.Sub(L"Stretch");
                for (int i=0;i<6;++i) how.Radio(2100+i,range::kStretchNames[i],int(frame_->how)==i);
            } else if (!l.vector && !l.depth) {
                auto& ev=m.Sub(L"Exposure");
                ev.Add(2020,L"Automatic",nullptr,true,shown_.autoEv);
                ev.Separator();
                for (int i=8;i>=-8;--i) ev.Radio(2008+i,i?Format(L"%+d EV",i):std::wstring(L"As saved"),!shown_.autoEv && shown_.ev==i);
                m.Add(2021,L"Soft highlights",nullptr,true,shown_.soft);
            }
        } else if (shown_.pick) m.Add(2500,L"Show all IDs");
    }
    std::wstring SequenceLayer() const override { return frame_ ? Current().key : std::wstring{}; }
    void AddMenuItems(Menu& m) override { Layers(m.Sub(L"EXR layers")); }
    void OnSubMenu(UINT id) override {
        if (id>=100 && id<100+doc_->layers.size()) Load({int(id-100)});
        else if (id>=1000 && id<1512) Load({shown_.layer,int(id-1000)});
        else if (id>=2000 && id<=2021) {
            exr::Choice q{shown_.layer,-1,0,shown_.ev,shown_.autoEv,shown_.soft};
            if (id==2020) q.autoEv=true;
            else if (id==2021) q.soft=!q.soft;
            else if (id<=2016) { q.ev=int(id)-2008; q.autoEv=false; }
            Load(q);
        }
        else if (id>=2100 && id<2106) { auto q=shown_; q.how=range::Stretch(id-2100); q.chosen=true; Load(q); }
        else if (id==2500) Load({shown_.layer});
    }
    void DrawContent(ID2D1DeviceContext* dc,const D2D1_MATRIX_3X2_F& m) override {
        matrix_=m;
        auto& pic=frame_->pixels;
        if (!bitmap_) {
            auto props=D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED));
            static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(pic.w,pic.h),pic.bgra.data(),pic.w*4,props,&bitmap_);
        }
        auto rect=D2D1::RectF(0,0,float(NaturalW()),float(NaturalH()));
        auto mode=frame_->ids.empty()?PickInterpolation(DisplayZoom()*NaturalW()/pic.w):
            D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
        if (bitmap_) dc->DrawBitmap(bitmap_.Get(),&rect,1,mode,nullptr,nullptr);
    }
    bool ContentHasAlpha() const override { return frame_ && frame_->pixels.alpha; }
    bool SeeThrough() const override { return seeThrough_; }
    void DropDeviceResources() override { bitmap_.Reset(); }
    void OnViewChanged() override {
        if (!frame_ || busy_) return;
        int target=int(std::min(4096.,std::min(1.,CurrentZoom())*std::max(NaturalW(),NaturalH())));
        if (target>attemptedEdge_ && target>1.15*std::max(frame_->pixels.w,frame_->pixels.h) &&
            int64_t(frame_->pixels.w)*frame_->pixels.h<4100000) {
            attemptedEdge_=target;
            Load(shown_,target);
        }
    }
    void CopyImage() override {
        auto data=std::make_shared<ClipData>();
        Async([this,data,frame=frame_,rot=Rotation()] {
            auto b=thumbs::ToBitmap(host.WIC(),frame->pixels);
            if (b) BuildClipData(host.WIC(),b.Get(),rot,frame->pixels.alpha,*data);
        },[this,data] { Note(data->dib && PutClipData(host.Window(),*data)?L"Copied preview":L"Could not copy preview"); });
    }
public:
    using ZoomView::ZoomView;
    void Open(const FileInfo& file) override {
        auto doc=std::make_shared<exr::Doc>();
        auto frame=std::make_shared<exr::Frame>();
        auto chosen=std::make_shared<exr::Choice>();
        Async([this,doc,frame,chosen,path=file.path,px=Edge()] {
            auto stop=[&] { return Cancelled(); };
            try {
                if (exr::Read(path,*doc,stop)) {
                    // A damaged first pass need not hide other parts. Try one pass
                    // per distinct part, with a bounded number of retries.
                    int attempts=0;
                    std::array<bool,32> tried{};
                    for (int i=0;i<int(doc->layers.size()) && !stop() && attempts<4;++i) {
                        int part=doc->layers[i].part;
                        if (tried[part]) continue;
                        tried[part]=true; ++attempts;
                        chosen->layer=i;
                        *frame={};
                        if (exr::Render(*doc,*chosen,px,stop,*frame)) return;
                    }
                }
            } catch (...) {}
            frame->pixels={};
        },[this,doc,frame,chosen] {
            if (!frame->pixels.w) { host.Fail(L"EXR encoding unavailable in the layer viewer"); return; }
            doc_=doc;
            Show(frame,*chosen);
        });
    }
    void Render(ID2D1DeviceContext* dc,const D2D1_RECT_F& rc) override {
        if (!frame_) return;
        ZoomView::Render(dc,rc);
        if (IsFit()) OnViewChanged();
        ui::Painter p(dc,host.GetTheme(),host.DWrite());
        float right=std::min(rc.right-(shown_.pick?128.f:14.f),272.f);
        choose_.rect={12,12,std::max(130.f,right),44};
        p.Panel(choose_.rect);
        p.TextButton(choose_,busy_?L"Reading EXR…":Format(L"Layers (%u)  ·  ",unsigned(doc_->layers.size()))+caption_+L"  ▾");
        if (shown_.pick) {
            back_.rect={right+6,12,right+118,44};
            p.Panel(back_.rect);
            p.TextButton(back_,L"Show all IDs");
        } else if (!Current().ranks.empty() && rc.right>460) {
            p.Panel({right+6,12,right+184,44});
            p.Text(L"Click an object for its matte",{right+14,12,right+180,44},12,host.GetTheme().text);
        }
    }
    bool OnMouse(UINT msg,D2D1_POINT_2F pt,WPARAM wp) override {
        if (frame_ && msg==WM_LBUTTONDOWN) {
            if (ui::InRect(choose_.rect,pt)) {
                Menu menu; Layers(menu);
                POINT at{LONG(pt.x*host.Scale()),LONG(choose_.rect.bottom*host.Scale())};
                ClientToScreen(host.ContentWindow(),&at);
                auto keep=shared_from_this();
                UINT id=menu.Show(host.Window(),at);
                if (!Cancelled() && id) OnSubMenu(id);
                return true;
            }
            if (shown_.pick && ui::InRect(back_.rect,pt)) { Load({shown_.layer}); return true; }
            if (!frame_->ids.empty() && !(wp&MK_CONTROL)) {
                auto inverse=matrix_;
                if (D2D1InvertMatrix(&inverse)) {
                    // Match the pixel centre sampled by Direct2D, also on a rotated image.
                    float half=.5f/host.Scale();
                    auto pos=D2D1::Matrix3x2F::ReinterpretBaseType(&inverse)->TransformPoint({pt.x+half,pt.y+half});
                    auto& pic=frame_->pixels;
                    if (pos.x>=0 && pos.y>=0 && pos.x<NaturalW() && pos.y<NaturalH()) {
                        int x=std::min(pic.w-1,int(pos.x*pic.w/NaturalW()));
                        int y=std::min(pic.h-1,int(pos.y*pic.h/NaturalH()));
                        auto id=frame_->ids[y*pic.w+x];
                        if (id) Load({shown_.layer,-1,id});
                        else Note(L"No ID here");
                        return true;
                    }
                }
            }
        }
        return ZoomView::OnMouse(msg,pt,wp);
    }
    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!frame_) return;
        InfoSection info{L"OpenEXR"};
        info.rows.push_back({L"Showing",caption_});
        if (const auto& s=frame_->levels; s.count) {
            info.rows.push_back({L"Lowest",Format(L"%.6g",s.min)});
            info.rows.push_back({L"Highest",Format(L"%.6g",s.max)});
            if (double(frame_->pixels.w)<NaturalW()) info.rows.push_back({L"Counted",Format(L"In the %d \u00D7 %d pixels drawn",frame_->pixels.w,frame_->pixels.h)});
        }
        if (shown_.channel>=0) info.rows.push_back({L"Stretch",range::kStretchNames[int(frame_->how)]});
        else if (shown_.soft) info.rows.push_back({L"Highlights",L"Softened. EXR viewers usually cut them off at white"});
        for (auto& l:doc_->layers) {
            if (!l.ranks.empty()) {
                info.rows.push_back({l.label,Format(L"Cryptomatte · %zu ranks · %zu names",l.ranks.size()*2,l.names.size())});
            } else {
                std::wstring channels;
                for (int i:l.channels) {
                    if (!channels.empty()) channels+=L", ";
                    channels+=Utf8ToWide(doc_->parts[l.part].channels[i].name.c_str());
                }
                info.rows.push_back({l.label,channels});
            }
        }
        out.push_back(std::move(info));
    }
    void Close() override { ++generation_; ZoomView::Close(); bitmap_.Reset(); frame_.reset(); doc_.reset(); }
};
} // namespace

bool ExrThumb(const std::wstring& path,int px,const std::function<bool()>& stop,thumbs::Pixels& out) {
    exr::Doc doc;
    exr::Frame frame;
    auto abort=[&] { return stop && stop(); };
    if (!exr::Read(path,doc,abort) || !exr::Render(doc,{},px,abort,frame)) return false;
    out=std::move(frame.pixels);
    return true;
}
void RegisterExr() {
    AddPreviewer({L"image.exr",kPrioSpecific,[](const FileInfo& f){return !f.isDir && f.ext==L"exr";},
        [](IHost& host)->std::shared_ptr<Previewer>{return std::make_shared<ExrView>(host);},L"Images",L"exr",
        L"OpenEXR passes, channels, exposure, stretches for channels with large numbers, and Cryptomatte. Pick an ID to see its matte. Ctrl-drag to pan on an ID map."});
}
} // namespace glimpse::img
#endif
