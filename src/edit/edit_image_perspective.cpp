// Four corners on an upright photograph. The original stays optically unchanged
// until the user writes a new, flattened PNG. No annotations cross this boundary.
#include "edit/edit_image_perspective.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace glimpse::edit::img {
namespace {
using Point = D2D1_POINT_2F;
using Quad = std::array<Point, 4>;
using D2D1::Matrix3x2F;
constexpr Quad whole{{{0,0}, {1,0}, {1,1}, {0,1}}};

bool Valid(const Quad& q) {
    for (int i = 0; i < 4; ++i) {
        auto a = q[i], b = q[(i + 1) % 4], c = q[(i + 2) % 4];
        if (!(a.x >= 0 && a.x <= 1 && a.y >= 0 && a.y <= 1)) return false;
        // Strict clockwise winding in screen coordinates rejects bow ties,
        // collapsed edges and unstable almost-collinear corners.
        if ((b.x-a.x)*(c.y-a.y) - (b.y-a.y)*(c.x-a.x) < .0005f) return false;
    }
    return true;
}

D2D1_SIZE_U Paper(const SourceInfo& s, const Quad& q) {
    auto edge = [&](int a, int b) {
        return std::hypot((q[b].x-q[a].x)*s.W0(), (q[b].y-q[a].y)*s.H0());
    };
    // Use the longer edge to avoid throwing away detail at the near end.
    return {std::max(1u, UINT(std::round(std::max(edge(0,1), edge(3,2))))),
            std::max(1u, UINT(std::round(std::max(edge(0,3), edge(1,2)))))};
}

// Homography from the unit output square back to raw image pixel edges.
// Rotation and mirroring are affine, so folding them into the four vertices
// works identically for the preview bitmap and for a full-resolution decoder.
struct BackMap {
    double a, b, c, d, e, f, g, h;
    BackMap(const SourceInfo& src, Quad q, UINT w, UINT height) {
        auto inv = Inverse(OrientMatrix(src));
        for (auto& p : q) {
            Point xy{p.x*src.W0(), p.y*src.H0()};
            p = {(xy.x*inv._11 + xy.y*inv._21 + inv._31)*w/src.rawW,
                 (xy.x*inv._12 + xy.y*inv._22 + inv._32)*height/src.rawH};
        }
        double dx = q[0].x-q[1].x+q[2].x-q[3].x, dy = q[0].y-q[1].y+q[2].y-q[3].y;
        double ux = q[1].x-q[2].x, uy = q[1].y-q[2].y;
        double vx = q[3].x-q[2].x, vy = q[3].y-q[2].y;
        double det = ux*vy - vx*uy;
        g = (dx*vy - vx*dy)/det; h = (ux*dy - dx*uy)/det;
        c = q[0].x; a = q[1].x*(1+g)-c; b = q[3].x*(1+h)-c;
        f = q[0].y; d = q[1].y*(1+g)-f; e = q[3].y*(1+h)-f;
    }
    Point At(double u, double v) const {
        double z = 1/(1 + g*u + h*v);
        return {float((a*u+b*v+c)*z-.5), float((d*u+e*v+f)*z-.5)};
    }
};

struct Sampler {
    IWICBitmapSource* source;
    BackMap map;
    UINT w, h;
    D2D1_SIZE_U size;
    std::vector<BYTE> tile;

