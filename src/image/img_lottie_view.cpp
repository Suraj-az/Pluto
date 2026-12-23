// Pluto image module - the view and the thumbnail of vector animations (img_lottie.h). Registered as "image.lottie".
#include "image/img_common.h"
#include "image/img_lottie.h"
#include "core/thumbs.h"
#include "docs/doc_json.h"
#include <algorithm>
#include <cmath>

namespace glimpse::img {
namespace {

class LottiePreviewer final : public ZoomView {
public:
    using ZoomView::ZoomView;

    void Open(const FileInfo& f) override {
        file_ = f;
        Fetch();
    }
    void Fetch() {
        auto self = Self();
        auto r = std::make_shared<Loading>();
        r->which = which_;
        Async([self, r] { self->Load(*r); }, [self, r] { self->Loaded(*r); });
    }
    void Close() override {
        ZoomView::Close();
        host.StopTimer();
        if (drawn_) Log(L"image.lottie: %u frames drawn, %.1f ms on average, %.1f at most", drawn_, all_ / drawn_, most_);
        drawn_ = 0;
        kept_.reset();
        l_.reset();
    }
    void OnTimer() override {
        host.StopTimer();
        if (paused_ || !l_ || !HasAnimation()) return;
        const double now = NowMs();
        const unsigned at = unsigned(uint64_t(std::max(0.0, now - from_) * l_->fps / 1000 + 0.02) % l_->Count());
        if (at != frame_) { frame_ = at; host.Invalidate(); RefreshPill(); }
        Wait(now);
    }
    void BuildInfo(std::vector<InfoSection>& out) override { if (l_) l_->About(out); }

protected:
    bool ContentHasAlpha() const override { return true; }
    bool SeeThrough() const override { return seeThrough_; }
    double PixelFit() const override {   // an icon of 24 x 24 is meant to be seen larger
        return HasNaturalSize() ? std::clamp(std::floor(360.0 * host.Scale() / std::max(NaturalW(), NaturalH())), 1.0, 32.0) : 1.0;
    }
    void DropDeviceResources() override { kept_.reset(); }

    void DrawContent(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) override {
        if (!l_) return;
        if (!kept_) kept_ = Lottie::Keep(dc, host.WIC(), host.DWrite());
        dc->SetTransform(D2D1::Matrix3x2F::Scale(NaturalW() / l_->w, NaturalH() / l_->h) * *D2D1::Matrix3x2F::ReinterpretBaseType(&m));
        const double t = NowMs();
        const bool whole = l_->Draw(dc, *kept_, frame_, 400);
        dc->Flush();   // a frame that can't be drawn must not take the window with it
        dc->SetTransform(m);
        const double took = NowMs() - t;
        most_ = std::max(most_, took);
        all_ += took;
        ++drawn_;
        if (!whole && !heavy_) {   // stays on this frame, so the window keeps answering
            heavy_ = true;
            host.Post([self = Self()] { if (self->l_) { self->paused_ = true; self->host.StopTimer(); self->Status(); self->RefreshPill(); } });
        }
        // Something heavy leaves time for the keyboard and the mouse; the clock goes on, so it skips frames and stays in time.
        spent_ = spent_ * 0.8 + took * 0.2;
    }

    bool HasAnimation() const override { return l_ && l_->Count() > 1; }
    bool AnimationPaused() const override { return paused_; }
    void AnimationPosition(UINT& index, UINT& total) const override { index = frame_; total = l_ ? l_->Count() : 0; }
    void ToggleAnimation() override {
        if (!HasAnimation()) return;
        paused_ = !paused_;
        if (paused_) host.StopTimer();
        else Play();
        Status();
    }
    void StepAnimation(int dir) override {
        if (!HasAnimation()) return;
        paused_ = true;
        host.StopTimer();
        const unsigned n = l_->Count();
        frame_ = (frame_ + n + unsigned(dir)) % n;
        Status();
        host.Invalidate();
    }

    void CopyImage() override {
        if (copying_ || !l_) return;
        const double k = std::min(std::max(1.0, DisplayZoom()), double(kCopyMaxSide) / std::max(NaturalW(), NaturalH()));
        const UINT w = std::max(1u, UINT(std::lround(NaturalW() * k))), h = std::max(1u, UINT(std::lround(NaturalH() * k)));
        copying_ = true;
        Note(L"Copying\u2026");
        auto self = Self();
        auto clip = std::make_shared<ClipData>();
        auto hr = std::make_shared<HRESULT>(E_FAIL);
        Async([self, clip, hr, w, h, l = l_, at = frame_, rot = Rotation()] {
                  ComPtr<IWICBitmap> b;
                  *hr = LottiePicture(*l, self->host.D2DFactory(), self->host.WIC(), at, w, h, b);
                  if (SUCCEEDED(*hr)) *hr = BuildClipData(self->host.WIC(), b.Get(), rot, true, *clip);
              },
              [self, clip, hr] {
                  self->copying_ = false;
                  self->Note(SUCCEEDED(*hr) && PutClipData(self->host.Window(), *clip) ? L"Copied to clipboard" : L"Copy failed");
              });
    }
    enum : UINT { kMiText = kMenuSubBase, kMiFirst };
    void AddMenuItems(Menu& m) override {
        if (l_ && l_->all.size() > 1) {
            m.Separator();
            auto& sub = m.Sub(L"Animation in this file");
            for (size_t i = 0; i < l_->all.size() && i < 200; ++i) sub.Add(kMiFirst + UINT(i), l_->all[i].c_str(), nullptr, true, i == l_->which);
        }
        if (file_.ext != L"json") return;
        m.Separator();
        m.Add(kMiText, L"Show as text");
    }
    void OnSubMenu(UINT id) override {
        if (id >= kMiFirst) {
            if (!l_ || id - kMiFirst == l_->which) return;
            which_ = id - kMiFirst;
            Fetch();
            return;
        }
        if (id != kMiText) return;
        docs::json::SetNotebookAs(host, file_.path, docs::json::As::Text);
        host.HostAction(L"reload");
    }

private:
    struct Loading { std::shared_ptr<Lottie> l; std::wstring err; bool clear = false; unsigned best = 0; size_t which = 0; };
    std::shared_ptr<LottiePreviewer> Self() { return std::static_pointer_cast<LottiePreviewer>(shared_from_this()); }

