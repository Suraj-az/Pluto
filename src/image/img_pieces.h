// Pluto image module - the view for pictures that are drawn anew at every zoom, piece by piece on a worker: full SVGs, metafiles and
// CAD drawings. Until the new piece is there the last one is stretched.
#pragma once
#include "image/img_common.h"
#include <algorithm>
#include <cmath>

namespace glimpse::img {

class PieceView : public ZoomView {
public:
    using ZoomView::ZoomView;
    void Close() override {
        ZoomView::Close();
        ++*change_;
        have_ = failed_ = {};
        pic_.Reset();
    }

protected:
    // A piece of the picture at one zoom, in device pixels of the whole picture (the view isn't turned yet).
    struct Piece {
        double zoom = 0;           // device pixels per natural pixel
        int x = 0, y = 0, w = 0, h = 0;
        std::vector<uint32_t> px;
        bool ok = false;
        bool stale = false;        // of something else than what is to be seen now
    };
    using Paint = std::function<bool(Piece&, const std::function<bool()>& stop)>;   // fills px and says whether it could. Any thread
    virtual Paint Painter() = 0;
    virtual void Painted() {}      // a new piece is on screen

    void SetPiece(Piece&& p) { have_ = std::move(p); pic_.Reset(); }
    void Repaint() { have_.stale = true; failed_ = {}; ++*change_; painting_ = false; host.Invalidate(); }   // other layers, another colour
    void DropDeviceResources() override { pic_.Reset(); }

    void DrawPieces(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) {
        const double z = DisplayZoom();
        const int all[2] = {std::max(1, int(std::ceil(NaturalW() * z))), std::max(1, int(std::ceil(NaturalH() * z)))};
        // What is visible, in device pixels of the picture.
        D2D1::Matrix3x2F back = *D2D1::Matrix3x2F::ReinterpretBaseType(&m);
        const D2D1_SIZE_F size = dc->GetSize();
        int v[4] = {0, 0, all[0], all[1]};
        if (back.Invert()) {
            float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
            for (auto c : {D2D1::Point2F(0, 0), D2D1::Point2F(size.width, 0), D2D1::Point2F(0, size.height), D2D1::Point2F(size.width, size.height)}) {
                const auto p = back.TransformPoint(c);
                lo[0] = std::min(lo[0], p.x); lo[1] = std::min(lo[1], p.y);
                hi[0] = std::max(hi[0], p.x); hi[1] = std::max(hi[1], p.y);
            }
            for (int i = 0; i < 2; ++i) {
                v[i] = std::clamp(int(std::floor(lo[i] * z)), 0, all[i] - 1);
                v[i + 2] = std::clamp(int(std::ceil(hi[i] * z)), v[i] + 1, all[i]);
            }
        }
        auto covers = [&](const Piece& q) { return q.zoom == z && q.x <= v[0] && q.y <= v[1] && q.x + q.w >= v[2] && q.y + q.h >= v[3]; };
        const bool fits = !have_.stale && covers(have_);
        if (!fits && !painting_ && !covers(failed_)) {
            auto p = std::make_shared<Piece>();
            p->zoom = z;
            const bool whole = uint64_t(all[0]) * all[1] <= 6'000'000 && std::max(all[0], all[1]) <= 8192;
            constexpr int edge = 200;   // for the next bit of a drag
            const int x0 = whole ? 0 : std::max(0, v[0] - edge), y0 = whole ? 0 : std::max(0, v[1] - edge);
            const int x1 = whole ? all[0] : std::min(all[0], v[2] + edge), y1 = whole ? all[1] : std::min(all[1], v[3] + edge);
            p->x = x0; p->y = y0; p->w = std::min(x1 - x0, 8192); p->h = std::min(y1 - y0, 8192);
            painting_ = true;
            auto self = std::static_pointer_cast<PieceView>(shared_from_this());
            const unsigned now = *change_;
            Async([p, paint = Painter(), change = change_, now] { p->ok = paint(*p, [change, now] { return *change != now; }); },
                  [self, p, now] {
                      if (*self->change_ != now) return;
                      self->painting_ = false;
                      if (p->ok) { self->have_ = std::move(*p); self->pic_.Reset(); self->Painted(); }
                      else { self->failed_ = std::move(*p); self->failed_.px = {}; }   // keeps the old picture instead of trying for ever
                      self->host.Invalidate();
                  });
        }
        if (!pic_ && have_.ok) {
            const float dpi = 96;
            dc->CreateBitmap(D2D1::SizeU(UINT(have_.w), UINT(have_.h)), have_.px.data(), UINT(have_.w) * 4,
                             D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi), &pic_);
            picZoom_ = have_.zoom;
        }
        if (!pic_) return;
        const float k = float(1 / picZoom_);
        dc->DrawBitmap(pic_.Get(), D2D1::RectF(have_.x * k, have_.y * k, (have_.x + have_.w) * k, (have_.y + have_.h) * k), 1.f,
                       picZoom_ == z ? D2D1_INTERPOLATION_MODE_LINEAR : PickInterpolation(std::min(z / picZoom_, 3.0)));
    }

private:
    Piece have_, failed_;          // failed_: where nothing could be drawn, without pixels
    ComPtr<ID2D1Bitmap1> pic_;     // have_ on the graphics card
    double picZoom_ = 1;
    bool painting_ = false;
    std::shared_ptr<std::atomic<unsigned>> change_ = std::make_shared<std::atomic<unsigned>>(0u);
};

} // namespace glimpse::img