    bool Fill(UINT x, UINT y, UINT nx, UINT ny, BYTE* dst, bool straight, Job& job) {
        if (job.Cancelled()) return false;
        auto point = [&](UINT i, UINT j) {
            Point p = map.At((i+.5)/size.width, (j+.5)/size.height);
            p.x = std::clamp(p.x, 0.f, float(w-1));
            p.y = std::clamp(p.y, 0.f, float(h-1));
            return p;
        };
        UINT left = w, top = h, right = 0, bottom = 0;
        for (UINT j : {y, y+ny-1}) for (UINT i : {x, x+nx-1}) {
            auto p = point(i,j);
            left = std::min(left,UINT(p.x)); top = std::min(top,UINT(p.y));
            right = std::max(right,std::min(w,UINT(p.x)+2));
            bottom = std::max(bottom,std::min(h,UINT(p.y)+2));
        }
        UINT tw = right-left, th = bottom-top;
        // A strong perspective can map a small output patch to a very large
        // source rectangle. Bisect until the scratch tile fits in 4 MiB.
        if (uint64_t(tw)*th > 1024*1024) {
            if (nx >= ny && nx > 1) return Fill(x,y,nx/2,ny,dst,straight,job) &&
                Fill(x+nx/2,y,nx-nx/2,ny,dst+4*(nx/2),straight,job);
            if (ny < 2) return false;
            return Fill(x,y,nx,ny/2,dst,straight,job) &&
                Fill(x,y+ny/2,nx,ny-ny/2,dst+4*size.width*(ny/2),straight,job);
        }
        tile.resize(4*tw*th);
        WICRect rect{int(left),int(top),int(tw),int(th)};
        if (FAILED(source->CopyPixels(&rect, 4*tw, UINT(tile.size()), tile.data()))) return false;
        for (UINT j = 0; j < ny; ++j) {
            if (job.Cancelled()) return false;
            for (UINT i = 0; i < nx; ++i) {
                auto p = point(x+i,y+j);
                UINT u = std::clamp(UINT(p.x), left, right-1)-left;
                UINT v = std::clamp(UINT(p.y), top, bottom-1)-top;
                float fx = p.x-std::floor(p.x), fy = p.y-std::floor(p.y);
                const BYTE* t = tile.data()+4*(v*tw+u);
                const BYTE* b = v+1 < th ? t+4*tw : t;
                UINT step = u+1 < tw ? 4 : 0;
                auto pixel = dst+4*(j*size.width+i);
                for (int ch = 0; ch < 4; ++ch) {
                    float a = t[ch]+fx*(t[ch+step]-t[ch]);
                    float z = b[ch]+fx*(b[ch+step]-b[ch]);
                    pixel[ch] = BYTE(a+fy*(z-a)+.5f);
                }
                // Interpolate premultiplied values to avoid fringes. WIC PNG
                // takes straight alpha, while the preview stays premultiplied.
                if (straight && pixel[3] && pixel[3] < 255)
                    for (int ch = 0; ch < 3; ++ch)
                        pixel[ch] = BYTE(std::min(255, (255*pixel[ch]+pixel[3]/2)/pixel[3]));
            }
        }
        return true;
    }
};

bool Correct(IWICImagingFactory* wic, const Loaded& photo, const Quad& corners, Job& job,
             IWICBitmapSource* source, IWICColorContext* profile, const std::wstring& file, ComPtr<IWICBitmap>* preview) {
    auto size = Paper(photo.src, corners);
    UINT w = 0, h = 0;
    if (!Valid(corners) || FAILED(source->GetSize(&w,&h)) || !w || !h) return false;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (preview) {
        double k = std::min(1., 640./std::max(size.width,size.height));
        size = {std::max(1u,UINT(std::round(k*size.width))), std::max(1u,UINT(std::round(k*size.height)))};
    } else {
        auto pf = GUID_WICPixelFormat32bppBGRA;
        if (size.width > 30000 || size.height > 30000 ||
            FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(file.c_str(),GENERIC_WRITE)) ||
            FAILED(wic->CreateEncoder(GUID_ContainerFormatPng,nullptr,&enc)) ||
            FAILED(enc->Initialize(stream.Get(),WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&frame,nullptr)) ||
            FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(size.width,size.height)) ||
            FAILED(frame->SetPixelFormat(&pf)) || pf != GUID_WICPixelFormat32bppBGRA) return false;
        if (profile) frame->SetColorContexts(1,&profile);
    }
    Sampler sampler{source, BackMap(photo.src,corners,w,h), w,h,size};
    const UINT stride = 4*size.width;
    const UINT rows = preview ? size.height : std::min(128u,(4u<<20)/stride);
    std::vector<BYTE> strip(size_t(rows)*stride);
    for (UINT y = 0; y < size.height; y += rows) {
        UINT count = std::min(rows, size.height-y);
        if (!sampler.Fill(0,y,size.width,count,strip.data(),!preview,job)) return false;
        if (frame && FAILED(frame->WritePixels(count,stride,count*stride,strip.data()))) return false;
        if (!preview) job.Progress(float(y+count)/size.height,L"Straightening the page");
        if (TestMode() && !preview && GetEnvironmentVariableW(L"PLUTO_TEST_STOP_PAGE",nullptr,0)) job.Cancel();
    }
    if (job.Cancelled()) return false;
    if (preview) return SUCCEEDED(wic->CreateBitmapFromMemory(size.width,size.height,GUID_WICPixelFormat32bppPBGRA,
                                    stride,UINT(strip.size()),strip.data(),preview->GetAddressOf()));
    return SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
}