    void Load(Loading& r) {
        const double t = NowMs();
        r.l = Lottie::Open(file_.path, file_.ext, r.err, r.which);
        if (!r.l || Cancelled()) return;
        const double k = std::min(1.0, 200.0 / std::max(r.l->w, r.l->h));
        const UINT w = std::max(3u, UINT(r.l->w * k)), h = std::max(3u, UINT(r.l->h * k));
        ComPtr<IWICBitmap> b;
        std::vector<uint32_t> px;
        UINT pw = 0, ph = 0;
        if (SUCCEEDED(LottiePicture(*r.l, host.D2DFactory(), host.WIC(), r.l->Count() / 2, w, h, b)) && SUCCEEDED(CopyToPbgra(host.WIC(), b.Get(), pw, ph, px)))
            for (UINT y = 1; y + 1 < ph && !r.clear; ++y) r.clear = AnyTransparent(px.data() + size_t(y) * pw + 1, pw - 2);
        if (!ui::AnimationsEnabled()) r.best = r.l->Best(host.D2DFactory(), host.WIC());
        Log(L"image.lottie: read in %.1f ms", NowMs() - t);
    }
    void Loaded(Loading& r) {
        if (r.which != which_) return;   // another one was chosen meanwhile
        if (!r.l) { if (l_) { which_ = l_->which; Note(L"This one can't be shown"); } else host.Fail(r.err); return; }
        const bool again = l_ != nullptr;
        host.StopTimer();
        kept_.reset();
        l_ = std::move(r.l);
        heavy_ = false;
        seeThrough_ = r.clear;
        const float s = host.Scale();
        const int w = std::max(1, int(std::lround(l_->w * s))), h = std::max(1, int(std::lround(l_->h * s)));
        SetNaturalSize(w, h);
        const double k = PixelFit();
        host.SetContentSize(int(w * k), int(h * k));
        // With Windows' animation effects off it waits for K or the button.
        if (!again) paused_ = !ui::AnimationsEnabled();
        frame_ = paused_ ? r.best : 0;
        Status();
        if (again) { host.InfoChanged(); host.Invalidate(); RefreshPill(); }
        else SetReady();
        if (!paused_ && HasAnimation()) Play();
    }
    void Status() {
        const std::wstring no = l_->NotShown();
        std::wstring s = Format(L"%g × %g · %s", l_->w, l_->h, l_->kind.c_str());
        if (HasAnimation()) s += Format(L" · %.1f s", l_->Count() / l_->fps);
        s += L" · " + FormatSize(file_.size);
        if (heavy_) s += L" · too complex to show all of it";
        else if (!no.empty()) s += L" · some parts aren't shown";
        if (HasAnimation() && paused_) s += Format(L" · frame %u of %u", frame_ + 1, l_->Count());
        SetStatusBase(s);
    }
    void Play() {
        const double now = NowMs();
        from_ = now - frame_ * 1000.0 / l_->fps;
        Wait(now);
    }
    // Until the next frame is due, at most 60 a second.
    void Wait(double now) {
        const double step = 1000 / l_->fps, due = step - std::fmod(now - from_, step);
        host.StartTimer(UINT(std::clamp(std::max({due, 15.0, spent_ * 1.3}), 1.0, 1000.0)));
    }

    FileInfo file_;
    std::shared_ptr<Lottie> l_;
    std::shared_ptr<Lottie::Kept> kept_;
    unsigned frame_ = 0;
    size_t which_ = 0;
    bool paused_ = false, copying_ = false, heavy_ = false, seeThrough_ = false;
    unsigned drawn_ = 0;
    double from_ = 0, spent_ = 0, most_ = 0, all_ = 0;
};

} // namespace

bool MatchLottie(const FileInfo& f) {
    if (f.isDir) return false;
    if (f.ext == L"lottie" || f.ext == L"tgs") return true;
    return f.ext == L"json" && f.content == FileInfo::Content::Motion && docs::json::NotebookAs(f.path) == docs::json::As::Cells;
}
std::shared_ptr<Previewer> CreateLottiePreviewer(IHost& h) { return std::make_shared<LottiePreviewer>(h); }

bool LottieThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, thumbs::Pixels& out) {
    std::wstring err;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IWICBitmap> b;
    const auto l = Lottie::Open(path, ext, err);
    if (!l || FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, d2d.GetAddressOf()))) return false;
    static const wchar_t* test = _wgetenv(L"PLUTO_TEST_FRAME");
    const unsigned at = test ? std::min(unsigned(_wtoi(test)), l->Count() - 1) : l->Best(d2d.Get(), wic);
    const double k = px / double(std::max(l->w, l->h));
    if (FAILED(LottiePicture(*l, d2d.Get(), wic, at, std::max(1u, unsigned(l->w * k + .5)), std::max(1u, unsigned(l->h * k + .5)), b))) return false;
    return thumbs::FromBitmap(b.Get(), px, wic, out);
}

} // namespace glimpse::img
