// Lightweight, read-only point samples. No mesh construction or per-point UI calls.
#include "core/registry.h"
#include "core/util.h"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <fstream>
#include <random>
#include <wrl/client.h>

namespace glimpse::model {
namespace {
struct Point { double x, y, z; uint32_t color; };
struct Cloud {
    std::vector<Point> points;
    size_t rows = 0, valid = 0, declared = 0;
    bool partial = false;
    std::wstring reason = L"Unrecognized point data";
};

using Word = std::string_view;
bool Number(Word s, double& n) {
    if (s.starts_with('+')) s.remove_prefix(1);
    auto end = s.data()+s.size();
    auto r = std::from_chars(s.data(), end, n);
    return r.ec == std::errc{} && r.ptr == end;
}

bool LoadCloud(const FileInfo& f, Cloud& out, const std::function<bool()>& stop) {
    constexpr size_t maxPoints = 150000, maxBytes = 128u << 20;
    bool pcd = f.ext == L"pcd", header = pcd, pts = f.ext == L"pts";
    std::ifstream file(f.path.c_str(), std::ios::binary);
    if (!file) return false;
    char line[4096];
    std::array<Word,64> token;
    std::array<double,64> v{};
    std::minstd_rand rng(17);
    int x=0,y=1,z=2, rgb=-1, r=-1,g=-1,b=-1, fields=0;
    bool floating = false;
    size_t read = 0, lines = 0;
    while (file.getline(line, sizeof line)) {
        read += size_t(file.gcount());
        if ((lines++ & 1023) == 0 && stop()) return false;
        if (read > maxBytes || lines > 4000000) { out.partial = true; break; }
        Word s(line);
        if (s.size()+1 < size_t(file.gcount())) return false;
        if (lines == 1 && s.starts_with("\xef\xbb\xbf")) s.remove_prefix(3);
        int n = 0;
        while (!s.empty()) {
            auto start = s.find_first_not_of(" \r\t,");
            if (start == s.npos || s[start] == '#') break;
            if (n == int(token.size())) return false;
            s.remove_prefix(start);
            auto len = s.find_first_of(" \r\t,");
            token[n++] = s.substr(0,len);
            if (len == s.npos) break;
            s.remove_prefix(len);
        }
        if (!n) continue;
        if (header) {
            if (lines > 128) return false;
            if (token[0] == "FIELDS") {
                if (fields) return false;
                fields = n-1;
                auto col = [&](Word name) {
                    auto end = token.begin()+n;
                    auto i = std::find(token.begin()+1,end,name);
                    return i == end ? -1 : int(i-token.begin())-1;
                };
                x=col("x"); y=col("y"); z=col("z");
                rgb=col("rgb"); if (rgb<0) rgb=col("rgba");
                r=col("r"); g=col("g"); b=col("b");
                if (x<0 || y<0 || z<0) return false;
            } else if (token[0]=="TYPE" && rgb>=0 && n==fields+1) floating = token[1+rgb]=="F";
            else if (token[0]=="COUNT") {
                for (int i=1;i<n;++i) if (token[i]!="1") return false;
            } else if (token[0]=="POINTS" && n==2) {
                double count;
                if (!Number(token[1],count) || !(count>=1 && count<=1e12 && floor(count)==count)) return false;
                out.declared = size_t(count);
            } else if (token[0]=="DATA") {
                if (!fields || n!=2) return false;
                if (token[1]!="ascii") { out.reason=L"Only ASCII PCD point clouds are supported"; return false; }
                header=false;
            } else if (token[0]!="VERSION" && token[0]!="HEIGHT" && token[0]!="WIDTH" &&
                       token[0]!="SIZE" && token[0]!="VIEWPOINT" && token[0]!="TYPE") return false;
            continue;
        }
        if (pts && !out.declared) {
            double count;
            if (n!=1 || !Number(token[0],count) || !(count>=1 && count<=1e12 && floor(count)==count)) return false;
            out.declared=size_t(count);
            continue;
        }
        if (!pcd && !fields) {
            if (n!=3 && n!=4 && n!=6 && n!=7) return false;
            fields=n;
            if (n>=6) { r=n-3; g=n-2; b=n-1; }
        }
        if (n!=fields || n<3) return false;
        for (int i=0;i<n;++i) if (!Number(token[i],v[i])) return false;
        ++out.rows;
        if (out.declared && out.rows>out.declared) return false;
        if (!(abs(v[x])<=1e15 && abs(v[y])<=1e15 && abs(v[z])<=1e15)) continue;
        uint32_t color=0xff56bcfa;
        auto channel = [&](int i) { return i>=0 && v[i]>=0 && v[i]<=255; };
        if (channel(r) && channel(g) && channel(b))
            color = 0xff000000u | (uint32_t(v[r])<<16) | (uint32_t(v[g])<<8) | uint32_t(v[b]);
        else if (rgb>=0 && v[rgb]>=0 && v[rgb]<=UINT32_MAX) {
            auto packed = floating ? std::bit_cast<uint32_t>(float(v[rgb])) : uint32_t(v[rgb]);
            color=0xff000000u | packed;
        }
        Point point{v[x],v[y],v[z],color};
        // Uniform reservoir sampling avoids bias toward the first scan lines.
        if (++out.valid <= maxPoints) out.points.push_back(point);
        else if (auto idx = std::uniform_int_distribution<size_t>(0,out.valid-1)(rng); idx<maxPoints) out.points[idx]=point;
    }
    if (header || (!file.eof() && !out.partial) || out.points.empty() ||
        (!pts && !pcd && out.rows<3) || (!out.partial && out.declared && out.rows!=out.declared)) return false;
    Point lo=out.points.front(),hi=lo;
    for (auto& p : out.points) {
        lo.x=std::min(lo.x,p.x); lo.y=std::min(lo.y,p.y); lo.z=std::min(lo.z,p.z);
        hi.x=std::max(hi.x,p.x); hi.y=std::max(hi.y,p.y); hi.z=std::max(hi.z,p.z);
    }
    const double span=std::max({hi.x-lo.x,hi.y-lo.y,hi.z-lo.z,1e-12});
    for (auto& p : out.points) {
        p.x=(p.x-(hi.x+lo.x)/2)/span;
        p.y=(p.y-(hi.y+lo.y)/2)/span;
        p.z=(p.z-(hi.z+lo.z)/2)/span;
    }
    return !stop();
}

struct Camera { double yaw=-.35, tilt=.85, zoom=1, x=0, y=0; };
struct Frame { int w,h; std::vector<uint32_t> pixels; };

class CloudView final : public Previewer {
    std::shared_ptr<Cloud> cloud_;
    std::shared_ptr<Frame> frame_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap_;
    Camera camera_;
    int width_=800,height_=550;
    bool busy_=false, dirty_=false;
    D2D1_POINT_2F last_{};
    void Request() {
        if (!cloud_) return;
        if (busy_) { dirty_=true; return; }
        busy_=true;
        dirty_=false;
        auto next=std::make_shared<Frame>();
        next->w=width_; next->h=height_;
        Async([this,c=camera_,cloud=cloud_,next] {
            int w=next->w,h=next->h;
            next->pixels.assign(w*h,0xff14191f);
            std::vector<float> depth(w*h,-10.f);
            double cy=cos(c.yaw),sy=sin(c.yaw),ct=cos(c.tilt),st=sin(c.tilt);
            // Bound the projected cube by its diagonal at every orbit angle.
            double scale=std::min(w,h)*.53*c.zoom;
            int radius=cloud->points.size()<5000 ? 2 : 1;
            size_t i=0;
            for (auto& p:cloud->points) {
                if ((++i & 4095)==0 && Cancelled()) return;
                double lateral=p.x*sy+p.y*cy;
                int x=int(w*(.5+c.x)+scale*(p.x*cy-p.y*sy));
                int y=int(h*(.5+c.y)-scale*(lateral*st+p.z*ct));
                float z=float(p.z*st-lateral*ct);
                if (x<radius || y<radius || x>=w-radius || y>=h-radius) continue;
                for (int k=-radius;k<=radius;++k) for (int j=-radius;j<=radius;++j) {
                    int at=(y+k)*w+x+j;
                    if (z>depth[at]) { depth[at]=z; next->pixels[at]=p.color; }
                }
            }
        },[this,next] {
            busy_=false;
            bitmap_.Reset();
            frame_=next;
            SetReady();
            host.Invalidate();
            if (dirty_) Request();
        });
    }
public:
    using Previewer::Previewer;
    void Open(const FileInfo& f) override {
        host.SetContentSize(int(860*host.Scale()),int(600*host.Scale()));
        auto c=std::make_shared<Cloud>();
        Async([this,c,f] {
            try { if (!LoadCloud(f,*c,[this]{return Cancelled();})) c->points.clear(); }
            catch (...) { c->points.clear(); }
        },[this,c] {
            if (c->points.empty()) { host.Fail(c->reason); return; }
            cloud_=c;
            host.SetStatus(Format(L"%zu of %zu points%s", c->points.size(), c->declared ? c->declared : c->rows,
                                  c->partial ? L" · partial scan" : L""));
            Request();
        });
    }
    void OnResize(const RECT& rc) override {
        int w=std::max(1,int(rc.right-rc.left)), h=std::max(1,int(rc.bottom-rc.top));
        double factor=std::min(1.,1400./std::max(w,h));
        width_=std::max(1,int(w*factor)); height_=std::max(1,int(h*factor)); Request();
    }
    void OnDeviceLost() override { bitmap_.Reset(); }
    void Render(ID2D1DeviceContext* dc,const D2D1_RECT_F& rc) override {
        if (!frame_) return;
        if (!bitmap_) {
            auto props=D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_IGNORE));
            static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(frame_->w,frame_->h),frame_->pixels.data(),
                frame_->w*4,props,&bitmap_);
        }
        if (bitmap_) dc->DrawBitmap(bitmap_.Get(),rc);
    }
    bool OnMouse(UINT msg,D2D1_POINT_2F p,WPARAM wp) override {
        if (msg==WM_LBUTTONDOWN) { last_=p; return true; }
        if (msg==WM_LBUTTONDBLCLK) camera_={};
        else if (msg==WM_MOUSEWHEEL) camera_.zoom=std::clamp(camera_.zoom*pow(1.15,GET_WHEEL_DELTA_WPARAM(wp)/120.),.08,100.);
        else if (msg==WM_MOUSEMOVE && (wp & MK_LBUTTON)) {
            if (wp & MK_SHIFT) {
                auto rect=host.ContentRectPx();
                camera_.x=std::clamp(camera_.x+(p.x-last_.x)*host.Scale()/std::max(1L,rect.right),-100.,100.);
                camera_.y=std::clamp(camera_.y+(p.y-last_.y)*host.Scale()/std::max(1L,rect.bottom),-100.,100.);
            } else {
                camera_.yaw+=(p.x-last_.x)*.009;
                camera_.tilt+=(p.y-last_.y)*.009;
            }
            last_=p;
        } else return false;
        Request();
        return true;
    }
    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!cloud_) return;
        out.push_back({L"Point cloud", {{L"Displayed",Format(L"%zu",cloud_->points.size())},
            {L"Skipped non-finite or invalid", Format(L"%zu",cloud_->rows-cloud_->valid)},
            {L"Controls",L"Drag to rotate, Shift + drag to pan, wheel to zoom, double-click to reset."}}});
    }
};
}

void RegisterCloud() {
    PreviewerDesc d{L"model.cloud",kPrioSpecific,
        [](const FileInfo& f){return !f.isDir && ExtIn(f.ext,{L"xyz",L"pts",L"pcd"});},
        [](IHost& h) -> std::shared_ptr<Previewer> {return std::make_shared<CloudView>(h);}};
    d.category=L"3D models";
    d.exts=L"xyz pts pcd";
    d.about=L"Point clouds in XYZ, PTS and ASCII PCD. Drag to rotate, Shift + drag to pan, wheel to zoom, double-click to reset. Large scans show a sample.";
    AddPreviewer(d);
}
} // namespace glimpse::model