class Perspective final : public EditorWindow {
public:
    explicit Perspective(EditFileRevision expected) : expected_(expected) {}
private:
    EditFileRevision expected_;
    std::wstring source_;
    std::shared_ptr<Loaded> photo_;
    Quad quad_ = whole, before_{};
    D2D1_RECT_F bounds_{};
    int drag_ = -1, corner_ = 0;
    bool sampling_ = false, large_ = false;
    unsigned generation_ = 0;
    ComPtr<IWICBitmap> sample_;
    ComPtr<ID2D1Bitmap> base_, corrected_;

    bool OnOpen(std::wstring&) override {
        source_ = Path();
        auto data = std::make_shared<Loaded>();
        RunJob(L"Opening document", [data, path = source_, wic = WIC(), expected = expected_](Job& j, std::wstring& err) {
            if (!expected.Matches(ReadEditFileRevision(path))) { err = L"Original changed. Reopen it."; return false; }
            return LoadProxy(wic, path, 1536, *data, err) && !j.Cancelled();
        }, [this, data](bool ok, bool, const std::wstring& err) {
            if (ok) photo_ = data;
            else Note(err, true);
            ContentReady(); RebuildPanel(); Refresh();
        }, JobFlags::Quiet);
        SetHint(L"Drag the four handles to the corners of the page");
        return true;
    }
    void Refresh() {
        Invalidate();
        ++generation_;
        if (!photo_ || sampling_) return;
        sampling_ = true;
        auto result = std::make_shared<ComPtr<IWICBitmap>>();
        RunJob(L"Correcting preview", [pic = photo_, q = quad_, wic = WIC(), result](Job& job, std::wstring&) {
            return Correct(wic, *pic, q, job, pic->proxy.Get(), nullptr, {}, result.get());
        }, [this, result, id = generation_](bool ok, bool cancelled, const std::wstring&) {
            sampling_ = false;
            if (cancelled) return;
            sample_ = *result;
            corrected_.Reset();
            if (!ok) Note(L"Cannot render the corrected preview.", true);
            if (id != generation_) Refresh();
            Invalidate();
        }, JobFlags::Quiet);
    }
    static Point Screen(Point p, D2D1_RECT_F r) {
        return {r.left+p.x*(r.right-r.left), r.top+p.y*(r.bottom-r.top)};
    }
    static D2D1_RECT_F Fit(D2D1_RECT_F r, float w, float h) {
        float k = std::max(.001f,std::min((r.right-r.left-40)/w,(r.bottom-r.top-48)/h));
        float x = (r.right+r.left-w*k)*.5f, y = (r.bottom+r.top-h*k)*.5f+8;
        return {x,y,x+w*k,y+h*k};
    }
    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& r) override {
        if (!photo_) return;
        ui::Painter painter(dc,GetTheme(),DWrite());
        auto& s = photo_->src;
        bool stack = r.right < 620 && r.bottom > r.right;
        auto left = r, right = r;
        if (stack) left.bottom = right.top = r.bottom*.56f;
        else left.right = right.left = r.right*.56f;
        if (large_) right = r;
        if (!large_) {
            painter.Text(L"Original", {14,4,left.right-4,27}, ui::Tok::Caption, GetTheme().textDim);
            bounds_ = Fit(left,s.W0(),s.H0());
            if (!base_) dc->CreateBitmapFromWicBitmap(photo_->proxy.Get(),nullptr,&base_);
            if (base_) {
                D2D1_MATRIX_3X2_F old;
                dc->GetTransform(&old);
                dc->SetTransform(OrientMatrix(s) * Matrix3x2F::Scale((bounds_.right-bounds_.left)/s.W0(),
                    (bounds_.bottom-bounds_.top)/s.H0()) * Matrix3x2F::Translation(bounds_.left,bounds_.top) * old);
                dc->DrawBitmap(base_.Get(),D2D1::RectF(0,0,float(s.rawW),float(s.rawH)));
                dc->SetTransform(old);
            }
            ComPtr<ID2D1SolidColorBrush> br;
            if (SUCCEEDED(dc->CreateSolidColorBrush(GetTheme().accent,&br))) {
                for (int i = 0; i < 4; ++i)
                    dc->DrawLine(Screen(quad_[i],bounds_),Screen(quad_[(i+1)%4],bounds_),br.Get(),2);
                for (int i = 0; i < 4; ++i) {
                    auto pt = Screen(quad_[i],bounds_);
                    br->SetColor(GetTheme().accent);
                    dc->FillEllipse(D2D1::Ellipse(pt,8,8),br.Get());
                    br->SetColor(GetTheme().page);
                    dc->FillEllipse(D2D1::Ellipse(pt,4,4),br.Get());
                    if (corner_ == i) dc->DrawEllipse(D2D1::Ellipse(pt,10,10),br.Get(),2);
                }
            }
        }
        painter.Text(L"Corrected", {right.left+14,right.top+4,right.right-4,right.top+27},ui::Tok::Caption,GetTheme().textDim);
        if (sample_ && !corrected_) dc->CreateBitmapFromWicBitmap(sample_.Get(),nullptr,&corrected_);
        if (corrected_) {
            auto sz = corrected_->GetPixelSize();
            dc->DrawBitmap(corrected_.Get(), Fit(right,float(sz.width),float(sz.height)));
        }
    }
    void OnDeviceLost() override { base_.Reset(); corrected_.Reset(); }
    void Commit(const Quad& before) {
        if (!memcmp(quad_.data(),before.data(),sizeof(Quad))) return;
        PushUndo(L"Document corners", [this,before] { quad_ = before; }, [this,after=quad_] { quad_ = after; });
        RebuildPanel();
    }
    void OnHistoryChanged() override { Refresh(); }
    void Move(Point p) {
        auto q = quad_;
        q[corner_] = p;
        if (!Valid(q)) { Note(L"Keep the corners in order and the page open."); return; }
        auto old = quad_;
        quad_ = q;
        Commit(old);
    }
    int Hit(Point p) const {
        if (large_ || !photo_) return -1;
        int best = -1;
        float dist = 17;
        for (int i=0; i<4; ++i) {
            auto c = Screen(quad_[i],bounds_);
            float d = std::hypot(p.x-c.x,p.y-c.y);
            if (d < dist) { dist = d; best = i; }
        }
        return best;
    }
    HCURSOR CanvasCursor(Point p) override {
        return drag_ >= 0 || Hit(p) >= 0 ? LoadCursorW(nullptr,IDC_SIZEALL) : nullptr;
    }
    bool CancelCanvasGesture() override {
        if (drag_ < 0) return false;
        drag_ = -1; quad_ = before_; Refresh(); RebuildPanel(); return true;
    }
    bool CanvasMouse(UINT msg, Point p, WPARAM) override {
        if (msg == WM_LBUTTONDOWN) {
            int i = Hit(p);
            if (i < 0) return false;
            corner_ = drag_ = i;
            before_ = quad_;
            RebuildPanel(); Invalidate(); return true;
        }
        if (drag_ < 0 || (msg != WM_MOUSEMOVE && msg != WM_LBUTTONUP)) return false;
        Quad q = quad_;
        q[drag_] = {std::clamp((p.x-bounds_.left)/(bounds_.right-bounds_.left),0.f,1.f),
                    std::clamp((p.y-bounds_.top)/(bounds_.bottom-bounds_.top),0.f,1.f)};
        if (Valid(q)) { quad_ = q; Refresh(); }
        if (msg == WM_LBUTTONUP) { drag_ = -1; Commit(before_); }
        return true;
    }
    std::wstring PanelTitle() override { return L"Correct perspective"; }
    std::wstring StatusText() override {
        if (!photo_) return {};
        auto sz = Paper(photo_->src,quad_);
        return Format(L"PNG · %u × %u px",sz.width,sz.height);
    }
    void BuildPanel(Panel& p) override {
        if (!photo_) return;
        auto& s = photo_->src;
        p.Label(L"Place one handle at each corner of the document. The preview straightens the page as you move.");
        p.Dropdown(L"Corner", {L"Top left",L"Top right",L"Bottom right",L"Bottom left"}, corner_,
            [this](int k) { corner_ = k; RebuildPanel(); Invalidate(); });
        p.Numbers({{L"X", std::round(quad_[corner_].x*s.W0()),0,s.W0(),0,L"px",
                        [this](double x) { Move({float(x/photo_->src.W0()),quad_[corner_].y}); }},
                   {L"Y", std::round(quad_[corner_].y*s.H0()),0,s.H0(),0,L"px",
                        [this](double y) { Move({quad_[corner_].x,float(y/photo_->src.H0())}); }}});
        p.Buttons({{0,L"Reset corners",[this] { auto old=quad_; quad_=whole; Commit(old); }}});
        p.Toggle(L"Enlarge preview", large_, [this](bool v) { large_=v; Invalidate(); });
        p.Section(L"Save a copy");
        p.Label(StatusText(),false);
        p.Label(L"Writes a new PNG without source metadata. Open the saved copy to add markup or hide details.");
    }
    bool NewCopyOnly() const override { return true; }
    bool CanRename() const override { return false; }
    bool CanDragSavedFile() const override { return false; }
    int FormatForExt(const std::wstring& ext) override { return ext == L"png" ? 0 : -1; }
    std::vector<SaveFormat> SaveFormats() override { return {{L"PNG image",L"png"}}; }
    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (!photo_ || drag_ >= 0 || !Valid(quad_)) { err = L"Finish placing the corners."; return {}; }
        if (ExtOf(r.path) != L"png") { err = L"Choose a PNG filename."; return {}; }
        auto size = Paper(photo_->src,quad_);
        if (size.width > 30000 || size.height > 30000) { err = L"The corrected page exceeds 30,000 pixels per side."; return {}; }
        return [pic=photo_, expected=expected_, path=source_, q=quad_, wic=WIC()]
               (const std::wstring& tmp, Job& job, std::wstring& why) {
            auto changed = [&] { return !expected.Matches(ReadEditFileRevision(path)); };
            if (changed()) { why = L"Original changed. Reopen the photograph."; return false; }
            ComPtr<IWICBitmapSource> src;
            ComPtr<IWICColorContext> profile;
            if (!PerspectiveSource(wic,path,pic->src,&src,&profile) || !Correct(wic,*pic,q,job,src.Get(),profile.Get(),tmp,nullptr)) {
                why = L"Could not write the corrected page. Check the original and disk space."; return false;
            }
            if (changed()) { why = L"Original changed during correction."; return false; }
            return true;
        };
    }
    std::wstring TestCommand(const std::wstring& cmd) override {
        if (cmd == L"paper") return StatusText();
        if (cmd.starts_with(L"corner ")) {
            int i, x, y;
            if (photo_ && swscanf_s(cmd.c_str()+7,L"%d %d %d",&i,&x,&y) == 3 && i>=0 && i<4) {
                Point pt = Screen({x/photo_->src.W0(),y/photo_->src.H0()},bounds_);
                CanvasMouse(WM_LBUTTONDOWN,Screen(quad_[i],bounds_),MK_LBUTTON);
                CanvasMouse(WM_MOUSEMOVE,pt,MK_LBUTTON);
                if (cmd.ends_with(L" cancel")) CancelCanvasGesture();
                else CanvasMouse(WM_LBUTTONUP,pt,0);
                return StatusText();
            }
        }
        return EditorWindow::TestCommand(cmd);
    }
};
} // namespace

bool OpenPerspective(const EditorContext& ctx, EditFileRevision expected) {
    return Launch(std::make_unique<Perspective>(expected),ctx);
}
} // namespace glimpse::edit::img
